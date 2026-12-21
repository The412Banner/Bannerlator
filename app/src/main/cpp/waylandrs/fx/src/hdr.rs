//! HDR composition: the encode pass over the mixed scene (port of hdr_compose.c + hdr_encode.frag
//! bytes). Every draw is blitted 1:1 into a 10-bit "mixed" image by the caller (each pixel still in
//! its own encoding; a UNORM->UNORM blit is value-preserving, E6-26), then `encode()` runs
//! hdr_encode.frag over it into ONE encoding:
//!   `HdrMode::Pq`  - PQ BT.2020 (SDR pixels placed at the SDR reference white);
//!   `HdrMode::Sdr` - sRGB BT.709 with the HDR pixels tone-mapped.
//! Which encoding a pixel is in comes from the draws' rectangles (the topmost draw decides).
//!
//! Classic kept one mixed-view entry and a 3-entry round-robin output cache with no in-flight tracking
//! (E6-28, safe only with waited frames). Here both caches are tagged with the frame clock and only
//! recycled once the GPU is done with them; the render passes are Classic's (they already wait for
//! FRAGMENT|TRANSFER|COMPUTE users).

use crate::gpu::{self, Clock, Destroy, FxDevice, FxError, Graveyard};
use crate::log::fx_log;
use crate::push::{bytes_of, PcEncode, FULL_NDC};
use crate::shaders as spv;
use ash::vk;
use std::sync::Arc;

/// Rectangles the encode pass takes (128-byte push block, E6-23).
pub const HDRC_MAX_RECTS: usize = 6;
/// The mixed image's format (and the HDR layer picture's).
pub const MIXED_FORMAT: vk::Format = vk::Format::A2B10G10R10_UNORM_PACK32;

/// Output formats with a render pass + pipeline, all built at once (E6-22): the HDR picture (10-bit),
/// frame generation's 8-bit scene, the FP16 scene for FG on an HDR10 swapchain.
const OUT_FORMATS: [vk::Format; 3] =
    [vk::Format::A2B10G10R10_UNORM_PACK32, vk::Format::R8G8B8A8_UNORM, vk::Format::R16G16B16A16_SFLOAT];
/// Mixed-image views (descriptor sets) and output framebuffers kept at once.
const SRC_CACHE: usize = 4;
const DST_CACHE: usize = 8;

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum HdrMode {
    /// PQ BT.2020 out (HDR layer / HDR10 swapchain).
    #[default]
    Pq = 0,
    /// sRGB BT.709 out, HDR pixels tone-mapped (a present that cannot carry HDR).
    Sdr = 1,
}

/// Classic `struct hdrc_params`.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct HdrParams {
    pub mode: HdrMode,
    /// SDR reference white inside the HDR picture (<= 0 -> 203).
    pub sdr_white_nits: f32,
    /// HDR content peak for the tone-map (max CLL / mastering max; <= 0 -> 1000).
    pub peak_nits: f32,
    /// Rects used, top draw first (0..=6).
    pub count: usize,
    /// Bit i: `rects[i]` is an HDR draw.
    pub hdr_mask: u32,
    /// Scene pixels x0, y0, x1, y1.
    pub rects: [[f32; 4]; HDRC_MAX_RECTS],
}

/// One draw of the scene for [`HdrParams::from_stack`]: its rectangle as the 1:1 scene blit maps it
/// (`blit.dstOffsets[0].x, [0].y, [1].x, [1].y`) and whether its surface is HDR.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct HdrDraw {
    pub rect: [f32; 4],
    pub is_hdr: bool,
}

impl HdrParams {
    pub fn new(mode: HdrMode, sdr_white_nits: f32, peak_nits: f32) -> Self {
        HdrParams { mode, sdr_white_nits, peak_nits, count: 0, hdr_mask: 0, rects: [[0.0; 4]; HDRC_MAX_RECTS] }
    }

