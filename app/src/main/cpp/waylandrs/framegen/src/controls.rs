// SPDX-License-Identifier: GPL-3.0-or-later
//! App controls and JNI getters (any thread). Classic `framegen_bridge.c` "app controls",
//! `vkp_framegen_problem`, `vkp_framegen_caps_reason`, `vkp_framegen_stats`,
//! `vkp_framegen_stats_take`. Setters only store values; [`crate::FrameGen`] reads them on its
//! next frame. Getters read state the present thread publishes here (atomics), so a JNI thread
//! never touches engine objects.

use std::sync::atomic::{AtomicBool, AtomicI32, AtomicU32, Ordering};
use std::sync::Mutex;

use crate::log::{lcat, DEBUG};
use crate::{ENGINE_LSFG, ENGINE_WFG, ENGINE_WINFG, MAX_GENERATIONS};

// ---- app controls (written from any thread, read on the present thread) ----------------------
static KIND: AtomicI32 = AtomicI32::new(ENGINE_LSFG);
static ARMED: AtomicBool = AtomicBool::new(false);
static MULT: AtomicI32 = AtomicI32::new(2);
static MODEL: AtomicI32 = AtomicI32::new(3);
static PRESET: AtomicI32 = AtomicI32::new(2);
static CFG_DIRTY: AtomicBool = AtomicBool::new(true);
static CACHE_GEN: AtomicI32 = AtomicI32::new(0);
static LSFG_MODEL: AtomicI32 = AtomicI32::new(LSFG_MODEL_AUTO);
static LSFG4_REFINED: AtomicI32 = AtomicI32::new(LSFG4_REFINED_DEFAULT);

#[derive(Clone, Copy, Debug, PartialEq)]
pub(crate) struct Tuning {
    pub flow: f32,
    pub refresh_hz: f32,
}
static TUNING: Mutex<Tuning> = Mutex::new(Tuning { flow: 0.8, refresh_hz: 0.0 });
static CACHE_PATH: Mutex<Option<String>> = Mutex::new(None);

// ---- failure memory (present thread writes, JNI reads) ---------------------------------------
// The engine of this kind (with this cache) could not start or build its chain. Not retried
// every frame; only a new cache path clears it (or another kind failing, which overwrites it).
// Re-selecting the failed kind stays failed - Classic behaviour (map E6-37), kept.
static FAILED_KIND: AtomicI32 = AtomicI32::new(-1);
static FAILED_CACHE_GEN: AtomicI32 = AtomicI32::new(-1);

// ---- published by the present thread ----------------------------------------------------------
static DEV_READY: AtomicBool = AtomicBool::new(false);
static CAPS_OK: [AtomicBool; 3] = [AtomicBool::new(false), AtomicBool::new(false), AtomicBool::new(false)];
/// Kind of the running engine when it reports "unavailable" (chain build failed), else -1.
static UNAVAILABLE_KIND: AtomicI32 = AtomicI32::new(-1);
static CAPS_REASON: Mutex<String> = Mutex::new(String::new());
static PLANNED: AtomicU32 = AtomicU32::new(0);
static SOURCE_RATE: AtomicU32 = AtomicU32::new(0); // f32 bits
static PRESENTED_RATE: AtomicU32 = AtomicU32::new(0); // f32 bits
static STAT_GENERATED: AtomicU32 = AtomicU32::new(0);
/// LSFG model that runs (0 none, 31 LSFG 3.1, 40 LSFG 4) and whether LSFG 4 runs in half precision.
static RUNNING_MODEL: AtomicU32 = AtomicU32::new(0);
static RUNNING_FP16: AtomicBool = AtomicBool::new(false);
/// LSFG 4 was asked for (or Auto) and LSFG 3.1 runs instead.
static LSFG4_REFUSED: AtomicBool = AtomicBool::new(false);
/// Frame generation GPU ms per real frame, p50 of the last 10 s (f32 bits; -1 = not measured).
static GPU_MS: AtomicU32 = AtomicU32::new(0xbf80_0000);

