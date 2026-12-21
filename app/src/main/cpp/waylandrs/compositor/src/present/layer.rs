//! SurfaceControl child layers of the screen surface (Classic sc_layer.c, map P6): "banner_wayland_game"
//! (z 1) and "banner_wayland_overlay" (z 2). The completion callback (binder thread) only reads the fences
//! and posts them to the compositor thread; everything else happens there.

use std::ffi::c_void;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};
use std::sync::atomic::{AtomicI32, AtomicU64, Ordering};

use super::{Draw, HdrFrame, ImgId, Presenter, MOD_LINEAR, MOD_QCOM_COMPRESSED};
use crate::cfg;
use crate::color_types::{BannerColor, HdrPath};
use crate::host::{self, Msg};
use crate::ndk;
use crate::server::color;
use crate::slog;

const GAME: usize = 0;
const OVERLAY: usize = 1;
const POOL_MAX: usize = 5;
const VIS_HIDE: i8 = 0;
const VIS_SHOW: i8 = 1;
const TRANSLUCENT: i8 = 1;
const OPAQUE: i8 = 2;
#[cfg_attr(not(target_os = "android"), allow(dead_code))]
const USAGE_VENDOR_UBWC: u64 = 1 << 28;
#[cfg_attr(not(target_os = "android"), allow(dead_code))]
const USAGE_CPU_READ_RARELY: u64 = 2;
#[cfg_attr(not(target_os = "android"), allow(dead_code))]
const USAGE_CPU_WRITE_RARELY: u64 = 2 << 4;

static PENDING_CB: AtomicI32 = AtomicI32::new(0);
static TX_SEQ: AtomicU64 = AtomicU64::new(0);

pub fn pending_callbacks() -> i32 {
    PENDING_CB.load(Ordering::Relaxed)
}

/// The SurfaceControl API (API 29) is all there: the layer path exists.
pub fn available() -> bool {
    static S: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *S.get_or_init(|| {
        if ndk::get_native_handle().is_none() {
            slog!("layer", "unavailable: libnativewindow.so has no AHardwareBuffer_getNativeHandle");
            return false;
        }
        if let Err(why) = dlopen_libandroid() {
            slog!("layer", "unavailable: dlopen(libandroid.so): {}", why);
            return false;
        }
        let all = ndk::sc_create_from_window().is_some() && ndk::sc_release().is_some() && ndk::tx_create().is_some()
            && ndk::tx_delete().is_some() && ndk::tx_apply().is_some() && ndk::tx_set_buffer().is_some() && ndk::tx_set_z_order().is_some()
            && ndk::tx_set_visibility().is_some() && ndk::tx_set_geometry().is_some() && ndk::tx_set_transparency().is_some()
            && ndk::tx_reparent().is_some() && ndk::tx_set_on_complete().is_some() && ndk::stats_prev_release_fence().is_some();
        if !all {
            slog!("layer", "unavailable: libandroid.so lacks part of the ASurfaceControl API (Android 10+)");
        }
        all
    })
}

/// libandroid.so loads (Classic sc_layer load_api: NOLOAD first, then a real dlopen); Err = dlerror().
fn dlopen_libandroid() -> Result<(), String> {
    let name = c"libandroid.so";
    // SAFETY: plain libdl calls with a NUL-terminated name; the handle is never closed (process lifetime).
    unsafe {
        let mut h = libc::dlopen(name.as_ptr(), libc::RTLD_NOW | libc::RTLD_NOLOAD);
        if h.is_null() {
            h = libc::dlopen(name.as_ptr(), libc::RTLD_NOW);
        }
        if !h.is_null() {
            return Ok(());
        }
        let e = libc::dlerror();
        Err(if e.is_null() { "unknown error".to_string() } else { std::ffi::CStr::from_ptr(e).to_string_lossy().into_owned() })
    }
}

/// The gralloc handle's fd and int counts for the pool log lines (-1, -1 when unreadable).
#[cfg_attr(not(target_os = "android"), allow(dead_code))]
fn handle_counts(ahb: &bwl_common::ahb::Ahb) -> (i32, i32) {
    let Some(gnh) = ndk::get_native_handle() else { return (-1, -1) };
    // SAFETY: valid AHB; the handle lives as long as the buffer.
    let nh = unsafe { gnh(ahb.as_ptr()) };
    if nh.is_null() {
        return (-1, -1);
    }
    // SAFETY: native_handle header fields.
    unsafe { ((*nh).num_fds, (*nh).num_ints) }
}

pub fn can_tag_hdr() -> bool {
    available() && ndk::tx_set_dataspace().is_some()
}

pub fn hdr_symbols() -> String {
    if !available() {
        return "no display layers".into();
    }
    format!("setBufferDataSpace {}, setHdrMetadata_smpte2086 {}, setHdrMetadata_cta861_3 {}, setDesiredHdrHeadroom {}",
            if ndk::tx_set_dataspace().is_some() { "yes" } else { "NO" },
            if ndk::tx_set_hdr_smpte2086().is_some() { "yes" } else { "no" },
            if ndk::tx_set_hdr_cta861().is_some() { "yes" } else { "no" },
            if ndk::tx_set_desired_headroom().is_some() { "yes (asked for per HDR frame: content peak / SDR white)" } else { "no (Android < 15)" })
}

/// One-shot probe: can the kernel export sync_files from the game's dma-buf?
pub fn probe_dmabuf_fd(fd: i32) {
    static DONE: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);
    if DONE.swap(true, Ordering::Relaxed) {
        return;
    }
    #[repr(C)]
    struct S {
        flags: u32,
        fd: i32,
    }
    let mut s = S { flags: 1, fd: -1 };
    // SAFETY: DMA_BUF_IOCTL_EXPORT_SYNC_FILE on the caller's dma-buf fd with a valid struct.
    let r = unsafe { libc::ioctl(fd, 0xC008_6202u32 as _, &mut s) };
    if r == 0 {
        slog!("layer", "kernel exports sync_file fences from the game's dma-buf: zero-copy acquire fences can come from the buffer itself");
        if s.fd >= 0 {
            // SAFETY: closing the fd the kernel just gave us.
            unsafe { libc::close(s.fd) };
        }
    } else {
        slog!("layer", "DMA_BUF_IOCTL_EXPORT_SYNC_FILE on the game's dma-buf failed ({}): acquire fences must be exported by the game's driver (sync_fd) instead",
              std::io::Error::last_os_error());
    }
}

/// (dma-buf fd (borrowed from the handle), modifier, stride px, AHB format) of a gralloc buffer.
pub fn native_handle_layout(ahb: &bwl_common::ahb::Ahb) -> Option<(i32, u64, u32, u32)> {
    let gnh = ndk::get_native_handle()?;
    // SAFETY: valid AHB; the handle lives as long as the buffer.
    let nh = unsafe { gnh(ahb.as_ptr()) };
    if nh.is_null() {
        return None;
    }
    // SAFETY: native_handle ABI: header then numFds fds then numInts ints.
    let (nfds, nints, data) = unsafe { ((*nh).num_fds, (*nh).num_ints, (*nh).data.as_ptr()) };
    if nfds < 1 {
        return None;
    }
    // SAFETY: index 0 < numFds.
    let fd = unsafe { *data };
    let modifier = sniff_modifier(nfds, nints, data).unwrap_or(MOD_LINEAR);
    let d = crate::server::ahb::ahb_describe(ahb);
    Some((fd, modifier, d.stride, d.format))
}

/// QTI gralloc handle: magic 'gmsm' after the fds, then flags; 0x08000000 = UBWC (as Mesa's u_gralloc).
fn sniff_modifier(nfds: i32, nints: i32, data: *const i32) -> Option<u64> {
    if nints < 2 {
        return None;
    }
    // SAFETY: indices nfds and nfds+1 lie within the ints part (nints >= 2).
    let (magic, flags) = unsafe { (*data.add(nfds as usize), *data.add(nfds as usize + 1)) };
    let gmsm = (b'g' as i32) << 24 | (b'm' as i32) << 16 | (b's' as i32) << 8 | b'm' as i32;
    if magic != gmsm {
        return None;
    }
    Some(if flags & 0x0800_0000 != 0 { MOD_QCOM_COMPRESSED } else { MOD_LINEAR })
}

