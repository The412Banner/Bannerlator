// SPDX-License-Identifier: GPL-3.0-or-later
//! LSFG Native: the compositor's handle on the Lossless Scaling frame-generation chain (Rust port
//! of `winlator/lsfg/lsfg_engine.{h,cpp}`, ported from WinNative's vkr_lsfg.cpp,
//! GPL-3.0-or-later, LSFG port credited to Camille LaVey / the Eden Emulator Project, following
//! upstream lsfg-vk by PancakeTAS).
//!
//! Interpolation produces frames that belong BETWEEN N-1 and N, so the generated frames are
//! presented first and the real frame N one slot later; that one output interval is the
//! unavoidable cost of interpolating rather than extrapolating.
//!
//! The probe governor of the C++ engine is not ported: it is off on this path
//! (`governorEnabled_ = false`), so accepted generations are what the pacer plans and the
//! thermal reading is -1, as in Classic.
//!
//! Two models run on the same pacer, input copy and history rules: LSFG 3.1 (`chain`) and
//! LSFG 4 (`chain4`, Lossless Scaling 3.3+, ported from MAKO). Which one runs is the app's
//! "LSFG model" (Auto = LSFG 4 when the cache has it) or `BANNER_LSFG_MODEL`; a change rebuilds
//! the chain on the next frame.

pub(crate) mod cache;
mod chain;
pub(crate) mod chain4;
mod common;
mod pacer;
pub(crate) mod probe;
mod shaders;

use ash::vk;

use crate::controls::{self, LSFG_MODEL_3_1, LSFG_MODEL_4};
use crate::log::{fglog, lcat, INFO, WARN};
use crate::vkutil::{image_barrier, COLOR_LAYERS};
use cache::{Lsfg4State, SPIRV_15};
pub(crate) use common::{Ctx, Lsfg4Caps};
use common::MAX_TARGETS;

const TAG: &str = "LsfgEngine";
const REQUIRED_FRAMES: u64 = 2;
const RECURRENCE_FRAMES: u32 = 2;
const TELEMETRY_INTERVAL: u64 = 120;
const FLOW_SCALE_MIN: f32 = 0.25;
const FLOW_SCALE_MAX: f32 = 1.0;
const FLOW_SCALE_STEPS: f32 = 20.0;
const MAX_GENERATIONS: usize = 3;

/// Which chain runs.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Model {
    V31,
    V4,
}

impl Model {
    pub fn name(self) -> &'static str {
        match self {
            Model::V31 => "LSFG 3.1",
            Model::V4 => "LSFG 4",
        }
    }
    /// `controls::stats` code: 31 / 40.
    pub fn code(self) -> u32 {
        match self {
            Model::V31 => 31,
            Model::V4 => 40,
        }
    }
}

/// The model to run for the app's choice `want` and whether LSFG 4 can run here
/// (`Err(why)` = it cannot). The second value is the reason a request was not met.
pub(crate) fn resolve_model(want: i32, lsfg4: Result<(), &str>) -> (Model, Option<String>) {
    match (want, lsfg4) {
        (LSFG_MODEL_3_1, _) => (Model::V31, None),
        (_, Ok(())) => (Model::V4, None),
        (LSFG_MODEL_4, Err(why)) => (Model::V31, Some(format!("LSFG 4 was asked for but cannot run ({why}); LSFG 3.1 runs"))),
        (_, Err(why)) => (Model::V31, Some(format!("Auto runs LSFG 3.1: {why}"))),
    }
}

/// LSFG 4's SPIR-V from the cache, kept until its pipelines exist.
struct Lsfg4Source {
    fp32: Vec<(u32, Vec<u32>)>,
    fp16: Vec<(u32, Vec<u32>)>,
    state: Lsfg4State,
    fp16_abi: u32,
}

enum Built {
    V31(chain::Chain),
    V4(chain4::Chain4),
}

