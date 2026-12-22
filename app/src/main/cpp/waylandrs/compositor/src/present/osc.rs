//! The on-screen controls inside the composed frame. The app draws them with the CPU into one bitmap the
//! size of the controls' view and hands over the part that changed; the copy path keeps that picture as a
//! texture and blends it over the finished frame in the pass that already writes the screen image. As an
//! Android view over the game every stick move makes HWUI and the display composition do a frame of their
//! own on the GPU the game is using; here a frame only pays for the pixels the controls cover.
//!
//! Method (bitmap + changed area + small tiles blended in the renderer's last pass) from Orion by Guna
//! Charan Teja, widget/ControlsOverlay.java + renderer/egl.cpp (GPL-3.0).
//!
//! Only frames that go through the screen swapchain in SDR can carry them. The layer paths have no pass at
//! screen resolution, so `capable_ms` tells the app to draw the view as before while one of those is in use.

use std::sync::atomic::{AtomicBool, AtomicI64, Ordering::Relaxed};
use std::sync::Mutex;

use ash::vk;

use super::copy::FRAME_SLOTS;
use super::Presenter;
use crate::slog;

const CELL: i32 = 32;
const MAX_TILES: usize = 8;
const FMT: vk::Format = vk::Format::R8G8B8A8_UNORM;

/// left, top, right, bottom in the picture's pixels.
pub type Rect = [i32; 4];

#[derive(Default)]
struct Picture {
    w: i32,
    h: i32,
    /// Premultiplied RGBA8, tightly packed.
    px: Vec<u8>,
    /// What the texture does not have yet.
    dirty: Option<Rect>,
    /// 32x32 cells holding anything visible, and the places to blend made from them.
    cells: Vec<bool>,
    tiles: Vec<Rect>,
    /// The view's place on the screen surface and the surface's size, in view pixels.
    x: i32,
    y: i32,
    surf_w: i32,
    surf_h: i32,
}

static PIC: Mutex<Option<Picture>> = Mutex::new(None);
static SHOWN: AtomicBool = AtomicBool::new(false);
static FORCED: AtomicBool = AtomicBool::new(false);
static WAITING: AtomicBool = AtomicBool::new(false);
static LAST_FRAME_NS: AtomicI64 = AtomicI64::new(0);
/// Since when every frame could carry the controls (0 = the last one could not).
static CAPABLE_NS: AtomicI64 = AtomicI64::new(0);

fn now() -> i64 {
    bwl_common::time::now_ns() as i64
}

fn union(a: Rect, b: Rect) -> Rect {
    [a[0].min(b[0]), a[1].min(b[1]), a[2].max(b[2]), a[3].max(b[3])]
}

fn area(r: Rect) -> i64 {
    (r[2] - r[0]) as i64 * (r[3] - r[1]) as i64
}

/// The places to blend: touching cells joined into boxes, overlapping boxes joined (nothing is blended
/// twice), then the cheapest pairs joined until at most MAX_TILES are left.
fn make_tiles(cells: &[bool], w: i32, h: i32) -> Vec<Rect> {
    let (cw, ch) = ((w + CELL - 1) / CELL, (h + CELL - 1) / CELL);
    let mut seen = vec![false; cells.len()];
    let mut out: Vec<Rect> = Vec::new();
    for s in 0..cells.len() {
        if !cells[s] || seen[s] {
            continue;
        }
        seen[s] = true;
        let mut stack = vec![s as i32];
        let mut b = [i32::MAX, i32::MAX, 0, 0];
        while let Some(c) = stack.pop() {
            let (cx, cy) = (c % cw, c / cw);
            b = union(b, [cx, cy, cx + 1, cy + 1]);
            for (dx, dy) in [(1, 0), (-1, 0), (0, 1), (0, -1)] {
                let (nx, ny) = (cx + dx, cy + dy);
                if nx < 0 || ny < 0 || nx >= cw || ny >= ch {
                    continue;
                }
                let n = (ny * cw + nx) as usize;
                if cells[n] && !seen[n] {
                    seen[n] = true;
                    stack.push(n as i32);
                }
            }
        }
        out.push([b[0] * CELL, b[1] * CELL, (b[2] * CELL).min(w), (b[3] * CELL).min(h)]);
    }
    loop {
        let overlap = |a: &Rect, b: &Rect| a[0] < b[2] && b[0] < a[2] && a[1] < b[3] && b[1] < a[3];
        let mut pick: Option<(usize, usize)> = None;
        let mut best = i64::MAX;
        for i in 0..out.len() {
            for j in i + 1..out.len() {
                let grow = if overlap(&out[i], &out[j]) { i64::MIN } else { area(union(out[i], out[j])) - area(out[i]) - area(out[j]) };
                if grow < best {
                    best = grow;
                    pick = Some((i, j));
                }
            }
        }
        match pick {
            Some((i, j)) if best == i64::MIN || out.len() > MAX_TILES => {
                let b = out.swap_remove(j);
                out[i] = union(out[i], b);
            }
            _ => break,
        }
    }
    out.sort_unstable_by_key(|r| (r[1], r[0]));
    out
}

