//! xdg-shell: xdg_wm_base (v3 behaviour, offered at v6 with BANNER_WLRS_XDG_V6), positioner, xdg_surface,
//! toplevel, popup, and the window stack. Classic compositor.c:756-871, 1814-2186.

use std::sync::Mutex;

use wayland_protocols::xdg::shell::server::{
    xdg_popup::{self, XdgPopup}, xdg_positioner::{self, XdgPositioner}, xdg_surface::{self, XdgSurface},
    xdg_toplevel::{self, XdgToplevel}, xdg_wm_base::{self, XdgWmBase},
};
use wayland_server::backend::ClientId;
use wayland_server::{Client, DataInit, Dispatch, DisplayHandle, GlobalDispatch, New, Resource, WEnum};

use super::surface::{Role, Sid, SurfRef};
use super::Comp;
use crate::cfg;
use crate::slog;

pub fn init_globals(dh: &DisplayHandle) {
    let v = if cfg::switches().xdg_v6 { 6 } else { 3 };
    dh.create_global::<Comp, XdgWmBase, ()>(v, ());
}

#[derive(Default, Clone, Copy)]
pub struct Positioner {
    w: i32,
    h: i32,
    anchor_rect: [i32; 4],
    anchor: u32,
    gravity: u32,
    adjust: u32,
    offset: [i32; 2],
}

// ------------------------------------------------------------------ stack helpers

fn popup_descends_from(comp: &Comp, mut s: Sid, ancestor: Sid) -> bool {
    for _ in 0..16 {
        let Some(sf) = comp.surfaces.get(&s) else { return false };
        if sf.role != Role::Popup {
            return false;
        }
        if sf.popup_parent == Some(ancestor) {
            return true;
        }
        match sf.popup_parent {
            Some(p) => s = p,
            None => return false,
        }
    }
    false
}

pub fn restack_popups(comp: &mut Comp) {
    let popups: Vec<Sid> = comp.toplevels.iter().copied()
        .filter(|s| comp.surfaces.get(s).map(|x| x.role == Role::Popup).unwrap_or(false)).collect();
    comp.toplevels.retain(|s| !popups.contains(s));
    for p in &popups {
        if let Some(s) = comp.surfaces.get_mut(p) {
            s.popup_restacked = false;
        }
    }
    for p in popups {
        let parent = comp.surfaces.get(&p).and_then(|s| s.popup_parent);
        let mut at = comp.toplevels.len();
        if let Some(par) = parent {
            let ok = comp.surfaces.get(&par).map(|ps| ps.mapped && (ps.role != Role::Popup || ps.popup_restacked)).unwrap_or(false);
            if ok {
                if let Some(pos) = comp.toplevels.iter().position(|x| *x == par) {
                    let mut after = pos;
                    while after + 1 < comp.toplevels.len() {
                        let n = comp.toplevels[after + 1];
                        let is_popup = comp.surfaces.get(&n).map(|x| x.role == Role::Popup).unwrap_or(false);
                        if !is_popup || !popup_descends_from(comp, n, par) {
                            break;
                        }
                        after += 1;
                    }
                    at = after + 1;
                }
            }
        }
        comp.toplevels.insert(at.min(comp.toplevels.len()), p);
        if let Some(s) = comp.surfaces.get_mut(&p) {
            s.popup_restacked = true;
        }
    }
}

fn geometry_origin(comp: &Comp, s: Option<Sid>) -> (i32, i32) {
    let Some(s) = s.and_then(|s| comp.surfaces.get(&s)) else { return (0, 0) };
    let (mut x, mut y) = if s.placed { (s.x, s.y) } else { (0, 0) };
    if s.geom_set {
        x += s.geom[0];
        y += s.geom[1];
    }
    (x, y)
}

pub fn place_popups(comp: &mut Comp) {
    let list = comp.toplevels.clone();
    for sid in list {
        let Some(s) = comp.surfaces.get(&sid) else { continue };
        if s.role != Role::Popup {
            continue;
        }
        let (px, py) = geometry_origin(comp, s.popup_parent);
        let Some(s) = comp.surfaces.get_mut(&sid) else { continue };
        s.x = px + s.popup_rel[0] - if s.geom_set { s.geom[0] } else { 0 };
        s.y = py + s.popup_rel[1] - if s.geom_set { s.geom[1] } else { 0 };
        s.placed = true;
    }
}

pub fn toplevel_by_hwnd(comp: &Comp, hwnd: u32) -> Option<Sid> {
    comp.toplevels.iter().copied().find(|s| comp.surfaces.get(s).map(|x| x.hwnd == hwnd).unwrap_or(false))
}

