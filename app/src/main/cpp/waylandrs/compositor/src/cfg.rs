//! Settings pushed from Java (JNI setters, any thread) and read by the compositor thread. Plain
//! atomics: every value is independent, like the Classic `volatile int` globals.

use std::sync::atomic::{AtomicBool, AtomicI32, AtomicI64, AtomicU32, Ordering::Relaxed};
use std::sync::Mutex;

pub static HIDE_SHELL: AtomicBool = AtomicBool::new(false);
pub static OUTPUT_REFRESH_MHZ: AtomicI32 = AtomicI32::new(0);
pub static OUTPUT_W: AtomicI32 = AtomicI32::new(0);
pub static OUTPUT_H: AtomicI32 = AtomicI32::new(0);
/// Launch value of zero-copy (before the display exists); afterwards the compositor's own state.
pub static ZERO_COPY: AtomicBool = AtomicBool::new(false);
pub static UBWC: AtomicBool = AtomicBool::new(true);
pub static ASYNC_COPY: AtomicBool = AtomicBool::new(true);
pub static ZC_CLIENT_FENCE: AtomicBool = AtomicBool::new(true);
pub const AUTO_ACTIVATE_OFF: i32 = 0;
pub const AUTO_ACTIVATE_BRING_TO_FRONT: i32 = 1;
pub const AUTO_ACTIVATE_CLICK: i32 = 2;
pub static AUTO_ACTIVATE: AtomicI32 = AtomicI32::new(AUTO_ACTIVATE_BRING_TO_FRONT);
pub static NO_RENDER_NODE: AtomicBool = AtomicBool::new(false);
pub static LAYER_FPS_BITS: AtomicU32 = AtomicU32::new(0);
pub static SCALE_MODE: AtomicI32 = AtomicI32::new(2); // STRETCH until set, as vk_present.c
pub static SCALE_ALIGN: AtomicI32 = AtomicI32::new(0);
pub static FPS_LIMIT: AtomicI32 = AtomicI32::new(0);

/// The display is up (banner_get_display() != NULL): JNI setters switch from "launch value" to "live".
pub static DISPLAY_UP: AtomicBool = AtomicBool::new(false);
/// Zero-copy frames of the last completed 10 s window (nativeZeroCopyFrames).
pub static ZERO_COPY_LAST: AtomicU32 = AtomicU32::new(0);
/// CLOCK_MONOTONIC ns of the last zero-copy frame, 0 = never (nativeZeroCopyLastFrameAgeMs).
pub static LAST_ZERO_COPY_NS: AtomicI64 = AtomicI64::new(0);
/// One-shot first-frame upcall; cleared by nativeResetFirstFrame.
pub static FIRST_FRAME_DONE: AtomicBool = AtomicBool::new(false);
pub static STARTED: AtomicBool = AtomicBool::new(false);

pub struct Driver {
    pub path: Option<String>,
    pub library: Option<String>,
    pub native_lib_dir: Option<String>,
}
pub static DRIVER: Mutex<Driver> = Mutex::new(Driver { path: None, library: None, native_lib_dir: None });

pub fn layer_fps() -> f32 {
    f32::from_bits(LAYER_FPS_BITS.load(Relaxed))
}
pub fn set_layer_fps(hz: f32) {
    let v = if hz > 0.0 && hz.is_finite() { hz } else { 0.0 };
    LAYER_FPS_BITS.store(v.to_bits(), Relaxed);
}

/// The panel's refresh interval from the app's rate (60 Hz when unset): the protocol's nominal refresh.
pub fn nominal_refresh_ns() -> u32 {
    let mut mhz = OUTPUT_REFRESH_MHZ.load(Relaxed);
    if mhz <= 0 {
        mhz = 60000;
    }
    (1_000_000_000_000i64 / mhz as i64) as u32
}

pub fn last_zero_copy_age_ms() -> i32 {
    let t = LAST_ZERO_COPY_NS.load(Relaxed);
    if t <= 0 {
        return -1;
    }
    let d = (bwl_common::time::now_ns() as i64 - t) / 1_000_000;
    d.clamp(0, i32::MAX as i64) as i32
}