/// UI thread: `src` is the app's bitmap (stride in bytes), `r` the part it just drew.
///
/// # Safety
/// `src` must be readable for `h` rows of `stride` bytes, and `stride >= w * 4`.
pub unsafe fn update(src: *const u8, stride: usize, w: i32, h: i32, r: Rect, place: Rect) {
    if src.is_null() || w <= 0 || h <= 0 || stride < w as usize * 4 {
        return;
    }
    let Ok(mut g) = PIC.lock() else { return };
    let p = g.get_or_insert_with(Picture::default);
    let mut r = [r[0].clamp(0, w), r[1].clamp(0, h), r[2].clamp(0, w), r[3].clamp(0, h)];
    let (cw, ch) = ((w + CELL - 1) / CELL, (h + CELL - 1) / CELL);
    if p.w != w || p.h != h {
        p.w = w;
        p.h = h;
        p.px = vec![0; w as usize * h as usize * 4];
        p.cells = vec![false; (cw * ch) as usize];
        p.dirty = None;
        r = [0, 0, w, h];
    }
    [p.x, p.y, p.surf_w, p.surf_h] = place;
    if r[2] <= r[0] || r[3] <= r[1] {
        return;
    }
    let row = w as usize * 4;
    let (a, n) = (r[0] as usize * 4, (r[2] - r[0]) as usize * 4);
    for y in r[1] as usize..r[3] as usize {
        // SAFETY: the row is inside the caller's bitmap (r is clamped to w x h) and inside px.
        unsafe { std::ptr::copy_nonoverlapping(src.add(y * stride + a), p.px.as_mut_ptr().add(y * row + a), n) };
    }
    p.dirty = Some(p.dirty.map_or(r, |d| union(d, r)));
    let mut changed = false;
    for cy in r[1] / CELL..=(r[3] - 1) / CELL {
        for cx in r[0] / CELL..=(r[2] - 1) / CELL {
            let (x0, x1) = ((cx * CELL) as usize * 4, ((cx + 1) * CELL).min(w) as usize * 4);
            let on = (cy * CELL..((cy + 1) * CELL).min(h)).any(|y| {
                let o = y as usize * row;
                p.px[o + x0..o + x1].chunks_exact(4).any(|c| c[3] != 0)
            });
            let c = &mut p.cells[(cy * cw + cx) as usize];
            changed |= *c != on;
            *c = on;
        }
    }
    if changed {
        p.tiles = make_tiles(&p.cells, w, h);
    }
    drop(g);
    WAITING.store(true, Relaxed);
    // A game that is drawing takes the change along with its next frame.
    if SHOWN.load(Relaxed) && now() - LAST_FRAME_NS.load(Relaxed) > 30_000_000 {
        redraw();
    }
}

pub fn show(on: bool) {
    if SHOWN.swap(on, Relaxed) != on {
        slog!("controls", "{}", if on { "drawn into the game's picture" } else { "drawn by the app over the game" });
        redraw();
    }
}

/// Zero-copy off while the controls are on screen, so that there is a pass to draw them in.
pub fn force(on: bool) {
    if FORCED.swap(on, Relaxed) != on {
        redraw();
    }
}

pub fn forced() -> bool {
    FORCED.load(Relaxed)
}

