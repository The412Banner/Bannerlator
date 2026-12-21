//! wl_seat (v9): pointer, keyboard, touch; the guest cursor snapshot for the app's overlay; WM-style
//! focus/activation; pointer constraints + relative pointer; input delivery. Classic compositor.c:536-640,
//! 3192-4310.

use std::sync::atomic::Ordering::Relaxed;
use std::sync::Mutex;

use wayland_protocols::wp::pointer_constraints::zv1::server::{
    zwp_confined_pointer_v1::{self, ZwpConfinedPointerV1}, zwp_locked_pointer_v1::{self, ZwpLockedPointerV1},
    zwp_pointer_constraints_v1::{self, Lifetime, ZwpPointerConstraintsV1},
};
use wayland_protocols::wp::relative_pointer::zv1::server::{
    zwp_relative_pointer_manager_v1::{self, ZwpRelativePointerManagerV1}, zwp_relative_pointer_v1::{self, ZwpRelativePointerV1},
};
use wayland_server::backend::ClientId;
use wayland_server::protocol::{
    wl_keyboard::{self, WlKeyboard}, wl_pointer::{self, WlPointer}, wl_seat::{self, WlSeat}, wl_surface::WlSurface,
    wl_touch::{self, WlTouch},
};
use wayland_server::{Client, DataInit, Dispatch, DisplayHandle, GlobalDispatch, New, Resource, WEnum};

use super::surface::{region_of, Region, Role, Sid, SurfRef};
use super::{Comp, BTN_LEFT, INPUT_SPACE_H, INPUT_SPACE_W};
use crate::cfg;
use crate::reactor::Tmr;
use crate::slog;

const MAX_PTRS: usize = 32;
const MAX_FINGERS: usize = 10;
pub const CURSOR_MAX_PX: usize = 128 * 128;
const FOCUS_MIN_W: i32 = 200;
const FOCUS_MIN_H: i32 = 150;
const FOCUS_TYPING_NS: i64 = 2_000_000_000;

pub struct SeatPtr {
    pub ptr: WlPointer,
    pub focus: Option<WlSurface>,
}
pub struct SeatKb {
    pub kb: WlKeyboard,
    pub focus: Option<WlSurface>,
}
pub struct SeatTouch {
    pub touch: WlTouch,
    pub focus: Option<WlSurface>,
}

#[derive(Clone, Copy, Default)]
struct Finger {
    id: i32,
    target: Option<Sid>,
    active: bool,
}

pub struct Constraint {
    pub id: u32,
    pub locked: Option<ZwpLockedPointerV1>,
    pub confined: Option<ZwpConfinedPointerV1>,
    pub pointer: Option<WlPointer>,
    pub surface: Option<Sid>,
    pub is_lock: bool,
    pub persistent: bool,
    pub active: bool,
    pub defunct: bool,
    pub region: Region,
    pub pending_region: Region,
    pub pending_region_set: bool,
    pub hint: Option<(f64, f64)>,
    pub pending_hint: Option<(f64, f64)>,
}

/// The guest's cursor image (the app polls it with nativeCursorSnapshot).
pub struct CursorShared {
    pub px: Vec<u32>,
    pub w: i32,
    pub h: i32,
    pub hx: i32,
    pub hy: i32,
    pub hidden: bool,
    pub serial: i32,
}
pub static CURSOR: Mutex<CursorShared> = Mutex::new(CursorShared { px: Vec::new(), w: 0, h: 0, hx: 0, hy: 0, hidden: true, serial: 0 });

/// nativeCursorSnapshot: [serial, hidden, w, h, hotspotX, hotspotY, ARGB pixels...]; 0 when out is too small.
pub fn cursor_snapshot(out: &mut [i32]) -> i32 {
    let Ok(c) = CURSOR.lock() else { return 0 };
    let n = if c.hidden { 0 } else { (c.w * c.h) as usize };
    let need = 6 + n;
    if out.len() < need {
        return 0;
    }
    out[0] = c.serial;
    out[1] = c.hidden as i32;
    out[2] = c.w;
    out[3] = c.h;
    out[4] = c.hx;
    out[5] = c.hy;
    for i in 0..n {
        out[6 + i] = c.px.get(i).copied().unwrap_or(0) as i32;
    }
    need as i32
}

#[derive(Default)]
pub struct SeatState {
    pub ptrs: Vec<SeatPtr>,
    pub kbs: Vec<SeatKb>,
    pub touches: Vec<SeatTouch>,
    fingers: [Finger; MAX_FINGERS],
    pointer_finger: Option<i32>,
    pointer_finger_xy: (f64, f64),
    pub grab: Option<Sid>,
    pub key_target: Option<Sid>,
    pub ime_click: Option<Sid>,
    pub cursor_surface: Option<Sid>,
    cursor_px_surface: Option<Sid>,
    pre_px: Vec<u32>,
    pre_wh: (i32, i32),
    pre_surface: Option<Sid>,
    pub hover_win: Option<WlSurface>,
    pub buttons: u32,
    desk_cursor: Option<(Option<WlSurface>, i32, i32)>,
    mod_keys_held: u32,
    mods_locked: u32,
    pub last_key_ns: i64,
    pub last_user_input_ns: i64,
    pub constraints: Vec<Constraint>,
    next_constraint: u32,
    pub active_constraint: Option<u32>,
    pub relative: Vec<(ZwpRelativePointerV1, Option<WlPointer>)>,
    pub ptr_x: f64,
    pub ptr_y: f64,
    raw: Option<(f64, f64)>,
    synthetic: bool,
    lock_notified: bool,
    auto_target: Option<Sid>,
    auto_tries: u32,
}

pub fn init_globals(dh: &DisplayHandle) {
    dh.create_global::<Comp, WlSeat, ()>(9, ());
    dh.create_global::<Comp, ZwpPointerConstraintsV1, ()>(1, ());
    dh.create_global::<Comp, ZwpRelativePointerManagerV1, ()>(1, ());
}

fn now_ms() -> u32 {
    (bwl_common::time::now_ns() / 1_000_000) as u32
}
fn now_ns() -> i64 {
    bwl_common::time::now_ns() as i64
}
fn res_client(r: &impl Resource) -> Option<ClientId> {
    r.client().map(|c| c.id())
}
fn sid_of(r: &WlSurface) -> Option<Sid> {
    r.data::<SurfRef>().map(|d| d.0)
}

// ------------------------------------------------------------------ cursor

pub fn cursor_publish_hidden(comp: &mut Comp, clear_px_surface: bool) {
    if clear_px_surface {
        comp.seat.cursor_px_surface = None;
    }
    if let Ok(mut c) = CURSOR.lock() {
        if !c.hidden {
            c.hidden = true;
            c.serial += 1;
        }
    }
}

fn copy_shm(shm: &super::shm::ShmBuf) -> Option<(Vec<u32>, i32, i32)> {
    let (w, h, stride) = (shm.width, shm.height, shm.stride);
    if w <= 0 || h <= 0 || (w as i64 * h as i64) > CURSOR_MAX_PX as i64 || (stride as i64) < w as i64 * 4 {
        return None;
    }
    shm.with_data(|d| {
        let mut px = Vec::with_capacity((w * h) as usize);
        for y in 0..h as usize {
            let row = &d[y * stride as usize..y * stride as usize + w as usize * 4];
            for c in row.chunks_exact(4) {
                px.push(u32::from_le_bytes([c[0], c[1], c[2], c[3]]));
            }
        }
        (px, w, h)
    })
}

