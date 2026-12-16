#include "gpu_turbo.hpp"

#include <fcntl.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

#include "../../core/logger.hpp"
#include "../../core/thread_annotations.hpp"

namespace machlator::gfx::vk {
namespace {

constexpr const char* kTag = "MLR_TURBO";

// ---- Linux msm_kgsl.h UAPI (checked against CodeLinaro graphics-kernel gfx-kernel.lnx.15.0 / 16.0, 2026-12-01).
constexpr unsigned kKgslIocType = 0x09;
struct KgslProperty {  // struct kgsl_device_getproperty, shared by GET- and SETPROPERTY
    unsigned int type;
    void* value;
    size_t sizebytes;
};
struct KgslConstraint {  // struct kgsl_device_constraint (the kernel insists on exactly this size)
    unsigned int type;
    unsigned int context_id;
    void* data;
    size_t size;
};
struct KgslConstraintPwrlevel {  // struct kgsl_device_constraint_pwrlevel
    unsigned int level;
};
struct KgslDrawctxtCreate {
    unsigned int flags;
    unsigned int drawctxt_id;
};
struct KgslDrawctxtDestroy {
    unsigned int drawctxt_id;
};
struct KgslGpumemAllocId {  // struct kgsl_gpumem_alloc_id
    unsigned int id;
    unsigned int flags;
    size_t size;
    size_t mmapsize;
    unsigned long gpuaddr;
    unsigned long pad[2];
};
struct KgslGpumemFreeId {
    unsigned int id;
    unsigned int pad;
};
struct KgslCommandObject {  // struct kgsl_command_object
    uint64_t offset;
    uint64_t gpuaddr;
    uint64_t size;
    unsigned int flags;
    unsigned int id;
};
struct KgslGpuCommand {  // struct kgsl_gpu_command
    uint64_t flags;
    uint64_t cmdlist;
    unsigned int cmdsize;
    unsigned int numcmds;
    uint64_t objlist;
    unsigned int objsize;
    unsigned int numobjs;
    uint64_t synclist;
    unsigned int syncsize;
    unsigned int numsyncs;
    unsigned int context_id;
    unsigned int timestamp;
};
constexpr unsigned long kIoctlSetProperty = _IOW(kKgslIocType, 0x32, KgslProperty);
constexpr unsigned long kIoctlDrawctxtCreate = _IOWR(kKgslIocType, 0x13, KgslDrawctxtCreate);
constexpr unsigned long kIoctlDrawctxtDestroy = _IOW(kKgslIocType, 0x14, KgslDrawctxtDestroy);
constexpr unsigned long kIoctlGpumemAllocId = _IOWR(kKgslIocType, 0x34, KgslGpumemAllocId);
constexpr unsigned long kIoctlGpumemFreeId = _IOWR(kKgslIocType, 0x35, KgslGpumemFreeId);
constexpr unsigned long kIoctlGpuCommand = _IOWR(kKgslIocType, 0x4A, KgslGpuCommand);
struct KgslReadTimestampCtxtid {  // struct kgsl_cmdstream_readtimestamp_ctxtid
    unsigned int context_id;
    unsigned int type;
    unsigned int timestamp;
};
constexpr unsigned long kIoctlReadTimestampCtxtid = _IOWR(kKgslIocType, 0x16, KgslReadTimestampCtxtid);
constexpr unsigned kTimestampRetired = 2;  // KGSL_TIMESTAMP_RETIRED
constexpr unsigned kPropPwrctrl = 0x0E;
constexpr unsigned kPropPwrConstraint = 0x12;
constexpr unsigned kConstraintNone = 0;
constexpr unsigned kConstraintPwrlevel = 1;
constexpr unsigned kConstraintPwrMax = 1;
// Turnip's context flags (SAVE_GMEM | NO_GMEM_ALLOC | PREAMBLE: the kernel wants the last two) + PWR_CONSTRAINT, with
// the default priority (bits 12-15 = 0, the kernel's MEDIUM, as the game's own contexts). Up to 0.1.262 it was the
// lowest priority (15): while the game kept the GPU busy, the dispatcher did not send that context's NOPs to the GPU
// for seconds, and the kernel applies the constraint only when it sends a command, so MAX CLOCK did nothing exactly
// under load. The queue then filled and GPU_COMMAND blocked ~2 s and failed with ETIMEDOUT (errno 110 in the logs),
// with g_turbo_mtx held, which also froze the in-game Turbo switch. A one-NOP IB costs the game nothing measurable.
constexpr unsigned kContextFlags = 0x1 | 0x2 | 0x10 | 0x800;
constexpr unsigned kCmdbatchPwrConstraint = 0x800;
constexpr unsigned kCmdlistIb = 0x1;

// CP_NOP with no payload as a PM4 type-7 header (freedreno pm4_pkt7_hdr: odd parity over count and opcode).
constexpr uint32_t kCpNopHeader = 0x70108000u;

// The constraint lives 80 ms (CONFIG_QCOM_KGSL_IDLE_TIMEOUT) after each submission; refreshed well inside that.
constexpr auto kRefreshPeriod = std::chrono::milliseconds(40);
// A present this recent counts as "frames are being shown".
constexpr int64_t kPresentRecentNs = 300'000'000;

int64_t steady_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

const char* mode_name(int mode) {
    switch (mode) {
        case kGpuTurboOff: return "off";
        case kGpuTurboMaxClock: return "max clock";
        case kGpuTurboKeepAwake: return "keep awake";
        default: return "?";
    }
}

// The launcher's start-up choice (game thread) and the in-game panel (UI thread) both call in.
std::mutex g_turbo_mtx;
std::condition_variable g_turbo_cv;
int g_kgsl_fd MLR_GUARDED_BY(g_turbo_mtx) = -1;
int g_mode MLR_GUARDED_BY(g_turbo_mtx) = kGpuTurboOff;
bool g_atexit_registered MLR_GUARDED_BY(g_turbo_mtx) = false;
// MAX CLOCK: our context and its one-NOP buffer (created on first use, kept for the life of the process).
unsigned g_ctx MLR_GUARDED_BY(g_turbo_mtx) = 0;
unsigned g_bo MLR_GUARDED_BY(g_turbo_mtx) = 0;
uint64_t g_bo_iova MLR_GUARDED_BY(g_turbo_mtx) = 0;
bool g_refresher_started MLR_GUARDED_BY(g_turbo_mtx) = false;
bool g_refresher_stop MLR_GUARDED_BY(g_turbo_mtx) = false;
std::thread g_refresher;
// Counters for the log (refresher thread only, read under the lock at mode changes).
uint64_t g_submits MLR_GUARDED_BY(g_turbo_mtx) = 0;
uint64_t g_submit_failures MLR_GUARDED_BY(g_turbo_mtx) = 0;
// Refreshes skipped because the previous NOP had not retired yet (never queue a second one behind it).
uint64_t g_submit_skipped MLR_GUARDED_BY(g_turbo_mtx) = 0;
// Timestamp the kernel gave the last NOP; valid once one was submitted.
unsigned g_last_ts MLR_GUARDED_BY(g_turbo_mtx) = 0;
bool g_last_ts_valid MLR_GUARDED_BY(g_turbo_mtx) = false;
// The thermal guard holds the game to 30 fps: the chosen mode stays in g_mode but is not applied (gpu_turbo_thermal_hold).
bool g_thermal_hold MLR_GUARDED_BY(g_turbo_mtx) = false;

std::atomic<int64_t> g_last_present_ns{0};
// Lock-free copies for the signal-safe restore: the descriptor (never closed once open) and whether KEEP AWAKE is on.
std::atomic<int> g_restore_fd{-1};
std::atomic<bool> g_keep_awake_on{false};

// Raw IOCTL_KGSL_SETPROPERTY(PWRCTRL); 0 or errno. Async-signal-safe.
int set_pwrctrl(int fd, unsigned int pwrctrl) {
    KgslProperty prop{kPropPwrctrl, &pwrctrl, sizeof(pwrctrl)};
    return ioctl(fd, kIoctlSetProperty, &prop) == 0 ? 0 : errno;
}

bool open_kgsl_locked(bool quiet) MLR_REQUIRES(g_turbo_mtx) {
    if (g_kgsl_fd >= 0) return true;
    g_kgsl_fd = open("/dev/kgsl-3d0", O_RDWR | O_CLOEXEC);
    if (g_kgsl_fd < 0) {
        if (!quiet || errno != ENOENT) {
            MLR_LOGE(kTag, "open(/dev/kgsl-3d0) failed: %s (errno %d)", strerror(errno), errno);
        }
        return false;
    }
    g_restore_fd.store(g_kgsl_fd, std::memory_order_release);
    if (!g_atexit_registered) {
        g_atexit_registered = true;
        // Covers a guest exit() that never returns to the runner.
        std::atexit(restore_gpu_power_signal_safe);
    }
    return true;
}

// KGSL_CONSTRAINT_PWRLEVEL / PWR_MAX on our context (set) or KGSL_CONSTRAINT_NONE (clear: also drops the device's
// constraint at once when our context owns it). 0 or errno.
int set_constraint_locked(bool max) MLR_REQUIRES(g_turbo_mtx) {
    KgslConstraintPwrlevel lvl{kConstraintPwrMax};
    KgslConstraint c{max ? kConstraintPwrlevel : kConstraintNone, g_ctx, &lvl, sizeof(lvl)};
    KgslProperty p{kPropPwrConstraint, &c, sizeof(c)};
    return ioctl(g_kgsl_fd, kIoctlSetProperty, &p) == 0 ? 0 : errno;
}

// Our context + the one-NOP command buffer; false (logged) when the kernel refuses.
bool create_context_locked() MLR_REQUIRES(g_turbo_mtx) {
    if (g_ctx != 0) return true;
    KgslDrawctxtCreate cc{kContextFlags, 0};
    if (ioctl(g_kgsl_fd, kIoctlDrawctxtCreate, &cc) != 0) {
        MLR_LOGE(kTag, "MAX CLOCK: IOCTL_KGSL_DRAWCTXT_CREATE(flags 0x%x) failed: %s (errno %d)", kContextFlags,
                 strerror(errno), errno);
        return false;
    }
    KgslGpumemAllocId a{};
    a.size = 4096;
    if (ioctl(g_kgsl_fd, kIoctlGpumemAllocId, &a) != 0) {
        MLR_LOGE(kTag, "MAX CLOCK: IOCTL_KGSL_GPUMEM_ALLOC_ID failed: %s (errno %d)", strerror(errno), errno);
        KgslDrawctxtDestroy d{cc.drawctxt_id};
        ioctl(g_kgsl_fd, kIoctlDrawctxtDestroy, &d);
        return false;
    }
    void* map = mmap(nullptr, a.mmapsize, PROT_READ | PROT_WRITE, MAP_SHARED, g_kgsl_fd, (off_t)a.id << 12);
    if (map == MAP_FAILED) {
        MLR_LOGE(kTag, "MAX CLOCK: mmap of the command buffer failed: %s (errno %d)", strerror(errno), errno);
        KgslGpumemFreeId f{a.id, 0};
        ioctl(g_kgsl_fd, kIoctlGpumemFreeId, &f);
        KgslDrawctxtDestroy d{cc.drawctxt_id};
        ioctl(g_kgsl_fd, kIoctlDrawctxtDestroy, &d);
        return false;
    }
    *static_cast<uint32_t*>(map) = kCpNopHeader;
    munmap(map, a.mmapsize);
    g_ctx = cc.drawctxt_id;
    g_bo = a.id;
    g_bo_iova = a.gpuaddr;
    MLR_LOGI(kTag, "MAX CLOCK: KGSL context %u (default priority), one-NOP command buffer id %u at 0x%llx", g_ctx, g_bo,
             (unsigned long long)g_bo_iova);
    return true;
}

// One submission of the NOP buffer on a context: the kernel applies the context's constraint with it. 0 or errno;
// *ts = the kernel's timestamp of the submission. Needs no lock (fd, context and buffer never change once created), so
// the refresher does not hold g_turbo_mtx while the kernel may block.
int submit_nop_raw(int fd, unsigned ctx, unsigned bo, uint64_t iova, unsigned* ts) {
    KgslCommandObject obj{0, iova, 4, kCmdlistIb, bo};
    KgslGpuCommand gc{};
    gc.flags = kCmdbatchPwrConstraint;
    gc.cmdlist = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&obj));
    gc.cmdsize = sizeof(obj);
    gc.numcmds = 1;
    gc.context_id = ctx;
    if (ioctl(fd, kIoctlGpuCommand, &gc) != 0) return errno;
    *ts = gc.timestamp;
    return 0;
}