/// `nativeSetLsfgModel` values (Java `WaylandCompositor.LSFG_MODEL_*`).
pub const LSFG_MODEL_AUTO: i32 = 0;
pub const LSFG_MODEL_3_1: i32 = 1;
pub const LSFG_MODEL_4: i32 = 2;
/// LSFG 4 "motion detail": refined motion levels (MAKO lsfg40.cpp:34 defaultRefinedLevels = 3).
pub const LSFG4_REFINED_DEFAULT: i32 = 3;

fn lock<T>(m: &Mutex<T>) -> std::sync::MutexGuard<'_, T> {
    // panic = "abort" in this workspace, so a poisoned lock cannot be observed; recover anyway.
    m.lock().unwrap_or_else(|e| e.into_inner())
}

/// Unknown kinds fall back to LSFG (Classic `vkp_framegen_set_engine`).
pub(crate) fn sanitize_kind(kind: i32) -> i32 {
    match kind {
        ENGINE_LSFG | ENGINE_WINFG | ENGINE_WFG => kind,
        _ => ENGINE_LSFG,
    }
}
/// Multiplier 2..4.
pub(crate) fn clamp_multiplier(m: i32) -> i32 {
    m.clamp(2, MAX_GENERATIONS as i32 + 1)
}
pub(crate) fn clamp_flow(flow: f32) -> f32 {
    // Same order as Classic (two ifs): a NaN stays NaN; the engines clamp again.
    let mut f = flow;
    if f < 0.25 {
        f = 0.25;
    }
    if f > 1.0 {
        f = 1.0;
    }
    f
}
pub(crate) fn sanitize_refresh(hz: f32) -> f32 {
    if hz > 1.0 {
        hz
    } else {
        0.0
    }
}
pub(crate) fn sanitize_model(model: i32) -> i32 {
    if model == 3 {
        3
    } else {
        4
    }
}
pub(crate) fn clamp_preset(p: i32) -> i32 {
    p.clamp(0, 2)
}
pub(crate) fn sanitize_refined(d: i32) -> i32 {
    if (1..=3).contains(&d) {
        d
    } else {
        LSFG4_REFINED_DEFAULT
    }
}
pub(crate) fn sanitize_lsfg_model(m: i32) -> i32 {
    match m {
        LSFG_MODEL_3_1 | LSFG_MODEL_4 => m,
        _ => LSFG_MODEL_AUTO,
    }
}
/// `BANNER_LSFG_MODEL` = auto | 4 | 3.1 (tests): wins over the app's setting while set.
pub(crate) fn parse_model_env(v: &str) -> Option<i32> {
    match v.trim().to_ascii_lowercase().as_str() {
        "auto" => Some(LSFG_MODEL_AUTO),
        "4" | "4.0" | "lsfg4" => Some(LSFG_MODEL_4),
        "3.1" | "3" | "31" | "lsfg3.1" => Some(LSFG_MODEL_3_1),
        _ => None,
    }
}
// Read when the engine configures, not once per process: the app process outlives a game and
// `WaylandEngine.exportRustSwitches` sets or clears these per session.
fn env_model() -> Option<i32> {
    std::env::var("BANNER_LSFG_MODEL").ok().and_then(|v| parse_model_env(&v))
}
/// `BANNER_LSFG4_FP16=0`: LSFG 4 runs its fp32 shaders even where half precision is available.
pub(crate) fn fp16_allowed() -> bool {
    std::env::var("BANNER_LSFG4_FP16").map_or(true, |v| v.trim() != "0")
}
/// `BANNER_LSFG4_FP16_ONLY=405,406,…` (tests): only these LSFG 4 stages run half precision.
/// None = every stage the cache converted.
pub(crate) fn fp16_only() -> Option<Vec<u32>> {
    let v = std::env::var("BANNER_LSFG4_FP16_ONLY").ok()?;
    Some(v.split(',').filter_map(|t| t.trim().parse().ok()).collect())
}
pub(crate) fn model_name(m: i32) -> &'static str {
    match m {
        LSFG_MODEL_3_1 => "3.1",
        LSFG_MODEL_4 => "4",
        _ => "auto",
    }
}

/// `nativeSetFrameGenEngine`: 0 LSFG Native, 1 Win-FG Native, 2 WFG Native (others → 0).
pub fn set_engine(kind: i32) {
    KIND.store(sanitize_kind(kind), Ordering::SeqCst);
    CFG_DIRTY.store(true, Ordering::SeqCst);
}

