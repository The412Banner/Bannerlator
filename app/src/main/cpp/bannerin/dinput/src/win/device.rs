//! The controller wrapper: an IDirectInputDevice8A/W around Wine's own device object for a
//! BANNERIN pad. Every method goes to Wine's device unchanged (objects, capabilities, properties,
//! effects, cooperative level, acquisition, action maps), so the game sees Wine's device exactly.
//! Only the data path differs while the slot is in direct mode:
//!
//! * GetDeviceState: Wine's call first (its checks and error codes: not acquired, input lost,
//!   wrong size), then the buffer is filled again from the slot's live state, the same bytes at the
//!   same offsets Wine's copy would write (format.rs copy_state over Wine's scaling).
//! * GetDeviceData: Wine's call first with no buffer (its checks; it empties Wine's own queue, whose
//!   events would be stale), then the events come from this wrapper's queue, filled from the slot.
//! * Poll: Wine's result, plus a sample of the slot (events for what changed).
//! * With an event handle set, a watcher thread samples the slot every millisecond while acquired
//!   and signals the event when something changed (Wine signals on its reports as well).
//!
//! In forward mode (control block `dinput_mode` = 2) the data path is Wine's too. The mode is read
//! at every data call; a switch empties the queue of the path being left. A device whose objects
//! are not one of the known layouts, or whose data format this code cannot reproduce, is left to
//! Wine entirely.
//!
//! Force feedback: Wine's DirectInput opens winexinput's &IG_ device for a BANNERIN pad, which has no
//! PID collection, so Wine offers no force feedback on it. While DirectInput vibration is on for the
//! slot (control block `ff_mode` / BANNERIN_DINPUT_FF, taken when the device is opened) and Wine's
//! device has none of its own, this wrapper offers it itself: capabilities, actuator objects,
//! effect types and information, effect objects (win/effect.rs), commands, state and the FFGAIN /
//! AUTOCENTER / FFLOAD properties answer the way Wine's DirectInput answers for a pad with a PID
//! collection (crate::fx), and the effects play on the app's effect engine (win/ffrt.rs). They
//! follow the live switch: on Wine's path the motors stop (it has no force feedback here) and come
//! back with the switch. With vibration off, or a Wine device that has force feedback, every one of
//! these calls goes to Wine as before.
//!
//! BANNERIN_DINPUT_VERIFY=1: compare Wine's state with this wrapper's whenever the slot has not
//! changed for 250 ms (Wine's report long delivered) and log differences and a summary.

use alloc::boxed::Box;
use alloc::sync::Arc;
use alloc::vec::Vec;
use core::ffi::c_void;
use core::mem::offset_of;
use core::sync::atomic::{AtomicBool, AtomicU32, Ordering};

use super::com::*;
use super::effect::{self, EffectObj, Rt};
use super::ffi::*;
use super::ffrt;
use super::rt::{env, env_is, wlen, Lock, Text, W};
use super::slots;
use crate::engine::{classify, EngObj, Engine, Source};
use crate::format::{action_map_format, copy_state, init_user_format, Action, AppObj, DevObj};
use crate::fx::{self, Ctx, FfDev, Kind, Lookup, ObjRef};
use crate::guid::*;
use crate::hid::{PAGE_GENERIC, U_HAT};
use crate::queue::INFINITE;
use crate::scale::ObjProps;
use crate::slot::Pad;

/// Set in DllMain(PROCESS_DETACH): other threads are gone, never wait for them.
pub static DETACHING: AtomicBool = AtomicBool::new(false);

/// The engine owner of each wrapper (its effects are detached by it).
static NEXT_OWNER: AtomicU32 = AtomicU32::new(1);

const VERIFY_SETTLE_MS: u64 = 250;
const VERIFY_SUMMARY_MS: u64 = 30_000;
const VERIFY_LOG_LIMIT: u32 = 20;

#[derive(Default)]
struct Verify {
    compared: u64,
    differed: u64,
    logged: u32,
    last_summary: u64,
}

struct State {
    eng: Engine,
    direct: bool,
    forced_wine: bool,
    acquired: bool,
    event: usize,
    pad: Pad,
    have_pad: bool,
    last_pub: u32,
    changed_at: u64,
    size_warned: bool,
    verify: Verify,
    /// Force feedback (used while `Proxy::ff_on`).
    ff: FfDev,
    /// The last SetCooperativeLevel Wine accepted asked for DISCL_EXCLUSIVE.
    coop_exclusive: bool,
    /// Exclusively acquired when last looked (a change to not: Wine unacquired it, e.g. the window
    /// lost the foreground, and unloaded its effects).
    ff_excl: bool,
}

#[repr(C)]
pub struct Proxy {
    vtbl_w: *const DevVtbl,
    vtbl_a: *const DevVtbl,
    refs: AtomicU32,
    real_w: P,
    real_a: P,
    slot: usize,
    guid: Guid,
    version: u32,
    seq: Arc<AtomicU32>,
    name: Text<128>,
    st: Lock<State>,
    run: AtomicBool,
    thread: Lock<usize>,
    /// This wrapper offers force feedback itself (decided when the device was opened).
    ff_on: bool,
    owner: u32,
    /// Wine's objects (EnumObjects order: axes, POVs, buttons) for the effect calls.
    objrefs: Vec<ObjRef>,
    /// dwType of the X and Y axes (the actuators), 0 = none.
    act: [u32; 2],
    /// 1 for the game's references (all of them), +1 per live effect object: the memory goes with
    /// the last of them.
    internal: AtomicU32,
    /// The game released the device: Wine's objects are gone, effects read it as not acquired.
    released: AtomicBool,
    /// The watcher ended when the device was released (else the wrapper must stay allocated).
    watcher_ok: AtomicBool,
}

unsafe impl Send for Proxy {}
unsafe impl Sync for Proxy {}

fn verify_on() -> bool {
    static V: AtomicU32 = AtomicU32::new(0);
    let v = V.load(Ordering::Relaxed);
    if v != 0 {
        return v == 2;
    }
    let on = env_is(wide!("BANNERIN_DINPUT_VERIFY"), "1");
    V.store(if on { 2 } else { 1 }, Ordering::Relaxed);
    on
}

/// Steam's overlay event (proton-wine dlls/dinput/dinput_main.c): while it is set, Wine reports
/// every object at its reset value.
fn overlay_active() -> bool {
    static H: core::sync::atomic::AtomicUsize = core::sync::atomic::AtomicUsize::new(0);
    let mut h = H.load(Ordering::Acquire);
    if h == 0 {
        let e = unsafe { CreateEventA(core::ptr::null_mut(), 1, 0, b"__wine_steamclient_GameOverlayActivated\0".as_ptr()) };
        if e.is_null() {
            return false;
        }
        h = match H.compare_exchange(0, e as usize, Ordering::AcqRel, Ordering::Acquire) {
            Ok(_) => e as usize,
            Err(other) => {
                unsafe { CloseHandle(e) };
                other
            }
        };
    }
    unsafe { WaitForSingleObject(h as HANDLE, 0) == WAIT_OBJECT_0 }
}

unsafe fn from_w<'a>(this: P) -> &'a Proxy {
    &*(this as *const Proxy)
}

unsafe fn from_a<'a>(this: P) -> &'a Proxy {
    &*((this as *const u8).sub(offset_of!(Proxy, vtbl_a)) as *const Proxy)
}

impl Proxy {
    fn iface_w(&self) -> P {
        &self.vtbl_w as *const _ as P
    }
    fn iface_a(&self) -> P {
        &self.vtbl_a as *const _ as P
    }

    /// The slot's current state (the last one seen if its file is gone for now).
    fn read_pad(&self, st: &mut State) -> Option<Pad> {
        match slots::pad(self.slot) {
            Some(p) => {
                if !st.have_pad || p.pub_seq != st.last_pub {
                    st.last_pub = p.pub_seq;
                    st.changed_at = unsafe { GetTickCount64() };
                }
                st.pad = p;
                st.have_pad = true;
                Some(p)
            }
            None if st.have_pad => Some(st.pad),
            None => None,
        }
    }

    /// Bring the engine up to `pad`; signal the game's event if something changed (direct mode).
    fn sample(&self, st: &mut State, pad: &Pad, overlay: bool) {
        if st.eng.user.is_none() {
            return;
        }
        let time = unsafe { GetTickCount() };
        let seq = &self.seq;
        let changed = st.eng.sample(pad, overlay, time, &mut || seq.fetch_add(1, Ordering::Relaxed));
        if changed && st.event != 0 {
            unsafe { SetEvent(st.event as HANDLE) };
        }
    }

    /// The current mode (true = direct), switching if the app asked for the other one.
    fn mode(&self, st: &mut State) -> bool {
        let want = !slots::ctl(self.slot).map(|c| c.forward()).unwrap_or(false);
        if self.ff_on {
            self.ff_follow(st, want);
        }
        if st.forced_wine {
            return false;
        }
        if want != st.direct {
            st.direct = want;
            if want {
                if let Some(p) = self.read_pad(st) {
                    st.eng.resync(&p, overlay_active());
                } else {
                    st.eng.queue.clear();
                }
            } else {
                // Wine's queue filled while this wrapper answered: those events are stale
                let mut n = INFINITE;
                unsafe { (vt::<DevVtbl>(self.real_w).GetDeviceData)(self.real_w, DIDEVICEOBJECTDATA_SIZE, core::ptr::null_mut(), &mut n, 0) };
            }
            log!("slot {}: {}: DirectInput source -> {}", self.slot, self.name.as_str(), if want { "direct (slot file)" } else { "Wine" });
        }
        st.direct
    }

