//! The force-feedback effect object (IDirectInputEffect) a wrapped pad's CreateEffect hands out
//! while DirectInput vibration is on for its slot. Its state lives in the device's FfDev (crate::fx)
//! under the device's lock; the object holds the device (an internal reference, like Wine's effects
//! hold theirs: the device's memory stays until its last effect is gone, while releasing the device
//! itself detaches the effects from the engine). Every call goes to crate::fx with the device's live
//! acquisition state; the engine behind it is win/ffrt.rs.

#![allow(non_snake_case)]

use alloc::boxed::Box;
use core::sync::atomic::{AtomicU32, Ordering};

use bannerin_core::ff::FfEffect;

use super::com::P;
use super::device::Proxy;
use super::ffrt;
use crate::fx::*;
use crate::guid::*;

#[repr(C)]
pub struct EffectVtbl {
    pub QueryInterface: unsafe extern "system" fn(P, *const Guid, *mut P) -> HResult,
    pub AddRef: unsafe extern "system" fn(P) -> u32,
    pub Release: unsafe extern "system" fn(P) -> u32,
    pub Initialize: unsafe extern "system" fn(P, P, u32, *const Guid) -> HResult,
    pub GetEffectGuid: unsafe extern "system" fn(P, *mut Guid) -> HResult,
    pub GetParameters: unsafe extern "system" fn(P, *mut DIEFFECT, u32) -> HResult,
    pub SetParameters: unsafe extern "system" fn(P, *const DIEFFECT, u32) -> HResult,
    pub Start: unsafe extern "system" fn(P, u32, u32) -> HResult,
    pub Stop: unsafe extern "system" fn(P) -> HResult,
    pub GetEffectStatus: unsafe extern "system" fn(P, *mut u32) -> HResult,
    pub Download: unsafe extern "system" fn(P) -> HResult,
    pub Unload: unsafe extern "system" fn(P) -> HResult,
    pub Escape: unsafe extern "system" fn(P, P) -> HResult,
}

#[repr(C)]
pub struct EffectObj {
    vtbl: *const EffectVtbl,
    refs: AtomicU32,
    dev: *const Proxy,
    handle: u32,
}

unsafe impl Send for EffectObj {}
unsafe impl Sync for EffectObj {}

/// The engine for one device: its slot, and the device as the owner of what it uploads.
pub struct Rt {
    pub slot: usize,
    pub owner: u32,
}

impl Backend for Rt {
    fn upload(&mut self, e: &mut FfEffect) -> Result<(), i32> {
        ffrt::upload(self.slot, self.owner, e)
    }
    fn erase(&mut self, id: i16) {
        let _ = ffrt::erase(self.slot, id as i32);
    }
    fn play(&mut self, id: i16, count: i32) {
        let _ = ffrt::play(self.slot, id as i32, count);
    }
    fn playing(&mut self, id: i16) -> bool {
        ffrt::playing(self.slot, id as i32)
    }
    fn set_gain(&mut self, gain: u16) {
        let _ = ffrt::set_gain(self.slot, gain);
    }
    fn now(&mut self) -> u64 {
        ffrt::mono_ns()
    }
    fn load(&mut self) -> usize {
        ffrt::effects(self.slot)
    }
}

/// A new effect object for device `dev` (the caller took the device's internal reference).
pub fn new(dev: *const Proxy, handle: u32) -> *mut EffectObj {
    Box::into_raw(Box::new(EffectObj { vtbl: &VTBL, refs: AtomicU32::new(1), dev, handle }))
}

/// Frees an effect object that never left CreateEffect (its FfDev entry is already gone).
///
/// # Safety
/// `o` came from `new` and nobody else holds it.
pub unsafe fn free(o: *mut EffectObj) {
    drop(Box::from_raw(o));
}

static FULL_LOGS: AtomicU32 = AtomicU32::new(0);

/// One line for the first few downloads that found the pad's 16 engine slots taken.
pub fn note(slot: usize, hr: HResult) -> HResult {
    if hr == DIERR_DEVICEFULL && FULL_LOGS.fetch_add(1, Ordering::Relaxed) < 3 {
        crate::log!("slot {}: force feedback: all 16 effect slots of the pad are in use; DIERR_DEVICEFULL", slot);
    }
    hr
}

unsafe fn obj<'a>(this: P) -> &'a EffectObj {
    &*(this as *const EffectObj)
}

unsafe fn dev<'a>(o: &EffectObj) -> &'a Proxy {
    &*o.dev
}

