//! ADPF performance hint session on the compositor thread (BANNER_WLRS_ADPF, API 33): target = one
//! refresh, actual = the full scene CPU time (Ludashi reported only the transaction time).

use std::sync::atomic::{AtomicUsize, Ordering::Relaxed};

use crate::ndk;
use crate::slog;

static SESSION: AtomicUsize = AtomicUsize::new(0);

pub fn start_session() {
    let (Some(mgr), Some(create)) = (ndk::adpf_manager(), ndk::adpf_create()) else { return };
    // SAFETY: plain NDK calls; the tid array outlives the call.
    unsafe {
        let m = mgr();
        if m.is_null() {
            return;
        }
        let tid = libc::gettid();
        let s = create(m, &tid, 1, 16_666_667);
        if s.is_null() {
            slog!("perf", "ADPF: no performance hint session for the compositor thread");
            return;
        }
        SESSION.store(s as usize, Relaxed);
    }
    slog!("perf", "ADPF: performance hint session on the compositor thread (target one refresh, reported: whole scene CPU time)");
}

pub fn report(work_ns: i64, target_ns: i64) {
    let s = SESSION.load(Relaxed);
    if s == 0 || work_ns <= 0 {
        return;
    }
    // SAFETY: our live session.
    unsafe {
        if let Some(t) = ndk::adpf_update_target() {
            if target_ns > 0 {
                t(s as *mut ndk::APerformanceHintSession, target_ns);
            }
        }
        if let Some(r) = ndk::adpf_report() {
            r(s as *mut ndk::APerformanceHintSession, work_ns);
        }
    }
}