    unsafe fn get_device_state(&self, real: P, size: u32, data: P) -> HResult {
        let hr = (vt::<DevVtbl>(real).GetDeviceState)(real, size, data);
        if hr < 0 || data.is_null() {
            self.ff_lost_check(hr);
            return hr;
        }
        let mut guard = self.st.lock();
        let st = &mut *guard;
        let direct = self.mode(st);
        let verify = verify_on();
        if !direct && !verify {
            return hr;
        }
        let Some(user) = st.eng.user.clone() else { return hr };
        if user.data_size != size {
            if !st.size_warned {
                st.size_warned = true;
                log!("slot {}: {}: state size {} but the data format says {}; Wine's state kept", self.slot, self.name.as_str(), size, user.data_size);
            }
            return hr;
        }
        let Some(pad) = self.read_pad(st) else { return hr };
        let overlay = overlay_active();
        let buf = core::slice::from_raw_parts_mut(data as *mut u8, size as usize);
        if verify {
            self.verify(st, &user, &pad, overlay, buf);
        }
        if direct {
            self.sample(st, &pad, overlay);
            let vals = st.eng.state_values(&pad, overlay);
            copy_state(&user, &vals, buf);
        }
        hr
    }

    /// BANNERIN_DINPUT_VERIFY: Wine's bytes (in `wine`) against this wrapper's for the same state,
    /// only when the slot has been still long enough for Wine's report to have arrived.
    fn verify(&self, st: &mut State, user: &crate::format::UserFormat, pad: &Pad, overlay: bool, wine: &[u8]) {
        let now = unsafe { GetTickCount64() };
        if now.saturating_sub(st.changed_at) < VERIFY_SETTLE_MS || !st.acquired {
            return;
        }
        let vals = if overlay { st.eng.reset_values() } else { st.eng.values_for(pad.pressed(), &pad.axes) };
        let mut ours = alloc::vec![0u8; wine.len()];
        copy_state(user, &vals, &mut ours);
        st.verify.compared += 1;
        if ours != wine {
            st.verify.differed += 1;
            if st.verify.logged < VERIFY_LOG_LIMIT {
                st.verify.logged += 1;
                let mut t = Text::<900>::new();
                for (i, o) in st.eng.objs.iter().enumerate() {
                    let Some(u) = user.objs.get(i) else { continue };
                    if u.ty == 0 {
                        continue;
                    }
                    let n = if matches!(o.source, Source::Button(_)) { 1 } else { 4 };
                    let at = u.ofs as usize;
                    let (Some(a), Some(b)) = (wine.get(at..at + n), ours.get(at..at + n)) else { continue };
                    if a != b {
                        let rd = |s: &[u8]| if n == 1 { s[0] as i64 } else { i32::from_le_bytes([s[0], s[1], s[2], s[3]]) as i64 };
                        let _ = core::fmt::Write::write_fmt(&mut t, format_args!(" [{} wine {} ours {}]", obj_name(o), rd(a), rd(b)));
                    }
                }
                log!("verify slot {}: still for {} ms, differs:{}", self.slot, now - st.changed_at, t.as_str());
            }
        }
        if now.saturating_sub(st.verify.last_summary) >= VERIFY_SUMMARY_MS {
            st.verify.last_summary = now;
            log!("verify slot {}: {} settled comparisons, {} differed", self.slot, st.verify.compared, st.verify.differed);
        }
    }

    unsafe fn get_device_data(&self, real: P, size: u32, data: P, count: *mut u32, flags: u32) -> HResult {
        let mut guard = self.st.lock();
        let st = &mut *guard;
        if !self.mode(st) {
            drop(guard);
            let hr = (vt::<DevVtbl>(real).GetDeviceData)(real, size, data, count, flags);
            self.ff_lost_check(hr);
            return hr;
        }
        if count.is_null() {
            return DIERR_INVALIDPARAM;
        }
        // Wine's checks (not buffered / not acquired / input lost / bad size), and its queue emptied
        let mut n = INFINITE;
        let hr = (vt::<DevVtbl>(real).GetDeviceData)(real, size, core::ptr::null_mut(), &mut n, 0);
        if hr < 0 {
            drop(guard);
            self.ff_lost_check(hr);
            return hr;
        }
        if st.eng.queue.len_cap() == 0 {
            return DI_OK; // not buffered, before DirectInput 8: Wine returns DI_OK and leaves *count
        }
        if let Some(pad) = self.read_pad(st) {
            self.sample(st, &pad, overlay_active());
        }
        let pending = st.eng.queue.pending() as u32;
        let take = if *count == INFINITE { pending } else { pending.min(*count) };
        let out = if data.is_null() { None } else { Some(core::slice::from_raw_parts_mut(data as *mut u8, (take as usize) * size as usize)) };
        let mut c = *count;
        let r = st.eng.queue.get(size, out, &mut c, flags, self.version);
        *count = c;
        r
    }

    unsafe fn poll(&self, real: P) -> HResult {
        let hr = (vt::<DevVtbl>(real).Poll)(real);
        if hr < 0 {
            self.ff_lost_check(hr);
            return hr;
        }
        let mut guard = self.st.lock();
        let st = &mut *guard;
        if self.mode(st) {
            if let Some(pad) = self.read_pad(st) {
                self.sample(st, &pad, overlay_active());
            }
        }
        hr
    }

    unsafe fn set_data_format(&self, real: P, fmt: P) -> HResult {
        let hr = (vt::<DevVtbl>(real).SetDataFormat)(real, fmt);
        if hr < 0 || fmt.is_null() {
            return hr;
        }
        let f = &*(fmt as *const DIDATAFORMAT);
        let mut app = Vec::with_capacity(f.dwNumObjs as usize);
        if f.dwNumObjs > 0 && f.rgodf.is_null() {
            self.force_wine("a data format without objects");
            return hr;
        }
        for i in 0..f.dwNumObjs as usize {
            let o = &*f.rgodf.add(i);
            app.push(AppObj { guid: if o.pguid.is_null() { None } else { Some(*o.pguid) }, ofs: o.dwOfs, ty: o.dwType });
        }
        let mut st = self.st.lock();
        match init_user_format(&st.eng.dev, f.dwFlags, f.dwDataSize, &app, self.version) {
            Some(u) => st.eng.set_user_format(u),
            None => {
                drop(st);
                self.force_wine("a data format Wine accepted but this wrapper cannot match");
            }
        }
        hr
    }

    unsafe fn set_action_map(&self, real: P, fmt: P, user: P, flags: u32) -> HResult {
        let hr = (vt::<DevVtbl>(real).SetActionMap)(real, fmt, user, flags);
        if hr < 0 || fmt.is_null() {
            return hr;
        }
        let f = &*(fmt as *const DIACTIONFORMAT_HEAD);
        let mut actions = Vec::with_capacity(f.dwNumActions as usize);
        if f.dwNumActions > 0 && f.rgoAction.is_null() {
            self.force_wine("an action map without actions");
            return hr;
        }
        for i in 0..f.dwNumActions as usize {
            let a = &*f.rgoAction.add(i);
            actions.push(Action { flags: a.dwFlags, guid_instance: a.guidInstance, obj_id: a.dwObjID });
        }
        {
            let mut st = self.st.lock();
            let app = action_map_format(&st.eng.dev, &actions, &self.guid);
            match init_user_format(&st.eng.dev, 0x02 /* DIDF_RELAXIS */, f.dwDataSize, &app, self.version) {
                Some(u) => st.eng.set_user_format(u),
                None => {
                    drop(st);
                    self.force_wine("an action map this wrapper cannot reproduce");
                    return hr;
                }
            }
        }
        self.refresh_axis_props();
        self.refresh_buffersize();
        self.refresh_app_data();
        hr
    }

    unsafe fn set_property(&self, real: P, guid: *const Guid, header: P) -> HResult {
        let hr = (vt::<DevVtbl>(real).SetProperty)(real, guid, header);
        if hr < 0 {
            // DIPROP_AUTOCENTER: Wine checked the header, the device being acquired and the value,
            // then refused it only for want of force feedback (device.c:812-1003, 1305-1311)
            if self.ff_on && hr == DIERR_UNSUPPORTED && guid as usize == DIPROP_AUTOCENTER && device_header(header) {
                let v = (*(header as *const DIPROPDWORD)).dwData;
                self.st.lock().ff.autocenter = v;
                return DI_OK;
            }
            return hr;
        }
        match guid as usize {
            DIPROP_RANGE | DIPROP_DEADZONE | DIPROP_SATURATION | DIPROP_CALIBRATIONMODE => self.refresh_axis_props(),
            DIPROP_APPDATA => self.refresh_app_data(),
            DIPROP_BUFFERSIZE => self.refresh_buffersize(),
            DIPROP_FFGAIN if self.ff_on => {
                // Wine keeps the property; the engine follows it while exclusively acquired, and an
                // exclusive Acquire's reset sends it (device.c:1312-1319, joystick_hid.c:1403)
                let g = self.get_dword(DIPROP_FFGAIN, DIPH_DEVICE, 0).unwrap_or(10000);
                self.with_ff(|ff, ctx, be| {
                    ff.gain = g;
                    if ctx.exclusive {
                        ff.apply_gain(be);
                    }
                });
            }
            _ => {}
        }
        hr
    }

