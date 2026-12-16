#include "mali_counters.hpp"

#include <fcntl.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../../core/logger.hpp"

namespace machlator::gfx::vk::mali {
namespace {

constexpr const char* kTag = "MLR_MALI";

// ---- kbase uapi (r44p1: mali_kbase_ioctl.h, mali_kbase_csf_ioctl.h, mali_kbase_hwcnt_reader.h).
constexpr unsigned kKbaseType = 0x80;
struct VersionCheck {
    uint16_t major, minor;
};
struct SetFlags {
    uint32_t create_flags;
};
struct GetGpuProps {
    uint64_t buffer;
    uint32_t size;
    uint32_t flags;
};
struct HwcntReaderSetup {
    uint32_t buffer_count, fe_bm, shader_bm, tiler_bm, mmu_l2_bm;
};
union TimeInfo {
    struct {
        uint32_t request_flags;
        uint32_t paddings[7];
    } in;
    struct {
        uint64_t sec;
        uint32_t nsec;
        uint32_t padding;
        uint64_t timestamp;
        uint64_t cycle_counter;
    } out;
};
// KBASE_IOCTL_VERSION_CHECK on a CSF driver (number 52; a job-manager driver has it at 0 and refuses 52).
constexpr unsigned long kIocVersionCheckCsf = _IOWR(kKbaseType, 52, VersionCheck);
constexpr unsigned long kIocSetFlags = _IOW(kKbaseType, 1, SetFlags);
constexpr unsigned long kIocGetGpuProps = _IOW(kKbaseType, 3, GetGpuProps);
constexpr unsigned long kIocHwcntReaderSetup = _IOW(kKbaseType, 8, HwcntReaderSetup);
constexpr unsigned long kIocTimeInfo = _IOWR(kKbaseType, 50, TimeInfo);
constexpr uint32_t kTimeMonotonic = 1u << 0;
constexpr uint32_t kTimeCycles = 1u << 2;
constexpr uint32_t kGpuPropFreqKhzMax = 6;  // KBASE_GPUPROP_GPU_FREQ_KHZ_MAX
constexpr uint32_t kGpuPropProductId = 1;   // KBASE_GPUPROP_PRODUCT_ID

constexpr unsigned kReaderType = 0xBE;
struct ReaderMeta {
    uint64_t timestamp;
    uint32_t event_id, buffer_idx;
    uint64_t cycles_top, cycles_shader_cores;
};
constexpr unsigned long kRdGetHwver = _IOR(kReaderType, 0x00, uint32_t);
constexpr unsigned long kRdGetBufferSize = _IOR(kReaderType, 0x01, uint32_t);
constexpr unsigned long kRdDump = _IOW(kReaderType, 0x10, uint32_t);
constexpr unsigned long kRdGetBuffer = _IOR(kReaderType, 0x20, ReaderMeta);
constexpr unsigned long kRdPutBuffer = _IOW(kReaderType, 0x21, ReaderMeta);
constexpr uint32_t kBuffers = 4;
// Front-end block, v5 counter layout: 4 header words, then the counters; index 4 = GPU active cycles on CSF GPUs.
constexpr uint32_t kFeGpuActive = 4;

std::mutex g_mtx;
Totals g_tot;        // guarded by g_mtx
bool g_have = false; // guarded by g_mtx: at least two samples
std::atomic<bool> g_started{false};

struct Dev {
    int fd = -1, rfd = -1;
    uint8_t* map = nullptr;
    uint32_t buf_size = 0;
    uint32_t max_mhz = 0;
};

void close_dev(Dev& d) {
    if (d.map) munmap(d.map, static_cast<size_t>(d.buf_size) * kBuffers);
    if (d.rfd >= 0) close(d.rfd);
    if (d.fd >= 0) close(d.fd);
    d = Dev{};
}

// GPU properties: (key = id << 2 | size code 0..3 for 1/2/4/8 bytes, value) pairs.
void read_props(int fd, uint32_t& max_khz, uint32_t& product) {
    GetGpuProps gp{0, 0, 0};
    const int need = ioctl(fd, kIocGetGpuProps, &gp);
    if (need <= 0 || need > 65536) return;
    std::vector<uint8_t> buf(static_cast<size_t>(need));
    gp.buffer = reinterpret_cast<uintptr_t>(buf.data());
    gp.size = static_cast<uint32_t>(need);
    const int got = ioctl(fd, kIocGetGpuProps, &gp);
    for (int off = 0; off + 4 <= got;) {
        uint32_t key;
        std::memcpy(&key, buf.data() + off, 4);
        off += 4;
        const int size = 1 << (key & 3u);
        if (off + size > got) break;
        uint64_t v = 0;
        std::memcpy(&v, buf.data() + off, static_cast<size_t>(size));
        off += size;
        if ((key >> 2) == kGpuPropFreqKhzMax) max_khz = static_cast<uint32_t>(v);
        if ((key >> 2) == kGpuPropProductId) product = static_cast<uint32_t>(v);
    }
}

// Clock from the GPU cycle counter over 2 ms; 0 when the reading is not trustworthy (GPU idle / powered down).
uint32_t read_clock_mhz(int fd, uint32_t max_mhz) {
    TimeInfo a{}, b{};
    a.in.request_flags = b.in.request_flags = kTimeMonotonic | kTimeCycles;
    if (ioctl(fd, kIocTimeInfo, &a) != 0) return 0;
    usleep(2000);
    if (ioctl(fd, kIocTimeInfo, &b) != 0) return 0;
    const double dt_ns = static_cast<double>(b.out.sec - a.out.sec) * 1e9 +
                         (static_cast<double>(b.out.nsec) - static_cast<double>(a.out.nsec));
    if (dt_ns <= 0 || b.out.cycle_counter <= a.out.cycle_counter) return 0;
    const double mhz = static_cast<double>(b.out.cycle_counter - a.out.cycle_counter) / dt_ns * 1000.0;
    return mhz >= 50.0 && mhz <= max_mhz * 1.05 ? static_cast<uint32_t>(mhz + 0.5) : 0;
}

bool open_dev(Dev& d, const char*& why) {
    d.fd = open("/dev/mali0", O_RDWR | O_CLOEXEC);
    if (d.fd < 0) {
        why = "/dev/mali0 cannot be opened";
        return false;
    }
    VersionCheck vc{1, 20};
    if (ioctl(d.fd, kIocVersionCheckCsf, &vc) != 0) {
        why = "not a CSF kbase driver (job-manager Mali: counters left alone, they rebooted old MediaTek kernels)";
        return false;
    }
    SetFlags sf{0};
    if (ioctl(d.fd, kIocSetFlags, &sf) != 0) {
        why = "KBASE_IOCTL_SET_FLAGS refused";
        return false;
    }
    uint32_t max_khz = 0, product = 0;
    read_props(d.fd, max_khz, product);
    d.max_mhz = max_khz / 1000u;
    if (d.max_mhz == 0) {
        why = "no GPU_FREQ_KHZ_MAX property";
        return false;
    }
    // Every counter of every block (front-end, shader cores, tiler, memory system); front-end only if that is refused.
    HwcntReaderSetup rs{kBuffers, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
    d.rfd = ioctl(d.fd, kIocHwcntReaderSetup, &rs);
    if (d.rfd < 0) {
        HwcntReaderSetup fe{kBuffers, 0xFFFFFFFFu, 0, 0, 0};
        d.rfd = ioctl(d.fd, kIocHwcntReaderSetup, &fe);
    }
    if (d.rfd < 0) {
        why = "hardware counter reader refused";
        return false;
    }
    uint32_t hwver = 0;
    if (ioctl(d.rfd, kRdGetHwver, &hwver) != 0 || hwver != 5) {
        why = "counter layout is not v5";
        return false;
    }
    if (ioctl(d.rfd, kRdGetBufferSize, &d.buf_size) != 0 || d.buf_size < 64u * 4u) {
        why = "counter buffer too small";
        return false;
    }
    void* m = mmap(nullptr, static_cast<size_t>(d.buf_size) * kBuffers, PROT_READ, MAP_PRIVATE, d.rfd, 0);
    if (m == MAP_FAILED) {
        why = "counter buffer mmap failed";
        return false;
    }
    d.map = static_cast<uint8_t*>(m);
    MLR_LOGI(kTag, "Mali hardware counters: product 0x%x, top clock %u MHz, counter buffer %u bytes (%u blocks): GPU "
             "load and clock go into the log (\"Mali GPU\" next to \"Device state\"), raw counters once a minute",
             product, d.max_mhz, d.buf_size, d.buf_size / 256u);
    return true;
}

// One dump: the front-end's active cycles since the previous dump.
// One dump: the front-end's active cycles since the previous dump; every counter is added to `sums` (64 a block).
bool dump_active(Dev& d, uint64_t& active, uint64_t& ts, std::vector<uint64_t>& sums) {
    if (ioctl(d.rfd, kRdDump, 0) != 0) return false;
    ReaderMeta meta{};
    if (ioctl(d.rfd, kRdGetBuffer, &meta) != 0) return false;
    if (meta.buffer_idx >= kBuffers) return false;
    const uint32_t* v = reinterpret_cast<const uint32_t*>(d.map + static_cast<size_t>(meta.buffer_idx) * d.buf_size);
    active = v[kFeGpuActive];
    for (size_t i = 0; i < sums.size(); ++i) sums[i] += v[i];
    ts = meta.timestamp;
    ioctl(d.rfd, kRdPutBuffer, &meta);
    return true;
}

// Raw counter sums of every block once a minute: which unit limits the GPU (load/store, arithmetic, texture, memory)
// is read from them offline with the GPU's counter list (block order of the v5 layout: front-end, tiler, memory
// system slices, shader cores; 64 counters each, the first 4 a header). Only counters that moved; blocks with none are
// left out.
void log_raw(const std::vector<uint64_t>& sums, uint32_t secs) {
    const size_t blocks = sums.size() / 64;
    for (size_t b = 0; b < blocks; ++b) {
        std::string line;
        char item[40];
        for (size_t i = 4; i < 64; ++i) {
            const uint64_t v = sums[b * 64 + i];
            if (v == 0) continue;
            std::snprintf(item, sizeof(item), " %zu:%llu", i, static_cast<unsigned long long>(v));
            line += item;
        }
        if (!line.empty()) MLR_LOGI(kTag, "Mali counters %u s, block %zu:%s", secs, b, line.c_str());
    }
}

void sampler(Dev d) {
    pthread_setname_np(pthread_self(), "mlr-mali-hwcnt");
    uint64_t prev_ts = 0;
    uint32_t fails = 0, raw_secs = 0;
    std::vector<uint64_t> sums((d.buf_size / 256u) * 64u, 0);
    for (;;) {
        uint64_t active = 0, ts = 0;
        if (!dump_active(d, active, ts, sums)) {
            if (++fails == 5) {
                MLR_LOGW(kTag, "Mali hardware counters: 5 dumps in a row failed (errno %d): sampling stopped", errno);
                break;
            }
            sleep(1);
            continue;
        }
        fails = 0;
        const uint32_t clk = read_clock_mhz(d.fd, d.max_mhz);
        if (prev_ts != 0 && ts > prev_ts) {
            const double secs = static_cast<double>(ts - prev_ts) / 1e9;
            const double mhz = clk ? clk : d.max_mhz;
            const uint64_t avail = static_cast<uint64_t>(mhz * 1e6 * secs);
            std::lock_guard lock(g_mtx);
            g_tot.active_cycles += std::min<uint64_t>(active, avail);
            g_tot.available_cycles += avail;
            if (clk) g_tot.clock_mhz = clk;
            g_tot.max_mhz = d.max_mhz;
            ++g_tot.samples;
            g_have = true;
        }
        prev_ts = ts;
        if (++raw_secs >= 60) {
            log_raw(sums, raw_secs);
            std::fill(sums.begin(), sums.end(), 0);
            raw_secs = 0;
        }
        sleep(1);
    }
    close_dev(d);
}

}  // namespace

bool start() {
    if (g_started.exchange(true)) return false;
    Dev d;
    const char* why = nullptr;
    if (!open_dev(d, why)) {
        MLR_LOGW(kTag, "Mali hardware counters unavailable: %s (errno %d); the log has no Mali GPU load", why, errno);
        close_dev(d);
        return false;
    }
    std::thread(sampler, d).detach();
    return true;
}

bool totals(Totals& out) {
    std::lock_guard lock(g_mtx);
    if (!g_have) return false;
    out = g_tot;
    return true;
}

}  // namespace machlator::gfx::vk::mali
