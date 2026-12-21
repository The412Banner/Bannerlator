//! VkDevice / VkQueue: creation (map 3.2: our WSI extensions out, the external-memory/sync extensions
//! the WSI needs in, our feature structs out of the chain), vkGetDeviceProcAddr (own commands, the
//! driver's own pointer for VkCommandBuffer commands, a one-hop stub for VkDevice / VkQueue commands),
//! queues, private data. Fixes the Classic issues: duplicate extension names, a failed create retried
//! with NO pNext at all (now: unsupported features masked first), edits of the app's structs.

use crate::chain;
use crate::dispatch::{self, Dispatchable, Level, SlotTable};
use crate::env;
use crate::instance::{fn_table, physdev, PhysicalDevice, Placed, WSI_DEVICE_EXTS};
use crate::log::{info, warning};
use crate::util::{self, pfn};
use ash::vk;
use std::collections::HashSet;
use std::ffi::{c_char, c_void, CStr, CString};
use std::sync::Mutex;

fn_table!(DeviceFns {
    destroy_device: PFN_vkDestroyDevice = [c"vkDestroyDevice"];
    get_device_queue: PFN_vkGetDeviceQueue = [c"vkGetDeviceQueue"];
    get_device_queue2: PFN_vkGetDeviceQueue2 = [c"vkGetDeviceQueue2"];
    queue_submit: PFN_vkQueueSubmit = [c"vkQueueSubmit"];
    create_image: PFN_vkCreateImage = [c"vkCreateImage"];
    destroy_image: PFN_vkDestroyImage = [c"vkDestroyImage"];
    get_image_memory_requirements: PFN_vkGetImageMemoryRequirements = [c"vkGetImageMemoryRequirements"];
    allocate_memory: PFN_vkAllocateMemory = [c"vkAllocateMemory"];
    free_memory: PFN_vkFreeMemory = [c"vkFreeMemory"];
    bind_image_memory: PFN_vkBindImageMemory = [c"vkBindImageMemory"];
    map_memory: PFN_vkMapMemory = [c"vkMapMemory"];
    unmap_memory: PFN_vkUnmapMemory = [c"vkUnmapMemory"];
    map_memory2: PFN_vkMapMemory2KHR = [c"vkMapMemory2KHR", c"vkMapMemory2"];
    unmap_memory2: PFN_vkUnmapMemory2KHR = [c"vkUnmapMemory2KHR", c"vkUnmapMemory2"];
    flush_ranges: PFN_vkFlushMappedMemoryRanges = [c"vkFlushMappedMemoryRanges"];
    invalidate_ranges: PFN_vkInvalidateMappedMemoryRanges = [c"vkInvalidateMappedMemoryRanges"];
    get_memory_fd: PFN_vkGetMemoryFdKHR = [c"vkGetMemoryFdKHR"];
    get_memory_fd_properties: PFN_vkGetMemoryFdPropertiesKHR = [c"vkGetMemoryFdPropertiesKHR"];
    get_ahb_properties: PFN_vkGetAndroidHardwareBufferPropertiesANDROID = [c"vkGetAndroidHardwareBufferPropertiesANDROID"];
    get_memory_ahb: PFN_vkGetMemoryAndroidHardwareBufferANDROID = [c"vkGetMemoryAndroidHardwareBufferANDROID"];
    create_semaphore: PFN_vkCreateSemaphore = [c"vkCreateSemaphore"];
    destroy_semaphore: PFN_vkDestroySemaphore = [c"vkDestroySemaphore"];
    get_semaphore_fd: PFN_vkGetSemaphoreFdKHR = [c"vkGetSemaphoreFdKHR"];
    import_semaphore_fd: PFN_vkImportSemaphoreFdKHR = [c"vkImportSemaphoreFdKHR"];
    create_fence: PFN_vkCreateFence = [c"vkCreateFence"];
    destroy_fence: PFN_vkDestroyFence = [c"vkDestroyFence"];
    wait_for_fences: PFN_vkWaitForFences = [c"vkWaitForFences"];
    import_fence_fd: PFN_vkImportFenceFdKHR = [c"vkImportFenceFdKHR"];
    set_private_data: PFN_vkSetPrivateData = [c"vkSetPrivateData", c"vkSetPrivateDataEXT"];
    get_private_data: PFN_vkGetPrivateData = [c"vkGetPrivateData", c"vkGetPrivateDataEXT"];
    queue_submit2: PFN_vkQueueSubmit2 = [c"vkQueueSubmit2", c"vkQueueSubmit2KHR"];
    create_buffer: PFN_vkCreateBuffer = [c"vkCreateBuffer"];
    destroy_buffer: PFN_vkDestroyBuffer = [c"vkDestroyBuffer"];
    get_buffer_memory_requirements: PFN_vkGetBufferMemoryRequirements = [c"vkGetBufferMemoryRequirements"];
    bind_buffer_memory: PFN_vkBindBufferMemory = [c"vkBindBufferMemory"];
    bind_buffer_memory2: PFN_vkBindBufferMemory2 = [c"vkBindBufferMemory2", c"vkBindBufferMemory2KHR"];
    create_image_view: PFN_vkCreateImageView = [c"vkCreateImageView"];
    get_device_image_memory_requirements: PFN_vkGetDeviceImageMemoryRequirements =
        [c"vkGetDeviceImageMemoryRequirements", c"vkGetDeviceImageMemoryRequirementsKHR"];
    get_device_image_sparse_memory_requirements: PFN_vkGetDeviceImageSparseMemoryRequirements =
        [c"vkGetDeviceImageSparseMemoryRequirements", c"vkGetDeviceImageSparseMemoryRequirementsKHR"];
    allocate_command_buffers: PFN_vkAllocateCommandBuffers = [c"vkAllocateCommandBuffers"];
    free_command_buffers: PFN_vkFreeCommandBuffers = [c"vkFreeCommandBuffers"];
    destroy_command_pool: PFN_vkDestroyCommandPool = [c"vkDestroyCommandPool"];
    reset_command_pool: PFN_vkResetCommandPool = [c"vkResetCommandPool"];
    begin_command_buffer: PFN_vkBeginCommandBuffer = [c"vkBeginCommandBuffer"];
    reset_command_buffer: PFN_vkResetCommandBuffer = [c"vkResetCommandBuffer"];
    cmd_copy_buffer_to_image: PFN_vkCmdCopyBufferToImage = [c"vkCmdCopyBufferToImage"];
    cmd_copy_buffer_to_image2: PFN_vkCmdCopyBufferToImage2 = [c"vkCmdCopyBufferToImage2", c"vkCmdCopyBufferToImage2KHR"];
    create_shader_module: PFN_vkCreateShaderModule = [c"vkCreateShaderModule"];
});