pub fn apply_zorder(comp: &mut Comp) {
    let z = comp.zorder.clone();
    for hwnd in z.iter().rev() {
        if let Some(s) = toplevel_by_hwnd(comp, *hwnd) {
            comp.toplevels.retain(|x| *x != s);
            comp.toplevels.push(s);
        }
    }
    restack_popups(comp);
}

pub fn map_toplevel(comp: &mut Comp, sid: Sid) {
    let Some(s) = comp.surfaces.get_mut(&sid) else { return };
    if s.mapped {
        return;
    }
    s.mapped = true;
    let (w, h) = s.size();
    let (x, y, placed) = (s.x, s.y, s.placed);
    let name = comp.describe(sid);
    slog!("window", "opened {} {}x{} at {},{}{}", name, w, h, x, y, if placed { "" } else { " (no desktop position yet)" });
    comp.toplevels.push(sid);
    apply_zorder(comp);
    super::seat::focus_new_window(comp, sid);
}

fn map_popup(comp: &mut Comp, sid: Sid) {
    let Some(s) = comp.surfaces.get_mut(&sid) else { return };
    if s.mapped {
        return;
    }
    s.mapped = true;
    comp.toplevels.push(sid);
    restack_popups(comp);
    place_popups(comp);
    if slog::budget() {
        let Some(s) = comp.surfaces.get(&sid) else { return };
        let (w, h) = s.size();
        let (x, y) = (s.x, s.y);
        let name = comp.describe(s.popup_parent.unwrap_or(sid));
        slog!("window", "popup of {} opened {}x{} at {},{}", name, w, h, x, y);
    }
}

pub fn unmap_toplevel(comp: &mut Comp, sid: Sid) {
    let Some(s) = comp.surfaces.get_mut(&sid) else { return };
    if !s.mapped {
        return;
    }
    s.mapped = false;
    let role = s.role;
    if role != Role::Popup {
        let name = comp.describe(sid);
        slog!("window", "closed {}", name);
    }
    comp.toplevels.retain(|x| *x != sid);
    if comp.seat.ime_click == Some(sid) {
        comp.seat.ime_click = None;
    }
    super::text_input::refocus(comp);
    super::seat::focus_topmost_if_unfocused(comp, "a window closed");
}

// ------------------------------------------------------------------ configure

fn send_toplevel_configure(comp: &mut Comp, sid: Sid) {
    let serial = comp.next_serial();
    let Some(s) = comp.surfaces.get(&sid) else { return };
    let (Some(tl), Some(xs)) = (s.xdg_toplevel.clone(), s.xdg_surface.clone()) else { return };
    let mut states = Vec::new();
    states.extend_from_slice(&(xdg_toplevel::State::Activated as u32).to_ne_bytes());
    if s.fullscreen {
        states.extend_from_slice(&(xdg_toplevel::State::Fullscreen as u32).to_ne_bytes());
    }
    tl.configure(0, 0, states);
    xs.configure(serial);
}

fn edge_h(v: u32) -> i32 {
    match v {
        3 | 5 | 6 => -1, // LEFT, TOP_LEFT, BOTTOM_LEFT
        4 | 7 | 8 => 1,  // RIGHT, TOP_RIGHT, BOTTOM_RIGHT
        _ => 0,
    }
}
fn edge_v(v: u32) -> i32 {
    match v {
        1 | 5 | 7 => -1, // TOP, TOP_LEFT, TOP_RIGHT
        2 | 6 | 8 => 1,  // BOTTOM, BOTTOM_LEFT, BOTTOM_RIGHT
        _ => 0,
    }
}

fn place_axis(rect_pos: i32, rect_len: i32, anchor: i32, gravity: i32, len: i32, offset: i32) -> i32 {
    let a = rect_pos + if anchor < 0 { 0 } else if anchor > 0 { rect_len } else { rect_len / 2 };
    let pos = if gravity < 0 { a - len } else if gravity > 0 { a } else { a - len / 2 };
    pos + offset
}