#[derive(Default)]
struct PoolSlot {
    ahb: Option<bwl_common::ahb::Ahb>,
    img: Option<ImgId>,
    w: i32,
    h: i32,
    fmt: u32,
    release_fd: Option<OwnedFd>,
    busy: bool,
}

struct Layer {
    name: &'static std::ffi::CStr,
    z: i32,
    pool_n: usize,
    slots: Vec<PoolSlot>,
    sc: *mut ndk::ASurfaceControl,
    win: *mut ndk::ANativeWindow,
    shown: bool,
    cur_slot: Option<usize>,
    cur_token: Option<u64>,
    geo: Option<(ndk::ARect, ndk::ARect)>,
    tier: u32,
    first_logged: bool,
    drop_logged_ns: u64,
    drops_unlogged: u32,
    logged_layout: Option<(i32, i32, u32, u32, u64)>,
    votes_rate: bool,
    fps_applied: f32,
    recreate_pending: bool,
    ds_applied: i32,
    md_applied: u32,
    hr_applied: f32,
    transparency: i8,
    back_pressure: bool,
}

impl Layer {
    fn new(name: &'static std::ffi::CStr, z: i32, pool_n: usize, votes: bool) -> Layer {
        Layer {
            name, z, pool_n, slots: (0..POOL_MAX).map(|_| PoolSlot::default()).collect(), sc: std::ptr::null_mut(), win: std::ptr::null_mut(),
            shown: false, cur_slot: None, cur_token: None, geo: None, tier: 0, first_logged: false, drop_logged_ns: 0, drops_unlogged: 0,
            logged_layout: None, votes_rate: votes, fps_applied: -1.0, recreate_pending: false, ds_applied: -1, md_applied: 0, hr_applied: -1.0,
            transparency: 0, back_pressure: false,
        }
    }
    fn label(&self) -> String {
        self.name.to_string_lossy().into_owned()
    }
}

pub struct Layers {
    l: [Layer; 2],
    pub stat_frames: u32,
    pub pool_drops: u32,
    pub last_tx_seq: Option<u64>,
    pub gpu_wait_failed_logged: bool,
    blank: Option<bwl_common::ahb::Ahb>,
    game_geo: Option<(ndk::ARect, ndk::ARect)>,
    overlay_declined: Option<bool>,
    two_logged: bool,
    tx: *mut ndk::ASurfaceTransaction,
    timeline_logged: bool,
    hr_unavailable_logged: bool,
    /// Present fences of applied transactions (seq -> zero-copy) waiting to signal.
    fence_pending: Vec<(u64, OwnedFd, bool)>,
    /// Pool format of the HDR picture (RGBA1010102 until gralloc refuses one; then RGBA8 for good).
    hdr_pool_fmt: u32,
    hdr_tm_said: Option<bool>,
    /// The last take_free_slot failed because a buffer could not be made (not because all are held).
    alloc_failed: bool,
}

/// Binder-thread context of one transaction's completion.
struct Ctx {
    seq: u64,
    sc: usize,
    layer: i32,
    prev_slot: i32,
    prev_token: u64,
    retire: bool,
    zero_copy: bool,
    want_present: bool,
}

/// ASurfaceTransaction_setOnComplete callback (binder thread): read the fences, hand them over.
unsafe extern "C" fn on_complete(ctx: *mut c_void, stats: *mut ndk::ASurfaceTransactionStats) {
    if ctx.is_null() {
        return;
    }
    // SAFETY: ctx is the Box we leaked in add_complete; taken back exactly once here.
    let c = unsafe { Box::from_raw(ctx as *mut Ctx) };
    let mut release = None;
    let mut present = None;
    let mut latch = 0;
    if !stats.is_null() {
        if c.sc != 0 && (c.prev_slot >= 0 || c.prev_token != 0) {
            if let Some(f) = ndk::stats_prev_release_fence() {
                // SAFETY: valid stats + the SurfaceControl the replaced buffer sat on.
                let fd = unsafe { f(stats, c.sc as *mut ndk::ASurfaceControl) };
                if fd >= 0 {
                    // SAFETY: the NDK hands us ownership of the fd.
                    release = Some(unsafe { OwnedFd::from_raw_fd(fd) });
                }
            }
        }
        if c.want_present {
            if let Some(f) = ndk::stats_present_fence() {
                // SAFETY: valid stats; we own the returned fd.
                let fd = unsafe { f(stats) };
                if fd >= 0 {
                    // SAFETY: as above.
                    present = Some(unsafe { OwnedFd::from_raw_fd(fd) });
                }
            }
            if let Some(f) = ndk::stats_latch_time() {
                // SAFETY: valid stats.
                latch = unsafe { f(stats) };
            }
        }
    }
    if c.want_present && present.is_none() {
        latch = -latch.max(1);
    }
    PENDING_CB.fetch_sub(1, Ordering::Relaxed);
    host::post(Msg::LayerDone {
        seq: c.seq, layer: c.layer, prev_slot: c.prev_slot, prev_token: c.prev_token, retire_sc: if c.retire { c.sc } else { 0 },
        release_fence: release, present_fence: present, latch_ns: latch, zero_copy: c.zero_copy,
    });
}

impl Layers {
    pub fn new() -> Layers {
        Layers {
            l: [Layer::new(c"banner_wayland_game", 1, 5, true), Layer::new(c"banner_wayland_overlay", 2, 3, false)],
            stat_frames: 0, pool_drops: 0, last_tx_seq: None, gpu_wait_failed_logged: false, blank: None, game_geo: None,
            overlay_declined: None, two_logged: false, tx: std::ptr::null_mut(), timeline_logged: false, hr_unavailable_logged: false,
            fence_pending: Vec::new(), hdr_pool_fmt: bwl_common::ahb::FORMAT_R10G10B10A2_UNORM, hdr_tm_said: None, alloc_failed: false,
        }
    }
}

impl Default for Layers {
    fn default() -> Self {
        Self::new()
    }
}

fn tx_begin(ls: &mut Layers) -> *mut ndk::ASurfaceTransaction {
    if cfg::switches().reuse_tx && !ls.tx.is_null() {
        return ls.tx;
    }
    let Some(create) = ndk::tx_create() else { return std::ptr::null_mut() };
    // SAFETY: NDK constructor.
    let tx = unsafe { create() };
    if cfg::switches().reuse_tx {
        ls.tx = tx;
    }
    tx
}

/// Apply (a reused transaction is cleared by apply and kept; a one-off is deleted).
fn tx_end(ls: &mut Layers, tx: *mut ndk::ASurfaceTransaction, apply: bool) {
    if tx.is_null() {
        return;
    }
    if apply {
        if let Some(a) = ndk::tx_apply() {
            // SAFETY: our transaction.
            unsafe { a(tx) };
        }
    }
    if tx != ls.tx || !apply {
        if let Some(d) = ndk::tx_delete() {
            // SAFETY: our transaction; never used again.
            unsafe { d(tx) };
        }
        if tx == ls.tx {
            ls.tx = std::ptr::null_mut();
        }
    }
}

fn blank_buffer(ls: &mut Layers) -> *mut ndk::AHardwareBuffer {
    #[cfg(target_os = "android")]
    if ls.blank.is_none() {
        let d = bwl_common::ahb::AHardwareBufferDesc { width: 16, height: 16, layers: 1, format: bwl_common::ahb::FORMAT_R8G8B8A8_UNORM,
            usage: bwl_common::ahb::USAGE_GPU_SAMPLED_IMAGE | bwl_common::ahb::USAGE_COMPOSER_OVERLAY | USAGE_CPU_WRITE_RARELY, ..Default::default() };
        if let Ok(b) = bwl_common::ahb::Ahb::allocate(&d) {
            let mut p: *mut c_void = std::ptr::null_mut();
            // SAFETY: CPU-write lock of our fresh buffer, zeroed, unlocked.
            unsafe {
                if ndk::AHardwareBuffer_lock(b.as_ptr(), USAGE_CPU_WRITE_RARELY, -1, std::ptr::null(), &mut p) == 0 && !p.is_null() {
                    let got = b.describe();
                    std::ptr::write_bytes(p as *mut u8, 0, got.stride as usize * 4 * 16);
                    ndk::AHardwareBuffer_unlock(b.as_ptr(), std::ptr::null_mut());
                }
            }
            ls.blank = Some(b);
        }
    }
    ls.blank.as_ref().map(|b| b.as_ptr()).unwrap_or(std::ptr::null_mut())
}