/// No frame took the last change along (the game is not drawing).
pub fn nudge() {
    if SHOWN.load(Relaxed) && WAITING.load(Relaxed) {
        redraw();
    }
}

fn redraw() {
    crate::host::post(crate::host::Msg::Controls);
}

/// How long every frame has been able to carry the controls, -1 = the last one could not.
pub fn capable_ms() -> i32 {
    match CAPABLE_NS.load(Relaxed) {
        0 => -1,
        t => ((now() - t) / 1_000_000).clamp(0, i32::MAX as i64) as i32,
    }
}

pub(crate) fn note_frame(capable: bool) {
    if !capable {
        CAPABLE_NS.store(0, Relaxed);
    } else if CAPABLE_NS.load(Relaxed) == 0 {
        CAPABLE_NS.store(now(), Relaxed);
    }
}

struct Staging {
    buf: vk::Buffer,
    mem: vk::DeviceMemory,
    ptr: *mut u8,
    size: usize,
}

struct Texture {
    img: vk::Image,
    mem: vk::DeviceMemory,
    w: i32,
    h: i32,
    filled: bool,
}

/// The texture (GENERAL all the time) and one upload buffer per ring slot. Compositor thread only.
#[derive(Default)]
pub(crate) struct OscGpu {
    tex: Option<Texture>,
    up: [Option<Staging>; FRAME_SLOTS],
    failed: bool,
    /// This frame's places on the picture and where the picture sits on the screen image.
    tiles: Vec<Rect>,
    place: Rect,
}

fn full() -> vk::ImageSubresourceRange {
    vk::ImageSubresourceRange::default().aspect_mask(vk::ImageAspectFlags::COLOR).level_count(1).layer_count(1)
}

impl Presenter {
    /// Before the first pass of a frame: bring the texture up to date in `cmd` (ring slot `i`, whose last
    /// frame has retired). `usable` = this frame's screen image is SDR and shows the scene.
    pub(crate) fn osc_begin(&mut self, cmd: vk::CommandBuffer, i: usize, usable: bool) {
        self.osc.tiles.clear();
        LAST_FRAME_NS.store(now(), Relaxed);
        let usable = usable && !self.osc.failed && self.fx.is_some();
        note_frame(usable);
        if !usable || !SHOWN.load(Relaxed) {
            return;
        }
        let Ok(mut g) = PIC.lock() else { return };
        let Some(p) = g.as_mut().filter(|p| p.surf_w > 0 && p.surf_h > 0) else { return };
        if !self.osc_texture(p.w, p.h) {
            self.osc_give_up();
            return;
        }
        let fresh = self.osc.tex.as_ref().map(|t| !t.filled).unwrap_or(false);
        if let Some(r) = if fresh { Some([0, 0, p.w, p.h]) } else { p.dirty } {
            let bytes = area(r) as usize * 4;
            if !self.osc_staging(i, bytes) {
                self.osc_give_up();
                return;
            }
            self.osc_upload(cmd, i, p, r, fresh);
            p.dirty = None;
        }
        WAITING.store(false, Relaxed);
        self.osc.tiles.extend_from_slice(&p.tiles);
        self.osc.place = [p.x, p.y, p.surf_w, p.surf_h];
    }

    fn osc_give_up(&mut self) {
        self.osc.failed = true;
        note_frame(false);
        slog!("error", "controls: no texture for the on-screen controls on this driver; the app draws them over the game");
    }

    /// Blend the controls over the finished screen image (TRANSFER_DST before and after).
    pub(crate) fn osc_draw(&mut self, cmd: vk::CommandBuffer, dst: vk::Image) {
        if self.osc.tiles.is_empty() {
            return;
        }
        let Some((fmt, ew, eh)) = self.swap.as_ref().map(|s| (s.fmt, s.extent.width as i32, s.extent.height as i32)) else { return };
        let Some((src, sw, sh)) = self.osc.tex.as_ref().map(|t| (t.img, t.w, t.h)) else { return };
        let [x, y, vw, vh] = self.osc.place;
        let Some(fx) = self.fx.as_mut() else { return };
        for t in &self.osc.tiles {
            let blit = tile_blit(*t, x, y, vw, vh, ew, eh);
            let d = bwl_fx::BlendDraw { src, src_format: FMT, src_width: sw, src_height: sh, src_general: true, dst, dst_format: fmt, dst_width: ew, dst_height: eh, blit };
            if fx.blend.draw(cmd, &d).is_err() {
                self.osc.failed = true;
                break;
            }
        }
    }

