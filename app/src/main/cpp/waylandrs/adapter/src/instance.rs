//! VkInstance and VkPhysicalDevice: creation, enumeration, and the extension / feature / property
//! shaping the Classic adapter does (wrapper_instance.c, wrapper_physical_device.c, map sections 3.1-3.3
//! and 5), with its forwarding bugs fixed: the app's instance extensions are forwarded by name, and
//! extension blacklist entries match whole names.

use crate::dispatch::{self, Dispatchable, Level, SlotTable};
use crate::env;
use crate::log::{info, warning};
use crate::util::{self, ext, ext_name, fill_out, pfn};
use ash::vk;
use std::collections::HashSet;
use std::ffi::{c_char, CStr, CString};
use std::os::fd::OwnedFd;
use std::sync::{Mutex, OnceLock};

macro_rules! fn_table {
    ($name:ident { $($field:ident : $pfn:ident = [$($sym:expr),+];)* }) => {
        #[derive(Clone, Copy)]
        pub struct $name { $(pub $field: Option<vk::$pfn>,)* }
        impl $name {
            /// # Safety
            /// `f` must return real addresses of the named Vulkan commands (or 0).
            pub unsafe fn load(mut f: impl FnMut(&CStr) -> usize) -> Self {
                $name { $( $field: {
                    let mut p = 0usize;
                    $( if p == 0 { p = f($sym); } )+
                    // SAFETY: the address is the named command, whose type is the PFN.
                    if p == 0 { None } else { Some(unsafe { std::mem::transmute::<usize, vk::$pfn>(p) }) }
                }, )* }
            }
        }
    };
}
pub(crate) use fn_table;

fn_table!(InstanceFns {
    destroy_instance: PFN_vkDestroyInstance = [c"vkDestroyInstance"];
    enumerate_physical_devices: PFN_vkEnumeratePhysicalDevices = [c"vkEnumeratePhysicalDevices"];
    enumerate_physical_device_groups: PFN_vkEnumeratePhysicalDeviceGroups =
        [c"vkEnumeratePhysicalDeviceGroups", c"vkEnumeratePhysicalDeviceGroupsKHR"];
    get_properties: PFN_vkGetPhysicalDeviceProperties = [c"vkGetPhysicalDeviceProperties"];
    get_properties2: PFN_vkGetPhysicalDeviceProperties2 =
        [c"vkGetPhysicalDeviceProperties2", c"vkGetPhysicalDeviceProperties2KHR"];
    get_features: PFN_vkGetPhysicalDeviceFeatures = [c"vkGetPhysicalDeviceFeatures"];
    get_features2: PFN_vkGetPhysicalDeviceFeatures2 =
        [c"vkGetPhysicalDeviceFeatures2", c"vkGetPhysicalDeviceFeatures2KHR"];
    get_memory_properties: PFN_vkGetPhysicalDeviceMemoryProperties = [c"vkGetPhysicalDeviceMemoryProperties"];
    get_memory_properties2: PFN_vkGetPhysicalDeviceMemoryProperties2 =
        [c"vkGetPhysicalDeviceMemoryProperties2", c"vkGetPhysicalDeviceMemoryProperties2KHR"];
    get_format_properties: PFN_vkGetPhysicalDeviceFormatProperties = [c"vkGetPhysicalDeviceFormatProperties"];
    get_format_properties2: PFN_vkGetPhysicalDeviceFormatProperties2 =
        [c"vkGetPhysicalDeviceFormatProperties2", c"vkGetPhysicalDeviceFormatProperties2KHR"];
    get_image_format_properties: PFN_vkGetPhysicalDeviceImageFormatProperties = [c"vkGetPhysicalDeviceImageFormatProperties"];
    get_image_format_properties2: PFN_vkGetPhysicalDeviceImageFormatProperties2 =
        [c"vkGetPhysicalDeviceImageFormatProperties2", c"vkGetPhysicalDeviceImageFormatProperties2KHR"];
    enumerate_device_extensions: PFN_vkEnumerateDeviceExtensionProperties = [c"vkEnumerateDeviceExtensionProperties"];
    create_device: PFN_vkCreateDevice = [c"vkCreateDevice"];
    get_device_proc_addr: PFN_vkGetDeviceProcAddr = [c"vkGetDeviceProcAddr"];
    external_semaphore_props: PFN_vkGetPhysicalDeviceExternalSemaphoreProperties =
        [c"vkGetPhysicalDeviceExternalSemaphoreProperties", c"vkGetPhysicalDeviceExternalSemaphorePropertiesKHR"];
    external_fence_props: PFN_vkGetPhysicalDeviceExternalFenceProperties =
        [c"vkGetPhysicalDeviceExternalFenceProperties", c"vkGetPhysicalDeviceExternalFencePropertiesKHR"];
});

pub struct AppInfo {
    pub app_name: String,
    pub engine_name: String,
    pub engine_version: u32,
    pub api_version: u32,
}

impl AppInfo {
    pub fn engine_is(&self, needle: &str) -> bool {
        self.engine_name.to_ascii_lowercase().contains(needle)
    }
}

#[repr(C)]
pub struct Instance {
    pub disp: Dispatchable,
    pub real: vk::Instance,
    pub f: InstanceFns,
    pub pd_table: SlotTable,
    /// Boxed: physical device handles point at these and must not move.
    #[allow(clippy::vec_box)]
    pub physdevs: Mutex<Vec<Box<PhysicalDevice>>>,
    pub app: AppInfo,
    pub swapchain_colorspace: bool,
}

// SAFETY: driver handles are thread-safe per Vulkan rules; mutable state is behind Mutex.
unsafe impl Send for Instance {}
unsafe impl Sync for Instance {}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Placed {
    Native,
    Emulated,
    Off,
}

#[repr(C)]
pub struct PhysicalDevice {
    pub disp: Dispatchable,
    pub instance: *const Instance,
    pub real: vk::PhysicalDevice,
    pub driver_id: vk::DriverId,
    pub driver_version: u32,
    pub api_version: u32,
    pub vendor_id: u32,
    pub name: String,
    pub max_image_dim: u32,
    pub mem: vk::PhysicalDeviceMemoryProperties,
    pub driver_exts: HashSet<String>,
    pub advertised: Vec<vk::ExtensionProperties>,
    pub placed: Placed,
    pub dma_heap: OnceLock<Option<OwnedFd>>,
    pub sem_sync_fd: (bool, bool),
    pub fence_sync_fd: (bool, bool),
    /// The driver's own core features (before the forced ones).
    pub base_features: vk::PhysicalDeviceFeatures,
    pub limits: vk::PhysicalDeviceLimits,
    /// BCn emulation: resolved WRAPPER_EMULATE_BCN mode and per-format masks (bcn.rs).
    pub bcn_mode: i64,
    pub bcn_native: u32,
    pub bcn_advertise: u32,
    pub bcn_emulate: u32,
}

// SAFETY: as Instance.
unsafe impl Send for PhysicalDevice {}
unsafe impl Sync for PhysicalDevice {}

impl PhysicalDevice {
    pub fn instance(&self) -> &Instance {
        // SAFETY: a physical device never outlives its instance (Vulkan object lifetime rules).
        unsafe { &*self.instance }
    }
    pub fn is_qualcomm_blob(&self) -> bool {
        self.driver_id == vk::DriverId::QUALCOMM_PROPRIETARY
    }
    pub fn is_arm_blob(&self) -> bool {
        self.driver_id == vk::DriverId::ARM_PROPRIETARY
    }
    /// Any Adreno driver (Qualcomm's or Turnip): the GPU the Rust adapter was proven on.
    pub fn is_adreno(&self) -> bool {
        self.vendor_id == 0x5143 || self.driver_id == vk::DriverId::QUALCOMM_PROPRIETARY || self.driver_id == vk::DriverId::MESA_TURNIP
    }
    pub fn advertises(&self, name: &CStr) -> bool {
        self.advertised.iter().any(|e| util::cstr_array(&e.extension_name).as_bytes() == name.to_bytes())
    }
}

/// # Safety
/// `h` must be a VkInstance this adapter returned.
pub unsafe fn instance<'a>(h: vk::Instance) -> Option<&'a Instance> {
    // SAFETY: forwarded.
    unsafe { dispatch::from_handle(vk::Handle::as_raw(h)) }
}

/// # Safety
/// `h` must be a VkPhysicalDevice this adapter returned.
pub unsafe fn physdev<'a>(h: vk::PhysicalDevice) -> Option<&'a PhysicalDevice> {
    // SAFETY: forwarded.
    unsafe { dispatch::from_handle(vk::Handle::as_raw(h)) }
}

// ---- Extension lists ---------------------------------------------------------------------------

