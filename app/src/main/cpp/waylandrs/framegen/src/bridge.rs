// SPDX-License-Identifier: GPL-3.0-or-later
//! The present-path bridge (Rust port of `waylandcomp/src/framegen_bridge.c`): device setup,
//! engine switching, the generation ring, the per-frame hook, pacing and stats.

use std::ffi::c_void;
use std::sync::Arc;

use ash::vk;

use crate::controls;
use crate::engine::{DeviceRefs, Host};
use crate::gputime::GpuTimer;
use crate::log::fglog;
use crate::pacing::{period_from_hz, PresentTarget, QueueGuard, RateMeter, TimelinePacer, VsyncTimeline};
use crate::ring::Ring;
use crate::vkutil::image_barrier;
use crate::{engine_name, ENGINE_LSFG, ENGINE_WFG, ENGINE_WINFG, MAX_GENERATIONS};

const RING_FORMAT: vk::Format = vk::Format::R8G8B8A8_UNORM;
const FP16: vk::Format = vk::Format::R16G16B16A16_SFLOAT;
const MAX_REFUSED: usize = 4;

/// The `VkDeviceCreateInfo.pNext` chain LSFG needs: `VkPhysicalDeviceFeatures2`
/// {shaderStorageImageWriteWithoutFormat, shaderStorageImageExtendedFormats} →
/// `VkPhysicalDeviceVulkan12Features` {vulkanMemoryModel, vulkanMemoryModelDeviceScope if
/// offered, shaderFloat16 if offered (LSFG 4's half-precision shaders)} ("same chain
/// VulkanRendererContext::createLogicalDevice hangs on its device"). No extensions. Keep it
/// alive until vkCreateDevice returns; `pEnabledFeatures` must stay null.
pub struct DeviceFeatureChain {
    inner: Box<FeatureChainInner>,
}

struct FeatureChainInner {
    f2: vk::PhysicalDeviceFeatures2<'static>,
    v12: vk::PhysicalDeviceVulkan12Features<'static>,
}

impl DeviceFeatureChain {
    fn new(device_scope: bool, float16: bool) -> Self {
        let mut inner = Box::new(FeatureChainInner {
            f2: vk::PhysicalDeviceFeatures2::default(),
            v12: vk::PhysicalDeviceVulkan12Features::default(),
        });
        inner.v12.vulkan_memory_model = vk::TRUE;
        inner.v12.vulkan_memory_model_device_scope = if device_scope { vk::TRUE } else { vk::FALSE };
        inner.v12.shader_float16 = if float16 { vk::TRUE } else { vk::FALSE };
        inner.f2.features.shader_storage_image_write_without_format = vk::TRUE;
        inner.f2.features.shader_storage_image_extended_formats = vk::TRUE;
        // The box never moves, so the link stays valid for the chain's lifetime.
        inner.f2.p_next = std::ptr::addr_of_mut!(inner.v12).cast::<c_void>();
        DeviceFeatureChain { inner }
    }

    /// Pointer for `VkDeviceCreateInfo.pNext` (the head `VkPhysicalDeviceFeatures2`).
    pub fn p_next(&mut self) -> *const c_void {
        std::ptr::addr_of_mut!(self.inner.f2).cast::<c_void>()
    }

    /// The head struct, e.g. to append more structs at the end of the chain (`v12.p_next`).
    pub fn features2(&mut self) -> &mut vk::PhysicalDeviceFeatures2<'static> {
        &mut self.inner.f2
    }

    /// The Vulkan 1.2 struct (second and last in the chain).
    pub fn vulkan12(&mut self) -> &mut vk::PhysicalDeviceVulkan12Features<'static> {
        &mut self.inner.v12
    }
}

/// Who reads the generated images after [`FrameGen::run`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Consumer {
    /// A blit/copy (Classic `record_screen_blit`): visible to TRANSFER reads.
    Transfer,
    /// Sampled in a fragment or compute pass (e.g. an upscaler after FG at game size).
    Shader,
}