    unsafe fn get_property(&self, real: P, guid: *const Guid, header: P) -> HResult {
        let hr = (vt::<DevVtbl>(real).GetProperty)(real, guid, header);
        // Wine checked the header and refused DIPROP_AUTOCENTER / DIPROP_FFLOAD only for want of
        // force feedback (device.c:812-1003, 1084-1135); with dwHow other than DIPH_DEVICE its
        // DIERR_UNSUPPORTED is the header check's and stays
        if !self.ff_on || hr != DIERR_UNSUPPORTED || !device_header(header) {
            return hr;
        }
        let out = header as *mut DIPROPDWORD;
        match guid as usize {
            DIPROP_AUTOCENTER => {
                (*out).dwData = self.st.lock().ff.autocenter;
                DI_OK
            }
            DIPROP_FFLOAD => self.with_ff(|_, ctx, be| {
                if !ctx.exclusive {
                    return DIERR_NOTEXCLUSIVEACQUIRED;
                }
                (*out).dwData = FfDev::load_percent(be);
                DI_OK
            }),
            _ => hr,
        }
    }

    unsafe fn set_coop(&self, real: P, hwnd: P, flags: u32) -> HResult {
        let hr = (vt::<DevVtbl>(real).SetCooperativeLevel)(real, hwnd, flags);
        if hr >= 0 {
            self.st.lock().coop_exclusive = flags & DISCL_EXCLUSIVE != 0;
        }
        hr
    }

    unsafe fn acquire(&self, real: P) -> HResult {
        let hr = (vt::<DevVtbl>(real).Acquire)(real);
        if hr == DI_OK || hr == DI_NOEFFECT {
            {
                let mut guard = self.st.lock();
                let st = &mut *guard;
                st.acquired = true;
                if self.ff_on && st.coop_exclusive {
                    // Wine's acquire sends DISFFC_RESET, which acts only when exclusive
                    // (joystick_hid.c:1213); DI_NOEFFECT: it was acquired already, nothing sent
                    if hr == DI_OK {
                        st.ff.reset(&mut self.rt(), false);
                    }
                    st.ff_excl = true;
                }
            }
            self.update_watcher();
        }
        hr
    }

    unsafe fn unacquire(&self, real: P) -> HResult {
        let was = self.ff_on && {
            let mut guard = self.st.lock();
            self.ff_exclusive(&mut guard)
        };
        let hr = (vt::<DevVtbl>(real).Unacquire)(real);
        {
            let mut guard = self.st.lock();
            let st = &mut *guard;
            st.acquired = false;
            if was {
                // an exclusive Unacquire unloads every effect and resets the device (joystick_hid.c:1215-1229)
                st.ff.reset(&mut self.rt(), true);
            }
            st.ff_excl = false;
        }
        self.update_watcher();
        hr
    }

    // ---- force feedback --------------------------------------------------------------------

    pub(super) fn slot(&self) -> usize {
        self.slot
    }

    fn rt(&self) -> Rt {
        Rt { slot: self.slot, owner: self.owner }
    }

    /// Exclusively acquired right now (Wine's is_exclusively_acquired: the cooperative level Wine
    /// accepted, and Wine's Poll, which only reports its acquisition status). A device that stopped
    /// being acquired behind the game's back (lost foreground, unplugged) had its effects unloaded
    /// by Wine's unacquire; that happens here now.
    fn ff_exclusive(&self, st: &mut State) -> bool {
        if self.released.load(Ordering::Acquire) {
            return false;
        }
        let now = st.coop_exclusive && unsafe { (vt::<DevVtbl>(self.real_w).Poll)(self.real_w) } >= 0;
        if st.ff_excl && !now {
            st.ff.reset(&mut self.rt(), true);
            log!("slot {}: {}: force feedback: the device is no longer acquired; its effects are unloaded", self.slot, self.name.as_str());
        }
        st.ff_excl = now;
        now
    }

    /// A data call failed for want of acquisition: catch a lost exclusive acquisition at once.
    fn ff_lost_check(&self, hr: HResult) {
        if self.ff_on && (hr == DIERR_NOTACQUIRED || hr == DIERR_INPUTLOST) {
            let mut guard = self.st.lock();
            if guard.ff_excl {
                self.ff_exclusive(&mut guard);
            }
        }
    }

    /// Effects follow the controller's DirectInput source (control block `dinput_mode`).
    fn ff_follow(&self, st: &mut State, direct: bool) {
        if st.ff.direct == direct {
            return;
        }
        let (stopped, resumed) = st.ff.set_direct(direct, &mut self.rt());
        if stopped == 0 && resumed == 0 {
            return; // the "DirectInput source ->" line says it
        }
        if direct {
            log!("slot {}: {}: force feedback back on the effect engine ({} effect(s) resumed)", self.slot, self.name.as_str(), resumed);
        } else {
            log!("slot {}: {}: force feedback silent while Wine's path has the controller ({} effect(s) stopped)", self.slot, self.name.as_str(), stopped);
        }
    }

    /// Runs `f` on the device's force feedback under its lock, with the live acquisition state and
    /// the current source applied first.
    pub(super) fn with_ff<R>(&self, f: impl FnOnce(&mut FfDev, &Ctx, &mut Rt) -> R) -> R {
        let mut guard = self.st.lock();
        let st = &mut *guard;
        let exclusive = self.ff_exclusive(st);
        let direct = !slots::ctl(self.slot).map(|c| c.forward()).unwrap_or(false);
        self.ff_follow(st, direct);
        let State { ff, eng, .. } = st;
        let ctx = Ctx { exclusive, objs: &self.objrefs, user: eng.user.as_ref() };
        f(ff, &ctx, &mut self.rt())
    }

    /// GetDeviceInfo: Wine's answer, plus the guidFFDriver Wine gives a device with force feedback
    /// (joystick_hid.c IID_IDirectInputPIDDriver) while this DLL offers it.
    unsafe fn device_info(&self, real: P, inst: P) -> HResult {
        let hr = (vt::<DevVtbl>(real).GetDeviceInfo)(real, inst);
        if hr >= 0 && self.ff_on && !inst.is_null() {
            set_ff_driver(inst, real == self.real_a);
        }
        hr
    }

    unsafe fn get_caps(&self, real: P, caps: P) -> HResult {
        let hr = (vt::<DevVtbl>(real).GetCapabilities)(real, caps);
        if hr < 0 || !self.ff_on || caps.is_null() {
            return hr;
        }
        let c = caps as *mut DIDEVCAPS;
        (*c).dwFlags |= fx::CAPS_FLAGS;
        if (*c).dwSize as usize >= core::mem::size_of::<DIDEVCAPS>() {
            (*c).dwFFSamplePeriod = fx::CAPS_FF_SAMPLE_PERIOD;
            (*c).dwFFMinTimeResolution = fx::CAPS_FF_MIN_TIME_RESOLUTION;
            (*c).dwHardwareRevision = fx::CAPS_HARDWARE_REVISION;
            (*c).dwFFDriverVersion = fx::CAPS_FF_DRIVER_VERSION;
        }
        hr
    }

    /// EnumObjects while this DLL offers force feedback: the objects marked as Wine marks a PID
    /// device's (X / Y actuators, every button an effect trigger), and DIDFT_FFACTUATOR /
    /// DIDFT_FFEFFECTTRIGGER in `flags` answered as Windows does (objects that have it) instead of
    /// Wine's DIERR_INVALIDPARAM (dlls/dinput/device.c dinput_device_EnumObjects takes neither).
    unsafe fn enum_objects(&self, real: P, cb: P, ctx: P, flags: u32) -> HResult {
        if !self.ff_on || cb.is_null() {
            return (vt::<DevVtbl>(real).EnumObjects)(real, cb, ctx, flags);
        }
        let want = flags & (DIDFT_FFACTUATOR | DIDFT_FFEFFECTTRIGGER);
        let c = EnumObjCtx { cb: core::mem::transmute::<P, EnumObjCb>(cb), ctx, act: self.act, want };
        (vt::<DevVtbl>(real).EnumObjects)(real, enum_obj_tramp as *mut c_void, &c as *const EnumObjCtx as P, flags & !want)
    }

    unsafe fn object_info(&self, real: P, inst: P, obj: u32, how: u32) -> HResult {
        let hr = (vt::<DevVtbl>(real).GetObjectInfo)(real, inst, obj, how);
        if hr >= 0 && self.ff_on && !inst.is_null() {
            // dwType / dwFlags sit at the same offsets in every DIDEVICEOBJECTINSTANCE flavour
            let w = inst as *mut u32;
            mark_ff_object(&self.act, w.add(6), w.add(7));
        }
        hr
    }

