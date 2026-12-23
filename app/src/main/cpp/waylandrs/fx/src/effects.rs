//! The screen-effect chain (port of effects_chain.c): scaling to the mapped size, then FXAA -> Toon ->
//! Colour -> CAS -> HDR -> NTSC -> CRT -> Deband in the X11 renderer's locked order (E6-2), with the
//! same SPIR-V, push constants and render-pass shape.
//!
//! Differences from Classic, all for running without CPU waits (E6-13) and on any input image:
//! - intermediates come in [`FX_SLOTS`] sets used round-robin per `record()`; resized or old-format
//!   objects are retired through the frame clock instead of destroyed at once;
//! - render-pass dependencies and the resize blit's barrier also wait for COMPUTE readers (the frame
//!   generation engines read the result in compute); the resize barrier waits for earlier readers
//!   (Classic used TOP_OF_PIPE, safe only with waited frames);
//! - inputs are cached per image (several at once) with a forget hook (E6-18); GENERAL inputs are
//!   sampled / blitted in GENERAL and never re-laid-out;
//! - nis3 binds both sets and pushes through its own layout (E6-12 allows one layout per pipeline).

use crate::gpu::{self, Clock, Destroy, FxDevice, FxError, Graveyard, COLOR_LAYERS};
use crate::log::fx_log;
use crate::npu::{self, NpuDraw, NpuPass};
use crate::push::{self, bytes_of, PcColor, PcNpu, PcRes, PcSgsr, FULL_NDC, PC_MAX_SIZE, PC_NDC_SIZE};
use crate::settings::{EffectsControl, FxOrder, FxSettings};
use crate::shaders as spv;
use ash::vk;
use std::sync::Arc;

/// The default chain / scene format (every SDR frame).
pub const FX_FORMAT: vk::Format = vk::Format::R8G8B8A8_UNORM;
/// A FILL-mapped scene can exceed the panel: the chain resolution is capped (E6-3).
pub const FX_MAX_DIM: i32 = 4096;
/// Intermediate target sets (double-buffering).
pub const FX_SLOTS: usize = 2;
/// Input images with a cached view + descriptor.
const INPUT_CACHE: usize = 16;
/// Descriptor sets: inputs + every slot's 4 targets, twice (a resized target's set stays allocated
/// until the frames that used it are done).
const POOL_SETS: u32 = (INPUT_CACHE + FX_SLOTS * 4 * 2) as u32 + 8;

/// Classic `(int)(scene_w * kx + 0.5f)`, `(int)(scene_h * ky + 0.5f)`: the scene's size on the output.
pub fn mapped_size(scene_w: i32, scene_h: i32, kx: f32, ky: f32) -> (i32, i32) {
    ((scene_w as f32 * kx + 0.5) as i32, (scene_h as f32 * ky + 0.5) as i32)
}

/// What `record()` will do for these settings and sizes (effects_chain.c:600-617).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ChainPlan {
    /// Chain resolution (the mapped size, or the input size when none is given; 1..=4096).
    pub width: i32,
    pub height: i32,
    /// The scaling mode that runs as a spatial pass (3..10), or 0. Spatial upscalers only run when the
    /// picture is shown larger; Sharpen (6) at any size (E6-7).
    pub spatial: i32,
    /// Effect passes after scaling.
    pub effects: i32,
    /// Chain size != input size (a filtered blit when there is no spatial pass).
    pub resize: bool,
    /// Passes writing the ping-pong pair (scaling/resize stage + effects).
    pub passes: i32,
    /// Anything to record at all (`spatial || effects`); false = the input is returned as is.
    pub runs: bool,
}

impl ChainPlan {
    pub fn needs_second_target(&self) -> bool {
        self.passes >= 2
    }
    /// FSR / FSR Fit: the EASU output. NPU: the upscaled picture before sharpening.
    pub fn needs_mid(&self) -> bool {
        matches!(self.spatial, 4 | 5 | 9 | 10)
    }
    /// NIS on the half set with its coefficient buffer: the luma prepass target (input size).
    pub fn needs_nis_luma(&self, nis_fast: bool) -> bool {
        self.spatial == 7 && nis_fast
    }
}

pub fn plan_chain(s: &FxSettings, in_w: i32, in_h: i32, out_w: i32, out_h: i32) -> ChainPlan {
    let cw = (if out_w > 0 { out_w } else { in_w }).clamp(1, FX_MAX_DIM);
    let ch = (if out_h > 0 { out_h } else { in_h }).clamp(1, FX_MAX_DIM);
    let upscaling = cw > in_w || ch > in_h;
    let spatial = if s.spatial_mode() && (s.scaling == 6 || upscaling) { s.scaling } else { 0 };
    let effects = s.effect_count();
    let resize = cw != in_w || ch != in_h;
    let passes = i32::from(spatial != 0 || resize) + effects;
    ChainPlan { width: cw, height: ch, spatial, effects, resize, passes, runs: spatial != 0 || effects > 0 }
}

/// The image `record()` works on.
#[derive(Clone, Copy, Debug)]
pub struct FxInput {
    pub image: vk::Image,
    /// View format; UNDEFINED = the scene format given to `set_formats()`.
    pub format: vk::Format,
    pub width: i32,
    pub height: i32,
    /// Its layout now. GENERAL = sampled / blitted in GENERAL, never transitioned.
    pub layout: vk::ImageLayout,
    /// The stage + access that last wrote it (first half of the barrier before it is read).
    pub src_stage: vk::PipelineStageFlags,
    pub src_access: vk::AccessFlags,
}

impl FxInput {
    /// Classic: the scene image after the composite blits (TRANSFER_DST_OPTIMAL, written by transfer).
    pub fn after_composite(image: vk::Image, width: i32, height: i32) -> Self {
        FxInput {
            image,
            format: vk::Format::UNDEFINED,
            width,
            height,
            layout: vk::ImageLayout::TRANSFER_DST_OPTIMAL,
            src_stage: vk::PipelineStageFlags::TRANSFER,
            src_access: vk::AccessFlags::TRANSFER_WRITE,
        }
    }

    /// An image kept in GENERAL (frame-generation outputs), written by anything before.
    pub fn general(image: vk::Image, format: vk::Format, width: i32, height: i32) -> Self {
        FxInput {
            image,
            format,
            width,
            height,
            layout: vk::ImageLayout::GENERAL,
            src_stage: vk::PipelineStageFlags::ALL_COMMANDS,
            src_access: vk::AccessFlags::MEMORY_WRITE,
        }
    }
}

/// What `record()` produced.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct FxOutput {
    /// The image to show (a chain target, or the input itself).
    pub image: vk::Image,
    pub width: i32,
    pub height: i32,
    /// Its layout: TRANSFER_SRC_OPTIMAL, or GENERAL for a GENERAL input passed through.
    pub layout: vk::ImageLayout,
    /// `image` is the input (nothing ran, or the chain is unavailable).
    pub is_input: bool,
    /// The layout the input image was left in.
    pub input_layout: vk::ImageLayout,
}

#[derive(Clone, Copy, PartialEq, Eq)]
#[repr(usize)]
enum P {
    Sgsr,
    SgsrHq,
    Nis,
    Easu,
    Rcas,
    Cas,
    Color,
    Fxaa,
    Toon,
    Hdr,
    Ntsc,
    Crt,
    Deband,
    NisLuma,
}
const P_COUNT: usize = 14;

