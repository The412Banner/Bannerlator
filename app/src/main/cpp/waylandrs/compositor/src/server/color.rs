//! wp_color_manager_v1 (version 1, the subset Mesa's Wayland WSI binds), the HDR gate, per-surface
//! image descriptions and the session log's HDR evidence and verdict (Classic wl_color_mgmt.c +
//! banner_color.h, map R1).
//!
//! Strictness policy: a protocol error disconnects the client, and the client here is a GAME, so errors
//! are only raised where a conforming client can never hit them (a feature not advertised, a property set
//! twice, an incomplete set, a description that is not ready, an intent not advertised). What a conforming
//! client CAN produce is accepted and logged: bad HDR metadata is dropped, a second colour-management
//! object for a surface replaces the first, requests on an inert object are ignored.

use std::collections::HashMap;
use std::sync::atomic::{AtomicBool, AtomicI32, AtomicI64, AtomicU32, Ordering::Relaxed};
use std::sync::{Arc, Mutex};

use wayland_protocols::wp::color_management::v1::server::{
    wp_color_management_output_v1::{self, WpColorManagementOutputV1},
    wp_color_management_surface_feedback_v1::{self, WpColorManagementSurfaceFeedbackV1},
    wp_color_management_surface_v1::{self, WpColorManagementSurfaceV1},
    wp_color_manager_v1::{self, WpColorManagerV1},
    wp_image_description_creator_icc_v1::{self, WpImageDescriptionCreatorIccV1},
    wp_image_description_creator_params_v1::{self, WpImageDescriptionCreatorParamsV1},
    wp_image_description_info_v1::{self, WpImageDescriptionInfoV1},
    wp_image_description_v1::{self, WpImageDescriptionV1},
};
use wayland_server::backend::ClientId;
use wayland_server::{Client, DataInit, Dispatch, DisplayHandle, GlobalDispatch, New, Resource, WEnum};

use super::surface::{Sid, SurfRef};
use super::Comp;
use crate::color_types::{BannerColor, HdrPath, ADATASPACE_BT2020_HLG, ADATASPACE_BT2020_PQ, ADATASPACE_UNKNOWN};
use crate::slog;

const TAG: &str = "color";

const PRIMARIES_SRGB: u32 = 1;
const PRIMARIES_BT2020: u32 = 6;
const PRIMARIES_DCI_P3: u32 = 8;
const PRIMARIES_DISPLAY_P3: u32 = 9;
const PRIMARIES_ADOBE_RGB: u32 = 10;
const TF_BT1886: u32 = 1;
const TF_GAMMA22: u32 = 2;
const TF_EXT_LINEAR: u32 = 5;
const TF_SRGB: u32 = 9;
const TF_ST2084_PQ: u32 = 11;
const TF_HLG: u32 = 13;

fn log(msg: &str) {
    slog::log(TAG, msg);
}

fn now_ns() -> i64 {
    bwl_common::time::now_ns() as i64
}

/// Cut `s` to at most `max` bytes on a character boundary (the Classic fixed-size buffers).
fn cut(mut s: String, max: usize) -> String {
    if s.len() > max {
        let mut end = max;
        while end > 0 && !s.is_char_boundary(end) {
            end -= 1;
        }
        s.truncate(end);
    }
    s
}

/// AHARDWAREBUFFER_FORMAT_* names, for the log only.
pub fn ahb_format_name(f: u32) -> String {
    match f {
        1 => "RGBA8888 (8-bit)".into(),
        2 => "RGBX8888 (8-bit)".into(),
        3 => "RGB888 (8-bit)".into(),
        4 => "RGB565".into(),
        0x16 => "RGBA16F (16-bit float)".into(),
        0x2b => "RGBA1010102 (10-bit)".into(),
        _ => format!("format {f:#x}"),
    }
}

fn primaries_name(p: u32) -> &'static str {
    match p {
        PRIMARIES_SRGB => "BT.709/sRGB",
        PRIMARIES_BT2020 => "BT.2020",
        PRIMARIES_DISPLAY_P3 => "Display P3",
        PRIMARIES_DCI_P3 => "DCI-P3",
        PRIMARIES_ADOBE_RGB => "Adobe RGB",
        _ => "other primaries",
    }
}

fn tf_name(tf: u32) -> &'static str {
    match tf {
        TF_ST2084_PQ => "ST 2084 (PQ)",
        TF_HLG => "HLG",
        TF_SRGB => "sRGB",
        TF_EXT_LINEAR => "extended linear",
        TF_GAMMA22 => "gamma 2.2",
        TF_BT1886 => "BT.1886",
        _ => "other transfer function",
    }
}

fn dataspace_name(ds: i32) -> &'static str {
    match ds {
        ADATASPACE_BT2020_PQ => "BT2020_PQ",
        ADATASPACE_BT2020_HLG => "BT2020_HLG",
        ADATASPACE_UNKNOWN => "UNKNOWN (sRGB)",
        _ => "other",
    }
}

fn thermal_name(t: i32) -> &'static str {
    match t {
        0 => "NONE",
        1 => "LIGHT",
        2 => "MODERATE",
        3 => "SEVERE",
        4 => "CRITICAL",
        5 => "EMERGENCY",
        6 => "SHUTDOWN",
        _ => "?",
    }
}

// ---------------------------------------------------------------- shared state (any thread)

#[derive(Clone, Default)]
struct Req {
    mode: i32,
    source: String,
    dxvk_hdr: bool,
    zero_copy_forced: bool,
    display_known: bool,
    display_id: i32,
    hdr10: bool,
    ratio_available: bool,
    api: i32,
    display_name: String,
    formats: String,
    max_lum: f32,
    max_avg: f32,
    min_lum: f32,
    ratio: f32,
    highest_ratio: f32,
}

#[derive(Default)]
struct Hdr {
    descs: u32,
    applied: u32,
    applied_who: String,
    layer_frames: u64,
    layer_10bit: u64,
    layer_copy8: u64,
    copy_frames: u64,
    composed: u64,
    swapchain: u64,
    tonemapped: u64,
    tm_off: u64,
    output_offs: u32,
    win_layer: u32,
    win_copy: u32,
    win_copy8: u32,
    win_zc: u32,
    win_composed: u32,
    win_swapchain: u32,
    win_tonemapped: u32,
    copy_reason: String,
    layer_fmt: String,
    ratio_n: i32,
    win_ratio_n: i32,
    ratio_live_n: i32,
    ratio_min: f32,
    ratio_max: f32,
    ratio_last: f32,
    win_ratio_min: f32,
    win_ratio_max: f32,
    ratio_logged: f32,
    ratio_live_max: f32,
    ratio_logged_ns: i64,
    ratio_periodic_ns: i64,
    prev_sample_ns: i64,
    prev_live: bool,
    prev_ratio: f32,
    live_ns: i64,
    headroom_ns: i64,
    nohead_since_ns: i64,
    nohead_said: bool,
    verdict: String,
}

#[derive(Clone, Copy)]
struct Env {
    known: bool,
    thermal: i32,
    headroom: f32,
    brightness: i32,
    bmode: i32,
    requested: f32,
}

impl Default for Env {
    fn default() -> Self {
        Env { known: false, thermal: -1, headroom: -1.0, brightness: -1, bmode: -1, requested: 0.0 }
    }
}

#[derive(Default)]
struct Shared {
    req: Req,
    hdr: Hdr,
    env: Env,
    gate_why: String,
    screen_hr_why: String,
    initialised: bool,
}

static MU: Mutex<Option<Shared>> = Mutex::new(None);
static GATE: AtomicI32 = AtomicI32::new(-1);
static OUTPUT_ON: AtomicBool = AtomicBool::new(true);
static LAST_FRAME_NS: AtomicI64 = AtomicI64::new(0);
static LAST_TM_NS: AtomicI64 = AtomicI64::new(0);
static SCREEN_HR_X1000: AtomicI32 = AtomicI32::new(0);
static SCREEN_HR_NS: AtomicI64 = AtomicI64::new(0);
static SCREEN_HR_IDENT: AtomicU32 = AtomicU32::new(0);
static SCREEN_HR_CALC_NS: AtomicI64 = AtomicI64::new(0);
static SDR_WHITE_X100: AtomicI32 = AtomicI32::new(20300);
static SESSION_ENDED: AtomicBool = AtomicBool::new(false);
static NEXT_IDENTITY: AtomicU32 = AtomicU32::new(1);

/// Run `f` on the shared state under the lock (created on first use).
fn with<R>(f: impl FnOnce(&mut Shared) -> R) -> Option<R> {
    let mut g = MU.lock().ok()?;
    let s = g.get_or_insert_with(|| Shared { req: Req { highest_ratio: -1.0, ..Req::default() }, initialised: true, ..Shared::default() });
    if !s.initialised {
        s.req.highest_ratio = -1.0;
        s.initialised = true;
    }
    Some(f(s))
}

fn next_identity() -> u32 {
    loop {
        let v = NEXT_IDENTITY.fetch_add(1, Relaxed);
        if v != 0 {
            return v;
        }
    }
}

fn clip(s: &str, max: usize) -> String {
    cut(s.to_string(), max)
}

// ---------------------------------------------------------------- request (app) + gate

pub fn set_request(mode: i32, source: &str, dxvk_hdr: bool, zc_forced: bool) {
    with(|s| {
        s.req.mode = mode.clamp(0, 2);
        s.req.source = clip(if source.is_empty() { "environment" } else { source }, 63);
        s.req.dxvk_hdr = dxvk_hdr;
        s.req.zero_copy_forced = zc_forced;
    });
    OUTPUT_ON.store(true, Relaxed);
}

