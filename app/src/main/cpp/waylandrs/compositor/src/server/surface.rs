//! wl_compositor, wl_surface, wl_region, wl_subcompositor/wl_subsurface, wp_viewporter, buffer
//! records (dma-buf / gralloc / shm), the FPS limiter's release cadence and the copy path's frames in
//! flight. Classic: compositor.c:252-1812.

use std::collections::HashMap;
use std::os::fd::{AsRawFd, OwnedFd};
use std::sync::atomic::Ordering::Relaxed;
use std::sync::Mutex;

use wayland_protocols::wp::presentation_time::server::wp_presentation_feedback::{Kind, WpPresentationFeedback};
use wayland_protocols::wp::viewporter::server::{wp_viewport, wp_viewport::WpViewport, wp_viewporter, wp_viewporter::WpViewporter};
use wayland_server::protocol::{
    wl_buffer::{self, WlBuffer}, wl_callback::WlCallback, wl_compositor::{self, WlCompositor},
    wl_region::{self, WlRegion}, wl_subcompositor::{self, WlSubcompositor}, wl_subsurface::{self, WlSubsurface},
    wl_surface::{self, WlSurface},
};
use wayland_server::backend::ClientId;
use wayland_server::{Client, DataInit, Dispatch, DisplayHandle, GlobalDispatch, New, Resource};

use super::{ahb, color, Comp};
use crate::cfg;
use crate::present::ImgId;
use crate::reactor::{Src, Tmr};
use crate::slog;

pub type Sid = u32;
pub type BufKey = u32;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Role {
    None,
    Toplevel,
    Subsurface,
    Desktop,
    Cursor,
    Popup,
}

/// User data of a wl_surface and of every object that refers to one surface.
#[derive(Debug, Clone, Copy)]
pub struct SurfRef(pub Sid);

/// A presentation answer owed for a frame: wp_presentation feedback, or a banner_present present id.
pub enum Feedback {
    Wp(WpPresentationFeedback),
    Bp { chain: u32, id: u64 },
}

impl Feedback {
    pub fn discard(self, comp: &mut Comp) {
        match self {
            Feedback::Wp(f) => f.discarded(),
            Feedback::Bp { chain, id } => super::bpresent::send_presented(comp, chain, id, bwl_common::time::now_ns() as i64, 4),
        }
    }
    pub fn presented(self, comp: &mut Comp, t: i64, flags: u32) {
        match self {
            Feedback::Wp(f) => {
                let sec = (t / 1_000_000_000) as u64;
                let nsec = (t % 1_000_000_000) as u32;
                f.presented((sec >> 32) as u32, sec as u32, nsec, cfg::nominal_refresh_ns(), 0, 0, Kind::Vsync);
            }
            Feedback::Bp { chain, id } => super::bpresent::send_presented(comp, chain, id, t, flags),
        }
    }
}

#[derive(Default, Clone, Copy)]
pub struct Region {
    pub set: bool,
    pub exact: bool,
    pub x: i32,
    pub y: i32,
    pub w: i32,
    pub h: i32,
}

pub struct Surface {
    pub res: WlSurface,
    pub client: ClientId,
    pub pending_buffer: Option<WlBuffer>,
    pub pending_attach: bool,
    pub pending_src_set: bool,
    pub pending_dst_set: bool,
    pub pending_src: [f32; 4],
    pub pending_dst: [i32; 2],
    pub pending_frames: Vec<WlCallback>,
    pub pending_feedback: Vec<Feedback>,
    pub shm_img: Option<ImgId>,
    pub dmabuf_res: Option<WlBuffer>,
    pub dmabuf: Option<BufKey>,
    pub buf_w: i32,
    pub buf_h: i32,
    pub has_content: bool,
    pub buf_alpha: bool,
    pub opaque: [i32; 4],
    pub pending_opaque: [i32; 4],
    pub pending_opaque_set: bool,
    pub src_set: bool,
    pub dst_set: bool,
    pub src: [f32; 4],
    pub dst: [i32; 2],
    pub frames: Vec<WlCallback>,
    pub feedback: Vec<Feedback>,
    pub drawn: bool,
    pub dmabuf_shown: bool,
    pub next_release_ns: i64,
    pub releases_pending: i32,
    pub role: Role,
    pub xdg_surface: Option<wayland_protocols::xdg::shell::server::xdg_surface::XdgSurface>,
    pub xdg_toplevel: Option<wayland_protocols::xdg::shell::server::xdg_toplevel::XdgToplevel>,
    pub viewport: Option<WpViewport>,
    pub mapped: bool,
    pub x: i32,
    pub y: i32,
    pub placed: bool,
    pub hwnd: u32,
    pub parent: Option<Sid>,
    pub subsurface: Option<WlSubsurface>,
    pub children: Vec<Sid>,
    pub sub_x: i32,
    pub sub_y: i32,
    pub sub_pending_x: i32,
    pub sub_pending_y: i32,
    pub sub_pending: bool,
    pub sub_sync: bool,
    pub hud_frame: bool,
    pub gfx_api: String,
    pub below_parent: bool,
    pub fullscreen: bool,
    pub geom: [i32; 4],
    pub pending_geom: [i32; 4],
    pub geom_set: bool,
    pub pending_geom_set: bool,
    pub acked_serial: u32,
    pub xdg_popup: Option<wayland_protocols::xdg::shell::server::xdg_popup::XdgPopup>,
    pub popup_parent: Option<Sid>,
    pub popup_rel: [i32; 4],
    pub popup_next: [i32; 4],
    pub popup_next_serial: u32,
    pub popup_has_next: bool,
    pub popup_dismissed: bool,
    pub popup_restacked: bool,
    pub title: Option<String>,
    pub announced_vulkan: bool,
    pub auto_activated: bool,
    pub hdr_fmt_logged: u32,
    /// banner_present_v1 swapchain showing on this surface.
    pub present_chain: Option<u32>,
    /// A newer banner_present image whose acquire fence had not signalled at the last latch.
    pub latch_wait: Option<BufKey>,
    /// wp_alpha_modifier multiplier (u32::MAX = opaque).
    pub alpha_mult: u32,
}

impl Surface {
    fn new(res: WlSurface, client: ClientId) -> Surface {
        Surface {
            res, client, pending_buffer: None, pending_attach: false, pending_src_set: false, pending_dst_set: false,
            pending_src: [0.0, 0.0, -1.0, -1.0], pending_dst: [-1, -1], pending_frames: Vec::new(),
            pending_feedback: Vec::new(), shm_img: None, dmabuf_res: None, dmabuf: None, buf_w: 0, buf_h: 0,
            has_content: false, buf_alpha: false, opaque: [0; 4], pending_opaque: [0; 4], pending_opaque_set: false,
            src_set: false, dst_set: false, src: [0.0; 4], dst: [0; 2], frames: Vec::new(), feedback: Vec::new(),
            drawn: false, dmabuf_shown: false, next_release_ns: 0, releases_pending: 0, role: Role::None,
            xdg_surface: None, xdg_toplevel: None, viewport: None, mapped: false, x: 0, y: 0, placed: false, hwnd: 0,
            parent: None, subsurface: None, children: Vec::new(), sub_x: 0, sub_y: 0, sub_pending_x: 0,
            sub_pending_y: 0, sub_pending: false, sub_sync: false, hud_frame: false, gfx_api: String::new(),
            below_parent: false, fullscreen: false, geom: [0; 4], pending_geom: [0; 4], geom_set: false,
            pending_geom_set: false, acked_serial: 0, xdg_popup: None, popup_parent: None, popup_rel: [0; 4],
            popup_next: [0; 4], popup_next_serial: 0, popup_has_next: false, popup_dismissed: false,
            popup_restacked: false, title: None, announced_vulkan: false, auto_activated: false, hdr_fmt_logged: 0,
            present_chain: None, latch_wait: None, alpha_mult: u32::MAX,
        }
    }

    /// Effective size: destination if set, else source size (rounded), else buffer size.
    pub fn size(&self) -> (i32, i32) {
        if self.dst_set {
            (self.dst[0], self.dst[1])
        } else if self.src_set {
            ((self.src[2] + 0.5) as i32, (self.src[3] + 0.5) as i32)
        } else {
            (self.buf_w, self.buf_h)
        }
    }
}

