//! Vulkan 1.2 / 1.3 features on a driver that reports an older apiVersion while the game is shown a newer
//! one (WRAPPER_VK_VERSION raise; the app sets 1.3 for old Mali / Adreno blobs that report 1.1).
//!
//! The Classic adapter got this from Mesa's runtime: it queried every per-extension feature struct and
//! vk_common_GetPhysicalDeviceFeatures2 then filled VkPhysicalDeviceVulkan12/13Features from them, so DXVK
//! 2.x saw dynamicRendering, synchronization2 and friends on a 1.1 driver that has the extensions. That is
//! done here too (`fill`). At vkCreateDevice Classic dropped the Vulkan12/13Features structs the driver
//! cannot read, so those features were never enabled; here they are handed to the driver as the
//! per-extension structs, with the extensions enabled (`demote`). Nothing of this runs when the driver's
//! own apiVersion is high enough (Adreno: Turnip reports 1.4).

use crate::instance::PhysicalDevice;
use ash::vk;
use std::any::Any;
use std::collections::HashSet;
use std::ffi::c_void;

macro_rules! promoted {
    ($fill:ident, $demote:ident, $Core:ident, [$( $ext:literal => $T:ident { $($f:ident),+ } ),+ $(,)?]) => {
        /// OR the driver's per-extension features into the app's core struct.
        ///
        /// # Safety
        /// `real` must be a valid driver physical device and `get2` its vkGetPhysicalDeviceFeatures2.
        pub unsafe fn $fill(exts: &HashSet<String>, get2: vk::PFN_vkGetPhysicalDeviceFeatures2, real: vk::PhysicalDevice, core: &mut vk::$Core) {
            $(
                if exts.contains($ext) {
                    let mut s = vk::$T::default();
                    let mut f2 = vk::PhysicalDeviceFeatures2 { p_next: &mut s as *mut _ as *mut c_void, ..Default::default() };
                    // SAFETY: valid driver call with our own chain.
                    unsafe { get2(real, &mut f2) };
                    $( if s.$f != vk::FALSE { core.$f = vk::TRUE; } )+
                }
            )+
        }

        /// The per-extension structs (and extension names) carrying what `core` asks for.
        pub fn $demote(exts: &HashSet<String>, core: &vk::$Core, present: &dyn Fn(vk::StructureType) -> bool, out: &mut Demoted) {
            use vk::TaggedStructure;
            $(
                if exts.contains($ext) && !present(vk::$T::STRUCTURE_TYPE) {
                    let mut s = vk::$T::default();
                    let mut any = false;
                    $( if core.$f != vk::FALSE { s.$f = vk::TRUE; any = true; } )+
                    if any {
                        out.push($ext, Box::new(s));
                    }
                }
            )+
        }
    };
}