struct Coef {
    dsl: vk::DescriptorSetLayout,
    pl_nis: vk::PipelineLayout,
    pool: vk::DescriptorPool,
    ds: vk::DescriptorSet,
    buf: vk::Buffer,
    mem: vk::DeviceMemory,
}

impl Coef {
    fn destroy(&self, dev: &ash::Device) {
        // SAFETY: handles of this device (null ones are ignored by Vulkan); no pending use (graveyard /
        // teardown contract). Destroying the pool frees `ds`.
        unsafe {
            dev.destroy_descriptor_pool(self.pool, None);
            dev.destroy_buffer(self.buf, None);
            dev.free_memory(self.mem, None);
            dev.destroy_pipeline_layout(self.pl_nis, None);
            dev.destroy_descriptor_set_layout(self.dsl, None);
        }
    }
}

/// Device objects for one target format (Classic objects_ensure).
struct Objects {
    fmt: vk::Format,
    rp: vk::RenderPass,
    sampler: vk::Sampler,
    dsl: vk::DescriptorSetLayout,
    pl: vk::PipelineLayout,
    pool: vk::DescriptorPool,
    pipes: [vk::Pipeline; P_COUNT],
    /// Some = NIS uses nis_luma + nis3 (the half set with its coefficient buffer).
    coef: Option<Coef>,
    half: bool,
    /// The NPU result pass (built on first use).
    npu: Option<(vk::PipelineLayout, vk::Pipeline)>,
}

impl Objects {
    fn empty(fmt: vk::Format) -> Self {
        Objects {
            fmt,
            rp: vk::RenderPass::null(),
            sampler: vk::Sampler::null(),
            dsl: vk::DescriptorSetLayout::null(),
            pl: vk::PipelineLayout::null(),
            pool: vk::DescriptorPool::null(),
            pipes: [vk::Pipeline::null(); P_COUNT],
            coef: None,
            half: true,
            npu: None,
        }
    }

    fn destroy(&self, dev: &ash::Device) {
        // SAFETY: handles of this device (null = ignored); no pending use (graveyard / teardown).
        unsafe {
            for p in self.pipes {
                dev.destroy_pipeline(p, None);
            }
            if let Some((pl, p)) = self.npu {
                dev.destroy_pipeline(p, None);
                dev.destroy_pipeline_layout(pl, None);
            }
            dev.destroy_descriptor_pool(self.pool, None);
            dev.destroy_pipeline_layout(self.pl, None);
        }
        if let Some(c) = &self.coef {
            c.destroy(dev);
        }
        // SAFETY: as above.
        unsafe {
            dev.destroy_descriptor_set_layout(self.dsl, None);
            dev.destroy_sampler(self.sampler, None);
            dev.destroy_render_pass(self.rp, None);
        }
    }

    fn nis_fast(&self) -> bool {
        self.coef.is_some()
    }
}

/// `debug.bannerlator.upscale.shaders` != "old" => the half-precision upscaler/CAS set (E1.7).
fn upscale_shaders_half() -> bool {
    #[cfg(target_os = "android")]
    {
        let mut v = [0 as libc::c_char; 92]; // PROP_VALUE_MAX
        // SAFETY: NUL-terminated name, 92-byte buffer = PROP_VALUE_MAX as the call requires.
        let n = unsafe { libc::__system_property_get(c"debug.bannerlator.upscale.shaders".as_ptr(), v.as_mut_ptr()) };
        if n > 0 {
            // SAFETY: the call NUL-terminates within the buffer.
            let s = unsafe { std::ffi::CStr::from_ptr(v.as_ptr()) };
            return s.to_bytes() != b"old";
        }
        true
    }
    #[cfg(not(target_os = "android"))]
    {
        true
    }
}

fn coef_create(fxd: &FxDevice, dsl0: vk::DescriptorSetLayout) -> Result<Coef, FxError> {
    let dev = &fxd.device;
    let mut c = Coef {
        dsl: vk::DescriptorSetLayout::null(),
        pl_nis: vk::PipelineLayout::null(),
        pool: vk::DescriptorPool::null(),
        ds: vk::DescriptorSet::null(),
        buf: vk::Buffer::null(),
        mem: vk::DeviceMemory::null(),
    };
    let r = (|| -> Result<(), FxError> {
        let b = [vk::DescriptorSetLayoutBinding::default()
            .binding(0)
            .descriptor_type(vk::DescriptorType::UNIFORM_BUFFER)
            .descriptor_count(1)
            .stage_flags(vk::ShaderStageFlags::FRAGMENT)];
        let dli = vk::DescriptorSetLayoutCreateInfo::default().bindings(&b);
        // SAFETY: valid create info.
        c.dsl = unsafe { dev.create_descriptor_set_layout(&dli, None) }?;
        c.pl_nis = gpu::pipeline_layout(
            dev,
            &[dsl0, c.dsl],
            vk::ShaderStageFlags::VERTEX | vk::ShaderStageFlags::FRAGMENT,
            PC_MAX_SIZE,
        )?;
        let data = spv::nis_coef_bytes();
        let size = data.len() as vk::DeviceSize; // 4096
        let bci = vk::BufferCreateInfo::default()
            .size(size)
            .usage(vk::BufferUsageFlags::UNIFORM_BUFFER)
            .sharing_mode(vk::SharingMode::EXCLUSIVE);
        // SAFETY: valid create info.
        c.buf = unsafe { dev.create_buffer(&bci, None) }?;
        // SAFETY: live buffer.
        let req = unsafe { dev.get_buffer_memory_requirements(c.buf) };
        let idx = fxd
            .memtype(req.memory_type_bits, vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_COHERENT)
            .ok_or(FxError::Unavailable)?;
        let mai = vk::MemoryAllocateInfo::default().allocation_size(req.size).memory_type_index(idx);
        // SAFETY: valid allocate info.
        c.mem = unsafe { dev.allocate_memory(&mai, None) }?;
        // SAFETY: fresh buffer + memory of the required size/type.
        unsafe { dev.bind_buffer_memory(c.buf, c.mem, 0) }?;
        // SAFETY: host-visible memory, mapped once over `size` bytes, not in use by the GPU.
        let p = unsafe { dev.map_memory(c.mem, 0, size, vk::MemoryMapFlags::empty()) }?;
        if p.is_null() {
            return Err(FxError::Unavailable);
        }
        // SAFETY: `p` maps at least `size` = data.len() writable bytes; regions do not overlap.
        unsafe {
            std::ptr::copy_nonoverlapping(data.as_ptr(), p.cast::<u8>(), data.len());
            dev.unmap_memory(c.mem);
        }
        c.pool = gpu::descriptor_pool(dev, vk::DescriptorType::UNIFORM_BUFFER, 1, false)?;
        let layouts = [c.dsl];
        let ai = vk::DescriptorSetAllocateInfo::default().descriptor_pool(c.pool).set_layouts(&layouts);
        // SAFETY: valid allocate info.
        c.ds = unsafe { dev.allocate_descriptor_sets(&ai) }?.into_iter().next().ok_or(FxError::Unavailable)?;
        let bi = [vk::DescriptorBufferInfo { buffer: c.buf, offset: 0, range: size }];
        let wr = [vk::WriteDescriptorSet::default()
            .dst_set(c.ds)
            .dst_binding(0)
            .descriptor_type(vk::DescriptorType::UNIFORM_BUFFER)
            .buffer_info(&bi)];
        // SAFETY: fresh set, not in use.
        unsafe { dev.update_descriptor_sets(&wr, &[]) };
        Ok(())
    })();
    match r {
        Ok(()) => Ok(c),
        Err(e) => {
            c.destroy(dev);
            Err(e)
        }
    }
}

