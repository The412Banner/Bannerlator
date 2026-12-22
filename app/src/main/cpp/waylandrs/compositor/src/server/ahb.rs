//! banner_ahb_v1 (v3) server and the zero-copy records: a client buffer's AHardwareBuffer goes straight
//! onto the game's SurfaceControl layer; the buffer is released when SurfaceFlinger lets go of it, with
//! the display's release fence. Classic ahb_swapchain.c. The same records serve banner_present_v1 images.

use std::collections::HashMap;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};
use std::sync::atomic::Ordering::Relaxed;

use bwl_common::ahb::Ahb;
use bwl_proto::server::banner_ahb::banner_ahb_v1::{self, BannerAhbV1};
use wayland_server::backend::ClientId;
use wayland_server::{Client, DataInit, Dispatch, DisplayHandle, GlobalDispatch, New, Resource};

use super::surface::{self, BufData, BufKey, Owner, Sid};
use super::{color, Comp};
use crate::cfg;
use crate::reactor::Src;
use crate::slog;

#[repr(C)]
struct DmaBufSyncFile {
    flags: u32,
    fd: i32,
}
const DMA_BUF_SYNC_READ: u32 = 1;
// _IOWR('b', 2, struct dma_buf_export_sync_file) / _IOW('b', 3, struct dma_buf_import_sync_file)
const EXPORT_SYNC_FILE: libc::c_ulong = 0xC008_6202;
const IMPORT_SYNC_FILE: libc::c_ulong = 0x4008_6203;

pub struct AhbRec {
    pub id: u64,
    pub ahb: Ahb,
    pub w: u32,
    pub h: u32,
    pub stride: u32,
    pub image_count: u32,
    pub format: u32,
    pub modifier: u64,
    pub client: Option<ClientId>,
    pub resource_alive: bool,
    pub on_layer: bool,
    pub release_pending: bool,
    pub deferred_ns: i64,
    pub surface: Option<Sid>,
    pub release_paced: bool,
    pub fence_wait: Option<OwnedFd>,
    pub client_fence: Option<OwnedFd>,
}

impl AhbRec {
    pub fn free(self, _comp: &mut Comp) {
        // The AHB reference and any fds drop with the record.
    }
}

#[derive(Default)]
pub struct AhbState {
    pub advertised: bool,
    next_id: u64,
    pub tokens: HashMap<u64, BufKey>,
    clients: Vec<BannerAhbV1>,
    mode_sent: Option<bool>,
    announced: Option<Sid>,
    last_chain: Option<(String, u32, u32, u32, u64, u32)>,
    stat_zero_copy: u32,
    fence_client: u32,
    fence_exported: u32,
    fence_none: u32,
    fence_ignored: u32,
    export_failed_logged: bool,
    import_failed_logged: bool,
    client_fence_announced: bool,
    fence_without_ahb_logged: bool,
    last_named: Option<ClientId>,
}

pub fn modifier_text(m: u64) -> &'static str {
    match m {
        crate::present::MOD_QCOM_COMPRESSED => "UBWC (QCOM_COMPRESSED)",
        crate::present::MOD_LINEAR => "linear",
        _ => "unknown modifier",
    }
}

pub fn init(comp: &mut Comp) {
    if !crate::present::layer::available() {
        slog!("layer", "zero-copy: no display layer on this device (see the line above): banner_ahb_v1 not advertised");
        return;
    }
    comp.dh.create_global::<Comp, BannerAhbV1, ()>(3, ());
    comp.ahb.advertised = true;
    slog!("layer", "zero-copy: banner_ahb_v1 version 3 advertised (games built for it present their own gralloc buffers while the switch is on; version 3 drivers attach their render fences{})",
          if cfg::ZC_CLIENT_FENCE.load(Relaxed) { "" } else { " - ignored here, BANNER_WAYLAND_ZC_CLIENT_FENCE=0" });
    let on = comp.zero_copy;
    set_mode(comp, on, false);
}

pub fn advertised(comp: &Comp) -> bool {
    comp.ahb.advertised
}

