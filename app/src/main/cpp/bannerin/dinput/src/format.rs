//! Data formats: how the game's DIDATAFORMAT maps onto the device's objects, and how a state is
//! copied into the game's buffer. Ported from proton-wine dlls/dinput/device.c
//! (match_device_object, dinput_device_init_user_format, dinput_device_GetDeviceState,
//! dinput_device_object_index_from_id, the data format SetActionMap builds; copyright 1998 Marcus
//! Meissner, 1998-1999 Lionel Ulmer and the Wine authors, LGPL-2.1-or-later), so that the game
//! sees the same bytes at the same offsets as from Wine's own DirectInput.
//!
//! The device objects here are the data objects Wine's EnumObjects lists (axes, POVs, buttons) in
//! Wine's device-format order. Wine's device format also holds entries for the PID page's input
//! values; they have type 0 there, never match and are never copied, so leaving them out changes
//! nothing below.

use alloc::vec::Vec;

use crate::guid::*;

/// One device object (Wine's device-format entry for it).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct DevObj {
    pub ty: u32,
    pub ofs: u32,
    /// object_instance_guid(guidType)
    pub guid: Guid,
}

/// One object of the game's DIDATAFORMAT (pguid read through, NULL = None).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct AppObj {
    pub guid: Option<Guid>,
    pub ofs: u32,
    pub ty: u32,
}

/// One entry of Wine's user format: index i < device count belongs to device object i (type 0 =
/// not in the game's format), entries after it are the game's optional objects that matched none.
#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub struct UserObj {
    pub ty: u32,
    pub ofs: u32,
}

#[derive(Clone, PartialEq, Eq, Debug)]
pub struct UserFormat {
    pub objs: Vec<UserObj>,
    pub dev_count: usize,
    pub flags: u32,
    pub data_size: u32,
}

/// The device format's data size (Wine's enum_objects_count: the end of the last data object).
pub fn device_data_size(dev: &[DevObj]) -> u32 {
    dev.iter().map(|o| o.ofs + 4).max().unwrap_or(0)
}

fn match_device_object(dev: &[DevObj], user: &mut [UserObj], m: &AppObj, version: u32, identical: &mut bool) -> bool {
    let mut instance = didft_getinstance(m.ty);
    if version < 0x0700 && instance == 0xff {
        instance = 0xffff;
    }
    for (i, d) in dev.iter().enumerate() {
        let u = &mut user[i];
        if u.ty & DIDFT_OPTIONAL == 0 {
            continue; // already matched
        }
        if let Some(g) = m.guid {
            if d.guid != g {
                continue;
            }
        }
        if instance != didft_getinstance(DIDFT_ANYINSTANCE) && instance != didft_getinstance(d.ty) {
            continue;
        }
        if didft_gettype(m.ty) & didft_gettype(d.ty) == 0 {
            continue;
        }
        *u = UserObj { ty: d.ty, ofs: d.ofs };
        if u.ofs != m.ofs {
            *identical = false;
        }
        u.ofs = m.ofs;
        return true;
    }
    false
}

pub const DIDFT_ANYINSTANCE: u32 = 0x00FF_FF00;

/// Wine's dinput_device_init_user_format. None = DIERR_INVALIDPARAM (a required object the device
/// does not have).
pub fn init_user_format(dev: &[DevObj], flags: u32, data_size: u32, app: &[AppObj], version: u32) -> Option<UserFormat> {
    let n = dev.len();
    let mut objs = Vec::with_capacity(n + app.len());
    objs.resize(n + app.len(), UserObj { ty: DIDFT_OPTIONAL, ofs: 0 });
    let mut identical = true;
    for (i, m) in app.iter().enumerate() {
        if !match_device_object(dev, &mut objs, m, version, &mut identical) {
            if m.ty & DIDFT_OPTIONAL == 0 {
                return None;
            }
            objs[n + i] = UserObj { ty: m.ty, ofs: m.ofs };
            identical = false;
        }
    }
    for o in objs.iter_mut() {
        o.ty &= !DIDFT_OPTIONAL;
    }
    if identical && device_data_size(dev) <= data_size {
        objs.truncate(n);
        for (u, d) in objs.iter_mut().zip(dev.iter()) {
            *u = UserObj { ty: d.ty, ofs: d.ofs };
        }
    }
    Some(UserFormat { objs, dev_count: n, flags, data_size })
}

/// Wine's dinput_device_object_index_from_id: the last device object whose type matches `id`'s
/// low 24 bits.
pub fn object_index_from_id(dev: &[DevObj], id: u32) -> Option<usize> {
    dev.iter().rposition(|o| o.ty != 0 && (o.ty & 0x00ff_ffff) == (id & 0x00ff_ffff))
}

