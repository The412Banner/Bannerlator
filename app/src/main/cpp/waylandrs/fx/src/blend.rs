//! Alpha composition (port of blend_pass.c): one surface drawn source-over with premultiplied alpha
//! onto the scene (gamescope overlay / notification planes, shadowed popups) instead of a replacing
//! blit. Ported from DroidDeck b2eaf38, which took it from WinNative (maxjivi05,
//! feature/wayland-gamescope 69218fc; GPL-3.0).
//!
//! Classic's slot recycling ("never one this command buffer already refers to, nor one a frame that
//! may still be on the GPU used", E6-31) is the frame clock here: `begin_frame(frame, done)` replaces
//! `blendp_begin_frame` + `blendp_set_in_flight`.

use crate::gpu::{self, Clock, Destroy, FxDevice, FxError, Graveyard};
use crate::log::fx_log;
use crate::push::{bytes_of, PcBlend};
use crate::shaders as spv;
use ash::vk;
use std::sync::Arc;

/// Render pass + pipeline per target format (screen swapchain, scene image, HDR mixed image, ...).
const NFMT: usize = 4;
/// Source views (descriptor sets) and target framebuffers kept at once (Classic NSRC / NDST).
const NSRC: usize = 32;
const NDST: usize = 12;

/// One surface over `dst`.
#[derive(Clone, Copy, Debug)]
pub struct BlendDraw {
    /// Created with SAMPLED usage; in GENERAL (`src_general`, shm) or TRANSFER_SRC_OPTIMAL (dma-buf),
    /// and left there.
    pub src: vk::Image,
    pub src_format: vk::Format,
    pub src_width: i32,
    pub src_height: i32,
    pub src_general: bool,
    /// In TRANSFER_DST_OPTIMAL before and after.
    pub dst: vk::Image,
    pub dst_format: vk::Format,
    pub dst_width: i32,
    pub dst_height: i32,
    /// The draw as the blit path maps it (dst rect clipped here; NDC from the unclipped corners).
    pub blit: vk::ImageBlit,
}

/// Classic blendp_draw's geometry: the clipped render area (None = nothing to draw) and the push
/// block (dst in NDC from the UNCLIPPED corners, src in UV).
pub(crate) fn blend_geometry(d: &BlendDraw) -> Option<(vk::Rect2D, PcBlend)> {
    let o = &d.blit.dst_offsets;
    let s = &d.blit.src_offsets;
    let x0 = o[0].x.min(o[1].x).max(0);
    let x1 = o[0].x.max(o[1].x).min(d.dst_width);
    let y0 = o[0].y.min(o[1].y).max(0);
    let y1 = o[0].y.max(o[1].y).min(d.dst_height);
    if x1 <= x0 || y1 <= y0 {
        return None;
    }
    let (dw, dh) = (d.dst_width as f32, d.dst_height as f32);
    let (sw, sh) = (d.src_width as f32, d.src_height as f32);
    let pc = PcBlend {
        dst: [
            2.0 * o[0].x as f32 / dw - 1.0,
            2.0 * o[0].y as f32 / dh - 1.0,
            2.0 * o[1].x as f32 / dw - 1.0,
            2.0 * o[1].y as f32 / dh - 1.0,
        ],
        src: [s[0].x as f32 / sw, s[0].y as f32 / sh, s[1].x as f32 / sw, s[1].y as f32 / sh],
    };
    let area = vk::Rect2D {
        offset: vk::Offset2D { x: x0, y: y0 },
        extent: vk::Extent2D { width: (x1 - x0) as u32, height: (y1 - y0) as u32 },
    };
    Some((area, pc))
}

struct Objects {
    sampler: vk::Sampler,
    dsl: vk::DescriptorSetLayout,
    pl: vk::PipelineLayout,
    pool: vk::DescriptorPool,
    vert: vk::ShaderModule,
    frag: vk::ShaderModule,
    /// (format, render pass, pipeline), made on first use per format.
    out: Vec<(vk::Format, vk::RenderPass, vk::Pipeline)>,
}

