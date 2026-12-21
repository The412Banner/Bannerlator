//! The copy path (Classic vk_present.c P3/P4): swapchain on the app's ANativeWindow, the 2-slot frame
//! ring (fences exported as sync_files, watched by the event loop; never a zero-timeout fence wait), the
//! scene -> output mapping (mirror of ViewTransformation), letterbox bars, effects through bwl_fx, and
//! the ring-based blits into layer pool buffers.

use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};
use std::sync::atomic::Ordering::Relaxed;

use ash::vk;

use super::vk::result_name;
use super::{Draw, HdrFrame, ImgId, Presenter, RenderResult, VkPerf};
use crate::cfg;
use crate::ndk;
use crate::slog;

pub const FRAME_SLOTS: usize = 2;
const MAX_PRESENTS: usize = 4;
const SCENE_FMT: vk::Format = vk::Format::R8G8B8A8_UNORM;

pub struct Swapchain {
    pub surface: vk::SurfaceKHR,
    pub chain: vk::SwapchainKHR,
    pub images: Vec<vk::Image>,
    pub fmt: vk::Format,
    pub extent: vk::Extent2D,
    pub transform: vk::SurfaceTransformFlagsKHR,
    pub extra: u32,
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum Sync {
    Fence,
    Fd,
    Done,
}

pub struct Slot {
    cmds: [vk::CommandBuffer; MAX_PRESENTS],
    acqs: [vk::Semaphore; MAX_PRESENTS],
    rnds: [vk::Semaphore; MAX_PRESENTS],
    wait_sem: vk::Semaphore,
    fence: vk::Fence,
    busy: bool,
    sync: Sync,
    fd: Option<OwnedFd>,
    seq: u64,
    fx_serial: u64,
    submit_ns: i64,
    imgs: Vec<ImgId>,
    scene: Option<(vk::Image, vk::DeviceMemory, i32, i32)>,
}

#[derive(Default)]
pub struct Ring {
    slots: Vec<Slot>,
    next: usize,
    seq: u64,
    slow_logged: bool,
    export_logged: bool,
}

impl Ring {
    /// The oldest in-flight frame's sync_file (borrowed fd).
    pub fn oldest_fd(&self) -> Option<i32> {
        self.slots.iter().filter(|s| s.busy && s.sync == Sync::Fd).min_by_key(|s| s.seq).and_then(|s| s.fd.as_ref().map(|f| f.as_raw_fd()))
    }
}

#[derive(Default, Clone, Copy)]
pub struct Mapping {
    pub valid: bool,
    scene_w: i32,
    scene_h: i32,
    ext_w: u32,
    ext_h: u32,
    mode: i32,
    align: i32,
    pub kx: f32,
    pub ky: f32,
    pub off_x: i32,
    pub off_y: i32,
    pub rx: i32,
    pub ry: i32,
    pub rw: i32,
    pub rh: i32,
}

fn range() -> vk::ImageSubresourceRange {
    vk::ImageSubresourceRange::default().aspect_mask(vk::ImageAspectFlags::COLOR).level_count(1).layer_count(1)
}
fn layers() -> vk::ImageSubresourceLayers {
    vk::ImageSubresourceLayers::default().aspect_mask(vk::ImageAspectFlags::COLOR).layer_count(1)
}

#[allow(clippy::too_many_arguments)]
fn barrier(img: vk::Image, old: vk::ImageLayout, new: vk::ImageLayout, src: vk::AccessFlags, dst: vk::AccessFlags, sq: u32, dq: u32) -> vk::ImageMemoryBarrier<'static> {
    vk::ImageMemoryBarrier::default().image(img).old_layout(old).new_layout(new).src_access_mask(src).dst_access_mask(dst)
        .src_queue_family_index(sq).dst_queue_family_index(dq).subresource_range(range())
}

/// map_draw: destination float rect off + d*k, source rect, clipped to [l,r]x[t,b], rounded like Classic.
#[allow(clippy::too_many_arguments)]
fn map_draw(d: &Draw, img_w: i32, img_h: i32, kx: f32, ky: f32, ox: i32, oy: i32, l: i32, t: i32, r: i32, b: i32) -> Option<vk::ImageBlit> {
    let mut dx0 = ox as f32 + d.dx as f32 * kx;
    let mut dy0 = oy as f32 + d.dy as f32 * ky;
    let mut dx1 = ox as f32 + (d.dx + d.dw) as f32 * kx;
    let mut dy1 = oy as f32 + (d.dy + d.dh) as f32 * ky;
    let (mut sx0, mut sy0, mut sx1, mut sy1) = (d.sx, d.sy, d.sx + d.sw, d.sy + d.sh);
    if dx1 <= dx0 || dy1 <= dy0 {
        return None;
    }
    let (fsw, fsh) = ((sx1 - sx0) / (dx1 - dx0), (sy1 - sy0) / (dy1 - dy0));
    if dx0 < l as f32 { sx0 += (l as f32 - dx0) * fsw; dx0 = l as f32; }
    if dy0 < t as f32 { sy0 += (t as f32 - dy0) * fsh; dy0 = t as f32; }
    if dx1 > r as f32 { sx1 -= (dx1 - r as f32) * fsw; dx1 = r as f32; }
    if dy1 > b as f32 { sy1 -= (dy1 - b as f32) * fsh; dy1 = b as f32; }
    if dx1 <= dx0 || dy1 <= dy0 {
        return None;
    }
    let ix0 = (dx0 + 0.5) as i32;
    let iy0 = (dy0 + 0.5) as i32;
    let ix1 = (dx1 + 0.5) as i32;
    let iy1 = (dy1 + 0.5) as i32;
    let s0x = (sx0 as i32).clamp(0, img_w);
    let s0y = (sy0 as i32).clamp(0, img_h);
    let s1x = ((sx1 + 0.5) as i32).clamp(0, img_w);
    let s1y = ((sy1 + 0.5) as i32).clamp(0, img_h);
    if ix1 <= ix0 || iy1 <= iy0 || s1x <= s0x || s1y <= s0y {
        return None;
    }
    Some(vk::ImageBlit {
        src_subresource: layers(),
        src_offsets: [vk::Offset3D { x: s0x, y: s0y, z: 0 }, vk::Offset3D { x: s1x, y: s1y, z: 1 }],
        dst_subresource: layers(),
        dst_offsets: [vk::Offset3D { x: ix0, y: iy0, z: 0 }, vk::Offset3D { x: ix1, y: iy1, z: 1 }],
    })
}

fn mode_name(m: i32) -> &'static str {
    match m {
        0 => "off (letterbox)",
        1 => "fit",
        2 => "stretch",
        3 => "fill",
        4 => "integer",
        _ => "?",
    }
}
fn align_name(a: i32) -> &'static str {
    match a {
        1 => "top",
        2 => "bottom",
        _ => "center",
    }
}

impl Presenter {
    pub(crate) fn ring_init(&mut self) -> bool {
        let Some(d) = self.dev() else { return false };
        let mut slots = Vec::new();
        for _ in 0..FRAME_SLOTS {
            let ai = vk::CommandBufferAllocateInfo::default().command_pool(d.pool).level(vk::CommandBufferLevel::PRIMARY).command_buffer_count(MAX_PRESENTS as u32);
            // SAFETY: valid pool.
            let Ok(cmds) = (unsafe { d.device.allocate_command_buffers(&ai) }) else { return false };
            let mut export = vk::ExportFenceCreateInfo::default().handle_types(vk::ExternalFenceHandleTypeFlags::SYNC_FD);
            let mut fci = vk::FenceCreateInfo::default();
            if d.fence_fd.is_some() {
                fci = fci.push_next(&mut export);
            }
            // SAFETY: valid create info.
            let Ok(fence) = (unsafe { d.device.create_fence(&fci, None) }) else { return false };
            let mut c = [vk::CommandBuffer::null(); MAX_PRESENTS];
            c.copy_from_slice(&cmds[..MAX_PRESENTS]);
            let mk = || {
                // SAFETY: plain binary semaphore.
                unsafe { d.device.create_semaphore(&vk::SemaphoreCreateInfo::default(), None) }.unwrap_or(vk::Semaphore::null())
            };
            slots.push(Slot {
                cmds: c, acqs: [mk(), mk(), mk(), mk()], rnds: [mk(), mk(), mk(), mk()], wait_sem: if d.sem_fd.is_some() { mk() } else { vk::Semaphore::null() },
                fence, busy: false, sync: Sync::Done, fd: None, seq: 0, fx_serial: 0, submit_ns: 0, imgs: Vec::new(), scene: None,
            });
        }
        self.ring.slots = slots;
        true
    }