/// What the app enabled that the adapter itself serves, and what the WSI may use.
#[derive(Debug, Default, Clone)]
pub struct Enabled {
    pub swapchain: bool,
    pub present_id: bool,
    pub present_wait: bool,
    pub maint1: bool,
    pub hdr: bool,
    pub placed_emulated: bool,
    pub map_memory2_emulated: bool,
    pub dma_buf_import: bool,
    pub ahb_import: bool,
}

#[repr(C)]
pub struct Device {
    pub disp: Dispatchable,
    pub phys: *const PhysicalDevice,
    pub real: vk::Device,
    pub table: SlotTable,
    pub gdpa: vk::PFN_vkGetDeviceProcAddr,
    pub f: DeviceFns,
    pub en: Enabled,
    /// Boxed: queue handles point at these and must not move.
    #[allow(clippy::vec_box)]
    pub queues: Mutex<Vec<Box<Queue>>>,
    pub mem: crate::memory::DeviceMem,
    pub sem_pool: Mutex<Vec<vk::Semaphore>>,
    /// BCn emulation state; None when this device emulates no BC format (no hooks handed out then).
    pub bcn: Option<Box<crate::bcn::DevBcn>>,
    /// vkCreateShaderModule goes through spirv.rs (Arm blob edits or WRAPPER_LOG_LEVEL=shader dumps).
    pub spirv_hook: bool,
    /// The game sees a higher apiVersion than the driver has (WRAPPER_VK_VERSION raise): promoted core
    /// names the driver lacks resolve to their KHR / EXT functions, like the Classic adapter's dispatch.
    pub raised: bool,
}

// SAFETY: driver handles are thread-safe per Vulkan rules; mutable state is behind Mutex.
unsafe impl Send for Device {}
unsafe impl Sync for Device {}

#[repr(C)]
pub struct Queue {
    pub disp: Dispatchable,
    pub device: *const Device,
    pub family: u32,
    pub index: u32,
    pub flags: vk::DeviceQueueCreateFlags,
}

impl Device {
    pub fn phys(&self) -> &PhysicalDevice {
        // SAFETY: a device never outlives its physical device.
        unsafe { &*self.phys }
    }
}

impl Queue {
    pub fn device(&self) -> &Device {
        // SAFETY: a queue never outlives its device.
        unsafe { &*self.device }
    }
    pub fn real(&self) -> vk::Queue {
        vk::Handle::from_raw(self.disp.real as u64)
    }
}

/// # Safety
/// `h` must be a VkDevice this adapter returned.
pub unsafe fn device<'a>(h: vk::Device) -> Option<&'a Device> {
    // SAFETY: forwarded.
    unsafe { dispatch::from_handle(vk::Handle::as_raw(h)) }
}

/// # Safety
/// `h` must be a VkQueue this adapter returned.
pub unsafe fn queue<'a>(h: vk::Queue) -> Option<&'a Queue> {
    // SAFETY: forwarded.
    unsafe { dispatch::from_handle(vk::Handle::as_raw(h)) }
}

/// Extensions the WSI and the placed-memory emulation use, enabled whenever the driver has them.
const NEEDED_EXTS: &[&str] = &[
    "VK_KHR_external_memory",
    "VK_KHR_external_memory_fd",
    "VK_KHR_external_semaphore",
    "VK_KHR_external_semaphore_fd",
    "VK_KHR_external_fence",
    "VK_KHR_external_fence_fd",
    "VK_KHR_dedicated_allocation",
    "VK_KHR_get_memory_requirements2",
    "VK_KHR_bind_memory2",
    "VK_KHR_maintenance1",
    "VK_KHR_image_format_list",
    "VK_KHR_sampler_ycbcr_conversion",
    "VK_EXT_queue_family_foreign",
    "VK_EXT_image_drm_format_modifier",
    "VK_EXT_external_memory_dma_buf",
    "VK_ANDROID_external_memory_android_hardware_buffer",
];