/// One action of a DIACTIONFORMAT (the fields SetActionMap reads).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Action {
    pub flags: u32,
    pub guid_instance: Guid,
    pub obj_id: u32,
}

/// The data format Wine's SetActionMap hands to SetDataFormat: one 4-byte slot per action in
/// order, an object for each action mapped to this device (`device_guid` = the GUID the device was
/// created with), DIDF_RELAXIS.
pub fn action_map_format(dev: &[DevObj], actions: &[Action], device_guid: &Guid) -> Vec<AppObj> {
    let mut out = Vec::new();
    let mut offset = 0u32;
    for a in actions {
        let this = offset;
        offset += 4;
        if a.flags & DIA_APPNOMAP != 0 {
            continue;
        }
        if a.guid_instance != *device_guid {
            continue;
        }
        let Some(i) = object_index_from_id(dev, a.obj_id) else { continue };
        out.push(AppObj { guid: Some(dev[i].guid), ofs: this, ty: dev[i].ty });
    }
    out
}

fn put_u32(buf: &mut [u8], ofs: u32, v: u32) {
    let o = ofs as usize;
    if let Some(dst) = buf.get_mut(o..o + 4) {
        dst.copy_from_slice(&v.to_le_bytes());
    }
}

/// Wine's dinput_device_GetDeviceState copy, from per-object values (`values[i]` for device
/// object i: the LONG of an axis or POV, the BYTE of a button). `buf` is the game's buffer of
/// exactly the format's data size; writes past it (only a malformed format can ask for them)
/// are skipped.
pub fn copy_state(user: &UserFormat, values: &[i32], buf: &mut [u8]) {
    buf.fill(0);
    let n = user.dev_count.min(values.len());
    for i in (0..n).rev() {
        let u = user.objs[i];
        if u.ty & DIDFT_BUTTON != 0 {
            if let Some(b) = buf.get_mut(u.ofs as usize) {
                *b = values[i] as u8;
            }
        }
    }
    // reset optional POVs to their default
    for i in (user.dev_count..user.objs.len()).rev() {
        let u = user.objs[i];
        if u.ty & DIDFT_POV != 0 {
            put_u32(buf, u.ofs, 0xffff_ffff);
        }
    }
    for i in (0..n).rev() {
        let u = user.objs[i];
        if u.ty & (DIDFT_POV | DIDFT_AXIS) != 0 {
            put_u32(buf, u.ofs, values[i] as u32);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;

    /// The mapped gamepad as Wine's DirectInput lists it: X Y RX RY Z RZ, the POV, 14 buttons.
    fn gamepad() -> Vec<DevObj> {
        let ax = |inst: u32, ofs: u32, g: Guid| DevObj { ty: DIDFT_ABSAXIS | (inst << 8), ofs, guid: g };
        let mut v = vec![
            ax(0, 0, GUID_XAXIS),
            ax(1, 4, GUID_YAXIS),
            ax(3, 8, GUID_RXAXIS),
            ax(4, 12, GUID_RYAXIS),
            ax(2, 16, GUID_ZAXIS),
            ax(5, 20, GUID_RZAXIS),
            DevObj { ty: DIDFT_POV, ofs: 24, guid: GUID_POV },
        ];
        for b in 0..14 {
            v.push(DevObj { ty: DIDFT_PSHBUTTON | (b << 8), ofs: 40 + b, guid: GUID_BUTTON });
        }
        v
    }

    /// c_dfDIJoystick: lX lY lZ lRx lRy lRz rglSlider[2] rgdwPOV[4] rgbButtons[32], 80 bytes.
    fn df_joystick() -> Vec<AppObj> {
        let any = DIDFT_ANYINSTANCE | DIDFT_OPTIONAL;
        let mut v = vec![
            AppObj { guid: Some(GUID_XAXIS), ofs: 0, ty: DIDFT_AXIS | any },
            AppObj { guid: Some(GUID_YAXIS), ofs: 4, ty: DIDFT_AXIS | any },
            AppObj { guid: Some(GUID_ZAXIS), ofs: 8, ty: DIDFT_AXIS | any },
            AppObj { guid: Some(GUID_RXAXIS), ofs: 12, ty: DIDFT_AXIS | any },
            AppObj { guid: Some(GUID_RYAXIS), ofs: 16, ty: DIDFT_AXIS | any },
            AppObj { guid: Some(GUID_RZAXIS), ofs: 20, ty: DIDFT_AXIS | any },
            AppObj { guid: Some(GUID_SLIDER), ofs: 24, ty: DIDFT_AXIS | any },
            AppObj { guid: Some(GUID_SLIDER), ofs: 28, ty: DIDFT_AXIS | any },
        ];
        for p in 0..4 {
            v.push(AppObj { guid: Some(GUID_POV), ofs: 32 + 4 * p, ty: DIDFT_POV | any });
        }
        for b in 0..32 {
            v.push(AppObj { guid: None, ofs: 48 + b, ty: DIDFT_BUTTON | any });
        }
        v
    }

    #[test]
    fn joystick_format_maps_by_guid_and_defaults_missing_povs() {
        let dev = gamepad();
        let u = init_user_format(&dev, DIDF_ABSAXIS, 80, &df_joystick(), 0x0800).unwrap();
        assert_eq!(u.objs[4], UserObj { ty: DIDFT_ABSAXIS | (2 << 8), ofs: 8 }, "Z axis -> lZ");
        assert_eq!(u.objs[2].ofs, 12, "RX -> lRx");
        assert_eq!(u.objs[6].ofs, 32, "the POV -> rgdwPOV[0]");
        assert_eq!(u.objs[7].ofs, 48, "button 0 -> rgbButtons[0]");
        let mut values = vec![0i32; dev.len()];
        values[0] = 100;
        values[4] = 7;
        values[6] = 9000;
        values[7] = 0x80;
        let mut buf = vec![0xAAu8; 80];
        copy_state(&u, &values, &mut buf);
        assert_eq!(&buf[0..4], &100u32.to_le_bytes());
        assert_eq!(&buf[8..12], &7u32.to_le_bytes());
        assert_eq!(&buf[32..36], &9000u32.to_le_bytes());
        assert_eq!(&buf[36..40], &[0xff; 4], "unmatched optional POVs read as centred");
        assert_eq!(buf[48], 0x80);
        assert_eq!(&buf[24..32], &[0; 8], "sliders the device lacks stay zero");
    }

    #[test]
    fn required_missing_object_fails_and_typeless_match_takes_device_order() {
        let dev = gamepad();
        let req = [AppObj { guid: Some(GUID_SLIDER), ofs: 0, ty: DIDFT_AXIS | DIDFT_ANYINSTANCE }];
        assert!(init_user_format(&dev, 0, 4, &req, 0x0800).is_none());
        // no GUID, any axis: the first axis in device order (X), then Y, then RX (not Z)
        let anyaxis = |ofs| AppObj { guid: None, ofs, ty: DIDFT_AXIS | DIDFT_ANYINSTANCE };
        let u = init_user_format(&dev, 0, 12, &[anyaxis(0), anyaxis(4), anyaxis(8)], 0x0800).unwrap();
        assert_eq!((u.objs[0].ofs, u.objs[1].ofs, u.objs[2].ofs), (0, 4, 8));
        assert_eq!(u.objs[4].ty, 0, "Z stays unmapped");
    }

    #[test]
    fn identical_format_takes_the_whole_device_format() {
        let dev = gamepad();
        // the game asks for X only, at the device's own offset, with room for everything
        let app = [AppObj { guid: Some(GUID_XAXIS), ofs: 0, ty: DIDFT_AXIS | DIDFT_ANYINSTANCE }];
        let u = init_user_format(&dev, 0, 64, &app, 0x0800).unwrap();
        assert_eq!(u.objs.len(), dev.len());
        assert_eq!(u.objs[1], UserObj { ty: dev[1].ty, ofs: 4 }, "unasked objects come along, as in Wine");
        let small = init_user_format(&dev, 0, 8, &app, 0x0800).unwrap();
        assert_eq!(small.objs[1].ty, 0, "a smaller buffer keeps only the asked object");
    }

    #[test]
    fn old_versions_treat_instance_ff_as_any() {
        let dev = gamepad();
        let app = [AppObj { guid: Some(GUID_ZAXIS), ofs: 0, ty: DIDFT_AXIS | (0xff << 8) }];
        assert!(init_user_format(&dev, 0, 4, &app, 0x0500).is_some());
        assert!(init_user_format(&dev, 0, 4, &app, 0x0800).is_none());
    }

    #[test]
    fn action_map_format_slots_per_action() {
        let dev = gamepad();
        let me = Guid { d1: 7, ..Guid::default() };
        let other = Guid { d1: 8, ..Guid::default() };
        let acts = [
            Action { flags: 0, guid_instance: me, obj_id: dev[7].ty },
            Action { flags: 0, guid_instance: other, obj_id: dev[0].ty },
            Action { flags: DIA_APPNOMAP, guid_instance: me, obj_id: dev[1].ty },
            Action { flags: 0, guid_instance: me, obj_id: dev[0].ty },
        ];
        let f = action_map_format(&dev, &acts, &me);
        assert_eq!(f.len(), 2);
        assert_eq!((f[0].ofs, f[0].ty), (0, dev[7].ty));
        assert_eq!((f[1].ofs, f[1].ty), (12, dev[0].ty));
    }
}