pub(crate) struct Engine {
    ctx: Ctx,
    shaders: Option<shaders::Shaders>,
    spirv_target: u32,
    cache_path: String,
    lsfg4: Option<Lsfg4Source>,
    lsfg4_state: Lsfg4State,
    lsfg4_fp16_in_cache: usize,
    lsfg4_fp16_abi: u32,
    pipes4: Option<chain4::Pipelines>,
    pipes4_fp16: bool,
    /// Why LSFG 4 stopped for this engine (pipelines or a chain build failed).
    lsfg4_failed: Option<String>,
    want_model: i32,
    /// `BANNER_LSFG4_FP16` allows half precision (read when the engine configures).
    fp16_env: bool,
    /// LSFG 4 refined levels ("motion detail", 1..3) and barrier mode, read when configured.
    refined: u32,
    precise_barriers: bool,
    overlap: bool,
    built_refined: u32,
    built_precise: bool,
    built_overlap: bool,
    /// LSFG 3.1 runs its half-precision shaders (`BANNER_LSFG31_FP16=1`).
    v31_fp16: bool,
    built_model: Model,
    model_said: Option<String>,
    chain: Option<Built>,
    pacer: pacer::Pacer,
    plan: pacer::Plan,
    built_extent: vk::Extent2D,
    peak_guest: vk::Extent2D,
    built_format: vk::Format,
    built_flow_scale: f32,
    flow_scale: f32,
    presented_rate: f32,
    frame_count: u64,
    last_copied: u64,
    have_copied: bool,
    prime_history: bool,
    prime_log_count: u64,
    last_count: u64,
    last_generations: usize,
    plan_calls: u64,
    warm_streak: u32,
    warm: bool,
    generating: bool,
    unavailable: bool,
}

/// Copy the just-composed frame into the chain's input ring (`copyPresentedFrame`). `source` is
/// in GENERAL; it goes to TRANSFER_SRC for the copy and back.
fn copy_presented_frame(
    dev: &ash::Device,
    cmd: vk::CommandBuffer,
    source: vk::Image,
    dst: vk::Image,
    dst_layout: vk::ImageLayout,
    extent: vk::Extent2D,
) {
    let before = [
        image_barrier(
            source,
            vk::AccessFlags::COLOR_ATTACHMENT_WRITE,
            vk::AccessFlags::TRANSFER_READ,
            vk::ImageLayout::GENERAL,
            vk::ImageLayout::TRANSFER_SRC_OPTIMAL,
        ),
        image_barrier(
            dst,
            vk::AccessFlags::SHADER_READ,
            vk::AccessFlags::TRANSFER_WRITE,
            dst_layout,
            vk::ImageLayout::TRANSFER_DST_OPTIMAL,
        ),
    ];
    let region = vk::ImageCopy {
        src_subresource: COLOR_LAYERS,
        dst_subresource: COLOR_LAYERS,
        extent: vk::Extent3D { width: extent.width, height: extent.height, depth: 1 },
        ..Default::default()
    };
    let after = [
        image_barrier(
            source,
            vk::AccessFlags::TRANSFER_READ,
            vk::AccessFlags::COLOR_ATTACHMENT_WRITE,
            vk::ImageLayout::TRANSFER_SRC_OPTIMAL,
            vk::ImageLayout::GENERAL,
        ),
        image_barrier(
            dst,
            vk::AccessFlags::TRANSFER_WRITE,
            vk::AccessFlags::SHADER_READ,
            vk::ImageLayout::TRANSFER_DST_OPTIMAL,
            vk::ImageLayout::GENERAL,
        ),
    ];
    let gfx = vk::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT | vk::PipelineStageFlags::COMPUTE_SHADER;
    // SAFETY: `cmd` is recording; `source` is the caller's live input image (TRANSFER_SRC usage,
    // at least `extent`), `dst` a live chain input image of exactly `extent`.
    unsafe {
        dev.cmd_pipeline_barrier(cmd, gfx, vk::PipelineStageFlags::TRANSFER, vk::DependencyFlags::empty(), &[], &[], &before);
        dev.cmd_copy_image(
            cmd,
            source,
            vk::ImageLayout::TRANSFER_SRC_OPTIMAL,
            dst,
            vk::ImageLayout::TRANSFER_DST_OPTIMAL,
            &[region],
        );
        dev.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::TRANSFER, gfx, vk::DependencyFlags::empty(), &[], &[], &after);
    }
}

