//! Vulkan device on the chosen driver (Classic vk_loader.c + vk_present.c dev_init, map P2).

use std::ffi::{c_char, CStr, CString};
use std::sync::atomic::Ordering::Relaxed;

use ash::vk;

use super::Presenter;
use crate::cfg;
use crate::slog;

pub struct Dev {
    pub entry: ash::Entry,
    pub instance: ash::Instance,
    pub pd: vk::PhysicalDevice,
    pub device: ash::Device,
    pub queue: vk::Queue,
    pub qfam: u32,
    pub memprops: vk::PhysicalDeviceMemoryProperties,
    pub gpu_name: String,
    pub library: String,
    pub dmabuf_mods: bool,
    pub ahb_ext: bool,
    pub gralloc_import: bool,
    pub foreign_ext: bool,
    pub colorspace_ext: bool,
    pub hdr_metadata: Option<ash::ext::hdr_metadata::Device>,
    /// VK_GOOGLE_display_timing on the screen swapchain: real on-screen times of copy-path presents.
    pub display_timing: Option<ash::google::display_timing::Device>,
    pub surface_i: ash::khr::surface::Instance,
    pub android_surface: ash::khr::android_surface::Instance,
    pub swapchain: ash::khr::swapchain::Device,
    pub mem_fd: Option<ash::khr::external_memory_fd::Device>,
    pub ahb: Option<ash::android::external_memory_android_hardware_buffer::Device>,
    pub fence_fd: Option<ash::khr::external_fence_fd::Device>,
    pub sem_fd: Option<ash::khr::external_semaphore_fd::Device>,
    pub wait_sem: vk::Semaphore,
    pub pool: vk::CommandPool,
    pub async_mode: bool,
    pub props2: bool,
    pub black: Option<(vk::Image, vk::DeviceMemory)>,
    #[cfg(feature = "framegen")]
    pub fg: Option<bwl_framegen::FrameGen>,
}

pub enum DevState {
    NotTried,
    Up(Box<Dev>),
    Failed,
    Lost,
}

pub fn result_name(r: vk::Result) -> String {
    match r {
        vk::Result::ERROR_OUT_OF_DATE_KHR => "OUT_OF_DATE".into(),
        vk::Result::SUBOPTIMAL_KHR => "SUBOPTIMAL".into(),
        vk::Result::ERROR_SURFACE_LOST_KHR => "SURFACE_LOST".into(),
        vk::Result::ERROR_DEVICE_LOST => "DEVICE_LOST".into(),
        vk::Result::TIMEOUT => "TIMEOUT".into(),
        vk::Result::NOT_READY => "NOT_READY".into(),
        vk::Result::ERROR_OUT_OF_DEVICE_MEMORY => "OUT_OF_DEVICE_MEMORY".into(),
        vk::Result::ERROR_OUT_OF_HOST_MEMORY => "OUT_OF_HOST_MEMORY".into(),
        vk::Result::ERROR_FORMAT_NOT_SUPPORTED => "FORMAT_NOT_SUPPORTED".into(),
        vk::Result::ERROR_INVALID_EXTERNAL_HANDLE => "INVALID_EXTERNAL_HANDLE".into(),
        vk::Result::ERROR_INVALID_DRM_FORMAT_MODIFIER_PLANE_LAYOUT_EXT => "INVALID_DRM_FORMAT_MODIFIER_PLANE_LAYOUT".into(),
        other => format!("error {}", other.as_raw()),
    }
}

