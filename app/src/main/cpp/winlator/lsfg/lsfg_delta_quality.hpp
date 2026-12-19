// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2025 lsfg-vk
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Quality chain (Lossless Scaling with performance mode off). A copy of the performance stage in
// lsfg_delta.cpp, which is ported into Bannerlator's compositor from WinNative
// (GPL-3.0-or-later), whose LSFG port is credited to Camille LaVey / the Eden Emulator Project and
// follows upstream lsfg-vk. Image counts, descriptor layouts, barriers and dispatch sizes follow
// lsfg-vk v1.0.0 framegen/v3.1_src/shaders/delta.cpp (PancakeTAS); the differences from the
// performance copy are the ones between upstream v3.1p and v3.1.

#pragma once

#include <array>

#include "lsfg_common.hpp"
#include "lsfg_delta.hpp"

namespace lsfg {

class LsfgShaders;

class LsfgDeltaQuality {
public:
    LsfgDeltaQuality() = default;
    LsfgDeltaQuality(const Device& device, const LsfgShaders& shaders, LsfgResources& resources,
                     VkDescriptorPool descriptor_pool, LsfgImageQuadHistory& inputs,
                     LsfgImage& flow_input, LsfgImage* previous_gamma, LsfgImage* previous1,
                     LsfgImage* previous2);

    void Dispatch(VkCommandBuffer cmdbuf, uint64_t frame_count, size_t slot);

    void PushStepBarriers(LsfgBarriers& barriers, uint64_t frame_count, size_t step);

    void DispatchStep(VkCommandBuffer cmdbuf, uint64_t frame_count, size_t slot,
                      size_t step);

    [[nodiscard]] LsfgImage& Output1() {
        return out_image1;
    }

    [[nodiscard]] LsfgImage& Output2() {
        return out_image2;
    }

    [[nodiscard]] bool Valid() const {
        return allocated;
    }

private:
    struct Generation {
        std::array<VkDescriptorSet, LSFG_HISTORY_SLOTS> first_descriptor_sets{};
        std::array<VkDescriptorSet, LSFG_HISTORY_SLOTS> sixth_descriptor_sets{};
        std::array<VkDescriptorSet, LSFG_DELTA_STAGES - 2> descriptor_sets{};
    };

    LsfgImageQuadHistory* inputs{};
    LsfgImage* flow_input{};
    LsfgImage* previous_gamma{};
    LsfgImage* previous1{};
    LsfgImage* previous2{};

    std::array<LsfgPass, LSFG_DELTA_STAGES> passes;
    std::array<Generation, LSFG_GENERATION_SLOTS> generations{};

    LsfgImageQuad temp1;
    LsfgImageQuad temp2;
    LsfgImage out_image1;
    LsfgImage out_image2;
    bool allocated{};
};

}
