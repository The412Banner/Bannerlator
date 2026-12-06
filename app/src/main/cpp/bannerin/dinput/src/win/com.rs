//! COM interface layouts (method order from proton-wine include/dinput.h). One vtable type serves
//! the A and the W flavour of an interface: they differ only in what their pointer arguments point
//! to, and every such argument is passed through untouched here.
//! IDirectInputDevice, -2 and -7 are prefixes of IDirectInputDevice8, so the 32-entry device
//! vtable serves every device interface version.

#![allow(non_snake_case)]

use core::ffi::c_void;

use crate::guid::{Guid, HResult};

pub type P = *mut c_void;

/// Any COM object: a pointer to its vtable.
#[repr(C)]
pub struct Obj<V> {
    pub vtbl: *const V,
}

#[repr(C)]
pub struct UnknownVtbl {
    pub QueryInterface: unsafe extern "system" fn(P, *const Guid, *mut P) -> HResult,
    pub AddRef: unsafe extern "system" fn(P) -> u32,
    pub Release: unsafe extern "system" fn(P) -> u32,
}

/// IDirectInputDevice8A/W (and the older device interfaces, as prefixes).
#[repr(C)]
pub struct DevVtbl {
    pub QueryInterface: unsafe extern "system" fn(P, *const Guid, *mut P) -> HResult,
    pub AddRef: unsafe extern "system" fn(P) -> u32,
    pub Release: unsafe extern "system" fn(P) -> u32,
    pub GetCapabilities: unsafe extern "system" fn(P, P) -> HResult,
    pub EnumObjects: unsafe extern "system" fn(P, P, P, u32) -> HResult,
    pub GetProperty: unsafe extern "system" fn(P, *const Guid, P) -> HResult,
    pub SetProperty: unsafe extern "system" fn(P, *const Guid, P) -> HResult,
    pub Acquire: unsafe extern "system" fn(P) -> HResult,
    pub Unacquire: unsafe extern "system" fn(P) -> HResult,
    pub GetDeviceState: unsafe extern "system" fn(P, u32, P) -> HResult,
    pub GetDeviceData: unsafe extern "system" fn(P, u32, P, *mut u32, u32) -> HResult,
    pub SetDataFormat: unsafe extern "system" fn(P, P) -> HResult,
    pub SetEventNotification: unsafe extern "system" fn(P, P) -> HResult,
    pub SetCooperativeLevel: unsafe extern "system" fn(P, P, u32) -> HResult,
    pub GetObjectInfo: unsafe extern "system" fn(P, P, u32, u32) -> HResult,
    pub GetDeviceInfo: unsafe extern "system" fn(P, P) -> HResult,
    pub RunControlPanel: unsafe extern "system" fn(P, P, u32) -> HResult,
    pub Initialize: unsafe extern "system" fn(P, P, u32, *const Guid) -> HResult,
    pub CreateEffect: unsafe extern "system" fn(P, *const Guid, P, *mut P, P) -> HResult,
    pub EnumEffects: unsafe extern "system" fn(P, P, P, u32) -> HResult,
    pub GetEffectInfo: unsafe extern "system" fn(P, P, *const Guid) -> HResult,
    pub GetForceFeedbackState: unsafe extern "system" fn(P, *mut u32) -> HResult,
    pub SendForceFeedbackCommand: unsafe extern "system" fn(P, u32) -> HResult,
    pub EnumCreatedEffectObjects: unsafe extern "system" fn(P, P, P, u32) -> HResult,
    pub Escape: unsafe extern "system" fn(P, P) -> HResult,
    pub Poll: unsafe extern "system" fn(P) -> HResult,
    pub SendDeviceData: unsafe extern "system" fn(P, u32, P, *mut u32, u32) -> HResult,
    pub EnumEffectsInFile: unsafe extern "system" fn(P, P, P, P, u32) -> HResult,
    pub WriteEffectToFile: unsafe extern "system" fn(P, P, u32, P, u32) -> HResult,
    pub BuildActionMap: unsafe extern "system" fn(P, P, P, u32) -> HResult,
    pub SetActionMap: unsafe extern "system" fn(P, P, P, u32) -> HResult,
    pub GetImageInfo: unsafe extern "system" fn(P, P) -> HResult,
}