#[allow(clippy::too_many_arguments)]
pub fn set_display(id: i32, name: &str, formats: &str, hdr10: bool, max: f32, max_avg: f32, min: f32, ratio_avail: bool, ratio: f32, api: i32) {
    let Some((was_known, was_hdr10, was_id)) = with(|s| {
        let prev = (s.req.display_known, s.req.hdr10, s.req.display_id);
        s.req.display_known = true;
        s.req.display_id = id;
        s.req.display_name = clip(name, 95);
        s.req.formats = clip(formats, 95);
        s.req.hdr10 = hdr10;
        s.req.max_lum = max;
        s.req.max_avg = max_avg;
        s.req.min_lum = min;
        s.req.ratio_available = ratio_avail;
        s.req.ratio = ratio;
        s.req.api = api;
        prev
    }) else { return };
    let gate = GATE.load(Relaxed);
    if was_known && gate >= 0 && (was_hdr10 != hdr10 || was_id != id) {
        if gate == 1 && !hdr10 {
            log(&format!("the game is now on \"{name}\" (display {id}), which reports no HDR10: HDR frames stay tagged BT2020_PQ and SurfaceFlinger tone-maps them for this display (the offer to games is fixed for the session)"));
        } else if gate == 0 && hdr10 {
            log(&format!("the game is now on \"{name}\" (display {id}), which reports HDR10 - HDR stays off for this session (the gate is decided when the compositor starts); relaunch to use it"));
        }
    }
}

pub fn gate_state() -> i32 {
    GATE.load(Relaxed)
}

pub fn hdr_open() -> bool {
    GATE.load(Relaxed) == 1
}

// ---------------------------------------------------------------- device evidence

fn env_text(env: &Env) -> String {
    let t = if env.thermal < 0 {
        "thermal ?".to_string()
    } else if env.headroom >= 0.0 {
        format!("thermal {} (headroom {:.2})", thermal_name(env.thermal), env.headroom)
    } else {
        format!("thermal {}", thermal_name(env.thermal))
    };
    let b = if env.brightness < 0 {
        "brightness ?".to_string()
    } else {
        format!("brightness {}/255{}", env.brightness, if env.bmode == 1 { " auto" } else if env.bmode == 0 { " manual" } else { "" })
    };
    format!("{t}, {b}")
}

fn nohead_causes(env: &Env, highest_ratio: f32, brief: bool) -> String {
    let mut parts: Vec<String> = Vec::new();
    if env.thermal >= 2 {
        parts.push(format!("the device is hot (thermal {})", thermal_name(env.thermal)));
    }
    if env.brightness >= 250 && env.bmode == 0 {
        parts.push("brightness at maximum (manual)".to_string());
    }
    match parts.len() {
        1 => format!("likely {}", parts[0]),
        2 => format!("likely {} and {}", parts[0], parts[1]),
        _ if env.known => {
            let req = if env.requested > 0.0 {
                format!("{:.1}x", env.requested)
            } else if env.requested < 0.0 {
                "not possible below Android 15".to_string()
            } else {
                "none".to_string()
            };
            let hi = if highest_ratio > 0.0 { format!("{highest_ratio:.2}") } else { "not reported".to_string() };
            if brief {
                format!("no visible cause (a screenshot or recording? no HDR boost for apps?) - asked {req}, highest ratio {hi}")
            } else {
                format!("no cause the app can see (not hot, brightness below maximum): a screenshot or screen recording, or this phone does not boost HDR from apps (the requested headroom was {req}, the display's highest ratio is {hi})")
            }
        }
        _ => "a screenshot or screen recording, heat, or manual brightness at maximum".to_string(),
    }
}

// ---------------------------------------------------------------- headroom

fn peak_of(c: &BannerColor, disp_max: f32) -> (f32, &'static str) {
    if c.max_cll > 0.0 {
        (c.max_cll, "max CLL")
    } else if c.has_st2086 && c.max_lum > 0.0 {
        (c.max_lum, "mastering max")
    } else if disp_max > 0.0 {
        (disp_max, "the display's peak")
    } else {
        (1000.0, "assumed")
    }
}

/// The pure headroom rule: content peak / SDR white, capped at the display's highest ratio, floor 1.0.
fn headroom_for(c: &BannerColor, disp_max: f32, highest: f32, white: f32) -> (f32, String) {
    if c.dataspace == 0 {
        return (0.0, String::new());
    }
    let (peak, src) = peak_of(c, disp_max);
    if highest > 0.0 && highest <= 1.01 {
        return (0.0, format!("the display reports its highest HDR/SDR ratio as {highest:.2}: no app can get a boost here, so nothing is asked"));
    }
    let mut r = peak / if white > 0.0 { white } else { 203.0 };
    let capped = highest > 1.0 && r > highest;
    if capped {
        r = highest;
    }
    if r < 1.0 {
        r = 1.0;
    }
    let why = if capped {
        format!("content peak {peak:.0} nits ({src}) / SDR {white:.0}, capped at the display's highest ratio {highest:.2}")
    } else {
        format!("content peak {peak:.0} nits ({src}) / SDR {white:.0}{}", if highest > 0.0 { "" } else { "; the display reports no highest ratio" })
    };
    (r, why)
}

/// The headroom the layer should request for this description, and why (Classic's why text).
pub fn desired_headroom_why(c: &BannerColor) -> (f32, String) {
    let (disp_max, highest) = with(|s| (s.req.max_lum, s.req.highest_ratio)).unwrap_or((0.0, -1.0));
    headroom_for(c, disp_max, highest, sdr_white())
}

pub fn desired_headroom(c: &BannerColor) -> f32 {
    desired_headroom_why(c).0
}

pub fn note_headroom_request(r: f32) {
    with(|s| s.env.requested = r);
}

pub fn set_highest_ratio(r: f32) {
    let was = with(|s| {
        let was = s.req.highest_ratio;
        s.req.highest_ratio = if r > 0.0 { r } else { -1.0 };
        was
    })
    .unwrap_or(-1.0);
    if r > 0.0 && (was < 0.0 || was != r) && GATE.load(Relaxed) == 1 {
        log(&format!("the display's highest HDR/SDR ratio is {r:.2}{}",
                     if r <= 1.01 { " - it reports no HDR boost at all: no app can raise HDR highlights above SDR white here" }
                     else { " (the most HDR headroom it can give)" }));
    }
}

pub fn screen_headroom() -> (f32, String) {
    let t = SCREEN_HR_NS.load(Relaxed);
    if t == 0 || now_ns() - t > 1_500_000_000 {
        return (0.0, String::new());
    }
    let why = with(|s| s.screen_hr_why.clone()).unwrap_or_default();
    (SCREEN_HR_X1000.load(Relaxed) as f32 / 1000.0, why)
}

pub fn last_frame_age_ms() -> i32 {
    let t = LAST_FRAME_NS.load(Relaxed);
    if t == 0 {
        return -1;
    }
    ((now_ns() - t) / 1_000_000).clamp(i32::MIN as i64, i32::MAX as i64) as i32
}

// ---------------------------------------------------------------- verdict

fn verdict(s: &Shared) -> String {
    let gate = GATE.load(Relaxed);
    if gate < 0 {
        return "not decided yet (the compositor has not started)".to_string();
    }
    if gate == 0 {
        return format!("no, because {}", s.gate_why);
    }
    let h = &s.hdr;
    let req = &s.req;
    let env = &s.env;
    if h.layer_frames > 0 {
        let who = if h.applied_who.is_empty() { "the game" } else { &h.applied_who };
        let zc_other = h.layer_frames.wrapping_sub(h.layer_10bit).wrapping_sub(h.layer_copy8).wrapping_sub(h.composed).wrapping_sub(h.swapchain);
        let path = [(h.layer_10bit, "10-bit zero-copy"), (zc_other, "zero-copy"), (h.layer_copy8, "8-bit layer copy"),
                    (h.composed, "composed"), (h.swapchain, "HDR10 swapchain")];
        let mut paths = String::new();
        for (n, what) in path {
            if n > 0 && n <= h.layer_frames && paths.len() < 200 - 40 {
                paths.push_str(&format!("{}{} {}", if paths.is_empty() { "" } else { ", " }, n, what));
            }
        }
        if h.tonemapped > 0 && paths.len() < 200 - 60 {
            paths.push_str(&format!("; {} more tone-mapped ({} with HDR output off)", h.tonemapped, h.tm_off));
        }
        let frames = cut(format!("{} frames of {} shown as BT2020_PQ ({})", h.layer_frames, who, paths), 339);
        let envt = if env.known { env_text(env) } else { String::new() };
        let causes = if h.nohead_said { nohead_causes(env, req.highest_ratio, true) } else { String::new() };
        let live_s = h.live_ns / 1_000_000_000;
        let share = if h.live_ns >= 1_000_000_000 {
            cut(format!("; headroom above 1.00 for {}% of the HDR time ({} of {} s), now {:.2}{}{}{}{}{}",
                        (100.0 * h.headroom_ns as f64 / h.live_ns as f64 + 0.5) as i32, h.headroom_ns / 1_000_000_000, live_s, h.ratio_last,
                        if h.nohead_said { " - no headroom now: " } else { "" }, if h.nohead_said { causes.as_str() } else { "" },
                        if envt.is_empty() { "" } else { " [" }, envt, if envt.is_empty() { "" } else { "]" }), 383)
        } else {
            String::new()
        };
        let ceil = if req.highest_ratio > 0.0 { format!(", highest possible {:.2}", req.highest_ratio) } else { String::new() };
        let reqt = if env.requested > 0.0 {
            format!(", {:.1}x requested", env.requested)
        } else if env.requested < 0.0 {
            ", no request possible below Android 15".to_string()
        } else {
            String::new()
        };
        return if h.ratio_live_n > 0 && h.ratio_live_max > 1.01 {
            format!("yes - {}; the display's HDR/SDR ratio rose to {:.2} while they were on screen (1.00 = SDR only{}{}){}", frames, h.ratio_live_max,
                    if h.nohead_said { "" } else { &ceil }, if h.nohead_said { "" } else { &reqt }, share)
        } else if h.ratio_live_n > 0 {
            format!("tagged but NOT confirmed - {}, but the display's HDR/SDR ratio stayed at {:.2} while they were on screen ({}{}{}): Android gave them no HDR headroom - {}{}{}{}",
                    frames, h.ratio_live_max, if req.highest_ratio > 0.0 { "" } else { "highest ratio not reported" },
                    ceil.get(2..).unwrap_or(""), if h.nohead_said { "" } else { &reqt },
                    if h.nohead_said { causes.as_str() } else { "a screenshot or screen recording? heat? brightness at maximum (manual)? HDR off for this display?" },
                    if envt.is_empty() { "" } else { " [" }, envt, if envt.is_empty() { "" } else { "]" })
        } else if h.ratio_n > 0 {
            format!("tagged, not measured - {}, but no HDR/SDR ratio reading was taken while they were on screen (highest reading otherwise {:.2})", frames, h.ratio_max)
        } else {
            format!("yes by the tag only - {} (this display reports no HDR/SDR ratio to confirm it)", frames)
        };
    }
    if h.applied > 0 || h.descs > 0 {
        let who = |d: &'static str| if h.applied_who.is_empty() { d.to_string() } else { h.applied_who.clone() };
        return if h.tonemapped > 0 && h.tm_off == h.tonemapped {
            format!("no - HDR output was switched off in the drawer whenever {} showed HDR: its {} HDR frames were shown tone-mapped to SDR - correct colours, no HDR brightness (switch it on to see HDR)",
                    who("the game"), h.tonemapped)
        } else if h.tonemapped > 0 {
            format!("no - {}'s HDR frames were shown tone-mapped to SDR ({} frames: {} with frame generation through a screen surface that offers no HDR10 swapchain, {} with HDR output switched off in the drawer) - correct colours, no HDR brightness",
                    who("the game"), h.tonemapped, h.tonemapped - h.tm_off, h.tm_off)
        } else if h.copy_frames > 0 {
            format!("no, because {} asked for HDR but all {} of its HDR frames went through the compositor's 8-bit SDR copy ({}) and were shown without tone mapping",
                    who("the game"), h.copy_frames, if h.copy_reason.is_empty() { "no display layer" } else { &h.copy_reason })
        } else {
            format!("no, because {} made an HDR image description but no frame of it was ever shown (the swapchain may have failed after that - see the DXVK log)",
                    who("a program"))
        };
    }
    "no, because no program asked for HDR: the colour manager was offered but nothing set an HDR image description (is DXVK_HDR=1 set, and is HDR switched on in the game's own display options?)".to_string()
}

