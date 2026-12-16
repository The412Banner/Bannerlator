#include "tls_manager.hpp"

#include <pthread.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "../core/logger.hpp"

namespace machlator::loader {
namespace {

constexpr const char* kTag = "MLR_TLS";

// Images with an id below this have their per-thread block in ThreadTlsState::fast, which the assembly fast path of
// machlator_tlv_bootstrap indexes directly (it compares the id against the literal 64).
constexpr uint64_t kFastImages = 64;

struct TlsDestructorEntry {
    void (*fn)(void*);
    void* obj;
};

struct ThreadTlsState {
    void* fast[kFastImages] = {};  // image id -> this thread's TLS block (read by the assembly fast path)
    std::unordered_map<uint64_t, void*> overflow;  // image ids >= kFastImages
    std::vector<TlsDestructorEntry> destructors;
};

std::mutex g_tls_mutex;
std::unordered_map<uint64_t, TlsTemplate> g_templates;
pthread_key_t g_thread_state_key = 0;
pthread_once_t g_key_once = PTHREAD_ONCE_INIT;
std::atomic<uint64_t> g_slow_calls{0};
std::atomic<uint64_t> g_blocks{0};

}  // namespace

// This thread's ThreadTlsState::fast table, held in a real ELF thread-local (TLSDESC) that the assembly below
// declares itself: the NDK's compiler defaults to emulated TLS, which is a function call that clobbers registers.
extern "C" void mlr_tlv_set_thread_table(void** table);

namespace {

void on_thread_exit(void* raw) {
    auto* state = static_cast<ThreadTlsState*>(raw);
    if (!state) return;
    // The destructors run with the thread's TLVs still in place, as with Darwin's libdyld: one that reads another
    // thread_local sees its current value. Until 2026-12-09 the table was dropped first and such a read got a fresh,
    // template-initialized block. pthread cleared the key before calling here, so it is set again for the slow path;
    // a destructor that registers another (_tlv_atexit) appends to the list, hence pop-and-call, not iterators.
    pthread_setspecific(g_thread_state_key, state);
    mlr_tlv_set_thread_table(state->fast);
    while (!state->destructors.empty()) {  // LIFO like Darwin libdyld
        const auto d = state->destructors.back();
        state->destructors.pop_back();
        if (d.fn) d.fn(d.obj);
    }
    // From here a TLV access builds a fresh state (pthread runs this destructor again for it).
    mlr_tlv_set_thread_table(nullptr);
    pthread_setspecific(g_thread_state_key, nullptr);
    for (void* ptr : state->fast) std::free(ptr);
    for (auto& [id, ptr] : state->overflow) {
        std::free(ptr);
    }
    delete state;
}

void init_tls_key() {
    pthread_key_create(&g_thread_state_key, on_thread_exit);
}

ThreadTlsState* get_or_create_thread_state() {
    pthread_once(&g_key_once, init_tls_key);
    auto* state = static_cast<ThreadTlsState*>(pthread_getspecific(g_thread_state_key));
    if (!state) {
        state = new ThreadTlsState();
        pthread_setspecific(g_thread_state_key, state);
    }
    return state;
}

}  // namespace

TlvStats tlv_stats() {
    return {g_slow_calls.load(std::memory_order_relaxed), g_blocks.load(std::memory_order_relaxed)};
}

// Slow path of machlator_tlv_bootstrap: the thread has no table yet, no block for this image yet, or the image id is
// outside the fast table. The assembly caller saves every register the Darwin TLV contract preserves.
extern "C" void* machlator_tlv_get_addr_impl(macho::TlvDescriptor* desc) {
    if (!desc) return nullptr;
    g_slow_calls.fetch_add(1, std::memory_order_relaxed);
    ThreadTlsState* state = get_or_create_thread_state();
    mlr_tlv_set_thread_table(state->fast);
    const bool fast = desc->key < kFastImages;
    uint8_t* block = nullptr;
    if (fast) {
        block = static_cast<uint8_t*>(state->fast[desc->key]);
    } else if (auto it = state->overflow.find(desc->key); it != state->overflow.end()) {
        block = static_cast<uint8_t*>(it->second);
    }
    if (!block) {
        TlsTemplate tmpl{};
        {
            std::lock_guard lock(g_tls_mutex);
            auto tit = g_templates.find(desc->key);
            if (tit == g_templates.end()) {
                MLR_LOGE(kTag, "Unknown TLS key %llu", static_cast<unsigned long long>(desc->key));
                return nullptr;
            }
            tmpl = tit->second;
        }
        size_t alloc_sz = tmpl.total_size == 0 ? 16 : tmpl.total_size;
        size_t align = tmpl.alignment < sizeof(void*) ? sizeof(void*) : tmpl.alignment;
        void* mem = nullptr;
        if (posix_memalign(&mem, align, alloc_sz) != 0 || !mem) {
            MLR_LOGE(kTag, "posix_memalign failed for TLS key %llu (size=%zu)",
                     static_cast<unsigned long long>(desc->key), alloc_sz);
            return nullptr;
        }
        std::memset(mem, 0, alloc_sz);
        if (tmpl.init_data && tmpl.init_data_size > 0) {
            std::memcpy(mem, tmpl.init_data, tmpl.init_data_size);
        }
        if (fast) {
            state->fast[desc->key] = mem;
        } else {
            state->overflow[desc->key] = mem;
        }
        g_blocks.fetch_add(1, std::memory_order_relaxed);
        block = static_cast<uint8_t*>(mem);
    }
    return block + desc->offset;
}

#if defined(__aarch64__)
// Darwin's TLV thunk contract (LLVM CSR_Darwin_AArch64_TLS): every register is preserved except x0, x16, x17 (and
// the flags); the caller keeps live values in x1-x15 and in ALL of q0-q31 across the call. Until 0.1.95 this thunk
// saved x1-x15, x18 and q0-q5 only and always called C++ (pthread_getspecific + a hash lookup per access; the first
// access of a thread also ran malloc / memset / memcpy, which use q6, q7 and q16+).
//
// Fast path: this thread's block table comes from the ELF thread-local mlr_tlv_tp. A TLSDESC call preserves every
// register but x0 (bionic's resolver saves q0-q31 on its slow path), so only x0, x16, x17 and the stack are used.
// Slow path: all of x1-x15 and q0-q31 are saved around machlator_tlv_get_addr_impl.
__asm__(
    ".section .tbss.mlr_tlv_tp,\"awT\",%nobits\n"
    ".align 3\n"
    ".hidden mlr_tlv_tp\n"
    ".type mlr_tlv_tp, %object\n"
    ".size mlr_tlv_tp, 8\n"
    "mlr_tlv_tp:\n"
    "  .xword 0\n"

    ".text\n"
    ".align 4\n"
    ".global machlator_tlv_bootstrap\n"
    ".type machlator_tlv_bootstrap, %function\n"
    "machlator_tlv_bootstrap:\n"
    "  stp x0, x30, [sp, #-16]!\n"
    "  adrp x0, :tlsdesc:mlr_tlv_tp\n"
    "  ldr x16, [x0, :tlsdesc_lo12:mlr_tlv_tp]\n"
    "  add x0, x0, :tlsdesc_lo12:mlr_tlv_tp\n"
    "  .tlsdesccall mlr_tlv_tp\n"
    "  blr x16\n"
    "  mrs x16, tpidr_el0\n"
    "  ldr x17, [x16, x0]\n"          /* this thread's block table (null before its first TLV access) */
    "  ldp x0, x30, [sp], #16\n"
    "  cbz x17, 1f\n"
    "  ldr x16, [x0, #8]\n"           /* TlvDescriptor::key = image id */
    "  cmp x16, #64\n"                /* kFastImages */
    "  b.hs 1f\n"
    "  ldr x17, [x17, x16, lsl #3]\n"
    "  cbz x17, 1f\n"
    "  ldr x16, [x0, #16]\n"          /* TlvDescriptor::offset */
    "  add x0, x17, x16\n"
    "  ret\n"
    "1:\n"
    "  sub sp, sp, #656\n"
    "  stp x29, x30, [sp]\n"
    "  mov x29, sp\n"
    "  stp x1,  x2,  [sp, #16]\n"
    "  stp x3,  x4,  [sp, #32]\n"
    "  stp x5,  x6,  [sp, #48]\n"
    "  stp x7,  x8,  [sp, #64]\n"
    "  stp x9,  x10, [sp, #80]\n"
    "  stp x11, x12, [sp, #96]\n"
    "  stp x13, x14, [sp, #112]\n"
    "  str x15, [sp, #128]\n"
    "  stp q0,  q1,  [sp, #144]\n"
    "  stp q2,  q3,  [sp, #176]\n"
    "  stp q4,  q5,  [sp, #208]\n"
    "  stp q6,  q7,  [sp, #240]\n"
    "  stp q8,  q9,  [sp, #272]\n"
    "  stp q10, q11, [sp, #304]\n"
    "  stp q12, q13, [sp, #336]\n"
    "  stp q14, q15, [sp, #368]\n"
    "  stp q16, q17, [sp, #400]\n"
    "  stp q18, q19, [sp, #432]\n"
    "  stp q20, q21, [sp, #464]\n"
    "  stp q22, q23, [sp, #496]\n"
    "  stp q24, q25, [sp, #528]\n"
    "  stp q26, q27, [sp, #560]\n"
    "  stp q28, q29, [sp, #592]\n"
    "  stp q30, q31, [sp, #624]\n"
    "  bl  machlator_tlv_get_addr_impl\n"
    "  ldp q30, q31, [sp, #624]\n"
    "  ldp q28, q29, [sp, #592]\n"
    "  ldp q26, q27, [sp, #560]\n"
    "  ldp q24, q25, [sp, #528]\n"
    "  ldp q22, q23, [sp, #496]\n"
    "  ldp q20, q21, [sp, #464]\n"
    "  ldp q18, q19, [sp, #432]\n"
    "  ldp q16, q17, [sp, #400]\n"
    "  ldp q14, q15, [sp, #368]\n"
    "  ldp q12, q13, [sp, #336]\n"
    "  ldp q10, q11, [sp, #304]\n"
    "  ldp q8,  q9,  [sp, #272]\n"
    "  ldp q6,  q7,  [sp, #240]\n"
    "  ldp q4,  q5,  [sp, #208]\n"
    "  ldp q2,  q3,  [sp, #176]\n"
    "  ldp q0,  q1,  [sp, #144]\n"
    "  ldr x15, [sp, #128]\n"
    "  ldp x13, x14, [sp, #112]\n"
    "  ldp x11, x12, [sp, #96]\n"
    "  ldp x9,  x10, [sp, #80]\n"
    "  ldp x7,  x8,  [sp, #64]\n"
    "  ldp x5,  x6,  [sp, #48]\n"
    "  ldp x3,  x4,  [sp, #32]\n"
    "  ldp x1,  x2,  [sp, #16]\n"
    "  ldp x29, x30, [sp]\n"
    "  add sp, sp, #656\n"
    "  ret\n"

    /* void mlr_tlv_set_thread_table(void** table): stores into mlr_tlv_tp of the calling thread. */
    ".align 4\n"
    ".global mlr_tlv_set_thread_table\n"
    ".hidden mlr_tlv_set_thread_table\n"
    ".type mlr_tlv_set_thread_table, %function\n"
    "mlr_tlv_set_thread_table:\n"
    "  stp x29, x30, [sp, #-32]!\n"
    "  mov x29, sp\n"
    "  str x0, [sp, #16]\n"
    "  adrp x0, :tlsdesc:mlr_tlv_tp\n"
    "  ldr x16, [x0, :tlsdesc_lo12:mlr_tlv_tp]\n"
    "  add x0, x0, :tlsdesc_lo12:mlr_tlv_tp\n"
    "  .tlsdesccall mlr_tlv_tp\n"
    "  blr x16\n"
    "  mrs x16, tpidr_el0\n"
    "  ldr x17, [sp, #16]\n"
    "  str x17, [x16, x0]\n"
    "  ldp x29, x30, [sp], #32\n"
    "  ret\n"
);
#else
extern "C" void mlr_tlv_set_thread_table(void** /*table*/) {}
extern "C" void* machlator_tlv_bootstrap(macho::TlvDescriptor* desc) {
    return machlator_tlv_get_addr_impl(desc);
}
#endif

extern "C" void machlator_tlv_atexit(void (*destructor)(void*), void* obj) {
    if (!destructor) return;
    ThreadTlsState* state = get_or_create_thread_state();
    state->destructors.push_back({destructor, obj});
}

bool register_image_tls(
    uint64_t image_id,
    const ParsedImage& parsed,
    uintptr_t mapped_base,
    uint64_t min_vm,
    TlsTemplate& out_template) {
    const ParsedSection* tvars = parsed.find_section("__DATA", "__thread_vars");
    if (!tvars || tvars->size == 0) {
        return false;
    }
    const ParsedSection* tdata = parsed.find_section("__DATA", "__thread_data");
    const ParsedSection* tbss = parsed.find_section("__DATA", "__thread_bss");

    uint64_t tls_start_vm = UINT64_MAX;
    uint64_t tls_end_vm = 0;
    if (tdata && tdata->size > 0) {
        tls_start_vm = std::min(tls_start_vm, tdata->addr);
        tls_end_vm = std::max(tls_end_vm, tdata->addr + tdata->size);
    }
    if (tbss && tbss->size > 0) {
        tls_start_vm = std::min(tls_start_vm, tbss->addr);
        tls_end_vm = std::max(tls_end_vm, tbss->addr + tbss->size);
    }

    out_template = TlsTemplate{};
    out_template.image_id = image_id;
    if (tls_start_vm != UINT64_MAX && tls_end_vm > tls_start_vm) {
        out_template.total_size = static_cast<size_t>(tls_end_vm - tls_start_vm);
    }
    if (tdata && tdata->size > 0) {
        out_template.init_data = reinterpret_cast<const uint8_t*>(mapped_base + (tdata->addr - min_vm));
        out_template.init_data_size = static_cast<size_t>(tdata->size);
        out_template.alignment = size_t{1} << tdata->align;
    }
    if (tbss && tbss->size > 0) {
        size_t bss_align = size_t{1} << tbss->align;
        if (bss_align > out_template.alignment) out_template.alignment = bss_align;
    }

    {
        std::lock_guard lock(g_tls_mutex);
        g_templates[image_id] = out_template;
    }

    // Patch TlvDescriptors in __DATA.__thread_vars
    auto* descs = reinterpret_cast<macho::TlvDescriptor*>(mapped_base + (tvars->addr - min_vm));
    size_t count = tvars->size / sizeof(macho::TlvDescriptor);
    uintptr_t tls_mapped_start =
        (tls_start_vm != UINT64_MAX) ? (mapped_base + static_cast<uintptr_t>(tls_start_vm - min_vm)) : 0;
    uintptr_t tls_mapped_end = tls_mapped_start + out_template.total_size;
    for (size_t i = 0; i < count; ++i) {
        descs[i].thunk = &machlator_tlv_bootstrap;
        descs[i].key = image_id;
        // Classic ld64/lld emits a rebased pointer into __thread_data/__thread_bss;
        // modern Apple ld64 with chained fixups emits a 0-based offset from tls_start_vm.
        if (tls_mapped_start != 0 &&
            descs[i].offset >= tls_mapped_start &&
            descs[i].offset < tls_mapped_end) {
            descs[i].offset -= tls_mapped_start;
        }
    }
    MLR_LOGI(kTag, "Registered TLS for image %llu: %zu descriptors, template=%zu bytes%s",
             static_cast<unsigned long long>(image_id), count, out_template.total_size,
             image_id < kFastImages ? "" : " (image id outside the fast table: every access takes the slow path)");
    return true;
}

}  // namespace machlator::loader
