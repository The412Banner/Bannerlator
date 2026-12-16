// Mach host and task statistics: mach_host_self, host_statistics, task_info.
//
// Unreal Engine 4 reads them when it starts and then at every memory-stats call (FMacPlatformMemory::GetStats /
// GetConstants). Evidence: Lies of P 1.5.0 calls mach_host_self, host_statistics(flavor 2) and task_info(flavor 20)
// from its static initializers (log machlator_20261206_004928: without them the engine computed a size from
// uninitialised numbers, failed an 8 EiB mmap and aborted in its error path); Stray's port needed the same.
// Carried over from the Lies of P port (frameworks_lop.cpp), where it ran the game.
//
// Flavors are answered from /proc; one that is not implemented returns KERN_INVALID_ARGUMENT and is logged with
// its caller, never filled with made-up data.

#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "../core/logger.hpp"

namespace {

constexpr const char* kTag = "MLR_MACH";
constexpr int kKernSuccess = 0, kKernInvalidArgument = 4;

// /proc/meminfo in KiB.
bool read_meminfo(uint64_t& total_kib, uint64_t& avail_kib) {
    total_kib = avail_kib = 0;
    FILE* f = std::fopen("/proc/meminfo", "re");
    if (!f) return false;
    char line[128];
    while (std::fgets(line, sizeof(line), f)) {
        unsigned long long v = 0;
        if (std::sscanf(line, "MemTotal: %llu", &v) == 1) total_kib = v;
        else if (std::sscanf(line, "MemAvailable: %llu", &v) == 1) avail_kib = v;
    }
    std::fclose(f);
    return total_kib != 0;
}

bool read_self_rss(uint64_t& rss_bytes, uint64_t& peak_bytes, uint64_t& vsize_bytes) {
    rss_bytes = peak_bytes = vsize_bytes = 0;
    FILE* f = std::fopen("/proc/self/status", "re");
    if (!f) return false;
    char line[128];
    while (std::fgets(line, sizeof(line), f)) {
        unsigned long long v = 0;
        if (std::sscanf(line, "VmRSS: %llu", &v) == 1) rss_bytes = v * 1024;
        else if (std::sscanf(line, "VmHWM: %llu", &v) == 1) peak_bytes = v * 1024;
        else if (std::sscanf(line, "VmSize: %llu", &v) == 1) vsize_bytes = v * 1024;
    }
    std::fclose(f);
    return rss_bytes != 0;
}

}  // namespace

// A send right to the host port: any non-zero name; nothing here can be sent to it.
extern "C" uint32_t darwin_mach_host_self() { return 0x0b03; }

// host_statistics(host, flavor, info, *count). HOST_VM_INFO (2): struct vm_statistics, 15 natural_t (free_count,
// active_count, inactive_count, wire_count, ...), in pages. HOST_CPU_LOAD_INFO (3): 4 tick counters.
extern "C" int darwin_host_statistics(uint32_t, int flavor, uint32_t* info, uint32_t* count) {
    if (!info || !count) return kKernInvalidArgument;
    if (flavor == 2) {
        uint32_t st[15] = {};
        uint64_t total = 0, avail = 0;
        read_meminfo(total, avail);
        const uint64_t page_kib = std::max<uint64_t>(1, static_cast<uint64_t>(getpagesize()) / 1024);
        st[0] = static_cast<uint32_t>(avail / page_kib);                             // free_count
        st[1] = static_cast<uint32_t>((total > avail ? total - avail : 0) / page_kib);  // active_count
        const uint32_t n = std::min<uint32_t>(*count, 15);
        std::memcpy(info, st, n * 4);
        *count = n;
        return kKernSuccess;
    }
    if (flavor == 3) {
        const uint32_t n = std::min<uint32_t>(*count, 4);
        std::memset(info, 0, n * 4);
        *count = n;
        return kKernSuccess;
    }
    MLR_LOGW(kTag, "host_statistics(flavor %d) called from %p: not supported (KERN_INVALID_ARGUMENT)", flavor,
             __builtin_return_address(0));
    return kKernInvalidArgument;
}

