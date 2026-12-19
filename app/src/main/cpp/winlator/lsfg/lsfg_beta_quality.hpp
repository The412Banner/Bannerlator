// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2025 lsfg-vk
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Quality chain (Lossless Scaling with performance mode off). A copy of the performance stage in
// lsfg_beta.cpp, which is ported into Bannerlator's compositor from WinNative
// (GPL-3.0-or-later), whose LSFG port is credited to Camille LaVey / the Eden Emulator Project and
// follows upstream lsfg-vk. Image counts, descriptor layouts, barriers and dispatch sizes follow
// lsfg-vk v1.0.0 framegen/v3.1_src/shaders/beta.cpp (PancakeTAS); the differences from the
// performance copy are the ones between upstream v3.1p and v3.1.

#pragma once

#include <array>

#include "lsfg_beta.hpp"
#include "lsfg_common.hpp"

namespace lsfg {

class LsfgShaders;

class LsfgBetaQuality {
public:
    LsfgBetaQuality() = default;
    LsfgBetaQuality(const Device& device, const LsfgShaders& shaders, LsfgResources& resources,
                    VkDescriptorPool descriptor_pool, LsfgImageQuadHistory& inputs);

    void Dispatch(VkCommandBuffer cmdbuf, uint64_t frame_count);

    [[nodiscard]] LsfgImage& Output(size_t level) {
        return out_images[level];
    }

    [[nodiscard]] bool Valid() const {
        return allocated;
    }

private:
    LsfgImageQuadHistory* inputs{};

    std::array<LsfgPass, LSFG_BETA_STAGES> passes;
    std::array<VkDescriptorSet, LSFG_HISTORY_SLOTS> first_descriptor_sets{};
    std::array<VkDescriptorSet, LSFG_BETA_STAGES - 1> descriptor_sets{};

    LsfgImagePair temp1;
    LsfgImagePair temp2;
    std::array<LsfgImage, LSFG_BETA_OUTPUTS> out_images;
    bool allocated{};
};

}