/// One composed frame handed to frame generation.
#[derive(Clone, Copy, Debug)]
pub struct RunInput {
    /// GENERAL, written earlier in the same command buffer (or queue), usage TRANSFER_SRC |
    /// SAMPLED, extent at least `width x height` (the region at the origin is used).
    pub image: vk::Image,
    pub width: u32,
    pub height: u32,
    /// R8G8B8A8_UNORM, or R16G16B16A16_SFLOAT for the HDR deep path when
    /// [`FrameGen::format_ok`] says so.
    pub format: vk::Format,
    pub consumer: Consumer,
}

/// What [`FrameGen::run`] produced.
#[derive(Clone, Copy, Debug)]
pub struct RunOutput {
    /// Generated frames (0..=3). 0 = present the input alone.
    pub generated: u32,
    /// Generated frame k (k < generated): GENERAL, `width x height`, `format`.
    pub images: [vk::Image; MAX_GENERATIONS as usize],
    pub views: [vk::ImageView; MAX_GENERATIONS as usize],
    pub width: u32,
    pub height: u32,
    pub format: vk::Format,
    /// When each present should reach the screen: k < generated = generated frame k, k ==
    /// generated = the real frame. All `ASAP` unless a timeline was given.
    pub targets: [PresentTarget; MAX_GENERATIONS as usize + 1],
    /// Source frame number (counts every frame that reached the engine this session; 0 = idle).
    pub source: u64,
    /// Generated frames the engine planned before pacing (0 while warming up or re-priming).
    pub wanted: u32,
    /// Of those, left out by the queue rule (more than two images ahead of the next refresh) and by
    /// the bound on how far ahead the real frame may land.
    pub left_out_queue: u32,
    pub left_out_bound: u32,
}

impl RunOutput {
    fn idle(input: &RunInput) -> Self {
        RunOutput {
            generated: 0,
            images: [vk::Image::null(); MAX_GENERATIONS as usize],
            views: [vk::ImageView::null(); MAX_GENERATIONS as usize],
            width: input.width,
            height: input.height,
            format: input.format,
            targets: [PresentTarget::ASAP; MAX_GENERATIONS as usize + 1],
            source: 0,
            wanted: 0,
            left_out_queue: 0,
            left_out_bound: 0,
        }
    }

    /// Presents for this source frame: generated frames first, the real frame last.
    pub fn presents(&self) -> usize {
        self.generated as usize + 1
    }

    /// Image of present `k`: `Some(generated image)` for k < generated, None for the real
    /// frame (present the input).
    pub fn image(&self, k: usize) -> Option<vk::Image> {
        (k < self.generated as usize).then(|| self.images[k])
    }
}

/// Frame generation on the compositor's device. See the crate docs for the call sequence.
pub struct FrameGen {
    host: Host,
    dev: Option<Arc<ash::Device>>,
    mem: vk::PhysicalDeviceMemoryProperties,
    dev_ready: bool,
    dev_lost: bool,
    engine_kind: i32,
    engine_ok: bool,
    ring: Ring,
    source_frames: u64,
    planned: u32,
    was_armed: bool,
    logged_mult: i32,
    generating_logged: bool,
    built: (u32, u32, vk::Format),
    refused: Vec<vk::Format>,
    total_generated: u64,
    rates: RateMeter,
    guard: QueueGuard,
    timeline: TimelinePacer,
    timer: Option<GpuTimer>,
}

impl Default for FrameGen {
    fn default() -> Self {
        Self::new()
    }
}

fn plural(n: u32) -> &'static str {
    if n == 1 {
        ""
    } else {
        "s"
    }
}

impl FrameGen {
    pub fn new() -> Self {
        FrameGen {
            host: Host::new(),
            dev: None,
            mem: vk::PhysicalDeviceMemoryProperties::default(),
            dev_ready: false,
            dev_lost: false,
            engine_kind: -1,
            engine_ok: false,
            ring: Ring::default(),
            source_frames: 0,
            planned: 0,
            was_armed: false,
            logged_mult: 0,
            generating_logged: false,
            built: (0, 0, vk::Format::UNDEFINED),
            refused: Vec::new(),
            total_generated: 0,
            rates: RateMeter::default(),
            guard: QueueGuard::default(),
            timeline: TimelinePacer::default(),
            timer: None,
        }
    }

    // ================================================================= device setup