    unsafe fn create_effect(&self, real: P, guid: *const Guid, params: P, out: *mut P, outer: P) -> HResult {
        if !self.ff_on {
            return (vt::<DevVtbl>(real).CreateEffect)(real, guid, params, out, outer);
        }
        // device.c dinput_device_CreateEffect with joystick_hid.c's effect Initialize
        if out.is_null() {
            return E_POINTER;
        }
        *out = core::ptr::null_mut();
        if guid.is_null() {
            return E_POINTER;
        }
        let kind = match fx::lookup(&*guid) {
            Lookup::Kind(k) => k,
            _ => return DIERR_DEVICENOTREG, // custom, unknown
        };
        let me = self as *const Proxy;
        self.internal.fetch_add(1, Ordering::AcqRel);
        let r = self.with_ff(|ff, ctx, be| {
            let mut o: *mut EffectObj = core::ptr::null_mut();
            let h = ff.add(kind, |h| {
                o = effect::new(me, h);
                o as usize
            });
            if params.is_null() {
                return Ok(o);
            }
            let p = params as *const fx::DIEFFECT;
            let mut flags = if (*p).dwSize == fx::DIEFFECT_SIZE { fx::DIEP_ALLPARAMS } else { fx::DIEP_ALLPARAMS_DX5 };
            if !ctx.exclusive {
                flags |= fx::DIEP_NODOWNLOAD;
            }
            let hr = ff.set_parameters(h, p, flags, ctx, be);
            if hr < 0 {
                ff.remove(h, be);
                return Err((o, hr));
            }
            Ok(o)
        });
        match r {
            Ok(o) => {
                *out = o as P;
                DI_OK
            }
            Err((o, hr)) => {
                effect::free(o);
                Proxy::internal_release(me);
                effect::note(self.slot, hr)
            }
        }
    }

    unsafe fn enum_effects(&self, real: P, cb: P, ctx: P, ty: u32) -> HResult {
        if !self.ff_on {
            return (vt::<DevVtbl>(real).EnumEffects)(real, cb, ctx, ty);
        }
        if cb.is_null() {
            return DIERR_INVALIDPARAM;
        }
        let ansi = real == self.real_a;
        for k in Kind::ALL {
            if !fx::enum_matches(ty, k) {
                continue;
            }
            let mut w: DIEFFECTINFOW = core::mem::zeroed();
            w.dwSize = core::mem::size_of::<DIEFFECTINFOW>() as u32;
            fill_effect_info(&mut w, &k.guid());
            let r = if ansi {
                let mut a: DIEFFECTINFOA = core::mem::zeroed();
                a.dwSize = core::mem::size_of::<DIEFFECTINFOA>() as u32;
                effect_info_wtoa(&w, &mut a);
                (core::mem::transmute::<P, EnumEffectsCb>(cb))(&a as *const DIEFFECTINFOA as P, ctx)
            } else {
                (core::mem::transmute::<P, EnumEffectsCb>(cb))(&w as *const DIEFFECTINFOW as P, ctx)
            };
            if r == DIENUM_STOP {
                return DI_OK;
            }
        }
        DI_OK
    }

    unsafe fn effect_info(&self, real: P, info: P, guid: *const Guid) -> HResult {
        if !self.ff_on {
            return (vt::<DevVtbl>(real).GetEffectInfo)(real, info, guid);
        }
        if info.is_null() {
            return E_POINTER;
        }
        let size = *(info as *const u32) as usize;
        if real == self.real_a {
            // ansi.c: the A struct's size, then the W call into a zeroed W struct, converted whatever it returned
            if size != core::mem::size_of::<DIEFFECTINFOA>() {
                return DIERR_INVALIDPARAM;
            }
            let mut w: DIEFFECTINFOW = core::mem::zeroed();
            w.dwSize = core::mem::size_of::<DIEFFECTINFOW>() as u32;
            let hr = fill_effect_info(&mut w, guid);
            effect_info_wtoa(&w, info as *mut DIEFFECTINFOA);
            return hr;
        }
        if size != core::mem::size_of::<DIEFFECTINFOW>() {
            return DIERR_INVALIDPARAM;
        }
        fill_effect_info(info as *mut DIEFFECTINFOW, guid)
    }

    unsafe fn ff_state(&self, real: P, out: *mut u32) -> HResult {
        if !self.ff_on {
            return (vt::<DevVtbl>(real).GetForceFeedbackState)(real, out);
        }
        if out.is_null() {
            return E_POINTER;
        }
        *out = 0;
        self.with_ff(|ff, ctx, be| {
            if !ctx.exclusive {
                return DIERR_NOTEXCLUSIVEACQUIRED;
            }
            *out = ff.state(be);
            DI_OK
        })
    }

    unsafe fn ff_command(&self, real: P, cmd: u32) -> HResult {
        if !self.ff_on {
            return (vt::<DevVtbl>(real).SendForceFeedbackCommand)(real, cmd);
        }
        if !fx::valid_command(cmd) {
            return DIERR_INVALIDPARAM;
        }
        self.with_ff(|ff, ctx, be| {
            if !ctx.exclusive {
                return DIERR_NOTEXCLUSIVEACQUIRED;
            }
            ff.command(cmd, be);
            DI_OK
        })
    }

    unsafe fn enum_created(&self, real: P, cb: P, ctx: P, flags: u32) -> HResult {
        if !self.ff_on {
            return (vt::<DevVtbl>(real).EnumCreatedEffectObjects)(real, cb, ctx, flags);
        }
        if cb.is_null() || flags != 0 {
            return DIERR_INVALIDPARAM;
        }
        // a snapshot, each held for the callback (which may release it, and commonly does)
        let list: Vec<P> = {
            let st = self.st.lock();
            st.ff.effects.iter().map(|e| e.com as P).collect()
        };
        for o in &list {
            addref(*o);
        }
        let f = core::mem::transmute::<P, EnumCreatedCb>(cb);
        let mut go = true;
        for o in &list {
            if go && f(*o, ctx) != DIENUM_CONTINUE {
                go = false;
            }
        }
        for o in &list {
            release(*o);
        }
        DI_OK
    }

    unsafe fn set_event(&self, real: P, h: P) -> HResult {
        let hr = (vt::<DevVtbl>(real).SetEventNotification)(real, h);
        if hr >= 0 {
            self.st.lock().event = h as usize;
            self.update_watcher();
        }
        hr
    }

    fn force_wine(&self, why: &str) {
        let mut st = self.st.lock();
        if !st.forced_wine {
            st.forced_wine = true;
            st.direct = false;
            log!("slot {}: {}: {}; this device stays on Wine's DirectInput", self.slot, self.name.as_str(), why);
        }
    }

    // ---- properties, read back from Wine (the source of truth) ----------------------------

    fn get_dword(&self, prop: usize, how: u32, obj: u32) -> Option<u32> {
        let mut p = DIPROPDWORD { diph: DIPROPHEADER { dwSize: 20, dwHeaderSize: 16, dwObj: obj, dwHow: how }, dwData: 0 };
        let hr = unsafe { (vt::<DevVtbl>(self.real_w).GetProperty)(self.real_w, prop as *const Guid, &mut p as *mut _ as P) };
        if hr >= 0 {
            Some(p.dwData)
        } else {
            None
        }
    }

    fn get_range(&self, prop: usize, obj: u32) -> Option<(i32, i32)> {
        get_range(self.real_w, prop, obj)
    }

    fn refresh_axis_props(&self) {
        let objs: Vec<(u32, bool)> = {
            let st = self.st.lock();
            st.eng.objs.iter().map(|o| (o.dev.ty, !matches!(o.source, Source::Button(_)))).collect()
        };
        let mut got = Vec::with_capacity(objs.len());
        for (ty, value) in &objs {
            if !value {
                got.push(None);
                continue;
            }
            let r = self.get_range(DIPROP_RANGE, *ty);
            let dz = self.get_dword(DIPROP_DEADZONE, DIPH_BYID, *ty);
            let sat = self.get_dword(DIPROP_SATURATION, DIPH_BYID, *ty);
            got.push(Some((r, dz, sat)));
        }
        let mut st = self.st.lock();
        for (o, g) in st.eng.objs.iter_mut().zip(got) {
            if let Some((r, dz, sat)) = g {
                if let Some((lo, hi)) = r {
                    o.props.range_min = lo;
                    o.props.range_max = hi;
                }
                if let Some(d) = dz {
                    o.props.deadzone = d as i32;
                }
                if let Some(s) = sat {
                    o.props.saturation = s as i32;
                }
            }
        }
    }

    fn refresh_buffersize(&self) {
        if let Some(n) = self.get_dword(DIPROP_BUFFERSIZE, DIPH_DEVICE, 0) {
            let mut st = self.st.lock();
            if st.eng.queue.buffersize != n || st.eng.queue.len_cap() != n.min(1024) as usize {
                st.eng.queue.set_buffer_size(n);
            }
        }
    }