/// The extension names to pass to the driver's vkCreateDevice.
pub fn forward_device_exts(app: &[String], driver: &HashSet<String>, placed: Placed) -> Vec<String> {
    let mut out: Vec<String> = Vec::new();
    for n in app {
        let ours = WSI_DEVICE_EXTS.contains(&n.as_str())
            || (placed == Placed::Emulated && n == "VK_EXT_map_memory_placed");
        if ours || !driver.contains(n) {
            continue;
        }
        if !out.contains(n) {
            out.push(n.clone());
        }
    }
    for n in NEEDED_EXTS {
        if driver.contains(*n) && !out.iter().any(|o| o == n) {
            out.push(n.to_string());
        }
    }
    out
}

/// Chain members the driver must not see.
fn drop_struct(s: vk::StructureType, p: &PhysicalDevice) -> bool {
    match s {
        vk::StructureType::PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR
        | vk::StructureType::PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR
        | vk::StructureType::PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT => true,
        vk::StructureType::PHYSICAL_DEVICE_MAP_MEMORY_PLACED_FEATURES_EXT => p.placed != Placed::Native,
        // Holds our wrapped VkPhysicalDevice handles; a phone has one GPU, so no group is the same thing.
        vk::StructureType::DEVICE_GROUP_DEVICE_CREATE_INFO => true,
        vk::StructureType::PHYSICAL_DEVICE_VULKAN_1_1_FEATURES => p.api_version < vk::API_VERSION_1_1,
        vk::StructureType::PHYSICAL_DEVICE_VULKAN_1_2_FEATURES => p.api_version < vk::API_VERSION_1_2,
        vk::StructureType::PHYSICAL_DEVICE_VULKAN_1_3_FEATURES => p.api_version < vk::API_VERSION_1_3,
        // Classic process_device_pnext_chain: Robustness2 features out when the driver lacks the extension
        // (the Arm blob + DXVK fake advertises it).
        vk::StructureType::PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT => {
            !p.driver_exts.contains("VK_EXT_robustness2") && !p.driver_exts.contains("VK_KHR_robustness2")
        }
        _ => false,
    }
}

/// The features the adapter reports as supported whatever the driver says (instance.rs FORCED), turned
/// back off where the driver lacks them before vkCreateDevice (Classic DISABLE_FEATURE), so a game that
/// enables them still gets a device. Returns how many were turned off.
pub fn mask_forced(dst: &mut vk::PhysicalDeviceFeatures, base: &vk::PhysicalDeviceFeatures) -> u32 {
    let mut n = 0;
    let mut f = |d: &mut vk::Bool32, b: vk::Bool32| {
        if *d != vk::FALSE && b == vk::FALSE {
            *d = vk::FALSE;
            n += 1;
        }
    };
    f(&mut dst.texture_compression_bc, base.texture_compression_bc);
    f(&mut dst.fill_mode_non_solid, base.fill_mode_non_solid);
    f(&mut dst.shader_clip_distance, base.shader_clip_distance);
    f(&mut dst.shader_cull_distance, base.shader_cull_distance);
    f(&mut dst.multi_viewport, base.multi_viewport);
    f(&mut dst.depth_clamp, base.depth_clamp);
    f(&mut dst.depth_bias_clamp, base.depth_bias_clamp);
    f(&mut dst.dual_src_blend, base.dual_src_blend);
    f(&mut dst.multi_draw_indirect, base.multi_draw_indirect);
    n
}

/// Mask every copied feature structure (and pEnabledFeatures) down to what the driver supports.
unsafe fn mask_features(p: &PhysicalDevice, r: &chain::Rebuilt, core: &mut Option<vk::PhysicalDeviceFeatures>) -> u32 {
    let inst = p.instance();
    let mut cleared = 0;
    // SAFETY: driver queries on valid structs; copied nodes are our own buffers.
    unsafe {
        if let (Some(c), Some(f)) = (core.as_mut(), inst.f.get_features) {
            let mut sup = vk::PhysicalDeviceFeatures::default();
            f(p.real, &mut sup);
            cleared += chain::and_core_features(c, &sup);
        }
        let Some(f2) = inst.f.get_features2 else { return cleared };
        for (node, size) in r.copied_features() {
            let st = (*node).s_type;
            let mut buf = vec![0u64; size.div_ceil(8)];
            let q = buf.as_mut_ptr() as *mut vk::BaseOutStructure<'static>;
            (*q).s_type = st;
            if st == vk::StructureType::PHYSICAL_DEVICE_FEATURES_2 {
                f2(p.real, q as *mut vk::PhysicalDeviceFeatures2);
            } else {
                let mut f = vk::PhysicalDeviceFeatures2 { p_next: q as *mut c_void, ..Default::default() };
                f2(p.real, &mut f);
            }
            let next = (*node).p_next;
            cleared += chain::and_features(node as *mut u8, q as *const u8, size);
            (*node).p_next = next;
        }
    }
    cleared
}