fn add_complete(ls: &mut Layers, tx: *mut ndk::ASurfaceTransaction, li: usize, sc: *mut ndk::ASurfaceControl, prev_slot: Option<usize>, prev_token: Option<u64>, retire: bool, present: bool, zero_copy: bool) -> u64 {
    let seq = TX_SEQ.fetch_add(1, Ordering::Relaxed) + 1;
    let Some(set) = ndk::tx_set_on_complete() else { return seq };
    let ctx = Box::new(Ctx { seq, sc: sc as usize, layer: li as i32, prev_slot: prev_slot.map(|s| s as i32).unwrap_or(-1),
                             prev_token: prev_token.unwrap_or(0), retire, zero_copy, want_present: present });
    PENDING_CB.fetch_add(1, Ordering::Relaxed);
    // SAFETY: the context is reclaimed exactly once in on_complete.
    unsafe { set(tx, Box::into_raw(ctx) as *mut c_void, on_complete) };
    let _ = ls;
    seq
}

fn retire_ops(ls: &mut Layers, tx: *mut ndk::ASurfaceTransaction, sc: *mut ndk::ASurfaceControl) {
    let b = blank_buffer(ls);
    // SAFETY: NDK calls on our transaction/SurfaceControl (all required symbols present: available()).
    unsafe {
        if !b.is_null() {
            if let Some(f) = ndk::tx_set_buffer() { f(tx, sc, b, -1) }
        }
        if let Some(f) = ndk::tx_set_visibility() { f(tx, sc, VIS_HIDE) }
        if let Some(f) = ndk::tx_reparent() { f(tx, sc, std::ptr::null_mut()) }
    }
}

impl Presenter {
    fn apply_frame_rate(&mut self, tx: *mut ndk::ASurfaceTransaction, li: usize) {
        let l = &mut self.layers.l[li];
        let want = if l.votes_rate { cfg::layer_fps() } else { 0.0 };
        if want == l.fps_applied {
            return;
        }
        // SAFETY: NDK calls on our transaction/SurfaceControl.
        unsafe {
            if let Some(f) = ndk::tx_set_frame_rate_strategy() {
                f(tx, l.sc, want, 0, 1);
            } else if let Some(f) = ndk::tx_set_frame_rate() {
                f(tx, l.sc, want, 0);
            } else {
                return;
            }
        }
        let first = l.fps_applied < 0.0;
        l.fps_applied = want;
        if want > 0.0 {
            slog!("layer", "display frame-rate vote on {}: {:.2} Hz", l.label(), want);
        } else if !first {
            slog!("layer", "display frame-rate vote on {} cleared (panel runs free)", l.label());
        }
    }