    fn refresh_app_data(&self) {
        if self.version < 0x0800 {
            return; // DIPROP_APPDATA is DirectInput 8 only; older versions keep -1
        }
        let tys: Vec<u32> = self.st.lock().eng.objs.iter().map(|o| o.dev.ty).collect();
        let mut got = Vec::with_capacity(tys.len());
        for ty in tys {
            let mut p = DIPROPPOINTER { diph: DIPROPHEADER { dwSize: core::mem::size_of::<DIPROPPOINTER>() as u32, dwHeaderSize: 16, dwObj: ty, dwHow: DIPH_BYID }, uData: 0 };
            let hr = unsafe { (vt::<DevVtbl>(self.real_w).GetProperty)(self.real_w, DIPROP_APPDATA as *const Guid, &mut p as *mut _ as P) };
            got.push(if hr >= 0 { Some(p.uData) } else { None });
        }
        let mut st = self.st.lock();
        for (o, g) in st.eng.objs.iter_mut().zip(got) {
            if let Some(v) = g {
                o.app_data = v;
            }
        }
    }

    // ---- the watcher thread (event notification) ------------------------------------------

    fn update_watcher(&self) {
        let want = {
            let st = self.st.lock();
            st.acquired && st.event != 0 && !st.forced_wine
        };
        if want {
            self.start_watcher();
        } else {
            let _ = self.stop_watcher();
        }
    }

    fn start_watcher(&self) {
        let mut t = self.thread.lock();
        if *t != 0 {
            return;
        }
        self.run.store(true, Ordering::Release);
        let h = unsafe { CreateThread(core::ptr::null_mut(), 0, watch_proc, self as *const Proxy as P, 0, core::ptr::null_mut()) };
        if h.is_null() {
            self.run.store(false, Ordering::Release);
            log!("slot {}: no watcher thread; the event is signalled by Wine's reports only", self.slot);
            return;
        }
        *t = h as usize;
    }

    /// Stops the watcher; false if it did not end within 2 s (then the wrapper must stay allocated).
    fn stop_watcher(&self) -> bool {
        let h = {
            let mut t = self.thread.lock();
            core::mem::replace(&mut *t, 0)
        };
        if h == 0 {
            return true;
        }
        self.run.store(false, Ordering::Release);
        let mut ended = true;
        unsafe {
            if !DETACHING.load(Ordering::Acquire) {
                ended = WaitForSingleObject(h as HANDLE, 2000) == WAIT_OBJECT_0;
            }
            CloseHandle(h as HANDLE);
        }
        ended
    }
}

unsafe extern "system" fn watch_proc(arg: P) -> u32 {
    let p = &*(arg as *const Proxy);
    let mut last_full = 0u64;
    let mut seen: Option<u32> = None;
    while p.run.load(Ordering::Acquire) {
        // Wine's Poll: its acquisition state (the game may have lost the foreground)
        let hr = (vt::<DevVtbl>(p.real_w).Poll)(p.real_w);
        p.ff_lost_check(hr);
        let now = GetTickCount64();
        let pubn = slots::published(p.slot);
        if hr >= 0 && (pubn != seen || now.saturating_sub(last_full) >= 50) {
            seen = pubn;
            last_full = now;
            let mut guard = p.st.lock();
            let st = &mut *guard;
            if st.acquired && p.mode(st) {
                if let Some(pad) = p.read_pad(st) {
                    p.sample(st, &pad, overlay_active());
                }
            }
        }
        Sleep(1);
    }
    0
}

fn obj_name(o: &EngObj) -> Text<24> {
    match o.source {
        Source::Axis(u) => {
            let n = match u {
                0x30 => "X",
                0x31 => "Y",
                0x32 => "Z",
                0x33 => "Rx",
                0x34 => "Ry",
                0x35 => "Rz",
                _ => "?",
            };
            text!(24, "axis {}", n)
        }
        Source::Pov => text!(24, "pov"),
        Source::Button(u) => text!(24, "button {}", u - 1),
    }
}

// ---- force-feedback helpers ------------------------------------------------------------------

type EnumObjCb = unsafe extern "system" fn(*const u8, P) -> BOOL;
type EnumEffectsCb = unsafe extern "system" fn(P, P) -> BOOL;
type EnumCreatedCb = unsafe extern "system" fn(P, P) -> BOOL;

struct EnumObjCtx {
    cb: EnumObjCb,
    ctx: P,
    act: [u32; 2],
    /// DIDFT_FFACTUATOR / DIDFT_FFEFFECTTRIGGER the caller asked for: only objects that have them
    want: u32,
}

/// The marks joystick_hid.c gives a PID device's objects: the actuator axes DIDFT_FFACTUATOR /
/// DIDOI_FFACTUATOR (hid_joystick_enum_objects -> check_pid_axes, :568-576), every button
/// DIDFT_FFEFFECTTRIGGER / DIDOI_FFEFFECTTRIGGER (winebus' trigger button range 0..button count,
/// joystick_hid.c:729-733; the app ignores trigger buttons, as with Wine's own device).
unsafe fn mark_ff_object(act: &[u32; 2], ty: *mut u32, flags: *mut u32) {
    let t = *ty;
    if act.iter().any(|a| *a != 0 && (a & 0x00ff_ffff) == (t & 0x00ff_ffff)) {
        *ty |= DIDFT_FFACTUATOR;
        *flags |= DIDOI_FFACTUATOR;
    }
    if t & DIDFT_BUTTON != 0 {
        *ty |= DIDFT_FFEFFECTTRIGGER;
        *flags |= DIDOI_FFEFFECTTRIGGER;
    }
}

/// EnumObjects' callback in between: each object as Wine lists it, marked as Wine marks a PID
/// device's (mark_ff_object), passed on if it has the DIDFT_FF* bits the caller asked for.
unsafe extern "system" fn enum_obj_tramp(inst: *const u8, ctx: P) -> BOOL {
    let c = &*(ctx as *const EnumObjCtx);
    if inst.is_null() {
        return (c.cb)(inst, c.ctx);
    }
    let size = *(inst as *const u32) as usize;
    if !(32..=1024).contains(&size) {
        return (c.cb)(inst, c.ctx);
    }
    let mut buf = [0u32; 256];
    core::ptr::copy_nonoverlapping(inst, buf.as_mut_ptr() as *mut u8, size);
    let (ty, fl) = buf.split_at_mut(7);
    mark_ff_object(&c.act, &mut ty[6], &mut fl[0]);
    if buf[6] & c.want != c.want {
        return 1; // DIENUM_CONTINUE: not one the caller asked for
    }
    (c.cb)(buf.as_ptr() as *const u8, c.ctx)
}

/// A property header for the whole device (Wine has checked the rest of it when it got this far).
unsafe fn device_header(header: P) -> bool {
    !header.is_null() && (*(header as *const DIPROPHEADER)).dwHow == DIPH_DEVICE
}

/// hid_joystick_get_effect_info for the device's PID collection (crate::fx::info), into `i`.
unsafe fn fill_effect_info(i: *mut DIEFFECTINFOW, guid: *const Guid) -> HResult {
    if guid.is_null() {
        return DIERR_DEVICENOTREG;
    }
    match fx::lookup(&*guid) {
        Lookup::Kind(k) => {
            let n = fx::info(k);
            (*i).guid = k.guid();
            (*i).dwEffType = n.eff_type;
            (*i).dwStaticParams = n.params;
            (*i).dwDynamicParams = n.params;
            let name = k.name().as_bytes();
            for (d, c) in (*i).tszName.iter_mut().zip(name.iter().chain(core::iter::once(&0u8))) {
                *d = *c as u16;
            }
            DI_OK
        }
        Lookup::NotOnDevice => {
            (*i).dwDynamicParams = fx::NOT_ON_DEVICE_PARAMS;
            DIERR_DEVICENOTREG
        }
        Lookup::Unknown => DIERR_DEVICENOTREG,
    }
}

/// ansi.c dieffectinfo_wtoa (the names are ASCII).
unsafe fn effect_info_wtoa(w: &DIEFFECTINFOW, a: *mut DIEFFECTINFOA) {
    (*a).guid = w.guid;
    (*a).dwEffType = w.dwEffType;
    (*a).dwStaticParams = w.dwStaticParams;
    (*a).dwDynamicParams = w.dwDynamicParams;
    for (d, c) in (*a).tszName.iter_mut().zip(w.tszName.iter()) {
        *d = if *c < 0x80 { *c as u8 } else { b'?' };
        if *c == 0 {
            break;
        }
    }
}

/// BANNERIN_DINPUT_FF as core's force-feedback mode (CTL_FF_*).
fn ff_env() -> u32 {
    let v = env(wide!("BANNERIN_DINPUT_FF")).map(|w| w.iter().map(|c| if *c < 0x80 { *c as u8 } else { b'?' }).collect::<Vec<u8>>());
    bannerin_core::ff::parse_env_mode(v.as_deref())
}

fn get_range(real_w: P, prop: usize, obj: u32) -> Option<(i32, i32)> {
    let mut p = DIPROPRANGE { diph: DIPROPHEADER { dwSize: 24, dwHeaderSize: 16, dwObj: obj, dwHow: DIPH_BYID }, lMin: 0, lMax: 0 };
    let hr = unsafe { (vt::<DevVtbl>(real_w).GetProperty)(real_w, prop as *const Guid, &mut p as *mut _ as P) };
    if hr >= 0 {
        Some((p.lMin, p.lMax))
    } else {
        None
    }
}

// ---- recognising a BANNERIN pad ------------------------------------------------------------