impl Engine {
    /// Build the 25 shader modules of the 3.1 chain from the app's cache and keep its LSFG 4
    /// SPIR-V (its pipelines are made when LSFG 4 first runs). None when the cache does not yield
    /// the 3.1 chain. `spirv_target`: highest SPIR-V the device accepts (1.6 on this path).
    pub fn init(ctx: Ctx, cache_path: &str, spirv_target: u32) -> Option<Engine> {
        if cache_path.is_empty() {
            return None;
        }
        let want_half31 = std::env::var("BANNER_LSFG31_FP16").is_ok_and(|v| v.trim() == "1");
        let half31 = want_half31 && ctx.lsfg4.float16;
        let Some((sh, set, half31_used)) = shaders::Shaders::new(&ctx, cache_path, spirv_target, half31) else {
            lcat!(WARN, TAG, "shader cache at {} did not yield all modules", cache_path);
            return None;
        };
        let v31_fp16 = half31_used > 0;
        if want_half31 {
            fglog!(
                "LSFG 3.1: BANNER_LSFG31_FP16=1: {}",
                if v31_fp16 {
                    format!("{half31_used} of 25 shaders run half precision (255 and 256 stay full)")
                } else if !ctx.lsfg4.float16 {
                    "the driver has no shaderFloat16; full precision".to_owned()
                } else {
                    "the shader cache has no half-precision 3.1 shaders; full precision".to_owned()
                }
            );
        }
        let lsfg4_state = set.lsfg4_state;
        let lsfg4_fp16_in_cache = set.lsfg4_fp16.len();
        let lsfg4_fp16_abi = set.fp16_abi;
        let lsfg4 = set.lsfg4_complete().then(|| Lsfg4Source {
            fp32: set.lsfg4.into_iter().map(|m| (m.id, m.words)).collect(),
            fp16: set.lsfg4_fp16.into_iter().map(|m| (m.id, m.words)).collect(),
            state: lsfg4_state,
            fp16_abi: lsfg4_fp16_abi,
        });
        lcat!(INFO, TAG, "frame generation shaders ready (LSFG 4: {}, {} half-precision)", lsfg4_state.why_not(), lsfg4_fp16_in_cache);
        Some(Engine {
            ctx,
            shaders: Some(sh),
            spirv_target,
            cache_path: cache_path.to_owned(),
            lsfg4,
            lsfg4_state,
            lsfg4_fp16_in_cache,
            lsfg4_fp16_abi,
            pipes4: None,
            pipes4_fp16: false,
            lsfg4_failed: None,
            want_model: controls::LSFG_MODEL_AUTO,
            fp16_env: controls::fp16_allowed(),
            refined: controls::lsfg4_refined(),
            precise_barriers: precise_barriers_on(),
            overlap: overlap_on(),
            built_refined: 0,
            built_precise: true,
            built_overlap: true,
            v31_fp16: v31_fp16,
            built_model: Model::V31,
            model_said: None,
            chain: None,
            pacer: pacer::Pacer::default(),
            plan: pacer::Plan::default(),
            built_extent: vk::Extent2D::default(),
            peak_guest: vk::Extent2D::default(),
            built_format: vk::Format::UNDEFINED,
            built_flow_scale: 0.0,
            flow_scale: 1.0,
            presented_rate: 0.0,
            frame_count: 0,
            last_copied: 0,
            have_copied: false,
            prime_history: false,
            prime_log_count: 0,
            last_count: 0,
            last_generations: 0,
            plan_calls: 0,
            warm_streak: 0,
            warm: false,
            generating: false,
            unavailable: false,
        })
    }

    pub fn unavailable(&self) -> bool {
        self.unavailable
    }

    pub fn configure(&mut self, multiplier: u32, target_rate: u32, flow_scale: f32, refresh: f32, model: i32) {
        self.pacer.config.multiplier = multiplier;
        self.pacer.config.target_rate = target_rate;
        self.pacer.config.refresh_rate = refresh;
        self.flow_scale = flow_scale.clamp(FLOW_SCALE_MIN, FLOW_SCALE_MAX);
        self.fp16_env = controls::fp16_allowed();
        self.refined = controls::lsfg4_refined();
        self.precise_barriers = precise_barriers_on();
        self.overlap = overlap_on();
        if model != self.want_model {
            self.want_model = model;
            self.model_said = None;
            fglog!(
                "LSFG model: {}{}",
                controls::model_name(model),
                if controls::lsfg_model_from_env() { " (BANNER_LSFG_MODEL)" } else { "" }
            );
        }
    }

