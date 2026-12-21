// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The412Banner (win-fg, see licenses/LICENSE.win-fg). Model 3 optical flow
// adapted from AMD FidelityFX SDK FSR3 Optical Flow, MIT (licenses/NOTICE_FIDELITYFX_OPTICALFLOW.md).
//! win-fg compute frame-generation engine: Rust port of `winlator/winfg/framegen.{hpp,cpp}` and
//! `record_impl.inc`. Owns the compute pipelines (of3_* optical flow + wfg_synth) and the
//! per-resolution images, and records the flow + synth graph that turns (prev, curr) into an
//! interpolated frame:
//!   luma(curr)->pyrA[0], luma(prev)->pyrB[0]; downsample both to 7 levels;
//!   C1 global-motion reduce (1/8 res) + curr pre-warp; coarse->fine flow down to flowFinest;
//!   C2 TV-L1 regularisation of the finest field; expand (+ C1 add-back); synth.
//!
//! Differences from the C++ (no change to the shaders, the graph, the values or the 2x path):
//! * The lazily built "scratch" (UBOs + descriptor sets) is owned by the FrameGen instead of a
//!   process-wide static, so a new FrameGen never sees another one's sets.
//! * The descriptor sets and UBOs rewritten per call (luma inputs, synth inputs/output, synth
//!   UBO) exist once per global-motion slot (3, rotating per source frame) and per generated
//!   frame (3). The C++ has one of each, rewritten for every generated frame of a source frame
//!   inside the same command buffer: at 3x/4x every generated frame then ran with the LAST
//!   frame's output view and alpha (Turnip reads descriptors at execution). Per-slot sets also
//!   keep a frame still on the GPU from having its sets rewritten (up to two in flight).
//! * The function-static "last logged" states of the C1/C2 log lines are per instance.

use std::sync::Arc;

use ash::vk;

use super::config::{flow_ubo_bytes, Config, FLOW_REG_UBO_SIZE, FLOW_UBO_SIZE, GM_UBO_SIZE, SYNTH_UBO_SIZE};
use super::shaders::{self, Shader};
use crate::log::{lcat, ERROR, INFO};
use crate::vkutil::{f32s_le, find_memory_type, words_from_le, write_mapped, Mapped, COLOR_LAYERS, COLOR_RANGE};

const TAG: &str = "win-fg";

pub const GM_SLOTS: usize = 3;
const GM_LEVEL: u32 = 3;
const GM_THREADS: usize = 512;
const GM_STRIDE: usize = 32;
const FLOW_FINEST_DEFAULT: i32 = 2;
/// 7 pyramid levels: the coarsest set the largest motion the solver can track (~±300 px).
const LEVELS: usize = 7;
/// Generated frames per source frame (synth sets / UBOs per slot).
const GENS: usize = 3;

/// perf_preset → finest solved flow level: 0 Quality ~1/2 res, 1 Balanced ~1/4, 2 Performance ~1/8.
pub fn flow_finest_for_preset(preset: i32) -> i32 {
    match preset {
        0 => 1,
        2 => 3,
        _ => FLOW_FINEST_DEFAULT,
    }
}

fn level_extent(e: vk::Extent2D, l: usize) -> vk::Extent2D {
    let w = e.width >> l;
    let h = e.height >> l;
    vk::Extent2D { width: if w > 0 { w } else { 1 }, height: if h > 0 { h } else { 1 } }
}

#[derive(Clone, Copy, Debug, Default)]
struct WImg {
    image: vk::Image,
    mem: vk::DeviceMemory,
    view: vk::ImageView,
}

#[derive(Clone, Copy, Debug, Default)]
struct Pipe {
    pipeline: vk::Pipeline,
    layout: vk::PipelineLayout,
    set_layout: vk::DescriptorSetLayout,
    module: vk::ShaderModule,
}

#[derive(Clone, Copy, Debug, Default)]
struct Ubo {
    buf: vk::Buffer,
    mem: vk::DeviceMemory,
    ptr: Mapped,
}

/// The lazily built per-size UBOs + descriptor sets (`ScratchState`).
#[derive(Default)]
struct Scratch {
    synth: [[Ubo; GENS]; GM_SLOTS],
    flow: Vec<Ubo>,
    expand: Ubo,
    flow_reg: Ubo,
    gm: [Ubo; GM_SLOTS],
    luma_curr: [vk::DescriptorSet; GM_SLOTS],
    luma_prev: [vk::DescriptorSet; GM_SLOTS],
    down_a: Vec<vk::DescriptorSet>,
    down_b: Vec<vk::DescriptorSet>,
    flow_sets: Vec<vk::DescriptorSet>,
    expand_sets: [vk::DescriptorSet; GM_SLOTS],
    flow_reg0: vk::DescriptorSet,
    flow_reg_ab: vk::DescriptorSet,
    flow_reg_ba: vk::DescriptorSet,
    synth_sets: [[vk::DescriptorSet; GENS]; GM_SLOTS],
    gm_reduce: [vk::DescriptorSet; GM_SLOTS],
    gm_prewarp: [Vec<vk::DescriptorSet>; GM_SLOTS],
    built_for: vk::Extent2D,
    built: bool,
    last_flow_reg: Option<[f32; 4]>,
}

pub struct FrameGen {
    dev: Arc<ash::Device>,
    mem: vk::PhysicalDeviceMemoryProperties,
    queue_family: u32,
    linear: vk::Sampler,
    pool: vk::DescriptorPool,
    cfg: Config,
    extent: vk::Extent2D,
    ready: bool,
    flow_finest: i32,
    p_luma: Pipe,
    p_down: Pipe,
    p_flow: Pipe,
    p_flow_m4: Pipe,
    p_expand: Pipe,
    p_expand_m4: Pipe,
    p_synth: Pipe,
    p_gm_reduce: Pipe,
    p_gm_prewarp: Pipe,
    p_flow_reg: Pipe,
    pyr_a: Vec<WImg>,
    pyr_b: Vec<WImg>,
    pyr_as: Vec<WImg>,
    flow_lvl: Vec<WImg>,
    flow_exp_a: WImg,
    flow_exp_b: WImg,
    flow_reg_a: WImg,
    flow_reg_b: WImg,
    gm_ssbo: [Ubo; GM_SLOTS],
    gm_buffers_ready: bool,
    gm_run: [f64; 6],
    gm_lin_at: [[f64; 6]; GM_SLOTS],
    gm_slot_valid: [bool; GM_SLOTS],
    gm_have_est: bool,
    gm_stable_count: i32,
    gm_engaged: bool,
    gm_last_trans_px: f32,
    gm_frames: u64,
    scratch: Scratch,
    last_eng: i32,
    last_fr: i32,
    destroyed: bool,
}

// ---- C1 CPU-side linear algebra (clean-room, textbook) ---------------------------------------

/// 6x6 SPD solve via Cholesky; false when not positive-definite.
pub(crate) fn chol_solve6(a: &[[f64; 6]; 6], b: &[f64; 6], x: &mut [f64; 6]) -> bool {
    let mut l = [[0.0f64; 6]; 6];
    for i in 0..6 {
        for j in 0..=i {
            let mut s = a[i][j];
            for k in 0..j {
                s -= l[i][k] * l[j][k];
            }
            if i == j {
                if s <= 1e-20 {
                    return false;
                }
                l[i][j] = s.sqrt();
            } else {
                l[i][j] = s / l[j][j];
            }
        }
    }
    let mut y = [0.0f64; 6];
    for i in 0..6 {
        let mut s = b[i];
        for k in 0..i {
            s -= l[i][k] * y[k];
        }
        y[i] = s / l[i][i];
    }
    for i in (0..6).rev() {
        let mut s = y[i];
        for k in i + 1..6 {
            s -= l[k][i] * x[k];
        }
        x[i] = s / l[i][i];
    }
    true
}

