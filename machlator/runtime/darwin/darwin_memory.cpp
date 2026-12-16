#include "darwin_abi.hpp"

#include <sys/mman.h>
#include <sys/prctl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "../core/logger.hpp"
#include "../vfs/net_vfs.hpp"

#ifndef PR_SET_VMA
#define PR_SET_VMA 0x53564d41
#define PR_SET_VMA_ANON_NAME 0
#endif

namespace machlator::darwin {
namespace {

constexpr const char* kTag = "MLR_MEM";

// Anonymous memory the game maps itself carries this name in /proc/self/smaps ("[anon:mlr_guest]"), so
// darwin_log_memory_owners() can tell the engine's own pools from the runtime's allocations.
constexpr char kGuestVmaName[] = "mlr_guest";

// madvise() calls of the game by Darwin advice value (0..15): how often and over how many bytes. Shows whether
// the engine hands memory back at all, and which advice values it really uses.
constexpr int kAdviceSlots = 16;
std::atomic<uint64_t> g_madv_calls[kAdviceSlots];
std::atomic<uint64_t> g_madv_bytes[kAdviceSlots];
std::atomic<uint64_t> g_madv_logged{0};  // bit n: advice n (64 = any other value) already named in the log

// Darwin <sys/mman.h> madvise advice values (xnu bsd/sys/mman.h).
constexpr int kDarwinMadvNormal = 0, kDarwinMadvRandom = 1, kDarwinMadvSequential = 2, kDarwinMadvWillNeed = 3,
              kDarwinMadvDontNeed = 4, kDarwinMadvFree = 5, kDarwinMadvZeroWiredPages = 6,
              kDarwinMadvFreeReusable = 7, kDarwinMadvFreeReuse = 8, kDarwinMadvCanReuse = 9, kDarwinMadvPageout = 10,
              kDarwinMadvZero = 11;

// Linux values newer than some headers.
#ifndef MADV_FREE
#define MADV_FREE 8
#endif
#ifndef MADV_COLD
#define MADV_COLD 20
#endif
#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif

// Darwin mmap() flags beyond those in darwin_abi.hpp (xnu bsd/sys/mman.h).
constexpr int kDarwinMapRename = 0x0020, kDarwinMapNoReserve = 0x0040, kDarwinMapNoExtend = 0x0100,
              kDarwinMapHasSemaphore = 0x0200, kDarwinMapNoCache = 0x0400, kDarwinMapResilientCodesign = 0x2000,
              kDarwinMapResilientMedia = 0x4000, kDarwinMap32Bit = 0x8000, kDarwinMapTranslatedAllowExecute = 0x20000,
              kDarwinMapUnix03 = 0x40000, kDarwinMapTpro = 0x80000;
std::atomic<uint32_t> g_mmap_flags_logged{0};  // flag bits already named in the log

const char* darwin_mmap_flag_name(int bit) {
    switch (bit) {
        case kDarwinMapRename: return "MAP_RENAME";
        case kDarwinMapNoExtend: return "MAP_NOEXTEND";
        case kDarwinMapHasSemaphore: return "MAP_HASSEMAPHORE";
        case kDarwinMapNoCache: return "MAP_NOCACHE";
        case kDarwinMapResilientCodesign: return "MAP_RESILIENT_CODESIGN";
        case kDarwinMapResilientMedia: return "MAP_RESILIENT_MEDIA";
        case kDarwinMap32Bit: return "MAP_32BIT";
        case kDarwinMapTranslatedAllowExecute: return "MAP_TRANSLATED_ALLOW_EXECUTE";
        case kDarwinMapUnix03: return "MAP_UNIX03";
        case kDarwinMapTpro: return "MAP_TPRO";
        default: return "unknown";
    }
}

// Shared, private, fixed, anonymous and no-reserve have Linux equivalents; MAP_JIT is handled by darwin_mmap. Any
// other bit (hints such as MAP_NOCACHE, or flags Linux has no counterpart for) is dropped and named in the log once.
int mmap_flags_darwin_to_linux(int dflags, void* addr, size_t len) {
    int lflags = 0;
    if (dflags & kDarwinMapShared) lflags |= MAP_SHARED;
    if (dflags & kDarwinMapPrivate) lflags |= MAP_PRIVATE;
    if (dflags & kDarwinMapFixed) lflags |= MAP_FIXED;
    if (dflags & kDarwinMapAnon) lflags |= MAP_ANONYMOUS;
    if (dflags & kDarwinMapNoReserve) lflags |= MAP_NORESERVE;
    const uint32_t dropped = static_cast<uint32_t>(dflags) & ~static_cast<uint32_t>(
        kDarwinMapShared | kDarwinMapPrivate | kDarwinMapFixed | kDarwinMapAnon | kDarwinMapNoReserve | kDarwinMapJit);
    for (uint32_t rest = dropped; rest != 0; rest &= rest - 1) {
        const uint32_t bit = rest & (~rest + 1);
        if (g_mmap_flags_logged.fetch_or(bit, std::memory_order_relaxed) & bit) continue;
        MLR_LOGW(kTag, "mmap flag 0x%x (%s) has no Linux counterpart and is dropped (first seen: addr=%p len=%zu, "
                 "flags=0x%x); logged once", bit, darwin_mmap_flag_name(static_cast<int>(bit)), addr, len, dflags);
    }
    return lflags;
}

void log_advice_once(int advice, const char* what, void* addr, size_t len) {
    const uint64_t bit = uint64_t{1} << (advice >= 0 && advice < 63 ? advice : 63);
    if (g_madv_logged.fetch_or(bit, std::memory_order_relaxed) & bit) return;
    MLR_LOGW(kTag, "madvise(%p, %zu, Darwin advice %d): %s; logged once", addr, len, advice, what);
}

// MADV_ZERO: the range reads as zeros afterwards. Whole pages inside it are dropped (MADV_DONTNEED gives
// zero-filled pages on the next touch for the private anonymous memory the game's allocators use, without
// committing them); the partial pages at the two ends are cleared in place.
int madvise_zero(void* addr, size_t len) {
    const auto page = static_cast<uintptr_t>(getpagesize());
    const auto start = reinterpret_cast<uintptr_t>(addr);
    const uintptr_t end = start + len;
    const uintptr_t inner_lo = (start + page - 1) & ~(page - 1);
    const uintptr_t inner_hi = end & ~(page - 1);
    if (inner_lo >= inner_hi) {
        std::memset(addr, 0, len);
        return 0;
    }
    if (::madvise(reinterpret_cast<void*>(inner_lo), inner_hi - inner_lo, MADV_DONTNEED) != 0) return -1;
    std::memset(addr, 0, inner_lo - start);
    std::memset(reinterpret_cast<void*>(inner_hi), 0, end - inner_hi);
    return 0;
}

}  // namespace

// The low 4 GiB are __PAGEZERO in every macOS arm64 process: a game never owns memory there. On Android it holds the
// Java heap and the boot image of this very process (ART). 0.1.59: Stray's second start (log 151412, 0.1.58) died in
// ART's GC on a corrupted heap reference ("GC tried to mark invalid reference 0xa912ffd0"); a fixed mapping, unmapping
// or protection change from the game in that range would do exactly that, so they are refused and logged.
static bool in_art_low_range(const void* addr, size_t len) {
    constexpr uintptr_t kLow = uintptr_t{1} << 32;
    const auto a = reinterpret_cast<uintptr_t>(addr);
    return a < kLow && len > 0;
}

// The caller of the refused call, one frame up: the runtime is built with frame pointers (-fno-omit-frame-pointer), which
// is what makes a level above 0 usable here.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wframe-address"
static void log_low_range_refused(const char* fn, const void* addr, size_t len) {
    static std::atomic<uint32_t> s_n{0};
    if (s_n.fetch_add(1, std::memory_order_relaxed) < 16) {
        MLR_LOGW(kTag, "%s(%p, len=0x%zx) refused: below 4 GiB (Darwin __PAGEZERO; on Android the Java heap of this "
                 "process), caller=%p", fn, addr, len, __builtin_return_address(1));
    }
}
#pragma clang diagnostic pop

// --- MAP_JIT memory ------------------------------------------------------------------------------------------------
// On macOS arm64 a MAP_JIT mapping is RWX in the page tables, and pthread_jit_write_protect_np switches, per THREAD,
// whether that thread may write it or execute it (APRR). A JIT (Mono's: mono_valloc with MONO_MMAP_JIT, then
// pthread_jit_write_protect_np(0) around each code write, sys_icache_invalidate after it) writes code on one thread
// while every other thread keeps executing code in the same pages. A process-wide mprotect cannot model a per-thread
// permission: flipping the pages to RW for the writer makes every other thread fault in JIT code. Until 0.1.95 MAP_JIT
// RWX was mapped RW only and nothing ever made it executable: the first call into JIT code would fault (Songs of
// Conquest, Unity Mono: mmap(len 65536, MAP_JIT, RWX) from libmonobdwgc, then pthread_jit_write_protect_np unresolved).
// So the mapping is made RWX, as the kernel shows it on a Mac (an Android app may map anonymous RWX memory: the same
// SELinux execmem right the runtime's own trampolines use); the per-thread switch is recorded and logged, and is the
// guest's discipline as on a Mac. Only memory the guest mapped with MAP_JIT gets this; any other RWX request is still
// refused as on macOS (above). Should the kernel refuse RWX, the mapping is RW and the switch flips every JIT region
// between RW and RX (process-wide: logged as a degraded mode).
namespace {
struct JitRegion {
    std::atomic<uintptr_t> start{0};  // 0 = free slot
    std::atomic<uintptr_t> end{0};
};
constexpr int kMaxJitRegions = 1024;
JitRegion g_jit_regions[kMaxJitRegions];
std::mutex g_jit_mtx;
std::atomic<bool> g_jit_toggle_mode{false};     // RWX refused: regions are flipped between RW and RX
std::atomic<uint64_t> g_jit_bytes{0};
std::atomic<uint32_t> g_jit_maps{0};
std::atomic<uint64_t> g_jit_switches{0};
thread_local bool t_jit_write_protected = true;  // macOS: a thread starts with MAP_JIT memory executable

void jit_region_add(uintptr_t start, size_t len) {
    std::lock_guard lock(g_jit_mtx);
    for (auto& r : g_jit_regions) {
        if (r.start.load(std::memory_order_relaxed) == 0) {
            r.end.store(start + len, std::memory_order_relaxed);
            r.start.store(start, std::memory_order_release);
            return;
        }
    }
    MLR_LOGW(kTag, "MAP_JIT region table full (%d): %#lx + 0x%zx is not tracked (fault dispatch to the guest's "
             "handler will not see it)", kMaxJitRegions, static_cast<unsigned long>(start), len);
}

// munmap of [start, start + len): regions inside it are forgotten, a region cut at one end is shortened. A hole in the
// middle of a region keeps the region whole (it only widens what counts as JIT code).
void jit_region_remove(uintptr_t start, size_t len) {
    const uintptr_t end = start + len;
    std::lock_guard lock(g_jit_mtx);
    for (auto& r : g_jit_regions) {
        const uintptr_t rs = r.start.load(std::memory_order_relaxed);
        if (rs == 0) continue;
        const uintptr_t re = r.end.load(std::memory_order_relaxed);
        if (end <= rs || start >= re) continue;
        if (start <= rs && end >= re) {
            r.start.store(0, std::memory_order_release);
            g_jit_bytes.fetch_sub(re - rs, std::memory_order_relaxed);
        } else if (start <= rs) {
            r.start.store(end, std::memory_order_release);
        } else if (end >= re) {
            r.end.store(start, std::memory_order_release);
        }
    }
}

void jit_regions_protect(int prot) {
    std::lock_guard lock(g_jit_mtx);
    for (auto& r : g_jit_regions) {
        const uintptr_t rs = r.start.load(std::memory_order_relaxed);
        if (rs == 0) continue;
        const uintptr_t re = r.end.load(std::memory_order_relaxed);
        ::mprotect(reinterpret_cast<void*>(rs), re - rs, prot);
        if (prot & PROT_EXEC) __builtin___clear_cache(reinterpret_cast<char*>(rs), reinterpret_cast<char*>(re));
    }
}

void* jit_mmap(void* addr, size_t len, int prot, int lflags, int fd, off_t offset, const void* caller) {
    const uint32_t n = g_jit_maps.fetch_add(1, std::memory_order_relaxed);
    void* p = MAP_FAILED;
    if (!g_jit_toggle_mode.load(std::memory_order_relaxed)) {
        p = ::mmap(addr, len, PROT_READ | PROT_WRITE | PROT_EXEC, lflags, fd, offset);
        if (p == MAP_FAILED && (errno == EACCES || errno == EPERM)) {
            g_jit_toggle_mode.store(true, std::memory_order_relaxed);
            MLR_LOGW(kTag, "MAP_JIT: the kernel refused an RWX mapping (errno %d): JIT memory is RW and "
                     "pthread_jit_write_protect_np flips every JIT region between RW and RX (process-wide, other "
                     "threads executing JIT code meanwhile will fault)", errno);
        }
    }
    if (p == MAP_FAILED && g_jit_toggle_mode.load(std::memory_order_relaxed)) {
        p = ::mmap(addr, len, t_jit_write_protected ? (PROT_READ | PROT_EXEC) : (PROT_READ | PROT_WRITE), lflags,
                   fd, offset);
    }
    if (p == MAP_FAILED) {
        sync_darwin_errno_from_host();
        MLR_LOGW(kTag, "mmap MAP_JIT FAILED(addr=%p, len=%zu, prot=0x%x) errno=%d", addr, len, prot, errno);
        return MAP_FAILED;
    }
    if (lflags & MAP_ANONYMOUS) ::prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, p, len, "mlr_jit");
    jit_region_add(reinterpret_cast<uintptr_t>(p), len);
    const uint64_t total = g_jit_bytes.fetch_add(len, std::memory_order_relaxed) + len;
    if (n < 8 || (n & (n - 1)) == 0) {
        MLR_LOGI(kTag, "mmap MAP_JIT #%u: %p len=0x%zx %s, caller=%p (JIT memory now %.1f MiB)", n + 1, p, len,
                 g_jit_toggle_mode.load(std::memory_order_relaxed) ? "RW/RX (toggled)" : "RWX (as on a Mac)",
                 caller, static_cast<double>(total) / (1024.0 * 1024.0));
    }
    return p;
}
}  // namespace

