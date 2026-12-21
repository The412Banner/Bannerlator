//! zwp_text_input_manager_v3 (advertised at version 1): the IME bridge winewayland uses (Classic
//! wl_text_input.c, map R3). Text input follows `seat::ime_target` (last clicked program window, else the
//! topmost program window), not keyboard focus: winewayland routes IME updates per process to the window
//! of the surface named in `enter`. `done(serial)` follows only events we sent; serial = commits received.
//! Deletions become Backspace/Delete key presses (winewayland's delete_surrounding_text handler is empty).

use wayland_protocols::wp::text_input::zv3::server::{
    zwp_text_input_manager_v3::{self, ZwpTextInputManagerV3}, zwp_text_input_v3::{self, ZwpTextInputV3},
};
use wayland_server::backend::ClientId;
use wayland_server::{Client, DataInit, Dispatch, DisplayHandle, GlobalDispatch, New};

use super::surface::Sid;
use super::Comp;
use crate::slog;

const KEY_BACKSPACE: u32 = 14;
const KEY_DELETE: u32 = 111;

/// User data of a zwp_text_input_v3.
pub struct TiKey(u32);

struct TextInput {
    key: u32,
    res: ZwpTextInputV3,
    client: ClientId,
    entered: Option<Sid>,
    serial: u32,
    p_enable: bool,
    p_disable: bool,
    p_rect: Option<[i32; 4]>,
    p_content: Option<(u32, u32)>,
    enabled: bool,
    rect: [i32; 4],
    hint: u32,
    purpose: u32,
    has_preedit: bool,
}

#[derive(Default)]
pub struct TiState {
    /// Newest first (Classic inserts at the list head).
    inputs: Vec<TextInput>,
    next: u32,
    target: Option<Sid>,
    told_enabled: bool,
    told_rect: [i32; 4],
    told_ti: Option<u32>,
}

pub fn init(dh: &DisplayHandle) {
    dh.create_global::<Comp, ZwpTextInputManagerV3, ()>(1, ());
}

fn program(comp: &Comp, client: &ClientId) -> String {
    comp.client_name(client)
}

/// The enabled text input focused on the current target, if any.
fn active_input(comp: &Comp) -> Option<usize> {
    let t = comp.ti.target?;
    comp.ti.inputs.iter().position(|ti| ti.entered == Some(t) && ti.enabled)
}

fn scene_origin(comp: &Comp, sid: Option<Sid>) -> (i32, i32) {
    match sid.and_then(|s| comp.surfaces.get(&s)) {
        Some(s) if s.placed => (s.x, s.y),
        _ => (0, 0),
    }
}

fn tell_app(comp: &mut Comp) {
    let ai = active_input(comp);
    let enabled = ai.is_some();
    let mut rect = [0i32; 4];
    let mut key = None;
    if let Some(i) = ai {
        let ti = &comp.ti.inputs[i];
        let (ox, oy) = scene_origin(comp, ti.entered);
        rect = [ti.rect[0] + ox, ti.rect[1] + oy, ti.rect[2], ti.rect[3]];
        key = Some(ti.key);
    }
    if enabled == comp.ti.told_enabled && key == comp.ti.told_ti && rect == comp.ti.told_rect {
        return;
    }
    let name = ai.map(|i| program(comp, &comp.ti.inputs[i].client)).unwrap_or_default();
    if enabled && (!comp.ti.told_enabled || key != comp.ti.told_ti) {
        slog!("text-input", "text input enabled by {} (cursor rect {},{} {}x{})", name, rect[0], rect[1], rect[2], rect[3]);
    } else if enabled {
        slog!("text-input", "cursor rect from {}: {},{} {}x{}", name, rect[0], rect[1], rect[2], rect[3]);
    } else {
        let prev = comp.ti.told_ti.and_then(|k| comp.ti.inputs.iter().find(|t| t.key == k)).map(|t| program(comp, &t.client));
        match prev {
            Some(p) => slog!("text-input", "text input disabled by {}", p),
            None => slog!("text-input", "text input disabled"),
        }
    }
    comp.ti.told_enabled = enabled;
    comp.ti.told_ti = key;
    comp.ti.told_rect = rect;
    crate::jni::up::text_input(enabled, if enabled { &name } else { "" }, rect[0], rect[1], rect[2], rect[3]);
}

fn send_leave(comp: &mut Comp, i: usize) {
    let Some(sid) = comp.ti.inputs[i].entered else { return };
    if let Some(s) = comp.surfaces.get(&sid) {
        comp.ti.inputs[i].res.leave(&s.res);
    }
    let ti = &mut comp.ti.inputs[i];
    ti.entered = None;
    ti.enabled = false;
    ti.has_preedit = false;
}