/// BANNER_WLRS_* switches for the new behaviour (Improvements list). Read once from the app process
/// environment (container/shortcut env vars are exported into it by the launcher); default on unless
/// noted. `0`, `false`, `off` turn a switch off; `1`, `true`, `on` turn it on.
pub struct Switches {
    pub present_protocol: bool,  // BANNER_WLRS_PRESENT: banner_present_v1 global
    pub choreographer: bool,     // BANNER_WLRS_CHOREOGRAPHER: own AChoreographer vsync thread
    pub frame_timeline: bool,    // BANNER_WLRS_FRAME_TIMELINE: tag transactions with the vsync id
    pub commit_latch: bool,      // BANNER_WLRS_COMMIT_LATCH: zero-copy frames go up at commit
    pub newest_frame: bool,      // BANNER_WLRS_NEWEST_FRAME: a game faster than the screen sends one frame per refresh, the newest (server/latch.rs)
    pub back_pressure: bool,     // BANNER_WLRS_BACK_PRESSURE: setEnableBackPressure for FIFO presents
    pub gpu_fences: bool,        // BANNER_WLRS_GPU_FENCES: acquire fences to SurfaceFlinger, no CPU waits
    pub real_present_time: bool, // BANNER_WLRS_PRESENT_TIME: present fence signal time as "presented"
    pub latch_ready: bool,       // BANNER_WLRS_LATCH_READY: keep the old frame when the new is not ready
    pub fifo_timing: bool,       // BANNER_WLRS_FIFO: wp_fifo_v1 + wp_commit_timing_v1
    pub cap_periods: bool,       // BANNER_WLRS_CAP_PERIODS: FPS cap in whole refresh periods
    pub occlusion: bool,         // BANNER_WLRS_OCCLUSION: skip draws fully under an opaque one
    pub adpf: bool,              // BANNER_WLRS_ADPF: performance hint session on the compositor thread
    pub reuse_tx: bool,          // BANNER_WLRS_REUSE_TX: only changed layer properties sent
    pub compat_globals: bool,    // BANNER_WLRS_COMPAT: cursor-shape, xdg-output, fractional scale, ...
    pub stats: bool,             // BANNER_WLRS_STATS: 10 s timing line
    pub dmabuf_v5: bool,         // BANNER_WLRS_DMABUF_V5: zwp_linux_dmabuf_v1 version 5
    pub xdg_v6: bool,            // BANNER_WLRS_XDG_V6: xdg_wm_base version 6
    pub fg_first: Option<bool>,  // BANNER_WLRS_FG_FIRST: frame generation at game size, effects/upscaler after it (1 always, 0 never; unset = when it costs less, present/fg.rs fg_before_effects)
    pub fg_timeline: bool,       // BANNER_WLRS_FG_TIMELINE: frame generation paced on Choreographer frame timelines
    pub cursor_shape: bool,      // BANNER_WLRS_CURSOR_SHAPE (default OFF): wp_cursor_shape_v1 (Wine then sends shapes, not cursor images)
    pub fg_debug: bool,          // BANNER_WLRS_FG_DEBUG (default OFF): per-present frame-generation pacing lines (present/fg.rs FgDebug)
    pub copy_present_time: bool, // BANNER_WLRS_COPY_PRESENT_TIME (default OFF): copy-path feedback waits for the VK_GOOGLE_display_timing time
}

fn env_flag(name: &str, default: bool) -> bool {
    match std::env::var(name) {
        Ok(v) => {
            let v = v.trim().to_ascii_lowercase();
            if v == "0" || v == "false" || v == "off" || v == "no" {
                false
            } else if v == "1" || v == "true" || v == "on" || v == "yes" {
                true
            } else {
                default
            }
        }
        Err(_) => default,
    }
}

pub fn switches() -> &'static Switches {
    static S: std::sync::OnceLock<Switches> = std::sync::OnceLock::new();
    S.get_or_init(|| Switches {
        present_protocol: env_flag("BANNER_WLRS_PRESENT", true),
        choreographer: env_flag("BANNER_WLRS_CHOREOGRAPHER", true),
        frame_timeline: env_flag("BANNER_WLRS_FRAME_TIMELINE", true),
        commit_latch: env_flag("BANNER_WLRS_COMMIT_LATCH", true),
        newest_frame: env_flag("BANNER_WLRS_NEWEST_FRAME", true),
        back_pressure: env_flag("BANNER_WLRS_BACK_PRESSURE", true),
        gpu_fences: env_flag("BANNER_WLRS_GPU_FENCES", true),
        real_present_time: env_flag("BANNER_WLRS_PRESENT_TIME", true),
        latch_ready: env_flag("BANNER_WLRS_LATCH_READY", true),
        fifo_timing: env_flag("BANNER_WLRS_FIFO", true),
        cap_periods: env_flag("BANNER_WLRS_CAP_PERIODS", true),
        occlusion: env_flag("BANNER_WLRS_OCCLUSION", true),
        adpf: env_flag("BANNER_WLRS_ADPF", true),
        reuse_tx: env_flag("BANNER_WLRS_REUSE_TX", true),
        compat_globals: env_flag("BANNER_WLRS_COMPAT", true),
        stats: env_flag("BANNER_WLRS_STATS", true),
        dmabuf_v5: env_flag("BANNER_WLRS_DMABUF_V5", true),
        xdg_v6: env_flag("BANNER_WLRS_XDG_V6", true),
        fg_first: std::env::var_os("BANNER_WLRS_FG_FIRST").map(|_| env_flag("BANNER_WLRS_FG_FIRST", false)),
        fg_timeline: env_flag("BANNER_WLRS_FG_TIMELINE", true),
        cursor_shape: env_flag("BANNER_WLRS_CURSOR_SHAPE", false),
        fg_debug: env_flag("BANNER_WLRS_FG_DEBUG", false),
        copy_present_time: env_flag("BANNER_WLRS_COPY_PRESENT_TIME", false),
    })
}

pub fn switches_line() -> String {
    let s = switches();
    let mut on = Vec::new();
    let mut off = Vec::new();
    for (n, v) in [
        ("present", s.present_protocol), ("choreographer", s.choreographer), ("frame-timeline", s.frame_timeline),
        ("commit-latch", s.commit_latch), ("newest-frame", s.newest_frame), ("back-pressure", s.back_pressure), ("gpu-fences", s.gpu_fences),
        ("present-time", s.real_present_time), ("latch-ready", s.latch_ready), ("fifo", s.fifo_timing),
        ("cap-periods", s.cap_periods), ("occlusion", s.occlusion), ("adpf", s.adpf), ("reuse-tx", s.reuse_tx),
        ("compat", s.compat_globals), ("stats", s.stats), ("dmabuf-v5", s.dmabuf_v5), ("xdg-v6", s.xdg_v6),
        (match s.fg_first { None => "fg-first (auto)", Some(_) => "fg-first" }, s.fg_first != Some(false)), ("fg-timeline", s.fg_timeline), ("cursor-shape", s.cursor_shape), ("fg-debug", s.fg_debug),
        ("copy-present-time", s.copy_present_time),
    ] {
        if v { on.push(n) } else { off.push(n) }
    }
    format!("Rust engine switches on: {}{}", on.join(", "),
            if off.is_empty() { String::new() } else { format!("; off: {}", off.join(", ")) })
}