/// Zero-copy on/off (launch value, or the drawer's live switch).
pub fn set_mode(comp: &mut Comp, on: bool, live: bool) {
    comp.zero_copy = on;
    cfg::ZERO_COPY.store(on, Relaxed);
    if !comp.ahb.advertised {
        if live {
            slog!("layer", "zero-copy switched {} from the drawer, but no display layer is available on this device: no change", if on { "on" } else { "off" });
        }
        return;
    }
    if comp.ahb.mode_sent == Some(on) {
        return;
    }
    comp.ahb.mode_sent = Some(on);
    let mut n = 0;
    for c in &comp.ahb.clients {
        if c.version() >= 2 {
            c.mode(on as u32);
            n += 1;
        }
    }
    n += super::bpresent::mode_changed(comp, on);
    comp.ahb.last_chain = None;
    comp.ahb.announced = None;
    if live {
        slog!("layer", "zero-copy switched {} from the drawer: {} bound program{} told to rebuild their swapchains{}",
              if on { "on" } else { "off" }, n, if n == 1 { "" } else { "s" },
              if on { "; frames go on the display layer once the new gralloc swapchain is up" }
              else { "; gralloc frames still in flight stay on the layer (or take the copy path) until then" });
        comp.flush();
    } else {
        slog!("layer", "zero-copy: {} at launch ({})", if on { "on" } else { "off" },
              if on { "BANNER_WAYLAND_ZERO_COPY=1: games present their own gralloc buffers on the display layer" }
              else { "the drawer's Zero-copy presentation switch turns it on live" });
    }
    comp.note_content();
    comp.schedule_render();
}

pub fn stats_take(comp: &mut Comp) -> u32 {
    std::mem::take(&mut comp.ahb.stat_zero_copy)
}

pub fn fence_stats_take(comp: &mut Comp) -> (u32, u32, u32, u32) {
    let a = &mut comp.ahb;
    (std::mem::take(&mut a.fence_client), std::mem::take(&mut a.fence_exported), std::mem::take(&mut a.fence_none), std::mem::take(&mut a.fence_ignored))
}

pub fn has_ahb(comp: &Comp, key: BufKey) -> bool {
    comp.bufs.dmabufs.get(&key).map(|b| b.ahb.is_some()).unwrap_or(false)
}

/// The buffer is on the game layer already (or on its way there).
pub fn on_layer(comp: &Comp, key: BufKey) -> bool {
    comp.bufs.dmabufs.get(&key).and_then(|b| b.ahb.as_ref()).map(|a| a.on_layer).unwrap_or(false)
}

/// Attach a zero-copy record to a buffer (banner_ahb_v1.attach, banner_present add_image).
pub fn attach_record(comp: &mut Comp, key: BufKey, ahb: Ahb, w: u32, h: u32, stride: u32, image_count: u32, format: u32, modifier: u64, client: Option<ClientId>) -> u64 {
    comp.ahb.next_id += 1;
    let id = comp.ahb.next_id;
    let rec = AhbRec {
        id, ahb, w, h, stride, image_count, format, modifier, client, resource_alive: true, on_layer: false,
        release_pending: false, deferred_ns: 0, surface: None, release_paced: false, fence_wait: None, client_fence: None,
    };
    if let Some(b) = comp.bufs.dmabufs.get_mut(&key) {
        b.ahb = Some(rec);
        b.refs += 1;
    }
    comp.ahb.tokens.insert(id, key);
    id
}

fn export_sync_file(dmabuf_fd: i32) -> Result<Option<OwnedFd>, std::io::Error> {
    let mut a = DmaBufSyncFile { flags: DMA_BUF_SYNC_READ, fd: -1 };
    // SAFETY: valid fd and struct for the dma-buf ioctl.
    let r = unsafe { libc::ioctl(dmabuf_fd, EXPORT_SYNC_FILE as _, &mut a) };
    if r != 0 {
        return Err(std::io::Error::last_os_error());
    }
    // SAFETY: the kernel returned a new fd we own.
    Ok(if a.fd >= 0 { Some(unsafe { OwnedFd::from_raw_fd(a.fd) }) } else { None })
}