    fn osc_texture(&mut self, w: i32, h: i32) -> bool {
        if self.osc.tex.as_ref().map(|t| t.w == w && t.h == h).unwrap_or(false) {
            return true;
        }
        if let Some(t) = self.osc.tex.take() {
            // A frame in flight may still read the old one (a rotation, a fold): wait for it.
            if let Some(d) = self.dev() {
                // SAFETY: our device.
                let _ = unsafe { d.device.device_wait_idle() };
            }
            if let Some(fx) = self.fx.as_mut() {
                fx.forget_image(t.img);
            }
            if let Some(d) = self.dev() {
                // SAFETY: the device is idle; our image and memory.
                unsafe {
                    d.device.destroy_image(t.img, None);
                    d.device.free_memory(t.mem, None);
                }
            }
        }
        let Some(d) = self.dev() else { return false };
        let ici = vk::ImageCreateInfo::default().image_type(vk::ImageType::TYPE_2D).format(FMT)
            .extent(vk::Extent3D { width: w as u32, height: h as u32, depth: 1 }).mip_levels(1).array_layers(1).samples(vk::SampleCountFlags::TYPE_1)
            .tiling(vk::ImageTiling::OPTIMAL).usage(vk::ImageUsageFlags::TRANSFER_DST | vk::ImageUsageFlags::SAMPLED).initial_layout(vk::ImageLayout::UNDEFINED);
        // SAFETY: valid create info.
        let Ok(img) = (unsafe { d.device.create_image(&ici, None) }) else { return false };
        // SAFETY: valid image.
        let req = unsafe { d.device.get_image_memory_requirements(img) };
        let mt = self.memory_type(req.memory_type_bits, vk::MemoryPropertyFlags::DEVICE_LOCAL).or_else(|| self.memory_type(req.memory_type_bits, vk::MemoryPropertyFlags::empty()));
        let dev = d.device.clone();
        let mem = mt.and_then(|mt| {
            // SAFETY: valid allocate info.
            unsafe { dev.allocate_memory(&vk::MemoryAllocateInfo::default().allocation_size(req.size).memory_type_index(mt), None) }.ok()
        });
        // SAFETY: fresh image and memory; destroyed again when anything failed.
        unsafe {
            match mem {
                Some(mem) if dev.bind_image_memory(img, mem, 0).is_ok() => {
                    self.osc.tex = Some(Texture { img, mem, w, h, filled: false });
                    true
                }
                m => {
                    dev.destroy_image(img, None);
                    if let Some(m) = m {
                        dev.free_memory(m, None);
                    }
                    false
                }
            }
        }
    }

    fn osc_staging(&mut self, i: usize, bytes: usize) -> bool {
        if self.osc.up[i].as_ref().map(|s| s.size >= bytes).unwrap_or(false) {
            return true;
        }
        let Some(d) = self.dev() else { return false };
        let dev = d.device.clone();
        if let Some(s) = self.osc.up[i].take() {
            // SAFETY: this slot's last frame has retired; our objects (freeing unmaps).
            unsafe {
                dev.destroy_buffer(s.buf, None);
                dev.free_memory(s.mem, None);
            }
        }
        let size = bytes.max(256 * 1024).next_power_of_two();
        let bci = vk::BufferCreateInfo::default().size(size as u64).usage(vk::BufferUsageFlags::TRANSFER_SRC).sharing_mode(vk::SharingMode::EXCLUSIVE);
        // SAFETY: valid create info.
        let Ok(buf) = (unsafe { dev.create_buffer(&bci, None) }) else { return false };
        // SAFETY: valid buffer.
        let req = unsafe { dev.get_buffer_memory_requirements(buf) };
        let mt = self.memory_type(req.memory_type_bits, vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_COHERENT);
        let mem = mt.and_then(|mt| {
            // SAFETY: valid allocate info.
            unsafe { dev.allocate_memory(&vk::MemoryAllocateInfo::default().allocation_size(req.size).memory_type_index(mt), None) }.ok()
        });
        // SAFETY: fresh buffer and memory; mapped once for its lifetime.
        let ptr = mem.and_then(|m| unsafe {
            dev.bind_buffer_memory(buf, m, 0).ok()?;
            dev.map_memory(m, 0, vk::WHOLE_SIZE, vk::MemoryMapFlags::empty()).ok()
        });
        match (mem, ptr) {
            (Some(mem), Some(p)) => {
                self.osc.up[i] = Some(Staging { buf, mem, ptr: p as *mut u8, size });
                true
            }
            _ => {
                // SAFETY: never used.
                unsafe {
                    dev.destroy_buffer(buf, None);
                    if let Some(m) = mem {
                        dev.free_memory(m, None);
                    }
                }
                false
            }
        }
    }