fn log_verdict(force: bool) {
    let Some((v, changed)) = with(|s| {
        let v = cut(verdict(s), 511);
        let changed = v != s.hdr.verdict;
        if changed {
            s.hdr.verdict = v.clone();
        }
        (v, changed)
    }) else { return };
    if changed || force {
        log(&format!("HDR on screen: {v}"));
    }
}

// ---------------------------------------------------------------- frame accounting

pub fn frame_shown(c: Option<&BannerColor>, path: HdrPath, ahb_format: u32) {
    let Some(c) = c.filter(|c| c.dataspace != 0) else { return };
    let mut first8 = false;
    let shown = with(|s| {
        let h = &mut s.hdr;
        match path {
            HdrPath::ZeroCopy => {
                if ahb_format == 0x2b {
                    h.layer_10bit += 1;
                }
                h.win_zc += 1;
                h.layer_fmt = ahb_format_name(ahb_format);
            }
            HdrPath::LayerCopy => {
                if h.layer_copy8 == 0 {
                    first8 = true;
                }
                h.layer_copy8 += 1;
                h.win_copy8 += 1;
                h.layer_fmt = "RGBA8888 layer copy".to_string();
            }
            HdrPath::Composed => {
                h.composed += 1;
                h.win_composed += 1;
                h.layer_fmt = cut(format!("composed {}", ahb_format_name(ahb_format)), 47);
            }
            HdrPath::Swapchain => {
                h.swapchain += 1;
                h.win_swapchain += 1;
                h.layer_fmt = "HDR10 swapchain".to_string();
                SCREEN_HR_NS.store(now_ns(), Relaxed);
            }
            HdrPath::Tonemapped => {
                h.tonemapped += 1;
                h.win_tonemapped += 1;
                if !OUTPUT_ON.load(Relaxed) {
                    h.tm_off += 1;
                }
                return false;
            }
        }
        h.layer_frames += 1;
        h.win_layer += 1;
        true
    })
    .unwrap_or(false);
    if !shown {
        if path == HdrPath::Tonemapped {
            LAST_TM_NS.store(now_ns(), Relaxed);
        }
        return;
    }
    LAST_FRAME_NS.store(now_ns(), Relaxed);
    if path == HdrPath::Swapchain {
        let t = now_ns();
        if c.identity != SCREEN_HR_IDENT.load(Relaxed) || t - SCREEN_HR_CALC_NS.load(Relaxed) > 1_000_000_000 {
            let (r, why) = desired_headroom_why(c);
            SCREEN_HR_IDENT.store(c.identity, Relaxed);
            SCREEN_HR_CALC_NS.store(t, Relaxed);
            with(|s| s.screen_hr_why = cut(why, 199));
            SCREEN_HR_X1000.store((r * 1000.0 + 0.5) as i32, Relaxed);
        }
    }
    if first8 {
        log("HDR frames are reaching the display layer through the compositor's 8-bit layer copy (the game's buffer is not a gralloc buffer this frame): colours stay correct (the frame keeps its BT2020_PQ tag), precision drops to 8 bits (banding possible)");
    }
}

pub fn frame_copied(who: &str, reason: &str) {
    let first = with(|s| {
        s.hdr.copy_frames += 1;
        s.hdr.win_copy += 1;
        if reason != s.hdr.copy_reason {
            s.hdr.copy_reason = clip(reason, 159);
            true
        } else {
            false
        }
    })
    .unwrap_or(false);
    if first {
        log(&format!("HDR frames of {} go through the compositor's 8-bit SDR copy now, because {}: shown WITHOUT tone mapping (washed out) until that changes",
                     if who.is_empty() { "a window" } else { who }, if reason.is_empty() { "?" } else { reason }));
    }
}

pub fn ratio_sample(ratio: f32, listener: bool) {
    if GATE.load(Relaxed) != 1 {
        return;
    }
    let t = now_ns();
    let age = last_frame_age_ms();
    let live = (0..1500).contains(&age);
    struct Out {
        was: f32,
        log_it: bool,
        periodic: bool,
        nohead_now: bool,
        head_back: bool,
        env: String,
        causes: String,
    }
    let Some(o) = with(|s| {
        let mut o = Out { was: s.hdr.ratio_logged, log_it: false, periodic: false, nohead_now: false, head_back: false, env: String::new(), causes: String::new() };
        if ratio <= 0.0 {
            return o;
        }
        let h = &mut s.hdr;
        if h.prev_sample_ns != 0 && h.prev_live {
            let dt = t - h.prev_sample_ns;
            if dt > 0 && dt < 3_000_000_000 {
                h.live_ns += dt;
                if h.prev_ratio > 1.01 {
                    h.headroom_ns += dt;
                }
            }
        }
        h.prev_sample_ns = t;
        h.prev_live = live;
        h.prev_ratio = ratio;
        if live && ratio <= 1.01 {
            if h.nohead_since_ns == 0 {
                h.nohead_since_ns = t;
            }
            if !h.nohead_said && t - h.nohead_since_ns >= 5_000_000_000 {
                h.nohead_said = true;
                o.nohead_now = true;
            }
        } else {
            if live && h.nohead_said {
                o.head_back = true;
            }
            h.nohead_since_ns = 0;
            h.nohead_said = false;
        }
        if h.ratio_n == 0 || ratio < h.ratio_min {
            h.ratio_min = ratio;
        }
        if h.ratio_n == 0 || ratio > h.ratio_max {
            h.ratio_max = ratio;
        }
        if h.win_ratio_n == 0 || ratio < h.win_ratio_min {
            h.win_ratio_min = ratio;
        }
        if h.win_ratio_n == 0 || ratio > h.win_ratio_max {
            h.win_ratio_max = ratio;
        }
        h.ratio_n += 1;
        h.win_ratio_n += 1;
        h.ratio_last = ratio;
        if live {
            if h.ratio_live_n == 0 || ratio > h.ratio_live_max {
                h.ratio_live_max = ratio;
            }
            h.ratio_live_n += 1;
        }
        let moved = (ratio - h.ratio_logged).abs();
        if (h.ratio_n == 1 || moved >= 0.02) && t - h.ratio_logged_ns > 250_000_000 {
            o.log_it = true;
        } else if live && t - h.ratio_periodic_ns > 5_000_000_000 {
            o.log_it = true;
            o.periodic = true;
        }
        if o.log_it {
            h.ratio_logged = ratio;
            h.ratio_logged_ns = t;
            h.ratio_periodic_ns = t;
        }
        if o.nohead_now || (o.periodic && live && ratio <= 1.01) {
            o.env = env_text(&s.env);
            o.causes = nohead_causes(&s.env, s.req.highest_ratio, false);
        }
        o
    }) else { return };
    if o.nohead_now {
        log(&format!("no HDR headroom for 5 s while HDR frames are on screen (display HDR/SDR ratio {:.2}): {} - Android drops HDR headroom while the screen is recorded and when the device is hot, and some phones never boost HDR for apps; HDR highlights look no brighter until that ends [{}]",
                     ratio, o.causes, o.env));
    }
    if o.head_back {
        log(&format!("HDR headroom is back: display HDR/SDR ratio {ratio:.2} with HDR frames on screen"));
    }
    if !o.log_it {
        return;
    }
    let when = if age < 0 { "none yet this session".to_string() } else { format!("{}, last one {} ms ago", if live { "yes" } else { "no" }, age) };
    if o.periodic {
        let nohead = live && ratio <= 1.01;
        log(&format!("display HDR/SDR ratio {:.2} (steady; HDR frames on screen: {}){}{}{}{}{}", ratio, when,
                     if nohead { " - no HDR headroom: " } else { "" }, if nohead { o.causes.as_str() } else { "" },
                     if o.env.is_empty() { "" } else { " [" }, o.env, if o.env.is_empty() { "" } else { "]" }));
    } else if o.was > 0.0 {
        log(&format!("display HDR/SDR ratio {:.2} (was {:.2}; HDR frames on screen: {}) [{}]", ratio, o.was, when,
                     if listener { "display listener" } else { "sampler" }));
    } else {
        log(&format!("display HDR/SDR ratio {:.2} (first reading; HDR frames on screen: {}) [{}]", ratio, when,
                     if listener { "display listener" } else { "sampler" }));
    }
}

