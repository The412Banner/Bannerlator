#include "cpu_compat.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include "../core/logger.hpp"
#include "../darwin/darwin_tsd.hpp"
#include "../loader/dyld_compat.hpp"
#include "verified_patch.hpp"

namespace machlator::game {
namespace {

constexpr const char* kTag = "MLR_RUN";

// LC_DATA_IN_CODE: the jump tables and constants the compiler put between the instructions. A word there that looks
// like a searched instruction is data, and patching it would change it.
class DataInCode {
public:
    explicit DataInCode(const loader::LoadedImage* img) {
        struct Entry {
            uint32_t offset;  // from the Mach-O header, which is mapped at img->base
            uint16_t length, kind;
        };
        const auto& lc = img->parsed.data_in_code;
        const uint8_t* at = img->parsed.slice_data();
        if (!at || lc.datasize < sizeof(Entry) ||
            static_cast<uint64_t>(lc.dataoff) + lc.datasize > img->parsed.slice_size) return;
        ranges_.reserve(lc.datasize / sizeof(Entry));
        for (size_t i = 0; i + sizeof(Entry) <= lc.datasize; i += sizeof(Entry)) {
            Entry e;
            std::memcpy(&e, at + lc.dataoff + i, sizeof(e));
            const uintptr_t lo = static_cast<uintptr_t>(img->base) + e.offset;
            ranges_.push_back({lo, lo + e.length});
        }
        std::sort(ranges_.begin(), ranges_.end());
    }
    bool covers(const void* p) const {
        const auto a = reinterpret_cast<uintptr_t>(p);
        auto it = std::upper_bound(ranges_.begin(), ranges_.end(), std::pair<uintptr_t, uintptr_t>{a, ~uintptr_t{0}});
        return it != ranges_.begin() && a < std::prev(it)->second;
    }

private:
    std::vector<std::pair<uintptr_t, uintptr_t>> ranges_;
};

// CPUs without FEAT_SHA3 (no HWCAP_SHA3; the game is built for Apple M1, which has it): the main binary uses EOR3
// (three-way vector XOR, 91 sites, e.g. the hash loop at 0x101027eb8) unconditionally, so such a phone dies with
// SIGILL ILL_ILLOPC the first time one runs (2026-12-04 crash report, thread redDispatcher5). Each EOR3 becomes a
// branch to a stub of two plain EORs (or one ORR) that branches back to the next instruction: same result, same
// registers, no flags touched. The stubs live in one page allocated within branch range (+-128 MiB) of every site,
// just below the image (the game's __text is ~83 MiB). Sites are found by encoding in the image's instruction
// sections; the group is written whole or not at all (apply_patch_group compares every word first).
// CPUs without FEAT_FRINTTS (no HWCAP2_FRINT, ARMv8.2 cores such as Snapdragon 865 / 870 / 888): the main binary has 31
// vector FRINT32X (0x100fbc6bc.., 0x103f24aec..), each directly followed by FCVTZS to int32 (clang's lrintf). FRINT32X
// becomes FRINTX in place (same rounding mode and inexact flag, ARMv8.0): for values that fit in int32 the FCVTZS result
// is identical; outside int32 (undefined behaviour in the source) FCVTZS saturates instead of giving INT_MIN, and NaN
// gives 0 instead of INT_MIN. FRINT64X becomes FRINTX the same way. One word each, verified, no stubs.
void patch_frint_without_frintts(loader::LoadedImage* img) {
#if defined(__aarch64__)
#ifndef HWCAP2_FRINT
#define HWCAP2_FRINT (1 << 8)
#endif
    if ((getauxval(AT_HWCAP2) & HWCAP2_FRINT) != 0) return;
    const auto base = static_cast<uintptr_t>(img->base);
    const DataInCode data(img);
    std::vector<VerifiedInsnPatch> patches;
    for (const auto& seg : img->parsed.segments) {
        for (const auto& sec : seg.sections) {
            if ((sec.flags & 0x80000400u) == 0 || sec.size < 4) continue;
            auto* host = static_cast<const uint32_t*>(img->vm_to_host(sec.addr));
            if (!host) continue;
            const size_t n = static_cast<size_t>(sec.size / 4);
            for (size_t i = 0; i < n; ++i) {
                // FRINT32X / FRINT64X (vector, 2S / 4S / 2D): 0 Q 1 01110 0 sz 1 00001 1111o 10 Rn Rd
                if ((host[i] & 0xBFBFEC00u) == 0x2E21E800u && !data.covers(host + i)) {
                    const auto addr = reinterpret_cast<uintptr_t>(host + i);
                    patches.push_back({"frint32x_to_frintx", addr - base, host[i], (host[i] & ~0xF000u) | 0x9000u});
                }
            }
        }
    }
    if (patches.empty()) return;
    const bool ok = apply_patch_group(base, patches.data(), patches.size(), "frint_without_frintts");
    MLR_LOGI(kTag, "CPU without FRINTTS: %zu FRINT32X/FRINT64X instructions of the game %s", patches.size(),
             ok ? "now run as FRINTX" : "NOT patched (the game will stop with SIGILL when it runs one)");
#else
    (void)img;
#endif
}

void patch_eor3_without_sha3(loader::LoadedImage* img) {
#if defined(__aarch64__)
#ifndef HWCAP_SHA3
#define HWCAP_SHA3 (1 << 17)
#endif
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
    if ((getauxval(AT_HWCAP) & HWCAP_SHA3) != 0) return;
    const auto base = static_cast<uintptr_t>(img->base);
    struct Site {
        uintptr_t addr;
        uint32_t word;
    };
    const DataInCode data(img);
    std::vector<Site> sites;
    for (const auto& seg : img->parsed.segments) {
        for (const auto& sec : seg.sections) {
            if ((sec.flags & 0x80000400u) == 0 || sec.size < 4) continue;  // S_ATTR_(PURE|SOME)_INSTRUCTIONS
            auto* host = static_cast<const uint32_t*>(img->vm_to_host(sec.addr));
            if (!host) continue;
            const size_t n = static_cast<size_t>(sec.size / 4);
            for (size_t i = 0; i < n; ++i) {
                if ((host[i] & 0xFFE08000u) == 0xCE000000u && !data.covers(host + i)) {  // EOR3 Vd.16B, Vn.16B, Vm.16B, Va.16B
                    sites.push_back({reinterpret_cast<uintptr_t>(host + i), host[i]});
                }
            }
        }
    }
    if (sites.empty()) {
        MLR_LOGI(kTag, "CPU without SHA3: the game binary has no EOR3; nothing to patch");
        return;
    }
    uintptr_t lo = sites.front().addr, hi = sites.front().addr;
    for (const Site& s : sites) {
        lo = std::min(lo, s.addr);
        hi = std::max(hi, s.addr);
    }
    const uintptr_t page_sz = static_cast<uintptr_t>(getpagesize());
    const size_t bytes = ((sites.size() * 3 * 4) + page_sz - 1) & ~(page_sz - 1);
    constexpr intptr_t kRange = (128ll << 20) - (1 << 20);  // B reach, with a margin
    auto in_range = [&](uintptr_t p) {
        return static_cast<intptr_t>(hi - p) < kRange && static_cast<intptr_t>(p + bytes - lo) < kRange;
    };
    uint32_t* pool = nullptr;
    for (int k = 1; k <= 96 && !pool; ++k) {
        const uintptr_t want = (img->span_start - static_cast<uintptr_t>(k) * (1u << 20) - bytes) & ~(page_sz - 1);
        if (!in_range(want)) break;
        void* p = mmap(reinterpret_cast<void*>(want), bytes, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (p == MAP_FAILED) continue;
        if (reinterpret_cast<uintptr_t>(p) == want || in_range(reinterpret_cast<uintptr_t>(p))) {
            pool = static_cast<uint32_t*>(p);
        } else {
            munmap(p, bytes);  // an old kernel took the address as a hint and put it elsewhere
        }
    }
    if (!pool) {
        MLR_LOGE(kTag, "CPU without SHA3: no free memory within branch range of the game's %zu EOR3 instructions; "
                 "the game will stop with SIGILL when it runs one", sites.size());
        return;
    }
    auto vec_eor = [](uint32_t d, uint32_t n, uint32_t m) { return 0x6E201C00u | (m << 16) | (n << 5) | d; };
    auto branch = [](uintptr_t from, uintptr_t to) {
        return 0x14000000u | (static_cast<uint32_t>((static_cast<intptr_t>(to) - static_cast<intptr_t>(from)) >> 2) &
                              0x03FFFFFFu);
    };
    std::vector<VerifiedInsnPatch> patches;
    patches.reserve(sites.size());
    uint32_t* w = pool;
    for (const Site& s : sites) {
        const uint32_t d = s.word & 31u, n = (s.word >> 5) & 31u, a = (s.word >> 10) & 31u, m = (s.word >> 16) & 31u;
        uint32_t* stub = w;
        if (d != a) {  // d = n ^ m (d may be n or m), then d ^= a (a untouched)
            *w++ = vec_eor(d, n, m);
            *w++ = vec_eor(d, d, a);
        } else if (d != m) {  // d is a: d ^= n, then d ^= m (m untouched)
            *w++ = vec_eor(d, d, n);
            *w++ = vec_eor(d, d, m);
        } else {  // d = a = m: n ^ a ^ a = n
            *w++ = 0x4EA01C00u | (n << 16) | (n << 5) | d;  // ORR Vd.16B, Vn.16B, Vn.16B (MOV)
        }
        *w = branch(reinterpret_cast<uintptr_t>(w), s.addr + 4);
        ++w;
        patches.push_back({"eor3_to_stub", s.addr - base, s.word, branch(s.addr, reinterpret_cast<uintptr_t>(stub))});
    }
    __builtin___clear_cache(reinterpret_cast<char*>(pool), reinterpret_cast<char*>(w));
    if (mprotect(pool, bytes, PROT_READ | PROT_EXEC) != 0) {
        MLR_LOGE(kTag, "CPU without SHA3: making the EOR3 stubs executable failed (errno %d); not patched", errno);
        munmap(pool, bytes);
        return;
    }
#if defined(PR_SET_VMA) && defined(PR_SET_VMA_ANON_NAME)
    prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, reinterpret_cast<uintptr_t>(pool), bytes,
          reinterpret_cast<uintptr_t>("machlator eor3 stubs"));
#endif
    const bool ok = apply_patch_group(base, patches.data(), patches.size(), "eor3_without_sha3");
    MLR_LOGI(kTag, "CPU without SHA3: %zu EOR3 instructions of the game %s (stubs at %p, %zu bytes)", sites.size(),
             ok ? "now run as two EORs" : "NOT patched (the game will stop with SIGILL when it runs one)",
             static_cast<void*>(pool), bytes);
    if (!ok) munmap(pool, bytes);  // nothing branches to the stubs: the group is written whole or not at all
#else
    (void)img;
#endif
}

}  // namespace

// The thread register of macOS. On Apple's arm64 systems TPIDRRO_EL0 holds the address of the running thread's
// table of thread-specific pointers (its low three bits a CPU number); slot 0 of the table is the thread itself. A
// program may read the register directly instead of calling pthread_getspecific: mimalloc inside Palworld (UE 5) does,
// 14 times, to tell threads apart (mrs x8, TPIDRRO_EL0; ldr x8, [x8]). On Android the register reads as zero, so the
// first such read is followed by a load from address 0 (logs 20261206_122521 and 122839: SIGSEGV addr 0 at
// _mi_heap_main_init + 0x30, in the static initializers).
// Each "mrs Xt, TPIDRRO_EL0" of an image (the executable and, since 0.1.89, every dylib and bundle it loads) becomes a
// branch to a stub that gives Xt the address of the thread's TSD table (darwin_tsd.cpp): 1024 pointers, slot 0 the
// table's own address (a value unique to the thread, as the original), slot k the value of the game's pthread key k.
// The table's address is kept in bionic's TLS_SLOT_APP (the slot Android leaves to applications); a thread that has
// none yet gets one on its first read, through mlr_tsd_slow below, which keeps every register and flag as the single
// instruction it stands for would.
#if defined(__aarch64__)
extern "C" __attribute__((used, visibility("hidden"))) void* mlr_tsd_thread_base_init() {
    return darwin::tsd_table();
}
// Called from a stub with blr x30; returns with ret. Keeps everything but x30 (the stub saved it).
__asm__(R"(
    .text
    .p2align 2
    .globl mlr_tsd_slow
    .hidden mlr_tsd_slow
    .type mlr_tsd_slow, %function
mlr_tsd_slow:
    sub sp, sp, #0x2c0
    stp x0, x1, [sp, #0x00]
    stp x2, x3, [sp, #0x10]
    stp x4, x5, [sp, #0x20]
    stp x6, x7, [sp, #0x30]
    stp x8, x9, [sp, #0x40]
    stp x10, x11, [sp, #0x50]
    stp x12, x13, [sp, #0x60]
    stp x14, x15, [sp, #0x70]
    stp x16, x17, [sp, #0x80]
    stp x18, x29, [sp, #0x90]
    mrs x0, nzcv
    mrs x1, fpcr
    mrs x2, fpsr
    stp x30, x0, [sp, #0xa0]
    stp x1, x2, [sp, #0xb0]
    stp q0, q1, [sp, #0xc0]
    stp q2, q3, [sp, #0xe0]
    stp q4, q5, [sp, #0x100]
    stp q6, q7, [sp, #0x120]
    stp q8, q9, [sp, #0x140]
    stp q10, q11, [sp, #0x160]
    stp q12, q13, [sp, #0x180]
    stp q14, q15, [sp, #0x1a0]
    stp q16, q17, [sp, #0x1c0]
    stp q18, q19, [sp, #0x1e0]
    stp q20, q21, [sp, #0x200]
    stp q22, q23, [sp, #0x220]
    stp q24, q25, [sp, #0x240]
    stp q26, q27, [sp, #0x260]
    stp q28, q29, [sp, #0x280]
    stp q30, q31, [sp, #0x2a0]
    bl mlr_tsd_thread_base_init
    ldp q0, q1, [sp, #0xc0]
    ldp q2, q3, [sp, #0xe0]
    ldp q4, q5, [sp, #0x100]
    ldp q6, q7, [sp, #0x120]
    ldp q8, q9, [sp, #0x140]
    ldp q10, q11, [sp, #0x160]
    ldp q12, q13, [sp, #0x180]
    ldp q14, q15, [sp, #0x1a0]
    ldp q16, q17, [sp, #0x1c0]
    ldp q18, q19, [sp, #0x1e0]
    ldp q20, q21, [sp, #0x200]
    ldp q22, q23, [sp, #0x220]
    ldp q24, q25, [sp, #0x240]
    ldp q26, q27, [sp, #0x260]
    ldp q28, q29, [sp, #0x280]
    ldp q30, q31, [sp, #0x2a0]
    ldp x1, x2, [sp, #0xb0]
    msr fpcr, x1
    msr fpsr, x2
    ldp x30, x0, [sp, #0xa0]
    msr nzcv, x0
    ldp x18, x29, [sp, #0x90]
    ldp x16, x17, [sp, #0x80]
    ldp x14, x15, [sp, #0x70]
    ldp x12, x13, [sp, #0x60]
    ldp x10, x11, [sp, #0x50]
    ldp x8, x9, [sp, #0x40]
    ldp x6, x7, [sp, #0x30]
    ldp x4, x5, [sp, #0x20]
    ldp x2, x3, [sp, #0x10]
    ldp x0, x1, [sp, #0x00]
    add sp, sp, #0x2c0
    ret
    .size mlr_tsd_slow, .-mlr_tsd_slow
)");
extern "C" void mlr_tsd_slow();
#endif

namespace {

void patch_tpidrro_reads(loader::LoadedImage* img) {
#if defined(__aarch64__)
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
    const auto base = static_cast<uintptr_t>(img->base);
    struct Site {
        uintptr_t addr;
        uint32_t word;
    };
    std::vector<Site> sites;
    size_t skipped = 0;
    const DataInCode data(img);
    for (const auto& seg : img->parsed.segments) {
        for (const auto& sec : seg.sections) {
            if ((sec.flags & 0x80000400u) == 0 || sec.size < 4) continue;  // S_ATTR_(PURE|SOME)_INSTRUCTIONS
            auto* host = static_cast<const uint32_t*>(img->vm_to_host(sec.addr));
            if (!host) continue;
            const size_t n = static_cast<size_t>(sec.size / 4);
            for (size_t i = 0; i < n; ++i) {
                if ((host[i] & 0xFFFFFFE0u) != 0xD53BD060u || data.covers(host + i)) continue;  // mrs Xt, TPIDRRO_EL0
                if ((host[i] & 31u) >= 30u) {  // x30 is what the stub works with; xzr reads nothing
                    ++skipped;
                    continue;
                }
                sites.push_back({reinterpret_cast<uintptr_t>(host + i), host[i]});
            }
        }
    }
    if (sites.empty() && skipped == 0) return;
    if (sites.empty()) {
        MLR_LOGW(kTag, "Mac thread register: %zu reads of TPIDRRO_EL0 into x30 / xzr are left as they are", skipped);
        return;
    }
    if (!darwin::tsd_slot_usable()) {
        MLR_LOGE(kTag, "Mac thread register: the game reads TPIDRRO_EL0 %zu times, but Android's application TLS slot is "
                 "already in use in this process; NOT patched (the game will stop at the first read)", sites.size());
        return;
    }
    uintptr_t lo = sites.front().addr, hi = sites.front().addr;
    for (const Site& s : sites) {
        lo = std::min(lo, s.addr);
        hi = std::max(hi, s.addr);
    }
    constexpr size_t kStubWords = 14;
    const uintptr_t page_sz = static_cast<uintptr_t>(getpagesize());
    const size_t bytes = ((sites.size() * kStubWords * 4) + page_sz - 1) & ~(page_sz - 1);
    constexpr intptr_t kRange = (128ll << 20) - (1 << 20);  // B reach, with a margin
    auto in_range = [&](uintptr_t p) {
        return static_cast<intptr_t>(hi - p) < kRange && static_cast<intptr_t>(p + bytes - lo) < kRange;
    };
    uint32_t* pool = nullptr;
    // Below the image first (as the EOR3 stubs), then above it: a large __text may leave no room in reach below.
    for (int k = 1; k <= 192 && !pool; ++k) {
        const uintptr_t step = static_cast<uintptr_t>((k + 1) / 2) * (1u << 20);
        const uintptr_t want = (k & 1) ? (img->span_start - step - bytes) & ~(page_sz - 1)
                                       : (hi + step + page_sz) & ~(page_sz - 1);
        if (!in_range(want)) continue;
        void* p = mmap(reinterpret_cast<void*>(want), bytes, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (p == MAP_FAILED) continue;
        if (reinterpret_cast<uintptr_t>(p) == want || in_range(reinterpret_cast<uintptr_t>(p))) {
            pool = static_cast<uint32_t*>(p);
        } else {
            munmap(p, bytes);
        }
    }
    if (!pool) {
        MLR_LOGE(kTag, "Mac thread register: no free memory within branch range of the game's %zu reads of TPIDRRO_EL0; "
                 "NOT patched (the game will stop at the first read)", sites.size());
        return;
    }
    auto branch = [](uintptr_t from, uintptr_t to) {
        return 0x14000000u | (static_cast<uint32_t>((static_cast<intptr_t>(to) - static_cast<intptr_t>(from)) >> 2) &
                              0x03FFFFFFu);
    };
    const uint64_t slow = reinterpret_cast<uint64_t>(&mlr_tsd_slow);
    std::vector<VerifiedInsnPatch> patches;
    patches.reserve(sites.size());
    uint32_t* w = pool;
    for (const Site& s : sites) {
        const uint32_t t = s.word & 31u;
        uint32_t* stub = w;
        const uint32_t read_tls = 0xD53BD040u | t;                  // mrs Xt, TPIDR_EL0
        const uint32_t load_slot = 0xF9400800u | (t << 5) | t;      // ldr Xt, [Xt, #16]   (TLS_SLOT_APP)
        w[0] = read_tls;
        w[1] = load_slot;
        w[2] = 0xB5000000u | (9u << 5) | t;                         // cbnz Xt, -> w[11]
        w[3] = 0xD10403FFu;                                         // sub sp, sp, #0x100  (clear of the red zone)
        w[4] = 0xF90003FEu;                                         // str x30, [sp]
        w[5] = 0x58000000u | (7u << 5) | 30u;                       // ldr x30, w[12]
        w[6] = 0xD63F03C0u;                                         // blr x30             (mlr_tsd_slow)
        w[7] = 0xF94003FEu;                                         // ldr x30, [sp]
        w[8] = 0x910403FFu;                                         // add sp, sp, #0x100
        w[9] = read_tls;
        w[10] = load_slot;
        w[11] = branch(reinterpret_cast<uintptr_t>(w + 11), s.addr + 4);
        w[12] = static_cast<uint32_t>(slow);
        w[13] = static_cast<uint32_t>(slow >> 32);
        w += kStubWords;
        patches.push_back({"tpidrro_read_to_stub", s.addr - base, s.word, branch(s.addr, reinterpret_cast<uintptr_t>(stub))});
    }
    __builtin___clear_cache(reinterpret_cast<char*>(pool), reinterpret_cast<char*>(w));
    if (mprotect(pool, bytes, PROT_READ | PROT_EXEC) != 0) {
        MLR_LOGE(kTag, "Mac thread register: making the stubs executable failed (errno %d); not patched", errno);
        munmap(pool, bytes);
        return;
    }
#if defined(PR_SET_VMA) && defined(PR_SET_VMA_ANON_NAME)
    prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, reinterpret_cast<uintptr_t>(pool), bytes,
          reinterpret_cast<uintptr_t>("machlator tsd stubs"));
#endif
    const bool ok = apply_patch_group(base, patches.data(), patches.size(), "mac_thread_register");
    MLR_LOGI(kTag, "Mac thread register: %zu reads of TPIDRRO_EL0 in %s %s (stubs at %p, %zu bytes)%s", sites.size(),
             img->parsed.path.c_str(),
             ok ? "now get this runtime's per-thread table" : "NOT patched (the game will stop at the first read)",
             static_cast<void*>(pool), bytes, skipped ? "; some reads into x30 / xzr were left" : "");
    if (!ok) munmap(pool, bytes);  // nothing branches to the stubs: the group is written whole or not at all
#else
    (void)img;
#endif
}

}  // namespace

void apply_cpu_compat_patches(loader::LoadedImage* img) {
    patch_eor3_without_sha3(img);
    patch_frint_without_frintts(img);
    patch_tpidrro_reads(img);
}

}  // namespace machlator::game