    /// After a swapchain teardown every acquire/render-done semaphore is recreated: a frame that bailed
    /// out after acquiring leaves its acquire semaphore signalled, and Adreno answers OUT_OF_DATE forever.
    fn reset_sync(&mut self) {
        let Some(d) = self.dev() else { return };
        let dev = d.device.clone();
        for s in self.ring.slots.iter_mut() {
            for sem in s.acqs.iter_mut().chain(s.rnds.iter_mut()) {
                // SAFETY: the device is idle (callers wait first); our semaphores.
                unsafe {
                    dev.destroy_semaphore(*sem, None);
                    *sem = dev.create_semaphore(&vk::SemaphoreCreateInfo::default(), None).unwrap_or(vk::Semaphore::null());
                }
            }
        }
    }

    pub(crate) fn ring_abandon(&mut self) {
        let idx: Vec<usize> = (0..self.ring.slots.len()).filter(|i| self.ring.slots[*i].busy).collect();
        for i in idx {
            self.frame_retire(i);
        }
    }

    fn frame_done(&self, i: usize, timeout_ms: i32) -> bool {
        let s = &self.ring.slots[i];
        if !s.busy || s.sync == Sync::Done {
            return true;
        }
        match s.sync {
            Sync::Fd => match &s.fd {
                Some(fd) => {
                    bwl_common::fence::wait(fd.as_raw_fd(), timeout_ms) || bwl_common::fence::state(fd.as_raw_fd()) == bwl_common::fence::State::Error
                }
                None => true,
            },
            _ => {
                let Some(d) = self.dev() else { return true };
                let t = (timeout_ms.max(2) as u64) * 1_000_000;
                // SAFETY: waiting (bounded, never 0) on our fence.
                !matches!(unsafe { d.device.wait_for_fences(&[s.fence], true, t) }, Err(vk::Result::TIMEOUT))
            }
        }
    }

    fn frame_retire(&mut self, i: usize) {
        let (seq, submit, imgs, fxs) = {
            let s = &mut self.ring.slots[i];
            s.busy = false;
            s.fd = None;
            (s.seq, s.submit_ns, std::mem::take(&mut s.imgs), s.fx_serial)
        };
        for id in imgs {
            let doomed = match self.img_mut(id) {
                Some(im) => {
                    im.reading -= 1;
                    im.reading <= 0 && im.doomed
                }
                None => false,
            };
            if doomed {
                self.image_free(id);
            }
        }
        if fxs > self.fx_done {
            self.fx_done = fxs;
        }
        let now = bwl_common::time::now_ns() as i64;
        self.retired.push((seq, now - submit));
    }

    /// Retire what the GPU finished, oldest first; wait_all bounds each wait to 1 s.
    pub fn retire_frames(&mut self, wait_all: bool) -> usize {
        let mut n = 0;
        loop {
            let Some(i) = (0..self.ring.slots.len()).filter(|i| self.ring.slots[*i].busy).min_by_key(|i| self.ring.slots[*i].seq) else { break };
            if wait_all {
                if !self.frame_done(i, 1000) {
                    slog!("gpu", "copy path: frame {} still on the GPU after 1 s; giving it up", self.ring.slots[i].seq);
                }
            } else if !self.frame_done(i, 0) {
                break;
            }
            self.frame_retire(i);
            n += 1;
        }
        n
    }

    fn frame_take(&mut self) -> Option<usize> {
        if self.ring.slots.is_empty() {
            return None;
        }
        let i = self.ring.next;
        if self.ring.slots[i].busy && !self.frame_done(i, 0) {
            let t0 = bwl_common::time::now_ns() as i64;
            let mut waited = 0;
            while !self.frame_done(i, 1000) {
                waited += 1;
                if !self.ring.slow_logged {
                    self.ring.slow_logged = true;
                    slog!("gpu", "copy path: a frame has been on the GPU for over 1 s; the compositor waits for it");
                }
                if waited >= 5 {
                    break;
                }
            }
            let d = bwl_common::time::now_ns() as i64 - t0;
            self.perf.slot_waits += 1;
            VkPerf::add(&mut self.perf.slot_wait_ns, &mut self.perf.slot_wait_max_ns, d);
        }
        self.retire_frames(false);
        if self.ring.slots[i].busy {
            self.frame_retire(i);
        }
        Some(i)
    }

    fn frame_note_images(&mut self, i: usize, imgs: &[ImgId]) {
        let mut list = Vec::new();
        for id in imgs {
            if list.contains(id) {
                continue;
            }
            if let Some(im) = self.img_mut(*id) {
                im.reading += 1;
                list.push(*id);
            }
        }
        self.ring.slots[i].imgs = list;
    }

    fn frame_submitted(&mut self, i: usize, waited: bool, async_: bool) {
        self.ring.seq += 1;
        let seq = self.ring.seq;
        let (fence, fence_fd) = {
            let s = &self.ring.slots[i];
            (s.fence, self.dev().and_then(|d| d.fence_fd.clone()))
        };
        let mut sync = if !async_ { if waited { Sync::Done } else { Sync::Fence } } else { Sync::Fence };
        let mut fd = None;
        if async_ {
            if let Some(ff) = fence_fd {
                let gi = vk::FenceGetFdInfoKHR::default().fence(fence).handle_type(vk::ExternalFenceHandleTypeFlags::SYNC_FD);
                // SAFETY: exporting our fence's payload (copy transference resets the VkFence).
                match unsafe { ff.get_fence_fd(&gi) } {
                    Ok(f) if f >= 0 => {
                        // SAFETY: the driver returned a new fd we own.
                        fd = Some(unsafe { OwnedFd::from_raw_fd(f) });
                        sync = Sync::Fd;
                    }
                    Ok(_) => sync = Sync::Done,
                    Err(e) => {
                        if !self.ring.export_logged {
                            self.ring.export_logged = true;
                            slog!("gpu", "copy path: the driver refused to export a frame fence as a sync_file ({}); frame fences are polled with 2 ms waits instead", result_name(e));
                        }
                    }
                }
            }
        }
        let s = &mut self.ring.slots[i];
        s.busy = true;
        s.seq = seq;
        s.submit_ns = bwl_common::time::now_ns() as i64;
        s.sync = sync;
        s.fd = fd;
        self.ring.next = (i + 1) % FRAME_SLOTS;
        self.last_seq = seq;
    }

    // ------------------------------------------------------------------ window + swapchain

    /// Apply the UI thread's window request. True when the window changed.
    pub fn apply_window_request(&mut self) -> bool {
        let (pending, w) = match super::WINDOW_REQ.lock() {
            Ok(mut g) => {
                let p = g.pending;
                g.pending = false;
                (p, g.window as *mut ndk::ANativeWindow)
            }
            Err(_) => (false, std::ptr::null_mut()),
        };
        if !pending {
            return false;
        }
        if w == self.window {
            if !w.is_null() {
                // SAFETY: ANativeWindow_fromSurface added a reference each time; drop the extra one.
                unsafe { ndk::ANativeWindow_release(w) };
            }
            return false;
        }
        self.layer_window_gone();
        self.destroy_swapchain();
        let old = std::mem::replace(&mut self.window, w);
        if !old.is_null() {
            // SAFETY: our reference to the previous window.
            unsafe { ndk::ANativeWindow_release(old) };
        }
        self.swap_retry_at_ns = 0;
        self.swap_fail_logged = false;
        slog!("gpu", "{}", if w.is_null() { "screen surface gone: presenting paused" } else { "screen surface attached" });
        true
    }

    pub(crate) fn destroy_swapchain(&mut self) {
        self.base_black = false;
        let Some(sw) = self.swap.take() else { return };
        if self.dev().is_some() {
            self.retire_frames(true);
        }
        let Some(d) = self.dev() else { return };
        let dev = d.device.clone();
        // SAFETY: wait idle then destroy our swapchain and its surface.
        unsafe {
            let _ = dev.device_wait_idle();
        }
        if let Some(fx) = self.fx.as_mut() {
            for img in &sw.images {
                fx.forget_image(*img);
            }
        }
        self.reset_sync();
        let Some(d) = self.dev() else { return };
        // SAFETY: as above.
        unsafe {
            d.swapchain.destroy_swapchain(sw.chain, None);
            d.surface_i.destroy_surface(sw.surface, None);
        }
    }

    fn swap_init(&mut self) -> bool {
        if self.window.is_null() {
            return false;
        }
        let now = bwl_common::time::now_ns();
        if now < self.swap_retry_at_ns {
            return false;
        }
        match self.swap_build() {
            Some(sw) => {
                self.swap = Some(sw);
                self.swap_retry_at_ns = 0;
                self.swap_fail_logged = false;
                true
            }
            None => {
                self.destroy_swapchain();
                self.swap_retry_at_ns = now + 500_000_000;
                if !self.swap_fail_logged {
                    self.swap_fail_logged = true;
                    slog!("error", "present: no swapchain on the screen surface; retrying every 0.5 s");
                }
                false
            }
        }
    }