/// Who gets the buffer back.
#[derive(Clone)]
pub enum Owner {
    Wl(WlBuffer),
    /// banner_present_v1 image (swapchain key, index).
    Present { chain: u32, index: u32 },
}

/// One client buffer (dma-buf wl_buffer, or banner_present image), imported once and reused.
pub struct DmaBuf {
    pub fds: Vec<Option<OwnedFd>>,
    pub offsets: Vec<u32>,
    pub strides: Vec<u32>,
    pub width: i32,
    pub height: i32,
    pub format: u32,
    pub modifier: u64,
    pub img: Option<ImgId>,
    pub import_failed: bool,
    /// One for the wl_buffer resource (or the present image slot), one per surface showing it, one per
    /// in-flight frame reading it, one for a zero-copy record.
    pub refs: i32,
    pub ahb: Option<ahb::AhbRec>,
    pub reading: i32,
    pub rel_pending: bool,
    pub rel_owner: Option<Owner>,
    pub rel_surface: Option<Sid>,
    pub rel_since_ns: i64,
    /// The wl_buffer resource while it lives (or the present slot).
    pub owner: Option<Owner>,
    /// banner_present: acquire fence of the latest present (taken by the latch / layer present).
    pub acquire: Option<OwnedFd>,
}

impl DmaBuf {
    pub fn fd0(&self) -> i32 {
        self.fds.first().and_then(|f| f.as_ref()).map(|f| f.as_raw_fd()).unwrap_or(-1)
    }
}

pub struct PendingRelease {
    pub owner: Owner,
    pub surface: Option<Sid>,
    pub at_ns: i64,
    pub since_ns: i64,
    /// banner_present: the fence the release event carries (the display's release fence, or the
    /// acquire fence of a present that was never shown). Kept until the release goes out.
    pub fence: Option<OwnedFd>,
}

pub struct FrameWork {
    pub seq: u64,
    pub submit_ns: i64,
    pub feedback: Vec<Feedback>,
    pub bufs: Vec<BufKey>,
}

#[derive(Default)]
pub struct Buffers {
    pub dmabufs: HashMap<BufKey, DmaBuf>,
    pub next_key: BufKey,
    pub pending_releases: Vec<PendingRelease>,
    pub frames_in_flight: Vec<FrameWork>,
    /// Layer transactions whose presentation answers wait for their present fence.
    pub tx_feedback: HashMap<u64, (i64, Vec<Feedback>)>,
    /// Copy-path frames (ring seq) whose answers wait for their VK_GOOGLE_display_timing present time.
    pub copy_feedback: HashMap<u64, (i64, Vec<Feedback>)>,
}

impl Buffers {
    pub fn new_key(&mut self) -> BufKey {
        self.next_key = self.next_key.wrapping_add(1).max(1);
        self.next_key
    }
}

// ------------------------------------------------------------------ globals

pub fn init_globals(dh: &DisplayHandle) {
    dh.create_global::<Comp, WlCompositor, ()>(6, ());
    dh.create_global::<Comp, WlSubcompositor, ()>(1, ());
    dh.create_global::<Comp, WpViewporter, ()>(1, ());
}

impl GlobalDispatch<WlCompositor, ()> for Comp {
    fn bind(_: &mut Comp, _: &DisplayHandle, _: &Client, r: New<WlCompositor>, _: &(), di: &mut DataInit<'_, Comp>) {
        di.init(r, ());
    }
}

impl Dispatch<WlCompositor, ()> for Comp {
    fn request(comp: &mut Comp, client: &Client, _r: &WlCompositor, req: wl_compositor::Request, _: &(), _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        match req {
            wl_compositor::Request::CreateSurface { id } => {
                let sid = comp.next_sid;
                comp.next_sid = comp.next_sid.wrapping_add(1).max(1);
                let res = di.init(id, SurfRef(sid));
                comp.surfaces.insert(sid, Surface::new(res, client.id()));
                comp.surf_order.insert(0, sid);
            }
            wl_compositor::Request::CreateRegion { id } => {
                di.init(id, Mutex::new(Region::default()));
            }
            _ => {}
        }
    }
}

impl Dispatch<WlRegion, Mutex<Region>> for Comp {
    fn request(_: &mut Comp, _: &Client, _: &WlRegion, req: wl_region::Request, data: &Mutex<Region>, _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {
        let Ok(mut rg) = data.lock() else { return };
        match req {
            wl_region::Request::Add { x, y, width: w, height: h } => region_add(&mut rg, x, y, w, h),
            wl_region::Request::Subtract { width, height, .. } => {
                if width > 0 && height > 0 {
                    rg.exact = false;
                }
            }
            _ => {}
        }
    }
}

pub fn region_add(rg: &mut Region, x: i32, y: i32, w: i32, h: i32) {
    if w <= 0 || h <= 0 {
        return;
    }
    if !rg.set {
        *rg = Region { set: true, exact: true, x, y, w, h };
        return;
    }
    let mut x2 = rg.x as i64 + rg.w as i64;
    let mut y2 = rg.y as i64 + rg.h as i64;
    let nx2 = x as i64 + w as i64;
    let ny2 = y as i64 + h as i64;
    let inside = x >= rg.x && y >= rg.y && nx2 <= x2 && ny2 <= y2;
    let around = x <= rg.x && y <= rg.y && nx2 >= x2 && ny2 >= y2;
    if !inside && !around {
        rg.exact = false;
    }
    if nx2 > x2 {
        x2 = nx2;
    }
    if ny2 > y2 {
        y2 = ny2;
    }
    if x < rg.x {
        rg.x = x;
    }
    if y < rg.y {
        rg.y = y;
    }
    rg.w = (x2 - rg.x as i64).min(i32::MAX as i64) as i32;
    rg.h = (y2 - rg.y as i64).min(i32::MAX as i64) as i32;
}

pub fn region_of(r: &WlRegion) -> Region {
    r.data::<Mutex<Region>>().and_then(|m| m.lock().ok().map(|g| *g)).unwrap_or_default()
}

impl Dispatch<WlCallback, ()> for Comp {
    fn request(_: &mut Comp, _: &Client, _: &WlCallback, _: wayland_server::protocol::wl_callback::Request, _: &(), _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {}
}

impl Dispatch<WlSurface, SurfRef> for Comp {
    fn request(comp: &mut Comp, client: &Client, _r: &WlSurface, req: wl_surface::Request, data: &SurfRef, _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        let sid = data.0;
        match req {
            wl_surface::Request::Attach { buffer, .. } => {
                if let Some(s) = comp.surfaces.get_mut(&sid) {
                    s.pending_buffer = buffer;
                    s.pending_attach = true;
                }
            }
            wl_surface::Request::Frame { callback } => {
                let cb = di.init(callback, ());
                if let Some(s) = comp.surfaces.get_mut(&sid) {
                    s.pending_frames.push(cb);
                }
            }
            wl_surface::Request::SetOpaqueRegion { region } => {
                let rg = region.as_ref().map(region_of);
                if let Some(s) = comp.surfaces.get_mut(&sid) {
                    s.pending_opaque = [0; 4];
                    s.pending_opaque_set = true;
                    if let Some(rg) = rg {
                        if rg.set && rg.exact {
                            s.pending_opaque = [rg.x, rg.y, rg.w, rg.h];
                        }
                    }
                }
                if let Some(ci) = comp.clients.get_mut(&client.id()) {
                    ci.declares_opaque = true;
                }
            }
            wl_surface::Request::Commit => surface_commit(comp, sid),
            _ => {}
        }
    }