pub unsafe extern "system" fn create_device(
    pd: vk::PhysicalDevice,
    ci: *const vk::DeviceCreateInfo,
    alloc: *const vk::AllocationCallbacks,
    out: *mut vk::Device,
) -> vk::Result {
    // SAFETY: pd is ours; ci is a valid app create info.
    unsafe {
        let Some(p) = physdev(pd) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        if ci.is_null() || out.is_null() {
            return vk::Result::ERROR_INITIALIZATION_FAILED;
        }
        let inst = p.instance();
        let Some(create) = inst.f.create_device else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let Some(gdpa) = inst.f.get_device_proc_addr else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let ci = &*ci;
        let app = util::names(ci.pp_enabled_extension_names, ci.enabled_extension_count);
        let has = |n: &str| app.iter().any(|a| a == n);
        let mut fwd = forward_device_exts(&app, &p.driver_exts, p.placed);
        // A raised apiVersion: Vulkan12/13Features the driver cannot read go to it as per-extension structs.
        let demoted = if crate::instance::shown_api_version(p.api_version) > p.api_version {
            crate::promote::demote(p, ci.p_next)
        } else {
            crate::promote::Demoted::default()
        };
        for e in &demoted.exts {
            if !fwd.contains(e) {
                fwd.push(e.clone());
            }
        }
        if !demoted.is_empty() {
            info!("device: Vulkan 1.2/1.3 features handed to the {} driver through {} extensions",
                util::version_str(p.api_version), demoted.exts.join(", "));
        }
        let fwd_set: HashSet<String> = fwd.iter().cloned().collect();
        let en = Enabled {
            swapchain: has("VK_KHR_swapchain"),
            present_id: has("VK_KHR_present_id"),
            present_wait: has("VK_KHR_present_wait") && !env::get().disable_present_wait,
            maint1: has("VK_EXT_swapchain_maintenance1"),
            hdr: has("VK_EXT_hdr_metadata"),
            placed_emulated: p.placed == Placed::Emulated && has("VK_EXT_map_memory_placed"),
            map_memory2_emulated: p.placed == Placed::Emulated && !p.driver_exts.contains("VK_KHR_map_memory2"),
            dma_buf_import: fwd_set.contains("VK_EXT_image_drm_format_modifier")
                && fwd_set.contains("VK_EXT_external_memory_dma_buf")
                && fwd_set.contains("VK_KHR_external_memory_fd"),
            ahb_import: fwd_set.contains("VK_ANDROID_external_memory_android_hardware_buffer"),
        };
        for n in &app {
            if !p.driver_exts.contains(n) && !p.advertises(&CString::new(n.as_str()).unwrap_or_default()) {
                warning!("device: the app asked for {n}, which neither the driver nor the adapter has");
            }
        }
        let c_names: Vec<CString> = fwd.iter().filter_map(|n| CString::new(n.as_str()).ok()).collect();
        let ptrs: Vec<*const c_char> = c_names.iter().map(|c| c.as_ptr()).collect();

        let mut rebuilt = chain::rebuild(ci.p_next, |s| drop_struct(s, p));
        let mut core: Option<vk::PhysicalDeviceFeatures> = ci.p_enabled_features.as_ref().copied();
        let mut forced_off = core.as_mut().map(|c| mask_forced(c, &p.base_features)).unwrap_or(0);
        for (node, _) in rebuilt.copied_features() {
            if (*node).s_type == vk::StructureType::PHYSICAL_DEVICE_FEATURES_2 {
                forced_off += mask_forced(&mut (*(node as *mut vk::PhysicalDeviceFeatures2)).features, &p.base_features);
            }
        }
        if forced_off > 0 {
            info!("device: {forced_off} reported-but-missing features (BC textures, clip/cull, ...) turned off for the driver");
        }
        let mut dci = *ci;
        dci.enabled_extension_count = ptrs.len() as u32;
        dci.pp_enabled_extension_names = if ptrs.is_empty() { std::ptr::null() } else { ptrs.as_ptr() };
        dci.p_next = demoted.link(rebuilt.head());
        dci.p_enabled_features = core.as_ref().map(|c| c as *const _).unwrap_or(std::ptr::null());
        let mut real = vk::Device::null();
        let mut r = create(p.real, &dci, alloc, &mut real);
        if r != vk::Result::SUCCESS && env::get().safe_create_device {
            let cleared = mask_features(p, &rebuilt, &mut core);
            warning!("device: driver vkCreateDevice failed ({r:?}); retrying with {cleared} unsupported features cleared");
            dci.p_next = demoted.link(rebuilt.head());
            dci.p_enabled_features = core.as_ref().map(|c| c as *const _).unwrap_or(std::ptr::null());
            r = create(p.real, &dci, alloc, &mut real);
            if r != vk::Result::SUCCESS {
                rebuilt.keep_only(|s| chain::feature_size(s).is_some());
                dci.p_next = demoted.link(rebuilt.head());
                warning!("device: second try failed ({r:?}); last try with feature structures only");
                r = create(p.real, &dci, alloc, &mut real);
            }
        }
        let dropped = rebuilt.dropped.len();
        drop(rebuilt);
        drop(demoted);
        if r != vk::Result::SUCCESS {
            warning!("device: driver vkCreateDevice failed ({r:?})");
            return r;
        }
        let f = DeviceFns::load(|n| util::from_pfn(gdpa(real, n.as_ptr())));
        let table = SlotTable::new();
        let bcn = (p.bcn_emulate != 0).then(|| Box::new(crate::bcn::DevBcn::new(p)));
        let spirv_hook = crate::spirv::wanted(p.driver_id == vk::DriverId::ARM_PROPRIETARY) && f.create_shader_module.is_some();
        let raised = crate::instance::shown_api_version(p.api_version) > p.api_version;
        let dev = Box::new(Device {
            disp: Dispatchable::new(vk::Handle::as_raw(real) as usize, &table),
            phys: p,
            real,
            table,
            gdpa,
            f,
            en,
            queues: Mutex::new(Vec::new()),
            mem: crate::memory::DeviceMem::default(),
            sem_pool: Mutex::new(Vec::new()),
            bcn,
            spirv_hook,
            raised,
        });
        if dev.bcn.is_some() {
            crate::bcn::device_created(&dev);
            info!("device: BCn emulation on (mode {}, {} of 16 BC formats decoded on the CPU{})", p.bcn_mode,
                p.bcn_emulate.count_ones(), if env::get().mark_bcn { ", WRAPPER_MARK_BCN colours" } else { "" });
        }
        if dev.spirv_hook {
            info!("device: vkCreateShaderModule through the adapter (Arm driver SPIR-V edits / shader dumps)");
        }
        if dev.raised {
            info!("device: apiVersion {} shown over the driver's {}: promoted commands fall back to their KHR/EXT names",
                util::version_str(crate::instance::shown_api_version(p.api_version)), util::version_str(p.api_version));
        }
        info!(
            "device: {} extensions to the driver, {dropped} adapter-owned structs kept from it; swapchain {} present_id {} present_wait {} maint1 {} hdr {}; \
             placed mapping {}; swapchain import {}",
            fwd.len(),
            dev.en.swapchain,
            dev.en.present_id,
            dev.en.present_wait,
            dev.en.maint1,
            dev.en.hdr,
            if dev.en.placed_emulated { "emulated" } else if p.placed == Placed::Native { "driver" } else { "off" },
            crate::gralloc::import_kind(&dev).describe()
        );
        *out = vk::Handle::from_raw(Box::into_raw(dev) as usize as u64);
        vk::Result::SUCCESS
    }
}

