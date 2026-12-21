// SPDX-License-Identifier: GPL-3.0-or-later
//! Capability gate for compositor-side LSFG (port of `winlator/lsfg/lsfg_probe.{h,cpp}`).
//!
//! The Lossless Scaling chain is 25 compute shaders that DXVK's DXBC translator emits as
//! SPIR-V 1.6 with OpCapability VulkanMemoryModel and StorageImageWriteWithoutFormat:
//! * SPIR-V 1.6 will not load on a Vulkan 1.1 device, so the DEVICE must report 1.3+ (the
//!   experimental 1.1/1.2 compat path is never taken here: `allow_vk11 = false`, the
//!   compositor only runs on Turnip, which reports 1.3+);
//! * vulkanMemoryModel, shaderStorageImageWriteWithoutFormat and
//!   shaderStorageImageExtendedFormats must be ENABLED at device creation;
//! * `generate` writes a storage image, so the ring format is probed separately.
//!
//! LSFG 4 needs the same, plus format-less storage writes on its internal formats (MAKO
//! lsfg40.cpp:118-122) and, for its half-precision shaders (OpCapability Float16), shaderFloat16
//! enabled at device creation.

use ash::vk;

use super::cache::{SPIRV_14, SPIRV_15, SPIRV_16};

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct FeatureSupport {
    pub queried: bool,
    pub api_at_least_13: bool,
    pub vulkan_memory_model: bool,
    pub vulkan_memory_model_device_scope: bool,
    pub storage_image_write_without_format: bool,
    pub storage_image_extended_formats: bool,
    pub device_api_version: u32,
    pub extension_path: bool,
    pub has_spirv14: bool,
    pub has_float_controls: bool,
    pub has_memory_model_ext: bool,
    pub spirv_target: u32,
    /// shaderFloat16 (Vulkan 1.2 features): the half-precision LSFG 4 shaders need it enabled.
    pub shader_float16: bool,
}