/// Open the driver: adrenotools with the given folder (all three set), else the system libvulkan.
/// The handle is never closed (a Vulkan driver's threads and TLS outlive it).
fn open_driver() -> Option<(*mut libc::c_void, String)> {
    let (path, lib, native) = match cfg::DRIVER.lock() {
        Ok(d) => (d.path.clone(), d.library.clone(), d.native_lib_dir.clone()),
        Err(_) => (None, None, None),
    };
    #[cfg(target_os = "android")]
    if let (Some(p), Some(l), Some(n)) = (&path, &lib, &native) {
        let tmp = format!("{p}temp");
        if let Ok(c) = CString::new(tmp.clone()) {
            // SAFETY: mkdir with a NUL-terminated path.
            unsafe { libc::mkdir(c.as_ptr(), 0o770) };
        }
        let (ct, cn, cp, cl) = (CString::new(tmp).ok(), CString::new(n.as_str()).ok(), CString::new(p.as_str()).ok(), CString::new(l.as_str()).ok());
        if let (Some(ct), Some(cn), Some(cp), Some(cl)) = (ct, cn, cp, cl) {
            // SAFETY: NUL-terminated strings; adrenotools copies what it keeps.
            let h = unsafe {
                crate::adrenotools_open_libvulkan(libc::RTLD_LOCAL | libc::RTLD_NOW, 1 /* ADRENOTOOLS_DRIVER_CUSTOM */,
                                                  ct.as_ptr(), cn.as_ptr(), cp.as_ptr(), cl.as_ptr(), std::ptr::null(), std::ptr::null_mut())
            };
            if !h.is_null() {
                slog::logcat_i(&format!("adrenotools Turnip handle={h:p} ({p} / {l})"));
                return Some((h, l.clone()));
            }
            slog::logcat_e(&format!("adrenotools Turnip handle=(nil) ({p} / {l})"));
        }
    }
    let _ = (&path, &lib, &native);
    for name in ["libvulkan.so", "libvulkan.so.1"] {
        let Ok(c) = CString::new(name) else { continue };
        // SAFETY: plain dlopen.
        let h = unsafe { libc::dlopen(c.as_ptr(), libc::RTLD_LOCAL | libc::RTLD_NOW) };
        if !h.is_null() {
            slog::logcat(bwl_common::log::WARN, &format!("no adrenotools driver -> system libvulkan handle={h:p} (dmabuf import likely unsupported)"));
            return Some((h, String::new()));
        }
    }
    None
}

fn has_ext(list: &[vk::ExtensionProperties], name: &CStr) -> bool {
    list.iter().any(|e| e.extension_name_as_c_str().map(|n| n == name).unwrap_or(false))
}

impl Presenter {
    pub(crate) fn dev(&self) -> Option<&Dev> {
        match &self.dev {
            DevState::Up(d) => Some(d),
            _ => None,
        }
    }

    pub fn device_lost_state(&self) -> bool {
        matches!(self.dev, DevState::Lost)
    }

    /// dev_init(): bring the device up once; true when it is up.
    pub(crate) fn dev_init(&mut self) -> bool {
        if self.test_fake_output {
            return false;
        }
        match self.dev {
            DevState::Up(_) => return true,
            DevState::Failed | DevState::Lost => return false,
            DevState::NotTried => {}
        }
        match self.dev_init_inner() {
            Some(d) => {
                self.dev = DevState::Up(Box::new(d));
                self.after_device();
                true
            }
            None => {
                self.dev = DevState::Failed;
                false
            }
        }
    }