// Async-signal-safe: whether addr is inside memory the guest mapped with MAP_JIT (its JIT code).
extern "C" bool darwin_is_jit_address(uintptr_t addr) {
    for (const auto& r : g_jit_regions) {
        const uintptr_t rs = r.start.load(std::memory_order_acquire);
        if (rs != 0 && addr >= rs && addr < r.end.load(std::memory_order_relaxed)) return true;
    }
    return false;
}

// pthread_jit_write_protect_np(enabled): 0 = this thread writes MAP_JIT memory, non-zero = it executes it.
extern "C" void darwin_pthread_jit_write_protect_np(int enabled) {
    const bool protect = enabled != 0;
    const uint64_t n = g_jit_switches.fetch_add(1, std::memory_order_relaxed);
    if (n < 4) {
        MLR_LOGI(kTag, "pthread_jit_write_protect_np(%d) #%llu on thread %d, caller=%p: %s", enabled,
                 static_cast<unsigned long long>(n + 1), static_cast<int>(gettid()), __builtin_return_address(0),
                 g_jit_toggle_mode.load(std::memory_order_relaxed)
                     ? "JIT regions flipped (degraded mode)"
                     : "recorded (MAP_JIT memory is RWX here; the guest flushes the icache with sys_icache_invalidate)");
    }
    if (t_jit_write_protected == protect) return;
    t_jit_write_protected = protect;
    if (g_jit_toggle_mode.load(std::memory_order_relaxed)) {
        jit_regions_protect(protect ? (PROT_READ | PROT_EXEC) : (PROT_READ | PROT_WRITE));
    }
}