promoted!(fill_v12, demote_v12, PhysicalDeviceVulkan12Features, [
    "VK_KHR_8bit_storage" => PhysicalDevice8BitStorageFeatures {
        storage_buffer8_bit_access, uniform_and_storage_buffer8_bit_access, storage_push_constant8 },
    "VK_KHR_shader_atomic_int64" => PhysicalDeviceShaderAtomicInt64Features { shader_buffer_int64_atomics, shader_shared_int64_atomics },
    "VK_KHR_shader_float16_int8" => PhysicalDeviceShaderFloat16Int8Features { shader_float16, shader_int8 },
    "VK_EXT_descriptor_indexing" => PhysicalDeviceDescriptorIndexingFeatures {
        shader_input_attachment_array_dynamic_indexing, shader_uniform_texel_buffer_array_dynamic_indexing,
        shader_storage_texel_buffer_array_dynamic_indexing, shader_uniform_buffer_array_non_uniform_indexing,
        shader_sampled_image_array_non_uniform_indexing, shader_storage_buffer_array_non_uniform_indexing,
        shader_storage_image_array_non_uniform_indexing, shader_input_attachment_array_non_uniform_indexing,
        shader_uniform_texel_buffer_array_non_uniform_indexing, shader_storage_texel_buffer_array_non_uniform_indexing,
        descriptor_binding_uniform_buffer_update_after_bind, descriptor_binding_sampled_image_update_after_bind,
        descriptor_binding_storage_image_update_after_bind, descriptor_binding_storage_buffer_update_after_bind,
        descriptor_binding_uniform_texel_buffer_update_after_bind, descriptor_binding_storage_texel_buffer_update_after_bind,
        descriptor_binding_update_unused_while_pending, descriptor_binding_partially_bound,
        descriptor_binding_variable_descriptor_count, runtime_descriptor_array },
    "VK_EXT_scalar_block_layout" => PhysicalDeviceScalarBlockLayoutFeatures { scalar_block_layout },
    "VK_KHR_imageless_framebuffer" => PhysicalDeviceImagelessFramebufferFeatures { imageless_framebuffer },
    "VK_KHR_uniform_buffer_standard_layout" => PhysicalDeviceUniformBufferStandardLayoutFeatures { uniform_buffer_standard_layout },
    "VK_KHR_shader_subgroup_extended_types" => PhysicalDeviceShaderSubgroupExtendedTypesFeatures { shader_subgroup_extended_types },
    "VK_KHR_separate_depth_stencil_layouts" => PhysicalDeviceSeparateDepthStencilLayoutsFeatures { separate_depth_stencil_layouts },
    "VK_EXT_host_query_reset" => PhysicalDeviceHostQueryResetFeatures { host_query_reset },
    "VK_KHR_timeline_semaphore" => PhysicalDeviceTimelineSemaphoreFeatures { timeline_semaphore },
    "VK_KHR_buffer_device_address" => PhysicalDeviceBufferDeviceAddressFeatures {
        buffer_device_address, buffer_device_address_capture_replay, buffer_device_address_multi_device },
    "VK_KHR_vulkan_memory_model" => PhysicalDeviceVulkanMemoryModelFeatures {
        vulkan_memory_model, vulkan_memory_model_device_scope, vulkan_memory_model_availability_visibility_chains },
]);

promoted!(fill_v13, demote_v13, PhysicalDeviceVulkan13Features, [
    "VK_EXT_image_robustness" => PhysicalDeviceImageRobustnessFeatures { robust_image_access },
    "VK_EXT_inline_uniform_block" => PhysicalDeviceInlineUniformBlockFeatures {
        inline_uniform_block, descriptor_binding_inline_uniform_block_update_after_bind },
    "VK_EXT_pipeline_creation_cache_control" => PhysicalDevicePipelineCreationCacheControlFeatures { pipeline_creation_cache_control },
    "VK_EXT_private_data" => PhysicalDevicePrivateDataFeatures { private_data },
    "VK_EXT_shader_demote_to_helper_invocation" => PhysicalDeviceShaderDemoteToHelperInvocationFeatures { shader_demote_to_helper_invocation },
    "VK_KHR_shader_terminate_invocation" => PhysicalDeviceShaderTerminateInvocationFeatures { shader_terminate_invocation },
    "VK_EXT_subgroup_size_control" => PhysicalDeviceSubgroupSizeControlFeatures { subgroup_size_control, compute_full_subgroups },
    "VK_KHR_synchronization2" => PhysicalDeviceSynchronization2Features { synchronization2 },
    "VK_EXT_texture_compression_astc_hdr" => PhysicalDeviceTextureCompressionASTCHDRFeatures { texture_compression_astc_hdr },
    "VK_KHR_zero_initialize_workgroup_memory" => PhysicalDeviceZeroInitializeWorkgroupMemoryFeatures { shader_zero_initialize_workgroup_memory },
    "VK_KHR_dynamic_rendering" => PhysicalDeviceDynamicRenderingFeatures { dynamic_rendering },
    "VK_KHR_shader_integer_dot_product" => PhysicalDeviceShaderIntegerDotProductFeatures { shader_integer_dot_product },
    "VK_KHR_maintenance4" => PhysicalDeviceMaintenance4Features { maintenance4 },
]);

/// Per-extension feature structs built for vkCreateDevice; kept alive for the call.
#[derive(Default)]
pub struct Demoted {
    nodes: Vec<(*mut vk::BaseOutStructure<'static>, Box<dyn Any>)>,
    pub exts: Vec<String>,
}

impl Demoted {
    fn push<T: Any>(&mut self, ext: &str, mut b: Box<T>) {
        let p = &mut *b as *mut T as *mut vk::BaseOutStructure<'static>;
        self.nodes.push((p, b));
        if !self.exts.iter().any(|e| e == ext) {
            self.exts.push(ext.to_string());
        }
    }

