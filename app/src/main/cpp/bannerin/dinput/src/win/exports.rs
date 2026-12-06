//! The DLL's exports: DllMain, dinput8.dll's DirectInput8Create, dinput.dll's DirectInputCreateA /
//! W / Ex, and the COM entry points of both. Each creation goes to Wine's own entry point first
//! (its checks and error codes, its quirks) and the object it returns is handed out wrapped.

#![allow(non_snake_case)]

use alloc::boxed::Box;
use core::ffi::c_void;
use core::sync::atomic::{AtomicU32, AtomicUsize, Ordering};

use super::com::*;
use super::device::DETACHING;
use super::dinput;
use super::ffi::*;
use super::log;
use super::real::{self, DirectInput8CreateFn, DirectInputCreateExFn, DllGetClassObjectFn, Flavor};
use super::rt::W;
use crate::guid::*;

pub const VERSION: &str = "1.0";

#[cfg(target_arch = "arm64ec")]
pub const BUILD: &str = "arm64ec half of ARM64X";
#[cfg(target_arch = "aarch64")]
pub const BUILD: &str = "aarch64 half of ARM64X";
#[cfg(target_arch = "x86_64")]
pub const BUILD: &str = "x86_64";
#[cfg(target_arch = "x86")]
pub const BUILD: &str = "i386";

static MODULE: AtomicUsize = AtomicUsize::new(0);
/// This image's own flavour (from its file name): which Wine DLL unknown COM classes go to.
static OWN: AtomicU32 = AtomicU32::new(0);

fn own_flavor() -> Flavor {
    if OWN.load(Ordering::Relaxed) == 7 {
        Flavor::D7
    } else {
        Flavor::D8
    }
}

/// Marker the build checks for in every DLL.
#[used]
static MARKER: [u8; 16] = *b"BANNERIN-DInput\0";

#[no_mangle]
pub unsafe extern "system" fn DllMain(module: HMODULE, reason: u32, reserved: *mut c_void) -> BOOL {
    match reason {
        DLL_PROCESS_ATTACH => {
            MODULE.store(module as usize, Ordering::Relaxed);
            DisableThreadLibraryCalls(module);
            let mut w = [0u16; MAX_PATH];
            let n = (GetModuleFileNameW(module, w.as_mut_ptr(), MAX_PATH as u32) as usize).min(MAX_PATH);
            let base = w[..n].iter().rposition(|c| *c == b'\\' as u16 || *c == b'/' as u16).map(|i| i + 1).unwrap_or(0);
            let dll = &w[base..n];
            let lower: alloc::vec::Vec<u8> = dll.iter().map(|c| (*c as u8).to_ascii_lowercase()).collect();
            OWN.store(if lower.starts_with(b"dinput.") { 7 } else { 8 }, Ordering::Relaxed);
            let mut img = [0u16; MAX_PATH];
            let m = (GetModuleFileNameW(core::ptr::null_mut(), img.as_mut_ptr(), MAX_PATH as u32) as usize).min(MAX_PATH);
            log!(
                "{} {} ({}) loaded into {} (pid {}) [log via {}]",
                VERSION,
                W(dll),
                BUILD,
                W(&img[..m]),
                GetCurrentProcessId(),
                log::via_name()
            );
        }
        DLL_PROCESS_DETACH => {
            if !reserved.is_null() {
                DETACHING.store(true, Ordering::Release); // process exit: other threads are gone
            }
        }
        _ => {}
    }
    1
}

/// Wrap what Wine's create returned; hand out the interface the caller asked for.
unsafe fn hand_out(tmp: P, flavor: Flavor, version: u32, riid: *const Guid, out: *mut P, hr: HResult) -> HResult {
    match dinput::wrap(tmp, flavor, version) {
        Some(ours) => {
            let q = (vt::<UnknownVtbl>(ours).QueryInterface)(ours, riid, out);
            release(ours);
            if q < 0 {
                // cannot happen for the IIDs Wine accepted; keep Wine's object then
                *out = tmp;
                return hr;
            }
            release(tmp);
            hr
        }
        None => {
            *out = tmp;
            hr
        }
    }
}

#[no_mangle]
pub unsafe extern "system" fn DirectInput8Create(hinst: P, version: u32, riid: *const Guid, out: *mut P, outer: P) -> HResult {
    if out.is_null() {
        return E_POINTER;
    }
    let Some(r) = real::get(Flavor::D8) else {
        *out = core::ptr::null_mut();
        return DIERR_GENERIC;
    };
    if r.create == 0 {
        *out = core::ptr::null_mut();
        return DIERR_GENERIC;
    }
    let create: DirectInput8CreateFn = core::mem::transmute(r.create);
    let mut tmp: P = core::ptr::null_mut();
    let hr = create(hinst, version, riid, &mut tmp, outer);
    if hr < 0 || tmp.is_null() {
        *out = tmp;
        return hr;
    }
    hand_out(tmp, Flavor::D8, version, riid, out, hr)
}

#[no_mangle]
pub unsafe extern "system" fn DirectInputCreateEx(hinst: P, version: u32, riid: *const Guid, out: *mut P, outer: P) -> HResult {
    let Some(r) = real::get(Flavor::D7) else {
        if !out.is_null() {
            *out = core::ptr::null_mut();
        }
        return DIERR_GENERIC;
    };
    if r.create == 0 {
        return DIERR_GENERIC;
    }
    let create: DirectInputCreateExFn = core::mem::transmute(r.create);
    let mut tmp: P = core::ptr::null_mut();
    let hr = create(hinst, version, riid, &mut tmp, outer);
    if out.is_null() {
        if !tmp.is_null() {
            release(tmp);
        }
        return hr;
    }
    if hr < 0 || tmp.is_null() {
        *out = tmp;
        return hr;
    }
    hand_out(tmp, Flavor::D7, version, riid, out, hr)
}