// pthread_jit_write_protect_supported_np(): 1, as on Apple silicon.
extern "C" int darwin_pthread_jit_write_protect_supported_np() { return 1; }

extern "C" void* darwin_mmap(void* addr, size_t len, int prot, int flags, int fd, off_t offset) {
    if ((flags & kDarwinMapFixed) && in_art_low_range(addr, len)) {
        log_low_range_refused("mmap MAP_FIXED", addr, len);
        *darwin_errno_ptr() = kDarwinEINVAL;
        return MAP_FAILED;
    }
    // A non-fixed hint into that range is dropped: the kernel could honour it, and the guards below would then refuse
    // the game's own munmap / mprotect of that memory.
    if (!(flags & kDarwinMapFixed) && addr && in_art_low_range(addr, len)) addr = nullptr;
    // macOS on Apple silicon enforces W^X for every native arm64 process: a writable and executable mapping without
    // MAP_JIT is refused by the kernel (xnu vm_map_enter: "curprot cannot be write+execute. failing",
    // KERN_PROTECTION_FAILURE -> mmap fails with EACCES). Android lets an app map RWX, so without this check a game
    // takes a path here that it never takes on a Mac. 0.1.78: Control's UI (Coherent GT with JavaScriptCore) asked
    // for its 64 MiB JIT pool this way (mmap len 0x4002000 prot 7 flags ANON|PRIVATE through Coherent's
    // DefaultMemoryAllocator::VirtualAllocate); on a Mac that fails, WTF::OSAllocator::reserveUncommitted returns null
    // for an executable reservation and JavaScriptCore runs without its JIT. Here it succeeded, the JIT was switched
    // on, and the first jump into JIT code (vmEntryToJavaScript, libCoherentGTJS + 0x432bfc) died with SIGILL.
    if ((prot & PROT_WRITE) && (prot & PROT_EXEC) && !(flags & kDarwinMapJit)) {
        static std::atomic<uint32_t> s_wx_logged{0};
        if (s_wx_logged.fetch_add(1, std::memory_order_relaxed) < 16) {
            MLR_LOGW(kTag, "mmap(addr=%p, len=%zu [0x%zx], prot=0x%x RWX, flags=0x%x without MAP_JIT) refused with "
                     "EACCES as on macOS arm64 (W^X), caller=%p", addr, len, len, prot, flags,
                     __builtin_return_address(0));
        }
        *darwin_errno_ptr() = kDarwinEACCES;
        return MAP_FAILED;
    }
    int lflags = mmap_flags_darwin_to_linux(flags, addr, len);
    int effective_prot = prot;
    const bool jit_rwx = (flags & kDarwinMapJit) && (prot & PROT_EXEC) && (prot & PROT_WRITE);
    if (jit_rwx) return jit_mmap(addr, len, prot, lflags, fd, offset, __builtin_return_address(0));
    // A file of a network game (runtime/vfs): the mapped range is fetched from the PC first, and the file stays in
    // the cache for this run (a private mapping reads the mirror file's pages as they are).
    if (fd >= 0 && !(lflags & MAP_ANONYMOUS) && vfs::active()) {
        if (const int e = vfs::before_mmap(fd, offset, len); e != 0) {
            errno = e;
            sync_darwin_errno_from_host();
            MLR_LOGE(kTag, "mmap(fd=%d, len=%zu, off=%lld): the PC did not deliver the range", fd, len,
                     static_cast<long long>(offset));
            return MAP_FAILED;
        }
    }
    void* p = ::mmap(addr, len, effective_prot, lflags, fd, offset);
    if (p == MAP_FAILED) {
        sync_darwin_errno_from_host();
        MLR_LOGW(kTag, "mmap FAILED(addr=%p, len=%zu [0x%zx], prot=0x%x, flags=0x%x, fd=%d) errno=%d",
                 addr, len, len, prot, flags, fd, errno);
    } else {
        // A name for the memory statistics only; a kernel without anonymous VMA names refuses it and nothing changes.
        if (lflags & MAP_ANONYMOUS) ::prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, p, len, kGuestVmaName);
        if (len >= (64ULL << 20)) MLR_LOGI(kTag, "mmap(len=%zu [0x%zx], prot=0x%x) -> %p", len, len, prot, p);
    }
    return p;
}