    fn osc_upload(&mut self, cmd: vk::CommandBuffer, i: usize, p: &Picture, r: Rect, fresh: bool) {
        let Some(dev) = self.dev().map(|d| d.device.clone()) else { return };
        let (Some(t), Some(s)) = (self.osc.tex.as_mut(), self.osc.up[i].as_ref()) else { return };
        let (row, n) = (p.w as usize * 4, (r[2] - r[0]) as usize * 4);
        for (k, y) in (r[1]..r[3]).enumerate() {
            let o = y as usize * row + r[0] as usize * 4;
            // SAFETY: r is inside the picture; the buffer holds area(r) * 4 bytes (osc_staging).
            unsafe { std::ptr::copy_nonoverlapping(p.px.as_ptr().add(o), s.ptr.add(k * n), n) };
        }
        let b1 = vk::ImageMemoryBarrier::default().image(t.img).old_layout(if fresh { vk::ImageLayout::UNDEFINED } else { vk::ImageLayout::GENERAL })
            .new_layout(vk::ImageLayout::GENERAL).src_access_mask(vk::AccessFlags::empty()).dst_access_mask(vk::AccessFlags::TRANSFER_WRITE)
            .src_queue_family_index(vk::QUEUE_FAMILY_IGNORED).dst_queue_family_index(vk::QUEUE_FAMILY_IGNORED).subresource_range(full());
        let b2 = b1.old_layout(vk::ImageLayout::GENERAL).src_access_mask(vk::AccessFlags::TRANSFER_WRITE).dst_access_mask(vk::AccessFlags::SHADER_READ);
        let c = vk::BufferImageCopy::default().image_subresource(vk::ImageSubresourceLayers::default().aspect_mask(vk::ImageAspectFlags::COLOR).layer_count(1))
            .image_offset(vk::Offset3D { x: r[0], y: r[1], z: 0 })
            .image_extent(vk::Extent3D { width: (r[2] - r[0]) as u32, height: (r[3] - r[1]) as u32, depth: 1 });
        // SAFETY: recording outside a render pass; the earlier frame's reads (same queue) end before the copy.
        unsafe {
            dev.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::FRAGMENT_SHADER, vk::PipelineStageFlags::TRANSFER, vk::DependencyFlags::empty(), &[], &[], &[b1]);
            dev.cmd_copy_buffer_to_image(cmd, s.buf, t.img, vk::ImageLayout::GENERAL, &[c]);
            dev.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::TRANSFER, vk::PipelineStageFlags::FRAGMENT_SHADER, vk::DependencyFlags::empty(), &[], &[], &[b2]);
        }
        t.filled = true;
    }
}

