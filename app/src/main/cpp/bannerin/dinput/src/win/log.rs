//! Diagnostics, the way the XInput DLL writes them: one line per load, per wrapped controller,
//! per mode switch and per problem. Under Wine they go through ntdll's __wine_dbg_output, which
//! writes to the process's unix stderr whatever WINEDEBUG says and whether or not the process has
//! Windows std handles, so they land in the app's Wine log. Elsewhere, or when asked: the Windows
//! stderr handle, or OutputDebugStringA.
//!
//! BANNERIN_DINPUT_LOG=0       no diagnostics
//! BANNERIN_DINPUT_LOGVIA      auto (default) | wine | stderr | ods

use core::ffi::c_void;
use core::sync::atomic::{AtomicU32, AtomicUsize, Ordering};

use super::ffi::*;
use super::rt::{env_is, Text};

const OFF: u32 = 1;
const WINE: u32 = 2;
const STDERR: u32 = 3;
const ODS: u32 = 4;

static VIA: AtomicU32 = AtomicU32::new(0);
static DBG_OUTPUT: AtomicUsize = AtomicUsize::new(0);

type WineDbgOutput = unsafe extern "C" fn(*const u8) -> i32;

fn via() -> u32 {
    let v = VIA.load(Ordering::Acquire);
    if v != 0 {
        return v;
    }
    // Safe in DllMain: environment reads, GetModuleHandle and GetProcAddress of a loaded DLL.
    let nt = unsafe { GetModuleHandleW(wide!("ntdll.dll")) };
    let f = if nt.is_null() { core::ptr::null_mut() } else { unsafe { GetProcAddress(nt, b"__wine_dbg_output\0".as_ptr()) } };
    DBG_OUTPUT.store(f as usize, Ordering::Release);
    let v = if env_is(wide!("BANNERIN_DINPUT_LOG"), "0") {
        OFF
    } else if env_is(wide!("BANNERIN_DINPUT_LOGVIA"), "stderr") {
        STDERR
    } else if env_is(wide!("BANNERIN_DINPUT_LOGVIA"), "ods") {
        ODS
    } else if !f.is_null() {
        WINE
    } else {
        STDERR
    };
    VIA.store(v, Ordering::Release);
    v
}

pub fn via_name() -> &'static str {
    match via() {
        OFF => "off",
        WINE => "wine_dbg",
        STDERR => "stderr",
        _ => "ods",
    }
}

pub fn enabled() -> bool {
    via() != OFF
}

/// One diagnostics line ("BANNERIN-DInput: " + text + newline).
pub fn line(s: &str) {
    let v = via();
    if v == OFF {
        return;
    }
    let mut t = Text::<1400>::new();
    let _ = core::fmt::Write::write_str(&mut t, "BANNERIN-DInput: ");
    let _ = core::fmt::Write::write_str(&mut t, s);
    let p = t.c_line();
    let n = t.as_bytes().len() as u32;
    unsafe {
        match v {
            WINE => {
                let f: WineDbgOutput = core::mem::transmute(DBG_OUTPUT.load(Ordering::Acquire));
                f(p);
            }
            ODS => OutputDebugStringA(p),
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

/// `log!("fmt", args...)`: one diagnostics line.
#[macro_export]
macro_rules! log {
    ($($arg:tt)*) => {{
        if $crate::win::log::enabled() {
            let t = $crate::text!(1200, $($arg)*);
            $crate::win::log::line(t.as_str());
        }
    }};
}