/// The text-input target may have changed (click, activation, unmap).
pub fn refocus(comp: &mut Comp) {
    let t = super::seat::ime_target(comp);
    if t == comp.ti.target {
        return;
    }
    for i in 0..comp.ti.inputs.len() {
        if comp.ti.inputs[i].entered.is_some() && comp.ti.inputs[i].entered != t {
            send_leave(comp, i);
        }
    }
    comp.ti.target = t;
    if let Some((sid, client, res)) = t.and_then(|s| comp.surfaces.get(&s).map(|x| (s, x.client.clone(), x.res.clone()))) {
        for ti in comp.ti.inputs.iter_mut() {
            if ti.client != client || ti.entered == Some(sid) {
                continue;
            }
            ti.entered = Some(sid);
            ti.res.enter(&res);
        }
    }
    tell_app(comp);
    comp.flush();
}

/// The surface is going away: inputs entered on it are reset without a leave event.
pub fn surface_gone(comp: &mut Comp, sid: Sid) {
    for ti in comp.ti.inputs.iter_mut() {
        if ti.entered == Some(sid) {
            ti.entered = None;
            ti.enabled = false;
            ti.has_preedit = false;
        }
    }
    if comp.ti.target == Some(sid) {
        comp.ti.target = None;
    }
    let told_lost = comp.ti.told_ti.and_then(|k| comp.ti.inputs.iter().find(|t| t.key == k)).map(|t| t.entered.is_none()).unwrap_or(false);
    if told_lost && comp.ti.told_enabled {
        tell_app(comp);
    }
}

// ------------------------------------------------------------------ host side

fn utf8_chars(s: &[u8]) -> usize {
    s.iter().filter(|b| (**b & 0xC0) != 0x80).count()
}

/// Byte offset of UTF-8 character index `chars` (negative = end), clamped to the text.
pub fn utf8_offset(s: &[u8], chars: i32) -> i32 {
    if chars < 0 {
        return s.len() as i32;
    }
    let mut i = 0;
    let mut c = chars;
    while i < s.len() && c > 0 {
        i += 1;
        while i < s.len() && (s[i] & 0xC0) == 0x80 {
            i += 1;
        }
        c -= 1;
    }
    i as i32
}

/// The text up to an embedded NUL (Classic carried NUL-terminated copies).
fn c_text(b: &[u8]) -> &[u8] {
    match b.iter().position(|c| *c == 0) {
        Some(p) => &b[..p],
        None => b,
    }
}

pub fn host_commit(comp: &mut Comp, utf8: &[u8]) {
    let t = c_text(utf8);
    let Some(i) = active_input(comp) else {
        slog!("text-input", "typed text ({} chars) dropped: no program accepts text input", utf8_chars(utf8));
        return;
    };
    let ti = &mut comp.ti.inputs[i];
    if ti.has_preedit {
        ti.res.preedit_string(Some(String::new()), 0, 0);
        ti.has_preedit = false;
    }
    ti.res.commit_string(Some(String::from_utf8_lossy(t).into_owned()));
    ti.res.done(ti.serial);
    let client = ti.client.clone();
    slog!("text-input", "committed {} chars to {}", utf8_chars(utf8), program(comp, &client));
}

pub fn host_preedit(comp: &mut Comp, utf8: &[u8], begin: i32, end: i32) {
    let t = c_text(utf8);
    let Some(i) = active_input(comp) else { return };
    let ti = &mut comp.ti.inputs[i];
    if t.is_empty() && !ti.has_preedit {
        return;
    }
    ti.res.preedit_string(Some(String::from_utf8_lossy(t).into_owned()), utf8_offset(t, begin), utf8_offset(t, end));
    ti.res.done(ti.serial);
    ti.has_preedit = !t.is_empty();
}

pub fn host_delete(comp: &mut Comp, before: i32, after: i32) {
    if before <= 0 && after <= 0 {
        return;
    }
    let before = before.min(64);
    let after = after.min(64);
    if let Some(i) = active_input(comp) {
        let ti = &mut comp.ti.inputs[i];
        if ti.has_preedit {
            ti.res.preedit_string(Some(String::new()), 0, 0);
            ti.res.done(ti.serial);
            ti.has_preedit = false;
        }
    }
    for _ in 0..before.max(0) {
        super::seat::key_event(comp, KEY_BACKSPACE, true);
        super::seat::key_event(comp, KEY_BACKSPACE, false);
    }
    for _ in 0..after.max(0) {
        super::seat::key_event(comp, KEY_DELETE, true);
        super::seat::key_event(comp, KEY_DELETE, false);
    }
    slog!("text-input", "deleted {} before / {} after the caret (as key presses)", before, after);
}

// ------------------------------------------------------------------ dispatch

