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
/// presented fps incl. generated frames, thermal (-1 none), ms per generated frame (-1)}.
/// The governor is off on this path, so trusted = planned; thermal and GPU ms are never
/// measured here (Classic returns the same -1s).
pub fn stats() -> [f32; 6] {
    let planned = PLANNED.load(Ordering::SeqCst) as f32;
    [
        planned,
        planned,
        f32::from_bits(SOURCE_RATE.load(Ordering::SeqCst)),
        f32::from_bits(PRESENTED_RATE.load(Ordering::SeqCst)),
        -1.0,
        -1.0,
    ]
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
pub(crate) fn take_cfg_dirty() -> bool {
    CFG_DIRTY.swap(false, Ordering::SeqCst)
}
pub(crate) fn mark_cfg_dirty() {
    CFG_DIRTY.store(true, Ordering::SeqCst);
}
pub(crate) fn tuning() -> Tuning {
    *lock(&TUNING)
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
        assert_eq!(stats(), [2.0, 2.0, 40.0, 120.0, -1.0, -1.0]);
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
