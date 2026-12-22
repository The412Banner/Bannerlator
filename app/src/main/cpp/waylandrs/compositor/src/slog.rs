//! The session log: one readable, time-stamped file per Wayland session (same name pattern, header and
//! line format as the Classic compositor, which LogRotation/LogInventory rely on), mirrored to logcat as
//! `I/BannerWayland: [<area>] <message>`. Lines logged before the file opens are kept (64 at most) and
//! written right after the header.

use std::fs::File;
use std::io::Write;
use std::sync::Mutex;

pub const TAG: &str = "BannerWayland";
const FALLBACK_DIR: &str = "/storage/emulated/0/Download/Wayland-logs";
const LOG_OFF: &str = "-";
const PRELOG_MAX: usize = 64;
const MSG_MAX: usize = 1023;

struct Log {
    file: Option<File>,
    pre: Vec<String>,
    dir: String,
    off: bool,
}

static LOG: Mutex<Log> = Mutex::new(Log { file: None, pre: Vec::new(), dir: String::new(), off: false });

fn local_tm(secs: libc::time_t) -> libc::tm {
    // SAFETY: zeroed tm is a valid out struct for localtime_r.
    let mut tm: libc::tm = unsafe { std::mem::zeroed() };
    // SAFETY: valid pointers.
    unsafe { libc::localtime_r(&secs, &mut tm) };
    tm
}

fn wall_now() -> (libc::time_t, i64) {
    let mut ts = libc::timespec { tv_sec: 0, tv_nsec: 0 };
    // SAFETY: valid out pointer.
    unsafe { libc::clock_gettime(libc::CLOCK_REALTIME, &mut ts) };
    (ts.tv_sec, ts.tv_nsec as i64)
}

/// Where the next session's log goes: a folder (the file gets its usual stamped name), an exact file (a value ending
/// in ".log", when the app also hands that path to the adapter), or "-" for no file (logcat only).
pub fn set_dir(dir: Option<&str>) {
    if let Ok(mut l) = LOG.lock() {
        l.dir = dir.unwrap_or("").to_string();
        l.off = l.dir == LOG_OFF;
    }
}

fn truncate(s: &str, max: usize) -> &str {
    if s.len() <= max {
        return s;
    }
    let mut end = max;
    while end > 0 && !s.is_char_boundary(end) {
        end -= 1;
    }
    &s[..end]
}

/// Format one session-log line exactly as Classic: `HH:MM:SS.mmm  <area %-9s> <message>\n`.
pub fn format_line(h: i32, m: i32, s: i32, ms: i64, area: &str, msg: &str) -> String {
    format!("{:02}:{:02}:{:02}.{:03}  {:<9} {}\n", h, m, s, ms, area, msg)
}

/// banner_log(): session file + logcat.
pub fn log(area: &str, msg: &str) {
    log_prio(bwl_common::log::INFO, area, msg)
}

/// A Classic `LOGE` line (banner_log("error", ...)): the session log under `error` (users share that
/// log) and logcat at ERROR priority (devices that keep only error-level logcat still have it).
pub fn error(msg: &str) {
    log_prio(bwl_common::log::ERROR, "error", msg)
}

fn log_prio(prio: i32, area: &str, msg: &str) {
    let msg = truncate(msg, MSG_MAX);
    logcat(prio, &format!("[{area}] {msg}"));
    let (sec, nsec) = wall_now();
    let tm = local_tm(sec);
    let line = format_line(tm.tm_hour, tm.tm_min, tm.tm_sec, nsec / 1_000_000, area, msg);
    if let Ok(mut l) = LOG.lock() {
        if let Some(f) = l.file.as_mut() {
            let _ = f.write_all(line.as_bytes());
        } else if !l.off && l.pre.len() < PRELOG_MAX {
            l.pre.push(line);
        }
    }
}

/// Logcat only (the Classic WLOGI/WLOGE/__android_log_print lines).
pub fn logcat(prio: i32, msg: &str) {
    #[cfg(target_os = "android")]
    {
        bwl_common::log::write(prio, TAG, msg);
    }
    #[cfg(not(target_os = "android"))]
    {
        let _ = prio;
        if std::env::var_os("BWL_TEST_LOGCAT").is_some() {
            eprintln!("[{TAG}] {msg}");
        }
    }
}

pub fn logcat_i(msg: &str) {
    logcat(bwl_common::log::INFO, msg)
}
pub fn logcat_e(msg: &str) {
    logcat(bwl_common::log::ERROR, msg)
}

fn strftime(tm: &libc::tm, fmt: &str) -> String {
    let mut buf = [0u8; 64];
    let cfmt = match std::ffi::CString::new(fmt) {
        Ok(c) => c,
        Err(_) => return String::new(),
    };
    // SAFETY: buffer, NUL-terminated format and a valid tm.
    let n = unsafe { libc::strftime(buf.as_mut_ptr() as *mut libc::c_char, buf.len(), cfmt.as_ptr(), tm) };
    String::from_utf8_lossy(&buf[..n]).into_owned()
}

fn mkdir(p: &str) -> std::io::Result<()> {
    use std::os::unix::fs::DirBuilderExt;
    std::fs::DirBuilder::new().mode(0o775).create(p)
}

