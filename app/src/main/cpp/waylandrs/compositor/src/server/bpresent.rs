//! banner_present_v1: the Rust adapter presents AHardwareBuffer swapchain images directly. Images are
//! buffer records with a zero-copy record (ahb.rs), so they reach the screen exactly like a Classic
//! gralloc wl_buffer: on the game's SurfaceControl layer without a copy when the scene allows it, else
//! imported into Vulkan and composited. Acquire fences go to SurfaceFlinger (layer) or are checked
//! before the latch (copy path, latch-when-ready); releases carry the display's release fence.

use std::collections::{HashMap, VecDeque};
use std::os::fd::{AsFd, AsRawFd, OwnedFd};
use std::sync::atomic::Ordering::Relaxed;

use bwl_proto::server::banner_present::{
    banner_present_manager_v1::{self, BannerPresentManagerV1},
    banner_present_swapchain_v1::{self, BannerPresentSwapchainV1},
};
use wayland_server::backend::ClientId;
use wayland_server::{Client, DataInit, Dispatch, DisplayHandle, GlobalDispatch, New, Resource};

use super::surface::{self, BufKey, DmaBuf, Feedback, Owner, Sid, SurfRef};
use super::{ahb, color, dmabuf, Comp};
use crate::cfg;
use crate::host::Vsync;
use crate::reactor::Src;
use crate::slog;

const MODE_FIFO: u32 = 0;
const MODE_MAILBOX: u32 = 1;
pub const FLAG_ZERO_COPY: u32 = 1;
pub const FLAG_COMPOSITED: u32 = 2;
pub const FLAG_DISCARDED: u32 = 4;
pub const FLAG_ESTIMATED: u32 = 8;

struct Queued {
    image: u32,
    id: u64,
    fence: Option<OwnedFd>,
    desired_ns: u64,
}

pub struct Chain {
    res: BannerPresentSwapchainV1,
    sid: Option<Sid>,
    images: Vec<BufKey>,
    pace: bool,
    mode: u32,
    fifo: VecDeque<Queued>,
    /// Mailbox: the newest present waiting for its acquire fence (latch-when-ready).
    waiting: Option<Queued>,
    logged: bool,
}

#[derive(Default)]
pub struct PresentState {
    chains: HashMap<u32, Chain>,
    next: u32,
    managers: Vec<BannerPresentManagerV1>,
    null_fd: Option<OwnedFd>,
    advertised: bool,
}

pub fn init(comp: &mut Comp) {
    if !cfg::switches().present_protocol {
        return;
    }
    comp.dh.create_global::<Comp, BannerPresentManagerV1, ()>(1, ());
    comp.bp.null_fd = std::fs::File::open("/dev/null").ok().map(OwnedFd::from);
    comp.bp.advertised = true;
    slog!("layer", "banner_present_v1 version 1 advertised (the Rust adapter presents its gralloc swapchain images directly; fences both ways, real present times)");
}

fn display_flags(comp: &Comp) -> u32 {
    (color::hdr_open() as u32) | ((ahb::advertised(comp) as u32) << 1)
}

/// The zero-copy switch flipped: retire every live swapchain. Returns how many were told.
pub fn mode_changed(comp: &mut Comp, on: bool) -> i32 {
    for m in &comp.bp.managers {
        m.zero_copy(on as u32);
    }
    let mut n = 0;
    for c in comp.bp.chains.values() {
        if c.sid.is_some() {
            c.res.retired(banner_present_swapchain_v1::RetireReason::ReasonMode);
            n += 1;
        }
    }
    n
}

pub fn wants_back_pressure(comp: &Comp, sid: Sid) -> bool {
    if !cfg::switches().back_pressure {
        return false;
    }
    comp.surfaces.get(&sid).and_then(|s| s.present_chain).and_then(|c| comp.bp.chains.get(&c)).map(|c| c.mode == MODE_FIFO).unwrap_or(false)
}