/// Instance extensions the adapter serves itself (WSI); the driver's own copies are hidden.
pub fn own_instance_exts() -> Vec<vk::ExtensionProperties> {
    vec![
        ext(vk::KHR_SURFACE_NAME, vk::KHR_SURFACE_SPEC_VERSION),
        ext(vk::KHR_WAYLAND_SURFACE_NAME, vk::KHR_WAYLAND_SURFACE_SPEC_VERSION),
        ext(vk::KHR_GET_SURFACE_CAPABILITIES2_NAME, vk::KHR_GET_SURFACE_CAPABILITIES2_SPEC_VERSION),
        ext(vk::EXT_SWAPCHAIN_COLORSPACE_NAME, vk::EXT_SWAPCHAIN_COLORSPACE_SPEC_VERSION),
        ext(vk::EXT_SURFACE_MAINTENANCE1_NAME, vk::EXT_SURFACE_MAINTENANCE1_SPEC_VERSION),
    ]
}

const HIDDEN_INSTANCE_EXTS: &[&str] = &[
    "VK_EXT_debug_utils",
    "VK_EXT_debug_report",
    "VK_KHR_surface",
    "VK_KHR_android_surface",
    "VK_KHR_wayland_surface",
    "VK_KHR_xcb_surface",
    "VK_KHR_xlib_surface",
    "VK_KHR_get_surface_capabilities2",
    "VK_EXT_swapchain_colorspace",
    "VK_KHR_surface_protected_capabilities",
    "VK_GOOGLE_surfaceless_query",
    "VK_EXT_surface_maintenance1",
    "VK_KHR_surface_maintenance1",
    "VK_KHR_portability_enumeration",
    "VK_KHR_display",
    "VK_KHR_get_display_properties2",
    "VK_EXT_display_surface_counter",
    "VK_EXT_direct_mode_display",
    "VK_EXT_acquire_drm_display",
    "VK_EXT_headless_surface",
    "VK_LUNARG_direct_driver_loading",
];

pub fn instance_ext_list(driver: &[vk::ExtensionProperties]) -> Vec<vk::ExtensionProperties> {
    let mut out: Vec<vk::ExtensionProperties> =
        driver.iter().filter(|e| !HIDDEN_INSTANCE_EXTS.contains(&ext_name(e).as_str())).copied().collect();
    out.extend(own_instance_exts());
    dedup(&mut out);
    out
}

pub fn dedup(v: &mut Vec<vk::ExtensionProperties>) {
    let mut seen = HashSet::new();
    v.retain(|e| seen.insert(ext_name(e)));
}

/// Device extensions served by the adapter's WSI: the driver's (the Android loader's) copies are hidden.
pub const WSI_DEVICE_EXTS: &[&str] = &[
    "VK_KHR_swapchain",
    "VK_KHR_swapchain_mutable_format",
    "VK_KHR_incremental_present",
    "VK_KHR_present_id",
    "VK_KHR_present_wait",
    "VK_KHR_present_id2",
    "VK_KHR_present_wait2",
    "VK_EXT_swapchain_maintenance1",
    "VK_KHR_swapchain_maintenance1",
    "VK_EXT_hdr_metadata",
    "VK_GOOGLE_display_timing",
    "VK_KHR_shared_presentable_image",
    "VK_EXT_image_compression_control_swapchain",
    "VK_EXT_display_control",
    "VK_EXT_full_screen_exclusive",
    "VK_KHR_display_swapchain",
    "VK_ANDROID_native_buffer",
    "VK_EXT_present_timing",
    // Object naming with dispatchable handles would reach the driver with our wrappers.
    "VK_EXT_debug_marker",
];

pub struct ExtCtx<'a> {
    pub qualcomm_blob: bool,
    pub arm_blob: bool,
    pub mali_hide_exts: bool,
    pub dxvk: bool,
    pub dxvk_ge_2_7: bool,
    pub disable_placed: bool,
    pub disable_present_wait: bool,
    pub blacklist: &'a [String],
}

/// The device extension list the game sees, and how placed mapping is provided.
pub fn device_ext_list(driver: &[vk::ExtensionProperties], ctx: &ExtCtx) -> (Vec<vk::ExtensionProperties>, Placed) {
    let names: HashSet<String> = driver.iter().map(ext_name).collect();
    let mut hide: HashSet<&str> = WSI_DEVICE_EXTS.iter().copied().collect();
    if ctx.qualcomm_blob {
        hide.insert("VK_KHR_shader_float_controls");
        if ctx.dxvk {
            hide.insert("VK_EXT_line_rasterization");
            hide.insert("VK_KHR_line_rasterization");
        }
    }
    // Classic wrapper_physical_device.c 274-286: the Arm blob's calibrated timestamps and extended dynamic
    // state (1 and 2) are not offered (the KHR calibrated timestamps too: the same driver code).
    if ctx.arm_blob {
        hide.insert("VK_EXT_calibrated_timestamps");
        hide.insert("VK_KHR_calibrated_timestamps");
        hide.insert("VK_EXT_extended_dynamic_state");
        hide.insert("VK_EXT_extended_dynamic_state2");
    }
    // BANNER_MALI_HIDE_EXTS (FristOneRR PanVK + DXVK 2.x): the dynamic rendering EXTENSION goes (1.3 core
    // dynamic rendering stays); present_id / present_wait are left out below.
    if ctx.mali_hide_exts {
        hide.insert("VK_KHR_dynamic_rendering");
    }
    let mut out: Vec<vk::ExtensionProperties> = driver
        .iter()
        .filter(|e| {
            let n = ext_name(e);
            !hide.contains(n.as_str()) && !ctx.blacklist.contains(&n)
        })
        .copied()
        .collect();
    out.push(ext(vk::KHR_SWAPCHAIN_NAME, vk::KHR_SWAPCHAIN_SPEC_VERSION));
    out.push(ext(vk::KHR_SWAPCHAIN_MUTABLE_FORMAT_NAME, vk::KHR_SWAPCHAIN_MUTABLE_FORMAT_SPEC_VERSION));
    out.push(ext(vk::KHR_INCREMENTAL_PRESENT_NAME, vk::KHR_INCREMENTAL_PRESENT_SPEC_VERSION));
    if !ctx.mali_hide_exts {
        out.push(ext(vk::KHR_PRESENT_ID_NAME, vk::KHR_PRESENT_ID_SPEC_VERSION));
        if !ctx.disable_present_wait {
            out.push(ext(vk::KHR_PRESENT_WAIT_NAME, vk::KHR_PRESENT_WAIT_SPEC_VERSION));
        }
    }
    out.push(ext(vk::EXT_SWAPCHAIN_MAINTENANCE1_NAME, vk::EXT_SWAPCHAIN_MAINTENANCE1_SPEC_VERSION));
    out.push(ext(vk::EXT_HDR_METADATA_NAME, vk::EXT_HDR_METADATA_SPEC_VERSION));

    let placed = if names.contains("VK_EXT_map_memory_placed") {
        if ctx.disable_placed {
            out.retain(|e| ext_name(e) != "VK_EXT_map_memory_placed");
            Placed::Off
        } else {
            Placed::Native
        }
    } else if ctx.disable_placed || !names.contains("VK_KHR_external_memory_fd") {
        Placed::Off
    } else {
        out.push(ext(vk::EXT_MAP_MEMORY_PLACED_NAME, vk::EXT_MAP_MEMORY_PLACED_SPEC_VERSION));
        if !names.contains("VK_KHR_map_memory2") {
            out.push(ext(vk::KHR_MAP_MEMORY2_NAME, vk::KHR_MAP_MEMORY2_SPEC_VERSION));
        }
        Placed::Emulated
    };
    if ctx.qualcomm_blob && ctx.dxvk_ge_2_7 && !names.contains("VK_KHR_pipeline_library") {
        out.push(ext(vk::KHR_PIPELINE_LIBRARY_NAME, vk::KHR_PIPELINE_LIBRARY_SPEC_VERSION));
    }
    // Classic: the Arm blob + DXVK gets VK_EXT_robustness2 offered whether or not the driver has it (not
    // forwarded to the driver then, and its feature struct is kept from it; device.rs).
    if ctx.arm_blob && ctx.dxvk && !names.contains("VK_EXT_robustness2") {
        out.push(ext(vk::EXT_ROBUSTNESS2_NAME, vk::EXT_ROBUSTNESS2_SPEC_VERSION));
    }
    dedup(&mut out);
    (out, placed)
}

// ---- Global commands ---------------------------------------------------------------------------

