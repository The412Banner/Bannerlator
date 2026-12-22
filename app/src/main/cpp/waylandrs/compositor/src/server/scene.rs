//! Scene building and the per-frame route: zero-copy layer, layer copy/pass, overlay layer, or the copy
//! path through the screen swapchain; HDR routes. Classic compositor.c:2589-3151.

use std::sync::atomic::Ordering::Relaxed;
use std::sync::Arc;

use super::surface::{self, Sid};
use super::{ahb, color, xdg, Comp, INPUT_SPACE_H, INPUT_SPACE_W};
use crate::cfg;
use crate::color_types::{BannerColor, HdrPath};
use crate::present::fg::fg_scene_key;
use crate::present::osc;
use crate::present::{Draw, HdrFrame, RenderResult};
use crate::reactor::Tmr;
use crate::slog;

#[derive(Default)]
pub struct SceneState {
    hdr_unimported: Option<(Sid, [i32; 4], usize)>,
    hdr_route_said: Option<(i32, bool, Option<&'static str>)>,
    hdr_fell_back: bool,
    fx_skip_said: Option<bool>,
    fg_skip_said: Option<bool>,
    /// The surface whose AHB was put on the layer by the last scene (commit latch target).
    pub zc_surface: Option<Sid>,
    pub occluded: u32,
}

pub fn scene_size(comp: &Comp) -> (i32, i32) {
    if let Some(d) = comp.desktop.and_then(|d| comp.surfaces.get(&d)) {
        if d.has_content {
            return d.size();
        }
        if comp.desktop_w > 0 {
            return (comp.desktop_w, comp.desktop_h);
        }
    }
    let mut best = 0i64;
    let (mut w, mut h) = (0, 0);
    for sid in &comp.toplevels {
        let Some(s) = comp.surfaces.get(sid) else { continue };
        let (sw, sh) = s.size();
        if (sw as i64) * (sh as i64) > best {
            best = sw as i64 * sh as i64;
            w = sw;
            h = sh;
        }
    }
    if w <= 0 || h <= 0 { (INPUT_SPACE_W, INPUT_SPACE_H) } else { (w, h) }
}

fn surface_image(comp: &Comp, s: &super::Surface) -> Option<crate::present::ImgId> {
    if !s.has_content {
        return None;
    }
    if s.shm_img.is_some() {
        return s.shm_img;
    }
    s.dmabuf.and_then(|k| comp.bufs.dmabufs.get(&k)).and_then(|b| b.img)
}

fn surface_translucent(comp: &Comp, s: &super::Surface, w: i32, h: i32) -> bool {
    if !s.buf_alpha && s.alpha_mult == u32::MAX {
        return false;
    }
    if s.alpha_mult != u32::MAX {
        return true;
    }
    let declares = comp.clients.get(&s.client).map(|c| c.declares_opaque).unwrap_or(false);
    if !declares {
        return false;
    }
    let o = s.opaque;
    !(o[2] > 0 && o[0] <= 0 && o[1] <= 0 && o[0] as i64 + o[2] as i64 >= w as i64 && o[1] as i64 + o[3] as i64 >= h as i64)
}

fn note_hdr_unimported(comp: &mut Comp, draws: usize, sid: Sid, ox: i32, oy: i32) {
    let Some(s) = comp.surfaces.get(&sid) else { return };
    let Some(b) = s.dmabuf.and_then(|k| comp.bufs.dmabufs.get(&k)) else { return };
    if b.img.is_some() || b.ahb.is_none() {
        return;
    }
    let Some(c) = color::color_of(comp, sid) else { return };
    if c.dataspace == 0 {
        return;
    }
    if s.src_set && (s.src[0] != 0.0 || s.src[1] != 0.0 || (s.src[2] + 0.5) as i32 != s.buf_w || (s.src[3] + 0.5) as i32 != s.buf_h) {
        return;
    }
    let (dw, dh) = s.size();
    comp.scene_state.hdr_unimported = Some((sid, [ox, oy, dw, dh], draws));
}

fn add_surface(comp: &mut Comp, dl: &mut Vec<Draw>, sid: Sid, mut ox: i32, mut oy: i32) {
    let (img, mut sx, mut sy, mut sw, mut sh, mut dw, mut dh, blend) = {
        let Some(s) = comp.surfaces.get(&sid) else { return };
        let img = surface_image(comp, s);
        let (sx, sy, sw, sh) = if s.src_set { (s.src[0], s.src[1], s.src[2], s.src[3]) } else { (0.0, 0.0, s.buf_w as f32, s.buf_h as f32) };
        let (dw, dh) = s.size();
        let blend = surface_translucent(comp, s, dw, dh);
        (img, sx, sy, sw, sh, dw, dh, blend)
    };
    let Some(img) = img else {
        if comp.zero_copy && color::hdr_open() {
            note_hdr_unimported(comp, dl.len(), sid, ox, oy);
        }
        return;
    };
    if dw <= 0 || dh <= 0 || sw <= 0.0 || sh <= 0.0 {
        return;
    }
    if comp.desktop.is_some() && comp.scene_w > 0 && comp.scene_h > 0 {
        let x0 = ox.max(0);
        let y0 = oy.max(0);
        let x1 = (ox + dw).min(comp.scene_w);
        let y1 = (oy + dh).min(comp.scene_h);
        if x1 <= x0 || y1 <= y0 {
            return;
        }
        if x0 != ox || y0 != oy || x1 != ox + dw || y1 != oy + dh {
            let kx = sw / dw as f32;
            let ky = sh / dh as f32;
            sx += (x0 - ox) as f32 * kx;
            sw = (x1 - x0) as f32 * kx;
            sy += (y0 - oy) as f32 * ky;
            sh = (y1 - y0) as f32 * ky;
            ox = x0;
            oy = y0;
            dw = x1 - x0;
            dh = y1 - y0;
        }
    }
    dl.push(Draw { img, sx, sy, sw, sh, dx: ox, dy: oy, dw, dh, blend, sid });
    if let Some(s) = comp.surfaces.get_mut(&sid) {
        s.drawn = true;
    }
}

fn add_tree(comp: &mut Comp, dl: &mut Vec<Draw>, sid: Sid, ox: i32, oy: i32, depth: i32) {
    if depth > 8 {
        return;
    }
    let children = comp.surfaces.get(&sid).map(|s| s.children.clone()).unwrap_or_default();
    for c in &children {
        let Some(cs) = comp.surfaces.get(c) else { continue };
        if cs.below_parent {
            let (cx, cy) = (cs.sub_x, cs.sub_y);
            add_tree(comp, dl, *c, ox + cx, oy + cy, depth + 1);
        }
    }
    add_surface(comp, dl, sid, ox, oy);
    for c in &children {
        let Some(cs) = comp.surfaces.get(c) else { continue };
        if !cs.below_parent {
            let (cx, cy) = (cs.sub_x, cs.sub_y);
            add_tree(comp, dl, *c, ox + cx, oy + cy, depth + 1);
        }
    }
}

/// Occlusion skip (idea from StevenMXZ's Ludashi DisplayX, native_displayx_visibility.h, GPL-3.0):
/// a draw fully covered by an opaque draw above it is not drawn at all.
fn occlusion_skip(comp: &mut Comp, dl: &mut Vec<Draw>) {
    if !cfg::switches().occlusion || dl.len() < 2 {
        return;
    }
    let mut keep = vec![true; dl.len()];
    for i in 0..dl.len() {
        let a = &dl[i];
        for b in &dl[i + 1..] {
            if !b.blend && b.dx <= a.dx && b.dy <= a.dy && b.dx + b.dw >= a.dx + a.dw && b.dy + b.dh >= a.dy + a.dh {
                keep[i] = false;
                break;
            }
        }
    }
    let mut i = 0;
    dl.retain(|_| {
        let k = keep[i];
        i += 1;
        k
    });
    let dropped = keep.iter().filter(|k| !**k).count() as u32;
    comp.scene_state.occluded += dropped;
}

fn layer_candidate(comp: &Comp, dl: &[Draw], w: i32, h: i32) -> Option<usize> {
    let n = dl.len();
    for i in (n.saturating_sub(2)..n).rev() {
        let d = &dl[i];
        if d.blend || !comp.present.image_is_import(d.img) {
            continue;
        }
        if d.dx != 0 || d.dy != 0 || d.dw != w || d.dh != h {
            continue;
        }
        let (iw, ih) = comp.present.image_size(d.img);
        if d.sx != 0.0 || d.sy != 0.0 || d.sw as i32 != iw || d.sh as i32 != ih {
            continue;
        }
        return Some(i);
    }
    None
}

fn ahb_layer_only_candidate(comp: &Comp, w: i32, h: i32) -> Option<Sid> {
    let sid = *comp.toplevels.last()?;
    let s = comp.surfaces.get(&sid)?;
    let b = s.dmabuf.and_then(|k| comp.bufs.dmabufs.get(&k))?;
    if b.img.is_some() || b.ahb.is_none() {
        return None;
    }
    if (comp.desktop.is_some() && !s.placed) || s.x != 0 || s.y != 0 || s.src_set || s.dst_set {
        return None;
    }
    if !s.children.is_empty() {
        return None;
    }
    if cfg::HIDE_SHELL.load(Relaxed) && comp.client_name(&s.client) == "explorer.exe" {
        return None;
    }
    let (sw, sh) = s.size();
    if sw != w || sh != h || s.buf_w != w || s.buf_h != h {
        return None;
    }
    Some(sid)
}

fn hdr_unimported_fullscreen(comp: &Comp, n: usize, w: i32, h: i32) -> Option<Sid> {
    let (sid, r, below) = comp.scene_state.hdr_unimported?;
    if below != n || r != [0, 0, w, h] {
        return None;
    }
    Some(sid)
}

fn is_hdr_surface(comp: &Comp, sid: Sid) -> bool {
    color::color_of(comp, sid).map(|c| c.dataspace != 0).unwrap_or(false)
}

struct HdrScene {
    hf: HdrFrame,
    color: Option<Arc<BannerColor>>,
    who: Option<Sid>,
    why: Option<&'static str>,
}

fn hdr_plan(comp: &mut Comp, dl: &[Draw], w: i32, h: i32, fx_on: bool, framegen: bool) -> (i32, HdrScene) {
    let mut hs = HdrScene { hf: HdrFrame::default(), color: None, who: None, why: None };
    if !color::hdr_open() {
        return (0, hs);
    }
    let mut un = hdr_unimported_fullscreen(comp, dl.len(), w, h);
    if un.is_none() {
        if let Some(lo) = ahb_layer_only_candidate(comp, w, h) {
            if is_hdr_surface(comp, lo) {
                un = Some(lo);
            }
        }
    }
    if let (Some(u), true) = (un, comp.zero_copy) {
        hs.color = color::color_of(comp, u);
        hs.who = Some(u);
        return (3, hs);
    }
    hs.hf.tonemap = !color::output();
    if dl.is_empty() {
        return (0, hs);
    }
    hs.hf.is_hdr = vec![false; dl.len()];
    let mut n_hdr = 0;
    for (i, d) in dl.iter().enumerate() {
        if !is_hdr_surface(comp, d.sid) {
            continue;
        }
        hs.hf.is_hdr[i] = true;
        n_hdr += 1;
        hs.color = color::color_of(comp, d.sid);
        hs.who = Some(d.sid);
    }
    if n_hdr == 0 {
        return (0, hs);
    }
    if let Some(c) = &hs.color {
        hs.hf.peak_nits = if c.max_cll > 0.0 { c.max_cll } else if c.has_st2086 { c.max_lum } else { 1000.0 };
    }
    hs.hf.color = hs.color.clone();
    if framegen {
        return (2, hs);
    }
    let li = if comp.zero_copy { layer_candidate(comp, dl, w, h) } else { None };
    let over = li.map(|i| dl.len() - 1 - i).unwrap_or(0);
    if let Some(i) = li {
        if !hs.hf.tonemap && !fx_on && hs.hf.is_hdr[i] && (over == 0 || (over == 1 && comp.present.layer_overlay_affordable())) {
            return (0, hs);
        }
    }
    hs.why = Some(if hs.hf.tonemap { "HDR output is switched off in the drawer" }
        else if fx_on { "screen effects are on" }
        else if !comp.zero_copy { "zero-copy presentation is off" }
        else if li.map(|i| hs.hf.is_hdr[i]).unwrap_or(false) { "a window is above the game and this display cannot compose a second layer" }
        else { "the HDR game is not one fullscreen window" });
    (1, hs)
}

fn hdr_note_route(comp: &mut Comp, route: i32, hs: &HdrScene) {
    let tm = route != 0 && !color::output();
    let key = (route, tm, if route == 1 { hs.why } else { None });
    let was = comp.scene_state.hdr_route_said.map(|k| k.0);
    if comp.scene_state.hdr_route_said == Some(key) {
        return;
    }
    comp.scene_state.hdr_route_said = Some(key);
    let name = hs.who.map(|s| comp.describe(s)).unwrap_or_else(|| "the HDR game".into());
    match route {
        1 => {
            if tm {
                slog!("color", "tone-mapped picture for {}: {} - the whole scene is composed and tone-mapped to SDR (HDR peak {:.0} nits rolled off to SDR white, screen effects applied after it) on the game's display layer, untagged",
                      name, hs.why.unwrap_or("?"), hs.hf.peak_nits);
            } else {
                slog!("color", "HDR picture for {}: {} - the whole scene is composed into one 10-bit PQ BT.2020 picture (SDR content at {:.0} nits, screen effects applied in 10-bit) on the game's display layer, tagged BT2020_PQ",
                      name, hs.why.unwrap_or("?"), color::sdr_white());
            }
        }
        2 => {
            if tm {
                slog!("color", "HDR with frame generation for {}, HDR output switched off: the scene is tone-mapped to SDR and presented through an SDR screen swapchain", name);
            } else {
                slog!("color", "HDR with frame generation for {}: the scene is composed into PQ and presented through the screen swapchain (HDR10 where the surface offers it, else tone-mapped to SDR)", name);
            }
        }
        3 => {
            if tm {
                slog!("color", "HDR output is switched off, but {}'s HDR frames cannot be imported by the compositor, so nothing can tone-map them: they stay HDR on its own display layer", name);
            }
        }
        _ => {
            if was == Some(1) || was == Some(2) {
                slog!("color", "{} is back on its own display layer (no composition needed)", name);
            }
        }
    }
}

fn hdr_note_precedence(comp: &mut Comp, who: Option<Sid>, fx_on: bool, framegen: bool) {
    let fx_skip = who.is_some() && fx_on;
    let fg_skip = who.is_some() && framegen;
    let name = who.map(|s| comp.describe(s)).unwrap_or_else(|| "the game".into());
    if comp.scene_state.fx_skip_said != Some(fx_skip) {
        if fx_skip {
            slog!("color", "screen effects are NOT applied to {}: its HDR frames cannot be imported by the compositor, so only its own display layer can show them (as they are)", name);
        } else if comp.scene_state.fx_skip_said == Some(true) {
            slog!("color", "screen effects apply to the scene again (no HDR game on its layer, or effects off)");
        }
        comp.scene_state.fx_skip_said = Some(fx_skip);
    }
    if comp.scene_state.fg_skip_said != Some(fg_skip) {
        if fg_skip {
            slog!("color", "frame generation is NOT applied to {}: its HDR frames cannot be imported by the compositor, so only its own display layer can show them (as they are)", name);
        } else if comp.scene_state.fg_skip_said == Some(true) {
            slog!("color", "frame generation applies again (no HDR game on its layer, or frame generation off)");
        }
        comp.scene_state.fg_skip_said = Some(fg_skip);
    }
}

fn hdr_count_copied(comp: &Comp, dl: &[Draw], reason: &str) {
    for d in dl {
        if is_hdr_surface(comp, d.sid) {
            color::frame_copied(&comp.describe(d.sid), reason);
        }
    }
}

pub fn pace_without_output(comp: &mut Comp) {
    let order = comp.surf_order.clone();
    for sid in order {
        let (frames, fb) = match comp.surfaces.get_mut(&sid) {
            Some(s) => (std::mem::take(&mut s.frames), std::mem::take(&mut s.feedback)),
            None => continue,
        };
        surface::fire_frames(frames);
        for f in fb {
            f.discard(comp);
        }
    }
    comp.flush();
}

pub fn on_frame_timer(comp: &mut Comp) {
    pace_without_output(comp);
    if comp.present.has_window() {
        comp.schedule_render();
    } else {
        comp.reactor.set_timer_in(Tmr::PaceNoOutput, 16);
    }
}

/// Vsync with nothing new: Classic did nothing; the timing barriers still advance (timing.rs).
pub fn idle_vsync(_comp: &mut Comp) {}

/// Zero-copy at commit (BANNER_WLRS_COMMIT_LATCH): the game's surface that the last scene put on its own
/// layer goes up right away with its new buffer instead of waiting for the next tick. Frame callbacks
/// and the rest of the scene still follow the tick.
///
/// A game that makes more frames than the screen shows sends only the newest of each refresh (latch.rs).
pub fn commit_latch(comp: &mut Comp, sid: Sid) {
    let Some(key) = latch_buffer(comp, sid) else { return };
    let mut id = comp.last_vsync.vsync_id;
    if cfg::switches().newest_frame {
        if !comp.latch.on_commit(sid) {
            return;
        }
        if comp.latch.fast() {
            id = comp.latch.target_id(bwl_common::time::now_ns() as i64);
        }
    }
    latch_now(comp, sid, key, id);
}

/// The deadline of a fast game's refresh: its newest frame goes up.
pub fn latch_due(comp: &mut Comp) {
    let Some(sid) = comp.scene_state.zc_surface else { return };
    let Some(key) = latch_buffer(comp, sid) else { return };
    if ahb::on_layer(comp, key) {
        comp.latch.nothing_new();
        return;
    }
    if !comp.latch.said {
        comp.latch.said = true;
        let name = comp.describe(sid);
        slog!("layer", "{} makes more frames than the screen shows: the newest of each refresh goes up, the others go straight back to it", name);
    }
    let id = comp.latch.target_id(bwl_common::time::now_ns() as i64);
    latch_now(comp, sid, key, id);
}

/// The buffer of `sid` when it may go straight to the game layer.
fn latch_buffer(comp: &mut Comp, sid: Sid) -> Option<surface::BufKey> {
    if !cfg::switches().commit_latch || !comp.zero_copy || comp.scene_state.zc_surface != Some(sid) {
        return None;
    }
    let key = comp.surfaces.get(&sid).and_then(|s| s.dmabuf)?;
    if !ahb::has_ahb(comp, key) || comp.present.fx_active() || comp.present.fg_active() {
        return None;
    }
    Some(key)
}

fn latch_now(comp: &mut Comp, sid: Sid, key: surface::BufKey, vsync_id: i64) {
    let (w, h) = (comp.scene_w, comp.scene_h);
    if ahb::present(comp, key, Some(sid), w, h, vsync_id) == 0 {
        if let Some(s) = comp.surfaces.get_mut(&sid) {
            s.dmabuf_shown = true;
            s.drawn = true;
        }
        comp.stats.commit_latched();
        comp.flush();
    }
}

/// The copy path. With frame generation, a scene showing the same picture as the last one frame
/// generation took (no new buffer, same draws: a commit without a buffer) presents nothing and returns
/// None: the interpolated and real frames queued for the coming refreshes are the picture
/// (present::fg::FgSourceGate). `*gated` = frame generation decided about this scene.
#[allow(clippy::too_many_arguments)]
fn render_copy(comp: &mut Comp, framegen: bool, gated: &mut bool, route: i32, w: i32, h: i32, dl: &[Draw], hf: Option<&HdrFrame>) -> Option<RenderResult> {
    if !framegen {
        return Some(comp.present.render(w, h, dl, hf));
    }
    *gated = true;
    let key = fg_scene_key(comp.content_serial, w, h, route, dl);
    if !comp.fg_gate.admit(key) {
        return None;
    }
    let r = comp.present.render(w, h, dl, hf);
    if r.presented {
        comp.fg_gate.taken(key);
    } else {
        comp.fg_gate.reset();
    }
    Some(r)
}

pub fn render_scene(comp: &mut Comp) {
    let t_scene = bwl_common::time::now_ns() as i64;
    let mut copy = false;
    surface::retire_frames(comp, false);
    comp.present.begin_scene();
    let layer_frames_before = comp.present.layer_frames_peek();
    comp.dirty = false;
    comp.scene_state.hdr_unimported = None;
    for s in comp.surfaces.values_mut() {
        s.drawn = false;
    }
    let (w, h) = scene_size(comp);
    if comp.desktop.and_then(|d| comp.surfaces.get(&d)).map(|d| d.has_content).unwrap_or(false) {
        comp.desktop_w = w;
        comp.desktop_h = h;
    }
    if w != comp.scene_w || h != comp.scene_h {
        if comp.desktop.is_some() {
            slog!("desktop", "size {}x{}", w, h);
        } else {
            slog!("desktop", "no desktop: showing {}x{} (largest window)", w, h);
        }
        comp.scene_w = w;
        comp.scene_h = h;
    }
    let mut dl: Vec<Draw> = Vec::new();
    let hide_shell = cfg::HIDE_SHELL.load(Relaxed);
    if let Some(d) = comp.desktop {
        if !hide_shell {
            add_tree(comp, &mut dl, d, 0, 0, 0);
        }
    }
    xdg::place_popups(comp);
    let tops = comp.toplevels.clone();
    for sid in tops {
        let Some(s) = comp.surfaces.get(&sid) else { continue };
        if comp.desktop.is_some() && !s.placed {
            continue;
        }
        if hide_shell && comp.client_name(&s.client) == "explorer.exe" {
            continue;
        }
        let (x, y) = if s.placed { (s.x, s.y) } else { (0, 0) };
        add_tree(comp, &mut dl, sid, x, y, 0);
    }
    occlusion_skip(comp, &mut dl);

    let mut rendered = false;
    let mut held = false;
    let mut gated = false;
    let mut presents = 1u32;
    let mut fx_on = comp.present.fx_active();
    let mut framegen = comp.present.fg_active();
    let (mut hdr_route, hs) = hdr_plan(comp, &dl, w, h, fx_on, framegen);
    let mut hdr_copy: Option<&'static str> = None;
    if color::hdr_open() {
        hdr_note_route(comp, hdr_route, &hs);
        hdr_note_precedence(comp, if hdr_route == 3 { hs.who } else { None }, fx_on, framegen);
    }
    if hdr_route == 3 {
        fx_on = false;
        framegen = false;
    }
    let zc_was = comp.scene_state.zc_surface.take();
    let mut waits: Option<Sid> = None;
    if hdr_route == 1 {
        comp.present.apply_window_request();
        comp.present.layer_hide_overlay();
        if comp.present.layer_present_hdr_scene(&dl, &hs.hf, w, h, hs.color.as_deref()) == 0 {
            osc::note_frame(false);
            rendered = comp.present.base_black(w, h);
            if comp.scene_state.hdr_fell_back {
                comp.scene_state.hdr_fell_back = false;
                slog!("color", "the composed picture is on the game's display layer again");
            }
        } else {
            hdr_route = 2;
            if !comp.scene_state.hdr_fell_back {
                comp.scene_state.hdr_fell_back = true;
                slog!("color", "the composed picture could not go on the game's display layer (no layer, or the 10-bit pass failed): it goes through the screen swapchain instead until that changes");
            }
        }
    }
    if hdr_route == 2 {
        comp.present.layer_hide();
        let r = match render_copy(comp, framegen, &mut gated, 2, w, h, &dl, Some(&hs.hf)) {
            Some(r) => r,
            None => {
                held = true;
                RenderResult { presented: false, hdr_how: 0, presents: 0 }
            }
        };
        rendered = r.presented;
        presents = r.presents.max(1);
        copy = true;
        if rendered && r.hdr_how == 1 {
            color::frame_shown(hs.color.as_deref(), HdrPath::Swapchain, 0);
        } else if rendered && r.hdr_how == 2 {
            color::frame_shown(hs.color.as_deref(), HdrPath::Tonemapped, 0);
        } else if rendered {
            hdr_copy = Some("the HDR composition pass is unavailable on this driver");
        }
    }
    let route = hdr_route;
    if hdr_route == 0 || hdr_route == 3 {
        let osc_pass = osc::forced();
        let mut li = if comp.zero_copy && !framegen && !osc_pass { layer_candidate(comp, &dl, w, h) } else { None };
        let mut over = li.map(|i| dl.len() - 1 - i).unwrap_or(0);
        let fx_blocks = li.is_some() && fx_on && over > 0;
        if fx_blocks {
            li = None;
            over = 0;
        }
        let ov_blocks = li.is_some() && over > 0 && !fx_blocks && !comp.present.layer_overlay_affordable();
        if ov_blocks {
            li = None;
            over = 0;
        }
        let blocked = if framegen { 1 } else if osc_pass { 4 } else if fx_blocks { 2 } else if ov_blocks { 3 } else { 0 };
        if comp.zero_copy && blocked != comp.zero_copy_paused {
            comp.zero_copy_paused = blocked;
            match blocked {
                1 => slog!("framegen", "zero-copy paused: frame generation needs the compositor pass"),
                2 => slog!("effects", "zero-copy paused: a window above the game needs the compositor pass for the whole scene"),
                4 => slog!("controls", "zero-copy paused: the on-screen controls are drawn into the game's picture (Controls in the game's picture: Always)"),
                3 => slog!("layer", "zero-copy paused: a window above the game would need a second display layer, which this display cannot compose in hardware - whole scene on the copy path"),
                _ => slog!("effects", "zero-copy resumed: the game is back on its own display layer"),
            }
        }
        let mut ls = li.map(|i| dl[i].sid);
        if li.is_none() {
            ls = ahb_layer_only_candidate(comp, w, h);
        }
        if li.is_none() && ls.is_none() {
            ls = hdr_unimported_fullscreen(comp, dl.len(), w, h);
        }
        if ls.is_some() && (fx_on || framegen) && li.is_none() && !comp.zero_copy_fx_skip_said {
            comp.zero_copy_fx_skip_said = true;
            slog!(if framegen { "framegen" } else { "effects" }, "the game's frames cannot be imported by the compositor: shown zero-copy, {} skipped",
                  if framegen { "frame generation" } else { "effects" });
        }
        if li.is_some() || ls.is_some() {
            comp.present.apply_window_request();
            let mut r = -1;
            let ls_key = ls.and_then(|s| comp.surfaces.get(&s)).and_then(|s| s.dmabuf);
            if !(fx_on && li.is_some()) {
                if let Some(k) = ls_key.filter(|k| ahb::has_ahb(comp, *k)) {
                    // A fast game's newest frame waits for the deadline of this refresh (latch_due); the
                    // frame before it stays on the layer until then.
                    if zc_was == ls && comp.reactor.armed(Tmr::Latch) && !ahb::on_layer(comp, k) && !fx_on && !framegen {
                        waits = ls;
                        r = 0;
                    } else {
                        let id = comp.last_vsync.vsync_id;
                        r = ahb::present(comp, k, ls, w, h, id);
                    }
                    if r == 0 {
                        comp.scene_state.zc_surface = ls;
                    }
                }
            }
            if r != 0 {
                if let Some(i) = li {
                    r = if fx_on {
                        comp.present.layer_present_pass(&dl[i..i + 1], w, h)
                    } else {
                        let c = ls.and_then(|s| color::color_of(comp, s));
                        comp.present.layer_present_blit(dl[i].img, w, h, c.as_deref())
                    };
                    if r == 0 {
                        move_feedback_to_tx(comp, ls);
                    }
                }
            }
            if r == 0 {
                if let Some(s) = ls.and_then(|s| comp.surfaces.get_mut(&s)) {
                    s.drawn = true;
                }
                let inf = comp.present.layer_in_flight();
                if inf > comp.perf.layer_in_flight_max {
                    comp.perf.layer_in_flight_max = inf;
                }
                let mut ov = 0;
                if let (1, Some(i)) = (over, li) {
                    if let Some(geo) = comp.present.map_draw(&dl[i + 1]) {
                        ov = if comp.present.layer_present_overlay(dl[i + 1].img, geo, dl[i + 1].blend) == 0 { 1 } else { -1 };
                    }
                }
                osc::note_frame(false);
                if ov <= 0 {
                    comp.present.layer_hide_overlay();
                }
                if ov < 0 {
                    comp.present.layer_hide();
                    comp.scene_state.zc_surface = None;
                    rendered = comp.present.render(w, h, &dl, None).presented;
                    copy = true;
                    hdr_copy = Some("the overlay layer refused the window above it");
                } else {
                    rendered = comp.present.base_black(w, h);
                }
            } else {
                comp.scene_state.zc_surface = None;
                rendered = comp.present.render(w, h, &dl, None).presented;
                copy = true;
                hdr_copy = Some("its display layer was unavailable this frame");
            }
        } else {
            comp.present.layer_hide();
            match render_copy(comp, framegen, &mut gated, route, w, h, &dl, None) {
                Some(r) => {
                    rendered = r.presented;
                    presents = r.presents.max(1);
                }
                None => held = true,
            }
            copy = true;
            hdr_copy = Some(if ov_blocks { "a window is above it and this display cannot compose a second layer in hardware" }
                else if fx_blocks { "a window is above it and screen effects need the whole scene" }
                else if !comp.zero_copy { "zero-copy presentation is off" }
                else if framegen { "frame generation needs the compositor pass" }
                else { "it is not the one fullscreen window (only that one gets its own display layer)" });
        }
    }
    if !gated {
        comp.fg_gate.reset();
    }
    if let (Some(reason), true, true) = (hdr_copy, rendered, color::hdr_open()) {
        hdr_count_copied(comp, &dl, reason);
    }
    if held {
        // Nothing new to show: frame generation's presents of the last game frame are on their way. The
        // scene still counts as drawn for the clients that asked for a frame callback.
        comp.perf.fg_held += 1;
        comp.present.fg_debug_held();
        let order = comp.surf_order.clone();
        for sid in order {
            let frames = comp.surfaces.get_mut(&sid).map(|s| std::mem::take(&mut s.frames)).unwrap_or_default();
            surface::fire_frames(frames);
        }
        surface::retire_frames(comp, false);
    } else if rendered {
        let t = bwl_common::time::now_ns() as i64;
        comp.stat_frames += 1;
        comp.pi.note(t);
        comp.stats.scene_presented(t, copy || comp.present.layer_frames_peek() != layer_frames_before, presents);
        // Copy-path frames and layer copies are both ring frames: what they read stays held until the
        // newest of them retires (in-order queue).
        let seq = comp.present.last_frame_seq();
        if seq != 0 {
            surface::frame_register(comp, seq, t);
        }
        let order = comp.surf_order.clone();
        for sid in order {
            if waits == Some(sid) {
                continue; // not on screen yet: its answers go with its transaction, or it is replaced
            }
            let (drawn, fb) = match comp.surfaces.get_mut(&sid) {
                Some(s) => {
                    if s.drawn {
                        s.dmabuf_shown = true;
                    }
                    (s.drawn, std::mem::take(&mut s.feedback))
                }
                None => continue,
            };
            for f in fb {
                if drawn && seq == 0 {
                    f.presented(comp, t, if copy { 2 | 8 } else { 1 | 8 });
                } else if !drawn {
                    f.discard(comp);
                }
            }
        }
        let order = comp.surf_order.clone();
        for sid in order {
            let frames = comp.surfaces.get_mut(&sid).map(|s| std::mem::take(&mut s.frames)).unwrap_or_default();
            surface::fire_frames(frames);
        }
        surface::retire_frames(comp, false);
    } else {
        pace_without_output(comp);
        comp.reactor.set_timer_in(Tmr::PaceNoOutput, 16);
    }
    comp.flush();
    if rendered && copy {
        comp.perf.copy_scenes += 1;
    }
    comp.perf.scenes += 1;
    let ns = bwl_common::time::now_ns() as i64 - t_scene;
    comp.perf.scene_ns += ns;
    if ns > comp.perf.scene_max_ns {
        comp.perf.scene_max_ns = ns;
    }
    comp.stats.scene_cpu(ns);
}

/// A layer frame (pool copy / pass) is on screen when its transaction's present fence signals.
fn move_feedback_to_tx(comp: &mut Comp, sid: Option<Sid>) {
    if !cfg::switches().real_present_time {
        return;
    }
    let (Some(seq), Some(sid)) = (comp.present.last_tx_seq(), sid) else { return };
    if let Some(s) = comp.surfaces.get_mut(&sid) {
        let fb: Vec<_> = std::mem::take(&mut s.feedback);
        comp.bufs.tx_feedback.entry(seq).or_insert_with(|| (bwl_common::time::now_ns() as i64, Vec::new())).1.extend(fb);
    }
}

