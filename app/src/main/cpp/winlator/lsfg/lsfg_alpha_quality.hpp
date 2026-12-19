// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2025 lsfg-vk
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Quality chain (Lossless Scaling with performance mode off). A copy of the performance stage in
// lsfg_alpha.cpp, which is ported into Bannerlator's compositor from WinNative
// (GPL-3.0-or-later), whose LSFG port is credited to Camille LaVey / the Eden Emulator Project and
// follows upstream lsfg-vk. Image counts, descriptor layouts, barriers and dispatch sizes follow
// lsfg-vk v1.0.0 framegen/v3.1_src/shaders/alpha.cpp (PancakeTAS); the differences from the
// performance copy are the ones between upstream v3.1p and v3.1.

#pragma once

#include <array>

#include "lsfg_alpha.hpp"
#include "lsfg_common.hpp"

namespace lsfg {

class LsfgShaders;

class LsfgAlphaQualityPasses {
public:
    LsfgAlphaQualityPasses() = default;
    LsfgAlphaQualityPasses(const Device& device, const LsfgShaders& shaders);

    [[nodiscard]] const LsfgPass& Get(size_t stage) const {
        return passes[stage];
    }

    [[nodiscard]] bool Valid() const;

private:
    std::array<LsfgPass, LSFG_ALPHA_STAGES> passes;
};

class LsfgAlphaQuality {
public:
    LsfgAlphaQuality() = default;
    LsfgAlphaQuality(const Device& device, const LsfgAlphaQualityPasses& passes,
                     LsfgResources& resources, VkDescriptorPool descriptor_pool, LsfgImage& input);

    void PushBarriers(LsfgBarriers& barriers, uint64_t frame_count, size_t stage);
    void DispatchStage(VkCommandBuffer cmdbuf, uint64_t frame_count, size_t stage);

    [[nodiscard]] LsfgImageQuadHistory& Outputs() {
        return out_images;
    }

    [[nodiscard]] bool Valid() const {
        return allocated;
    }

private:
    const LsfgAlphaQualityPasses* passes{};
    LsfgImage* input{};

    std::array<VkDescriptorSet, LSFG_ALPHA_STAGES - 1> descriptor_sets{};
    std::array<VkDescriptorSet, LSFG_HISTORY_SLOTS> last_descriptor_sets{};

    LsfgImagePair temp1;
    LsfgImagePair temp2;
    LsfgImageQuad temp3;
    LsfgImageQuadHistory out_images;
    bool allocated{};
};

}