unsafe fn driver_instance_exts() -> Vec<vk::ExtensionProperties> {
    let Some(d) = crate::driver::get() else { return Vec::new() };
    let mut n = 0u32;
    // SAFETY: two-call enumeration with valid pointers.
    unsafe {
        if (d.enumerate_instance_extensions)(std::ptr::null(), &mut n, std::ptr::null_mut()) != vk::Result::SUCCESS {
            return Vec::new();
        }
        let mut v = vec![vk::ExtensionProperties::default(); n as usize];
        let r = (d.enumerate_instance_extensions)(std::ptr::null(), &mut n, v.as_mut_ptr());
        if r != vk::Result::SUCCESS && r != vk::Result::INCOMPLETE {
            return Vec::new();
        }
        v.truncate(n as usize);
        v
    }
}

pub unsafe extern "system" fn enumerate_instance_extension_properties(
    layer: *const c_char,
    count: *mut u32,
    props: *mut vk::ExtensionProperties,
) -> vk::Result {
    if !layer.is_null() {
        return vk::Result::ERROR_LAYER_NOT_PRESENT;
    }
    // SAFETY: forwarded app pointers.
    unsafe {
        let list = instance_ext_list(&driver_instance_exts());
        fill_out(&list, count, props)
    }
}

pub unsafe extern "system" fn enumerate_instance_layer_properties(count: *mut u32, _p: *mut vk::LayerProperties) -> vk::Result {
    if !count.is_null() {
        // SAFETY: app pointer.
        unsafe { *count = 0 };
    }
    vk::Result::SUCCESS
}

pub unsafe extern "system" fn enumerate_instance_version(v: *mut u32) -> vk::Result {
    if v.is_null() {
        return vk::Result::ERROR_INITIALIZATION_FAILED;
    }
    let Some(d) = crate::driver::get() else {
        // SAFETY: app pointer.
        unsafe { *v = vk::API_VERSION_1_0 };
        return vk::Result::SUCCESS;
    };
    // SAFETY: driver call with a valid pointer.
    unsafe {
        match d.enumerate_instance_version {
            Some(f) => f(v),
            None => {
                *v = vk::API_VERSION_1_0;
                vk::Result::SUCCESS
            }
        }
    }
}

pub unsafe extern "system" fn create_instance(
    ci: *const vk::InstanceCreateInfo,
    alloc: *const vk::AllocationCallbacks,
    out: *mut vk::Instance,
) -> vk::Result {
    let Some(d) = crate::driver::get() else { return vk::Result::ERROR_INCOMPATIBLE_DRIVER };
    if ci.is_null() || out.is_null() {
        return vk::Result::ERROR_INITIALIZATION_FAILED;
    }
    // SAFETY: valid app create info per Vulkan rules.
    unsafe {
        let ci = &*ci;
        let driver_exts: HashSet<String> = driver_instance_exts().iter().map(ext_name).collect();
        let own: HashSet<String> = own_instance_exts().iter().map(ext_name).collect();
        let app_names = util::names(ci.pp_enabled_extension_names, ci.enabled_extension_count);
        let mut fwd: Vec<String> = Vec::new();
        for n in &app_names {
            if !own.contains(n) && driver_exts.contains(n) && !fwd.contains(n) {
                fwd.push(n.clone());
            } else if !own.contains(n) && !driver_exts.contains(n) {
                warning!("instance: the app asked for {n}, which the driver lacks: not forwarded");
            }
        }
        for n in [
            "VK_KHR_get_physical_device_properties2",
            "VK_KHR_external_memory_capabilities",
            "VK_KHR_external_semaphore_capabilities",
            "VK_KHR_external_fence_capabilities",
        ] {
            if driver_exts.contains(n) && !fwd.iter().any(|f| f == n) {
                fwd.push(n.to_string());
            }
        }
        let c_names: Vec<CString> = fwd.iter().filter_map(|n| CString::new(n.as_str()).ok()).collect();
        let ptrs: Vec<*const c_char> = c_names.iter().map(|c| c.as_ptr()).collect();

        let driver_version = {
            let mut v = vk::API_VERSION_1_0;
            if let Some(f) = d.enumerate_instance_version {
                let _ = f(&mut v);
            }
            v
        };
        let app_info = if ci.p_application_info.is_null() { None } else { Some(&*ci.p_application_info) };
        let cs = |p: *const c_char| if p.is_null() { String::new() } else { CStr::from_ptr(p).to_string_lossy().into_owned() };
        let app = AppInfo {
            app_name: app_info.map(|a| cs(a.p_application_name)).unwrap_or_else(|| "wrapper".into()),
            engine_name: app_info.map(|a| cs(a.p_engine_name)).unwrap_or_else(|| "wrapper".into()),
            engine_version: app_info.map(|a| a.engine_version).unwrap_or(0),
            api_version: app_info.map(|a| a.api_version).filter(|v| *v != 0).unwrap_or(vk::API_VERSION_1_0),
        };
        let fallback_info = vk::ApplicationInfo {
            p_application_name: c"wrapper".as_ptr(),
            p_engine_name: c"wrapper".as_ptr(),
            api_version: driver_version,
            ..Default::default()
        };
        let mut dci = *ci;
        dci.flags &= !vk::InstanceCreateFlags::ENUMERATE_PORTABILITY_KHR;
        dci.enabled_extension_count = ptrs.len() as u32;
        dci.pp_enabled_extension_names = if ptrs.is_empty() { std::ptr::null() } else { ptrs.as_ptr() };
        dci.enabled_layer_count = 0;
        dci.pp_enabled_layer_names = std::ptr::null();
        if app_info.is_none() {
            dci.p_application_info = &fallback_info;
        }
        crate::mali::log_switches();
        let mut real = vk::Instance::null();
        let r = (d.create_instance)(&dci, alloc, &mut real);
        if r != vk::Result::SUCCESS {
            warning!("instance: driver vkCreateInstance failed ({r:?})");
            return r;
        }
        let gipa = d.gipa;
        let f = InstanceFns::load(|n| util::from_pfn(gipa(real, n.as_ptr())));
        let pd_table = SlotTable::new();
        let swapchain_colorspace = app_names.iter().any(|n| n == "VK_EXT_swapchain_colorspace");
        let inst = Box::new(Instance {
            disp: Dispatchable::new(vk::Handle::as_raw(real) as usize, &pd_table),
            real,
            f,
            pd_table,
            physdevs: Mutex::new(Vec::new()),
            app,
            swapchain_colorspace,
        });
        info!(
            "instance: app \"{}\" engine \"{}\" {} api {}; {} extensions forwarded",
            inst.app.app_name,
            inst.app.engine_name,
            util::version_str(inst.app.engine_version),
            util::version_str(inst.app.api_version),
            fwd.len()
        );
        *out = vk::Handle::from_raw(Box::into_raw(inst) as usize as u64);
        vk::Result::SUCCESS
    }
}

pub unsafe extern "system" fn destroy_instance(h: vk::Instance, alloc: *const vk::AllocationCallbacks) {
    if h == vk::Instance::null() {
        return;
    }
    // SAFETY: h is ours; the app has destroyed every child object (Vulkan rules).
    unsafe {
        let inst = Box::from_raw(vk::Handle::as_raw(h) as usize as *mut Instance);
        if let Some(f) = inst.f.destroy_instance {
            f(inst.real, alloc);
        }
        drop(inst);
    }
}

// ---- Physical devices --------------------------------------------------------------------------

