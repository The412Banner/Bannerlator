//! Logging: Android logcat (liblog) plus an optional session log file. The compositor sets the file
//! (same paths and line formats as the Classic compositor); the adapter logs to logcat and, when
//! its env names it, a file (the session log of the compositor, shared with it).

use std::fs::File;
use std::io::Write;
use std::sync::Mutex;

pub const VERBOSE: i32 = 2;
pub const DEBUG: i32 = 3;
pub const INFO: i32 = 4;
pub const WARN: i32 = 5;
pub const ERROR: i32 = 6;

#[cfg(target_os = "android")]
#[link(name = "log")]
extern "C" {
    fn __android_log_write(prio: i32, tag: *const libc::c_char, text: *const libc::c_char) -> i32;
}

static FILE: Mutex<Option<(File, String)>> = Mutex::new(None);

/// Route log lines to `path` as well (appends), in the session log's line format under `area`. None stops file logging.
pub fn set_file(path: Option<&str>, area: &str) {
    let f = path.and_then(|p| std::fs::OpenOptions::new().create(true).append(true).open(p).ok()).map(|f| (f, area.to_string()));
    if let Ok(mut g) = FILE.lock() {
        *g = f;
    }
}

/// Wall-clock "HH:MM:SS.mmm" in local time for file lines.
fn stamp() -> String {
    let mut tv = libc::timeval { tv_sec: 0, tv_usec: 0 };
    let mut tm: libc::tm = unsafe { std::mem::zeroed() };
    // SAFETY: valid out pointers.
    unsafe {
        libc::gettimeofday(&mut tv, std::ptr::null_mut());
        let t = tv.tv_sec;
        libc::localtime_r(&t, &mut tm);
    }
    format!("{:02}:{:02}:{:02}.{:03}", tm.tm_hour, tm.tm_min, tm.tm_sec, tv.tv_usec / 1000)
}

pub fn write(prio: i32, tag: &str, msg: &str) {
    #[cfg(target_os = "android")]
    {
        let t = std::ffi::CString::new(tag).unwrap_or_default();
        let m = std::ffi::CString::new(msg.replace('\0', " ")).unwrap_or_default();
        // SAFETY: NUL-terminated strings.
        unsafe { __android_log_write(prio, t.as_ptr(), m.as_ptr()) };
    }
    #[cfg(not(target_os = "android"))]
    {
        let _ = prio;
        eprintln!("[{tag}] {msg}");
    }
    if let Ok(mut g) = FILE.lock() {
        if let Some((f, area)) = g.as_mut() {
            // One write per line: other processes append to the same file.
            let _ = f.write_all(format!("{}  {:<9} {}\n", stamp(), area, msg.replace('\n', " ")).as_bytes());
        }
    }
}

#[macro_export]
macro_rules! log_info { ($tag:expr, $($a:tt)*) => { $crate::log::write($crate::log::INFO, $tag, &format!($($a)*)) } }
#[macro_export]
macro_rules! log_warn { ($tag:expr, $($a:tt)*) => { $crate::log::write($crate::log::WARN, $tag, &format!($($a)*)) } }
#[macro_export]
macro_rules! log_err { ($tag:expr, $($a:tt)*) => { $crate::log::write($crate::log::ERROR, $tag, &format!($($a)*)) } }
#[macro_export]
macro_rules! log_debug { ($tag:expr, $($a:tt)*) => { $crate::log::write($crate::log::DEBUG, $tag, &format!($($a)*)) } }