pub fn stats_tick() {
    if GATE.load(Relaxed) != 1 {
        return;
    }
    let line = with(|s| {
        let h = &s.hdr;
        let any = h.win_layer > 0 || h.win_copy > 0 || h.win_tonemapped > 0;
        let line = if any {
            let envt = if s.env.known { env_text(&s.env) } else { String::new() };
            let causes = if h.nohead_said { nohead_causes(&s.env, s.req.highest_ratio, true) } else { String::new() };
            let ratio = if h.win_ratio_n > 0 {
                cut(format!("display HDR/SDR ratio {:.2}-{:.2} (now {:.2}){}{}", h.win_ratio_min, h.win_ratio_max, h.ratio_last,
                            if h.nohead_said { " - NO headroom: " } else { "" }, if h.nohead_said { causes.as_str() } else { "" }), 255)
            } else {
                "no HDR/SDR ratio reading".to_string()
            };
            Some(cut(format!("HDR last 10 s: {} frames shown as BT2020_PQ (zero-copy {}, 8-bit layer copy {}, composed picture {}, HDR10 swapchain {}; last buffer {}) | {} tone-mapped to SDR | {} washed-out copies | {}{}{}",
                             h.win_layer, h.win_zc, h.win_copy8, h.win_composed, h.win_swapchain,
                             if h.layer_fmt.is_empty() { "-" } else { &h.layer_fmt }, h.win_tonemapped, h.win_copy, ratio,
                             if envt.is_empty() { "" } else { " | " }, envt), 511))
        } else {
            None
        };
        let h = &mut s.hdr;
        h.win_layer = 0;
        h.win_copy = 0;
        h.win_copy8 = 0;
        h.win_zc = 0;
        h.win_composed = 0;
        h.win_swapchain = 0;
        h.win_tonemapped = 0;
        h.win_ratio_n = 0;
        line
    })
    .flatten();
    if let Some(l) = line {
        log(&l);
    }
    log_verdict(false);
}

/// 0 none, 1 HDR with headroom (or no ratio readings), 2 HDR without headroom for 5 s+.
pub fn hdr_state() -> i32 {
    if GATE.load(Relaxed) != 1 {
        return 0;
    }
    let age = last_frame_age_ms();
    if !(0..1500).contains(&age) {
        return 0;
    }
    let (confirmed, nohead) = with(|s| (s.hdr.ratio_n == 0 || s.hdr.ratio_last > 1.01, s.hdr.nohead_said)).unwrap_or((true, false));
    if confirmed { 1 } else if nohead { 2 } else { 0 }
}

pub fn hdr_on_screen() -> bool {
    hdr_state() == 1
}

pub fn set_sdr_white(nits: f32) {
    if !(10.0..=2000.0).contains(&nits) {
        return;
    }
    SDR_WHITE_X100.store((nits * 100.0 + 0.5) as i32, Relaxed);
    log(&format!("SDR content inside an HDR picture is placed at {nits:.0} nits (BANNER_WAYLAND_HDR_SDR_NITS)"));
}

pub fn sdr_white() -> f32 {
    SDR_WHITE_X100.load(Relaxed) as f32 / 100.0
}

pub fn requested() -> bool {
    with(|s| s.req.mode != 0).unwrap_or(false)
}

pub fn output() -> bool {
    OUTPUT_ON.load(Relaxed)
}

pub fn env_sample(thermal: i32, headroom: f32, brightness: i32, mode: i32) {
    if GATE.load(Relaxed) != 1 {
        return;
    }
    let msgs = with(|s| {
        let mut msgs = Vec::new();
        let e = &mut s.env;
        let first = !e.known;
        if !first && thermal != e.thermal {
            let hr = if headroom >= 0.0 { format!(", headroom {headroom:.2}") } else { String::new() };
            msgs.push(format!("thermal status now {} (was {}{}){}", thermal_name(thermal), thermal_name(e.thermal), hr,
                              if thermal >= 2 { " - Android lowers HDR headroom when the device is hot" } else { "" }));
        }
        if !first && (brightness != e.brightness || mode != e.bmode) {
            let mname = |m: i32| if m == 1 { "auto" } else if m == 0 { "manual" } else { "?" };
            msgs.push(format!("screen brightness now {}/255 {} (was {}/255 {})", brightness, mname(mode), e.brightness, mname(e.bmode)));
        }
        e.thermal = thermal;
        e.headroom = headroom;
        e.brightness = brightness;
        e.bmode = mode;
        e.known = true;
        if first {
            msgs.push(format!("device evidence beside the HDR/SDR headroom: {} (thermal status and brightness changes are logged as they happen)", env_text(e)));
        }
        msgs
    })
    .unwrap_or_default();
    for m in msgs {
        log(&m);
    }
}

pub fn tonemapped_on_screen() -> bool {
    if GATE.load(Relaxed) != 1 {
        return false;
    }
    let t = LAST_TM_NS.load(Relaxed);
    t != 0 && now_ns() - t < 1_500_000_000
}

/// The drawer's HDR output switch (the caller redraws: a paused game commits nothing).
pub fn set_output(on: bool) {
    if GATE.load(Relaxed) != 1 {
        log(&format!("HDR output switch ({}) ignored: HDR is not open in this session", if on { "on" } else { "off" }));
        return;
    }
    if OUTPUT_ON.swap(on, Relaxed) == on {
        return;
    }
    let age = last_frame_age_ms();
    let tm = tonemapped_on_screen();
    let who = with(|s| {
        if !on {
            s.hdr.output_offs += 1;
        }
        if s.hdr.applied_who.is_empty() { "no HDR program yet".to_string() } else { s.hdr.applied_who.clone() }
    })
    .unwrap_or_default();
    if on {
        log(&format!("HDR output switched ON in the drawer: HDR frames go to the display as HDR again from the next frame ({}; {})", who,
                     if tm { "they were being tone-mapped to SDR until now" } else { "none were on screen just now" }));
    } else {
        log(&format!("HDR output switched OFF in the drawer: HDR frames are tone-mapped to SDR from the next frame ({}; {}). The game is not told - it keeps rendering HDR; its own HDR setting and DXVK_HDR are untouched",
                     who, if (0..1500).contains(&age) { "HDR frames were on screen" } else { "no HDR frames on screen just now" }));
    }
}

pub fn session_end() {
    if SESSION_ENDED.swap(true, Relaxed) {
        return;
    }
    if GATE.load(Relaxed) < 0 {
        return;
    }
    if requested() {
        log_verdict(true);
    }
}

// ---------------------------------------------------------------- image descriptions

/// One ready image description. `informative` = served by the compositor (output / preferred): it
/// answers get_information with the display as the target.
pub struct CmDesc {
    pub c: Arc<BannerColor>,
    informative: bool,
    ref_lum: f32,
    disp_min_lum: f32,
    disp_max_lum: f32,
}

/// User data of a wp_image_description_v1 (None = a refused description that carries nothing).
pub struct DescData(Option<Arc<CmDesc>>);

#[derive(Default, Clone, Copy)]
pub struct Params {
    tf: u32,
    primaries: u32,
    has_mprim: bool,
    mprim: [i32; 8],
    has_mlum: bool,
    mlum_min: u32,
    mlum_max: u32,
    has_cll: bool,
    cll: u32,
    has_fall: bool,
    fall: u32,
}

const BT2020_D65: ([f32; 2], [f32; 2], [f32; 2], [f32; 2]) = ([0.708, 0.292], [0.170, 0.797], [0.131, 0.046], [0.3127, 0.3290]);