unsafe fn setup_physdev(inst: &Instance, real: vk::PhysicalDevice) -> Box<PhysicalDevice> {
    let cfg = env::get();
    // SAFETY: driver queries on a valid physical device.
    unsafe {
        let mut drv = vk::PhysicalDeviceDriverProperties::default();
        let mut props2 = vk::PhysicalDeviceProperties2::default();
        let props = if let Some(f) = inst.f.get_properties2 {
            props2.p_next = &mut drv as *mut _ as *mut std::ffi::c_void;
            f(real, &mut props2);
            props2.properties
        } else {
            let mut p = vk::PhysicalDeviceProperties::default();
            if let Some(f) = inst.f.get_properties {
                f(real, &mut p);
            }
            p
        };
        let name = util::cstr_array(&props.device_name);
        let mut driver_id = drv.driver_id;
        if driver_id == vk::DriverId::default() && props.vendor_id == 0x5143 {
            driver_id = if name.contains("Turnip") { vk::DriverId::MESA_TURNIP } else { vk::DriverId::QUALCOMM_PROPRIETARY };
        }
        let mut mem = vk::PhysicalDeviceMemoryProperties::default();
        if let Some(f) = inst.f.get_memory_properties {
            f(real, &mut mem);
        }
        let mut exts = Vec::new();
        if let Some(f) = inst.f.enumerate_device_extensions {
            let mut n = 0u32;
            if f(real, std::ptr::null(), &mut n, std::ptr::null_mut()) == vk::Result::SUCCESS {
                exts = vec![vk::ExtensionProperties::default(); n as usize];
                let _ = f(real, std::ptr::null(), &mut n, exts.as_mut_ptr());
                exts.truncate(n as usize);
            }
        }
        let arm_blob = driver_id == vk::DriverId::ARM_PROPRIETARY;
        let ctx = ExtCtx {
            qualcomm_blob: driver_id == vk::DriverId::QUALCOMM_PROPRIETARY,
            arm_blob,
            mali_hide_exts: cfg.mali_hide_exts,
            dxvk: inst.app.engine_is("dxvk"),
            dxvk_ge_2_7: inst.app.engine_is("dxvk") && inst.app.engine_version >= vk::make_api_version(0, 2, 7, 0),
            disable_placed: cfg.disable_placed,
            disable_present_wait: cfg.disable_present_wait,
            blacklist: &cfg.ext_blacklist,
        };
        let (advertised, placed) = device_ext_list(&exts, &ctx);
        let sem_sync_fd = external_semaphore(inst, real);
        let fence_sync_fd = external_fence(inst, real);
        info!(
            "physical device: {name} ({driver_id:?}, driver {}, api {}, vendor {:#06x}); {} driver extensions, {} shown; \
             placed mapping {placed:?}; sync_fd semaphore export/import {:?}, fence {:?}",
            util::version_str(props.driver_version),
            util::version_str(props.api_version),
            props.vendor_id,
            exts.len(),
            advertised.len(),
            sem_sync_fd,
            fence_sync_fd
        );
        if driver_id == vk::DriverId::MESA_TURNIP {
            crate::kgsl::apply();
        }
        let mut base_features = vk::PhysicalDeviceFeatures::default();
        if let Some(f) = inst.f.get_features {
            f(real, &mut base_features);
        }
        let base_bc = base_features.texture_compression_bc != vk::FALSE;
        let bcn_mode = crate::bcn::resolve_mode(cfg.emulate_bcn, driver_id, props.driver_version, base_bc);
        let bcn_native = if bcn_mode >= 1 { crate::bcn::native_formats(inst.f.get_format_properties, real, base_bc) } else { 0 };
        let (bcn_advertise, bcn_emulate) = crate::bcn::masks(bcn_mode, driver_id, bcn_native);
        if bcn_mode != 0 || cfg.emulate_bcn.is_some_and(|m| m != 0) {
            info!(
                "physical device: BCn emulation mode {bcn_mode} (WRAPPER_EMULATE_BCN {}): {} BC formats native, {} advertised, {} decoded on the CPU",
                cfg.emulate_bcn.map(|m| m.to_string()).unwrap_or_else(|| "unset = 3".into()),
                bcn_native.count_ones(),
                bcn_advertise.count_ones(),
                bcn_emulate.count_ones()
            );
        }
        log_vendor_hacks(&ctx, driver_id, props.driver_version, &inst.app);
        Box::new(PhysicalDevice {
            disp: Dispatchable::new(vk::Handle::as_raw(real) as usize, &inst.pd_table),
            instance: inst,
            real,
            driver_id,
            driver_version: props.driver_version,
            api_version: props.api_version,
            vendor_id: props.vendor_id,
            name,
            max_image_dim: props.limits.max_image_dimension2_d.max(1),
            mem,
            driver_exts: exts.iter().map(ext_name).collect(),
            advertised,
            placed,
            dma_heap: OnceLock::new(),
            sem_sync_fd,
            fence_sync_fd,
            base_features,
            limits: props.limits,
            bcn_mode,
            bcn_native,
            bcn_advertise,
            bcn_emulate,
        })
    }
}

/// Classic's WRAPPER_LOG(info, ...) lines for the per-driver changes, plus one adapter log line.
fn log_vendor_hacks(ctx: &ExtCtx, driver_id: vk::DriverId, driver_version: u32, app: &AppInfo) {
    use crate::wlog::wlog;
    let mut said = Vec::new();
    if ctx.qualcomm_blob {
        if ctx.dxvk {
            wlog!(INFO, "Disabling VK_EXT_line_rasterization");
            said.push("no line_rasterization");
            if ctx.dxvk_ge_2_7 {
                wlog!(INFO, "Faking VK_KHR_pipeline_library");
                said.push("pipeline_library faked");
            }
        }
        if clvk_global_priority_off(driver_id, driver_version, app) {
            wlog!(INFO, "Disabling globalPriorityQueue feature");
            said.push("globalPriorityQuery off (clvk)");
        }
        wlog!(INFO, "Disabling VK_KHR_shader_float_controls");
        said.push("no shader_float_controls");
    }
    if ctx.arm_blob {
        if ctx.dxvk {
            wlog!(INFO, "Faking VK_EXT_robustness2");
            wlog!(INFO, "Faking dualSrcBlend feature");
            wlog!(INFO, "Faking multiDrawIndirect feature");
            said.push("robustness2 / dualSrcBlend / multiDrawIndirect faked (DXVK)");
        }
        wlog!(INFO, "Disabling VK_EXT_calibrated_timestamps");
        wlog!(INFO, "Disabling VK_EXT_extended_dynamic_state and VK_EXT_extended_dynamic_state2");
        said.push("no calibrated_timestamps / extended_dynamic_state(2)");
        said.push("SPIR-V edits");
    }
    if ctx.mali_hide_exts {
        said.push("BANNER_MALI_HIDE_EXTS: no present_id / present_wait / dynamic_rendering extension");
    }
    if !said.is_empty() {
        info!("physical device: driver workarounds: {}", said.join(", "));
    }
}

/// Classic: Qualcomm blob newer than 512.744 running clvk -> globalPriorityQuery off.
pub fn clvk_global_priority_off(driver_id: vk::DriverId, driver_version: u32, app: &AppInfo) -> bool {
    driver_id == vk::DriverId::QUALCOMM_PROPRIETARY && driver_version > vk::make_api_version(0, 512, 744, 0) && app.app_name.contains("clvk")
}

unsafe fn external_semaphore(inst: &Instance, pd: vk::PhysicalDevice) -> (bool, bool) {
    let Some(f) = inst.f.external_semaphore_props else { return (false, false) };
    let info = vk::PhysicalDeviceExternalSemaphoreInfo {
        handle_type: vk::ExternalSemaphoreHandleTypeFlags::SYNC_FD,
        ..Default::default()
    };
    let mut p = vk::ExternalSemaphoreProperties::default();
    // SAFETY: valid structs.
    unsafe { f(pd, &info, &mut p) };
    (
        p.external_semaphore_features.contains(vk::ExternalSemaphoreFeatureFlags::EXPORTABLE),
        p.external_semaphore_features.contains(vk::ExternalSemaphoreFeatureFlags::IMPORTABLE),
    )
}

unsafe fn external_fence(inst: &Instance, pd: vk::PhysicalDevice) -> (bool, bool) {
    let Some(f) = inst.f.external_fence_props else { return (false, false) };
    let info = vk::PhysicalDeviceExternalFenceInfo {
        handle_type: vk::ExternalFenceHandleTypeFlags::SYNC_FD,
        ..Default::default()
    };
    let mut p = vk::ExternalFenceProperties::default();
    // SAFETY: valid structs.
    unsafe { f(pd, &info, &mut p) };
    (
        p.external_fence_features.contains(vk::ExternalFenceFeatureFlags::EXPORTABLE),
        p.external_fence_features.contains(vk::ExternalFenceFeatureFlags::IMPORTABLE),
    )
}

unsafe fn real_physdevs(inst: &Instance) -> Result<Vec<vk::PhysicalDevice>, vk::Result> {
    let f = inst.f.enumerate_physical_devices.ok_or(vk::Result::ERROR_INITIALIZATION_FAILED)?;
    let mut n = 0u32;
    // SAFETY: two-call enumeration.
    unsafe {
        let r = f(inst.real, &mut n, std::ptr::null_mut());
        if r != vk::Result::SUCCESS {
            return Err(r);
        }
        let mut v = vec![vk::PhysicalDevice::null(); n as usize];
        let r = f(inst.real, &mut n, v.as_mut_ptr());
        if r != vk::Result::SUCCESS && r != vk::Result::INCOMPLETE {
            return Err(r);
        }
        v.truncate(n as usize);
        Ok(v)
    }
}

/// The wrapper for a driver physical device (created on first sight).
unsafe fn wrap_physdev(inst: &Instance, real: vk::PhysicalDevice) -> vk::PhysicalDevice {
    let Ok(mut list) = inst.physdevs.lock() else { return vk::PhysicalDevice::null() };
    if let Some(p) = list.iter().find(|p| p.real == real) {
        return vk::Handle::from_raw(&**p as *const PhysicalDevice as usize as u64);
    }
    // SAFETY: real is a valid driver physical device.
    let p = unsafe { setup_physdev(inst, real) };
    let h = vk::Handle::from_raw(&*p as *const PhysicalDevice as usize as u64);
    list.push(p);
    h
}

