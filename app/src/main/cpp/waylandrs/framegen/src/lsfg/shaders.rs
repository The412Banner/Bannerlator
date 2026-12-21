// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Rust port of Bannerlator's `winlator/lsfg/lsfg_shaders.{hpp,cpp}` (ported from WinNative,
// GPL-3.0-or-later; LSFG port credited to Camille LaVey / the Eden Emulator Project, following
// upstream lsfg-vk). The 25 modules come from the user's own Lossless.dll via the app-built
// cache and are created from those words unchanged.

use std::collections::BTreeMap;

use ash::vk;

use super::cache::{self, Variant, SHADER_COUNT};
use super::common::Ctx;
use crate::log::{lcat, ERROR, INFO};

const TAG: &str = "LsfgShaders";

pub struct Shaders {
    modules: BTreeMap<u32, vk::ShaderModule>,
}

impl Shaders {
    /// Load the cache and create every 3.1 module; `spirv_target` lowers modules above it (never
    /// on a 1.3+ device). `half`: use the cache's half-precision copy of a module where it has one
    /// (BANNER_LSFG31_FP16=1 on a device with shaderFloat16). None on any failure (logged as
    /// Classic logs it). The returned set keeps the LSFG 4 words (its 3.1 modules are moved out);
    /// the count is how many modules run half precision.
    pub fn new(ctx: &Ctx, cache_path: &str, spirv_target: u32, half: bool) -> Option<(Shaders, cache::ModuleSet, u32)> {
        let mut set = match cache::load(cache_path) {
            Ok(s) => s,
            Err(st) => {
                lcat!(ERROR, TAG, "Shader cache unusable ({})", cache::status_name(st));
                return None;
            }
        };
        let mut used = 0u32;
        if half {
            for h in std::mem::take(&mut set.v31_fp16) {
                if let Some(m) = set.modules.iter_mut().find(|m| m.id == h.id) {
                    m.words = h.words;
                    used += 1;
                }
            }
        }
        let sh = Self::from_set(ctx, &mut set, spirv_target)?;
        set.modules.clear();
        set.v31_fp16.clear();
        Some((sh, set, used))
    }

    fn from_set(ctx: &Ctx, set: &mut cache::ModuleSet, spirv_target: u32) -> Option<Shaders> {
        let mut lowered = 0u32;
        for m in &mut set.modules {
            let declared = m.words.get(1).copied().unwrap_or(0);
            if m.words.len() > 1 && declared > spirv_target {
                if set.variant != Variant::DxbcTranslated {
                    lcat!(
                        ERROR,
                        TAG,
                        "shader {}: precompiled SPIR-V 0x{:x} is above this device's 0x{:x}; not lowering",
                        m.id,
                        declared,
                        spirv_target
                    );
                    return None;
                }
                if !cache::downgrade_spirv(&mut m.words, spirv_target) {
                    lcat!(ERROR, TAG, "shader {}: could not lower SPIR-V 0x{:x} to 0x{:x}", m.id, declared, spirv_target);
                    return None;
                }
                lowered += 1;
            }
        }
        if lowered > 0 {
            lcat!(INFO, TAG, "Lowered {} modules to SPIR-V 0x{:x} for this device", lowered, spirv_target);
        }
        let mut sh = Shaders { modules: BTreeMap::new() };
        for m in &set.modules {
            let ci = vk::ShaderModuleCreateInfo::default().code(&m.words);
            // SAFETY: valid device; `m.words` is a complete SPIR-V module from the cache.
            match unsafe { ctx.dev.create_shader_module(&ci, None) } {
                Ok(h) => {
                    sh.modules.insert(m.id, h);
                }
                Err(_) => {
                    lcat!(ERROR, TAG, "vkCreateShaderModule failed for shader {}", m.id);
                    sh.destroy(&ctx.dev);
                    return None;
                }
            }
        }
        if sh.modules.len() != SHADER_COUNT {
            lcat!(ERROR, TAG, "Expected {} shader modules, got {}", SHADER_COUNT, sh.modules.len());
            sh.destroy(&ctx.dev);
            return None;
        }
        lcat!(INFO, TAG, "Created {} LSFG shader modules, variant={}", sh.modules.len(), set.variant.name());
        Some(sh)
    }

    pub fn get(&self, id: u32) -> Option<vk::ShaderModule> {
        self.modules.get(&id).copied()
    }

    pub fn destroy(&mut self, dev: &ash::Device) {
        for m in self.modules.values() {
            // SAFETY: module created on `dev`; pipelines built from it keep their own copy.
            unsafe { dev.destroy_shader_module(*m, None) };
        }
        self.modules.clear();
    }
}
