//! # bwl_fx — screen effects chain, HDR compose/encode and alpha blend for the Rust compositor
//!
//! Port of the Classic C modules `waylandcomp/src/effects_chain.{c,h}`, `hdr_compose.{c,h}` +
//! `hdr_encode.frag`, `blend_pass.{c,h}` and the data part of `banner_color.h`. The GPU code is the
//! SAME SPIR-V as Classic: `build.rs` extracts the `uint32_t` arrays from the committed C headers
//! (`app/src/main/cpp/winlator/*_frag.h`, `*_vert.h`, `nis_coef.h`, `waylandcomp/src/hdr_encode_frag.h`,
//! `blend_{vert,frag}.h`); nothing is compiled at build or run time. Push-constant layouts, pass order,
//! render-pass formats, samplers and log lines are Classic's (docs/wayland-rust/current-compositor-map.md
//! E1, E3, E6).
//!
//! ## PUBLIC API (stable; the compositor integrates against exactly this)
//!
//! ### Device + logging
//! ```ignore
//! let dev: Arc<FxDevice> = FxDevice::new(&instance, &device, physical_device, queue_family);
//! bwl_fx::set_log_sink(|area, msg| session_log(area, msg)); // optional; default = logcat "[area] msg"
//! ```
//! `FxDevice` keeps a clone of the `ash::Device`, the memory properties and the GPU name (for the
//! `chain ready ... on <gpu>` lines). One per Vulkan device; share it between the three passes.
//!
//! ### Frame clock (replaces Classic's "frames are fenced" assumption, E6-13/28/31)
//! Every pass struct has `begin_frame(frame: u64, gpu_done_through: u64)`. Call it once per recorded
//! frame BEFORE recording: `frame` = strictly increasing serial of the frame being recorded (start at
//! 1), `gpu_done_through` = newest serial whose GPU work is known complete (its fence signalled).
//! Waiting every frame (Classic) => `begin_frame(n, n - 1)`. Ring of N frames in flight without CPU
//! waits => `begin_frame(n, n - N)` (or the real fence state). Objects a pending frame may still use
//! (views, descriptor sets, framebuffers, resized intermediates, objects of an old format) are
//! never destroyed or recycled until `gpu_done_through` passes the last frame that used them.
//! NEVER count a frame as done whose command buffer has not completed (the one being recorded, or
//! one recorded but not yet signalled): retired objects it references would be destroyed under it.
//! Several `record()`/`encode()`/`draw()` calls inside one frame share one frame number.
//! `Fx::begin_frame` forwards to all three.
//! Queue: the caller submits on one queue in recording order; reuse of the double-buffered
//! intermediates is ordered against earlier submissions by the render-pass dependencies.
//!
//! ### Errors
//! `FxError::Unavailable` (pass not buildable on this driver; sticky, logged once),
//! `FxError::InvalidArgs` (null handle, zero size, unsupported format), `FxError::NoSlot` (every
//! cache entry is used by frames in flight), `FxError::Vk(vk::Result)`. On any Err nothing was
//! recorded: fall back (blit). `EffectsChain::record` never fails: it falls back to the input itself.
//!
//! ### Settings (any thread — the JNI setters)
//! ```ignore
//! let ctl = EffectsControl::global();          // or EffectsControl::new() + clone
//! ctl.set_scaling(mode);                        // nativeSetUpscaler: 0 None 1 Linear 2 Nearest 3 SGSR 4 FSR
//!                                               //   5 FSR Fit 6 Sharpen 7 NIS 8 SGSR HQ; out of range -> 0
//! ctl.set_upscale_sharpness(pct);               // nativeSetUpscaleSharpness 0..100
//! ctl.set_cas(enabled, pct);                    // nativeSetCas 0..100
//! ctl.set_hdr(enabled);                         // nativeSetHdr: the FAKE-HDR shader, not HDR10 output
//! ctl.set_deband(enabled, pct);                 // nativeSetDeband 0..200
//! ctl.set_screen(b, c, g, s, fxaa, toon, crt, ntsc); // nativeSetScreenEffects (slider units)
//! ctl.set_look(Some(name) | None);              // nativeSetLookName (None/"" -> "Custom"), log only
//! ctl.set_order(FxOrder::Classic | FxOrder::FrameGenFirst); // NEW (see below)
//! let s: FxSettings = ctl.snapshot();           // plain copy, for tests / UI
//! ```
//! Every setter marks a change even when the value is equal (Classic: one `effects` log line per batch).
//!
//! ### Effects chain (compositor/present thread)
//! ```ignore
//! let mut fx = EffectsChain::new(dev.clone(), ctl.clone());
//! fx.begin_frame(frame, done);
//! if fx.sync() { /* settings changed: redraw even a static scene (vkp_effects_sync) */ }
//! let on = fx.active();                         // spatial mode (3..8) or any effect on
//! let filter = fx.blit_filter();                // NEAREST for mode 2, else LINEAR
//! let order = fx.order();                       // FxOrder chosen by the caller's flag
//! fx.set_formats(scene_fmt, target_fmt);        // R8G8B8A8 x2 (SDR), A2B10G10R10 x2 (HDR picture),
//!                                               // R16G16B16A16_SFLOAT x2 (FP16 FG on HDR10 swapchain)
//! let out: FxOutput = fx.record(cmd, &FxInput::after_composite(scene_img, scene_w, scene_h),
//!                               mapped_w, mapped_h);
//! // out.image / out.width / out.height / out.layout (TRANSFER_SRC_OPTIMAL when a pass ran or for a
//! // TRANSFER_DST input passed through; GENERAL for a GENERAL input passed through), out.is_input,
//! // out.input_layout (the layout the INPUT image was left in).
//! fx.forget_image(img);                         // BEFORE destroying any image ever handed to record()
//! ```
//! `record` = Classic `vkp_effects_run`: scaling to `mapped_w x mapped_h` (clamped 1..=4096; <= 0 =
//! input size; use [`mapped_size`] for Classic's `(int)(scene_w*kx+0.5f)`), then FXAA -> Toon ->
//! Colour -> CAS -> HDR(fake) -> NTSC -> CRT -> Deband. Spatial upscalers only when the picture is
//! shown larger (Sharpen at any size); no spatial pass + size change = filtered blit. Nothing to do or
//! chain unavailable => the input itself comes back (moved to TRANSFER_SRC_OPTIMAL unless GENERAL).
//! [`plan_chain`] is the pure decision (sizes, passes) the recorder follows.
//!
//! Inputs: ANY sampled image. [`FxInput::after_composite`] = Classic (layout TRANSFER_DST_OPTIMAL,
//! last written by transfer, view in the `set_formats` scene format). [`FxInput::general`] = an image
//! that lives in GENERAL (frame-generation outputs: never re-laid-out, only memory barriers, E6-35).
//! Or fill the struct (layout + the stage/access that last wrote it).
//!
//! NEW: `FxOrder::FrameGenFirst` — the caller runs frame generation at game (scene) size and then
//! calls `record()` once per output frame (generated ones + the real one, e.g. one per present command
//! buffer). Intermediates are DOUBLE-BUFFERED: each `record()` that runs passes uses the next of
//! [`FX_SLOTS`] target sets, so a pass never overwrites what the previous `record()`'s result (or the
//! previous frame's GPU work) is still reading; render-pass dependencies also cover COMPUTE readers.
//! The chain does not decide the order; it only reports the flag (`order()`), and logs
//! ", effects after frame generation" in the `effects` line when it is set (default line unchanged).
//!
//! ### HDR composition (compositor/present thread)
//! ```ignore
//! let mut hdr = HdrCompose::new(dev.clone());
//! hdr.begin_frame(frame, done);
//! // draws blitted 1:1 into `mixed` (MIXED_FORMAT = A2B10G10R10, TRANSFER_DST_OPTIMAL, cleared black)
//! let p = hdr.params_from_stack(HdrMode::Pq | HdrMode::Sdr, sdr_white_nits, peak_nits, &draws);
//! //      draws: &[HdrDraw { rect: [x0, y0, x1, y1] (scene px of the 1:1 blit), is_hdr }] in DRAW
//! //      order (bottom first); logs Classic's "more than 6 windows" line once per session.
//! hdr.encode(cmd, mixed, out, out_fmt, w, h, &p)?;  // out_fmt: A2B10G10R10 | R8G8B8A8 | R16G16B16A16_SFLOAT
//! // `out` (COLOR_ATTACHMENT|SAMPLED usage) ends in TRANSFER_DST_OPTIMAL = what record() takes;
//! // `mixed` ends in SHADER_READ_ONLY_OPTIMAL (re-transition it from UNDEFINED next frame).
//! hdr.forget_image(img);                         // before destroying mixed / out images
//! ```
//! `HdrParams::from_stack` is the pure version (returns `(params, truncated)`). Err(FxError::Unavailable)
//! = the pass could not be built on this driver (sticky for the session, logged once) => fall back.
//!
//! ### Alpha blend (compositor/present thread)
//! ```ignore
//! let mut blend = BlendPass::new(dev.clone());
//! blend.begin_frame(frame, done);               // = blendp_begin_frame + blendp_set_in_flight
//! blend.draw(cmd, &BlendDraw { src, src_format, src_width, src_height, src_general,
//!                              dst, dst_format, dst_width, dst_height, blit })?;
//! // dst in TRANSFER_DST_OPTIMAL before and after; src in GENERAL (src_general) or
//! // TRANSFER_SRC_OPTIMAL, left there. Ok(()) also when the clipped rect is empty. Err => blit opaque.
//! blend.forget_image(img);                      // before destroying any src or dst image
//! ```
//!
//! ### Umbrella
//! `Fx::new(dev, ctl)` owns `pub effects`, `pub hdr`, `pub blend`; `Fx::begin_frame` and
//! `Fx::forget_image` forward to all three.
//!
//! ### Colour data (banner_color.h)
//! [`color::BannerColor`] (+ `is_hdr()`, `content_peak_nits()` = compositor.c's peak rule),
//! [`color::HdrPath`], `color::ADATASPACE_{UNKNOWN,BT2020_PQ,BT2020_HLG}`,
//! `color::DEFAULT_SDR_WHITE_NITS` (203), `color::DEFAULT_PEAK_NITS` (1000).
//!
//! ### Verification
//! `cargo test -p bwl_fx`: SPIR-V byte identity vs the C-compiled headers, push layouts, parameter
//! and size math, and `tests/lavapipe.rs` (the real passes on Mesa lavapipe with pixel checks, incl.
//! a fenced 3-frame ring without CPU waits). With the Khronos validation layer on `VK_LAYER_PATH`
//! (+ `LD_LIBRARY_PATH`) that test also enables sync validation and fails on any validation error.
//!
//! ### Teardown
//! Dropping `EffectsChain` / `HdrCompose` / `BlendPass` destroys everything they own (pending
//! retirements included). Drop them only when the GPU is idle on their work (after
//! `vkDeviceWaitIdle` / device lost) and before `vkDestroyDevice` (Classic never tore these down,
//! E6-19).
//!
//! ### Threading
//! `EffectsControl` is `Send + Sync` (setters from JNI threads). The pass structs are `Send`, used
//! from one thread (the one recording `cmd`). No call waits on the GPU or the CPU, except scaling mode 9
//! (NPU), which submits what `cmd` holds so far and waits for it and the NPU (npu.rs).