pub unsafe extern "system" fn enumerate_physical_devices(
    h: vk::Instance,
    count: *mut u32,
    out: *mut vk::PhysicalDevice,
) -> vk::Result {
    // SAFETY: h is ours; app pointers forwarded.
    unsafe {
        let Some(inst) = instance(h) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let reals = match real_physdevs(inst) {
            Ok(v) => v,
            Err(e) => return e,
        };
        let wrapped: Vec<vk::PhysicalDevice> = reals.iter().map(|r| wrap_physdev(inst, *r)).collect();
        fill_out(&wrapped, count, out)
    }
}

pub unsafe extern "system" fn enumerate_physical_device_groups(
    h: vk::Instance,
    count: *mut u32,
    out: *mut vk::PhysicalDeviceGroupProperties,
) -> vk::Result {
    // SAFETY: h is ours; app pointers forwarded.
    unsafe {
        let Some(inst) = instance(h) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        if count.is_null() {
            return vk::Result::ERROR_INITIALIZATION_FAILED;
        }
        let groups: Vec<(Vec<vk::PhysicalDevice>, vk::Bool32)> = match inst.f.enumerate_physical_device_groups {
            Some(f) => {
                let mut n = 0u32;
                let r = f(inst.real, &mut n, std::ptr::null_mut());
                if r != vk::Result::SUCCESS {
                    return r;
                }
                let mut v = vec![vk::PhysicalDeviceGroupProperties::default(); n as usize];
                let r = f(inst.real, &mut n, v.as_mut_ptr());
                if r != vk::Result::SUCCESS && r != vk::Result::INCOMPLETE {
                    return r;
                }
                v.truncate(n as usize);
                v.iter()
                    .map(|g| {
                        let k = (g.physical_device_count as usize).min(vk::MAX_DEVICE_GROUP_SIZE);
                        (g.physical_devices[..k].to_vec(), g.subset_allocation)
                    })
                    .collect()
            }
            None => match real_physdevs(inst) {
                Ok(v) => v.into_iter().map(|p| (vec![p], vk::FALSE)).collect(),
                Err(e) => return e,
            },
        };
        if out.is_null() {
            *count = groups.len() as u32;
            return vk::Result::SUCCESS;
        }
        let n = (*count as usize).min(groups.len());
        for (i, (devs, subset)) in groups.iter().take(n).enumerate() {
            let g = &mut *out.add(i);
            g.physical_device_count = devs.len() as u32;
            for (j, d) in devs.iter().enumerate() {
                g.physical_devices[j] = wrap_physdev(inst, *d);
            }
            g.subset_allocation = *subset;
        }
        *count = n as u32;
        if n < groups.len() {
            vk::Result::INCOMPLETE
        } else {
            vk::Result::SUCCESS
        }
    }
}

pub unsafe extern "system" fn enumerate_device_extension_properties(
    pd: vk::PhysicalDevice,
    layer: *const c_char,
    count: *mut u32,
    props: *mut vk::ExtensionProperties,
) -> vk::Result {
    if !layer.is_null() {
        return vk::Result::ERROR_LAYER_NOT_PRESENT;
    }
    // SAFETY: pd is ours.
    unsafe {
        let Some(p) = physdev(pd) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        fill_out(&p.advertised, count, props)
    }
}

/// apiVersion the game sees: WRAPPER_VK_VERSION when set (higher or lower, as in Classic: the app sets
/// 1.3 so old blobs reporting 1.0/1.1 pass DXVK 2.x's check), else the driver's.
pub fn shown_api_version(driver: u32) -> u32 {
    match env::get().vk_version {
        Some(v) => {
            if v > driver {
                crate::log::once!(info, "WRAPPER_VK_VERSION {} raises the driver's {} (promoted commands by extension name)",
                    util::version_str(v), util::version_str(driver));
            }
            v
        }
        None => driver,
    }
}

fn fix_main_properties(p: &mut vk::PhysicalDeviceProperties, pdev: &PhysicalDevice) {
    let cfg = env::get();
    let base = cfg.device_name.clone().unwrap_or_else(|| util::cstr_array(&p.device_name));
    util::set_cstr_array(&mut p.device_name, &format!("Wrapper({base})"));
    if cfg.device_id > 0 {
        p.device_id = cfg.device_id;
    }
    if cfg.vendor_id > 0 {
        p.vendor_id = cfg.vendor_id;
    }
    p.api_version = shown_api_version(pdev.api_version);
}

pub unsafe extern "system" fn get_physical_device_properties(pd: vk::PhysicalDevice, out: *mut vk::PhysicalDeviceProperties) {
    // SAFETY: pd is ours, out valid.
    unsafe {
        let Some(p) = physdev(pd) else { return };
        let Some(f) = p.instance().f.get_properties else { return };
        f(p.real, out);
        if let Some(o) = out.as_mut() {
            fix_main_properties(o, p);
        }
    }
}

fn zero_subgroups(p: &PhysicalDevice) -> bool {
    env::get().zero_subgroups
        || p.driver_id == vk::DriverId::QUALCOMM_PROPRIETARY
        || p.driver_id == vk::DriverId::ARM_PROPRIETARY
}

pub unsafe extern "system" fn get_physical_device_properties2(pd: vk::PhysicalDevice, out: *mut vk::PhysicalDeviceProperties2) {
    // SAFETY: pd is ours; out is a valid output chain.
    unsafe {
        let Some(p) = physdev(pd) else { return };
        let Some(f) = p.instance().f.get_properties2 else { return };
        let Some(o) = out.as_mut() else { return };
        f(p.real, o);
        let driver_version = o.properties.driver_version;
        fix_main_properties(&mut o.properties, p);
        let cfg = env::get();
        let blob = p.is_qualcomm_blob();
        for s in util::chain_iter_mut(o.p_next) {
            match (*s).s_type {
                // Classic: texel-buffer offset alignment 1. Not on Adreno, where the Rust adapter was proven
                // with the driver's own values (a smaller alignment than the hardware's is a real lie).
                vk::StructureType::PHYSICAL_DEVICE_TEXEL_BUFFER_ALIGNMENT_PROPERTIES if !p.is_adreno() => {
                    let t = &mut *(s as *mut vk::PhysicalDeviceTexelBufferAlignmentProperties);
                    t.storage_texel_buffer_offset_alignment_bytes = 1;
                    t.uniform_texel_buffer_offset_alignment_bytes = 1;
                }
                vk::StructureType::PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES if !p.is_adreno() => {
                    let t = &mut *(s as *mut vk::PhysicalDeviceVulkan13Properties);
                    t.storage_texel_buffer_offset_alignment_bytes = 1;
                    t.uniform_texel_buffer_offset_alignment_bytes = 1;
                }
                vk::StructureType::PHYSICAL_DEVICE_MAP_MEMORY_PLACED_PROPERTIES_EXT if p.placed == Placed::Emulated => {
                    let pp = &mut *(s as *mut vk::PhysicalDeviceMapMemoryPlacedPropertiesEXT);
                    pp.min_placed_memory_map_alignment = util::page_size() as u64;
                }
                vk::StructureType::PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES if zero_subgroups(p) => {
                    let v = &mut *(s as *mut vk::PhysicalDeviceVulkan11Properties);
                    v.subgroup_supported_operations = vk::SubgroupFeatureFlags::empty();
                    v.subgroup_supported_stages = vk::ShaderStageFlags::empty();
                }
                vk::StructureType::PHYSICAL_DEVICE_SUBGROUP_PROPERTIES if zero_subgroups(p) => {
                    let v = &mut *(s as *mut vk::PhysicalDeviceSubgroupProperties);
                    v.supported_operations = vk::SubgroupFeatureFlags::empty();
                    v.supported_stages = vk::ShaderStageFlags::empty();
                }
                vk::StructureType::PHYSICAL_DEVICE_FLOAT_CONTROLS_PROPERTIES if blob => {
                    let v = &mut *(s as *mut vk::PhysicalDeviceFloatControlsProperties);
                    v.denorm_behavior_independence = vk::ShaderFloatControlsIndependence::NONE;
                    v.rounding_mode_independence = vk::ShaderFloatControlsIndependence::NONE;
                    v.shader_denorm_flush_to_zero_float16 = vk::FALSE;
                    v.shader_denorm_flush_to_zero_float32 = vk::FALSE;
                    v.shader_rounding_mode_rte_float16 = vk::FALSE;
                    v.shader_rounding_mode_rte_float32 = vk::FALSE;
                    v.shader_signed_zero_inf_nan_preserve_float16 = vk::FALSE;
                    v.shader_signed_zero_inf_nan_preserve_float32 = vk::FALSE;
                }
                vk::StructureType::PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES => {
                    let v = &mut *(s as *mut vk::PhysicalDeviceVulkan12Properties);
                    if blob {
                        v.denorm_behavior_independence = vk::ShaderFloatControlsIndependence::NONE;
                        v.rounding_mode_independence = vk::ShaderFloatControlsIndependence::NONE;
                        v.shader_denorm_flush_to_zero_float16 = vk::FALSE;
                        v.shader_denorm_flush_to_zero_float32 = vk::FALSE;
                        v.shader_rounding_mode_rte_float16 = vk::FALSE;
                        v.shader_rounding_mode_rte_float32 = vk::FALSE;
                        v.shader_signed_zero_inf_nan_preserve_float16 = vk::FALSE;
                        v.shader_signed_zero_inf_nan_preserve_float32 = vk::FALSE;
                    }
                    if cfg.driver_id > 0 {
                        v.driver_id = vk::DriverId::from_raw(cfg.driver_id as i32);
                    }
                    util::set_cstr_array(&mut v.driver_info, &util::version_str(driver_version));
                    util::set_cstr_array(&mut v.driver_name, "Wrapper driver");
                }
                _ => {}
            }
        }
    }
}

