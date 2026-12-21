//! Runtime lookup of NDK functions newer than the link level, so one build runs on every Android
//! version and simply skips features the platform lacks.

use std::ffi::{c_void, CStr};

/// dlopen(lib, RTLD_NOW) once and dlsym(name). Returns None when either is missing.
pub fn sym(lib: &CStr, name: &CStr) -> Option<*mut c_void> {
    // SAFETY: plain libdl calls with NUL-terminated strings; handles are never closed (process lifetime).
    unsafe {
        let h = libc::dlopen(lib.as_ptr(), libc::RTLD_NOW | libc::RTLD_NOLOAD);
        let h = if h.is_null() { libc::dlopen(lib.as_ptr(), libc::RTLD_NOW) } else { h };
        if h.is_null() {
            return None;
        }
        let p = libc::dlsym(h, name.as_ptr());
        if p.is_null() { None } else { Some(p) }
    }
}

/// Declare a lazily resolved optional NDK function: `ndk_fn!(pub fn name(args) -> ret; "libandroid.so", "SymbolName");`
/// yields `name() -> Option<unsafe extern "C" fn(args) -> ret>`.
#[macro_export]
macro_rules! ndk_fn {
    ($vis:vis fn $name:ident($($arg:ty),*) $(-> $ret:ty)?; $lib:literal, $sym:literal) => {
        $vis fn $name() -> Option<unsafe extern "C" fn($($arg),*) $(-> $ret)?> {
            use std::sync::OnceLock;
            static CELL: OnceLock<usize> = OnceLock::new();
            let p = *CELL.get_or_init(|| {
                let lib = std::ffi::CString::new($lib).unwrap();
                let sym = std::ffi::CString::new($sym).unwrap();
                $crate::dl::sym(&lib, &sym).map(|p| p as usize).unwrap_or(0)
            });
            if p == 0 {
                None
            } else {
                // SAFETY: the symbol has the declared C signature (NDK headers).
                Some(unsafe { std::mem::transmute::<usize, unsafe extern "C" fn($($arg),*) $(-> $ret)?>(p) })
            }
        }
    };
}