// host_statistics64(host, flavor, info, *count). HOST_VM_INFO64 (4): struct vm_statistics64 (38 natural_t: free,
// active, inactive, wire as 32-bit page counts, then 64-bit counters); HOST_CPU_LOAD_INFO (3) as host_statistics.
extern "C" int darwin_host_statistics64(uint32_t host, int flavor, uint32_t* info, uint32_t* count) {
    if (!info || !count) return kKernInvalidArgument;
    if (flavor == 4) {
        uint32_t st[38] = {};
        uint64_t total = 0, avail = 0;
        read_meminfo(total, avail);
        const uint64_t page_kib = std::max<uint64_t>(1, static_cast<uint64_t>(getpagesize()) / 1024);
        st[0] = static_cast<uint32_t>(avail / page_kib);                                // free_count
        st[1] = static_cast<uint32_t>((total > avail ? total - avail : 0) / page_kib);  // active_count
        const uint32_t n = std::min<uint32_t>(*count, 38);
        std::memcpy(info, st, n * 4);
        *count = n;
        return kKernSuccess;
    }
    if (flavor == 3) return darwin_host_statistics(host, flavor, info, count);
    MLR_LOGW(kTag, "host_statistics64(flavor %d) called from %p: not supported (KERN_INVALID_ARGUMENT)", flavor,
             __builtin_return_address(0));
    return kKernInvalidArgument;
}

// --- Mach clocks: host_get_clock_service, clock_get_time, clock_sleep ----------------------------------------------
// SYSTEM_CLOCK (0, also REALTIME_CLOCK) counts since boot, CALENDAR_CLOCK (1) is the wall clock. A clock "port" here is
// kClockPortBase + id; mach_port_deallocate on it is accepted like on any port. mach_timespec_t is {unsigned tv_sec;
// int tv_nsec}. Mono reads SYSTEM_CLOCK through clock_get_time for its tick counts (Songs of Conquest, 0.1.95: called
// right after libmonobdwgc-2.0.dylib loaded, from mono_clock_init / mono_clock_get_time_ns).
struct DarwinMachTimespec {
    uint32_t tv_sec;
    int32_t tv_nsec;
};
static_assert(sizeof(DarwinMachTimespec) == 8);
namespace {
constexpr uint32_t kClockPortBase = 0x0c00;
constexpr int kSystemClock = 0, kCalendarClock = 1;
bool clock_of_port(uint32_t port, clockid_t* id) {
    if (port == kClockPortBase + kSystemClock) {
        *id = CLOCK_MONOTONIC;
        return true;
    }
    if (port == kClockPortBase + kCalendarClock) {
        *id = CLOCK_REALTIME;
        return true;
    }
    return false;
}
}  // namespace

extern "C" int darwin_host_get_clock_service(uint32_t, int clock_id, uint32_t* clock_serv) {
    if (!clock_serv) return kKernInvalidArgument;
    if (clock_id != kSystemClock && clock_id != kCalendarClock) {
        MLR_LOGW(kTag, "host_get_clock_service(clock %d) called from %p: no such clock (KERN_INVALID_ARGUMENT)",
                 clock_id, __builtin_return_address(0));
        return kKernInvalidArgument;
    }
    *clock_serv = kClockPortBase + static_cast<uint32_t>(clock_id);
    return kKernSuccess;
}

extern "C" int darwin_clock_get_time(uint32_t clock_serv, DarwinMachTimespec* out) {
    clockid_t id;
    if (!out || !clock_of_port(clock_serv, &id)) {
        MLR_LOGW(kTag, "clock_get_time(port 0x%x) called from %p: not a clock port (KERN_INVALID_ARGUMENT)", clock_serv,
                 __builtin_return_address(0));
        return kKernInvalidArgument;
    }
    timespec ts{};
    ::clock_gettime(id, &ts);
    out->tv_sec = static_cast<uint32_t>(ts.tv_sec);
    out->tv_nsec = static_cast<int32_t>(ts.tv_nsec);
    return kKernSuccess;
}

// clock_sleep(clock, sleep_type, sleep_time, *wakeup_time): TIME_ABSOLUTE 0 (until that time of the clock),
// TIME_RELATIVE 1. KERN_ABORTED (14) when a signal interrupts the sleep.
extern "C" int darwin_clock_sleep(uint32_t clock_serv, int sleep_type, DarwinMachTimespec sleep_time,
                                  DarwinMachTimespec* wakeup) {
    clockid_t id;
    if (!clock_of_port(clock_serv, &id) || (sleep_type != 0 && sleep_type != 1) || sleep_time.tv_nsec < 0 ||
        sleep_time.tv_nsec >= 1000000000) {
        return kKernInvalidArgument;
    }
    timespec t{static_cast<time_t>(sleep_time.tv_sec), sleep_time.tv_nsec};
    const int r = ::clock_nanosleep(id, sleep_type == 0 ? TIMER_ABSTIME : 0, &t, nullptr);
    if (wakeup) {
        timespec now{};
        ::clock_gettime(id, &now);
        wakeup->tv_sec = static_cast<uint32_t>(now.tv_sec);
        wakeup->tv_nsec = static_cast<int32_t>(now.tv_nsec);
    }
    return r == 0 ? kKernSuccess : (r == EINTR ? 14 : kKernInvalidArgument);
}