/// A tile of the picture -> its place on a screen image of ew x eh, for a view at x,y on a vw x vh surface.
fn tile_blit(t: Rect, x: i32, y: i32, vw: i32, vh: i32, ew: i32, eh: i32) -> vk::ImageBlit {
    let sx = |v: i32| ((v as i64 * ew as i64 * 2 + vw as i64) / (vw as i64 * 2)) as i32;
    let sy = |v: i32| ((v as i64 * eh as i64 * 2 + vh as i64) / (vh as i64 * 2)) as i32;
    let sub = vk::ImageSubresourceLayers::default().aspect_mask(vk::ImageAspectFlags::COLOR).layer_count(1);
    vk::ImageBlit {
        src_subresource: sub,
        src_offsets: [vk::Offset3D { x: t[0], y: t[1], z: 0 }, vk::Offset3D { x: t[2], y: t[3], z: 1 }],
        dst_subresource: sub,
        dst_offsets: [vk::Offset3D { x: sx(x + t[0]), y: sy(y + t[1]), z: 0 }, vk::Offset3D { x: sx(x + t[2]), y: sy(y + t[3]), z: 1 }],
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn cells(w: i32, h: i32, on: &[(i32, i32)]) -> Vec<bool> {
        let cw = (w + CELL - 1) / CELL;
        let mut v = vec![false; (cw * ((h + CELL - 1) / CELL)) as usize];
        for (x, y) in on {
            v[(y * cw + x) as usize] = true;
        }
        v
    }

    #[test]
    fn tiles_join_touching_cells_and_clip_to_the_picture() {
        let t = make_tiles(&cells(200, 100, &[(0, 0), (1, 0), (1, 1), (6, 3)]), 200, 100);
        assert_eq!(t, vec![[0, 0, 64, 64], [192, 96, 200, 100]]);
    }

    #[test]
    fn overlapping_boxes_become_one() {
        // An L around a separate cell: their boxes overlap.
        let t = make_tiles(&cells(320, 320, &[(0, 0), (0, 1), (0, 2), (1, 2), (2, 2), (2, 0)]), 320, 320);
        assert_eq!(t, vec![[0, 0, 96, 96]]);
    }

    #[test]
    fn at_most_max_tiles_and_everything_stays_covered() {
        let on: Vec<(i32, i32)> = (0..20).map(|i| (i * 2, (i * 7) % 20)).collect();
        let t = make_tiles(&cells(1920, 1080, &on), 1920, 1080);
        assert!(t.len() <= MAX_TILES);
        for (x, y) in on {
            assert!(t.iter().any(|r| r[0] <= x * CELL && r[1] <= y * CELL && r[2] >= (x + 1) * CELL && r[3] >= (y + 1) * CELL));
        }
    }

    #[test]
    fn nothing_visible_means_no_tiles() {
        assert!(make_tiles(&cells(640, 480, &[]), 640, 480).is_empty());
    }

    #[test]
    fn a_tile_is_one_to_one_on_a_same_size_surface_and_scaled_on_another() {
        let b = tile_blit([64, 32, 128, 96], 0, 540, 1920, 1080, 1920, 1080);
        assert_eq!((b.dst_offsets[0].x, b.dst_offsets[0].y, b.dst_offsets[1].x, b.dst_offsets[1].y), (64, 572, 128, 636));
        let b = tile_blit([64, 32, 128, 96], 0, 0, 1920, 1080, 1280, 720);
        assert_eq!((b.dst_offsets[0].x, b.dst_offsets[0].y, b.dst_offsets[1].x, b.dst_offsets[1].y), (43, 21, 85, 64));
    }

    #[test]
    fn update_keeps_the_changed_part_and_frees_emptied_cells() {
        let (w, h) = (100, 80);
        let mut px = vec![0u8; w * h * 4];
        px[(40 * w + 70) * 4 + 3] = 255;
        // SAFETY: px is w x h, tightly packed.
        unsafe { update(px.as_ptr(), w * 4, w as i32, h as i32, [0, 0, 1, 1], [0, 0, 100, 80]) };
        {
            let g = PIC.lock().unwrap();
            let p = g.as_ref().unwrap();
            assert_eq!(p.dirty, Some([0, 0, 100, 80]), "a new size takes the whole picture");
            assert_eq!(p.tiles, vec![[64, 32, 96, 64]]);
        }
        PIC.lock().unwrap().as_mut().unwrap().dirty = None;
        px[(40 * w + 70) * 4 + 3] = 0;
        // SAFETY: as above.
        unsafe { update(px.as_ptr(), w * 4, w as i32, h as i32, [69, 39, 72, 42], [0, 0, 100, 80]) };
        let g = PIC.lock().unwrap();
        let p = g.as_ref().unwrap();
        assert_eq!(p.dirty, Some([69, 39, 72, 42]));
        assert!(p.tiles.is_empty());
    }
}
