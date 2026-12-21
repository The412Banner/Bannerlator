//! Own vsync source (BANNER_WLRS_CHOREOGRAPHER): a "wl-vsync" thread with its own ALooper and
//! AChoreographer. With AChoreographer_postVsyncCallback (API 33) every tick carries the preferred frame
//! timeline (vsync id, expected present time, deadline): the id tags layer transactions
//! (ASurfaceTransaction_setFrameTimeline), the times feed banner_present vsync events and the FIFO /
//! commit-timing barriers. Older Android: postFrameCallback64 (no timeline). Java's nativeVsync ticks are
//! ignored once this source runs.

use std::sync::atomic::{AtomicBool, AtomicI64, Ordering::Relaxed};

#[cfg(target_os = "android")]
use crate::host::{self, Msg, Vsync};
#[cfg(target_os = "android")]
use crate::ndk;
#[cfg(target_os = "android")]
use crate::slog;

static ACTIVE: AtomicBool = AtomicBool::new(false);
static LAST_ID: AtomicI64 = AtomicI64::new(0);
#[cfg_attr(not(target_os = "android"), allow(dead_code))]
static LAST_T: AtomicI64 = AtomicI64::new(0);

pub fn own_source_active() -> bool {
    ACTIVE.load(Relaxed)
}

pub fn last_vsync_id() -> i64 {
    LAST_ID.load(Relaxed)
}

#[cfg(target_os = "android")]
unsafe extern "C" fn on_vsync(data: *const ndk::AChoreographerFrameCallbackData, ctx: *mut std::ffi::c_void) {
    let mut v = Vsync { source_own: true, ..Default::default() };
    // SAFETY: data is valid for the duration of the callback (NDK contract); functions exist (API 33).
    unsafe {
        if let Some(f) = ndk::cbdata_frame_time() { v.frame_time_ns = f(data) }
        let idx = ndk::cbdata_preferred_index().map(|f| f(data)).unwrap_or(0);
        if let Some(f) = ndk::cbdata_vsync_id() { v.vsync_id = f(data, idx) }
        if let Some(f) = ndk::cbdata_expected_present() { v.expected_present_ns = f(data, idx) }
        if let Some(f) = ndk::cbdata_deadline() { v.deadline_ns = f(data, idx) }
    }
    let prev = LAST_T.swap(v.frame_time_ns, Relaxed);
    if prev > 0 && v.frame_time_ns > prev {
        v.interval_ns = v.frame_time_ns - prev;
    }
    LAST_ID.store(v.vsync_id, Relaxed);
    ACTIVE.store(true, Relaxed);
    host::post(Msg::Vsync(v));
    let ch = ctx as *mut ndk::AChoreographer;
    if let Some(post) = ndk::choreo_post_vsync() {
        // SAFETY: re-post on the same choreographer from its own looper thread.
        unsafe { post(ch, on_vsync, ctx) };
    }
}

#[cfg(target_os = "android")]
unsafe extern "C" fn on_frame(t: i64, ctx: *mut std::ffi::c_void) {
    let prev = LAST_T.swap(t, Relaxed);
    let mut v = Vsync { frame_time_ns: t, source_own: true, ..Default::default() };
    if prev > 0 && t > prev {
        v.interval_ns = t - prev;
    }
    ACTIVE.store(true, Relaxed);
    host::post(Msg::Vsync(v));
    if let Some(post) = ndk::choreo_post_frame64() {
        // SAFETY: re-post on the same choreographer from its own looper thread.
        unsafe { post(ctx as *mut ndk::AChoreographer, on_frame, ctx) };
    }
}

pub fn start() {
    #[cfg(target_os = "android")]
    {
        let r = std::thread::Builder::new().name("wl-vsync".into()).spawn(|| {
            // SAFETY: NDK looper/choreographer setup on this thread, then poll forever.
            unsafe {
                ndk::ALooper_prepare(0);
                let ch = ndk::AChoreographer_getInstance();
                if ch.is_null() {
                    slog!("perf", "vsync: no AChoreographer on this thread; the app's Choreographer ticks drive the compositor");
                    return;
                }
                if let Some(post) = ndk::choreo_post_vsync() {
                    post(ch, on_vsync, ch as *mut std::ffi::c_void);
                    slog!("perf", "vsync: own Choreographer thread \"wl-vsync\" with frame timelines (vsync id, expected present time, deadline)");
                } else if let Some(post) = ndk::choreo_post_frame64() {
                    post(ch, on_frame, ch as *mut std::ffi::c_void);
                    slog!("perf", "vsync: own Choreographer thread \"wl-vsync\" (no frame timelines below Android 13)");
                } else {
                    slog!("perf", "vsync: no AChoreographer frame callbacks; the app's Choreographer ticks drive the compositor");
                    return;
                }
                loop {
                    let (mut fd, mut ev) = (0i32, 0i32);
                    let mut data: *mut std::ffi::c_void = std::ptr::null_mut();
                    ndk::ALooper_pollOnce(-1, &mut fd, &mut ev, &mut data);
                }
            }
        });
        if r.is_err() {
            slog!("perf", "vsync: could not start the vsync thread; the app's Choreographer ticks drive the compositor");
        }
    }
}