/// params p = (p1..p6); M = I + [[p1,p3,p5],[p2,p4,p6]].
pub(crate) fn aff_from_params(p: &[f64; 6]) -> [[f64; 3]; 3] {
    [[1.0 + p[0], p[2], p[4]], [p[1], 1.0 + p[3], p[5]], [0.0, 0.0, 1.0]]
}
pub(crate) fn params_from_aff(m: &[[f64; 3]; 3]) -> [f64; 6] {
    [m[0][0] - 1.0, m[1][0], m[0][1], m[1][1] - 1.0, m[0][2], m[1][2]]
}
pub(crate) fn inv_aff(m: &[[f64; 3]; 3]) -> Option<[[f64; 3]; 3]> {
    let (a, b, tx, c, d, ty) = (m[0][0], m[0][1], m[0][2], m[1][0], m[1][1], m[1][2]);
    let det = a * d - b * c;
    if det.abs() < 1e-12 {
        return None;
    }
    let id = 1.0 / det;
    Some([
        [d * id, -b * id, (b * ty - d * tx) * id],
        [-c * id, a * id, (c * tx - a * ty) * id],
        [0.0, 0.0, 1.0],
    ])
}
pub(crate) fn mul_aff(a: &[[f64; 3]; 3], b: &[[f64; 3]; 3]) -> [[f64; 3]; 3] {
    let mut out = [[0.0; 3]; 3];
    for i in 0..2 {
        for j in 0..3 {
            out[i][j] = a[i][0] * b[0][j] + a[i][1] * b[1][j] + a[i][2] * b[2][j];
        }
    }
    out[2] = [0.0, 0.0, 1.0];
    out
}

impl FrameGen {
    /// `FrameGen::init`: sampler, pool, 10 pipelines, C1 SSBOs. None on failure (everything
    /// made so far is freed).
    pub fn new(dev: Arc<ash::Device>, mem: vk::PhysicalDeviceMemoryProperties, queue_family: u32) -> Option<FrameGen> {
        let mut fg = FrameGen {
            dev,
            mem,
            queue_family,
            linear: vk::Sampler::null(),
            pool: vk::DescriptorPool::null(),
            cfg: Config::default(),
            extent: vk::Extent2D::default(),
            ready: false,
            flow_finest: FLOW_FINEST_DEFAULT,
            p_luma: Pipe::default(),
            p_down: Pipe::default(),
            p_flow: Pipe::default(),
            p_flow_m4: Pipe::default(),
            p_expand: Pipe::default(),
            p_expand_m4: Pipe::default(),
            p_synth: Pipe::default(),
            p_gm_reduce: Pipe::default(),
            p_gm_prewarp: Pipe::default(),
            p_flow_reg: Pipe::default(),
            pyr_a: Vec::new(),
            pyr_b: Vec::new(),
            pyr_as: Vec::new(),
            flow_lvl: Vec::new(),
            flow_exp_a: WImg::default(),
            flow_exp_b: WImg::default(),
            flow_reg_a: WImg::default(),
            flow_reg_b: WImg::default(),
            gm_ssbo: [Ubo::default(); GM_SLOTS],
            gm_buffers_ready: false,
            gm_run: [0.0; 6],
            gm_lin_at: [[0.0; 6]; GM_SLOTS],
            gm_slot_valid: [false; GM_SLOTS],
            gm_have_est: false,
            gm_stable_count: 0,
            gm_engaged: false,
            gm_last_trans_px: 0.0,
            gm_frames: 0,
            scratch: Scratch::default(),
            last_eng: -1,
            last_fr: -1,
            destroyed: false,
        };
        fg.init().then_some(fg)
    }

    fn init(&mut self) -> bool {
        let dev = self.dev.clone();
        let si = vk::SamplerCreateInfo {
            mag_filter: vk::Filter::LINEAR,
            min_filter: vk::Filter::LINEAR,
            address_mode_u: vk::SamplerAddressMode::CLAMP_TO_EDGE,
            address_mode_v: vk::SamplerAddressMode::CLAMP_TO_EDGE,
            address_mode_w: vk::SamplerAddressMode::CLAMP_TO_EDGE,
            ..Default::default()
        };
        // SAFETY: valid device and create info.
        match unsafe { dev.create_sampler(&si, None) } {
            Ok(s) => self.linear = s,
            Err(_) => {
                lcat!(ERROR, TAG, "vk fail: CreateSampler");
                return false;
            }
        }
        let sizes = [
            vk::DescriptorPoolSize { ty: vk::DescriptorType::COMBINED_IMAGE_SAMPLER, descriptor_count: 256 },
            vk::DescriptorPoolSize { ty: vk::DescriptorType::STORAGE_IMAGE, descriptor_count: 256 },
            vk::DescriptorPoolSize { ty: vk::DescriptorType::UNIFORM_BUFFER, descriptor_count: 64 },
            vk::DescriptorPoolSize { ty: vk::DescriptorType::STORAGE_BUFFER, descriptor_count: 16 },
        ];
        let pci = vk::DescriptorPoolCreateInfo::default()
            .flags(vk::DescriptorPoolCreateFlags::FREE_DESCRIPTOR_SET)
            .max_sets(256)
            .pool_sizes(&sizes);
        // SAFETY: valid device and create info.
        match unsafe { dev.create_descriptor_pool(&pci, None) } {
            Ok(p) => self.pool = p,
            Err(_) => {
                lcat!(ERROR, TAG, "vk fail: CreateDescriptorPool");
                return false;
            }
        }
        use vk::DescriptorType as D;
        let (s, w, u, sb) = (D::COMBINED_IMAGE_SAMPLER, D::STORAGE_IMAGE, D::UNIFORM_BUFFER, D::STORAGE_BUFFER);
        let specs: [(&mut Pipe, Shader, &[(u32, D)]); 10] = [
            (&mut self.p_luma, Shader::Luma, &[(32, s), (48, w)]),
            (&mut self.p_down, Shader::Downsample, &[(32, s), (48, w)]),
            (&mut self.p_flow, Shader::Flow, &[(0, u), (32, s), (33, s), (34, s), (48, w)]),
            (&mut self.p_flow_m4, Shader::FlowM4, &[(0, u), (32, s), (33, s), (34, s), (48, w)]),
            (&mut self.p_expand, Shader::Expand, &[(0, u), (1, u), (32, s), (48, w), (49, w)]),
            (&mut self.p_expand_m4, Shader::ExpandM4, &[(0, u), (1, u), (32, s), (48, w), (49, w)]),
            (&mut self.p_gm_reduce, Shader::GmReduce, &[(1, u), (16, sb), (32, s), (33, s)]),
            (&mut self.p_gm_prewarp, Shader::GmPrewarp, &[(1, u), (32, s), (48, w)]),
            (&mut self.p_flow_reg, Shader::FlowReg, &[(0, u), (32, s), (33, s), (34, s), (48, w)]),
            (&mut self.p_synth, Shader::Synth, &[(0, u), (32, s), (33, s), (34, s), (35, s), (48, w)]),
        ];
        for (pipe, shader, binds) in specs {
            if !make_pipe(&dev, pipe, shader, binds) {
                return false;
            }
        }
        if !self.make_gm_buffers() {
            lcat!(ERROR, TAG, "framegen: GM SSBO alloc failed — C1 disabled");
        }
        lcat!(
            INFO,
            TAG,
            "framegen init ok (queueFamily={}, 10 pipelines, model={}, C1 gm={}, C2 flow_reg={} iters={})",
            self.queue_family,
            self.cfg.model,
            self.cfg.gm_mode,
            self.cfg.fr_mode,
            self.cfg.fr_iters
        );
        true
    }