    /// Before vkCreateDevice (Classic `vkp_framegen_device_features`): probe what the engines
    /// need on `pd` (instance API 1.3). `Some(chain)` when the device can run the LSFG chain;
    /// None: create the device without a chain (Win-FG / WFG need no feature).
    pub fn device_features(&mut self, entry: &ash::Entry, instance: &ash::Instance, pd: vk::PhysicalDevice) -> Option<DeviceFeatureChain> {
        let gates = self.host.probe(entry, instance, pd, RING_FORMAT);
        controls::publish_reason(&self.host.caps.reason);
        gates.map(|(scope, float16)| DeviceFeatureChain::new(scope, float16))
    }

    /// After vkCreateDevice (Classic `vkp_framegen_device_ready`). `features_enabled` = the
    /// chain from [`FrameGen::device_features`] was accepted. `queue` is accepted for parity
    /// with Classic; no engine submits work of its own.
    #[allow(clippy::too_many_arguments)]
    pub fn device_ready(
        &mut self,
        entry: &ash::Entry,
        instance: &ash::Instance,
        pd: vk::PhysicalDevice,
        device: &ash::Device,
        queue: vk::Queue,
        queue_family: u32,
        features_enabled: bool,
    ) {
        let _ = queue;
        let gipa = entry.static_fn().get_instance_proc_addr;
        // SAFETY: valid instance and physical device handed in by the compositor.
        self.mem = unsafe { instance.get_physical_device_memory_properties(pd) };
        let dev = Arc::new(device.clone());
        self.dev = Some(dev.clone());
        self.timer = GpuTimer::new(instance, pd, dev.clone(), queue_family);
        self.host.device_ready(
            DeviceRefs { gipa, instance: instance.clone(), pd, dev, queue_family, mem: self.mem },
            features_enabled,
        );
        self.dev_ready = true;
        self.dev_lost = false;
        let caps = [self.host.caps_ok(ENGINE_LSFG), self.host.caps_ok(ENGINE_WINFG), self.host.caps_ok(ENGINE_WFG)];
        controls::publish_device(true, caps, &self.host.caps.reason);
        let av = |ok: bool| if ok { "available" } else { "unavailable" };
        fglog!(
            "engines ready on the compositor's device: LSFG Native {} ({}), Win-FG Native {}, WFG Native {}",
            av(caps[0]),
            self.host.caps.reason,
            av(caps[1]),
            av(caps[2])
        );
    }

    /// VK_ERROR_DEVICE_LOST: no call touches the device afterwards (until it is dropped).
    pub fn device_lost(&mut self) {
        self.dev_lost = true;
    }

    // ================================================================= present path

    fn engine_usable(&self, kind: i32) -> bool {
        self.dev_ready && !self.dev_lost && self.host.caps_ok(kind) && !controls::start_failed_for(kind)
    }

    /// True when this frame must go through the compositor pass (armed and the engine can run).
    /// False before the device is up.
    pub fn active(&self) -> bool {
        controls::armed() && self.engine_usable(controls::kind())
    }

    /// Extra swapchain images so every present of one source frame queues without waiting for a
    /// vblank: multiplier - 1 while active, else 0. A change means "rebuild the swapchain"
    /// (log `gpu` "frame generation now wants %d present%s per frame: rebuilding the swapchain").
    pub fn extra_images(&self) -> u32 {
        if !self.active() {
            return 0;
        }
        ((controls::mult() - 1).max(0) as u32).min(MAX_GENERATIONS)
    }

    /// True when [`FrameGen::run`] can take `fmt`: always the 8-bit scene; FP16 for HDR frames
    /// where the device can generate in it and the engine has not refused it this session.
    pub fn format_ok(&self, fmt: vk::Format) -> bool {
        if fmt == RING_FORMAT {
            return true;
        }
        if !self.dev_ready || self.dev_lost || self.refused.contains(&fmt) {
            return false;
        }
        self.host.format_ok(fmt)
    }

    /// The frame's first (real) acquire waited `wait_ns`: a blocked acquire proves the present
    /// queue is full (queue guard, Classic pacing only).
    pub fn note_acquire(&mut self, wait_ns: i64) {
        let period = period_from_hz(controls::tuning().refresh_hz);
        self.guard.note_acquire(wait_ns, period, bwl_common::time::now_ns() as i64);
    }