/// The slot the evdev layer's serial names in a HID device path ("&0000000000NN&", fakeinput's
/// EVIOCGUNIQ "0000000000%02d" that winebus takes as the serial number).
fn slot_from_path(path: &[WCHAR]) -> Option<usize> {
    let p: Vec<u8> = path.iter().map(|c| if *c < 0x80 { *c as u8 } else { b'?' }).collect();
    let sep = |c: u8| c == b'&' || c == b'#' || c == b'\\';
    let mut i = 0;
    while i + 14 <= p.len() {
        if sep(p[i]) && p[i + 1..i + 11].iter().all(|c| *c == b'0') && p[i + 11].is_ascii_digit() && p[i + 12].is_ascii_digit() && sep(p[i + 13]) {
            let n = ((p[i + 11] - b'0') * 10 + (p[i + 12] - b'0')) as usize;
            if n < slots::SLOTS {
                return Some(n);
            }
        }
        i += 1;
    }
    None
}

/// The VID/PID the pad in `slot` reports: its control block identity, else the generic pad's
/// 1234:5678 + slot (app core/ControllerIdentity.java slotVendor / slotProduct).
fn slot_vid_pid(slot: usize) -> (u16, u16) {
    match slots::ctl(slot) {
        Some(c) if c.id_valid => (c.id_vendor, c.id_product),
        _ => (0x1234 + slot as u16, 0x5678 + slot as u16),
    }
}

/// Whether a device listing's guidProduct (PIDVID form: VID in the low word of Data1, PID in the
/// high word) is the VID/PID of a configured BANNERIN slot, without opening the device.
pub fn bannerin_product(product: &crate::guid::Guid) -> bool {
    if product.d4 != PIDVID_D4 {
        return false;
    }
    let (vid, pid) = ((product.d1 & 0xffff) as u16, (product.d1 >> 16) as u16);
    (0..slots::SLOTS).any(|s| slots::configured(s) && slot_vid_pid(s) == (vid, pid))
}

fn resolve_slot(vid: u16, pid: u16, path: &[WCHAR]) -> Option<(usize, &'static str)> {
    if let Some(s) = slot_from_path(path) {
        if slots::configured(s) {
            let (v, p) = slot_vid_pid(s);
            if (v, p) == (vid, pid) {
                return Some((s, "serial + VID/PID"));
            }
            if slots::ctl(s).map(|c| !c.id_valid).unwrap_or(true) {
                return Some((s, "serial"));
            }
        }
    }
    let matches: Vec<usize> = (0..slots::SLOTS).filter(|s| slots::configured(*s) && slot_vid_pid(*s) == (vid, pid)).collect();
    match matches.len() {
        0 => None,
        1 => Some((matches[0], "VID/PID")),
        _ => Some((matches[0], "VID/PID, ambiguous: first slot")),
    }
}

unsafe extern "system" fn collect_object(inst: *const DIDEVICEOBJECTINSTANCEW, ctx: P) -> BOOL {
    let v = &mut *(ctx as *mut Vec<(u32, u32, Guid, u16, u16)>);
    if !inst.is_null() {
        let i = &*inst;
        v.push((i.dwType, i.dwOfs, i.guidType, i.wUsagePage, i.wUsage));
    }
    1 // DIENUM_CONTINUE
}

/// guidFFDriver in a DIDEVICEINSTANCEA (`ansi`) or W, if its dwSize reaches it: after the two GUIDs,
/// dwDevType and the two names (MAX_PATH chars each).
const FF_DRIVER_OFS_A: usize = 4 + 16 + 16 + 4 + 2 * MAX_PATH;
const FF_DRIVER_OFS_W: usize = 4 + 16 + 16 + 4 + 4 * MAX_PATH;

pub unsafe fn set_ff_driver(inst: P, ansi: bool) {
    let ofs = if ansi { FF_DRIVER_OFS_A } else { FF_DRIVER_OFS_W };
    if *(inst as *const u32) as usize >= ofs + 16 {
        core::ptr::write_unaligned((inst as *mut u8).add(ofs) as *mut Guid, IID_IDIRECTINPUTPIDDRIVER);
    }
}

/// The slot whose pad Wine's device `dev` is (any device interface, the caller keeps its
/// reference) when this DLL would offer force feedback for it: a BANNERIN pad try_wrap wraps, Wine's
/// device without force feedback of its own, DirectInput vibration on for the slot. For
/// EnumDevices with DIEDFL_FORCEFEEDBACK, which Wine answers from its own devices only.
pub unsafe fn ff_offered(dev: P) -> Option<usize> {
    if slots::mask() == 0 {
        return None;
    }
    let real_w = qi(dev, &IID_IDIRECTINPUTDEVICE8W)?;
    let r = ff_slot(real_w);
    release(real_w);
    r
}

unsafe fn ff_slot(real_w: P) -> Option<usize> {
    let mut inst: DIDEVICEINSTANCEW = core::mem::zeroed();
    inst.dwSize = core::mem::size_of::<DIDEVICEINSTANCEW>() as u32;
    if (vt::<DevVtbl>(real_w).GetDeviceInfo)(real_w, &mut inst as *mut _ as P) < 0 || inst.guidProduct.d4 != PIDVID_D4 {
        return None;
    }
    let vid = (inst.guidProduct.d1 & 0xffff) as u16;
    let pid = (inst.guidProduct.d1 >> 16) as u16;
    let mut gp: DIPROPGUIDANDPATH = core::mem::zeroed();
    gp.diph = DIPROPHEADER { dwSize: core::mem::size_of::<DIPROPGUIDANDPATH>() as u32, dwHeaderSize: 16, dwObj: 0, dwHow: DIPH_DEVICE };
    let path_len = if (vt::<DevVtbl>(real_w).GetProperty)(real_w, DIPROP_GUIDANDPATH as *const Guid, &mut gp as *mut _ as P) >= 0 {
        wlen(gp.wszPath.as_ptr(), MAX_PATH)
    } else {
        0
    };
    let (slot, _) = resolve_slot(vid, pid, &gp.wszPath[..path_len])?;
    let mut objs: Vec<(u32, u32, Guid, u16, u16)> = Vec::new();
    for kind in [DIDFT_AXIS, DIDFT_POV, DIDFT_BUTTON] {
        if (vt::<DevVtbl>(real_w).EnumObjects)(real_w, collect_object as *mut c_void, &mut objs as *mut _ as P, kind) < 0 {
            return None;
        }
    }
    classify(&objs).ok()?;
    let mut caps: DIDEVCAPS = core::mem::zeroed();
    caps.dwSize = core::mem::size_of::<DIDEVCAPS>() as u32;
    if (vt::<DevVtbl>(real_w).GetCapabilities)(real_w, &mut caps as *mut _ as P) >= 0 && caps.dwFlags & fx::DIDC_FORCEFEEDBACK != 0 {
        return None; // Wine's own force feedback: Wine lists it itself
    }
    if !bannerin_core::ff::mode_on(ff_env(), slots::ctl(slot).map(|c| c.ff_mode)) {
        return None;
    }
    Some(slot)
}