    pub fn is_empty(&self) -> bool {
        self.nodes.is_empty()
    }

    /// Our structs chained in front of `head`; the new head.
    pub fn link(&self, head: *const c_void) -> *const c_void {
        let mut h = head as *mut vk::BaseOutStructure<'static>;
        for (p, _) in self.nodes.iter().rev() {
            // SAFETY: our own boxed structs, alive as long as self.
            unsafe { (**p).p_next = h };
            h = *p;
        }
        h as *const c_void
    }
}

/// What vkCreateDevice hands the driver instead of Vulkan12/13Features it cannot read.
///
/// # Safety
/// `chain` must be the app's valid create-info chain.
pub unsafe fn demote(p: &PhysicalDevice, chain: *const c_void) -> Demoted {
    let mut d = Demoted::default();
    let present = |st: vk::StructureType| -> bool {
        // SAFETY: valid app chain.
        unsafe { crate::util::chain_iter(chain).any(|s| (*s).s_type == st) }
    };
    // SAFETY: valid app chain.
    unsafe {
        if p.api_version < vk::API_VERSION_1_2 {
            if let Some(v) = crate::util::find::<vk::PhysicalDeviceVulkan12Features>(chain) {
                demote_v12(&p.driver_exts, v, &present, &mut d);
            }
        }
        if p.api_version < vk::API_VERSION_1_3 {
            if let Some(v) = crate::util::find::<vk::PhysicalDeviceVulkan13Features>(chain) {
                demote_v13(&p.driver_exts, v, &present, &mut d);
            }
        }
    }
    d
}

/// Fill the app's Vulkan12/13Features from the per-extension structs when the driver is below 1.2/1.3.
///
/// # Safety
/// `next` must be a valid output chain.
pub unsafe fn fill(p: &PhysicalDevice, next: *mut c_void) {
    if p.api_version >= vk::API_VERSION_1_3 {
        return;
    }
    let Some(get2) = p.instance().f.get_features2 else { return };
    // SAFETY: valid output chain.
    unsafe {
        for s in crate::util::chain_iter_mut(next) {
            match (*s).s_type {
                vk::StructureType::PHYSICAL_DEVICE_VULKAN_1_2_FEATURES if p.api_version < vk::API_VERSION_1_2 => {
                    fill_v12(&p.driver_exts, get2, p.real, &mut *(s as *mut vk::PhysicalDeviceVulkan12Features));
                }
                vk::StructureType::PHYSICAL_DEVICE_VULKAN_1_3_FEATURES => {
                    fill_v13(&p.driver_exts, get2, p.real, &mut *(s as *mut vk::PhysicalDeviceVulkan13Features));
                }
                _ => {}
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn demote_builds_extension_structs() {
        let exts: HashSet<String> = ["VK_KHR_dynamic_rendering", "VK_KHR_synchronization2"].iter().map(|s| s.to_string()).collect();
        let core = vk::PhysicalDeviceVulkan13Features {
            dynamic_rendering: vk::TRUE,
            synchronization2: vk::TRUE,
            maintenance4: vk::TRUE,
            ..Default::default()
        };
        let mut d = Demoted::default();
        demote_v13(&exts, &core, &|_| false, &mut d);
        assert_eq!(d.exts, vec!["VK_KHR_synchronization2", "VK_KHR_dynamic_rendering"]);
        let head = d.link(std::ptr::null());
        // SAFETY: our own chain.
        let types: Vec<_> = unsafe { crate::util::chain_iter(head).map(|s| (*s).s_type).collect() };
        assert_eq!(types, vec![vk::StructureType::PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES, vk::StructureType::PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES]);
        // SAFETY: as above.
        let dr = unsafe { crate::util::find::<vk::PhysicalDeviceDynamicRenderingFeatures>(head) }.unwrap();
        assert_eq!(dr.dynamic_rendering, vk::TRUE);
        // Already in the app's chain: not added twice.
        let mut d2 = Demoted::default();
        demote_v13(&exts, &core, &|st| st == vk::StructureType::PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES, &mut d2);
        assert_eq!(d2.exts, vec!["VK_KHR_synchronization2"]);
    }
}