pub mod color;

mod blend;
mod effects;
mod gpu;
mod hdr;
mod log;
mod npu;
mod push;
mod settings;
mod shaders;

pub use blend::{BlendDraw, BlendPass};
pub use effects::{
    mapped_size, plan_chain, ChainPlan, EffectsChain, FxInput, FxOutput, FX_FORMAT, FX_MAX_DIM, FX_SLOTS,
};
pub use gpu::{FxDevice, FxError};
pub use hdr::{HdrCompose, HdrDraw, HdrMode, HdrParams, HDRC_MAX_RECTS, MIXED_FORMAT};
pub use log::set_log_sink;
#[cfg(target_os = "android")]
pub use npu::open_library as open_npu_library;
pub use npu::{set_npu_open, NpuEngine, NpuInfo, NpuOpen};
pub use settings::{EffectsControl, FxOrder, FxSettings, Scaling};

use ash::vk;
use std::sync::Arc;

/// The three passes together (one per Vulkan device).
pub struct Fx {
    pub effects: EffectsChain,
    pub hdr: HdrCompose,
    pub blend: BlendPass,
}

impl Fx {
    pub fn new(dev: Arc<FxDevice>, control: EffectsControl) -> Self {
        Fx {
            effects: EffectsChain::new(dev.clone(), control),
            hdr: HdrCompose::new(dev.clone()),
            blend: BlendPass::new(dev),
        }
    }

