//! One wrapped controller: the device objects Wine's DirectInput listed, their properties (as Wine
//! holds them), the game's data format, the current values and the buffered-event queue.
//!
//! Values follow Wine's read path (dlls/dinput/joystick_hid.c hid_joystick_read): every report
//! gets one sequence number and one time stamp; axes and POVs are scaled (scale_axis_value /
//! scale_value) and buttons read 0x80 / 0; an object queues an event when its value changes, axes
//! and POVs first, then buttons, each in device-object order; while Steam's overlay is up every
//! object reads its reset value instead. Where Wine sees one HID report per evdev frame, this
//! samples the slot state when the game asks (and from a watcher thread when the game waits on an
//! event); the edge counters still give every button press its own report, so a tap shorter than
//! the sampling interval queues its press and its release like on Wine's path.

use alloc::vec::Vec;

use crate::format::{DevObj, UserFormat};
use crate::guid::*;
use crate::hid::{self, Layout, PAGE_BUTTON, PAGE_GENERIC, U_HAT, U_RZ, U_Z};
use crate::queue::{ObjData, Queue};
use crate::scale::{round_half, scale_axis_value, scale_value, ObjProps};
use crate::slot::{Pad, BUTTONS};

/// Where an object's value comes from in the HID report.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Source {
    Axis(u16),
    Pov,
    Button(u16),
}

/// One device object as Wine's EnumObjects lists it, with what scaling needs.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct EngObj {
    pub dev: DevObj,
    pub page: u16,
    pub usage: u16,
    pub source: Source,
    pub props: ObjProps,
    pub app_data: usize,
}

/// The most synthetic reports one sample makes for repeated taps of the same button.
pub const MAX_TAP_REPORTS: u32 = 8;

pub struct Engine {
    pub layout: Layout,
    pub objs: Vec<EngObj>,
    pub dev: Vec<DevObj>,
    pub user: Option<UserFormat>,
    /// The current value of every object (true state; what events are generated from).
    pub values: Vec<i32>,
    pub queue: Queue,
    pub is_gamepad: bool,
    pub version: u32,
    last: Option<Pad>,
    seen_state: Option<[u32; BUTTONS]>,
}

/// Why an object list is not one this DLL can answer for.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum LayoutError {
    AxisCount(usize),
    UnknownAxis(u16),
    PovCount(usize),
    ButtonCount(usize),
    OtherObject(u16, u16),
}

/// Recognise Wine's object list: its axes, POVs and buttons must be exactly one of the layouts.
/// `objs` = (dwType, dwOfs, guidType, usage page, usage) in EnumObjects order (axes, POVs,
/// buttons). Returns the layout and each object's source.
pub fn classify(objs: &[(u32, u32, Guid, u16, u16)]) -> Result<(Layout, Vec<Source>), LayoutError> {
    let axes: Vec<u16> = objs.iter().filter(|o| o.0 & DIDFT_AXIS != 0).map(|o| o.4).collect();
    let povs = objs.iter().filter(|o| o.0 & DIDFT_POV != 0).count();
    let buttons = objs.iter().filter(|o| o.0 & DIDFT_BUTTON != 0).count();
    for o in objs {
        let generic_value = o.0 & (DIDFT_AXIS | DIDFT_POV) != 0 && o.3 == PAGE_GENERIC;
        let button = o.0 & DIDFT_BUTTON != 0 && o.3 == PAGE_BUTTON;
        if !generic_value && !button {
            return Err(LayoutError::OtherObject(o.3, o.4));
        }
    }
    if povs != 1 {
        return Err(LayoutError::PovCount(povs));
    }
    let layout = match (axes.len(), buttons) {
        (6, 14) => Layout::Gamepad,
        (6, 11) => Layout::Joystick,
        (5, 10) => Layout::XInput,
        (6, n) | (5, n) => return Err(LayoutError::ButtonCount(n)),
        (n, _) => return Err(LayoutError::AxisCount(n)),
    };
    let mut want: Vec<u16> = layout.axes().to_vec();
    let mut got = axes.clone();
    want.sort_unstable();
    got.sort_unstable();
    if want != got {
        let odd = axes.iter().find(|a| !layout.axes().contains(a)).copied().unwrap_or(0);
        return Err(LayoutError::UnknownAxis(odd));
    }
    let mut srcs = Vec::with_capacity(objs.len());
    for o in objs {
        srcs.push(if o.0 & DIDFT_POV != 0 {
            Source::Pov
        } else if o.0 & DIDFT_AXIS != 0 {
            Source::Axis(o.4)
        } else {
            if o.4 == 0 || o.4 as usize > layout.button_count() {
                return Err(LayoutError::ButtonCount(o.4 as usize));
            }
            Source::Button(o.4)
        });
    }
    Ok((layout, srcs))
}

