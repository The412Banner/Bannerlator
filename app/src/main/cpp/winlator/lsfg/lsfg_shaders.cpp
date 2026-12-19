// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Ported into Bannerlator's compositor from WinNative (GPL-3.0-or-later),
// whose LSFG port is credited to Camille LaVey / the Eden Emulator Project and
// follows upstream lsfg-vk. Only the Vulkan dispatch differs: Bannerlator
// resolves entry points through the renderer's own table (see lsfg_vkd.h).

#include "lsfg_shaders.hpp"
#include "lsfg_common.hpp"
#include "lsfg_dll.h"

#include <android/log.h>

#define LOG_TAG "LsfgShaders"
#define SHADER_LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define SHADER_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace lsfg {

LsfgShaders::LsfgShaders(const Device& device_, const std::string& cache_path,
                         uint32_t spirv_target)
    : device{device_.Handle()} {
    ModuleSet set;
    const DllStatus status = loadModules(cache_path, set);
    if (status != DllStatus::Ok) {
        SHADER_LOGE("Shader cache unusable (%s)", statusName(status));
        return;
    }

    // The quality chain's modules are optional: one that cannot be lowered or created turns the
    // quality chain off and leaves the performance chain as it is.
    const auto quality_only = [](uint32_t id) {
        return id >= kQualityChainFirst && id <= kQualityChainLast;
    };
    bool quality = set.hasQuality();

    // Vulkan 1.1/1.2 compat: the cache is always built at the translator's
    // native SPIR-V 1.6 (no device exists at import time), so lower each module
    // to what THIS device accepts. A no-op on 1.3+ devices. Only the
    // DXBC-translated chain is lowered: downgradeSpirv knows the capabilities
    // DXVK emits, not whatever a precompiled vendor SPIR-V variant may carry,
    // and relabelling one of those could hand the driver invalid SPIR-V.
    uint32_t lowered = 0;
    for (Module& module : set.modules) {
        const bool extra = quality_only(module.id);
        if (extra && !quality) continue;
        if (module.words.size() > 1 && module.words[1] > spirv_target) {
            if (set.variant != Variant::DxbcTranslated) {
                SHADER_LOGE("shader %u: precompiled SPIR-V 0x%x is above this device's 0x%x; not lowering",
                            module.id, module.words[1], spirv_target);
                if (extra) { quality = false; continue; }
                return;
            }
            if (!downgradeSpirv(module.words, spirv_target)) {
                SHADER_LOGE("shader %u: could not lower SPIR-V 0x%x to 0x%x",
                            module.id, module.words[1], spirv_target);
                if (extra) { quality = false; continue; }
                return;
            }
            lowered++;
        }
    }
    if (lowered)
        SHADER_LOGI("Lowered %u modules to SPIR-V 0x%x for this device", lowered, spirv_target);

    for (const Module& module : set.modules) {
        const bool extra = quality_only(module.id);
        if (extra && !quality) continue;

        VkShaderModuleCreateInfo module_ci{};
        module_ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        module_ci.codeSize = module.words.size() * sizeof(uint32_t);
        module_ci.pCode = module.words.data();

        VkShaderModule handle = VK_NULL_HANDLE;
        if (vkd.CreateShaderModule(device, &module_ci, nullptr, &handle) != VK_SUCCESS) {
            SHADER_LOGE("vkCreateShaderModule failed for shader %u", module.id);
            if (extra) { quality = false; continue; }
            Release();
            return;
        }
        modules.emplace(module.id, handle);
    }

    if (!quality) {
        for (auto it = modules.begin(); it != modules.end();) {
            if (!quality_only(it->first)) { ++it; continue; }
            vkd.DestroyShaderModule(device, it->second, nullptr);
            it = modules.erase(it);
        }
    }

    const size_t expected = kShaderCount + (quality ? kQualityShaderCount : 0u);
    valid = modules.size() == expected;
    if (valid) {
        has_quality = quality;
        SHADER_LOGI("Created %zu LSFG shader modules, variant=%s, quality chain %s", modules.size(),
                    variantName(set.variant), quality ? "yes" : "no");
    } else {
        SHADER_LOGE("Expected %zu shader modules, got %zu", expected, modules.size());
        Release();
    }
}

LsfgShaders::~LsfgShaders() {
    Release();
}

void LsfgShaders::Release() {
    if (device != VK_NULL_HANDLE) {
        for (auto& [id, module] : modules) {
            vkd.DestroyShaderModule(device, module, nullptr);
        }
    }
    modules.clear();
    valid = false;
    has_quality = false;
}

VkShaderModule LsfgShaders::Get(uint32_t shader_id) const {
    const auto it = modules.find(shader_id);
    return it == modules.end() ? VK_NULL_HANDLE : it->second;
}

}