/// The description a parameter set makes, and the metadata it dropped (log text, trailing comma removed).
fn desc_from_params(p: &Params, identity: u32) -> (BannerColor, String) {
    let mut c = BannerColor { identity, primaries: p.primaries, tf: p.tf, ..BannerColor::default() };
    if p.primaries == PRIMARIES_BT2020 && p.tf == TF_ST2084_PQ {
        c.dataspace = ADATASPACE_BT2020_PQ;
    } else if p.primaries == PRIMARIES_BT2020 && p.tf == TF_HLG {
        c.dataspace = ADATASPACE_BT2020_HLG;
    }
    let mut dropped = String::new();
    let (mut mlum_min, mut mlum_max) = (0.005f32, 10000.0f32);
    if p.has_mlum {
        let mn = p.mlum_min as f32 / 10000.0;
        let mx = p.mlum_max as f32;
        if mx > mn && mx > 0.0 {
            mlum_min = mn;
            mlum_max = mx;
        } else {
            dropped.push_str(&format!(" mastering luminance {mn:.4}-{mx:.0} (max <= min),"));
        }
    }
    if p.has_mprim || p.has_mlum {
        c.has_st2086 = true;
        if p.has_mprim {
            let m = &p.mprim;
            c.red = [m[0] as f32 / 1e6, m[1] as f32 / 1e6];
            c.green = [m[2] as f32 / 1e6, m[3] as f32 / 1e6];
            c.blue = [m[4] as f32 / 1e6, m[5] as f32 / 1e6];
            c.white = [m[6] as f32 / 1e6, m[7] as f32 / 1e6];
        } else {
            (c.red, c.green, c.blue, c.white) = BT2020_D65;
        }
        c.min_lum = mlum_min;
        c.max_lum = mlum_max;
    }
    let mut cll = if p.has_cll { p.cll as f32 } else { 0.0 };
    let mut fall = if p.has_fall { p.fall as f32 } else { 0.0 };
    if cll > 0.0 && (cll <= mlum_min || cll > mlum_max) {
        dropped.push_str(&format!(" max CLL {cll:.0} (outside {mlum_min:.4}-{mlum_max:.0}),"));
        cll = 0.0;
    }
    if fall > 0.0 && (fall <= mlum_min || fall > mlum_max || (cll > 0.0 && fall > cll)) {
        dropped.push_str(&format!(" max FALL {fall:.0} (outside the range or above max CLL),"));
        fall = 0.0;
    }
    if cll > 0.0 || fall > 0.0 {
        c.has_cta861 = true;
        c.max_cll = cll;
        c.max_fall = fall;
    }
    let mut text = format!("{}, {}", primaries_name(c.primaries), tf_name(c.tf));
    if c.has_st2086 {
        text.push_str(&format!("; mastering R {:.4},{:.4} G {:.4},{:.4} B {:.4},{:.4} W {:.4},{:.4}, {:.4}-{:.0} nits{}",
                               c.red[0], c.red[1], c.green[0], c.green[1], c.blue[0], c.blue[1], c.white[0], c.white[1], c.min_lum, c.max_lum,
                               if p.has_mprim { "" } else { " (container primaries)" }));
    }
    text.push_str(&format!("; max CLL {}{:.0}, max FALL {}{:.0}", if c.max_cll > 0.0 { "" } else { "unknown " }, c.max_cll,
                           if c.max_fall > 0.0 { "" } else { "unknown " }, c.max_fall));
    if !c.has_st2086 && !c.has_cta861 {
        text.push_str(" (no HDR metadata: the game has not called vkSetHdrMetadataEXT)");
    }
    c.text = cut(text, 255);
    if dropped.ends_with(',') {
        dropped.pop();
    }
    (c, dropped)
}

/// What the display layer shows while the gate is open (BT.2020 + PQ over the display's own volume):
/// the output's description and every surface's preferred one. Ready at once and open to
/// get_information - gamescope asks for both before any roundtrip.
fn make_output_description(comp: &Comp, client: &Client, id: New<WpImageDescriptionV1>, di: &mut DataInit<'_, Comp>, what: &str) {
    let (mn, mx) = with(|s| (s.req.min_lum, s.req.max_lum)).unwrap_or((0.0, 0.0));
    let disp_min_lum = if mn > 0.0 { mn } else { 0.0 };
    let disp_max_lum = if mx > 0.0 { mx } else { 1000.0 };
    let (red, green, blue, white) = BT2020_D65;
    let c = BannerColor {
        identity: next_identity(), primaries: PRIMARIES_BT2020, tf: TF_ST2084_PQ, dataspace: ADATASPACE_BT2020_PQ, has_st2086: true,
        red, green, blue, white, min_lum: 0.005, max_lum: 10000.0, has_cta861: false, max_cll: 0.0, max_fall: 0.0,
        text: format!("BT.2020, ST 2084 PQ; target {disp_max_lum:.0} nits (the display)"),
    };
    let identity = c.identity;
    let text = c.text.clone();
    let d = Arc::new(CmDesc { c: Arc::new(c), informative: true, ref_lum: 203.0, disp_min_lum, disp_max_lum });
    let r = di.init(id, DescData(Some(d)));
    r.ready(identity);
    log(&format!("{} asked for {}: answered the display's HDR10 volume ({}), ready and open to get_information", comp.client_name(&client.id()), what, text));
}

/// A New description object that must still be initialised before an error disconnects the client.
fn init_dead(id: New<WpImageDescriptionV1>, di: &mut DataInit<'_, Comp>) -> WpImageDescriptionV1 {
    di.init(id, DescData(None))
}

// ---------------------------------------------------------------- per-surface state

/// One per wl_surface that ever had a colour-management object; lives until the wl_surface goes.
struct CmSurf {
    owner: Option<WpColorManagementSurfaceV1>,
    pending: Option<Arc<CmDesc>>,
    current: Option<Arc<CmDesc>>,
    pending_dirty: bool,
}

#[derive(Default)]
pub struct ColorState {
    surfs: HashMap<Sid, CmSurf>,
    last_named: Option<ClientId>,
    /// banner_present_v1 swapchains: the description their latest shown present carries.
    present: HashMap<Sid, Arc<BannerColor>>,
}

fn same_desc(a: &Option<Arc<CmDesc>>, b: &Option<Arc<CmDesc>>) -> bool {
    match (a, b) {
        (Some(x), Some(y)) => Arc::ptr_eq(x, y),
        (None, None) => true,
        _ => false,
    }
}

/// wl_surface.commit: the pending description (double-buffered) becomes current.
pub fn commit(comp: &mut Comp, sid: Sid) {
    if GATE.load(Relaxed) != 1 {
        return;
    }
    let (newd, old) = {
        let Some(cs) = comp.color.surfs.get_mut(&sid) else { return };
        if !cs.pending_dirty {
            return;
        }
        cs.pending_dirty = false;
        if same_desc(&cs.pending, &cs.current) {
            return;
        }
        let old = std::mem::replace(&mut cs.current, cs.pending.clone());
        (cs.current.clone(), old)
    };
    comp.note_content();
    let who = comp.describe(sid);
    if let Some(d) = newd {
        log(&format!("{}: image description #{} now applies to its frames ({}; perceptual intent)", who, d.c.identity, d.c.text));
        if d.c.dataspace != 0 {
            with(|s| {
                s.hdr.applied += 1;
                s.hdr.applied_who = clip(&who, 159);
            });
            if !comp.zero_copy {
                log(&format!("{who}: zero-copy presentation is OFF, so its HDR frames are composed into the HDR picture (one extra pass per frame) - switch Zero-copy presentation on for the direct path"));
            }
        }
    } else if let Some(o) = old {
        log(&format!("{}: image description #{} removed - its frames are sRGB again", who, o.c.identity));
    }
}

pub fn color_of(comp: &Comp, sid: Sid) -> Option<Arc<BannerColor>> {
    if GATE.load(Relaxed) != 1 {
        return None;
    }
    // A banner_present swapchain describes its own frames (set_color); wp_color_management otherwise.
    if let Some(c) = comp.color.present.get(&sid) {
        return Some(c.clone());
    }
    comp.color.surfs.get(&sid).and_then(|cs| cs.current.as_ref()).map(|d| d.c.clone())
}

pub const VK_COLOR_SPACE_SRGB_NONLINEAR: u32 = 0;
pub const VK_COLOR_SPACE_HDR10_ST2084: u32 = 1_000_104_008;
pub const VK_COLOR_SPACE_HDR10_HLG: u32 = 1_000_104_010;
pub const VK_COLOR_SPACE_PASS_THROUGH: u32 = 1_000_104_013;

fn vk_color_space_name(cs: u32) -> String {
    match cs {
        VK_COLOR_SPACE_SRGB_NONLINEAR => "sRGB".into(),
        VK_COLOR_SPACE_HDR10_ST2084 => "HDR10".into(),
        VK_COLOR_SPACE_HDR10_HLG => "HLG".into(),
        VK_COLOR_SPACE_PASS_THROUGH => "pass-through".into(),
        1_000_104_002 => "extended-sRGB-linear".into(),
        1_000_104_014 => "extended-sRGB".into(),
        1_000_104_007 => "BT2020-linear".into(),
        _ => format!("colour space {cs}"),
    }
}

/// set_color values as the parametric creator's (wp_color_management units); None = nothing to tag.
fn present_params(color_space: u32, md: &[u32; 12]) -> Option<Params> {
    let (primaries, tf) = match color_space {
        VK_COLOR_SPACE_HDR10_ST2084 => (PRIMARIES_BT2020, TF_ST2084_PQ),
        VK_COLOR_SPACE_HDR10_HLG => (PRIMARIES_BT2020, TF_HLG),
        _ => return None,
    };
    let mut mprim = [0i32; 8];
    for (k, v) in md[..8].iter().enumerate() {
        // 0.00002 units -> wp_color_management's 1/1,000,000
        mprim[k] = (*v as i64 * 20).min(i32::MAX as i64) as i32;
    }
    Some(Params {
        tf, primaries, has_mprim: md[..8].iter().any(|v| *v != 0), mprim,
        has_mlum: md[8] > 0, mlum_min: md[9], mlum_max: md[8],
        has_cll: md[10] > 0, cll: md[10], has_fall: md[11] > 0, fall: md[11],
    })
}

/// The description of a banner_present_v1.set_color (colour space = VkColorSpaceKHR; `md` = VkHdrMetadataEXT
/// in the protocol's units: primaries x/y in 0.00002, max luminance nits, min luminance 0.0001 nit, max
/// CLL / FALL nits). None = nothing to tag (gate closed, or an SDR / pass-through colour space).
pub fn desc_from_present(color_space: u32, md: &[u32; 12], who: &str) -> Option<Arc<BannerColor>> {
    if GATE.load(Relaxed) != 1 {
        return None;
    }
    let p = present_params(color_space, md)?;
    let (c, dropped) = desc_from_params(&p, next_identity());
    log(&format!("image description #{} from {} (banner_present_v1 swapchain, {}): {} (on a display layer: dataspace {})",
                 c.identity, who, vk_color_space_name(color_space), c.text, dataspace_name(c.dataspace)));
    if !dropped.is_empty() {
        log(&format!("image description #{}: dropped HDR metadata that breaks the protocol's rules:{dropped} (Android gets the rest)", c.identity));
    }
    Some(Arc::new(c))
}