fn import_sync_file(dmabuf_fd: i32, fence: &OwnedFd) -> Result<(), std::io::Error> {
    let mut a = DmaBufSyncFile { flags: DMA_BUF_SYNC_READ, fd: fence.as_raw_fd() };
    // SAFETY: valid fds and struct for the dma-buf ioctl.
    let r = unsafe { libc::ioctl(dmabuf_fd, IMPORT_SYNC_FILE as _, &mut a) };
    if r != 0 { Err(std::io::Error::last_os_error()) } else { Ok(()) }
}

/// Put the buffer's frame on the game layer as is. 0 done (also when nothing of it is on screen), -1 unavailable.
pub fn present(comp: &mut Comp, key: BufKey, sid: Option<Sid>, scene_w: i32, scene_h: i32, vsync_id: i64) -> i32 {
    let Some(b) = comp.bufs.dmabufs.get_mut(&key) else { return -1 };
    let fd0 = b.fd0();
    let present_acquire = b.acquire.take();
    let Some(rec) = b.ahb.as_mut() else { return -1 };
    let (acquire, src) = if let Some(f) = rec.client_fence.take() {
        (Some(f), 0)
    } else if let Some(f) = present_acquire {
        (Some(f), 0)
    } else if fd0 >= 0 {
        match export_sync_file(fd0) {
            Ok(Some(f)) => (Some(f), 1),
            Ok(None) => (None, 1),
            Err(e) => {
                if !comp.ahb.export_failed_logged {
                    comp.ahb.export_failed_logged = true;
                    slog!("layer", "zero-copy: DMA_BUF_IOCTL_EXPORT_SYNC_FILE failed ({}): waiting for each frame on the CPU instead (a banner_ahb_v1 version 3 driver attaches its own render fence and avoids this)", e);
                }
                bwl_common::fence::wait(fd0, 100);
                (None, 2)
            }
        }
    } else {
        (None, 2)
    };
    let Some(b) = comp.bufs.dmabufs.get(&key) else { return -1 };
    let Some(rec) = b.ahb.as_ref() else { return -1 };
    let (ahb, w, h, id, fmt, on_layer) = (ahb_clone(&rec.ahb), rec.w, rec.h, rec.id, rec.format, rec.on_layer);
    let color = sid.and_then(|s| color::color_of(comp, s));
    let back_pressure = sid.map(|s| super::bpresent::wants_back_pressure(comp, s)).unwrap_or(false);
    let r = comp.present.layer_present_ahb(&ahb, w as i32, h as i32, acquire, id, scene_w, scene_h, color.as_deref(), fmt, back_pressure, vsync_id);
    if r < 0 {
        return -1;
    }
    if r == 1 {
        return 0;
    }
    if let Some(seq) = comp.present.last_tx_seq() {
        if let Some(s) = sid.and_then(|s| comp.surfaces.get_mut(&s)) {
            let fb: Vec<_> = std::mem::take(&mut s.feedback);
            if cfg::switches().real_present_time {
                comp.bufs.tx_feedback.entry(seq).or_insert_with(|| (bwl_common::time::now_ns() as i64, Vec::new())).1.extend(fb);
            } else {
                let t = bwl_common::time::now_ns() as i64;
                for f in fb {
                    f.presented(comp, t, 1 | 8);
                }
            }
        }
        comp.stats.note_layer_tx(seq, key);
    }
    if !on_layer {
        if let Some(rec) = comp.bufs.dmabufs.get_mut(&key).and_then(|b| b.ahb.as_mut()) {
            rec.on_layer = true;
        }
        comp.ahb.stat_zero_copy += 1;
        cfg::LAST_ZERO_COPY_NS.store(bwl_common::time::now_ns() as i64, Relaxed);
        match src {
            0 => comp.ahb.fence_client += 1,
            1 => comp.ahb.fence_exported += 1,
            _ => comp.ahb.fence_none += 1,
        }
        comp.stats.zero_copy_frame();
    }
    if let Some(s) = sid {
        if comp.ahb.announced != Some(s) {
            comp.ahb.announced = Some(s);
            let name = comp.describe(s);
            slog!("layer", "zero-copy: presenting {} without a copy", name);
        }
    }
    0
}