    /// C1: host-visible, coherent, persistently mapped SSBOs the LK reduce writes partials into.
    fn make_gm_buffers(&mut self) -> bool {
        let size = (GM_THREADS * GM_STRIDE * 4) as u64;
        for s in 0..GM_SLOTS {
            match make_buffer(&self.dev, &self.mem, size, vk::BufferUsageFlags::STORAGE_BUFFER) {
                Some(b) => {
                    // SAFETY: fresh mapping of `size` bytes owned by this FrameGen.
                    unsafe { std::ptr::write_bytes(b.ptr.0, 0, size as usize) };
                    self.gm_ssbo[s] = b;
                    self.gm_slot_valid[s] = false;
                }
                None => {
                    lcat!(ERROR, TAG, "vk fail: gm SSBO");
                    return false;
                }
            }
        }
        self.gm_buffers_ready = true;
        true
    }

    pub fn valid(&self) -> bool {
        !self.destroyed && self.ready
    }

    pub fn config(&self) -> &Config {
        &self.cfg
    }

    fn make_image(&self, e: vk::Extent2D, fmt: vk::Format, usage: vk::ImageUsageFlags) -> Option<WImg> {
        let dev = &self.dev;
        let ci = vk::ImageCreateInfo {
            image_type: vk::ImageType::TYPE_2D,
            format: fmt,
            extent: vk::Extent3D { width: e.width, height: e.height, depth: 1 },
            mip_levels: 1,
            array_layers: 1,
            samples: vk::SampleCountFlags::TYPE_1,
            tiling: vk::ImageTiling::OPTIMAL,
            usage,
            sharing_mode: vk::SharingMode::EXCLUSIVE,
            initial_layout: vk::ImageLayout::UNDEFINED,
            ..Default::default()
        };
        let mut img = WImg::default();
        // SAFETY: valid device; handles are returned or freed on failure.
        let ok = unsafe {
            (|| -> Option<()> {
                img.image = dev.create_image(&ci, None).ok()?;
                let mr = dev.get_image_memory_requirements(img.image);
                // Classic falls back to type 0 when no DEVICE_LOCAL type matches.
                let idx = find_memory_type(&self.mem, mr.memory_type_bits, vk::MemoryPropertyFlags::DEVICE_LOCAL).unwrap_or(0);
                let ai = vk::MemoryAllocateInfo { allocation_size: mr.size, memory_type_index: idx, ..Default::default() };
                img.mem = dev.allocate_memory(&ai, None).ok()?;
                dev.bind_image_memory(img.image, img.mem, 0).ok()?;
                let vi = vk::ImageViewCreateInfo {
                    image: img.image,
                    view_type: vk::ImageViewType::TYPE_2D,
                    format: fmt,
                    subresource_range: COLOR_RANGE,
                    ..Default::default()
                };
                img.view = dev.create_image_view(&vi, None).ok()?;
                Some(())
            })()
        };
        if ok.is_none() {
            lcat!(ERROR, TAG, "vk fail: makeImage {}x{} fmt {}", e.width, e.height, fmt.as_raw());
            destroy_image(dev, &mut img);
            return None;
        }
        Some(img)
    }

    fn destroy_size_resources(&mut self) {
        let dev = self.dev.clone();
        for v in [&mut self.pyr_a, &mut self.pyr_b, &mut self.pyr_as, &mut self.flow_lvl] {
            for i in v.iter_mut() {
                destroy_image(&dev, i);
            }
            v.clear();
        }
        for i in [&mut self.flow_exp_a, &mut self.flow_exp_b, &mut self.flow_reg_a, &mut self.flow_reg_b] {
            destroy_image(&dev, i);
        }
    }

    /// (Re)build per-resolution resources. `force` rebuilds at the same extent (perf preset).
    pub fn on_resize(&mut self, extent: vk::Extent2D, force: bool) -> bool {
        if !force && self.ready && extent.width == self.extent.width && extent.height == self.extent.height {
            return true;
        }
        if !self.pyr_a.is_empty() {
            // Classic frees the old size at once (its pass frames are always waited for); a frame
            // of the old size may still be on the GPU here.
            // SAFETY: valid device.
            let _ = unsafe { self.dev.device_wait_idle() };
        }
        self.destroy_size_resources();
        self.extent = extent;
        self.ready = false;
        let luma = vk::ImageUsageFlags::SAMPLED | vk::ImageUsageFlags::STORAGE;
        let flow = luma | vk::ImageUsageFlags::TRANSFER_DST;
        let reg = luma | vk::ImageUsageFlags::TRANSFER_SRC;
        let r32 = vk::Format::R32_SFLOAT;
        let f16 = vk::Format::R16G16B16A16_SFLOAT;
        let ff = self.flow_finest.max(0) as usize;
        let built = (|| -> Option<()> {
            for l in 0..LEVELS {
                let e = level_extent(extent, l);
                let a = self.make_image(e, r32, luma)?;
                self.pyr_a.push(a);
                let b = self.make_image(e, r32, luma)?;
                self.pyr_b.push(b);
                let f = self.make_image(e, f16, flow)?;
                self.flow_lvl.push(f);
            }
            self.pyr_as = vec![WImg::default(); LEVELS];
            for l in ff..LEVELS {
                let s = self.make_image(level_extent(extent, l), r32, luma)?;
                self.pyr_as[l] = s;
            }
            self.flow_exp_a = self.make_image(extent, f16, flow)?;
            self.flow_exp_b = self.make_image(extent, f16, flow)?;
            self.flow_reg_a = self.make_image(level_extent(extent, ff), f16, reg)?;
            self.flow_reg_b = self.make_image(level_extent(extent, ff), f16, reg)?;
            Some(())
        })();
        if built.is_none() {
            return false;
        }
        self.ready = true;
        lcat!(
            INFO,
            TAG,
            "framegen resized to {}x{} ({} pyramid levels, kFlowFinest={} perf_preset={})",
            extent.width,
            extent.height,
            LEVELS,
            self.flow_finest,
            self.cfg.perf_preset
        );
        true
    }

    /// Apply a config; a perf-preset change that moves the finest flow level while resources
    /// are live rebuilds them (fully live, no FG toggle needed).
    pub fn configure(&mut self, c: &Config) {
        self.cfg = *c;
        self.cfg.sanitize();
        let mut want = flow_finest_for_preset(self.cfg.perf_preset);
        let max_finest = LEVELS as i32 - 2;
        if want > max_finest {
            lcat!(
                ERROR,
                TAG,
                "perf-preset={} wants kFlowFinest={} but only {} pyramid levels exist (need >=2 solved) — clamping to {}",
                self.cfg.perf_preset,
                want,
                LEVELS,
                max_finest
            );
            want = max_finest;
        }
        if want < 1 {
            want = 1;
        }
        let prev = self.flow_finest;
        self.flow_finest = want;
        let live = self.flow_finest != prev && self.ready;
        lcat!(
            INFO,
            TAG,
            "perf-preset={} -> kFlowFinest={} (was {}) live-rebuild={} ready={}",
            self.cfg.perf_preset,
            self.flow_finest,
            prev,
            i32::from(live),
            i32::from(self.ready)
        );
        if !live {
            return;
        }
        // SAFETY: valid device; nothing may still use the old flow images or sets.
        let _ = unsafe { self.dev.device_wait_idle() };
        self.destroy_scratch();
        let e = self.extent;
        if !self.on_resize(e, true) {
            lcat!(ERROR, TAG, "perf-preset live rebuild: onResize FAILED at {}x{} — FG disabled until next resize", e.width, e.height);
        }
        self.gm_run = [0.0; 6];
        self.gm_slot_valid = [false; GM_SLOTS];
        self.gm_lin_at = [[0.0; 6]; GM_SLOTS];
        self.gm_have_est = false;
        self.gm_engaged = false;
        self.gm_stable_count = 0;
        self.gm_last_trans_px = 0.0;
        lcat!(INFO, TAG, "perf-preset live rebuild DONE (kFlowFinest={}, flow predictor reset)", self.flow_finest);
    }