// True when the context's NOP with timestamp `ts` has retired (or the kernel cannot tell: then submit anyway).
bool nop_retired(int fd, unsigned ctx, unsigned ts) {
    KgslReadTimestampCtxtid r{ctx, kTimestampRetired, 0};
    if (ioctl(fd, kIoctlReadTimestampCtxtid, &r) != 0) return true;
    return static_cast<int>(r.timestamp - ts) >= 0;  // KGSL timestamps wrap: compare as the kernel does
}

int submit_nop_locked() MLR_REQUIRES(g_turbo_mtx) {
    unsigned ts = 0;
    const int err = submit_nop_raw(g_kgsl_fd, g_ctx, g_bo, g_bo_iova, &ts);
    if (err == 0) {
        g_last_ts = ts;
        g_last_ts_valid = true;
    }
    return err;
}

void refresher_main() {
    pthread_setname_np(pthread_self(), "mlr-gpu-clock");
    UniqueLock lock(g_turbo_mtx);
    uint64_t consecutive_failures = 0;
    while (!g_refresher_stop) {
        if (g_mode != kGpuTurboMaxClock || g_thermal_hold) {
            g_turbo_cv.wait(lock.std_lock());  // (a predicate lambda would hide the lock from the analysis)
            continue;
        }
        if (steady_ns() - g_last_present_ns.load(std::memory_order_relaxed) < kPresentRecentNs) {
            const int fd = g_kgsl_fd;
            const unsigned ctx = g_ctx, bo = g_bo, prev_ts = g_last_ts;
            const uint64_t iova = g_bo_iova;
            const bool have_prev = g_last_ts_valid;
            // The kernel calls (they may wait) run without the lock: the in-game switch must never wait for them.
            lock.unlock();
            int err = 0;
            bool skipped = false;
            unsigned ts = 0;
            if (have_prev && !nop_retired(fd, ctx, prev_ts)) {
                skipped = true;  // the last NOP is still queued: its constraint is still pending, add nothing
            } else {
                err = submit_nop_raw(fd, ctx, bo, iova, &ts);
            }
            lock.lock();
            if (g_refresher_stop) break;
            if (skipped) {
                ++g_submit_skipped;
            } else if (err == 0) {
                g_last_ts = ts;
                g_last_ts_valid = true;
                ++g_submits;
                consecutive_failures = 0;
                // Proof in the log that the clock is being held (a game process is usually killed, so the exit line
                // with the counters rarely appears): once after ~10 s of frames.
                if (g_submits == 250) {
                    MLR_LOGI(kTag, "MAX CLOCK holding: %llu constraint submissions, %llu failed, %llu skipped while "
                             "the previous one was queued", (unsigned long long)g_submits,
                             (unsigned long long)g_submit_failures, (unsigned long long)g_submit_skipped);
                }
            } else {
                ++g_submit_failures;
                if (consecutive_failures++ == 0) {
                    MLR_LOGE(kTag, "MAX CLOCK: IOCTL_KGSL_GPU_COMMAND failed: %s (errno %d); retrying every %lld ms",
                             strerror(err), err, (long long)kRefreshPeriod.count());
                }
            }
            if (g_mode != kGpuTurboMaxClock || g_thermal_hold) continue;
        }
        // A notify (mode change, exit) ends the wait early; the loop head checks why.
        g_turbo_cv.wait_for(lock.std_lock(), kRefreshPeriod);
    }
}

}  // namespace