impl Engine {
    pub fn new(layout: Layout, objs: Vec<EngObj>, version: u32, is_gamepad: bool) -> Engine {
        let dev: Vec<DevObj> = objs.iter().map(|o| o.dev).collect();
        // Wine's device state before its first report (device.c reset_object_value with the
        // default NOMIN/NOMAX range): axes 32767, POVs -1, buttons 0.
        let values = objs
            .iter()
            .map(|o| match o.source {
                Source::Axis(_) => round_half(0xfffe),
                Source::Pov => -1,
                Source::Button(_) => 0,
            })
            .collect();
        Engine { layout, objs, dev, user: None, values, queue: Queue::default(), is_gamepad, version, last: None, seen_state: None }
    }

    /// The value each object reports for this pad state (`pressed` = canonical button mask).
    pub fn values_for(&self, pressed: u16, axes: &[i32; crate::slot::AXES]) -> Vec<i32> {
        let r = hid::report(self.layout, pressed, axes);
        self.objs
            .iter()
            .map(|o| match o.source {
                Source::Axis(u) => scale_axis_value(r.raw(self.layout, u), &o.props),
                Source::Pov => scale_value(r.raw(self.layout, U_HAT), &o.props),
                Source::Button(u) => {
                    if r.button(u) {
                        0x80
                    } else {
                        0
                    }
                }
            })
            .collect()
    }

    /// The values while Steam's overlay is up (joystick_hid.c read_device_state_value, reset_state).
    pub fn reset_values(&self) -> Vec<i32> {
        self.objs
            .iter()
            .map(|o| match o.source {
                Source::Pov => -1,
                Source::Button(_) => 0,
                Source::Axis(u) => {
                    let p = &o.props;
                    if p.range_min == 0 {
                        if self.is_gamepad && o.page == PAGE_GENERIC && (u == U_Z || u == U_RZ) {
                            p.range_min
                        } else {
                            p.range_max / 2
                        }
                    } else {
                        round_half(p.range_min.wrapping_add(p.range_max))
                    }
                }
            })
            .collect()
    }

    fn queue_report(&mut self, new: &[i32], time: u32, seq: u32) -> bool {
        let Some(user) = &self.user else {
            self.values.copy_from_slice(new);
            return false;
        };
        let mut changed = false;
        // axes and POVs first, then buttons, each in device-object order
        for pass in 0..2 {
            for i in 0..self.objs.len() {
                let is_button = matches!(self.objs[i].source, Source::Button(_));
                if is_button != (pass == 1) || self.values[i] == new[i] {
                    continue;
                }
                changed = true;
                let u = user.objs.get(i).copied().unwrap_or_default();
                let ev = ObjData { ofs: u.ofs, data: new[i] as u32, time, seq, app_data: self.objs[i].app_data };
                self.queue.push(ev, u.ty != 0);
            }
        }
        self.values.copy_from_slice(new);
        changed
    }

    /// Bring the values up to `pad` (or the overlay reset), queueing events for every change.
    /// `next_seq` hands out sequence numbers (one per report). Returns true if anything changed.
    pub fn sample(&mut self, pad: &Pad, overlay: bool, time: u32, next_seq: &mut dyn FnMut() -> u32) -> bool {
        let mut changed = false;
        if overlay {
            let v = self.reset_values();
            if v != self.values {
                let seq = next_seq();
                changed |= self.queue_report(&v, time, seq);
            }
        } else {
            // presses and releases a sample would otherwise merge: one report per edge, buttons
            // only, the axes as they were; the final report carries the new axes
            if let Some(last) = self.last {
                let mut reports = 1u32;
                for b in 0..BUTTONS {
                    reports = reports.max(pad.counts[b].wrapping_sub(last.counts[b]).min(MAX_TAP_REPORTS));
                }
                for r in 1..reports {
                    let mut mask = 0u16;
                    for b in 0..BUTTONS {
                        let d = pad.counts[b].wrapping_sub(last.counts[b]);
                        let c = if d <= MAX_TAP_REPORTS { last.counts[b].wrapping_add(d.min(r)) } else { pad.counts[b] };
                        mask |= ((c & 1) as u16) << b;
                    }
                    let v = self.values_for(mask, &last.axes);
                    if v != self.values {
                        let seq = next_seq();
                        changed |= self.queue_report(&v, time, seq);
                    }
                }
            }
            let v = self.values_for(pad.pressed(), &pad.axes);
            if v != self.values {
                let seq = next_seq();
                changed |= self.queue_report(&v, time, seq);
            }
        }
        self.last = Some(*pad);
        changed
    }

