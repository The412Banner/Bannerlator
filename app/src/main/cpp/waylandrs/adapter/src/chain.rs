//! Rebuilding a create-info pNext chain without writing into the app's structures: nodes of known
//! size are copied, nodes to drop are left out, and an unknown node whose successor changes gets its
//! pNext patched for the duration of the call only (restored on drop). The Classic adapter edited the
//! app's chain in place for good.

use crate::util;
use ash::vk;
use std::ffi::c_void;

macro_rules! feature_structs {
    ($($t:ident),* $(,)?) => {
        /// Size of a feature structure (sType + pNext + VkBool32 fields only), if known.
        pub fn feature_size(s: vk::StructureType) -> Option<usize> {
            use ash::vk::TaggedStructure;
            $( if s == vk::$t::STRUCTURE_TYPE { return Some(std::mem::size_of::<vk::$t<'static>>()); } )*
            None
        }
    };
}

feature_structs!(
    PhysicalDeviceFeatures2,
    PhysicalDeviceVulkan11Features,
    PhysicalDeviceVulkan12Features,
    PhysicalDeviceVulkan13Features,
    PhysicalDevice16BitStorageFeatures,
    PhysicalDevice8BitStorageFeatures,
    PhysicalDeviceMultiviewFeatures,
    PhysicalDeviceVariablePointersFeatures,
    PhysicalDeviceProtectedMemoryFeatures,
    PhysicalDeviceSamplerYcbcrConversionFeatures,
    PhysicalDeviceShaderDrawParametersFeatures,
    PhysicalDeviceShaderFloat16Int8Features,
    PhysicalDeviceDescriptorIndexingFeatures,
    PhysicalDeviceScalarBlockLayoutFeatures,
    PhysicalDeviceImagelessFramebufferFeatures,
    PhysicalDeviceUniformBufferStandardLayoutFeatures,
    PhysicalDeviceShaderSubgroupExtendedTypesFeatures,
    PhysicalDeviceSeparateDepthStencilLayoutsFeatures,
    PhysicalDeviceHostQueryResetFeatures,
    PhysicalDeviceTimelineSemaphoreFeatures,
    PhysicalDeviceBufferDeviceAddressFeatures,
    PhysicalDeviceVulkanMemoryModelFeatures,
    PhysicalDeviceShaderAtomicInt64Features,
    PhysicalDeviceDynamicRenderingFeatures,
    PhysicalDeviceSynchronization2Features,
    PhysicalDeviceMaintenance4Features,
    PhysicalDeviceShaderIntegerDotProductFeatures,
    PhysicalDeviceShaderTerminateInvocationFeatures,
    PhysicalDeviceShaderDemoteToHelperInvocationFeatures,
    PhysicalDeviceSubgroupSizeControlFeatures,
    PhysicalDeviceInlineUniformBlockFeatures,
    PhysicalDeviceTextureCompressionASTCHDRFeatures,
    PhysicalDeviceZeroInitializeWorkgroupMemoryFeatures,
    PhysicalDeviceImageRobustnessFeatures,
    PhysicalDevicePipelineCreationCacheControlFeatures,
    PhysicalDevicePrivateDataFeatures,
    PhysicalDeviceTransformFeedbackFeaturesEXT,
    PhysicalDeviceDepthClipEnableFeaturesEXT,
    PhysicalDeviceDepthClipControlFeaturesEXT,
    PhysicalDeviceCustomBorderColorFeaturesEXT,
    PhysicalDeviceRobustness2FeaturesEXT,
    PhysicalDeviceExtendedDynamicStateFeaturesEXT,
    PhysicalDeviceExtendedDynamicState2FeaturesEXT,
    PhysicalDeviceExtendedDynamicState3FeaturesEXT,
    PhysicalDeviceVertexAttributeDivisorFeaturesKHR,
    PhysicalDeviceLineRasterizationFeaturesKHR,
    PhysicalDeviceIndexTypeUint8FeaturesKHR,
    PhysicalDeviceMemoryPriorityFeaturesEXT,
    PhysicalDevicePageableDeviceLocalMemoryFeaturesEXT,
    PhysicalDeviceGraphicsPipelineLibraryFeaturesEXT,
    PhysicalDeviceShaderModuleIdentifierFeaturesEXT,
    PhysicalDeviceNonSeamlessCubeMapFeaturesEXT,
    PhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT,
    PhysicalDeviceFragmentShaderInterlockFeaturesEXT,
    PhysicalDeviceDescriptorBufferFeaturesEXT,
    PhysicalDeviceMutableDescriptorTypeFeaturesEXT,
    PhysicalDeviceMeshShaderFeaturesEXT,
    PhysicalDeviceFragmentShadingRateFeaturesKHR,
    PhysicalDeviceRayQueryFeaturesKHR,
    PhysicalDeviceAccelerationStructureFeaturesKHR,
    PhysicalDeviceRayTracingPipelineFeaturesKHR,
    PhysicalDeviceRayTracingMaintenance1FeaturesKHR,
    PhysicalDeviceMaintenance5FeaturesKHR,
    PhysicalDeviceMaintenance6FeaturesKHR,
    PhysicalDevicePresentIdFeaturesKHR,
    PhysicalDevicePresentWaitFeaturesKHR,
    PhysicalDeviceSwapchainMaintenance1FeaturesEXT,
    PhysicalDeviceMapMemoryPlacedFeaturesEXT,
    PhysicalDeviceDynamicRenderingLocalReadFeaturesKHR,
    PhysicalDevicePipelineRobustnessFeaturesEXT,
    PhysicalDeviceHostImageCopyFeaturesEXT,
    PhysicalDeviceDepthBiasControlFeaturesEXT,
    PhysicalDeviceDepthClampZeroOneFeaturesEXT,
    PhysicalDeviceImage2DViewOf3DFeaturesEXT,
    PhysicalDeviceImageViewMinLodFeaturesEXT,
    PhysicalDeviceMultiDrawFeaturesEXT,
    PhysicalDevicePrimitiveTopologyListRestartFeaturesEXT,
    PhysicalDeviceProvokingVertexFeaturesEXT,
    PhysicalDeviceShaderAtomicFloatFeaturesEXT,
    PhysicalDeviceShaderAtomicFloat2FeaturesEXT,
    PhysicalDeviceShaderImageAtomicInt64FeaturesEXT,
    PhysicalDeviceColorWriteEnableFeaturesEXT,
    PhysicalDeviceBorderColorSwizzleFeaturesEXT,
    PhysicalDevice4444FormatsFeaturesEXT,
    PhysicalDeviceYcbcr2Plane444FormatsFeaturesEXT,
    PhysicalDeviceTexelBufferAlignmentFeaturesEXT,
    PhysicalDeviceFragmentDensityMapFeaturesEXT,
    PhysicalDeviceVertexInputDynamicStateFeaturesEXT,
    PhysicalDeviceDynamicRenderingUnusedAttachmentsFeaturesEXT,
    PhysicalDeviceLegacyDitheringFeaturesEXT,
    PhysicalDeviceRGBA10X6FormatsFeaturesEXT,
    PhysicalDeviceImageCompressionControlFeaturesEXT,
    PhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT,
    PhysicalDeviceMultisampledRenderToSingleSampledFeaturesEXT,
    PhysicalDeviceShaderObjectFeaturesEXT,
    PhysicalDeviceGlobalPriorityQueryFeaturesKHR,
    PhysicalDeviceCooperativeMatrixFeaturesKHR,
    PhysicalDeviceFragmentShaderBarycentricFeaturesKHR,
    PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR,
    PhysicalDeviceShaderSubgroupUniformControlFlowFeaturesKHR,
    PhysicalDeviceShaderClockFeaturesKHR,
    PhysicalDeviceFaultFeaturesEXT,
    PhysicalDeviceAddressBindingReportFeaturesEXT,
    PhysicalDeviceFrameBoundaryFeaturesEXT,
    PhysicalDeviceNestedCommandBufferFeaturesEXT,
    PhysicalDeviceShaderSubgroupRotateFeaturesKHR,
    PhysicalDeviceShaderFloatControls2FeaturesKHR,
    PhysicalDeviceShaderExpectAssumeFeaturesKHR,
    PhysicalDeviceShaderMaximalReconvergenceFeaturesKHR,
    PhysicalDeviceShaderQuadControlFeaturesKHR,
    PhysicalDeviceComputeShaderDerivativesFeaturesNV,
);

const HEADER: usize = 16; // sType (4) + padding (4) + pNext (8)

struct Node {
    ptr: *mut vk::BaseOutStructure<'static>,
    copied: bool,
}

/// A rebuilt chain. Keep it alive for the duration of the driver call.
pub struct Rebuilt {
    nodes: Vec<Node>,
    _arena: Vec<Vec<u64>>,
    patches: Vec<(*mut *mut vk::BaseOutStructure<'static>, *mut vk::BaseOutStructure<'static>)>,
    pub dropped: Vec<vk::StructureType>,
}

impl Rebuilt {
    pub fn head(&self) -> *const c_void {
        self.nodes.first().map(|n| n.ptr as *const c_void).unwrap_or(std::ptr::null())
    }

    fn relink(&mut self) {
        // Undo earlier patches first so they always restore the app's original value.
        self.restore();
        for i in 0..self.nodes.len() {
            let next = self.nodes.get(i + 1).map(|n| n.ptr).unwrap_or(std::ptr::null_mut());
            let n = &self.nodes[i];
            // SAFETY: node pointers are valid (our copies or the app's structs).
            unsafe {
                if n.copied {
                    (*n.ptr).p_next = next;
                } else if (*n.ptr).p_next != next {
                    let slot = &mut (*n.ptr).p_next as *mut *mut vk::BaseOutStructure<'static>;
                    self.patches.push((slot, *slot));
                    *slot = next;
                }
            }
        }
    }

    fn restore(&mut self) {
        for (slot, old) in self.patches.drain(..).rev() {
            // SAFETY: slot points into an app struct that outlives this call.
            unsafe { *slot = old };
        }
    }

    /// Copied feature structures (mutable, ours).
    pub fn copied_features(&self) -> impl Iterator<Item = (*mut vk::BaseOutStructure<'static>, usize)> + '_ {
        self.nodes.iter().filter(|n| n.copied).filter_map(|n| {
            // SAFETY: valid node.
            let st = unsafe { (*n.ptr).s_type };
            feature_size(st).map(|sz| (n.ptr, sz))
        })
    }

    /// Keep only feature structures (used by the last-resort retry).
    pub fn keep_only(&mut self, keep: impl Fn(vk::StructureType) -> bool) {
        // SAFETY: valid nodes.
        self.nodes.retain(|n| unsafe { keep((*n.ptr).s_type) });
        self.relink();
    }
}

impl Drop for Rebuilt {
    fn drop(&mut self) {
        self.restore();
    }
}

/// # Safety
/// `head` must be NULL or a valid input chain whose structs outlive the returned value.
pub unsafe fn rebuild(head: *const c_void, drop_if: impl Fn(vk::StructureType) -> bool) -> Rebuilt {
    let mut nodes = Vec::new();
    let mut arena = Vec::new();
    let mut dropped = Vec::new();
    // SAFETY: valid chain.
    unsafe {
        for s in util::chain_iter(head) {
            let st = (*s).s_type;
            if drop_if(st) {
                dropped.push(st);
                continue;
            }
            if let Some(sz) = feature_size(st) {
                let mut buf = vec![0u64; sz.div_ceil(8)];
                std::ptr::copy_nonoverlapping(s as *const u8, buf.as_mut_ptr() as *mut u8, sz);
                let ptr = buf.as_mut_ptr() as *mut vk::BaseOutStructure<'static>;
                arena.push(buf);
                nodes.push(Node { ptr, copied: true });
            } else {
                nodes.push(Node { ptr: s as *mut vk::BaseOutStructure<'static>, copied: false });
            }
        }
    }
    let mut r = Rebuilt { nodes, _arena: arena, patches: Vec::new(), dropped };
    r.relink();
    r
}

/// AND every VkBool32 of a feature structure (fields after the 16-byte header) with `supported`.
///
/// # Safety
/// Both pointers must point at `size` bytes of the same feature structure type.
pub unsafe fn and_features(dst: *mut u8, supported: *const u8, size: usize) -> u32 {
    let mut cleared = 0;
    let mut off = HEADER;
    while off + 4 <= size {
        // SAFETY: in bounds per caller.
        unsafe {
            let d = dst.add(off) as *mut u32;
            let s = *(supported.add(off) as *const u32);
            if *d != 0 && s == 0 {
                cleared += 1;
            }
            *d = if *d != 0 && s != 0 { 1 } else { 0 };
        }
        off += 4;
    }
    cleared
}

/// AND a plain VkPhysicalDeviceFeatures with the supported one.
pub fn and_core_features(dst: &mut vk::PhysicalDeviceFeatures, supported: &vk::PhysicalDeviceFeatures) -> u32 {
    let n = std::mem::size_of::<vk::PhysicalDeviceFeatures>() / 4;
    let d = dst as *mut _ as *mut u32;
    let s = supported as *const _ as *const u32;
    let mut cleared = 0;
    for i in 0..n {
        // SAFETY: VkPhysicalDeviceFeatures is n VkBool32 fields.
        unsafe {
            if *d.add(i) != 0 && *s.add(i) == 0 {
                cleared += 1;
                *d.add(i) = 0;
            }
        }
    }
    cleared
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn rebuild_drops_copies_and_restores() {
        let mut unknown = vk::BaseOutStructure { s_type: vk::StructureType::from_raw(1_999_999_001), p_next: std::ptr::null_mut(), ..Default::default() };
        let mut present = vk::PhysicalDevicePresentIdFeaturesKHR { present_id: vk::TRUE, ..Default::default() };
        let mut v12 = vk::PhysicalDeviceVulkan12Features { timeline_semaphore: vk::TRUE, ..Default::default() };
        // chain: v12 -> unknown -> present
        unknown.p_next = &mut present as *mut _ as *mut vk::BaseOutStructure<'static>;
        v12.p_next = &mut unknown as *mut _ as *mut c_void;
        let head = &v12 as *const _ as *const c_void;
        {
            // SAFETY: valid local chain.
            let r = unsafe { rebuild(head, |s| s == vk::StructureType::PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR) };
            assert_eq!(r.dropped.len(), 1);
            // SAFETY: walking our rebuilt chain.
            let types: Vec<_> = unsafe { util::chain_iter(r.head()).map(|s| (*s).s_type).collect() };
            assert_eq!(types, vec![vk::StructureType::PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, vk::StructureType::from_raw(1_999_999_001)]);
            assert_ne!(r.head(), head, "v12 must be a copy");
            assert!(unknown.p_next.is_null(), "unknown node patched while the rebuild lives");
        }
        assert!(!unknown.p_next.is_null(), "patch restored");
        assert_eq!(v12.p_next, &mut unknown as *mut _ as *mut c_void);
    }

    #[test]
    fn feature_and() {
        let mut want = vk::PhysicalDeviceVulkan12Features { timeline_semaphore: vk::TRUE, draw_indirect_count: vk::TRUE, ..Default::default() };
        let have = vk::PhysicalDeviceVulkan12Features { timeline_semaphore: vk::TRUE, ..Default::default() };
        let sz = feature_size(vk::StructureType::PHYSICAL_DEVICE_VULKAN_1_2_FEATURES).unwrap();
        // SAFETY: same struct type and size.
        let n = unsafe { and_features(&mut want as *mut _ as *mut u8, &have as *const _ as *const u8, sz) };
        assert_eq!(n, 1);
        assert_eq!(want.timeline_semaphore, vk::TRUE);
        assert_eq!(want.draw_indirect_count, vk::FALSE);
        assert_eq!(want.s_type, vk::StructureType::PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);

        let mut core = vk::PhysicalDeviceFeatures { depth_clamp: vk::TRUE, geometry_shader: vk::TRUE, ..Default::default() };
        let sup = vk::PhysicalDeviceFeatures { depth_clamp: vk::TRUE, ..Default::default() };
        assert_eq!(and_core_features(&mut core, &sup), 1);
        assert_eq!(core.geometry_shader, vk::FALSE);
    }
}
