//! banner_present_v1: the Rust adapter presents AHardwareBuffer swapchain images directly. Images are
//! buffer records with a zero-copy record (ahb.rs), so they reach the screen exactly like a Classic
//! gralloc wl_buffer: on the game's SurfaceControl layer without a copy when the scene allows it, else
//! imported into Vulkan and composited. Acquire fences go to SurfaceFlinger (layer) or are checked
//! before the latch (copy path, latch-when-ready); releases carry the display's release fence.

use std::collections::{HashMap, VecDeque};
use std::os::fd::{AsFd, AsRawFd, OwnedFd};
use std::sync::atomic::Ordering::Relaxed;
use std::sync::Arc;

use bwl_proto::server::banner_present::{
    banner_present_manager_v1::{self, BannerPresentManagerV1},
    banner_present_swapchain_v1::{self, BannerPresentSwapchainV1},
};
use wayland_server::backend::ClientId;
use wayland_server::protocol::wl_callback::WlCallback;
use wayland_server::{Client, DataInit, Dispatch, DisplayHandle, GlobalDispatch, New, Resource};

use super::surface::{self, BufKey, DmaBuf, Feedback, Owner, Sid, SurfRef};
use super::{ahb, color, dmabuf, Comp};
use crate::cfg;
use crate::color_types::BannerColor;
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
    /// The HUD counted this present when it arrived (its window was already the HUD's).
    counted: bool,
    /// The swapchain's set_color when this present was made (applies from its latch on).
    color: Option<Arc<BannerColor>>,
    /// The wl_surface.frame callbacks asked for before this present, and their surface. A present commits
    /// the surface without a wl_surface.commit, so they belong to it (Mesa's EGL waits for its callback
    /// before the next eglSwapBuffers when vsync is on).
    frames: Option<(Sid, Vec<WlCallback>)>,
}

/// Reactor key of a banner_present acquire-fence watch (high bit = banner_present, see surface.rs).
const WATCH_BIT: u32 = 0x8000_0000;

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
    /// set_color: the description of the presents that follow (None = SDR).
    color: Option<Arc<BannerColor>>,
    /// The last configure (preferred size) sent.
    configured: Option<(u32, u32)>,
    /// When a present of this swapchain was last latched (0 = never): the latch-ready starvation guard.
    last_latch_ns: i64,
    /// Waiting mailbox presents replaced by a newer one before their fence signalled, since the last latch.
    replaced_unready: u32,
    /// When the starvation guard last found replaced presents (0 = never): it stays on for STARVED_HOLD_NS.
    starved_ns: i64,
    /// The starvation guard has latched an unsignalled mailbox present at least once (logged once).
    starved_logged: bool,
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

fn ahb_to_drm(f: u32) -> u32 {
    match f {
        bwl_common::ahb::FORMAT_R8G8B8A8_UNORM => dmabuf::DRM_ABGR8888,
        bwl_common::ahb::FORMAT_R8G8B8X8_UNORM => dmabuf::DRM_XBGR8888,
        bwl_common::ahb::FORMAT_R10G10B10A2_UNORM => dmabuf::DRM_ABGR2101010,
        bwl_common::ahb::FORMAT_R16G16B16A16_FLOAT => dmabuf::fourcc(b'A', b'B', b'4', b'H'),
        _ => dmabuf::DRM_ARGB8888,
    }
}

/// The size the compositor would like the swapchain's images in: the scene size when the surface's
/// window fills the scene (a fullscreen game: what its own display layer needs), else the size the
/// surface is shown at. None = unknown yet.
fn preferred_size(comp: &Comp, sid: Sid) -> Option<(u32, u32)> {
    let mut root = sid;
    for _ in 0..32 {
        match comp.surfaces.get(&root).and_then(|s| s.parent) {
            Some(p) if comp.surfaces.contains_key(&p) => root = p,
            _ => break,
        }
    }
    let (scene_w, scene_h) = (comp.scene_w, comp.scene_h);
    let r = comp.surfaces.get(&root)?;
    let (rw, rh) = r.size();
    let at_origin = !r.placed || (r.x == 0 && r.y == 0);
    if scene_w > 0 && scene_h > 0 && at_origin && rw == scene_w && rh == scene_h {
        return Some((scene_w as u32, scene_h as u32));
    }
    let (w, h) = comp.surfaces.get(&sid)?.size();
    if w > 0 && h > 0 { Some((w as u32, h as u32)) } else { None }
}