pub unsafe extern "system" fn destroy_device(h: vk::Device, alloc: *const vk::AllocationCallbacks) {
    if h == vk::Device::null() {
        return;
    }
    // SAFETY: h is ours; all children were destroyed by the app.
    unsafe {
        let dev = Box::from_raw(vk::Handle::as_raw(h) as usize as *mut Device);
        if dev.bcn.is_some() {
            crate::bcn::device_destroyed(&dev);
            crate::bcn::device_gone(&dev);
        }
        if let (Ok(pool), Some(f)) = (dev.sem_pool.lock(), dev.f.destroy_semaphore) {
            for s in pool.iter() {
                f(dev.real, *s, std::ptr::null());
            }
        }
        if let Some(f) = dev.f.destroy_device {
            f(dev.real, alloc);
        }
        drop(dev);
    }
}

unsafe fn wrap_queue(dev: &Device, family: u32, index: u32, flags: vk::DeviceQueueCreateFlags) -> vk::Queue {
    let Ok(mut qs) = dev.queues.lock() else { return vk::Queue::null() };
    if let Some(q) = qs.iter().find(|q| q.family == family && q.index == index && q.flags == flags) {
        return vk::Handle::from_raw(&**q as *const Queue as usize as u64);
    }
    let mut real = vk::Queue::null();
    // SAFETY: driver calls on a valid device.
    unsafe {
        if flags.is_empty() {
            match dev.f.get_device_queue {
                Some(f) => f(dev.real, family, index, &mut real),
                None => return vk::Queue::null(),
            }
        } else {
            match dev.f.get_device_queue2 {
                Some(f) => {
                    let info = vk::DeviceQueueInfo2 { flags, queue_family_index: family, queue_index: index, ..Default::default() };
                    f(dev.real, &info, &mut real)
                }
                None => return vk::Queue::null(),
            }
        }
    }
    if real == vk::Queue::null() {
        return real;
    }
    let q = Box::new(Queue {
        disp: Dispatchable::new(vk::Handle::as_raw(real) as usize, &dev.table),
        device: dev,
        family,
        index,
        flags,
    });
    let h = vk::Handle::from_raw(&*q as *const Queue as usize as u64);
    qs.push(q);
    h
}

pub unsafe extern "system" fn get_device_queue(h: vk::Device, family: u32, index: u32, out: *mut vk::Queue) {
    // SAFETY: h is ours, out valid.
    unsafe {
        let Some(dev) = device(h) else { return };
        if let Some(o) = out.as_mut() {
            *o = wrap_queue(dev, family, index, vk::DeviceQueueCreateFlags::empty());
        }
    }
}

pub unsafe extern "system" fn get_device_queue2(h: vk::Device, info: *const vk::DeviceQueueInfo2, out: *mut vk::Queue) {
    // SAFETY: h is ours, info/out valid.
    unsafe {
        let (Some(dev), Some(i)) = (device(h), info.as_ref()) else { return };
        if let Some(o) = out.as_mut() {
            *o = wrap_queue(dev, i.queue_family_index, i.queue_index, i.flags);
        }
    }
}

/// Private data keyed by one of our wrapped handles must reach the driver with the driver's handle.
unsafe fn unwrap_object(t: vk::ObjectType, h: u64) -> u64 {
    match t {
        // SAFETY: handles of these types given to the app are our wrappers.
        vk::ObjectType::DEVICE | vk::ObjectType::QUEUE => unsafe {
            dispatch::from_handle::<Dispatchable>(h).map(|d| d.real as u64).unwrap_or(h)
        },
        _ => h,
    }
}

pub unsafe extern "system" fn set_private_data(
    h: vk::Device,
    t: vk::ObjectType,
    obj: u64,
    slot: vk::PrivateDataSlot,
    data: u64,
) -> vk::Result {
    // SAFETY: h is ours.
    unsafe {
        let Some(dev) = device(h) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        match dev.f.set_private_data {
            Some(f) => f(dev.real, t, unwrap_object(t, obj), slot, data),
            None => vk::Result::ERROR_OUT_OF_HOST_MEMORY,
        }
    }
}

