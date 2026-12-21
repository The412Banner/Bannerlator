//! wl_data_device_manager v3, zwlr_data_control_manager_v1 v1, ext_data_control_manager_v1 v1: one
//! shared selection, bridged to the Android clipboard (Classic wl_clipboard.c, map R2). Selection only:
//! drag and drop is refused, there is no primary selection.
//!
//! Owner CLIENT = a program's source (its MIME list, passed through untouched and in order), owner HOST =
//! Android text (offered under the 5 text MIMEs). Guest -> Android: the source's text is read once over
//! a pipe (1 MiB cap, 3 s). Android -> guest: the app normally only announces that Android has text;
//! the text is read (onClipboardRequest) when a program actually pastes, its fds wait up to 3 s.

use std::collections::HashMap;
use std::os::fd::{AsFd, AsRawFd, FromRawFd, OwnedFd};

use wayland_protocols::ext::data_control::v1::server::{
    ext_data_control_device_v1::{self, ExtDataControlDeviceV1}, ext_data_control_manager_v1::{self, ExtDataControlManagerV1},
    ext_data_control_offer_v1::{self, ExtDataControlOfferV1}, ext_data_control_source_v1::{self, ExtDataControlSourceV1},
};
use wayland_protocols_wlr::data_control::v1::server::{
    zwlr_data_control_device_v1::{self, ZwlrDataControlDeviceV1}, zwlr_data_control_manager_v1::{self, ZwlrDataControlManagerV1},
    zwlr_data_control_offer_v1::{self, ZwlrDataControlOfferV1}, zwlr_data_control_source_v1::{self, ZwlrDataControlSourceV1},
};
use wayland_server::backend::ClientId;
use wayland_server::protocol::{
    wl_data_device::{self, WlDataDevice}, wl_data_device_manager::{self, WlDataDeviceManager},
    wl_data_offer::{self, WlDataOffer}, wl_data_source::{self, WlDataSource},
};
use wayland_server::{Client, DataInit, Dispatch, DisplayHandle, GlobalDispatch, New, Resource};

use super::Comp;
use crate::reactor::{Src, Tmr};
use crate::slog;

const CLIP_MAX_BYTES: usize = 1024 * 1024;
const READ_TIMEOUT_MS: u64 = 3000;
const WRITE_TIMEOUT_MS: u64 = 5000;
const REQUEST_TIMEOUT_MS: u64 = 3000;
const MAX_MIMES: usize = 64;
const MAX_WAITERS: usize = 16;