fn build_objects(fxd: &FxDevice, fmt: vk::Format) -> Result<Objects, FxError> {
    let dev = &fxd.device;
    let mut o = Objects::empty(fmt);
    let mut vert = vk::ShaderModule::null();
    let r = (|| -> Result<(), FxError> {
        // Overwritten whole (DONT_CARE), left SHADER_READ_ONLY for the next pass; ordered after whoever
        // read the target last and before whoever samples / blits / computes on it next.
        let readers = vk::PipelineStageFlags::FRAGMENT_SHADER | vk::PipelineStageFlags::TRANSFER | vk::PipelineStageFlags::COMPUTE_SHADER;
        let reads = vk::AccessFlags::SHADER_READ | vk::AccessFlags::TRANSFER_READ;
        o.rp = gpu::render_pass(
            dev,
            fmt,
            vk::AttachmentLoadOp::DONT_CARE,
            vk::ImageLayout::UNDEFINED,
            vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL,
            &gpu::RpDeps {
                ext_stages_in: readers,
                ext_access_in: reads,
                ext_stages_out: readers,
                ext_access_out: reads,
                read_attachment: false,
            },
        )?;
        o.sampler = gpu::sampler(dev, vk::Filter::LINEAR)?;
        o.dsl = gpu::cis_layout(dev)?;
        o.pl = gpu::pipeline_layout(dev, &[o.dsl], vk::ShaderStageFlags::VERTEX | vk::ShaderStageFlags::FRAGMENT, PC_MAX_SIZE)?;
        o.pool = gpu::descriptor_pool(dev, vk::DescriptorType::COMBINED_IMAGE_SAMPLER, POOL_SETS, true)?;
        vert = gpu::shader(dev, &spv::UPSCALE_VERT)?;
        o.half = upscale_shaders_half();
        if o.half {
            o.coef = coef_create(fxd, o.dsl).ok();
            if o.coef.is_none() {
                fx_log("effects", "NIS coefficient buffer unavailable; NIS uses nis.frag");
            }
        }
        let mk = |o: &mut Objects, p: P, code: &[u32], name: &str| -> Result<(), FxError> {
            let frag = match gpu::shader(dev, code) {
                Ok(m) => m,
                Err(e) => {
                    fx_log("error", &format!("effects: {name}: vkCreateShaderModule failed"));
                    return Err(e);
                }
            };
            let layout = if p == P::Nis && o.coef.is_some() { o.coef.as_ref().map_or(o.pl, |c| c.pl_nis) } else { o.pl };
            let r = gpu::quad_pipeline(dev, vert, frag, layout, o.rp, None);
            // SAFETY: the module is only referenced during pipeline creation, which has returned.
            unsafe { dev.destroy_shader_module(frag, None) };
            match r {
                Ok(pipe) => {
                    o.pipes[p as usize] = pipe;
                    Ok(())
                }
                Err(e) => {
                    let code = if let FxError::Vk(v) = e { v.as_raw() } else { -1 };
                    fx_log("error", &format!("effects: {name}: vkCreateGraphicsPipelines {code}"));
                    Err(e)
                }
            }
        };
        if o.half {
            mk(&mut o, P::Sgsr, &spv::SGSR_HALF_FRAG, "sgsr_half")?;
            mk(&mut o, P::SgsrHq, &spv::SGSR_QUALITY_HALF_FRAG, "sgsr_quality_half")?;
            if o.nis_fast() {
                mk(&mut o, P::Nis, &spv::NIS3_HALF_FRAG, "nis3_half")?;
                mk(&mut o, P::NisLuma, &spv::NIS_LUMA_HALF_FRAG, "nis_luma_half")?;
            } else {
                mk(&mut o, P::Nis, &spv::NIS_FRAG, "nis")?;
            }
            mk(&mut o, P::Easu, &spv::FSR_EASU_HALF_FRAG, "fsr_easu_half")?;
            mk(&mut o, P::Rcas, &spv::FSR_RCAS_HALF_FRAG, "fsr_rcas_half")?;
            mk(&mut o, P::Cas, &spv::CAS_FFX_HALF_FRAG, "cas_ffx_half")?;
        } else {
            mk(&mut o, P::Sgsr, &spv::SGSR_FRAG, "sgsr")?;
            mk(&mut o, P::SgsrHq, &spv::SGSR_QUALITY_FRAG, "sgsr_quality")?;
            mk(&mut o, P::Nis, &spv::NIS_FRAG, "nis")?;
            mk(&mut o, P::Easu, &spv::FSR_EASU_FRAG, "fsr_easu")?;
            mk(&mut o, P::Rcas, &spv::FSR_RCAS_FRAG, "fsr_rcas")?;
            mk(&mut o, P::Cas, &spv::CAS_FRAG, "cas")?;
        }
        mk(&mut o, P::Color, &spv::COLOR_FRAG, "color")?;
        mk(&mut o, P::Fxaa, &spv::FXAA_FRAG, "fxaa")?;
        mk(&mut o, P::Toon, &spv::TOON_FRAG, "toon")?;
        mk(&mut o, P::Hdr, &spv::HDR_FRAG, "hdr")?;
        mk(&mut o, P::Ntsc, &spv::NTSC_FRAG, "ntsc")?;
        mk(&mut o, P::Crt, &spv::CRT_FRAG, "crt")?;
        mk(&mut o, P::Deband, &spv::DEBAND_FRAG, "deband")?;
        Ok(())
    })();
    // SAFETY: the vertex module is no longer referenced (pipelines are created); null is ignored.
    unsafe { dev.destroy_shader_module(vert, None) };
    match r {
        Ok(()) => Ok(o),
        Err(e) => {
            o.destroy(dev);
            Err(e)
        }
    }
}

/// One chain target (Classic `struct fx_target`).
#[derive(Clone, Copy, Default)]
struct Target {
    img: vk::Image,
    mem: vk::DeviceMemory,
    view: vk::ImageView,
    fb: vk::Framebuffer,
    ds: vk::DescriptorSet,
    w: i32,
    h: i32,
    last_use: u64,
}

impl Target {
    fn live(&self) -> bool {
        self.img != vk::Image::null()
    }

    /// Destroys the target; frees its descriptor set from `pool` unless the pool goes with it (None).
    fn destroyer(&self, pool: Option<vk::DescriptorPool>) -> Destroy {
        let t = *self;
        Box::new(move |dev: &ash::Device| {
            // SAFETY: no pending use (graveyard / teardown contract); null handles are ignored.
            unsafe {
                if let Some(pool) = pool {
                    if t.ds != vk::DescriptorSet::null() {
                        let _ = dev.free_descriptor_sets(pool, &[t.ds]);
                    }
                }
                dev.destroy_framebuffer(t.fb, None);
                dev.destroy_image_view(t.view, None);
                dev.destroy_image(t.img, None);
                dev.free_memory(t.mem, None);
            }
        })
    }
}