bool set_gpu_turbo(int mode) {
    if (mode < kGpuTurboOff || mode > kGpuTurboKeepAwake) {
        MLR_LOGW(kTag, "GPU turbo: unknown mode %d, treated as off", mode);
        mode = kGpuTurboOff;
    }
    std::lock_guard lock(g_turbo_mtx);
    if (!open_kgsl_locked(false)) return false;
    const int old = g_mode;
    // A refusal leaves whatever is in effect now: KEEP AWAKE if PWRCTRL is still 0, otherwise off.
    auto refused = [&]() MLR_REQUIRES(g_turbo_mtx) {
        g_mode = g_keep_awake_on.load(std::memory_order_acquire) ? kGpuTurboKeepAwake : kGpuTurboOff;
        g_turbo_cv.notify_all();
        return false;
    };
    // KEEP AWAKE on / off.
    const bool awake = mode == kGpuTurboKeepAwake;
    if (awake != g_keep_awake_on.load(std::memory_order_acquire)) {
        const unsigned pwrctrl = awake ? 0u : 1u;  // 1 = normal power management, 0 = keep the GPU powered
        if (const int err = set_pwrctrl(g_kgsl_fd, pwrctrl); err != 0) {
            MLR_LOGE(kTag, "IOCTL_KGSL_SETPROPERTY(PWRCTRL=%u) failed: %s (errno %d)", pwrctrl, strerror(err), err);
            if (awake) return false;
        } else {
            g_keep_awake_on.store(awake, std::memory_order_release);
        }
    }
    // MAX CLOCK on / off.
    if (mode == kGpuTurboMaxClock && old != kGpuTurboMaxClock) {
        if (!create_context_locked()) return refused();
        if (const int err = set_constraint_locked(true); err != 0) {
            MLR_LOGE(kTag, "MAX CLOCK: IOCTL_KGSL_SETPROPERTY(PWR_CONSTRAINT PWRLEVEL/MAX, context %u) failed: %s "
                     "(errno %d)", g_ctx, strerror(err), err);
            return refused();
        }
        // The first submission here: a refusal shows at once (the refresher logs later ones).
        if (const int err = submit_nop_locked(); err != 0) {
            MLR_LOGE(kTag, "MAX CLOCK: IOCTL_KGSL_GPU_COMMAND failed: %s (errno %d)", strerror(err), err);
            set_constraint_locked(false);
            return refused();
        }
        ++g_submits;
        if (!g_refresher_started) {
            g_refresher_started = true;
            g_refresher = std::thread(refresher_main);
        }
    } else if (mode != kGpuTurboMaxClock && old == kGpuTurboMaxClock) {
        if (const int err = set_constraint_locked(false); err != 0) {
            // Not fatal: without submissions the constraint expires within ~80 ms anyway.
            MLR_LOGW(kTag, "MAX CLOCK: clearing the constraint failed: %s (errno %d); it expires by itself",
                     strerror(err), err);
        }
    }
    g_mode = mode;
    g_turbo_cv.notify_all();
    if (g_thermal_hold && mode != kGpuTurboOff) {
        // Chosen while the thermal guard holds the game to 30 fps: kept, applied when the guard lets go.
        if (mode == kGpuTurboMaxClock) {
            set_constraint_locked(false);
        } else if (set_pwrctrl(g_kgsl_fd, 1u) == 0) {
            g_keep_awake_on.store(false, std::memory_order_release);
        }
        MLR_LOGI(kTag, "GPU turbo: %s chosen while the thermal guard holds the game to 30 fps: applied when it lets go",
                 mode_name(mode));
        return true;
    }
    if (mode == kGpuTurboMaxClock) {
        MLR_LOGI(kTag, "GPU turbo: max clock (KGSL power constraint PWR_MAX on context %u, refreshed every %lld ms "
                 "while frames are shown; capped by thermal / battery limits)", g_ctx, (long long)kRefreshPeriod.count());
    } else if (mode == kGpuTurboKeepAwake) {
        MLR_LOGI(kTag, "GPU turbo: keep awake (KGSL_PROP_PWRCTRL=0: GPU never powers down, DCVS off)");
    } else {
        MLR_LOGI(kTag, "GPU turbo: off (was %s; normal power management, %llu constraint submissions so far, %llu "
                 "failed, %llu skipped while the previous one was queued)", mode_name(old),
                 (unsigned long long)g_submits, (unsigned long long)g_submit_failures,
                 (unsigned long long)g_submit_skipped);
    }
    return true;
}

