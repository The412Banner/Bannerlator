// SPDX-License-Identifier: GPL-3.0-or-later
//! WFG Native (WinNative/Winlator Frame Generator by qwertypower, DEVAR Entertainment LLC - MIT,
//! licenses/LICENSE.wfg) behind the same contract as the other engines. Rust port of our
//! `winlator/wfg/wfg_engine.{h,cpp}` wrapper; the engine itself (`vkr_dis.c`, Dense Inverse Search
//! optical flow after OF_DIS / OpenCV) is WinNative's C, compiled unmodified by build.rs and
//! called through FFI. On non-Android hosts (unit tests) the C is not built and the engine
//! reports that it cannot start.

use std::sync::Arc;

use ash::vk;

use crate::log::{lcat, ERROR};

const TAG: &str = "wfg-native";

/// Flow resolution: pixels on the frame's shorter side (WinNative's Fast / Balance).
pub const MIN_SIDE_FAST: u32 = 180;
pub const MIN_SIDE_BALANCE: u32 = 252;

#[repr(C)]
#[derive(Clone, Copy, Debug)]
struct ContentRect {
    x: i32,
    y: i32,
    width: u32,
    height: u32,
}

#[repr(C)]
struct VkrDis {
    _opaque: [u8; 0],
}

#[cfg(target_os = "android")]
mod ffi {
    use super::{ContentRect, VkrDis};
    use ash::vk;
    use std::ffi::c_char;

    extern "C" {
        pub fn bwl_wfg_fill_dispatch(
            gipa: vk::PFN_vkGetInstanceProcAddr,
            inst: vk::Instance,
            gdpa: vk::PFN_vkGetDeviceProcAddr,
            dev: vk::Device,
        ) -> *const c_char;
        pub fn vkr_dis_create(device: vk::Device, pd: vk::PhysicalDevice) -> *mut VkrDis;
        pub fn vkr_dis_destroy(d: *mut VkrDis);
        pub fn vkr_dis_configure(d: *mut VkrDis, flow_min_side: u32, target_fps: u32, refresh: f32);
        pub fn vkr_dis_needs_rebuild(d: *const VkrDis, w: u32, h: u32, fmt: vk::Format, c: ContentRect) -> bool;
        pub fn vkr_dis_prepare(d: *mut VkrDis, w: u32, h: u32, fmt: vk::Format, c: ContentRect) -> bool;
        pub fn vkr_dis_plan(d: *mut VkrDis, capacity: u32, source_frames: u64) -> u32;
        pub fn vkr_dis_process(d: *mut VkrDis, cmd: vk::CommandBuffer, source: vk::Image, w: u32, h: u32, generations: u32);
        #[allow(clippy::too_many_arguments)]
        pub fn vkr_dis_generate_into(
            d: *mut VkrDis,
            cmd: vk::CommandBuffer,
            generation: u32,
            target_index: u32,
            target_image: vk::Image,
            target_view: vk::ImageView,
            w: u32,
            h: u32,
            base_image: vk::Image,
        );
        pub fn vkr_dis_forget_targets(d: *mut VkrDis);
    }
}

/// Host stand-in: no WFG library; creation fails, so nothing else is ever reached.
#[cfg(not(target_os = "android"))]
#[allow(clippy::missing_safety_doc)]
mod ffi {
    use super::{ContentRect, VkrDis};
    use ash::vk;
    use std::ffi::c_char;

    pub unsafe fn bwl_wfg_fill_dispatch(
        _gipa: vk::PFN_vkGetInstanceProcAddr,
        _inst: vk::Instance,
        _gdpa: vk::PFN_vkGetDeviceProcAddr,
        _dev: vk::Device,
    ) -> *const c_char {
        c"(not built for this host)".as_ptr()
    }
    pub unsafe fn vkr_dis_create(_device: vk::Device, _pd: vk::PhysicalDevice) -> *mut VkrDis {
        std::ptr::null_mut()
    }
    pub unsafe fn vkr_dis_destroy(_d: *mut VkrDis) {}
    pub unsafe fn vkr_dis_configure(_d: *mut VkrDis, _s: u32, _t: u32, _r: f32) {}
    pub unsafe fn vkr_dis_needs_rebuild(_d: *const VkrDis, _w: u32, _h: u32, _f: vk::Format, _c: ContentRect) -> bool {
        true
    }
    pub unsafe fn vkr_dis_prepare(_d: *mut VkrDis, _w: u32, _h: u32, _f: vk::Format, _c: ContentRect) -> bool {
        false
    }
    pub unsafe fn vkr_dis_plan(_d: *mut VkrDis, _c: u32, _s: u64) -> u32 {
        0
    }
    pub unsafe fn vkr_dis_process(_d: *mut VkrDis, _c: vk::CommandBuffer, _s: vk::Image, _w: u32, _h: u32, _g: u32) {}
    #[allow(clippy::too_many_arguments)]
    pub unsafe fn vkr_dis_generate_into(
        _d: *mut VkrDis,
        _c: vk::CommandBuffer,
        _g: u32,
        _t: u32,
        _ti: vk::Image,
        _tv: vk::ImageView,
        _w: u32,
        _h: u32,
        _b: vk::Image,
    ) {
    }
    pub unsafe fn vkr_dis_forget_targets(_d: *mut VkrDis) {}
}

