#include "darwin_abi.hpp"
#include "thread_policy.hpp"

#include <dlfcn.h>
#include <pwd.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <asm/hwcap.h>
#include <sys/auxv.h>
#include <sys/ioctl.h>
#include <sys/sysinfo.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "../core/controller_use.hpp"
#include "../core/device_info.hpp"
#include "../core/logger.hpp"
#include "../loader/dyld_compat.hpp"

namespace machlator::frameworks {
void* steam_offline_stub(const char* symbol);  // darwin_compat_shims.cpp (Bannerlator: Steam DRM-free fallback)
}

namespace machlator::darwin {
namespace {

constexpr const char* kTag = "MLR_SYS";

loader::DyldRuntime* g_dyld = nullptr;
std::string g_exe_path;

// Darwin CTL_* constants
constexpr int kCtlKern = 1;
constexpr int kCtlHw = 6;
constexpr int kKernOsrelease = 2;
constexpr int kKernHostname = 10;
constexpr int kHwMachine = 1;
constexpr int kHwModel = 2;
constexpr int kHwNcpu = 3;
constexpr int kHwPagesize = 7;
constexpr int kHwMemsize = 24;
constexpr int kHwAvailcpu = 25;

// The CPU count the game is told (audit D4c, thread_policy.hpp): every key below answers reported_cpu_count(), so an
// override is the same number wherever the game (or Bink, which reads hw.ncpu) looks. The game's binary names
// hw.ncpu, hw.physicalcpu, sysconf and NSProcessInfo processorCount / activeProcessorCount; it calls sysconf(58)
// most (~15 times per start) and hw.ncpu once. The per-core-class keys (hw.perflevel*) answer from perf_levels(),
// whose counts add up to the same number. The first answer is logged.
int32_t cpu_count_answer(const char* via) {
    const int n = reported_cpu_count();
    static std::atomic<bool> s_logged{false};
    if (!s_logged.exchange(true, std::memory_order_relaxed)) {
        MLR_LOGI(kTag, "CPU count told to the game: %d (%s; %ld online, %d usable by this process) - first asked "
                 "through %s", n, reported_cpu_count_is_override() ? "launcher experiment override" : "the cores this "
                 "process may use", sysconf(_SC_NPROCESSORS_ONLN), device::usable_cpu_count(), via);
    }
    return static_cast<int32_t>(n);
}

// Apple silicon's core classes (hw.nperflevels, hw.perflevel<N>.*): perflevel0 the performance cores, perflevel1 the
// efficiency cores. Here: the phone's own split, by each core's highest clock (cpufreq cpuinfo_max_freq) -- the cores
// of the lowest clock are the efficiency level, all others the performance one (SM8735: 2 of 8). The counts add up
// to the CPU count the game is told (cpu_count_answer); with an override the efficiency share is kept and the
// performance level takes the rest. One level only when the clocks are all alike or cannot be read. Control's
// rl.dylib reads hw.perflevel0.logicalcpu at start and throws (r::GenericSystemCallException, an uncaught C++
// exception, the end of the process) when the key is missing (0.1.69 log 184632).
struct PerfLevels {
    int count = 1;
    int cpus[2] = {0, 0};
    int64_t l2[2] = {4 * 1024 * 1024, 4 * 1024 * 1024};
};

PerfLevels perf_levels() {
    static const PerfLevels s = [] {
        std::vector<long> max_khz;
        const long online = sysconf(_SC_NPROCESSORS_CONF);
        for (long c = 0; c < online && c < 64; ++c) {
            char path[96];
            std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%ld/cpufreq/cpuinfo_max_freq", c);
            long khz = 0;
            if (FILE* f = std::fopen(path, "r")) {
                if (std::fscanf(f, "%ld", &khz) != 1) khz = 0;
                std::fclose(f);
            }
            if (khz > 0) max_khz.push_back(khz);
        }
        PerfLevels p;
        const int told = reported_cpu_count();
        int efficiency = 0;
        if (!max_khz.empty() && static_cast<long>(max_khz.size()) == online) {
            const long lowest = *std::min_element(max_khz.begin(), max_khz.end());
            efficiency = static_cast<int>(std::count(max_khz.begin(), max_khz.end(), lowest));
            if (efficiency == static_cast<int>(max_khz.size())) efficiency = 0;  // all alike: one level
        }
        if (efficiency > 0 && efficiency < told) {
            p.count = 2;
            p.cpus[0] = told - efficiency;
            p.cpus[1] = efficiency;
            p.l2[1] = 2 * 1024 * 1024;
        } else {
            p.cpus[0] = told;
        }
        MLR_LOGI(kTag, "Core classes told to the game (hw.perflevel*): %d level(s), performance %d + efficiency %d "
                 "(of %d CPUs told; %zu cpufreq clocks read)", p.count, p.cpus[0], p.cpus[1], told, max_khz.size());
        return p;
    }();
    return s;
}

// hw.optional.* CPU features: what this CPU has (AT_HWCAP / AT_HWCAP2), the way macOS reports its own CPU's. A key of
// a feature macOS knows answers 0 or 1; anything else stays ENOENT, as on a Mac. CoherentGT (Control) reads
// armv8_2_sha3 / armv8_2_sha512 and picks its hash code by them.
int cpu_feature(const std::string& k) {
    const unsigned long h1 = getauxval(AT_HWCAP), h2 = getauxval(AT_HWCAP2);
    struct Feat {
        const char* key;
        const char* key2;
        int hw;  // 1 or 2
        unsigned long bit;
    };
    static const Feat kFeats[] = {
        {"hw.optional.armv8_crc32", "hw.optional.arm.FEAT_CRC32", 1, HWCAP_CRC32},
        {"hw.optional.armv8_1_atomics", "hw.optional.arm.FEAT_LSE", 1, HWCAP_ATOMICS},
        {"hw.optional.armv8_2_sha3", "hw.optional.arm.FEAT_SHA3", 1, HWCAP_SHA3},
        {"hw.optional.armv8_2_sha512", "hw.optional.arm.FEAT_SHA512", 1, HWCAP_SHA512},
        {"hw.optional.armv8_2_fhm", "hw.optional.arm.FEAT_FHM", 1, HWCAP_ASIMDFHM},
        {"hw.optional.arm.FEAT_AES", nullptr, 1, HWCAP_AES},
        {"hw.optional.arm.FEAT_PMULL", nullptr, 1, HWCAP_PMULL},
        {"hw.optional.arm.FEAT_SHA1", nullptr, 1, HWCAP_SHA1},
        {"hw.optional.arm.FEAT_SHA256", nullptr, 1, HWCAP_SHA2},
        {"hw.optional.arm.FEAT_DotProd", nullptr, 1, HWCAP_ASIMDDP},
        {"hw.optional.arm.FEAT_RDM", nullptr, 1, HWCAP_ASIMDRDM},
        {"hw.optional.arm.FEAT_FP16", "hw.optional.neon_fp16", 1, HWCAP_FPHP},
        {"hw.optional.arm.FEAT_FCMA", nullptr, 1, HWCAP_FCMA},
        {"hw.optional.arm.FEAT_JSCVT", nullptr, 1, HWCAP_JSCVT},
        {"hw.optional.arm.FEAT_LRCPC", nullptr, 1, HWCAP_LRCPC},
        {"hw.optional.arm.FEAT_LRCPC2", nullptr, 1, HWCAP_ILRCPC},
        {"hw.optional.arm.FEAT_FlagM", nullptr, 1, HWCAP_FLAGM},
        {"hw.optional.arm.FEAT_DPB", nullptr, 1, HWCAP_DCPOP},
        {"hw.optional.arm.FEAT_SB", nullptr, 1, HWCAP_SB},
        {"hw.optional.arm.FEAT_SSBS", nullptr, 1, HWCAP_SSBS},
        {"hw.optional.arm.FEAT_BTI", nullptr, 2, HWCAP2_BTI},
        {"hw.optional.arm.FEAT_BF16", nullptr, 2, HWCAP2_BF16},
        {"hw.optional.arm.FEAT_I8MM", nullptr, 2, HWCAP2_I8MM},
        {"hw.optional.arm.FEAT_FRINTTS", nullptr, 2, HWCAP2_FRINT},
        {"hw.optional.arm.FEAT_DPB2", nullptr, 2, HWCAP2_DCPODP},
        {"hw.optional.arm.FEAT_FlagM2", nullptr, 2, HWCAP2_FLAGM2},
    };
    for (const auto& f : kFeats) {
        if (k == f.key || (f.key2 && k == f.key2)) return ((f.hw == 1 ? h1 : h2) & f.bit) ? 1 : 0;
    }
    if (k == "hw.optional.floatingpoint" || k == "hw.optional.neon_hpfp" || k == "hw.optional.arm.FEAT_AdvSIMD" ||
        k == "hw.optional.arm.FEAT_FP") {
        return 1;
    }
    return -1;
}

int write_sysctl_str(void* oldp, size_t* oldlenp, const char* val) {
    if (!oldlenp) return -1;
    size_t need = std::strlen(val) + 1;
    if (!oldp) {
        *oldlenp = need;
        return 0;
    }
    size_t copy_len = (*oldlenp < need) ? *oldlenp : need;
    std::memcpy(oldp, val, copy_len);
    *oldlenp = need;
    if (need > copy_len) {
        *darwin_errno_ptr() = kDarwinENOMEM;  // as the kernel: truncated copy, ENOMEM (until 2026-12-09 errno was stale)
        return -1;
    }
    return 0;
}

template <typename T>
int write_sysctl_val(void* oldp, size_t* oldlenp, T val) {
    if (!oldlenp) return -1;
    if (!oldp) {
        *oldlenp = sizeof(T);
        return 0;
    }
    if (*oldlenp < sizeof(T)) {
        *oldlenp = sizeof(T);
        *darwin_errno_ptr() = kDarwinENOMEM;
        return -1;
    }
    std::memcpy(oldp, &val, sizeof(T));
    *oldlenp = sizeof(T);
    return 0;
}

// Launcher setting "memory the game sees" (darwin_set_reported_memory), 0 = the device's real RAM. The engine
// sizes its pools from the machine's memory (it reads hw.memsize several times at start and carries FakeRAM /
// FakeGPUVRAM test overrides for exactly that): a smaller number is how its consumption is brought down.
std::atomic<uint64_t> g_reported_mem_bytes{0};

uint64_t get_safe_memsize_bytes() {
    if (const uint64_t forced = g_reported_mem_bytes.load(std::memory_order_relaxed)) return forced;
    struct sysinfo si{};
    if (sysinfo(&si) == 0) {
        // The device's RAM as the kernel manages it (a little under the advertised size: ~11.2 GiB on a 12 GB phone).
        return static_cast<uint64_t>(si.totalram) * si.mem_unit;
    }
    return 8ULL * 1024 * 1024 * 1024;
}

}  // namespace

extern "C" void darwin_set_reported_memory(uint64_t bytes) {
    g_reported_mem_bytes.store(bytes, std::memory_order_relaxed);
    struct sysinfo si{};
    const uint64_t real = sysinfo(&si) == 0 ? static_cast<uint64_t>(si.totalram) * si.mem_unit : 0;
    if (bytes) {
        MLR_LOGI(kTag, "Memory reported to the game: %llu MiB (hw.memsize, NSProcessInfo.physicalMemory); the device "
                 "has %llu MiB", static_cast<unsigned long long>(bytes >> 20), static_cast<unsigned long long>(real >> 20));
    } else {
        MLR_LOGI(kTag, "Memory reported to the game: the device's own %llu MiB (hw.memsize)",
                 static_cast<unsigned long long>(real >> 20));
    }
}

extern "C" uint64_t darwin_reported_memory_override() { return g_reported_mem_bytes.load(std::memory_order_relaxed); }

void init_darwin_sys_context(loader::DyldRuntime* dyld, const std::string& exe_path) {
    g_dyld = dyld;
    g_exe_path = exe_path;
}

extern "C" int darwin_sysctlbyname(
    const char* name,
    void* oldp,
    size_t* oldlenp,
    const void* /*newp*/,
    size_t /*newlen*/) {
    if (!name || !oldlenp) {
        *darwin_errno_ptr() = kDarwinEINVAL;
        return -1;
    }
    std::string k(name);
    // Once per name: the game polls vm.swapusage ~37 times a second.
    if (log_first_time(("sysctlbyname:" + k).c_str())) MLR_LOGI(kTag, "sysctlbyname('%s') (logged once per name)", name);
    if (k == "hw.ncpu" || k == "hw.physicalcpu" || k == "hw.physicalcpu_max" ||
        k == "hw.logicalcpu" || k == "hw.logicalcpu_max" || k == "hw.activecpu") {
        return write_sysctl_val<int32_t>(oldp, oldlenp, cpu_count_answer(name));
    }
    if (k == "hw.memsize") {
        // The launcher sets the override before the log file exists, so the answer is logged here, once.
        const uint64_t bytes = get_safe_memsize_bytes();
        static std::atomic<bool> s_logged{false};
        if (!s_logged.exchange(true, std::memory_order_relaxed)) {
            MLR_LOGI(kTag, "hw.memsize -> %llu MiB (%s)", static_cast<unsigned long long>(bytes >> 20),
                     g_reported_mem_bytes.load(std::memory_order_relaxed) ? "the launcher's \"memory for the game\" setting"
                                                                           : "the device's own RAM");
        }
        return write_sysctl_val<uint64_t>(oldp, oldlenp, bytes);
    }
    if (k == "hw.tbfrequency") {
        // Ticks per second of mach_absolute_time(). Ours counts nanoseconds and mach_timebase_info() reports 1/1
        // (darwin_threads.cpp), so the timebase runs at 1 GHz; 24 MHz (Apple silicon's counter) would make a
        // tick-to-time conversion from this key ~41x off from the one through mach_timebase_info().
        return write_sysctl_val<uint64_t>(oldp, oldlenp, 1000000000ULL);
    }
    if (k == "hw.pagesize" || k == "vm.pagesize") {
        return write_sysctl_val<int32_t>(oldp, oldlenp, static_cast<int32_t>(getpagesize()));
    }
    if (k == "hw.cachelinesize") {
        return write_sysctl_val<int64_t>(oldp, oldlenp, 64);
    }
    if (k == "hw.l1icachesize" || k == "hw.l1dcachesize") {
        return write_sysctl_val<int64_t>(oldp, oldlenp, 64 * 1024);
    }
    if (k == "hw.l2cachesize") {
        return write_sysctl_val<int64_t>(oldp, oldlenp, 4 * 1024 * 1024);
    }
    if (k == "hw.machine") {
        return write_sysctl_str(oldp, oldlenp, "arm64");
    }
    if (k == "hw.model") {
        return write_sysctl_str(oldp, oldlenp, "Mac14,2");
    }
    if (k == "machdep.cpu.brand_string") {
        // An Apple chip name the game knows, with the phone's own SoC after it (the launcher's name for it, else ro.soc.*;
        // device_info.cpp). The launcher passes the name before the game starts.
        static const std::string s_brand = "Apple M2 (LoPort-Android " + device::soc_brand() + ")";
        return write_sysctl_str(oldp, oldlenp, s_brand.c_str());
    }
    if (k == "kern.ostype") {
        return write_sysctl_str(oldp, oldlenp, "Darwin");
    }
    if (k == "kern.osrelease") {
        return write_sysctl_str(oldp, oldlenp, "24.5.0");
    }
    if (k == "kern.osversion") {
        return write_sysctl_str(oldp, oldlenp, "24F74");
    }
    if (k == "kern.osproductversion") {
        return write_sysctl_str(oldp, oldlenp, "15.5");
    }
    if (k == "kern.version") {
        return write_sysctl_str(oldp, oldlenp, "Darwin Kernel Version 24.5.0: Thu Apr 17 11:00:00 PDT 2025; root:xnu-11417.121.6~2/RELEASE_ARM64_T8132");
    }
    // CPU type of an Apple silicon Mac (CPU_TYPE_ARM64 = 0x0100000C, CPU_SUBTYPE_ARM64E = 2), and a native (not
    // Rosetta-translated) process. Frostpunk 2 (Unreal 5) asks all three at start.
    if (k == "hw.cputype") return write_sysctl_val<int32_t>(oldp, oldlenp, 0x0100000C);
    if (k == "hw.cpusubtype") return write_sysctl_val<int32_t>(oldp, oldlenp, 2);
    if (k == "sysctl.proc_native") return write_sysctl_val<int32_t>(oldp, oldlenp, 1);
    if (k == "hw.optional.arm64" || k == "hw.optional.neon" || k == "hw.optional.AdvSIMD") {
        return write_sysctl_val<int32_t>(oldp, oldlenp, 1);
    }
    if (k.rfind("hw.optional.", 0) == 0) {
        const int has = cpu_feature(k);
        if (has >= 0) return write_sysctl_val<int32_t>(oldp, oldlenp, has);
    }
    if (k == "hw.nperflevels") return write_sysctl_val<int32_t>(oldp, oldlenp, perf_levels().count);
    if (k.rfind("hw.perflevel", 0) == 0 && k.size() > 14 && k[13] == '.' && (k[12] == '0' || k[12] == '1')) {
        const PerfLevels p = perf_levels();
        const int lvl = k[12] - '0';
        if (lvl < p.count) {
            const std::string field = k.substr(14);
            if (field == "physicalcpu" || field == "physicalcpu_max" || field == "logicalcpu" ||
                field == "logicalcpu_max") {
                return write_sysctl_val<int32_t>(oldp, oldlenp, p.cpus[lvl]);
            }
            if (field == "cpusperl2") return write_sysctl_val<int32_t>(oldp, oldlenp, p.cpus[lvl]);
            if (field == "l2cachesize") return write_sysctl_val<int32_t>(oldp, oldlenp, static_cast<int32_t>(p.l2[lvl]));
            if (field == "l1icachesize" || field == "l1dcachesize") return write_sysctl_val<int32_t>(oldp, oldlenp, 64 * 1024);
            if (field == "name") return write_sysctl_str(oldp, oldlenp, lvl == 0 ? "Performance" : "Efficiency");
        }
    }
    if (k == "vm.swapusage") {
        // struct xsw_usage { u64 xsu_total, xsu_avail, xsu_used; u32 xsu_pagesize; boolean_t xsu_encrypted; }.
        // UE4's FMacPlatformMemory adds xsu_total / xsu_avail to the virtual memory figures (Lies of P asks at every
        // memory-stats call). The device's swap (zram), from sysinfo(). From the Lies of P port.
        struct XswUsage {
            uint64_t total, avail, used;
            uint32_t pagesize;
            int32_t encrypted;
        } u{};
        struct sysinfo si{};
        if (sysinfo(&si) == 0) {
            u.total = static_cast<uint64_t>(si.totalswap) * si.mem_unit;
            u.avail = static_cast<uint64_t>(si.freeswap) * si.mem_unit;
            u.used = u.total - u.avail;
        }
        u.pagesize = static_cast<uint32_t>(getpagesize());
        u.encrypted = 1;
        return write_sysctl_val<XswUsage>(oldp, oldlenp, u);
    }

    MLR_LOGW(kTag, "Unhandled sysctlbyname key: %s", name);
    *darwin_errno_ptr() = kDarwinENOENT;
    return -1;
}

extern "C" int darwin_sysctl(
    const int* name,
    unsigned int namelen,
    void* oldp,
    size_t* oldlenp,
    const void* /*newp*/,
    size_t /*newlen*/) {
    if (!name || namelen < 2 || !oldlenp) {
        *darwin_errno_ptr() = kDarwinEINVAL;
        return -1;
    }
    MLR_LOGI(kTag, "sysctl([%d, %d], namelen=%u)", name[0], name[1], namelen);
    if (name[0] == kCtlKern) {
        if (name[1] == kKernOsrelease) return write_sysctl_str(oldp, oldlenp, "24.5.0");
        if (name[1] == kKernHostname) return write_sysctl_str(oldp, oldlenp, "machlator");
        // KERN_BOOTTIME (21): struct timeval of the boot (Darwin arm64: i64 tv_sec, i32 tv_usec, 4 bytes padding).
        // Disco Elysium's IL2CPP runtime asks it (0.1.92 log 001730) and threw a managed exception right after the
        // unanswered call. Wall clock now minus the time since boot (CLOCK_BOOTTIME counts the time asleep, as the
        // Mac's boot time does).
        if (name[1] == 21 && namelen == 2) {
            struct DarwinTimeval {
                int64_t tv_sec;
                int32_t tv_usec;
                int32_t pad;
            } tv{};
            timespec now{}, up{};
            clock_gettime(CLOCK_REALTIME, &now);
            clock_gettime(CLOCK_BOOTTIME, &up);
            int64_t ns = (static_cast<int64_t>(now.tv_sec) - up.tv_sec) * 1000000000LL + (now.tv_nsec - up.tv_nsec);
            if (ns < 0) ns = 0;
            tv.tv_sec = ns / 1000000000LL;
            tv.tv_usec = static_cast<int32_t>((ns % 1000000000LL) / 1000);
            static std::atomic<bool> s_logged{false};
            if (!s_logged.exchange(true)) {
                MLR_LOGI(kTag, "sysctl KERN_BOOTTIME -> %lld.%06d (boot %lld s ago)", static_cast<long long>(tv.tv_sec),
                         tv.tv_usec, static_cast<long long>(up.tv_sec));
            }
            return write_sysctl_val<DarwinTimeval>(oldp, oldlenp, tv);
        }
        // KERN_PROC (14) / KERN_PROC_PID (1) / pid: the struct kinfo_proc (648 bytes on Darwin arm64) Unreal reads
        // for FPlatformMisc::IsDebuggerPresent (kp_proc.p_flag & P_TRACED) - Frostpunk 2 log 195939. Our process is
        // not traced: p_flag 0, p_stat SRUN, p_pid the asked pid. Other KERN_PROC queries (process lists) are left out.
        if (name[1] == 14 && namelen == 4 && name[2] == 1) {
            struct KinfoProc {
                unsigned char b[648];
            } kp{};
            const int32_t pid = name[3];
            std::memcpy(kp.b + 40, &pid, sizeof(pid));  // kp_proc.p_pid
            kp.b[36] = 2;                               // kp_proc.p_stat = SRUN
            return write_sysctl_val<KinfoProc>(oldp, oldlenp, kp);
        }
    } else if (name[0] == kCtlHw) {
        if (name[1] == kHwMachine) return write_sysctl_str(oldp, oldlenp, "arm64");
        if (name[1] == kHwModel) return write_sysctl_str(oldp, oldlenp, "Mac14,2");
        if (name[1] == kHwNcpu) return write_sysctl_val<int32_t>(oldp, oldlenp, cpu_count_answer("sysctl HW_NCPU"));
        if (name[1] == kHwAvailcpu) {
            return write_sysctl_val<int32_t>(oldp, oldlenp, cpu_count_answer("sysctl HW_AVAILCPU"));
        }
        if (name[1] == kHwPagesize) return write_sysctl_val<int32_t>(oldp, oldlenp, getpagesize());
        if (name[1] == kHwMemsize) return write_sysctl_val<uint64_t>(oldp, oldlenp, get_safe_memsize_bytes());
    }
    MLR_LOGW(kTag, "Unhandled sysctl MIB [%d, %d] (len=%u)", name[0], name[1], namelen);
    *darwin_errno_ptr() = kDarwinENOENT;
    return -1;
}

extern "C" long darwin_sysconf(int name) {
    // Darwin's <unistd.h> numbers, not Bionic's: _SC_ARG_MAX 1, _SC_CHILD_MAX 2, _SC_CLK_TCK 3, _SC_NGROUPS_MAX 4,
    // _SC_OPEN_MAX 5, _SC_SAVED_IDS 7, _SC_VERSION 8, _SC_PAGESIZE 29, _SC_NPROCESSORS_CONF 57, _SC_NPROCESSORS_ONLN 58,
    // _SC_PHYS_PAGES 200. Until 0.3.34 _SC_OPEN_MAX was unanswered (-1) and 7 was taken for it: Mono's System.Native
    // (Paralives, File.Copy of a new game's save) checks fd < sysconf(_SC_OPEN_MAX) and aborted on every descriptor.
    long r = -1;
    switch (name) {
        case 1: r = sysconf(_SC_ARG_MAX); break;
        case 2: r = sysconf(_SC_CHILD_MAX); break;
        case 3: r = sysconf(_SC_CLK_TCK); break;
        case 4: r = sysconf(_SC_NGROUPS_MAX); break;
        case 5: r = sysconf(_SC_OPEN_MAX); break;  // the process's RLIMIT_NOFILE soft limit, as on Darwin
        case 7: r = 200112; break;                 // _POSIX_SAVED_IDS: Darwin has saved set-user-IDs
        case 8: r = 200112; break;                 // _POSIX_VERSION of Darwin's headers
        case 29: r = getpagesize(); break;
        case 57: r = cpu_count_answer("sysconf(_SC_NPROCESSORS_CONF)"); break;
        case 58: r = cpu_count_answer("sysconf(_SC_NPROCESSORS_ONLN)"); break;
        case 200: r = static_cast<long>(get_safe_memsize_bytes() / static_cast<uint64_t>(getpagesize())); break;
        default:
            MLR_LOGW(kTag, "Unhandled Darwin sysconf(%d)", name);
            *darwin_errno_ptr() = kDarwinEINVAL;
            return -1;
    }
    MLR_LOGI(kTag, "sysconf(%d) -> %ld", name, r);
    return r;
}

extern "C" int darwin_NSGetExecutablePath(char* buf, uint32_t* bufsize) {
    if (!bufsize) return -1;
    uint32_t need = static_cast<uint32_t>(g_exe_path.size() + 1);
    MLR_LOGI(kTag, "_NSGetExecutablePath(buf=%p, *sz=%u) -> '%s'", static_cast<void*>(buf), *bufsize, g_exe_path.c_str());
    if (!buf || *bufsize < need) {
        *bufsize = need;
        return -1;
    }
    std::memcpy(buf, g_exe_path.c_str(), need);
    return 0;
}

// _NSGetArgc / _NSGetArgv / _NSGetEnviron (crt_externs.h): pointers to the program's argument count, argument vector
// and environment. A game may read them before main() runs (Palworld, UE 5, from a static initializer: log
// 20261206_122521, where the unresolved stub's return value was dereferenced and the game fell at address 0), so the
// runner sets them before the static initializers (darwin_set_program_args).
namespace {
int g_ns_argc = 0;
char* g_ns_no_args[] = {nullptr};
char** g_ns_argv = g_ns_no_args;
char** g_ns_environ = g_ns_no_args;
}  // namespace
extern "C" void darwin_set_program_args(int argc, char** argv, char** envp) {
    g_ns_argc = argc;
    g_ns_argv = argv ? argv : g_ns_no_args;
    g_ns_environ = envp ? envp : g_ns_no_args;
}
extern "C" int* darwin_NSGetArgc() { return &g_ns_argc; }
extern "C" char*** darwin_NSGetArgv() { return &g_ns_argv; }
extern "C" char*** darwin_NSGetEnviron() { return &g_ns_environ; }

// libSystem's _availability_version_check(count, versions[]): what `@available(macOS N, *)` asks. compiler-rt's
// __isPlatformVersionAtLeast, linked into the game, looks it up with dlsym at the first check; without it, it falls
// back to SystemVersion.plist through CFPropertyListCreateWithData, and when that is missing too every @available
// answers "no" for the whole run. Resident Evil Village (log 20261209_182007: dlsym('_availability_version_check')
// -> 0x0) then took the pre-macOS 13 paths, MetalFX included. Answered for the version the rest of the runtime
// reports, macOS 15.5.0 (kern.osproductversion, -[NSProcessInfo operatingSystemVersion], Gestalt); only the macOS
// entry decides, as in dyld.
extern "C" bool darwin_availability_version_check(uint32_t count, const void* versions_raw) {
    struct BuildVersion {
        uint32_t platform;  // PLATFORM_MACOS = 1
        uint32_t version;   // major << 16 | minor << 8 | patch
    };
    constexpr uint32_t kPlatformMacOS = 1;
    constexpr uint32_t kReported = (15u << 16) | (5u << 8);
    const auto* versions = static_cast<const BuildVersion*>(versions_raw);
    bool ok = false;
    for (uint32_t i = 0; versions && i < count; ++i) {
        if (versions[i].platform == kPlatformMacOS) {
            ok = versions[i].version <= kReported;
            break;
        }
    }
    static std::atomic<uint32_t> s_logs{0};
    if (s_logs.fetch_add(1, std::memory_order_relaxed) < 12) {
        const uint32_t v = count && versions ? versions[0].version : 0;
        MLR_LOGI(kTag, "_availability_version_check(%u, platform %u, %u.%u.%u) -> %s (as macOS 15.5.0)", count,
                 count && versions ? versions[0].platform : 0u, v >> 16, (v >> 8) & 0xff, v & 0xff, ok ? "yes" : "no");
    }
    return ok;
}

// --- Darwin dlopen / dlsym / dyld ---
// dlerror() contract (man 3 dlerror): NULL unless a dlopen / dlsym / dlclose of this thread has failed since the
// last dlerror(); otherwise the message of that failure, once. Every dl* call starts by forgetting the old message.
// The game depends on the NULL: after dlsym(lib, "GetLibraryVersion") on a game-services library it calls dlerror()
// and unloads the library when the answer is not NULL (0x101897944..0x101897978). Up to 0.1.128 dlerror() returned
// a string every time (often an empty one), so libGameServicesGOG.dylib was dropped at every start: the game ran on
// its "null" services, looked for r6/publishing/mac/null/additional-content/addonDescriptions.xml (the game ships
// .../mac/gog/...) and never registered the Phantom Liberty content - no ep1 archive was opened in any log.
thread_local std::string t_dl_error;      // pending message ("" = none)
thread_local std::string t_dl_error_out;  // keeps the string the last dlerror() returned alive

// Libraries whose dlsym answers come from a stand-in of the runtime (set_dlsym_override): GOG's services library
// (gog_services.cpp), PlayFab Party (playfab_party_stub.cpp). Written before the game starts, read without a lock.
struct DlsymOverride {
    std::string image_basename;
    DlsymOverrideFn fn = nullptr;
};
std::vector<DlsymOverride> g_dlsym_overrides;
// Libraries whose own dlsym answers pass through a function of the runtime (set_dlsym_hook). Written before the game
// starts, read without a lock.
struct DlsymHook {
    std::string image_basename;
    DlsymHookFn fn = nullptr;
};
std::vector<DlsymHook> g_dlsym_hooks;

// --- Epic sign-in for EOS SDK games that call the SDK through dlsym (Unity: PlayEveryWare's EOS plugin) ---
// A game the Epic store tab installed is started with Epic's launcher arguments: -AUTH_TYPE=exchangecode and a fresh
// one-time code in -AUTH_PASSWORD (EpicStore.launchArguments). An Unreal game reads them itself. Many Unity games
// do not: they log in with PersistentAuth and then AccountPortal, which on a Mac is answered silently by the running
// Epic Games Launcher; without it the SDK falls back to a device code and a browser page. DREDGE and Road Redemption
// (0.2.33 / 0.2.34 logs) waited on that page although they had the code in their arguments.
// Here EOS_Auth_Login is wrapped when the game looks it up: the first PersistentAuth or AccountPortal login of the
// run becomes an ExchangeCode login with the code from the arguments (once: the code is single use). Everything else
// passes through. Nothing is invented: Epic checks the code, and the game gets Epic's own answer.
namespace eos_login {
constexpr const char* kTag = "MLR_EOS";
std::mutex g_mtx;
std::string g_code;           // guarded by g_mtx; "" = none or used
void* g_real = nullptr;       // the SDK's EOS_Auth_Login
// EOS_Auth_Credentials / EOS_Auth_LoginOptions (eos_auth_types.h; arm64 layout).
struct Credentials {
    int32_t api_version;
    const char* id;
    const char* token;
    int32_t type;  // EOS_ELoginCredentialType: 1 ExchangeCode, 2 PersistentAuth, 6 AccountPortal
    void* system_auth_options;
    int32_t external_type;
};
struct LoginOptions {
    int32_t api_version;
    const Credentials* credentials;
    uint64_t scope_flags;  // ScopeFlags (int32) and, from API 3, LoginFlags: copied as they are
};
using LoginFn = void (*)(void*, const LoginOptions*, void*, void*);

void login(void* handle, const LoginOptions* opts, void* client_data, void* callback) {
    auto real = reinterpret_cast<LoginFn>(g_real);
    if (!opts || !opts->credentials || (opts->credentials->type != 2 && opts->credentials->type != 6)) {
        // The game's own choice (DREDGE: its first login is not one of the two): named, so its outcome can be read
        // next to Epic's answer ("Epic refused ..." lines).
        MLR_LOGI(kTag, "EOS_Auth_Login (credential type %d, API %d): the game's own credentials, passed through",
                 opts && opts->credentials ? opts->credentials->type : -1, opts ? opts->api_version : -1);
        if (opts && opts->credentials && opts->credentials->type == 1) {
            // The game read the launcher's code itself: it is spent (single use), not to be offered again.
            std::lock_guard lk(g_mtx);
            g_code.clear();
        }
        real(handle, opts, client_data, callback);
        return;
    }
    std::string code;
    {
        std::lock_guard lk(g_mtx);
        code.swap(g_code);
    }
    if (code.empty()) {
        MLR_LOGI(kTag, "EOS_Auth_Login (credential type %d): passed through (no launcher code left)",
                 opts->credentials->type);
        real(handle, opts, client_data, callback);
        return;
    }
    Credentials c = *opts->credentials;
    LoginOptions o = *opts;
    MLR_LOGI(kTag, "EOS_Auth_Login (credential type %d, API %d): signed in with the launcher's one-time code "
             "(ExchangeCode), as Epic's launcher would do", c.type, o.api_version);
    c.id = nullptr;
    c.token = code.c_str();  // the SDK copies the options during the call
    c.type = 1;
    c.system_auth_options = nullptr;
    c.external_type = 0;
    o.credentials = &c;
    real(handle, &o, client_data, callback);
}

void* wrap(const char* symbol, void* res) {
    if (!res || !symbol) return res;
    const char* s = symbol[0] == '_' ? symbol + 1 : symbol;
    if (std::strcmp(s, "EOS_Auth_Login") != 0) return res;
    std::lock_guard lk(g_mtx);
    if (g_code.empty()) return res;
    if (g_real && g_real != res) return res;  // a second SDK: left alone
    g_real = res;
    MLR_LOGI(kTag, "EOS_Auth_Login wrapped: the first PersistentAuth / AccountPortal login uses the launcher's code");
    return reinterpret_cast<void*>(&login);
}
}  // namespace eos_login

// The store's launch arguments (game_runner.cpp, before the game starts): keeps the Epic one-time code for eos_login.
extern "C" void darwin_set_epic_exchange_code(const char* code) {
    std::lock_guard lk(eos_login::g_mtx);
    eos_login::g_code = code ? code : "";
}

void set_dlsym_override(const std::string& image_basename, DlsymOverrideFn fn) {
    for (auto& o : g_dlsym_overrides) {
        if (o.image_basename == image_basename) {
            o.fn = fn;
            return;
        }
    }
    g_dlsym_overrides.push_back({image_basename, fn});
}

void set_dlsym_hook(const std::string& image_basename, DlsymHookFn fn) {
    for (auto& h : g_dlsym_hooks) {
        if (h.image_basename == image_basename) {
            h.fn = fn;
            return;
        }
    }
    g_dlsym_hooks.push_back({image_basename, fn});
}

namespace {
// /usr/lib/<name> for the libraries whose exports the runtime registers as libSystem / libobjc / libc++ / iconv / zlib
// shims. Only these exact system paths: a game's own copy of a library (in its bundle) is loaded as a Mach-O.
bool is_system_libc_dylib(const char* path) {
    static const char* const kNames[] = {
        "libc.dylib",       "libSystem.dylib",  "libSystem.B.dylib", "libm.dylib",        "libdl.dylib",
        "libpthread.dylib", "libobjc.dylib",    "libobjc.A.dylib",   "libc++.dylib",      "libc++.1.dylib",
        "libc++abi.dylib",  "libiconv.dylib",   "libiconv.2.dylib",  "libz.dylib",        "libz.1.dylib"};
    constexpr const char kDir[] = "/usr/lib/";
    if (std::strncmp(path, kDir, sizeof(kDir) - 1) != 0) return false;
    const char* name = path + sizeof(kDir) - 1;
    for (const char* n : kNames) {
        if (std::strcmp(name, n) == 0) return true;
    }
    return false;
}

// "/System/Library/Frameworks/<N>.framework/<N>" or ".../<N>.framework/Versions/<v>/<N>": a macOS framework binary.
// Also a framework inside an umbrella framework, ".../<U>.framework/[Versions/<v>/]Frameworks/<N>.framework/...":
// The Long Dark 2.61 (Unity IL2CPP + Rewired, issue 13, 0.3.51 log 20261213_105355) imports from
// "/System/Library/Frameworks/ApplicationServices.framework/Frameworks/CoreText.framework/CoreText" as it reads a HID
// device's properties; refused ("Cannot open Mach-O file"), it was a DllNotFoundException and Rewired gave the game
// pad up ("An exception was thrown while trying to communicate with HID devices"). Carbon's HIToolbox and
// ApplicationServices' CoreGraphics have such paths too.
bool is_system_framework_binary(const char* path) {
    constexpr const char kDir[] = "/System/Library/Frameworks/";
    constexpr const char kSub[] = "Frameworks/";
    if (std::strncmp(path, kDir, sizeof(kDir) - 1) != 0) return false;
    std::string rest = path + sizeof(kDir) - 1;
    for (int depth = 0; depth < 4; ++depth) {
        const size_t fw = rest.find(".framework/");
        if (fw == std::string::npos || fw == 0) return false;
        const std::string name = rest.substr(0, fw);
        if (name.find('/') != std::string::npos) return false;
        std::string tail = rest.substr(fw + sizeof(".framework/") - 1);
        if (tail.rfind("Versions/", 0) == 0) {
            const size_t s = tail.find('/', sizeof("Versions/") - 1);
            if (s == std::string::npos) return false;
            tail = tail.substr(s + 1);
        }
        if (tail == name) return true;
        if (tail.rfind(kSub, 0) != 0) return false;
        rest = tail.substr(sizeof(kSub) - 1);
    }
    return false;
}
}  // namespace

// backtrace_symbols(addrs, n): one malloc'ed block (the caller frees it with free()) of n strings in Apple's format
// "<index> <image> 0x<address> <image> + <offset>". Guest images are named from the loader's image ranges, the
// runtime's and Android's from dladdr; symbol names are not looked up.
extern "C" char** darwin_backtrace_symbols(void* const* addrs, int n) {
    if (!addrs || n <= 0) return nullptr;
    std::vector<std::string> lines;
    lines.reserve(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) {
        const auto a = reinterpret_cast<uintptr_t>(addrs[i]);
        uintptr_t base = 0;
        const char* name = nullptr;
        if (!(g_dyld && g_dyld->find_image_for_address(a, base, name))) {
            Dl_info di{};
            if (::dladdr(addrs[i], &di) && di.dli_fname) {
                name = di.dli_fname;
                base = reinterpret_cast<uintptr_t>(di.dli_fbase);
            }
        }
        const char* slash = name ? std::strrchr(name, '/') : nullptr;
        const char* shown = slash ? slash + 1 : (name ? name : "???");
        char line[256];
        std::snprintf(line, sizeof(line), "%-3d %-35s 0x%016lx %s + %lu", i, shown, static_cast<unsigned long>(a),
                      shown, static_cast<unsigned long>(name ? a - base : a));
        lines.emplace_back(line);
    }
    size_t total = static_cast<size_t>(n) * sizeof(char*);
    for (const auto& l : lines) total += l.size() + 1;
    auto** out = static_cast<char**>(std::malloc(total));
    if (!out) return nullptr;
    char* p = reinterpret_cast<char*>(out + n);
    for (int i = 0; i < n; ++i) {
        out[i] = p;
        std::memcpy(p, lines[static_cast<size_t>(i)].c_str(), lines[static_cast<size_t>(i)].size() + 1);
        p += lines[static_cast<size_t>(i)].size() + 1;
    }
    return out;
}

extern "C" void* darwin_dlopen(const char* path, int /*mode*/) {
    t_dl_error.clear();
    if (!g_dyld) {
        t_dl_error = "dlopen: no loader";
        return nullptr;
    }
    if (!path) return g_dyld->image_count() > 0 ? reinterpret_cast<void*>(1) : nullptr;
    if (auto* existing = g_dyld->find_loaded(path)) {
        // Matched by file name. Logged (the first 64): Unity's plugins all got the main image this way in 0.2.11, and
        // nothing in the log said so.
        static std::atomic<uint32_t> s_logged{0};
        if (s_logged.fetch_add(1, std::memory_order_relaxed) < 64) {
            MLR_LOGI(kTag, "dlopen(%s) -> %p (an image of this file name is already loaded)", path,
                     static_cast<void*>(existing));
        }
        return existing;
    }
    if (g_dyld->is_host_provided_dylib(path)) {
        // Its exports are host shims (e.g. the offline Steam API): dlsym on the pseudo handle searches them.
        MLR_LOGI(kTag, "dlopen(%s) -> host-provided library (runtime shim)", path);
        return reinterpret_cast<void*>(1);
    }
    if (is_system_libc_dylib(path)) {
        // macOS's C library under one of its names (part of libSystem): its functions are the runtime's libSystem
        // shims. Songs of Conquest (Unity Mono, 0.1.95): Mono's dllmap opens /usr/lib/libc.dylib for P/Invokes to
        // "libc"; it failed ("Cannot open Mach-O file"), and Mono went on into its error path.
        MLR_LOGI(kTag, "dlopen(%s) -> the runtime's libSystem (dlsym searches its shims)", path);
        return reinterpret_cast<void*>(1);
    }
    if (!std::strchr(path, '/') && is_system_libc_dylib(("/usr/lib/" + std::string(path)).c_str())) {
        // A bare file name: dyld looks for it in DYLD_FALLBACK_LIBRARY_PATH, which ends in /usr/lib, where macOS has
        // these libraries. The Long Dark 2.56 (IL2CPP, 0.3.42 log 20261212_232301): [DllImport("libc")] in
        // ExternalProcess.RunCommand tried libc, libc.so, ... libc.dylib, all refused, so the game could not start its
        // WINTERMUTE build (DllNotFoundException).
        MLR_LOGI(kTag, "dlopen(%s) -> /usr/lib/%s: the runtime's libSystem (dlsym searches its shims)", path, path);
        return reinterpret_cast<void*>(1);
    }
    if (is_system_framework_binary(path)) {
        // A macOS framework by its install path: its functions are the runtime's framework shims. Saleblazers (Unity
        // IL2CPP, 0.2.20): [DllImport("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation")] failed
        // with DllNotFoundException and a type initializer after it. A symbol the runtime lacks stays NULL in dlsym.
        MLR_LOGI(kTag, "dlopen(%s) -> the runtime's framework shims (dlsym searches them)", path);
        return reinterpret_cast<void*>(1);
    }
    std::string err;
    auto* loaded = g_dyld->load_image(path, err);
    MLR_LOGI(kTag, "dlopen(%s) -> %p (%s)", path, static_cast<void*>(loaded), loaded ? "ok" : err.c_str());
    if (!loaded) t_dl_error = std::string("dlopen(") + path + "): " + err;
    return loaded;
}

extern "C" void* darwin_dlsym(void* handle, const char* symbol) {
    t_dl_error.clear();
    if (!g_dyld || !symbol) {
        t_dl_error = "dlsym: no loader or no symbol name";
        return nullptr;
    }
    note_controller_api(symbol);
    void* res = nullptr;
    // Darwin's special handles (<dlfcn.h>): RTLD_NEXT -1, RTLD_DEFAULT -2, RTLD_SELF -3, RTLD_MAIN_ONLY -5. Up to
    // 0.2.69 only RTLD_DEFAULT was known and the others were taken for a loaded image: Civilization VI 1.4.6 wraps
    // realpath() and calls dlsym(RTLD_NEXT, "realpath") from its main (Civ6_Exe_Child +0x399558), SIGSEGV at 0x7.
    constexpr intptr_t kRtldNext = -1, kRtldSelf = -3, kRtldMainOnly = -5;
    const auto special = reinterpret_cast<intptr_t>(handle);
    if (special == kRtldNext || special == kRtldSelf || special == kRtldMainOnly) {
        // Search order as dyld's: the main executable, then the other images in load order (here dependencies are
        // loaded before the image that needs them, so the executable is moved to the front), then the libraries the
        // runtime provides itself (libSystem and the frameworks: their shims).
        std::vector<loader::LoadedImage*> order;
        for (uint32_t i = 0; i < g_dyld->image_count(); ++i) {
            loader::LoadedImage* img = g_dyld->find_loaded(g_dyld->image_name(i));
            if (!img || std::find(order.begin(), order.end(), img) != order.end()) continue;
            if (img->parsed.header.filetype == macho::kMhExecute) {
                order.insert(order.begin(), img);
            } else {
                order.push_back(img);
            }
        }
        const auto caller_pc = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
        uintptr_t caller_base = 0;
        const char* caller_name = nullptr;
        loader::LoadedImage* caller = g_dyld->find_image_for_address(caller_pc, caller_base, caller_name) && caller_name
                                          ? g_dyld->find_loaded(caller_name)
                                          : nullptr;
        size_t first = 0;
        size_t last = order.size();
        if (special == kRtldMainOnly) {
            last = (!order.empty() && order.front()->parsed.header.filetype == macho::kMhExecute) ? 1 : 0;
        } else if (caller) {
            // RTLD_NEXT: the images after the caller's; RTLD_SELF: the caller's and those after it. A caller outside
            // every image (the runtime itself) searches them all.
            const auto it = std::find(order.begin(), order.end(), caller);
            if (it != order.end()) first = static_cast<size_t>(it - order.begin()) + (special == kRtldNext ? 1 : 0);
        }
        for (size_t i = first; i < last && !res; ++i) res = g_dyld->lookup_symbol(order[i], symbol);
        if (!res && special != kRtldMainOnly) {
            res = g_dyld->resolver().resolve("", std::string("_") + symbol, true);
            if (!res) res = g_dyld->resolver().resolve("", symbol, true);
        }
        MLR_LOGI(kTag, "dlsym(%s, '%s') from %s+0x%lx -> %p",
                 special == kRtldNext ? "RTLD_NEXT" : special == kRtldSelf ? "RTLD_SELF" : "RTLD_MAIN_ONLY", symbol,
                 caller_name ? caller_name : "?", static_cast<unsigned long>(caller_pc - caller_base), res);
        if (!res) t_dl_error = std::string("dlsym(") + symbol + "): symbol not found";
        return eos_login::wrap(symbol, res);
    }
    if (handle == reinterpret_cast<void*>(1) || handle == reinterpret_cast<void*>(-2) /* RTLD_DEFAULT */) {
        for (uint32_t i = 0; i < g_dyld->image_count(); ++i) {
            if (auto* img = g_dyld->find_loaded(g_dyld->image_name(i))) {
                if (void* sym = g_dyld->lookup_symbol(img, symbol)) {
                    res = sym;
                    break;
                }
            }
        }
        if (!res) {
            // Darwin's dlsym prefixes the C name with '_': that form first, so a found symbol leaves no
            // "Weak import unresolved" line behind (pthread_setname_np, MTLCreateSystemDefaultDevice ...).
            // Always prefixed, also for a C name that itself starts with '_' (dlsym("_availability_version_check")
            // is the symbol __availability_version_check); the bare form stays as a fallback for registrations
            // made under the C name.
            res = g_dyld->resolver().resolve("", std::string("_") + symbol, true);
            if (!res) res = g_dyld->resolver().resolve("", symbol, true);
            // Steam DRM-free: a Steam API function the offline shim lacks answers 0 instead of being missing.
            if (!res) res = machlator::frameworks::steam_offline_stub(symbol);
        }
    } else {
        auto* img = static_cast<loader::LoadedImage*>(handle);
        if (img && !g_dlsym_overrides.empty()) {
            const std::string& p = img->parsed.path;
            const size_t slash = p.rfind('/');
            const char* base = p.c_str() + (slash == std::string::npos ? 0 : slash + 1);
            for (const auto& ov : g_dlsym_overrides) {
                if (!ov.fn || ov.image_basename != base) continue;
                res = ov.fn(symbol[0] == '_' ? symbol + 1 : symbol);
                if (!res) {
                    MLR_LOGW(kTag, "dlsym('%s'): not in the offline stand-in for %s", symbol,
                             ov.image_basename.c_str());
                    t_dl_error = std::string("dlsym(") + symbol + "): symbol not found";
                    return nullptr;
                }
                MLR_LOGI(kTag, "dlsym(handle=%p, '%s') -> %p (offline stand-in for %s)", handle, symbol, res,
                         ov.image_basename.c_str());
                return res;
            }
        }
        res = g_dyld->lookup_symbol(img, symbol);
        if (img && !g_dlsym_hooks.empty()) {
            const std::string& p = img->parsed.path;
            const size_t slash = p.rfind('/');
            const char* base = p.c_str() + (slash == std::string::npos ? 0 : slash + 1);
            for (const auto& h : g_dlsym_hooks) {
                if (!h.fn || h.image_basename != base) continue;
                void* const through = h.fn(symbol[0] == '_' ? symbol + 1 : symbol, res);
                if (through != res) {
                    MLR_LOGI(kTag, "dlsym(handle=%p, '%s') -> %p (the runtime's function in front of %s's own %p)", handle,
                             symbol, through, h.image_basename.c_str(), res);
                    return through;
                }
                break;
            }
        }
    }
    res = eos_login::wrap(symbol, res);
    MLR_LOGI(kTag, "dlsym(handle=%p, '%s') -> %p", handle, symbol, res);
    if (!res) t_dl_error = std::string("dlsym(") + symbol + "): symbol not found";
    return res;
}

extern "C" int darwin_dlclose(void* handle) {
    t_dl_error.clear();
    // Images stay mapped; a close is worth a line because the game closes a library it has just rejected.
    MLR_LOGI(kTag, "dlclose(handle=%p): ignored, the image stays loaded", handle);
    return 0;
}

extern "C" const char* darwin_dlerror() {
    if (t_dl_error.empty()) return nullptr;
    t_dl_error_out.swap(t_dl_error);
    t_dl_error.clear();
    return t_dl_error_out.c_str();
}

extern "C" int darwin_dladdr(const void* /*addr*/, void* /*info*/) {
    return 0;
}

namespace {

struct DarwinKevent {  // struct kevent (arm64)
    uintptr_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    intptr_t data;
    void* udata;
};
static_assert(sizeof(DarwinKevent) == 32);

struct DarwinKevent64 {  // struct kevent64_s
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    int64_t data;
    uint64_t udata;
    uint64_t ext[2];
};
static_assert(sizeof(DarwinKevent64) == 48);

// --- kqueue: EVFILT_TIMER, EVFILT_READ / WRITE (poll) and EVFILT_USER are served, other filters never deliver events ------------------------------------------
// The game's frame-generation present thread (vm 0x103a96518) paces its two event signals with a one-shot timer:
// kevent64(change {ident 0, EVFILT_TIMER, EV_ADD|EV_ENABLE|EV_ONESHOT, NOTE_ABSOLUTE|NOTE_LEEWAY|NOTE_CRITICAL|
// NOTE_MACHTIME, data = mach_absolute_time() + ~half a frame}, 1 event, timeout 100 ms) at 0x103a96be4. Until 0.1.221
// kevent returned 0 at once (no pacing at all); 0.1.222 slept the whole 100 ms timeout, which held the game's frame
// generation to ~10 presents a second (log 210440). The timers live per kqueue descriptor in this file; the epoll
// descriptor from kqueue() is only the handle.

// sys/event.h
constexpr int16_t kEvfiltTimer = -7;
constexpr uint16_t kEvAdd = 0x1;
constexpr uint16_t kEvDelete = 0x2;
constexpr uint16_t kEvEnable = 0x4;
constexpr uint16_t kEvDisable = 0x8;
constexpr uint16_t kEvOneshot = 0x10;
constexpr uint16_t kEvReceipt = 0x40;
constexpr uint16_t kEvDispatch = 0x80;
constexpr uint16_t kEvError = 0x4000;
constexpr uint32_t kNoteSeconds = 0x1;
constexpr uint32_t kNoteUseconds = 0x2;
constexpr uint32_t kNoteNseconds = 0x4;
constexpr uint32_t kNoteAbsolute = 0x8;
constexpr uint32_t kNoteMachContinuousTime = 0x80;
constexpr uint32_t kNoteMachtime = 0x100;
constexpr unsigned kDarwinKeventFlagImmediate = 0x1;  // KEVENT_FLAG_IMMEDIATE: poll, never wait

// A change or an event in the wider of the two layouts.
struct Kev {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    int64_t data;
    uint64_t udata;
    uint64_t ext[2];
};

Kev from_darwin(const DarwinKevent& k) {
    return Kev{k.ident, k.filter, k.flags, k.fflags, k.data, reinterpret_cast<uint64_t>(k.udata), {0, 0}};
}
Kev from_darwin(const DarwinKevent64& k) {
    return Kev{k.ident, k.filter, k.flags, k.fflags, k.data, k.udata, {k.ext[0], k.ext[1]}};
}
void to_darwin(const Kev& k, DarwinKevent& out) {
    out = DarwinKevent{static_cast<uintptr_t>(k.ident), k.filter, k.flags, k.fflags, static_cast<intptr_t>(k.data),
                       reinterpret_cast<void*>(static_cast<uintptr_t>(k.udata))};
}
void to_darwin(const Kev& k, DarwinKevent64& out) {
    out = DarwinKevent64{k.ident, k.filter, k.flags, k.fflags, k.data, k.udata, {k.ext[0], k.ext[1]}};
}

struct KqTimer {
    Kev kev;           // as registered
    clockid_t clock;   // the clock `deadline` counts on
    int64_t deadline;  // ns on `clock`
    int64_t period;    // ns; 0 = fires once (EV_ONESHOT, an absolute deadline or a zero interval)
    bool enabled;
};

// EVFILT_READ / EVFILT_WRITE on a descriptor, EVFILT_USER (0.1.59). Palworld's WebSocketClient thread (Discord
// partner SDK, log 150915) registered EVFILT_READ on its socket and waited forever; with no event ever delivered the
// wait returned 0 at once and the thread spun at 99 % of a core while the connection was never served.
struct KqReg {
    Kev kev;              // as registered (udata, flags)
    bool enabled = true;
    bool user_fired = false;  // EVFILT_USER: NOTE_TRIGGER seen, not delivered yet
    int64_t quiet_until = 0;  // EV_CLEAR on a descriptor: level readiness is reported again only after this (ns)
};

struct KqState {
    std::mutex mtx;
    std::vector<KqTimer> timers;
    std::vector<KqReg> regs;
    int wake_fd = -1;  // eventfd: a trigger from another thread wakes a waiting poll()
    ~KqState() {
        if (wake_fd >= 0) ::close(wake_fd);
    }
};

std::mutex g_kq_mtx;
std::unordered_map<int, std::shared_ptr<KqState>> g_kq;

std::shared_ptr<KqState> kq_state(int kq) {
    std::lock_guard lock(g_kq_mtx);
    auto& s = g_kq[kq];
    if (!s) s = std::make_shared<KqState>();
    return s;
}

int64_t clock_ns(clockid_t c) {
    timespec ts{};
    clock_gettime(c, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

int64_t saturating_mul(int64_t a, int64_t b) {
    int64_t r = 0;
    return __builtin_mul_overflow(a, b, &r) ? INT64_MAX : r;
}

int64_t saturating_add(int64_t a, int64_t b) {
    int64_t r = 0;
    return __builtin_add_overflow(a, b, &r) ? INT64_MAX : r;
}

// Applies one EVFILT_TIMER change; returns 0 or a Darwin errno.
int apply_timer_change(KqState& st, const Kev& c) {
    auto it = std::find_if(st.timers.begin(), st.timers.end(),
                           [&](const KqTimer& t) { return t.kev.ident == c.ident; });
    if (c.flags & kEvDelete) {
        if (it == st.timers.end()) return kDarwinENOENT;
        st.timers.erase(it);
        return 0;
    }
    if (!(c.flags & kEvAdd)) {
        if (it == st.timers.end()) return kDarwinENOENT;
        if (c.flags & kEvEnable) it->enabled = true;
        if (c.flags & kEvDisable) it->enabled = false;
        return 0;
    }
    const uint32_t units = c.fflags & (kNoteSeconds | kNoteUseconds | kNoteNseconds | kNoteMachtime);
    if (c.data < 0 || (units & (units - 1)) != 0) return kDarwinEINVAL;  // xnu: one unit at most
    // mach_absolute_time() counts CLOCK_MONOTONIC nanoseconds here (timebase 1/1), so NOTE_MACHTIME is ns too.
    const int64_t unit_ns = (units == kNoteSeconds) ? 1000000000LL : (units == kNoteUseconds) ? 1000LL
                            : (units == kNoteNseconds || units == kNoteMachtime) ? 1LL : 1000000LL;  // ms by default
    const int64_t span = saturating_mul(c.data, unit_ns);
    KqTimer t{};
    t.kev = c;
    t.enabled = !(c.flags & kEvDisable);
    if (c.fflags & kNoteAbsolute) {
        // A mach-time deadline is on mach_absolute_time (or mach_continuous_time); any other unit is calendar time.
        t.clock = (units == kNoteMachtime) ? ((c.fflags & kNoteMachContinuousTime) ? CLOCK_BOOTTIME : CLOCK_MONOTONIC)
                                           : CLOCK_REALTIME;
        t.deadline = span;
        t.period = 0;
    } else {
        t.clock = (c.fflags & kNoteMachContinuousTime) ? CLOCK_BOOTTIME : CLOCK_MONOTONIC;
        t.deadline = saturating_add(clock_ns(t.clock), span);
        t.period = (c.flags & kEvOneshot) ? 0 : span;
    }
    if (it != st.timers.end()) {
        *it = t;
    } else {
        st.timers.push_back(t);
    }
    return 0;
}

// Moves the timers that are due into `out` (at most `max`): one-shot timers are removed, periodic ones advance and
// report how many intervals passed in `data`, as xnu does.
int collect_fired_timers(KqState& st, Kev* out, int max) {
    int n = 0;
    for (size_t i = 0; i < st.timers.size() && n < max;) {
        KqTimer& t = st.timers[i];
        const int64_t now = clock_ns(t.clock);
        if (!t.enabled || t.deadline > now) {
            ++i;
            continue;
        }
        Kev ev = t.kev;
        ev.fflags = 0;
        ev.data = 1;
        if (t.period > 0) {
            const int64_t passed = 1 + (now - t.deadline) / t.period;
            ev.data = passed;
            t.deadline = saturating_add(t.deadline, saturating_mul(passed, t.period));
        }
        out[n++] = ev;
        if (t.period == 0) {
            st.timers.erase(st.timers.begin() + static_cast<std::ptrdiff_t>(i));
            continue;
        }
        if (t.kev.flags & kEvDispatch) t.enabled = false;
        ++i;
    }
    return n;
}

// Nanoseconds until the earliest enabled timer is due (0 = due now), or -1 when there is none.
int64_t next_timer_in(const KqState& st) {
    int64_t best = -1;
    for (const KqTimer& t : st.timers) {
        if (!t.enabled) continue;
        const int64_t in = std::max<int64_t>(0, t.deadline - clock_ns(t.clock));
        if (best < 0 || in < best) best = in;
    }
    return best;
}

constexpr int16_t kEvfiltRead = -1;
constexpr int16_t kEvfiltWrite = -2;
constexpr int16_t kEvfiltUser = -10;
constexpr uint16_t kEvClear = 0x20;
constexpr uint16_t kEvEof = 0x8000;
constexpr uint32_t kNoteTrigger = 0x01000000;
constexpr uint32_t kNoteFfctrlMask = 0xc0000000;
constexpr uint32_t kNoteFfAnd = 0x40000000;
constexpr uint32_t kNoteFfOr = 0x80000000;
constexpr uint32_t kNoteFfCopy = 0xc0000000;
constexpr uint32_t kNoteFflagsMask = 0x00ffffff;
// EV_CLEAR (edge-triggered) is served as level readiness reported at most once per this interval while it lasts:
// poll() has no edges, and a socket that stays writable must not spin its owner.
constexpr int64_t kClearRequietNs = 10'000'000;

bool served_filter(int16_t f) { return f == kEvfiltRead || f == kEvfiltWrite || f == kEvfiltUser; }

void kq_wake(KqState& st) {
    if (st.wake_fd < 0) return;
    const uint64_t one = 1;
    (void)!::write(st.wake_fd, &one, sizeof(one));
}

// Applies one EVFILT_READ / EVFILT_WRITE / EVFILT_USER change; returns 0 or a Darwin errno.
int apply_reg_change(KqState& st, const Kev& c) {
    auto it = std::find_if(st.regs.begin(), st.regs.end(),
                           [&](const KqReg& r) { return r.kev.ident == c.ident && r.kev.filter == c.filter; });
    if (c.filter != kEvfiltUser && (c.flags & kEvAdd)) {
        // xnu checks the descriptor: EBADF for a closed one.
        if (::fcntl(static_cast<int>(c.ident), F_GETFD) < 0) return kDarwinEBADF;
    }
    if (c.flags & kEvDelete) {
        if (it == st.regs.end()) return kDarwinENOENT;
        st.regs.erase(it);
        return 0;
    }
    if (it == st.regs.end()) {
        if (!(c.flags & kEvAdd)) return kDarwinENOENT;
        KqReg r;
        r.kev = c;
        r.kev.fflags = c.filter == kEvfiltUser ? (c.fflags & kNoteFflagsMask) : c.fflags;
        st.regs.push_back(r);
        it = st.regs.end() - 1;
    } else if (c.flags & kEvAdd) {
        it->kev.flags = c.flags;
        it->kev.udata = c.udata;
        it->kev.data = c.data;
    }
    if (c.flags & kEvEnable) it->enabled = true;
    if (c.flags & kEvDisable) it->enabled = false;
    if ((c.flags & kEvAdd) && !(c.flags & kEvDisable)) it->enabled = true;
    if (c.filter == kEvfiltUser) {
        const uint32_t ff = c.fflags & kNoteFflagsMask;
        switch (c.fflags & kNoteFfctrlMask) {
            case kNoteFfAnd: it->kev.fflags &= ff; break;
            case kNoteFfOr: it->kev.fflags |= ff; break;
            case kNoteFfCopy: it->kev.fflags = ff; break;
            default: break;
        }
        if (c.fflags & kNoteTrigger) {
            it->user_fired = true;
            kq_wake(st);
        }
    }
    it->quiet_until = 0;
    return 0;
}

// Delivers a registration's event into `out`; applies EV_ONESHOT / EV_DISPATCH / EV_CLEAR. Returns false when the
// registration was removed (one-shot), so the caller does not advance.
bool deliver_reg(KqState& st, size_t i, Kev ev, std::vector<Kev>& out, int64_t now) {
    KqReg& r = st.regs[i];
    ev.flags = static_cast<uint16_t>(ev.flags & ~(kEvAdd | kEvEnable | kEvDisable | kEvDelete | kEvReceipt));
    out.push_back(ev);
    if (r.kev.filter == kEvfiltUser) r.user_fired = false;
    if (r.kev.flags & kEvOneshot) {
        st.regs.erase(st.regs.begin() + static_cast<std::ptrdiff_t>(i));
        return false;
    }
    if (r.kev.flags & kEvDispatch) r.enabled = false;
    if (r.kev.flags & kEvClear) r.quiet_until = now + kClearRequietNs;
    return true;
}

// Collects ready EVFILT_USER events and polls the descriptors of READ / WRITE registrations (wait_ms: poll timeout,
// 0 = look only). Called without st.mtx held while polling; `st` is locked around the bookkeeping.
int collect_ready_regs(KqState& st, std::unique_lock<std::mutex>& lock, std::vector<Kev>& out, int room, int wait_ms) {
    int added = 0;
    const int64_t now0 = clock_ns(CLOCK_MONOTONIC);
    for (size_t i = 0; i < st.regs.size() && added < room;) {
        KqReg& r = st.regs[i];
        if (r.kev.filter == kEvfiltUser && r.enabled && r.user_fired) {
            Kev ev = r.kev;
            ev.data = 0;
            const bool kept = deliver_reg(st, i, ev, out, now0);
            ++added;
            if (kept) ++i;
            continue;
        }
        ++i;
    }
    if (added > 0) wait_ms = 0;
    std::vector<pollfd> pfds;
    std::vector<std::pair<uint64_t, int16_t>> keys;
    for (const KqReg& r : st.regs) {
        if (!r.enabled || r.kev.filter == kEvfiltUser) continue;
        if (r.quiet_until > now0) continue;
        const short want = r.kev.filter == kEvfiltRead ? POLLIN : POLLOUT;
        pfds.push_back(pollfd{static_cast<int>(r.kev.ident), want, 0});
        keys.emplace_back(r.kev.ident, r.kev.filter);
    }
    if (pfds.empty() && wait_ms == 0) return added;
    if (st.wake_fd < 0) st.wake_fd = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (st.wake_fd >= 0) pfds.push_back(pollfd{st.wake_fd, POLLIN, 0});
    lock.unlock();
    const int pr = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), wait_ms);
    lock.lock();
    if (st.wake_fd >= 0 && !pfds.empty() && (pfds.back().revents & POLLIN)) {
        uint64_t drain = 0;
        (void)!::read(st.wake_fd, &drain, sizeof(drain));
    }
    if (pr <= 0) return added;
    const int64_t now = clock_ns(CLOCK_MONOTONIC);
    for (size_t k = 0; k < keys.size() && added < room; ++k) {
        const short rev = pfds[k].revents;
        if (rev == 0) continue;
        // The registration may have changed while the lock was released: look it up again.
        auto it = std::find_if(st.regs.begin(), st.regs.end(), [&](const KqReg& r) {
            return r.kev.ident == keys[k].first && r.kev.filter == keys[k].second;
        });
        if (it == st.regs.end() || !it->enabled) continue;
        Kev ev = it->kev;
        ev.fflags = 0;
        ev.data = 0;
        if (rev & POLLNVAL) {
            ev.flags = static_cast<uint16_t>(ev.flags | kEvError);
            ev.data = kDarwinEBADF;
        } else if (ev.filter == kEvfiltRead) {
            int avail = 0;
            if (::ioctl(pfds[k].fd, FIONREAD, &avail) == 0) ev.data = avail;
            if (rev & (POLLHUP | POLLRDHUP)) ev.flags = static_cast<uint16_t>(ev.flags | kEvEof);
            if ((rev & POLLERR) && !(rev & POLLIN)) ev.flags = static_cast<uint16_t>(ev.flags | kEvEof);
        } else {
            ev.data = 65536;  // room in the send buffer: not known exactly here
            if (rev & (POLLHUP | POLLERR)) ev.flags = static_cast<uint16_t>(ev.flags | kEvEof);
        }
        const bool kept = deliver_reg(st, static_cast<size_t>(it - st.regs.begin()), ev, out, now);
        (void)kept;
        ++added;
    }
    return added;
}

constexpr int kKeventLogCalls = 4;
std::atomic<int> g_kevent_calls_logged{0};
std::atomic<bool> g_kevent_forever_logged{false};
std::mutex g_kevent_filter_log_mtx;
std::vector<int16_t> g_kevent_filters_logged;

void log_kevent_call(const char* fn, int kq, int nchanges, int nevents, const DarwinTimespec* timeout,
                     unsigned flags, const Kev* first, const void* caller) {
    if (g_kevent_calls_logged.fetch_add(1, std::memory_order_relaxed) >= kKeventLogCalls) return;
    char tbuf[48];
    if (timeout) {
        std::snprintf(tbuf, sizeof(tbuf), "%lld.%09llds", static_cast<long long>(timeout->tv_sec),
                      static_cast<long long>(timeout->tv_nsec));
    } else {
        std::snprintf(tbuf, sizeof(tbuf), "NULL (forever)");
    }
    const Kev none{};
    const Kev& c = first ? *first : none;
    MLR_LOGI(kTag,
             "%s(kq=%d, nchanges=%d, nevents=%d, flags=0x%x, timeout=%s) first change ident=0x%llx filter=%d "
             "flags=0x%x fflags=0x%x data=%lld caller=%p (first %d calls logged; EVFILT_TIMER, READ, WRITE and USER "
             "are served, other filters never deliver events)",
             fn, kq, nchanges, nevents, flags, tbuf, static_cast<unsigned long long>(c.ident), c.filter, c.flags,
             c.fflags, static_cast<long long>(c.data), caller, kKeventLogCalls);
}

void log_unserved_filter(const char* fn, const Kev& c, const void* caller) {
    {
        std::lock_guard lock(g_kevent_filter_log_mtx);
        if (std::find(g_kevent_filters_logged.begin(), g_kevent_filters_logged.end(), c.filter) !=
            g_kevent_filters_logged.end()) {
            return;
        }
        g_kevent_filters_logged.push_back(c.filter);
    }
    MLR_LOGW(kTag, "%s: filter %d is not implemented (ident=0x%llx flags=0x%x fflags=0x%x, caller=%p): accepted, its "
             "events are never delivered (logged once per filter)", fn, c.filter,
             static_cast<unsigned long long>(c.ident), c.flags, c.fflags, caller);
}

template <typename DarwinEv>
int kevent_common(const char* fn, int kq, const DarwinEv* changes, int nchanges, DarwinEv* events, int nevents,
                  unsigned flags, const DarwinTimespec* timeout, const void* caller) {
    if (nchanges < 0 || nevents < 0 || (nchanges > 0 && !changes) || (nevents > 0 && !events)) {
        *darwin_errno_ptr() = kDarwinEINVAL;
        return -1;
    }
    if (timeout && (timeout->tv_sec < 0 || timeout->tv_nsec < 0 || timeout->tv_nsec >= 1000000000LL)) {
        *darwin_errno_ptr() = kDarwinEINVAL;
        return -1;
    }
    std::vector<Kev> out;
    out.reserve(static_cast<size_t>(nevents));
    const std::shared_ptr<KqState> st = kq_state(kq);
    {
        std::lock_guard lock(st->mtx);
        for (int i = 0; i < nchanges; ++i) {
            const Kev c = from_darwin(changes[i]);
            if (i == 0) log_kevent_call(fn, kq, nchanges, nevents, timeout, flags, &c, caller);
            int err = 0;
            if (c.filter == kEvfiltTimer) {
                err = apply_timer_change(*st, c);
            } else if (served_filter(c.filter)) {
                err = apply_reg_change(*st, c);
            } else {
                log_unserved_filter(fn, c, caller);
            }
            // An error, or a receipt that was asked for, is reported as an EV_ERROR event while there is room;
            // without room the call fails with that errno (xnu).
            if (err != 0 || (c.flags & kEvReceipt)) {
                if (static_cast<int>(out.size()) < nevents) {
                    Kev e = c;
                    e.flags = static_cast<uint16_t>(e.flags | kEvError);
                    e.data = err;
                    out.push_back(e);
                } else if (err != 0) {
                    *darwin_errno_ptr() = err;
                    return -1;
                }
            }
        }
        if (nchanges == 0) log_kevent_call(fn, kq, nchanges, nevents, timeout, flags, nullptr, caller);
    }
    const bool may_wait = nevents > 0 && out.empty() && !(flags & kDarwinKeventFlagImmediate);
    const int64_t give_up_at =
        timeout ? saturating_add(clock_ns(CLOCK_MONOTONIC),
                                 saturating_add(saturating_mul(timeout->tv_sec, 1000000000LL), timeout->tv_nsec))
                : INT64_MAX;
    for (;;) {
        int64_t next_in = -1;
        bool have_regs = false;
        {
            std::unique_lock lock(st->mtx);
            int room = nevents - static_cast<int>(out.size());
            if (room > 0) {
                std::vector<Kev> fired(static_cast<size_t>(room));
                const int n = collect_fired_timers(*st, fired.data(), room);
                out.insert(out.end(), fired.begin(), fired.begin() + n);
                room -= n;
            }
            if (room > 0 && !st->regs.empty()) collect_ready_regs(*st, lock, out, room, 0);
            if (!out.empty() || !may_wait) break;
            next_in = next_timer_in(*st);
            have_regs = !st->regs.empty();
        }
        const int64_t now = clock_ns(CLOCK_MONOTONIC);
        if (next_in < 0 && !timeout && !have_regs) {
            // Darwin would block until an event arrives; with nothing armed that this file serves none ever will.
            // Kept as before (return at once) for kqueues that only hold unserved filters.
            if (!g_kevent_forever_logged.exchange(true, std::memory_order_relaxed)) {
                MLR_LOGW(kTag, "%s: wait without timeout and without a timer (Darwin blocks until an event) returns 0 "
                         "at once, caller=%p (logged once)", fn, caller);
            }
            break;
        }
        if (now >= give_up_at) break;
        int64_t wake_at = (next_in < 0) ? give_up_at : std::min(give_up_at, saturating_add(now, next_in));
        if (have_regs) {
            // Wait in poll() on the registered descriptors (and the trigger eventfd), at most 100 ms a slice so a
            // registration added from another thread or an EV_CLEAR quiet period is looked at again.
            const int64_t slice = std::min<int64_t>(wake_at - now, 100'000'000);
            const int wait_ms = static_cast<int>(std::max<int64_t>(1, (slice + 999'999) / 1'000'000));
            std::unique_lock lock(st->mtx);
            const int room = nevents - static_cast<int>(out.size());
            if (room > 0) collect_ready_regs(*st, lock, out, room, wait_ms);
            if (!out.empty()) break;
            continue;
        }
        const timespec ts{static_cast<time_t>(wake_at / 1000000000LL), static_cast<long>(wake_at % 1000000000LL)};
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr);  // EINTR: the loop looks again
    }
    for (size_t i = 0; i < out.size(); ++i) to_darwin(out[i], events[i]);
    return static_cast<int>(out.size());
}

}  // namespace

extern "C" int darwin_kqueue() {
    int fd = guest_fd_adopt(epoll_create1(EPOLL_CLOEXEC));  // the game's: its close() may close it
    if (fd < 0) {
        sync_darwin_errno_from_host();
        return fd;
    }
    // The descriptor number may be a closed kqueue's: start without its timers.
    std::lock_guard lock(g_kq_mtx);
    g_kq.erase(fd);
    return fd;
}

extern "C" int darwin_kevent(
    int kq,
    const void* changelist,
    int nchanges,
    void* eventlist,
    int nevents,
    const DarwinTimespec* timeout) {
    return kevent_common("kevent", kq, static_cast<const DarwinKevent*>(changelist), nchanges,
                         static_cast<DarwinKevent*>(eventlist), nevents, 0, timeout, __builtin_return_address(0));
}

extern "C" int darwin_kevent64(
    int kq,
    const void* changelist,
    int nchanges,
    void* eventlist,
    int nevents,
    unsigned int flags,
    const DarwinTimespec* timeout) {
    return kevent_common("kevent64", kq, static_cast<const DarwinKevent64*>(changelist), nchanges,
                         static_cast<DarwinKevent64*>(eventlist), nevents, flags, timeout,
                         __builtin_return_address(0));
}

extern "C" int darwin_getpwuid_r(
    uid_t uid,
    struct passwd* pwd,
    char* buf,
    size_t buflen,
    struct passwd** result) {
    if (result) *result = nullptr;
    if (!pwd || !buf || buflen < 64) return kDarwinERANGE;
    std::memset(pwd, 0, sizeof(*pwd));
    const char* name = "mobile";
    const char* home = "/tmp";
    const char* shell = "/bin/sh";
    std::snprintf(buf, buflen, "%s", name);
    pwd->pw_name = buf;
    size_t off = std::strlen(name) + 1;
    std::snprintf(buf + off, buflen - off, "%s", home);
    pwd->pw_dir = buf + off;
    off += std::strlen(home) + 1;
    if (off + 8 < buflen) {
        std::snprintf(buf + off, buflen - off, "%s", shell);
        pwd->pw_shell = buf + off;
    } else {
        pwd->pw_shell = pwd->pw_dir;
    }
    pwd->pw_uid = uid;
    pwd->pw_gid = uid;
    if (result) *result = pwd;
    return 0;
}

extern "C" const char* darwin_getlogin() {
    return "mobile";
}

}  // namespace machlator::darwin