void gpu_turbo_thermal_hold(bool hold) {
    std::lock_guard lock(g_turbo_mtx);
    if (hold == g_thermal_hold) return;
    g_thermal_hold = hold;
    g_turbo_cv.notify_all();
    if (g_kgsl_fd < 0 || g_mode == kGpuTurboOff) return;  // no turbo chosen: nothing to suspend
    int err = 0;
    if (g_mode == kGpuTurboMaxClock) {
        // Hold: the refresher stops submitting and the constraint goes now. Release: the constraint is set again and
        // the refresher's next submission (within 40 ms while frames are shown) applies it.
        err = set_constraint_locked(!hold);
        if (!hold && err == 0) {
            const int serr = submit_nop_locked();
            if (serr == 0) ++g_submits;
        }
    } else if (g_mode == kGpuTurboKeepAwake) {
        err = set_pwrctrl(g_kgsl_fd, hold ? 1u : 0u);
        if (err == 0) g_keep_awake_on.store(!hold, std::memory_order_release);
    }
    if (err != 0) {
        MLR_LOGW(kTag, "GPU turbo %s: %s for the thermal guard failed: %s (errno %d)", mode_name(g_mode),
                 hold ? "suspending" : "resuming", strerror(err), err);
    } else {
        MLR_LOGW(kTag, "GPU turbo %s %s by the thermal guard (%s)", mode_name(g_mode), hold ? "suspended" : "resumed",
                 hold ? "the kernel's governor picks the GPU clock while the game is held to 30 fps"
                      : "the 30 fps hold is lifted");
    }
}