/// `nativeSetFrameGenArmed`: multiplier 2..4; `armed = false` stops generating (the engine and
/// its ring stay for a re-arm).
pub fn set_armed(armed: bool, multiplier: i32) {
    let m = clamp_multiplier(multiplier);
    if MULT.swap(m, Ordering::SeqCst) != m {
        CFG_DIRTY.store(true, Ordering::SeqCst);
    }
    ARMED.store(armed, Ordering::SeqCst);
    lcat!(DEBUG, "BannerWayland", "framegen: set_armed({}, x{})", i32::from(armed), m);
}

/// `nativeSetLsfgCachePath`: the SPIR-V cache `LsfgNative.ensureCache` built from the user's
/// Lossless.dll (`files/lsfg-native/shaders.cache`); `None` clears it. A change (including
/// to/from None) clears a remembered start failure.
pub fn set_lsfg_cache_path(path: Option<&str>) {
    let mut g = lock(&CACHE_PATH);
    if g.as_deref() != path {
        *g = path.map(str::to_owned);
        CACHE_GEN.fetch_add(1, Ordering::SeqCst);
    }
}

/// `nativeSetFrameGenTuning`: flow scale (clamped 0.25..1.0) and the panel's refresh rate
/// (≤ 1 = unknown; the queue guard is then off).
pub fn set_tuning(flow_scale: f32, refresh_hz: f32) {
    {
        let mut t = lock(&TUNING);
        t.flow = clamp_flow(flow_scale);
        t.refresh_hz = sanitize_refresh(refresh_hz);
    }
    CFG_DIRTY.store(true, Ordering::SeqCst);
}

/// `nativeSetWinFgTuning`: Win-FG model (3, else 4) and performance preset (0..2).
pub fn set_winfg_tuning(model: i32, perf_preset: i32) {
    MODEL.store(sanitize_model(model), Ordering::SeqCst);
    PRESET.store(clamp_preset(perf_preset), Ordering::SeqCst);
    CFG_DIRTY.store(true, Ordering::SeqCst);
}

/// `nativeSetLsfgModel`: LSFG Native model, [`LSFG_MODEL_AUTO`] (LSFG 4 when the cache has it,
/// else 3.1), [`LSFG_MODEL_3_1`] or [`LSFG_MODEL_4`] (others → auto), and LSFG 4's motion detail
/// (refined levels 1..3; anything else → 3). A change rebuilds the chain on the next frame (device
/// idle wait).
pub fn set_lsfg_model(model: i32, motion_detail: i32) {
    let m = sanitize_lsfg_model(model);
    let d = sanitize_refined(motion_detail);
    let a = LSFG_MODEL.swap(m, Ordering::SeqCst) != m;
    let b = LSFG4_REFINED.swap(d, Ordering::SeqCst) != d;
    if a || b {
        CFG_DIRTY.store(true, Ordering::SeqCst);
    }
}

/// `nativeFrameGenProblem` (same codes as `VulkanRenderer.getFrameGenProblem()`): -1 not known
/// yet (device not up), 0 fine, 1 the driver lacks what the selected engine needs
/// ([`caps_reason`] says what), 2 the engine failed to start or to build its chain.
pub fn problem() -> i32 {
    if !DEV_READY.load(Ordering::SeqCst) {
        return -1;
    }
    let kind = KIND.load(Ordering::SeqCst);
    if !caps_ok(kind) {
        return 1;
    }
    if start_failed_for(kind) {
        return 2;
    }
    if UNAVAILABLE_KIND.load(Ordering::SeqCst) == kind {
        return 2;
    }
    0
}

/// `nativeFrameGenCapsReason`: why the LSFG gates fail, or "supported (…)"; "not probed"
/// before the device is up.
pub fn caps_reason() -> String {
    let g = lock(&CAPS_REASON);
    if g.is_empty() {
        "not probed".to_owned()
    } else {
        g.clone()
    }
}