#[allow(clippy::too_many_arguments)]
fn constrain_axis(mut pos: i32, origin: i32, bound: i32, len: i32, rect_pos: i32, rect_len: i32, anchor: i32,
                  gravity: i32, offset: i32, can_flip: bool, can_slide: bool) -> i32 {
    if bound <= 0 {
        return pos;
    }
    let out = origin + pos < 0 || origin + pos + len > bound;
    if out && can_flip && (anchor != 0 || gravity != 0) {
        let f = place_axis(rect_pos, rect_len, -anchor, -gravity, len, -offset);
        if origin + f >= 0 && origin + f + len <= bound {
            return f;
        }
    }
    if out && can_slide {
        if origin + pos + len > bound {
            pos = bound - len - origin;
        }
        if origin + pos < 0 {
            pos = -origin;
        }
    }
    pos
}

fn positioner_place(comp: &Comp, p: &Positioner, parent: Option<Sid>) -> [i32; 4] {
    let w = if p.w > 0 { p.w } else { 1 };
    let h = if p.h > 0 { p.h } else { 1 };
    let ar = p.anchor_rect;
    let (ah, av, gh, gv) = (edge_h(p.anchor), edge_v(p.anchor), edge_h(p.gravity), edge_v(p.gravity));
    let x = place_axis(ar[0], ar[2], ah, gh, w, p.offset[0]);
    let y = place_axis(ar[1], ar[3], av, gv, h, p.offset[1]);
    let (ox, oy) = geometry_origin(comp, parent);
    let x = constrain_axis(x, ox, comp.scene_w, w, ar[0], ar[2], ah, gh, p.offset[0], p.adjust & 4 != 0, p.adjust & 1 != 0);
    let y = constrain_axis(y, oy, comp.scene_h, h, ar[1], ar[3], av, gv, p.offset[1], p.adjust & 8 != 0, p.adjust & 2 != 0);
    [x, y, w, h]
}

fn send_popup_configure(comp: &mut Comp, sid: Sid, g: [i32; 4]) -> u32 {
    let serial = comp.next_serial();
    if let Some(s) = comp.surfaces.get(&sid) {
        if let Some(p) = &s.xdg_popup {
            p.configure(g[0], g[1], g[2], g[3]);
        }
        if let Some(xs) = &s.xdg_surface {
            xs.configure(serial);
        }
    }
    serial
}

fn popup_dismiss(comp: &mut Comp, sid: Sid) {
    let Some(s) = comp.surfaces.get_mut(&sid) else { return };
    if s.xdg_popup.is_none() || s.popup_dismissed {
        return;
    }
    s.popup_dismissed = true;
    popups_parent_gone(comp, sid);
    if let Some(p) = comp.surfaces.get(&sid).and_then(|s| s.xdg_popup.clone()) {
        p.popup_done();
    }
    unmap_toplevel(comp, sid);
    if let Some(s) = comp.surfaces.get_mut(&sid) {
        s.popup_parent = None;
    }
    comp.schedule_render();
}

pub fn popups_parent_gone(comp: &mut Comp, parent: Sid) {
    let list: Vec<Sid> = comp.surf_order.iter().copied()
        .filter(|s| comp.surfaces.get(s).map(|x| x.role == Role::Popup && x.popup_parent == Some(parent)).unwrap_or(false))
        .collect();
    for s in list {
        let has = comp.surfaces.get(&s).map(|x| x.xdg_popup.is_some()).unwrap_or(false);
        if has {
            popup_dismiss(comp, s);
        }
        if let Some(x) = comp.surfaces.get_mut(&s) {
            x.popup_parent = None;
        }
    }
}

pub fn popup_commit(comp: &mut Comp, sid: Sid) {
    let Some(s) = comp.surfaces.get_mut(&sid) else { return };
    if s.popup_has_next && (s.acked_serial.wrapping_sub(s.popup_next_serial) as i32) >= 0 {
        s.popup_rel = s.popup_next;
        s.popup_has_next = false;
        place_popups(comp);
    }
    let Some(s) = comp.surfaces.get(&sid) else { return };
    if s.has_content && !s.popup_dismissed {
        map_popup(comp, sid);
    } else {
        unmap_toplevel(comp, sid);
    }
}

// ------------------------------------------------------------------ dispatch

impl GlobalDispatch<XdgWmBase, ()> for Comp {
    fn bind(_: &mut Comp, _: &DisplayHandle, _: &Client, r: New<XdgWmBase>, _: &(), di: &mut DataInit<'_, Comp>) {
        di.init(r, ());
    }
}