/// IDirectInput7A/W (IDirectInput and IDirectInput2 are prefixes).
#[repr(C)]
pub struct DI7Vtbl {
    pub QueryInterface: unsafe extern "system" fn(P, *const Guid, *mut P) -> HResult,
    pub AddRef: unsafe extern "system" fn(P) -> u32,
    pub Release: unsafe extern "system" fn(P) -> u32,
    pub CreateDevice: unsafe extern "system" fn(P, *const Guid, *mut P, P) -> HResult,
    pub EnumDevices: unsafe extern "system" fn(P, u32, P, P, u32) -> HResult,
    pub GetDeviceStatus: unsafe extern "system" fn(P, *const Guid) -> HResult,
    pub RunControlPanel: unsafe extern "system" fn(P, P, u32) -> HResult,
    pub Initialize: unsafe extern "system" fn(P, P, u32) -> HResult,
    pub FindDevice: unsafe extern "system" fn(P, *const Guid, P, *mut Guid) -> HResult,
    pub CreateDeviceEx: unsafe extern "system" fn(P, *const Guid, *const Guid, *mut P, P) -> HResult,
}

/// IDirectInput8A/W.
#[repr(C)]
pub struct DI8Vtbl {
    pub QueryInterface: unsafe extern "system" fn(P, *const Guid, *mut P) -> HResult,
    pub AddRef: unsafe extern "system" fn(P) -> u32,
    pub Release: unsafe extern "system" fn(P) -> u32,
    pub CreateDevice: unsafe extern "system" fn(P, *const Guid, *mut P, P) -> HResult,
    pub EnumDevices: unsafe extern "system" fn(P, u32, P, P, u32) -> HResult,
    pub GetDeviceStatus: unsafe extern "system" fn(P, *const Guid) -> HResult,
    pub RunControlPanel: unsafe extern "system" fn(P, P, u32) -> HResult,
    pub Initialize: unsafe extern "system" fn(P, P, u32) -> HResult,
    pub FindDevice: unsafe extern "system" fn(P, *const Guid, P, *mut Guid) -> HResult,
    pub EnumDevicesBySemantics: unsafe extern "system" fn(P, P, P, P, P, u32) -> HResult,
    pub ConfigureDevices: unsafe extern "system" fn(P, P, P, u32, P) -> HResult,
}

#[repr(C)]
pub struct ClassFactoryVtbl {
    pub QueryInterface: unsafe extern "system" fn(P, *const Guid, *mut P) -> HResult,
    pub AddRef: unsafe extern "system" fn(P) -> u32,
    pub Release: unsafe extern "system" fn(P) -> u32,
    pub CreateInstance: unsafe extern "system" fn(P, P, *const Guid, *mut P) -> HResult,
    pub LockServer: unsafe extern "system" fn(P, i32) -> HResult,
}

/// The vtable of the object behind `p` (any interface pointer).
///
/// # Safety
/// `p` must be a live COM interface pointer whose vtable has the layout `V`.
pub unsafe fn vt<'a, V>(p: P) -> &'a V {
    &*(*(p as *mut Obj<V>)).vtbl
}

pub unsafe fn qi(p: P, iid: &Guid) -> Option<P> {
    let mut out: P = core::ptr::null_mut();
    let hr = (vt::<UnknownVtbl>(p).QueryInterface)(p, iid, &mut out);
    if hr >= 0 && !out.is_null() {
        Some(out)
    } else {
        None
    }
}

pub unsafe fn release(p: P) -> u32 {
    (vt::<UnknownVtbl>(p).Release)(p)
}

pub unsafe fn addref(p: P) -> u32 {
    (vt::<UnknownVtbl>(p).AddRef)(p)
}