impl FeatureSupport {
    pub fn new() -> Self {
        FeatureSupport { spirv_target: SPIRV_16, ..Default::default() }
    }
    pub fn device_gates_pass(&self) -> bool {
        self.queried
            && (self.api_at_least_13 || self.extension_path)
            && self.vulkan_memory_model
            && self.storage_image_write_without_format
            && self.storage_image_extended_formats
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Caps {
    pub features: FeatureSupport,
    pub features_enabled: bool,
    pub storage_on_swapchain_format: bool,
    pub linear_blit_on_swapchain_format: bool,
    pub probed_format: vk::Format,
    pub reason: String,
    /// LSFG 4: first internal format without format-less storage writes (None = all have them).
    pub lsfg4_missing_format: Option<vk::Format>,
    /// LSFG 4 on HDR frames: RGBA16F has format-less storage writes.
    pub lsfg4_rgba16f: bool,
}

impl Default for Caps {
    fn default() -> Self {
        Caps {
            features: FeatureSupport::new(),
            features_enabled: false,
            storage_on_swapchain_format: false,
            linear_blit_on_swapchain_format: false,
            probed_format: vk::Format::UNDEFINED,
            reason: "not probed".to_owned(),
            lsfg4_missing_format: None,
            lsfg4_rgba16f: false,
        }
    }
}

impl Caps {
    pub fn supported(&self) -> bool {
        self.features_enabled && self.features.device_gates_pass() && self.storage_on_swapchain_format
    }
}

fn has_extension(exts: &[vk::ExtensionProperties], name: &std::ffi::CStr) -> bool {
    exts.iter().any(|e| e.extension_name_as_c_str().is_ok_and(|n| n == name))
}

/// What the device offers. `features2_resolved` = `vkGetPhysicalDeviceFeatures2` resolved
/// through vkGetInstanceProcAddr (ash would install a panicking stub otherwise).
pub fn query_features(
    instance: &ash::Instance,
    features2_resolved: bool,
    pd: vk::PhysicalDevice,
    exts: &[vk::ExtensionProperties],
    allow_vk11: bool,
) -> FeatureSupport {
    let mut fs = FeatureSupport::new();
    if pd == vk::PhysicalDevice::null() {
        return fs;
    }
    // SAFETY: valid instance and physical device handed in by the compositor.
    let props = unsafe { instance.get_physical_device_properties(pd) };
    fs.device_api_version = props.api_version;
    fs.api_at_least_13 = props.api_version >= vk::API_VERSION_1_3;
    if !features2_resolved {
        return fs;
    }
    let below12 = props.api_version < vk::API_VERSION_1_2;
    if below12 {
        if !allow_vk11 {
            return fs;
        }
        fs.has_spirv14 = has_extension(exts, ash::khr::spirv_1_4::NAME);
        fs.has_float_controls = has_extension(exts, ash::khr::shader_float_controls::NAME);
        fs.has_memory_model_ext = has_extension(exts, ash::khr::vulkan_memory_model::NAME);
        if !fs.has_spirv14 || !fs.has_float_controls || !fs.has_memory_model_ext {
            fs.queried = true;
            return fs;
        }
        fs.extension_path = true;
        fs.spirv_target = SPIRV_14;
    } else if !fs.api_at_least_13 && allow_vk11 {
        fs.extension_path = true;
        fs.spirv_target = SPIRV_15;
    }

    let mut v12 = vk::PhysicalDeviceVulkan12Features::default();
    let mut mm = vk::PhysicalDeviceVulkanMemoryModelFeatures::default();
    let (vmm, vmm_ds, f16, f) = if below12 {
        let mut f2 = vk::PhysicalDeviceFeatures2::default().push_next(&mut mm);
        // SAFETY: Features2 resolved (checked above); the chain lives on this stack frame.
        unsafe { instance.get_physical_device_features2(pd, &mut f2) };
        let f = f2.features;
        (mm.vulkan_memory_model, mm.vulkan_memory_model_device_scope, vk::FALSE, f)
    } else {
        let mut f2 = vk::PhysicalDeviceFeatures2::default().push_next(&mut v12);
        // SAFETY: as above.
        unsafe { instance.get_physical_device_features2(pd, &mut f2) };
        let f = f2.features;
        (v12.vulkan_memory_model, v12.vulkan_memory_model_device_scope, v12.shader_float16, f)
    };
    fs.queried = true;
    fs.shader_float16 = f16 == vk::TRUE;
    fs.vulkan_memory_model = vmm == vk::TRUE;
    fs.vulkan_memory_model_device_scope = vmm_ds == vk::TRUE;
    fs.storage_image_write_without_format = f.shader_storage_image_write_without_format == vk::TRUE;
    fs.storage_image_extended_formats = f.shader_storage_image_extended_formats == vk::TRUE;
    fs
}

fn format_features(instance: &ash::Instance, pd: vk::PhysicalDevice, fmt: vk::Format) -> vk::FormatFeatureFlags {
    if pd == vk::PhysicalDevice::null() || fmt == vk::Format::UNDEFINED {
        return vk::FormatFeatureFlags::empty();
    }
    // SAFETY: valid instance and physical device.
    unsafe { instance.get_physical_device_format_properties(pd, fmt) }.optimal_tiling_features
}

/// The format may be the source of a LINEAR blit.
pub fn probe_linear_blit(instance: &ash::Instance, pd: vk::PhysicalDevice, fmt: vk::Format) -> bool {
    format_features(instance, pd, fmt).contains(vk::FormatFeatureFlags::SAMPLED_IMAGE_FILTER_LINEAR)
}

/// STORAGE | SAMPLED | COLOR_ATTACHMENT | BLIT_SRC | BLIT_DST with optimal tiling.
pub fn probe_storage_format(instance: &ash::Instance, pd: vk::PhysicalDevice, fmt: vk::Format) -> bool {
    let need = vk::FormatFeatureFlags::STORAGE_IMAGE
        | vk::FormatFeatureFlags::SAMPLED_IMAGE
        | vk::FormatFeatureFlags::COLOR_ATTACHMENT
        | vk::FormatFeatureFlags::BLIT_SRC
        | vk::FormatFeatureFlags::BLIT_DST;
    format_features(instance, pd, fmt).contains(need)
}

/// LSFG 4's internal formats: every stage writes them as storage images without a declared
/// format (MAKO lsfg40.cpp:117-122). The input format (RGBA8, or RGBA16F on HDR frames) is
/// checked per chain.
pub const LSFG4_INTERNAL_FORMATS: [vk::Format; 4] =
    [vk::Format::R8G8B8A8_UNORM, vk::Format::R16G16_SFLOAT, vk::Format::R16_SFLOAT, vk::Format::R8_UNORM];

/// SAMPLED_IMAGE and STORAGE_WRITE_WITHOUT_FORMAT with optimal tiling (VkFormatProperties3, core
/// in Vulkan 1.3; the instance is 1.3 on this path).
pub fn storage_write_without_format(instance: &ash::Instance, pd: vk::PhysicalDevice, fmt: vk::Format) -> bool {
    if pd == vk::PhysicalDevice::null() || fmt == vk::Format::UNDEFINED {
        return false;
    }
    let mut p3 = vk::FormatProperties3::default();
    let mut p2 = vk::FormatProperties2::default().push_next(&mut p3);
    // SAFETY: valid instance and physical device; the chain lives on this stack frame.
    unsafe { instance.get_physical_device_format_properties2(pd, fmt, &mut p2) };
    let need = vk::FormatFeatureFlags2::SAMPLED_IMAGE | vk::FormatFeatureFlags2::STORAGE_WRITE_WITHOUT_FORMAT;
    p3.optimal_tiling_features.contains(need)
}

/// Fill `caps.reason` with the first gate that failed, or "supported (…)".
pub fn explain(caps: &mut Caps) {
    let f = &caps.features;
    let why: Option<&str> = if !f.queried {
        Some(if f.device_api_version < vk::API_VERSION_1_2 {
            "device Vulkan version below 1.2"
        } else {
            "vkGetPhysicalDeviceFeatures2 unavailable"
        })
    } else if !f.api_at_least_13 && !f.extension_path {
        Some(if f.device_api_version < vk::API_VERSION_1_2 {
            if !f.has_spirv14 {
                "Vulkan 1.1 driver lacks VK_KHR_spirv_1_4"
            } else if !f.has_float_controls {
                "Vulkan 1.1 driver lacks VK_KHR_shader_float_controls"
            } else {
                "Vulkan 1.1 driver lacks VK_KHR_vulkan_memory_model"
            }
        } else {
            "device Vulkan version below 1.3 (SPIR-V 1.6 will not load)"
        })
    } else if !f.vulkan_memory_model {
        Some("driver lacks vulkanMemoryModel")
    } else if !f.storage_image_write_without_format {
        Some("driver lacks shaderStorageImageWriteWithoutFormat")
    } else if !f.storage_image_extended_formats {
        Some("driver lacks shaderStorageImageExtendedFormats")
    } else if !caps.features_enabled {
        Some("required features not enabled at device creation")
    } else if !caps.storage_on_swapchain_format {
        Some("swapchain format is not storage-image capable")
    } else {
        None
    };
    let mut reason = match why {
        Some(w) => format!("unsupported: {w}"),
        None => format!(
            "supported (device Vulkan {}.{}.{}{}, fmt {})",
            vk::api_version_major(f.device_api_version),
            vk::api_version_minor(f.device_api_version),
            vk::api_version_patch(f.device_api_version),
            if f.extension_path { " via extensions, SPIR-V lowered" } else { "" },
            caps.probed_format.as_raw()
        ),
    };
    // Classic's reason buffer is char[160].
    if reason.len() > 159 {
        let mut cut = 159;
        while !reason.is_char_boundary(cut) {
            cut -= 1;
        }
        reason.truncate(cut);
    }
    caps.reason = reason;
}

#[cfg(test)]
mod tests {
    use super::*;

    fn passing() -> Caps {
        Caps {
            features: FeatureSupport {
                queried: true,
                api_at_least_13: true,
                vulkan_memory_model: true,
                vulkan_memory_model_device_scope: true,
                storage_image_write_without_format: true,
                storage_image_extended_formats: true,
                device_api_version: vk::make_api_version(0, 1, 4, 335),
                ..FeatureSupport::new()
            },
            features_enabled: true,
            storage_on_swapchain_format: true,
            linear_blit_on_swapchain_format: true,
            probed_format: vk::Format::R8G8B8A8_UNORM,
            reason: String::new(),
            lsfg4_missing_format: None,
            lsfg4_rgba16f: true,
        }
    }

    #[test]
    fn explain_strings_match_classic() {
        let mut c = passing();
        assert!(c.supported());
        explain(&mut c);
        assert_eq!(c.reason, "supported (device Vulkan 1.4.335, fmt 37)");
        let mut c = passing();
        c.features.vulkan_memory_model = false;
        explain(&mut c);
        assert_eq!(c.reason, "unsupported: driver lacks vulkanMemoryModel");
        let mut c = passing();
        c.features_enabled = false;
        explain(&mut c);
        assert_eq!(c.reason, "unsupported: required features not enabled at device creation");
        let mut c = passing();
        c.features.api_at_least_13 = false;
        c.features.device_api_version = vk::make_api_version(0, 1, 2, 0);
        explain(&mut c);
        assert_eq!(c.reason, "unsupported: device Vulkan version below 1.3 (SPIR-V 1.6 will not load)");
        let mut c = Caps::default();
        assert_eq!(c.reason, "not probed");
        explain(&mut c);
        assert_eq!(c.reason, "unsupported: device Vulkan version below 1.2");
        let mut c = passing();
        c.storage_on_swapchain_format = false;
        assert!(!c.supported());
        explain(&mut c);
        assert_eq!(c.reason, "unsupported: swapchain format is not storage-image capable");
    }
}
