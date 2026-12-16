#pragma once

#include <cstdint>

// The launcher's "Memory for the game" (8 / 6 / 4 GB, or Auto = the device's RAM) as budgets the game really keeps.
//
// Until 0.1.251 the setting only changed what the game is told: hw.memsize / NSProcessInfo.physicalMemory and
// MTLDevice.recommendedMaxWorkingSetSize. The macOS build scales almost nothing with them (binary, 2026-12-02,
// docs/memory-budget.md): below 10 GiB it turns on its low-memory mode (isMacLowMemory 0x10001afc0: resource cache
// expiry 5 s instead of 20, one cache 64 MiB instead of 126, shorter streaming / vegetation / crowd), the same for 8, 6
// and 4 GB; its MTLHeaps are fixed (3 GiB, 2000 MiB, ...; virtual in this runtime) and the working set is read once, as
// the ray tracing threshold. So 4 GB saved ~300 MiB against Auto (logs of 2026-12-01).
//
// What the setting now also does:
//  - a floor on the game's texture mip skip (the number of top mips every streamed texture leaves out, its "Texture
//    Quality": High 0, Medium 1, Low 2, SafeMode 5): 8 GB at least 1, 6 GB at least 2, 4 GB at least 3. A verified
//    patch of SelectTextureQualityLevel (cp2077_profile.cpp, apply_texture_mip_floor); textures are the part of the GPU
//    memory (unswappable on this SoC) the game sizes this way;
//  - the ray tracing BLAS cache budget (RayTracing/BlasCache/Budget, 1400 MiB in the game, read at every allocation)
//    in proportion to a 16 GB Mac: 700 / 525 / 350 MiB.
// Auto on a phone with less than 10 GiB of RAM gets the budgets of its own size (an 8 GB phone ~7.4 GiB: as "8 GB").
namespace machlator::game::membudget {

struct Budget {
    uint64_t game_bytes = 0;         // what the game is told it has (hw.memsize, physicalMemory)
    uint64_t device_bytes = 0;       // the device's RAM as the kernel manages it
    bool from_setting = false;       // the launcher's choice; false: Auto (the device's RAM)
    bool low_memory_mode = false;    // the game's isMacLowMemory: hw.memsize >> 30 < 10
    uint64_t working_set_bytes = 0;  // MTLDevice.recommendedMaxWorkingSetSize (the rule of dev_max_working_set)
    int texture_mip_floor = 0;       // top mips every streamed texture skips at least; 0 = the game's Texture Quality
    float blas_budget_scale = 0.0f;  // RayTracing/BlasCache/Budget x this; 0 = the game's own budget
};

// From the launcher's setting (darwin_reported_memory_override, set before the game starts) and the device's RAM.
Budget compute();

// Logs the budgets in one line ("Memory budget: ...") and applies the config-variable part from a thread of its own as
// soon as the game has registered the variable. Called once by the runner after cvars::attach; `mip_floor_patched` =
// whether apply_texture_mip_floor wrote its group.
void apply(const Budget& b, bool mip_floor_patched);

}  // namespace machlator::game::membudget
