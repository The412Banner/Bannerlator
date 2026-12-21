//! The Classic adapter's own file log (wrapper_log.c): WRAPPER_LOG_LEVEL is a comma list of
//! info,error,shader,validation,bcn; a message of an enabled level goes to WRAPPER_LOG_FILE
//! (`stdout` = stdout; default /sdcard/wrapper/logs/<exe>_<date>) as "[level]: text". `shader` also dumps
//! every shader module to /sdcard/wrapper/shaders/<exe>_shader_<n>.spv. Unlike Classic, nothing is
//! created under /sdcard unless a level is set (Classic made /sdcard/wrapper/* at every load).
//! The adapter's normal log (logcat + stderr, log.rs) is not affected.

use std::io::Write;
use std::sync::atomic::{AtomicU32, Ordering};
use std::sync::{Mutex, OnceLock};

pub const INFO: u32 = 1 << 0;
pub const ERROR: u32 = 1 << 1;
pub const SHADER: u32 = 1 << 2;
pub const VALIDATION: u32 = 1 << 3;
pub const BCN: u32 = 1 << 4;

const WRAPPER_DIR: &str = "/sdcard/wrapper";

pub fn parse_mask(s: &str) -> u32 {
    s.split(',')
        .map(|t| match t {
            "info" => INFO,
            "error" => ERROR,
            "shader" => SHADER,
            "validation" => VALIDATION,
            "bcn" => BCN,
            _ => 0,
        })
        .fold(0, |a, b| a | b)
}

fn mask() -> u32 {
    static M: OnceLock<u32> = OnceLock::new();
    *M.get_or_init(|| std::env::var("WRAPPER_LOG_LEVEL").map(|s| parse_mask(&s)).unwrap_or(0))
}

pub fn enabled(level: u32) -> bool {
    mask() & level != 0
}

/// Base name of argv[0] after the last '/' and then the last '\' (Classic get_executable_name).
pub fn exe_name_from_cmdline(cmdline: &[u8]) -> String {
    let first = cmdline.split(|b| *b == 0).next().unwrap_or(&[]);
    let s = String::from_utf8_lossy(first).into_owned();
    let s = s.rsplit('/').next().unwrap_or("").to_string();
    s.rsplit('\\').next().unwrap_or("").to_string()
}

pub fn exe_name() -> &'static str {
    static N: OnceLock<String> = OnceLock::new();
    N.get_or_init(|| {
        let raw = std::fs::read("/proc/self/cmdline").unwrap_or_default();
        let n = exe_name_from_cmdline(&raw);
        if n.is_empty() { "unknown".into() } else { n }
    })
}

fn date_time() -> String {
    // SAFETY: localtime_r/strftime on a stack tm and buffer.
    unsafe {
        let t = libc::time(std::ptr::null_mut());
        let mut tm: libc::tm = std::mem::zeroed();
        libc::localtime_r(&t, &mut tm);
        let mut buf = [0u8; 64];
        let n = libc::strftime(buf.as_mut_ptr() as *mut libc::c_char, buf.len(), c"%F_%H-%M-%S".as_ptr(), &tm);
        String::from_utf8_lossy(&buf[..n]).into_owned()
    }
}

/// mkdir -p with mode 0770 (Classic CREATE_FOLDER), errors ignored.
pub fn make_dir(path: &str) {
    use std::os::unix::fs::DirBuilderExt;
    let _ = std::fs::DirBuilder::new().recursive(true).mode(0o770).create(path);
}

enum Sink {
    Stdout,
    File(std::fs::File),
    None,
}

fn sink() -> &'static Mutex<Sink> {
    static S: OnceLock<Mutex<Sink>> = OnceLock::new();
    S.get_or_init(|| {
        let s = match std::env::var("WRAPPER_LOG_FILE").ok().filter(|v| !v.is_empty()) {
            Some(v) if v == "stdout" => Sink::Stdout,
            Some(v) => std::fs::File::create(&v).map(Sink::File).unwrap_or(Sink::None),
            None => {
                make_dir(&format!("{WRAPPER_DIR}/logs"));
                std::fs::File::create(format!("{WRAPPER_DIR}/logs/{}_{}", exe_name(), date_time()))
                    .map(Sink::File)
                    .unwrap_or(Sink::None)
            }
        };
        Mutex::new(s)
    })
}

fn level_name(level: u32) -> &'static str {
    match level {
        INFO => "info",
        ERROR => "error",
        SHADER => "shader",
        VALIDATION => "validation",
        _ => "bcn",
    }
}

/// WRAPPER_LOG(level, ...): written only when the level is in WRAPPER_LOG_LEVEL.
pub fn write(level: u32, msg: &str) {
    if !enabled(level) {
        return;
    }
    let Ok(mut s) = sink().lock() else { return };
    let line = format!("[{}]: {msg}\n", level_name(level));
    match &mut *s {
        Sink::Stdout => {
            let _ = std::io::stdout().write_all(line.as_bytes());
            let _ = std::io::stdout().flush();
        }
        Sink::File(f) => {
            let _ = f.write_all(line.as_bytes());
            let _ = f.flush();
        }
        Sink::None => {}
    }
}

macro_rules! wlog { ($lvl:ident, $($a:tt)*) => { if $crate::wlog::enabled($crate::wlog::$lvl) { $crate::wlog::write($crate::wlog::$lvl, &format!($($a)*)) } } }
pub(crate) use wlog;

/// Classic dump_shader_code: /sdcard/wrapper/shaders/<exe>_shader_<n>.spv, n counting from 0.
pub fn dump_shader(code: &[u32]) {
    static N: AtomicU32 = AtomicU32::new(0);
    let n = N.fetch_add(1, Ordering::Relaxed);
    let dir = format!("{WRAPPER_DIR}/shaders");
    if n == 0 {
        make_dir(&dir);
    }
    let bytes: Vec<u8> = code.iter().flat_map(|w| w.to_le_bytes()).collect();
    let _ = std::fs::write(format!("{dir}/{}_shader_{n}.spv", exe_name()), bytes);
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn levels_and_exe_names() {
        assert_eq!(parse_mask("info,bcn"), INFO | BCN);
        assert_eq!(parse_mask("shader,junk"), SHADER);
        assert_eq!(parse_mask(""), 0);
        assert_eq!(exe_name_from_cmdline(b"C:\\Games\\DiRT\\dirt.exe\0-arg\0"), "dirt.exe");
        assert_eq!(exe_name_from_cmdline(b"/usr/bin/wine64-preloader\0x\0"), "wine64-preloader");
        assert_eq!(exe_name_from_cmdline(b"game.exe"), "game.exe");
        assert_eq!(exe_name_from_cmdline(b""), "");
    }
}