/// `nativeFrameGenStats`: {generations trusted, generations planned, real (source) fps,
/// presented fps incl. generated frames, thermal (-1 none), frame generation GPU ms per real frame
/// (p50 of the last 10 s, -1 = not measured),
/// LSFG model that runs (0 none, 31 = 3.1, 40 = 4), 1 when LSFG 4 runs in half precision}.
/// The governor is off on this path, so trusted = planned; thermal and GPU ms are never
/// measured here (Classic returns the same -1s and only the first six).
pub fn stats() -> [f32; 8] {
    let planned = PLANNED.load(Ordering::SeqCst) as f32;
    [
        planned,
        planned,
        f32::from_bits(SOURCE_RATE.load(Ordering::SeqCst)),
        f32::from_bits(PRESENTED_RATE.load(Ordering::SeqCst)),
        -1.0,
        f32::from_bits(GPU_MS.load(Ordering::SeqCst)),
        RUNNING_MODEL.load(Ordering::SeqCst) as f32,
        if RUNNING_FP16.load(Ordering::SeqCst) { 1.0 } else { 0.0 },
    ]
}

/// The chain that runs, or will before its first frame (what one frame costs depends on it).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Running {
    Lsfg4,
    Lsfg31,
    WinFg,
    Wfg,
}

/// The selected engine's chain and its generated frames per real frame.
pub fn running() -> (Running, u32) {
    let e = match kind() {
        ENGINE_WINFG => Running::WinFg,
        ENGINE_WFG => Running::Wfg,
        _ if lsfg_model() == LSFG_MODEL_3_1 || LSFG4_REFUSED.load(Ordering::SeqCst) => Running::Lsfg31,
        _ => Running::Lsfg4,
    };
    (e, (mult() - 1).max(0) as u32)
}

/// Generated frames presented since the last call (the 10 s stats line).
pub fn stats_take() -> u32 {
    STAT_GENERATED.swap(0, Ordering::SeqCst)
}

// ---- crate-internal accessors ------------------------------------------------------------------

pub(crate) fn kind() -> i32 {
    KIND.load(Ordering::SeqCst)
}
pub(crate) fn armed() -> bool {
    ARMED.load(Ordering::SeqCst)
}
pub(crate) fn mult() -> i32 {
    MULT.load(Ordering::SeqCst)
}
pub(crate) fn model() -> i32 {
    MODEL.load(Ordering::SeqCst)
}
pub(crate) fn preset() -> i32 {
    PRESET.load(Ordering::SeqCst)
}
/// The LSFG model to run: `BANNER_LSFG_MODEL` when set, else the app's choice.
pub(crate) fn lsfg_model() -> i32 {
    env_model().unwrap_or_else(|| LSFG_MODEL.load(Ordering::SeqCst))
}
pub(crate) fn lsfg_model_from_env() -> bool {
    env_model().is_some()
}
/// LSFG 4 refined levels: `BANNER_LSFG4_REFINED` = 1|2|3 when set, else the app's motion detail.
pub(crate) fn lsfg4_refined() -> u32 {
    let env = std::env::var("BANNER_LSFG4_REFINED").ok().and_then(|v| v.trim().parse::<i32>().ok()).filter(|d| (1..=3).contains(d));
    env.unwrap_or_else(|| LSFG4_REFINED.load(Ordering::SeqCst)) as u32
}
pub(crate) fn take_cfg_dirty() -> bool {
    CFG_DIRTY.swap(false, Ordering::SeqCst)
}
pub(crate) fn mark_cfg_dirty() {
    CFG_DIRTY.store(true, Ordering::SeqCst);
}
pub(crate) fn tuning() -> Tuning {
    *lock(&TUNING)
}
/// `BANNER_WLRS_FG_FLOW=<0.25..1.0>` (tests): the flow scale the engines use instead of the app's
/// while set; read when the engine is configured.
pub(crate) fn flow_env() -> Option<f32> {
    std::env::var("BANNER_WLRS_FG_FLOW").ok().and_then(|v| v.trim().parse::<f32>().ok()).filter(|f| f.is_finite()).map(clamp_flow)
}
pub(crate) fn cache_path() -> Option<String> {
    lock(&CACHE_PATH).clone()
}
pub(crate) fn start_failed_for(kind: i32) -> bool {
    FAILED_KIND.load(Ordering::SeqCst) == kind
        && FAILED_CACHE_GEN.load(Ordering::SeqCst) == CACHE_GEN.load(Ordering::SeqCst)
}
pub(crate) fn mark_failed(kind: i32) {
    FAILED_CACHE_GEN.store(CACHE_GEN.load(Ordering::SeqCst), Ordering::SeqCst);
    FAILED_KIND.store(kind, Ordering::SeqCst);
}
pub(crate) fn caps_ok(kind: i32) -> bool {
    usize::try_from(kind).ok().and_then(|k| CAPS_OK.get(k)).is_some_and(|c| c.load(Ordering::SeqCst))
}
pub(crate) fn publish_device(ready: bool, caps: [bool; 3], reason: &str) {
    for (slot, ok) in CAPS_OK.iter().zip(caps) {
        slot.store(ok, Ordering::SeqCst);
    }
    *lock(&CAPS_REASON) = reason.to_owned();
    DEV_READY.store(ready, Ordering::SeqCst);
}
pub(crate) fn publish_reason(reason: &str) {
    *lock(&CAPS_REASON) = reason.to_owned();
}
pub(crate) fn publish_unavailable(kind: i32) {
    UNAVAILABLE_KIND.store(kind, Ordering::SeqCst);
}
pub(crate) fn publish_planned(n: u32) {
    PLANNED.store(n, Ordering::SeqCst);
}
pub(crate) fn publish_rates(source: f32, presented: f32) {
    SOURCE_RATE.store(source.to_bits(), Ordering::SeqCst);
    PRESENTED_RATE.store(presented.to_bits(), Ordering::SeqCst);
}
/// `model`: 0 none, 31 LSFG 3.1, 40 LSFG 4.
pub(crate) fn publish_running_model(model: u32, fp16: bool) {
    RUNNING_MODEL.store(model, Ordering::SeqCst);
    LSFG4_REFUSED.store(model == 31 && lsfg_model() != LSFG_MODEL_3_1, Ordering::SeqCst);
    RUNNING_FP16.store(fp16, Ordering::SeqCst);
}
pub(crate) fn publish_gpu_ms(ms: f32) {
    GPU_MS.store(ms.to_bits(), Ordering::SeqCst);
}
pub(crate) fn add_generated(n: u32) {
    STAT_GENERATED.fetch_add(n, Ordering::SeqCst);
}