extern "C" int darwin_munmap(void* addr, size_t len) {
    if (in_art_low_range(addr, len)) {
        log_low_range_refused("munmap", addr, len);
        *darwin_errno_ptr() = kDarwinEINVAL;
        return -1;
    }
    int r = ::munmap(addr, len);
    if (r < 0) sync_darwin_errno_from_host();
    else jit_region_remove(reinterpret_cast<uintptr_t>(addr), len);
    return r;
}

extern "C" int darwin_mprotect(void* addr, size_t len, int prot) {
    if (in_art_low_range(addr, len)) {
        log_low_range_refused("mprotect", addr, len);
        *darwin_errno_ptr() = kDarwinEINVAL;
        return -1;
    }
    // macOS arm64 refuses write+execute here too unless the memory was mapped with MAP_JIT (xnu vm_map_protect).
    // Not enforced yet: logged (outside MAP_JIT memory), so a game that relies on it shows up.
    if ((prot & PROT_WRITE) && (prot & PROT_EXEC) && !darwin_is_jit_address(reinterpret_cast<uintptr_t>(addr))) {
        static std::atomic<uint32_t> s_wx_logged{0};
        if (s_wx_logged.fetch_add(1, std::memory_order_relaxed) < 16) {
            MLR_LOGW(kTag, "mprotect(%p, len=0x%zx, prot=0x%x RWX) by caller=%p: macOS arm64 allows this only on "
                     "MAP_JIT memory; passed through", addr, len, prot, __builtin_return_address(0));
        }
    }
    int r = ::mprotect(addr, len, prot);
    if (r < 0) sync_darwin_errno_from_host();
    if (r == 0 && (prot & PROT_EXEC)) {
        __builtin___clear_cache(static_cast<char*>(addr), static_cast<char*>(addr) + len);
    }
    return r;
}