    fn swap_build(&mut self) -> Option<Swapchain> {
        let win = self.window;
        let extra = self.fg_extra_images();
        let d = self.dev()?;
        let sci = vk::AndroidSurfaceCreateInfoKHR::default().window(win as *mut vk::ANativeWindow);
        // SAFETY: a live window reference we hold.
        let surface = match unsafe { d.android_surface.create_android_surface(&sci, None) } {
            Ok(s) => s,
            Err(_) => {
                slog::logcat_e("present: create android surface failed");
                return None;
            }
        };
        let cleanup = |d: &super::vk::Dev| {
            // SAFETY: our surface.
            unsafe { d.surface_i.destroy_surface(surface, None) };
        };
        // SAFETY: valid physical device / surface.
        let supported = unsafe { d.surface_i.get_physical_device_surface_support(d.pd, d.qfam, surface) }.unwrap_or(false);
        if !supported {
            slog::logcat_e("present: queue can't present to the window");
            cleanup(d);
            return None;
        }
        // SAFETY: as above.
        let Ok(caps) = (unsafe { d.surface_i.get_physical_device_surface_capabilities(d.pd, surface) }) else {
            cleanup(d);
            return None;
        };
        // SAFETY: as above.
        let fmts = unsafe { d.surface_i.get_physical_device_surface_formats(d.pd, surface) }.unwrap_or_default();
        if fmts.is_empty() {
            slog::logcat_e("present: the surface lists no formats");
            cleanup(d);
            return None;
        }
        let chosen = fmts[0];
        let mut extent = caps.current_extent;
        if extent.width == u32::MAX {
            // SAFETY: live window reference.
            extent = unsafe { vk::Extent2D { width: ndk::ANativeWindow_getWidth(win).max(1) as u32, height: ndk::ANativeWindow_getHeight(win).max(1) as u32 } };
        }
        let mut want = caps.min_image_count + 1 + extra;
        if caps.max_image_count > 0 && want > caps.max_image_count {
            want = caps.max_image_count;
        }
        let pre = if caps.supported_transforms.contains(vk::SurfaceTransformFlagsKHR::IDENTITY) { vk::SurfaceTransformFlagsKHR::IDENTITY } else { caps.current_transform };
        let ci = vk::SwapchainCreateInfoKHR::default().surface(surface).min_image_count(want).image_format(chosen.format)
            .image_color_space(chosen.color_space).image_extent(extent).image_array_layers(1)
            .image_usage(vk::ImageUsageFlags::TRANSFER_DST | vk::ImageUsageFlags::COLOR_ATTACHMENT).image_sharing_mode(vk::SharingMode::EXCLUSIVE)
            .pre_transform(pre).composite_alpha(vk::CompositeAlphaFlagsKHR::OPAQUE).present_mode(vk::PresentModeKHR::FIFO).clipped(true);
        // SAFETY: valid create info.
        let chain = match unsafe { d.swapchain.create_swapchain(&ci, None) } {
            Ok(c) => c,
            Err(e) => {
                slog::logcat_e(&format!("present: vkCreateSwapchainKHR failed ({})", e.as_raw()));
                cleanup(d);
                return None;
            }
        };
        // SAFETY: our swapchain.
        let images = unsafe { d.swapchain.get_swapchain_images(chain) }.unwrap_or_default();
        slog!("gpu", "screen output {}x{}, {} buffers, vsync{}", extent.width, extent.height, images.len(),
              if extra > 0 { " (frame generation: several presents per frame)" } else { "" });
        self.surface_checked_ns = bwl_common::time::now_ns();
        Some(Swapchain { surface, chain, images, fmt: chosen.format, extent, transform: caps.current_transform, extra })
    }

    /// Layer mode presents nothing on the base surface, so a resize/rotation would never surface as
    /// OUT_OF_DATE: compare the caps at most every 100 ms.
    fn check_surface_changed(&mut self) {
        let now = bwl_common::time::now_ns();
        if now < self.surface_checked_ns + 100_000_000 {
            return;
        }
        self.surface_checked_ns = now;
        let (Some(sw), Some(d)) = (self.swap.as_ref(), self.dev()) else { return };
        // SAFETY: valid physical device/surface.
        let Ok(caps) = (unsafe { d.surface_i.get_physical_device_surface_capabilities(d.pd, sw.surface) }) else { return };
        let e = caps.current_extent;
        if (e.width != u32::MAX && (e.width != sw.extent.width || e.height != sw.extent.height)) || caps.current_transform != sw.transform {
            slog!("gpu", "screen surface changed ({}x{} -> {}x{}, transform {} -> {}): rebuilding the swapchain", sw.extent.width, sw.extent.height,
                  e.width, e.height, sw.transform.as_raw(), caps.current_transform.as_raw());
            self.destroy_swapchain();
        }
    }

    pub fn surface_rotation_degrees(&self) -> i32 {
        match self.swap.as_ref().map(|s| s.transform) {
            Some(t) if t == vk::SurfaceTransformFlagsKHR::ROTATE_90 => 90,
            Some(t) if t == vk::SurfaceTransformFlagsKHR::ROTATE_180 => 180,
            Some(t) if t == vk::SurfaceTransformFlagsKHR::ROTATE_270 => 270,
            Some(_) => 0,
            None => -1,
        }
    }

    pub fn output_size(&self) -> (i32, i32) {
        (self.map.ext_w as i32, self.map.ext_h as i32)
    }

    pub(crate) fn update_map(&mut self, scene_w: i32, scene_h: i32) {
        let Some(sw) = self.swap.as_ref() else { return };
        let mode = cfg::SCALE_MODE.load(Relaxed);
        let align = cfg::SCALE_ALIGN.load(Relaxed);
        let (ew, eh) = (sw.extent.width, sw.extent.height);
        let m = &self.map;
        if m.valid && m.scene_w == scene_w && m.scene_h == scene_h && m.ext_w == ew && m.ext_h == eh && m.mode == mode && m.align == align {
            return;
        }
        let (w, h) = (ew as i32, eh as i32);
        let half = h / 2;
        let (rx, ry, rw, rh) = match align {
            1 => (0, 0, w, half),
            2 => (0, half, w, h - half),
            _ => (0, 0, w, h),
        };
        let sx = rw as f32 / scene_w as f32;
        let sy = rh as f32 / scene_h as f32;
        let (kx, ky, ox, oy) = if mode == 2 {
            (sx, sy, rx, ry)
        } else {
            let a = match mode {
                3 => sx.max(sy),
                4 => (sx.min(sy) as i32 as f32).max(1.0),
                _ => sx.min(sy),
            };
            (a, a, rx + ((rw as f32 - scene_w as f32 * a) * 0.5) as i32, ry + ((rh as f32 - scene_h as f32 * a) * 0.5) as i32)
        };
        self.map = Mapping { valid: true, scene_w, scene_h, ext_w: ew, ext_h: eh, mode, align, kx, ky, off_x: ox, off_y: oy, rx, ry, rw, rh };
        slog!("screen", "{}, {}: {}x{} scene shown {}x{} at {},{} on the {}x{} output", mode_name(mode), align_name(align), scene_w, scene_h,
              (scene_w as f32 * kx + 0.5) as i32, (scene_h as f32 * ky + 0.5) as i32, ox, oy, ew, eh);
    }

    pub fn output_to_scene(&self, ox: f64, oy: f64) -> Option<(f64, f64)> {
        let m = &self.map;
        if !m.valid || m.kx <= 0.0 || m.ky <= 0.0 {
            return None;
        }
        Some(((ox - m.off_x as f64) / m.kx as f64, (oy - m.off_y as f64) / m.ky as f64))
    }

    fn draw_to_blit(&self, d: &Draw) -> Option<vk::ImageBlit> {
        let m = &self.map;
        let (iw, ih) = self.image_size(d.img);
        let r = (m.rx + m.rw).min(m.ext_w as i32);
        let b = (m.ry + m.rh).min(m.ext_h as i32);
        map_draw(d, iw, ih, m.kx, m.ky, m.off_x, m.off_y, m.rx, m.ry, r, b)
    }

    fn draw_to_scene_blit(&self, d: &Draw, scene_w: i32, scene_h: i32) -> Option<vk::ImageBlit> {
        let (iw, ih) = self.image_size(d.img);
        map_draw(d, iw, ih, 1.0, 1.0, 0, 0, 0, 0, scene_w, scene_h)
    }

    /// vkp_update_map for the layer path (builds the base swapchain if needed: the mapping is in output pixels).
    pub(crate) fn update_map_for_layers(&mut self, scene_w: i32, scene_h: i32) -> bool {
        if !self.dev_init() || self.window.is_null() || scene_w <= 0 || scene_h <= 0 {
            return false;
        }
        self.check_surface_changed();
        if self.swap.is_none() && !self.swap_init() {
            return false;
        }
        self.update_map(scene_w, scene_h);
        self.map.valid
    }

