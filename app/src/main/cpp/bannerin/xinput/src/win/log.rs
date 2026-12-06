//! Diagnostics. One line when a process loads the DLL (DllMain: process image, DLL name, which
//! build, version), one per slot attach / loss, rumble and mode lines. Under Wine they go through
//! ntdll's __wine_dbg_output, which writes to the process's unix stderr whatever WINEDEBUG says and
//! whether or not the process has Windows std handles (a GUI game started by explorer has none), so
//! they land in the app's Wine log. Elsewhere, or when asked: the Windows stderr handle, or
//! OutputDebugStringA (Wine: WINEDEBUG=+debugstr).
//!
//! The text is built byte for byte as the C version's snprintf built it (its 1400-byte buffer and
//! the way it cut an overlong line), with no core::fmt: the app's ControllerLog parses some lines.
//!
//! BANNERIN_XINPUT_LOG=0         no diagnostics (default: one line per load, attach and loss)
//! BANNERIN_XINPUT_LOGVIA        auto (default) | wine | stderr | ods: where diagnostics go

use core::ffi::c_void;
use core::sync::atomic::{AtomicU32, AtomicUsize, Ordering};

use super::ffi::*;
use super::rt::{env_is, Once};

pub const LOG_OFF: u32 = 0;
pub const LOG_WINE: u32 = 1;
pub const LOG_STDERR: u32 = 2;
pub const LOG_ODS: u32 = 3;
const LOG_NAMES: [&str; 4] = ["off", "wine_dbg", "stderr", "ods"];

static LOG_INIT: Once = Once::new();
static LOGVIA: AtomicU32 = AtomicU32::new(LOG_OFF);
static WINE_DBG_OUTPUT: AtomicUsize = AtomicUsize::new(0);

type WineDbgOutput = unsafe extern "C" fn(*const u8) -> i32;

const PREFIX: &[u8] = b"BANNERIN-XInput: ";
const BUF: usize = 1400;
/// What the C version's vsnprintf could store of the message: 1400 - 17 (prefix) - 2, minus its NUL.
const ROOM: usize = BUF - PREFIX.len() - 2 - 1;

/// Safe in DllMain: environment reads, GetModuleHandle and GetProcAddress of an already loaded DLL.
unsafe extern "system" fn log_once(_: *mut INIT_ONCE, _: *mut c_void, _: *mut *mut c_void) -> BOOL {
    let nt = GetModuleHandleW(crate::wide!("ntdll.dll"));
    let f = if nt.is_null() { core::ptr::null_mut() } else { GetProcAddress(nt, b"__wine_dbg_output\0".as_ptr()) };
    WINE_DBG_OUTPUT.store(f as usize, Ordering::Relaxed);
    let v = if env_is(crate::wide!("BANNERIN_XINPUT_LOG"), crate::wide!("0")) {
        LOG_OFF
    } else if env_is(crate::wide!("BANNERIN_XINPUT_LOGVIA"), crate::wide!("stderr")) {
        LOG_STDERR
    } else if env_is(crate::wide!("BANNERIN_XINPUT_LOGVIA"), crate::wide!("ods")) {
        LOG_ODS
    } else if !f.is_null() {
        LOG_WINE
    } else {
        LOG_STDERR
    };
    LOGVIA.store(v, Ordering::Relaxed);
    TRUE
}

/// Where lines go (initialised on first use).
pub fn via() -> u32 {
    LOG_INIT.run(log_once);
    LOGVIA.load(Ordering::Relaxed)
}

pub fn via_name() -> &'static str {
    LOG_NAMES[(via() & 3) as usize]
}

/// One line being built: the prefix, then the message (what fits), counting the full message length.
pub struct Line {
    buf: [u8; BUF],
    len: usize,
    total: usize,
}

// Lines are rare (load, attach, loss, mode changes): the builder stays out of line everywhere.
impl Line {
    #[inline(never)]
    fn new() -> Line {
        let mut l = Line { buf: [0; BUF], len: PREFIX.len(), total: 0 };
        l.buf[..PREFIX.len()].copy_from_slice(PREFIX);
        l
    }

    #[inline(never)]
    pub fn bytes(&mut self, b: &[u8]) {
        for c in b {
            if self.len < PREFIX.len() + ROOM {
                self.buf[self.len] = *c;
                self.len += 1;
            }
        }
        self.total = self.total.saturating_add(b.len());
    }