impl Dispatch<XdgWmBase, ()> for Comp {
    fn request(comp: &mut Comp, _: &Client, _: &XdgWmBase, req: xdg_wm_base::Request, _: &(), _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        match req {
            xdg_wm_base::Request::CreatePositioner { id } => {
                di.init(id, Mutex::new(Positioner::default()));
            }
            xdg_wm_base::Request::GetXdgSurface { id, surface } => {
                let sid = surface.data::<SurfRef>().map(|d| d.0).unwrap_or(0);
                let xs = di.init(id, SurfRef(sid));
                if let Some(s) = comp.surfaces.get_mut(&sid) {
                    s.xdg_surface = Some(xs);
                }
            }
            _ => {}
        }
    }
}

impl Dispatch<XdgPositioner, Mutex<Positioner>> for Comp {
    fn request(_: &mut Comp, _: &Client, r: &XdgPositioner, req: xdg_positioner::Request, data: &Mutex<Positioner>, _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {
        let Ok(mut p) = data.lock() else { return };
        let bad = |r: &XdgPositioner, msg: String| r.post_error(xdg_positioner::Error::InvalidInput, msg);
        match req {
            xdg_positioner::Request::SetSize { width, height } => {
                if width <= 0 || height <= 0 {
                    bad(r, format!("size {width}x{height} is not positive"));
                    return;
                }
                p.w = width;
                p.h = height;
            }
            xdg_positioner::Request::SetAnchorRect { x, y, width, height } => {
                if width < 0 || height < 0 {
                    bad(r, format!("anchor rect {width}x{height} is negative"));
                    return;
                }
                p.anchor_rect = [x, y, width, height];
            }
            xdg_positioner::Request::SetAnchor { anchor } => match anchor {
                WEnum::Value(a) => p.anchor = a as u32,
                WEnum::Unknown(v) => bad(r, format!("bad anchor {v}")),
            },
            xdg_positioner::Request::SetGravity { gravity } => match gravity {
                WEnum::Value(g) => p.gravity = g as u32,
                WEnum::Unknown(v) => bad(r, format!("bad gravity {v}")),
            },
            xdg_positioner::Request::SetConstraintAdjustment { constraint_adjustment } => {
                p.adjust = match constraint_adjustment {
                    WEnum::Value(v) => v.bits(),
                    WEnum::Unknown(v) => v,
                };
            }
            xdg_positioner::Request::SetOffset { x, y } => p.offset = [x, y],
            _ => {}
        }
    }
}

impl Dispatch<XdgSurface, SurfRef> for Comp {
    fn request(comp: &mut Comp, _: &Client, r: &XdgSurface, req: xdg_surface::Request, data: &SurfRef, _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        let sid = data.0;
        let live = comp.surfaces.get(&sid).map(|s| s.xdg_surface.as_ref() == Some(r)).unwrap_or(false);
        match req {
            xdg_surface::Request::GetToplevel { id } => {
                let tl = di.init(id, SurfRef(if live { sid } else { 0 }));
                if !live {
                    return;
                }
                if let Some(s) = comp.surfaces.get_mut(&sid) {
                    s.role = Role::Toplevel;
                    s.xdg_toplevel = Some(tl);
                }
                send_toplevel_configure(comp, sid);
            }
            xdg_surface::Request::GetPopup { id, parent, positioner } => {
                let pr = di.init(id, SurfRef(if live { sid } else { 0 }));
                if !live {
                    return;
                }
                let parent_sid = parent.as_ref().and_then(|p| p.data::<SurfRef>()).map(|d| d.0).filter(|p| *p != sid && comp.surfaces.contains_key(p));
                unmap_toplevel(comp, sid);
                let pos = positioner.data::<Mutex<Positioner>>().and_then(|m| m.lock().ok().map(|g| *g)).unwrap_or_default();
                if let Some(s) = comp.surfaces.get_mut(&sid) {
                    s.role = Role::Popup;
                    s.xdg_popup = Some(pr);
                    s.popup_parent = parent_sid;
                    s.popup_dismissed = false;
                    s.popup_has_next = false;
                    s.placed = false;
                }
                let g = positioner_place(comp, &pos, parent_sid);
                if let Some(s) = comp.surfaces.get_mut(&sid) {
                    s.popup_rel = g;
                }
                send_popup_configure(comp, sid, g);
            }
            xdg_surface::Request::SetWindowGeometry { x, y, width, height } => {
                if !live || width <= 0 || height <= 0 {
                    return;
                }
                if let Some(s) = comp.surfaces.get_mut(&sid) {
                    s.pending_geom = [x, y, width, height];
                    s.pending_geom_set = true;
                }
            }
            xdg_surface::Request::AckConfigure { serial } => {
                if let Some(s) = comp.surfaces.get_mut(&sid) {
                    if live {
                        s.acked_serial = serial;
                    }
                }
            }
            _ => {}
        }
    }