    /// {src x0,y0,x1,y1 image px, dst x0,y0,x1,y1 output px} of a draw, None when nothing is visible.
    pub fn map_draw(&self, d: &Draw) -> Option<[i32; 8]> {
        if !self.map.valid {
            return None;
        }
        let b = self.draw_to_blit(d)?;
        Some([b.src_offsets[0].x, b.src_offsets[0].y, b.src_offsets[1].x, b.src_offsets[1].y,
              b.dst_offsets[0].x, b.dst_offsets[0].y, b.dst_offsets[1].x, b.dst_offsets[1].y])
    }

    pub(crate) fn map_rect(&self, img_w: i32, img_h: i32, scene_w: i32, scene_h: i32) -> Option<[i32; 8]> {
        let d = Draw { img: ImgId(u32::MAX), sx: 0.0, sy: 0.0, sw: img_w as f32, sh: img_h as f32, dx: 0, dy: 0, dw: scene_w, dh: scene_h, blend: false, sid: 0 };
        let m = &self.map;
        if !m.valid {
            return None;
        }
        let r = (m.rx + m.rw).min(m.ext_w as i32);
        let b = (m.ry + m.rh).min(m.ext_h as i32);
        let bl = map_draw(&d, img_w, img_h, m.kx, m.ky, m.off_x, m.off_y, m.rx, m.ry, r, b)?;
        Some([bl.src_offsets[0].x, bl.src_offsets[0].y, bl.src_offsets[1].x, bl.src_offsets[1].y,
              bl.dst_offsets[0].x, bl.dst_offsets[0].y, bl.dst_offsets[1].x, bl.dst_offsets[1].y])
    }

    // ------------------------------------------------------------------ recording helpers

    fn record_bars_clear(&self, dev: &ash::Device, cmd: vk::CommandBuffer, target: vk::Image, covered: &vk::ImageBlit) -> bool {
        let Some((black, _)) = self.dev().and_then(|d| d.black) else { return false };
        let Some(sw) = self.swap.as_ref() else { return false };
        let (ew, eh) = (sw.extent.width as i32, sw.extent.height as i32);
        let x0 = covered.dst_offsets[0].x.min(covered.dst_offsets[1].x).clamp(0, ew);
        let x1 = covered.dst_offsets[0].x.max(covered.dst_offsets[1].x).clamp(0, ew);
        let y0 = covered.dst_offsets[0].y.min(covered.dst_offsets[1].y).clamp(0, eh);
        let y1 = covered.dst_offsets[0].y.max(covered.dst_offsets[1].y).clamp(0, eh);
        let mut rects = Vec::new();
        if y0 > 0 { rects.push((0, 0, ew, y0)); }
        if y1 < eh { rects.push((0, y1, ew, eh)); }
        if x0 > 0 && y1 > y0 { rects.push((0, y0, x0, y1)); }
        if x1 < ew && y1 > y0 { rects.push((x1, y0, ew, y1)); }
        if rects.is_empty() {
            return true;
        }
        let blits: Vec<vk::ImageBlit> = rects.iter().map(|(a, b, c, d)| vk::ImageBlit {
            src_subresource: layers(), src_offsets: [vk::Offset3D::default(), vk::Offset3D { x: 16, y: 16, z: 1 }],
            dst_subresource: layers(), dst_offsets: [vk::Offset3D { x: *a, y: *b, z: 0 }, vk::Offset3D { x: *c, y: *d, z: 1 }],
        }).collect();
        // SAFETY: recording into an open command buffer; images in the stated layouts.
        unsafe { dev.cmd_blit_image(cmd, black, vk::ImageLayout::TRANSFER_SRC_OPTIMAL, target, vk::ImageLayout::TRANSFER_DST_OPTIMAL, &blits, vk::Filter::NEAREST) };
        true
    }

    /// Source barriers for every distinct client image: imports acquired from the foreign queue family
    /// (UNDEFINED -> TRANSFER_SRC every frame, as Classic), shm images PREINITIALIZED -> GENERAL once.
    fn source_barriers(&mut self, dev: &ash::Device, cmd: vk::CommandBuffer, ids: &[ImgId], qfam: u32, extra: &[vk::ImageMemoryBarrier<'static>]) {
        let mut bars: Vec<vk::ImageMemoryBarrier> = extra.to_vec();
        let mut seen = Vec::new();
        for id in ids {
            if seen.contains(id) {
                continue;
            }
            seen.push(*id);
            let Some(im) = self.img_mut(*id) else { continue };
            if im.foreign {
                bars.push(barrier(im.image, vk::ImageLayout::UNDEFINED, vk::ImageLayout::TRANSFER_SRC_OPTIMAL, vk::AccessFlags::empty(),
                                  vk::AccessFlags::TRANSFER_READ | vk::AccessFlags::SHADER_READ, vk::QUEUE_FAMILY_FOREIGN_EXT, qfam));
            } else if !im.in_general {
                bars.push(barrier(im.image, vk::ImageLayout::PREINITIALIZED, vk::ImageLayout::GENERAL, vk::AccessFlags::HOST_WRITE,
                                  vk::AccessFlags::TRANSFER_READ | vk::AccessFlags::SHADER_READ, vk::QUEUE_FAMILY_IGNORED, vk::QUEUE_FAMILY_IGNORED));
                im.in_general = true;
            }
        }
        // SAFETY: recording into an open command buffer.
        unsafe {
            dev.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::HOST | vk::PipelineStageFlags::TOP_OF_PIPE | vk::PipelineStageFlags::ALL_COMMANDS,
                                     vk::PipelineStageFlags::TRANSFER | vk::PipelineStageFlags::FRAGMENT_SHADER, vk::DependencyFlags::empty(), &[], &[], &bars);
        }
    }

    /// One draw into `target` (TRANSFER_DST): blended through bwl_fx when translucent, else a blit.
    #[allow(clippy::too_many_arguments)]
    fn record_draw(&mut self, dev: &ash::Device, cmd: vk::CommandBuffer, d: &Draw, blit: vk::ImageBlit, target: vk::Image, tfmt: vk::Format, tw: i32, th: i32, filter: vk::Filter) {
        let Some(im) = self.img(d.img) else { return };
        let (src, sfmt, sw, sh, general, sampled) = (im.image, im.fmt, im.w, im.h, !im.foreign, im.sampled);
        if d.blend && sampled {
            if let Some(fx) = self.fx.as_mut() {
                let bd = bwl_fx::BlendDraw { src, src_format: sfmt, src_width: sw, src_height: sh, src_general: general, dst: target,
                                             dst_format: tfmt, dst_width: tw, dst_height: th, blit };
                if fx.blend.draw(cmd, &bd).is_ok() {
                    return;
                }
            }
        }
        let layout = if general { vk::ImageLayout::GENERAL } else { vk::ImageLayout::TRANSFER_SRC_OPTIMAL };
        // SAFETY: recording into an open command buffer.
        unsafe { dev.cmd_blit_image(cmd, src, layout, target, vk::ImageLayout::TRANSFER_DST_OPTIMAL, &[blit], filter) };
    }

    fn ensure_slot_scene(&mut self, i: usize, w: i32, h: i32) -> Option<vk::Image> {
        if let Some((img, _, sw, sh)) = self.ring.slots[i].scene {
            if sw == w && sh == h {
                return Some(img);
            }
        }
        let old = self.ring.slots[i].scene.take();
        if let Some((img, mem, _, _)) = old {
            if let Some(fx) = self.fx.as_mut() {
                fx.forget_image(img);
            }
            if let Some(d) = self.dev() {
                // SAFETY: the slot's previous frame retired (frame_take), so nothing reads it.
                unsafe {
                    d.device.destroy_image(img, None);
                    d.device.free_memory(mem, None);
                }
            }
        }
        let d = self.dev()?;
        let ici = vk::ImageCreateInfo::default().image_type(vk::ImageType::TYPE_2D).format(SCENE_FMT)
            .extent(vk::Extent3D { width: w as u32, height: h as u32, depth: 1 }).mip_levels(1).array_layers(1)
            .samples(vk::SampleCountFlags::TYPE_1).tiling(vk::ImageTiling::OPTIMAL)
            .usage(vk::ImageUsageFlags::TRANSFER_DST | vk::ImageUsageFlags::TRANSFER_SRC | vk::ImageUsageFlags::SAMPLED | vk::ImageUsageFlags::COLOR_ATTACHMENT)
            .initial_layout(vk::ImageLayout::UNDEFINED);
        // SAFETY: valid create info.
        let img = match unsafe { d.device.create_image(&ici, None) } {
            Ok(i) => i,
            Err(e) => {
                slog!("error", "effects: scene image {}x{}: vkCreateImage {}", w, h, result_name(e));
                return None;
            }
        };
        // SAFETY: valid image.
        let req = unsafe { d.device.get_image_memory_requirements(img) };
        let mt = self.memory_type(req.memory_type_bits, vk::MemoryPropertyFlags::DEVICE_LOCAL).or_else(|| self.memory_type(req.memory_type_bits, vk::MemoryPropertyFlags::empty()))?;
        let d = self.dev()?;
        // SAFETY: valid allocate info + bind.
        let mem = match unsafe { d.device.allocate_memory(&vk::MemoryAllocateInfo::default().allocation_size(req.size).memory_type_index(mt), None) } {
            Ok(m) => m,
            Err(e) => {
                slog!("error", "effects: scene image {}x{}: vkAllocateMemory {}", w, h, result_name(e));
                // SAFETY: our image.
                unsafe { d.device.destroy_image(img, None) };
                return None;
            }
        };
        // SAFETY: binding fresh memory.
        if unsafe { d.device.bind_image_memory(img, mem, 0) }.is_err() {
            // SAFETY: our objects.
            unsafe {
                d.device.destroy_image(img, None);
                d.device.free_memory(mem, None);
            }
            return None;
        }
        slog!("effects", "scene image {}x{} for the effect chain", w, h);
        self.ring.slots[i].scene = Some((img, mem, w, h));
        Some(img)
    }