    /// The values GetDeviceState shows for `pad`: the current state, plus any button that was
    /// pressed and released again since the previous GetDeviceState (shown pressed this once, as
    /// the XInput DLL does), so a game polling once a frame sees short taps.
    pub fn state_values(&mut self, pad: &Pad, overlay: bool) -> Vec<i32> {
        let seen = self.seen_state.unwrap_or(pad.counts);
        self.seen_state = Some(pad.counts);
        if overlay {
            return self.reset_values();
        }
        self.values_for(pad.pressed() | pad.missed_taps(&seen), &pad.axes)
    }

    /// Start over from `pad` without events (after a switch from Wine's path, whose events the
    /// game already had): the values become the pad's, nothing is queued.
    pub fn resync(&mut self, pad: &Pad, overlay: bool) {
        self.values = if overlay { self.reset_values() } else { self.values_for(pad.pressed(), &pad.axes) };
        self.last = Some(*pad);
        self.seen_state = Some(pad.counts);
        self.queue.clear();
    }

    /// SetDataFormat succeeded: Wine resets every object's app data to -1.
    pub fn set_user_format(&mut self, user: UserFormat) {
        for o in self.objs.iter_mut() {
            o.app_data = usize::MAX;
        }
        self.user = Some(user);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::format::{init_user_format, AppObj};
    use crate::hid::*;
    use crate::slot::*;
    use alloc::vec;

    fn props(bits: u32, lmin: i32, lmax: i32, rmax: i32) -> ObjProps {
        ObjProps { bit_size: bits, logical_min: lmin, logical_max: lmax, range_min: 0, range_max: rmax, deadzone: 0, saturation: 10000 }
    }

    pub fn gamepad_engine() -> Engine {
        let mut objs = Vec::new();
        let ax = [(U_X, 0u32, GUID_XAXIS), (U_Y, 1, GUID_YAXIS), (U_RX, 3, GUID_RXAXIS), (U_RY, 4, GUID_RYAXIS), (U_Z, 2, GUID_ZAXIS), (U_RZ, 5, GUID_RZAXIS)];
        for (k, (u, inst, g)) in ax.iter().enumerate() {
            let (b, lo, hi) = Layout::Gamepad.logical(PAGE_GENERIC, *u).unwrap();
            objs.push(EngObj {
                dev: DevObj { ty: DIDFT_ABSAXIS | (inst << 8), ofs: 4 * k as u32, guid: *g },
                page: PAGE_GENERIC,
                usage: *u,
                source: Source::Axis(*u),
                props: props(b, lo, hi, 65535),
                app_data: usize::MAX,
            });
        }
        objs.push(EngObj { dev: DevObj { ty: DIDFT_POV, ofs: 24, guid: GUID_POV }, page: PAGE_GENERIC, usage: U_HAT, source: Source::Pov, props: props(4, 1, 8, 31500), app_data: usize::MAX });
        for b in 0..14u32 {
            objs.push(EngObj {
                dev: DevObj { ty: DIDFT_PSHBUTTON | (b << 8), ofs: 28 + b, guid: GUID_BUTTON },
                page: PAGE_BUTTON,
                usage: b as u16 + 1,
                source: Source::Button(b as u16 + 1),
                props: props(1, 0, 1, 0),
                app_data: usize::MAX,
            });
        }
        Engine::new(Layout::Gamepad, objs, 0x0800, true)
    }

    fn whole_format(e: &mut Engine) {
        let app: Vec<AppObj> = e.dev.iter().map(|d| AppObj { guid: Some(d.guid), ofs: d.ofs, ty: d.ty }).collect();
        let u = init_user_format(&e.dev, DIDF_ABSAXIS, 44, &app, 0x0800).unwrap();
        e.set_user_format(u);
        e.queue.set_buffer_size(64);
    }

    #[test]
    fn classify_recognises_the_three_layouts() {
        let mk = |axes: &[u16], buttons: u16| {
            let mut v = Vec::new();
            for a in axes {
                v.push((DIDFT_ABSAXIS, 0, GUID_UNKNOWN, PAGE_GENERIC, *a));
            }
            v.push((DIDFT_POV, 0, GUID_POV, PAGE_GENERIC, U_HAT));
            for b in 1..=buttons {
                v.push((DIDFT_PSHBUTTON, 0, GUID_BUTTON, PAGE_BUTTON, b));
            }
            v
        };
        assert_eq!(classify(&mk(Layout::Gamepad.axes(), 14)).unwrap().0, Layout::Gamepad);
        assert_eq!(classify(&mk(Layout::Joystick.axes(), 11)).unwrap().0, Layout::Joystick);
        assert_eq!(classify(&mk(Layout::XInput.axes(), 10)).unwrap().0, Layout::XInput);
        assert_eq!(classify(&mk(Layout::Gamepad.axes(), 12)), Err(LayoutError::ButtonCount(12)));
        assert_eq!(classify(&mk(&[U_X, U_Y], 14)), Err(LayoutError::AxisCount(2)));
        let mut odd = mk(Layout::XInput.axes(), 10);
        odd[4].4 = U_RZ;
        assert_eq!(classify(&odd), Err(LayoutError::UnknownAxis(U_RZ)));
    }

    #[test]
    fn neutral_pad_reads_like_wine() {
        let e = gamepad_engine();
        let v = e.values_for(0, &[0; AXES]);
        assert_eq!(v[0], 32768, "X centre (logical 0)");
        assert_eq!(v[1], 32767, "Y centre: logical -1 after the negation");
        assert_eq!(v[4], 0, "trigger released");
        assert_eq!(v[6], -1, "POV centred");
        assert!(v[7..].iter().all(|b| *b == 0));
    }

    #[test]
    fn events_follow_wine_order_and_taps_are_not_merged() {
        let mut e = gamepad_engine();
        whole_format(&mut e);
        let mut seq = 0u32;
        let mut next = || {
            seq += 1;
            seq
        };
        let mut p = Pad::NEUTRAL;
        p.connected = true;
        e.sample(&p, false, 100, &mut next);
        let first = e.queue.pending();
        assert!(first >= 2, "the first sample reports the axes that left Wine's initial centre");
        let mut c = INFINITE_ALL;
        e.queue.get(24, None, &mut c, 0, 0x0800);
        // A tapped twice (4 edges) and the left stick moved, all between two samples
        p.counts[B_A] = 4;
        p.axes[A_LX] = 32767;
        e.sample(&p, false, 200, &mut next);
        let sz = core::mem::size_of::<ObjData>();
        let mut buf = vec![0u8; 16 * sz];
        let mut count = INFINITE_ALL;
        e.queue.get(sz as u32, Some(&mut buf), &mut count, 0, 0x0800);
        let evs: Vec<ObjData> = (0..count as usize).map(|i| unsafe { core::ptr::read_unaligned(buf.as_ptr().add(i * sz) as *const ObjData) }).collect();
        let a: Vec<(u32, u32)> = evs.iter().map(|e| (e.ofs, e.data)).collect();
        assert_eq!(a, vec![(28, 0x80), (28, 0), (28, 0x80), (0, 65535), (28, 0)], "press, release, press, then the stick and the last release");
        assert!(evs.windows(2).all(|w| w[0].seq <= w[1].seq));
    }

    const INFINITE_ALL: u32 = 0xffff_ffff;

    #[test]
    fn state_shows_a_missed_tap_once() {
        let mut e = gamepad_engine();
        let mut p = Pad::NEUTRAL;
        assert_eq!(e.state_values(&p, false)[7], 0);
        p.counts[B_A] = 2;
        assert_eq!(e.state_values(&p, false)[7], 0x80, "pressed and released since the last read");
        assert_eq!(e.state_values(&p, false)[7], 0, "only once");
    }

    #[test]
    fn overlay_resets_like_wine() {
        let mut e = gamepad_engine();
        let v = e.reset_values();
        assert_eq!(v[0], 32767, "range_max / 2");
        assert_eq!(v[4], 0, "gamepad trigger: range_min");
        assert_eq!(v[6], -1);
        e.is_gamepad = false;
        assert_eq!(e.reset_values()[4], 32767);
    }
}