    fn destroyed(comp: &mut Comp, _c: ClientId, r: &XdgSurface, data: &SurfRef) {
        let sid = data.0;
        let live = comp.surfaces.get(&sid).map(|s| s.xdg_surface.as_ref() == Some(r)).unwrap_or(false);
        if !live {
            return;
        }
        if let Some(s) = comp.surfaces.get_mut(&sid) {
            s.xdg_surface = None;
            s.geom_set = false;
            s.pending_geom_set = false;
        }
        popups_parent_gone(comp, sid);
    }
}

impl Dispatch<XdgToplevel, SurfRef> for Comp {
    fn request(comp: &mut Comp, _: &Client, r: &XdgToplevel, req: xdg_toplevel::Request, data: &SurfRef, _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {
        let sid = data.0;
        let live = comp.surfaces.get(&sid).map(|s| s.xdg_toplevel.as_ref() == Some(r)).unwrap_or(false);
        if !live {
            return;
        }
        match req {
            xdg_toplevel::Request::SetTitle { title } => {
                if let Some(s) = comp.surfaces.get_mut(&sid) {
                    s.title = Some(title);
                }
            }
            xdg_toplevel::Request::SetFullscreen { .. } => {
                let go = comp.surfaces.get_mut(&sid).map(|s| {
                    if s.xdg_surface.is_none() || s.fullscreen { false } else { s.fullscreen = true; true }
                }).unwrap_or(false);
                if go {
                    send_toplevel_configure(comp, sid);
                }
            }
            xdg_toplevel::Request::UnsetFullscreen => {
                let go = comp.surfaces.get_mut(&sid).map(|s| {
                    if s.xdg_surface.is_none() || !s.fullscreen { false } else { s.fullscreen = false; true }
                }).unwrap_or(false);
                if go {
                    send_toplevel_configure(comp, sid);
                }
            }
            _ => {}
        }
    }

    fn destroyed(comp: &mut Comp, _c: ClientId, r: &XdgToplevel, data: &SurfRef) {
        let sid = data.0;
        let live = comp.surfaces.get(&sid).map(|s| s.xdg_toplevel.as_ref() == Some(r)).unwrap_or(false);
        if !live {
            return;
        }
        if let Some(s) = comp.surfaces.get_mut(&sid) {
            s.xdg_toplevel = None;
        }
        unmap_toplevel(comp, sid);
        if let Some(s) = comp.surfaces.get_mut(&sid) {
            s.placed = false;
            s.hwnd = 0;
        }
        comp.schedule_render();
    }
}

impl Dispatch<XdgPopup, SurfRef> for Comp {
    fn request(comp: &mut Comp, _: &Client, r: &XdgPopup, req: xdg_popup::Request, data: &SurfRef, _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {
        let sid = data.0;
        let live = comp.surfaces.get(&sid).map(|s| s.xdg_popup.as_ref() == Some(r)).unwrap_or(false);
        if !live {
            return;
        }
        if let xdg_popup::Request::Reposition { positioner, token } = req {
            let Some(pos) = positioner.data::<Mutex<Positioner>>().and_then(|m| m.lock().ok().map(|g| *g)) else { return };
            let (dismissed, parent) = comp.surfaces.get(&sid).map(|s| (s.popup_dismissed, s.popup_parent)).unwrap_or((true, None));
            if dismissed {
                return;
            }
            let g = positioner_place(comp, &pos, parent);
            r.repositioned(token);
            if let Some(s) = comp.surfaces.get_mut(&sid) {
                s.popup_next = g;
            }
            let serial = send_popup_configure(comp, sid, g);
            if let Some(s) = comp.surfaces.get_mut(&sid) {
                s.popup_next_serial = serial;
                s.popup_has_next = true;
            }
        }
    }

    fn destroyed(comp: &mut Comp, _c: ClientId, r: &XdgPopup, data: &SurfRef) {
        let sid = data.0;
        let live = comp.surfaces.get(&sid).map(|s| s.xdg_popup.as_ref() == Some(r)).unwrap_or(false);
        if !live {
            return;
        }
        if let Some(s) = comp.surfaces.get_mut(&sid) {
            s.xdg_popup = None;
        }
        popups_parent_gone(comp, sid);
        unmap_toplevel(comp, sid);
        if let Some(s) = comp.surfaces.get_mut(&sid) {
            s.popup_parent = None;
            s.popup_has_next = false;
            s.placed = false;
        }
        comp.schedule_render();
    }
}