/// Wrap Wine's device `dev` (any device interface, the caller keeps its reference) if it is a
/// BANNERIN pad this code can answer for. Returns our interface (A if `ansi`) with one reference.
pub unsafe fn try_wrap(dev: P, ansi: bool, guid: &Guid, version: u32, seq: &Arc<AtomicU32>) -> Option<P> {
    if slots::mask() == 0 {
        return None;
    }
    let real_w = qi(dev, &IID_IDIRECTINPUTDEVICE8W)?;
    let Some(real_a) = qi(dev, &IID_IDIRECTINPUTDEVICE8A) else {
        release(real_w);
        return None;
    };
    let fail = |why: Option<Text<300>>| {
        if let Some(w) = why {
            log!("{}", w.as_str());
        }
        release(real_a);
        release(real_w);
        None
    };
    let mut inst: DIDEVICEINSTANCEW = core::mem::zeroed();
    inst.dwSize = core::mem::size_of::<DIDEVICEINSTANCEW>() as u32;
    if (vt::<DevVtbl>(real_w).GetDeviceInfo)(real_w, &mut inst as *mut _ as P) < 0 {
        return fail(None);
    }
    if inst.guidProduct.d4 != PIDVID_D4 {
        return fail(None); // not a HID device (keyboard, mouse)
    }
    let vid = (inst.guidProduct.d1 & 0xffff) as u16;
    let pid = (inst.guidProduct.d1 >> 16) as u16;
    let name = &inst.tszProductName[..wlen(inst.tszProductName.as_ptr(), MAX_PATH)];
    let mut gp: DIPROPGUIDANDPATH = core::mem::zeroed();
    gp.diph = DIPROPHEADER { dwSize: core::mem::size_of::<DIPROPGUIDANDPATH>() as u32, dwHeaderSize: 16, dwObj: 0, dwHow: DIPH_DEVICE };
    let path_len = if (vt::<DevVtbl>(real_w).GetProperty)(real_w, DIPROP_GUIDANDPATH as *const Guid, &mut gp as *mut _ as P) >= 0 {
        wlen(gp.wszPath.as_ptr(), MAX_PATH)
    } else {
        0
    };
    let path = &gp.wszPath[..path_len];
    let Some((slot, how)) = resolve_slot(vid, pid, path) else {
        return fail(Some(text!(300, "{} ({:04x}:{:04x}) is not a BANNERIN controller; left to Wine", W(name), vid, pid)));
    };

    let mut objs: Vec<(u32, u32, Guid, u16, u16)> = Vec::new();
    for kind in [DIDFT_AXIS, DIDFT_POV, DIDFT_BUTTON] {
        let hr = (vt::<DevVtbl>(real_w).EnumObjects)(real_w, collect_object as *mut c_void, &mut objs as *mut _ as P, kind);
        if hr < 0 {
            return fail(Some(text!(300, "slot {}: {}: EnumObjects failed {:#x}; left to Wine", slot, W(name), hr)));
        }
    }
    let (layout, sources) = match classify(&objs) {
        Ok(x) => x,
        Err(e) => return fail(Some(text!(300, "slot {}: {}: unknown object layout {:?} ({} objects); left to Wine", slot, W(name), e, objs.len()))),
    };
    let mut eobjs = Vec::with_capacity(objs.len());
    for (o, src) in objs.iter().zip(sources) {
        let mut props = ObjProps { bit_size: 1, logical_min: 0, logical_max: 1, range_min: 0, range_max: 0, deadzone: 0, saturation: 10000 };
        if !matches!(src, Source::Button(_)) {
            let usage = if matches!(src, Source::Pov) { U_HAT } else { o.4 };
            let Some((bits, lmin, lmax)) = layout.logical(PAGE_GENERIC, usage) else {
                return fail(Some(text!(300, "slot {}: {}: no logical range for usage {:#x}; left to Wine", slot, W(name), usage)));
            };
            if version >= 0x0800 {
                if let Some((wl, wh)) = get_range(real_w, DIPROP_LOGICALRANGE, o.0) {
                    if (wl, wh) != (lmin, lmax) {
                        return fail(Some(text!(300, "slot {}: {}: usage {:#x} logical range {}..{}, expected {}..{} ({}); left to Wine", slot, W(name), usage, wl, wh, lmin, lmax, layout.name())));
                    }
                }
            }
            let (rmin, rmax) = get_range(real_w, DIPROP_RANGE, o.0).unwrap_or((0, 65535));
            let mut d = DIPROPDWORD { diph: DIPROPHEADER { dwSize: 20, dwHeaderSize: 16, dwObj: o.0, dwHow: DIPH_BYID }, dwData: 0 };
            let dz = if (vt::<DevVtbl>(real_w).GetProperty)(real_w, DIPROP_DEADZONE as *const Guid, &mut d as *mut _ as P) >= 0 { d.dwData } else { 0 };
            d.dwData = 10000;
            let sat = if (vt::<DevVtbl>(real_w).GetProperty)(real_w, DIPROP_SATURATION as *const Guid, &mut d as *mut _ as P) >= 0 { d.dwData } else { 10000 };
            props = ObjProps { bit_size: bits, logical_min: lmin, logical_max: lmax, range_min: rmin, range_max: rmax, deadzone: dz as i32, saturation: sat as i32 };
        }
        eobjs.push(EngObj {
            dev: DevObj { ty: o.0, ofs: o.1, guid: object_instance_guid(&o.2) },
            page: o.3,
            usage: o.4,
            source: src,
            props,
            app_data: usize::MAX,
        });
    }
    let is_gamepad = is_gamepad_type(inst.dwDevType, version);
    let mut eng = Engine::new(layout, eobjs, version, is_gamepad);
    let mut b = DIPROPDWORD { diph: DIPROPHEADER { dwSize: 20, dwHeaderSize: 16, dwObj: 0, dwHow: DIPH_DEVICE }, dwData: 0 };
    if (vt::<DevVtbl>(real_w).GetProperty)(real_w, DIPROP_BUFFERSIZE as *const Guid, &mut b as *mut _ as P) >= 0 {
        eng.queue.set_buffer_size(b.dwData);
    }
    let ctl = slots::ctl(slot);
    let direct = !ctl.map(|c| c.forward()).unwrap_or(false);
    let nobj = eng.objs.len();

    // force feedback: offered here while DirectInput vibration is on for the slot and Wine's device
    // has none of its own (then it stays Wine's, as before)
    let mut caps: DIDEVCAPS = core::mem::zeroed();
    caps.dwSize = core::mem::size_of::<DIDEVCAPS>() as u32;
    let wine_ff = (vt::<DevVtbl>(real_w).GetCapabilities)(real_w, &mut caps as *mut _ as P) >= 0 && caps.dwFlags & fx::DIDC_FORCEFEEDBACK != 0;
    let env_ff = ff_env();
    let setting_on = bannerin_core::ff::mode_on(env_ff, ctl.map(|c| c.ff_mode));
    let ff_on = !wine_ff && setting_on;
    let mut g = DIPROPDWORD { diph: DIPROPHEADER { dwSize: 20, dwHeaderSize: 16, dwObj: 0, dwHow: DIPH_DEVICE }, dwData: 10000 };
    let gain = if (vt::<DevVtbl>(real_w).GetProperty)(real_w, DIPROP_FFGAIN as *const Guid, &mut g as *mut _ as P) >= 0 { g.dwData } else { 10000 };
    let objrefs: Vec<ObjRef> = objs.iter().map(|o| ObjRef { ty: o.0, ofs: o.1, page: o.3, usage: o.4 }).collect();
    let mut act = [0u32; 2];
    for (a, o) in act.iter_mut().zip(objrefs.iter().filter(|o| o.is_actuator())) {
        *a = o.ty;
    }
    let p = Box::new(Proxy {
        vtbl_w: &VTBL_W,
        vtbl_a: &VTBL_A,
        refs: AtomicU32::new(1),
        real_w,
        real_a,
        slot,
        guid: *guid,
        version,
        seq: seq.clone(),
        name: text!(128, "{}", W(name)),
        st: Lock::new(State {
            eng,
            direct,
            forced_wine: false,
            acquired: false,
            event: 0,
            pad: Pad::NEUTRAL,
            have_pad: false,
            last_pub: 0,
            changed_at: 0,
            size_warned: false,
            verify: Verify::default(),
            ff: FfDev::new(gain, direct),
            coop_exclusive: false,
            ff_excl: false,
        }),
        run: AtomicBool::new(false),
        thread: Lock::new(0),
        ff_on,
        owner: NEXT_OWNER.fetch_add(1, Ordering::Relaxed),
        objrefs,
        act,
        internal: AtomicU32::new(1),
        released: AtomicBool::new(false),
        watcher_ok: AtomicBool::new(true),
    });
    log!(
        "slot {} ({}): wrapped {} ({:04x}:{:04x}, {} layout, {} objects, DirectInput {:#06x}, {}), source {}; path {}",
        slot,
        how,
        p.name.as_str(),
        vid,
        pid,
        layout.name(),
        nobj,
        version,
        if ansi { "A" } else { "W" },
        if direct { "direct (slot file)" } else { "Wine" },
        W(path)
    );
    let why = if wine_ff {
        "left to Wine (its device has force feedback)"
    } else if !setting_on {
        if env_ff == bannerin_core::layout::CTL_FF_OFF { "off (BANNERIN_DINPUT_FF=0)" } else { "off (DirectInput vibration setting)" }
    } else if env_ff == bannerin_core::layout::CTL_FF_ON {
        "offered by this DLL (BANNERIN_DINPUT_FF=1): 11 effect types, X/Y actuators, the effect engine"
    } else if ctl.is_none() {
        "offered by this DLL (no control block: on by default): 11 effect types, X/Y actuators, the effect engine"
    } else {
        "offered by this DLL (DirectInput vibration setting): 11 effect types, X/Y actuators, the effect engine"
    };
    log!("slot {}: {}: DirectInput force feedback {}", slot, p.name.as_str(), why);
    if ff_on {
        ffrt::start();
    }
    let raw = Box::into_raw(p);
    Some(if ansi { (*raw).iface_a() } else { (*raw).iface_w() })
}

// ---- the vtables -----------------------------------------------------------------------------

fn is_device_a(iid: &Guid) -> bool {
    *iid == IID_IDIRECTINPUTDEVICEA || *iid == IID_IDIRECTINPUTDEVICE2A || *iid == IID_IDIRECTINPUTDEVICE7A || *iid == IID_IDIRECTINPUTDEVICE8A
}

fn is_device_w(iid: &Guid) -> bool {
    *iid == IID_IUNKNOWN || *iid == IID_IDIRECTINPUTDEVICEW || *iid == IID_IDIRECTINPUTDEVICE2W || *iid == IID_IDIRECTINPUTDEVICE7W || *iid == IID_IDIRECTINPUTDEVICE8W
}

unsafe fn query(p: &Proxy, iid: *const Guid, out: *mut P) -> HResult {
    if iid.is_null() || out.is_null() {
        return E_POINTER;
    }
    if is_device_a(&*iid) {
        p.refs.fetch_add(1, Ordering::AcqRel);
        *out = p.iface_a();
        return DI_OK;
    }
    if is_device_w(&*iid) {
        p.refs.fetch_add(1, Ordering::AcqRel);
        *out = p.iface_w();
        return DI_OK;
    }
    E_NOINTERFACE
}