    /// C1: read back one reduce SSBO, run one inverse-compositional LK step. Returns whether the
    /// global-motion pre-warp engages this frame.
    fn update_global_motion(&mut self, gm_slot: usize, full: vk::Extent2D) -> bool {
        self.gm_frames += 1;
        if !self.gm_buffers_ready || self.cfg.gm_mode == 2 {
            self.gm_engaged = false;
            self.gm_stable_count = 0;
            self.gm_run = [0.0; 6];
            self.gm_lin_at[gm_slot] = self.gm_run;
            self.gm_last_trans_px = 0.0;
            return false;
        }
        let mut good = false;
        if self.gm_slot_valid[gm_slot] {
            let mut part = vec![0.0f32; GM_THREADS * GM_STRIDE];
            // SAFETY: the mapping holds GM_THREADS*GM_STRIDE floats; this slot's reduce belongs to
            // a frame at least GM_SLOTS source frames old, which has completed (at most two
            // frames in flight), and its writes were made host-visible by a HOST barrier.
            unsafe {
                std::ptr::copy_nonoverlapping(self.gm_ssbo[gm_slot].ptr.0.cast::<f32>(), part.as_mut_ptr(), part.len())
            };
            let mut sums = [0.0f64; 32];
            for row in part.chunks_exact(GM_STRIDE) {
                for (k, v) in row.iter().enumerate() {
                    sums[k] += f64::from(*v);
                }
            }
            let coverage = sums[27];
            let lvlpx = f64::from((full.width >> GM_LEVEL) * (full.height >> GM_LEVEL));
            let min_cov = 0.03 * if lvlpx > 0.0 { lvlpx } else { 1.0 };
            if coverage > min_cov && coverage > 64.0 {
                let mut h = [[0.0f64; 6]; 6];
                let mut idx = 0;
                for r in 0..6 {
                    for c in r..6 {
                        h[r][c] = sums[idx];
                        h[c][r] = sums[idx];
                        idx += 1;
                    }
                }
                let mut b = [0.0f64; 6];
                b.copy_from_slice(&sums[21..27]);
                for (i, row) in h.iter_mut().enumerate() {
                    row[i] += 1e-3 * row[i] + 1e-9;
                }
                let mut dp = [0.0f64; 6];
                if chol_solve6(&h, &b, &mut dp) {
                    let bounded = dp[..4].iter().all(|v| v.abs() < 0.5) && dp[4].abs() < 0.25 && dp[5].abs() < 0.25;
                    if bounded {
                        let mlin = aff_from_params(&self.gm_lin_at[gm_slot]);
                        let md = aff_from_params(&dp);
                        if let Some(mdi) = inv_aff(&md) {
                            let pnew = params_from_aff(&mul_aff(&mlin, &mdi));
                            let sane = pnew[..4].iter().all(|v| v.abs() < 0.6) && pnew[4].abs() < 0.5 && pnew[5].abs() < 0.5;
                            if sane {
                                self.gm_run = pnew;
                                good = true;
                                self.gm_have_est = true;
                            }
                        }
                    }
                }
            }
        }
        if good {
            self.gm_stable_count += 1;
        } else {
            self.gm_stable_count = 0;
        }
        self.gm_engaged = match self.cfg.gm_mode {
            1 => self.gm_have_est,
            2 => false,
            _ => self.gm_stable_count >= 3,
        };
        self.gm_lin_at[gm_slot] = self.gm_run;
        self.gm_slot_valid[gm_slot] = true;
        let tx = self.gm_run[4] * f64::from(full.width);
        let ty = self.gm_run[5] * f64::from(full.height);
        self.gm_last_trans_px = (tx * tx + ty * ty).sqrt() as f32;
        self.gm_engaged
    }

    fn barrier(&self, cmd: vk::CommandBuffer, img: vk::Image, from: vk::ImageLayout, to: vk::ImageLayout) {
        let b = crate::vkutil::image_barrier(
            img,
            vk::AccessFlags::SHADER_WRITE,
            vk::AccessFlags::SHADER_READ | vk::AccessFlags::SHADER_WRITE,
            from,
            to,
        );
        // SAFETY: `cmd` is recording; `img` is a live image of this FrameGen.
        unsafe {
            self.dev.cmd_pipeline_barrier(
                cmd,
                vk::PipelineStageFlags::COMPUTE_SHADER,
                vk::PipelineStageFlags::COMPUTE_SHADER,
                vk::DependencyFlags::empty(),
                &[],
                &[],
                &[b],
            )
        };
    }

    fn disp(&self, cmd: vk::CommandBuffer, p: &Pipe, set: vk::DescriptorSet, e: vk::Extent2D) {
        // SAFETY: `cmd` is recording; pipeline, layout and set are live and compatible.
        unsafe {
            self.dev.cmd_bind_pipeline(cmd, vk::PipelineBindPoint::COMPUTE, p.pipeline);
            self.dev.cmd_bind_descriptor_sets(cmd, vk::PipelineBindPoint::COMPUTE, p.layout, 0, &[set], &[]);
            self.dev.cmd_dispatch(cmd, e.width.div_ceil(16), e.height.div_ceil(16), 1);
        }
    }