    /// Compose the scene 1:1 into the slot's scene image and run the effects chain on it. The result is
    /// in TRANSFER_SRC_OPTIMAL (or the scene image when nothing ran). Returns (image, w, h, layout).
    fn record_pass(&mut self, dev: &ash::Device, cmd: vk::CommandBuffer, i: usize, draws: &[Draw], scene_w: i32, scene_h: i32, mapped_w: i32, mapped_h: i32, qfam: u32)
        -> Option<(vk::Image, i32, i32, vk::ImageLayout)> {
        let scene = self.ensure_slot_scene(i, scene_w, scene_h)?;
        let ids: Vec<ImgId> = draws.iter().map(|d| d.img).collect();
        let dst = barrier(scene, vk::ImageLayout::UNDEFINED, vk::ImageLayout::TRANSFER_DST_OPTIMAL, vk::AccessFlags::empty(),
                          vk::AccessFlags::TRANSFER_WRITE, vk::QUEUE_FAMILY_IGNORED, vk::QUEUE_FAMILY_IGNORED);
        self.source_barriers(dev, cmd, &ids, qfam, &[dst]);
        let covered = draws.iter().rev().any(|d| !d.blend && d.dx <= 0 && d.dy <= 0 && d.dx + d.dw >= scene_w && d.dy + d.dh >= scene_h);
        if !covered {
            // SAFETY: recording into an open command buffer.
            unsafe {
                dev.cmd_clear_color_image(cmd, scene, vk::ImageLayout::TRANSFER_DST_OPTIMAL, &vk::ClearColorValue { float32: [0.0, 0.0, 0.0, 1.0] }, &[range()]);
                let mb = vk::MemoryBarrier::default().src_access_mask(vk::AccessFlags::TRANSFER_WRITE).dst_access_mask(vk::AccessFlags::TRANSFER_WRITE);
                dev.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::TRANSFER, vk::PipelineStageFlags::TRANSFER, vk::DependencyFlags::empty(), &[mb], &[], &[]);
            }
        }
        for d in draws {
            if let Some(b) = self.draw_to_scene_blit(d, scene_w, scene_h) {
                self.record_draw(dev, cmd, d, b, scene, SCENE_FMT, scene_w, scene_h, vk::Filter::LINEAR);
            }
        }
        let fx = self.fx.as_mut()?;
        fx.effects.set_formats(SCENE_FMT, SCENE_FMT);
        let out = fx.effects.record(cmd, &bwl_fx::FxInput::after_composite(scene, scene_w, scene_h), mapped_w, mapped_h);
        Some((out.image, out.width, out.height, out.layout))
    }

    /// The final blit of a whole-scene picture onto the swapchain image, with letterbox bars.
    #[allow(clippy::too_many_arguments)]
    fn record_screen_blit(&self, dev: &ash::Device, cmd: vk::CommandBuffer, src: vk::Image, src_layout: vk::ImageLayout, src_w: i32, src_h: i32, scene_w: i32, scene_h: i32, img: vk::Image, filter: vk::Filter) {
        let b1 = barrier(img, vk::ImageLayout::UNDEFINED, vk::ImageLayout::TRANSFER_DST_OPTIMAL, vk::AccessFlags::empty(), vk::AccessFlags::TRANSFER_WRITE,
                         vk::QUEUE_FAMILY_IGNORED, vk::QUEUE_FAMILY_IGNORED);
        let mb = vk::MemoryBarrier::default().src_access_mask(vk::AccessFlags::MEMORY_WRITE).dst_access_mask(vk::AccessFlags::TRANSFER_READ);
        // SAFETY: recording into an open command buffer.
        unsafe { dev.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::ALL_COMMANDS, vk::PipelineStageFlags::TRANSFER, vk::DependencyFlags::empty(), &[mb], &[], &[b1]) };
        let fake = Draw { img: ImgId(u32::MAX), sx: 0.0, sy: 0.0, sw: src_w as f32, sh: src_h as f32, dx: 0, dy: 0, dw: scene_w, dh: scene_h, blend: false, sid: 0 };
        let m = &self.map;
        let r = (m.rx + m.rw).min(m.ext_w as i32);
        let bt = (m.ry + m.rh).min(m.ext_h as i32);
        let blit = map_draw(&fake, src_w, src_h, m.kx, m.ky, m.off_x, m.off_y, m.rx, m.ry, r, bt);
        let bars_ok = blit.map(|b| self.record_bars_clear(dev, cmd, img, &b)).unwrap_or(false);
        // SAFETY: recording into an open command buffer.
        unsafe {
            if !bars_ok {
                dev.cmd_clear_color_image(cmd, img, vk::ImageLayout::TRANSFER_DST_OPTIMAL, &vk::ClearColorValue { float32: [0.0, 0.0, 0.0, 1.0] }, &[range()]);
            }
            let mw = vk::MemoryBarrier::default().src_access_mask(vk::AccessFlags::TRANSFER_WRITE).dst_access_mask(vk::AccessFlags::TRANSFER_WRITE);
            dev.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::TRANSFER, vk::PipelineStageFlags::TRANSFER, vk::DependencyFlags::empty(), &[mw], &[], &[]);
            if let Some(b) = blit {
                dev.cmd_blit_image(cmd, src, src_layout, img, vk::ImageLayout::TRANSFER_DST_OPTIMAL, &[b], filter);
            }
            let b2 = barrier(img, vk::ImageLayout::TRANSFER_DST_OPTIMAL, vk::ImageLayout::PRESENT_SRC_KHR, vk::AccessFlags::TRANSFER_WRITE, vk::AccessFlags::empty(),
                             vk::QUEUE_FAMILY_IGNORED, vk::QUEUE_FAMILY_IGNORED);
            dev.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::TRANSFER, vk::PipelineStageFlags::BOTTOM_OF_PIPE, vk::DependencyFlags::empty(), &[], &[], &[b2]);
        }
    }

    fn acquire(&mut self, i: usize, k: usize, first: bool) -> Option<u32> {
        for attempt in 0..2 {
            if self.swap.is_none() {
                if !first || !self.swap_init() {
                    return None;
                }
            }
            let (chain, sem) = (self.swap.as_ref()?.chain, self.ring.slots[i].acqs[k]);
            let d = self.dev()?;
            let t0 = bwl_common::time::now_ns() as i64;
            // SAFETY: our swapchain and semaphore; bounded 1 s wait.
            let r = unsafe { d.swapchain.acquire_next_image(chain, 1_000_000_000, sem, vk::Fence::null()) };
            let dt = bwl_common::time::now_ns() as i64 - t0;
            self.perf.acquires += 1;
            VkPerf::add(&mut self.perf.acquire_ns, &mut self.perf.acquire_max_ns, dt);
            if first {
                self.fg_note_acquire(dt);
            }
            match r {
                Ok((idx, sub)) => {
                    if sub {
                        self.note_suboptimal();
                    }
                    return Some(idx);
                }
                Err(vk::Result::ERROR_DEVICE_LOST) => {
                    self.device_lost("acquire");
                    return None;
                }
                Err(e @ (vk::Result::ERROR_OUT_OF_DATE_KHR | vk::Result::ERROR_SURFACE_LOST_KHR)) => {
                    slog!("gpu", "screen surface {} on acquire: rebuilding the swapchain", result_name(e));
                    self.destroy_swapchain();
                    if !(first && attempt == 0) {
                        return None;
                    }
                }
                Err(e @ (vk::Result::TIMEOUT | vk::Result::NOT_READY)) => {
                    slog!("error", "present: acquire {} failed ({} {})", 0, result_name(e), e.as_raw());
                    return None;
                }
                Err(e) => {
                    slog!("error", "present: acquire {} failed ({} {})", 0, result_name(e), e.as_raw());
                    self.destroy_swapchain();
                    return None;
                }
            }
        }
        None
    }

    fn note_suboptimal(&mut self) {
        if !self.suboptimal_logged {
            self.suboptimal_logged = true;
            slog!("gpu", "surface reports SUBOPTIMAL (panel rotation); presenting as is");
        }
    }

    /// The copy path: compose the scene into the next swapchain image and present it. The frame stays
    /// in flight (async ring); its retirement answers presentation feedback and buffer releases.
    pub fn render(&mut self, scene_w: i32, scene_h: i32, draws: &[Draw], _hdr: Option<&HdrFrame>) -> RenderResult {
        let none = RenderResult { presented: false, hdr_how: 0 };
        self.apply_window_request();
        if self.test_fake_output {
            return self.fake_present(draws);
        }
        if self.device_lost_state() || !self.dev_init() || self.window.is_null() || scene_w <= 0 || scene_h <= 0 {
            return none;
        }
        let Some(i) = self.frame_take() else { return none };
        let want_extra = self.fg_extra_images();
        if let Some(sw) = self.swap.as_ref() {
            if sw.extra != want_extra {
                slog!("gpu", "frame generation now wants {} present{} per frame: rebuilding the swapchain", want_extra + 1, if want_extra > 0 { "s" } else { "" });
                self.destroy_swapchain();
            }
        }
        let Some(img_idx) = self.acquire(i, 0, true) else { return none };
        self.update_map(scene_w, scene_h);
        let Some(sw) = self.swap.as_ref() else { return none };
        let (sw_img, sw_fmt, ext, chain) = (sw.images.get(img_idx as usize).copied().unwrap_or(vk::Image::null()), sw.fmt, sw.extent, sw.chain);
        let Some(d) = self.dev() else { return none };
        let (dev, queue, qfam) = (d.device.clone(), d.queue, d.qfam);
        let async_mode = d.async_mode;
        let fx_on = !self.plain_frame && self.fx_active();
        let filter = self.fx_blit_filter();
        self.fx_serial += 1;
        let serial = self.fx_serial;
        let done = self.fx_done;
        if let Some(fx) = self.fx.as_mut() {
            fx.begin_frame(serial, done);
        }
        self.ring.slots[i].fx_serial = serial;
        let cmd = self.ring.slots[i].cmds[0];
        // SAFETY: the slot's previous frame retired; resetting and recording our command buffer.
        unsafe {
            if dev.reset_command_buffer(cmd, vk::CommandBufferResetFlags::empty()).is_err()
                || dev.begin_command_buffer(cmd, &vk::CommandBufferBeginInfo::default().flags(vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT)).is_err() {
                return none;
            }
        }
        let fg_on = !self.plain_frame && self.fg_active();
        let mut drawn = 0;
        let mut pass_done = false;
        // Presents of this frame: generated frames first, the real frame last (FIFO spaces them on
        // consecutive vblanks: that is the pacing, no sleeps).
        let mut srcs: Vec<(vk::Image, vk::ImageLayout, i32, i32)> = Vec::new();
        if fx_on || fg_on {
            let (mw, mh) = bwl_fx::mapped_size(scene_w, scene_h, self.map.kx, self.map.ky);
            if let Some((res, rw, rh, layout)) = self.record_pass(&dev, cmd, i, draws, scene_w, scene_h, mw, mh, qfam) {
                drawn = draws.len();
                pass_done = true;
                let mut res_layout = layout;
                if fg_on {
                    let b = barrier(res, layout, vk::ImageLayout::GENERAL, vk::AccessFlags::MEMORY_WRITE, vk::AccessFlags::TRANSFER_READ | vk::AccessFlags::SHADER_READ,
                                    vk::QUEUE_FAMILY_IGNORED, vk::QUEUE_FAMILY_IGNORED);
                    // SAFETY: recording into an open command buffer.
                    unsafe {
                        dev.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::ALL_COMMANDS, vk::PipelineStageFlags::TRANSFER | vk::PipelineStageFlags::COMPUTE_SHADER,
                                                 vk::DependencyFlags::empty(), &[], &[], &[b]);
                    }
                    res_layout = vk::ImageLayout::GENERAL;
                    for (g, gw, gh) in self.fg_run(cmd, res, rw, rh) {
                        srcs.push((g, vk::ImageLayout::GENERAL, gw, gh));
                    }
                }
                srcs.push((res, res_layout, rw, rh));
                let (s0, l0, w0, h0) = srcs[0];
                self.record_screen_blit(&dev, cmd, s0, l0, w0, h0, scene_w, scene_h, sw_img, filter);
            }
        }
        if !pass_done {
            let ids: Vec<ImgId> = draws.iter().map(|d| d.img).collect();
            let dst = barrier(sw_img, vk::ImageLayout::UNDEFINED, vk::ImageLayout::TRANSFER_DST_OPTIMAL, vk::AccessFlags::empty(), vk::AccessFlags::TRANSFER_WRITE,
                              vk::QUEUE_FAMILY_IGNORED, vk::QUEUE_FAMILY_IGNORED);
            self.source_barriers(&dev, cmd, &ids, qfam, &[dst]);
            let cover = draws.iter().rev().find(|d| !d.blend && d.dx <= 0 && d.dy <= 0 && d.dx + d.dw >= scene_w && d.dy + d.dh >= scene_h)
                .and_then(|d| self.draw_to_blit(d));
            let bars = cover.map(|b| self.record_bars_clear(&dev, cmd, sw_img, &b)).unwrap_or(false);
            // SAFETY: recording into an open command buffer.
            unsafe {
                if !bars {
                    dev.cmd_clear_color_image(cmd, sw_img, vk::ImageLayout::TRANSFER_DST_OPTIMAL, &vk::ClearColorValue { float32: [0.0, 0.0, 0.0, 1.0] }, &[range()]);
                }
                let mb = vk::MemoryBarrier::default().src_access_mask(vk::AccessFlags::TRANSFER_WRITE).dst_access_mask(vk::AccessFlags::TRANSFER_WRITE);
                dev.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::TRANSFER, vk::PipelineStageFlags::TRANSFER, vk::DependencyFlags::empty(), &[mb], &[], &[]);
            }
            for d in draws {
                if let Some(b) = self.draw_to_blit(d) {
                    self.record_draw(&dev, cmd, d, b, sw_img, sw_fmt, ext.width as i32, ext.height as i32, filter);
                    drawn += 1;
                }
            }
            let b2 = barrier(sw_img, vk::ImageLayout::TRANSFER_DST_OPTIMAL, vk::ImageLayout::PRESENT_SRC_KHR, vk::AccessFlags::TRANSFER_WRITE, vk::AccessFlags::empty(),
                             vk::QUEUE_FAMILY_IGNORED, vk::QUEUE_FAMILY_IGNORED);
            // SAFETY: recording into an open command buffer.
            unsafe { dev.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::TRANSFER, vk::PipelineStageFlags::BOTTOM_OF_PIPE, vk::DependencyFlags::empty(), &[], &[], &[b2]) };
        }
        // SAFETY: ending our command buffer.
        if unsafe { dev.end_command_buffer(cmd) }.is_err() {
            return none;
        }
        let presents = srcs.len().max(1);
        let fence = self.ring.slots[i].fence;
        // SAFETY: resetting our own fence (the slot's previous frame retired).
        unsafe {
            let _ = dev.reset_fences(&[fence]);
        }
        let imgs: Vec<ImgId> = draws.iter().map(|d| d.img).collect();
        let mut fence_submitted = false;
        let mut presented_gen = 0u32;
        let mut pr: Result<bool, vk::Result> = Ok(false);
        let mut img_k = img_idx;
        for k in 0..presents {
            if k > 0 {
                let Some(idx) = self.acquire(i, k, false) else {
                    slog!("framegen", "present {}/{}: no swapchain image; the frame ends early", k + 1, presents);
                    pr = Err(vk::Result::ERROR_OUT_OF_DATE_KHR);
                    break;
                };
                img_k = idx;
                let Some(img) = self.swap.as_ref().and_then(|s| s.images.get(idx as usize).copied()) else { break };
                let ck = self.ring.slots[i].cmds[k];
                let (sk, lk, wk, hk) = srcs[k];
                // SAFETY: recording a per-present command buffer of this slot.
                let ok = unsafe {
                    dev.reset_command_buffer(ck, vk::CommandBufferResetFlags::empty()).is_ok()
                        && dev.begin_command_buffer(ck, &vk::CommandBufferBeginInfo::default().flags(vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT)).is_ok()
                };
                if !ok {
                    break;
                }
                self.record_screen_blit(&dev, ck, sk, lk, wk, hk, scene_w, scene_h, img, filter);
                // SAFETY: ending it.
                if unsafe { dev.end_command_buffer(ck) }.is_err() {
                    break;
                }
            }
            let last = k == presents - 1;
            let (acq, rnd, ck) = (self.ring.slots[i].acqs[k], self.ring.slots[i].rnds[k], self.ring.slots[i].cmds[k]);
            // SAFETY: submitting our command buffer; semaphores and fence are ours.
            let sr = unsafe {
                let waits = [acq];
                let stages = [vk::PipelineStageFlags::TRANSFER];
                let cmds = [ck];
                let sigs = [rnd];
                let si = vk::SubmitInfo::default().wait_semaphores(&waits).wait_dst_stage_mask(&stages).command_buffers(&cmds).signal_semaphores(&sigs);
                dev.queue_submit(queue, &[si], if last { fence } else { vk::Fence::null() })
            };
            if let Err(e) = sr {
                if e == vk::Result::ERROR_DEVICE_LOST {
                    self.device_lost("submit");
                } else {
                    slog::logcat_e(&format!("present: submit {}/{} failed ({})", k + 1, presents, e.as_raw()));
                    self.destroy_swapchain();
                }
                return none;
            }
            if last {
                fence_submitted = true;
            }
            let t0 = bwl_common::time::now_ns() as i64;
            pr = {
                let Some(d) = self.dev() else { return none };
                let swaps = [chain];
                let idxs = [img_k];
                let waits = [rnd];
                let pi = vk::PresentInfoKHR::default().wait_semaphores(&waits).swapchains(&swaps).image_indices(&idxs);
                // SAFETY: presenting our acquired image.
                unsafe { d.swapchain.queue_present(queue, &pi) }
            };
            let dt = bwl_common::time::now_ns() as i64 - t0;
            self.perf.presents += 1;
            VkPerf::add(&mut self.perf.present_ns, &mut self.perf.present_max_ns, dt);
            if k + 1 < presents {
                presented_gen += 1;
            }
            if pr.is_err() {
                break;
            }
        }
        if !fence_submitted {
            // Ended early: an empty submit carrying the fence is ordered after everything queued above.
            // SAFETY: submitting nothing with our fence.
            unsafe {
                let _ = dev.queue_submit(queue, &[], fence);
            }
        }
        self.frame_note_images(i, &imgs);
        let mut waited = false;
        if !async_mode {
            let t0 = bwl_common::time::now_ns() as i64;
            // SAFETY: waiting on our own fence (synchronous mode, as Classic).
            waited = unsafe { dev.wait_for_fences(&[fence], true, u64::MAX) }.is_ok();
            self.perf.waits += 1;
            let dt = bwl_common::time::now_ns() as i64 - t0;
            VkPerf::add(&mut self.perf.wait_ns, &mut self.perf.wait_max_ns, dt);
        }
        if fg_on {
            self.fg_presented(presented_gen);
        }
        self.frame_submitted(i, waited, async_mode);
        match pr {
            Ok(sub) => {
                if sub {
                    self.note_suboptimal();
                }
            }
            Err(vk::Result::ERROR_DEVICE_LOST) => {
                self.device_lost("present");
                return none;
            }
            Err(e @ (vk::Result::ERROR_OUT_OF_DATE_KHR | vk::Result::ERROR_SURFACE_LOST_KHR)) => {
                slog!("gpu", "screen surface {} on present: rebuilding the swapchain", result_name(e));
                self.destroy_swapchain();
                return none;
            }
            Err(e) => {
                slog!("error", "present: vkQueuePresentKHR failed ({} {})", result_name(e), e.as_raw());
                self.destroy_swapchain();
                return none;
            }
        }
        self.base_black = self.plain_frame && draws.is_empty();
        if drawn > 0 {
            super::signal_first_frame();
        }
        RenderResult { presented: true, hdr_how: 0 }
    }

    /// Host tests: behave like an async copy path whose frames retire at the next retire call.
    fn fake_present(&mut self, draws: &[Draw]) -> RenderResult {
        self.ring.seq += 1;
        self.last_seq = self.ring.seq;
        self.retired.push((self.ring.seq, 0));
        if !draws.is_empty() {
            super::signal_first_frame();
        }
        RenderResult { presented: true, hdr_how: 0 }
    }

    /// Black under the layers, presented only when the base surface does not already show it.
    pub fn base_black(&mut self, w: i32, h: i32) -> bool {
        if self.test_fake_output {
            return true;
        }
        self.apply_window_request();
        self.check_surface_changed();
        if self.base_black && self.swap.is_some() && !self.window.is_null() && self.dev().is_some() {
            self.perf.base_kept += 1;
            return true;
        }
        self.plain_frame = true;
        let keep = self.last_seq;
        let r = self.render(w, h, &[], None).presented;
        self.plain_frame = false;
        self.last_seq = keep;
        if r {
            self.perf.base_presents += 1;
        }
        r
    }

    // ------------------------------------------------------------------ ring-based layer copies

    /// Import a release fence as a GPU wait on the slot's semaphore (else wait for it on the CPU, 100 ms).
    fn take_wait_fd(&mut self, i: usize, fd: Option<OwnedFd>) -> Result<bool, ()> {
        let Some(fd) = fd else { return Ok(false) };
        let sem = self.ring.slots[i].wait_sem;
        if let (Some(sf), true) = (self.dev().and_then(|d| d.sem_fd.clone()), sem != vk::Semaphore::null()) {
            let raw = fd.as_raw_fd();
            let info = vk::ImportSemaphoreFdInfoKHR::default().semaphore(sem).flags(vk::SemaphoreImportFlags::TEMPORARY)
                .handle_type(vk::ExternalSemaphoreHandleTypeFlags::SYNC_FD).fd(raw);
            // SAFETY: on success the driver owns the fd.
            if unsafe { sf.import_semaphore_fd(&info) }.is_ok() {
                std::mem::forget(fd);
                self.perf.gpu_release_waits += 1;
                return Ok(true);
            }
            if !self.layers.gpu_wait_failed_logged {
                self.layers.gpu_wait_failed_logged = true;
                slog!("perf", "layer buffers: importing a release fence as a GPU wait failed; waiting for it on the CPU");
            }
        }
        if bwl_common::fence::wait(fd.as_raw_fd(), 100) { Ok(false) } else { Err(()) }
    }

    /// Copy `src` 1:1 into a layer pool buffer through a ring slot. Returns the acquire fence for
    /// SurfaceFlinger (None = the copy was waited for on the CPU, Classic). The frame is registered in
    /// the ring (last_frame_seq) so the source buffer stays held until the copy retires.
    pub(crate) fn layer_blit(&mut self, src: ImgId, dst: ImgId, wait: Option<OwnedFd>) -> Result<Option<OwnedFd>, ()> {
        self.copy_into(dst, wait, |p, dev, cmd, qfam| {
            let (Some(s), Some(dd)) = (p.img(src), p.img(dst)) else { return None };
            let (simg, sw, sh, sforeign, sgen, dimg, dw, dh) = (s.image, s.w, s.h, s.foreign, s.in_general, dd.image, dd.w, dd.h);
            let sb = if sforeign {
                barrier(simg, vk::ImageLayout::UNDEFINED, vk::ImageLayout::TRANSFER_SRC_OPTIMAL, vk::AccessFlags::empty(), vk::AccessFlags::TRANSFER_READ, vk::QUEUE_FAMILY_FOREIGN_EXT, qfam)
            } else {
                barrier(simg, if sgen { vk::ImageLayout::GENERAL } else { vk::ImageLayout::PREINITIALIZED }, vk::ImageLayout::GENERAL, vk::AccessFlags::HOST_WRITE,
                        vk::AccessFlags::TRANSFER_READ, vk::QUEUE_FAMILY_IGNORED, vk::QUEUE_FAMILY_IGNORED)
            };
            if !sforeign {
                if let Some(m) = p.img_mut(src) {
                    m.in_general = true;
                }
            }
            let w = sw.min(dw);
            let h = sh.min(dh);
            let blit = vk::ImageBlit { src_subresource: layers(), src_offsets: [vk::Offset3D::default(), vk::Offset3D { x: w, y: h, z: 1 }],
                                       dst_subresource: layers(), dst_offsets: [vk::Offset3D::default(), vk::Offset3D { x: w, y: h, z: 1 }] };
            let db = barrier(dimg, vk::ImageLayout::UNDEFINED, vk::ImageLayout::TRANSFER_DST_OPTIMAL, vk::AccessFlags::empty(), vk::AccessFlags::TRANSFER_WRITE, vk::QUEUE_FAMILY_FOREIGN_EXT, qfam);
            // SAFETY: recording into an open command buffer.
            unsafe {
                dev.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::TOP_OF_PIPE | vk::PipelineStageFlags::HOST, vk::PipelineStageFlags::TRANSFER, vk::DependencyFlags::empty(), &[], &[], &[sb, db]);
                dev.cmd_blit_image(cmd, simg, if sforeign { vk::ImageLayout::TRANSFER_SRC_OPTIMAL } else { vk::ImageLayout::GENERAL }, dimg,
                                   vk::ImageLayout::TRANSFER_DST_OPTIMAL, &[blit], vk::Filter::NEAREST);
            }
            Some(vec![src])
        })
    }

    /// The effects pass of the given draws, its result copied into a layer pool buffer.
    pub(crate) fn layer_pass(&mut self, draws: &[Draw], scene_w: i32, scene_h: i32, rw_rh: &mut (i32, i32), dst_for: &mut dyn FnMut(&mut Presenter, i32, i32) -> Option<(ImgId, Option<OwnedFd>)>) -> Result<Option<OwnedFd>, ()> {
        if !self.update_map_for_layers(scene_w, scene_h) {
            return Err(());
        }
        let (mw, mh) = bwl_fx::mapped_size(scene_w, scene_h, self.map.kx, self.map.ky);
        let Some(i) = self.frame_take() else { return Err(()) };
        let Some(d) = self.dev() else { return Err(()) };
        let (dev, queue, qfam) = (d.device.clone(), d.queue, d.qfam);
        self.fx_serial += 1;
        let serial = self.fx_serial;
        let done = self.fx_done;
        if let Some(fx) = self.fx.as_mut() {
            fx.begin_frame(serial, done);
        }
        self.ring.slots[i].fx_serial = serial;
        let cmd = self.ring.slots[i].cmds[0];
        // SAFETY: the slot's previous frame retired.
        unsafe {
            if dev.reset_command_buffer(cmd, vk::CommandBufferResetFlags::empty()).is_err()
                || dev.begin_command_buffer(cmd, &vk::CommandBufferBeginInfo::default().flags(vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT)).is_err() {
                return Err(());
            }
        }
        let Some((res, rw, rh, layout)) = self.record_pass(&dev, cmd, i, draws, scene_w, scene_h, mw, mh, qfam) else {
            // SAFETY: ending an unsubmitted command buffer (it is reset before reuse).
            unsafe { let _ = dev.end_command_buffer(cmd); }
            return Err(());
        };
        *rw_rh = (rw, rh);
        let Some((dst, wait)) = dst_for(self, rw, rh) else {
            // SAFETY: as above.
            unsafe { let _ = dev.end_command_buffer(cmd); }
            return Err(());
        };
        let Some(dimg) = self.img(dst).map(|x| (x.image, x.w, x.h)) else { return Err(()) };
        let db = barrier(dimg.0, vk::ImageLayout::UNDEFINED, vk::ImageLayout::TRANSFER_DST_OPTIMAL, vk::AccessFlags::empty(), vk::AccessFlags::TRANSFER_WRITE, vk::QUEUE_FAMILY_FOREIGN_EXT, qfam);
        let blit = vk::ImageBlit { src_subresource: layers(), src_offsets: [vk::Offset3D::default(), vk::Offset3D { x: rw, y: rh, z: 1 }],
                                   dst_subresource: layers(), dst_offsets: [vk::Offset3D::default(), vk::Offset3D { x: dimg.1, y: dimg.2, z: 1 }] };
        let filter = if rw == dimg.1 && rh == dimg.2 { vk::Filter::NEAREST } else { vk::Filter::LINEAR };
        let mb = vk::MemoryBarrier::default().src_access_mask(vk::AccessFlags::MEMORY_WRITE).dst_access_mask(vk::AccessFlags::TRANSFER_READ);
        // SAFETY: recording into an open command buffer.
        unsafe {
            dev.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::ALL_COMMANDS, vk::PipelineStageFlags::TRANSFER, vk::DependencyFlags::empty(), &[mb], &[], &[db]);
            dev.cmd_blit_image(cmd, res, layout, dimg.0, vk::ImageLayout::TRANSFER_DST_OPTIMAL, &[blit], filter);
        }
        let ids: Vec<ImgId> = draws.iter().map(|d| d.img).collect();
        self.finish_copy(i, &dev, queue, qfam, cmd, dimg.0, wait, &ids)
    }

    fn copy_into(&mut self, dst: ImgId, wait: Option<OwnedFd>, rec: impl FnOnce(&mut Presenter, &ash::Device, vk::CommandBuffer, u32) -> Option<Vec<ImgId>>) -> Result<Option<OwnedFd>, ()> {
        if self.device_lost_state() || !self.dev_init() {
            return Err(());
        }
        let Some(i) = self.frame_take() else { return Err(()) };
        let Some(d) = self.dev() else { return Err(()) };
        let (dev, queue, qfam) = (d.device.clone(), d.queue, d.qfam);
        let cmd = self.ring.slots[i].cmds[0];
        // SAFETY: the slot's previous frame retired.
        unsafe {
            if dev.reset_command_buffer(cmd, vk::CommandBufferResetFlags::empty()).is_err()
                || dev.begin_command_buffer(cmd, &vk::CommandBufferBeginInfo::default().flags(vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT)).is_err() {
                return Err(());
            }
        }
        let Some(ids) = rec(self, &dev, cmd, qfam) else {
            // SAFETY: ending an unsubmitted command buffer.
            unsafe { let _ = dev.end_command_buffer(cmd); }
            return Err(());
        };
        let Some(dimg) = self.img(dst).map(|x| x.image) else { return Err(()) };
        self.finish_copy(i, &dev, queue, qfam, cmd, dimg, wait, &ids)
    }

    #[allow(clippy::too_many_arguments)]
    fn finish_copy(&mut self, i: usize, dev: &ash::Device, queue: vk::Queue, qfam: u32, cmd: vk::CommandBuffer, dimg: vk::Image, wait: Option<OwnedFd>, ids: &[ImgId]) -> Result<Option<OwnedFd>, ()> {
        let rel = barrier(dimg, vk::ImageLayout::TRANSFER_DST_OPTIMAL, vk::ImageLayout::GENERAL, vk::AccessFlags::TRANSFER_WRITE, vk::AccessFlags::empty(), qfam, vk::QUEUE_FAMILY_FOREIGN_EXT);
        // SAFETY: recording into an open command buffer, then ending it.
        unsafe {
            dev.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::TRANSFER, vk::PipelineStageFlags::BOTTOM_OF_PIPE, vk::DependencyFlags::empty(), &[], &[], &[rel]);
            if dev.end_command_buffer(cmd).is_err() {
                return Err(());
            }
        }
        let gpu_wait = match self.take_wait_fd(i, wait) {
            Ok(w) => w,
            Err(()) => return Err(()),
        };
        let fence = self.ring.slots[i].fence;
        let sem = self.ring.slots[i].wait_sem;
        // SAFETY: submitting our command buffer with our fence/semaphore.
        let r = unsafe {
            let _ = dev.reset_fences(&[fence]);
            let waits = [sem];
            let stages = [vk::PipelineStageFlags::TRANSFER];
            let cmds = [cmd];
            let mut si = vk::SubmitInfo::default().command_buffers(&cmds);
            if gpu_wait {
                si = si.wait_semaphores(&waits).wait_dst_stage_mask(&stages);
            }
            dev.queue_submit(queue, &[si], fence)
        };
        if let Err(e) = r {
            if e == vk::Result::ERROR_DEVICE_LOST {
                self.device_lost("layer blit");
            } else {
                slog!("error", "layer: blit submit failed ({})", e.as_raw());
            }
            return Err(());
        }
        self.frame_note_images(i, ids);
        let gpu_fences = cfg::switches().gpu_fences && self.dev().map(|d| d.fence_fd.is_some()).unwrap_or(false);
        if !gpu_fences {
            // SAFETY: bounded wait on our fence (Classic: the copy is waited for on the CPU).
            let w = unsafe { dev.wait_for_fences(&[fence], true, 1_000_000_000) };
            self.frame_submitted(i, w.is_ok(), false);
            if let Err(e) = w {
                if e == vk::Result::ERROR_DEVICE_LOST {
                    self.device_lost("layer blit");
                } else {
                    slog!("error", "layer: blit fence wait -> {}", result_name(e));
                }
                return Err(());
            }
            return Ok(None);
        }
        self.frame_submitted(i, false, true);
        let acquire = self.ring.slots[i].fd.as_ref().and_then(|f| bwl_common::fence::dup(f.as_raw_fd()));
        Ok(acquire)
    }
}
