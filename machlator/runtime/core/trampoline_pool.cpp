#include "trampoline_pool.hpp"

#include <sys/mman.h>
#include <sys/prctl.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstring>
#include <mutex>
#include <unordered_set>
#include <vector>

#include "logger.hpp"

#ifndef PR_SET_VMA
#define PR_SET_VMA 0x53564d41
#endif
#ifndef PR_SET_VMA_ANON_NAME
#define PR_SET_VMA_ANON_NAME 0
#endif

namespace machlator {
namespace {

constexpr const char* kTag = "MLR_STUB";
constexpr size_t kStubBytes = 24;

struct StubEntry {
    std::string lib;
    std::string sym;
};

std::mutex g_stub_mtx;
std::vector<StubEntry> g_entries;
std::unordered_set<uint32_t> g_logged_calls;
std::vector<void*> g_pages;          // every page, for the destructor
std::vector<void*> g_unsealed;       // pages with stubs written but not yet executable (RW)
uint8_t* g_cur_page = nullptr;       // the open page new stubs go into (one of g_unsealed), or nullptr
size_t g_cur_used = 0;
size_t g_page_size = 0;

// Data slots (allocate_data_slot): one region, reserved at the first slot and never unmapped (images keep pointers
// into it for the life of the process). The signal handler reads only these atomics and the id array.
constexpr size_t kDataSlots = 4096;  // 512 KiB; UnityPlayer.dylib had 59 unresolved data imports
std::atomic<uintptr_t> g_data_base{0};
std::atomic<size_t> g_data_used{0};
uint32_t g_data_ids[kDataSlots];

}  // namespace

// One flag per stub id (the first kFastLogged of them): set once the call was logged. A game may call an unresolved
// symbol on a hot path; until 2026-12-08 every such call took g_stub_mtx and copied two strings before it found out
// that the line was written long ago.
constexpr uint32_t kFastLogged = 1u << 16;
static std::atomic<bool> g_logged_fast[kFastLogged];

extern "C" void mlr_on_unresolved_call(uint32_t id, uintptr_t lr, uint64_t x0, uint64_t x1) {
    if (id < kFastLogged && g_logged_fast[id].load(std::memory_order_relaxed)) return;
    std::string lib = "?";
    std::string sym = "?";
    bool first_hit = false;
    {
        std::lock_guard lock(g_stub_mtx);
        if (id < g_entries.size()) {
            lib = g_entries[id].lib;
            sym = g_entries[id].sym;
        }
        first_hit = g_logged_calls.insert(id).second;
    }
    if (id < kFastLogged) g_logged_fast[id].store(true, std::memory_order_relaxed);
    if (first_hit) {
        char thread_name[17] = {};
        ::prctl(PR_GET_NAME, thread_name, 0, 0, 0);
        MLR_LOGW(kTag, "CALL UNRESOLVED [%s] %s (LR=0x%llx, x0=0x%llx, x1=0x%llx) on thread %d '%s'",
                 lib.c_str(), sym.c_str(),
                 static_cast<unsigned long long>(lr),
                 static_cast<unsigned long long>(x0),
                 static_cast<unsigned long long>(x1),
                 static_cast<int>(::gettid()), thread_name);
    }
}

#if defined(__aarch64__)
extern "C" void mlr_unresolved_trampoline_entry();
__asm__(
    ".text\n"
    ".align 4\n"
    ".global mlr_unresolved_trampoline_entry\n"
    ".type mlr_unresolved_trampoline_entry, %function\n"
    "mlr_unresolved_trampoline_entry:\n"
    "  stp x29, x30, [sp, #-64]!\n"
    "  mov x29, sp\n"
    "  stp x2, x3, [sp, #16]\n"
    "  stp x4, x5, [sp, #32]\n"
    "  mov x3, x1\n"   // arg3: orig x1
    "  mov x2, x0\n"   // arg2: orig x0
    "  mov x1, x30\n"  // arg1: caller LR
    "  mov w0, w16\n"  // arg0: stub id
    "  bl  mlr_on_unresolved_call\n"
    "  ldp x4, x5, [sp, #32]\n"
    "  ldp x2, x3, [sp, #16]\n"
    "  ldp x29, x30, [sp], #64\n"
    "  mov x0, #0\n"
    "  mov x1, #0\n"
    "  fmov d0, xzr\n"
    "  ret\n"
);
#else
extern "C" void mlr_unresolved_trampoline_entry() {}
#endif

TrampolinePool::~TrampolinePool() {
    std::lock_guard lock(g_stub_mtx);
    for (void* p : g_pages) {
        if (p && g_page_size > 0) munmap(p, g_page_size);
    }
    g_pages.clear();
    g_unsealed.clear();
    g_cur_page = nullptr;
    g_cur_used = 0;
}

void* TrampolinePool::allocate_stub(const std::string& lib_name, const std::string& sym_name) {
    std::lock_guard lock(g_stub_mtx);
    if (g_page_size == 0) g_page_size = static_cast<size_t>(getpagesize());

    // The current page used to be flipped to RW for every new stub and back to RX, also while the game ran (dlopen):
    // a thread calling an earlier stub on that page in between faulted. A sealed page is never written again; new
    // stubs go to an open (RW, not yet executable) page.
    if (!g_cur_page || g_cur_used + kStubBytes > g_page_size) {
        void* p = mmap(nullptr, g_page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) {
            MLR_LOGE(kTag, "mmap of a stub page failed (errno %d): [%s] %s is bound to nullptr", errno,
                     lib_name.c_str(), sym_name.c_str());
            return nullptr;
        }
        g_pages.push_back(p);
        g_unsealed.push_back(p);
        g_cur_page = static_cast<uint8_t*>(p);
        g_cur_used = 0;
    }

    uint32_t id = static_cast<uint32_t>(g_entries.size());
    g_entries.push_back({lib_name, sym_name});

    uint8_t* slot = g_cur_page + g_cur_used;
    g_cur_used += kStubBytes;

    // ARM64 stub:
    // +0: movz w16, #(id & 0xFFFF)          -> 0x52800010 | ((id & 0xFFFF) << 5)
    // +4: movk w16, #((id>>16)&0xFFFF),lsl16 -> 0x72A00010 | (((id >> 16) & 0xFFFF) << 5)
    // +8: ldr  x17, [pc, #8]                -> 0x58000051
    // +12: br  x17                          -> 0xD61F0220
    // +16: .quad mlr_unresolved_trampoline_entry
    uint32_t insn0 = 0x52800010u | ((id & 0xFFFFu) << 5);
    uint32_t insn1 = 0x72A00010u | (((id >> 16) & 0xFFFFu) << 5);
    uint32_t insn2 = 0x58000051u;
    uint32_t insn3 = 0xD61F0220u;
    uint64_t target = reinterpret_cast<uint64_t>(&mlr_unresolved_trampoline_entry);

    std::memcpy(slot + 0, &insn0, 4);
    std::memcpy(slot + 4, &insn1, 4);
    std::memcpy(slot + 8, &insn2, 4);
    std::memcpy(slot + 12, &insn3, 4);
    std::memcpy(slot + 16, &target, 8);
    return slot;
}

void* TrampolinePool::allocate_data_slot(const std::string& lib_name, const std::string& sym_name) {
    std::lock_guard lock(g_stub_mtx);
    uintptr_t base = g_data_base.load(std::memory_order_acquire);
    if (base == 0) {
        void* p = mmap(nullptr, kDataSlots * kDataSlotBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) {
            MLR_LOGE(kTag, "mmap of the data slot region failed (errno %d): [%s] %s gets no slot", errno,
                     lib_name.c_str(), sym_name.c_str());
            return nullptr;
        }
        ::prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, reinterpret_cast<uintptr_t>(p), kDataSlots * kDataSlotBytes,
                reinterpret_cast<uintptr_t>("mlr-unresolved-data"));
        base = reinterpret_cast<uintptr_t>(p);
        g_data_base.store(base, std::memory_order_release);
    }
    const size_t n = g_data_used.load(std::memory_order_relaxed);
    if (n >= kDataSlots) {
        MLR_LOGE(kTag, "Data slot region full (%zu slots): [%s] %s gets no slot", kDataSlots, lib_name.c_str(),
                 sym_name.c_str());
        return nullptr;
    }
    const uint32_t id = static_cast<uint32_t>(g_entries.size());
    g_entries.push_back({lib_name, sym_name});
    g_data_ids[n] = id;
    g_data_used.store(n + 1, std::memory_order_release);  // the id is visible before a call can land in the slot
    return reinterpret_cast<void*>(base + n * kDataSlotBytes);
}