#[derive(Clone, Copy, Default)]
struct TargetSet {
    t: [Target; 2],
    mid: Target,
    nissrc: Target,
}

impl TargetSet {
    fn all(&self) -> [&Target; 4] {
        [&self.t[0], &self.t[1], &self.mid, &self.nissrc]
    }
}

/// A cached view + descriptor of an input image.
#[derive(Clone, Copy)]
struct InputView {
    img: vk::Image,
    fmt: vk::Format,
    w: i32,
    h: i32,
    general: bool,
    view: vk::ImageView,
    ds: vk::DescriptorSet,
    last_use: u64,
}

impl InputView {
    fn destroyer(&self, pool: Option<vk::DescriptorPool>) -> Destroy {
        let v = *self;
        Box::new(move |dev: &ash::Device| {
            // SAFETY: no pending use (graveyard / teardown contract).
            unsafe {
                if let Some(pool) = pool {
                    let _ = dev.free_descriptor_sets(pool, &[v.ds]);
                }
                dev.destroy_image_view(v.view, None);
            }
        })
    }
}

/// Where the next pass reads from.
#[derive(Clone, Copy, PartialEq, Eq)]
enum Cur {
    Input,
    T(usize),
}

/// The effects chain on one device (Classic effects_chain.c state).
pub struct EffectsChain {
    fxd: Arc<FxDevice>,
    control: EffectsControl,
    cur: FxSettings,
    cur_valid: bool,
    fx_fmt: vk::Format,
    scene_fmt: vk::Format,
    /// 0 = not built, 1 = ok, -1 = failed (said once; retried after a target-format switch, E6-14).
    ready: i32,
    objects: Option<Objects>,
    /// Newest frame anything of `objects` (incl. targets + input views) was recorded in.
    objects_last_use: u64,
    slots: [TargetSet; FX_SLOTS],
    next_slot: usize,
    inputs: Vec<InputView>,
    ntsc_frame: u32,
    noslot_said: bool,
    clock: Clock,
    graveyard: Graveyard,
    npu: Option<NpuPass>,
    npu_format_said: bool,
}

impl EffectsChain {
    /// Builds nothing yet (Classic `vkp_effects_bind_device`); objects come on the first active frame.
    pub fn new(fxd: Arc<FxDevice>, control: EffectsControl) -> Self {
        EffectsChain {
            fxd,
            control,
            cur: FxSettings::default(),
            cur_valid: false,
            fx_fmt: FX_FORMAT,
            scene_fmt: FX_FORMAT,
            ready: 0,
            objects: None,
            objects_last_use: 0,
            slots: [TargetSet::default(); FX_SLOTS],
            next_slot: 0,
            inputs: Vec::new(),
            ntsc_frame: 0,
            noslot_said: false,
            clock: Clock::new(),
            graveyard: Graveyard::new(),
            npu: None,
            npu_format_said: false,
        }
    }

    /// See the crate docs (frame clock). Also destroys retired objects whose frames are done.
    pub fn begin_frame(&mut self, frame: u64, gpu_done_through: u64) {
        self.clock.begin(frame, gpu_done_through);
        self.graveyard.collect(&self.fxd.device, &self.clock);
    }

    /// Picks up settings changed since the last call; true = changed (redraw even a static scene).
    /// Logs the `effects` line.
    pub fn sync(&mut self) -> bool {
        match self.control.take_if_changed(!self.cur_valid) {
            Some(s) => {
                self.cur = s;
                self.cur_valid = true;
                fx_log("effects", &self.cur.log_line());
                if self.cur.npu_variant().is_none() {
                    if let Some(n) = self.npu.as_mut() {
                        n.release();
                    }
                }
                true
            }
            None => false,
        }
    }

    /// A spatial mode (3..8) or any effect is on: frames must go through `record()`.
    pub fn active(&mut self) -> bool {
        self.sync();
        self.cur.active()
    }

    /// The filter for the scene -> output resize: NEAREST for scaling mode 2, else LINEAR.
    pub fn blit_filter(&mut self) -> vk::Filter {
        self.sync();
        if self.cur.scaling == 2 {
            vk::Filter::NEAREST
        } else {
            vk::Filter::LINEAR
        }
    }

    /// The caller's flag: effects before or after frame generation.
    pub fn order(&mut self) -> FxOrder {
        self.sync();
        self.cur.order
    }

    /// The current snapshot (after the last `sync`).
    pub fn settings(&self) -> &FxSettings {
        &self.cur
    }

    /// Classic `vkp_effects_set_formats`: a target-format change rebuilds every object on the next
    /// run (old ones retired); a scene-format change only changes the input view format.
    pub fn set_formats(&mut self, scene_fmt: vk::Format, target_fmt: vk::Format) {
        if target_fmt != self.fx_fmt {
            if self.ready != 0 {
                self.retire_objects();
            }
            self.fx_fmt = target_fmt;
            self.scene_fmt = scene_fmt;
            let (what, why) = if target_fmt == FX_FORMAT {
                ("8-bit RGBA", "SDR frames")
            } else if target_fmt == vk::Format::R16G16B16A16_SFLOAT {
                ("FP16 RGBA", "the HDR picture for frame generation")
            } else {
                ("10-bit RGB", "the HDR composition's picture: PQ, or tone-mapped SDR with HDR output off")
            };
            fx_log("effects", &format!("chain now works in {what} ({why})"));
        } else if scene_fmt != self.scene_fmt {
            self.scene_fmt = scene_fmt;
        }
    }

    /// `img` (an image handed to `record()`) is about to be destroyed: drop its views.
    pub fn forget_image(&mut self, img: vk::Image) {
        if img == vk::Image::null() {
            return;
        }
        let pool = self.objects.as_ref().map(|o| o.pool);
        let mut keep = Vec::with_capacity(self.inputs.len());
        for v in std::mem::take(&mut self.inputs) {
            if v.img == img {
                self.graveyard.retire(&self.fxd.device, &self.clock, v.last_use, v.destroyer(pool));
            } else {
                keep.push(v);
            }
        }
        self.inputs = keep;
    }

    /// Retire every object, target and input view (format switch). One closure: the pool goes with
    /// them, so no set is freed separately.
    fn retire_objects(&mut self) {
        let objects = self.objects.take();
        let targets: Vec<Target> = self.slots.iter().flat_map(|s| s.all().map(|t| *t)).filter(|t| t.live()).collect();
        let inputs = std::mem::take(&mut self.inputs);
        self.slots = [TargetSet::default(); FX_SLOTS];
        let last = self.objects_last_use;
        let f: Destroy = Box::new(move |dev: &ash::Device| {
            for t in &targets {
                t.destroyer(None)(dev);
            }
            for v in &inputs {
                v.destroyer(None)(dev);
            }
            if let Some(o) = &objects {
                o.destroy(dev);
            }
        });
        self.graveyard.retire(&self.fxd.device, &self.clock, last, f);
        self.ready = 0;
    }

