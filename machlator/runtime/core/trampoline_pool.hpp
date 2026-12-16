#pragma once

#include <cstdint>
#include <string>

namespace machlator {

// Allocates unique executable ARM64 trampolines for unresolved Mach-O imports.
// Each call logs (lib, symbol, caller LR, args) once and safely returns 0.
//
// Stubs are written into pages that are writable and not yet executable; seal() makes them executable and closes
// them for good, so a page whose stubs may be running is never made writable again. allocate_stub hands out an
// address that becomes callable at the next seal(): the loader calls it before the initializers of the images
// those stubs were bound into (DyldRuntime::set_before_initializers_hook).
class TrampolinePool {
public:
    TrampolinePool() = default;
    ~TrampolinePool();

    TrampolinePool(const TrampolinePool&) = delete;
    TrampolinePool& operator=(const TrampolinePool&) = delete;

    void* allocate_stub(const std::string& lib_name, const std::string& sym_name);
    // For an import only ever loaded as an address (loader::ImportUse::kAddress): kDataSlotBytes of zeroes of its own,
    // readable and writable, never executable. Read as data it is nil / 0 / a zero struct (kCMTimeInvalid is all
    // zeroes on macOS too). Called as a function (a function pointer taken from __got), the fetch faults with the PC in
    // the slot; the crash handler sees that through redirect_data_slot_call and sends the call to the same logging
    // trampoline a stub uses ("CALL UNRESOLVED ..."), which returns 0. nullptr when the region is full.
    static constexpr size_t kDataSlotBytes = 128;
    void* allocate_data_slot(const std::string& lib_name, const std::string& sym_name);
    void seal();
    size_t stub_count() const;
};

// Async-signal-safe (no locks, no allocation): when `pc` is the first byte of a data slot (a call into it), sets *x16
// to the slot's stub id and *pc_out to the logging trampoline and returns true; the handler then returns into it with
// x30 untouched (the call's return address). false for any other address.
bool redirect_data_slot_call(uintptr_t pc, uint64_t* x16, uint64_t* pc_out);

}  // namespace machlator