unsafe extern "system" fn qi(this: P, iid: *const Guid, out: *mut P) -> HResult {
    if out.is_null() {
        return E_POINTER;
    }
    if !iid.is_null() && (*iid == IID_IUNKNOWN || *iid == IID_IDIRECTINPUTEFFECT) {
        obj(this).refs.fetch_add(1, Ordering::AcqRel);
        *out = this;
        return S_OK;
    }
    *out = core::ptr::null_mut();
    E_NOINTERFACE
}

unsafe extern "system" fn addref(this: P) -> u32 {
    obj(this).refs.fetch_add(1, Ordering::AcqRel) + 1
}

unsafe extern "system" fn release(this: P) -> u32 {
    let o = obj(this);
    let n = o.refs.fetch_sub(1, Ordering::AcqRel).wrapping_sub(1);
    if n == 0 {
        let d = o.dev;
        let h = o.handle;
        (*d).with_ff(|ff, _, be| {
            ff.remove(h, be);
        });
        free(this as *mut EffectObj);
        Proxy::internal_release(d);
    }
    n
}

unsafe extern "system" fn initialize(this: P, inst: P, _version: u32, guid: *const Guid) -> HResult {
    if inst.is_null() {
        return DIERR_INVALIDPARAM;
    }
    if guid.is_null() {
        return E_POINTER;
    }
    let o = obj(this);
    match lookup(&*guid) {
        Lookup::Kind(k) => {
            dev(o).with_ff(|ff, _, be| ff.initialize(o.handle, k, be));
            DI_OK
        }
        _ => DIERR_DEVICENOTREG,
    }
}

unsafe extern "system" fn get_guid(this: P, out: *mut Guid) -> HResult {
    if out.is_null() {
        return E_POINTER;
    }
    let o = obj(this);
    match dev(o).with_ff(|ff, _, _| ff.effect(o.handle).map(|e| e.kind)) {
        Some(k) => {
            *out = k.guid();
            DI_OK
        }
        None => DIERR_GENERIC,
    }
}

unsafe extern "system" fn get_params(this: P, params: *mut DIEFFECT, flags: u32) -> HResult {
    let o = obj(this);
    dev(o).with_ff(|ff, ctx, _| ff.get_parameters(o.handle, params, flags, ctx))
}

unsafe extern "system" fn set_params(this: P, params: *const DIEFFECT, flags: u32) -> HResult {
    let o = obj(this);
    let d = dev(o);
    note(d.slot(), d.with_ff(|ff, ctx, be| ff.set_parameters(o.handle, params, flags, ctx, be)))
}

unsafe extern "system" fn start(this: P, n: u32, flags: u32) -> HResult {
    let o = obj(this);
    let d = dev(o);
    note(d.slot(), d.with_ff(|ff, ctx, be| ff.start(o.handle, n, flags, ctx.exclusive, be)))
}

unsafe extern "system" fn stop(this: P) -> HResult {
    let o = obj(this);
    dev(o).with_ff(|ff, ctx, be| ff.stop(o.handle, ctx.exclusive, be))
}

unsafe extern "system" fn status(this: P, out: *mut u32) -> HResult {
    if out.is_null() {
        return E_POINTER;
    }
    *out = 0;
    let o = obj(this);
    match dev(o).with_ff(|ff, ctx, be| ff.status(o.handle, ctx.exclusive, be)) {
        Ok(s) => {
            *out = s;
            DI_OK
        }
        Err(hr) => hr,
    }
}

unsafe extern "system" fn download(this: P) -> HResult {
    let o = obj(this);
    let d = dev(o);
    note(d.slot(), d.with_ff(|ff, ctx, be| ff.download(o.handle, ctx.exclusive, be)))
}

unsafe extern "system" fn unload(this: P) -> HResult {
    let o = obj(this);
    dev(o).with_ff(|ff, ctx, be| ff.unload(o.handle, ctx.exclusive, be))
}

unsafe extern "system" fn escape(_this: P, _e: P) -> HResult {
    DIERR_UNSUPPORTED // joystick_hid.c hid_joystick_effect_Escape
}

static VTBL: EffectVtbl = EffectVtbl {
    QueryInterface: qi,
    AddRef: addref,
    Release: release,
    Initialize: initialize,
    GetEffectGuid: get_guid,
    GetParameters: get_params,
    SetParameters: set_params,
    Start: start,
    Stop: stop,
    GetEffectStatus: status,
    Download: download,
    Unload: unload,
    Escape: escape,
};