    /// 0 = ready; Err = the chain is unavailable this session (logged once).
    fn objects_ensure(&mut self) -> Result<(), FxError> {
        match self.ready {
            1 => return Ok(()),
            -1 => return Err(FxError::Unavailable),
            _ => {}
        }
        match build_objects(&self.fxd, self.fx_fmt) {
            Ok(o) => {
                let half = o.half;
                self.objects = Some(o);
                self.ready = 1;
                fx_log(
                    "effects",
                    &format!(
                        "chain ready: 13 passes (SGSR, SGSR HQ, NIS, FSR EASU+RCAS, CAS, colour, FXAA, Toon, HDR, NTSC, CRT, deband), {} shaders, on {}",
                        if half { "half-precision" } else { "old fp32" },
                        self.fxd.gpu_name()
                    ),
                );
                Ok(())
            }
            Err(_) => {
                self.ready = -1;
                fx_log(
                    "error",
                    "effects: the screen-effect chain could not be built on this driver; effects are off for this session",
                );
                Err(FxError::Unavailable)
            }
        }
    }

    fn target_ensure(&mut self, slot: usize, which: usize, w: i32, h: i32, what: &str) -> Result<(), FxError> {
        let Some(o) = self.objects.as_ref() else { return Err(FxError::Unavailable) };
        let set = &mut self.slots[slot];
        let t = match which {
            0 => &mut set.t[0],
            1 => &mut set.t[1],
            2 => &mut set.mid,
            _ => &mut set.nissrc,
        };
        if t.live() && t.w == w && t.h == h {
            return Ok(());
        }
        if t.live() {
            let old = *t;
            *t = Target::default();
            self.graveyard.retire(&self.fxd.device, &self.clock, old.last_use, old.destroyer(Some(o.pool)));
        }
        let dev = &self.fxd.device;
        let usage = vk::ImageUsageFlags::COLOR_ATTACHMENT
            | vk::ImageUsageFlags::SAMPLED
            | vk::ImageUsageFlags::TRANSFER_SRC
            | vk::ImageUsageFlags::TRANSFER_DST;
        let (img, mem) = gpu::create_image(&self.fxd, o.fmt, w as u32, h as u32, usage, what)?;
        let mut n = Target { img, mem, w, h, ..Default::default() };
        let r = (|| -> Result<(), FxError> {
            n.view = gpu::make_view(dev, img, o.fmt)?;
            n.fb = gpu::framebuffer(dev, o.rp, n.view, w as u32, h as u32)?;
            n.ds = gpu::image_set(dev, o.pool, o.dsl, o.sampler, n.view, vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL)?;
            Ok(())
        })();
        if let Err(e) = r {
            n.destroyer(Some(o.pool))(dev); // never used
            return Err(e);
        }
        *t = n;
        Ok(())
    }

    /// The descriptor that samples `input` (cached per image + format + size + layout kind).
    fn input_ds(&mut self, img: vk::Image, fmt: vk::Format, w: i32, h: i32, general: bool) -> Result<vk::DescriptorSet, FxError> {
        let frame = self.clock.frame;
        if let Some(v) = self.inputs.iter_mut().find(|v| v.img == img && v.fmt == fmt && v.w == w && v.h == h && v.general == general) {
            v.last_use = frame;
            return Ok(v.ds);
        }
        let Some(o) = self.objects.as_ref() else { return Err(FxError::Unavailable) };
        if self.inputs.len() >= INPUT_CACHE {
            // Recycle the least recently used entry no pending frame refers to.
            let victim = self
                .inputs
                .iter()
                .enumerate()
                .filter(|(_, v)| self.clock.idle(v.last_use))
                .min_by_key(|(_, v)| v.last_use)
                .map(|(i, _)| i)
                .ok_or(FxError::NoSlot)?;
            let v = self.inputs.swap_remove(victim);
            self.graveyard.retire(&self.fxd.device, &self.clock, v.last_use, v.destroyer(Some(o.pool)));
        }
        let dev = &self.fxd.device;
        let view = gpu::make_view(dev, img, fmt)?;
        let layout = if general { vk::ImageLayout::GENERAL } else { vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL };
        let ds = match gpu::image_set(dev, o.pool, o.dsl, o.sampler, view, layout) {
            Ok(ds) => ds,
            Err(e) => {
                // SAFETY: never used.
                unsafe { dev.destroy_image_view(view, None) };
                return Err(e);
            }
        };
        self.inputs.push(InputView { img, fmt, w, h, general, view, ds, last_use: frame });
        Ok(ds)
    }

    /// THE HOOK (Classic `vkp_effects_run`). `out_w x out_h` = the input's mapped size on the output
    /// (<= 0 = the input size). See the crate docs for layouts.
    pub fn record(&mut self, cmd: vk::CommandBuffer, input: &FxInput, out_w: i32, out_h: i32) -> FxOutput {
        self.sync();
        if input.image == vk::Image::null() || input.width <= 0 || input.height <= 0 {
            return FxOutput {
                image: input.image,
                width: input.width,
                height: input.height,
                layout: input.layout,
                is_input: true,
                input_layout: input.layout,
            };
        }
        let mut plan = plan_chain(&self.cur, input.width, input.height, out_w, out_h);
        if plan.runs && self.objects_ensure().is_ok() {
            let mut input = *input;
            let is_npu = plan.spatial >= 9;
            let npu = if is_npu { self.npu_step(cmd, &mut input) } else { None };
            if is_npu && npu.is_none() {
                plan.spatial = 8;
            }
            let input = &input;
            match self.record_chain(cmd, input, &plan, npu) {
                Ok(out) => return out,
                Err(FxError::NoSlot) if !self.noslot_said => {
                    self.noslot_said = true;
                    fx_log(
                        "error",
                        "effects: every cached input view is still used by frames in flight (is begin_frame called with the GPU's progress?); this frame is shown without effects",
                    );
                }
                Err(_) => {}
            }
        }
        self.pass_through(cmd, input)
    }

    /// Scaling modes 9 and 10: the input goes to the network (npu.rs), the newest finished picture comes back. Leaves the
    /// input readable by transfer in the layout `input` then says. None = nothing to draw yet, or not an 8-bit picture.
    fn npu_step(&mut self, cmd: vk::CommandBuffer, input: &mut FxInput) -> Option<NpuDraw> {
        let fmt = if input.format == vk::Format::UNDEFINED { self.scene_fmt } else { input.format };
        if fmt != vk::Format::R8G8B8A8_UNORM || self.fx_fmt != FX_FORMAT {
            if !self.npu_format_said {
                self.npu_format_said = true;
                fx_log("effects", "NPU upscaler: HDR pictures use SGSR HQ");
            }
            return None;
        }
        if self.npu.is_none() {
            self.npu = NpuPass::new(self.fxd.clone()).ok();
        }
        let (Some(n), Some(o)) = (self.npu.as_mut(), self.objects.as_mut()) else { return None };
        if o.npu.is_none() {
            let dev = &self.fxd.device;
            o.npu = gpu::shader(dev, &spv::UPSCALE_VERT)
                .and_then(|v| {
                    let r = npu::pipeline(dev, v, n.dsl, o.rp, PC_MAX_SIZE);
                    // SAFETY: the module is only needed while the pipeline is built.
                    unsafe { dev.destroy_shader_module(v, None) };
                    r
                })
                .ok();
            o.npu?;
        }
        let layout = if input.layout == vk::ImageLayout::GENERAL { vk::ImageLayout::GENERAL } else { vk::ImageLayout::TRANSFER_SRC_OPTIMAL };
        let (t, r) = (vk::PipelineStageFlags::TRANSFER, vk::AccessFlags::TRANSFER_READ);
        gpu::barrier(&self.fxd.device, cmd, input.image, input.layout, layout, input.src_stage, input.src_access, t, r);
        (input.layout, input.src_stage, input.src_access) = (layout, t, r);
        n.step(cmd, input.image, layout, (input.width, input.height, self.cur.npu_variant().unwrap_or(0)), &self.clock)
    }