pub unsafe extern "system" fn get_private_data(h: vk::Device, t: vk::ObjectType, obj: u64, slot: vk::PrivateDataSlot, out: *mut u64) {
    // SAFETY: h is ours.
    unsafe {
        let Some(dev) = device(h) else { return };
        if let Some(f) = dev.f.get_private_data {
            f(dev.real, t, unwrap_object(t, obj), slot, out);
        }
    }
}

enum Own {
    Fn(usize),
    Null,
    Not,
}

fn own_device_command(dev: &Device, name: &[u8]) -> Own {
    use crate::{bcn as b, mali, memory as m, spirv, wsi as w};
    let bcn = dev.bcn.is_some();
    let cfg = env::get();
    let en = &dev.en;
    let gate = |on: bool, f: vk::PFN_vkVoidFunction| if on { Own::Fn(util::from_pfn(f)) } else { Own::Null };
    match name {
        b"vkGetDeviceProcAddr" => Own::Fn(util::from_pfn(pfn!(get_device_proc_addr as vk::PFN_vkGetDeviceProcAddr))),
        b"vkDestroyDevice" => Own::Fn(util::from_pfn(pfn!(destroy_device as vk::PFN_vkDestroyDevice))),
        b"vkGetDeviceQueue" => Own::Fn(util::from_pfn(pfn!(get_device_queue as vk::PFN_vkGetDeviceQueue))),
        b"vkGetDeviceQueue2" => gate(dev.f.get_device_queue2.is_some(), pfn!(get_device_queue2 as vk::PFN_vkGetDeviceQueue2)),
        b"vkSetPrivateData" | b"vkSetPrivateDataEXT" => {
            gate(dev.f.set_private_data.is_some(), pfn!(set_private_data as vk::PFN_vkSetPrivateData))
        }
        b"vkGetPrivateData" | b"vkGetPrivateDataEXT" => {
            gate(dev.f.get_private_data.is_some(), pfn!(get_private_data as vk::PFN_vkGetPrivateData))
        }
        b"vkCreateSwapchainKHR" => gate(en.swapchain, pfn!(w::create_swapchain as vk::PFN_vkCreateSwapchainKHR)),
        b"vkDestroySwapchainKHR" => gate(en.swapchain, pfn!(w::destroy_swapchain as vk::PFN_vkDestroySwapchainKHR)),
        b"vkGetSwapchainImagesKHR" => gate(en.swapchain, pfn!(w::get_swapchain_images as vk::PFN_vkGetSwapchainImagesKHR)),
        b"vkAcquireNextImageKHR" => gate(en.swapchain, pfn!(w::acquire_next_image as vk::PFN_vkAcquireNextImageKHR)),
        b"vkAcquireNextImage2KHR" => gate(en.swapchain, pfn!(w::acquire_next_image2 as vk::PFN_vkAcquireNextImage2KHR)),
        b"vkQueuePresentKHR" => gate(en.swapchain, pfn!(w::queue_present as vk::PFN_vkQueuePresentKHR)),
        b"vkGetDeviceGroupPresentCapabilitiesKHR" => gate(
            en.swapchain,
            pfn!(w::device_group_present_capabilities as vk::PFN_vkGetDeviceGroupPresentCapabilitiesKHR),
        ),
        b"vkGetDeviceGroupSurfacePresentModesKHR" => gate(
            en.swapchain,
            pfn!(w::device_group_surface_present_modes as vk::PFN_vkGetDeviceGroupSurfacePresentModesKHR),
        ),
        b"vkWaitForPresentKHR" => gate(en.present_wait, pfn!(w::wait_for_present as vk::PFN_vkWaitForPresentKHR)),
        b"vkReleaseSwapchainImagesEXT" => {
            gate(en.maint1, pfn!(w::release_swapchain_images as vk::PFN_vkReleaseSwapchainImagesEXT))
        }
        b"vkSetHdrMetadataEXT" => gate(en.hdr, pfn!(w::set_hdr_metadata as vk::PFN_vkSetHdrMetadataEXT)),
        b"vkGetSwapchainStatusKHR" | b"vkGetRefreshCycleDurationGOOGLE" | b"vkGetPastPresentationTimingGOOGLE"
        | b"vkCreateSharedSwapchainsKHR" | b"vkWaitForPresent2KHR" | b"vkReleaseSwapchainImagesKHR" => Own::Null,
        b"vkMapMemory2KHR" | b"vkMapMemory2" if en.map_memory2_emulated || en.placed_emulated => {
            Own::Fn(util::from_pfn(pfn!(m::map_memory2 as vk::PFN_vkMapMemory2KHR)))
        }
        b"vkUnmapMemory2KHR" | b"vkUnmapMemory2" if en.map_memory2_emulated || en.placed_emulated => {
            Own::Fn(util::from_pfn(pfn!(m::unmap_memory2 as vk::PFN_vkUnmapMemory2KHR)))
        }
        b"vkAllocateMemory" if en.placed_emulated => Own::Fn(util::from_pfn(pfn!(m::allocate_memory as vk::PFN_vkAllocateMemory))),
        b"vkFreeMemory" if en.placed_emulated => Own::Fn(util::from_pfn(pfn!(m::free_memory as vk::PFN_vkFreeMemory))),
        b"vkUnmapMemory" if en.placed_emulated => Own::Fn(util::from_pfn(pfn!(m::unmap_memory as vk::PFN_vkUnmapMemory))),
        b"vkFlushMappedMemoryRanges" if en.placed_emulated => {
            Own::Fn(util::from_pfn(pfn!(m::flush_ranges as vk::PFN_vkFlushMappedMemoryRanges)))
        }
        b"vkInvalidateMappedMemoryRanges" if en.placed_emulated => {
            Own::Fn(util::from_pfn(pfn!(m::invalidate_ranges as vk::PFN_vkInvalidateMappedMemoryRanges)))
        }
        // BCn emulation: only on a device that emulates some BC format.
        b"vkMapMemory2KHR" | b"vkMapMemory2" if bcn && (dev.f.map_memory2.is_some() || dev.f.map_memory.is_some()) => {
            Own::Fn(util::from_pfn(pfn!(b::map_memory2 as vk::PFN_vkMapMemory2KHR)))
        }
        b"vkUnmapMemory2KHR" | b"vkUnmapMemory2" if bcn && dev.f.unmap_memory2.is_some() => {
            Own::Fn(util::from_pfn(pfn!(b::unmap_memory2 as vk::PFN_vkUnmapMemory2KHR)))
        }
        b"vkMapMemory" if bcn => Own::Fn(util::from_pfn(pfn!(b::map_memory as vk::PFN_vkMapMemory))),
        b"vkUnmapMemory" if bcn => Own::Fn(util::from_pfn(pfn!(b::unmap_memory as vk::PFN_vkUnmapMemory))),
        b"vkFreeMemory" if bcn => Own::Fn(util::from_pfn(pfn!(b::free_memory as vk::PFN_vkFreeMemory))),
        b"vkCreateImage" if bcn => Own::Fn(util::from_pfn(pfn!(b::create_image as vk::PFN_vkCreateImage))),
        b"vkDestroyImage" if bcn => Own::Fn(util::from_pfn(pfn!(b::destroy_image as vk::PFN_vkDestroyImage))),
        b"vkCreateImageView" if bcn && dev.f.create_image_view.is_some() => {
            Own::Fn(util::from_pfn(pfn!(b::create_image_view as vk::PFN_vkCreateImageView)))
        }
        b"vkGetDeviceImageMemoryRequirements" | b"vkGetDeviceImageMemoryRequirementsKHR"
            if bcn && dev.f.get_device_image_memory_requirements.is_some() =>
        {
            Own::Fn(util::from_pfn(pfn!(b::get_device_image_memory_requirements as vk::PFN_vkGetDeviceImageMemoryRequirements)))
        }
        b"vkGetDeviceImageSparseMemoryRequirements" | b"vkGetDeviceImageSparseMemoryRequirementsKHR"
            if bcn && dev.f.get_device_image_sparse_memory_requirements.is_some() =>
        {
            Own::Fn(util::from_pfn(pfn!(b::get_device_image_sparse_memory_requirements as vk::PFN_vkGetDeviceImageSparseMemoryRequirements)))
        }
        b"vkCreateBuffer" if bcn && dev.f.create_buffer.is_some() => Own::Fn(util::from_pfn(pfn!(b::create_buffer as vk::PFN_vkCreateBuffer))),
        b"vkDestroyBuffer" if bcn => Own::Fn(util::from_pfn(pfn!(b::destroy_buffer as vk::PFN_vkDestroyBuffer))),
        b"vkBindBufferMemory" if bcn && dev.f.bind_buffer_memory.is_some() => {
            Own::Fn(util::from_pfn(pfn!(b::bind_buffer_memory as vk::PFN_vkBindBufferMemory)))
        }
        b"vkBindBufferMemory2" | b"vkBindBufferMemory2KHR" if bcn && dev.f.bind_buffer_memory2.is_some() => {
            Own::Fn(util::from_pfn(pfn!(b::bind_buffer_memory2 as vk::PFN_vkBindBufferMemory2)))
        }
        b"vkAllocateCommandBuffers" if bcn && dev.f.allocate_command_buffers.is_some() => {
            Own::Fn(util::from_pfn(pfn!(b::allocate_command_buffers as vk::PFN_vkAllocateCommandBuffers)))
        }
        b"vkFreeCommandBuffers" if bcn => Own::Fn(util::from_pfn(pfn!(b::free_command_buffers as vk::PFN_vkFreeCommandBuffers))),
        b"vkDestroyCommandPool" if bcn => Own::Fn(util::from_pfn(pfn!(b::destroy_command_pool as vk::PFN_vkDestroyCommandPool))),
        b"vkResetCommandPool" if bcn && dev.f.reset_command_pool.is_some() => {
            Own::Fn(util::from_pfn(pfn!(b::reset_command_pool as vk::PFN_vkResetCommandPool)))
        }
        b"vkBeginCommandBuffer" if bcn && dev.f.begin_command_buffer.is_some() => {
            Own::Fn(util::from_pfn(pfn!(b::begin_command_buffer as vk::PFN_vkBeginCommandBuffer)))
        }
        b"vkResetCommandBuffer" if bcn && dev.f.reset_command_buffer.is_some() => {
            Own::Fn(util::from_pfn(pfn!(b::reset_command_buffer as vk::PFN_vkResetCommandBuffer)))
        }
        b"vkCmdCopyBufferToImage" if bcn && dev.f.cmd_copy_buffer_to_image.is_some() => {
            Own::Fn(util::from_pfn(pfn!(b::cmd_copy_buffer_to_image as vk::PFN_vkCmdCopyBufferToImage)))
        }
        b"vkCmdCopyBufferToImage2" | b"vkCmdCopyBufferToImage2KHR" if bcn && dev.f.cmd_copy_buffer_to_image2.is_some() => {
            Own::Fn(util::from_pfn(pfn!(b::cmd_copy_buffer_to_image2 as vk::PFN_vkCmdCopyBufferToImage2)))
        }
        // Mali switch: no wait semaphores.
        b"vkQueueSubmit" if cfg.mali_no_submit_waits && dev.f.queue_submit.is_some() => {
            Own::Fn(util::from_pfn(pfn!(mali::queue_submit as vk::PFN_vkQueueSubmit)))
        }
        b"vkQueueSubmit2" | b"vkQueueSubmit2KHR" if cfg.mali_no_submit_waits && dev.f.queue_submit2.is_some() => {
            Own::Fn(util::from_pfn(pfn!(mali::queue_submit2 as vk::PFN_vkQueueSubmit2)))
        }
        // Arm blob SPIR-V edits / shader dumps.
        b"vkCreateShaderModule" if dev.spirv_hook => {
            Own::Fn(util::from_pfn(pfn!(spirv::create_shader_module as vk::PFN_vkCreateShaderModule)))
        }
        _ => Own::Not,
    }
}

