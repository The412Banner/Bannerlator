//! The present side: Vulkan on the chosen driver (vk.rs), client buffer imports (image.rs), the copy
//! path through the ANativeWindow swapchain with a 2-frame ring (copy.rs), the SurfaceControl layers
//! (layer.rs), the vsync source (vsync.rs) and the ADPF session (adpf.rs). Compositor thread only,
//! except the window mailbox and the layer completion callbacks (binder thread -> host queue).

pub mod adpf;
pub mod copy;
pub mod fg;
#[cfg(all(test, feature = "framegen"))]
mod fg_sim;
pub mod image;
pub mod layer;
pub mod vk;
pub mod vsync;

use std::os::fd::{AsRawFd, OwnedFd, RawFd};
use std::sync::Arc;
use std::sync::Mutex;

use crate::color_types::BannerColor;
use crate::ndk;

pub const MOD_LINEAR: u64 = 0;
pub const MOD_QCOM_COMPRESSED: u64 = 0x0500_0000_0000_0001;
pub const MOD_INVALID: u64 = 0x00ff_ffff_ffff_ffff;

/// Handle of an image the presenter owns (index into its table).
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub struct ImgId(pub u32);

/// One draw of the scene, bottom first.
#[derive(Debug, Clone)]
pub struct Draw {
    pub img: ImgId,
    pub sx: f32,
    pub sy: f32,
    pub sw: f32,
    pub sh: f32,
    pub dx: i32,
    pub dy: i32,
    pub dw: i32,
    pub dh: i32,
    pub blend: bool,
    pub sid: u32,
}

/// HDR information for a composed frame (Classic struct vkp_hdr_frame).
#[derive(Default, Clone)]
pub struct HdrFrame {
    pub is_hdr: Vec<bool>,
    pub peak_nits: f32,
    pub tonemap: bool,
    pub color: Option<Arc<BannerColor>>,
}

pub struct RenderResult {
    pub presented: bool,
    /// 1 HDR10 swapchain, 2 tone-mapped, 0 HDR pass unavailable / not HDR.
    pub hdr_how: i32,
    /// Swapchain presents of this scene: 1, or 1 + its generated frames with frame generation.
    pub presents: u32,
}

/// Counters for the 10 s perf line (Classic struct vkp_perf).
#[derive(Default, Clone, Copy)]
pub struct VkPerf {
    pub acquires: u32,
    pub presents: u32,
    pub waits: u32,
    pub acquire_ns: i64,
    pub acquire_max_ns: i64,
    pub present_ns: i64,
    pub present_max_ns: i64,
    pub wait_ns: i64,
    pub wait_max_ns: i64,
    pub base_presents: u32,
    pub base_kept: u32,
    pub gpu_release_waits: u32,
    pub slot_waits: u32,
    pub slot_wait_ns: i64,
    pub slot_wait_max_ns: i64,
}

impl VkPerf {
    pub fn add(sum: &mut i64, max: &mut i64, ns: i64) {
        let ns = ns.max(0);
        *sum += ns;
        if ns > *max {
            *max = ns;
        }
    }
}

/// The window mailbox (UI thread writes, compositor thread applies at its next frame).
pub struct WindowReq {
    pub pending: bool,
    pub window: usize,
}
pub static WINDOW_REQ: Mutex<WindowReq> = Mutex::new(WindowReq { pending: false, window: 0 });

/// vk_present_set_window: takes ownership of the caller's reference.
pub fn set_window(w: *mut ndk::ANativeWindow) {
    let Ok(mut g) = WINDOW_REQ.lock() else { return };
    if g.pending && g.window != 0 && g.window != w as usize {
        // SAFETY: a superseded window that was never used: drop the reference we were given.
        unsafe { ndk::ANativeWindow_release(g.window as *mut ndk::ANativeWindow) };
    }
    g.pending = true;
    g.window = w as usize;
}