impl Objects {
    fn destroy(&self, dev: &ash::Device) {
        // SAFETY: handles of this device (null = ignored); GPU idle on them (teardown contract).
        unsafe {
            for (_, rp, pipe) in &self.out {
                dev.destroy_pipeline(*pipe, None);
                dev.destroy_render_pass(*rp, None);
            }
            dev.destroy_shader_module(self.vert, None);
            dev.destroy_shader_module(self.frag, None);
            dev.destroy_descriptor_pool(self.pool, None);
            dev.destroy_pipeline_layout(self.pl, None);
            dev.destroy_descriptor_set_layout(self.dsl, None);
            dev.destroy_sampler(self.sampler, None);
        }
    }
}

fn build(fxd: &FxDevice) -> Result<Objects, FxError> {
    let dev = &fxd.device;
    let mut o = Objects {
        sampler: vk::Sampler::null(),
        dsl: vk::DescriptorSetLayout::null(),
        pl: vk::PipelineLayout::null(),
        pool: vk::DescriptorPool::null(),
        vert: vk::ShaderModule::null(),
        frag: vk::ShaderModule::null(),
        out: Vec::new(),
    };
    let r = (|| -> Result<(), FxError> {
        o.sampler = gpu::sampler(dev, vk::Filter::LINEAR)?;
        o.dsl = gpu::cis_layout(dev)?;
        o.pl = gpu::pipeline_layout(dev, &[o.dsl], vk::ShaderStageFlags::VERTEX, std::mem::size_of::<PcBlend>() as u32)?;
        o.pool = gpu::descriptor_pool(dev, vk::DescriptorType::COMBINED_IMAGE_SAMPLER, NSRC as u32, true)?;
        o.vert = gpu::shader(dev, &spv::BLEND_VERT)?;
        o.frag = gpu::shader(dev, &spv::BLEND_FRAG)?;
        Ok(())
    })();
    match r {
        Ok(()) => Ok(o),
        Err(e) => {
            o.destroy(dev);
            Err(e)
        }
    }
}

/// The target keeps what the blits put there (LOAD) and stays TRANSFER_DST_OPTIMAL, so blits and
/// blend passes interleave on one target (E6-33).
fn make_out(dev: &ash::Device, o: &Objects, fmt: vk::Format) -> Result<(vk::RenderPass, vk::Pipeline), FxError> {
    let rp = gpu::render_pass(
        dev,
        fmt,
        vk::AttachmentLoadOp::LOAD,
        vk::ImageLayout::TRANSFER_DST_OPTIMAL,
        vk::ImageLayout::TRANSFER_DST_OPTIMAL,
        &gpu::RpDeps {
            ext_stages_in: vk::PipelineStageFlags::TRANSFER | vk::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT,
            ext_access_in: vk::AccessFlags::TRANSFER_WRITE | vk::AccessFlags::COLOR_ATTACHMENT_WRITE,
            ext_stages_out: vk::PipelineStageFlags::TRANSFER | vk::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT,
            ext_access_out: vk::AccessFlags::TRANSFER_READ
                | vk::AccessFlags::TRANSFER_WRITE
                | vk::AccessFlags::COLOR_ATTACHMENT_READ
                | vk::AccessFlags::COLOR_ATTACHMENT_WRITE,
            read_attachment: true,
        },
    )?;
    // Premultiplied source-over; the target's alpha is left alone: the screen is opaque (E6-29/30).
    let ba = vk::PipelineColorBlendAttachmentState {
        blend_enable: vk::TRUE,
        src_color_blend_factor: vk::BlendFactor::ONE,
        dst_color_blend_factor: vk::BlendFactor::ONE_MINUS_SRC_ALPHA,
        color_blend_op: vk::BlendOp::ADD,
        src_alpha_blend_factor: vk::BlendFactor::ONE,
        dst_alpha_blend_factor: vk::BlendFactor::ONE_MINUS_SRC_ALPHA,
        alpha_blend_op: vk::BlendOp::ADD,
        color_write_mask: vk::ColorComponentFlags::R | vk::ColorComponentFlags::G | vk::ColorComponentFlags::B,
    };
    match gpu::quad_pipeline(dev, o.vert, o.frag, o.pl, rp, Some(ba)) {
        Ok(p) => Ok((rp, p)),
        Err(e) => {
            // SAFETY: never used.
            unsafe { dev.destroy_render_pass(rp, None) };
            Err(e)
        }
    }
}