    /// Whether LSFG 4 can run on input format `fmt`, and why not.
    fn lsfg4_usable(&self, fmt: vk::Format) -> Result<(), String> {
        if let Some(why) = &self.lsfg4_failed {
            return Err(why.clone());
        }
        if self.lsfg4.is_none() && self.pipes4.is_none() {
            return Err(self.lsfg4_state.why_not().to_owned());
        }
        if self.spirv_target < SPIRV_15 {
            return Err("the device takes no SPIR-V 1.5".to_owned());
        }
        if let Some(f) = self.ctx.lsfg4.missing_format {
            return Err(format!("the driver cannot write format {} without a declared format", f.as_raw()));
        }
        if fmt == vk::Format::R16G16B16A16_SFLOAT && !self.ctx.lsfg4.rgba16f {
            return Err("the driver cannot write the FP16 HDR picture without a declared format".to_owned());
        }
        Ok(())
    }

    /// Half precision for LSFG 4, and the reason when it is off.
    fn lsfg4_fp16(&self) -> (bool, &'static str) {
        if !self.fp16_env {
            (false, "BANNER_LSFG4_FP16=0")
        } else if !self.ctx.lsfg4.float16 {
            (false, "the driver has no shaderFloat16")
        } else if self.lsfg4_fp16_in_cache == 0 {
            if self.lsfg4_fp16_abi == 0 {
                (false, "the shader cache was built without liblsfg4fp16.so")
            } else {
                (false, "the shader cache has no half-precision shaders")
            }
        } else {
            (true, "")
        }
    }

    /// Make the 32 LSFG 4 pipelines (once; again only when the precision changes). False when
    /// they cannot be made (LSFG 4 then stops for this engine).
    fn ensure_pipes4(&mut self) -> bool {
        let (fp16, why) = self.lsfg4_fp16();
        if self.pipes4.is_some() && self.pipes4_fp16 == fp16 {
            return true;
        }
        if let Some(mut old) = self.pipes4.take() {
            // SAFETY: valid device; idle before the old pipelines are freed.
            let _ = unsafe { self.ctx.dev.device_wait_idle() };
            old.destroy(&self.ctx);
        }
        if self.lsfg4.is_none() {
            // Dropped after the first pipelines were made: read it again from the cache.
            if let Ok(set) = cache::load(&self.cache_path) {
                if set.lsfg4_complete() {
                    self.lsfg4 = Some(Lsfg4Source {
                        fp32: set.lsfg4.into_iter().map(|m| (m.id, m.words)).collect(),
                        fp16: set.lsfg4_fp16.into_iter().map(|m| (m.id, m.words)).collect(),
                        state: set.lsfg4_state,
                        fp16_abi: set.fp16_abi,
                    });
                }
            }
        }
        let Some(src) = self.lsfg4.as_ref() else {
            self.lsfg4_failed = Some("its shaders are no longer in the cache".to_owned());
            return false;
        };
        let started = std::time::Instant::now();
        let only = controls::fp16_only();
        if let Some(ids) = &only {
            fglog!("LSFG 4: half precision limited to stages {:?} (BANNER_LSFG4_FP16_ONLY)", ids);
        }
        let words = chain4::Words { fp32: &src.fp32, fp16: &src.fp16, fp16_only: only.as_deref() };
        let p = match chain4::Pipelines::new(&self.ctx, &words, fp16) {
            Ok(p) => p,
            Err(why) => {
                fglog!("LSFG 4 cannot run: {}; LSFG 3.1 runs for the rest of the session", why);
                self.lsfg4_failed = Some(why);
                return false;
            }
        };
        let ms = started.elapsed().as_millis();
        let precision = if p.half > 0 {
            format!("half precision on {} of 32 stages (401, 404 and 432 stay full precision by design)", p.half)
        } else {
            format!("full precision ({})", if fp16 { "no stage took its half-precision shader" } else { why })
        };
        fglog!(
            "LSFG 4: 32 pipelines made in {} ms, {}{} (cache: {} of 32 stages in half precision, built {} liblsfg4fp16.so, state {:?})",
            ms,
            precision,
            if p.refused > 0 { format!(", {} half-precision pipelines refused by the driver ran full precision", p.refused) } else { String::new() },
            self.lsfg4_fp16_in_cache,
            if src.fp16_abi != 0 { "with" } else { "without" },
            src.state
        );
        self.pipes4_fp16 = fp16;
        self.pipes4 = Some(p);
        // The pipelines keep what they need; the words are read again only on a precision change.
        self.lsfg4 = None;
        true
    }