/// Core features the Classic adapter always reports (wrapper_physical_device.c 181-211), plus
/// dualSrcBlend / multiDrawIndirect for the Arm blob + DXVK. Turned back off at vkCreateDevice where the
/// driver lacks them (device.rs mask_forced).
pub fn force_core_features(f: &mut vk::PhysicalDeviceFeatures, arm_dxvk: bool) {
    f.multi_viewport = vk::TRUE;
    f.depth_clamp = vk::TRUE;
    f.depth_bias_clamp = vk::TRUE;
    f.texture_compression_bc = vk::TRUE;
    f.fill_mode_non_solid = vk::TRUE;
    f.shader_clip_distance = vk::TRUE;
    f.shader_cull_distance = vk::TRUE;
    if arm_dxvk {
        f.dual_src_blend = vk::TRUE;
        f.multi_draw_indirect = vk::TRUE;
    }
}

fn arm_dxvk(p: &PhysicalDevice) -> bool {
    p.is_arm_blob() && p.instance().app.engine_is("dxvk")
}

pub unsafe extern "system" fn get_physical_device_features(pd: vk::PhysicalDevice, out: *mut vk::PhysicalDeviceFeatures) {
    // SAFETY: pd is ours, out valid.
    unsafe {
        let Some(p) = physdev(pd) else { return };
        let Some(f) = p.instance().f.get_features else { return };
        f(p.real, out);
        if let Some(o) = out.as_mut() {
            force_core_features(o, arm_dxvk(p));
        }
    }
}

pub unsafe extern "system" fn get_physical_device_features2(pd: vk::PhysicalDevice, out: *mut vk::PhysicalDeviceFeatures2) {
    // SAFETY: pd is ours; out is a valid output chain.
    unsafe {
        let Some(p) = physdev(pd) else { return };
        let Some(f) = p.instance().f.get_features2 else { return };
        let Some(o) = out.as_mut() else { return };
        f(p.real, o);
        force_core_features(&mut o.features, arm_dxvk(p));
        fix_features_chain(p, o.p_next);
        if shown_api_version(p.api_version) > p.api_version {
            crate::promote::fill(p, o.p_next);
        }
    }
}

/// Our own extensions' feature structs, whatever the driver wrote there.
///
/// # Safety
/// `next` must be a valid output chain.
pub unsafe fn fix_features_chain(p: &PhysicalDevice, next: *mut std::ffi::c_void) {
    let cfg = env::get();
    // SAFETY: forwarded.
    unsafe {
        for s in util::chain_iter_mut(next) {
            match (*s).s_type {
                vk::StructureType::PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR => {
                    (*(s as *mut vk::PhysicalDevicePresentIdFeaturesKHR)).present_id =
                        if cfg.mali_hide_exts { vk::FALSE } else { vk::TRUE };
                }
                vk::StructureType::PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR => {
                    (*(s as *mut vk::PhysicalDevicePresentWaitFeaturesKHR)).present_wait =
                        if cfg.disable_present_wait || cfg.mali_hide_exts { vk::FALSE } else { vk::TRUE };
                }
                vk::StructureType::PHYSICAL_DEVICE_IMAGE_COMPRESSION_CONTROL_SWAPCHAIN_FEATURES_EXT => {
                    (*(s as *mut vk::PhysicalDeviceImageCompressionControlSwapchainFeaturesEXT)).image_compression_control_swapchain =
                        vk::FALSE;
                }
                vk::StructureType::PHYSICAL_DEVICE_GLOBAL_PRIORITY_QUERY_FEATURES_KHR
                    if clvk_global_priority_off(p.driver_id, p.driver_version, &p.instance().app) =>
                {
                    (*(s as *mut vk::PhysicalDeviceGlobalPriorityQueryFeaturesKHR)).global_priority_query = vk::FALSE;
                }
                vk::StructureType::PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT => {
                    (*(s as *mut vk::PhysicalDeviceSwapchainMaintenance1FeaturesEXT)).swapchain_maintenance1 = vk::TRUE;
                }
                vk::StructureType::PHYSICAL_DEVICE_MAP_MEMORY_PLACED_FEATURES_EXT => {
                    let m = &mut *(s as *mut vk::PhysicalDeviceMapMemoryPlacedFeaturesEXT);
                    match p.placed {
                        Placed::Native => {}
                        Placed::Emulated => {
                            m.memory_map_placed = vk::TRUE;
                            m.memory_map_range_placed = vk::FALSE;
                            m.memory_unmap_reserve = vk::TRUE;
                        }
                        Placed::Off => {
                            m.memory_map_placed = vk::FALSE;
                            m.memory_map_range_placed = vk::FALSE;
                            m.memory_unmap_reserve = vk::FALSE;
                        }
                    }
                }
                _ => {}
            }
        }
    }
}

fn fix_memory(m: &mut vk::PhysicalDeviceMemoryProperties) {
    let mb = env::get().vmem_max_mb;
    if mb > 0 && m.memory_heap_count > 0 {
        m.memory_heaps[0].size = mb * 1024 * 1024;
    }
}

pub unsafe extern "system" fn get_physical_device_memory_properties(pd: vk::PhysicalDevice, out: *mut vk::PhysicalDeviceMemoryProperties) {
    // SAFETY: pd is ours, out valid.
    unsafe {
        let Some(p) = physdev(pd) else { return };
        let Some(f) = p.instance().f.get_memory_properties else { return };
        f(p.real, out);
        if let Some(o) = out.as_mut() {
            fix_memory(o);
        }
    }
}

pub unsafe extern "system" fn get_physical_device_memory_properties2(pd: vk::PhysicalDevice, out: *mut vk::PhysicalDeviceMemoryProperties2) {
    // SAFETY: pd is ours, out valid.
    unsafe {
        let Some(p) = physdev(pd) else { return };
        let Some(f) = p.instance().f.get_memory_properties2 else { return };
        f(p.real, out);
        if let Some(o) = out.as_mut() {
            fix_memory(&mut o.memory_properties);
        }
    }
}

// ---- Proc addresses ----------------------------------------------------------------------------

