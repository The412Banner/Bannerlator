#pragma once

#include <cstdint>
#include <vector>

#include "macho_image.hpp"

namespace machlator::loader {

struct TlsTemplate {
    uint64_t image_id = 0;
    const uint8_t* init_data = nullptr;
    size_t init_data_size = 0;
    size_t total_size = 0;  // init_data_size + zero-fill bss size
    size_t alignment = 16;
};

// Registers a Mach-O image's TLS template and patches all TlvDescriptors in __thread_vars.
// Returns true if the image had TLS sections and was registered.
bool register_image_tls(
    uint64_t image_id,
    const ParsedImage& parsed,
    uintptr_t mapped_base,
    uint64_t min_vm,
    TlsTemplate& out_template);

// Darwin ABI entrypoints exported to Mach-O images:
// - _tlv_bootstrap: stored in TlvDescriptor::thunk (preserves caller-saved regs on AArch64)
// - _tlv_atexit: registers thread-exit destructor for TLS objects
extern "C" void* machlator_tlv_bootstrap(macho::TlvDescriptor* desc);
extern "C" void machlator_tlv_atexit(void (*destructor)(void*), void* obj);

// Slow-path entries of the TLV thunk (first access of a thread to an image's TLS, or an image id outside the fast
// table) and TLS blocks allocated so far. The fast path is assembly and is not counted.
struct TlvStats {
    uint64_t slow_calls = 0;
    uint64_t blocks = 0;
};
TlvStats tlv_stats();

}  // namespace machlator::loader