    pub fn set_guest_extent(&mut self, w: u32, h: u32) {
        if w == 0 || h == 0 {
            return;
        }
        self.peak_guest.width = self.peak_guest.width.max(w);
        self.peak_guest.height = self.peak_guest.height.max(h);
    }

    pub fn set_presented_rate(&mut self, fps: f32) {
        self.presented_rate = fps;
    }

    /// The flow pyramid is the expensive part, so its resolution is scaled relative to the
    /// largest guest surface seen.
    fn effective_flow_scale(&self, width: u32) -> f32 {
        if width == 0 || self.peak_guest.width == 0 {
            return self.flow_scale;
        }
        let ratio = self.peak_guest.width as f32 / width as f32;
        let stepped = (ratio * FLOW_SCALE_STEPS).ceil() / FLOW_SCALE_STEPS;
        stepped.min(self.flow_scale).clamp(FLOW_SCALE_MIN, FLOW_SCALE_MAX)
    }

    fn needs_rebuild(&self, w: u32, h: u32, fmt: vk::Format, model: Model) -> bool {
        if self.unavailable {
            return false;
        }
        self.chain.is_none()
            || self.built_extent.width != w
            || self.built_extent.height != h
            || self.built_format != fmt
            || self.built_flow_scale != self.effective_flow_scale(w)
            || self.built_model != model
            || (model == Model::V4 && (self.built_refined != self.refined || self.built_precise != self.precise_barriers || self.built_overlap != self.overlap))
            || (model == Model::V4 && self.pipes4.is_some() && self.pipes4_fp16 != self.lsfg4_fp16().0)
    }

    pub fn prepare(&mut self, w: u32, h: u32, fmt: vk::Format) -> bool {
        if self.unavailable || self.shaders.is_none() {
            return false;
        }
        if w == 0 || h == 0 || fmt == vk::Format::UNDEFINED {
            return false;
        }
        let usable = self.lsfg4_usable(fmt);
        let (mut model, why) = resolve_model(self.want_model, usable.as_ref().map(|_| ()).map_err(|e| e.as_str()));
        if self.model_said != why {
            if let Some(w) = &why {
                fglog!("{}", w);
            }
            self.model_said = why;
        }
        if !self.needs_rebuild(w, h, fmt, model) {
            return self.chain.is_some();
        }
        let scale = self.effective_flow_scale(w);
        // The old chain goes first: its owner (the bridge) has no frame of this engine in flight
        // here except the current, not yet submitted one, so wait for the queue like the C++
        // destructor's callers do.
        if self.chain.is_some() {
            // SAFETY: valid device; idle before the old chain's objects are freed.
            let _ = unsafe { self.ctx.dev.device_wait_idle() };
        }
        self.chain = None;
        let extent = vk::Extent2D { width: w, height: h };
        let mut built = None;
        if model == Model::V4 {
            if self.ensure_pipes4() {
                if let Some(p) = self.pipes4.as_ref() {
                    let opts = chain4::Opts {
                        flow_scale: scale,
                        refined: self.refined,
                        secondary: secondary_on(),
                        precise_barriers: self.precise_barriers,
                        overlap: self.overlap,
                    };
                    built = chain4::Chain4::new(self.ctx.clone(), p, extent, fmt, opts).map(Built::V4);
                }
                if built.is_none() {
                    self.lsfg4_failed = Some(format!("its chain could not be built at {w}x{h}"));
                    fglog!("LSFG 4: the chain could not be built at {}x{}; LSFG 3.1 runs for the rest of the session", w, h);
                }
            }
            if built.is_none() {
                model = Model::V31;
            }
        }
        if built.is_none() {
            built = match &self.shaders {
                Some(sh) => chain::Chain::new(self.ctx.clone(), sh, extent, fmt, scale).map(Built::V31),
                None => None,
            };
        }
        let Some(c) = built else {
            // A device that cannot build the chain reports unsupported once and stops trying.
            lcat!(WARN, TAG, "chain build failed at {}x{}; frame generation unavailable", w, h);
            self.unavailable = true;
            controls::publish_running_model(0, false);
            return false;
        };
        let detail = match &c {
            Built::V4(c4) => {
                let g = c4.graph();
                let (bars, global) = c4.barrier_counts();
                format!(
                    "motion {}x{}, {} pyramid levels ({} refined = motion detail), {} dispatches per real frame ({} for history only), {} barriers per real frame ({}, {}), prepass {}",
                    g.flow.width,
                    g.flow.height,
                    g.levels,
                    g.refined,
                    g.prepass[0].len(),
                    g.history[0],
                    bars,
                    if self.precise_barriers { format!("precise, {global} full") } else { "full, BANNER_LSFG4_BARRIERS=global".to_owned() },
                    if self.overlap { "independent passes together" } else { "BANNER_LSFG4_ORDER=chain" },
                    if c4.replayed() { "recorded once and replayed" } else { "recorded every frame" }
                )
            }
            Built::V31(_) => "25 shaders".to_owned(),
        };
        self.chain = Some(c);
        self.built_model = model;
        self.built_refined = self.refined;
        self.built_precise = self.precise_barriers;
        self.built_overlap = self.overlap;
        let fp16 = match model {
            Model::V4 => self.pipes4.as_ref().is_some_and(|p| p.half > 0),
            Model::V31 => self.v31_fp16,
        };
        controls::publish_running_model(model.code(), fp16);
        fglog!(
            "LSFG Native runs {} ({}) at {}x{}, flow {}x{} (scale {:.2}), {}",
            model.name(),
            if fp16 {
                "half precision"
            } else {
                "full precision"
            },
            w,
            h,
            (w as f32 * scale) as u32,
            (h as f32 * scale) as u32,
            scale,
            detail
        );
        self.built_extent = extent;
        self.built_format = fmt;
        self.built_flow_scale = scale;
        self.frame_count = 0;
        self.last_copied = 0;
        self.have_copied = false;
        self.prime_history = false;
        self.plan_calls = 0;
        self.warm_streak = 0;
        self.warm = false;
        self.generating = false;
        self.pacer.reset();
        lcat!(
            INFO,
            TAG,
            "chain built at {}x{}, flow {}x{} scale {:.2} (preset {:.2}, guest {}x{})",
            w,
            h,
            (w as f32 * scale) as u32,
            (h as f32 * scale) as u32,
            scale,
            self.flow_scale,
            self.peak_guest.width,
            self.peak_guest.height
        );
        true
    }

