// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The412Banner (win-fg, see licenses/LICENSE.win-fg). Model 3 optical flow
// adapted from AMD FidelityFX SDK FSR3 Optical Flow, MIT (licenses/NOTICE_FIDELITYFX_OPTICALFLOW.md).
//! Win-FG Native: win-fg running inside the compositor behind the same contract as the LSFG
//! engine (Rust port of `winlator/winfg/winfg_engine.{h,cpp}`):
//!   prepare(w, h, format) / plan(capacity) / process(cmd, source, …) / generate_into(…).
//! Its own two-slot input ring holds prev and curr (copied every frame); the chain samples them
//! as SHADER_READ_ONLY and writes the output through a GENERAL storage view.

pub(crate) mod config;
mod framegen;
pub(crate) mod shaders;

use std::sync::Arc;

use ash::vk;

use crate::log::{lcat, ERROR, INFO};
use crate::vkutil::{find_memory_type, image_barrier, COLOR_LAYERS, COLOR_RANGE};
use config::Config;
use framegen::{FrameGen, GM_SLOTS};

const TAG: &str = "win-fg";
const MAX_GENERATIONS: u32 = 3;

/// Interpolation position of generated frame `k` of `n`. 2x synthesises at 0.35, not 0.5: biased
/// towards prev to cut the double-exposure ghost on HUD/text (the proven guest-layer tuning).
/// 3x/4x are evenly spaced.
pub(crate) fn alpha_for(k: u32, n: u32) -> f32 {
    if n <= 1 {
        return 0.35;
    }
    (k + 1) as f32 / (n + 1) as f32
}

#[derive(Clone, Copy, Default)]
struct Slot {
    img: vk::Image,
    mem: vk::DeviceMemory,
    view: vk::ImageView,
    valid: bool,
}

pub(crate) struct Engine {
    dev: Arc<ash::Device>,
    mem: vk::PhysicalDeviceMemoryProperties,
    fg: FrameGen,
    cfg: Config,
    unavailable: bool,
    ring: [Slot; 2],
    curr: usize,
    history: u32,
    gm_slot: usize,
    built_w: u32,
    built_h: u32,
    built_fmt: vk::Format,
    frames: u64,
}

impl Engine {
    /// `Engine::init`. None when the chain cannot be built (logged).
    pub fn init(dev: Arc<ash::Device>, mem: vk::PhysicalDeviceMemoryProperties, queue_family: u32) -> Option<Engine> {
        let Some(fg) = FrameGen::new(dev.clone(), mem, queue_family) else {
            lcat!(ERROR, TAG, "native: FrameGen::init failed");
            return None;
        };
        lcat!(INFO, TAG, "native: chain ready (10 pipelines, embedded shaders)");
        Some(Engine {
            dev,
            mem,
            fg,
            cfg: Config::default(),
            unavailable: false,
            ring: [Slot::default(); 2],
            curr: 0,
            history: 0,
            gm_slot: 0,
            built_w: 0,
            built_h: 0,
            built_fmt: vk::Format::UNDEFINED,
            frames: 0,
        })
    }

    pub fn valid(&self) -> bool {
        self.fg.valid() && !self.unavailable
    }
    pub fn unavailable(&self) -> bool {
        self.unavailable
    }

    /// model 3/4, perf preset 0..2, flow scale - the drawer's win-fg knobs.
    pub fn configure(&mut self, multiplier: u32, model: i32, perf_preset: i32, flow_scale: f32) {
        self.cfg.enabled = true;
        self.cfg.multiplier = multiplier.max(2) as i32;
        self.cfg.model = if model == 3 { 3 } else { 4 };
        self.cfg.perf_preset = perf_preset.clamp(0, 2);
        self.cfg.flow_scale = flow_scale.clamp(0.25, 1.0);
        let c = self.cfg;
        self.fg.configure(&c);
    }