    /// vk_present.c compose_hdr (:1474-1497): `draws` in DRAW order (bottom first, only draws that map
    /// onto the scene). The lowest HDR draw bounds the list: rects go from the top draw down to it, at
    /// most 6, bit set for HDR ones; everything under it is SDR. Returns (params, truncated) where
    /// truncated = some draws at or above the lowest HDR one did not fit.
    pub fn from_stack(mode: HdrMode, sdr_white_nits: f32, peak_nits: f32, draws: &[HdrDraw]) -> (Self, bool) {
        let mut p = HdrParams::new(mode, sdr_white_nits, peak_nits);
        let Some(lowest) = draws.iter().position(|d| d.is_hdr) else { return (p, false) };
        let mut truncated = false;
        for (i, d) in draws.iter().enumerate().rev() {
            if i < lowest {
                break;
            }
            if p.count >= HDRC_MAX_RECTS {
                truncated = true;
                break;
            }
            p.rects[p.count] = d.rect;
            if d.is_hdr {
                p.hdr_mask |= 1 << p.count;
            }
            p.count += 1;
        }
        (p, truncated)
    }

    /// The 128-byte push block (hdr_compose.c:274-283).
    pub(crate) fn push(&self) -> PcEncode {
        let count = self.count.min(HDRC_MAX_RECTS);
        let mask = self.hdr_mask & ((1u32 << HDRC_MAX_RECTS) - 1);
        let mut pc = PcEncode { ndc: FULL_NDC, ..Default::default() };
        pc.params = [
            if self.sdr_white_nits > 0.0 { self.sdr_white_nits } else { 203.0 },
            if self.peak_nits > 0.0 { self.peak_nits } else { 1000.0 },
            if self.mode == HdrMode::Sdr { 1.0 } else { 0.0 },
            count as f32 + 16.0 * mask as f32,
        ];
        pc.rects[..count].copy_from_slice(&self.rects[..count]);
        pc
    }
}

struct Objects {
    sampler: vk::Sampler,
    dsl: vk::DescriptorSetLayout,
    pl: vk::PipelineLayout,
    pool: vk::DescriptorPool,
    vert: vk::ShaderModule,
    frag: vk::ShaderModule,
    rp: [vk::RenderPass; 3],
    pipe: [vk::Pipeline; 3],
}