pub struct Presenter {
    pub(crate) dev: vk::DevState,
    pub(crate) images: Vec<Option<image::Img>>,
    pub(crate) free_ids: Vec<u32>,
    pub(crate) window: *mut ndk::ANativeWindow,
    pub(crate) swap: Option<copy::Swapchain>,
    pub(crate) ring: copy::Ring,
    pub(crate) map: copy::Mapping,
    pub(crate) perf: VkPerf,
    pub(crate) retired: Vec<(u64, i64)>,
    pub(crate) presented: Vec<(u64, i64, bool)>,
    /// Copy-path frames with a real on-screen time (VK_GOOGLE_display_timing): (ring seq, ns).
    pub(crate) copy_presented: Vec<(u64, i64)>,
    pub(crate) layers: layer::Layers,
    pub(crate) fx: Option<bwl_fx::Fx>,
    pub(crate) fx_serial: u64,
    pub(crate) fx_done: u64,
    pub(crate) base_black: bool,
    pub(crate) last_seq: u64,
    pub(crate) frame_fd_published: Option<i32>,
    pub(crate) frame_fd: Option<OwnedFd>,
    pub(crate) fence_watches: Vec<(u64, i32)>,
    pub(crate) swap_retry_at_ns: u64,
    pub(crate) swap_fail_logged: bool,
    pub(crate) surface_checked_ns: u64,
    pub(crate) suboptimal_logged: bool,
    pub(crate) plain_frame: bool,
    pub(crate) test_fake_output: bool,
    /// The display's rotation of everything we present (the screen surface's currentTransform), from
    /// the last swapchain build; None before the first one. Kept across teardowns (Classic
    /// g_surface_transform): the layer path's overlay gate needs it while no swapchain exists.
    /// A Cell: it is noted while the swapchain build borrows the device.
    pub(crate) surface_transform: std::cell::Cell<Option<ash::vk::SurfaceTransformFlagsKHR>>,
    /// The last vsync tick (Choreographer frame timeline) and the measured refresh period: the frame
    /// generation timeline (fg.rs).
    pub(crate) vsync: crate::host::Vsync,
    pub(crate) refresh_ns: i64,
    /// BANNER_WLRS_FG_DEBUG lines (fg.rs).
    pub(crate) fg_dbg: fg::FgDebug,
}

// SAFETY: the raw window pointer is only touched on the compositor thread that owns the Presenter.
unsafe impl Send for Presenter {}

impl Presenter {
    pub fn new() -> Presenter {
        Presenter {
            dev: vk::DevState::NotTried,
            images: Vec::new(),
            free_ids: Vec::new(),
            window: std::ptr::null_mut(),
            swap: None,
            ring: copy::Ring::default(),
            map: copy::Mapping::default(),
            perf: VkPerf::default(),
            retired: Vec::new(),
            presented: Vec::new(),
            copy_presented: Vec::new(),
            layers: layer::Layers::new(),
            fx: None,
            fx_serial: 0,
            fx_done: 0,
            base_black: false,
            last_seq: 0,
            frame_fd_published: None,
            frame_fd: None,
            fence_watches: Vec::new(),
            swap_retry_at_ns: 0,
            swap_fail_logged: false,
            surface_checked_ns: 0,
            suboptimal_logged: false,
            plain_frame: false,
            test_fake_output: std::env::var_os("BWL_TEST_FAKE_OUTPUT").is_some(),
            surface_transform: std::cell::Cell::new(None),
            vsync: crate::host::Vsync::default(),
            refresh_ns: 0,
            fg_dbg: fg::FgDebug::default(),
        }
    }

    /// vkp_ready(): the Vulkan device on the chosen driver (before the socket exists).
    pub fn ready(&mut self) -> bool {
        self.dev_init()
    }

    pub fn gpu_name(&self) -> String {
        match &self.dev {
            vk::DevState::Up(d) => d.gpu_name.clone(),
            _ => String::new(),
        }
    }

    pub fn gralloc_import(&mut self) -> bool {
        if self.test_fake_output && self.dev().is_none() {
            return true;
        }
        self.dev_init() && self.dev().map(|d| d.gralloc_import).unwrap_or(false)
    }

    pub fn modifier_name(&self, m: u64) -> String {
        match m {
            MOD_LINEAR => "linear".into(),
            MOD_QCOM_COMPRESSED => "qcom_compressed".into(),
            MOD_INVALID => "implicit".into(),
            _ => format!("modifier {m:#x}"),
        }
    }