    /// Record the whole flow + synth graph for generated frame `gen` (0..3) into `cmd`.
    /// `prev_view`/`curr_view`: SAMPLED views of the two real frames (SHADER_READ_ONLY);
    /// `out_view`: STORAGE view of the target (GENERAL). `gm_slot` rotates per source frame.
    #[allow(clippy::too_many_arguments)]
    pub fn record(
        &mut self,
        cmd: vk::CommandBuffer,
        prev_view: vk::ImageView,
        curr_view: vk::ImageView,
        out_view: vk::ImageView,
        alpha: f32,
        gm_slot: usize,
        gen: usize,
    ) {
        if !self.valid() {
            return;
        }
        let gm_slot = if gm_slot >= GM_SLOTS { 0 } else { gm_slot };
        let gen = gen.min(GENS - 1);
        let m4 = self.cfg.model == 4;
        if !self.scratch.built || self.scratch.built_for != self.extent {
            self.destroy_scratch();
            if !self.ensure_scratch(m4) {
                lcat!(ERROR, TAG, "framegen: descriptor scratch could not be built; generation disabled");
                self.destroy_scratch();
                self.ready = false;
                return;
            }
        }
        let flow_p = if m4 { self.p_flow_m4 } else { self.p_flow };
        let expand_p = if m4 { self.p_expand_m4 } else { self.p_expand };
        let extent = self.extent;
        let dev = self.dev.clone();

        // C1: solve the global-motion affine (reads the SSBO of a completed frame).
        let engaged = self.update_global_motion(gm_slot, extent);
        let r = self.gm_run;
        let app = if engaged { [r[0], r[1], r[2], r[3], r[4], r[5]] } else { [0.0; 6] };
        let gm = [
            r[0] as f32,
            r[1] as f32,
            r[2] as f32,
            r[3] as f32,
            r[4] as f32,
            r[5] as f32,
            if engaged { 1.0 } else { 0.0 },
            0.0,
            app[0] as f32,
            app[1] as f32,
            app[2] as f32,
            app[3] as f32,
            app[4] as f32,
            app[5] as f32,
            0.0,
            0.0,
        ];
        // SAFETY: the slot's GMUBO mapping is 64 bytes; this slot's previous frame completed.
        unsafe { write_mapped(self.scratch.gm[gm_slot].ptr.0, &f32s_le(&gm)) };
        // Same test as the C++: the engaged state differs from the last one logged (-1 at the
        // start counts as "not engaged"), or every 300th call.
        if engaged != (self.last_eng == 1) || self.gm_frames % 300 == 0 {
            lcat!(
                INFO,
                TAG,
                "C1 global-motion: engaged={} mode={} stable={} transPx={:.1} (model={})",
                i32::from(engaged),
                self.cfg.gm_mode,
                self.gm_stable_count,
                self.gm_last_trans_px,
                self.cfg.model
            );
            self.last_eng = i32::from(engaged);
        }

        let su = self.cfg.synth_ubo(alpha);
        // SAFETY: 48-byte mapping of this (slot, generation)'s synth UBO, not in use on the GPU.
        unsafe { write_mapped(self.scratch.synth[gm_slot][gen].ptr.0, &f32s_le(&su)) };

        let sro = vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL;
        let cis = vk::DescriptorType::COMBINED_IMAGE_SAMPLER;
        let lin = self.linear;
        let synth_set = self.scratch.synth_sets[gm_slot][gen];
        write_img(&dev, self.scratch.luma_curr[gm_slot], 32, cis, curr_view, lin, sro);
        write_img(&dev, self.scratch.luma_prev[gm_slot], 32, cis, prev_view, lin, sro);
        write_img(&dev, synth_set, 32, cis, prev_view, lin, sro);
        write_img(&dev, synth_set, 33, cis, curr_view, lin, sro);
        write_img(&dev, synth_set, 48, vk::DescriptorType::STORAGE_IMAGE, out_view, vk::Sampler::null(), vk::ImageLayout::GENERAL);

        let und = vk::ImageLayout::UNDEFINED;
        let gen_l = vk::ImageLayout::GENERAL;
        let ff = self.flow_finest.max(0) as usize;
        // Internal images are fully recomputed every frame: discard-transition them to GENERAL.
        for i in self.pyr_a.iter().chain(self.pyr_b.iter()) {
            self.barrier(cmd, i.image, und, gen_l);
        }
        for l in ff..LEVELS {
            self.barrier(cmd, self.pyr_as[l].image, und, gen_l);
        }
        for i in [self.flow_exp_a, self.flow_exp_b, self.flow_reg_a, self.flow_reg_b] {
            self.barrier(cmd, i.image, und, gen_l);
        }
        // Reset the flow field to zero every frame (a carried predictor feeds spurious vectors
        // forward until the image melts).
        let zero = vk::ClearColorValue { float32: [0.0; 4] };
        for l in ff..LEVELS {
            let img = self.flow_lvl[l].image;
            let to_dst = crate::vkutil::image_barrier(img, vk::AccessFlags::empty(), vk::AccessFlags::TRANSFER_WRITE, und, vk::ImageLayout::TRANSFER_DST_OPTIMAL);
            let to_gen = crate::vkutil::image_barrier(
                img,
                vk::AccessFlags::TRANSFER_WRITE,
                vk::AccessFlags::SHADER_READ | vk::AccessFlags::SHADER_WRITE,
                vk::ImageLayout::TRANSFER_DST_OPTIMAL,
                gen_l,
            );
            // SAFETY: `cmd` is recording; `img` is this FrameGen's flow level.
            unsafe {
                dev.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::ALL_COMMANDS, vk::PipelineStageFlags::TRANSFER, vk::DependencyFlags::empty(), &[], &[], &[to_dst]);
                dev.cmd_clear_color_image(cmd, img, vk::ImageLayout::TRANSFER_DST_OPTIMAL, &zero, &[COLOR_RANGE]);
                dev.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::TRANSFER, vk::PipelineStageFlags::COMPUTE_SHADER, vk::DependencyFlags::empty(), &[], &[], &[to_gen]);
            }
        }

        // 1) luma of curr/prev at full res
        self.disp(cmd, &self.p_luma, self.scratch.luma_curr[gm_slot], level_extent(extent, 0));
        self.disp(cmd, &self.p_luma, self.scratch.luma_prev[gm_slot], level_extent(extent, 0));
        self.barrier(cmd, self.pyr_a[0].image, gen_l, gen_l);
        self.barrier(cmd, self.pyr_b[0].image, gen_l, gen_l);
        // 2) downsample pyramids
        for l in 1..LEVELS {
            self.disp(cmd, &self.p_down, self.scratch.down_a[l - 1], level_extent(extent, l));
            self.disp(cmd, &self.p_down, self.scratch.down_b[l - 1], level_extent(extent, l));
            self.barrier(cmd, self.pyr_a[l].image, gen_l, gen_l);
            self.barrier(cmd, self.pyr_b[l].image, gen_l, gen_l);
        }
        // 2b) C1: LK normal-equation reduce into this slot's SSBO, made visible to the host.
        let reduce_set = self.scratch.gm_reduce[gm_slot];
        if self.gm_buffers_ready && reduce_set != vk::DescriptorSet::null() {
            let mb = vk::MemoryBarrier { src_access_mask: vk::AccessFlags::SHADER_WRITE, dst_access_mask: vk::AccessFlags::HOST_READ, ..Default::default() };
            // SAFETY: `cmd` is recording; pipeline/set live.
            unsafe {
                dev.cmd_bind_pipeline(cmd, vk::PipelineBindPoint::COMPUTE, self.p_gm_reduce.pipeline);
                dev.cmd_bind_descriptor_sets(cmd, vk::PipelineBindPoint::COMPUTE, self.p_gm_reduce.layout, 0, &[reduce_set], &[]);
                dev.cmd_dispatch(cmd, (GM_THREADS / 64) as u32, 1, 1);
                dev.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::COMPUTE_SHADER, vk::PipelineStageFlags::HOST, vk::DependencyFlags::empty(), &[mb], &[], &[]);
            }
        }
        // 2c) C1: pre-warp the curr luma pyramid by the applied affine (identity = exact copy).
        for l in ff..LEVELS {
            if let Some(set) = self.scratch.gm_prewarp[gm_slot].get(l).copied() {
                self.disp(cmd, &self.p_gm_prewarp, set, level_extent(extent, l));
            }
            self.barrier(cmd, self.pyr_as[l].image, gen_l, gen_l);
        }
        // 3) coarse -> fine flow down to flowFinest
        for l in (ff..LEVELS).rev() {
            self.disp(cmd, &flow_p, self.scratch.flow_sets[l], level_extent(extent, l));
            self.barrier(cmd, self.flow_lvl[l].image, gen_l, gen_l);
        }
        // 3b) C2: TV-L1 regularisation of the finest field (off ⇒ flowLvl untouched).
        let fr_engaged = self.cfg.fr_mode != 2 && self.cfg.fr_iters > 0;
        if fr_engaged {
            let fe = level_extent(extent, ff);
            let fr = self.cfg.flow_reg_ubo();
            if self.scratch.last_flow_reg != Some(fr) {
                // SAFETY: 16-byte mapping; the values change only on a config change.
                unsafe { write_mapped(self.scratch.flow_reg.ptr.0, &f32s_le(&fr)) };
                self.scratch.last_flow_reg = Some(fr);
            }
            let mut last = self.flow_reg_a;
            for it in 0..self.cfg.fr_iters {
                let (set, out) = if it == 0 {
                    (self.scratch.flow_reg0, self.flow_reg_a)
                } else if it % 2 == 1 {
                    (self.scratch.flow_reg_ab, self.flow_reg_b)
                } else {
                    (self.scratch.flow_reg_ba, self.flow_reg_a)
                };
                self.disp(cmd, &self.p_flow_reg, set, fe);
                self.barrier(cmd, out.image, gen_l, gen_l);
                last = out;
            }
            let mb = vk::MemoryBarrier {
                src_access_mask: vk::AccessFlags::SHADER_READ | vk::AccessFlags::SHADER_WRITE,
                dst_access_mask: vk::AccessFlags::TRANSFER_READ | vk::AccessFlags::TRANSFER_WRITE,
                ..Default::default()
            };
            let region = vk::ImageCopy {
                src_subresource: COLOR_LAYERS,
                dst_subresource: COLOR_LAYERS,
                extent: vk::Extent3D { width: fe.width, height: fe.height, depth: 1 },
                ..Default::default()
            };
            let mb2 = vk::MemoryBarrier { src_access_mask: vk::AccessFlags::TRANSFER_WRITE, dst_access_mask: vk::AccessFlags::SHADER_READ, ..Default::default() };
            // SAFETY: `cmd` is recording; both images are this FrameGen's, in GENERAL.
            unsafe {
                dev.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::COMPUTE_SHADER, vk::PipelineStageFlags::TRANSFER, vk::DependencyFlags::empty(), &[mb], &[], &[]);
                dev.cmd_copy_image(cmd, last.image, gen_l, self.flow_lvl[ff].image, gen_l, &[region]);
                dev.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::TRANSFER, vk::PipelineStageFlags::COMPUTE_SHADER, vk::DependencyFlags::empty(), &[mb2], &[], &[]);
            }
        }
        let fe_i = i32::from(fr_engaged);
        if fe_i != self.last_fr || self.gm_frames % 300 == 0 {
            lcat!(
                INFO,
                TAG,
                "C2 flow-reg: engaged={} mode={} iters={} lambda={:.2} dt={:.2} edge={:.1} eps={:.3} (model={})",
                fe_i,
                self.cfg.fr_mode,
                self.cfg.fr_iters,
                self.cfg.fr_lambda,
                self.cfg.fr_dt,
                self.cfg.fr_edge,
                self.cfg.fr_eps,
                self.cfg.model
            );
            self.last_fr = fe_i;
        }
        // 4) expand finest solved flow -> fwd/bwd (+conf), + C1 add-back
        self.disp(cmd, &expand_p, self.scratch.expand_sets[gm_slot], level_extent(extent, 0));
        self.barrier(cmd, self.flow_exp_a.image, gen_l, gen_l);
        self.barrier(cmd, self.flow_exp_b.image, gen_l, gen_l);
        // 5) synthesise the interpolated frame
        self.disp(cmd, &self.p_synth, synth_set, level_extent(extent, 0));
    }

    fn make_ubo(&self, size: u64) -> Ubo {
        make_buffer(&self.dev, &self.mem, size, vk::BufferUsageFlags::UNIFORM_BUFFER).unwrap_or_default()
    }

    /// Lazily build per-size UBOs + descriptor sets; fixed (internal) bindings wired once.
    fn ensure_scratch(&mut self, m4: bool) -> bool {
        let dev = self.dev.clone();
        let mut s = Scratch::default();
        let gen_l = vk::ImageLayout::GENERAL;
        let cis = vk::DescriptorType::COMBINED_IMAGE_SAMPLER;
        let sto = vk::DescriptorType::STORAGE_IMAGE;
        let nul = vk::Sampler::null();
        let samp = self.linear;
        let ff = self.flow_finest.max(0) as usize;
        let p_flow = if m4 { self.p_flow_m4 } else { self.p_flow };
        let p_expand = if m4 { self.p_expand_m4 } else { self.p_expand };
        let cfg = self.cfg;

        for slot in s.synth.iter_mut() {
            for u in slot.iter_mut() {
                *u = self.make_ubo(SYNTH_UBO_SIZE);
            }
        }
        s.expand = self.make_ubo(FLOW_UBO_SIZE);
        // SAFETY (all write_mapped below): fresh mappings of the written sizes, not yet in use.
        unsafe { write_mapped(s.expand.ptr.0, &flow_ubo_bytes(cfg.flow_scale, 0, 0.6, 1.6)) };
        s.flow_reg = self.make_ubo(FLOW_REG_UBO_SIZE);
        let fr = cfg.flow_reg_ubo();
        unsafe { write_mapped(s.flow_reg.ptr.0, &f32s_le(&fr)) };
        s.last_flow_reg = Some(fr);
        for l in 0..LEVELS {
            let u = self.make_ubo(FLOW_UBO_SIZE);
            unsafe { write_mapped(u.ptr.0, &flow_ubo_bytes(cfg.flow_scale, l as u32, 0.6, 1.6)) };
            s.flow.push(u);
        }
        for g in s.gm.iter_mut() {
            *g = self.make_ubo(GM_UBO_SIZE);
            unsafe { write_mapped(g.ptr.0, &[0u8; 64]) };
        }
        // Store what exists so far so a failure below frees it.
        self.scratch = s;
        let s = &mut self.scratch;
        let all_ubos_ok = s.synth.iter().flatten().chain(s.flow.iter()).chain(s.gm.iter()).chain([&s.expand, &s.flow_reg]).all(|u| u.buf != vk::Buffer::null());
        if !all_ubos_ok {
            return false;
        }

        let pool = self.pool;
        let alloc = |layout: vk::DescriptorSetLayout| -> vk::DescriptorSet {
            let layouts = [layout];
            let ai = vk::DescriptorSetAllocateInfo::default().descriptor_pool(pool).set_layouts(&layouts);
            // SAFETY: valid device, pool and layout.
            unsafe { dev.allocate_descriptor_sets(&ai) }.ok().and_then(|v| v.first().copied()).unwrap_or_default()
        };
        let mut ok = true;
        let mut take = |set: vk::DescriptorSet| {
            ok &= set != vk::DescriptorSet::null();
            set
        };

        // luma sets: dst pyramid[0]; external src wired per frame
        for slot in 0..GM_SLOTS {
            s.luma_curr[slot] = take(alloc(self.p_luma.set_layout));
            s.luma_prev[slot] = take(alloc(self.p_luma.set_layout));
            write_img(&dev, s.luma_curr[slot], 48, sto, self.pyr_a[0].view, nul, gen_l);
            write_img(&dev, s.luma_prev[slot], 48, sto, self.pyr_b[0].view, nul, gen_l);
        }
        // downsample sets
        for l in 1..LEVELS {
            let a = take(alloc(self.p_down.set_layout));
            let b = take(alloc(self.p_down.set_layout));
            write_img(&dev, a, 32, cis, self.pyr_a[l - 1].view, samp, gen_l);
            write_img(&dev, a, 48, sto, self.pyr_a[l].view, nul, gen_l);
            write_img(&dev, b, 32, cis, self.pyr_b[l - 1].view, samp, gen_l);
            write_img(&dev, b, 48, sto, self.pyr_b[l].view, nul, gen_l);
            s.down_a.push(a);
            s.down_b.push(b);
        }
        // flow sets: predictor = coarser level (self at the coarsest); curr = stabilised pyramid
        // on the solved levels.
        for l in 0..LEVELS {
            let set = take(alloc(p_flow.set_layout));
            let pred = if l + 1 < LEVELS { l + 1 } else { l };
            let curr = if l >= ff { self.pyr_as[l].view } else { self.pyr_a[l].view };
            write_ubo(&dev, set, 0, vk::DescriptorType::UNIFORM_BUFFER, s.flow[l].buf, FLOW_UBO_SIZE);
            write_img(&dev, set, 32, cis, self.pyr_b[l].view, samp, gen_l);
            write_img(&dev, set, 33, cis, curr, samp, gen_l);
            write_img(&dev, set, 34, cis, self.flow_lvl[pred].view, samp, gen_l);
            write_img(&dev, set, 48, sto, self.flow_lvl[l].view, nul, gen_l);
            s.flow_sets.push(set);
        }
        // C1 reduce sets (prev = template, curr = image, both raw luma at the GM level)
        let gml = GM_LEVEL as usize;
        for slot in 0..GM_SLOTS {
            if self.gm_ssbo[slot].buf == vk::Buffer::null() {
                continue;
            }
            let set = take(alloc(self.p_gm_reduce.set_layout));
            write_ubo(&dev, set, 1, vk::DescriptorType::UNIFORM_BUFFER, s.gm[slot].buf, GM_UBO_SIZE);
            write_ubo(&dev, set, 16, vk::DescriptorType::STORAGE_BUFFER, self.gm_ssbo[slot].buf, vk::WHOLE_SIZE);
            write_img(&dev, set, 32, cis, self.pyr_b[gml].view, samp, gen_l);
            write_img(&dev, set, 33, cis, self.pyr_a[gml].view, samp, gen_l);
            s.gm_reduce[slot] = set;
        }
        // C1 prewarp sets (per slot, per solved level): raw curr in, stabilised out
        for slot in 0..GM_SLOTS {
            s.gm_prewarp[slot] = vec![vk::DescriptorSet::null(); LEVELS];
            for l in ff..LEVELS {
                let set = take(alloc(self.p_gm_prewarp.set_layout));
                write_ubo(&dev, set, 1, vk::DescriptorType::UNIFORM_BUFFER, s.gm[slot].buf, GM_UBO_SIZE);
                write_img(&dev, set, 32, cis, self.pyr_a[l].view, samp, gen_l);
                write_img(&dev, set, 48, sto, self.pyr_as[l].view, nul, gen_l);
                s.gm_prewarp[slot][l] = set;
            }
        }
        // expand sets (per slot): flow inputs fixed, binding 1 = the slot's GMUBO
        for slot in 0..GM_SLOTS {
            let set = take(alloc(p_expand.set_layout));
            write_ubo(&dev, set, 0, vk::DescriptorType::UNIFORM_BUFFER, s.expand.buf, FLOW_UBO_SIZE);
            write_ubo(&dev, set, 1, vk::DescriptorType::UNIFORM_BUFFER, s.gm[slot].buf, GM_UBO_SIZE);
            write_img(&dev, set, 32, cis, self.flow_lvl[ff].view, samp, gen_l);
            write_img(&dev, set, 48, sto, self.flow_exp_a.view, nul, gen_l);
            write_img(&dev, set, 49, sto, self.flow_exp_b.view, nul, gen_l);
            s.expand_sets[slot] = set;
        }
        // C2 flow-reg sets: f0 = flowLvl[F], luma = prev luma at F; u ping-pongs A <-> B
        s.flow_reg0 = take(alloc(self.p_flow_reg.set_layout));
        s.flow_reg_ab = take(alloc(self.p_flow_reg.set_layout));
        s.flow_reg_ba = take(alloc(self.p_flow_reg.set_layout));
        for set in [s.flow_reg0, s.flow_reg_ab, s.flow_reg_ba] {
            write_ubo(&dev, set, 0, vk::DescriptorType::UNIFORM_BUFFER, s.flow_reg.buf, FLOW_REG_UBO_SIZE);
            write_img(&dev, set, 33, cis, self.flow_lvl[ff].view, samp, gen_l);
            write_img(&dev, set, 34, cis, self.pyr_b[ff].view, samp, gen_l);
        }
        write_img(&dev, s.flow_reg0, 32, cis, self.flow_lvl[ff].view, samp, gen_l);
        write_img(&dev, s.flow_reg0, 48, sto, self.flow_reg_a.view, nul, gen_l);
        write_img(&dev, s.flow_reg_ab, 32, cis, self.flow_reg_a.view, samp, gen_l);
        write_img(&dev, s.flow_reg_ab, 48, sto, self.flow_reg_b.view, nul, gen_l);
        write_img(&dev, s.flow_reg_ba, 32, cis, self.flow_reg_b.view, samp, gen_l);
        write_img(&dev, s.flow_reg_ba, 48, sto, self.flow_reg_a.view, nul, gen_l);
        // synth sets (per slot, per generated frame): flow inputs fixed; prev/curr/out per frame.
        // GENERAL for the flow images: they stay GENERAL for the whole record().
        for slot in 0..GM_SLOTS {
            for g in 0..GENS {
                let set = take(alloc(self.p_synth.set_layout));
                write_ubo(&dev, set, 0, vk::DescriptorType::UNIFORM_BUFFER, s.synth[slot][g].buf, SYNTH_UBO_SIZE);
                write_img(&dev, set, 34, cis, self.flow_exp_a.view, samp, gen_l);
                write_img(&dev, set, 35, cis, self.flow_exp_b.view, samp, gen_l);
                s.synth_sets[slot][g] = set;
            }
        }
        s.built_for = self.extent;
        s.built = ok;
        ok
    }

    /// Free the scratch (UBOs + every set, by resetting the pool). The caller made the device
    /// idle (or no frame using it is pending).
    fn destroy_scratch(&mut self) {
        let dev = self.dev.clone();
        let s = &mut self.scratch;
        let ubos = s.synth.iter_mut().flatten().chain(s.flow.iter_mut()).chain(s.gm.iter_mut());
        for u in ubos {
            free_buffer(&dev, u);
        }
        free_buffer(&dev, &mut s.expand);
        free_buffer(&dev, &mut s.flow_reg);
        if self.pool != vk::DescriptorPool::null() {
            // SAFETY: no pending command buffer uses these sets (see above).
            let _ = unsafe { dev.reset_descriptor_pool(self.pool, vk::DescriptorPoolResetFlags::empty()) };
        }
        self.scratch = Scratch::default();
    }

    /// `FrameGen::destroy`: wait idle, free everything. Idempotent.
    pub fn destroy(&mut self) {
        if self.destroyed {
            return;
        }
        self.destroyed = true;
        let dev = self.dev.clone();
        // SAFETY: valid device; idle before freeing.
        let _ = unsafe { dev.device_wait_idle() };
        self.destroy_size_resources();
        for p in [
            &mut self.p_luma,
            &mut self.p_down,
            &mut self.p_flow,
            &mut self.p_flow_m4,
            &mut self.p_expand,
            &mut self.p_expand_m4,
            &mut self.p_synth,
            &mut self.p_gm_reduce,
            &mut self.p_gm_prewarp,
            &mut self.p_flow_reg,
        ] {
            destroy_pipe(&dev, p);
        }
        for b in self.gm_ssbo.iter_mut() {
            free_buffer(&dev, b);
        }
        self.gm_buffers_ready = false;
        self.destroy_scratch();
        // SAFETY: handles belong to `dev` and are idle.
        unsafe {
            if self.pool != vk::DescriptorPool::null() {
                dev.destroy_descriptor_pool(self.pool, None);
            }
            if self.linear != vk::Sampler::null() {
                dev.destroy_sampler(self.linear, None);
            }
        }
        self.pool = vk::DescriptorPool::null();
        self.linear = vk::Sampler::null();
        self.ready = false;
    }
}