#[derive(Clone, Copy)]
struct Src {
    img: vk::Image,
    fmt: vk::Format,
    layout: vk::ImageLayout,
    view: vk::ImageView,
    ds: vk::DescriptorSet,
    last_use: u64,
}

#[derive(Clone, Copy)]
struct Dst {
    img: vk::Image,
    fmt: vk::Format,
    w: i32,
    h: i32,
    view: vk::ImageView,
    fb: vk::Framebuffer,
    last_use: u64,
}

fn src_destroyer(s: Src, pool: Option<vk::DescriptorPool>) -> Destroy {
    Box::new(move |dev: &ash::Device| {
        // SAFETY: no pending use (graveyard / teardown contract).
        unsafe {
            if let Some(pool) = pool {
                let _ = dev.free_descriptor_sets(pool, &[s.ds]);
            }
            dev.destroy_image_view(s.view, None);
        }
    })
}

fn dst_destroyer(d: Dst) -> Destroy {
    Box::new(move |dev: &ash::Device| {
        // SAFETY: no pending use (graveyard / teardown contract).
        unsafe {
            dev.destroy_framebuffer(d.fb, None);
            dev.destroy_image_view(d.view, None);
        }
    })
}

/// Classic OLDEST(): a free slot (len < cap) is taken by the caller; else the least recently used
/// entry the GPU is done with; None = every entry is in flight.
fn recycle<T>(v: &[T], last_use: impl Fn(&T) -> u64, clock: &Clock) -> Option<usize> {
    v.iter().enumerate().filter(|(_, e)| clock.idle(last_use(e))).min_by_key(|(_, e)| last_use(e)).map(|(i, _)| i)
}

/// The alpha-composition pass on one device.
pub struct BlendPass {
    fxd: Arc<FxDevice>,
    /// 0 = not built, 1 = ok, -1 = unavailable (said once).
    ready: i32,
    objects: Option<Objects>,
    src: Vec<Src>,
    dst: Vec<Dst>,
    clock: Clock,
    graveyard: Graveyard,
}

impl BlendPass {
    /// Builds nothing yet (Classic `blendp_bind_device`).
    pub fn new(fxd: Arc<FxDevice>) -> Self {
        BlendPass { fxd, ready: 0, objects: None, src: Vec::new(), dst: Vec::new(), clock: Clock::new(), graveyard: Graveyard::new() }
    }

    pub fn begin_frame(&mut self, frame: u64, gpu_done_through: u64) {
        self.clock.begin(frame, gpu_done_through);
        self.graveyard.collect(&self.fxd.device, &self.clock);
    }

    /// A source or target image is about to be destroyed: drop what is cached for it.
    pub fn forget_image(&mut self, img: vk::Image) {
        if img == vk::Image::null() {
            return;
        }
        let pool = self.objects.as_ref().map(|o| o.pool);
        let dev = &self.fxd.device;
        for s in std::mem::take(&mut self.src) {
            if s.img == img {
                self.graveyard.retire(dev, &self.clock, s.last_use, src_destroyer(s, pool));
            } else {
                self.src.push(s);
            }
        }
        for d in std::mem::take(&mut self.dst) {
            if d.img == img {
                self.graveyard.retire(dev, &self.clock, d.last_use, dst_destroyer(d));
            } else {
                self.dst.push(d);
            }
        }
    }