    fn apply_geometry(&mut self, tx: *mut ndk::ASurfaceTransaction, li: usize, r: [i32; 8]) {
        let src = ndk::ARect { left: r[0], top: r[1], right: r[2], bottom: r[3] };
        let dst = ndk::ARect { left: r[4], top: r[5], right: r[6], bottom: r[7] };
        if li == GAME {
            self.layers.game_geo = Some((src, dst));
        }
        let (ow, oh) = self.output_size();
        let l = &mut self.layers.l[li];
        if l.geo != Some((src, dst)) {
            if let Some(f) = ndk::tx_set_geometry() {
                // SAFETY: NDK call on our transaction/SurfaceControl with valid rects.
                unsafe { f(tx, l.sc, &src, &dst, 0) };
            }
            l.geo = Some((src, dst));
            let cov = if l.ds_applied > 0 {
                let (dw, dh) = (dst.right - dst.left, dst.bottom - dst.top);
                let pct = if ow > 0 && oh > 0 { 100.0 * (dw as f64 * dh as f64) / (ow as f64 * oh as f64) } else { 0.0 };
                format!(" (HDR layer covers {:.0}% of the screen ({}x{} of {}x{}))", pct, dw, dh, ow, oh)
            } else {
                String::new()
            };
            slog!("layer", "{} geometry: buffer {},{}-{},{} -> screen {},{}-{},{}{}", l.label(), r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], cov);
        }
    }

    fn apply_colour(&mut self, tx: *mut ndk::ASurfaceTransaction, li: usize, c: Option<&BannerColor>) {
        let Some(set_ds) = ndk::tx_set_dataspace() else { return };
        let want = c.map(|c| c.dataspace).unwrap_or(0);
        let l = &self.layers.l[li];
        if l.ds_applied < 0 && want == 0 {
            return;
        }
        self.apply_headroom(tx, li, if want != 0 { c } else { None });
        let md = if want != 0 { c.map(|c| c.identity).unwrap_or(0) } else { 0 };
        let l = &mut self.layers.l[li];
        if want == l.ds_applied && md == l.md_applied {
            return;
        }
        // SAFETY: NDK calls on our transaction/SurfaceControl; metadata structs live through the calls.
        unsafe {
            set_ds(tx, l.sc, want);
            let st = c.filter(|c| want != 0 && c.has_st2086).map(|c| ndk::AHdrMetadata_smpte2086 {
                display_primary_red: ndk::AColor_xy { x: c.red[0], y: c.red[1] }, display_primary_green: ndk::AColor_xy { x: c.green[0], y: c.green[1] },
                display_primary_blue: ndk::AColor_xy { x: c.blue[0], y: c.blue[1] }, white_point: ndk::AColor_xy { x: c.white[0], y: c.white[1] },
                max_luminance: c.max_lum, min_luminance: c.min_lum });
            let ct = c.filter(|c| want != 0 && c.has_cta861).map(|c| ndk::AHdrMetadata_cta861_3 { max_content_light_level: c.max_cll, max_frame_average_light_level: c.max_fall });
            if let Some(f) = ndk::tx_set_hdr_smpte2086() {
                f(tx, l.sc, st.as_ref().map(|s| s as *const _).unwrap_or(std::ptr::null()));
            }
            if let Some(f) = ndk::tx_set_hdr_cta861() {
                f(tx, l.sc, ct.as_ref().map(|s| s as *const _).unwrap_or(std::ptr::null()));
            }
        }
        l.ds_applied = want;
        l.md_applied = md;
        match c.filter(|_| want != 0) {
            Some(c) => slog!("color", "{}: dataspace {} ({:#x}) set on the display layer for image description #{}; SMPTE 2086 {}, CTA-861.3 {} [{}]",
                             l.label(), if want == crate::color_types::ADATASPACE_BT2020_PQ { "BT2020_PQ" } else { "HDR" }, want, c.identity,
                             if c.has_st2086 { if ndk::tx_set_hdr_smpte2086().is_some() { "sent" } else { "not supported by this Android" } } else { "none given" },
                             if c.has_cta861 { if ndk::tx_set_hdr_cta861().is_some() { "sent" } else { "not supported by this Android" } } else { "none given" },
                             c.text),
            None => slog!("color", "{}: dataspace back to UNKNOWN (sRGB), HDR metadata cleared - the frame on the layer is not an HDR frame", l.label()),
        }
    }

    fn apply_headroom(&mut self, tx: *mut ndk::ASurfaceTransaction, li: usize, c: Option<&BannerColor>) {
        let Some(f) = ndk::tx_set_desired_headroom() else {
            if c.is_some() && !self.layers.hr_unavailable_logged {
                self.layers.hr_unavailable_logged = true;
                color::note_headroom_request(-1.0);
                slog!("color", "HDR headroom request not available on {} (Android < 15 has no ASurfaceTransaction_setDesiredHdrHeadroom): the layer relies on Android's default",
                      self.layers.l[li].label());
            }
            return;
        };
        let (want, why) = c.map(color::desired_headroom_why).unwrap_or((0.0, String::new()));
        let l = &mut self.layers.l[li];
        if l.hr_applied < 0.0 && want == 0.0 && c.is_none() {
            return;
        }
        if l.hr_applied >= 0.0 && (want - l.hr_applied).abs() < 0.005 {
            return;
        }
        // SAFETY: NDK call on our transaction/SurfaceControl.
        unsafe { f(tx, l.sc, want) };
        l.hr_applied = want;
        color::note_headroom_request(want);
        if want > 0.0 {
            slog!("color", "requested HDR headroom {:.1}x on {} ({})", want, l.label(), why);
        } else if c.is_some() {
            slog!("color", "no HDR headroom requested on {}: {}", l.label(), why);
        } else {
            slog!("color", "HDR headroom request on {} cleared (no preference): the frame on the layer is not HDR", l.label());
        }
    }

    fn ensure_sc(&mut self, li: usize) -> bool {
        if !available() || self.window.is_null() {
            return false;
        }
        let win = self.window;
        if !self.layers.l[li].sc.is_null() && self.layers.l[li].win != win {
            self.retire_sc(li);
        }
        if self.layers.l[li].sc.is_null() {
            let Some(create) = ndk::sc_create_from_window() else { return false };
            // SAFETY: a live window reference and a NUL-terminated name.
            let sc = unsafe { create(win, self.layers.l[li].name.as_ptr()) };
            if sc.is_null() {
                slog!("error", "layer: ASurfaceControl_createFromWindow({}) failed", self.layers.l[li].label());
                return false;
            }
            {
                let l = &mut self.layers.l[li];
                l.sc = sc;
                l.win = win;
                l.ds_applied = -1;
                l.md_applied = 0;
                l.hr_applied = -1.0;
                l.transparency = 0;
                l.back_pressure = false;
            }
            let Some(create_tx) = ndk::tx_create() else { return false };
            // SAFETY: a one-off transaction on our new SurfaceControl.
            let tx = unsafe { create_tx() };
            if !tx.is_null() {
                // SAFETY: as above.
                unsafe {
                    if let Some(f) = ndk::tx_set_z_order() { f(tx, sc, self.layers.l[li].z) }
                    if let Some(f) = ndk::tx_set_visibility() { f(tx, sc, VIS_HIDE) }
                }
                self.apply_frame_rate(tx, li);
                // SAFETY: apply + delete our one-off transaction.
                unsafe {
                    if let Some(f) = ndk::tx_apply() { f(tx) }
                    if let Some(f) = ndk::tx_delete() { f(tx) }
                }
            }
            slog!("layer", "SurfaceControl \"{}\" created as a child of the screen surface (z={})", self.layers.l[li].label(), self.layers.l[li].z);
        }
        true
    }

    fn retire_sc(&mut self, li: usize) {
        let (sc, cur_slot, cur_token, win) = {
            let l = &self.layers.l[li];
            (l.sc, l.cur_slot, l.cur_token, l.win)
        };
        if sc.is_null() {
            return;
        }
        let create = ndk::tx_create();
        // SAFETY: NDK constructor.
        let tx = create.map(|c| unsafe { c() }).unwrap_or(std::ptr::null_mut());
        if !tx.is_null() {
            retire_ops(&mut self.layers, tx, sc);
            add_complete(&mut self.layers, tx, li, sc, cur_slot, cur_token, true, false, false);
            // SAFETY: apply + delete a one-off transaction.
            unsafe {
                if let Some(f) = ndk::tx_apply() { f(tx) }
                if let Some(f) = ndk::tx_delete() { f(tx) }
            }
        } else {
            if let Some(t) = cur_token {
                host::post(Msg::LayerDone { seq: 0, layer: li as i32, prev_slot: -1, prev_token: t, retire_sc: 0, release_fence: None, present_fence: None, latch_ns: 0, zero_copy: false });
            }
            if let Some(r) = ndk::sc_release() {
                // SAFETY: our SurfaceControl reference.
                unsafe { r(sc) };
            }
        }
        slog!("layer", "{}: SurfaceControl retired (window {:p})", self.layers.l[li].label(), win);
        let l = &mut self.layers.l[li];
        l.sc = std::ptr::null_mut();
        l.win = std::ptr::null_mut();
        l.shown = false;
        l.cur_slot = None;
        l.cur_token = None;
        l.geo = None;
        l.fps_applied = -1.0;
        l.recreate_pending = false;
        l.ds_applied = -1;
        l.md_applied = 0;
        l.hr_applied = -1.0;
        l.back_pressure = false;
    }

    fn hide_layer(&mut self, li: usize) {
        let (sc, shown, cur_slot, cur_token) = {
            let l = &self.layers.l[li];
            (l.sc, l.shown, l.cur_slot, l.cur_token)
        };
        if sc.is_null() || !shown {
            return;
        }
        let tx = tx_begin(&mut self.layers);
        if tx.is_null() {
            return;
        }
        let b = blank_buffer(&mut self.layers);
        // SAFETY: NDK calls on our transaction/SurfaceControl.
        unsafe {
            if !b.is_null() {
                if let Some(f) = ndk::tx_set_buffer() { f(tx, sc, b, -1) }
            }
            if let Some(f) = ndk::tx_set_visibility() { f(tx, sc, VIS_HIDE) }
        }
        add_complete(&mut self.layers, tx, li, sc, cur_slot, cur_token, false, false, false);
        tx_end(&mut self.layers, tx, true);
        let l = &mut self.layers.l[li];
        l.shown = false;
        l.cur_slot = None;
        l.cur_token = None;
    }

    /// Top down, so nothing of the scene is ever uncovered for a frame.
    pub fn layer_hide(&mut self) {
        let any = self.layers.l.iter().any(|l| l.shown);
        if !self.layers.l[OVERLAY].sc.is_null() {
            self.layer_hide_overlay();
        }
        self.hide_layer(GAME);
        if any {
            slog!("layer", "layers hidden (scene is not a single fullscreen window)");
        }
    }

    /// The overlay is always retired, never merely hidden (a live second SurfaceControl keeps
    /// SurfaceFlinger on GPU composition); the game layer then gets a fresh SurfaceControl.
    pub fn layer_hide_overlay(&mut self) {
        if self.layers.l[OVERLAY].sc.is_null() {
            return;
        }
        self.hide_layer(OVERLAY);
        self.retire_sc(OVERLAY);
        slog!("layer", "{}: gone (nothing is above the game any more)", self.layers.l[OVERLAY].label());
        if !self.layers.l[GAME].sc.is_null() {
            self.layers.l[GAME].recreate_pending = true;
        }
    }

    pub(crate) fn layer_window_gone(&mut self) {
        if !available() {
            return;
        }
        self.retire_sc(OVERLAY);
        self.retire_sc(GAME);
        let t0 = bwl_common::time::now_ns();
        while PENDING_CB.load(Ordering::Relaxed) > 0 && bwl_common::time::now_ns() - t0 < 300_000_000 {
            std::thread::sleep(std::time::Duration::from_millis(2));
        }
        for li in 0..2 {
            for si in 0..POOL_MAX {
                let s = std::mem::take(&mut self.layers.l[li].slots[si]);
                if let Some(f) = s.release_fd {
                    bwl_common::fence::wait(f.as_raw_fd(), 100);
                }
                if let Some(img) = s.img {
                    self.image_destroy(img);
                }
            }
            self.layers.l[li].first_logged = false;
            self.layers.l[li].logged_layout = None;
        }
    }

    /// Composition-recovery swap: a fresh game SurfaceControl in the same transaction as the old one's
    /// retirement (no frame without the game). Returns the old SurfaceControl.
    fn swap_sc_begin(&mut self, li: usize) -> Option<*mut ndk::ASurfaceControl> {
        let l = &mut self.layers.l[li];
        if !l.recreate_pending {
            return None;
        }
        l.recreate_pending = false;
        if l.sc.is_null() || self.window != l.win {
            return None;
        }
        let create = ndk::sc_create_from_window()?;
        // SAFETY: live window and NUL-terminated name.
        let fresh = unsafe { create(self.window, l.name.as_ptr()) };
        if fresh.is_null() {
            slog!("error", "layer: {}: composition recovery could not create a new SurfaceControl", l.label());
            return None;
        }
        let old = l.sc;
        l.sc = fresh;
        l.shown = false;
        l.geo = None;
        l.fps_applied = -1.0;
        l.ds_applied = -1;
        l.md_applied = 0;
        l.hr_applied = -1.0;
        l.transparency = 0;
        l.back_pressure = false;
        slog!("layer", "composition recovery: {} got a fresh SurfaceControl now that nothing is above the game (measured on this panel: hardware composition does NOT return from this alone)", l.label());
        Some(old)
    }

    /// Process a completion the binder thread posted.
    /// `latch_ns` < 0: the transaction wanted a present time but SurfaceFlinger gave no present fence.
    #[allow(clippy::too_many_arguments)]
    pub fn layer_done(&mut self, layer: i32, prev_slot: i32, retire_sc: usize, release: Option<OwnedFd>, present: Option<OwnedFd>, seq: u64, zero_copy: bool, for_token: bool, latch_ns: i64) -> Option<OwnedFd> {
        if latch_ns < 0 && present.is_none() && seq != 0 {
            self.presented.push((seq, bwl_common::time::now_ns() as i64, zero_copy));
        }
        let mut release = release;
        if (0..2).contains(&layer) && prev_slot >= 0 && (prev_slot as usize) < POOL_MAX && !for_token {
            let s = &mut self.layers.l[layer as usize].slots[prev_slot as usize];
            s.release_fd = release.take();
            s.busy = false;
        }
        if retire_sc != 0 {
            if let Some(r) = ndk::sc_release() {
                // SAFETY: the SurfaceControl this transaction retired; its transaction completed.
                unsafe { r(retire_sc as *mut ndk::ASurfaceControl) };
            }
        }
        if let Some(pf) = present {
            match bwl_common::fence::signal_time_ns(pf.as_raw_fd()) {
                Some(t) => self.presented.push((seq, t as i64, zero_copy)),
                None if bwl_common::fence::state(pf.as_raw_fd()) == bwl_common::fence::State::Pending => {
                    self.fence_watches.push((seq, pf.as_raw_fd()));
                    self.layers.fence_pending.push((seq, pf, zero_copy));
                }
                None => self.presented.push((seq, bwl_common::time::now_ns() as i64, zero_copy)),
            }
        }
        release
    }

    /// A watched present fence signalled: its time is the frame's real on-screen time.
    pub fn present_fence_ready(&mut self, seq: u64) {
        if let Some(pos) = self.layers.fence_pending.iter().position(|e| e.0 == seq) {
            let (s, f, zc) = self.layers.fence_pending.remove(pos);
            let t = bwl_common::fence::signal_time_ns(f.as_raw_fd()).map(|t| t as i64).unwrap_or(bwl_common::time::now_ns() as i64);
            self.presented.push((s, t, zc));
        }
    }

    fn layer_geometry(&mut self, w: i32, h: i32, scene_w: i32, scene_h: i32) -> Result<Option<[i32; 8]>, ()> {
        if !self.update_map_for_layers(scene_w, scene_h) {
            return Err(());
        }
        Ok(self.map_rect(w, h, scene_w, scene_h))
    }

    fn frame_timeline(&mut self, tx: *mut ndk::ASurfaceTransaction, vsync_id: i64) {
        if vsync_id == 0 || !cfg::switches().frame_timeline {
            return;
        }
        if let Some(f) = ndk::tx_set_frame_timeline() {
            // SAFETY: NDK call on our transaction.
            unsafe { f(tx, vsync_id) };
            if !self.layers.timeline_logged {
                self.layers.timeline_logged = true;
                slog!("layer", "layer transactions carry the Choreographer frame timeline (vsync id): SurfaceFlinger latches them for that refresh");
            }
        }
    }

    /// Zero-copy: the game's own AHardwareBuffer on the game layer, its acquire fence to SurfaceFlinger.
    /// 0 on the layer, 1 nothing on screen (layer hidden), -1 unavailable.
    #[allow(clippy::too_many_arguments)]
    pub fn layer_present_ahb(&mut self, ahb: &bwl_common::ahb::Ahb, w: i32, h: i32, acquire: Option<OwnedFd>, token: u64, scene_w: i32, scene_h: i32,
                             color: Option<&BannerColor>, ahb_format: u32, back_pressure: bool, vsync_id: i64) -> i32 {
        self.layers.last_tx_seq = None;
        if !self.ensure_sc(GAME) {
            return -1;
        }
        let r = match self.layer_geometry(w, h, scene_w, scene_h) {
            Err(()) => return -1,
            Ok(None) => {
                self.layer_hide();
                return 1;
            }
            Ok(Some(r)) => r,
        };
        let same = self.layers.l[GAME].cur_token == Some(token) && !self.layers.l[GAME].recreate_pending;
        let tx = tx_begin(&mut self.layers);
        if tx.is_null() {
            return -1;
        }
        if same {
            drop(acquire);
            self.apply_geometry(tx, GAME, r);
            self.apply_frame_rate(tx, GAME);
            self.apply_colour(tx, GAME, color);
            tx_end(&mut self.layers, tx, true);
            return 0;
        }
        let old = self.swap_sc_begin(GAME);
        let sc = self.layers.l[GAME].sc;
        // SAFETY: NDK calls on our transaction/SurfaceControl; the transaction takes the fence fd.
        unsafe {
            if old.is_some() {
                if let Some(f) = ndk::tx_set_z_order() { f(tx, sc, self.layers.l[GAME].z) }
            }
            if let Some(f) = ndk::tx_set_buffer() {
                use std::os::fd::IntoRawFd;
                f(tx, sc, ahb.as_ptr(), acquire.map(|a| a.into_raw_fd()).unwrap_or(-1));
            }
            if self.layers.l[GAME].transparency != OPAQUE {
                if let Some(f) = ndk::tx_set_transparency() { f(tx, sc, OPAQUE) }
                self.layers.l[GAME].transparency = OPAQUE;
            }
        }
        self.apply_geometry(tx, GAME, r);
        self.apply_frame_rate(tx, GAME);
        self.apply_colour(tx, GAME, color);
        if back_pressure != self.layers.l[GAME].back_pressure {
            if let Some(f) = ndk::tx_set_back_pressure() {
                // SAFETY: NDK call (API 31) on our transaction/SurfaceControl.
                unsafe { f(tx, sc, back_pressure) };
            }
            self.layers.l[GAME].back_pressure = back_pressure;
        }
        self.frame_timeline(tx, vsync_id);
        if !self.layers.l[GAME].shown {
            if let Some(f) = ndk::tx_set_visibility() {
                // SAFETY: NDK call.
                unsafe { f(tx, sc, VIS_SHOW) };
            }
        }
        if let Some(o) = old {
            retire_ops(&mut self.layers, tx, o);
        }
        let (cur_slot, cur_token) = (self.layers.l[GAME].cur_slot, self.layers.l[GAME].cur_token);
        let prev_token = if cur_token == Some(token) { None } else { cur_token };
        let seq = add_complete(&mut self.layers, tx, GAME, old.unwrap_or(sc), cur_slot, prev_token, old.is_some(), cfg::switches().real_present_time, true);
        tx_end(&mut self.layers, tx, true);
        self.layers.last_tx_seq = Some(seq);
        let l = &mut self.layers.l[GAME];
        let first_show = !l.shown;
        l.shown = true;
        l.cur_slot = None;
        l.cur_token = Some(token);
        if first_show {
            slog!("layer", "{}: layer shown", l.label());
        }
        if !l.first_logged {
            l.first_logged = true;
            super::signal_first_frame();
        }
        if color.map(|c| c.dataspace != 0).unwrap_or(false) {
            color::frame_shown(color, HdrPath::ZeroCopy, ahb_format);
        }
        0
    }

    fn alloc_slot(&mut self, li: usize, si: usize, w: i32, h: i32, fmt: u32) -> bool {
        #[cfg(not(target_os = "android"))]
        {
            let _ = (li, si, w, h, fmt);
            false
        }
        #[cfg(target_os = "android")]
        {
            let tiers = ["asked for UBWC", "no UBWC request", "linear by request (CPU bit)"];
            loop {
                let tier = self.layers.l[li].tier;
                let mut usage = bwl_common::ahb::USAGE_GPU_FRAMEBUFFER | bwl_common::ahb::USAGE_GPU_SAMPLED_IMAGE | bwl_common::ahb::USAGE_COMPOSER_OVERLAY;
                if tier == 0 {
                    usage |= USAGE_VENDOR_UBWC;
                }
                if tier == 2 {
                    usage |= USAGE_CPU_READ_RARELY;
                }
                let desc = bwl_common::ahb::AHardwareBufferDesc { width: w as u32, height: h as u32, layers: 1, format: fmt, usage, ..Default::default() };
                let label = self.layers.l[li].label();
                let next = |p: &mut Presenter, why: &str| -> bool {
                    if p.layers.l[li].tier >= 2 {
                        slog!("error", "layer: {}: {}", label, why);
                        return false;
                    }
                    p.layers.l[li].tier += 1;
                    true
                };
                let ahb = match bwl_common::ahb::Ahb::allocate(&desc) {
                    Ok(a) => a,
                    Err(_) => {
                        if tier < 2 {
                            slog!("layer", "{}: gralloc refused a {}x{} pool buffer ({}): trying {}", label, w, h, tiers[tier as usize], tiers[tier as usize + 1]);
                            self.layers.l[li].tier += 1;
                            continue;
                        }
                        slog!("error", "layer: {}: AHardwareBuffer_allocate {}x{} (format {:#x}) failed", label, w, h, fmt);
                        return false;
                    }
                };
                let got = ahb.describe();
                let layout = native_handle_layout(&ahb);
                let (nfds, nints) = handle_counts(&ahb);
                let modifier = layout.map(|l| l.1).unwrap_or(if tier == 0 { MOD_QCOM_COMPRESSED } else { MOD_LINEAR });
                let qualcomm = self.gralloc_import();
                let img = if qualcomm {
                    self.import_ahb_as(&ahb, w, h, true)
                } else if layout.is_none() && tier < 2 {
                    slog!("layer", "{}: gralloc handle layout unknown ({} fds, {} ints): using linear pool buffers", label, nfds, nints);
                    self.layers.l[li].tier = 2;
                    continue;
                } else {
                    self.import_ahb_as(&ahb, w, h, true)
                };
                let Some(img) = img else {
                    if qualcomm {
                        // Qualcomm's own driver reads the layout from gralloc itself (Classic SC:431).
                        slog!("layer", "{}: import of a {}x{} gralloc pool buffer ({}) into the compositor's driver failed", label, w, h, tiers[tier as usize]);
                    } else {
                        slog!("layer", "{}: import of a {} {}x{} pool buffer (stride {} px) into the compositor's Turnip failed", label,
                              if modifier == MOD_QCOM_COMPRESSED { "UBWC" } else { "linear" }, w, h, got.stride);
                    }
                    if next(self, "pool buffer import failed") {
                        continue;
                    }
                    return false;
                };
                let l = &mut self.layers.l[li];
                l.slots[si] = PoolSlot { ahb: Some(ahb), img: Some(img), w, h, fmt, release_fd: None, busy: false };
                let key = (w, h, fmt, l.tier, modifier);
                if l.logged_layout != Some(key) {
                    l.logged_layout = Some(key);
                    slog!("layer", "{}: pool buffers {}x{}{}: {} ({}), stride {} px, up to {} buffers (gralloc handle {} fds / {} ints)", l.label(), w, h,
                          if fmt == bwl_common::ahb::FORMAT_R10G10B10A2_UNORM { " 10-bit RGBA1010102" } else { "" },
                          if modifier == MOD_QCOM_COMPRESSED { "UBWC (QCOM_COMPRESSED)" } else { "linear" }, tiers[l.tier as usize], got.stride, l.pool_n,
                          nfds, nints);
                }
                return true;
            }
        }
    }

    /// A pool slot the display does not hold; its pending release fence comes back for a GPU wait.
    fn take_free_slot(&mut self, li: usize, w: i32, h: i32, fmt: u32) -> Option<(usize, Option<OwnedFd>)> {
        let n = self.layers.l[li].pool_n;
        let cur = self.layers.l[li].cur_slot;
        let mut pick = None;
        for i in 0..n {
            let s = &self.layers.l[li].slots[i];
            if Some(i) == cur || s.busy {
                continue;
            }
            let signalled = s.release_fd.as_ref().map(|f| bwl_common::fence::state(f.as_raw_fd()) != bwl_common::fence::State::Pending).unwrap_or(true);
            if signalled {
                pick = Some(i);
                break;
            }
            if pick.is_none() {
                pick = Some(i);
            }
        }
        let i = pick?;
        let mut fd = self.layers.l[li].slots[i].release_fd.take();
        if fd.as_ref().map(|f| bwl_common::fence::state(f.as_raw_fd()) != bwl_common::fence::State::Pending).unwrap_or(false) {
            fd = None;
        }
        let s = &self.layers.l[li].slots[i];
        if s.img.is_some() && (s.w != w || s.h != h || s.fmt != fmt) {
            let old = std::mem::take(&mut self.layers.l[li].slots[i]);
            if let Some(img) = old.img {
                self.image_destroy(img);
            }
            fd = None;
        }
        if self.layers.l[li].slots[i].img.is_none() && !self.alloc_slot(li, i, w, h, fmt) {
            self.layers.alloc_failed = true;
            return None;
        }
        Some((i, fd))
    }

    fn log_drop(&mut self, li: usize) {
        self.layers.pool_drops += 1;
        let l = &mut self.layers.l[li];
        l.drops_unlogged += 1;
        let now = bwl_common::time::now_ns();
        if now >= l.drop_logged_ns + 30_000_000_000 {
            slog!("layer", "{}: no free layer buffer (display still holds all {}): {} frame{} dropped{}", l.label(), l.pool_n, l.drops_unlogged,
                  if l.drops_unlogged == 1 { "" } else { "s" }, if l.drop_logged_ns > 0 { " since the last such line" } else { "" });
            l.drop_logged_ns = now;
            l.drops_unlogged = 0;
        }
    }

    fn present_slot(&mut self, li: usize, si: usize, r: [i32; 8], color: Option<&BannerColor>, translucent: bool, acquire: Option<OwnedFd>, vsync_id: i64) -> bool {
        let tx = tx_begin(&mut self.layers);
        if tx.is_null() {
            return false;
        }
        let old = self.swap_sc_begin(li);
        let sc = self.layers.l[li].sc;
        let ahb = self.layers.l[li].slots[si].ahb.as_ref().map(|a| a.as_ptr()).unwrap_or(std::ptr::null_mut());
        let want_tr = if translucent { TRANSLUCENT } else { OPAQUE };
        // SAFETY: NDK calls on our transaction/SurfaceControl; the transaction takes the fence fd.
        unsafe {
            if old.is_some() {
                if let Some(f) = ndk::tx_set_z_order() { f(tx, sc, self.layers.l[li].z) }
            }
            if let Some(f) = ndk::tx_set_buffer() {
                use std::os::fd::IntoRawFd;
                f(tx, sc, ahb, acquire.map(|a| a.into_raw_fd()).unwrap_or(-1));
            }
            if self.layers.l[li].transparency != want_tr || !cfg::switches().reuse_tx {
                if let Some(f) = ndk::tx_set_transparency() { f(tx, sc, want_tr) }
                self.layers.l[li].transparency = want_tr;
            }
        }
        self.apply_geometry(tx, li, r);
        self.apply_frame_rate(tx, li);
        self.apply_colour(tx, li, color);
        self.frame_timeline(tx, vsync_id);
        if !self.layers.l[li].shown {
            if let Some(f) = ndk::tx_set_visibility() {
                // SAFETY: NDK call.
                unsafe { f(tx, sc, VIS_SHOW) };
            }
        }
        if let Some(o) = old {
            retire_ops(&mut self.layers, tx, o);
        }
        let (cur_slot, cur_token) = (self.layers.l[li].cur_slot, self.layers.l[li].cur_token);
        let seq = add_complete(&mut self.layers, tx, li, old.unwrap_or(sc), cur_slot, cur_token, old.is_some(), cfg::switches().real_present_time && li == GAME, false);
        self.layers.l[li].slots[si].busy = true;
        tx_end(&mut self.layers, tx, true);
        if li == GAME {
            self.layers.last_tx_seq = Some(seq);
        }
        let l = &mut self.layers.l[li];
        let first = !l.shown;
        l.shown = true;
        l.cur_slot = Some(si);
        l.cur_token = None;
        if first {
            slog!("layer", "{}: layer shown", l.label());
        }
        self.layers.stat_frames += 1;
        true
    }

    /// One copy of a client frame into the game layer's own pool buffer.
    pub fn layer_present_blit(&mut self, src: ImgId, scene_w: i32, scene_h: i32, color: Option<&BannerColor>) -> i32 {
        self.layers.last_tx_seq = None;
        if !self.ensure_sc(GAME) {
            return -1;
        }
        let (sw, sh) = self.image_size(src);
        let r = match self.layer_geometry(sw, sh, scene_w, scene_h) {
            Err(()) => return -1,
            Ok(None) => {
                self.layer_hide();
                return 0;
            }
            Ok(Some(r)) => r,
        };
        let Some((si, wait)) = self.take_free_slot(GAME, sw, sh, bwl_common::ahb::FORMAT_R8G8B8A8_UNORM) else {
            self.log_drop(GAME);
            return 0;
        };
        let Some(dst) = self.layers.l[GAME].slots[si].img else { return 0 };
        let acquire = match self.layer_blit(src, dst, wait) {
            Ok(a) => a,
            Err(()) => return -1,
        };
        let vsync = crate::present::vsync::last_vsync_id();
        self.present_slot(GAME, si, r, color, false, acquire, vsync);
        if color.map(|c| c.dataspace != 0).unwrap_or(false) {
            color::frame_shown(color, HdrPath::LayerCopy, bwl_common::ahb::FORMAT_R8G8B8A8_UNORM);
        }
        if !self.layers.l[GAME].first_logged {
            self.layers.l[GAME].first_logged = true;
            slog!("layer", "presenting {}x{} game frames on their own SurfaceControl layer ({} pool, {} buffers); HUD and pointer stay Android views above it",
                  sw, sh, if self.layers.l[GAME].tier == 0 { "UBWC" } else { "linear" }, self.layers.l[GAME].pool_n);
            super::signal_first_frame();
        }
        0
    }

    /// The effects chain's result for the game, copied into the game layer's pool buffer.
    pub fn layer_present_pass(&mut self, draws: &[Draw], scene_w: i32, scene_h: i32) -> i32 {
        self.layers.last_tx_seq = None;
        if !self.ensure_sc(GAME) {
            return -1;
        }
        let mut rwh = (0, 0);
        let mut chosen: Option<(usize, [i32; 8])> = None;
        let mut no_geo = false;
        let mut dropped = false;
        let res = {
            let chosen_ref = &mut chosen;
            let no_geo_ref = &mut no_geo;
            let dropped_ref = &mut dropped;
            self.layer_pass(draws, scene_w, scene_h, super::copy::PassTarget::SDR, &mut rwh, &mut |p: &mut Presenter, rw: i32, rh: i32| {
                let Some(r) = p.map_rect(rw, rh, scene_w, scene_h) else {
                    *no_geo_ref = true;
                    return None;
                };
                let Some((si, wait)) = p.take_free_slot(GAME, rw, rh, bwl_common::ahb::FORMAT_R8G8B8A8_UNORM) else {
                    *dropped_ref = true;
                    return None;
                };
                *chosen_ref = Some((si, r));
                p.layers.l[GAME].slots[si].img.map(|img| (img, wait))
            })
        };
        if no_geo {
            self.layer_hide();
            return 0;
        }
        if dropped {
            self.log_drop(GAME);
            return 0;
        }
        let Ok(acquire) = res else { return -1 };
        let Some((si, r)) = chosen else { return -1 };
        let vsync = crate::present::vsync::last_vsync_id();
        self.present_slot(GAME, si, r, None, false, acquire, vsync);
        if !self.layers.l[GAME].first_logged {
            self.layers.l[GAME].first_logged = true;
            slog!("layer", "presenting {}x{} frames on their own SurfaceControl layer ({} pool, {} buffers); HUD and pointer stay Android views above it",
                  rwh.0, rwh.1, if self.layers.l[GAME].tier == 0 { "UBWC" } else { "linear" }, self.layers.l[GAME].pool_n);
            super::signal_first_frame();
        }
        0
    }

    /// HDR route 1 (Classic sc_layer_present_hdr_scene): the whole scene composed into ONE 10-bit PQ BT.2020
    /// picture (SDR content at the SDR white, effects in 10-bit) on the game layer, tagged with the HDR
    /// game's description; tone-mapped to sRGB and untagged while the HDR output switch is off. 0 = shown
    /// (or dropped: no free buffer), -1 = no layer / the 10-bit pass is unavailable (-> the swapchain).
    pub fn layer_present_hdr_scene(&mut self, draws: &[Draw], hf: &HdrFrame, scene_w: i32, scene_h: i32, color: Option<&BannerColor>) -> i32 {
        self.layers.last_tx_seq = None;
        if draws.is_empty() || !self.ensure_sc(GAME) {
            return -1;
        }
        let tm = hf.tonemap;
        let mode = if tm { bwl_fx::HdrMode::Sdr } else { bwl_fx::HdrMode::Pq };
        let target = super::copy::PassTarget { kind: super::copy::K_PICTURE, fmt: bwl_fx::MIXED_FORMAT, hdr: Some((hf, mode)), effects: true };
        let mut rwh = (0, 0);
        let mut chosen: Option<(usize, [i32; 8], u32)> = None;
        let mut no_geo = false;
        let mut dropped = false;
        let res = {
            let chosen_ref = &mut chosen;
            let no_geo_ref = &mut no_geo;
            let dropped_ref = &mut dropped;
            self.layer_pass(draws, scene_w, scene_h, target, &mut rwh, &mut |p: &mut Presenter, rw: i32, rh: i32| {
                let Some(r) = p.map_rect(rw, rh, scene_w, scene_h) else {
                    *no_geo_ref = true;
                    return None;
                };
                let fmt = if tm { bwl_common::ahb::FORMAT_R8G8B8A8_UNORM } else { p.layers.hdr_pool_fmt };
                p.layers.alloc_failed = false;
                let mut got = p.take_free_slot(GAME, rw, rh, fmt).map(|x| (x, fmt));
                if got.is_none() && p.layers.alloc_failed && fmt == bwl_common::ahb::FORMAT_R10G10B10A2_UNORM {
                    p.layers.hdr_pool_fmt = bwl_common::ahb::FORMAT_R8G8B8A8_UNORM;
                    slog!("color", "{}: this device will not make a 10-bit layer buffer (RGBA1010102): the HDR picture goes on 8-bit buffers instead (still tagged BT2020_PQ; less precision)",
                          p.layers.l[GAME].label());
                    got = p.take_free_slot(GAME, rw, rh, bwl_common::ahb::FORMAT_R8G8B8A8_UNORM).map(|x| (x, bwl_common::ahb::FORMAT_R8G8B8A8_UNORM));
                }
                let Some(((si, wait), fmt)) = got else {
                    *dropped_ref = true;
                    return None;
                };
                *chosen_ref = Some((si, r, fmt));
                p.layers.l[GAME].slots[si].img.map(|img| (img, wait))
            })
        };
        if no_geo {
            self.layer_hide();
            return 0;
        }
        if dropped {
            self.log_drop(GAME);
            return 0;
        }
        let Ok(acquire) = res else { return -1 };
        let Some((si, r, fmt)) = chosen else { return -1 };
        let vsync = crate::present::vsync::last_vsync_id();
        // Tone-mapped = plain sRGB: no tag.
        if !self.present_slot(GAME, si, r, if tm { None } else { color }, false, acquire, vsync) {
            return -1;
        }
        if color.map(|c| c.dataspace != 0).unwrap_or(false) {
            color::frame_shown(color, if tm { HdrPath::Tonemapped } else { HdrPath::Composed }, fmt);
        }
        if self.layers.hdr_tm_said != Some(tm) {
            self.layers.hdr_tm_said = Some(tm);
            let l = &self.layers.l[GAME];
            let layout = if l.tier == 0 { "UBWC" } else { "linear" };
            if tm {
                slog!("color", "tone-mapped picture on the game's display layer: {}x{}, {} 8-bit buffers, untagged (sRGB) - HDR output is switched off", rwh.0, rwh.1, layout);
            } else {
                let (ow, oh) = self.output_size();
                let cov = match l.geo {
                    Some((_, dst)) if ow > 0 && oh > 0 => {
                        let (dw, dh) = (dst.right - dst.left, dst.bottom - dst.top);
                        format!(", covers {:.0}% of the screen ({}x{} of {}x{})", 100.0 * (dw as f64 * dh as f64) / (ow as f64 * oh as f64), dw, dh, ow, oh)
                    }
                    _ => String::new(),
                };
                slog!("color", "HDR picture on its own display layer: {}x{}, {} {} buffers, tagged {}{}", rwh.0, rwh.1, layout,
                      if fmt == bwl_common::ahb::FORMAT_R10G10B10A2_UNORM { "10-bit" } else { "8-bit" },
                      if color.map(|c| c.dataspace == crate::color_types::ADATASPACE_BT2020_PQ).unwrap_or(false) { "BT2020_PQ" } else { "HDR" }, cov);
            }
        }
        if !self.layers.l[GAME].first_logged {
            self.layers.l[GAME].first_logged = true;
            super::signal_first_frame();
        }
        0
    }

    /// Unless the display rotates every layer AND the game layer is scaled (measured: a second layer
    /// then drops the frame to GPU composition for good), a second layer is affordable.
    pub fn layer_overlay_affordable(&mut self) -> bool {
        let rot = self.surface_rotation_degrees();
        let declined = match self.layers.game_geo {
            Some((src, dst)) => {
                let (sw, sh) = (src.right - src.left, src.bottom - src.top);
                let (dw, dh) = (dst.right - dst.left, dst.bottom - dst.top);
                rot > 0 && sw > 0 && sh > 0 && (dw != sw || dh != sh)
            }
            None => false,
        };
        if self.layers.overlay_declined != Some(declined) {
            let was = self.layers.overlay_declined;
            self.layers.overlay_declined = Some(declined);
            if declined {
                let (src, dst) = self.layers.game_geo.unwrap_or_default();
                slog!("layer", "overlay layer declined: this display rotates every layer {}° and the game layer is scaled {}x{} -> {}x{}, and on that combination a second layer drops the whole frame to GPU composition for the rest of the session (measured). The window above the game goes on the copy path instead - same picture, one blit.",
                      rot, src.right - src.left, src.bottom - src.top, dst.right - dst.left, dst.bottom - dst.top);
            } else if was == Some(true) {
                slog!("layer", "overlay layer allowed again: the game layer is no longer both rotated and scaled, so a second display layer costs nothing here");
            }
        }
        !declined
    }

    /// The one window above the game on the overlay layer, cropped and placed by `geo`.
    pub fn layer_present_overlay(&mut self, src: ImgId, geo: [i32; 8], translucent: bool) -> i32 {
        if !self.layer_overlay_affordable() || !self.ensure_sc(OVERLAY) {
            return -1;
        }
        let (sw, sh) = self.image_size(src);
        let Some((si, wait)) = self.take_free_slot(OVERLAY, sw, sh, bwl_common::ahb::FORMAT_R8G8B8A8_UNORM) else {
            self.log_drop(OVERLAY);
            return 0;
        };
        let Some(dst) = self.layers.l[OVERLAY].slots[si].img else { return 0 };
        let seq_before = self.last_seq;
        let acquire = match self.layer_blit(src, dst, wait) {
            Ok(a) => a,
            Err(()) => return -1,
        };
        let _ = seq_before;
        self.present_slot(OVERLAY, si, geo, None, translucent, acquire, crate::present::vsync::last_vsync_id());
        if !self.layers.l[OVERLAY].first_logged {
            self.layers.l[OVERLAY].first_logged = true;
            if !self.layers.two_logged {
                self.layers.two_logged = true;
                slog!("layer", "2 display layers in use: \"{}\" (z={}) and \"{}\" (z={}) above it, both children of the screen surface; the app's own views (drawer, HUD, pointer) stay above both. 2 is the cap - more would push SurfaceFlinger into GPU client composition",
                      self.layers.l[GAME].label(), self.layers.l[GAME].z, self.layers.l[OVERLAY].label(), self.layers.l[OVERLAY].z);
            }
        }
        0
    }
}