pub(crate) struct Engine {
    dis: *mut VkrDis,
    dev: Arc<ash::Device>,
    source: vk::Image,
    chain_ok: bool,
    unavailable: bool,
}

// SAFETY: the VkrDis object is owned by exactly this Engine and only used from `&mut self`
// methods on the thread that owns the engine; WFG creates no threads and keeps no thread-local
// state, so moving the owner between threads is sound.
unsafe impl Send for Engine {}

impl Engine {
    /// `wfg::Engine::init`: fill WFG's (hidden, process-local) dispatch table from the
    /// compositor's driver, then create the engine. None on failure (logged).
    pub fn init(
        gipa: vk::PFN_vkGetInstanceProcAddr,
        instance: vk::Instance,
        gdpa: vk::PFN_vkGetDeviceProcAddr,
        dev: Arc<ash::Device>,
        pd: vk::PhysicalDevice,
    ) -> Option<Engine> {
        // SAFETY: gipa/gdpa are the driver's entry points for these live instance/device handles;
        // the glue only resolves names into WFG's table.
        let missing = unsafe { ffi::bwl_wfg_fill_dispatch(gipa, instance, gdpa, dev.handle()) };
        if !missing.is_null() {
            // SAFETY: the glue returns a static NUL-terminated name.
            let name = unsafe { std::ffi::CStr::from_ptr(missing) }.to_string_lossy();
            lcat!(ERROR, TAG, "dispatch is missing vk{}", name);
            return None;
        }
        // SAFETY: valid device and physical device; WFG keeps the handles.
        let dis = unsafe { ffi::vkr_dis_create(dev.handle(), pd) };
        if dis.is_null() {
            lcat!(ERROR, TAG, "vkr_dis_create failed");
            return None;
        }
        Some(Engine { dis, dev, source: vk::Image::null(), chain_ok: false, unavailable: false })
    }

    pub fn unavailable(&self) -> bool {
        self.unavailable
    }

    /// WFG paces itself: up to `target_fps` (0 = the display rate), never past `refresh_hz`.
    pub fn configure(&mut self, flow_min_side: u32, target_fps: u32, refresh_hz: f32) {
        // SAFETY: `dis` is the live engine owned by self.
        unsafe { ffi::vkr_dis_configure(self.dis, flow_min_side, target_fps, refresh_hz) };
    }

    pub fn prepare(&mut self, w: u32, h: u32, fmt: vk::Format) -> bool {
        if self.unavailable || w == 0 || h == 0 {
            return false;
        }
        let content = ContentRect { x: 0, y: 0, width: w, height: h };
        // SAFETY: live engine; plain values.
        if self.chain_ok && !unsafe { ffi::vkr_dis_needs_rebuild(self.dis, w, h, fmt, content) } {
            return true;
        }
        // SAFETY: valid device; idle before WFG frees its old size.
        let _ = unsafe { self.dev.device_wait_idle() };
        // SAFETY: live engine.
        unsafe { ffi::vkr_dis_forget_targets(self.dis) };
        // SAFETY: live engine; WFG builds on the device it was created with.
        self.chain_ok = unsafe { ffi::vkr_dis_prepare(self.dis, w, h, fmt, content) };
        if !self.chain_ok {
            lcat!(ERROR, TAG, "chain build failed for {}x{} format {}", w, h, fmt.as_raw());
            self.unavailable = true;
        }
        self.source = vk::Image::null();
        self.chain_ok
    }

    pub fn plan(&mut self, capacity: u32, source_frames: u64) -> u32 {
        if !self.chain_ok {
            return 0;
        }
        // SAFETY: live, built engine.
        unsafe { ffi::vkr_dis_plan(self.dis, capacity, source_frames) }
    }

    pub fn process(&mut self, cmd: vk::CommandBuffer, source: vk::Image, w: u32, h: u32, generations: u32) {
        if !self.chain_ok {
            return;
        }
        self.source = source;
        // SAFETY: `cmd` is recording; `source` is the caller's live image in GENERAL.
        unsafe { ffi::vkr_dis_process(self.dis, cmd, source, w, h, generations) };
    }

    #[allow(clippy::too_many_arguments)]
    pub fn generate_into(&mut self, cmd: vk::CommandBuffer, generation: u32, target_index: u32, image: vk::Image, view: vk::ImageView, w: u32, h: u32) {
        if !self.chain_ok || self.source == vk::Image::null() {
            return;
        }
        // SAFETY: `cmd` is recording; target and source are live images in GENERAL.
        unsafe { ffi::vkr_dis_generate_into(self.dis, cmd, generation, target_index, image, view, w, h, self.source) };
    }

    pub fn forget_targets(&mut self) {
        // SAFETY: live engine.
        unsafe { ffi::vkr_dis_forget_targets(self.dis) };
    }
}

impl Drop for Engine {
    fn drop(&mut self) {
        if self.dis.is_null() {
            return;
        }
        // SAFETY: valid device; idle before WFG frees its objects; `dis` is ours and not used again.
        unsafe {
            let _ = self.dev.device_wait_idle();
            ffi::vkr_dis_destroy(self.dis);
        }
        self.dis = std::ptr::null_mut();
    }
}