void reset_stale_gpu_power() {
    std::lock_guard lock(g_turbo_mtx);
    if (!open_kgsl_locked(true)) return;
    if (const int err = set_pwrctrl(g_kgsl_fd, 1u); err != 0) {
        MLR_LOGW(kTag, "Start: IOCTL_KGSL_SETPROPERTY(PWRCTRL=1) failed: %s (errno %d)", strerror(err), err);
        return;
    }
    g_keep_awake_on.store(false, std::memory_order_release);
    MLR_LOGI(kTag, "Start: GPU power management set to normal (PWRCTRL=1; undoes a KEEP AWAKE left by a game process "
             "that was killed)");
}

void gpu_turbo_note_present() {
    g_last_present_ns.store(steady_ns(), std::memory_order_relaxed);
}

void restore_gpu_power() {
    std::thread refresher;
    {
        std::lock_guard lock(g_turbo_mtx);
        if (g_kgsl_fd < 0) return;
        if (g_mode == kGpuTurboMaxClock) {
            set_constraint_locked(false);
            MLR_LOGI(kTag, "GPU turbo max clock off at exit (%llu constraint submissions, %llu failed, %llu skipped)",
                     (unsigned long long)g_submits, (unsigned long long)g_submit_failures,
                     (unsigned long long)g_submit_skipped);
        }
        g_mode = kGpuTurboOff;
        g_refresher_stop = true;
        g_turbo_cv.notify_all();
        refresher = std::move(g_refresher);
        if (g_keep_awake_on.load(std::memory_order_acquire)) {
            if (const int err = set_pwrctrl(g_kgsl_fd, 1u); err != 0) {
                MLR_LOGE(kTag, "Restoring GPU power management (PWRCTRL=1) failed: %s (errno %d)", strerror(err), err);
            } else {
                g_keep_awake_on.store(false, std::memory_order_release);
                MLR_LOGI(kTag, "GPU turbo keep awake off at exit: normal power management restored (PWRCTRL=1)");
            }
        }
    }
    if (refresher.joinable()) refresher.join();
}

void restore_gpu_power_signal_safe() {
    const int fd = g_restore_fd.load(std::memory_order_acquire);
    if (fd < 0 || !g_keep_awake_on.exchange(false, std::memory_order_acq_rel)) return;
    const int saved_errno = errno;
    set_pwrctrl(fd, 1u);
    errno = saved_errno;
}

}  // namespace machlator::gfx::vk