pub fn send_presented(comp: &mut Comp, chain: u32, id: u64, t: i64, flags: u32) {
    if let Some(c) = comp.bp.chains.get(&chain) {
        let (ih, il) = bwl_common::time::split(id);
        let (th, tl) = bwl_common::time::split(t.max(0) as u64);
        c.res.presented(ih, il, th, tl, cfg::nominal_refresh_ns(), banner_present_swapchain_v1::PresentedFlags::from_bits_truncate(flags));
        comp.stats.note_presented(t, flags);
    }
}

pub fn send_release(comp: &mut Comp, chain: u32, index: u32, fence: Option<OwnedFd>) {
    let Some(c) = comp.bp.chains.get(&chain) else { return };
    match (&fence, &comp.bp.null_fd) {
        (Some(f), _) => c.res.release(index, 1, f.as_fd()),
        (None, Some(n)) => c.res.release(index, 0, n.as_fd()),
        (None, None) => {}
    }
}

pub fn note_discard(_comp: &mut Comp, _sid: Sid, _key: BufKey) {}

fn ahb_to_drm(f: u32) -> u32 {
    match f {
        bwl_common::ahb::FORMAT_R8G8B8A8_UNORM => dmabuf::DRM_ABGR8888,
        bwl_common::ahb::FORMAT_R8G8B8X8_UNORM => dmabuf::DRM_XBGR8888,
        bwl_common::ahb::FORMAT_R10G10B10A2_UNORM => dmabuf::DRM_ABGR2101010,
        bwl_common::ahb::FORMAT_R16G16B16A16_FLOAT => dmabuf::fourcc(b'A', b'B', b'4', b'H'),
        _ => dmabuf::DRM_ARGB8888,
    }
}

/// Put a present's image on the surface now (it becomes the surface content and is shown at once on
/// the layer when the scene allows it, else on the next scene).
fn latch(comp: &mut Comp, chain: u32, q: Queued) {
    let Some(c) = comp.bp.chains.get(&chain) else { return };
    let Some(sid) = c.sid else { return };
    let Some(key) = c.images.get(q.image as usize).copied() else { return };
    if let Some(b) = comp.bufs.dmabufs.get_mut(&key) {
        b.acquire = q.fence;
    }
    let old: Vec<Feedback> = comp.surfaces.get_mut(&sid).map(|s| std::mem::take(&mut s.feedback)).unwrap_or_default();
    for f in old {
        f.discard(comp);
    }
    surface::take_dmabuf(comp, sid, key, None);
    if let Some(s) = comp.surfaces.get_mut(&sid) {
        s.feedback.push(Feedback::Bp { chain, id: q.id });
        s.has_content = true;
    }
    // A toplevel swapchain surface maps with its first image, as a committed buffer would.
    let (role, has_tl, has_popup) = comp.surfaces.get(&sid).map(|s| (s.role, s.xdg_toplevel.is_some(), s.xdg_popup.is_some())).unwrap_or((surface::Role::None, false, false));
    if role == surface::Role::Toplevel && has_tl {
        super::xdg::map_toplevel(comp, sid);
    } else if role == surface::Role::Popup && has_popup {
        super::xdg::popup_commit(comp, sid);
    }
    comp.schedule_render();
    super::scene::commit_latch(comp, sid);
}

fn fence_ready(f: &Option<OwnedFd>) -> bool {
    match f {
        None => true,
        Some(fd) => bwl_common::fence::state(fd.as_raw_fd()) != bwl_common::fence::State::Pending,
    }
}

fn discard_queued(comp: &mut Comp, chain: u32, q: Queued) {
    send_presented(comp, chain, q.id, bwl_common::time::now_ns() as i64, FLAG_DISCARDED);
    send_release(comp, chain, q.image, q.fence);
}