/// The frame-rate setter (any thread): applied with the next layer transaction.
pub fn set_frame_rate(fps: f32) {
    cfg::set_layer_fps(fps);
}

#[cfg(test)]
mod tests {
    #[test]
    fn qti_handle_sniff() {
        let gmsm = (b'g' as i32) << 24 | (b'm' as i32) << 16 | (b's' as i32) << 8 | b'm' as i32;
        let data = [7, gmsm, 0x0800_0000];
        assert_eq!(super::sniff_modifier(1, 2, data.as_ptr()), Some(super::MOD_QCOM_COMPRESSED));
        let data = [7, gmsm, 0];
        assert_eq!(super::sniff_modifier(1, 2, data.as_ptr()), Some(super::MOD_LINEAR));
        let data = [7, 1234, 0];
        assert_eq!(super::sniff_modifier(1, 2, data.as_ptr()), None);
    }

    /// The overlay gate after the screen swapchain is gone (teardown, FG toggle, HDR switch): the panel's
    /// rotation is the one from the last swapchain build, as Classic kept it, not "unknown".
    #[test]
    fn overlay_gate_keeps_the_rotation_without_a_swapchain() {
        use ash::vk::SurfaceTransformFlagsKHR as T;
        let rect = |l, t, r, b| crate::ndk::ARect { left: l, top: t, right: r, bottom: b };
        let mut p = super::Presenter::new();
        assert_eq!(p.surface_rotation_degrees(), -1, "before the first swapchain");
        p.surface_transform.set(Some(T::ROTATE_90));
        assert!(p.swap.is_none());
        assert_eq!(p.surface_rotation_degrees(), 90);
        p.layers.game_geo = Some((rect(0, 0, 1280, 720), rect(0, 0, 1920, 1080)));
        assert!(!p.layer_overlay_affordable(), "rotated + scaled game layer: no second layer");
        p.layers.game_geo = Some((rect(0, 0, 1920, 1080), rect(0, 0, 1920, 1080)));
        assert!(p.layer_overlay_affordable(), "rotated but not scaled: a second layer is fine");
        p.surface_transform.set(Some(T::IDENTITY));
        p.layers.game_geo = Some((rect(0, 0, 1280, 720), rect(0, 0, 1920, 1080)));
        assert!(p.layer_overlay_affordable(), "upright panel: scaling alone is fine");
        assert_eq!(crate::present::copy::rotation_degrees(Some(T::ROTATE_270)), 270);
        assert_eq!(crate::present::copy::rotation_degrees(Some(T::HORIZONTAL_MIRROR)), 0);
    }
}