    fn history_fresh(&self) -> bool {
        self.have_copied && self.last_copied + 1 == self.frame_count
    }

    /// How many frames to generate for this source frame (0 until warm).
    pub fn plan(&mut self, capacity: u32, source_frames: u64) -> u32 {
        if self.unavailable || self.chain.is_none() {
            return 0;
        }
        self.plan = self.pacer.plan((capacity as usize).min(MAX_GENERATIONS), source_frames);
        self.warm = self.plan.warm && self.frame_count + 1 >= REQUIRED_FRAMES;
        self.warm_streak = if self.warm { self.warm_streak + 1 } else { 0 };
        self.generating = self.warm && self.warm_streak >= RECURRENCE_FRAMES && self.plan.generations > 0;

        // The ring is only seeded while generating, so the first frame after a gap would
        // interpolate against a stale slot: spend it priming the ring instead.
        self.prime_history = false;
        if self.generating && !self.history_fresh() {
            self.prime_history = true;
            self.generating = false;
            if self.prime_log_count % 60 == 0 {
                lcat!(
                    INFO,
                    TAG,
                    "priming the input ring (last copied frame {}, now at {})",
                    if self.have_copied { self.last_copied } else { 0 },
                    self.frame_count
                );
            }
            self.prime_log_count += 1;
        }

        if self.plan_calls % TELEMETRY_INTERVAL == 0 {
            let s = self.pacer.stats();
            let wanted = s.source_rate * (self.plan.generations + 1) as f32;
            lcat!(INFO, TAG, "presented={:.1} fps (measured at the swapchain)", self.presented_rate);
            lcat!(
                INFO,
                TAG,
                "pace gen={} max={} cap={} guest={:.1} loop={:.1} refresh={:.1} target={:.0} slots={:.2} drawn={} needs={:.1}Hz{}{}",
                self.plan.generations,
                self.pacer.max_generations(),
                capacity,
                s.source_rate,
                s.loop_rate,
                s.refresh_rate,
                s.target_rate,
                s.slots,
                s.last_drawn,
                wanted,
                if s.refresh_rate > 0.0 && wanted > s.refresh_rate + 1.0 { " PANEL-BOUND" } else { "" },
                if s.rates_settled {
                    if self.warm {
                        ""
                    } else {
                        " cold"
                    }
                } else {
                    " sampling"
                }
            );
        }
        self.plan_calls += 1;
        if self.generating {
            self.plan.generations as u32
        } else {
            0
        }
    }