    /// Scaling modes 9 and 10: the network got ready, or a finished picture waits, and the scene has nothing new.
    /// True = redraw now.
    pub fn redraw_for_npu(&mut self) -> bool {
        let Some(n) = self.npu.as_mut() else { return false };
        if self.cur.npu_variant().is_none() {
            return false;
        }
        if n.opened() {
            n.redraw_only(false);
            return true;
        }
        if !n.news() {
            return false;
        }
        n.redraw_only(true);
        true
    }

    /// The scene changed: the next frame is not only a redraw.
    pub fn new_content(&mut self) {
        if let Some(n) = self.npu.as_mut() {
            n.redraw_only(false);
        }
    }

    /// Nothing to do / unavailable: present the input as it is (TRANSFER_SRC, GENERAL stays GENERAL).
    fn pass_through(&self, cmd: vk::CommandBuffer, input: &FxInput) -> FxOutput {
        let layout = if input.layout == vk::ImageLayout::GENERAL {
            vk::ImageLayout::GENERAL
        } else {
            gpu::barrier(
                &self.fxd.device,
                cmd,
                input.image,
                input.layout,
                vk::ImageLayout::TRANSFER_SRC_OPTIMAL,
                input.src_stage,
                input.src_access,
                vk::PipelineStageFlags::TRANSFER,
                vk::AccessFlags::TRANSFER_READ,
            );
            vk::ImageLayout::TRANSFER_SRC_OPTIMAL
        };
        FxOutput { image: input.image, width: input.width, height: input.height, layout, is_input: true, input_layout: layout }
    }