/// The surface let go of a buffer: if it is on the layer its release waits for SurfaceFlinger.
pub fn defer_release(comp: &mut Comp, key: BufKey, owner: &Owner, sid: Sid, paced: bool) -> bool {
    let Some(b) = comp.bufs.dmabufs.get_mut(&key) else { return false };
    let alive_owner = b.owner.clone();
    let Some(rec) = b.ahb.as_mut() else { return false };
    if !rec.on_layer {
        rec.client_fence = None;
    }
    let same = match (&alive_owner, owner) {
        (Some(Owner::Wl(a)), Owner::Wl(o)) => a == o,
        (Some(Owner::Present { chain: a, index: i }), Owner::Present { chain, index }) => a == chain && i == index,
        _ => false,
    };
    if !(rec.on_layer && same) {
        return false;
    }
    rec.release_pending = true;
    rec.deferred_ns = bwl_common::time::now_ns() as i64;
    rec.surface = Some(sid);
    rec.release_paced = paced;
    true
}

/// SurfaceFlinger released the buffer behind `token` (binder thread -> host queue).
pub fn layer_released(comp: &mut Comp, token: u64, fence: Option<OwnedFd>) {
    let Some(key) = comp.ahb.tokens.get(&token).copied() else { return };
    let Some(b) = comp.bufs.dmabufs.get_mut(&key) else { return };
    let fd0 = b.fd0();
    let is_present = matches!(b.owner, Some(Owner::Present { .. }));
    let Some(rec) = b.ahb.as_mut() else { return };
    rec.on_layer = false;
    if let Some(f) = fence {
        if is_present {
            // banner_present: the release event carries the fence; nobody waits. It still goes out on the
            // FPS limiter's cadence (with its fence), as every other released buffer does.
            send_deferred_release(comp, key, Some(f));
            maybe_free(comp, key);
            return;
        }
        let imported = fd0 >= 0 && import_sync_file(fd0, &f).is_ok();
        if !imported {
            if fd0 >= 0 && !comp.ahb.import_failed_logged {
                comp.ahb.import_failed_logged = true;
                slog!("layer", "zero-copy: DMA_BUF_IOCTL_IMPORT_SYNC_FILE failed ({}): releases wait for the display's fence here instead",
                      std::io::Error::last_os_error());
            }
            if bwl_common::fence::state(f.as_raw_fd()) != bwl_common::fence::State::Signaled {
                let raw = f.as_raw_fd();
                if let Some(rec) = comp.bufs.dmabufs.get_mut(&key).and_then(|b| b.ahb.as_mut()) {
                    rec.fence_wait = Some(f);
                }
                comp.reactor.add_fd(raw, libc::POLLIN, Src::AhbRelease(key));
                return;
            }
        }
    }
    send_deferred_release(comp, key, None);
    maybe_free(comp, key);
}

pub fn on_release_fence(comp: &mut Comp, key: BufKey) {
    comp.reactor.remove_fd(Src::AhbRelease(key));
    if let Some(rec) = comp.bufs.dmabufs.get_mut(&key).and_then(|b| b.ahb.as_mut()) {
        rec.fence_wait = None;
    }
    send_deferred_release(comp, key, None);
    maybe_free(comp, key);
}

fn send_deferred_release(comp: &mut Comp, key: BufKey, fence: Option<OwnedFd>) {
    let Some(b) = comp.bufs.dmabufs.get_mut(&key) else { return };
    let owner = b.owner.clone();
    let Some(rec) = b.ahb.as_mut() else { return };
    if !(rec.release_pending && rec.resource_alive) {
        return;
    }
    rec.release_pending = false;
    let (sid, paced, since) = (rec.surface.take(), rec.release_paced, rec.deferred_ns);
    let Some(owner) = owner else { return };
    // Only a banner_present release carries the display's fence in its event; a wl_buffer's fence was
    // imported into the dma-buf or waited for above.
    let fence = if matches!(owner, Owner::Present { .. }) { fence } else { None };
    surface::banner_release_buffer(comp, sid.filter(|s| comp.surfaces.contains_key(s)), owner, paced, since, fence);
}