    fn objects_ensure(&mut self) -> Result<(), FxError> {
        match self.ready {
            1 => return Ok(()),
            -1 => return Err(FxError::Unavailable),
            _ => {}
        }
        match build(&self.fxd) {
            Ok(o) => {
                self.objects = Some(o);
                self.ready = 1;
                fx_log(
                    "gpu",
                    &format!(
                        "alpha composition ready on {}: translucent surfaces are blended over what is under them",
                        self.fxd.gpu_name()
                    ),
                );
                Ok(())
            }
            Err(_) => {
                self.ready = -1;
                fx_log(
                    "error",
                    "gpu: the alpha composition pass could not be built on this driver; translucent surfaces are drawn opaque this session",
                );
                Err(FxError::Unavailable)
            }
        }
    }

    fn out_slot(&mut self, fmt: vk::Format) -> Result<(vk::RenderPass, vk::Pipeline), FxError> {
        let Some(o) = self.objects.as_mut() else { return Err(FxError::Unavailable) };
        if let Some((_, rp, p)) = o.out.iter().find(|(f, _, _)| *f == fmt) {
            return Ok((*rp, *p));
        }
        if o.out.len() >= NFMT {
            return Err(FxError::NoSlot);
        }
        let (rp, p) = make_out(&self.fxd.device, o, fmt)?;
        o.out.push((fmt, rp, p));
        Ok((rp, p))
    }

    fn src_ensure(&mut self, img: vk::Image, fmt: vk::Format, layout: vk::ImageLayout) -> Result<vk::DescriptorSet, FxError> {
        let frame = self.clock.frame;
        // Classic keyed by handle only; the view format and the sampled layout are part of the key
        // here so one image is never sampled through a descriptor made for another layout.
        if let Some(s) = self.src.iter_mut().find(|s| s.img == img && s.fmt == fmt && s.layout == layout) {
            s.last_use = frame;
            return Ok(s.ds);
        }
        let Some(o) = self.objects.as_ref() else { return Err(FxError::Unavailable) };
        let dev = &self.fxd.device;
        if self.src.len() >= NSRC {
            let i = recycle(&self.src, |s| s.last_use, &self.clock).ok_or(FxError::NoSlot)?;
            let s = self.src.swap_remove(i);
            self.graveyard.retire(dev, &self.clock, s.last_use, src_destroyer(s, Some(o.pool)));
        }
        let view = gpu::make_view(dev, img, fmt)?;
        let ds = match gpu::image_set(dev, o.pool, o.dsl, o.sampler, view, layout) {
            Ok(ds) => ds,
            Err(e) => {
                // SAFETY: never used.
                unsafe { dev.destroy_image_view(view, None) };
                return Err(e);
            }
        };
        self.src.push(Src { img, fmt, layout, view, ds, last_use: frame });
        Ok(ds)
    }

    fn dst_ensure(&mut self, img: vk::Image, fmt: vk::Format, w: i32, h: i32, rp: vk::RenderPass) -> Result<vk::Framebuffer, FxError> {
        let frame = self.clock.frame;
        let dev = &self.fxd.device;
        if let Some(i) = self.dst.iter().position(|d| d.img == img) {
            let d = self.dst[i];
            if d.fmt == fmt && d.w == w && d.h == h {
                self.dst[i].last_use = frame;
                return Ok(d.fb);
            }
            // Same image, other size/format, already used by this frame: refuse (caller blits, E6-32).
            // Used by an earlier frame still in flight: replaced, the old framebuffer retired.
            if d.last_use == frame {
                return Err(FxError::NoSlot);
            }
            self.dst.swap_remove(i);
            self.graveyard.retire(dev, &self.clock, d.last_use, dst_destroyer(d));
        } else if self.dst.len() >= NDST {
            let i = recycle(&self.dst, |d| d.last_use, &self.clock).ok_or(FxError::NoSlot)?;
            let d = self.dst.swap_remove(i);
            self.graveyard.retire(dev, &self.clock, d.last_use, dst_destroyer(d));
        }
        let view = gpu::make_view(dev, img, fmt)?;
        let fb = match gpu::framebuffer(dev, rp, view, w as u32, h as u32) {
            Ok(fb) => fb,
            Err(e) => {
                // SAFETY: never used.
                unsafe { dev.destroy_image_view(view, None) };
                return Err(e);
            }
        };
        self.dst.push(Dst { img, fmt, w, h, view, fb, last_use: frame });
        Ok(fb)
    }

