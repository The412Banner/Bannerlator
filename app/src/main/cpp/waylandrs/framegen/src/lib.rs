// SPDX-License-Identifier: GPL-3.0-or-later
//! # bwl_framegen — frame generation for the Rust compositor
//!
//! Rust host side of the three compositor frame-generation engines Classic runs
//! (`waylandcomp/src/framegen_bridge.c` + `framegen_engine.cpp`, map §E4):
//!
//! | kind | name (logs)      | engine                                                                |
//! |------|------------------|-----------------------------------------------------------------------|
//! | 0    | "LSFG Native"    | Lossless Scaling chain, SPIR-V from the user's own `Lossless.dll`     |
//! | 1    | "Win-FG Native"  | win-fg optical flow + synth (ours, MIT), 10 embedded shaders          |
//! | 2    | "WFG Native"     | WinNative's DIS optical flow (qwertypower, MIT), vendored C via FFI   |
//!
//! The engines consume consecutive composed frames and produce up to three interpolated frames
//! that belong BETWEEN the previous real frame and this one. The caller presents the generated
//! frames FIRST and the real frame LAST (one present each). Everything records into the
//! caller's command buffer; no engine creates threads or submits on its own.
//!
//! ## Threads
//! * [`controls`]: every function, any thread (JNI). Setters only store values; the present
//!   thread picks them up on its next frame. Getters read atomics the present thread publishes
//!   (Classic read engine state from JNI threads unsynchronised, map E6-47; this does not).
//! * [`FrameGen`]: one instance, owned by the thread that owns the Vulkan device and records
//!   the frame (the present thread). `FrameGen` is `Send`, not `Sync`.
//!
//! ## JNI (class `com.winlator.star.wayland.WaylandCompositor`, all static; the compositor
//! crate owns the `Java_*` symbols and forwards one to one)
//!
//! | Java                                         | call                                         |
//! |----------------------------------------------|----------------------------------------------|
//! | `nativeSetFrameGenEngine(int kind)`          | [`controls::set_engine`]`(kind)`             |
//! | `nativeSetFrameGenArmed(boolean, int mult)`  | [`controls::set_armed`]`(armed, mult)`       |
//! | `nativeSetLsfgCachePath(String)` (null ok)   | [`controls::set_lsfg_cache_path`]`(Option<&str>)` |
//! | `nativeSetFrameGenTuning(float, float)`      | [`controls::set_tuning`]`(flow_scale, refresh_hz)` |
//! | `nativeSetWinFgTuning(int, int)`             | [`controls::set_winfg_tuning`]`(model, preset)` |
//! | `nativeSetLsfgModel(int, int)`               | [`controls::set_lsfg_model`]`(model, motion detail)` (0 auto, 1 LSFG 3.1, 2 LSFG 4; LSFG 4 refined levels 1..3, 0 = 3) |
//! | `nativeFrameGenProblem()` → int              | [`controls::problem`]`()` (-1 / 0 / 1 / 2)   |
//! | `nativeFrameGenCapsReason()` → String        | [`controls::caps_reason`]`()` ("" never; a reason string) |
//! | `nativeFrameGenStats()` → float[8]           | [`controls::stats`]`()` (Classic's six + running LSFG model, LSFG 4 half precision) |
//!
//! The 10 s `stats` session line appends `" | %u generated frames"` with
//! [`controls::stats_take`]`()` (Classic `compositor.c:4419-4429`).
//!
//! Session-log lines (Classic `banner_log("framegen", …)`) go through the sink set with
//! [`set_session_log`]; default is `bwl_common::log::write(INFO, "framegen", msg)`. Set it to
//! the compositor's session logger so lines land in the session file in Classic's format.
//! Logcat-only lines keep Classic's tags (`BannerWayland`, `LsfgEngine`, `LsfgShaders`,
//! `win-fg`, `wfg-native`, `WFG`).
//!
//! ## Device setup (Classic `vkp_framegen_device_features` / `_device_ready` / `_device_lost`)
//! ```ignore
//! let mut fg = bwl_framegen::FrameGen::new();
//! // Before vkCreateDevice. Instance must be API 1.3 (map P2). Some(chain) when the device can
//! // run the LSFG chain: put chain.p_next() on VkDeviceCreateInfo.pNext and leave
//! // pEnabledFeatures null. No device extensions are needed. Keep `chain` alive until
//! // vkCreateDevice returns. None: create the device as usual (Win-FG/WFG need no feature).
//! let mut chain = fg.device_features(&entry, &instance, pd);
//! // If vkCreateDevice refuses with the chain: log (tag "framegen")
//! //   "the driver refused the LSFG feature set (%s); device created without it"
//! // and retry without it; then pass features_enabled = false.
//! fg.device_ready(&entry, &instance, pd, &device, queue, queue_family, features_enabled);
//! // On VK_ERROR_DEVICE_LOST anywhere: no FrameGen call touches the device afterwards.
//! fg.device_lost();
//! // Drop `fg` BEFORE vkDestroyDevice (Drop waits idle and frees the engine's objects).
//! ```
//!
//! ## Per composed frame (Classic `render_impl`, map P4.2 step 12-16)
//! ```ignore
//! if fg.extra_images() != swapchain_extra { /* rebuild: want minImageCount + 1 + extra */ }
//! let use_fg = fg.active();                 // frame must take the compositor pass
//! let deep = hdr_frame && fg.format_ok(vk::Format::R16G16B16A16_SFLOAT); // FP16 HDR path
//! fg.note_acquire(first_acquire_wait_ns);   // first (real) acquire of the frame only
//! // `input.image`: GENERAL, written earlier in `cmd`, usage TRANSFER_SRC|SAMPLED, size
//! // input.width x input.height. ANY size: the game-size scene before an upscaler (new
//! // order) or the upscaled result (Classic order). A size/format change rebuilds the chain.
//! let out = fg.run(cmd, &bwl_framegen::RunInput {
//!     image, width, height, format, consumer: bwl_framegen::Consumer::Transfer,
//! }, timeline.as_ref());
//! for k in 0..out.presents() {              // = generated + 1
//!     let img = out.image(k).unwrap_or(image); // None for the last present = the real frame
//!     let when = out.targets[k];             // PresentTarget::ASAP unless a timeline was given
//!     /* blit/upscale img to a swapchain image or layer buffer and present it */
//! }
//! fg.presented(generated_frames_that_reached_the_screen);
//! ```
//! * [`FrameGen::run`] returns `generated = 0` whenever it must not generate (disarmed,
//!   engine failed, size 0, warming up, …); then present the input alone.
//! * Generated images are `out.width x out.height` (= input size), `out.format`, layout
//!   GENERAL for their whole life, their writes made visible to the `consumer` stage
//!   (Transfer = blit, Classic; Shader = sampled by a fragment/compute pass).
//! * Pacing. Without a timeline (`None`) it is Classic: generated frames then the real frame
//!   on consecutive FIFO vblanks, plus the queue guard (qwertypower's WinNative PR #797 idea)
//!   fed by `note_acquire`/`presented`. With a [`VsyncTimeline`] (Choreographer frame
//!   timelines: expected present times, deadlines, vsync ids) the presents of one source
//!   frame are spread evenly across the source frame interval on real vsync slots and each
//!   gets a [`PresentTarget`] (`vsync_id` for `ASurfaceTransaction_setFrameTimeline`,
//!   `desired_present_ns` for `VK_GOOGLE_display_timing` / desired present time). The same
//!   "more than two images queued ahead → one generated frame left out" rule applies.
//! * Layer mode never runs frame generation in Classic (one buffer per transaction cannot
//!   pace, map E6-45); with a timeline it can, the targets are what makes that possible.
//! * In flight: at most TWO frames that called `run` may be on the GPU at once, on one queue
//!   (Classic waits for every compositor-pass frame). Win-FG rewrites descriptor sets and
//!   host-visible uniforms per frame and rotates them over three slots; a size/format change,
//!   an engine switch and a ring rebuild wait for the device to go idle.
//!
//! ## Port notes (behaviour differences from Classic, all deliberate)
//! * Win-FG 3x/4x: Classic rewrote ONE synth descriptor set + UBO for every generated frame of
//!   a source frame inside one command buffer, so every generated frame used the last one's
//!   output view and alpha. Here each generated frame has its own set/UBO (2x unchanged).
//! * Win-FG resize: Classic dropped the old descriptor scratch without freeing it (UBO leak,
//!   pool exhaustion after a few resizes); here it is freed after the device-idle wait.
//! * LSFG: the 7 gamma / 3 delta instances share one pipeline per stage (15 instead of 65
//!   identical pipelines); same shaders, layouts, bindings and dispatches.
//! * Not ported, unused on this path in Classic too: the LSFG probe governor (off, thermal
//!   reads -1), the Vulkan 1.1/1.2 compat path (`allow_vk11 = false`; `downgrade_spirv` is
//!   ported and tested but never needed on a 1.3 device), win-fg's env/conf.toml loader,
//!   Classic's "lsfg-native: dispatch incomplete" (ash resolves every core entry point).
//! * Session lines and their texts are Classic's; the Win-FG build string reads
//!   `chain v0.3.0, src rs-<hash of the Rust port + shader header>`.
//!
//! ## Licences and credits
//! * Win-FG Native: The412Banner, MIT (`licenses/LICENSE.win-fg`); model 3 optical flow
//!   adapted from AMD FidelityFX SDK FSR3 Optical Flow, MIT
//!   (`licenses/NOTICE_FIDELITYFX_OPTICALFLOW.md`). Shaders = the committed SPIR-V, byte for
//!   byte (`build.rs`).
//! * WFG Native: qwertypower (DEVAR Entertainment LLC), MIT (`licenses/LICENSE.wfg`);
//!   algorithms from OF_DIS (Till Kroeger et al.) and OpenCV DIS/Farneback (Apache-2.0).
//!   `vkr_dis.c` is compiled unmodified from `../../winlator/wfg` (WinNative 72d145bc).
//! * LSFG Native: chain, pacer and cache format ported from Bannerlator's C++
//!   (`../../winlator/lsfg`), itself ported from WinNative (GPL-3.0-or-later), LSFG port
//!   credited to Camille LaVey / the Eden Emulator Project, following upstream lsfg-vk
//!   (PancakeTAS). No Lossless Scaling shader is bundled: the SPIR-V comes from the cache the
//!   app builds from the user's own `Lossless.dll` (`LsfgNative.ensureCache`, DXVK's dxbc
//!   translator, Zlib) and is loaded byte for byte.
//! * LSFG Native, LSFG 4 model (`lsfg/chain4.rs`): the compute graph of MAKO by Eugenio Segala
//!   and contributors (GPL-3.0-or-later, `lsfg40.{hpp,cpp}` at 118f9a7) as snoozeGG's
//!   LSFG4-Android ports it to the DXVK translator (GPL-3.0-or-later, e8129d8), on the frame
//!   generation core of FrankBarretta's LSFG-Android and PancakeTAS's lsfg-vk. Its 32 shaders
//!   come from the same cache (Lossless Scaling 3.3+), half precision converted at import by
//!   `liblsfg4fp16.so` (SPIRV-Tools, Apache-2.0).
//!
//! This crate is GPL-3.0-or-later as a whole.

pub mod controls;

mod bridge;
mod engine;
mod gputime;
mod log;
mod lsfg;
mod pacing;
mod ring;
mod vkutil;
mod wfg;
mod winfg;

pub use bridge::{Consumer, DeviceFeatureChain, FrameGen, RunInput, RunOutput};
pub use log::set_session_log;
pub use pacing::{PresentTarget, TimelinePacer, VsyncSlot, VsyncTimeline};

/// Engine kinds, same values as Java `FG_ENGINE_LSFG / FG_ENGINE_WINFG / FG_ENGINE_WFG`.
pub const ENGINE_LSFG: i32 = 0;
pub const ENGINE_WINFG: i32 = 1;
pub const ENGINE_WFG: i32 = 2;

/// Hard ceiling on generated frames per source frame (2x..4x → 1..3), as on X11.
pub const MAX_GENERATIONS: u32 = 3;

/// Name of engine `kind` as the logs spell it (Classic `fge_engine_name`).
pub fn engine_name(kind: i32) -> &'static str {
    match kind {
        ENGINE_WFG => "WFG Native",
        ENGINE_WINFG => "Win-FG Native",
        _ => "LSFG Native",
    }
}
