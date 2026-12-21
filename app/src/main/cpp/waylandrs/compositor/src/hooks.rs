//! Where the Classic present path calls the effects chain, frame generation and HDR compose
//! (vk_present.c ~1930-2110) and how this engine does it:
//! - effects: `Presenter::fx_sync/fx_active/fx_blit_filter` (bwl_fx::EffectsChain), the chain itself in
//!   copy.rs `record_pass` = Classic `vkp_effects_run` on the composed scene (the copy path and the
//!   layer pass). Settings: JNI -> `bwl_fx::EffectsControl::global()`.
//! - alpha blend: copy.rs `record_draw` -> `bwl_fx::BlendPass::draw` for translucent draws.
//! - HDR compose/encode (`bwl_fx::HdrCompose`): copy.rs `compose_hdr` (Classic compose_hdr) inside the
//!   compositor pass; route 1 = layer.rs `layer_present_hdr_scene` (one 10-bit PQ picture on the game
//!   layer), route 2 = copy.rs `render` with an HdrFrame (PQ into an HDR10 swapchain, else tone-mapped;
//!   FP16 scene for frame generation where the engine takes it).
//! - frame generation: settings -> `bwl_framegen::controls` (feature `framegen`, on by default); the
//!   engine runs on the copy path in present/fg.rs + copy.rs `render` (Classic render_impl step 12-16):
//!   generated frames first, the real frame last, one FIFO present each. With effects on
//!   too, LSFG (4 and 3.1) runs at game size and the effects chain (upscaler) on every output frame
//!   after it when that costs less (present/fg.rs `fg_before_effects`); BANNER_WLRS_FG_FIRST=1 / 0 =
//!   always / never.

pub fn blit_filter_without_fx() -> ash::vk::Filter {
    ash::vk::Filter::LINEAR
}

#[cfg(feature = "framegen")]
mod fg {
    pub fn set_engine(k: i32) { bwl_framegen::controls::set_engine(k) }
    pub fn set_armed(a: bool, m: i32) { bwl_framegen::controls::set_armed(a, m) }
    pub fn set_cache_path(p: Option<&str>) { bwl_framegen::controls::set_lsfg_cache_path(p) }
    pub fn set_tuning(f: f32, hz: f32) { bwl_framegen::controls::set_tuning(f, hz) }
    pub fn set_winfg_tuning(m: i32, p: i32) { bwl_framegen::controls::set_winfg_tuning(m, p) }
    pub fn set_lsfg_model(m: i32, d: i32) { bwl_framegen::controls::set_lsfg_model(m, d) }
    pub fn problem() -> i32 { bwl_framegen::controls::problem() }
    pub fn caps_reason() -> String { bwl_framegen::controls::caps_reason().to_string() }
    pub fn stats() -> [f32; 8] { bwl_framegen::controls::stats() }
    pub fn stats_take() -> u32 { bwl_framegen::controls::stats_take() }
}

#[cfg(not(feature = "framegen"))]
mod fg {
    use std::sync::atomic::{AtomicBool, AtomicI32, Ordering::Relaxed};
    static KIND: AtomicI32 = AtomicI32::new(0);
    static ARMED: AtomicBool = AtomicBool::new(false);
    static MULT: AtomicI32 = AtomicI32::new(2);
    pub fn set_engine(k: i32) { KIND.store(if (0..=2).contains(&k) { k } else { 0 }, Relaxed) }
    pub fn set_armed(a: bool, m: i32) {
        ARMED.store(a, Relaxed);
        MULT.store(m.clamp(2, 4), Relaxed);
        crate::slog::logcat(bwl_common::log::DEBUG, &format!("framegen: set_armed({}, x{})", a as i32, m.clamp(2, 4)));
    }
    pub fn set_cache_path(_p: Option<&str>) {}
    pub fn set_tuning(_f: f32, _hz: f32) {}
    pub fn set_winfg_tuning(_m: i32, _p: i32) {}
    pub fn set_lsfg_model(_m: i32, _d: i32) {}
    pub fn problem() -> i32 { if crate::cfg::DISPLAY_UP.load(Relaxed) { 1 } else { -1 } }
    pub fn caps_reason() -> String { "frame-generation engines not built into this compositor".into() }
    pub fn stats() -> [f32; 8] { [0.0, 0.0, 0.0, 0.0, -1.0, -1.0, 0.0, 0.0] }
    pub fn stats_take() -> u32 { 0 }
}

pub fn fg_set_engine(k: i32) { fg::set_engine(k) }
pub fn fg_set_armed(a: bool, m: i32) { fg::set_armed(a, m) }
pub fn fg_set_cache_path(p: Option<&str>) { fg::set_cache_path(p) }
pub fn fg_set_tuning(f: f32, hz: f32) { fg::set_tuning(f, hz) }
pub fn fg_set_winfg_tuning(m: i32, p: i32) { fg::set_winfg_tuning(m, p) }
pub fn fg_set_lsfg_model(m: i32, d: i32) { fg::set_lsfg_model(m, d) }
pub fn fg_problem() -> i32 { fg::problem() }
pub fn fg_caps_reason() -> String { fg::caps_reason() }
pub fn fg_stats() -> [f32; 8] { fg::stats() }
pub fn fg_stats_take() -> u32 { fg::stats_take() }