/// Serialises the tests that touch the process-wide statics.
#[cfg(test)]
pub(crate) static TEST_LOCK: Mutex<()> = Mutex::new(());

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn clamps_match_classic() {
        assert_eq!(sanitize_kind(7), ENGINE_LSFG);
        assert_eq!(sanitize_kind(-1), ENGINE_LSFG);
        assert_eq!(sanitize_kind(ENGINE_WFG), ENGINE_WFG);
        assert_eq!(clamp_multiplier(1), 2);
        assert_eq!(clamp_multiplier(9), 4);
        assert_eq!(clamp_multiplier(3), 3);
        assert_eq!(clamp_flow(0.1), 0.25);
        assert_eq!(clamp_flow(1.5), 1.0);
        assert_eq!(clamp_flow(0.8), 0.8);
        assert_eq!(sanitize_refresh(1.0), 0.0);
        assert_eq!(sanitize_refresh(120.0), 120.0);
        assert_eq!(sanitize_model(3), 3);
        assert_eq!(sanitize_model(0), 4);
        assert_eq!(clamp_preset(-3), 0);
        assert_eq!(clamp_preset(5), 2);
        assert_eq!(sanitize_lsfg_model(9), LSFG_MODEL_AUTO);
        assert_eq!(sanitize_lsfg_model(LSFG_MODEL_4), LSFG_MODEL_4);
        assert_eq!(parse_model_env("Auto"), Some(LSFG_MODEL_AUTO));
        assert_eq!(parse_model_env("4"), Some(LSFG_MODEL_4));
        assert_eq!(parse_model_env(" 3.1 "), Some(LSFG_MODEL_3_1));
        assert_eq!(parse_model_env("5"), None);
        assert_eq!(model_name(LSFG_MODEL_4), "4");
    }

    // The statics are process-wide; everything that touches them lives in this one test.
    #[test]
    fn controls_state_machine() {
        let _g = TEST_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        assert_eq!(caps_reason(), "not probed");
        set_engine(ENGINE_WINFG);
        assert_eq!(kind(), ENGINE_WINFG);
        let _ = take_cfg_dirty();
        set_armed(true, 3);
        assert!(armed());
        assert_eq!(mult(), 3);
        assert!(take_cfg_dirty(), "a multiplier change marks the config dirty");
        set_armed(true, 3);
        assert!(!take_cfg_dirty(), "same multiplier: not dirty");

        // problem(): -1 before the device, 1 without caps, 2 after a failure, 0 fine.
        assert_eq!(problem(), -1);
        publish_device(true, [false, true, true], "unsupported: driver lacks vulkanMemoryModel");
        set_engine(ENGINE_LSFG);
        assert_eq!(problem(), 1);
        set_engine(ENGINE_WINFG);
        assert_eq!(problem(), 0);
        mark_failed(ENGINE_WINFG);
        assert_eq!(problem(), 2);
        // Re-selecting does not clear it; a new cache path does.
        set_engine(ENGINE_WINFG);
        assert_eq!(problem(), 2);
        set_lsfg_cache_path(Some("/x/shaders.cache"));
        assert_eq!(problem(), 0);
        set_lsfg_cache_path(Some("/x/shaders.cache"));
        assert!(!start_failed_for(ENGINE_WINFG));
        publish_unavailable(ENGINE_WINFG);
        assert_eq!(problem(), 2);
        publish_unavailable(-1);

        publish_planned(2);
        publish_rates(40.0, 120.0);
        publish_running_model(40, true);
        assert_eq!(stats(), [2.0, 2.0, 40.0, 120.0, -1.0, -1.0, 40.0, 1.0]);
        if std::env::var("BANNER_LSFG_MODEL").is_err() {
            set_engine(ENGINE_LSFG);
            set_lsfg_model(LSFG_MODEL_AUTO, 3);
            assert_eq!(running(), (Running::Lsfg4, (mult() - 1) as u32), "expected before the first frame");
            publish_running_model(31, false);
            assert_eq!(running().0, Running::Lsfg31, "Auto fell back to 3.1");
            publish_running_model(40, true);
            assert_eq!(running().0, Running::Lsfg4);
            set_lsfg_model(LSFG_MODEL_3_1, 3);
            assert_eq!(running().0, Running::Lsfg31);
            publish_running_model(31, false);
            set_lsfg_model(LSFG_MODEL_AUTO, 3);
            assert_eq!(running().0, Running::Lsfg4, "3.1 by choice is not a refusal");
            set_engine(ENGINE_WFG);
            assert_eq!(running().0, Running::Wfg);
            set_engine(ENGINE_LSFG);
        }
        publish_running_model(0, false);
        let _ = take_cfg_dirty();
        set_lsfg_model(LSFG_MODEL_4, 3);
        assert!(take_cfg_dirty(), "a model change marks the config dirty");
        set_lsfg_model(LSFG_MODEL_4, 3);
        assert!(!take_cfg_dirty());
        set_lsfg_model(LSFG_MODEL_4, 1);
        assert!(take_cfg_dirty(), "a motion detail change marks the config dirty");
        if std::env::var("BANNER_LSFG4_REFINED").is_err() {
            assert_eq!(lsfg4_refined(), 1);
        }
        set_lsfg_model(LSFG_MODEL_4, 9);
        if std::env::var("BANNER_LSFG4_REFINED").is_err() {
            assert_eq!(lsfg4_refined(), 3, "out of range = the default");
        }
        let _ = take_cfg_dirty();
        if !lsfg_model_from_env() {
            assert_eq!(lsfg_model(), LSFG_MODEL_4);
        }
        set_lsfg_model(LSFG_MODEL_AUTO, 3);
        add_generated(5);
        add_generated(3);
        assert_eq!(stats_take(), 8);
        assert_eq!(stats_take(), 0);

        set_tuning(2.0, 0.5);
        assert_eq!(tuning(), Tuning { flow: 1.0, refresh_hz: 0.0 });
        set_winfg_tuning(9, 7);
        assert_eq!((model(), preset()), (4, 2));
        assert_eq!(cache_path().as_deref(), Some("/x/shaders.cache"));
        set_lsfg_cache_path(None);
        assert_eq!(cache_path(), None);
        publish_device(false, [false; 3], "");
        set_armed(false, 2);
    }
}