    /// Take the composed frame as input (copied only when generating or priming) and run the
    /// shared part of the chain when generating. `keep_history` = this frame was planned to
    /// generate but pacing left its generated frames out: it is copied and runs the shared part
    /// anyway, so the next frame's history (input ring and flow pyramid) is this frame and it can
    /// generate at once instead of spending itself on priming.
    pub fn process(&mut self, cmd: vk::CommandBuffer, source: vk::Image, w: u32, h: u32, generations: u32, keep_history: bool) {
        let Engine { chain, pipes4, ctx, .. } = self;
        let Some(built) = chain.as_mut() else { return };
        let count = self.frame_count;
        self.frame_count += 1;
        self.last_count = count;
        self.last_generations = generations as usize;
        let keep = keep_history && self.generating;
        let need_history = generations > 0 || self.prime_history || keep;
        let extent = vk::Extent2D { width: w, height: h };
        match built {
            Built::V31(chain) => {
                if need_history {
                    if let Some(dst) = chain.input(count).copied() {
                        let id = chain.input_id(count);
                        copy_presented_frame(&ctx.dev, cmd, source, dst.image, dst.layout, extent);
                        chain.set_input_layout(id, vk::ImageLayout::GENERAL);
                        self.last_copied = count;
                        self.have_copied = true;
                    }
                }
                // The shared chain is 24 of the 25 shaders; running it while producing nothing would
                // spend almost the whole cost of frame generation for no frames - except on a frame
                // pacing left out, whose pyramid the next frame's generation reads.
                if self.warm && (generations > 0 || keep) {
                    chain.dispatch_shared(cmd, count);
                }
            }
            Built::V4(chain) => {
                // The next frame's motion reads this frame's copy, pyramid and features, so a frame
                // that primes the history or was left out by pacing runs that part (401, 402 and
                // the features, 1 + 6 per level of the dispatches); motion, UI detection and
                // occlusion only run when this frame generates.
                let Some(pipes) = pipes4.as_ref() else { return };
                if need_history {
                    if let Some((id, image, layout)) = chain.input(count) {
                        copy_presented_frame(&ctx.dev, cmd, source, image, layout, extent);
                        chain.set_input_layout(id, vk::ImageLayout::GENERAL);
                        self.last_copied = count;
                        self.have_copied = true;
                        chain.dispatch_prepass(cmd, pipes, count, !(self.warm && generations > 0));
                    }
                }
            }
        }
    }

    /// Synthesise generated frame `generation` into `target_view`/`target_image`.
    #[allow(clippy::too_many_arguments)]
    pub fn generate_into(&mut self, cmd: vk::CommandBuffer, generation: u32, target_index: u32, image: vk::Image, view: vk::ImageView, w: u32, h: u32) {
        let Engine { chain, pipes4, .. } = self;
        match chain.as_mut() {
            Some(Built::V31(chain)) => {
                if target_index as usize >= MAX_TARGETS {
                    return;
                }
                chain.set_target(self.last_generations, generation as usize, target_index as usize, view);
                chain.dispatch_generation(
                    cmd,
                    self.last_count,
                    self.last_generations,
                    generation as usize,
                    target_index as usize,
                    image,
                    vk::Extent2D { width: w, height: h },
                );
            }
            Some(Built::V4(chain)) => {
                let Some(pipes) = pipes4.as_ref() else { return };
                if target_index as usize >= chain4::MAX_TARGETS || self.last_generations == 0 {
                    return;
                }
                chain.dispatch_output(cmd, pipes, self.last_count, self.last_generations, generation as usize, target_index as usize, view);
            }
            None => {}
        }
    }

