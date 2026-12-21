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

pub(crate) mod cache;
mod chain;
mod common;
mod pacer;
pub(crate) mod probe;
mod shaders;

use ash::vk;

use crate::log::{lcat, INFO, WARN};
use crate::vkutil::{image_barrier, COLOR_LAYERS};
pub(crate) use common::Ctx;
use common::MAX_TARGETS;

const TAG: &str = "LsfgEngine";
const REQUIRED_FRAMES: u64 = 2;
const RECURRENCE_FRAMES: u32 = 2;
const TELEMETRY_INTERVAL: u64 = 120;
const FLOW_SCALE_MIN: f32 = 0.25;
const FLOW_SCALE_MAX: f32 = 1.0;
const FLOW_SCALE_STEPS: f32 = 20.0;
const MAX_GENERATIONS: usize = 3;

pub(crate) struct Engine {
    ctx: Ctx,
    shaders: Option<shaders::Shaders>,
    chain: Option<chain::Chain>,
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
    /// Build the 25 shader modules from the app's cache. None when the cache does not yield all
    /// of them. `spirv_target`: highest SPIR-V the device accepts (1.6 on this path).
    pub fn init(ctx: Ctx, cache_path: &str, spirv_target: u32) -> Option<Engine> {
        if cache_path.is_empty() {
            return None;
        }
        let Some(sh) = shaders::Shaders::new(&ctx, cache_path, spirv_target) else {
            lcat!(WARN, TAG, "shader cache at {} did not yield all modules", cache_path);
            return None;
        };
        lcat!(INFO, TAG, "frame generation shaders ready");
        Some(Engine {
            ctx,
            shaders: Some(sh),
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

    pub fn configure(&mut self, multiplier: u32, target_rate: u32, flow_scale: f32, refresh: f32) {
        self.pacer.config.multiplier = multiplier;
        self.pacer.config.target_rate = target_rate;
        self.pacer.config.refresh_rate = refresh;
        self.flow_scale = flow_scale.clamp(FLOW_SCALE_MIN, FLOW_SCALE_MAX);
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

    fn needs_rebuild(&self, w: u32, h: u32, fmt: vk::Format) -> bool {
        if self.unavailable {
            return false;
        }
        self.chain.is_none()
            || self.built_extent.width != w
            || self.built_extent.height != h
            || self.built_format != fmt
            || self.built_flow_scale != self.effective_flow_scale(w)
    }

    pub fn prepare(&mut self, w: u32, h: u32, fmt: vk::Format) -> bool {
        if self.unavailable || self.shaders.is_none() {
            return false;
        }
        if w == 0 || h == 0 || fmt == vk::Format::UNDEFINED {
            return false;
        }
        if !self.needs_rebuild(w, h, fmt) {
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
        let built = match &self.shaders {
            Some(sh) => chain::Chain::new(self.ctx.clone(), sh, vk::Extent2D { width: w, height: h }, fmt, scale),
            None => None,
        };
        let Some(c) = built else {
            // A device that cannot build the chain reports unsupported once and stops trying.
            lcat!(WARN, TAG, "chain build failed at {}x{}; frame generation unavailable", w, h);
            self.unavailable = true;
            return false;
        };
        self.chain = Some(c);
        self.built_extent = vk::Extent2D { width: w, height: h };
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
        let Some(chain) = self.chain.as_mut() else { return };
        let count = self.frame_count;
        self.frame_count += 1;
        self.last_count = count;
        self.last_generations = generations as usize;
        let keep = keep_history && self.generating;
        let need_history = generations > 0 || self.prime_history || keep;
        if need_history {
            if let Some(dst) = chain.input(count).copied() {
                let id = chain.input_id(count);
                copy_presented_frame(&self.ctx.dev, cmd, source, dst.image, dst.layout, vk::Extent2D { width: w, height: h });
                chain.set_input_layout(id, vk::ImageLayout::GENERAL);
                self.last_copied = count;
                self.have_copied = true;
            }
        }
        // The shared chain is 24 of the 25 shaders; running it while producing nothing would
        // spend almost the whole cost of frame generation for no frames - except on a frame pacing
        // left out, whose pyramid the next frame's generation reads.
        if self.warm && (generations > 0 || keep) {
            chain.dispatch_shared(cmd, count);
        }
    }

    /// Synthesise generated frame `generation` into `target_view`/`target_image`.
    #[allow(clippy::too_many_arguments)]
    pub fn generate_into(&mut self, cmd: vk::CommandBuffer, generation: u32, target_index: u32, image: vk::Image, view: vk::ImageView, w: u32, h: u32) {
        let Some(chain) = self.chain.as_mut() else { return };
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

    pub fn forget_targets(&mut self) {
        if let Some(c) = self.chain.as_mut() {
            c.forget_targets();
        }
    }
}

impl Drop for Engine {
    fn drop(&mut self) {
        // Chain first (pipelines), then the modules, as the C++ destructor.
        self.chain = None;
        if let Some(mut sh) = self.shaders.take() {
            sh.destroy(&self.ctx.dev);
        }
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