    fn publish_engine_state(&self) {
        let unavailable = self.engine_ok && self.host.unavailable();
        controls::publish_unavailable(if unavailable { self.engine_kind } else { -1 });
    }

    /// Classic `destroy_ring` (+ forget the engine's cached target descriptors).
    fn destroy_ring(&mut self) {
        let Some(dev) = self.dev.clone() else { return };
        if self.ring.destroy(&dev) && self.engine_ok {
            self.host.forget_targets();
        }
    }

    /// The engine could not build its chain (or ring) in a deeper format: refuse the format for
    /// the session and restart the engine next frame (a failed build is sticky inside the
    /// engines). Never counted as an engine failure.
    fn refuse_format(&mut self, fmt: vk::Format, kind: i32, w: u32, h: u32, what: &str) {
        if self.refused.len() < MAX_REFUSED {
            self.refused.push(fmt);
        }
        fglog!(
            "{} could not {} in format {} (the HDR picture's FP16) at {}x{}: it restarts, and HDR frames go through it in 8 bits from the next frame",
            engine_name(kind),
            what,
            fmt.as_raw(),
            w,
            h
        );
        self.destroy_ring();
        self.host.stop();
        self.engine_ok = false;
        self.engine_kind = -1;
        self.publish_engine_state();
    }

    fn ensure_engine(&mut self, kind: i32) -> bool {
        if self.engine_ok && self.engine_kind == kind {
            return true;
        }
        if controls::start_failed_for(kind) {
            return false;
        }
        if self.engine_ok {
            self.destroy_ring();
            self.host.stop();
            self.engine_ok = false;
            self.engine_kind = -1;
        }
        let path = controls::cache_path();
        if kind == ENGINE_LSFG && path.is_none() {
            fglog!("LSFG Native can't start: no shader cache (import Lossless.dll in Settings)");
            controls::mark_failed(kind);
            self.publish_engine_state();
            return false;
        }
        if !self.host.start(kind, path.as_deref()) {
            fglog!("{} failed to start on the compositor's driver; frame generation stays off", engine_name(kind));
            controls::mark_failed(kind);
            self.publish_engine_state();
            return false;
        }
        self.engine_ok = true;
        self.engine_kind = kind;
        controls::mark_cfg_dirty();
        self.built.0 = 0;
        self.built.1 = 0;
        fglog!("{} engine ready ({})", engine_name(kind), self.host.build_info());
        self.publish_engine_state();
        true
    }

    fn log_arm_transition(&mut self, armed: bool, kind: i32, mult: i32) {
        if armed == self.was_armed {
            if armed && mult != self.logged_mult {
                self.logged_mult = mult;
                fglog!(
                    "{} multiplier changed to x{} ({} interpolated frames per game frame)",
                    engine_name(kind),
                    mult,
                    mult - 1
                );
            }
            return;
        }
        self.was_armed = armed;
        if armed {
            self.logged_mult = mult;
            let t = controls::tuning();
            fglog!(
                "{} x{} armed (flow scale {:.2}, panel {:.0} Hz): real frames are presented one slot late with the interpolated frames ahead of them",
                engine_name(kind),
                mult,
                t.flow,
                t.refresh_hz
            );
        } else {
            fglog!("frame generation off ({} frames generated this session)", self.total_generated);
            self.generating_logged = false;
        }
    }