/// Mailbox / immediate: the newest present wins; with latch-when-ready it waits for its fence first.
fn present_mailbox(comp: &mut Comp, chain: u32, q: Queued) {
    let ready = !cfg::switches().latch_ready || fence_ready(&q.fence);
    if ready {
        if let Some(w) = comp.bp.chains.get_mut(&chain).and_then(|c| c.waiting.take()) {
            discard_queued(comp, chain, w);
        }
        latch(comp, chain, q);
        return;
    }
    let raw = q.fence.as_ref().map(|f| f.as_raw_fd()).unwrap_or(-1);
    let key = comp.bp.chains.get(&chain).and_then(|c| c.images.get(q.image as usize).copied()).unwrap_or(0);
    let prev = comp.bp.chains.get_mut(&chain).and_then(|c| c.waiting.replace(q));
    if let Some(p) = prev {
        discard_queued(comp, chain, p);
    }
    comp.reactor.add_fd(raw, libc::POLLIN, Src::Acquire(key | 0x8000_0000));
    comp.bp.chains.get_mut(&chain).map(|c| c.logged = true);
}

/// A waited-for acquire fence signalled (reactor Src::Acquire with the high bit = banner_present).
pub fn on_acquire(comp: &mut Comp, key: BufKey) {
    let chain = comp.bp.chains.iter().find(|(_, c)| c.waiting.as_ref().and_then(|w| c.images.get(w.image as usize)) == Some(&key)).map(|(k, _)| *k);
    if let Some(ch) = chain {
        if let Some(w) = comp.bp.chains.get_mut(&ch).and_then(|c| c.waiting.take()) {
            latch(comp, ch, w);
        }
    }
}

/// Each refresh: FIFO latches the next ready present; pacing clients get the coming vsync.
pub fn on_vsync(comp: &mut Comp, v: &Vsync) {
    if comp.bp.chains.is_empty() {
        return;
    }
    let now = bwl_common::time::now_ns() as i64;
    let interval = if v.interval_ns > 0 { v.interval_ns } else { comp.refresh_ns };
    let next = if v.expected_present_ns > now { v.expected_present_ns } else { now + interval };
    let deadline = if v.deadline_ns > now { v.deadline_ns } else { next - interval / 4 };
    let keys: Vec<u32> = comp.bp.chains.keys().copied().collect();
    for k in keys {
        let take = {
            let Some(c) = comp.bp.chains.get_mut(&k) else { continue };
            if c.pace {
                let (nh, nl) = bwl_common::time::split(next as u64);
                let (dh, dl) = bwl_common::time::split(deadline.max(0) as u64);
                c.res.vsync(nh, nl, dh, dl, interval.clamp(0, u32::MAX as i64) as u32);
            }
            match c.fifo.front() {
                Some(q) if q.desired_ns as i64 <= next && (!cfg::switches().latch_ready || fence_ready(&q.fence)) => c.fifo.pop_front(),
                _ => None,
            }
        };
        if let Some(q) = take {
            latch(comp, k, q);
        }
    }
}

pub fn surface_gone(comp: &mut Comp, sid: Sid) {
    for c in comp.bp.chains.values_mut() {
        if c.sid == Some(sid) {
            c.sid = None;
            c.res.retired(banner_present_swapchain_v1::RetireReason::ReasonLost);
        }
    }
}

impl GlobalDispatch<BannerPresentManagerV1, ()> for Comp {
    fn bind(comp: &mut Comp, _: &DisplayHandle, client: &Client, r: New<BannerPresentManagerV1>, _: &(), di: &mut DataInit<'_, Comp>) {
        let m = di.init(r, ());
        let w = cfg::OUTPUT_W.load(Relaxed);
        let h = cfg::OUTPUT_H.load(Relaxed);
        m.display(if w > 0 { w as u32 } else { 1920 }, if h > 0 { h as u32 } else { 1080 }, cfg::nominal_refresh_ns(), display_flags(comp));
        m.zero_copy(comp.zero_copy as u32);
        comp.bp.managers.push(m);
        slog!("layer", "{} bound banner_present_v1 (Rust adapter): presents go to the display without wl_buffers", comp.client_name(&client.id()));
    }
}