/// A banner_present_v1 image was latched: the description its present carried applies to the surface
/// from now on (the swapchain's equivalent of wl_surface.commit).
pub fn present_color(comp: &mut Comp, sid: Sid, c: Option<Arc<BannerColor>>) {
    if GATE.load(Relaxed) != 1 {
        return;
    }
    let same = match (comp.color.present.get(&sid), &c) {
        (Some(a), Some(b)) => Arc::ptr_eq(a, b),
        (None, None) => true,
        _ => false,
    };
    if same {
        return;
    }
    let who = comp.describe(sid);
    let old = match &c {
        Some(d) => comp.color.present.insert(sid, d.clone()),
        None => comp.color.present.remove(&sid),
    };
    if let Some(d) = c {
        log(&format!("{}: image description #{} now applies to its frames ({}; from its swapchain)", who, d.identity, d.text));
        if d.dataspace != 0 {
            with(|s| {
                s.hdr.applied += 1;
                s.hdr.applied_who = clip(&who, 159);
            });
            if !comp.zero_copy {
                log(&format!("{who}: zero-copy presentation is OFF, so its HDR frames are composed into the HDR picture (one extra pass per frame) - switch Zero-copy presentation on for the direct path"));
            }
        }
    } else if let Some(o) = old {
        log(&format!("{}: image description #{} removed - its frames are sRGB again", who, o.identity));
    }
}

/// A program that presented HDR has left: say where the session stands now.
pub fn client_gone(_comp: &mut Comp, name: &str) {
    if GATE.load(Relaxed) != 1 || SESSION_ENDED.load(Relaxed) {
        return;
    }
    let mine = with(|s| !s.hdr.applied_who.is_empty() && !name.is_empty() && s.hdr.applied_who.contains(name)).unwrap_or(false);
    if mine {
        log_verdict(true);
    }
}

/// The wl_surface is gone: its colour-management object (if any) is inert from now on.
pub fn surface_gone(comp: &mut Comp, sid: Sid) {
    comp.color.surfs.remove(&sid);
    comp.color.present.remove(&sid);
}

// ---------------------------------------------------------------- the gate

/// The gate's reason to stay closed (None = open), in Classic's words.
fn gate_reason(req: &Req, layer_ok: bool, ahb_ok: bool) -> (Option<String>, String, String, String) {
    let disp = if req.display_known {
        format!("\"{}\" (display {}, Android API {}) reports HDR types {}, peak {:.0} nits, HDR/SDR ratio {}", req.display_name, req.display_id, req.api,
                req.formats, req.max_lum, if req.ratio_available { "available" } else { "not available" })
    } else {
        "the app could not read the display's HDR capability".to_string()
    };
    let disp = cut(disp, 255);
    let asked = if req.mode == 2 {
        format!("BANNER_WAYLAND_HDR=force ({})", req.source)
    } else if req.source.contains("env") {
        format!("BANNER_WAYLAND_HDR=1 ({})", req.source)
    } else {
        format!("HDR output is on ({})", req.source)
    };
    let asked = cut(asked, 127);
    let off_why = if req.source.contains("env") {
        format!("BANNER_WAYLAND_HDR=0 in the {} overrides the setting", req.source)
    } else {
        "the HDR output setting is off".to_string()
    };
    let off_why = cut(off_why, 127);
    let why = if req.mode == 0 {
        Some(format!("HDR output is off ({off_why})"))
    } else if req.mode == 1 && !req.display_known {
        Some(format!("{asked} but {disp}"))
    } else if req.mode == 1 && !req.hdr10 {
        Some(format!("{asked} but this display cannot show HDR10: {disp}"))
    } else if !layer_ok {
        Some("this Android has no display layers with dataspace control (ASurfaceControl + ASurfaceTransaction_setBufferDataSpace, Android 10+)".to_string())
    } else if !ahb_ok {
        Some("zero-copy presentation is unavailable here (banner_ahb_v1 not advertised), and an HDR frame is only honest on the game's own display layer".to_string())
    } else {
        None
    };
    (why.map(|w| cut(w, 319)), disp, asked, off_why)
}

/// Decided once, when the compositor starts (before any zwp_linux_dmabuf_v1 bind: an open gate adds the
/// 10-bit rows). Closed: nothing is advertised. Open: wp_color_manager_v1 version 1.
pub fn init(comp: &mut Comp) {
    let req = with(|s| s.req.clone()).unwrap_or_default();
    let layer_ok = crate::present::layer::can_tag_hdr();
    let ahb_ok = super::ahb::advertised(comp);
    let (why, disp, asked, off_why) = gate_reason(&req, layer_ok, ahb_ok);
    if let Some(why) = why {
        with(|s| s.gate_why = why.clone());
        GATE.store(0, Relaxed);
        if req.mode != 0 {
            log(&format!("HDR gate CLOSED: {why}. Nothing is advertised (no wp_color_manager_v1, no 10-bit dma-buf formats): games see an SDR display, exactly as without the switch"));
            if req.dxvk_hdr {
                log("DXVK_HDR=1 is set: DXGI will still claim an HDR display that no swapchain can get here (games that check fall back to SDR; some show washed-out colours) - remove it on this display");
            }
            log_verdict(true);
        } else if req.dxvk_hdr || (req.display_known && req.hdr10) {
            log(&format!("HDR output off for this session ({}){}{}", off_why,
                         if req.display_known && req.hdr10 { " - this display lists HDR10, so switching HDR output on for this game would offer it to games" } else { "" },
                         if req.dxvk_hdr { " - but DXVK_HDR=1 is set, so DXGI claims an HDR display the game cannot get a swapchain for" } else { "" }));
        }
        return;
    }
    comp.dh.create_global::<Comp, WpColorManagerV1, ()>(1, ());
    GATE.store(1, Relaxed);
    let syms = crate::present::layer::hdr_symbols();
    log(&format!("HDR gate {}: {} and {}. Offering games HDR10: wp_color_manager_v1 version 1 (BT.2020 primaries + ST 2084 PQ, parametric descriptions with mastering metadata) and 10-bit AB30/XB30 dma-buf formats; HDR frames go on the game's own display layer as BT2020_PQ ({})",
                 if req.mode == 2 { "FORCED OPEN (testing)" } else { "OPEN" }, asked, disp, syms));
    if req.mode == 2 && !req.hdr10 {
        log("BANNER_WAYLAND_HDR=force on a display without HDR10 - testing only: SurfaceFlinger will tone-map the game layer for this panel (expect GPU/CLIENT composition for it), nothing looks HDR");
    }
    if req.zero_copy_forced {
        log("zero-copy presentation turned on for this session: the HDR game's own 10-bit frames go straight to its display layer (the best path; anything that needs the compositor gets the composed HDR picture)");
    }
    if !req.dxvk_hdr {
        log("DXVK_HDR=1 is not in the game's environment: DXVK games will not see an HDR display in DXGI (dxgi.enableHDR in a dxvk.conf does the same) - add DXVK_HDR=1 to the container's or shortcut's environment variables");
    }
}

// ---------------------------------------------------------------- dispatch

fn enum_u32<T: Into<u32> + Copy>(v: WEnum<T>) -> u32 {
    match v {
        WEnum::Value(x) => x.into(),
        WEnum::Unknown(u) => u,
    }
}

impl GlobalDispatch<WpColorManagerV1, ()> for Comp {
    fn bind(comp: &mut Comp, _: &DisplayHandle, client: &Client, r: New<WpColorManagerV1>, _: &(), di: &mut DataInit<'_, Comp>) {
        let m = di.init(r, ());
        m.supported_intent(wp_color_manager_v1::RenderIntent::Perceptual);
        m.supported_feature(wp_color_manager_v1::Feature::Parametric);
        m.supported_feature(wp_color_manager_v1::Feature::SetMasteringDisplayPrimaries);
        m.supported_primaries_named(wp_color_manager_v1::Primaries::Bt2020);
        m.supported_tf_named(wp_color_manager_v1::TransferFunction::St2084Pq);
        m.done();
        if comp.color.last_named.as_ref() != Some(&client.id()) {
            comp.color.last_named = Some(client.id());
            log(&format!("{} bound wp_color_manager_v1 version {} (offered: perceptual intent; parametric descriptions with mastering metadata; BT.2020 primaries; ST 2084 PQ) - its Vulkan driver can now list VK_COLOR_SPACE_HDR10_ST2084_EXT",
                         comp.client_name(&client.id()), m.version().min(1)));
        }
    }
}