    /// THE hook (Classic `vkp_framegen_run`), once per composed frame, after any effect that
    /// runs before frame generation. Records the engine's chain into `cmd` and returns the
    /// generated frames (0..=3) and, with a timeline, when each present should be shown.
    ///
    /// The input may be ANY size: the game-size scene before an upscaler (FG first, then upscale
    /// each present) or the upscaled result (Classic order). A size or format change rebuilds
    /// the chain and the ring (device idle wait), so keep the order stable within a session.
    ///
    /// At most two frames that called `run` may be in flight on the GPU (one queue): the
    /// engines' per-frame descriptor sets and host-visible uniforms rotate over three slots.
    pub fn run(&mut self, cmd: vk::CommandBuffer, input: &RunInput, timeline: Option<&VsyncTimeline<'_>>) -> RunOutput {
        let t_run = bwl_common::time::now_ns() as i64;
        let kind = controls::kind();
        let armed = controls::armed();
        let mult = controls::mult();
        let mut out = RunOutput::idle(input);
        self.planned = 0;
        controls::publish_planned(0);
        let (w, h, fmt) = (input.width, input.height, input.format);
        if !armed || !self.engine_usable(kind) || w == 0 || h == 0 || !self.ensure_engine(kind) {
            self.log_arm_transition(false, kind, mult);
            self.timeline.reset();
            return out;
        }
        self.log_arm_transition(true, kind, mult);

        if controls::take_cfg_dirty() {
            let t = controls::tuning();
            let flow = match controls::flow_env() {
                Some(f) => {
                    fglog!("flow scale {:.2} from BANNER_WLRS_FG_FLOW (the app's {:.2} is not used)", f, t.flow);
                    f
                }
                None => t.flow,
            };
            self.host.configure(mult as u32, flow, t.refresh_hz, controls::model(), controls::preset());
        }
        if !self.host.prepare(w, h, fmt) {
            if fmt != RING_FORMAT && self.host.unavailable() {
                self.refuse_format(fmt, kind, w, h, "build its chain");
                return out;
            }
            if self.host.unavailable() {
                fglog!("{} could not build its chain at {}x{}; frame generation stays off", engine_name(kind), w, h);
                controls::mark_failed(kind);
            }
            self.publish_engine_state();
            return out;
        }
        if self.built != (w, h, fmt) {
            self.built = (w, h, fmt);
            self.generating_logged = false;
        }
        let want = (mult - 1).max(0) as u32;
        let Some(dev) = self.dev.clone() else { return out };
        match self.ring.ensure(&dev, &self.mem, w, h, fmt, want) {
            Ok(had) => {
                if had && self.engine_ok {
                    self.host.forget_targets();
                }
            }
            Err(had) => {
                if had && self.engine_ok {
                    self.host.forget_targets();
                }
                if fmt != RING_FORMAT {
                    self.refuse_format(fmt, kind, w, h, "make its generation ring");
                    return out;
                }
                fglog!("no memory for the generation ring ({}x{} x{}); frame generation stays off", w, h, want);
                controls::mark_failed(kind);
                return out;
            }
        }

        self.source_frames += 1;
        let ring_n = self.ring.len();
        let mut n_gen = self.host.plan(ring_n, self.source_frames, self.rates.presented_rate).min(ring_n);
        let wanted = n_gen;
        out.source = self.source_frames;
        out.wanted = wanted;
        let line = match timeline {
            Some(tl) => {
                let (n, l) = self.timeline.schedule(n_gen, tl, &mut out.targets);
                n_gen = n;
                (out.left_out_queue, out.left_out_bound) = self.timeline.last_left_out();
                l
            }
            None => {
                let period = period_from_hz(controls::tuning().refresh_hz);
                let (n, l) = self.guard.trim(n_gen, period, bwl_common::time::now_ns() as i64);
                n_gen = n;
                out.left_out_queue = wanted - n;
                l
            }
        };
        if let Some(l) = line {
            fglog!("{}", l);
        }
        self.planned = n_gen;
        controls::publish_planned(n_gen);

        // The input was just written (blits, effects); make that visible to the engine's copy
        // (TRANSFER) and shaders (COMPUTE). Fresh ring images get their one UNDEFINED → GENERAL
        // transition here; the others need read → compute-write.
        let mut bars = [vk::ImageMemoryBarrier::default(); MAX_GENERATIONS as usize + 1];
        let mut nb = 0;
        bars[nb] = image_barrier(
            input.image,
            vk::AccessFlags::MEMORY_WRITE,
            vk::AccessFlags::TRANSFER_READ | vk::AccessFlags::SHADER_READ,
            vk::ImageLayout::GENERAL,
            vk::ImageLayout::GENERAL,
        );
        nb += 1;
        for r in self.ring.imgs.iter_mut().take(n_gen as usize) {
            let (src, old) = if r.fresh {
                (vk::AccessFlags::empty(), vk::ImageLayout::UNDEFINED)
            } else {
                (vk::AccessFlags::TRANSFER_READ, vk::ImageLayout::GENERAL)
            };
            if nb < bars.len() {
                bars[nb] = image_barrier(r.img, src, vk::AccessFlags::SHADER_WRITE | vk::AccessFlags::SHADER_READ, old, vk::ImageLayout::GENERAL);
                nb += 1;
            }
            r.fresh = false;
        }
        // SAFETY: `cmd` is the caller's command buffer in the recording state; every image is live.
        unsafe {
            dev.cmd_pipeline_barrier(
                cmd,
                vk::PipelineStageFlags::ALL_COMMANDS,
                vk::PipelineStageFlags::TRANSFER | vk::PipelineStageFlags::COMPUTE_SHADER,
                vk::DependencyFlags::empty(),
                &[],
                &[],
                &bars[..nb],
            )
        };
        if let Some(t) = self.timer.as_mut() {
            t.fg_begin(cmd);
        }

        // Frame N in; the shared passes (the whole flow pyramid) run only when generating, or when the
        // engine planned frames the pacer left out (LSFG keeps its history: the next frame generates
        // instead of re-priming, so one left-out frame does not cost two).
        self.host.process(cmd, input.image, w, h, n_gen, wanted > 0);
        if let Some(t) = self.timer.as_mut() {
            t.fg_first_done(cmd);
        }
        for g in 0..n_gen as usize {
            let Some(r) = self.ring.imgs.get(g).copied() else { break };
            self.host.generate(cmd, g as u32, n_gen, r.img, r.view, w, h);
            out.images[g] = r.img;
            out.views[g] = r.view;
        }
        if n_gen > 0 {
            // Compute writes → the consumer (this command buffer and later ones: a barrier's first
            // scope covers everything submitted earlier on the queue).
            let (dst_stage, dst_access) = match input.consumer {
                Consumer::Transfer => (vk::PipelineStageFlags::TRANSFER, vk::AccessFlags::TRANSFER_READ),
                Consumer::Shader => (
                    vk::PipelineStageFlags::FRAGMENT_SHADER | vk::PipelineStageFlags::COMPUTE_SHADER,
                    vk::AccessFlags::SHADER_READ,
                ),
            };
            let mut post = [vk::ImageMemoryBarrier::default(); MAX_GENERATIONS as usize];
            let np = (n_gen as usize).min(post.len());
            for (b, img) in post.iter_mut().zip(out.images.iter()).take(np) {
                *b = image_barrier(*img, vk::AccessFlags::SHADER_WRITE, dst_access, vk::ImageLayout::GENERAL, vk::ImageLayout::GENERAL);
            }
            // SAFETY: as above.
            unsafe {
                dev.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::COMPUTE_SHADER, dst_stage, vk::DependencyFlags::empty(), &[], &[], &post[..np])
            };
            if !self.generating_logged {
                self.generating_logged = true;
                fglog!(
                    "generating: {} x{} at {}x{} ({} interpolated frame{} per game frame{})",
                    engine_name(kind),
                    mult,
                    w,
                    h,
                    n_gen,
                    plural(n_gen),
                    if fmt == FP16 { ", FP16: the HDR picture" } else { "" }
                );
            }
        }
        out.generated = n_gen;
        if let Some(t) = self.timer.as_mut() {
            t.fg_done(cmd, n_gen, bwl_common::time::now_ns() as i64 - t_run);
        }
        out
    }

    /// GPU timestamp at the start of the frame's first command buffer (call before anything is
    /// recorded into it, while frame generation is active). Pairs with [`FrameGen::scene_end`]; the
    /// 10 s "GPU time" session line reports both and frame generation's own share.
    pub fn scene_begin(&mut self, cmd: vk::CommandBuffer) {
        if let Some(t) = self.timer.as_mut() {
            t.scene_begin(cmd);
        }
    }

    /// GPU timestamp at the end of the frame's first command buffer (after its blit).
    pub fn scene_end(&mut self, cmd: vk::CommandBuffer) {
        if let Some(t) = self.timer.as_mut() {
            t.scene_end(cmd);
        }
    }

    /// After the presents of one source frame (Classic `vkp_framegen_presented`): how many
    /// generated frames actually reached the swapchain / layer (rates, queue guard, stats).
    pub fn presented(&mut self, generated: u32) {
        let now = bwl_common::time::now_ns() as i64;
        let period = period_from_hz(controls::tuning().refresh_hz);
        self.guard.presented(generated + 1, period, now);
        if generated > 0 {
            controls::add_generated(generated);
            self.total_generated += u64::from(generated);
        }
        if self.rates.presented(generated, now) {
            controls::publish_rates(self.rates.source_rate, self.rates.presented_rate);
        }
        if self.timer.is_some() {
            let what = self.host.label();
            if let Some(t) = self.timer.as_mut() {
                if let Some(line) = t.frame_done(&what) {
                    fglog!("{}", line);
                    controls::publish_gpu_ms(t.fg_p50());
                }
            }
        }
    }

    /// Generated-frame images destroyed since the last call. A caller that keeps views of them (the
    /// effects chain) must drop those before it uses an image again: a new one can get an old handle.
    pub fn take_dropped(&mut self) -> Vec<vk::Image> {
        std::mem::take(&mut self.ring.dropped)
    }

    /// Generations planned for the current source frame.
    pub fn planned(&self) -> u32 {
        self.planned
    }
}