/// banner_present_v1.configure when the preferred size differs from the swapchain's (once per change).
fn maybe_configure(comp: &mut Comp, chain: u32, sid: Sid, key: BufKey) {
    let Some(pref) = preferred_size(comp, sid) else { return };
    let Some(img) = comp.bufs.dmabufs.get(&key).map(|b| (b.width.max(0) as u32, b.height.max(0) as u32)) else { return };
    let Some(c) = comp.bp.chains.get_mut(&chain) else { return };
    if pref == img || c.configured == Some(pref) {
        return;
    }
    c.configured = Some(pref);
    c.res.configure(pref.0, pref.1);
    let who = comp.describe(sid);
    slog!("layer", "banner_present: {} presents {}x{} images; configure sent: the compositor would like {}x{} (shown without scaling{})",
          who, img.0, img.1, pref.0, pref.1,
          if (pref.0 as i32, pref.1 as i32) == (comp.scene_w, comp.scene_h) { ", what its own display layer needs" } else { "" });
}

/// Stop watching a present's acquire fence (before the fence is handed back or dropped).
fn unwatch(comp: &mut Comp, chain: u32, q: &Queued) {
    if let Some(key) = comp.bp.chains.get(&chain).and_then(|c| c.images.get(q.image as usize).copied()) {
        comp.reactor.remove_fd(Src::Acquire(key | WATCH_BIT));
    }
}

/// The present is latched or dropped: its frame callbacks are answered with the surface's next scene.
fn hand_over_frames(comp: &mut Comp, q: &mut Queued) {
    let Some((sid, frames)) = q.frames.take() else { return };
    if let Some(s) = comp.surfaces.get_mut(&sid) {
        s.frames.extend(frames);
        comp.schedule_render();
    }
}