/// Append mode: the game's adapter adds its lines to the same file from its own process.
fn create(path: &str) -> std::io::Result<File> {
    std::fs::OpenOptions::new().create(true).append(true).open(path)
}

/// open_session_log(): opened once at compositor-thread start.
pub fn open_session() {
    let (sec, _) = wall_now();
    let tm = local_tm(sec);
    let stamp = strftime(&tm, "%Y-%m-%d_%H-%M-%S");
    let dir = LOG.lock().map(|l| l.dir.clone()).unwrap_or_default();
    let mut file = None;
    let mut path = String::new();
    if dir == LOG_OFF {
        if let Ok(mut l) = LOG.lock() {
            l.file = None;
            l.pre.clear();
        }
        logcat_i("session log: off");
        return;
    }
    if !dir.is_empty() {
        path = if dir.ends_with(".log") { dir } else { format!("{dir}/wayland-{stamp}.log") };
        match create(&path) {
            Ok(f) => file = Some(f),
            Err(e) => logcat_e(&format!("can't open session log {path}: {e}")),
        }
    }
    if file.is_none() {
        let _ = mkdir("/storage/emulated/0/Download");
        if let Err(e) = mkdir(FALLBACK_DIR) {
            if e.kind() != std::io::ErrorKind::AlreadyExists {
                logcat_e(&format!("can't create {FALLBACK_DIR}: {e}"));
            }
        }
        path = format!("{FALLBACK_DIR}/wayland-{stamp}.log");
        match create(&path) {
            Ok(f) => file = Some(f),
            Err(e) => {
                logcat_e(&format!("can't open session log {path}: {e}"));
                return;
            }
        }
    }
    let Some(mut f) = file else { return };
    let started = strftime(&tm, "%Y-%m-%d %H:%M:%S");
    let header = format!(
        "Bannerlator Wayland session\n===========================\nStarted   {started}\n\
         Display   Wayland: Windows programs draw through the Bannerlator compositor.\n\
         \x20         No X server is used for this session.\n\
         Log       {path}\n\n\
         Time          Area      Event\n\
         ------------  --------  -----------------------------------------------------\n"
    );
    let _ = f.write_all(header.as_bytes());
    if let Ok(mut l) = LOG.lock() {
        for line in l.pre.drain(..) {
            let _ = f.write_all(line.as_bytes());
        }
        l.file = Some(f);
    }
    logcat_i(&format!("session log: {path}"));
}

/// At most ~10 lines a second for chatty events (window moves).
pub fn budget() -> bool {
    use std::sync::atomic::{AtomicI64, AtomicU32, Ordering};
    static WINDOW: AtomicI64 = AtomicI64::new(-1);
    static USED: AtomicU32 = AtomicU32::new(0);
    let sec = (bwl_common::time::now_ns() / 1_000_000_000) as i64;
    if WINDOW.swap(sec, Ordering::Relaxed) != sec {
        USED.store(0, Ordering::Relaxed);
    }
    USED.fetch_add(1, Ordering::Relaxed) < 10
}

#[macro_export]
macro_rules! slog {
    ($area:expr, $($a:tt)*) => { $crate::slog::log($area, &format!($($a)*)) };
}

#[cfg(test)]
mod tests {
    #[test]
    fn line_format_matches_classic() {
        assert_eq!(super::format_line(9, 5, 3, 7, "layer", "zero-copy: on"), "09:05:03.007  layer     zero-copy: on\n");
        assert_eq!(super::format_line(23, 59, 59, 999, "framegen", "x"), "23:59:59.999  framegen  x\n");
        assert_eq!(super::format_line(0, 0, 0, 0, "text-input", "y"), "00:00:00.000  text-input y\n");
    }
    #[test]
    fn truncates_on_char_boundary() {
        let s = "é".repeat(600);
        let t = super::truncate(&s, 1023);
        assert!(t.len() <= 1023 && t.is_char_boundary(t.len()));
    }
    #[test]
    fn named_file_shared_and_off() {
        use std::io::Write;
        let path = std::env::temp_dir().join(format!("bwl-slog-{}.log", std::process::id()));
        let p = path.to_str().unwrap();
        super::log("setup", "before the file");
        super::set_dir(Some(p));
        super::open_session();
        super::log("gpu", "one");
        // The adapter's own handle, from another process in real use.
        let mut other = std::fs::OpenOptions::new().append(true).open(&path).unwrap();
        other.write_all(b"adapter line\n").unwrap();
        super::log("gpu", "two");
        let text = std::fs::read_to_string(&path).unwrap();
        let at = |t: &str| text.find(t).unwrap_or_else(|| panic!("{t} missing in {text}"));
        assert!(text.starts_with("Bannerlator Wayland session\n"));
        assert!(at("before the file") < at("gpu       one") && at("gpu       one") < at("adapter line") && at("adapter line") < at("gpu       two"));
        super::set_dir(Some("-"));
        super::open_session();
        super::log("gpu", "three");
        assert_eq!(std::fs::read_to_string(&path).unwrap(), text, "off writes nothing");
        super::set_dir(None);
        let _ = std::fs::remove_file(&path);
    }
}