/// Offer and read preference.
pub const TEXT_MIMES: [&str; 5] = ["text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "TEXT", "STRING"];

const KIND_READER: u64 = 1 << 56;
const KIND_WRITER: u64 = 2 << 56;
const WAIT_TIMER: u64 = 3 << 56;
const KIND_MASK: u64 = 0xff << 56;

#[derive(Default, Clone, Copy, PartialEq, Eq, Debug)]
enum Owner {
    #[default]
    None,
    Client,
    Host,
}

/// User data of a data source (any of the three protocols).
pub struct SrcKey(u32);
/// User data of a data device.
pub struct DevKey(u32);
/// User data of an offer: the selection generation it describes.
pub struct OfferGen(u32);

enum SrcRes {
    Wl(WlDataSource),
    Wlr(ZwlrDataControlSourceV1),
    Ext(ExtDataControlSourceV1),
}

struct Source {
    res: SrcRes,
    mimes: Vec<String>,
}

impl Source {
    fn send(&self, mime: &str, fd: &OwnedFd) {
        match &self.res {
            SrcRes::Wl(r) => r.send(mime.to_string(), fd.as_fd()),
            SrcRes::Wlr(r) => r.send(mime.to_string(), fd.as_fd()),
            SrcRes::Ext(r) => r.send(mime.to_string(), fd.as_fd()),
        }
    }
    fn cancelled(&self) {
        match &self.res {
            SrcRes::Wl(r) => r.cancelled(),
            SrcRes::Wlr(r) => r.cancelled(),
            SrcRes::Ext(r) => r.cancelled(),
        }
    }
}

enum DevRes {
    Wl(WlDataDevice),
    Wlr(ZwlrDataControlDeviceV1),
    Ext(ExtDataControlDeviceV1),
}

struct Device {
    key: u32,
    res: DevRes,
    client: Option<ClientId>,
}

impl Device {
    fn is_control(&self) -> bool {
        !matches!(self.res, DevRes::Wl(_))
    }
}

struct Reader {
    id: u64,
    fd: OwnedFd,
    buf: Vec<u8>,
    mime: String,
}

struct Writer {
    fd: OwnedFd,
    data: Vec<u8>,
    off: usize,
}

#[derive(Default)]
pub struct ClipState {
    owner: Owner,
    gen: u32,
    src: Option<u32>,
    sources: HashMap<u32, Source>,
    next_src: u32,
    /// Newest first (Classic inserts at the list head).
    devices: Vec<Device>,
    next_dev: u32,
    kb_client: Option<ClientId>,
    host_text: Vec<u8>,
    host_pending: bool,
    waiters: Vec<OwnedFd>,
    reader: Option<Reader>,
    writers: HashMap<u64, Writer>,
    next_id: u64,
    last_guest: Option<Vec<u8>>,
}

pub fn init(dh: &DisplayHandle) {
    dh.create_global::<Comp, WlDataDeviceManager, ()>(3, ());
    dh.create_global::<Comp, ZwlrDataControlManagerV1, ()>(1, ());
    dh.create_global::<Comp, ExtDataControlManagerV1, ()>(1, ());
}

// ------------------------------------------------------------------ helpers

pub fn is_text_mime(m: &str) -> bool {
    TEXT_MIMES.contains(&m)
}

/// The first text MIME (in preference order) the source offers.
pub fn source_text_mime(mimes: &[String]) -> Option<&String> {
    TEXT_MIMES.iter().find_map(|t| mimes.iter().find(|m| m.as_str() == *t))
}

fn next_id(comp: &mut Comp, kind: u64) -> u64 {
    comp.clip.next_id = (comp.clip.next_id + 1) & !KIND_MASK;
    kind | comp.clip.next_id
}

fn set_nonblock(fd: i32) {
    // SAFETY: plain fcntl on a valid fd we own.
    unsafe {
        let fl = libc::fcntl(fd, libc::F_GETFL);
        if fl >= 0 {
            libc::fcntl(fd, libc::F_SETFL, fl | libc::O_NONBLOCK);
        }
    }
}

fn errno() -> i32 {
    std::io::Error::last_os_error().raw_os_error().unwrap_or(0)
}

// ------------------------------------------------------------------ host -> client writer

/// true = finished (all written or the reader is gone), false = would block.
fn writer_pump(w: &mut Writer) -> bool {
    while w.off < w.data.len() {
        let rest = &w.data[w.off..];
        // SAFETY: writing from our buffer into the client's fd.
        let n = unsafe { libc::write(w.fd.as_raw_fd(), rest.as_ptr() as *const libc::c_void, rest.len()) };
        if n > 0 {
            w.off += n as usize;
            continue;
        }
        let e = errno();
        if n < 0 && (e == libc::EAGAIN || e == libc::EWOULDBLOCK) {
            return false;
        }
        if n < 0 && e == libc::EINTR {
            continue;
        }
        break;
    }
    true
}

fn writer_start(comp: &mut Comp, fd: OwnedFd, data: &[u8]) {
    set_nonblock(fd.as_raw_fd());
    let mut w = Writer { fd, data: data.to_vec(), off: 0 };
    if writer_pump(&mut w) {
        return;
    }
    let id = next_id(comp, KIND_WRITER);
    comp.reactor.add_fd(w.fd.as_raw_fd(), libc::POLLOUT, Src::Clip(id));
    comp.reactor.set_timer_in(Tmr::Clip(id), WRITE_TIMEOUT_MS);
    comp.clip.writers.insert(id, w);
}

fn writer_free(comp: &mut Comp, id: u64) {
    comp.reactor.remove_fd(Src::Clip(id));
    comp.reactor.cancel(Tmr::Clip(id));
    comp.clip.writers.remove(&id);
}

// ------------------------------------------------------------------ pending host text

fn waiters_close(comp: &mut Comp) {
    comp.clip.waiters.clear();
    comp.reactor.cancel(Tmr::Clip(WAIT_TIMER));
}

fn waiters_serve(comp: &mut Comp) {
    let w = std::mem::take(&mut comp.clip.waiters);
    let text = comp.clip.host_text.clone();
    for fd in w {
        writer_start(comp, fd, &text);
    }
    comp.reactor.cancel(Tmr::Clip(WAIT_TIMER));
}

/// Drop the HOST text and any pastes still waiting for it.
fn host_clear(comp: &mut Comp) {
    comp.clip.host_text.clear();
    comp.clip.host_pending = false;
    waiters_close(comp);
}

/// A program wants the pending text: park its fd and ask the app once.
fn host_wait(comp: &mut Comp, fd: OwnedFd) {
    if comp.clip.waiters.len() >= MAX_WAITERS {
        return;
    }
    comp.clip.waiters.push(fd);
    if comp.clip.waiters.len() > 1 {
        return;
    }
    comp.reactor.set_timer_in(Tmr::Clip(WAIT_TIMER), REQUEST_TIMEOUT_MS);
    crate::jni::up::clipboard_request();
}

// ------------------------------------------------------------------ client -> host reader

fn reader_free(comp: &mut Comp) {
    if let Some(r) = comp.clip.reader.take() {
        comp.reactor.remove_fd(Src::Clip(r.id));
        comp.reactor.cancel(Tmr::Clip(r.id));
    }
}

fn reader_finish(comp: &mut Comp) {
    let Some(r) = comp.clip.reader.take() else { return };
    comp.reactor.remove_fd(Src::Clip(r.id));
    comp.reactor.cancel(Tmr::Clip(r.id));
    if !r.buf.is_empty() {
        slog!("clipboard", "guest copied {} bytes ({})", r.buf.len(), r.mime);
        crate::jni::up::clipboard_text(&r.buf);
        comp.clip.last_guest = Some(r.buf);
    } else {
        slog!("clipboard", "guest copied an empty text; Android clipboard left alone");
    }
}

fn on_reader_readable(comp: &mut Comp, revents: i16) {
    loop {
        let Some(r) = comp.clip.reader.as_mut() else { return };
        if r.buf.len() >= CLIP_MAX_BYTES {
            slog!("clipboard", "guest text exceeds {} bytes; dropped", CLIP_MAX_BYTES);
            reader_free(comp);
            return;
        }
        let chunk = (CLIP_MAX_BYTES - r.buf.len()).min(65536);
        let old = r.buf.len();
        r.buf.resize(old + chunk, 0);
        // SAFETY: reading into the `chunk` bytes just reserved at the end of our buffer.
        let n = unsafe { libc::read(r.fd.as_raw_fd(), r.buf.as_mut_ptr().add(old) as *mut libc::c_void, chunk) };
        let e = errno();
        r.buf.truncate(old + n.max(0) as usize);
        if n > 0 {
            continue;
        }
        if n == 0 {
            reader_finish(comp);
            return;
        }
        if e == libc::EAGAIN || e == libc::EWOULDBLOCK {
            if revents & libc::POLLHUP != 0 {
                reader_finish(comp);
            }
            return;
        }
        if e == libc::EINTR {
            continue;
        }
        reader_free(comp);
        return;
    }
}

/// Ask the current client source for its text, once.
fn read_client_text(comp: &mut Comp) {
    reader_free(comp);
    let Some(key) = comp.clip.src else { return };
    let Some(mime) = comp.clip.sources.get(&key).and_then(|s| source_text_mime(&s.mimes)).cloned() else { return };
    let mut p = [-1i32; 2];
    // SAFETY: valid out array.
    if unsafe { libc::pipe2(p.as_mut_ptr(), libc::O_CLOEXEC) } != 0 {
        return;
    }
    // SAFETY: fresh fds from pipe2, owned from here on.
    let (rd, wr) = unsafe { (OwnedFd::from_raw_fd(p[0]), OwnedFd::from_raw_fd(p[1])) };
    set_nonblock(rd.as_raw_fd()); // our end only; the client writes blocking
    let id = next_id(comp, KIND_READER);
    comp.reactor.add_fd(rd.as_raw_fd(), libc::POLLIN, Src::Clip(id));
    comp.reactor.set_timer_in(Tmr::Clip(id), READ_TIMEOUT_MS);
    comp.clip.reader = Some(Reader { id, fd: rd, buf: Vec::new(), mime: mime.clone() });
    if let Some(s) = comp.clip.sources.get(&key) {
        s.send(&mime, &wr);
    }
    drop(wr);
    comp.flush();
}

// ------------------------------------------------------------------ offers

fn offer_receive(comp: &mut Comp, client: &Client, gen: u32, mime: &str, fd: OwnedFd) {
    if gen != comp.clip.gen {
        return; // stale offer
    }
    match comp.clip.owner {
        Owner::Host => {
            if is_text_mime(mime) && comp.clip.host_pending {
                slog!("clipboard", "{} pastes; reading Android's clipboard", comp.client_name(&client.id()));
                host_wait(comp, fd);
            } else if is_text_mime(mime) {
                slog!("clipboard", "Android clipboard \u{2192} guest ({} bytes) for {}", comp.clip.host_text.len(), comp.client_name(&client.id()));
                let text = comp.clip.host_text.clone();
                writer_start(comp, fd, &text);
            }
        }
        Owner::Client => {
            if let Some(s) = comp.clip.src.and_then(|k| comp.clip.sources.get(&k)) {
                s.send(mime, &fd);
                drop(fd);
                comp.flush();
            }
        }
        Owner::None => {}
    }
}

/// Tell one device what the selection is now (a fresh offer, or nothing).
fn device_send_selection(comp: &mut Comp, idx: usize) {
    let dh = comp.dh.clone();
    let Some(d) = comp.clip.devices.get(idx) else { return };
    if comp.clip.owner == Owner::None {
        match &d.res {
            DevRes::Wl(r) => r.selection(None),
            DevRes::Wlr(r) => r.selection(None),
            DevRes::Ext(r) => r.selection(None),
        }
        return;
    }
    let mimes: Vec<String> = match (comp.clip.owner, comp.clip.src.and_then(|k| comp.clip.sources.get(&k))) {
        (Owner::Client, Some(s)) => s.mimes.clone(),
        _ => TEXT_MIMES.iter().map(|m| m.to_string()).collect(),
    };
    let gen = comp.clip.gen;
    match &d.res {
        DevRes::Wl(r) => {
            let Some(c) = r.client() else { return };
            let Ok(o) = c.create_resource::<WlDataOffer, OfferGen, Comp>(&dh, r.version(), OfferGen(gen)) else { return };
            r.data_offer(&o);
            for m in mimes {
                o.offer(m);
            }
            r.selection(Some(&o));
        }
        DevRes::Wlr(r) => {
            let Some(c) = r.client() else { return };
            let Ok(o) = c.create_resource::<ZwlrDataControlOfferV1, OfferGen, Comp>(&dh, 1, OfferGen(gen)) else { return };
            r.data_offer(&o);
            for m in mimes {
                o.offer(m);
            }
            r.selection(Some(&o));
        }
        DevRes::Ext(r) => {
            let Some(c) = r.client() else { return };
            let Ok(o) = c.create_resource::<ExtDataControlOfferV1, OfferGen, Comp>(&dh, 1, OfferGen(gen)) else { return };
            r.data_offer(&o);
            for m in mimes {
                o.offer(m);
            }
            r.selection(Some(&o));
        }
    }
}

/// The selection changed: every data-control device hears it; wl_data_devices only of the client with
/// keyboard focus.
fn broadcast_selection(comp: &mut Comp) {
    comp.clip.gen = comp.clip.gen.wrapping_add(1);
    for i in 0..comp.clip.devices.len() {
        let d = &comp.clip.devices[i];
        if d.is_control() || (comp.clip.kb_client.is_some() && d.client == comp.clip.kb_client) {
            device_send_selection(comp, i);
        }
    }
    comp.flush();
}

/// wl_data_device selection follows keyboard focus.
pub fn keyboard_focus(comp: &mut Comp, client: &ClientId) {
    if comp.clip.kb_client.as_ref() == Some(client) {
        return;
    }
    comp.clip.kb_client = Some(client.clone());
    for i in 0..comp.clip.devices.len() {
        let d = &comp.clip.devices[i];
        if !d.is_control() && d.client.as_ref() == Some(client) {
            device_send_selection(comp, i);
        }
    }
}

pub fn client_gone(comp: &mut Comp, client: &ClientId) {
    if comp.clip.kb_client.as_ref() == Some(client) {
        comp.clip.kb_client = None;
    }
}

// ------------------------------------------------------------------ sources and devices

fn source_destroyed(comp: &mut Comp, client: &ClientId, key: u32) {
    if comp.clip.src == Some(key) {
        comp.clip.src = None;
        comp.clip.owner = Owner::None;
        reader_free(comp);
        slog!("clipboard", "{} withdrew its clipboard contents", comp.client_name(client));
        broadcast_selection(comp);
    }
    comp.clip.sources.remove(&key);
}

fn source_offer(comp: &mut Comp, key: u32, mime: String) {
    if let Some(s) = comp.clip.sources.get_mut(&key) {
        if s.mimes.len() < MAX_MIMES {
            s.mimes.push(mime);
        }
    }
}

fn new_source(comp: &mut Comp) -> u32 {
    comp.clip.next_src = comp.clip.next_src.wrapping_add(1).max(1);
    comp.clip.next_src
}

fn add_source(comp: &mut Comp, key: u32, res: SrcRes) {
    comp.clip.sources.insert(key, Source { res, mimes: Vec::new() });
}

fn add_device(comp: &mut Comp, client: &Client, key: u32, res: DevRes) {
    let control = !matches!(res, DevRes::Wl(_));
    comp.clip.devices.insert(0, Device { key, res, client: Some(client.id()) });
    if control || comp.clip.kb_client.as_ref() == Some(&client.id()) {
        device_send_selection(comp, 0);
    }
}

fn new_device(comp: &mut Comp) -> u32 {
    comp.clip.next_dev = comp.clip.next_dev.wrapping_add(1).max(1);
    comp.clip.next_dev
}

fn device_destroyed(comp: &mut Comp, key: u32) {
    comp.clip.devices.retain(|d| d.key != key);
}

/// Cancel a source given to start_drag / set_primary_selection unless it is the selection.
fn cancel_unless_selection(comp: &mut Comp, key: Option<u32>) {
    if let Some(k) = key {
        if comp.clip.src != Some(k) {
            if let Some(s) = comp.clip.sources.get(&k) {
                s.cancelled();
            }
        }
    }
}

fn mime_list_text(mimes: &[String]) -> String {
    let mut list = String::new();
    for m in mimes {
        if list.len() >= 150 {
            break;
        }
        if m.starts_with("application/x.winewayland") {
            continue;
        }
        if !list.is_empty() {
            list.push_str(", ");
        }
        list.push_str(m);
    }
    list.chars().take(199).collect()
}

/// A device set (or cleared) the selection.
fn set_selection(comp: &mut Comp, client: &Client, key: Option<u32>) {
    let key = key.filter(|k| comp.clip.sources.contains_key(k));
    if key.is_some() && key == comp.clip.src {
        return;
    }
    if let Some(old) = comp.clip.src {
        if Some(old) != key {
            if let Some(s) = comp.clip.sources.get(&old) {
                s.cancelled();
            }
        }
    }
    reader_free(comp);
    host_clear(comp);
    comp.clip.src = key;
    comp.clip.owner = if key.is_some() { Owner::Client } else { Owner::None };
    let name = comp.client_name(&client.id());
    match key.and_then(|k| comp.clip.sources.get(&k)) {
        Some(s) => {
            let list = mime_list_text(&s.mimes);
            slog!("clipboard", "selection set by {} ({})", name, if list.is_empty() { "no mime types" } else { &list });
        }
        None => slog!("clipboard", "{} cleared the clipboard", name),
    }
    broadcast_selection(comp);
    read_client_text(comp);
}

// ------------------------------------------------------------------ host side

/// What Android's clipboard text means for the selection (pure decision, see host_text).
#[derive(Debug, PartialEq, Eq)]
pub enum HostTextAction {
    /// The answer to a paste: serve the waiters, offers stay valid.
    AnswerPaste,
    /// The answer to a paste, but Android has no text: clear.
    AnswerEmpty,
    /// Our own copy coming back, or the text the guest already has: not a change.
    Ignore,
    /// New HOST selection (or cleared when empty).
    Replace,
}

pub fn host_text_action(owner_host: bool, pending: bool, last_guest: Option<&[u8]>, host_text: &[u8], new: &[u8]) -> HostTextAction {
    if owner_host && pending {
        return if new.is_empty() { HostTextAction::AnswerEmpty } else { HostTextAction::AnswerPaste };
    }
    if !new.is_empty() && last_guest == Some(new) {
        return HostTextAction::Ignore;
    }
    if !new.is_empty() && owner_host && host_text == new {
        return HostTextAction::Ignore;
    }
    HostTextAction::Replace
}

/// Android's clipboard text (compositor thread, via the host queue).
pub fn host_text(comp: &mut Comp, utf8: Vec<u8>) {
    let act = host_text_action(comp.clip.owner == Owner::Host, comp.clip.host_pending, comp.clip.last_guest.as_deref(), &comp.clip.host_text, &utf8);
    match act {
        HostTextAction::AnswerPaste => {
            comp.clip.host_pending = false;
            let n = utf8.len();
            comp.clip.host_text = utf8;
            slog!("clipboard", "Android clipboard \u{2192} guest ({} bytes) for {} paste(s)", n, comp.clip.waiters.len());
            waiters_serve(comp);
        }
        HostTextAction::AnswerEmpty => {
            comp.clip.host_pending = false;
            host_clear(comp);
            comp.clip.owner = Owner::None;
            slog!("clipboard", "Android clipboard has no text; selection cleared");
            broadcast_selection(comp);
        }
        HostTextAction::Ignore => {}
        HostTextAction::Replace => {
            if let Some(k) = comp.clip.src.take() {
                if let Some(s) = comp.clip.sources.get(&k) {
                    s.cancelled();
                }
            }
            reader_free(comp);
            host_clear(comp);
            let n = utf8.len();
            comp.clip.owner = if n > 0 { Owner::Host } else { Owner::None };
            comp.clip.host_text = utf8;
            if n > 0 {
                slog!("clipboard", "Android clipboard \u{2192} guest ({} bytes)", n);
            } else {
                slog!("clipboard", "Android clipboard cleared ({} bytes)", n);
            }
            broadcast_selection(comp);
        }
    }
}

/// Android's clipboard has (new) text, not read yet: offer it, read it when a program pastes.
pub fn host_pending(comp: &mut Comp) {
    if let Some(k) = comp.clip.src.take() {
        if let Some(s) = comp.clip.sources.get(&k) {
            s.cancelled();
        }
    }
    reader_free(comp);
    host_clear(comp);
    comp.clip.host_pending = true;
    comp.clip.owner = Owner::Host;
    slog!("clipboard", "Android clipboard has text; offered to the guest unread");
    broadcast_selection(comp);
}

// ------------------------------------------------------------------ event loop

pub fn on_fd(comp: &mut Comp, id: u64, revents: i16) {
    match id & KIND_MASK {
        KIND_READER => {
            if comp.clip.reader.as_ref().map(|r| r.id) == Some(id) {
                on_reader_readable(comp, revents);
            } else {
                comp.reactor.remove_fd(Src::Clip(id));
            }
        }
        KIND_WRITER => {
            let done = match comp.clip.writers.get_mut(&id) {
                Some(w) => revents & (libc::POLLERR | libc::POLLHUP | libc::POLLNVAL) != 0 || writer_pump(w),
                None => true,
            };
            if done {
                writer_free(comp, id);
            }
        }
        _ => comp.reactor.remove_fd(Src::Clip(id)),
    }
}

pub fn on_timer(comp: &mut Comp, id: u64) {
    match id & KIND_MASK {
        KIND_READER => {
            let n = comp.clip.reader.as_ref().filter(|r| r.id == id).map(|r| r.buf.len());
            if let Some(n) = n {
                slog!("clipboard", "timed out reading the guest's clipboard text ({} bytes so far)", n);
                reader_free(comp);
            }
        }
        KIND_WRITER => {
            if comp.clip.writers.contains_key(&id) {
                slog!("clipboard", "a program never read the clipboard text it asked for; giving up");
                writer_free(comp, id);
            }
        }
        WAIT_TIMER => {
            slog!("clipboard", "the app never sent Android's clipboard text; {} paste(s) get nothing", comp.clip.waiters.len());
            waiters_close(comp);
        }
        _ => {}
    }
}

// ------------------------------------------------------------------ wl_data_device_manager

impl GlobalDispatch<WlDataDeviceManager, ()> for Comp {
    fn bind(_: &mut Comp, _: &DisplayHandle, _: &Client, r: New<WlDataDeviceManager>, _: &(), di: &mut DataInit<'_, Comp>) {
        di.init(r, ());
    }
}

impl Dispatch<WlDataDeviceManager, ()> for Comp {
    fn request(comp: &mut Comp, client: &Client, _: &WlDataDeviceManager, req: wl_data_device_manager::Request, _: &(), _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        match req {
            wl_data_device_manager::Request::CreateDataSource { id } => {
                let k = new_source(comp);
                let r = di.init(id, SrcKey(k));
                add_source(comp, k, SrcRes::Wl(r));
            }
            wl_data_device_manager::Request::GetDataDevice { id, .. } => {
                let k = new_device(comp);
                let r = di.init(id, DevKey(k));
                add_device(comp, client, k, DevRes::Wl(r));
            }
            _ => {}
        }
    }
}

impl Dispatch<WlDataSource, SrcKey> for Comp {
    fn request(comp: &mut Comp, _: &Client, _: &WlDataSource, req: wl_data_source::Request, k: &SrcKey, _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {
        if let wl_data_source::Request::Offer { mime_type } = req {
            source_offer(comp, k.0, mime_type);
        }
    }
    fn destroyed(comp: &mut Comp, c: ClientId, _: &WlDataSource, k: &SrcKey) {
        source_destroyed(comp, &c, k.0);
    }
}

impl Dispatch<WlDataDevice, DevKey> for Comp {
    fn request(comp: &mut Comp, client: &Client, _: &WlDataDevice, req: wl_data_device::Request, _: &DevKey, _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {
        match req {
            wl_data_device::Request::StartDrag { source, .. } => {
                slog!("clipboard", "{} started a drag and drop; not supported, cancelled", comp.client_name(&client.id()));
                let k = source.as_ref().and_then(|s| s.data::<SrcKey>()).map(|k| k.0);
                cancel_unless_selection(comp, k);
            }
            wl_data_device::Request::SetSelection { source, .. } => {
                let k = source.as_ref().and_then(|s| s.data::<SrcKey>()).map(|k| k.0);
                set_selection(comp, client, k);
            }
            _ => {}
        }
    }
    fn destroyed(comp: &mut Comp, _c: ClientId, _: &WlDataDevice, k: &DevKey) {
        device_destroyed(comp, k.0);
    }
}

impl Dispatch<WlDataOffer, OfferGen> for Comp {
    fn request(comp: &mut Comp, client: &Client, _: &WlDataOffer, req: wl_data_offer::Request, g: &OfferGen, _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {
        if let wl_data_offer::Request::Receive { mime_type, fd } = req {
            offer_receive(comp, client, g.0, &mime_type, fd);
        }
    }
}

// ------------------------------------------------------------------ zwlr_data_control_v1

impl GlobalDispatch<ZwlrDataControlManagerV1, ()> for Comp {
    fn bind(_: &mut Comp, _: &DisplayHandle, _: &Client, r: New<ZwlrDataControlManagerV1>, _: &(), di: &mut DataInit<'_, Comp>) {
        di.init(r, ());
    }
}

impl Dispatch<ZwlrDataControlManagerV1, ()> for Comp {
    fn request(comp: &mut Comp, client: &Client, _: &ZwlrDataControlManagerV1, req: zwlr_data_control_manager_v1::Request, _: &(), _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        match req {
            zwlr_data_control_manager_v1::Request::CreateDataSource { id } => {
                let k = new_source(comp);
                let r = di.init(id, SrcKey(k));
                add_source(comp, k, SrcRes::Wlr(r));
            }
            zwlr_data_control_manager_v1::Request::GetDataDevice { id, .. } => {
                let k = new_device(comp);
                let r = di.init(id, DevKey(k));
                add_device(comp, client, k, DevRes::Wlr(r));
            }
            _ => {}
        }
    }
}

impl Dispatch<ZwlrDataControlSourceV1, SrcKey> for Comp {
    fn request(comp: &mut Comp, _: &Client, _: &ZwlrDataControlSourceV1, req: zwlr_data_control_source_v1::Request, k: &SrcKey, _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {
        if let zwlr_data_control_source_v1::Request::Offer { mime_type } = req {
            source_offer(comp, k.0, mime_type);
        }
    }
    fn destroyed(comp: &mut Comp, c: ClientId, _: &ZwlrDataControlSourceV1, k: &SrcKey) {
        source_destroyed(comp, &c, k.0);
    }
}

impl Dispatch<ZwlrDataControlDeviceV1, DevKey> for Comp {
    fn request(comp: &mut Comp, client: &Client, _: &ZwlrDataControlDeviceV1, req: zwlr_data_control_device_v1::Request, _: &DevKey, _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {
        match req {
            zwlr_data_control_device_v1::Request::SetSelection { source } => {
                let k = source.as_ref().and_then(|s| s.data::<SrcKey>()).map(|k| k.0);
                set_selection(comp, client, k);
            }
            zwlr_data_control_device_v1::Request::SetPrimarySelection { source } => {
                let k = source.as_ref().and_then(|s| s.data::<SrcKey>()).map(|k| k.0);
                cancel_unless_selection(comp, k);
            }
            _ => {}
        }
    }
    fn destroyed(comp: &mut Comp, _c: ClientId, _: &ZwlrDataControlDeviceV1, k: &DevKey) {
        device_destroyed(comp, k.0);
    }
}

impl Dispatch<ZwlrDataControlOfferV1, OfferGen> for Comp {
    fn request(comp: &mut Comp, client: &Client, _: &ZwlrDataControlOfferV1, req: zwlr_data_control_offer_v1::Request, g: &OfferGen, _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {
        if let zwlr_data_control_offer_v1::Request::Receive { mime_type, fd } = req {
            offer_receive(comp, client, g.0, &mime_type, fd);
        }
    }
}

// ------------------------------------------------------------------ ext_data_control_v1

impl GlobalDispatch<ExtDataControlManagerV1, ()> for Comp {
    fn bind(_: &mut Comp, _: &DisplayHandle, _: &Client, r: New<ExtDataControlManagerV1>, _: &(), di: &mut DataInit<'_, Comp>) {
        di.init(r, ());
    }
}

impl Dispatch<ExtDataControlManagerV1, ()> for Comp {
    fn request(comp: &mut Comp, client: &Client, _: &ExtDataControlManagerV1, req: ext_data_control_manager_v1::Request, _: &(), _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        match req {
            ext_data_control_manager_v1::Request::CreateDataSource { id } => {
                let k = new_source(comp);
                let r = di.init(id, SrcKey(k));
                add_source(comp, k, SrcRes::Ext(r));
            }
            ext_data_control_manager_v1::Request::GetDataDevice { id, .. } => {
                let k = new_device(comp);
                let r = di.init(id, DevKey(k));
                add_device(comp, client, k, DevRes::Ext(r));
            }
            _ => {}
        }
    }
}

impl Dispatch<ExtDataControlSourceV1, SrcKey> for Comp {
    fn request(comp: &mut Comp, _: &Client, _: &ExtDataControlSourceV1, req: ext_data_control_source_v1::Request, k: &SrcKey, _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {
        if let ext_data_control_source_v1::Request::Offer { mime_type } = req {
            source_offer(comp, k.0, mime_type);
        }
    }
    fn destroyed(comp: &mut Comp, c: ClientId, _: &ExtDataControlSourceV1, k: &SrcKey) {
        source_destroyed(comp, &c, k.0);
    }
}

impl Dispatch<ExtDataControlDeviceV1, DevKey> for Comp {
    fn request(comp: &mut Comp, client: &Client, _: &ExtDataControlDeviceV1, req: ext_data_control_device_v1::Request, _: &DevKey, _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {
        match req {
            ext_data_control_device_v1::Request::SetSelection { source } => {
                let k = source.as_ref().and_then(|s| s.data::<SrcKey>()).map(|k| k.0);
                set_selection(comp, client, k);
            }
            ext_data_control_device_v1::Request::SetPrimarySelection { source } => {
                let k = source.as_ref().and_then(|s| s.data::<SrcKey>()).map(|k| k.0);
                cancel_unless_selection(comp, k);
            }
            _ => {}
        }
    }
    fn destroyed(comp: &mut Comp, _c: ClientId, _: &ExtDataControlDeviceV1, k: &DevKey) {
        device_destroyed(comp, k.0);
    }
}

impl Dispatch<ExtDataControlOfferV1, OfferGen> for Comp {
    fn request(comp: &mut Comp, client: &Client, _: &ExtDataControlOfferV1, req: ext_data_control_offer_v1::Request, g: &OfferGen, _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {
        if let ext_data_control_offer_v1::Request::Receive { mime_type, fd } = req {
            offer_receive(comp, client, g.0, &mime_type, fd);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn v(l: &[&str]) -> Vec<String> {
        l.iter().map(|s| s.to_string()).collect()
    }

    #[test]
    fn text_mime_preference_follows_classic_order() {
        assert_eq!(source_text_mime(&v(&["STRING", "text/plain", "image/png"])).map(|s| s.as_str()), Some("text/plain"));
        assert_eq!(source_text_mime(&v(&["TEXT", "UTF8_STRING"])).map(|s| s.as_str()), Some("UTF8_STRING"));
        assert_eq!(source_text_mime(&v(&["application/x.winewayland.tag", "image/png"])), None);
        assert!(is_text_mime("text/plain;charset=utf-8") && !is_text_mime("text/html"));
    }

    #[test]
    fn mime_log_hides_winewayland_tags() {
        let l = mime_list_text(&v(&["application/x.winewayland.tag", "text/plain", "UTF8_STRING"]));
        assert_eq!(l, "text/plain, UTF8_STRING");
    }

    #[test]
    fn host_text_echo_guards() {
        assert_eq!(host_text_action(true, true, None, b"", b"hi"), HostTextAction::AnswerPaste);
        assert_eq!(host_text_action(true, true, None, b"", b""), HostTextAction::AnswerEmpty);
        assert_eq!(host_text_action(false, false, Some(b"guest"), b"", b"guest"), HostTextAction::Ignore);
        assert_eq!(host_text_action(true, false, None, b"same", b"same"), HostTextAction::Ignore);
        assert_eq!(host_text_action(false, false, Some(b"guest"), b"", b"other"), HostTextAction::Replace);
        assert_eq!(host_text_action(true, false, None, b"old", b""), HostTextAction::Replace);
    }
}
