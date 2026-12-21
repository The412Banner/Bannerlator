// SPDX-License-Identifier: GPL-3.0-or-later
//! Two kinds of log line, as in Classic:
//! * session lines (`banner_log("framegen", …)`): session file + logcat, through a sink the
//!   compositor installs ([`set_session_log`]);
//! * logcat-only lines (`__android_log_print` with Classic's tags), never in the session file.

use std::sync::Mutex;

pub(crate) const DEBUG: i32 = bwl_common::log::DEBUG;
pub(crate) const INFO: i32 = bwl_common::log::INFO;
pub(crate) const WARN: i32 = bwl_common::log::WARN;
pub(crate) const ERROR: i32 = bwl_common::log::ERROR;

/// Session-log sink: `(tag, message)`. The tag is always "framegen".
pub type SessionLog = fn(&str, &str);

static SINK: Mutex<Option<SessionLog>> = Mutex::new(None);

/// Route this crate's session lines (Classic `banner_log("framegen", …)`) to the compositor's
/// session logger. Until set, lines go to `bwl_common::log::write(INFO, "framegen", …)`.
pub fn set_session_log(sink: SessionLog) {
    if let Ok(mut g) = SINK.lock() {
        *g = Some(sink);
    }
}

pub(crate) fn session(msg: &str) {
    let sink = SINK.lock().ok().and_then(|g| *g);
    match sink {
        Some(f) => f("framegen", msg),
        None => bwl_common::log::write(INFO, "framegen", msg),
    }
}

#[cfg(target_os = "android")]
#[link(name = "log")]
extern "C" {
    fn __android_log_write(prio: i32, tag: *const libc::c_char, text: *const libc::c_char) -> i32;
}

/// Logcat only (no session file), like Classic's `__android_log_print` lines.
pub(crate) fn logcat(prio: i32, tag: &str, msg: &str) {
    #[cfg(target_os = "android")]
    {
        let t = std::ffi::CString::new(tag).unwrap_or_default();
        let m = std::ffi::CString::new(msg.replace('\0', " ")).unwrap_or_default();
        // SAFETY: both pointers are NUL-terminated strings that outlive the call.
        unsafe { __android_log_write(prio, t.as_ptr(), m.as_ptr()) };
    }
    #[cfg(not(target_os = "android"))]
    {
        let _ = prio;
        eprintln!("[{tag}] {msg}");
    }
}

macro_rules! fglog {
    ($($a:tt)*) => { $crate::log::session(&format!($($a)*)) };
}
macro_rules! lcat {
    ($prio:expr, $tag:expr, $($a:tt)*) => { $crate::log::logcat($prio, $tag, &format!($($a)*)) };
}
pub(crate) use fglog;
pub(crate) use lcat;