pub unsafe extern "system" fn get_device_proc_addr(h: vk::Device, name: *const c_char) -> vk::PFN_vkVoidFunction {
    if name.is_null() {
        return None;
    }
    // SAFETY: h is ours, name a C string.
    unsafe {
        let dev = device(h)?;
        let name = CStr::from_ptr(name);
        let b = name.to_bytes();
        match own_device_command(dev, b) {
            Own::Fn(f) => return util::to_pfn(f),
            Own::Null => return None,
            Own::Not => {}
        }
        let gdpa = dev.gdpa;
        let real = dev.real;
        let raised = dev.raised;
        let lookup = move || {
            let f = util::from_pfn(gdpa(real, name.as_ptr()));
            if f != 0 || !raised {
                return f;
            }
            promoted_alias(name, |n| util::from_pfn(gdpa(real, n.as_ptr())))
        };
        match dispatch::classify(b) {
            Level::CommandBuffer => util::to_pfn(lookup()),
            Level::Device | Level::Queue => util::to_pfn(dispatch::stub_for(&dev.table, name, lookup)),
            _ => None,
        }
    }
}

/// A core command the driver lacks, resolved through the extension it was promoted from (the core name
/// plus KHR, EXT or AMD), as the Classic adapter's Mesa dispatch tables alias them.
pub fn promoted_alias(name: &CStr, mut f: impl FnMut(&CStr) -> usize) -> usize {
    let b = name.to_bytes();
    if b.ends_with(b"KHR") || b.ends_with(b"EXT") || b.ends_with(b"AMD") {
        return 0;
    }
    for suffix in [&b"KHR"[..], b"EXT", b"AMD"] {
        let Ok(n) = CString::new([b, suffix].concat()) else { continue };
        let p = f(&n);
        if p != 0 {
            crate::log::once!(info, "device: promoted commands resolved by extension name (first: {} -> {})",
                name.to_string_lossy(), n.to_string_lossy());
            return p;
        }
    }
    0
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn promoted_names() {
        let have = |n: &CStr| if n.to_bytes() == b"vkCmdBeginRenderingKHR" || n.to_bytes() == b"vkCmdSetCullModeEXT" { 7 } else { 0 };
        assert_eq!(promoted_alias(c"vkCmdBeginRendering", have), 7);
        assert_eq!(promoted_alias(c"vkCmdSetCullMode", have), 7);
        assert_eq!(promoted_alias(c"vkCmdBeginRenderingKHR", have), 0, "no double suffix");
        assert_eq!(promoted_alias(c"vkCmdDraw", have), 0);
    }

    #[test]
    fn forced_features_masked_to_the_driver() {
        let base = vk::PhysicalDeviceFeatures { depth_clamp: vk::TRUE, ..Default::default() };
        let mut want = vk::PhysicalDeviceFeatures {
            texture_compression_bc: vk::TRUE,
            depth_clamp: vk::TRUE,
            geometry_shader: vk::TRUE,
            ..Default::default()
        };
        assert_eq!(mask_forced(&mut want, &base), 1);
        assert_eq!(want.texture_compression_bc, vk::FALSE);
        assert_eq!(want.depth_clamp, vk::TRUE);
        assert_eq!(want.geometry_shader, vk::TRUE, "only the forced ones are touched");
    }

    #[test]
    fn forwarding_dedups_and_strips_ours() {
        let driver: HashSet<String> = ["VK_KHR_maintenance5", "VK_KHR_external_memory_fd", "VK_KHR_swapchain", "VK_KHR_map_memory2"]
            .iter()
            .map(|s| s.to_string())
            .collect();
        let app: Vec<String> = ["VK_KHR_swapchain", "VK_KHR_maintenance5", "VK_KHR_maintenance5", "VK_EXT_map_memory_placed",
            "VK_KHR_present_wait", "VK_KHR_map_memory2", "VK_KHR_external_memory_fd"]
            .iter()
            .map(|s| s.to_string())
            .collect();
        let f = forward_device_exts(&app, &driver, Placed::Emulated);
        assert_eq!(f, vec!["VK_KHR_maintenance5", "VK_KHR_map_memory2", "VK_KHR_external_memory_fd"]);
    }
}