    fn record_chain(&mut self, cmd: vk::CommandBuffer, input: &FxInput, plan: &ChainPlan, npu: Option<NpuDraw>) -> Result<FxOutput, FxError> {
        let (in_w, in_h, cw, ch) = (input.width, input.height, plan.width, plan.height);
        let nis_fast = self.objects.as_ref().is_some_and(Objects::nis_fast);
        let general = input.layout == vk::ImageLayout::GENERAL;
        let fmt = if input.format == vk::Format::UNDEFINED { self.scene_fmt } else { input.format };

        // Everything that can fail first: nothing is recorded unless the whole chain can run.
        let slot = self.next_slot;
        self.target_ensure(slot, 0, cw, ch, "chain")?;
        if plan.needs_second_target() {
            self.target_ensure(slot, 1, cw, ch, "chain")?;
        }
        if plan.needs_mid() {
            self.target_ensure(slot, 2, cw, ch, "EASU")?;
        }
        if plan.needs_nis_luma(nis_fast) {
            self.target_ensure(slot, 3, in_w, in_h, "NIS luma")?;
        }
        let samples_input = plan.spatial != 0 || !plan.resize;
        let input_ds = if samples_input { self.input_ds(input.image, fmt, in_w, in_h, general)? } else { vk::DescriptorSet::null() };
        self.next_slot = (slot + 1) % FX_SLOTS;

        let frame = self.clock.frame;
        self.objects_last_use = frame;
        let filter = if self.cur.scaling == 2 { vk::Filter::NEAREST } else { vk::Filter::LINEAR };
        let s = &self.cur;
        let Some(o) = self.objects.as_ref() else { return Err(FxError::Unavailable) };
        let dev = &self.fxd.device;
        let set = &mut self.slots[slot];
        let sampled_layout = if general { vk::ImageLayout::GENERAL } else { vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL };
        let sharp01 = s.sharp_pct as f32 / 100.0;
        let mut cur = Cur::Input;
        let mut cur_ds = input_ds;
        let input_layout;
        let free = |cur: Cur| if cur == Cur::T(0) { 1 } else { 0 };

        // ---- stage 1: scaling (input -> chain res)
        if plan.spatial != 0 {
            gpu::barrier(
                dev,
                cmd,
                input.image,
                input.layout,
                sampled_layout,
                input.src_stage,
                input.src_access,
                vk::PipelineStageFlags::FRAGMENT_SHADER,
                vk::AccessFlags::SHADER_READ,
            );
            input_layout = sampled_layout;
            let d = free(cur);
            match plan.spatial {
                3 | 7 | 8 => {
                    // SGSR EdgeSharpness 0.5 (slider 0) .. 4.5 (slider 100); NIS takes the slider as is.
                    let pc = PcSgsr {
                        ndc: FULL_NDC,
                        vp: [1.0 / in_w as f32, 1.0 / in_h as f32, in_w as f32, in_h as f32],
                        edge: if plan.spatial == 7 { sharp01 } else { 0.5 + sharp01 * 4.0 },
                    };
                    let mut src = input_ds;
                    if plan.spatial == 7 && nis_fast {
                        // NIS prepass: input -> nissrc 1:1 (rgb + luma in alpha); only ndc is read.
                        let pl = PcRes { ndc: FULL_NDC, ..Default::default() };
                        pass(dev, cmd, o, P::NisLuma, &mut set.nissrc, input_ds, &bytes_of(&pl)[..PC_NDC_SIZE], frame);
                        src = set.nissrc.ds;
                    }
                    let p = match plan.spatial {
                        3 => P::Sgsr,
                        8 => P::SgsrHq,
                        _ => P::Nis,
                    };
                    pass(dev, cmd, o, p, &mut set.t[d], src, bytes_of(&pc), frame);
                }
                6 => {
                    // Sharpen: RCAS fetches the input 1:1 (outputSize = input size) while the quad
                    // covers the chain target = nearest scale + sharpen, as X11 does (E6-8).
                    let pc = push::rcas_con(sharp01, in_w as f32, in_h as f32);
                    pass(dev, cmd, o, P::Rcas, &mut set.t[d], input_ds, bytes_of(&pc), frame);
                }
                9 | 10 => {
                    // The network's detail on the bilinear picture -> mid, then RCAS with the slider -> dst.
                    let (Some((pl, pipe)), Some(n)) = (o.npu, npu) else { return Err(FxError::Unavailable) };
                    let pc = PcNpu {
                        ndc: FULL_NDC,
                        in_size: [in_w as f32, in_h as f32],
                        detail_scale: n.detail_scale,
                        exact: if cw == in_w * 2 && ch == in_h * 2 { 1.0 } else { 0.0 },
                    };
                    let sharpen = s.sharp_pct > 0;
                    let dst = if sharpen { &mut set.mid } else { &mut set.t[d] };
                    gpu::begin_full_pass(dev, cmd, o.rp, dst.fb, dst.w as u32, dst.h as u32);
                    // SAFETY: inside the render pass on `cmd`; pipeline, layout and sets are live and compatible.
                    unsafe {
                        dev.cmd_bind_pipeline(cmd, vk::PipelineBindPoint::GRAPHICS, pipe);
                        dev.cmd_bind_descriptor_sets(cmd, vk::PipelineBindPoint::GRAPHICS, pl, 0, &[n.ds], &[]);
                        dev.cmd_push_constants(cmd, pl, vk::ShaderStageFlags::VERTEX | vk::ShaderStageFlags::FRAGMENT, 0, bytes_of(&pc));
                        dev.cmd_draw(cmd, 4, 1, 0, 0);
                        dev.cmd_end_render_pass(cmd);
                    }
                    dst.last_use = frame;
                    if sharpen {
                        let r = push::rcas_con(sharp01, cw as f32, ch as f32);
                        let mid_ds = set.mid.ds;
                        pass(dev, cmd, o, P::Rcas, &mut set.t[d], mid_ds, bytes_of(&r), frame);
                    }
                }
                _ => {
                    // FSR (4) / FSR Fit (5): EASU input -> mid, RCAS mid -> dst, both at chain res.
                    // Fill vs fit is the mapping's business (E6-9).
                    let e = push::easu_con(in_w as f32, in_h as f32, cw as f32, ch as f32);
                    pass(dev, cmd, o, P::Easu, &mut set.mid, input_ds, bytes_of(&e), frame);
                    let r = push::rcas_con(sharp01, cw as f32, ch as f32);
                    let mid_ds = set.mid.ds;
                    pass(dev, cmd, o, P::Rcas, &mut set.t[d], mid_ds, bytes_of(&r), frame);
                }
            }
            cur = Cur::T(d);
            cur_ds = set.t[d].ds;
        } else if plan.resize {
            // No spatial pass: a filtered resize to the chain resolution first (Linear or Nearest).
            let d = free(cur);
            let src_layout = if general { vk::ImageLayout::GENERAL } else { vk::ImageLayout::TRANSFER_SRC_OPTIMAL };
            gpu::barrier(
                dev,
                cmd,
                input.image,
                input.layout,
                src_layout,
                input.src_stage,
                input.src_access,
                vk::PipelineStageFlags::TRANSFER,
                vk::AccessFlags::TRANSFER_READ,
            );
            input_layout = src_layout;
            let dst = &mut set.t[d];
            // WAR: whoever read this target last (an earlier frame's blit / pass / compute) finishes first.
            gpu::barrier(
                dev,
                cmd,
                dst.img,
                vk::ImageLayout::UNDEFINED,
                vk::ImageLayout::TRANSFER_DST_OPTIMAL,
                vk::PipelineStageFlags::FRAGMENT_SHADER | vk::PipelineStageFlags::TRANSFER | vk::PipelineStageFlags::COMPUTE_SHADER,
                vk::AccessFlags::empty(),
                vk::PipelineStageFlags::TRANSFER,
                vk::AccessFlags::TRANSFER_WRITE,
            );
            let bl = vk::ImageBlit {
                src_subresource: COLOR_LAYERS,
                src_offsets: [vk::Offset3D { x: 0, y: 0, z: 0 }, vk::Offset3D { x: in_w, y: in_h, z: 1 }],
                dst_subresource: COLOR_LAYERS,
                dst_offsets: [vk::Offset3D { x: 0, y: 0, z: 0 }, vk::Offset3D { x: cw, y: ch, z: 1 }],
            };
            // SAFETY: `cmd` recording outside a render pass; both images live, in the stated layouts.
            unsafe {
                dev.cmd_blit_image(cmd, input.image, src_layout, dst.img, vk::ImageLayout::TRANSFER_DST_OPTIMAL, &[bl], filter);
            }
            gpu::barrier(
                dev,
                cmd,
                dst.img,
                vk::ImageLayout::TRANSFER_DST_OPTIMAL,
                vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL,
                vk::PipelineStageFlags::TRANSFER,
                vk::AccessFlags::TRANSFER_WRITE,
                vk::PipelineStageFlags::FRAGMENT_SHADER,
                vk::AccessFlags::SHADER_READ,
            );
            dst.last_use = frame;
            cur = Cur::T(d);
            cur_ds = dst.ds;
        } else {
            // Input already at output size: the first effect samples it directly.
            gpu::barrier(
                dev,
                cmd,
                input.image,
                input.layout,
                sampled_layout,
                input.src_stage,
                input.src_access,
                vk::PipelineStageFlags::FRAGMENT_SHADER,
                vk::AccessFlags::SHADER_READ,
            );
            input_layout = sampled_layout;
        }

        // ---- stage 2: the effects, LOCKED order FXAA -> Toon -> Colour -> CAS -> HDR -> NTSC -> CRT -> Deband.
        let order: [(bool, P); 8] = [
            (s.fxaa, P::Fxaa),
            (s.toon, P::Toon),
            (s.color_on, P::Color),
            (s.cas_active(), P::Cas),
            (s.hdr_on, P::Hdr),
            (s.ntsc, P::Ntsc),
            (s.crt, P::Crt),
            (s.deband_on, P::Deband),
        ];
        for (_, p) in order.iter().filter(|(on, _)| *on) {
            let d = free(cur);
            let mut pr = PcRes { ndc: FULL_NDC, res: [cw as f32, ch as f32], extra: 0.0, pad: 0.0 };
            match p {
                P::Color => {
                    let pc = PcColor { ndc: FULL_NDC, b: s.brightness, c: s.contrast, g: s.gamma, s: s.saturation };
                    pass(dev, cmd, o, P::Color, &mut set.t[d], cur_ds, bytes_of(&pc), frame);
                }
                P::Cas => {
                    pr.extra = s.cas_pct as f32 / 100.0;
                    pass(dev, cmd, o, P::Cas, &mut set.t[d], cur_ds, bytes_of(&pr), frame);
                }
                P::Ntsc => {
                    // cos/sin(chromaPhase*0.5) has period 4 in the counter: mod 4 keeps the shimmer exact.
                    pr.extra = (self.ntsc_frame & 3) as f32;
                    self.ntsc_frame = self.ntsc_frame.wrapping_add(1);
                    pass(dev, cmd, o, P::Ntsc, &mut set.t[d], cur_ds, bytes_of(&pr), frame);
                }
                P::Deband => {
                    pr.extra = s.deband_pct as f32 / 100.0;
                    pass(dev, cmd, o, P::Deband, &mut set.t[d], cur_ds, bytes_of(&pr), frame);
                }
                other => pass(dev, cmd, o, *other, &mut set.t[d], cur_ds, bytes_of(&pr), frame),
            }
            cur = Cur::T(d);
            cur_ds = set.t[d].ds;
        }

        match cur {
            Cur::T(i) => {
                let t = &set.t[i];
                // The result: written by the last render pass, now for the output blit.
                gpu::barrier(
                    dev,
                    cmd,
                    t.img,
                    vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL,
                    vk::ImageLayout::TRANSFER_SRC_OPTIMAL,
                    vk::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT,
                    vk::AccessFlags::COLOR_ATTACHMENT_WRITE,
                    vk::PipelineStageFlags::TRANSFER,
                    vk::AccessFlags::TRANSFER_READ,
                );
                Ok(FxOutput {
                    image: t.img,
                    width: t.w,
                    height: t.h,
                    layout: vk::ImageLayout::TRANSFER_SRC_OPTIMAL,
                    is_input: false,
                    input_layout,
                })
            }
            Cur::Input => {
                // Nothing ran after all (cannot happen when plan.runs): hand the input back for the blit.
                let layout = if general {
                    vk::ImageLayout::GENERAL
                } else {
                    gpu::barrier(
                        dev,
                        cmd,
                        input.image,
                        input_layout,
                        vk::ImageLayout::TRANSFER_SRC_OPTIMAL,
                        vk::PipelineStageFlags::FRAGMENT_SHADER,
                        vk::AccessFlags::SHADER_READ,
                        vk::PipelineStageFlags::TRANSFER,
                        vk::AccessFlags::TRANSFER_READ,
                    );
                    vk::ImageLayout::TRANSFER_SRC_OPTIMAL
                };
                Ok(FxOutput { image: input.image, width: in_w, height: in_h, layout, is_input: true, input_layout: layout })
            }
        }
    }
}

