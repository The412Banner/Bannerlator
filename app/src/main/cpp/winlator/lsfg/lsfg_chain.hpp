// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2025 lsfg-vk
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Ported into Bannerlator's compositor from WinNative (GPL-3.0-or-later),
// whose LSFG port is credited to Camille LaVey / the Eden Emulator Project and
// follows upstream lsfg-vk. Only the Vulkan dispatch differs: Bannerlator
// resolves entry points through the renderer's own table (see lsfg_vkd.h).

#pragma once

#include <array>
#include <memory>

#include "lsfg_alpha.hpp"
#include "lsfg_alpha_quality.hpp"
#include "lsfg_beta.hpp"
#include "lsfg_beta_quality.hpp"
#include "lsfg_common.hpp"
#include "lsfg_delta.hpp"
#include "lsfg_delta_quality.hpp"
#include "lsfg_gamma.hpp"
#include "lsfg_gamma_quality.hpp"
#include "lsfg_generate.hpp"
#include "lsfg_mipmaps.hpp"

namespace lsfg {

class LsfgShaders;

constexpr size_t LSFG_FIRST_DELTA_LEVEL = 4;
constexpr size_t LSFG_LAST_DELTA_LEVEL = LSFG_MIP_LEVELS - 1;
constexpr size_t LSFG_DELTA_INSTANCES = LSFG_LAST_DELTA_LEVEL + 1 - LSFG_FIRST_DELTA_LEVEL;

// What the engine drives. LSFG 3.1 has two chains of the same shape: performance (lsfg-vk v3.1p,
// Lossless Scaling's performance mode) and quality (v3.1), which carries four channels where
// performance carries two. Mipmaps and generate are shared.
class LsfgChain {
public:
    virtual ~LsfgChain() = default;

    virtual void DispatchShared(VkCommandBuffer cmdbuf, uint64_t frame_count) = 0;

    virtual void DispatchGeneration(VkCommandBuffer cmdbuf, uint64_t frame_count,
                                    size_t generation_count, size_t generation, uint32_t target,
                                    VkImage image, VkExtent2D extent) = 0;

    virtual void SetTarget(const Device& device, size_t generation_count, size_t generation,
                           uint32_t target, VkImageView view) = 0;

    virtual void ForgetTargets() = 0;

    [[nodiscard]] virtual LsfgImage& Input(uint64_t frame_count) = 0;

    [[nodiscard]] virtual LsfgImage& FlowLevel(size_t level) = 0;

    [[nodiscard]] virtual bool Valid() const = 0;
};

struct LsfgPerformanceStages {
    using AlphaPasses = LsfgAlphaPasses;
    using Alpha = LsfgAlpha;
    using Beta = LsfgBeta;
    using Gamma = LsfgGamma;
    using Delta = LsfgDelta;
    static constexpr uint32_t DESCRIPTORS_PER_TYPE = LSFG_DESCRIPTORS_PER_TYPE;
};

// The quality chain allocates 3927 sampled-image descriptors (performance: 2485), close to the
// 4096 per type the performance pool holds.
struct LsfgQualityStages {
    using AlphaPasses = LsfgAlphaQualityPasses;
    using Alpha = LsfgAlphaQuality;
    using Beta = LsfgBetaQuality;
    using Gamma = LsfgGammaQuality;
    using Delta = LsfgDeltaQuality;
    static constexpr uint32_t DESCRIPTORS_PER_TYPE = 2 * LSFG_DESCRIPTORS_PER_TYPE;
};

template <typename Stages>
class LsfgChainT final : public LsfgChain {
public:
    using AlphaPasses = typename Stages::AlphaPasses;
    using Alpha = typename Stages::Alpha;
    using Beta = typename Stages::Beta;
    using Gamma = typename Stages::Gamma;
    using Delta = typename Stages::Delta;

    LsfgChainT(const Device& device, const LsfgShaders& shaders, VkExtent2D extent,
               VkFormat format, float flow_scale);
    ~LsfgChainT() override;

    LsfgChainT(const LsfgChainT&) = delete;
    LsfgChainT& operator=(const LsfgChainT&) = delete;

    void DispatchShared(VkCommandBuffer cmdbuf, uint64_t frame_count) override;

    void DispatchGeneration(VkCommandBuffer cmdbuf, uint64_t frame_count, size_t generation_count,
                            size_t generation, uint32_t target, VkImage image,
                            VkExtent2D extent) override;

    void SetTarget(const Device& device, size_t generation_count, size_t generation,
                   uint32_t target, VkImageView view) override {
        generate.SetTarget(device, LsfgGenerationSlot(generation_count, generation), target, view);
    }

    void ForgetTargets() override {
        generate.ForgetTargets();
    }

    [[nodiscard]] LsfgImage& Input(uint64_t frame_count) override {
        return frames[frame_count % frames.size()];
    }

    [[nodiscard]] LsfgImage& FlowLevel(size_t level) override {
        return mipmaps.Output(level);
    }

    [[nodiscard]] bool Valid() const override {
        return valid;
    }

private:
    LsfgResources resources;
    VkDevice owner{VK_NULL_HANDLE};
    VkDescriptorPool descriptor_pool{VK_NULL_HANDLE};

    LsfgImagePair frames;
    LsfgMipmaps mipmaps;
    AlphaPasses alpha_passes;
    std::array<Alpha, LSFG_MIP_LEVELS> alpha;
    Beta beta;
    std::array<Gamma, LSFG_MIP_LEVELS> gamma;
    std::array<Delta, LSFG_DELTA_INSTANCES> delta;
    LsfgGenerate generate;
    bool valid{};
};

// The quality chain when `quality` is set, else the performance chain. Never null; check Valid().
[[nodiscard]] std::unique_ptr<LsfgChain> MakeLsfgChain(const Device& device,
                                                       const LsfgShaders& shaders,
                                                       VkExtent2D extent, VkFormat format,
                                                       float flow_scale, bool quality);

}