impl GlobalDispatch<ZwpTextInputManagerV3, ()> for Comp {
    fn bind(_: &mut Comp, _: &DisplayHandle, _: &Client, r: New<ZwpTextInputManagerV3>, _: &(), di: &mut DataInit<'_, Comp>) {
        di.init(r, ());
    }
}

impl Dispatch<ZwpTextInputManagerV3, ()> for Comp {
    fn request(comp: &mut Comp, client: &Client, _: &ZwpTextInputManagerV3, req: zwp_text_input_manager_v3::Request, _: &(), _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        if let zwp_text_input_manager_v3::Request::GetTextInput { id, .. } = req {
            comp.ti.next = comp.ti.next.wrapping_add(1).max(1);
            let key = comp.ti.next;
            let res = di.init(id, TiKey(key));
            let mut ti = TextInput {
                key, res, client: client.id(), entered: None, serial: 0, p_enable: false, p_disable: false, p_rect: None,
                p_content: None, enabled: false, rect: [0; 4], hint: 0, purpose: 0, has_preedit: false,
            };
            if let Some((sid, s)) = comp.ti.target.and_then(|t| comp.surfaces.get(&t).map(|s| (t, s))) {
                if s.client == client.id() {
                    ti.entered = Some(sid);
                    ti.res.enter(&s.res);
                }
            }
            comp.ti.inputs.insert(0, ti);
        }
    }
}

fn wenum_u32<T: Into<u32>>(v: wayland_server::WEnum<T>) -> u32 {
    match v {
        wayland_server::WEnum::Value(x) => x.into(),
        wayland_server::WEnum::Unknown(u) => u,
    }
}

impl Dispatch<ZwpTextInputV3, TiKey> for Comp {
    fn request(comp: &mut Comp, _: &Client, _: &ZwpTextInputV3, req: zwp_text_input_v3::Request, k: &TiKey, _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {
        let Some(i) = comp.ti.inputs.iter().position(|t| t.key == k.0) else { return };
        match req {
            zwp_text_input_v3::Request::Enable => {
                let ti = &mut comp.ti.inputs[i];
                ti.p_enable = true;
                ti.p_disable = false;
            }
            zwp_text_input_v3::Request::Disable => {
                let ti = &mut comp.ti.inputs[i];
                ti.p_disable = true;
                ti.p_enable = false;
            }
            zwp_text_input_v3::Request::SetContentType { hint, purpose } => {
                comp.ti.inputs[i].p_content = Some((wenum_u32(hint), wenum_u32(purpose)));
            }
            zwp_text_input_v3::Request::SetCursorRectangle { x, y, width, height } => {
                comp.ti.inputs[i].p_rect = Some([x, y, width, height]);
            }
            zwp_text_input_v3::Request::Commit => {
                let ti = &mut comp.ti.inputs[i];
                ti.serial = ti.serial.wrapping_add(1);
                if ti.p_enable {
                    ti.enabled = ti.entered.is_some();
                    ti.rect = [0; 4];
                    ti.hint = 0;
                    ti.purpose = 0;
                    ti.has_preedit = false;
                }
                if ti.p_disable {
                    ti.enabled = false;
                    ti.has_preedit = false;
                }
                if let Some(r) = ti.p_rect.take() {
                    ti.rect = r;
                }
                if let Some((h, p)) = ti.p_content.take() {
                    ti.hint = h;
                    ti.purpose = p;
                }
                ti.p_enable = false;
                ti.p_disable = false;
                tell_app(comp);
            }
            _ => {}
        }
    }

    fn destroyed(comp: &mut Comp, _c: ClientId, _: &ZwpTextInputV3, k: &TiKey) {
        comp.ti.inputs.retain(|t| t.key != k.0);
        if comp.ti.told_ti == Some(k.0) {
            comp.ti.told_ti = None;
            comp.ti.told_enabled = false;
            comp.ti.told_rect = [0; 4];
            crate::jni::up::text_input(false, "", 0, 0, 0, 0);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn utf8_offsets_are_byte_positions_of_char_indexes() {
        let s = "aé€😀b".as_bytes();
        assert_eq!(utf8_offset(s, 0), 0);
        assert_eq!(utf8_offset(s, 1), 1);
        assert_eq!(utf8_offset(s, 2), 3);
        assert_eq!(utf8_offset(s, 3), 6);
        assert_eq!(utf8_offset(s, 4), 10);
        assert_eq!(utf8_offset(s, 5), 11);
        assert_eq!(utf8_offset(s, 99), 11);
        assert_eq!(utf8_offset(s, -1), 11);
        assert_eq!(utf8_chars(s), 5);
    }

    #[test]
    fn embedded_nul_truncates_like_classic() {
        assert_eq!(c_text(b"ab\0cd"), b"ab");
        assert_eq!(c_text(b"abc"), b"abc");
    }
}