    #[inline(never)]
    fn dec(&mut self, mut v: u64, neg: bool) {
        let mut d = [0u8; 21];
        let mut i = d.len();
        loop {
            i -= 1;
            d[i] = b'0' + (v % 10) as u8;
            v /= 10;
            if v == 0 {
                break;
            }
        }
        if neg {
            i -= 1;
            d[i] = b'-';
        }
        self.bytes(&d[i..]);
    }

    #[inline(never)]
    fn hex(&mut self, v: u32, width: usize) {
        const H: &[u8; 16] = b"0123456789abcdef";
        let mut d = [0u8; 8];
        let mut n = 0;
        let mut x = v;
        loop {
            d[7 - n] = H[(x & 0xf) as usize];
            n += 1;
            x >>= 4;
            if x == 0 {
                break;
            }
        }
        while n < width && n < 8 {
            d[7 - n] = b'0';
            n += 1;
        }
        self.bytes(&d[8 - n..]);
    }

    /// The line as the C version handed it to the sinks: (pointer to a NUL-terminated buffer,
    /// byte count for WriteFile). A message of up to 1380 bytes ends in "\n"; a longer one was cut to
    /// 1380 bytes followed by NUL and "\n" (so the string sinks saw no newline).
    fn finish(&mut self) -> (*const u8, u32) {
        let n = if self.total <= ROOM {
            let n = PREFIX.len() + self.total;
            self.buf[n] = b'\n';
            self.buf[n + 1] = 0;
            n + 1
        } else {
            self.buf[BUF - 3] = 0;
            self.buf[BUF - 2] = b'\n';
            self.buf[BUF - 1] = 0;
            BUF - 1
        };
        (self.buf.as_ptr(), n as u32)
    }
}

/// A value in a log line, formatted as the C format string did.
pub trait Piece {
    fn put(&self, l: &mut Line);
}

/// %s of a literal
impl Piece for &str {
    fn put(&self, l: &mut Line) {
        l.bytes(self.as_bytes());
    }
}

/// %u / %lu
impl Piece for u32 {
    fn put(&self, l: &mut Line) {
        l.dec(*self as u64, false);
    }
}

/// %d / %ld (int and LONG are 32-bit on Windows)
impl Piece for i32 {
    fn put(&self, l: &mut Line) {
        l.dec((*self as i64).unsigned_abs(), *self < 0);
    }
}

/// %x
pub struct Hex(pub u32);

impl Piece for Hex {
    fn put(&self, l: &mut Line) {
        l.hex(self.0, 1);
    }
}

/// %08x
pub struct Hex08(pub u32);

impl Piece for Hex08 {
    fn put(&self, l: &mut Line) {
        l.hex(self.0, 8);
    }
}

/// %s of a C string in a byte buffer: up to its NUL (or the end of the buffer).
pub struct Cz<'a>(pub &'a [u8]);

impl Piece for Cz<'_> {
    #[inline(never)]
    fn put(&self, l: &mut Line) {
        let n = self.0.iter().position(|c| *c == 0).unwrap_or(self.0.len());
        l.bytes(&self.0[..n]);
    }
}

/// A new line, or None when diagnostics are off.
#[inline(never)]
pub fn begin() -> Option<Line> {
    if via() == LOG_OFF {
        None
    } else {
        Some(Line::new())
    }
}

/// Hand a finished line to the configured sink.
#[inline(never)]
pub fn emit(l: &mut Line) {
    let v = via();
    let (p, n) = l.finish();
    unsafe {
        match v {
            LOG_WINE => {
                let f: WineDbgOutput = core::mem::transmute(WINE_DBG_OUTPUT.load(Ordering::Relaxed));
                f(p);
            }
            LOG_ODS => OutputDebugStringA(p),
            LOG_OFF => {}
            _ => {
                let h = GetStdHandle(STD_ERROR_HANDLE);
                if !h.is_null() && h != INVALID_HANDLE_VALUE {
                    let mut w = 0u32;
                    WriteFile(h, p as *const c_void, n, &mut w, core::ptr::null_mut());
                }
            }
        }
    }
}

/// `bxi_log!(piece, piece, ...)`: one diagnostics line ("BANNERIN-XInput: " + pieces + newline).
#[macro_export]
macro_rules! bxi_log {
    ($($p:expr),* $(,)?) => {{
        if let Some(mut l) = $crate::win::log::begin() {
            $( $crate::win::log::Piece::put(&($p), &mut l); )*
            $crate::win::log::emit(&mut l);
        }
    }};
}