pub fn cursor_publish_shm(comp: &mut Comp, sid: Sid, shm: &super::shm::ShmBuf) {
    if let Some((px, w, h)) = copy_shm(shm) {
        if let Ok(mut c) = CURSOR.lock() {
            c.px = px;
            c.w = w;
            c.h = h;
            c.hidden = false;
            c.serial += 1;
        }
        comp.seat.cursor_px_surface = Some(sid);
    }
}

pub fn cursor_pre_image(comp: &mut Comp, sid: Sid, shm: &super::shm::ShmBuf) {
    match copy_shm(shm) {
        Some((px, w, h)) => {
            comp.seat.pre_px = px;
            comp.seat.pre_wh = (w, h);
            comp.seat.pre_surface = Some(sid);
        }
        None => cursor_pre_clear(comp, sid),
    }
}

pub fn cursor_pre_clear(comp: &mut Comp, sid: Sid) {
    if comp.seat.pre_surface == Some(sid) {
        comp.seat.pre_surface = None;
    }
}

/// wl_pointer.set_cursor: a NULL surface hides the pointer (mouse-look games).
pub fn cursor_set(comp: &mut Comp, surface: Option<&WlSurface>, hx: i32, hy: i32) {
    let Some(sid) = surface.and_then(sid_of).filter(|s| comp.surfaces.contains_key(s)) else {
        if surface.is_some() {
            return;
        }
        if let Some(old) = comp.seat.cursor_surface.take() {
            if let Some(s) = comp.surfaces.get_mut(&old) {
                if s.role == Role::Cursor {
                    s.role = Role::None;
                }
            }
        }
        cursor_publish_hidden(comp, false);
        return;
    };
    let role = comp.surfaces.get(&sid).map(|s| s.role).unwrap_or(Role::None);
    if role != Role::None && role != Role::Cursor {
        return;
    }
    if let Some(s) = comp.surfaces.get_mut(&sid) {
        s.role = Role::Cursor;
    }
    comp.seat.cursor_surface = Some(sid);
    if let Ok(mut c) = CURSOR.lock() {
        let hot_changed = c.hx != hx || c.hy != hy;
        c.hx = hx;
        c.hy = hy;
        if comp.seat.pre_surface == Some(sid) {
            c.px = comp.seat.pre_px.clone();
            c.w = comp.seat.pre_wh.0;
            c.h = comp.seat.pre_wh.1;
            c.hidden = false;
            c.serial += 1;
            comp.seat.cursor_px_surface = Some(sid);
        } else if comp.seat.cursor_px_surface == Some(sid) && (c.hidden || hot_changed) {
            c.hidden = false;
            c.serial += 1;
        }
    }
    if comp.seat.pre_surface == Some(sid) {
        comp.seat.pre_surface = None;
    }
}

/// wp_cursor_shape_v1 (BANNER_WLRS_CURSOR_SHAPE=1): a named shape. The app draws what we publish, so a
/// built-in image stands in for the shape (a hidden cursor stays hidden only through set_cursor(NULL)).
pub fn cursor_set_shape(comp: &mut Comp, shape: u32) {
    let img = super::compat::shape_image(shape);
    if let Ok(mut c) = CURSOR.lock() {
        c.px = img.px;
        c.w = img.w;
        c.h = img.h;
        c.hx = img.hx;
        c.hy = img.hy;
        c.hidden = false;
        c.serial += 1;
    }
    comp.seat.cursor_px_surface = None;
}

fn desk_cursor_replay(comp: &mut Comp) {
    if let Some((s, hx, hy)) = comp.seat.desk_cursor.take() {
        cursor_set(comp, s.as_ref(), hx, hy);
    }
}

// ------------------------------------------------------------------ dispatch: seat

impl GlobalDispatch<WlSeat, ()> for Comp {
    fn bind(_: &mut Comp, _: &DisplayHandle, _: &Client, r: New<WlSeat>, _: &(), di: &mut DataInit<'_, Comp>) {
        let seat = di.init(r, ());
        seat.capabilities(wl_seat::Capability::Pointer | wl_seat::Capability::Keyboard | wl_seat::Capability::Touch);
        if seat.version() >= 2 {
            seat.name("bannerlator-seat".to_string());
        }
    }
}

impl Dispatch<WlSeat, ()> for Comp {
    fn request(comp: &mut Comp, client: &Client, _: &WlSeat, req: wl_seat::Request, _: &(), _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        match req {
            wl_seat::Request::GetPointer { id } => {
                let p = di.init(id, ());
                if comp.seat.ptrs.len() < MAX_PTRS {
                    comp.seat.ptrs.push(SeatPtr { ptr: p, focus: None });
                }
            }
            wl_seat::Request::GetKeyboard { id } => {
                let k = di.init(id, ());
                if comp.seat.kbs.len() < MAX_PTRS {
                    comp.seat.kbs.push(SeatKb { kb: k.clone(), focus: None });
                }
                let rt = std::env::var("XDG_RUNTIME_DIR").unwrap_or_else(|_| ".".into());
                let path = format!("{rt}/keymap.xkb");
                match std::fs::File::open(&path) {
                    Ok(f) => {
                        use std::os::fd::AsFd;
                        let size = f.metadata().map(|m| m.len()).unwrap_or(0);
                        if size > 0 {
                            k.keymap(wl_keyboard::KeymapFormat::XkbV1, f.as_fd(), size as u32);
                        }
                    }
                    Err(_) => slog::logcat_e(&format!("keymap open failed: {path}")),
                }
                if k.version() >= 4 {
                    k.repeat_info(25, 500);
                }
                focus_topmost_if_unfocused(comp, "its keyboard arrived after the window");
            }
            wl_seat::Request::GetTouch { id } => {
                let t = di.init(id, ());
                let v = t.version();
                if comp.seat.touches.len() < MAX_PTRS {
                    comp.seat.touches.push(SeatTouch { touch: t, focus: None });
                }
                slog!("touch", "{} takes touch (wl_touch v{})", comp.client_name(&client.id()), v);
            }
            _ => {}
        }
    }
}