    fn dev_init_inner(&mut self) -> Option<Dev> {
        let Some((handle, library)) = open_driver() else {
            slog::logcat_e("present: vk_loader_open failed");
            return None;
        };
        // SAFETY: dlsym on the driver handle we opened.
        let gipa = unsafe { libc::dlsym(handle, c"vkGetInstanceProcAddr".as_ptr()) };
        if gipa.is_null() {
            slog::logcat_e("present: vk_loader_open failed");
            return None;
        }
        // SAFETY: vkGetInstanceProcAddr has this signature (Vulkan spec).
        let gipa: vk::PFN_vkGetInstanceProcAddr = unsafe { std::mem::transmute(gipa) };
        // SAFETY: the static function table comes from the driver's own entry point.
        let entry = unsafe { ash::Entry::from_static_fn(ash::StaticFn { get_instance_proc_addr: gipa }) };

        let hdr_session = crate::server::color::requested();
        let mut inst_exts: Vec<*const c_char> = vec![ash::khr::surface::NAME.as_ptr(), ash::khr::android_surface::NAME.as_ptr()];
        let mut colorspace_ext = false;
        if hdr_session {
            // SAFETY: plain enumeration.
            let list = unsafe { entry.enumerate_instance_extension_properties(None) }.unwrap_or_default();
            colorspace_ext = has_ext(&list, ash::ext::swapchain_colorspace::NAME);
            if colorspace_ext {
                inst_exts.push(ash::ext::swapchain_colorspace::NAME.as_ptr());
            }
            slog!("color", "compositor instance {} VK_EXT_swapchain_colorspace (an HDR10 swapchain for frame generation {})",
                  if colorspace_ext { "enables" } else { "has no" },
                  if colorspace_ext { "is possible where the screen surface offers one" } else { "is not possible: tone-mapped instead" });
        }
        let app = vk::ApplicationInfo::default().application_name(c"banner-wayland-present").api_version(vk::API_VERSION_1_3);
        let ici = vk::InstanceCreateInfo::default().application_info(&app).enabled_extension_names(&inst_exts);
        // SAFETY: valid create info; extension names are static C strings.
        let instance = match unsafe { entry.create_instance(&ici, None) } {
            Ok(i) => i,
            Err(_) => {
                slog::logcat_e("present: vkCreateInstance failed");
                return None;
            }
        };
        // SAFETY: valid instance.
        let pds = unsafe { instance.enumerate_physical_devices() }.unwrap_or_default();
        if pds.is_empty() {
            slog::logcat_e("present: no physical devices");
            return None;
        }
        let mut pick = None;
        for pd in pds.iter().take(8) {
            // SAFETY: valid physical device.
            let qf = unsafe { instance.get_physical_device_queue_family_properties(*pd) };
            if let Some(i) = qf.iter().take(16).position(|q| q.queue_flags.contains(vk::QueueFlags::GRAPHICS)) {
                pick = Some((*pd, i as u32));
                break;
            }
        }
        let Some((pd, qfam)) = pick else {
            slog::logcat_e("present: no graphics queue");
            return None;
        };
        // SAFETY: valid physical device.
        let props = unsafe { instance.get_physical_device_properties(pd) };
        let gpu_name = props.device_name_as_c_str().map(|c| c.to_string_lossy().into_owned()).unwrap_or_default();
        slog!("gpu", "compositor renders on {} with {}", gpu_name, if library.is_empty() { "the system Vulkan driver" } else { &library });
        if let Ok(d) = cfg::DRIVER.lock() {
            if let Some(p) = &d.path {
                slog!("gpu", "driver folder {}", p);
            }
        }
        // SAFETY: valid physical device.
        let memprops = unsafe { instance.get_physical_device_memory_properties(pd) };
        // SAFETY: valid physical device.
        let dev_list = unsafe { instance.enumerate_device_extension_properties(pd) }.unwrap_or_default();
        let mut exts: Vec<&CStr> = vec![ash::khr::swapchain::NAME];
        let have = |n: &'static CStr, exts: &mut Vec<&CStr>| -> bool {
            if has_ext(&dev_list, n) {
                exts.push(n);
                true
            } else {
                false
            }
        };
        let mut dm = true;
        for n in [ash::khr::external_memory_fd::NAME, ash::ext::external_memory_dma_buf::NAME, ash::ext::image_drm_format_modifier::NAME, ash::khr::image_format_list::NAME] {
            let ok = have(n, &mut exts);
            if !ok {
                slog::logcat_e(&format!("present: driver MISSING {} (dmabuf import will fail)", n.to_string_lossy()));
                if n != ash::khr::image_format_list::NAME {
                    dm = false;
                }
            }
        }
        let dmabuf_mods = dm;
        // AHB import: Classic enabled it only without dma-buf modifier import (gralloc frames from the
        // System driver). The Rust engine also needs it for banner_present images on Turnip.
        let ahb_ext = have(ash::android::external_memory_android_hardware_buffer::NAME, &mut exts);
        let foreign_ext = ahb_ext && have(ash::ext::queue_family_foreign::NAME, &mut exts);
        if !dmabuf_mods {
            slog!("gpu", "{}", if ahb_ext {
                format!("the compositor's driver ({gpu_name}) has no dma-buf modifier import: game frames come in as gralloc buffers (VK_ANDROID_external_memory_android_hardware_buffer); programs without them cannot be shown")
            } else {
                format!("the compositor's driver ({gpu_name}) can import neither dma-bufs with modifiers nor gralloc buffers: only shared-memory (wl_shm) windows can be shown")
            });
        }
        let hdr_md = hdr_session && have(ash::ext::hdr_metadata::NAME, &mut exts);
        let timing_ext = cfg::switches().real_present_time && have(ash::google::display_timing::NAME, &mut exts);
        let sem_fd_ext = have(ash::khr::external_semaphore_fd::NAME, &mut exts);
        let fence_fd_ext = have(ash::khr::external_fence_fd::NAME, &mut exts);
        let gp = if has_ext(&dev_list, ash::khr::global_priority::NAME) {
            exts.push(ash::khr::global_priority::NAME);
            Some("VK_KHR_global_priority")
        } else if has_ext(&dev_list, ash::ext::global_priority::NAME) {
            exts.push(ash::ext::global_priority::NAME);
            Some("VK_EXT_global_priority")
        } else {
            None
        };
        let ext_ptrs: Vec<*const c_char> = exts.iter().map(|e| e.as_ptr()).collect();
        let prio = [1.0f32];
        let mut gpi = vk::DeviceQueueGlobalPriorityCreateInfoKHR::default().global_priority(vk::QueueGlobalPriorityKHR::HIGH);
        #[cfg(feature = "framegen")]
        let mut fg = bwl_framegen::FrameGen::new();
        #[cfg(feature = "framegen")]
        let mut chain = fg.device_features(&entry, &instance, pd);
        #[cfg(not(feature = "framegen"))]
        let mut chain: Option<()> = None;
        let mut use_prio = gp.is_some();
        let mut use_fg = chain.is_some();
        let mut priority_refused = false;
        let mut device = None;
        loop {
            let mut qci = vk::DeviceQueueCreateInfo::default().queue_family_index(qfam).queue_priorities(&prio);
            if use_prio {
                qci = qci.push_next(&mut gpi);
            }
            let qcis = [qci];
            let mut dci = vk::DeviceCreateInfo::default().queue_create_infos(&qcis).enabled_extension_names(&ext_ptrs);
            #[cfg(feature = "framegen")]
            if use_fg {
                if let Some(c) = chain.as_mut() {
                    dci.p_next = c.p_next();
                }
            }
            // SAFETY: valid create info; arrays and the feature chain outlive the call.
            match unsafe { instance.create_device(pd, &dci, None) } {
                Ok(d) => {
                    device = Some(d);
                    break;
                }
                Err(e) => {
                    if use_prio {
                        slog!("gpu", "compositor queue priority: high refused by the driver ({}); default priority", result_name(e));
                        priority_refused = true;
                        use_prio = false;
                    } else if use_fg {
                        slog!("framegen", "the driver refused the LSFG feature set ({}); device created without it", result_name(e));
                        use_fg = false;
                    } else {
                        break;
                    }
                }
            }
        }
        let _ = &mut chain;
        let Some(device) = device else {
            slog::logcat_e("present: vkCreateDevice failed");
            return None;
        };
        if !priority_refused {
            match gp {
                Some(n) => slog!("gpu", "compositor queue priority: high ({}): the screen blit runs ahead of the game's queued GPU work", n),
                None => slog!("gpu", "compositor queue priority: default (this driver has no VK_KHR_global_priority)"),
            }
        }
        // SAFETY: queue 0 of the family we created.
        let queue = unsafe { device.get_device_queue(qfam, 0) };
        let mut gralloc_import = !dmabuf_mods && ahb_ext;
        let ahb = if ahb_ext { Some(ash::android::external_memory_android_hardware_buffer::Device::new(&instance, &device)) } else { None };
        if ahb_ext {
            // SAFETY: querying a device-level entry point by name.
            let f = unsafe { instance.get_device_proc_addr(device.handle(), c"vkGetAndroidHardwareBufferPropertiesANDROID".as_ptr()) };
            if f.is_none() && gralloc_import {
                gralloc_import = false;
                slog!("error", "the compositor's driver lists VK_ANDROID_external_memory_android_hardware_buffer but has no vkGetAndroidHardwareBufferPropertiesANDROID: gralloc frames cannot be imported");
            }
        }
        let fence_fd = if fence_fd_ext { Some(ash::khr::external_fence_fd::Device::new(&instance, &device)) } else { None };
        let sem_fd = if sem_fd_ext { Some(ash::khr::external_semaphore_fd::Device::new(&instance, &device)) } else { None };
        let mut wait_sem = vk::Semaphore::null();
        if sem_fd.is_some() {
            // SAFETY: plain binary semaphore.
            wait_sem = unsafe { device.create_semaphore(&vk::SemaphoreCreateInfo::default(), None) }.unwrap_or(vk::Semaphore::null());
        }
        let sem_fd = if wait_sem != vk::Semaphore::null() { sem_fd } else { None };
        slog!("perf", "layer buffers: the display's release fences are waited for {}",
              if sem_fd.is_some() { "on the GPU (VK_KHR_external_semaphore_fd)" } else { "on the CPU (this driver has no VK_KHR_external_semaphore_fd)" });
        if hdr_session {
            slog!("color", "compositor device {} VK_EXT_hdr_metadata (the HDR10 swapchain for frame generation {})",
                  if hdr_md { "enables" } else { "has no" },
                  if hdr_md { "carries the game's mastering metadata" } else { "goes without the game's metadata" });
        }
        let pci = vk::CommandPoolCreateInfo::default().flags(vk::CommandPoolCreateFlags::RESET_COMMAND_BUFFER).queue_family_index(qfam);
        // SAFETY: valid create info.
        let pool = match unsafe { device.create_command_pool(&pci, None) } {
            Ok(p) => p,
            Err(_) => {
                slog::logcat_e("present: frame ring objects failed");
                return None;
            }
        };
        let async_mode = cfg::ASYNC_COPY.load(Relaxed);
        slog!("gpu", "copy path: {}", if !async_mode { "synchronous (BANNER_WAYLAND_ASYNC_COPY=0: every frame is waited for after its present)" }
              else if fence_fd.is_some() { "asynchronous (2 frames in flight; frame fences watched as sync files)" }
              else { "asynchronous (2 frames in flight; no VK_KHR_external_fence_fd, frame fences polled with 2 ms waits)" });
        let surface_i = ash::khr::surface::Instance::new(&entry, &instance);
        let android_surface = ash::khr::android_surface::Instance::new(&entry, &instance);
        let swapchain = ash::khr::swapchain::Device::new(&instance, &device);
        let mem_fd = if dmabuf_mods { Some(ash::khr::external_memory_fd::Device::new(&instance, &device)) } else { None };
        let hdr_metadata = if hdr_md { Some(ash::ext::hdr_metadata::Device::new(&instance, &device)) } else { None };
        let display_timing = if timing_ext { Some(ash::google::display_timing::Device::new(&instance, &device)) } else { None };
        if cfg::switches().real_present_time {
            slog!("perf", "copy path present times: {}", if timing_ext { "real, from VK_GOOGLE_display_timing (actual present time of each frame)" }
                  else { "estimated (this driver has no VK_GOOGLE_display_timing: the frame's GPU completion stands in)" });
        }
        #[cfg(feature = "framegen")]
        {
            bwl_framegen::set_session_log(|area, msg| crate::slog::log(area, msg));
            fg.device_ready(&entry, &instance, pd, &device, queue, qfam, use_fg);
        }
        Some(Dev {
            entry, instance, pd, device, queue, qfam, memprops, gpu_name, library, dmabuf_mods, ahb_ext, gralloc_import,
            foreign_ext, colorspace_ext, hdr_metadata, display_timing, surface_i, android_surface, swapchain, mem_fd, ahb, fence_fd, sem_fd,
            wait_sem, pool, async_mode, props2: true, black: None,
            #[cfg(feature = "framegen")]
            fg: Some(fg),
        })
    }

    fn after_device(&mut self) {
        let Some(d) = self.dev() else { return };
        let fxd = bwl_fx::FxDevice::new(&d.instance, &d.device, d.pd, d.qfam);
        bwl_fx::set_log_sink(|area, msg| crate::slog::log(area, msg));
        self.fx = Some(bwl_fx::Fx::new(fxd, bwl_fx::EffectsControl::global().clone()));
        if cfg::switches().fg_first {
            bwl_fx::EffectsControl::global().set_order(bwl_fx::FxOrder::FrameGenFirst);
            slog!("framegen", "order: frame generation runs at game size first, the screen effects / upscaler on every frame after it (BANNER_WLRS_FG_FIRST)");
        }
        if !self.ring_init() {
            slog::logcat_e("present: frame ring objects failed");
        }
        self.init_black_image();

    }

    /// First memory type in `bits` with all of `want`.
    pub(crate) fn memory_type(&self, bits: u32, want: vk::MemoryPropertyFlags) -> Option<u32> {
        let d = self.dev()?;
        (0..d.memprops.memory_type_count).find(|i| {
            bits & (1 << i) != 0 && d.memprops.memory_types[*i as usize].property_flags.contains(want)
        })
    }

    /// VK_ERROR_DEVICE_LOST somewhere: say so once, stop touching the swapchain; clients keep being paced.
    pub(crate) fn device_lost(&mut self, where_: &str) {
        if matches!(self.dev, DevState::Lost) {
            return;
        }
        self.base_black = false;
        self.ring_abandon();
        #[cfg(feature = "framegen")]
        if let DevState::Up(d) = &mut self.dev {
            if let Some(fg) = d.fg.as_mut() {
                fg.device_lost();
            }
        }
        slog!("error", "GPU device lost (VK_ERROR_DEVICE_LOST in {}): the compositor has stopped presenting; restart the session", where_);
        if let (Some(sw), Some(d)) = (self.swap.take(), self.dev()) {
            // SAFETY: destroying our own swapchain/surface; no wait on a lost device.
            unsafe {
                d.swapchain.destroy_swapchain(sw.chain, None);
                d.surface_i.destroy_surface(sw.surface, None);
            }
        }
        // The device stays allocated (other objects still reference it); nothing uses it again.
        if let DevState::Up(d) = std::mem::replace(&mut self.dev, DevState::Lost) {
            std::mem::forget(d);
        }
    }

    fn init_black_image(&mut self) {
        let Some(d) = self.dev() else { return };
        let ici = vk::ImageCreateInfo::default().image_type(vk::ImageType::TYPE_2D).format(vk::Format::R8G8B8A8_UNORM)
            .extent(vk::Extent3D { width: 16, height: 16, depth: 1 }).mip_levels(1).array_layers(1).samples(vk::SampleCountFlags::TYPE_1)
            .tiling(vk::ImageTiling::OPTIMAL).usage(vk::ImageUsageFlags::TRANSFER_SRC | vk::ImageUsageFlags::TRANSFER_DST)
            .initial_layout(vk::ImageLayout::UNDEFINED);
        // SAFETY: valid create info.
        let Ok(img) = (unsafe { d.device.create_image(&ici, None) }) else { return self.black_failed() };
        // SAFETY: valid image.
        let req = unsafe { d.device.get_image_memory_requirements(img) };
        let mt = self.memory_type(req.memory_type_bits, vk::MemoryPropertyFlags::DEVICE_LOCAL)
            .or_else(|| self.memory_type(req.memory_type_bits, vk::MemoryPropertyFlags::empty()));
        let Some(d) = self.dev() else { return };
        let Some(mt) = mt else { return self.black_failed() };
        // SAFETY: valid allocate info.
        let Ok(mem) = (unsafe { d.device.allocate_memory(&vk::MemoryAllocateInfo::default().allocation_size(req.size).memory_type_index(mt), None) }) else {
            return self.black_failed();
        };
        // SAFETY: binding fresh memory to a fresh image.
        if unsafe { d.device.bind_image_memory(img, mem, 0) }.is_err() {
            return self.black_failed();
        }
        let ok = self.one_shot(|dev, cmd| {
            let range = vk::ImageSubresourceRange::default().aspect_mask(vk::ImageAspectFlags::COLOR).level_count(1).layer_count(1);
            let b1 = vk::ImageMemoryBarrier::default().old_layout(vk::ImageLayout::UNDEFINED).new_layout(vk::ImageLayout::TRANSFER_DST_OPTIMAL)
                .dst_access_mask(vk::AccessFlags::TRANSFER_WRITE).image(img).subresource_range(range)
                .src_queue_family_index(vk::QUEUE_FAMILY_IGNORED).dst_queue_family_index(vk::QUEUE_FAMILY_IGNORED);
            let b2 = vk::ImageMemoryBarrier::default().old_layout(vk::ImageLayout::TRANSFER_DST_OPTIMAL).new_layout(vk::ImageLayout::TRANSFER_SRC_OPTIMAL)
                .src_access_mask(vk::AccessFlags::TRANSFER_WRITE).dst_access_mask(vk::AccessFlags::TRANSFER_READ).image(img).subresource_range(range)
                .src_queue_family_index(vk::QUEUE_FAMILY_IGNORED).dst_queue_family_index(vk::QUEUE_FAMILY_IGNORED);
            // SAFETY: recording into a command buffer in the recording state.
            unsafe {
                dev.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::TOP_OF_PIPE, vk::PipelineStageFlags::TRANSFER, vk::DependencyFlags::empty(), &[], &[], &[b1]);
                dev.cmd_clear_color_image(cmd, img, vk::ImageLayout::TRANSFER_DST_OPTIMAL, &vk::ClearColorValue { float32: [0.0, 0.0, 0.0, 1.0] }, &[range]);
                dev.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::TRANSFER, vk::PipelineStageFlags::TRANSFER, vk::DependencyFlags::empty(), &[], &[], &[b2]);
            }
        });
        if !ok {
            return self.black_failed();
        }
        if let DevState::Up(d) = &mut self.dev {
            d.black = Some((img, mem));
        }
    }

    fn black_failed(&mut self) {
        slog!("gpu", "letterbox black image unavailable: the whole output is cleared every copy-path frame");
    }

    /// Record + submit + wait (bounded 1 s) a one-off command buffer. Returns success.
    pub(crate) fn one_shot(&mut self, rec: impl FnOnce(&ash::Device, vk::CommandBuffer)) -> bool {
        let Some(d) = self.dev() else { return false };
        let ai = vk::CommandBufferAllocateInfo::default().command_pool(d.pool).level(vk::CommandBufferLevel::PRIMARY).command_buffer_count(1);
        // SAFETY: valid pool.
        let Ok(cmds) = (unsafe { d.device.allocate_command_buffers(&ai) }) else { return false };
        let cmd = cmds[0];
        // SAFETY: plain fence.
        let Ok(fence) = (unsafe { d.device.create_fence(&vk::FenceCreateInfo::default(), None) }) else { return false };
        // SAFETY: fresh command buffer.
        let ok = unsafe { d.device.begin_command_buffer(cmd, &vk::CommandBufferBeginInfo::default().flags(vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT)) }.is_ok();
        if ok {
            rec(&d.device, cmd);
        }
        // SAFETY: ending/submitting our command buffer, waiting on our fence (bounded), then freeing.
        let done = ok && unsafe {
            d.device.end_command_buffer(cmd).is_ok()
                && d.device.queue_submit(d.queue, &[vk::SubmitInfo::default().command_buffers(&cmds)], fence).is_ok()
                && d.device.wait_for_fences(&[fence], true, 1_000_000_000).is_ok()
        };
        // SAFETY: the work finished (or never ran); our objects.
        unsafe {
            if done {
                d.device.free_command_buffers(d.pool, &cmds);
                d.device.destroy_fence(fence, None);
            }
        }
        done
    }
}