impl Dispatch<WpColorManagerV1, ()> for Comp {
    fn request(comp: &mut Comp, client: &Client, r: &WpColorManagerV1, req: wp_color_manager_v1::Request, _: &(), _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        match req {
            wp_color_manager_v1::Request::GetOutput { id, .. } => {
                di.init(id, ());
            }
            wp_color_manager_v1::Request::GetSurface { id, surface } => {
                let o = di.init(id, SurfRef(0));
                let sid = surface.data::<SurfRef>().map(|d| d.0).filter(|s| comp.surfaces.contains_key(s));
                let Some(sid) = sid else { return };
                let who = comp.describe(sid);
                let cs = comp.color.surfs.entry(sid).or_insert(CmSurf { owner: None, pending: None, current: None, pending_dirty: false });
                if cs.owner.is_some() {
                    log(&format!("{who}: a second colour-management object for the same surface - the newer one takes over (protocol error surface_exists not raised)"));
                }
                cs.owner = Some(o);
                log(&format!("{}: colour-management surface created by {} (its Vulkan swapchain asks for a colour space other than sRGB)", who, comp.client_name(&client.id())));
            }
            wp_color_manager_v1::Request::GetSurfaceFeedback { id, .. } => {
                di.init(id, ());
            }
            wp_color_manager_v1::Request::CreateIccCreator { obj } => {
                di.init(obj, ());
                r.post_error(wp_color_manager_v1::Error::UnsupportedFeature, "ICC image descriptions are not supported");
            }
            wp_color_manager_v1::Request::CreateParametricCreator { obj } => {
                di.init(obj, Mutex::new(Params::default()));
            }
            wp_color_manager_v1::Request::CreateWindowsScrgb { image_description } => {
                init_dead(image_description, di);
                r.post_error(wp_color_manager_v1::Error::UnsupportedFeature, "windows_scrgb is not supported");
            }
            wp_color_manager_v1::Request::GetImageDescription { image_description, .. } => {
                init_dead(image_description, di);
                r.post_error(wp_color_manager_v1::Error::UnsupportedFeature, "get_image_description is not supported at version 1");
            }
            wp_color_manager_v1::Request::CreateWindowsBt2100 { image_description } => {
                init_dead(image_description, di);
                r.post_error(wp_color_manager_v1::Error::UnsupportedFeature, "windows_bt2100 is not supported");
            }
            _ => {}
        }
    }
}

