// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2025 lsfg-vk
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Ported into Bannerlator's compositor from WinNative (GPL-3.0-or-later),
// whose LSFG port is credited to Camille LaVey / the Eden Emulator Project and
// follows upstream lsfg-vk. Only the Vulkan dispatch differs: Bannerlator
// resolves entry points through the renderer's own table (see lsfg_vkd.h).

#include "lsfg_gamma.hpp"
#include "lsfg_shaders.hpp"

#include <vector>

namespace lsfg {

namespace {

constexpr uint32_t DISPATCH_TILE_SHIFT = 3;

[[nodiscard]] uint32_t GroupCount(uint32_t size) {
    return (size + (1u << DISPATCH_TILE_SHIFT) - 1) >> DISPATCH_TILE_SHIFT;
}

}

LsfgGamma::LsfgGamma(const Device& device, const LsfgShaders& shaders, LsfgResources& resources,
                     VkDescriptorPool descriptor_pool, LsfgImageHistory& inputs_,
                     LsfgImage& flow_input_, LsfgImage* previous_, LsfgMode mode)
    : inputs{&inputs_}, flow_input{&flow_input_}, previous{previous_}, wide{mode.Wide()} {
    // performance (v3.1p) / quality (v3.1): sampled 5/9, 3, 2/4, 2/4, 4/6; storage 3, 2/4, 2/4, 2/4, 1 (N = wide: 2 / 4)
    const uint32_t n = (uint32_t)wide;
    passes[0] = LsfgPass(device, shaders, mode.Id(LSFG_GAMMA_SHADERS[0]),
                         {{1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER},
                          {2, VK_DESCRIPTOR_TYPE_SAMPLER},
                          {2 * n + 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE},
                          {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}});
    passes[1] = LsfgPass(device, shaders, mode.Id(LSFG_GAMMA_SHADERS[1]),
                         {{1, VK_DESCRIPTOR_TYPE_SAMPLER},
                          {3, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE},
                          {n, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}});
    passes[2] = LsfgPass(device, shaders, mode.Id(LSFG_GAMMA_SHADERS[2]),
                         {{1, VK_DESCRIPTOR_TYPE_SAMPLER},
                          {n, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE},
                          {n, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}});
    passes[3] = LsfgPass(device, shaders, mode.Id(LSFG_GAMMA_SHADERS[3]),
                         {{1, VK_DESCRIPTOR_TYPE_SAMPLER},
                          {n, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE},
                          {n, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}});
    passes[4] = LsfgPass(device, shaders, mode.Id(LSFG_GAMMA_SHADERS[4]),
                         {{1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER},
                          {2, VK_DESCRIPTOR_TYPE_SAMPLER},
                          {n + 2, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE},
                          {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}});
    for (const auto& pass : passes) {
        if (!pass.Valid()) return;
    }

    const VkExtent2D extent = (*inputs)[0][0].Extent();
    temp1.resize(wide > LSFG_GAMMA_TEMPS ? wide : LSFG_GAMMA_TEMPS);
    temp2.resize(wide);
    for (auto& image : temp1) {
        image = LsfgImage(device, extent);
        if (!image.Valid()) return;
    }
    for (auto& image : temp2) {
        image = LsfgImage(device, extent);
        if (!image.Valid()) return;
    }
    out_image = LsfgImage(device, extent, LSFG_MOTION_FORMAT);
    if (!out_image.Valid()) return;

    std::vector<VkDescriptorSetLayout> layouts;
    for (size_t slot = 0; slot < LSFG_GENERATION_SLOTS; ++slot) {
        for (size_t i = 0; i < LSFG_HISTORY_SLOTS; ++i) {
            layouts.push_back(passes[0].SetLayout());
        }
        for (size_t i = 1; i < LSFG_GAMMA_STAGES; ++i) {
            layouts.push_back(passes[i].SetLayout());
        }
    }

    const std::vector<VkDescriptorSet> sets =
        AllocateLsfgDescriptorSets(device, descriptor_pool, layouts);
    if (sets.size() != layouts.size()) return;

    const LsfgImage& previous_image =
        previous != nullptr ? *previous : resources.GetDummy(LSFG_MOTION_FORMAT);
    if (!previous_image.Valid()) return;

    const VkSampler sampler = resources.GetSampler();
    const VkSampler border_sampler =
        resources.GetSampler(VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER, VK_COMPARE_OP_NEVER, true);
    const VkSampler edge_sampler =
        resources.GetSampler(VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_COMPARE_OP_ALWAYS, false);

    size_t next = 0;
    for (size_t slot = 0; slot < LSFG_GENERATION_SLOTS; ++slot) {
        Generation& pass = generations[slot];
        const VkBuffer buffer = resources.GetBuffer(LsfgSlotTimestamp(slot), previous == nullptr);

        for (size_t i = 0; i < LSFG_HISTORY_SLOTS; ++i) {
            pass.first_descriptor_sets[i] = sets[next++];
        }
        for (size_t i = 0; i < LSFG_GAMMA_STAGES - 1; ++i) {
            pass.descriptor_sets[i] = sets[next++];
        }

        for (size_t i = 0; i < LSFG_HISTORY_SLOTS; ++i) {
            LsfgDescriptorWriter(pass.first_descriptor_sets[i])
                .AddUniformBuffer(buffer, LsfgResources::BufferSize())
                .AddSampler(border_sampler)
                .AddSampler(edge_sampler)
                .AddSampledImages((*inputs)[(i + 2) % LSFG_HISTORY_SLOTS])
                .AddSampledImages((*inputs)[i % LSFG_HISTORY_SLOTS])
                .AddSampledImage(previous_image)
                .AddStorageFirst(temp1, 3)
                .Build(device);
        }
        LsfgDescriptorWriter(pass.descriptor_sets[0])
            .AddSampler(sampler)
            .AddSampledFirst(temp1, 3)
            .AddStorageImages(temp2)
            .Build(device);
        LsfgDescriptorWriter(pass.descriptor_sets[1])
            .AddSampler(sampler)
            .AddSampledImages(temp2)
            .AddStorageFirst(temp1, wide)
            .Build(device);
        LsfgDescriptorWriter(pass.descriptor_sets[2])
            .AddSampler(sampler)
            .AddSampledFirst(temp1, wide)
            .AddStorageImages(temp2)
            .Build(device);
        LsfgDescriptorWriter(pass.descriptor_sets[3])
            .AddUniformBuffer(buffer, LsfgResources::BufferSize())
            .AddSampler(sampler)
            .AddSampler(edge_sampler)
            .AddSampledImages(temp2)
            .AddSampledImage(previous_image)
            .AddSampledImage(*flow_input)
            .AddStorageImage(out_image)
            .Build(device);
    }
    allocated = true;
}

void LsfgGamma::PushStepBarriers(LsfgBarriers& barriers, uint64_t frame_count, size_t step) {
    const size_t history = frame_count % LSFG_HISTORY_SLOTS;
    const size_t previous_history = (frame_count + 2) % LSFG_HISTORY_SLOTS;

    switch (step) {
    case 0:
        barriers.WriteToReadAll((*inputs)[previous_history])
            .WriteToReadAll((*inputs)[history])
            .WriteToRead(previous)
            .ReadToWriteFirst(temp1, 3);
        break;
    case 1:
        barriers.WriteToReadFirst(temp1, 3).ReadToWriteAll(temp2);
        break;
    case 2:
        barriers.WriteToReadAll(temp2).ReadToWriteFirst(temp1, wide);
        break;
    case 3:
        barriers.WriteToReadFirst(temp1, wide).ReadToWriteAll(temp2);
        break;
    default:
        barriers.WriteToReadAll(temp2)
            .WriteToRead(previous)
            .WriteToRead(*flow_input)
            .ReadToWrite(out_image);
        break;
    }
}

void LsfgGamma::DispatchStep(VkCommandBuffer cmdbuf, uint64_t frame_count, size_t slot,
                             size_t step) {
    const Generation& pass = generations[slot];
    const VkExtent2D extent = temp1[0].Extent();
    const size_t history = frame_count % LSFG_HISTORY_SLOTS;

    if (step == 0) {
        passes[0].Bind(cmdbuf, pass.first_descriptor_sets[history]);
    } else {
        passes[step].Bind(cmdbuf, pass.descriptor_sets[step - 1]);
    }
    vkd.CmdDispatch(cmdbuf, GroupCount(extent.width), GroupCount(extent.height), 1);
}

void LsfgGamma::Dispatch(VkCommandBuffer cmdbuf, uint64_t frame_count, size_t slot) {
    for (size_t step = 0; step < LSFG_GAMMA_STAGES; ++step) {
        LsfgBarriers barriers(cmdbuf);
        PushStepBarriers(barriers, frame_count, step);
        barriers.Build();
        DispatchStep(cmdbuf, frame_count, slot, step);
    }
}

}