    /// Classic `blendp_draw`. Ok(()) = recorded or nothing to draw (empty clip); Err = nothing
    /// recorded, the caller blits opaque.
    pub fn draw(&mut self, cmd: vk::CommandBuffer, d: &BlendDraw) -> Result<(), FxError> {
        if d.src == vk::Image::null()
            || d.dst == vk::Image::null()
            || d.src_width <= 0
            || d.src_height <= 0
            || d.dst_width <= 0
            || d.dst_height <= 0
        {
            return Err(FxError::InvalidArgs);
        }
        self.objects_ensure()?;
        let (rp, pipe) = self.out_slot(d.dst_format)?;
        let sampled = if d.src_general { vk::ImageLayout::GENERAL } else { vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL };
        let ds = self.src_ensure(d.src, d.src_format, sampled)?;
        let fb = self.dst_ensure(d.dst, d.dst_format, d.dst_width, d.dst_height, rp)?;
        let Some((area, pc)) = blend_geometry(d) else { return Ok(()) };
        let Some(pl) = self.objects.as_ref().map(|o| o.pl) else { return Err(FxError::Unavailable) };
        let dev = &self.fxd.device;
        if !d.src_general {
            src_layout(dev, cmd, d.src, vk::ImageLayout::TRANSFER_SRC_OPTIMAL, sampled);
        }
        let rpi = vk::RenderPassBeginInfo::default().render_pass(rp).framebuffer(fb).render_area(area);
        let vp = vk::Viewport { x: 0.0, y: 0.0, width: d.dst_width as f32, height: d.dst_height as f32, min_depth: 0.0, max_depth: 1.0 };
        // SAFETY: `cmd` recording outside a render pass; rp/fb/pipe/layout/set are live and compatible.
        unsafe {
            dev.cmd_begin_render_pass(cmd, &rpi, vk::SubpassContents::INLINE);
            dev.cmd_set_viewport(cmd, 0, &[vp]);
            dev.cmd_set_scissor(cmd, 0, &[area]);
            dev.cmd_bind_pipeline(cmd, vk::PipelineBindPoint::GRAPHICS, pipe);
            dev.cmd_bind_descriptor_sets(cmd, vk::PipelineBindPoint::GRAPHICS, pl, 0, &[ds], &[]);
            dev.cmd_push_constants(cmd, pl, vk::ShaderStageFlags::VERTEX, 0, bytes_of(&pc));
            dev.cmd_draw(cmd, 4, 1, 0, 0);
            dev.cmd_end_render_pass(cmd);
        }
        if !d.src_general {
            src_layout(dev, cmd, d.src, sampled, vk::ImageLayout::TRANSFER_SRC_OPTIMAL);
        }
        Ok(())
    }
}