/// Put a present's image on the surface now (it becomes the surface content and is shown at once on
/// the layer when the scene allows it, else on the next scene).
fn latch(comp: &mut Comp, chain: u32, mut q: Queued) {
    hand_over_frames(comp, &mut q);
    let target = comp.bp.chains.get(&chain).and_then(|c| Some((c.sid?, c.images.get(q.image as usize).copied()?)));
    let Some((sid, key)) = target.filter(|(s, _)| comp.surfaces.contains_key(s)) else {
        // Nothing to show it on any more: it goes back at once, with its own fence.
        discard_queued(comp, chain, q, false);
        return;
    };
    if let Some(c) = comp.bp.chains.get_mut(&chain) {
        c.last_latch_ns = bwl_common::time::now_ns() as i64;
        c.replaced_unready = 0;
    }
    let (counted, qcolor) = (q.counted, q.color.clone());
    if let Some(b) = comp.bufs.dmabufs.get_mut(&key) {
        b.acquire = q.fence;
    }
    let old: Vec<Feedback> = comp.surfaces.get_mut(&sid).map(|s| std::mem::take(&mut s.feedback)).unwrap_or_default();
    for f in old {
        f.discard(comp);
    }
    color::present_color(comp, sid, qcolor);
    comp.note_content();
    surface::take_dmabuf(comp, sid, key, None);
    surface::hud_latched(comp, sid, counted);
    if let Some(s) = comp.surfaces.get_mut(&sid) {
        s.feedback.push(Feedback::Bp { chain, id: q.id });
        s.has_content = true;
    }
    maybe_configure(comp, chain, sid, key);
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

/// A present that will never be shown: "presented" as discarded, and its image released with its own
/// acquire fence (the client's rendering into it may still be running; the fence covers it).
/// `replaced` = a newer present of a live surface took its place: the image goes back on the FPS
/// limiter's cadence, exactly like a replaced, never-shown wl_buffer in Classic (so a mailbox game is
/// throttled before it renders, not after); otherwise (no surface any more) at once.
fn discard_queued(comp: &mut Comp, chain: u32, mut q: Queued, replaced: bool) {
    hand_over_frames(comp, &mut q);
    send_presented(comp, chain, q.id, bwl_common::time::now_ns() as i64, FLAG_DISCARDED);
    let sid = comp.bp.chains.get(&chain).and_then(|c| c.sid).filter(|s| comp.surfaces.contains_key(s));
    match sid {
        Some(sid) if replaced => {
            comp.perf.unshown += 1;
            let now = bwl_common::time::now_ns() as i64;
            surface::release_buffer(comp, sid, Owner::Present { chain, index: q.image }, now, q.fence);
        }
        _ => send_release(comp, chain, q.image, q.fence),
    }
}

/// Mailbox / immediate: the newest present wins; with latch-when-ready it waits for its fence first.
fn present_mailbox(comp: &mut Comp, chain: u32, q: Queued) {
    let ready = !cfg::switches().latch_ready || fence_ready(&q.fence);
    if ready {
        if let Some(w) = comp.bp.chains.get_mut(&chain).and_then(|c| c.waiting.take()) {
            unwatch(comp, chain, &w);
            discard_queued(comp, chain, w, true);
        }
        latch(comp, chain, q);
        return;
    }
    let raw = q.fence.as_ref().map(|f| f.as_raw_fd()).unwrap_or(-1);
    let key = comp.bp.chains.get(&chain).and_then(|c| c.images.get(q.image as usize).copied()).unwrap_or(0);
    let prev = comp.bp.chains.get_mut(&chain).and_then(|c| c.waiting.take());
    if let Some(p) = prev {
        if let Some(c) = comp.bp.chains.get_mut(&chain) {
            c.replaced_unready = c.replaced_unready.saturating_add(1);
        }
        unwatch(comp, chain, &p);
        discard_queued(comp, chain, p, true);
    }
    if let Some(c) = comp.bp.chains.get_mut(&chain) {
        c.waiting = Some(q);
    }
    comp.reactor.add_fd(raw, libc::POLLIN, Src::Acquire(key | WATCH_BIT));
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

/// How long the starvation guard stays on after a waiting present was last replaced unready.
const STARVED_HOLD_NS: i64 = 1_000_000_000;

/// Put the unready waiting mailbox present up at this refresh? `replaced` = unready presents replaced
/// since the last latch, the ages in ns: since the last latch, since replaced presents were last seen.
fn starving(replaced: u32, since_latch: i64, since_starved: i64, interval: i64) -> bool {
    since_latch > interval / 2 && (replaced > 0 || since_starved < STARVED_HOLD_NS)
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
        // Latch-ready starvation guard (mailbox): a game that presents faster than the refresh while
        // each frame's GPU work outlasts the gap to its next present replaces every waiting frame
        // before its fence signals, so nothing would ever be shown. When unready frames were replaced and
        // nothing was latched since the previous vsync, the newest waiting frame goes up unsignalled (so a
        // starved game still gets a new frame every refresh); the GPU-side acquire wait covers its
        // rendering. It stays on for a second after the last replaced frame: at about one present per
        // refresh a latch leaves nothing replaced at the next refresh, and only every other frame would
        // go up. Slower games (nothing replaced) keep latch-when-ready.
        let starved = comp.bp.chains.get_mut(&k).and_then(|c| {
            if c.mode == MODE_FIFO || c.waiting.is_none() || !starving(c.replaced_unready, now - c.last_latch_ns, now - c.starved_ns, interval) {
                return None;
            }
            if c.replaced_unready > 0 {
                c.starved_ns = now;
            }
            let first = !c.starved_logged;
            c.starved_logged = true;
            c.waiting.take().map(|w| (w, first))
        });
        if let Some((w, first)) = starved {
            if first {
                slog!("layer", "banner_present: no ready frame at a refresh (each frame's GPU work outlasts the gap to the next present); the newest frame is shown while its rendering finishes");
            }
            unwatch(comp, k, &w);
            latch(comp, k, w);
        }
    }
}

pub fn surface_gone(comp: &mut Comp, sid: Sid) {
    let gone: Vec<u32> = comp.bp.chains.iter().filter(|(_, c)| c.sid == Some(sid)).map(|(k, _)| *k).collect();
    for k in gone {
        let (fifo, waiting) = match comp.bp.chains.get_mut(&k) {
            Some(c) => {
                c.sid = None;
                c.res.retired(banner_present_swapchain_v1::RetireReason::ReasonLost);
                (std::mem::take(&mut c.fifo), c.waiting.take())
            }
            None => continue,
        };
        // Queued presents can never be shown now: hand their images back (fenced) so the client is not
        // left waiting for releases while it rebuilds.
        if let Some(w) = waiting {
            unwatch(comp, k, &w);
            discard_queued(comp, k, w, false);
        }
        for q in fifo {
            discard_queued(comp, k, q, false);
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
            comp.bp.chains.insert(key, Chain { res, sid, images: Vec::new(), pace: false, mode: MODE_FIFO, fifo: VecDeque::new(), waiting: None, logged: false,
                                               color: None, configured: None, last_latch_ns: 0, replaced_unready: 0, starved_ns: 0, starved_logged: false });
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
            banner_present_swapchain_v1::Request::SetColor {
                color_space, red_x, red_y, green_x, green_y, blue_x, blue_y, white_x, white_y, max_luminance, min_luminance, max_cll, max_fall,
            } => {
                // The swapchain's colour space + VkHdrMetadataEXT: the description its next presents carry
                // (what wp_color_management gives other clients). An open HDR gate only; SDR = untagged.
                let md = [red_x, red_y, green_x, green_y, blue_x, blue_y, white_x, white_y, max_luminance, min_luminance, max_cll, max_fall];
                let c = color::desc_from_present(color_space, &md, &cname);
                if let Some(ch) = comp.bp.chains.get_mut(&chain) {
                    ch.color = c;
                }
            }
            banner_present_swapchain_v1::Request::Present { image, present_id_hi, present_id_lo, acquire_fence, desired_ns_hi, desired_ns_lo, mode } => {
                let id = bwl_common::time::join(present_id_hi, present_id_lo);
                let desired_ns = bwl_common::time::join(desired_ns_hi, desired_ns_lo);
                let mode = match mode {
                    wayland_server::WEnum::Value(m) => m as u32,
                    wayland_server::WEnum::Unknown(v) => v,
                };
                let target = comp.bp.chains.get(&chain).filter(|c| (image as usize) < c.images.len()).and_then(|c| c.sid);
                let color = comp.bp.chains.get(&chain).and_then(|c| c.color.clone());
                let mut q = Queued { image, id, fence: Some(acquire_fence), desired_ns, counted: false, color, frames: None };
                let Some(sid) = target else {
                    discard_queued(comp, chain, q, false);
                    return;
                };
                // The HUD's game frames: every present of its window is one, shown or not (Classic counts
                // every commit; a mailbox game that out-runs the display still renders all its frames).
                q.counted = surface::hud_count_present(comp, sid);
                q.frames = comp.surfaces.get_mut(&sid).map(|s| std::mem::take(&mut s.pending_frames)).filter(|f| !f.is_empty()).map(|f| (sid, f));
                comp.stats.note_commit(id, chain);
                if let Some(c) = comp.bp.chains.get_mut(&chain) {
                    c.mode = mode;
                }
                if mode == MODE_FIFO {
                    let latch_now = comp.bp.chains.get(&chain).map(|c| c.fifo.is_empty()).unwrap_or(false) && comp.last_vsync_ns == 0;
                    if latch_now {
                        latch(comp, chain, q);
                    } else {
                        let mut dropped = Vec::new();
                        if let Some(c) = comp.bp.chains.get_mut(&chain) {
                            c.fifo.push_back(q);
                            // A FIFO queue deeper than the images would starve the client: drop the oldest.
                            while c.fifo.len() > c.images.len().max(2) {
                                let Some(old) = c.fifo.pop_front() else { break };
                                dropped.push(old);
                            }
                        }
                        // Released with their own acquire fences: the client may still be rendering into them.
                        for old in dropped {
                            discard_queued(comp, chain, old, true);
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
        if let Some(mut w) = comp.bp.chains.get_mut(key).and_then(|c| c.waiting.take()) {
            unwatch(comp, *key, &w);
            hand_over_frames(comp, &mut w);
        }
        let Some(mut c) = comp.bp.chains.remove(key) else { return };
        // The client may present on its next swapchain only after these are answered.
        for mut q in std::mem::take(&mut c.fifo) {
            hand_over_frames(comp, &mut q);
        }
        // Releases still queued on the limiter's cadence have no swapchain to go to.
        let chain = *key;
        surface::forget_pending_releases(comp, |o| matches!(o, Owner::Present { chain: ch, .. } if *ch == chain));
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

#[cfg(test)]
mod tests {
    use super::{starving, STARVED_HOLD_NS};

    const P: i64 = 8_333_333;

    #[test]
    fn starvation_guard_holds_for_a_second() {
        let never = i64::MAX;
        assert!(!starving(0, 10 * P, never, P), "a slow game: wait for its fence");
        assert!(starving(1, P, never, P), "a frame was replaced unready and nothing went up");
        assert!(!starving(3, P / 4, 0, P), "a frame went up since the last refresh");
        assert!(starving(0, P, P, P), "the refresh after a guard latch, about one present per refresh");
        assert!(!starving(0, P, STARVED_HOLD_NS, P), "not starved for a second: latch when ready again");
    }
}