bool redirect_data_slot_call(uintptr_t pc, uint64_t* x16, uint64_t* pc_out) {
    const uintptr_t base = g_data_base.load(std::memory_order_acquire);
    if (base == 0 || pc < base) return false;
    const uintptr_t off = pc - base;
    const size_t index = off / TrampolinePool::kDataSlotBytes;
    if (off % TrampolinePool::kDataSlotBytes != 0 || index >= g_data_used.load(std::memory_order_acquire)) return false;
    *x16 = g_data_ids[index];
    *pc_out = reinterpret_cast<uint64_t>(&mlr_unresolved_trampoline_entry);
    return true;
}

void TrampolinePool::seal() {
    std::lock_guard lock(g_stub_mtx);
    for (void* p : g_unsealed) {
        if (mprotect(p, g_page_size, PROT_READ | PROT_EXEC) != 0) {
            // The stubs on this page cannot run; calling one faults with the stub page as PC.
            MLR_LOGE(kTag, "mprotect(%p, RX) of a stub page failed (errno %d)", p, errno);
            continue;
        }
        __builtin___clear_cache(static_cast<char*>(p), static_cast<char*>(p) + g_page_size);
    }
    g_unsealed.clear();
    g_cur_page = nullptr;  // the next stub opens a fresh page
    g_cur_used = 0;
}

size_t TrampolinePool::stub_count() const {
    std::lock_guard lock(g_stub_mtx);
    return g_entries.size();
}

}  // namespace machlator