unsafe fn release_proxy(p: &Proxy) -> u32 {
    let n = p.refs.fetch_sub(1, Ordering::AcqRel).wrapping_sub(1);
    if n == 0 {
        {
            // Wine: Release unacquires (unloading the effects of an exclusive device) and its effect
            // objects keep the device alive; here its effects leave the engine and the objects that
            // are still around read the device as not acquired from now on
            let mut st = p.st.lock();
            if p.ff_on {
                st.ff.detach(&mut p.rt());
                st.ff_excl = false;
            }
            p.released.store(true, Ordering::Release);
        }
        let watcher_ended = p.stop_watcher();
        p.watcher_ok.store(watcher_ended, Ordering::Release);
        let slot = p.slot;
        release(p.real_a);
        release(p.real_w);
        let v = p.st.lock().verify.compared;
        if v > 0 {
            let st = p.st.lock();
            log!("verify slot {}: {} settled comparisons, {} differed (device released)", slot, st.verify.compared, st.verify.differed);
        }
        if !watcher_ended {
            log!("slot {}: the watcher thread did not end; its wrapper is left allocated", slot);
        }
        Proxy::internal_release(p);
    }
    n
}

impl Proxy {
    /// Drops an internal reference (the game's references together, or one effect object's); the
    /// last one frees the wrapper.
    ///
    /// # Safety
    /// `p` is a live wrapper and the caller owns the reference it drops.
    pub(super) unsafe fn internal_release(p: *const Proxy) {
        if (*p).internal.fetch_sub(1, Ordering::AcqRel) == 1 && (*p).watcher_ok.load(Ordering::Acquire) {
            drop(Box::from_raw(p as *mut Proxy));
        }
    }
}

macro_rules! fwd {
    ($w:ident, $a:ident, $field:ident, ($($arg:ident: $t:ty),*) -> $r:ty) => {
        unsafe extern "system" fn $w(this: P, $($arg: $t),*) -> $r {
            let p = from_w(this);
            (vt::<DevVtbl>(p.real_w).$field)(p.real_w, $($arg),*)
        }
        unsafe extern "system" fn $a(this: P, $($arg: $t),*) -> $r {
            let p = from_a(this);
            (vt::<DevVtbl>(p.real_a).$field)(p.real_a, $($arg),*)
        }
    };
}

macro_rules! own {
    ($w:ident, $a:ident, $method:ident, ($($arg:ident: $t:ty),*) -> $r:ty) => {
        unsafe extern "system" fn $w(this: P, $($arg: $t),*) -> $r {
            let p = from_w(this);
            p.$method(p.real_w, $($arg),*)
        }
        unsafe extern "system" fn $a(this: P, $($arg: $t),*) -> $r {
            let p = from_a(this);
            p.$method(p.real_a, $($arg),*)
        }
    };
}

unsafe extern "system" fn qi_w(this: P, iid: *const Guid, out: *mut P) -> HResult {
    query(from_w(this), iid, out)
}
unsafe extern "system" fn qi_a(this: P, iid: *const Guid, out: *mut P) -> HResult {
    query(from_a(this), iid, out)
}
unsafe extern "system" fn addref_w(this: P) -> u32 {
    from_w(this).refs.fetch_add(1, Ordering::AcqRel) + 1
}
unsafe extern "system" fn addref_a(this: P) -> u32 {
    from_a(this).refs.fetch_add(1, Ordering::AcqRel) + 1
}
unsafe extern "system" fn release_w(this: P) -> u32 {
    release_proxy(from_w(this))
}
unsafe extern "system" fn release_a(this: P) -> u32 {
    release_proxy(from_a(this))
}

own!(caps_w, caps_a, get_caps, (c: P) -> HResult);
own!(enumobj_w, enumobj_a, enum_objects, (cb: P, ctx: P, flags: u32) -> HResult);
own!(getprop_w, getprop_a, get_property, (g: *const Guid, h: P) -> HResult);
own!(setprop_w, setprop_a, set_property, (g: *const Guid, h: P) -> HResult);
own!(acquire_w, acquire_a, acquire, () -> HResult);
own!(unacquire_w, unacquire_a, unacquire, () -> HResult);
own!(state_w, state_a, get_device_state, (size: u32, data: P) -> HResult);
own!(data_w, data_a, get_device_data, (size: u32, data: P, count: *mut u32, flags: u32) -> HResult);
own!(format_w, format_a, set_data_format, (fmt: P) -> HResult);
own!(event_w, event_a, set_event, (h: P) -> HResult);
own!(coop_w, coop_a, set_coop, (hwnd: P, flags: u32) -> HResult);
own!(objinfo_w, objinfo_a, object_info, (inst: P, obj: u32, how: u32) -> HResult);
own!(devinfo_w, devinfo_a, device_info, (inst: P) -> HResult);
fwd!(cpl_w, cpl_a, RunControlPanel, (hwnd: P, flags: u32) -> HResult);
fwd!(init_w, init_a, Initialize, (hinst: P, ver: u32, g: *const Guid) -> HResult);
own!(cefx_w, cefx_a, create_effect, (g: *const Guid, params: P, out: *mut P, outer: P) -> HResult);
own!(enumfx_w, enumfx_a, enum_effects, (cb: P, ctx: P, ty: u32) -> HResult);
own!(fxinfo_w, fxinfo_a, effect_info, (info: P, g: *const Guid) -> HResult);
own!(ffstate_w, ffstate_a, ff_state, (out: *mut u32) -> HResult);
own!(ffcmd_w, ffcmd_a, ff_command, (cmd: u32) -> HResult);
own!(enumcfx_w, enumcfx_a, enum_created, (cb: P, ctx: P, flags: u32) -> HResult);
fwd!(escape_w, escape_a, Escape, (e: P) -> HResult);
own!(poll_w, poll_a, poll, () -> HResult);
fwd!(send_w, send_a, SendDeviceData, (size: u32, data: P, count: *mut u32, flags: u32) -> HResult);
fwd!(enumfile_w, enumfile_a, EnumEffectsInFile, (name: P, cb: P, ctx: P, flags: u32) -> HResult);
fwd!(writefile_w, writefile_a, WriteEffectToFile, (name: P, n: u32, fx: P, flags: u32) -> HResult);
fwd!(buildmap_w, buildmap_a, BuildActionMap, (fmt: P, user: P, flags: u32) -> HResult);
own!(setmap_w, setmap_a, set_action_map, (fmt: P, user: P, flags: u32) -> HResult);
fwd!(image_w, image_a, GetImageInfo, (h: P) -> HResult);

static VTBL_W: DevVtbl = DevVtbl {
    QueryInterface: qi_w,
    AddRef: addref_w,
    Release: release_w,
    GetCapabilities: caps_w,
    EnumObjects: enumobj_w,
    GetProperty: getprop_w,
    SetProperty: setprop_w,
    Acquire: acquire_w,
    Unacquire: unacquire_w,
    GetDeviceState: state_w,
    GetDeviceData: data_w,
    SetDataFormat: format_w,
    SetEventNotification: event_w,
    SetCooperativeLevel: coop_w,
    GetObjectInfo: objinfo_w,
    GetDeviceInfo: devinfo_w,
    RunControlPanel: cpl_w,
    Initialize: init_w,
    CreateEffect: cefx_w,
    EnumEffects: enumfx_w,
    GetEffectInfo: fxinfo_w,
    GetForceFeedbackState: ffstate_w,
    SendForceFeedbackCommand: ffcmd_w,
    EnumCreatedEffectObjects: enumcfx_w,
    Escape: escape_w,
    Poll: poll_w,
    SendDeviceData: send_w,
    EnumEffectsInFile: enumfile_w,
    WriteEffectToFile: writefile_w,
    BuildActionMap: buildmap_w,
    SetActionMap: setmap_w,
    GetImageInfo: image_w,
};

static VTBL_A: DevVtbl = DevVtbl {
    QueryInterface: qi_a,
    AddRef: addref_a,
    Release: release_a,
    GetCapabilities: caps_a,
    EnumObjects: enumobj_a,
    GetProperty: getprop_a,
    SetProperty: setprop_a,
    Acquire: acquire_a,
    Unacquire: unacquire_a,
    GetDeviceState: state_a,
    GetDeviceData: data_a,
    SetDataFormat: format_a,
    SetEventNotification: event_a,
    SetCooperativeLevel: coop_a,
    GetObjectInfo: objinfo_a,
    GetDeviceInfo: devinfo_a,
    RunControlPanel: cpl_a,
    Initialize: init_a,
    CreateEffect: cefx_a,
    EnumEffects: enumfx_a,
    GetEffectInfo: fxinfo_a,
    GetForceFeedbackState: ffstate_a,
    SendForceFeedbackCommand: ffcmd_a,
    EnumCreatedEffectObjects: enumcfx_a,
    Escape: escape_a,
    Poll: poll_a,
    SendDeviceData: send_a,
    EnumEffectsInFile: enumfile_a,
    WriteEffectToFile: writefile_a,
    BuildActionMap: buildmap_a,
    SetActionMap: setmap_a,
    GetImageInfo: image_a,
};