impl Objects {
    fn destroy(&self, dev: &ash::Device) {
        // SAFETY: handles of this device (null = ignored); GPU idle on them (teardown contract).
        unsafe {
            for i in 0..OUT_FORMATS.len() {
                dev.destroy_pipeline(self.pipe[i], None);
                dev.destroy_render_pass(self.rp[i], None);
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
        rp: [vk::RenderPass::null(); 3],
        pipe: [vk::Pipeline::null(); 3],
    };
    let r = (|| -> Result<(), FxError> {
        o.sampler = gpu::sampler(dev, vk::Filter::NEAREST)?;
        o.dsl = gpu::cis_layout(dev)?;
        o.pl = gpu::pipeline_layout(
            dev,
            &[o.dsl],
            vk::ShaderStageFlags::VERTEX | vk::ShaderStageFlags::FRAGMENT,
            std::mem::size_of::<PcEncode>() as u32,
        )?;
        o.pool = gpu::descriptor_pool(dev, vk::DescriptorType::COMBINED_IMAGE_SAMPLER, SRC_CACHE as u32, true)?;
        o.vert = gpu::shader(dev, &spv::UPSCALE_VERT)?;
        o.frag = gpu::shader(dev, &spv::HDR_ENCODE_FRAG)?;
        // Written whole (DONT_CARE), left TRANSFER_DST_OPTIMAL for the chain / copies after it; ordered
        // after whoever read or wrote the target last and before whoever uses it next.
        let users = vk::PipelineStageFlags::FRAGMENT_SHADER | vk::PipelineStageFlags::TRANSFER | vk::PipelineStageFlags::COMPUTE_SHADER;
        let access = vk::AccessFlags::SHADER_READ | vk::AccessFlags::TRANSFER_READ | vk::AccessFlags::TRANSFER_WRITE;
        let deps = gpu::RpDeps {
            ext_stages_in: users,
            ext_access_in: access,
            ext_stages_out: users,
            ext_access_out: access,
            read_attachment: false,
        };
        for (i, fmt) in OUT_FORMATS.iter().enumerate() {
            o.rp[i] = gpu::render_pass(
                dev,
                *fmt,
                vk::AttachmentLoadOp::DONT_CARE,
                vk::ImageLayout::UNDEFINED,
                vk::ImageLayout::TRANSFER_DST_OPTIMAL,
                &deps,
            )?;
            o.pipe[i] = gpu::quad_pipeline(dev, o.vert, o.frag, o.pl, o.rp[i], None)?;
        }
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

#[derive(Clone, Copy)]
struct Src {
    img: vk::Image,
    w: i32,
    h: i32,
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

/// The least recently used entry no pending frame refers to.
fn lru_idle<T>(v: &[T], last_use: impl Fn(&T) -> u64, clock: &Clock) -> Option<usize> {
    v.iter().enumerate().filter(|(_, e)| clock.idle(last_use(e))).min_by_key(|(_, e)| last_use(e)).map(|(i, _)| i)
}

/// The HDR composition pass on one device.
pub struct HdrCompose {
    fxd: Arc<FxDevice>,
    /// 0 = not built, 1 = ok, -1 = unavailable (said once).
    ready: i32,
    objects: Option<Objects>,
    src: Vec<Src>,
    dst: Vec<Dst>,
    truncated_said: bool,
    clock: Clock,
    graveyard: Graveyard,
}

impl HdrCompose {
    /// Builds nothing yet (Classic `hdrc_bind_device`).
    pub fn new(fxd: Arc<FxDevice>) -> Self {
        HdrCompose {
            fxd,
            ready: 0,
            objects: None,
            src: Vec::new(),
            dst: Vec::new(),
            truncated_said: false,
            clock: Clock::new(),
            graveyard: Graveyard::new(),
        }
    }

    pub fn begin_frame(&mut self, frame: u64, gpu_done_through: u64) {
        self.clock.begin(frame, gpu_done_through);
        self.graveyard.collect(&self.fxd.device, &self.clock);
    }

    /// `img` (a mixed or output image) is about to be destroyed: drop its view / set / framebuffer so a
    /// later image reusing the handle value is never drawn through them (E6-21).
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

    /// [`HdrParams::from_stack`] + Classic's once-per-session truncation line.
    pub fn params_from_stack(&mut self, mode: HdrMode, sdr_white_nits: f32, peak_nits: f32, draws: &[HdrDraw]) -> HdrParams {
        let (p, truncated) = HdrParams::from_stack(mode, sdr_white_nits, peak_nits, draws);
        if truncated && !self.truncated_said {
            self.truncated_said = true;
            fx_log(
                "color",
                &format!(
                    "HDR composition: more than {HDRC_MAX_RECTS} windows are stacked over the HDR game - the lowest ones are treated as SDR"
                ),
            );
        }
        p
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
                    "color",
                    &format!(
                        "HDR composition ready on {}: scenes that mix HDR and SDR content are put into one encoding (PQ BT.2020, or tone-mapped sRGB) instead of being shown washed out",
                        self.fxd.gpu_name()
                    ),
                );
                Ok(())
            }
            Err(_) => {
                self.ready = -1;
                fx_log(
                    "error",
                    "color: the HDR composition pass could not be built on this driver; HDR scenes that cannot stay on the game's own layer are shown the old way (washed out) this session",
                );
                Err(FxError::Unavailable)
            }
        }
    }

    fn src_ensure(&mut self, img: vk::Image, w: i32, h: i32) -> Result<vk::DescriptorSet, FxError> {
        let frame = self.clock.frame;
        if let Some(s) = self.src.iter_mut().find(|s| s.img == img && s.w == w && s.h == h) {
            s.last_use = frame;
            return Ok(s.ds);
        }
        let Some(o) = self.objects.as_ref() else { return Err(FxError::Unavailable) };
        let dev = &self.fxd.device;
        if self.src.len() >= SRC_CACHE {
            let i = lru_idle(&self.src, |s| s.last_use, &self.clock).ok_or(FxError::NoSlot)?;
            let s = self.src.swap_remove(i);
            self.graveyard.retire(dev, &self.clock, s.last_use, src_destroyer(s, Some(o.pool)));
        }
        let view = gpu::make_view(dev, img, MIXED_FORMAT)?;
        let ds = match gpu::image_set(dev, o.pool, o.dsl, o.sampler, view, vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL) {
            Ok(ds) => ds,
            Err(e) => {
                // SAFETY: never used.
                unsafe { dev.destroy_image_view(view, None) };
                return Err(e);
            }
        };
        self.src.push(Src { img, w, h, view, ds, last_use: frame });
        Ok(ds)
    }

    fn dst_ensure(&mut self, img: vk::Image, fmt: vk::Format, w: i32, h: i32, rp: vk::RenderPass) -> Result<vk::Framebuffer, FxError> {
        let frame = self.clock.frame;
        if let Some(d) = self.dst.iter_mut().find(|d| d.img == img && d.fmt == fmt && d.w == w && d.h == h) {
            d.last_use = frame;
            return Ok(d.fb);
        }
        let dev = &self.fxd.device;
        if self.dst.len() >= DST_CACHE {
            let i = lru_idle(&self.dst, |d| d.last_use, &self.clock).ok_or(FxError::NoSlot)?;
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

    /// Classic `hdrc_encode`: `mixed` (w x h, MIXED_FORMAT, TRANSFER_DST_OPTIMAL after the composite
    /// blits) -> `out` (w x h, `out_fmt` one of A2B10G10R10 / R8G8B8A8 / R16G16B16A16_SFLOAT, created
    /// with COLOR_ATTACHMENT + SAMPLED usage), left in TRANSFER_DST_OPTIMAL. `mixed` ends in
    /// SHADER_READ_ONLY_OPTIMAL. Err = nothing recorded (mixed untouched).
    #[allow(clippy::too_many_arguments)]
    pub fn encode(
        &mut self,
        cmd: vk::CommandBuffer,
        mixed: vk::Image,
        out: vk::Image,
        out_fmt: vk::Format,
        w: i32,
        h: i32,
        p: &HdrParams,
    ) -> Result<(), FxError> {
        if mixed == vk::Image::null() || out == vk::Image::null() || w <= 0 || h <= 0 {
            return Err(FxError::InvalidArgs);
        }
        self.objects_ensure()?;
        let slot = OUT_FORMATS.iter().position(|f| *f == out_fmt).ok_or(FxError::InvalidArgs)?;
        let ds = self.src_ensure(mixed, w, h)?;
        let (rp, pipe, pl) = match self.objects.as_ref() {
            Some(o) => (o.rp[slot], o.pipe[slot], o.pl),
            None => return Err(FxError::Unavailable),
        };
        let fb = self.dst_ensure(out, out_fmt, w, h, rp)?;
        let dev = &self.fxd.device;
        // The composite blits wrote the mixed image; the pass samples it.
        gpu::barrier(
            dev,
            cmd,
            mixed,
            vk::ImageLayout::TRANSFER_DST_OPTIMAL,
            vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL,
            vk::PipelineStageFlags::TRANSFER,
            vk::AccessFlags::TRANSFER_WRITE,
            vk::PipelineStageFlags::FRAGMENT_SHADER,
            vk::AccessFlags::SHADER_READ,
        );
        let pc = p.push();
        gpu::begin_full_pass(dev, cmd, rp, fb, w as u32, h as u32);
        // SAFETY: inside the render pass begun above; pipeline, layout and set are live and compatible.
        unsafe {
            dev.cmd_bind_pipeline(cmd, vk::PipelineBindPoint::GRAPHICS, pipe);
            dev.cmd_bind_descriptor_sets(cmd, vk::PipelineBindPoint::GRAPHICS, pl, 0, &[ds], &[]);
            dev.cmd_push_constants(cmd, pl, vk::ShaderStageFlags::VERTEX | vk::ShaderStageFlags::FRAGMENT, 0, bytes_of(&pc));
            dev.cmd_draw(cmd, 4, 1, 0, 0);
            dev.cmd_end_render_pass(cmd);
        }
        Ok(())
    }
}

impl Drop for HdrCompose {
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
            o.destroy(dev); // the pool frees the sets
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn d(x0: f32, is_hdr: bool) -> HdrDraw {
        HdrDraw { rect: [x0, 0.0, x0 + 10.0, 10.0], is_hdr }
    }

    #[test]
    fn stack_lists_top_down_to_lowest_hdr() {
        // draw order: desktop (SDR), game (HDR), overlay (SDR), cursor-ish popup (SDR)
        let draws = [d(0.0, false), d(1.0, true), d(2.0, false), d(3.0, false)];
        let (p, t) = HdrParams::from_stack(HdrMode::Pq, 203.0, 1000.0, &draws);
        assert!(!t);
        assert_eq!(p.count, 3);
        assert_eq!([p.rects[0][0], p.rects[1][0], p.rects[2][0]], [3.0, 2.0, 1.0]);
        assert_eq!(p.hdr_mask, 0b100);
    }

    #[test]
    fn stack_without_hdr_is_empty() {
        let (p, t) = HdrParams::from_stack(HdrMode::Sdr, 203.0, 1000.0, &[d(0.0, false), d(1.0, false)]);
        assert_eq!((p.count, p.hdr_mask, t), (0, 0, false));
    }

    #[test]
    fn stack_truncates_at_six() {
        let mut draws = vec![d(0.0, true)];
        draws.extend((1..=7).map(|i| d(i as f32, false)));
        let (p, t) = HdrParams::from_stack(HdrMode::Pq, 203.0, 1000.0, &draws);
        assert!(t, "the HDR game itself did not fit");
        assert_eq!((p.count, p.hdr_mask), (6, 0));
        assert_eq!(p.rects[0][0], 7.0);
        // exactly 6 from the top down to the lowest HDR: no truncation
        let (p, t) = HdrParams::from_stack(HdrMode::Pq, 203.0, 1000.0, &draws[2..]);
        assert!(!t && p.count == 0, "no HDR draw in the slice");
        let draws6 = [d(0.0, true), d(1.0, false), d(2.0, true), d(3.0, false), d(4.0, false), d(5.0, false)];
        let (p, t) = HdrParams::from_stack(HdrMode::Pq, 203.0, 1000.0, &draws6);
        assert!(!t);
        assert_eq!((p.count, p.hdr_mask), (6, 0b10_1000));
    }

    #[test]
    fn push_block_matches_classic() {
        let (mut p, _) = HdrParams::from_stack(HdrMode::Sdr, 0.0, -1.0, &[d(0.0, true), d(5.0, false)]);
        let pc = p.push();
        assert_eq!(pc.ndc, FULL_NDC);
        // fallbacks 203 / 1000, mode SDR = 1, count 2 + 16 * mask(0b10)
        assert_eq!(pc.params, [203.0, 1000.0, 1.0, 2.0 + 16.0 * 2.0]);
        assert_eq!(pc.rects[0], [5.0, 0.0, 15.0, 10.0]);
        assert_eq!(pc.rects[1], [0.0, 0.0, 10.0, 10.0]);
        assert_eq!(pc.rects[2], [0.0; 4]);
        // count / mask are clamped like the C code
        p.count = 9;
        p.hdr_mask = 0xFFFF_FFFF;
        p.mode = HdrMode::Pq;
        p.sdr_white_nits = 250.0;
        let pc = p.push();
        assert_eq!(pc.params, [250.0, 1000.0, 0.0, 6.0 + 16.0 * 63.0]);
    }

    #[test]
    fn mask_decodes_like_the_shader() {
        // isHdrPixel: count = mod(w, 16), mask = floor(w / 16), bit i = mod(floor(mask / 2^i), 2)
        let (p, _) = HdrParams::from_stack(
            HdrMode::Pq,
            203.0,
            1000.0,
            &[d(0.0, true), d(1.0, false), d(2.0, true), d(3.0, true)],
        );
        let w = p.push().params[3];
        let count = w % 16.0;
        let mask = (w / 16.0).floor();
        assert_eq!(count as usize, p.count);
        for i in 0..p.count {
            let bit = (mask / 2f32.powi(i as i32)).floor() % 2.0;
            assert_eq!(bit > 0.5, (p.hdr_mask >> i) & 1 == 1, "rect {i}");
        }
    }

    #[test]
    fn lru_skips_in_flight() {
        let mut c = Clock::new();
        c.begin(10, 7);
        let uses = [9u64, 3, 8, 5];
        assert_eq!(lru_idle(&uses, |u| *u, &c), Some(1));
        let busy = [9u64, 8, 10];
        assert_eq!(lru_idle(&busy, |u| *u, &c), None);
    }
}