/// Classic src_layout(): TRANSFER_SRC <-> SHADER_READ_ONLY around the pass (dma-buf sources).
fn src_layout(dev: &ash::Device, cmd: vk::CommandBuffer, img: vk::Image, from: vk::ImageLayout, to: vk::ImageLayout) {
    let sampling = to == vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL;
    let (sa, da) = if sampling {
        (vk::AccessFlags::TRANSFER_READ, vk::AccessFlags::SHADER_READ)
    } else {
        (vk::AccessFlags::SHADER_READ, vk::AccessFlags::TRANSFER_READ)
    };
    let (ss, ds) = if sampling {
        (vk::PipelineStageFlags::TRANSFER, vk::PipelineStageFlags::FRAGMENT_SHADER)
    } else {
        (vk::PipelineStageFlags::FRAGMENT_SHADER, vk::PipelineStageFlags::TRANSFER)
    };
    gpu::barrier(dev, cmd, img, from, to, ss, sa, ds, da);
}

impl Drop for BlendPass {
    /// Teardown: the GPU must be idle on this pass's work.
    fn drop(&mut self) {
        let dev = &self.fxd.device;
        self.graveyard.destroy_all(dev);
        for s in &self.src {
            src_destroyer(*s, None)(dev);
        }
        for d in &self.dst {
            dst_destroyer(*d)(dev);
        }
        if let Some(o) = &self.objects {
            o.destroy(dev);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn draw(d0: (i32, i32), d1: (i32, i32), s1: (i32, i32)) -> BlendDraw {
        BlendDraw {
            src: vk::Image::null(),
            src_format: vk::Format::R8G8B8A8_UNORM,
            src_width: 200,
            src_height: 100,
            src_general: true,
            dst: vk::Image::null(),
            dst_format: vk::Format::R8G8B8A8_UNORM,
            dst_width: 1000,
            dst_height: 500,
            blit: vk::ImageBlit {
                src_subresource: gpu::COLOR_LAYERS,
                src_offsets: [vk::Offset3D { x: 0, y: 0, z: 0 }, vk::Offset3D { x: s1.0, y: s1.1, z: 1 }],
                dst_subresource: gpu::COLOR_LAYERS,
                dst_offsets: [vk::Offset3D { x: d0.0, y: d0.1, z: 0 }, vk::Offset3D { x: d1.0, y: d1.1, z: 1 }],
            },
        }
    }

    #[test]
    fn geometry_full_inside() {
        let (area, pc) = blend_geometry(&draw((100, 50), (300, 150), (200, 100))).unwrap_or_else(|| panic!("drawn"));
        assert_eq!((area.offset.x, area.offset.y, area.extent.width, area.extent.height), (100, 50, 200, 100));
        assert_eq!(pc.dst, [2.0 * 100.0 / 1000.0 - 1.0, 2.0 * 50.0 / 500.0 - 1.0, 2.0 * 300.0 / 1000.0 - 1.0, 2.0 * 150.0 / 500.0 - 1.0]);
        assert_eq!(pc.src, [0.0, 0.0, 1.0, 1.0]);
    }

    #[test]
    fn geometry_clips_area_but_not_ndc() {
        let (area, pc) = blend_geometry(&draw((-50, 400), (150, 600), (100, 50))).unwrap_or_else(|| panic!("drawn"));
        assert_eq!((area.offset.x, area.offset.y, area.extent.width, area.extent.height), (0, 400, 150, 100));
        assert_eq!(pc.dst[0], 2.0 * -50.0 / 1000.0 - 1.0, "NDC from the unclipped corner");
        assert_eq!(pc.dst[3], 2.0 * 600.0 / 500.0 - 1.0);
        assert_eq!(pc.src, [0.0, 0.0, 0.5, 0.5]);
    }

    #[test]
    fn geometry_reversed_and_empty() {
        let (area, _) = blend_geometry(&draw((300, 150), (100, 50), (200, 100))).unwrap_or_else(|| panic!("drawn"));
        assert_eq!((area.offset.x, area.extent.width), (100, 200));
        assert!(blend_geometry(&draw((1000, 0), (1200, 100), (200, 100))).is_none(), "fully right of the target");
        assert!(blend_geometry(&draw((10, 10), (10, 90), (200, 100))).is_none(), "zero width");
    }
}