impl Drop for FrameGen {
    fn drop(&mut self) {
        self.destroy();
    }
}

// ---- free helpers --------------------------------------------------------------------------

fn make_pipe(dev: &ash::Device, p: &mut Pipe, shader: Shader, binds: &[(u32, vk::DescriptorType)]) -> bool {
    let lb: Vec<vk::DescriptorSetLayoutBinding> = binds
        .iter()
        .map(|(b, t)| vk::DescriptorSetLayoutBinding {
            binding: *b,
            descriptor_type: *t,
            descriptor_count: 1,
            stage_flags: vk::ShaderStageFlags::COMPUTE,
            ..Default::default()
        })
        .collect();
    let words = words_from_le(shaders::bytes(shader));
    // SAFETY: valid device; every created handle is stored in `p` (freed by destroy_pipe).
    unsafe {
        let Ok(sl) = dev.create_descriptor_set_layout(&vk::DescriptorSetLayoutCreateInfo::default().bindings(&lb), None) else {
            lcat!(ERROR, TAG, "vk fail: buildSetLayout");
            return false;
        };
        p.set_layout = sl;
        let Ok(m) = dev.create_shader_module(&vk::ShaderModuleCreateInfo::default().code(&words), None) else {
            lcat!(ERROR, TAG, "vk fail: CreateShaderModule");
            return false;
        };
        p.module = m;
        let sls = [p.set_layout];
        let Ok(l) = dev.create_pipeline_layout(&vk::PipelineLayoutCreateInfo::default().set_layouts(&sls), None) else {
            lcat!(ERROR, TAG, "vk fail: CreatePipelineLayout");
            return false;
        };
        p.layout = l;
        let stage = vk::PipelineShaderStageCreateInfo::default().stage(vk::ShaderStageFlags::COMPUTE).module(p.module).name(c"main");
        let ci = vk::ComputePipelineCreateInfo::default().stage(stage).layout(p.layout);
        match dev.create_compute_pipelines(vk::PipelineCache::null(), &[ci], None) {
            Ok(v) => match v.first() {
                Some(pl) => p.pipeline = *pl,
                None => return false,
            },
            Err(_) => {
                lcat!(ERROR, TAG, "vk fail: CreateComputePipelines");
                return false;
            }
        }
    }
    true
}