    /// What runs: "LSFG 4 (half precision, motion detail 3)" / "LSFG 3.1".
    pub fn label(&self) -> String {
        match &self.chain {
            Some(Built::V4(c)) => format!(
                "LSFG 4 ({} precision, motion detail {}, {} barriers{}, flow {:.2}, {}x{})",
                if self.pipes4.as_ref().is_some_and(|p| p.half > 0) { "half" } else { "full" },
                c.graph().refined,
                if self.built_precise { "precise" } else { "global" },
                if self.built_overlap { ", overlapped" } else { "" },
                self.built_flow_scale,
                self.built_extent.width,
                self.built_extent.height
            ),
            Some(Built::V31(_)) => format!(
                "LSFG 3.1 ({} precision, flow {:.2}, {}x{})",
                if self.v31_fp16 { "half" } else { "full" },
                self.built_flow_scale,
                self.built_extent.width,
                self.built_extent.height
            ),
            None => "LSFG Native".to_owned(),
        }
    }

    pub fn forget_targets(&mut self) {
        match self.chain.as_mut() {
            Some(Built::V31(c)) => c.forget_targets(),
            Some(Built::V4(c)) => c.forget_targets(),
            None => {}
        }
    }
}

/// `BANNER_LSFG4_SECONDARY=0`: record LSFG 4's prepass into every frame instead of replaying it.
fn secondary_on() -> bool {
    std::env::var("BANNER_LSFG4_SECONDARY").map_or(true, |v| v.trim() != "0")
}

/// `BANNER_LSFG4_ORDER=chain`: LSFG 4's pass groups one after another (MAKO's order) instead of
/// the independent ones together. The picture is the same.
fn overlap_on() -> bool {
    std::env::var("BANNER_LSFG4_ORDER").map_or(true, |v| v.trim() != "chain")
}

/// `BANNER_LSFG4_BARRIERS=global`: one full memory barrier per batch (the first round's way)
/// instead of the precise per-batch barriers.
fn precise_barriers_on() -> bool {
    std::env::var("BANNER_LSFG4_BARRIERS").map_or(true, |v| v.trim() != "global")
}

impl Drop for Engine {
    fn drop(&mut self) {
        // Chain first (pipelines), then the modules, as the C++ destructor.
        self.chain = None;
        if let Some(mut p) = self.pipes4.take() {
            p.destroy(&self.ctx);
        }
        if let Some(mut sh) = self.shaders.take() {
            sh.destroy(&self.ctx.dev);
        }
        controls::publish_running_model(0, false);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn flow(peak: u32, flow_scale: f32, width: u32) -> f32 {
        let ratio = peak as f32 / width as f32;
        let stepped = (ratio * FLOW_SCALE_STEPS).ceil() / FLOW_SCALE_STEPS;
        stepped.min(flow_scale).clamp(FLOW_SCALE_MIN, FLOW_SCALE_MAX)
    }

    #[test]
    fn model_choice_and_fallback() {
        use controls::LSFG_MODEL_AUTO;
        assert_eq!(resolve_model(LSFG_MODEL_AUTO, Ok(())), (Model::V4, None));
        assert_eq!(resolve_model(LSFG_MODEL_4, Ok(())), (Model::V4, None));
        assert_eq!(resolve_model(LSFG_MODEL_3_1, Ok(())), (Model::V31, None));
        assert_eq!(resolve_model(LSFG_MODEL_3_1, Err("x")), (Model::V31, None));
        let (m, why) = resolve_model(LSFG_MODEL_AUTO, Err("no shaders"));
        assert_eq!(m, Model::V31);
        assert_eq!(why.as_deref(), Some("Auto runs LSFG 3.1: no shaders"));
        let (m, why) = resolve_model(LSFG_MODEL_4, Err("no shaders"));
        assert_eq!(m, Model::V31);
        assert!(why.is_some_and(|w| w.starts_with("LSFG 4 was asked for")));
        assert_eq!((Model::V31.code(), Model::V4.code()), (31, 40));
    }

    #[test]
    fn flow_scale_steps_with_the_guest() {
        // Game size (new order): peak == width → the preset.
        assert_eq!(flow(1280, 0.8, 1280), 0.8);
        // Upscaled output twice the game width (Classic order): halved, stepped by 1/20.
        assert_eq!(flow(1280, 0.8, 2560), 0.5);
        assert_eq!(flow(1280, 1.0, 1920), (0.6666667f32 * 20.0).ceil() / 20.0);
        // Never below 0.25.
        assert_eq!(flow(100, 1.0, 4000), 0.25);
    }
}