// task_for_pid(target, pid, *task): this process's own task port; any other process is refused, as for an app without
// the debugger entitlement on macOS (KERN_FAILURE).
extern "C" int darwin_task_for_pid(uint32_t, int pid, uint32_t* task, uint32_t self_task) {
    if (!task) return kKernInvalidArgument;
    if (pid == getpid()) {
        *task = self_task;
        return kKernSuccess;
    }
    MLR_LOGI(kTag, "task_for_pid(%d) called from %p: another process (KERN_FAILURE)", pid, __builtin_return_address(0));
    return 5;
}

// task_info(task, flavor, info, *count), for this process.
extern "C" int darwin_task_info(uint32_t, int flavor, uint32_t* info, uint32_t* count) {
    if (!info || !count) return kKernInvalidArgument;
    uint64_t rss = 0, peak = 0, vsize = 0;
    read_self_rss(rss, peak, vsize);
    rusage ru{};
    ::getrusage(RUSAGE_SELF, &ru);
    auto put = [&](const void* src, size_t bytes, uint32_t natural_count) {
        const uint32_t n = std::min<uint32_t>(*count, natural_count);
        std::memset(info, 0, n * 4);
        std::memcpy(info, src, std::min<size_t>(bytes, n * 4));
        *count = n;
    };
    if (flavor == 20) {  // MACH_TASK_BASIC_INFO
        struct {
            uint64_t virtual_size, resident_size, resident_size_max;
            int32_t user_sec, user_usec, sys_sec, sys_usec;
            int32_t policy, suspend_count;
        } bi{vsize, rss, peak, static_cast<int32_t>(ru.ru_utime.tv_sec), static_cast<int32_t>(ru.ru_utime.tv_usec),
             static_cast<int32_t>(ru.ru_stime.tv_sec), static_cast<int32_t>(ru.ru_stime.tv_usec), 1, 0};
        static_assert(sizeof(bi) == 48);
        put(&bi, sizeof(bi), 12);
        return kKernSuccess;
    }
    if (flavor == 5 || flavor == 18) {  // TASK_BASIC_INFO_64, TASK_BASIC_INFO_64_2 (what arm64 code asks for); packed 4
#pragma pack(push, 4)
        struct {
            int32_t suspend_count;
            uint64_t virtual_size, resident_size;
            int32_t user_sec, user_usec, sys_sec, sys_usec;
            int32_t policy;
        } bi{0, vsize, rss, static_cast<int32_t>(ru.ru_utime.tv_sec), static_cast<int32_t>(ru.ru_utime.tv_usec),
             static_cast<int32_t>(ru.ru_stime.tv_sec), static_cast<int32_t>(ru.ru_stime.tv_usec), 1};
#pragma pack(pop)
        static_assert(sizeof(bi) == 40);
        put(&bi, sizeof(bi), 10);
        return kKernSuccess;
    }
    if (flavor == 22) {  // TASK_VM_INFO: virtual_size @0, page_size @12, resident @16, peak @24, phys_footprint @144
        uint8_t vi[93 * 4] = {};
        const uint32_t page = static_cast<uint32_t>(getpagesize());
        std::memcpy(vi + 0, &vsize, 8);
        std::memcpy(vi + 12, &page, 4);
        std::memcpy(vi + 16, &rss, 8);
        std::memcpy(vi + 24, &peak, 8);
        std::memcpy(vi + 48, &rss, 8);   // internal
        std::memcpy(vi + 56, &peak, 8);  // internal_peak
        std::memcpy(vi + 144, &rss, 8);  // phys_footprint
        put(vi, sizeof(vi), 93);
        return kKernSuccess;
    }
    if (flavor == 3) {  // TASK_THREAD_TIMES_INFO: user_time, system_time of live threads
        int32_t tt[4] = {static_cast<int32_t>(ru.ru_utime.tv_sec), static_cast<int32_t>(ru.ru_utime.tv_usec),
                         static_cast<int32_t>(ru.ru_stime.tv_sec), static_cast<int32_t>(ru.ru_stime.tv_usec)};
        put(tt, sizeof(tt), 4);
        return kKernSuccess;
    }
    MLR_LOGW(kTag, "task_info(flavor %d) called from %p: not supported (KERN_INVALID_ARGUMENT)", flavor,
             __builtin_return_address(0));
    return kKernInvalidArgument;
}