fn destroy_pipe(dev: &ash::Device, p: &mut Pipe) {
    // SAFETY: handles belong to `dev` and are idle; null handles are skipped.
    unsafe {
        if p.pipeline != vk::Pipeline::null() {
            dev.destroy_pipeline(p.pipeline, None);
        }
        if p.layout != vk::PipelineLayout::null() {
            dev.destroy_pipeline_layout(p.layout, None);
        }
        if p.set_layout != vk::DescriptorSetLayout::null() {
            dev.destroy_descriptor_set_layout(p.set_layout, None);
        }
        if p.module != vk::ShaderModule::null() {
            dev.destroy_shader_module(p.module, None);
        }
    }
    *p = Pipe::default();
}

fn destroy_image(dev: &ash::Device, i: &mut WImg) {
    // SAFETY: handles belong to `dev` and are idle; null handles are skipped.
    unsafe {
        if i.view != vk::ImageView::null() {
            dev.destroy_image_view(i.view, None);
        }
        if i.image != vk::Image::null() {
            dev.destroy_image(i.image, None);
        }
        if i.mem != vk::DeviceMemory::null() {
            dev.free_memory(i.mem, None);
        }
    }
    *i = WImg::default();
}

/// Host-visible + coherent buffer, persistently mapped (Classic `makeUbo` / gm SSBO).
fn make_buffer(dev: &ash::Device, mem: &vk::PhysicalDeviceMemoryProperties, size: u64, usage: vk::BufferUsageFlags) -> Option<Ubo> {
    let mut u = Ubo::default();
    let bi = vk::BufferCreateInfo { size, usage, sharing_mode: vk::SharingMode::EXCLUSIVE, ..Default::default() };
    // SAFETY: valid device; handles are returned or freed on failure.
    let ok = unsafe {
        (|| -> Option<()> {
            u.buf = dev.create_buffer(&bi, None).ok()?;
            let mr = dev.get_buffer_memory_requirements(u.buf);
            let want = vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_COHERENT;
            let idx = find_memory_type(mem, mr.memory_type_bits, want).unwrap_or(0);
            let ai = vk::MemoryAllocateInfo { allocation_size: mr.size, memory_type_index: idx, ..Default::default() };
            u.mem = dev.allocate_memory(&ai, None).ok()?;
            dev.bind_buffer_memory(u.buf, u.mem, 0).ok()?;
            u.ptr = Mapped(dev.map_memory(u.mem, 0, size, vk::MemoryMapFlags::empty()).ok()?.cast());
            Some(())
        })()
    };
    if ok.is_none() {
        free_buffer(dev, &mut u);
        return None;
    }
    Some(u)
}