/// Commands the adapter serves itself, by name (instance-level dispatch: any object of ours works).
fn intercepted(name: &[u8]) -> usize {
    use crate::{device as d, memory as m, wsi as w};
    let f: vk::PFN_vkVoidFunction = match name {
        b"vkGetInstanceProcAddr" => pfn!(crate::icd_get_instance_proc_addr as vk::PFN_vkGetInstanceProcAddr),
        // Loader interface v7: these must also be reachable through vk_icdGetInstanceProcAddr.
        b"vk_icdNegotiateLoaderICDInterfaceVersion" => {
            pfn!(crate::vk_icdNegotiateLoaderICDInterfaceVersion as unsafe extern "system" fn(*mut u32) -> vk::Result)
        }
        b"vk_icdGetPhysicalDeviceProcAddr" => pfn!(crate::vk_icdGetPhysicalDeviceProcAddr as vk::PFN_vkGetInstanceProcAddr),
        b"vkCreateInstance" => pfn!(create_instance as vk::PFN_vkCreateInstance),
        b"vkEnumerateInstanceExtensionProperties" => {
            pfn!(enumerate_instance_extension_properties as vk::PFN_vkEnumerateInstanceExtensionProperties)
        }
        b"vkEnumerateInstanceLayerProperties" => {
            pfn!(enumerate_instance_layer_properties as vk::PFN_vkEnumerateInstanceLayerProperties)
        }
        b"vkEnumerateInstanceVersion" => pfn!(enumerate_instance_version as vk::PFN_vkEnumerateInstanceVersion),
        b"vkDestroyInstance" => pfn!(destroy_instance as vk::PFN_vkDestroyInstance),
        b"vkEnumeratePhysicalDevices" => pfn!(enumerate_physical_devices as vk::PFN_vkEnumeratePhysicalDevices),
        b"vkEnumeratePhysicalDeviceGroups" | b"vkEnumeratePhysicalDeviceGroupsKHR" => {
            pfn!(enumerate_physical_device_groups as vk::PFN_vkEnumeratePhysicalDeviceGroups)
        }
        b"vkEnumerateDeviceExtensionProperties" => {
            pfn!(enumerate_device_extension_properties as vk::PFN_vkEnumerateDeviceExtensionProperties)
        }
        b"vkGetPhysicalDeviceProperties" => pfn!(get_physical_device_properties as vk::PFN_vkGetPhysicalDeviceProperties),
        b"vkGetPhysicalDeviceProperties2" | b"vkGetPhysicalDeviceProperties2KHR" => {
            pfn!(get_physical_device_properties2 as vk::PFN_vkGetPhysicalDeviceProperties2)
        }
        b"vkGetPhysicalDeviceFeatures2" | b"vkGetPhysicalDeviceFeatures2KHR" => {
            pfn!(get_physical_device_features2 as vk::PFN_vkGetPhysicalDeviceFeatures2)
        }
        b"vkGetPhysicalDeviceFeatures" => pfn!(get_physical_device_features as vk::PFN_vkGetPhysicalDeviceFeatures),
        b"vkGetPhysicalDeviceFormatProperties" => pfn!(crate::bcn::get_format_properties as vk::PFN_vkGetPhysicalDeviceFormatProperties),
        b"vkGetPhysicalDeviceFormatProperties2" | b"vkGetPhysicalDeviceFormatProperties2KHR" => {
            pfn!(crate::bcn::get_format_properties2 as vk::PFN_vkGetPhysicalDeviceFormatProperties2)
        }
        b"vkGetPhysicalDeviceImageFormatProperties" => {
            pfn!(crate::bcn::get_image_format_properties as vk::PFN_vkGetPhysicalDeviceImageFormatProperties)
        }
        b"vkGetPhysicalDeviceImageFormatProperties2" | b"vkGetPhysicalDeviceImageFormatProperties2KHR" => {
            pfn!(crate::bcn::get_image_format_properties2 as vk::PFN_vkGetPhysicalDeviceImageFormatProperties2)
        }
        b"vkGetPhysicalDeviceMemoryProperties" => {
            pfn!(get_physical_device_memory_properties as vk::PFN_vkGetPhysicalDeviceMemoryProperties)
        }
        b"vkGetPhysicalDeviceMemoryProperties2" | b"vkGetPhysicalDeviceMemoryProperties2KHR" => {
            pfn!(get_physical_device_memory_properties2 as vk::PFN_vkGetPhysicalDeviceMemoryProperties2)
        }
        b"vkCreateDevice" => pfn!(d::create_device as vk::PFN_vkCreateDevice),
        b"vkCreateWaylandSurfaceKHR" => pfn!(w::create_wayland_surface as vk::PFN_vkCreateWaylandSurfaceKHR),
        b"vkDestroySurfaceKHR" => pfn!(w::destroy_surface as vk::PFN_vkDestroySurfaceKHR),
        b"vkGetPhysicalDeviceSurfaceSupportKHR" => pfn!(w::surface_support as vk::PFN_vkGetPhysicalDeviceSurfaceSupportKHR),
        b"vkGetPhysicalDeviceWaylandPresentationSupportKHR" => {
            pfn!(w::wayland_presentation_support as vk::PFN_vkGetPhysicalDeviceWaylandPresentationSupportKHR)
        }
        b"vkGetPhysicalDeviceSurfaceCapabilitiesKHR" => {
            pfn!(w::surface_capabilities as vk::PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)
        }
        b"vkGetPhysicalDeviceSurfaceCapabilities2KHR" => {
            pfn!(w::surface_capabilities2 as vk::PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR)
        }
        b"vkGetPhysicalDeviceSurfaceFormatsKHR" => pfn!(w::surface_formats as vk::PFN_vkGetPhysicalDeviceSurfaceFormatsKHR),
        b"vkGetPhysicalDeviceSurfaceFormats2KHR" => pfn!(w::surface_formats2 as vk::PFN_vkGetPhysicalDeviceSurfaceFormats2KHR),
        b"vkGetPhysicalDeviceSurfacePresentModesKHR" => {
            pfn!(w::surface_present_modes as vk::PFN_vkGetPhysicalDeviceSurfacePresentModesKHR)
        }
        b"vkGetPhysicalDevicePresentRectanglesKHR" => {
            pfn!(w::present_rectangles as vk::PFN_vkGetPhysicalDevicePresentRectanglesKHR)
        }
        // Device-level commands the adapter implements work for any of its devices.
        b"vkGetDeviceProcAddr" => pfn!(d::get_device_proc_addr as vk::PFN_vkGetDeviceProcAddr),
        b"vkDestroyDevice" => pfn!(d::destroy_device as vk::PFN_vkDestroyDevice),
        b"vkGetDeviceQueue" => pfn!(d::get_device_queue as vk::PFN_vkGetDeviceQueue),
        b"vkGetDeviceQueue2" => pfn!(d::get_device_queue2 as vk::PFN_vkGetDeviceQueue2),
        b"vkCreateSwapchainKHR" => pfn!(w::create_swapchain as vk::PFN_vkCreateSwapchainKHR),
        b"vkDestroySwapchainKHR" => pfn!(w::destroy_swapchain as vk::PFN_vkDestroySwapchainKHR),
        b"vkGetSwapchainImagesKHR" => pfn!(w::get_swapchain_images as vk::PFN_vkGetSwapchainImagesKHR),
        b"vkAcquireNextImageKHR" => pfn!(w::acquire_next_image as vk::PFN_vkAcquireNextImageKHR),
        b"vkAcquireNextImage2KHR" => pfn!(w::acquire_next_image2 as vk::PFN_vkAcquireNextImage2KHR),
        b"vkQueuePresentKHR" => pfn!(w::queue_present as vk::PFN_vkQueuePresentKHR),
        b"vkGetDeviceGroupPresentCapabilitiesKHR" => {
            pfn!(w::device_group_present_capabilities as vk::PFN_vkGetDeviceGroupPresentCapabilitiesKHR)
        }
        b"vkGetDeviceGroupSurfacePresentModesKHR" => {
            pfn!(w::device_group_surface_present_modes as vk::PFN_vkGetDeviceGroupSurfacePresentModesKHR)
        }
        b"vkWaitForPresentKHR" => pfn!(w::wait_for_present as vk::PFN_vkWaitForPresentKHR),
        b"vkReleaseSwapchainImagesEXT" => pfn!(w::release_swapchain_images as vk::PFN_vkReleaseSwapchainImagesEXT),
        b"vkSetHdrMetadataEXT" => pfn!(w::set_hdr_metadata as vk::PFN_vkSetHdrMetadataEXT),
        b"vkSetPrivateData" | b"vkSetPrivateDataEXT" => pfn!(d::set_private_data as vk::PFN_vkSetPrivateData),
        b"vkGetPrivateData" | b"vkGetPrivateDataEXT" => pfn!(d::get_private_data as vk::PFN_vkGetPrivateData),
        b"vkAllocateMemory" => pfn!(m::allocate_memory as vk::PFN_vkAllocateMemory),
        b"vkFreeMemory" => pfn!(m::free_memory as vk::PFN_vkFreeMemory),
        b"vkMapMemory2KHR" | b"vkMapMemory2" => pfn!(m::map_memory2 as vk::PFN_vkMapMemory2KHR),
        b"vkUnmapMemory" => pfn!(m::unmap_memory as vk::PFN_vkUnmapMemory),
        b"vkUnmapMemory2KHR" | b"vkUnmapMemory2" => pfn!(m::unmap_memory2 as vk::PFN_vkUnmapMemory2KHR),
        b"vkFlushMappedMemoryRanges" => pfn!(m::flush_ranges as vk::PFN_vkFlushMappedMemoryRanges),
        b"vkInvalidateMappedMemoryRanges" => pfn!(m::invalidate_ranges as vk::PFN_vkInvalidateMappedMemoryRanges),
        _ => None,
    };
    util::from_pfn(f)
}

pub fn get_instance_proc_addr(inst: Option<&Instance>, name: &CStr) -> vk::PFN_vkVoidFunction {
    let b = name.to_bytes();
    let own = intercepted(b);
    if own != 0 {
        return util::to_pfn(own);
    }
    let inst = inst?;
    match dispatch::classify(b) {
        Level::PhysicalDevice => {
            let gipa = crate::driver::get()?.gipa;
            let real = inst.real;
            let raise = env::get().vk_version.is_some();
            // SAFETY: driver GIPA with a valid driver instance.
            util::to_pfn(dispatch::stub_for(&inst.pd_table, name, || unsafe {
                let f = util::from_pfn(gipa(real, name.as_ptr()));
                if f != 0 || !raise {
                    return f;
                }
                crate::device::promoted_alias(name, |n| util::from_pfn(gipa(real, n.as_ptr())))
            }))
        }
        _ => None,
    }
}

