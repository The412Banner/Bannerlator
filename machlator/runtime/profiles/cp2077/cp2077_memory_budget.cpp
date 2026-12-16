#include "cp2077_memory_budget.hpp"

#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <thread>

#include "../../core/device_info.hpp"
#include "../../core/logger.hpp"
#include "cp2077_cvars.hpp"

extern "C" uint64_t darwin_reported_memory_override();  // darwin_sysctl_env.cpp: the launcher's setting, 0 = Auto

namespace machlator::game::membudget {
namespace {

constexpr const char* kTag = "MLR_MEM";
constexpr uint64_t kGiB = 1ULL << 30;
// RayTracing/BlasCache/Budget as the game declares it (cvar at 0x109d0b6f0, int, 0x57800000), for the log only: the
// override scales whatever the variable holds.
constexpr uint64_t kGameBlasBudget = 0x57800000ULL;

}  // namespace

Budget compute() {
    Budget b;
    b.device_bytes = device::info().ram_bytes;
    const uint64_t forced = darwin_reported_memory_override();
    b.from_setting = forced != 0;
    b.game_bytes = forced ? forced : b.device_bytes;
    if (b.game_bytes == 0) return b;  // RAM unknown: nothing to scale (hw.memsize then says 8 GiB, see darwin_sysctl_env)
    // isMacLowMemory (0x10001afc0): `lsr x8, x8, #30 ; cmp w8, #10 ; cset w8, lt`.
    b.low_memory_mode = (b.game_bytes >> 30) < 10;
    // dev_max_working_set (metal_runtime_mem_resources.inl): 3/8 of the machine, at most 3 GiB.
    b.working_set_bytes = std::min<uint64_t>(3 * kGiB, b.game_bytes / 8 * 3);
    if (b.game_bytes >= 10 * kGiB) {
        b.texture_mip_floor = 0;
    } else if (b.game_bytes >= 7 * kGiB) {
        // 8 GB (and an 8 GB phone on Auto, ~7.4 GiB): at most Low since 0.1.289 (Medium until then). The 8 GB phone
        // simulation died entering the world with Medium-sized streaming (docs/memory-8gb.md).
        b.texture_mip_floor = 2;
    } else if (b.game_bytes >= 5 * kGiB) {
        b.texture_mip_floor = 3;  // 6 GB (Low until 0.1.289)
    } else {
        b.texture_mip_floor = 3;  // 4 GB
    }
    if (b.low_memory_mode) b.blas_budget_scale = static_cast<float>(static_cast<double>(b.game_bytes) / (16.0 * kGiB));
    return b;
}

void apply(const Budget& b, bool mip_floor_patched) {
    const auto mib = [](uint64_t v) { return static_cast<unsigned long long>(v >> 20); };
    char floor_text[160];
    if (b.texture_mip_floor == 0) {
        std::snprintf(floor_text, sizeof(floor_text), "the game's Texture Quality alone");
    } else {
        std::snprintf(floor_text, sizeof(floor_text), "at least %d top mip(s) skipped (High 0, Medium 1, Low 2)%s",
                      b.texture_mip_floor, mip_floor_patched ? "" : " - NOT APPLIED, patch refused (see above)");
    }
    char blas_text[96];
    if (b.blas_budget_scale > 0.0f) {
        std::snprintf(blas_text, sizeof(blas_text), "%llu MiB (game %llu)",
                      mib(static_cast<uint64_t>(static_cast<double>(kGameBlasBudget) * b.blas_budget_scale)),
                      mib(kGameBlasBudget));
    } else {
        std::snprintf(blas_text, sizeof(blas_text), "the game's %llu MiB", mib(kGameBlasBudget));
    }
    MLR_LOGI(kTag, "Memory budget: %s %llu MiB (device %llu MiB) -> hw.memsize %llu MiB, game's low-memory mode %s, "
             "Metal working set %llu MiB, textures: %s, ray tracing BLAS cache %s",
             b.from_setting ? "launcher's \"Memory for the game\"" : "Auto, the device's RAM", mib(b.game_bytes),
             mib(b.device_bytes), mib(b.game_bytes),
             b.low_memory_mode ? "ON (below 10 GiB: resource cache 5 s, smaller caches, shorter streaming)" : "off",
             mib(b.working_set_bytes), floor_text, blas_text);
    if (b.blas_budget_scale <= 0.0f && !b.low_memory_mode) return;
    // The variable is a static object of the image, registered while the game's static initializers run; read at every
    // BLAS allocation (0x1045a2338, 0x1045a5270), so a write takes effect at once. cvars::set keeps the override if the
    // game writes the variable again (its settings applied).
    //
    // Low-memory mode also turns the game's global illumination off (docs/memory-8gb.md, log 174552): its pass
    // (GlobalIllumination::Execute 0x1045f094c -> 0x1043baee4) makes four Private buffers of 21.7 + 21.7 + 48 + 60 =
    // 151 MiB the first time it runs, GPU memory that cannot be swapped; an 8 GB phone died entering the world without
    // it. Measured before: SSAO + GI together cost 4.7 ms of 61 (game-cvars). Set before the world loads, so the pass
    // should never run and never allocate.
    const float scale = b.blas_budget_scale;
    const bool gi_off = b.low_memory_mode;
    std::thread([scale, gi_off] {
        bool blas_done = scale <= 0.0f, gi_done = !gi_off;
        for (int i = 0; i < 3000 && !(blas_done && gi_done); ++i) {  // up to 5 minutes
            if (cvars::ready()) {
                if (!blas_done) {
                    blas_done = cvars::set("RayTracing/BlasCache", "Budget", cvars::Type::Int, cvars::Mode::Scale, scale);
                }
                if (!gi_done) {
                    gi_done = cvars::set("Developer/FeatureToggles", "GlobalIllumination", cvars::Type::Bool,
                                         cvars::Mode::Absolute, 0.0f);
                    if (gi_done) {
                        cvars::set("Developer/FeatureToggles", "DistantGI", cvars::Type::Bool, cvars::Mode::Absolute,
                                   0.0f);
                        MLR_LOGI(kTag, "Memory budget: low-memory mode, global illumination off (its buffers are "
                                 "151 MiB of GPU memory)");
                    }
                }
            }
            if (!(blas_done && gi_done)) usleep(100 * 1000);
        }
        if (!blas_done) {
            MLR_LOGW(kTag, "Memory budget: RayTracing/BlasCache/Budget never became available; the game's budget stays");
        }
        if (!gi_done) MLR_LOGW(kTag, "Memory budget: FeatureToggles/GlobalIllumination never became available");
    }).detach();
}

}  // namespace machlator::game::membudget