fn free_buffer(dev: &ash::Device, u: &mut Ubo) {
    // SAFETY: handles belong to `dev` and are idle; null handles are skipped.
    unsafe {
        if !u.ptr.0.is_null() {
            dev.unmap_memory(u.mem);
        }
        if u.buf != vk::Buffer::null() {
            dev.destroy_buffer(u.buf, None);
        }
        if u.mem != vk::DeviceMemory::null() {
            dev.free_memory(u.mem, None);
        }
    }
    *u = Ubo::default();
}

fn write_img(dev: &ash::Device, set: vk::DescriptorSet, binding: u32, ty: vk::DescriptorType, view: vk::ImageView, sampler: vk::Sampler, layout: vk::ImageLayout) {
    if set == vk::DescriptorSet::null() {
        return;
    }
    let info = [vk::DescriptorImageInfo { sampler, image_view: view, image_layout: layout }];
    let w = vk::WriteDescriptorSet::default().dst_set(set).dst_binding(binding).descriptor_type(ty).image_info(&info);
    // SAFETY: live set; no pending command buffer uses it (per-slot sets, see module docs).
    unsafe { dev.update_descriptor_sets(&[w], &[]) };
}

fn write_ubo(dev: &ash::Device, set: vk::DescriptorSet, binding: u32, ty: vk::DescriptorType, buf: vk::Buffer, range: u64) {
    if set == vk::DescriptorSet::null() {
        return;
    }
    let info = [vk::DescriptorBufferInfo { buffer: buf, offset: 0, range }];
    let w = vk::WriteDescriptorSet::default().dst_set(set).dst_binding(binding).descriptor_type(ty).buffer_info(&info);
    // SAFETY: live set and buffer; set not in use by a pending command buffer.
    unsafe { dev.update_descriptor_sets(&[w], &[]) };
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn presets_map_to_flow_levels() {
        assert_eq!(flow_finest_for_preset(0), 1);
        assert_eq!(flow_finest_for_preset(1), 2);
        assert_eq!(flow_finest_for_preset(2), 3);
        assert_eq!(flow_finest_for_preset(9), 2);
    }

    #[test]
    fn level_extents_never_reach_zero() {
        let e = vk::Extent2D { width: 1280, height: 720 };
        assert_eq!(level_extent(e, 6), vk::Extent2D { width: 20, height: 11 });
        assert_eq!(level_extent(vk::Extent2D { width: 3, height: 2 }, 4), vk::Extent2D { width: 1, height: 1 });
    }

    #[test]
    fn cholesky_solves_spd() {
        let mut a = [[0.0; 6]; 6];
        for (i, row) in a.iter_mut().enumerate() {
            for (j, v) in row.iter_mut().enumerate() {
                *v = if i == j { 4.0 } else { 1.0 / (1.0 + (i + j) as f64) };
            }
        }
        let xs = [1.0, -2.0, 0.5, 3.0, 0.0, -1.0];
        let mut b = [0.0; 6];
        for i in 0..6 {
            b[i] = (0..6).map(|j| a[i][j] * xs[j]).sum();
        }
        let mut x = [0.0; 6];
        assert!(chol_solve6(&a, &b, &mut x));
        for i in 0..6 {
            assert!((x[i] - xs[i]).abs() < 1e-12, "{i}: {} vs {}", x[i], xs[i]);
        }
        let zero = [[0.0; 6]; 6];
        assert!(!chol_solve6(&zero, &b, &mut x), "not positive-definite");
    }

    #[test]
    fn affine_round_trip() {
        let p = [0.01, -0.02, 0.03, 0.04, 0.1, -0.05];
        let m = aff_from_params(&p);
        for (a, b) in params_from_aff(&m).iter().zip(p) {
            assert!((a - b).abs() < 1e-15);
        }
        let mi = inv_aff(&m).unwrap_or([[0.0; 3]; 3]);
        let id = mul_aff(&m, &mi);
        for i in 0..3 {
            for j in 0..3 {
                let e = if i == j { 1.0 } else { 0.0 };
                assert!((id[i][j] - e).abs() < 1e-12);
            }
        }
        let singular = [[0.0; 3]; 3];
        assert!(inv_aff(&singular).is_none());
    }
}