pub fn get_physical_device_proc_addr(inst: Option<&Instance>, name: &CStr) -> vk::PFN_vkVoidFunction {
    if dispatch::classify(name.to_bytes()) != Level::PhysicalDevice {
        return None;
    }
    get_instance_proc_addr(inst, name)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn names(v: &[vk::ExtensionProperties]) -> Vec<String> {
        v.iter().map(ext_name).collect()
    }

    #[test]
    fn instance_list_hides_driver_wsi_and_adds_ours() {
        let drv = vec![
            ext(c"VK_KHR_surface", 25),
            ext(c"VK_KHR_android_surface", 6),
            ext(c"VK_EXT_debug_utils", 2),
            ext(c"VK_KHR_get_physical_device_properties2", 2),
        ];
        let n = names(&instance_ext_list(&drv));
        assert!(n.contains(&"VK_KHR_wayland_surface".to_string()));
        assert!(n.contains(&"VK_KHR_get_physical_device_properties2".to_string()));
        assert!(!n.contains(&"VK_KHR_android_surface".to_string()));
        assert!(!n.contains(&"VK_EXT_debug_utils".to_string()));
        assert_eq!(n.iter().filter(|x| *x == "VK_KHR_surface").count(), 1);
    }

    #[test]
    fn device_list_turnip() {
        let drv = vec![
            ext(c"VK_KHR_swapchain", 70),
            ext(c"VK_KHR_external_memory_fd", 1),
            ext(c"VK_KHR_map_memory2", 1),
            ext(c"VK_KHR_maintenance1", 2),
            ext(c"VK_GOOGLE_display_timing", 1),
            ext(c"VK_KHR_maintenance10", 1),
        ];
        let bl = vec!["VK_KHR_maintenance1".to_string()];
        let ctx = ExtCtx { qualcomm_blob: false, arm_blob: false, mali_hide_exts: false, dxvk: true, dxvk_ge_2_7: true, disable_placed: false, disable_present_wait: false, blacklist: &bl };
        let (list, placed) = device_ext_list(&drv, &ctx);
        let n = names(&list);
        assert_eq!(placed, Placed::Emulated);
        assert!(n.contains(&"VK_EXT_map_memory_placed".to_string()));
        assert_eq!(n.iter().filter(|x| *x == "VK_KHR_map_memory2").count(), 1);
        assert_eq!(n.iter().filter(|x| *x == "VK_KHR_swapchain").count(), 1);
        assert!(!n.contains(&"VK_GOOGLE_display_timing".to_string()));
        assert!(!n.contains(&"VK_KHR_maintenance1".to_string()));
        // Whole-name blacklist matching (the Classic substring match hid this one too).
        assert!(n.contains(&"VK_KHR_maintenance10".to_string()));
        assert!(n.contains(&"VK_KHR_present_wait".to_string()));
        assert!(!n.contains(&"VK_KHR_pipeline_library".to_string()));
    }

    #[test]
    fn device_list_qualcomm_dxvk() {
        let drv = vec![
            ext(c"VK_KHR_shader_float_controls", 4),
            ext(c"VK_EXT_line_rasterization", 1),
            ext(c"VK_EXT_map_memory_placed", 1),
        ];
        let ctx = ExtCtx { qualcomm_blob: true, arm_blob: false, mali_hide_exts: false, dxvk: true, dxvk_ge_2_7: true, disable_placed: false, disable_present_wait: true, blacklist: &[] };
        let (list, placed) = device_ext_list(&drv, &ctx);
        let n = names(&list);
        assert_eq!(placed, Placed::Native);
        assert!(!n.contains(&"VK_KHR_shader_float_controls".to_string()));
        assert!(!n.contains(&"VK_EXT_line_rasterization".to_string()));
        assert!(n.contains(&"VK_KHR_pipeline_library".to_string()));
        assert!(!n.contains(&"VK_KHR_present_wait".to_string()));
    }

    #[test]
    fn device_list_arm_blob_and_mali_switch() {
        let drv = vec![
            ext(c"VK_EXT_calibrated_timestamps", 2),
            ext(c"VK_EXT_extended_dynamic_state", 1),
            ext(c"VK_EXT_extended_dynamic_state2", 1),
            ext(c"VK_KHR_dynamic_rendering", 1),
            ext(c"VK_KHR_external_memory_fd", 1),
            ext(c"VK_KHR_timeline_semaphore", 2),
        ];
        let ctx = ExtCtx { qualcomm_blob: false, arm_blob: true, mali_hide_exts: false, dxvk: true, dxvk_ge_2_7: true, disable_placed: false, disable_present_wait: false, blacklist: &[] };
        let n = names(&device_ext_list(&drv, &ctx).0);
        assert!(!n.contains(&"VK_EXT_calibrated_timestamps".to_string()));
        assert!(!n.contains(&"VK_EXT_extended_dynamic_state".to_string()));
        assert!(!n.contains(&"VK_EXT_extended_dynamic_state2".to_string()));
        assert!(n.contains(&"VK_EXT_robustness2".to_string()), "faked for DXVK on the Arm blob");
        assert!(n.contains(&"VK_KHR_dynamic_rendering".to_string()));
        assert!(n.contains(&"VK_KHR_present_id".to_string()));
        let ctx = ExtCtx { qualcomm_blob: false, arm_blob: false, mali_hide_exts: true, dxvk: true, dxvk_ge_2_7: true, disable_placed: false, disable_present_wait: false, blacklist: &[] };
        let n = names(&device_ext_list(&drv, &ctx).0);
        assert!(!n.contains(&"VK_KHR_dynamic_rendering".to_string()));
        assert!(!n.contains(&"VK_KHR_present_id".to_string()));
        assert!(!n.contains(&"VK_KHR_present_wait".to_string()));
        assert!(n.contains(&"VK_EXT_calibrated_timestamps".to_string()), "PanVK is not the Arm blob");
        assert!(!n.contains(&"VK_EXT_robustness2".to_string()));
    }

    #[test]
    fn forced_core_features() {
        let mut f = vk::PhysicalDeviceFeatures::default();
        force_core_features(&mut f, false);
        assert_eq!((f.texture_compression_bc, f.fill_mode_non_solid, f.shader_clip_distance, f.shader_cull_distance), (1, 1, 1, 1));
        assert_eq!((f.multi_viewport, f.depth_clamp, f.depth_bias_clamp), (1, 1, 1));
        assert_eq!((f.dual_src_blend, f.multi_draw_indirect), (0, 0));
        force_core_features(&mut f, true);
        assert_eq!((f.dual_src_blend, f.multi_draw_indirect), (1, 1));
    }

    #[test]
    fn clvk_rule() {
        let app = |n: &str| AppInfo { app_name: n.into(), engine_name: String::new(), engine_version: 0, api_version: 0 };
        let qc = vk::DriverId::QUALCOMM_PROPRIETARY;
        assert!(clvk_global_priority_off(qc, vk::make_api_version(0, 512, 762, 0), &app("clvk")));
        assert!(!clvk_global_priority_off(qc, vk::make_api_version(0, 512, 744, 0), &app("clvk")));
        assert!(!clvk_global_priority_off(qc, vk::make_api_version(0, 512, 762, 0), &app("game")));
        assert!(!clvk_global_priority_off(vk::DriverId::MESA_TURNIP, vk::make_api_version(0, 512, 762, 0), &app("clvk")));
    }

    #[test]
    fn icd_v7_names_through_gipa() {
        assert!(get_instance_proc_addr(None, c"vk_icdNegotiateLoaderICDInterfaceVersion").is_some());
        assert!(get_instance_proc_addr(None, c"vk_icdGetPhysicalDeviceProcAddr").is_some());
        // Not a physical-device command: the loader must not take it for one.
        assert!(get_physical_device_proc_addr(None, c"vk_icdGetPhysicalDeviceProcAddr").is_none());
    }

    #[test]
    fn placed_off_without_fd_export() {
        let ctx = ExtCtx { qualcomm_blob: false, arm_blob: false, mali_hide_exts: false, dxvk: false, dxvk_ge_2_7: false, disable_placed: false, disable_present_wait: false, blacklist: &[] };
        let (list, placed) = device_ext_list(&[], &ctx);
        assert_eq!(placed, Placed::Off);
        assert!(!names(&list).contains(&"VK_EXT_map_memory_placed".to_string()));
    }
}