    /// See the frame clock section above.
    pub fn begin_frame(&mut self, frame: u64, gpu_done_through: u64) {
        self.effects.begin_frame(frame, gpu_done_through);
        self.hdr.begin_frame(frame, gpu_done_through);
        self.blend.begin_frame(frame, gpu_done_through);
    }

    /// `img` is about to be destroyed: drop every view / descriptor / framebuffer cached for it.
    pub fn forget_image(&mut self, img: vk::Image) {
        self.effects.forget_image(img);
        self.hdr.forget_image(img);
        self.blend.forget_image(img);
    }
}

/// Compile-only check that the API documented at the top of this file exists with these shapes.
#[cfg(test)]
#[allow(dead_code, unused_variables, clippy::too_many_arguments)]
mod api_shape {
    use super::*;

    fn integration(
        instance: &ash::Instance,
        device: &ash::Device,
        pd: vk::PhysicalDevice,
        qfam: u32,
        cmd: vk::CommandBuffer,
        scene: vk::Image,
        mixed: vk::Image,
        gen: vk::Image,
        blit: vk::ImageBlit,
    ) -> Result<(), FxError> {
        set_log_sink(|area, msg| eprintln!("{area} {msg}"));
        let dev: Arc<FxDevice> = FxDevice::new(instance, device, pd, qfam);
        let ctl = EffectsControl::global().clone();
        ctl.set_scaling(4);
        ctl.set_upscale_sharpness(75);
        ctl.set_cas(true, 60);
        ctl.set_hdr(false);
        ctl.set_deband(true, 100);
        ctl.set_screen(0.0, 0.0, 1.0, 100.0, false, false, false, false);
        ctl.set_look(None);
        ctl.set_order(FxOrder::FrameGenFirst);
        let _s: FxSettings = ctl.snapshot();
        let mut fx = Fx::new(dev.clone(), ctl.clone());
        fx.begin_frame(2, 1);
        let changed: bool = fx.effects.sync();
        let on: bool = fx.effects.active();
        let filter: vk::Filter = fx.effects.blit_filter();
        let order: FxOrder = fx.effects.order();
        fx.effects.set_formats(FX_FORMAT, FX_FORMAT);
        let (mw, mh) = mapped_size(1280, 720, 1.5, 1.5);
        let _plan: ChainPlan = plan_chain(fx.effects.settings(), 1280, 720, mw, mh);
        let out: FxOutput = fx.effects.record(cmd, &FxInput::after_composite(scene, 1280, 720), mw, mh);
        let _o2 = fx.effects.record(cmd, &FxInput::general(gen, FX_FORMAT, 1280, 720), mw, mh);
        let (_i, _w, _h, _l, _is, _il) = (out.image, out.width, out.height, out.layout, out.is_input, out.input_layout);
        let draws = [HdrDraw { rect: [0.0, 0.0, 1280.0, 720.0], is_hdr: true }];
        let p: HdrParams = fx.hdr.params_from_stack(HdrMode::Pq, 203.0, 1000.0, &draws);
        let (_p2, _trunc): (HdrParams, bool) = HdrParams::from_stack(HdrMode::Sdr, 203.0, 1000.0, &draws);
        fx.hdr.encode(cmd, mixed, scene, vk::Format::R8G8B8A8_UNORM, 1280, 720, &p)?;
        fx.blend.draw(
            cmd,
            &BlendDraw {
                src: gen,
                src_format: FX_FORMAT,
                src_width: 1280,
                src_height: 720,
                src_general: true,
                dst: scene,
                dst_format: FX_FORMAT,
                dst_width: 1280,
                dst_height: 720,
                blit,
            },
        )?;
        fx.forget_image(scene);
        let _m: vk::Format = MIXED_FORMAT;
        let _n: usize = HDRC_MAX_RECTS + FX_SLOTS;
        let _c = color::BannerColor::default().content_peak_nits();
        let _hp = color::HdrPath::Composed;
        let _sc = Scaling::from_i32(8).map(|s| s as i32);
        let _ = (changed, on, filter, order, dev.gpu_name());
        Ok(())
    }
}