/// One pass: sample `src` (a descriptor in SHADER_READ_ONLY_OPTIMAL / GENERAL), draw the full quad into `dst`.
#[allow(clippy::too_many_arguments)]
fn pass(dev: &ash::Device, cmd: vk::CommandBuffer, o: &Objects, p: P, dst: &mut Target, src: vk::DescriptorSet, pc: &[u8], frame: u64) {
    gpu::begin_full_pass(dev, cmd, o.rp, dst.fb, dst.w as u32, dst.h as u32);
    let pipe = o.pipes[p as usize];
    let stages = vk::ShaderStageFlags::VERTEX | vk::ShaderStageFlags::FRAGMENT;
    // SAFETY: inside the render pass begun above on `cmd`; pipeline, layouts and sets are live and
    // compatible (nis3: its own layout = {set 0 = the image, set 1 = the coefficient buffer}).
    unsafe {
        dev.cmd_bind_pipeline(cmd, vk::PipelineBindPoint::GRAPHICS, pipe);
        match (&o.coef, p) {
            (Some(c), P::Nis) => {
                dev.cmd_bind_descriptor_sets(cmd, vk::PipelineBindPoint::GRAPHICS, c.pl_nis, 0, &[src, c.ds], &[]);
                dev.cmd_push_constants(cmd, c.pl_nis, stages, 0, pc);
            }
            _ => {
                dev.cmd_bind_descriptor_sets(cmd, vk::PipelineBindPoint::GRAPHICS, o.pl, 0, &[src], &[]);
                dev.cmd_push_constants(cmd, o.pl, stages, 0, pc);
            }
        }
        dev.cmd_draw(cmd, 4, 1, 0, 0);
        dev.cmd_end_render_pass(cmd);
    }
    dst.last_use = frame;
}

impl Drop for EffectsChain {
    /// Teardown: the GPU must be idle on this chain's work.
    fn drop(&mut self) {
        let dev = &self.fxd.device;
        self.graveyard.destroy_all(dev);
        for set in &self.slots {
            for t in set.all() {
                if t.live() {
                    t.destroyer(None)(dev);
                }
            }
        }
        for v in &self.inputs {
            v.destroyer(None)(dev);
        }
        if let Some(o) = &self.objects {
            o.destroy(dev);
        }
        if let Some(n) = &mut self.npu {
            n.destroy();
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn with(f: impl FnOnce(&mut FxSettings)) -> FxSettings {
        let mut s = FxSettings::default();
        f(&mut s);
        s
    }

    #[test]
    fn mapped_size_rounds_like_c() {
        assert_eq!(mapped_size(1280, 720, 1.5, 1.5), (1920, 1080));
        assert_eq!(mapped_size(1366, 768, 1.40625, 1.40625), (1921, 1080)); // 1920.94 -> 1921
        assert_eq!(mapped_size(640, 480, 2.25, 2.25), (1440, 1080));
        assert_eq!(mapped_size(100, 100, 0.004, 0.006), (0, 1)); // 0.4 -> 0, 0.6 + 0.5 -> 1
    }

    #[test]
    fn plan_upscaler_only_when_larger() {
        let fsr = with(|s| s.scaling = 4);
        let p = plan_chain(&fsr, 1280, 720, 1920, 1080);
        assert_eq!((p.width, p.height, p.spatial, p.effects, p.resize, p.passes, p.runs), (1920, 1080, 4, 0, true, 1, true));
        assert!(p.needs_mid() && !p.needs_second_target());
        // same size: FSR has no work -> nothing runs (the scene is passed through)
        let p = plan_chain(&fsr, 1920, 1080, 1920, 1080);
        assert_eq!((p.spatial, p.runs), (0, false));
        // downscale with FSR: no spatial pass, nothing else on -> passthrough (mapping resizes later)
        let p = plan_chain(&fsr, 2560, 1440, 1920, 1080);
        assert_eq!((p.spatial, p.resize, p.runs), (0, true, false));
        // only ONE axis larger counts as upscaling
        let p = plan_chain(&fsr, 1920, 800, 1600, 1080);
        assert_eq!(p.spatial, 4);
    }

    #[test]
    fn plan_sharpen_any_size() {
        let sh = with(|s| s.scaling = 6);
        let p = plan_chain(&sh, 1920, 1080, 1920, 1080);
        assert_eq!((p.spatial, p.resize, p.passes, p.runs), (6, false, 1, true));
        let p = plan_chain(&sh, 2560, 1440, 1920, 1080);
        assert_eq!((p.spatial, p.resize), (6, true));
    }

    #[test]
    fn plan_effects_and_resize() {
        let fx = with(|s| {
            s.scaling = 1;
            s.fxaa = true;
            s.crt = true;
        });
        let p = plan_chain(&fx, 1280, 720, 1920, 1080);
        assert_eq!((p.spatial, p.effects, p.resize, p.passes), (0, 2, true, 3));
        assert!(p.needs_second_target() && !p.needs_mid());
        let p = plan_chain(&fx, 1920, 1080, 0, -5); // no mapped size -> input size
        assert_eq!((p.width, p.height, p.resize, p.passes), (1920, 1080, false, 2));
        let one = with(|s| s.toon = true);
        let p = plan_chain(&one, 800, 600, 800, 600);
        assert_eq!((p.passes, p.needs_second_target()), (1, false));
    }

    #[test]
    fn plan_clamps_resolution() {
        let fx = with(|s| s.hdr_on = true);
        let p = plan_chain(&fx, 1920, 1080, 7680, 4320);
        assert_eq!((p.width, p.height), (4096, 4096));
        let p = plan_chain(&fx, 1920, 1080, 5000, 2000);
        assert_eq!((p.width, p.height), (4096, 2000));
    }

    #[test]
    fn plan_nis_luma_needs_fast_set() {
        let nis = with(|s| s.scaling = 7);
        let p = plan_chain(&nis, 1280, 720, 1920, 1080);
        assert_eq!(p.spatial, 7);
        assert!(p.needs_nis_luma(true) && !p.needs_nis_luma(false));
    }

    #[test]
    fn pool_holds_every_live_set() {
        assert!(POOL_SETS as usize >= INPUT_CACHE + FX_SLOTS * 4 * 2);
    }
}