    pub fn prepare(&mut self, w: u32, h: u32, fmt: vk::Format) -> bool {
        if self.unavailable || w == 0 || h == 0 || fmt == vk::Format::UNDEFINED {
            return false;
        }
        if self.built_w == w && self.built_h == h && self.built_fmt == fmt && self.fg.valid() {
            return true;
        }
        if !self.fg.on_resize(vk::Extent2D { width: w, height: h }, false) {
            lcat!(ERROR, TAG, "native: onResize {}x{} failed; frame generation unavailable", w, h);
            self.unavailable = true;
            return false;
        }
        self.destroy_ring();
        for i in 0..2 {
            match self.make_slot(w, h, fmt) {
                Some(s) => self.ring[i] = s,
                None => {
                    self.destroy_ring();
                    self.unavailable = true;
                    return false;
                }
            }
        }
        self.built_w = w;
        self.built_h = h;
        self.built_fmt = fmt;
        self.history = 0;
        self.curr = 0;
        self.frames = 0;
        let c = self.fg.config();
        lcat!(
            INFO,
            TAG,
            "native: built {}x{} fmt={} model={} preset={} flow={:.2}",
            w,
            h,
            fmt.as_raw(),
            c.model,
            c.perf_preset,
            c.flow_scale
        );
        true
    }

    /// 0 until there is a previous frame to interpolate from.
    pub fn plan(&self, capacity: u32) -> u32 {
        if !self.valid() || self.history < 2 {
            return 0;
        }
        let want = (self.cfg.multiplier - 1).max(0) as u32;
        want.min(capacity).min(MAX_GENERATIONS)
    }

    /// Copy the composed frame into the ring as "curr" (the other slot is "prev").
    pub fn process(&mut self, cmd: vk::CommandBuffer, source: vk::Image, w: u32, h: u32) {
        if !self.valid() {
            return;
        }
        self.curr = 1 - self.curr;
        let dst = self.ring[self.curr].img;
        let pre = [
            image_barrier(
                source,
                vk::AccessFlags::COLOR_ATTACHMENT_WRITE | vk::AccessFlags::SHADER_WRITE,
                vk::AccessFlags::TRANSFER_READ,
                vk::ImageLayout::GENERAL,
                vk::ImageLayout::TRANSFER_SRC_OPTIMAL,
            ),
            image_barrier(dst, vk::AccessFlags::empty(), vk::AccessFlags::TRANSFER_WRITE, vk::ImageLayout::UNDEFINED, vk::ImageLayout::TRANSFER_DST_OPTIMAL),
        ];
        let region = vk::ImageCopy {
            src_subresource: COLOR_LAYERS,
            dst_subresource: COLOR_LAYERS,
            extent: vk::Extent3D { width: w, height: h, depth: 1 },
            ..Default::default()
        };
        let post = [
            image_barrier(
                source,
                vk::AccessFlags::TRANSFER_READ,
                vk::AccessFlags::COLOR_ATTACHMENT_WRITE | vk::AccessFlags::TRANSFER_READ,
                vk::ImageLayout::TRANSFER_SRC_OPTIMAL,
                vk::ImageLayout::GENERAL,
            ),
            image_barrier(
                dst,
                vk::AccessFlags::TRANSFER_WRITE,
                vk::AccessFlags::SHADER_READ,
                vk::ImageLayout::TRANSFER_DST_OPTIMAL,
                vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL,
            ),
        ];
        let gfx = vk::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT | vk::PipelineStageFlags::COMPUTE_SHADER;
        // SAFETY: `cmd` is recording; `source` is the caller's live input (TRANSFER_SRC usage,
        // at least w x h), `dst` this engine's ring slot of exactly w x h.
        unsafe {
            self.dev.cmd_pipeline_barrier(cmd, gfx, vk::PipelineStageFlags::TRANSFER, vk::DependencyFlags::empty(), &[], &[], &pre);
            self.dev.cmd_copy_image(
                cmd,
                source,
                vk::ImageLayout::TRANSFER_SRC_OPTIMAL,
                dst,
                vk::ImageLayout::TRANSFER_DST_OPTIMAL,
                &[region],
            );
            self.dev.cmd_pipeline_barrier(
                cmd,
                vk::PipelineStageFlags::TRANSFER,
                gfx | vk::PipelineStageFlags::TRANSFER,
                vk::DependencyFlags::empty(),
                &[],
                &[],
                &post,
            );
        }
        self.ring[self.curr].valid = true;
        if self.history < 2 {
            self.history += 1;
        }
        self.frames += 1;
    }