// Every Darwin advice value is translated by meaning, not passed through as a number (Darwin 4 = "deactivate, keep
// the data" is Linux 4 = "drop the data"; Darwin 5..11 are other things than Linux 5..11):
//   NORMAL / RANDOM / SEQUENTIAL / WILLNEED (0-3)  -> the same Linux hints.
//   DONTNEED (4)          -> MADV_COLD: xnu only deactivates the pages, their contents stay (no-op where the
//                            kernel lacks MADV_COLD).
//   FREE (5), FREE_REUSABLE (7) -> MADV_FREE: the contents may be dropped lazily, the pages count as free;
//                            MADV_DONTNEED where MADV_FREE is refused (EINVAL: shared or file-backed memory).
//   FREE_REUSE (8)        -> nothing: Linux takes a lazily freed page back on the first write by itself.
//   CAN_REUSE (9)         -> 0 ("can be reused"), as xnu answers for anonymous private memory.
//   ZERO_WIRED_PAGES (6)  -> nothing (no wired pages here).
//   PAGEOUT (10)          -> MADV_PAGEOUT, MADV_COLD where refused; contents stay either way.
//   ZERO (11)             -> the range reads as zeros (madvise_zero).
//   anything else         -> EINVAL, as xnu; named in the log once per value.
extern "C" int darwin_madvise(void* addr, size_t len, int advice) {
    if (advice >= 0 && advice < kAdviceSlots) {
        g_madv_calls[advice].fetch_add(1, std::memory_order_relaxed);
        g_madv_bytes[advice].fetch_add(len, std::memory_order_relaxed);
    }
    int r = 0;
    switch (advice) {
        case kDarwinMadvNormal: r = ::madvise(addr, len, MADV_NORMAL); break;
        case kDarwinMadvRandom: r = ::madvise(addr, len, MADV_RANDOM); break;
        case kDarwinMadvSequential: r = ::madvise(addr, len, MADV_SEQUENTIAL); break;
        case kDarwinMadvWillNeed: r = ::madvise(addr, len, MADV_WILLNEED); break;
        case kDarwinMadvDontNeed:
            r = ::madvise(addr, len, MADV_COLD);
            if (r != 0 && errno == EINVAL) {
                log_advice_once(advice, "MADV_COLD refused by the kernel, treated as a hint only", addr, len);
                r = 0;
            }
            break;
        case kDarwinMadvFree:
        case kDarwinMadvFreeReusable:
            r = ::madvise(addr, len, MADV_FREE);
            if (r != 0 && errno == EINVAL) {
                log_advice_once(advice, "MADV_FREE refused (EINVAL: not private anonymous memory?), MADV_DONTNEED used "
                                "instead", addr, len);
                r = ::madvise(addr, len, MADV_DONTNEED);
            }
            break;
        case kDarwinMadvFreeReuse:
            return 0;
        case kDarwinMadvCanReuse:
        case kDarwinMadvZeroWiredPages:
            log_advice_once(advice, advice == kDarwinMadvCanReuse ? "answered 0 (reusable)" : "no-op (no wired pages)",
                            addr, len);
            return 0;
        case kDarwinMadvPageout:
            r = ::madvise(addr, len, MADV_PAGEOUT);
            if (r != 0 && errno == EINVAL) r = ::madvise(addr, len, MADV_COLD);
            if (r != 0 && errno == EINVAL) r = 0;  // a hint: contents stay either way
            break;
        case kDarwinMadvZero:
            log_advice_once(advice, "MADV_ZERO: whole pages dropped (zero-filled on next touch), partial pages cleared",
                            addr, len);
            r = madvise_zero(addr, len);
            break;
        default:
            log_advice_once(advice, "unknown advice, EINVAL returned", addr, len);
            errno = EINVAL;
            r = -1;
            break;
    }
    if (r < 0) {
        const int err = errno;
        const uint64_t bit = uint64_t{1} << (advice >= 0 && advice < 63 ? advice : 63);
        static std::atomic<uint64_t> s_failure_logged{0};
        if (!(s_failure_logged.fetch_or(bit, std::memory_order_relaxed) & bit) && advice >= 0 && advice < kAdviceSlots) {
            MLR_LOGW(kTag, "madvise(%p, %zu, Darwin advice %d) failed: errno %d (first failure of this advice)", addr,
                     len, advice, err);
        }
        errno = err;
        sync_darwin_errno_from_host();
    }
    return r;
}