impl Dispatch<BannerPresentManagerV1, ()> for Comp {
    fn request(comp: &mut Comp, _: &Client, _: &BannerPresentManagerV1, req: banner_present_manager_v1::Request, _: &(), _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        if let banner_present_manager_v1::Request::GetSwapchain { id, surface } = req {
            comp.bp.next += 1;
            let key = comp.bp.next;
            let res = di.init(id, key);
            let sid = surface.data::<SurfRef>().map(|d| d.0).filter(|s| comp.surfaces.contains_key(s));
            if let Some(s) = sid {
                let old = comp.surfaces.get(&s).and_then(|x| x.present_chain);
                if let Some(o) = old.and_then(|o| comp.bp.chains.get_mut(&o)) {
                    o.sid = None;
                }
                if let Some(x) = comp.surfaces.get_mut(&s) {
                    x.present_chain = Some(key);
                }
            }
            comp.bp.chains.insert(key, Chain { res, sid, images: Vec::new(), pace: false, mode: MODE_FIFO, fifo: VecDeque::new(), waiting: None, logged: false });
        }
    }
    fn destroyed(comp: &mut Comp, _c: ClientId, r: &BannerPresentManagerV1, _: &()) {
        comp.bp.managers.retain(|m| m != r);
    }
}

impl Dispatch<BannerPresentSwapchainV1, u32> for Comp {
    fn request(comp: &mut Comp, client: &Client, r: &BannerPresentSwapchainV1, req: banner_present_swapchain_v1::Request, key: &u32, _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {
        let chain = *key;
        let cname = comp.client_name(&client.id());
        match req {
            banner_present_swapchain_v1::Request::AddImage { socket, width, height, format, usage_hi, usage_lo } => {
                let ahb = match recv_ahb(&socket) {
                    Ok(a) => a,
                    Err(why) => {
                        slog!("layer", "banner_present: receiving {}'s image failed ({})", cname, why);
                        return;
                    }
                };
                drop(socket);
                let index = comp.bp.chains.get(&chain).map(|c| c.images.len() as u32).unwrap_or(0);
                let bk = comp.bufs.new_key();
                let usage = ((usage_hi as u64) << 32) | usage_lo as u64;
                comp.bufs.dmabufs.insert(bk, DmaBuf {
                    fds: Vec::new(), offsets: Vec::new(), strides: Vec::new(), width: width as i32, height: height as i32,
                    format: ahb_to_drm(format), modifier: crate::present::MOD_INVALID, img: None, import_failed: false, refs: 1,
                    ahb: None, reading: 0, rel_pending: false, rel_owner: None, rel_surface: None, rel_since_ns: 0,
                    owner: Some(Owner::Present { chain, index }), acquire: None,
                });
                ahb::attach_record(comp, bk, ahb, width, height, width, 0, format, crate::present::MOD_INVALID, Some(client.id()));
                if let Some(c) = comp.bp.chains.get_mut(&chain) {
                    c.images.push(bk);
                    if c.images.len() == 1 {
                        slog!("layer", "banner_present: swapchain from {} ({}x{}, {}, usage {:#x}{})", cname, width, height,
                              color::ahb_format_name(format), usage,
                              if usage & bwl_common::ahb::USAGE_COMPOSER_OVERLAY != 0 { ", display-layer ready" } else { "" });
                    }
                }
            }
            banner_present_swapchain_v1::Request::SetColor { .. } => {
                // The colour description of HDR swapchains reaches the layer through wp_color_management;
                // the pair's own colour request is accepted and kept for a later stage.
            }
            banner_present_swapchain_v1::Request::Present { image, present_id_hi, present_id_lo, acquire_fence, desired_ns_hi, desired_ns_lo, mode } => {
                let id = bwl_common::time::join(present_id_hi, present_id_lo);
                let desired_ns = bwl_common::time::join(desired_ns_hi, desired_ns_lo);
                let mode = match mode {
                    wayland_server::WEnum::Value(m) => m as u32,
                    wayland_server::WEnum::Unknown(v) => v,
                };
                let ok = comp.bp.chains.get(&chain).map(|c| (image as usize) < c.images.len() && c.sid.is_some()).unwrap_or(false);
                let q = Queued { image, id, fence: Some(acquire_fence), desired_ns };
                if !ok {
                    discard_queued(comp, chain, q);
                    return;
                }
                comp.stats.note_commit(id, chain);
                if let Some(c) = comp.bp.chains.get_mut(&chain) {
                    c.mode = mode;
                }
                if mode == MODE_FIFO {
                    let latch_now = comp.bp.chains.get(&chain).map(|c| c.fifo.is_empty()).unwrap_or(false) && comp.last_vsync_ns == 0;
                    if latch_now {
                        latch(comp, chain, q);
                    } else if let Some(c) = comp.bp.chains.get_mut(&chain) {
                        c.fifo.push_back(q);
                        // A FIFO queue deeper than the images would starve the client: drop the oldest.
                        while c.fifo.len() > c.images.len().max(2) {
                            let Some(old) = c.fifo.pop_front() else { break };
                            let (ih, il) = bwl_common::time::split(old.id);
                            let t = bwl_common::time::split(bwl_common::time::now_ns());
                            c.res.presented(ih, il, t.0, t.1, cfg::nominal_refresh_ns(), banner_present_swapchain_v1::PresentedFlags::Discarded);
                            if let Some(n) = comp.bp.null_fd.as_ref() {
                                c.res.release(old.image, 0, n.as_fd());
                            }
                        }
                    }
                } else {
                    let _ = mode == MODE_MAILBOX;
                    present_mailbox(comp, chain, q);
                }
            }
            banner_present_swapchain_v1::Request::Pace { enabled } => {
                if let Some(c) = comp.bp.chains.get_mut(&chain) {
                    c.pace = enabled != 0;
                }
            }
            _ => {}
        }
        let _ = r;
    }

    fn destroyed(comp: &mut Comp, _c: ClientId, _r: &BannerPresentSwapchainV1, key: &u32) {
        let Some(c) = comp.bp.chains.remove(key) else { return };
        if let Some(sid) = c.sid {
            if let Some(s) = comp.surfaces.get_mut(&sid) {
                if s.present_chain == Some(*key) {
                    s.present_chain = None;
                }
            }
        }
        for bk in c.images {
            if let Some(b) = comp.bufs.dmabufs.get_mut(&bk) {
                b.owner = None;
                b.rel_owner = None;
            }
            ahb::buffer_resource_gone(comp, bk);
            surface::dmabuf_unref(comp, bk);
        }
        comp.reactor.remove_fd(Src::Acquire(0));
    }
}

fn recv_ahb(sock: &OwnedFd) -> Result<bwl_common::ahb::Ahb, &'static str> {
    let mut p = libc::pollfd { fd: sock.as_raw_fd(), events: libc::POLLIN, revents: 0 };
    // SAFETY: one valid pollfd.
    if unsafe { libc::poll(&mut p, 1, 1000) } <= 0 {
        return Err("nothing on the socket");
    }
    #[cfg(target_os = "android")]
    {
        bwl_common::ahb::Ahb::recv_from_socket(sock.as_raw_fd()).map_err(|_| "recvHandleFromUnixSocket")
    }
    #[cfg(not(target_os = "android"))]
    {
        test_ahb::take().ok_or("recvHandleFromUnixSocket")
    }
}

/// Host tests: images without gralloc (the AHB is a dangling test handle that is never dereferenced).
#[cfg(not(target_os = "android"))]
pub mod test_ahb {
    pub fn take() -> Option<bwl_common::ahb::Ahb> {
        Some(dangling())
    }
    pub fn dangling() -> bwl_common::ahb::Ahb {
        // SAFETY: host builds never dereference or release Ahb (no Drop/describe on non-Android).
        match unsafe { bwl_common::ahb::Ahb::from_raw(std::ptr::NonNull::<bwl_common::ahb::AHardwareBuffer>::dangling().as_ptr()) } {
            Some(a) => a,
            None => unreachable_ahb(),
        }
    }
    fn unreachable_ahb() -> ! {
        std::process::abort()
    }
}