    pub fn has_window(&self) -> bool {
        if self.test_fake_output {
            return true;
        }
        match WINDOW_REQ.lock() {
            Ok(g) if g.pending => g.window != 0,
            _ => !self.window.is_null(),
        }
    }

    pub fn async_copy(&self) -> bool {
        self.dev().map(|d| d.async_mode).unwrap_or(crate::cfg::ASYNC_COPY.load(std::sync::atomic::Ordering::Relaxed))
    }

    pub fn perf_take(&mut self) -> VkPerf {
        std::mem::take(&mut self.perf)
    }

    pub fn take_retired(&mut self) -> Vec<(u64, i64)> {
        std::mem::take(&mut self.retired)
    }

    pub fn take_presented(&mut self) -> Vec<(u64, i64, bool)> {
        std::mem::take(&mut self.presented)
    }

    pub fn take_copy_presented(&mut self) -> Vec<(u64, i64)> {
        std::mem::take(&mut self.copy_presented)
    }

    pub fn take_fence_watches(&mut self) -> Vec<(u64, i32)> {
        std::mem::take(&mut self.fence_watches)
    }

    /// The oldest in-flight frame's fence changed: Some(Some(fd)) watch it, Some(None) stop, None same.
    pub fn frame_wait_fd_changed(&mut self) -> Option<Option<RawFd>> {
        let want = self.ring.oldest_fd();
        let cur = self.frame_fd.as_ref().map(|f| f.as_raw_fd());
        if want.is_none() && cur.is_none() {
            return None;
        }
        if let (Some(w), Some(_)) = (want, cur) {
            if Some(w) == self.frame_fd_published {
                return None;
            }
        }
        self.frame_fd = want.and_then(bwl_common::fence::dup);
        self.frame_fd_published = want;
        Some(self.frame_fd.as_ref().map(|f| f.as_raw_fd()))
    }

    /// The newest ring frame submitted in this scene (copy path or a layer copy), 0 = none.
    pub fn last_frame_seq(&self) -> u64 {
        self.last_seq
    }

    pub fn begin_scene(&mut self) {
        self.last_seq = 0;
    }

    pub fn last_tx_seq(&self) -> Option<u64> {
        self.layers.last_tx_seq
    }

    pub fn layer_frames_take(&mut self) -> u32 {
        std::mem::take(&mut self.layers.stat_frames)
    }

    /// Pool-buffer layer frames so far in this 10 s window (not taken).
    pub fn layer_frames_peek(&self) -> u32 {
        self.layers.stat_frames
    }

    pub fn layer_drops_take(&mut self) -> u32 {
        std::mem::take(&mut self.layers.pool_drops)
    }

    pub fn layer_in_flight(&self) -> i32 {
        layer::pending_callbacks()
    }

    // ---- effects / frame generation hooks (hooks.rs documents the Classic call points)

    pub fn fx_sync(&mut self) -> bool {
        match self.fx.as_mut() {
            Some(fx) => fx.effects.sync(),
            None => false,
        }
    }

    /// Scaling mode NPU: a finished picture waits while the scene has nothing new.
    pub fn fx_redraw_for_npu(&mut self) -> bool {
        self.fx.as_mut().is_some_and(|fx| fx.effects.redraw_for_npu())
    }

    /// A window has a new frame.
    pub fn fx_new_content(&mut self) {
        if let Some(fx) = self.fx.as_mut() {
            fx.effects.new_content();
        }
    }

    pub fn fx_active(&mut self) -> bool {
        match self.fx.as_mut() {
            Some(fx) => fx.effects.active(),
            None => false,
        }
    }

    pub fn fx_blit_filter(&mut self) -> ash::vk::Filter {
        match self.fx.as_mut() {
            Some(fx) => fx.effects.blit_filter(),
            None => crate::hooks::blit_filter_without_fx(),
        }
    }
}

impl Default for Presenter {
    fn default() -> Self {
        Self::new()
    }
}

/// The one-shot first-frame upcall (re-armed by nativeResetFirstFrame).
pub fn signal_first_frame() {
    if !crate::cfg::FIRST_FRAME_DONE.swap(true, std::sync::atomic::Ordering::Relaxed) {
        crate::jni::up::first_frame();
    }
}