/// wp_color_management_surface_v1 user data: the surface it was made for (resolved at use).
impl Dispatch<WpColorManagementSurfaceV1, SurfRef> for Comp {
    fn request(comp: &mut Comp, client: &Client, r: &WpColorManagementSurfaceV1, req: wp_color_management_surface_v1::Request, _: &SurfRef, _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {
        let sid = comp.color.surfs.iter().find(|(_, cs)| cs.owner.as_ref() == Some(r)).map(|(s, _)| *s);
        match req {
            wp_color_management_surface_v1::Request::SetImageDescription { image_description, render_intent } => {
                let Some(sid) = sid else {
                    log(&format!("{} set an image description on a colour-management object whose surface is gone: ignored", comp.client_name(&client.id())));
                    return;
                };
                let Some(d) = image_description.data::<DescData>().and_then(|d| d.0.clone()) else {
                    r.post_error(wp_color_management_surface_v1::Error::ImageDescription, "the image description is not ready");
                    return;
                };
                let intent = enum_u32(render_intent);
                if intent != 0 {
                    r.post_error(wp_color_management_surface_v1::Error::RenderIntent, format!("rendering intent {intent} was not advertised"));
                    return;
                }
                if let Some(cs) = comp.color.surfs.get_mut(&sid) {
                    cs.pending = Some(d);
                    cs.pending_dirty = true;
                }
            }
            wp_color_management_surface_v1::Request::UnsetImageDescription => {
                if let Some(cs) = sid.and_then(|s| comp.color.surfs.get_mut(&s)) {
                    cs.pending = None;
                    cs.pending_dirty = true;
                }
            }
            _ => {}
        }
    }

    /// Destroying the owner does what unset_image_description does (double-buffered, like it).
    fn destroyed(comp: &mut Comp, _c: ClientId, r: &WpColorManagementSurfaceV1, _: &SurfRef) {
        for cs in comp.color.surfs.values_mut() {
            if cs.owner.as_ref() == Some(r) {
                cs.owner = None;
                cs.pending = None;
                cs.pending_dirty = true;
            }
        }
    }
}

impl Dispatch<WpColorManagementOutputV1, ()> for Comp {
    fn request(comp: &mut Comp, client: &Client, _: &WpColorManagementOutputV1, req: wp_color_management_output_v1::Request, _: &(), _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        if let wp_color_management_output_v1::Request::GetImageDescription { image_description } = req {
            make_output_description(comp, client, image_description, di, "the output's image description");
        }
    }
}

impl Dispatch<WpColorManagementSurfaceFeedbackV1, ()> for Comp {
    fn request(comp: &mut Comp, client: &Client, _: &WpColorManagementSurfaceFeedbackV1, req: wp_color_management_surface_feedback_v1::Request, _: &(), _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        match req {
            wp_color_management_surface_feedback_v1::Request::GetPreferred { image_description }
            | wp_color_management_surface_feedback_v1::Request::GetPreferredParametric { image_description } => {
                make_output_description(comp, client, image_description, di, "a surface's preferred image description");
            }
            _ => {}
        }
    }
}

impl Dispatch<WpImageDescriptionCreatorIccV1, ()> for Comp {
    fn request(_: &mut Comp, _: &Client, r: &WpImageDescriptionCreatorIccV1, req: wp_image_description_creator_icc_v1::Request, _: &(), _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        if let wp_image_description_creator_icc_v1::Request::Create { image_description } = req {
            init_dead(image_description, di);
            r.post_error(wp_image_description_creator_icc_v1::Error::IncompleteSet, "ICC image descriptions are not supported");
        }
    }
}

impl Dispatch<WpImageDescriptionCreatorParamsV1, Mutex<Params>> for Comp {
    fn request(comp: &mut Comp, client: &Client, r: &WpImageDescriptionCreatorParamsV1, req: wp_image_description_creator_params_v1::Request, data: &Mutex<Params>, _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        use wp_image_description_creator_params_v1::{Error as E, Request as Q};
        let Ok(mut p) = data.lock() else {
            if let Q::Create { image_description } = req {
                init_dead(image_description, di);
            }
            return;
        };
        let once = |set: bool, what: &str| -> bool {
            if set {
                r.post_error(E::AlreadySet, format!("{what} already set"));
            }
            set
        };
        match req {
            Q::Create { image_description } => {
                if p.tf == 0 || p.primaries == 0 {
                    init_dead(image_description, di);
                    r.post_error(E::IncompleteSet, "transfer function and primaries must both be set");
                    return;
                }
                let (c, dropped) = desc_from_params(&p, next_identity());
                let (identity, ds, text) = (c.identity, c.dataspace, c.text.clone());
                let d = Arc::new(CmDesc { c: Arc::new(c), informative: false, ref_lum: 0.0, disp_min_lum: 0.0, disp_max_lum: 0.0 });
                let out = di.init(image_description, DescData(Some(d)));
                out.ready(identity);
                if ds != 0 {
                    with(|s| s.hdr.descs += 1);
                }
                log(&format!("image description #{} from {}: {} -> ready (on a display layer: dataspace {})", identity, comp.client_name(&client.id()), text, dataspace_name(ds)));
                if !dropped.is_empty() {
                    log(&format!("image description #{identity}: dropped HDR metadata that breaks the protocol's rules:{dropped} (Android gets the rest)"));
                }
            }
            Q::SetTfNamed { tf } => {
                if once(p.tf != 0, "transfer function") {
                    return;
                }
                let v = enum_u32(tf);
                if v != TF_ST2084_PQ {
                    r.post_error(E::InvalidTf, format!("transfer function {v} was not advertised"));
                    return;
                }
                p.tf = v;
            }
            Q::SetTfPower { .. } => r.post_error(E::UnsupportedFeature, "set_tf_power is not supported"),
            Q::SetPrimariesNamed { primaries } => {
                if once(p.primaries != 0, "primaries") {
                    return;
                }
                let v = enum_u32(primaries);
                if v != PRIMARIES_BT2020 {
                    r.post_error(E::InvalidPrimariesNamed, format!("primaries {v} were not advertised"));
                    return;
                }
                p.primaries = v;
            }
            Q::SetPrimaries { .. } => r.post_error(E::UnsupportedFeature, "set_primaries is not supported"),
            Q::SetLuminances { .. } => r.post_error(E::UnsupportedFeature, "set_luminances is not supported"),
            Q::SetMasteringDisplayPrimaries { r_x, r_y, g_x, g_y, b_x, b_y, w_x, w_y } => {
                if once(p.has_mprim, "mastering display primaries") {
                    return;
                }
                p.has_mprim = true;
                p.mprim = [r_x, r_y, g_x, g_y, b_x, b_y, w_x, w_y];
            }
            Q::SetMasteringLuminance { min_lum, max_lum } => {
                if once(p.has_mlum, "mastering luminance") {
                    return;
                }
                p.has_mlum = true;
                p.mlum_min = min_lum;
                p.mlum_max = max_lum;
            }
            Q::SetMaxCll { max_cll } => {
                p.has_cll = max_cll != 0;
                p.cll = max_cll;
            }
            Q::SetMaxFall { max_fall } => {
                p.has_fall = max_fall != 0;
                p.fall = max_fall;
            }
            _ => {}
        }
    }
}

impl Dispatch<WpImageDescriptionV1, DescData> for Comp {
    fn request(_: &mut Comp, _: &Client, r: &WpImageDescriptionV1, req: wp_image_description_v1::Request, data: &DescData, _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        if let wp_image_description_v1::Request::GetInformation { information } = req {
            let info = di.init(information, ());
            let Some(d) = data.0.as_ref().filter(|d| d.informative) else {
                r.post_error(wp_image_description_v1::Error::NoInformation, "get_information is not allowed on this image description");
                return;
            };
            let c = &d.c;
            let q = |v: f32| (v * 1e6 + 0.5) as i32;
            let xy = [q(c.red[0]), q(c.red[1]), q(c.green[0]), q(c.green[1]), q(c.blue[0]), q(c.blue[1]), q(c.white[0]), q(c.white[1])];
            info.primaries(xy[0], xy[1], xy[2], xy[3], xy[4], xy[5], xy[6], xy[7]);
            info.primaries_named(wp_color_manager_v1::Primaries::Bt2020);
            info.tf_named(wp_color_manager_v1::TransferFunction::St2084Pq);
            info.luminances((c.min_lum * 10000.0 + 0.5) as u32, (c.max_lum + 0.5) as u32, (d.ref_lum + 0.5) as u32);
            info.target_primaries(xy[0], xy[1], xy[2], xy[3], xy[4], xy[5], xy[6], xy[7]);
            info.target_luminance((d.disp_min_lum * 10000.0 + 0.5) as u32, (d.disp_max_lum + 0.5) as u32);
            info.done();
        }
    }
}

impl Dispatch<WpImageDescriptionInfoV1, ()> for Comp {
    fn request(_: &mut Comp, _: &Client, _: &WpImageDescriptionInfoV1, _: wp_image_description_info_v1::Request, _: &(), _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {}
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn present_set_color_descriptions() {
        // VkHdrMetadataEXT as the Rust adapter sends it: BT.2020 primaries x/y * 50000, 1000 nits, 0.005 nit, CLL 800, FALL 400
        let md = [35400, 14600, 8500, 39850, 6550, 2300, 15635, 16450, 1000, 50, 800, 400];
        let p = present_params(VK_COLOR_SPACE_HDR10_ST2084, &md).expect("HDR10 is tagged");
        let (c, dropped) = desc_from_params(&p, 7);
        assert!(dropped.is_empty(), "{dropped}");
        assert_eq!(c.dataspace, ADATASPACE_BT2020_PQ);
        assert!(c.has_st2086 && c.has_cta861);
        assert!((c.red[0] - 0.708).abs() < 1e-6 && (c.white[1] - 0.329).abs() < 1e-6);
        assert!((c.min_lum - 0.005).abs() < 1e-6 && c.max_lum == 1000.0 && c.max_cll == 800.0 && c.max_fall == 400.0);
        // no metadata yet (the swapchain's first set_color): tagged, metadata-less
        let (c, _) = desc_from_params(&present_params(VK_COLOR_SPACE_HDR10_ST2084, &[0; 12]).expect("tagged"), 8);
        assert!(c.dataspace == ADATASPACE_BT2020_PQ && !c.has_st2086 && !c.has_cta861);
        let (c, _) = desc_from_params(&present_params(VK_COLOR_SPACE_HDR10_HLG, &[0; 12]).expect("tagged"), 9);
        assert_eq!(c.dataspace, ADATASPACE_BT2020_HLG);
        assert!(present_params(VK_COLOR_SPACE_SRGB_NONLINEAR, &md).is_none());
        assert!(present_params(VK_COLOR_SPACE_PASS_THROUGH, &md).is_none());
    }

    fn req(mode: i32, source: &str, known: bool, hdr10: bool) -> Req {
        Req { mode, source: source.into(), display_known: known, hdr10, display_name: "Built-in Screen".into(), formats: "HDR10, HLG".into(),
              max_lum: 1000.0, api: 35, highest_ratio: -1.0, ..Req::default() }
    }

    #[test]
    fn gate_off_and_reasons() {
        let (w, ..) = gate_reason(&req(0, "container env", true, true), true, true);
        assert_eq!(w.as_deref(), Some("HDR output is off (BANNER_WAYLAND_HDR=0 in the container env overrides the setting)"));
        let (w, ..) = gate_reason(&req(0, "shortcut setting", true, true), true, true);
        assert_eq!(w.as_deref(), Some("HDR output is off (the HDR output setting is off)"));
        let (w, ..) = gate_reason(&req(1, "shortcut env", false, false), true, true);
        assert_eq!(w.as_deref(), Some("BANNER_WAYLAND_HDR=1 (shortcut env) but the app could not read the display's HDR capability"));
        let (w, ..) = gate_reason(&req(1, "container setting", true, false), true, true);
        assert!(w.as_deref().unwrap_or("").starts_with("HDR output is on (container setting) but this display cannot show HDR10: \"Built-in Screen\" (display 0, Android API 35) reports HDR types HDR10, HLG, peak 1000 nits, HDR/SDR ratio not available"));
    }

    #[test]
    fn gate_force_skips_display_checks_but_not_layers() {
        let (w, _, asked, _) = gate_reason(&req(2, "container env", false, false), true, true);
        assert!(w.is_none());
        assert_eq!(asked, "BANNER_WAYLAND_HDR=force (container env)");
        let (w, ..) = gate_reason(&req(2, "x", true, true), false, true);
        assert!(w.unwrap_or_default().starts_with("this Android has no display layers"));
        let (w, ..) = gate_reason(&req(1, "x", true, true), true, false);
        assert!(w.unwrap_or_default().starts_with("zero-copy presentation is unavailable here"));
        let (w, ..) = gate_reason(&req(1, "x", true, true), true, true);
        assert!(w.is_none());
    }

    fn pq() -> Params {
        Params { tf: TF_ST2084_PQ, primaries: PRIMARIES_BT2020, ..Params::default() }
    }

    #[test]
    fn metadata_drops() {
        let mut p = pq();
        p.has_mlum = true;
        p.mlum_min = 10_000_000; // 1000 nits
        p.mlum_max = 500;
        let (c, dropped) = desc_from_params(&p, 7);
        assert_eq!(c.dataspace, ADATASPACE_BT2020_PQ);
        assert!(c.has_st2086);
        assert_eq!((c.min_lum, c.max_lum), (0.005, 10000.0));
        assert_eq!(dropped, " mastering luminance 1000.0000-500 (max <= min)");

        let mut p = pq();
        p.has_mlum = true;
        p.mlum_min = 50; // 0.005
        p.mlum_max = 1000;
        p.has_cll = true;
        p.cll = 2000;
        p.has_fall = true;
        p.fall = 400;
        let (c, dropped) = desc_from_params(&p, 8);
        assert_eq!(c.max_cll, 0.0);
        assert_eq!(c.max_fall, 400.0);
        assert!(c.has_cta861);
        assert_eq!(dropped, " max CLL 2000 (outside 0.0050-1000)");

        let mut p = pq();
        p.has_cll = true;
        p.cll = 300;
        p.has_fall = true;
        p.fall = 600;
        let (c, dropped) = desc_from_params(&p, 9);
        assert_eq!((c.max_cll, c.max_fall), (300.0, 0.0));
        assert_eq!(dropped, " max FALL 600 (outside the range or above max CLL)");
        assert!(!c.has_st2086);
        assert_eq!(c.text, "BT.2020, ST 2084 (PQ); max CLL 300, max FALL unknown 0");

        let (c, dropped) = desc_from_params(&pq(), 10);
        assert!(dropped.is_empty());
        assert_eq!(c.text, "BT.2020, ST 2084 (PQ); max CLL unknown 0, max FALL unknown 0 (no HDR metadata: the game has not called vkSetHdrMetadataEXT)");
    }

    #[test]
    fn mastering_primaries_default_to_container() {
        let mut p = pq();
        p.has_mlum = true;
        p.mlum_min = 50;
        p.mlum_max = 1000;
        let (c, _) = desc_from_params(&p, 1);
        assert_eq!(c.red, [0.708, 0.292]);
        assert!(c.text.ends_with("nits (container primaries); max CLL unknown 0, max FALL unknown 0"));
    }

    #[test]
    fn headroom_math() {
        let c = BannerColor { dataspace: ADATASPACE_BT2020_PQ, max_cll: 1015.0, ..BannerColor::default() };
        let (r, why) = headroom_for(&c, 800.0, -1.0, 203.0);
        assert!((r - 5.0).abs() < 1e-4);
        assert_eq!(why, "content peak 1015 nits (max CLL) / SDR 203; the display reports no highest ratio");
        let (r, why) = headroom_for(&c, 800.0, 3.0, 203.0);
        assert!((r - 3.0).abs() < 1e-6);
        assert!(why.contains("capped at the display's highest ratio 3.00"));
        let (r, _) = headroom_for(&c, 800.0, 1.0, 203.0);
        assert_eq!(r, 0.0);
        let sdr = BannerColor { dataspace: 0, ..BannerColor::default() };
        assert_eq!(headroom_for(&sdr, 800.0, 3.0, 203.0).0, 0.0);
        let dim = BannerColor { dataspace: ADATASPACE_BT2020_PQ, ..BannerColor::default() };
        let (r, why) = headroom_for(&dim, 100.0, -1.0, 203.0);
        assert_eq!(r, 1.0);
        assert!(why.contains("(the display's peak)"));
        let (r, why) = headroom_for(&dim, 0.0, -1.0, 203.0);
        assert!((r - 1000.0 / 203.0).abs() < 1e-4);
        assert!(why.contains("(assumed)"));
    }

    #[test]
    fn names_and_texts() {
        assert_eq!(ahb_format_name(0x2b), "RGBA1010102 (10-bit)");
        assert_eq!(ahb_format_name(0x77), "format 0x77");
        assert_eq!(primaries_name(6), "BT.2020");
        assert_eq!(tf_name(11), "ST 2084 (PQ)");
        assert_eq!(dataspace_name(ADATASPACE_BT2020_HLG), "BT2020_HLG");
        let e = Env { known: true, thermal: 2, headroom: 0.83, brightness: 180, bmode: 0, requested: 2.5 };
        assert_eq!(env_text(&e), "thermal MODERATE (headroom 0.83), brightness 180/255 manual");
        assert_eq!(nohead_causes(&e, -1.0, true), "likely the device is hot (thermal MODERATE)");
        let e2 = Env { known: true, thermal: 0, headroom: -1.0, brightness: 100, bmode: 1, requested: 2.5 };
        assert_eq!(nohead_causes(&e2, 3.0, true), "no visible cause (a screenshot or recording? no HDR boost for apps?) - asked 2.5x, highest ratio 3.00");
        assert_eq!(nohead_causes(&Env::default(), -1.0, false), "a screenshot or screen recording, heat, or manual brightness at maximum");
        assert_eq!(cut("é".repeat(300), 255).len(), 254);
    }
}