#[no_mangle]
pub unsafe extern "system" fn DirectInputCreateA(hinst: P, version: u32, out: *mut P, outer: P) -> HResult {
    DirectInputCreateEx(hinst, version, &IID_IDIRECTINPUT7A, out, outer)
}

#[no_mangle]
pub unsafe extern "system" fn DirectInputCreateW(hinst: P, version: u32, out: *mut P, outer: P) -> HResult {
    DirectInputCreateEx(hinst, version, &IID_IDIRECTINPUT7W, out, outer)
}

// ---- COM ------------------------------------------------------------------------------------

#[repr(C)]
struct Factory {
    vtbl: *const ClassFactoryVtbl,
    refs: AtomicU32,
    real: P,
    flavor: Flavor,
}

unsafe extern "system" fn cf_qi(this: P, iid: *const Guid, out: *mut P) -> HResult {
    if iid.is_null() || out.is_null() {
        return E_POINTER;
    }
    if *iid == IID_IUNKNOWN || *iid == IID_ICLASSFACTORY {
        cf_addref(this);
        *out = this;
        return S_OK;
    }
    *out = core::ptr::null_mut();
    E_NOINTERFACE
}

unsafe extern "system" fn cf_addref(this: P) -> u32 {
    (*(this as *const Factory)).refs.fetch_add(1, Ordering::AcqRel) + 1
}

unsafe extern "system" fn cf_release(this: P) -> u32 {
    let f = &*(this as *const Factory);
    let n = f.refs.fetch_sub(1, Ordering::AcqRel).wrapping_sub(1);
    if n == 0 {
        release(f.real);
        drop(Box::from_raw(this as *mut Factory));
    }
    n
}

unsafe extern "system" fn cf_create(this: P, outer: P, iid: *const Guid, out: *mut P) -> HResult {
    let f = &*(this as *const Factory);
    if out.is_null() {
        return E_POINTER;
    }
    *out = core::ptr::null_mut();
    if !outer.is_null() {
        return CLASS_E_NOAGGREGATION;
    }
    let mut unk: P = core::ptr::null_mut();
    let hr = (vt::<ClassFactoryVtbl>(f.real).CreateInstance)(f.real, core::ptr::null_mut(), &IID_IUNKNOWN, &mut unk);
    if hr < 0 || unk.is_null() {
        return if hr < 0 { hr } else { E_FAIL };
    }
    hand_out(unk, f.flavor, 0, iid, out, hr)
}

unsafe extern "system" fn cf_lock(this: P, lock: i32) -> HResult {
    let f = &*(this as *const Factory);
    (vt::<ClassFactoryVtbl>(f.real).LockServer)(f.real, lock)
}

static CF_VTBL: ClassFactoryVtbl =
    ClassFactoryVtbl { QueryInterface: cf_qi, AddRef: cf_addref, Release: cf_release, CreateInstance: cf_create, LockServer: cf_lock };

#[no_mangle]
pub unsafe extern "system" fn DllGetClassObject(clsid: *const Guid, iid: *const Guid, out: *mut P) -> HResult {
    if clsid.is_null() || iid.is_null() || out.is_null() {
        return E_POINTER;
    }
    let (flavor, ours) = if *clsid == CLSID_DIRECTINPUT8 {
        (Flavor::D8, true)
    } else if *clsid == CLSID_DIRECTINPUT {
        (Flavor::D7, true)
    } else {
        (own_flavor(), false)
    };
    let Some(r) = real::get(flavor) else {
        *out = core::ptr::null_mut();
        return CLASS_E_CLASSNOTAVAILABLE;
    };
    if r.get_class == 0 {
        *out = core::ptr::null_mut();
        return CLASS_E_CLASSNOTAVAILABLE;
    }
    let get: DllGetClassObjectFn = core::mem::transmute(r.get_class);
    if !ours {
        return get(clsid, iid, out); // other classes: Wine's own answer
    }
    let mut cf: P = core::ptr::null_mut();
    let hr = get(clsid, &IID_ICLASSFACTORY, &mut cf);
    if hr < 0 || cf.is_null() {
        *out = core::ptr::null_mut();
        return if hr < 0 { hr } else { CLASS_E_CLASSNOTAVAILABLE };
    }
    let f = Box::into_raw(Box::new(Factory { vtbl: &CF_VTBL, refs: AtomicU32::new(1), real: cf, flavor }));
    let q = cf_qi(f as P, iid, out);
    cf_release(f as P);
    q
}

#[no_mangle]
pub unsafe extern "system" fn DllCanUnloadNow() -> HResult {
    S_FALSE
}

/// The prefix already registers the DirectInput classes to dinput.dll / dinput8.dll by name, which
/// is this DLL while it is installed. Wine's DllRegisterServer would register its renamed copy
/// instead and send COM creations past this DLL, so registration does nothing here.
#[no_mangle]
pub unsafe extern "system" fn DllRegisterServer() -> HResult {
    log!("DllRegisterServer: nothing to do (the classes stay registered to {})", own_flavor().dll());
    S_OK
}

#[no_mangle]
pub unsafe extern "system" fn DllUnregisterServer() -> HResult {
    log!("DllUnregisterServer: nothing to do");
    S_OK
}