fn maybe_free(comp: &mut Comp, key: BufKey) {
    let free = comp.bufs.dmabufs.get(&key).and_then(|b| b.ahb.as_ref())
        .map(|r| !r.resource_alive && !r.on_layer && r.fence_wait.is_none()).unwrap_or(false);
    if free {
        if let Some(rec) = comp.bufs.dmabufs.get_mut(&key).and_then(|b| b.ahb.take()) {
            comp.ahb.tokens.remove(&rec.id);
            rec.free(comp);
        }
        surface::dmabuf_unref(comp, key);
    }
}

/// The wl_buffer (or present image slot) went away.
pub fn buffer_resource_gone(comp: &mut Comp, key: BufKey) {
    if let Some(rec) = comp.bufs.dmabufs.get_mut(&key).and_then(|b| b.ahb.as_mut()) {
        rec.resource_alive = false;
        rec.release_pending = false;
    } else {
        return;
    }
    maybe_free(comp, key);
}

pub fn surface_gone(comp: &mut Comp, sid: Sid) {
    for b in comp.bufs.dmabufs.values_mut() {
        if let Some(r) = b.ahb.as_mut() {
            if r.surface == Some(sid) {
                r.surface = None;
            }
        }
    }
    if comp.ahb.announced == Some(sid) {
        comp.ahb.announced = None;
    }
}

fn recv_ahb(sock: &OwnedFd) -> Result<Ahb, &'static str> {
    let mut p = libc::pollfd { fd: sock.as_raw_fd(), events: libc::POLLIN, revents: 0 };
    loop {
        // SAFETY: one valid pollfd.
        let r = unsafe { libc::poll(&mut p, 1, 1000) };
        if r < 0 && std::io::Error::last_os_error().raw_os_error() == Some(libc::EINTR) {
            continue;
        }
        if r <= 0 {
            return Err("nothing on the socket");
        }
        break;
    }
    #[cfg(target_os = "android")]
    {
        Ahb::recv_from_socket(sock.as_raw_fd()).map_err(|_| "recvHandleFromUnixSocket")
    }
    #[cfg(not(target_os = "android"))]
    {
        Err("recvHandleFromUnixSocket")
    }
}

/// One more reference to a gralloc buffer (host builds have no gralloc: a bare copy of the handle).
pub fn ahb_clone(a: &Ahb) -> Ahb {
    #[cfg(target_os = "android")]
    {
        a.clone()
    }
    #[cfg(not(target_os = "android"))]
    {
        // SAFETY: host builds never dereference or release an Ahb (no Drop off Android).
        unsafe { Ahb::from_raw(a.as_ptr()) }.unwrap_or_else(|| super::bpresent::test_ahb::dangling())
    }
}

pub fn ahb_describe(a: &Ahb) -> bwl_common::ahb::AHardwareBufferDesc {
    #[cfg(target_os = "android")]
    {
        a.describe()
    }
    #[cfg(not(target_os = "android"))]
    {
        let _ = a;
        bwl_common::ahb::AHardwareBufferDesc::default()
    }
}

impl GlobalDispatch<BannerAhbV1, ()> for Comp {
    fn bind(comp: &mut Comp, _: &DisplayHandle, client: &Client, r: New<BannerAhbV1>, _: &(), di: &mut DataInit<'_, Comp>) {
        let res = di.init(r, ());
        let ver = res.version();
        if ver >= 2 {
            res.mode(comp.zero_copy as u32);
        }
        comp.ahb.clients.push(res);
        if comp.ahb.last_named.as_ref() != Some(&client.id()) {
            comp.ahb.last_named = Some(client.id());
            let cf = cfg::ZC_CLIENT_FENCE.load(Relaxed);
            slog!("layer", "zero-copy: {} bound banner_ahb_v1 version {} ({}{})", comp.client_name(&client.id()), ver,
                  if ver >= 3 { "follows the live switch, can attach its render fences" }
                  else if ver >= 2 { "follows the live switch; acquire fences come from the dma-buf only" }
                  else { "version 1: decides from its launch environment only" },
                  if ver >= 3 && !cf { " - ignored, BANNER_WAYLAND_ZC_CLIENT_FENCE=0" } else { "" });
        }
    }
}