impl Drop for FrameGen {
    fn drop(&mut self) {
        // Ring first (it may hold the engine's targets), then the engine (waits idle).
        if let Some(dev) = self.dev.clone() {
            self.ring.destroy(&dev);
        }
        self.host.stop();
        if let Some(dev) = self.dev.clone() {
            // SAFETY: valid device; idle before the query pool is freed.
            let _ = unsafe { dev.device_wait_idle() };
        }
        self.timer = None;
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn feature_chain_links_v12() {
        let mut c = DeviceFeatureChain::new(true, true);
        let head = c.p_next() as *const vk::PhysicalDeviceFeatures2;
        // SAFETY: `head` points into the boxed chain, alive for this scope.
        let f2 = unsafe { &*head };
        assert_eq!(f2.s_type, vk::StructureType::PHYSICAL_DEVICE_FEATURES_2);
        assert_eq!(f2.features.shader_storage_image_write_without_format, vk::TRUE);
        assert_eq!(f2.features.shader_storage_image_extended_formats, vk::TRUE);
        assert_eq!(f2.features.robust_buffer_access, vk::FALSE);
        // SAFETY: as above; p_next was set to the boxed v12.
        let v12 = unsafe { &*(f2.p_next as *const vk::PhysicalDeviceVulkan12Features) };
        assert_eq!(v12.s_type, vk::StructureType::PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
        assert_eq!(v12.vulkan_memory_model, vk::TRUE);
        assert_eq!(v12.vulkan_memory_model_device_scope, vk::TRUE);
        assert_eq!(v12.shader_float16, vk::TRUE);
        assert!(v12.p_next.is_null());
        assert_eq!(DeviceFeatureChain::new(false, false).vulkan12().vulkan_memory_model_device_scope, vk::FALSE);
        assert_eq!(DeviceFeatureChain::new(false, false).vulkan12().shader_float16, vk::FALSE);
    }

    #[test]
    fn idle_frame_before_the_device() {
        let _g = controls::TEST_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        let mut fg = FrameGen::new();
        assert!(!fg.active());
        assert_eq!(fg.extra_images(), 0);
        assert!(fg.format_ok(vk::Format::R8G8B8A8_UNORM));
        assert!(!fg.format_ok(FP16));
        let input = RunInput { image: vk::Image::null(), width: 640, height: 360, format: RING_FORMAT, consumer: Consumer::Transfer };
        let out = fg.run(vk::CommandBuffer::null(), &input, None);
        assert_eq!(out.generated, 0);
        assert_eq!(out.presents(), 1);
        assert_eq!(out.image(0), None);
        assert_eq!((out.width, out.height), (640, 360));
        assert!(out.targets.iter().all(|t| *t == PresentTarget::ASAP));
        fg.presented(0);
    }
}