impl Dispatch<WlPointer, ()> for Comp {
    fn request(comp: &mut Comp, client: &Client, _: &WlPointer, req: wl_pointer::Request, _: &(), _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {
        if let wl_pointer::Request::SetCursor { surface, hotspot_x, hotspot_y, .. } = req {
            let desk_client = comp.desktop.and_then(|d| comp.surfaces.get(&d)).map(|s| s.client.clone());
            let hover_client = comp.seat.hover_win.as_ref().and_then(res_client);
            if let (Some(dc), Some(hc)) = (&desk_client, &hover_client) {
                if client.id() == *dc && client.id() != *hc {
                    comp.seat.desk_cursor = Some((surface, hotspot_x, hotspot_y));
                    return;
                }
            }
            if desk_client.as_ref() == Some(&client.id()) {
                comp.seat.desk_cursor = None;
            }
            cursor_set(comp, surface.as_ref(), hotspot_x, hotspot_y);
        }
    }
    fn destroyed(comp: &mut Comp, _c: ClientId, r: &WlPointer, _: &()) {
        constraints_pointer_gone(comp, r);
        for rp in comp.seat.relative.iter_mut() {
            if rp.1.as_ref() == Some(r) {
                rp.1 = None;
            }
        }
        comp.seat.ptrs.retain(|p| &p.ptr != r);
    }
}

impl Dispatch<WlKeyboard, ()> for Comp {
    fn request(_: &mut Comp, _: &Client, _: &WlKeyboard, _: wl_keyboard::Request, _: &(), _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {}
    fn destroyed(comp: &mut Comp, _c: ClientId, r: &WlKeyboard, _: &()) {
        comp.seat.kbs.retain(|k| &k.kb != r);
    }
}

impl Dispatch<WlTouch, ()> for Comp {
    fn request(_: &mut Comp, _: &Client, _: &WlTouch, _: wl_touch::Request, _: &(), _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {}
    fn destroyed(comp: &mut Comp, _c: ClientId, r: &WlTouch, _: &()) {
        comp.seat.touches.retain(|t| &t.touch != r);
    }
}

/// Clear every focus/hover/finger/grab that points at a surface going away.
pub fn surface_gone(comp: &mut Comp, sid: Sid) {
    let res = comp.surfaces.get(&sid).map(|s| s.res.clone());
    let st = &mut comp.seat;
    if let Some(r) = &res {
        for p in st.ptrs.iter_mut() {
            if p.focus.as_ref() == Some(r) {
                p.focus = None;
            }
        }
        for k in st.kbs.iter_mut() {
            if k.focus.as_ref() == Some(r) {
                k.focus = None;
            }
        }
        for t in st.touches.iter_mut() {
            if t.focus.as_ref() == Some(r) {
                t.focus = None;
            }
        }
        if st.hover_win.as_ref() == Some(r) {
            st.hover_win = None;
        }
        if matches!(&st.desk_cursor, Some((Some(s), _, _)) if s == r) {
            st.desk_cursor = None;
        }
    }
    let was_cursor = st.cursor_surface == Some(sid);
    if was_cursor {
        st.cursor_surface = None;
    }
    if st.pre_surface == Some(sid) {
        st.pre_surface = None;
    }
    if st.cursor_px_surface == Some(sid) {
        st.cursor_px_surface = None;
    }
    for f in st.fingers.iter_mut() {
        if f.active && f.target == Some(sid) {
            f.active = false;
        }
    }
    if st.grab == Some(sid) {
        st.grab = None;
    }
    if st.key_target == Some(sid) {
        st.key_target = None;
    }
    if st.ime_click == Some(sid) {
        st.ime_click = None;
    }
    if st.auto_target == Some(sid) {
        st.auto_target = None;
    }
    if was_cursor {
        cursor_publish_hidden(comp, false);
    }
}

// ------------------------------------------------------------------ helpers

fn toplevel_at(comp: &Comp, x: f64, y: f64) -> Option<Sid> {
    for sid in comp.toplevels.iter().rev() {
        let Some(s) = comp.surfaces.get(sid) else { continue };
        let (w, h) = s.size();
        let (sx, sy) = if s.placed { (s.x, s.y) } else { (0, 0) };
        if x >= sx as f64 && y >= sy as f64 && x < (sx + w) as f64 && y < (sy + h) as f64 {
            return Some(*sid);
        }
    }
    None
}

fn has_pointer(comp: &Comp, c: &ClientId) -> bool {
    comp.seat.ptrs.iter().any(|p| res_client(&p.ptr).as_ref() == Some(c))
}
fn has_keyboard(comp: &Comp, c: &ClientId) -> bool {
    comp.seat.kbs.iter().any(|k| res_client(&k.kb).as_ref() == Some(c))
}

fn pointer_focus(comp: &mut Comp, target: &WlSurface, fx: f64, fy: f64) {
    let client = res_client(target);
    let hover = comp.seat.hover_win.clone();
    let mut serials = Vec::new();
    for i in 0..comp.seat.ptrs.len() {
        let f = comp.seat.ptrs[i].focus.clone();
        if let Some(f) = f {
            if &f == target || Some(&f) == hover.as_ref() {
                continue;
            }
            serials.push((i, f));
        }
    }
    for (i, f) in serials {
        let s = comp.next_serial();
        let p = &mut comp.seat.ptrs[i];
        p.ptr.leave(s, &f);
        if p.ptr.version() >= 5 {
            p.ptr.frame();
        }
        p.focus = None;
    }
    let mut entered = false;
    for i in 0..comp.seat.ptrs.len() {
        if res_client(&comp.seat.ptrs[i].ptr) != client || comp.seat.ptrs[i].focus.as_ref() == Some(target) {
            continue;
        }
        let s = comp.next_serial();
        let p = &mut comp.seat.ptrs[i];
        p.focus = Some(target.clone());
        p.ptr.enter(s, target, fx, fy);
        entered = true;
    }
    if entered {
        if let Some(c) = client {
            constraints_focus_entered(comp, target, &c);
        }
    }
}

fn hover_leave(comp: &mut Comp) {
    let Some(h) = comp.seat.hover_win.take() else { return };
    let client = res_client(&h);
    for i in 0..comp.seat.ptrs.len() {
        if res_client(&comp.seat.ptrs[i].ptr) != client || comp.seat.ptrs[i].focus.as_ref() != Some(&h) {
            continue;
        }
        let s = comp.next_serial();
        let p = &mut comp.seat.ptrs[i];
        p.ptr.leave(s, &h);
        if p.ptr.version() >= 5 {
            p.ptr.frame();
        }
        p.focus = None;
    }
}

fn hover_update(comp: &mut Comp, x: f64, y: f64) {
    let Some(desk) = comp.desktop else { return };
    let desk_client = comp.surfaces.get(&desk).map(|s| s.client.clone());
    let s = toplevel_at(comp, x, y);
    let res = s.and_then(|s| comp.surfaces.get(&s)).filter(|sf| Some(&sf.client) != desk_client.as_ref()).map(|sf| sf.res.clone());
    if res == comp.seat.hover_win {
        return;
    }
    hover_leave(comp);
    let (Some(res), Some(sid)) = (res, s) else {
        desk_cursor_replay(comp);
        return;
    };
    let client = res_client(&res);
    let (sx, sy) = comp.surfaces.get(&sid).map(|s| if s.placed { (s.x, s.y) } else { (0, 0) }).unwrap_or((0, 0));
    let mut entered = false;
    for i in 0..comp.seat.ptrs.len() {
        if res_client(&comp.seat.ptrs[i].ptr) != client || comp.seat.ptrs[i].focus.is_some() {
            continue;
        }
        let ser = comp.next_serial();
        let p = &mut comp.seat.ptrs[i];
        p.focus = Some(res.clone());
        p.ptr.enter(ser, &res, x - sx as f64, y - sy as f64);
        if p.ptr.version() >= 5 {
            p.ptr.frame();
        }
        entered = true;
    }
    if entered {
        comp.seat.hover_win = Some(res);
    } else {
        desk_cursor_replay(comp);
    }
}

fn mods_depressed(held: u32) -> u32 {
    const BITS: [u32; 8] = [1, 1, 4, 4, 8, 8, 64, 64];
    let mut m = 0;
    for (i, b) in BITS.iter().enumerate() {
        if held & (1 << i) != 0 {
            m |= b;
        }
    }
    m
}

fn mods_key(st: &mut SeatState, evdev: u32, pressed: bool) -> bool {
    const KEYS: [u32; 8] = [42, 54, 29, 97, 56, 100, 125, 126];
    if evdev == 58 {
        if pressed {
            st.mods_locked ^= 1 << 1;
        }
        return pressed;
    }
    for (i, k) in KEYS.iter().enumerate() {
        if *k != evdev {
            continue;
        }
        let held = if pressed { st.mod_keys_held | (1 << i) } else { st.mod_keys_held & !(1 << i) };
        if held == st.mod_keys_held {
            return false;
        }
        st.mod_keys_held = held;
        return true;
    }
    false
}

fn keyboard_focus(comp: &mut Comp, target: &WlSurface) {
    let client = res_client(target);
    let need = comp.seat.kbs.iter().any(|k| res_client(&k.kb) == client && k.focus.as_ref() != Some(target));
    if !need {
        return;
    }
    for i in 0..comp.seat.kbs.len() {
        let Some(f) = comp.seat.kbs[i].focus.clone() else { continue };
        if &f == target {
            continue;
        }
        let s = comp.next_serial();
        comp.seat.kbs[i].kb.leave(s, &f);
        comp.seat.kbs[i].focus = None;
    }
    let mods = mods_depressed(comp.seat.mod_keys_held);
    let locked = comp.seat.mods_locked;
    for i in 0..comp.seat.kbs.len() {
        if res_client(&comp.seat.kbs[i].kb) != client || comp.seat.kbs[i].focus.as_ref() == Some(target) {
            continue;
        }
        let s1 = comp.next_serial();
        let s2 = comp.next_serial();
        let k = &mut comp.seat.kbs[i];
        k.focus = Some(target.clone());
        k.kb.enter(s1, target, Vec::new());
        k.kb.modifiers(s2, mods, 0, locked, 0);
    }
    if let Some(c) = client {
        super::clipboard::keyboard_focus(comp, &c);
    }
}

fn is_shell_window(comp: &Comp, sid: Sid) -> bool {
    let Some(d) = comp.desktop else { return false };
    if d == sid {
        return false;
    }
    match (comp.surfaces.get(&sid), comp.surfaces.get(&d)) {
        (Some(a), Some(b)) => a.client == b.client,
        _ => false,
    }
}

fn focusable_window(comp: &Comp, sid: Sid) -> bool {
    let Some(s) = comp.surfaces.get(&sid) else { return false };
    if !s.mapped || Some(sid) == comp.desktop || s.role != Role::Toplevel || is_shell_window(comp, sid) {
        return false;
    }
    let (w, h) = s.size();
    w >= FOCUS_MIN_W && h >= FOCUS_MIN_H
}

fn topmost_program_window(comp: &Comp) -> Option<Sid> {
    comp.toplevels.iter().rev().copied().find(|s| {
        Some(*s) != comp.desktop && comp.surfaces.get(s).map(|x| x.role == Role::Toplevel).unwrap_or(false) && !is_shell_window(comp, *s)
    })
}

fn keyboard_focus_held(comp: &Comp) -> bool {
    comp.seat.kbs.iter().any(|k| {
        k.focus.as_ref().and_then(sid_of).and_then(|s| comp.surfaces.get(&s).map(|x| x.mapped || Some(s) == comp.desktop)).unwrap_or(false)
    })
}

pub fn constraint_active(comp: &Comp) -> bool {
    comp.seat.active_constraint.is_some()
}

fn activate_window(comp: &mut Comp, sid: Sid, why: &str) {
    let Some((client, res, hwnd)) = comp.surfaces.get(&sid).map(|s| (s.client.clone(), s.res.clone(), s.hwnd)) else { return };
    if !has_keyboard(comp, &client) {
        return;
    }
    comp.seat.key_target = Some(sid);
    comp.seat.ime_click = Some(sid);
    keyboard_focus(comp, &res);
    super::text_input::refocus(comp);
    let name = comp.describe(sid);
    slog!("window", "focused {} ({})", name, why);
    match cfg::AUTO_ACTIVATE.load(Relaxed) {
        cfg::AUTO_ACTIVATE_BRING_TO_FRONT => {
            let exe: String = comp.client_name(&client).chars().take(127).map(|c| c.to_ascii_lowercase()).collect();
            slog!("window", "bring to front: {} hwnd {:#x}", exe, hwnd);
            crate::jni::up::bring_to_front(&exe, hwnd);
        }
        cfg::AUTO_ACTIVATE_CLICK => auto_activate_schedule(comp, sid),
        _ => {}
    }
}

pub fn focus_new_window(comp: &mut Comp, sid: Sid) {
    if !focusable_window(comp, sid) || topmost_program_window(comp) != Some(sid) {
        return;
    }
    if constraint_active(comp) {
        return;
    }
    let lk = comp.seat.last_key_ns;
    if lk != 0 && now_ns() - lk < FOCUS_TYPING_NS && keyboard_focus_held(comp) {
        return;
    }
    activate_window(comp, sid, "new window");
}

pub fn focus_topmost_if_unfocused(comp: &mut Comp, why: &str) {
    if keyboard_focus_held(comp) || constraint_active(comp) {
        return;
    }
    if let Some(s) = topmost_program_window(comp) {
        if focusable_window(comp, s) {
            activate_window(comp, s, why);
        }
    }
}

// ------------------------------------------------------------------ auto activation (click mode)

fn auto_activate_schedule(comp: &mut Comp, sid: Sid) {
    if cfg::AUTO_ACTIVATE.load(Relaxed) != cfg::AUTO_ACTIVATE_CLICK {
        return;
    }
    if comp.surfaces.get(&sid).map(|s| s.auto_activated).unwrap_or(true) {
        return;
    }
    let lu = comp.seat.last_user_input_ns;
    if lu != 0 && now_ns() - lu < 2_000_000_000 {
        return;
    }
    if let Some(s) = comp.surfaces.get_mut(&sid) {
        s.auto_activated = true;
    }
    comp.seat.auto_target = Some(sid);
    comp.seat.auto_tries = 0;
    comp.reactor.set_timer_in(Tmr::AutoActivate, 3000);
}

pub fn on_auto_activate_timer(comp: &mut Comp) {
    let Some(sid) = comp.seat.auto_target else { return };
    let mapped = comp.surfaces.get(&sid).map(|s| s.mapped).unwrap_or(false);
    let lu = comp.seat.last_user_input_ns;
    let skip = if !mapped || topmost_program_window(comp) != Some(sid) {
        Some("it is no longer the topmost program window")
    } else if lu != 0 && now_ns() - lu < 2_000_000_000 {
        Some("the user is giving input")
    } else if constraint_active(comp) {
        comp.seat.auto_tries += 1;
        if comp.seat.auto_tries < 8 {
            comp.reactor.set_timer_in(Tmr::AutoActivate, 150);
            return;
        }
        Some("a pointer lock/confine holds")
    } else {
        None
    };
    comp.seat.auto_target = None;
    if let Some(why) = skip {
        let name = comp.describe(sid);
        slog!("window", "no activation click for {}: {}", name, why);
        return;
    }
    let (ox, oy, raw) = (comp.seat.ptr_x, comp.seat.ptr_y, comp.seat.raw);
    let (x, y) = comp.surfaces.get(&sid).map(|s| if s.placed { (s.x as f64 + 2.0, s.y as f64 + 2.0) } else { (2.0, 2.0) }).unwrap_or((2.0, 2.0));
    comp.seat.synthetic = true;
    comp.seat.raw = Some((x, y));
    pointer_input(comp, x, y, false, BTN_LEFT, true);
    pointer_input(comp, x, y, false, BTN_LEFT, false);
    comp.seat.raw = Some((ox, oy));
    pointer_input(comp, ox, oy, false, 0, false);
    comp.seat.raw = raw;
    comp.seat.synthetic = false;
    let name = comp.describe(sid);
    slog!("window", "activated {} with a synthetic click at {},{}", name, x as i32, y as i32);
}

// ------------------------------------------------------------------ pointer constraints

fn constraint_idx(comp: &Comp, id: u32) -> Option<usize> {
    comp.seat.constraints.iter().position(|k| k.id == id)
}

fn sync_lock_notify(comp: &mut Comp) {
    let locked = comp.seat.active_constraint.and_then(|id| constraint_idx(comp, id)).map(|i| comp.seat.constraints[i].is_lock).unwrap_or(false);
    if locked == comp.seat.lock_notified {
        return;
    }
    comp.seat.lock_notified = locked;
    crate::jni::up::pointer_lock(locked, comp.seat.ptr_x as i32, comp.seat.ptr_y as i32);
}

fn constraint_origin(comp: &Comp, sid: Option<Sid>) -> (i32, i32) {
    match sid.and_then(|s| comp.surfaces.get(&s).map(|x| (s, x))) {
        Some((s, x)) if Some(s) != comp.desktop && x.placed => (x.x, x.y),
        _ => (0, 0),
    }
}

fn confine_clamp(comp: &Comp, k: &Constraint, x: &mut f64, y: &mut f64) {
    let Some(s) = k.surface.and_then(|s| comp.surfaces.get(&s)) else { return };
    let (ox, oy) = constraint_origin(comp, k.surface);
    let (w, h) = s.size();
    let (mut rx, mut ry, mut rw, mut rh) = (0, 0, w, h);
    if k.region.set {
        let x2 = (rx + rw).min(k.region.x + k.region.w);
        let y2 = (ry + rh).min(k.region.y + k.region.h);
        rx = rx.max(k.region.x);
        ry = ry.max(k.region.y);
        rw = x2 - rx;
        rh = y2 - ry;
    }
    if rw <= 0 || rh <= 0 {
        return;
    }
    *x = x.max((ox + rx) as f64).min((ox + rx + rw - 1) as f64);
    *y = y.max((oy + ry) as f64).min((oy + ry + rh - 1) as f64);
}

fn constraint_send_state(k: &Constraint, on: bool) {
    if let Some(l) = &k.locked {
        if on { l.locked() } else { l.unlocked() }
    } else if let Some(c) = &k.confined {
        if on { c.confined() } else { c.unconfined() }
    }
}

fn constraint_end(comp: &mut Comp, id: u32, tell: bool, why: &str) {
    let Some(i) = constraint_idx(comp, id) else { return };
    if !comp.seat.constraints[i].active {
        return;
    }
    comp.seat.constraints[i].active = false;
    if comp.seat.active_constraint == Some(id) {
        comp.seat.active_constraint = None;
    }
    if !comp.seat.constraints[i].persistent {
        comp.seat.constraints[i].defunct = true;
    }
    let (is_lock, hint, surface) = (comp.seat.constraints[i].is_lock, comp.seat.constraints[i].hint, comp.seat.constraints[i].surface);
    if let (true, Some((hx, hy)), Some(_)) = (is_lock, hint, surface) {
        let (ox, oy) = constraint_origin(comp, surface);
        comp.seat.ptr_x = ox as f64 + hx;
        comp.seat.ptr_y = oy as f64 + hy;
    }
    comp.seat.raw = None;
    if tell {
        constraint_send_state(&comp.seat.constraints[i], false);
    }
    let name = surface.map(|s| comp.describe(s)).unwrap_or_else(|| "a closed window".into());
    slog!("pointer", "{}: {} ({}), pointer at {},{}", if is_lock { "unlocked" } else { "unconfined" }, name, why,
          comp.seat.ptr_x as i32, comp.seat.ptr_y as i32);
    sync_lock_notify(comp);
}

fn constraint_activate(comp: &mut Comp, id: u32) {
    let Some(i) = constraint_idx(comp, id) else { return };
    {
        let k = &comp.seat.constraints[i];
        if k.active || k.defunct || k.surface.is_none() || k.pointer.is_none() {
            return;
        }
    }
    if let Some(a) = comp.seat.active_constraint {
        if a != id {
            constraint_end(comp, a, true, "replaced by a newer request");
        }
    }
    let Some(i) = constraint_idx(comp, id) else { return };
    comp.seat.constraints[i].active = true;
    comp.seat.active_constraint = Some(id);
    if !comp.seat.constraints[i].is_lock {
        let (mut x, mut y) = (comp.seat.ptr_x, comp.seat.ptr_y);
        confine_clamp(comp, &comp.seat.constraints[i], &mut x, &mut y);
        comp.seat.ptr_x = x;
        comp.seat.ptr_y = y;
    }
    let surface = comp.seat.constraints[i].surface;
    let (ox, oy) = constraint_origin(comp, surface);
    if let Some(res) = surface.and_then(|s| comp.surfaces.get(&s)).map(|s| s.res.clone()) {
        let (px, py) = (comp.seat.ptr_x, comp.seat.ptr_y);
        pointer_focus(comp, &res, px - ox as f64, py - oy as f64);
    }
    let Some(i) = constraint_idx(comp, id) else { return };
    constraint_send_state(&comp.seat.constraints[i], true);
    let k = &comp.seat.constraints[i];
    let name = k.surface.map(|s| comp.describe(s)).unwrap_or_else(|| "a closed window".into());
    let life = if k.persistent { "persistent" } else { "oneshot" };
    if k.is_lock {
        slog!("pointer", "locked: {} ({}), pointer frozen at {},{}", name, life, comp.seat.ptr_x as i32, comp.seat.ptr_y as i32);
    } else if k.region.set {
        slog!("pointer", "confined: {} ({}) to {}x{} at {},{} of the window", name, life, k.region.w, k.region.h, k.region.x, k.region.y);
    } else {
        slog!("pointer", "confined: {} ({}) to the whole window", name, life);
    }
    sync_lock_notify(comp);
    comp.flush();
}

fn constraints_focus_entered(comp: &mut Comp, target: &WlSurface, client: &ClientId) {
    if comp.seat.active_constraint.is_some() {
        return;
    }
    let tsid = sid_of(target);
    let id = comp.seat.constraints.iter().find(|k| {
        !k.active && !k.defunct && k.surface.is_some() && k.surface == tsid
            && k.pointer.as_ref().and_then(res_client).as_ref() == Some(client)
    }).map(|k| k.id);
    if let Some(id) = id {
        constraint_activate(comp, id);
    }
}

pub fn constraints_surface_gone(comp: &mut Comp, sid: Sid) {
    let ids: Vec<u32> = comp.seat.constraints.iter().filter(|k| k.surface == Some(sid)).map(|k| k.id).collect();
    for id in ids {
        constraint_end(comp, id, true, "window closed");
        if let Some(i) = constraint_idx(comp, id) {
            comp.seat.constraints[i].surface = None;
            comp.seat.constraints[i].defunct = true;
        }
    }
}

fn constraints_pointer_gone(comp: &mut Comp, ptr: &WlPointer) {
    let ids: Vec<u32> = comp.seat.constraints.iter().filter(|k| k.pointer.as_ref() == Some(ptr)).map(|k| k.id).collect();
    for id in ids {
        constraint_end(comp, id, true, "pointer released");
        if let Some(i) = constraint_idx(comp, id) {
            comp.seat.constraints[i].pointer = None;
            comp.seat.constraints[i].defunct = true;
        }
    }
}

pub fn constraints_surface_commit(comp: &mut Comp, sid: Sid) {
    for i in 0..comp.seat.constraints.len() {
        if comp.seat.constraints[i].surface != Some(sid) {
            continue;
        }
        if let Some(h) = comp.seat.constraints[i].pending_hint.take() {
            comp.seat.constraints[i].hint = Some(h);
            if comp.seat.constraints[i].active && comp.seat.constraints[i].is_lock {
                let (ox, oy) = constraint_origin(comp, Some(sid));
                comp.seat.ptr_x = ox as f64 + h.0;
                comp.seat.ptr_y = oy as f64 + h.1;
                if slog::budget() {
                    slog!("pointer", "position hint: pointer moved to {},{}", comp.seat.ptr_x as i32, comp.seat.ptr_y as i32);
                }
            }
        }
        if comp.seat.constraints[i].pending_region_set {
            comp.seat.constraints[i].region = comp.seat.constraints[i].pending_region;
            comp.seat.constraints[i].pending_region_set = false;
            if comp.seat.constraints[i].active && !comp.seat.constraints[i].is_lock {
                let (mut x, mut y) = (comp.seat.ptr_x, comp.seat.ptr_y);
                confine_clamp(comp, &comp.seat.constraints[i], &mut x, &mut y);
                comp.seat.ptr_x = x;
                comp.seat.ptr_y = y;
            }
        }
    }
}

impl GlobalDispatch<ZwpPointerConstraintsV1, ()> for Comp {
    fn bind(_: &mut Comp, _: &DisplayHandle, _: &Client, r: New<ZwpPointerConstraintsV1>, _: &(), di: &mut DataInit<'_, Comp>) {
        di.init(r, ());
    }
}

impl Dispatch<ZwpPointerConstraintsV1, ()> for Comp {
    fn request(comp: &mut Comp, client: &Client, r: &ZwpPointerConstraintsV1, req: zwp_pointer_constraints_v1::Request, _: &(), _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        let (is_lock, surface, pointer, region, lifetime) = match &req {
            zwp_pointer_constraints_v1::Request::LockPointer { surface, pointer, region, lifetime, .. } => (true, surface.clone(), pointer.clone(), region.clone(), *lifetime),
            zwp_pointer_constraints_v1::Request::ConfinePointer { surface, pointer, region, lifetime, .. } => (false, surface.clone(), pointer.clone(), region.clone(), *lifetime),
            _ => return,
        };
        let sid = sid_of(&surface).filter(|s| comp.surfaces.contains_key(s));
        let dup = comp.seat.constraints.iter().any(|k| !k.defunct && k.surface == sid && k.pointer.as_ref() == Some(&pointer));
        comp.seat.next_constraint += 1;
        let id = comp.seat.next_constraint;
        if dup {
            // Initialise the object (wayland-server requires it), then the error kills the client.
            match req {
                zwp_pointer_constraints_v1::Request::LockPointer { id: nid, .. } => { di.init(nid, 0u32); }
                zwp_pointer_constraints_v1::Request::ConfinePointer { id: nid, .. } => { di.init(nid, 0u32); }
                _ => {}
            }
            r.post_error(zwp_pointer_constraints_v1::Error::AlreadyConstrained, "the surface already has a pointer constraint for this pointer");
            return;
        }
        let persistent = matches!(lifetime, WEnum::Value(Lifetime::Persistent));
        let mut k = Constraint {
            id, locked: None, confined: None, pointer: Some(pointer), surface: sid, is_lock, persistent, active: false,
            defunct: false, region: Region::default(), pending_region: Region::default(), pending_region_set: false,
            hint: None, pending_hint: None,
        };
        match req {
            zwp_pointer_constraints_v1::Request::LockPointer { id: nid, .. } => k.locked = Some(di.init(nid, id)),
            zwp_pointer_constraints_v1::Request::ConfinePointer { id: nid, .. } => {
                k.confined = Some(di.init(nid, id));
                if let Some(rg) = region.as_ref() {
                    k.region = region_of(rg);
                }
            }
            _ => return,
        }
        if sid.is_none() {
            k.defunct = true;
        }
        comp.seat.constraints.push(k);
        let Some(sid) = sid else { return };
        let name = comp.describe(sid);
        slog!("pointer", "{} requested by {} for {}", if is_lock { "lock" } else { "confine" }, comp.client_name(&client.id()), name);
        constraint_activate(comp, id);
    }
}

fn constraint_destroyed(comp: &mut Comp, id: u32) {
    constraint_end(comp, id, false, "released by the program");
    comp.seat.constraints.retain(|k| k.id != id);
}

impl Dispatch<ZwpLockedPointerV1, u32> for Comp {
    fn request(comp: &mut Comp, _: &Client, _: &ZwpLockedPointerV1, req: zwp_locked_pointer_v1::Request, id: &u32, _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {
        if let zwp_locked_pointer_v1::Request::SetCursorPositionHint { surface_x, surface_y } = req {
            if let Some(i) = constraint_idx(comp, *id) {
                comp.seat.constraints[i].pending_hint = Some((surface_x, surface_y));
            }
        }
    }
    fn destroyed(comp: &mut Comp, _c: ClientId, _: &ZwpLockedPointerV1, id: &u32) {
        constraint_destroyed(comp, *id);
    }
}

impl Dispatch<ZwpConfinedPointerV1, u32> for Comp {
    fn request(comp: &mut Comp, _: &Client, _: &ZwpConfinedPointerV1, req: zwp_confined_pointer_v1::Request, id: &u32, _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {
        if let zwp_confined_pointer_v1::Request::SetRegion { region } = req {
            if let Some(i) = constraint_idx(comp, *id) {
                comp.seat.constraints[i].pending_region_set = true;
                comp.seat.constraints[i].pending_region = region.as_ref().map(region_of).unwrap_or_default();
            }
        }
    }
    fn destroyed(comp: &mut Comp, _c: ClientId, _: &ZwpConfinedPointerV1, id: &u32) {
        constraint_destroyed(comp, *id);
    }
}

impl GlobalDispatch<ZwpRelativePointerManagerV1, ()> for Comp {
    fn bind(_: &mut Comp, _: &DisplayHandle, _: &Client, r: New<ZwpRelativePointerManagerV1>, _: &(), di: &mut DataInit<'_, Comp>) {
        di.init(r, ());
    }
}

impl Dispatch<ZwpRelativePointerManagerV1, ()> for Comp {
    fn request(comp: &mut Comp, client: &Client, _: &ZwpRelativePointerManagerV1, req: zwp_relative_pointer_manager_v1::Request, _: &(), _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        if let zwp_relative_pointer_manager_v1::Request::GetRelativePointer { id, pointer } = req {
            let rp = di.init(id, ());
            comp.seat.relative.push((rp, Some(pointer)));
            slog!("pointer", "relative pointer created for {} (motion arrives as deltas)", comp.client_name(&client.id()));
        }
    }
}

impl Dispatch<ZwpRelativePointerV1, ()> for Comp {
    fn request(_: &mut Comp, _: &Client, _: &ZwpRelativePointerV1, _: zwp_relative_pointer_v1::Request, _: &(), _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {}
    fn destroyed(comp: &mut Comp, c: ClientId, r: &ZwpRelativePointerV1, _: &()) {
        slog!("pointer", "relative pointer released by {}", comp.client_name(&c));
        comp.seat.relative.retain(|x| &x.0 != r);
    }
}

fn send_relative_motion(comp: &Comp, client: &ClientId, dx: f64, dy: f64) {
    if dx == 0.0 && dy == 0.0 {
        return;
    }
    let ut = bwl_common::time::now_ns() / 1000;
    for (rp, p) in &comp.seat.relative {
        if p.as_ref().and_then(res_client).as_ref() != Some(client) {
            continue;
        }
        rp.relative_motion((ut >> 32) as u32, ut as u32, dx, dy, dx, dy);
    }
}

// ------------------------------------------------------------------ input delivery

pub fn pointer_input(comp: &mut Comp, x: f64, y: f64, relative: bool, button: u32, pressed: bool) {
    let k = comp.seat.active_constraint.and_then(|id| constraint_idx(comp, id));
    if !comp.seat.synthetic {
        comp.seat.last_user_input_ns = now_ns();
    }
    if (BTN_LEFT..BTN_LEFT + 32).contains(&button) {
        if pressed {
            comp.seat.buttons |= 1 << (button - BTN_LEFT);
        } else {
            comp.seat.buttons &= !(1 << (button - BTN_LEFT));
        }
    }
    let (dx, dy) = if relative {
        (x, y)
    } else {
        let d = comp.seat.raw.map(|(rx, ry)| (x - rx, y - ry)).unwrap_or((0.0, 0.0));
        comp.seat.raw = Some((x, y));
        d
    };
    let locked = k.map(|i| comp.seat.constraints[i].is_lock).unwrap_or(false);
    let target;
    if locked {
        target = k.and_then(|i| comp.seat.constraints[i].surface);
    } else {
        let (mut x, mut y) = (x, y);
        if relative {
            let (w, h) = super::scene::scene_size(comp);
            x = (comp.seat.ptr_x + dx).max(0.0).min((w - 1) as f64);
            y = (comp.seat.ptr_y + dy).max(0.0).min((h - 1) as f64);
        }
        if let Some(i) = k {
            confine_clamp(comp, &comp.seat.constraints[i], &mut x, &mut y);
        }
        comp.seat.ptr_x = x;
        comp.seat.ptr_y = y;
        if let Some(i) = k {
            target = comp.seat.constraints[i].surface;
        } else if comp.desktop.is_some() {
            target = comp.desktop;
        } else {
            let t = comp.seat.grab.or_else(|| toplevel_at(comp, x, y));
            if button != 0 && pressed {
                comp.seat.grab = t;
                comp.seat.key_target = t;
            }
            if button != 0 && !pressed {
                comp.seat.grab = None;
            }
            target = t;
        }
    }
    let Some(tsid) = target else { return };
    let Some((client, res, tx, ty)) = comp.surfaces.get(&tsid).map(|s| {
        let (tx, ty) = if Some(tsid) != comp.desktop && s.placed { (s.x, s.y) } else { (0, 0) };
        (s.client.clone(), s.res.clone(), tx, ty)
    }) else { return };
    if !has_pointer(comp, &client) {
        return;
    }
    let fx = comp.seat.ptr_x - tx as f64;
    let fy = comp.seat.ptr_y - ty as f64;
    let t = now_ms();
    pointer_focus(comp, &res, fx, fy);
    if Some(tsid) == comp.desktop {
        if comp.seat.buttons == 0 {
            let (px, py) = (comp.seat.ptr_x, comp.seat.ptr_y);
            hover_update(comp, px, py);
        }
    } else if comp.seat.hover_win.is_some() && comp.seat.hover_win.as_ref() != Some(&res) {
        hover_leave(comp);
    }
    if !locked {
        for p in comp.seat.ptrs.iter().filter(|p| res_client(&p.ptr).as_ref() == Some(&client)) {
            p.ptr.motion(t, fx, fy);
        }
    }
    send_relative_motion(comp, &client, dx, dy);
    let ptrs: Vec<WlPointer> = comp.seat.ptrs.iter().filter(|p| res_client(&p.ptr).as_ref() == Some(&client)).map(|p| p.ptr.clone()).collect();
    for p in ptrs {
        if button != 0 {
            let s = comp.next_serial();
            p.button(s, t, button, if pressed { wl_pointer::ButtonState::Pressed } else { wl_pointer::ButtonState::Released });
        }
        if p.version() >= 5 {
            p.frame();
        }
    }
    if button != 0 && pressed && !locked {
        let (px, py) = (comp.seat.ptr_x, comp.seat.ptr_y);
        if let Some(c) = toplevel_at(comp, px, py) {
            comp.seat.ime_click = Some(c);
        }
        super::text_input::refocus(comp);
    }
    comp.flush();
}

/// INPUT_SPACE -> output pixels -> scene through the inverse present mapping, else a plain stretch.
fn input_to_scene(comp: &Comp, ix: i32, iy: i32) -> (f64, f64) {
    let (w, h) = super::scene::scene_size(comp);
    let (ow, oh) = comp.present.output_size();
    let mapped = if ow > 0 && oh > 0 {
        comp.present.output_to_scene(ix as f64 * ow as f64 / INPUT_SPACE_W as f64, iy as f64 * oh as f64 / INPUT_SPACE_H as f64)
    } else {
        None
    };
    let (x, y) = mapped.unwrap_or((ix as f64 * w as f64 / INPUT_SPACE_W as f64, iy as f64 * h as f64 / INPUT_SPACE_H as f64));
    (x.max(0.0).min((w - 1) as f64), y.max(0.0).min((h - 1) as f64))
}

pub fn deliver_pointer(comp: &mut Comp, action: i32, ix: i32, iy: i32) {
    let (x, y) = input_to_scene(comp, ix, iy);
    pointer_input(comp, x, y, false, if action == 1 { 0 } else { BTN_LEFT }, action == 0);
}

pub fn deliver_touch(comp: &mut Comp, action: i32, id: i32, ix: i32, iy: i32) {
    comp.seat.last_user_input_ns = now_ns();
    let (x, y) = input_to_scene(comp, ix, iy);
    if action == 3 {
        for t in &comp.seat.touches {
            if t.focus.is_some() {
                t.touch.cancel();
            }
        }
        for f in comp.seat.fingers.iter_mut() {
            f.active = false;
        }
        if comp.seat.pointer_finger.take().is_some() {
            let (px, py) = comp.seat.pointer_finger_xy;
            pointer_input(comp, px, py, false, BTN_LEFT, false);
        }
        comp.flush();
        return;
    }
    let mut fi = comp.seat.fingers.iter().position(|f| f.active && f.id == id);
    if action == 0 {
        if let Some(i) = fi {
            comp.seat.fingers[i].active = false;
        }
        let target = comp.desktop.or_else(|| toplevel_at(comp, x, y));
        let Some(target) = target else {
            slog!("touch", "no window under the finger at {:.0},{:.0}", x, y);
            return;
        };
        fi = comp.seat.fingers.iter().position(|f| !f.active);
        let Some(i) = fi else { return };
        comp.seat.fingers[i] = Finger { id, target: Some(target), active: true };
    }
    let Some(i) = fi else { return };
    let f = comp.seat.fingers[i];
    if !f.active {
        return;
    }
    let Some(tsid) = f.target else { return };
    let Some((client, res, tx, ty)) = comp.surfaces.get(&tsid).map(|s| {
        let (tx, ty) = if Some(tsid) != comp.desktop && s.placed { (s.x, s.y) } else { (0, 0) };
        (s.client.clone(), s.res.clone(), tx, ty)
    }) else { return };
    let has_touch = comp.seat.touches.iter().any(|t| res_client(&t.touch).as_ref() == Some(&client));
    if action == 0 {
        slog!("touch", "{} gets {} at {:.0},{:.0} (id {})", comp.client_name(&client),
              if has_touch { "touch" } else { "the pointer (it takes no touch)" }, x, y, id);
    }
    if !has_touch {
        if action == 0 {
            if comp.seat.pointer_finger.is_some() {
                comp.seat.fingers[i].active = false;
                return;
            }
            comp.seat.pointer_finger = Some(id);
            pointer_input(comp, x, y, false, BTN_LEFT, true);
        } else if comp.seat.pointer_finger == Some(id) {
            if action == 1 {
                pointer_input(comp, x, y, false, 0, false);
            } else {
                pointer_input(comp, x, y, false, BTN_LEFT, false);
                comp.seat.pointer_finger = None;
                comp.seat.fingers[i].active = false;
            }
        }
        comp.seat.pointer_finger_xy = (x, y);
        return;
    }
    let (sx, sy) = (x - tx as f64, y - ty as f64);
    let t = now_ms();
    let serial = if action == 0 || action == 2 { comp.next_serial() } else { 0 };
    for st in comp.seat.touches.iter_mut().filter(|t| res_client(&t.touch).as_ref() == Some(&client)) {
        match action {
            0 => {
                st.focus = Some(res.clone());
                st.touch.down(serial, t, &res, id, sx, sy);
            }
            1 => st.touch.motion(t, id, sx, sy),
            _ => st.touch.up(serial, t, id),
        }
        st.touch.frame();
    }
    if action == 2 {
        comp.seat.fingers[i].active = false;
    }
    comp.flush();
}

pub fn scroll_event(comp: &mut Comp, steps: i32) {
    let k = comp.seat.active_constraint.and_then(|id| constraint_idx(comp, id));
    let target = match k {
        Some(i) => comp.seat.constraints[i].surface,
        None => comp.desktop.or(comp.seat.grab).or_else(|| toplevel_at(comp, comp.seat.ptr_x, comp.seat.ptr_y)),
    };
    let Some(tsid) = target else { return };
    if steps == 0 {
        return;
    }
    let Some((client, res, tx, ty)) = comp.surfaces.get(&tsid).map(|s| {
        let (tx, ty) = if Some(tsid) != comp.desktop && s.placed { (s.x, s.y) } else { (0, 0) };
        (s.client.clone(), s.res.clone(), tx, ty)
    }) else { return };
    if !has_pointer(comp, &client) {
        return;
    }
    let t = now_ms();
    let (px, py) = (comp.seat.ptr_x - tx as f64, comp.seat.ptr_y - ty as f64);
    pointer_focus(comp, &res, px, py);
    for p in comp.seat.ptrs.iter().filter(|p| res_client(&p.ptr).as_ref() == Some(&client)) {
        if p.ptr.version() >= 8 {
            p.ptr.axis_value120(wl_pointer::Axis::VerticalScroll, steps * 120);
        } else if p.ptr.version() >= 5 {
            p.ptr.axis_discrete(wl_pointer::Axis::VerticalScroll, steps);
        }
        p.ptr.axis(t, wl_pointer::Axis::VerticalScroll, (steps * 10) as f64);
        if p.ptr.version() >= 5 {
            p.ptr.frame();
        }
    }
    comp.flush();
}

/// Text-input target first (winewayland routes IME per process), then the clicked window, the desktop,
/// the topmost toplevel. Keys never go to explorer's desktop while a program window exists.
pub fn key_event(comp: &mut Comp, evdev: u32, pressed: bool) {
    let mut target = ime_target(comp);
    if target.is_none() {
        if let Some(k) = comp.seat.key_target {
            if comp.surfaces.get(&k).map(|s| s.mapped).unwrap_or(false) && Some(k) != comp.desktop {
                target = Some(k);
            }
        }
    }
    if target.is_none() {
        target = comp.desktop;
    }
    if target.is_none() {
        target = comp.toplevels.last().copied();
    }
    let Some(tsid) = target else { return };
    let Some((client, res)) = comp.surfaces.get(&tsid).map(|s| (s.client.clone(), s.res.clone())) else { return };
    if !has_keyboard(comp, &client) {
        return;
    }
    keyboard_focus(comp, &res);
    comp.seat.last_key_ns = now_ns();
    comp.seat.last_user_input_ns = comp.seat.last_key_ns;
    let changed = mods_key(&mut comp.seat, evdev, pressed);
    let mods = mods_depressed(comp.seat.mod_keys_held);
    let locked = comp.seat.mods_locked;
    let kbs: Vec<WlKeyboard> = comp.seat.kbs.iter().filter(|k| res_client(&k.kb).as_ref() == Some(&client)).map(|k| k.kb.clone()).collect();
    for kb in kbs {
        let s = comp.next_serial();
        kb.key(s, now_ms(), evdev, if pressed { wl_keyboard::KeyState::Pressed } else { wl_keyboard::KeyState::Released });
        if changed {
            let s = comp.next_serial();
            kb.modifiers(s, mods, 0, locked, 0);
        }
    }
    comp.flush();
}

/// Last clicked/activated window if mapped, else the topmost toplevel not owned by the desktop's client.
pub fn ime_target(comp: &Comp) -> Option<Sid> {
    if let Some(c) = comp.seat.ime_click {
        if comp.surfaces.get(&c).map(|s| s.mapped).unwrap_or(false) {
            return Some(c);
        }
    }
    let shell = comp.desktop.and_then(|d| comp.surfaces.get(&d)).map(|s| s.client.clone());
    comp.toplevels.iter().rev().copied().find(|s| {
        comp.surfaces.get(s).map(|x| x.role == Role::Toplevel && Some(&x.client) != shell.as_ref()).unwrap_or(false)
    })
}

/// wp_pointer_warp_v1: the client moves the pointer inside its own surface.
pub fn warp(comp: &mut Comp, sid: Sid, x: f64, y: f64) {
    let (ox, oy) = constraint_origin(comp, Some(sid));
    comp.seat.ptr_x = ox as f64 + x;
    comp.seat.ptr_y = oy as f64 + y;
    comp.seat.raw = None;
}