// One line with the process's memory by owner: resident and swapped megabytes of every kind of mapping in
// /proc/self/smaps. Reading that file takes tens of milliseconds in a process this size, so the caller runs this on
// a thread of its own, about once a minute.
extern "C" void darwin_log_memory_owners() {
    FILE* f = std::fopen("/proc/self/smaps", "re");
    if (!f) {
        MLR_LOGW(kTag, "Memory by owner: /proc/self/smaps is not readable (errno %d)", errno);
        return;
    }
    enum Owner { kGuest, kHeap, kGpu, kGameFiles, kOtherAnon, kOtherFiles, kOwners };
    // LazyFree: pages given back with MADV_FREE (Darwin FREE / FREE_REUSABLE) that the kernel has not reclaimed yet.
    // They still count in Rss but are free memory; the resident figures below leave them out.
    unsigned long long rss[kOwners] = {}, swap[kOwners] = {}, lazy[kOwners] = {};
    Owner cur = kOtherAnon;
    char line[768];
    while (std::fgets(line, sizeof(line), f)) {
        unsigned long a = 0, b = 0;
        char perms[8];
        int name_at = 0;
        if (std::sscanf(line, "%lx-%lx %7s %*s %*s %*s %n", &a, &b, perms, &name_at) == 3 && name_at > 0) {
            const char* name = line + name_at;
            if (std::strstr(name, kGuestVmaName)) cur = kGuest;
            else if (std::strstr(name, "[anon:scudo") || std::strstr(name, "[anon:libc_malloc") || std::strstr(name, "[heap]")) cur = kHeap;
            else if (std::strstr(name, "kgsl")) cur = kGpu;
            else if (name[0] == '/') cur = (std::strncmp(name, "/storage/", 9) == 0 || std::strncmp(name, "/sdcard/", 8) == 0 ||
                                           std::strstr(name, ".app/")) ? kGameFiles : kOtherFiles;
            else cur = kOtherAnon;
            continue;
        }
        unsigned long long kb = 0;
        if (std::sscanf(line, "Rss: %llu kB", &kb) == 1) rss[cur] += kb;
        else if (std::sscanf(line, "Swap: %llu kB", &kb) == 1) swap[cur] += kb;
        else if (std::sscanf(line, "LazyFree: %llu kB", &kb) == 1) lazy[cur] += kb;
    }
    std::fclose(f);
    unsigned long long lazy_other = 0;
    for (int o = 0; o < kOwners; ++o) {
        rss[o] -= std::min(rss[o], lazy[o]);
        if (o != kGuest) lazy_other += lazy[o];
    }
    char madv[224] = "";
    size_t used = 0;
    for (int i = 0; i < kAdviceSlots && used < sizeof(madv) - 48; ++i) {
        const uint64_t n = g_madv_calls[i].load(std::memory_order_relaxed);
        if (!n) continue;
        used += static_cast<size_t>(std::snprintf(madv + used, sizeof(madv) - used, "%sadvice %d: %llu calls over %llu MiB",
                                                  used ? ", " : "", i, static_cast<unsigned long long>(n),
                                                  static_cast<unsigned long long>(g_madv_bytes[i].load(std::memory_order_relaxed) >> 20)));
    }
    MLR_LOGI(kTag, "Memory by owner, resident + swapped MiB: game's own mappings %llu + %llu | malloc heap %llu + %llu | "
             "GPU memory mapped %llu + %llu | game files %llu | other anonymous %llu + %llu | other files %llu | "
             "lazily freed (MADV_FREE, not counted above): game %llu, rest %llu | "
             "madvise from the game (Darwin advice numbers): %s",
             rss[kGuest] >> 10, swap[kGuest] >> 10, rss[kHeap] >> 10, swap[kHeap] >> 10, rss[kGpu] >> 10, swap[kGpu] >> 10,
             rss[kGameFiles] >> 10, rss[kOtherAnon] >> 10, swap[kOtherAnon] >> 10, rss[kOtherFiles] >> 10,
             lazy[kGuest] >> 10, lazy_other >> 10, madv[0] ? madv : "none so far");
}

extern "C" void darwin_memset_pattern16(void* b, const void* pattern16, size_t len) {
    auto* dst = static_cast<uint8_t*>(b);
    const auto* pat = static_cast<const uint8_t*>(pattern16);
    while (len >= 16) {
        std::memcpy(dst, pat, 16);
        dst += 16;
        len -= 16;
    }
    if (len > 0) {
        std::memcpy(dst, pat, len);
    }
}

extern "C" void darwin_bzero(void* s, size_t n) {
    std::memset(s, 0, n);
}

}  // namespace machlator::darwin