impl Dispatch<BannerAhbV1, ()> for Comp {
    fn request(comp: &mut Comp, client: &Client, _: &BannerAhbV1, req: banner_ahb_v1::Request, _: &(), _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {
        let cname = comp.client_name(&client.id());
        match req {
            banner_ahb_v1::Request::Attach { buffer, socket, width, height, stride, modifier_hi, modifier_lo, image_count } => {
                let Some(BufData::Dmabuf(key)) = buffer.data::<BufData>().cloned() else {
                    slog!("layer", "zero-copy: {} attached an AHardwareBuffer to a non-dma-buf wl_buffer, ignored", cname);
                    return;
                };
                if has_ahb(comp, key) {
                    return;
                }
                let ahb = match recv_ahb(&socket) {
                    Ok(a) => a,
                    Err(why) => {
                        slog!("layer", "zero-copy: receiving {}'s AHardwareBuffer failed ({})", cname, why);
                        return;
                    }
                };
                drop(socket);
                let d = ahb_describe(&ahb);
                let (bw, bh) = comp.bufs.dmabufs.get(&key).map(|b| (b.width, b.height)).unwrap_or((0, 0));
                if d.width as i32 != bw || d.height as i32 != bh || width as i32 != bw || height as i32 != bh {
                    slog!("layer", "zero-copy: {}'s AHardwareBuffer is {}x{} but its wl_buffer {}x{}, ignored", cname, d.width, d.height, bw, bh);
                    return;
                }
                let modifier = ((modifier_hi as u64) << 32) | modifier_lo as u64;
                let st = if d.stride != 0 { d.stride } else { stride };
                attach_record(comp, key, ahb, width, height, st, image_count, d.format, modifier, Some(client.id()));
                let chain = (cname.clone(), width, height, image_count, modifier, d.format);
                if comp.ahb.last_chain.as_ref() != Some(&chain) {
                    comp.ahb.last_chain = Some(chain);
                    slog!("layer", "zero-copy: AHB swapchain from {} ({} images, {}x{}, {}, {}, stride {} px)", cname, image_count, width, height,
                          color::ahb_format_name(d.format), modifier_text(modifier), st);
                }
            }
            banner_ahb_v1::Request::Fence { buffer, fd } => {
                let key = match buffer.data::<BufData>() {
                    Some(BufData::Dmabuf(k)) if has_ahb(comp, *k) => *k,
                    _ => {
                        if !comp.ahb.fence_without_ahb_logged {
                            comp.ahb.fence_without_ahb_logged = true;
                            slog!("layer", "zero-copy: {} sent a render fence for a wl_buffer without an AHardwareBuffer, ignored", cname);
                        }
                        return;
                    }
                };
                if !cfg::ZC_CLIENT_FENCE.load(Relaxed) {
                    comp.ahb.fence_ignored += 1;
                    return;
                }
                if let Some(rec) = comp.bufs.dmabufs.get_mut(&key).and_then(|b| b.ahb.as_mut()) {
                    rec.client_fence = Some(fd);
                }
                if !comp.ahb.client_fence_announced {
                    comp.ahb.client_fence_announced = true;
                    slog!("layer", "zero-copy: {} attaches its render fences (banner_ahb_v1 version 3): the display waits on the game's own fence; no dma-buf sync_file export needed", cname);
                }
            }
            _ => {}
        }
    }

    fn destroyed(comp: &mut Comp, _c: ClientId, r: &BannerAhbV1, _: &()) {
        comp.ahb.clients.retain(|c| c != r);
    }
}