    fn destroyed(comp: &mut Comp, _c: ClientId, _r: &WlSurface, data: &SurfRef) {
        surface_destroyed(comp, data.0);
    }
}

// ------------------------------------------------------------------ release pacing

pub fn perf_note_release(comp: &mut Comp, since_ns: i64) {
    if since_ns <= 0 {
        return;
    }
    let d = (bwl_common::time::now_ns() as i64 - since_ns).max(0);
    comp.perf.releases += 1;
    comp.perf.release_ns += d;
    if d > comp.perf.release_max_ns {
        comp.perf.release_max_ns = d;
    }
    if d >= 1_000_000 {
        comp.perf.releases_held += 1;
    }
}

/// Send the release itself (wl_buffer.release, or banner_present release without a fence).
pub fn send_owner_release(comp: &mut Comp, owner: &Owner, fence: Option<OwnedFd>) {
    match owner {
        Owner::Wl(b) => b.release(),
        Owner::Present { chain, index } => super::bpresent::send_release(comp, *chain, *index, fence),
    }
}

fn arm_release_timer(comp: &mut Comp) {
    let earliest = comp.bufs.pending_releases.iter().map(|p| p.at_ns).min();
    match earliest {
        Some(at) => comp.reactor.set_timer(Tmr::Release, at.max(0) as u64),
        None => comp.reactor.cancel(Tmr::Release),
    }
}

pub fn on_release_timer(comp: &mut Comp) {
    let now = bwl_common::time::now_ns() as i64 + 300_000;
    let mut due = Vec::new();
    let mut i = 0;
    while i < comp.bufs.pending_releases.len() {
        if comp.bufs.pending_releases[i].at_ns <= now {
            due.push(comp.bufs.pending_releases.remove(i));
        } else {
            i += 1;
        }
    }
    for pr in due {
        pending_release_done(comp, pr.surface);
        send_owner_release(comp, &pr.owner, pr.fence);
        perf_note_release(comp, pr.since_ns);
    }
    comp.flush();
    arm_release_timer(comp);
}

/// A queued release left the list (sent, or its buffer went away): it stops counting (Classic
/// pending_release_free).
fn pending_release_done(comp: &mut Comp, sid: Option<Sid>) {
    if let Some(s) = sid.and_then(|sid| comp.surfaces.get_mut(&sid)) {
        if s.releases_pending > 0 {
            s.releases_pending -= 1;
        }
    }
}

/// Drop the queued releases `gone` matches (their buffer or swapchain image went away).
pub fn forget_pending_releases(comp: &mut Comp, gone: impl Fn(&Owner) -> bool) {
    let mut i = 0;
    while i < comp.bufs.pending_releases.len() {
        if gone(&comp.bufs.pending_releases[i].owner) {
            let pr = comp.bufs.pending_releases.remove(i);
            pending_release_done(comp, pr.surface);
        } else {
            i += 1;
        }
    }
    arm_release_timer(comp);
}

/// The FPS limit's release interval (Classic: 1e9 / limit). With BANNER_WLRS_CAP_PERIODS the interval is a
/// whole number of measured refresh periods when the limit is within 3 % of one (a "60" cap on a 120 Hz
/// panel paces to exactly 2 refreshes, not to a clock that drifts against the panel).
pub fn limit_interval_ns(limit: i32, period_ns: i64, cap_periods: bool) -> i64 {
    if limit <= 0 {
        return 0;
    }
    let wall = 1_000_000_000i64 / limit as i64;
    if !cap_periods || period_ns <= 0 {
        return wall;
    }
    let n = ((wall as f64) / (period_ns as f64)).round().max(1.0);
    let snapped = (n * period_ns as f64) as i64;
    if ((snapped - wall).abs() as f64) <= wall as f64 * 0.03 { snapped } else { wall }
}

/// The next slot of a surface's release cadence (Classic release_buffer): one slot per interval after
/// the last one, brought to `now` when it lies in the past (no catch-up burst), and never more than
/// (pending + 1) intervals ahead.
pub fn cadence_slot(next_release_ns: i64, releases_pending: i32, now: i64, interval: i64) -> i64 {
    let mut at = next_release_ns + interval;
    let latest = now + interval * (releases_pending as i64 + 1);
    if at < now {
        at = now;
    }
    if at > latest {
        at = latest;
    }
    at
}

/// Give a replaced buffer back: now, or on the limiter's cadence (Classic release_buffer). This is how
/// the FPS limit throttles a game: it gets one buffer back per interval however fast it presents, for
/// wl_buffers, banner_ahb_v1 gralloc buffers and banner_present_v1 images alike. A banner_present
/// release keeps its fence (`fence`) while it waits.
pub fn release_buffer(comp: &mut Comp, sid: Sid, owner: Owner, since_ns: i64, fence: Option<OwnedFd>) {
    let limit = cfg::FPS_LIMIT.load(Relaxed);
    let Some(client) = comp.surfaces.get(&sid).map(|s| s.client.clone()) else {
        send_owner_release(comp, &owner, fence);
        perf_note_release(comp, since_ns);
        return;
    };
    let paced = limit <= 0 && comp.clients.get(&client).map(|c| c.refresh_paced).unwrap_or(false);
    let interval = if limit > 0 { limit_interval_ns(limit, comp.refresh_ns, cfg::switches().cap_periods) } else if paced { comp.refresh_ns } else { 0 };
    if interval <= 0 {
        send_owner_release(comp, &owner, fence);
        perf_note_release(comp, since_ns);
        return;
    }
    if limit <= 0 {
        comp.perf.refresh_paced += 1;
    }
    let now = bwl_common::time::now_ns() as i64;
    let Some(s) = comp.surfaces.get_mut(&sid) else { return };
    let at = cadence_slot(s.next_release_ns, s.releases_pending, now, interval);
    s.next_release_ns = at;
    s.releases_pending += 1;
    comp.bufs.pending_releases.push(PendingRelease { owner, surface: Some(sid), at_ns: at, since_ns, fence });
    arm_release_timer(comp);
}

pub fn banner_release_buffer(comp: &mut Comp, sid: Option<Sid>, owner: Owner, paced: bool, since_ns: i64, fence: Option<OwnedFd>) {
    match (paced, sid) {
        (true, Some(s)) => release_buffer(comp, s, owner, since_ns, fence),
        _ => {
            send_owner_release(comp, &owner, fence);
            perf_note_release(comp, since_ns);
        }
    }
}

// ------------------------------------------------------------------ buffer records

pub fn dmabuf_unref(comp: &mut Comp, key: BufKey) {
    let gone = match comp.bufs.dmabufs.get_mut(&key) {
        Some(b) => {
            b.refs -= 1;
            b.refs <= 0
        }
        None => false,
    };
    if gone {
        if let Some(b) = comp.bufs.dmabufs.remove(&key) {
            if let Some(img) = b.img {
                comp.present.image_destroy(img);
            }
            if let Some(a) = b.ahb {
                a.free(comp);
            }
        }
    }
}

pub fn dmabuf_ref(comp: &mut Comp, key: BufKey) {
    if let Some(b) = comp.bufs.dmabufs.get_mut(&key) {
        b.refs += 1;
    }
}

/// A replaced buffer a frame in flight still reads: released when that frame retires.
fn defer_release(comp: &mut Comp, key: BufKey, owner: Owner, sid: Option<Sid>) {
    let now = bwl_common::time::now_ns() as i64;
    let earlier = match comp.bufs.dmabufs.get_mut(&key) {
        Some(b) => {
            let e = if b.rel_pending { b.rel_owner.take() } else { None };
            b.rel_pending = true;
            b.rel_owner = Some(owner);
            b.rel_surface = sid;
            b.rel_since_ns = now;
            e
        }
        None => None,
    };
    if let Some(e) = earlier {
        send_owner_release(comp, &e, None);
    }
}

fn deferred_release_send(comp: &mut Comp, key: BufKey) {
    let (owner, sid, since) = match comp.bufs.dmabufs.get_mut(&key) {
        Some(b) if b.rel_pending => {
            b.rel_pending = false;
            (b.rel_owner.take(), b.rel_surface.take(), b.rel_since_ns)
        }
        _ => return,
    };
    if let Some(o) = owner {
        match sid {
            Some(s) if comp.surfaces.contains_key(&s) => release_buffer(comp, s, o, since, None),
            _ => {
                send_owner_release(comp, &o, None);
                perf_note_release(comp, since);
            }
        }
    }
}

/// Let go of the surface's dma-buf content (paced = replaced; else the surface is going away).
pub fn drop_dmabuf(comp: &mut Comp, sid: Sid, paced: bool) {
    let Some(s) = comp.surfaces.get_mut(&sid) else { return };
    let res = s.dmabuf_res.take();
    let key = s.dmabuf.take();
    let shown = s.dmabuf_shown;
    s.dmabuf_shown = false;
    if let Some(owner) = res.map(Owner::Wl).or_else(|| key.and_then(|k| present_owner(comp, k))) {
        if paced && !shown {
            comp.perf.unshown += 1;
        }
        let deferred = key.map(|k| ahb::defer_release(comp, k, &owner, sid, paced)).unwrap_or(false);
        if !deferred {
            let reading = key.and_then(|k| comp.bufs.dmabufs.get(&k)).map(|b| b.reading > 0).unwrap_or(false);
            if let (true, Some(k)) = (reading, key) {
                defer_release(comp, k, owner, if paced { Some(sid) } else { None });
            } else if paced {
                release_buffer(comp, sid, owner, bwl_common::time::now_ns() as i64, None);
            } else {
                send_owner_release(comp, &owner, None);
            }
        }
    }
    if let Some(k) = key {
        dmabuf_unref(comp, k);
    }
}

fn present_owner(comp: &Comp, key: BufKey) -> Option<Owner> {
    match comp.bufs.dmabufs.get(&key).and_then(|b| b.owner.clone()) {
        Some(o @ Owner::Present { .. }) => Some(o),
        _ => None,
    }
}

pub fn fire_frames(frames: Vec<WlCallback>) {
    if frames.is_empty() {
        return;
    }
    let t = (bwl_common::time::now_ns() / 1_000_000) as u32;
    for cb in frames {
        cb.done(t);
    }
}

fn hud_window(comp: &Comp, mut sid: Sid) -> Sid {
    for _ in 0..32 {
        match comp.surfaces.get(&sid) {
            Some(s) if s.sub_sync && s.parent.is_some() => match s.parent {
                Some(p) if comp.surfaces.contains_key(&p) => sid = p,
                _ => break,
            },
            _ => break,
        }
    }
    sid
}
pub fn hud_window_of(comp: &Comp, sid: Sid) -> Sid {
    hud_window(comp, sid)
}

/// The HUD's frame feed for frames that arrive without a wl_surface.commit (banner_present_v1): one
/// onGameFrame per present of the HUD's window, as Classic counts one per commit. True = counted.
pub fn hud_count_present(comp: &mut Comp, sid: Sid) -> bool {
    let hw = hud_window(comp, sid);
    if comp.hud_surface != Some(hw) {
        return false;
    }
    crate::jni::up::game_frame();
    true
}

/// After a banner_present image was latched (take_dmabuf marked the HUD window): count it now unless
/// its present was counted already, and leave no mark for a later commit to count a second time.
pub fn hud_latched(comp: &mut Comp, sid: Sid, counted: bool) {
    let hw = hud_window(comp, sid);
    if comp.hud_surface != Some(hw) {
        return;
    }
    let marked = comp.surfaces.get_mut(&hw).map(|s| std::mem::replace(&mut s.hud_frame, false)).unwrap_or(false);
    if marked && !counted {
        crate::jni::up::game_frame();
    }
}

fn fourcc(f: u32) -> String {
    let b = f.to_le_bytes();
    b.iter().map(|c| *c as char).collect()
}

/// Copy a committed wl_shm buffer into the surface's image and release the buffer.
fn take_shm(comp: &mut Comp, sid: Sid, shm: &super::shm::ShmBuf, buffer: &WlBuffer) {
    let (w, h, stride) = (shm.width, shm.height, shm.stride);
    let old = comp.surfaces.get(&sid).and_then(|s| s.shm_img);
    let mut img = old;
    if let Some(i) = old {
        let (iw, ih) = comp.present.image_size(i);
        if iw != w || ih != h || comp.present.image_in_flight(i) {
            comp.present.image_destroy(i);
            img = None;
        }
    }
    if img.is_none() {
        img = comp.present.create_shm(w, h);
    }
    if let Some(i) = img {
        shm.with_data(|data| comp.present.upload_shm(i, data, stride));
    }
    buffer.release();
    let client = comp.surfaces.get(&sid).map(|s| s.client.clone());
    if let Some(s) = comp.surfaces.get_mut(&sid) {
        s.shm_img = img;
        s.buf_w = w;
        s.buf_h = h;
        s.buf_alpha = shm.format == 0; // WL_SHM_FORMAT_ARGB8888
        s.has_content = img.is_some();
    }
    comp.stat_shm += 1;
    if let Some(ci) = client.and_then(|c| comp.clients.get_mut(&c)) {
        if ci.asked_feedback {
            ci.shm_frames += 1;
        }
    }
}

/// Import (once) and show a dma-buf / gralloc buffer on the surface.
pub fn take_dmabuf(comp: &mut Comp, sid: Sid, key: BufKey, owner_res: Option<WlBuffer>) {
    let (cur_res, cur_key) = match comp.surfaces.get(&sid) {
        Some(s) => (s.dmabuf_res.clone(), s.dmabuf),
        None => return,
    };
    if cur_res != owner_res || cur_key != Some(key) {
        drop_dmabuf(comp, sid, true);
        if let Some(s) = comp.surfaces.get_mut(&sid) {
            s.dmabuf_res = owner_res;
            s.dmabuf = Some(key);
        }
        dmabuf_ref(comp, key);
    }
    let need_import = comp.bufs.dmabufs.get(&key).map(|b| b.img.is_none() && !b.import_failed).unwrap_or(false);
    if need_import {
        let gralloc = comp.present.gralloc_import();
        let (img, used_gralloc) = {
            let Some(b) = comp.bufs.dmabufs.get(&key) else { return };
            let ahb_ref = b.ahb.as_ref().map(|a| super::ahb::ahb_clone(&a.ahb));
            if let (true, Some(a)) = (gralloc || b.fds.is_empty(), ahb_ref) {
                (comp.present.import_ahb(&a, b.width, b.height), true)
            } else if b.fd0() >= 0 {
                (comp.present.import_dmabuf(b.fd0(), b.format, b.modifier, b.width, b.height,
                                            b.strides.first().copied().unwrap_or(0), b.offsets.first().copied().unwrap_or(0)), false)
            } else {
                (None, false)
            }
        };
        let fd0 = comp.bufs.dmabufs.get(&key).map(|b| b.fd0()).unwrap_or(-1);
        if img.is_some() && comp.zero_copy && fd0 >= 0 {
            crate::present::layer::probe_dmabuf_fd(fd0);
        }
        if let Some(b) = comp.bufs.dmabufs.get_mut(&key) {
            b.img = img;
            if img.is_none() {
                b.import_failed = true;
                slog::logcat_e(&format!("{} import failed ({}x{} fmt=0x{:08x} mod=0x{:x})",
                                        if used_gralloc { "gralloc" } else { "dmabuf" }, b.width, b.height, b.format, b.modifier));
            }
        }
    }
    let Some((bw, bh, bfmt, bmod, bimg)) = comp.bufs.dmabufs.get(&key).map(|b| (b.width, b.height, b.format, b.modifier, b.img)) else { return };
    let has_ahb = comp.bufs.dmabufs.get(&key).map(|b| b.ahb.is_some()).unwrap_or(false);
    let ahb_fmt = comp.bufs.dmabufs.get(&key).and_then(|b| b.ahb.as_ref().map(|a| a.format)).unwrap_or(0);
    let old_shm = comp.surfaces.get_mut(&sid).and_then(|s| s.shm_img.take());
    if let Some(i) = old_shm {
        comp.present.image_destroy(i);
    }
    let announced = match comp.surfaces.get_mut(&sid) {
        Some(s) => {
            s.buf_w = bw;
            s.buf_h = bh;
            s.buf_alpha = (bfmt & 0xff) == b'A' as u32;
            s.has_content = bimg.is_some() || has_ahb && s.present_chain.is_some();
            let a = s.announced_vulkan;
            s.announced_vulkan = true;
            a
        }
        None => return,
    };
    comp.stat_dmabuf += 1;
    comp.stats.note_buffer_commit(key);
    if !announced {
        let name = comp.describe(sid);
        if bimg.is_some() {
            slog!("vulkan", "{} is presenting GPU frames through Wayland: {}x{}, format {}, {} ({})", name, bw, bh,
                  fourcc(bfmt), comp.present.modifier_name(bmod),
                  if has_ahb { "gralloc buffers: can go on the display layer without a copy" } else { "dma-buf: copied into the screen swapchain" });
        } else if has_ahb {
            slog!("vulkan", "{} is presenting GPU frames through Wayland: {}x{} on its own display layer only (gralloc buffers the compositor cannot import for the copy path)", name, bw, bh);
        } else {
            slog!("error", "could not import GPU frames from {} ({}x{}, modifier {:#x})", name, bw, bh, bmod);
        }
        let hw = hud_window(comp, sid);
        if (bimg.is_some() || has_ahb) && comp.hud_surface != Some(hw) {
            comp.hud_surface = Some(hw);
            let api = {
                let hwa = comp.surfaces.get(&hw).map(|s| s.gfx_api.clone()).unwrap_or_default();
                if hwa.is_empty() { comp.surfaces.get(&sid).map(|s| s.gfx_api.clone()).unwrap_or_default() } else { hwa }
            };
            if let Some(s) = comp.surfaces.get_mut(&hw) {
                s.hud_frame = false;
            }
            crate::jni::up::game_surface(Some(&name), Some(&comp.present.gpu_name()));
            crate::jni::up::game_api(&api);
            if let Some(ci) = comp.surfaces.get(&sid).and_then(|s| comp.clients.get(&s.client)) {
                let prog = if ci.name.starts_with("pid ") { String::new() } else { ci.name.clone() };
                crate::jni::up::game_program(ci.pid, &prog);
            }
        }
    }
    let logged = comp.surfaces.get(&sid).map(|s| s.hdr_fmt_logged).unwrap_or(0);
    if bfmt != logged && color::hdr_open() {
        let name = comp.describe(sid);
        let ten = bfmt == super::dmabuf::DRM_ABGR2101010 || bfmt == super::dmabuf::DRM_XBGR2101010;
        slog!("color", "{} presents {}x{} buffers in {} ({}), {}{}{}; {}", name, bw, bh, fourcc(bfmt),
              if ten { "10-bit A2B10G10R10" } else { "8-bit" }, comp.present.modifier_name(bmod),
              if ahb_fmt != 0 { ", gralloc " } else { ", no gralloc buffer (copy path only)" },
              if ahb_fmt != 0 { color::ahb_format_name(ahb_fmt) } else { String::new() },
              if bimg.is_some() { "the compositor imported it" }
              else if ahb_fmt != 0 { "the compositor's driver could NOT import it (display layer only, fullscreen)" }
              else { "the compositor's driver could NOT import it (nothing can show it)" });
        if let Some(s) = comp.surfaces.get_mut(&sid) {
            s.hdr_fmt_logged = bfmt;
        }
    }
    let hw = hud_window(comp, sid);
    if comp.hud_surface == Some(hw) {
        if let Some(s) = comp.surfaces.get_mut(&hw) {
            s.hud_frame = true;
        }
    }
}

/// Wine paints the desktop through a viewport; a resize without viewport requests leaves it stale.
fn desktop_drop_stale_viewport(comp: &mut Comp, sid: Sid, viewport_req: bool, old_w: i32, old_h: i32) {
    let Some(s) = comp.surfaces.get_mut(&sid) else { return };
    if (!s.src_set && !s.dst_set) || s.buf_w <= 0 || s.buf_h <= 0 {
        return;
    }
    let resized = !viewport_req && old_w > 0 && (s.buf_w != old_w || s.buf_h != old_h);
    let out_of_buffer = s.src_set
        && (s.src[0] + s.src[2] > s.buf_w as f32 + 0.5 || s.src[1] + s.src[3] > s.buf_h as f32 + 0.5);
    if !resized && !out_of_buffer {
        return;
    }
    let (vw, vh) = s.size();
    s.src_set = false;
    s.dst_set = false;
    let (bw, bh) = (s.buf_w, s.buf_h);
    slog!("desktop", "resized to {}x{}: old {}x{} viewport dropped ({})", bw, bh, vw, vh,
          if out_of_buffer { "it no longer fits the buffer" } else { "new size, no new viewport" });
}

/// The pending state of one commit (held by wp_fifo / wp_commit_timing until it may apply).
pub struct PendingSnap {
    pub buffer: Option<WlBuffer>,
    attach: bool,
    src_set: bool,
    src: [f32; 4],
    dst_set: bool,
    dst: [i32; 2],
    opaque_set: bool,
    opaque: [i32; 4],
    frames: Vec<WlCallback>,
    feedback: Vec<Feedback>,
    geom_set: bool,
    geom: [i32; 4],
}

pub fn take_pending(s: &mut Surface) -> PendingSnap {
    let snap = PendingSnap {
        buffer: s.pending_buffer.take(), attach: s.pending_attach, src_set: s.pending_src_set, src: s.pending_src,
        dst_set: s.pending_dst_set, dst: s.pending_dst, opaque_set: s.pending_opaque_set, opaque: s.pending_opaque,
        frames: std::mem::take(&mut s.pending_frames), feedback: std::mem::take(&mut s.pending_feedback),
        geom_set: s.pending_geom_set, geom: s.pending_geom,
    };
    s.pending_attach = false;
    s.pending_src_set = false;
    s.pending_dst_set = false;
    s.pending_opaque_set = false;
    s.pending_geom_set = false;
    snap
}

pub fn put_pending(s: &mut Surface, p: PendingSnap) {
    s.pending_buffer = p.buffer;
    s.pending_attach = p.attach;
    s.pending_src_set = p.src_set;
    s.pending_src = p.src;
    s.pending_dst_set = p.dst_set;
    s.pending_dst = p.dst;
    s.pending_opaque_set = p.opaque_set;
    s.pending_opaque = p.opaque;
    s.pending_frames = p.frames;
    s.pending_feedback = p.feedback;
    s.pending_geom_set = p.geom_set;
    s.pending_geom = p.geom;
}

/// A held commit whose surface went away: its buffer goes back, its answers are owed nothing.
pub fn drop_snap(comp: &mut Comp, p: PendingSnap) {
    if let Some(b) = p.buffer {
        b.release();
    }
    for f in p.feedback {
        f.discard(comp);
    }
}

fn surface_commit(comp: &mut Comp, sid: Sid) {
    if !super::timing::commit_allowed(comp, sid) {
        return;
    }
    apply_commit(comp, sid);
}

pub fn apply_commit(comp: &mut Comp, sid: Sid) {
    let Some(s) = comp.surfaces.get_mut(&sid) else { return };
    let viewport_req = s.pending_src_set || s.pending_dst_set;
    let (old_w, old_h) = (s.buf_w, s.buf_h);
    if s.pending_src_set {
        s.src_set = s.pending_src[2] > 0.0;
        s.src = s.pending_src;
        s.pending_src_set = false;
    }
    if s.pending_dst_set {
        s.dst_set = s.pending_dst[0] > 0;
        s.dst = s.pending_dst;
        s.pending_dst_set = false;
    }
    if s.pending_opaque_set {
        s.opaque = s.pending_opaque;
        s.pending_opaque_set = false;
    }
    let attach = s.pending_attach;
    let buffer = if attach { s.pending_buffer.take() } else { None };
    s.pending_attach = false;
    let role = s.role;
    // New pixels for the scene (frame-generation key); cursor images are drawn by Android, and a
    // surface without a role is not in the scene until it gets one (that changes the draw list).
    if attach && !matches!(role, Role::Cursor | Role::None) {
        comp.note_content();
    }
    let Some(s) = comp.surfaces.get_mut(&sid) else { return };
    if attach {
        let fb: Vec<Feedback> = std::mem::take(&mut s.feedback);
        let swapchain = s.present_chain.is_some();
        for f in fb {
            f.discard(comp);
        }
        if !swapchain {
            color::present_color(comp, sid, None);
        }
        let kind = buffer.as_ref().and_then(|b| b.data::<BufData>().cloned());
        match role {
            Role::Cursor => {
                match (&kind, &buffer) {
                    (Some(BufData::Shm(shm)), _) => super::seat::cursor_publish_shm(comp, sid, shm),
                    (_, None) => super::seat::cursor_publish_hidden(comp, true),
                    _ => {}
                }
                if let Some(b) = &buffer {
                    b.release();
                }
            }
            Role::None => {
                match &kind {
                    Some(BufData::Shm(shm)) => super::seat::cursor_pre_image(comp, sid, shm),
                    _ => super::seat::cursor_pre_clear(comp, sid),
                }
                if let Some(b) = &buffer {
                    b.release();
                }
            }
            _ => match (kind, buffer) {
                (Some(BufData::Dmabuf(key)), Some(b)) => take_dmabuf(comp, sid, key, Some(b)),
                (Some(BufData::Shm(shm)), Some(b)) => {
                    drop_dmabuf(comp, sid, true);
                    take_shm(comp, sid, &shm, &b);
                }
                (Some(BufData::SinglePixel(px)), Some(b)) => {
                    drop_dmabuf(comp, sid, true);
                    super::compat::take_single_pixel(comp, sid, px);
                    b.release();
                }
                (_, b) => {
                    drop_dmabuf(comp, sid, true);
                    if let Some(s) = comp.surfaces.get_mut(&sid) {
                        if s.present_chain.is_none() {
                            s.has_content = false;
                        }
                    }
                    if let Some(b) = b {
                        b.release();
                    }
                }
            },
        }
    }
    if role == Role::Desktop {
        desktop_drop_stale_viewport(comp, sid, viewport_req, old_w, old_h);
    }
    let children = comp.surfaces.get(&sid).map(|s| s.children.clone()).unwrap_or_default();
    for c in children {
        if let Some(ch) = comp.surfaces.get_mut(&c) {
            if ch.sub_pending {
                ch.sub_x = ch.sub_pending_x;
                ch.sub_y = ch.sub_pending_y;
                ch.sub_pending = false;
            }
        }
    }
    if let Some(s) = comp.surfaces.get_mut(&sid) {
        let pf = std::mem::take(&mut s.pending_frames);
        s.frames.extend(pf);
        let pfb = std::mem::take(&mut s.pending_feedback);
        s.feedback.extend(pfb);
    }
    if comp.hud_surface == Some(sid) {
        let fire = comp.surfaces.get_mut(&sid).map(|s| std::mem::replace(&mut s.hud_frame, false)).unwrap_or(false);
        if fire {
            crate::jni::up::game_frame();
        }
    }
    super::seat::constraints_surface_commit(comp, sid);
    color::commit(comp, sid);
    let (role, has_toplevel, has_popup, has_content) = match comp.surfaces.get_mut(&sid) {
        Some(s) => {
            if s.pending_geom_set {
                s.geom = s.pending_geom;
                s.geom_set = true;
                s.pending_geom_set = false;
            }
            (s.role, s.xdg_toplevel.is_some(), s.xdg_popup.is_some(), s.has_content)
        }
        None => return,
    };
    if role == Role::Toplevel && has_toplevel {
        if has_content {
            super::xdg::map_toplevel(comp, sid);
        } else {
            super::xdg::unmap_toplevel(comp, sid);
        }
    } else if role == Role::Popup && has_popup {
        super::xdg::popup_commit(comp, sid);
    }
    comp.schedule_render();
    super::scene::commit_latch(comp, sid);
}

fn surface_destroyed(comp: &mut Comp, sid: Sid) {
    if !comp.surfaces.contains_key(&sid) {
        return;
    }
    super::seat::surface_gone(comp, sid);
    super::text_input::surface_gone(comp, sid);
    if comp.desktop == Some(sid) {
        let back = comp.surf_order.iter().copied()
            .find(|o| *o != sid && comp.surfaces.get(o).map(|s| s.role == Role::Desktop).unwrap_or(false));
        comp.desktop = back;
        match back {
            Some(b) => {
                slog!("desktop", "a second desktop closed; back to the desktop of {}", comp.client_name_of_surface(b));
                comp.schedule_render();
            }
            None => slog!("desktop", "the desktop closed"),
        }
    }
    if comp.hud_surface == Some(sid) {
        comp.hud_surface = None;
        crate::jni::up::game_surface(None, None);
    }
    super::seat::constraints_surface_gone(comp, sid);
    super::xdg::popups_parent_gone(comp, sid);
    super::xdg::unmap_toplevel(comp, sid);
    detach_from_parent(comp, sid);
    let children = comp.surfaces.get(&sid).map(|s| s.children.clone()).unwrap_or_default();
    for c in children {
        if let Some(ch) = comp.surfaces.get_mut(&c) {
            ch.parent = None;
        }
    }
    for pr in comp.bufs.pending_releases.iter_mut() {
        if pr.surface == Some(sid) {
            pr.surface = None;
        }
    }
    for b in comp.bufs.dmabufs.values_mut() {
        if b.rel_surface == Some(sid) {
            b.rel_surface = None;
        }
    }
    drop_dmabuf(comp, sid, false);
    ahb::surface_gone(comp, sid);
    super::bpresent::surface_gone(comp, sid);
    color::surface_gone(comp, sid);
    super::timing::surface_gone(comp, sid);
    let Some(s) = comp.surfaces.remove(&sid) else { return };
    comp.surf_order.retain(|o| *o != sid);
    comp.toplevels.retain(|o| *o != sid);
    if let Some(i) = s.shm_img {
        comp.present.image_destroy(i);
    }
    for f in s.pending_feedback.into_iter().chain(s.feedback) {
        f.discard(comp);
    }
    comp.schedule_render();
}

fn detach_from_parent(comp: &mut Comp, sid: Sid) {
    let parent = comp.surfaces.get_mut(&sid).and_then(|s| s.parent.take());
    if let Some(p) = parent.and_then(|p| comp.surfaces.get_mut(&p)) {
        p.children.retain(|c| *c != sid);
    }
}

// ------------------------------------------------------------------ wl_buffer

/// User data of every wl_buffer this compositor creates.
#[derive(Clone)]
pub enum BufData {
    Shm(super::shm::ShmBuf),
    Dmabuf(BufKey),
    SinglePixel([u32; 4]),
}

impl Dispatch<WlBuffer, BufData> for Comp {
    fn request(_: &mut Comp, _: &Client, _: &WlBuffer, _req: wl_buffer::Request, _: &BufData, _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {}

    fn destroyed(comp: &mut Comp, _c: ClientId, r: &WlBuffer, data: &BufData) {
        for s in comp.surfaces.values_mut() {
            if s.pending_buffer.as_ref() == Some(r) {
                s.pending_buffer = None;
            }
            if s.dmabuf_res.as_ref() == Some(r) {
                s.dmabuf_res = None;
            }
        }
        forget_pending_releases(comp, |o| matches!(o, Owner::Wl(b) if b == r));
        super::timing::buffer_gone(comp, r);
        if let BufData::Dmabuf(key) = data {
            if let Some(b) = comp.bufs.dmabufs.get_mut(key) {
                if matches!(&b.rel_owner, Some(Owner::Wl(x)) if x == r) {
                    b.rel_owner = None;
                }
                b.owner = None;
            }
            ahb::buffer_resource_gone(comp, *key);
            dmabuf_unref(comp, *key);
        }
    }
}

// ------------------------------------------------------------------ frames in flight

/// A copy-path frame was presented: take over its surfaces' feedback and a reference on every buffer.
pub fn frame_register(comp: &mut Comp, seq: u64, submit_ns: i64) {
    let mut fw = FrameWork { seq, submit_ns, feedback: Vec::new(), bufs: Vec::new() };
    let order = comp.surf_order.clone();
    for sid in order {
        let Some(s) = comp.surfaces.get_mut(&sid) else { continue };
        if !s.drawn {
            continue;
        }
        fw.feedback.append(&mut s.feedback);
        let Some(key) = s.dmabuf else { continue };
        if fw.bufs.contains(&key) {
            continue;
        }
        let has_img = comp.bufs.dmabufs.get(&key).map(|b| b.img.is_some()).unwrap_or(false);
        if !has_img {
            continue;
        }
        fw.bufs.push(key);
        if let Some(b) = comp.bufs.dmabufs.get_mut(&key) {
            b.refs += 1;
            b.reading += 1;
        }
    }
    comp.bufs.frames_in_flight.push(fw);
}

/// The presenter retired a copy-path frame: answer its feedback, release what it held.
pub fn frame_retired(comp: &mut Comp, seq: u64, in_flight_ns: i64) {
    let Some(pos) = comp.bufs.frames_in_flight.iter().position(|f| f.seq == seq) else { return };
    let fw = comp.bufs.frames_in_flight.remove(pos);
    let t = bwl_common::time::now_ns() as i64;
    // Answered at retire by default: Android hands VK_GOOGLE_display_timing times back only after later
    // presents, so a FIFO client waiting on this frame's feedback (DXVK present-wait) would only get the
    // 250 ms fallback and run at ~11 fps in a window. BANNER_WLRS_COPY_PRESENT_TIME=1 keeps the wait.
    if cfg::switches().copy_present_time && comp.present.copy_frame_timed(seq) && !fw.feedback.is_empty() {
        // The GPU is done; the screen time comes from the presentation engine (drain_presented).
        comp.bufs.copy_feedback.entry(seq).or_insert_with(|| (t, Vec::new())).1.extend(fw.feedback);
    } else {
        for f in fw.feedback {
            f.presented(comp, t, 2 | 8);
        }
    }
    for key in fw.bufs {
        let zero = match comp.bufs.dmabufs.get_mut(&key) {
            Some(b) => {
                b.reading -= 1;
                if b.reading <= 0 {
                    b.reading = 0;
                    true
                } else {
                    false
                }
            }
            None => false,
        };
        if zero {
            deferred_release_send(comp, key);
        }
        dmabuf_unref(comp, key);
    }
    if in_flight_ns > comp.refresh_ns + comp.refresh_ns / 2 {
        comp.perf.late_frames += 1;
    }
}

pub fn drain_retired(comp: &mut Comp) {
    for (seq, ns) in comp.present.take_retired() {
        frame_retired(comp, seq, ns);
    }
}

/// Layer transactions whose present fences signalled: send the real on-screen time.
pub fn drain_presented(comp: &mut Comp) {
    for (seq, t, zero_copy) in comp.present.take_presented() {
        comp.stats.note_on_screen(seq, t);
        if let Some((_, list)) = comp.bufs.tx_feedback.remove(&seq) {
            let flags = if zero_copy { 1 } else { 2 };
            for f in list {
                f.presented(comp, t, flags);
            }
        }
    }
    // A transaction whose present time never arrives (no present fence, a lost callback) is answered
    // with an estimate after 250 ms: a FIFO client waiting on its feedback must never block.
    let now = bwl_common::time::now_ns() as i64;
    let stale: Vec<u64> = comp.bufs.tx_feedback.iter().filter(|(_, (t, _))| now - *t > 250_000_000).map(|(k, _)| *k).collect();
    for seq in stale {
        if let Some((_, list)) = comp.bufs.tx_feedback.remove(&seq) {
            for f in list {
                f.presented(comp, now, 8);
            }
        }
    }
    // Copy-path frames: the real on-screen time from VK_GOOGLE_display_timing, estimated after 250 ms.
    for (seq, t) in comp.present.take_copy_presented() {
        if let Some((_, list)) = comp.bufs.copy_feedback.remove(&seq) {
            for f in list {
                f.presented(comp, t, 2);
            }
        }
    }
    let stale: Vec<u64> = comp.bufs.copy_feedback.iter().filter(|(_, (t, _))| now - *t > 250_000_000).map(|(k, _)| *k).collect();
    for seq in stale {
        if let Some((_, list)) = comp.bufs.copy_feedback.remove(&seq) {
            for f in list {
                f.presented(comp, now, 2 | 8);
            }
        }
    }
}

pub fn retire_frames(comp: &mut Comp, wait_all: bool) {
    comp.present.retire_frames(wait_all);
    drain_retired(comp);
    comp.drain_present_events();
}

/// A banner_present acquire fence the latch waited for has signalled.
pub fn on_acquire_ready(comp: &mut Comp, key: BufKey) {
    comp.reactor.remove_fd(Src::Acquire(key));
    if key & 0x8000_0000 != 0 {
        super::bpresent::on_acquire(comp, key & 0x7fff_ffff);
        return;
    }
    comp.schedule_render();
}

// ------------------------------------------------------------------ wl_subcompositor

impl GlobalDispatch<WlSubcompositor, ()> for Comp {
    fn bind(_: &mut Comp, _: &DisplayHandle, _: &Client, r: New<WlSubcompositor>, _: &(), di: &mut DataInit<'_, Comp>) {
        di.init(r, ());
    }
}

impl Dispatch<WlSubcompositor, ()> for Comp {
    fn request(comp: &mut Comp, _: &Client, _: &WlSubcompositor, req: wl_subcompositor::Request, _: &(), _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        if let wl_subcompositor::Request::GetSubsurface { id, surface, parent } = req {
            let s = surface.data::<SurfRef>().map(|d| d.0);
            let p = parent.data::<SurfRef>().map(|d| d.0);
            let sub = di.init(id, SurfRef(s.unwrap_or(0)));
            let (Some(s), Some(p)) = (s, p) else { return };
            if s == p || !comp.surfaces.contains_key(&s) || !comp.surfaces.contains_key(&p) {
                return;
            }
            detach_from_parent(comp, s);
            if let Some(ss) = comp.surfaces.get_mut(&s) {
                ss.role = Role::Subsurface;
                ss.subsurface = Some(sub);
                ss.parent = Some(p);
                ss.below_parent = false;
                ss.sub_sync = true;
                ss.sub_x = 0;
                ss.sub_y = 0;
            }
            if let Some(ps) = comp.surfaces.get_mut(&p) {
                ps.children.push(s);
            }
        }
    }
}

fn restack_child(comp: &mut Comp, sid: Sid, sibling: Sid, above: bool) {
    let Some(parent) = comp.surfaces.get(&sid).and_then(|s| s.parent) else { return };
    if sibling == parent {
        if let Some(s) = comp.surfaces.get_mut(&sid) {
            s.below_parent = !above;
        }
        if let Some(p) = comp.surfaces.get_mut(&parent) {
            p.children.retain(|c| *c != sid);
            if above {
                p.children.insert(0, sid);
            } else {
                p.children.push(sid);
            }
        }
    } else if comp.surfaces.get(&sibling).and_then(|s| s.parent) == Some(parent) {
        let bp = comp.surfaces.get(&sibling).map(|s| s.below_parent).unwrap_or(false);
        if let Some(s) = comp.surfaces.get_mut(&sid) {
            s.below_parent = bp;
        }
        if let Some(p) = comp.surfaces.get_mut(&parent) {
            p.children.retain(|c| *c != sid);
            let at = p.children.iter().position(|c| *c == sibling).unwrap_or(p.children.len());
            p.children.insert(if above { (at + 1).min(p.children.len()) } else { at }, sid);
        }
    } else {
        return;
    }
    comp.schedule_render();
}

impl Dispatch<WlSubsurface, SurfRef> for Comp {
    fn request(comp: &mut Comp, _: &Client, r: &WlSubsurface, req: wl_subsurface::Request, data: &SurfRef, _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {
        let sid = data.0;
        let mine = comp.surfaces.get(&sid).map(|s| s.subsurface.as_ref() == Some(r)).unwrap_or(false);
        if !mine {
            return;
        }
        match req {
            wl_subsurface::Request::SetPosition { x, y } => {
                if let Some(s) = comp.surfaces.get_mut(&sid) {
                    s.sub_pending_x = x;
                    s.sub_pending_y = y;
                    s.sub_pending = true;
                }
            }
            wl_subsurface::Request::PlaceAbove { sibling } => {
                if let Some(sb) = sibling.data::<SurfRef>() {
                    restack_child(comp, sid, sb.0, true);
                }
            }
            wl_subsurface::Request::PlaceBelow { sibling } => {
                if let Some(sb) = sibling.data::<SurfRef>() {
                    restack_child(comp, sid, sb.0, false);
                }
            }
            wl_subsurface::Request::SetSync => {
                if let Some(s) = comp.surfaces.get_mut(&sid) {
                    s.sub_sync = true;
                }
            }
            wl_subsurface::Request::SetDesync => {
                if let Some(s) = comp.surfaces.get_mut(&sid) {
                    s.sub_sync = false;
                }
            }
            _ => {}
        }
    }

    fn destroyed(comp: &mut Comp, _c: ClientId, r: &WlSubsurface, data: &SurfRef) {
        let sid = data.0;
        let mine = comp.surfaces.get(&sid).map(|s| s.subsurface.as_ref() == Some(r)).unwrap_or(false);
        if !mine {
            return;
        }
        detach_from_parent(comp, sid);
        if let Some(s) = comp.surfaces.get_mut(&sid) {
            s.subsurface = None;
            s.role = Role::None;
            s.has_content = false;
        }
        drop_dmabuf(comp, sid, true);
        comp.schedule_render();
    }
}

// ------------------------------------------------------------------ wp_viewporter

impl GlobalDispatch<WpViewporter, ()> for Comp {
    fn bind(_: &mut Comp, _: &DisplayHandle, _: &Client, r: New<WpViewporter>, _: &(), di: &mut DataInit<'_, Comp>) {
        di.init(r, ());
    }
}

impl Dispatch<WpViewporter, ()> for Comp {
    fn request(comp: &mut Comp, _: &Client, _: &WpViewporter, req: wp_viewporter::Request, _: &(), _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        if let wp_viewporter::Request::GetViewport { id, surface } = req {
            let sid = surface.data::<SurfRef>().map(|d| d.0).unwrap_or(0);
            let vp = di.init(id, SurfRef(sid));
            if let Some(s) = comp.surfaces.get_mut(&sid) {
                s.viewport = Some(vp);
            }
        }
    }
}

impl Dispatch<WpViewport, SurfRef> for Comp {
    fn request(comp: &mut Comp, _: &Client, _: &WpViewport, req: wp_viewport::Request, data: &SurfRef, _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {
        let Some(s) = comp.surfaces.get_mut(&data.0) else { return };
        match req {
            wp_viewport::Request::SetSource { x, y, width, height } => {
                s.pending_src[0] = x as f32;
                s.pending_src[1] = y as f32;
                s.pending_src[2] = if width == -1.0 { -1.0 } else { width as f32 };
                s.pending_src[3] = if height == -1.0 { -1.0 } else { height as f32 };
                s.pending_src_set = true;
            }
            wp_viewport::Request::SetDestination { width, height } => {
                s.pending_dst = [width, height];
                s.pending_dst_set = true;
            }
            _ => {}
        }
    }

    fn destroyed(comp: &mut Comp, _c: ClientId, r: &WpViewport, data: &SurfRef) {
        let Some(s) = comp.surfaces.get_mut(&data.0) else { return };
        if s.viewport.as_ref() != Some(r) {
            return;
        }
        s.viewport = None;
        s.pending_src[2] = -1.0;
        s.pending_src_set = true;
        s.pending_dst[0] = -1;
        s.pending_dst_set = true;
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn region_bounding_box_and_exactness() {
        let mut r = Region::default();
        region_add(&mut r, 0, 0, 100, 50);
        assert!(r.set && r.exact);
        region_add(&mut r, 10, 10, 20, 20);
        assert!(r.exact);
        region_add(&mut r, 90, 40, 50, 50);
        assert!(!r.exact);
        assert_eq!((r.x, r.y, r.w, r.h), (0, 0, 140, 90));
    }

    const P120: i64 = 8_333_333;

    #[test]
    fn limit_interval_whole_periods() {
        // 60 on 120 Hz = exactly 2 measured refreshes; 61 (the app's slack under native FG) snaps too.
        assert_eq!(limit_interval_ns(60, P120, true), 2 * P120);
        assert_eq!(limit_interval_ns(61, P120, true), 2 * P120);
        assert_eq!(limit_interval_ns(30, P120, true), 4 * P120);
        // Classic arithmetic without CAP_PERIODS, and when the limit is no whole number of refreshes.
        assert_eq!(limit_interval_ns(60, P120, false), 16_666_666);
        assert_eq!(limit_interval_ns(45, P120, true), 22_222_222);
        assert_eq!(limit_interval_ns(0, P120, true), 0);
    }

    #[test]
    fn cadence_slot_bounds() {
        let (i, now) = (2 * P120, 10_000_000_000i64);
        assert_eq!(cadence_slot(0, 0, now, i), now, "a slot in the past is brought to now (no catch-up burst)");
        assert_eq!(cadence_slot(now, 0, now, i), now + i, "next slot one interval later");
        assert_eq!(cadence_slot(now + 10 * i, 0, now, i), now + i, "never more than (pending + 1) intervals ahead");
        assert_eq!(cadence_slot(now + 10 * i, 2, now, i), now + 3 * i);
    }

    /// One second of a game on a 120 Hz panel, driven by fake vsyncs, with the compositor's own release
    /// rules: zero-copy display layer (the shown image comes back when the next one is latched, 1 ms
    /// after the vsync, with the display's fence), FIFO (one present latched per vsync) or mailbox
    /// (newest wins, replaced unshown images go back too), and the limiter's cadence on every release.
    /// Returns (presents shown, frames the game rendered) in the second second.
    fn simulate(limit: i32, images: usize, render_ns: i64, mailbox: bool) -> (u32, u32) {
        let interval = limit_interval_ns(limit, P120, true);
        let step = 50_000i64;
        // The surface's cadence (next_release_ns, releases_pending) and its queued releases (at, image).
        struct Cad {
            next: i64,
            pending: i32,
            queued: Vec<(i64, usize)>,
        }
        let mut cad = Cad { next: 0, pending: 0, queued: Vec::new() };
        let mut sf_release: Vec<(i64, usize)> = Vec::new();
        let mut free: Vec<usize> = (0..images).collect();
        let mut rendering: Option<(i64, usize)> = None;
        let mut fifo: std::collections::VecDeque<usize> = Default::default();
        let mut latest: Option<usize> = None; // mailbox: the newest present not yet on screen
        let mut on_screen: Option<usize> = None;
        let (mut shown, mut rendered) = (0u32, 0u32);
        let mut vsync = 0i64;
        let window = |t: i64| t >= 1_000_000_000 && t < 2_000_000_000;
        let release = |img: usize, now: i64, free: &mut Vec<usize>, cad: &mut Cad| {
            if interval <= 0 {
                free.push(img);
                return;
            }
            let at = cadence_slot(cad.next, cad.pending, now, interval);
            cad.next = at;
            cad.pending += 1;
            cad.queued.push((at, img));
        };
        let mut t = 0i64;
        while t < 2_000_000_000 {
            if t >= vsync {
                vsync += P120;
                let next = if mailbox { latest.take() } else { fifo.pop_front() };
                if let Some(img) = next {
                    if window(t) {
                        shown += 1;
                    }
                    if let Some(old) = on_screen.replace(img) {
                        sf_release.push((t + 1_000_000, old));
                    }
                }
            }
            let due: Vec<usize> = sf_release.iter().filter(|e| e.0 <= t).map(|e| e.1).collect();
            sf_release.retain(|e| e.0 > t);
            for img in due {
                release(img, t, &mut free, &mut cad);
            }
            let back: Vec<usize> = cad.queued.iter().filter(|e| e.0 <= t + 300_000).map(|e| e.1).collect();
            cad.queued.retain(|e| e.0 > t + 300_000);
            for img in back {
                cad.pending -= 1;
                free.push(img);
            }
            if let Some((done, img)) = rendering {
                if t >= done {
                    rendering = None;
                    if window(t) {
                        rendered += 1;
                    }
                    if mailbox {
                        if let Some(old) = latest.replace(img) {
                            release(old, t, &mut free, &mut cad);
                        }
                    } else {
                        fifo.push_back(img);
                    }
                }
            }
            if rendering.is_none() && !free.is_empty() {
                rendering = Some((t + render_ns, free.remove(0)));
            }
            t += step;
        }
        (shown, rendered)
    }

    #[test]
    fn fps_limit_paces_zero_copy_presents_on_whole_refreshes() {
        // A 60 cap on a 120 Hz panel: 60 presents a second reach the screen, and the game renders only
        // those (throttled by the releases, nothing rendered and then dropped).
        for images in [2usize, 3, 4] {
            for render_ms in [1i64, 3, 6] {
                let (shown, rendered) = simulate(60, images, render_ms * 1_000_000, false);
                assert!((59..=61).contains(&shown), "FIFO, {images} images, {render_ms} ms: {shown} shown");
                assert!(rendered <= shown + 1, "FIFO, {images} images, {render_ms} ms: rendered {rendered}, shown {shown}");
                let (shown, rendered) = simulate(60, images, render_ms * 1_000_000, true);
                assert!((59..=61).contains(&shown), "mailbox, {images} images, {render_ms} ms: {shown} shown");
                assert!(rendered <= 61, "mailbox, {images} images, {render_ms} ms: the game renders {rendered} frames, not more than the cap");
            }
        }
        let (shown, _) = simulate(30, 3, 3_000_000, false);
        assert!((29..=31).contains(&shown), "30 cap: {shown}");
        // Without a limit the same game runs at the panel rate.
        let (shown, _) = simulate(0, 3, 3_000_000, false);
        assert!(shown >= 118, "no limit: {shown}");
    }
}