    /// Synthesise generated frame `generation` of `count` into the storage view (GENERAL).
    pub fn generate_into(&mut self, cmd: vk::CommandBuffer, generation: u32, count: u32, target: vk::Image, view: vk::ImageView) {
        if !self.valid() || self.history < 2 {
            return;
        }
        let prev = self.ring[1 - self.curr];
        let curr = self.ring[self.curr];
        if !prev.valid || !curr.valid {
            return;
        }
        let to_write = image_barrier(
            target,
            vk::AccessFlags::TRANSFER_READ | vk::AccessFlags::SHADER_READ,
            vk::AccessFlags::SHADER_WRITE,
            vk::ImageLayout::GENERAL,
            vk::ImageLayout::GENERAL,
        );
        // SAFETY: `cmd` is recording; `target` is the caller's live ring image in GENERAL.
        unsafe {
            self.dev.cmd_pipeline_barrier(
                cmd,
                vk::PipelineStageFlags::TRANSFER | vk::PipelineStageFlags::COMPUTE_SHADER,
                vk::PipelineStageFlags::COMPUTE_SHADER,
                vk::DependencyFlags::empty(),
                &[],
                &[],
                &[to_write],
            )
        };
        // The gm slot indexes the C1 SSBO read back on the CPU GM_SLOTS frames later; rotating per
        // source frame keeps a slot from being read while its reduce is still in flight.
        self.fg.record(cmd, prev.view, curr.view, view, alpha_for(generation, count), self.gm_slot, generation as usize);
        if generation + 1 == count {
            self.gm_slot = (self.gm_slot + 1) % GM_SLOTS;
        }
    }

    fn make_slot(&self, w: u32, h: u32, fmt: vk::Format) -> Option<Slot> {
        let dev = &self.dev;
        let ii = vk::ImageCreateInfo {
            image_type: vk::ImageType::TYPE_2D,
            extent: vk::Extent3D { width: w, height: h, depth: 1 },
            mip_levels: 1,
            array_layers: 1,
            format: fmt,
            tiling: vk::ImageTiling::OPTIMAL,
            initial_layout: vk::ImageLayout::UNDEFINED,
            usage: vk::ImageUsageFlags::SAMPLED | vk::ImageUsageFlags::TRANSFER_DST,
            samples: vk::SampleCountFlags::TYPE_1,
            sharing_mode: vk::SharingMode::EXCLUSIVE,
            ..Default::default()
        };
        let mut s = Slot::default();
        // SAFETY: valid device; handles are returned or freed on failure.
        let ok = unsafe {
            (|| -> Option<()> {
                s.img = dev.create_image(&ii, None).ok()?;
                let req = dev.get_image_memory_requirements(s.img);
                // Classic falls back to type 0.
                let idx = find_memory_type(&self.mem, req.memory_type_bits, vk::MemoryPropertyFlags::DEVICE_LOCAL).unwrap_or(0);
                let ai = vk::MemoryAllocateInfo { allocation_size: req.size, memory_type_index: idx, ..Default::default() };
                s.mem = dev.allocate_memory(&ai, None).ok()?;
                let _ = dev.bind_image_memory(s.img, s.mem, 0);
                let vi = vk::ImageViewCreateInfo {
                    image: s.img,
                    view_type: vk::ImageViewType::TYPE_2D,
                    format: fmt,
                    subresource_range: COLOR_RANGE,
                    ..Default::default()
                };
                s.view = dev.create_image_view(&vi, None).ok()?;
                Some(())
            })()
        };
        if ok.is_none() {
            Self::destroy_slot(dev, &mut s);
            return None;
        }
        Some(s)
    }

    fn destroy_slot(dev: &ash::Device, s: &mut Slot) {
        // SAFETY: handles belong to `dev` and are idle; null handles are skipped.
        unsafe {
            if s.view != vk::ImageView::null() {
                dev.destroy_image_view(s.view, None);
            }
            if s.img != vk::Image::null() {
                dev.destroy_image(s.img, None);
            }
            if s.mem != vk::DeviceMemory::null() {
                dev.free_memory(s.mem, None);
            }
        }
        *s = Slot::default();
    }

    fn destroy_ring(&mut self) {
        if self.ring.iter().any(|s| s.img != vk::Image::null()) {
            // SAFETY: valid device; idle before the slots are freed.
            let _ = unsafe { self.dev.device_wait_idle() };
        }
        let dev = self.dev.clone();
        for s in self.ring.iter_mut() {
            Self::destroy_slot(&dev, s);
        }
        self.history = 0;
    }
}

impl Drop for Engine {
    fn drop(&mut self) {
        self.destroy_ring();
        self.fg.destroy();
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn alpha_matches_classic() {
        assert_eq!(alpha_for(0, 1), 0.35);
        assert_eq!(alpha_for(0, 2), 1.0 / 3.0);
        assert_eq!(alpha_for(1, 2), 2.0 / 3.0);
        assert_eq!(alpha_for(2, 3), 0.75);
    }
}
