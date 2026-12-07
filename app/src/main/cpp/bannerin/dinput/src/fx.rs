//! Direct DirectInput force feedback, model half (no Windows calls; host-tested): what Wine's
//! DirectInput answers for a pad with a PID force-feedback collection (proton-wine 11.14.1
//! dlls/dinput/joystick_hid.c, device.c), and how each effect becomes one bannerin-core `FfEffect`
//! for the app's own effect engine, the mixer Wine's path feeds through the evdev layer.
//!
//! Why: with a mapped controller identity Wine's DirectInput opens winexinput's &IG_ device, which
//! has no PID collection, so DirectInput games get no force feedback at all on BANNERIN pads. The
//! device wrapper (win/device.rs) answers the force-feedback half of the API itself, from here.
//!
//! * Capabilities and effect information: the values joystick_hid.c derives from the PID collection
//!   winebus builds (winebus.sys/hid.c hid_device_add_physical) for the SDL haptic device the evdev
//!   layer offers: ten effect types (no square, no custom), two axes (X, Y), start delay, envelope,
//!   saturation and dead band. See CAPS_FLAGS, info(). One addition: GUID_Square, which Wine's list
//!   lacks only because SDL has no SDL_HAPTIC_SQUARE (winebus bus_sdl.c); the effect engine plays
//!   FF_SQUARE, so this device offers eleven types.
//! * Parameters, validation and return codes: Wine's SetParameters / GetParameters / Download / Start
//!   / Stop / GetEffectStatus / Unload checks in Wine's order.
//! * Values: the arithmetic of the Wine -> winebus -> SDL 2.32.6 -> evdev chain (pct, ls, lu, phase,
//!   per-effect gain on magnitudes and levels but not on offsets and envelopes, direction_word), so
//!   an effect feels the same as on Wine's path where that path works (Classic DirectInput pads).
//!
//! Deliberate differences from Wine's chain (the correct DirectInput behaviour instead):
//! * Unload (and the last Release of an effect) erases the effect from the engine; Wine only stops
//!   it, the slot stays taken and a later effect inherits it.
//! * Removing the envelope (DIEP_ENVELOPE with lpEnvelope NULL) reaches the engine.
//! * Start's count is the whole DWORD: INFINITE plays until stopped, 256 plays 256 times (Wine keeps
//!   the low 8 bits: 256 stops, 255 is endless).
//! * A Download uploads the effect once, with all of its final values (Wine's chain sends up to three
//!   reports, each re-uploading a half-updated effect).
//! * GetEffectStatus and GetForceFeedbackState report what the engine plays (an effect whose runs
//!   ended reads stopped; Wine reports a slot "playing" from its first state report forever).
//! * DISFFC_STOPALL ends the effects' playing state; PAUSE / CONTINUE silence and restore the motors
//!   (Wine's chain does nothing; while paused the effects' clocks keep running); SETACTUATORSON
//!   restores the DIPROP_FFGAIN gain (Wine's chain sets full gain).
//! * Out of engine slots (16 per pad): Download returns DIERR_DEVICEFULL (Wine's chain fails quietly
//!   and reports DI_OK).
//! * Durations: under 1 ms plays 1 ms (Wine's chain: 0 ms = until stopped); up to 65535 ms as given
//!   (Wine's chain: 65535 ms = INFINITE, longer than 32767 ms cut to 32767, 65536 and more wraps).
//!   Start delays, envelope times and periods up to 65535 ms as given; a period under 1 ms is 1 ms.
//! * A change of effect type through Initialize unloads the effect (Wine keeps the slot, whose type
//!   the device then refuses to change).
//! * A SetParameters that fails half way still counts the axes, direction and type-specific values it
//!   stored as set (Wine marks none of them, after which the axes can never be set again).
//! * Type-specific parameters for a condition with no axes yet: at most two DICONDITIONs (Wine copies
//!   whatever size it is given into a two-entry array).

use alloc::vec::Vec;
use core::mem::{offset_of, size_of};

use bannerin_core::ff::{
    Envelope, FfEffect, ENOSPC, FF_DAMPER, FF_FRICTION, FF_INERTIA, FF_SAW_DOWN, FF_SAW_UP, FF_SINE, FF_SPRING, FF_SQUARE,
    FF_TRIANGLE,
    MAX_EFFECTS,
};

use crate::format::UserFormat;
use crate::guid::*;

// ---- dinput.h ---------------------------------------------------------------------------------

pub const DIEFF_OBJECTIDS: u32 = 0x01;
pub const DIEFF_OBJECTOFFSETS: u32 = 0x02;
pub const DIEFF_CARTESIAN: u32 = 0x10;
pub const DIEFF_POLAR: u32 = 0x20;
pub const DIEFF_SPHERICAL: u32 = 0x40;
const DIEFF_DIRS: u32 = DIEFF_CARTESIAN | DIEFF_POLAR | DIEFF_SPHERICAL;

pub const DIEP_DURATION: u32 = 0x001;
pub const DIEP_SAMPLEPERIOD: u32 = 0x002;
pub const DIEP_GAIN: u32 = 0x004;
pub const DIEP_TRIGGERBUTTON: u32 = 0x008;
pub const DIEP_TRIGGERREPEATINTERVAL: u32 = 0x010;
pub const DIEP_AXES: u32 = 0x020;
pub const DIEP_DIRECTION: u32 = 0x040;
pub const DIEP_ENVELOPE: u32 = 0x080;
pub const DIEP_TYPESPECIFICPARAMS: u32 = 0x100;
pub const DIEP_STARTDELAY: u32 = 0x200;
pub const DIEP_ALLPARAMS_DX5: u32 = 0x1FF;
pub const DIEP_ALLPARAMS: u32 = 0x3FF;
pub const DIEP_START: u32 = 0x2000_0000;
pub const DIEP_NORESTART: u32 = 0x4000_0000;
pub const DIEP_NODOWNLOAD: u32 = 0x8000_0000;

pub const DIES_SOLO: u32 = 0x01;
pub const DIES_NODOWNLOAD: u32 = 0x8000_0000;
pub const DIEGES_PLAYING: u32 = 0x01;

pub const DIEFT_ALL: u32 = 0x00;
pub const DIEFT_CONSTANTFORCE: u32 = 0x01;
pub const DIEFT_RAMPFORCE: u32 = 0x02;
pub const DIEFT_PERIODIC: u32 = 0x03;
pub const DIEFT_CONDITION: u32 = 0x04;
pub const DIEFT_FFATTACK: u32 = 0x0200;
pub const DIEFT_FFFADE: u32 = 0x0400;
pub const DIEFT_SATURATION: u32 = 0x0800;
pub const DIEFT_DEADBAND: u32 = 0x4000;
pub const DIEFT_STARTDELAY: u32 = 0x8000;

pub const DISFFC_RESET: u32 = 0x01;
pub const DISFFC_STOPALL: u32 = 0x02;
pub const DISFFC_PAUSE: u32 = 0x04;
pub const DISFFC_CONTINUE: u32 = 0x08;
pub const DISFFC_SETACTUATORSON: u32 = 0x10;
pub const DISFFC_SETACTUATORSOFF: u32 = 0x20;

pub const DIGFFS_EMPTY: u32 = 0x01;
pub const DIGFFS_STOPPED: u32 = 0x02;
pub const DIGFFS_PAUSED: u32 = 0x04;
pub const DIGFFS_ACTUATORSON: u32 = 0x10;
pub const DIGFFS_ACTUATORSOFF: u32 = 0x20;

pub const DIDC_FORCEFEEDBACK: u32 = 0x0100;
pub const DIDC_FFATTACK: u32 = 0x0200;
pub const DIDC_FFFADE: u32 = 0x0400;
pub const DIDC_SATURATION: u32 = 0x0800;
pub const DIDC_DEADBAND: u32 = 0x4000;
pub const DIDC_STARTDELAY: u32 = 0x8000;

pub const DIPROPAUTOCENTER_ON: u32 = 1;
pub const INFINITE: u32 = 0xFFFF_FFFF;

/// DIEFFECT (DIEFFECT_DX6), laid out for the target's pointer size.
#[repr(C)]
#[allow(non_snake_case)]
pub struct DIEFFECT {
    pub dwSize: u32,
    pub dwFlags: u32,
    pub dwDuration: u32,
    pub dwSamplePeriod: u32,
    pub dwGain: u32,
    pub dwTriggerButton: u32,
    pub dwTriggerRepeatInterval: u32,
    pub cAxes: u32,
    pub rgdwAxes: *mut u32,
    pub rglDirection: *mut i32,
    pub lpEnvelope: *mut DIENVELOPE,
    pub cbTypeSpecificParams: u32,
    pub lpvTypeSpecificParams: *mut u8,
    pub dwStartDelay: u32,
}

/// sizeof(DIEFFECT) and sizeof(DIEFFECT_DX5) (the same without dwStartDelay).
pub const DIEFFECT_SIZE: u32 = size_of::<DIEFFECT>() as u32;
pub const DIEFFECT_DX5_SIZE: u32 = offset_of!(DIEFFECT, dwStartDelay) as u32;

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[allow(non_snake_case)]
pub struct DIENVELOPE {
    pub dwSize: u32,
    pub dwAttackLevel: u32,
    pub dwAttackTime: u32,
    pub dwFadeLevel: u32,
    pub dwFadeTime: u32,
}

pub const DIENVELOPE_SIZE: u32 = 20;
pub const DIPERIODIC_SIZE: u32 = 16;
pub const DICONSTANTFORCE_SIZE: u32 = 4;
pub const DIRAMPFORCE_SIZE: u32 = 8;
pub const DICONDITION_SIZE: u32 = 24;
/// The most type-specific bytes an effect holds: one DICONDITION per axis.
pub const TS_MAX: usize = 2 * DICONDITION_SIZE as usize;

const _: () = {
    assert!(size_of::<DIENVELOPE>() == DIENVELOPE_SIZE as usize);
    #[cfg(target_pointer_width = "64")]
    assert!(DIEFFECT_SIZE == 80 && DIEFFECT_DX5_SIZE == 72);
    #[cfg(target_pointer_width = "32")]
    assert!(DIEFFECT_SIZE == 56 && DIEFFECT_DX5_SIZE == 52);
};

// ---- the device's force-feedback capabilities --------------------------------------------------

/// DIDEVCAPS.dwFlags bits hid_joystick_create_device (joystick_hid.c:2473-2488) adds for the PID
/// collection winebus builds: it has a device control report, a start delay, attack and fade
/// levels and times, positive / negative saturation and a dead band (winebus.sys/hid.c:898-1145).
pub const CAPS_FLAGS: u32 = DIDC_FORCEFEEDBACK | DIDC_STARTDELAY | DIDC_FFATTACK | DIDC_FFFADE | DIDC_SATURATION | DIDC_DEADBAND;
/// DIDEVCAPS fields set with them (joystick_hid.c:2489-2492).
pub const CAPS_FF_SAMPLE_PERIOD: u32 = 1_000_000;
pub const CAPS_FF_MIN_TIME_RESOLUTION: u32 = 1_000_000;
pub const CAPS_HARDWARE_REVISION: u32 = 1;
pub const CAPS_FF_DRIVER_VERSION: u32 = 1;
/// PID axes: SDL_HapticNumAxes of the evdev layer's device is 2 (SDL_syshaptic.c:395), winebus
/// enables X and Y; an effect can have at most this many.
pub const MAX_AXES: usize = 2;

/// An effect type the device has.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Kind {
    Constant,
    Ramp,
    Square,
    Sine,
    Triangle,
    SawUp,
    SawDown,
    Spring,
    Damper,
    Inertia,
    Friction,
}

/// What an effect GUID is to this device.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Lookup {
    Kind(Kind),
    /// GUID_CustomForce: Wine knows it, the device has no such type.
    NotOnDevice,
    Unknown,
}

pub fn lookup(g: &Guid) -> Lookup {
    for k in Kind::ALL {
        if *g == k.guid() {
            return Lookup::Kind(k);
        }
    }
    if *g == GUID_CUSTOMFORCE {
        Lookup::NotOnDevice
    } else {
        Lookup::Unknown
    }
}

/// The static and dynamic parameters joystick_hid.c hid_joystick_get_effect_info gives every type
/// (joystick_hid.c:1283-1289): type-specific, axes, duration, gain, sample period, start delay,
/// direction.
const PARAMS_BASE: u32 =
    DIEP_TYPESPECIFICPARAMS | DIEP_AXES | DIEP_DURATION | DIEP_GAIN | DIEP_SAMPLEPERIOD | DIEP_STARTDELAY | DIEP_DIRECTION;
/// Periodic, constant and ramp effects add the envelope, trigger button and trigger repeat interval
/// (joystick_hid.c:1316-1327).
const PARAMS_ENVELOPED: u32 = PARAMS_BASE | DIEP_ENVELOPE | DIEP_TRIGGERBUTTON | DIEP_TRIGGERREPEATINTERVAL;
/// What Wine leaves in dwDynamicParams before it fails GetEffectInfo for a type the device lacks
/// (custom: joystick_hid.c:1283-1307).
pub const NOT_ON_DEVICE_PARAMS: u32 = PARAMS_BASE;

/// DIEFFECTINFO values (dwEffType; dwStaticParams = dwDynamicParams = `params`).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Info {
    pub eff_type: u32,
    pub params: u32,
}

impl Kind {
    /// The order of Wine's EnumEffects (device.c:1606-1675).
    pub const ALL: [Kind; 11] = [
        Kind::Constant,
        Kind::Ramp,
        Kind::Square,
        Kind::Sine,
        Kind::Triangle,
        Kind::SawUp,
        Kind::SawDown,
        Kind::Spring,
        Kind::Damper,
        Kind::Inertia,
        Kind::Friction,
    ];

    pub fn guid(self) -> Guid {
        match self {
            Kind::Constant => GUID_CONSTANTFORCE,
            Kind::Ramp => GUID_RAMPFORCE,
            Kind::Square => GUID_SQUARE,
            Kind::Sine => GUID_SINE,
            Kind::Triangle => GUID_TRIANGLE,
            Kind::SawUp => GUID_SAWTOOTHUP,
            Kind::SawDown => GUID_SAWTOOTHDOWN,
            Kind::Spring => GUID_SPRING,
            Kind::Damper => GUID_DAMPER,
            Kind::Inertia => GUID_INERTIA,
            Kind::Friction => GUID_FRICTION,
        }
    }

    /// DIEFFECTINFO.tszName (joystick_hid.c effect_guid_to_string).
    pub fn name(self) -> &'static str {
        match self {
            Kind::Constant => "GUID_ConstantForce",
            Kind::Ramp => "GUID_RampForce",
            Kind::Square => "GUID_Square",
            Kind::Sine => "GUID_Sine",
            Kind::Triangle => "GUID_Triangle",
            Kind::SawUp => "GUID_SawtoothUp",
            Kind::SawDown => "GUID_SawtoothDown",
            Kind::Spring => "GUID_Spring",
            Kind::Damper => "GUID_Damper",
            Kind::Inertia => "GUID_Inertia",
            Kind::Friction => "GUID_Friction",
        }
    }

    pub fn base_type(self) -> u32 {
        match self {
            Kind::Constant => DIEFT_CONSTANTFORCE,
            Kind::Ramp => DIEFT_RAMPFORCE,
            Kind::Square | Kind::Sine | Kind::Triangle | Kind::SawUp | Kind::SawDown => DIEFT_PERIODIC,
            _ => DIEFT_CONDITION,
        }
    }

    pub fn is_periodic(self) -> bool {
        self.base_type() == DIEFT_PERIODIC
    }

    pub fn is_condition(self) -> bool {
        self.base_type() == DIEFT_CONDITION
    }

    /// The type-specific size SetParameters accepts (joystick_hid.c:2984-3010; conditions with no
    /// axes yet: at most two, where Wine takes any size).
    pub fn ts_size_ok(self, cb: u32, c_axes: u32) -> bool {
        match self.base_type() {
            DIEFT_CONSTANTFORCE => cb == DICONSTANTFORCE_SIZE,
            DIEFT_RAMPFORCE => cb == DIRAMPFORCE_SIZE,
            DIEFT_PERIODIC => cb == DIPERIODIC_SIZE,
            _ => {
                if c_axes == 0 {
                    cb as usize <= TS_MAX
                } else {
                    cb == DICONDITION_SIZE || cb == c_axes * DICONDITION_SIZE
                }
            }
        }
    }
}

/// hid_joystick_get_effect_info for the PID collection winebus builds (joystick_hid.c:1234-1355):
/// every type has a start delay; periodic, constant and ramp effects have attack and fade (the
/// envelope report), conditions saturation and a dead band.
pub fn info(k: Kind) -> Info {
    let t = k.base_type() | DIEFT_STARTDELAY;
    if k.is_condition() {
        Info { eff_type: t | DIEFT_SATURATION | DIEFT_DEADBAND, params: PARAMS_BASE }
    } else {
        Info { eff_type: t | DIEFT_FFATTACK | DIEFT_FFFADE, params: PARAMS_ENVELOPED }
    }
}

/// EnumEffects' type filter (DIEFT_GETTYPE of its argument) against an effect type.
pub fn enum_matches(filter: u32, k: Kind) -> bool {
    let f = filter & 0xff;
    f == DIEFT_ALL || f == k.base_type()
}

pub fn valid_command(cmd: u32) -> bool {
    matches!(cmd, DISFFC_RESET | DISFFC_STOPALL | DISFFC_PAUSE | DISFFC_CONTINUE | DISFFC_SETACTUATORSON | DISFFC_SETACTUATORSOFF)
}

// ---- the values: Wine -> winebus -> SDL -> evdev (spec section A) -----------------------------

/// Wine reads DWORD levels and times as LONG.
fn l(x: u32) -> i32 {
    x as i32
}

/// P: a gain (0..10000) as winebus' percentage (joystick_hid.c:2201-2206 / 1178).
pub fn pct(g: u32) -> i32 {
    l(g).clamp(0, 10000) * 100 / 10000
}

/// Ls: a signed level (-10000..10000) as its 16-bit PID value (joystick_hid.c scale_to_logical_value
/// over -10000..10000 -> -32768..32767): 10000 -> 32767, 0 -> -1, -10000 -> -32768.
pub fn ls(v: i32) -> i32 {
    -32768 + ((v.clamp(-10000, 10000) + 10000) * 65535) / 20000
}

/// Lu: an unsigned level (0..10000) as 0..32767.
pub fn lu(v: u32) -> i32 {
    l(v).clamp(0, 10000) * 32767 / 10000
}

/// dwPhase (centidegrees, clamped to 35900 like Wine) as SDL's / evdev's 0..0xFFFF phase.
pub fn phase(p: u32) -> u16 {
    (l(p).clamp(0, 35900) as u32 * 65536 / 36000) as u16
}

/// Wine's T: microseconds as the 16-bit millisecond PID field (INFINITE -> 0xFFFF, otherwise the low
/// 16 bits of LONG / 1000). Kept for reference and tests; the engine gets length_ms and friends.
pub fn t16(us: u32) -> u16 {
    if us == INFINITE {
        0xFFFF
    } else {
        (l(us) / 1000) as u16
    }
}

/// SDL's clamp of a length to 32767 ms.
pub fn c(t: u16) -> u16 {
    t.min(32767)
}

/// replay_length for dwDuration: INFINITE plays until stopped (0), a ramp's INFINITE is 32767 ms (the
/// chain's value: a ramp needs an end), otherwise the whole milliseconds, at least 1, at most 65535.
pub fn length_ms(us: u32, ramp: bool) -> u16 {
    if us == INFINITE {
        return if ramp { 32767 } else { 0 };
    }
    (us / 1000).clamp(1, 65535) as u16
}

/// replay_delay for dwStartDelay (INFINITE: the chain's 32767 ms).
pub fn delay_ms(us: u32) -> u16 {
    if us == INFINITE {
        32767
    } else {
        (us / 1000).min(65535) as u16
    }
}

/// A periodic effect's period (0 stays 0: the engine plays offset + magnitude).
pub fn period_ms(us: u32) -> u16 {
    if us == INFINITE {
        32767
    } else if us == 0 {
        0
    } else {
        (us / 1000).clamp(1, 65535) as u16
    }
}

/// An envelope's attack / fade time.
pub fn env_ms(us: u32) -> u16 {
    delay_ms(us)
}

/// Start's dwIterations as the engine's count: INFINITE (and anything past i32::MAX) plays until
/// stopped, 0 stops.
pub fn engine_count(n: u32) -> i32 {
    n.min(i32::MAX as u32) as i32
}

/// The engine gain for DIPROP_FFGAIN `gain` (0..10000): FF_GAIN = 65535 * pct / 100 (SDL_haptic.c
/// SDL_HapticSetGain, SDL_syshaptic.c:1058); 0 while the actuators are off or the device is paused.
pub fn engine_gain(gain: u32, actuators: bool, paused: bool) -> u16 {
    if !actuators || paused {
        return 0;
    }
    let pct = gain.min(10000) * 100 / 10000;
    (65535 * pct / 100) as u16
}

// ---- directions -------------------------------------------------------------------------------

/// The first spherical direction Wine's convert_directions_to_spherical (joystick_hid.c:2676-2712)
/// makes of an effect's stored directions (`dir_flags` = its one coordinate flag); None when Wine
/// converts nothing (no or several coordinate flags).
pub fn spherical0(dir_flags: u32, c_axes: u32, dirs: &[i32; MAX_AXES]) -> Option<i32> {
    to_spherical(dir_flags, c_axes, dirs).map(|(_, s)| s[0])
}

/// ff_effect.direction as the chain computes it (spec A): the PID direction R = (spherical0 + 9000)
/// % 36000 clamped to 35900, written only if X or Y is one of the effect's axes (joystick_hid.c:
/// 3434-3446; else 0), then winebus / SDL: R * 32768 / 18000, a ramp skips winebus' -90 degrees
/// (bus_sdl.c:663-668, 748; SDL_syshaptic.c:663). Unused by the engine (its mixer has no direction).
pub fn direction_word(kind: Kind, p: &Params) -> u16 {
    let n = (p.c_axes as usize).min(MAX_AXES);
    let xy = p.axes[..n].iter().any(|a| *a == 0x0001_0030 || *a == 0x0001_0031);
    let r = match spherical0(p.dir_flags, p.c_axes, &p.dirs) {
        Some(s) if xy && n > 0 => ((s as u32 + 9000) % 36000).min(35900),
        _ => 0,
    };
    let v = if kind == Kind::Ramp { (r + 9000) % 36000 } else { r };
    (v * 32768 / 18000) as u16
}

fn norm36000(v: i32) -> i32 {
    let r = v % 36000;
    if r < 0 {
        r + 36000
    } else {
        r
    }
}

/// convert_directions_to_spherical for up to two axes: (cAxes, directions).
fn to_spherical(flags: u32, c_axes: u32, dirs: &[i32; MAX_AXES]) -> Option<(u32, [i32; MAX_AXES])> {
    let n = (c_axes as usize).min(MAX_AXES);
    let mut out = [0i32; MAX_AXES];
    match flags & DIEFF_DIRS {
        DIEFF_CARTESIAN => {
            for i in 1..n {
                let t = trig::atan2(dirs[i] as f64, dirs[0] as f64);
                let mut a = (t * 18000.0 / trig::PI) as i32;
                if a < 0 {
                    a += 36000;
                }
                out[i - 1] = a;
            }
            if n > 0 {
                out[n - 1] = 0;
            }
        }
        DIEFF_POLAR => {
            out[0] = (dirs[0] % 36000) - 9000;
            if out[0] < 0 {
                out[0] += 36000;
            }
        }
        DIEFF_SPHERICAL => {
            let last = n.saturating_sub(1);
            for i in 0..last {
                out[i] = norm36000(dirs[i]);
            }
            out[last] = 0;
        }
        _ => return None,
    }
    Some((c_axes, out))
}

/// convert_directions_from_spherical for up to two axes.
fn from_spherical(c_axes: u32, sph: &[i32; MAX_AXES], out_flags: u32) -> Option<(u32, [i32; MAX_AXES])> {
    let n = (c_axes as usize).min(MAX_AXES);
    let mut out = [0i32; MAX_AXES];
    match out_flags & DIEFF_DIRS {
        DIEFF_CARTESIAN => {
            out[0] = 10000;
            for i in 1..=n {
                let (s, c) = trig::sin_cos(sph[i - 1] as f64 * trig::PI / 18000.0);
                let tmp = (c * 10000.0) as i32;
                for o in out.iter_mut().take(i) {
                    *o = trig::round((*o * tmp) as f64 / 10000.0) as i32;
                }
                if i < n {
                    out[i] = (s * 10000.0) as i32;
                }
            }
            Some((c_axes, out))
        }
        DIEFF_POLAR => {
            out[0] = norm36000(sph[0] + 9000);
            Some((2, out))
        }
        DIEFF_SPHERICAL => {
            for i in 0..n {
                out[i] = norm36000(sph[i]);
            }
            Some((c_axes, out))
        }
        _ => None,
    }
}

/// joystick_hid.c convert_directions for up to two axes: the stored directions (in `in_flags` form)
/// as `out_flags` asks. None when Wine writes nothing (no or several coordinate flags).
pub fn convert_directions(in_flags: u32, c_axes: u32, dirs: &[i32; MAX_AXES], out_flags: u32) -> Option<(u32, [i32; MAX_AXES])> {
    let same = |f| if out_flags & DIEFF_DIRS == f { Some((c_axes, *dirs)) } else { None };
    match in_flags & DIEFF_DIRS {
        DIEFF_CARTESIAN => match out_flags & DIEFF_DIRS {
            DIEFF_CARTESIAN => same(DIEFF_CARTESIAN),
            DIEFF_POLAR => to_spherical(in_flags, c_axes, dirs).and_then(|(n, s)| from_spherical(n, &s, out_flags)),
            DIEFF_SPHERICAL => to_spherical(in_flags, c_axes, dirs),
            _ => None,
        },
        DIEFF_POLAR => match out_flags & DIEFF_DIRS {
            DIEFF_POLAR => same(DIEFF_POLAR),
            DIEFF_CARTESIAN => to_spherical(in_flags, c_axes, dirs).and_then(|(n, s)| from_spherical(n, &s, out_flags)),
            DIEFF_SPHERICAL => to_spherical(in_flags, c_axes, dirs),
            _ => None,
        },
        DIEFF_SPHERICAL => match out_flags & DIEFF_DIRS {
            DIEFF_POLAR | DIEFF_CARTESIAN => from_spherical(c_axes, dirs, out_flags),
            DIEFF_SPHERICAL => to_spherical(in_flags, c_axes, dirs),
            _ => None,
        },
        _ => None,
    }
}

/// sin, cos and atan2 in plain arithmetic (the DLL has no libm): fdlibm's kernels (k_sin.c, k_cos.c,
/// s_atan.c, e_atan2.c), accurate to an ulp or so; the host tests compare them with the C library.
/// The constants are fdlibm's, digit for digit.
#[allow(clippy::excessive_precision, clippy::approx_constant)]
pub mod trig {
    pub const PI: f64 = core::f64::consts::PI;
    const PI_LO: f64 = 1.224_646_799_147_353_177_2e-16;
    const PI_O_2: f64 = 1.570_796_326_794_896_558e0;

    fn abs(x: f64) -> f64 {
        if x < 0.0 {
            -x
        } else {
            x
        }
    }

    pub fn trunc(x: f64) -> f64 {
        x as i64 as f64
    }

    /// C's round(): half away from zero.
    pub fn round(x: f64) -> f64 {
        let t = trunc(x);
        let f = x - t;
        if f >= 0.5 {
            t + 1.0
        } else if f <= -0.5 {
            t - 1.0
        } else {
            t
        }
    }

    fn k_sin(x: f64) -> f64 {
        const S1: f64 = -1.666_666_666_666_663_243_48e-01;
        const S2: f64 = 8.333_333_333_322_489_461_24e-03;
        const S3: f64 = -1.984_126_982_985_794_931_34e-04;
        const S4: f64 = 2.755_731_370_707_006_767_89e-06;
        const S5: f64 = -2.505_076_025_340_686_341_95e-08;
        const S6: f64 = 1.589_690_995_211_550_102_21e-10;
        let z = x * x;
        let v = z * x;
        let r = S2 + z * (S3 + z * (S4 + z * (S5 + z * S6)));
        x + v * (S1 + z * r)
    }

    fn k_cos(x: f64) -> f64 {
        const C1: f64 = 4.166_666_666_666_660_190_37e-02;
        const C2: f64 = -1.388_888_888_887_410_957_49e-03;
        const C3: f64 = 2.480_158_728_947_672_941_78e-05;
        const C4: f64 = -2.755_731_435_139_066_330_35e-07;
        const C5: f64 = 2.087_572_321_298_174_827_90e-09;
        const C6: f64 = -1.135_964_755_778_819_482_65e-11;
        let z = x * x;
        let r = z * (C1 + z * (C2 + z * (C3 + z * (C4 + z * (C5 + z * C6)))));
        let hz = 0.5 * z;
        let w = 1.0 - hz;
        w + (((1.0 - w) - hz) + z * r)
    }

    /// (sin x, cos x) for |x| up to a few thousand (Cody-Waite reduction by pi/2).
    pub fn sin_cos(x: f64) -> (f64, f64) {
        const PIO2_HI: f64 = 1.570_796_326_734_125_614_17e+00;
        const PIO2_LO: f64 = 6.077_100_506_506_192_249_32e-11;
        let k = round(x * (2.0 / PI));
        let r = (x - k * PIO2_HI) - k * PIO2_LO;
        let (s, c) = (k_sin(r), k_cos(r));
        match (k as i64) & 3 {
            0 => (s, c),
            1 => (c, -s),
            2 => (-s, -c),
            _ => (-c, s),
        }
    }

    pub fn atan(x: f64) -> f64 {
        const ATANHI: [f64; 4] =
            [4.636_476_090_008_060_935_15e-01, 7.853_981_633_974_482_789_99e-01, 9.827_937_232_473_290_540_82e-01, 1.570_796_326_794_896_558_00e+00];
        const ATANLO: [f64; 4] =
            [2.269_877_745_296_168_709_24e-17, 3.061_616_997_868_383_017_93e-17, 1.390_331_103_123_099_845_16e-17, 6.123_233_995_736_766_035_87e-17];
        const AT: [f64; 11] = [
            3.333_333_333_333_293_180_27e-01,
            -1.999_999_999_987_648_324_76e-01,
            1.428_571_427_250_346_637_11e-01,
            -1.111_111_040_546_235_578_80e-01,
            9.090_887_133_436_506_561_96e-02,
            -7.691_876_205_044_829_994_95e-02,
            6.661_073_137_387_531_206_69e-02,
            -5.833_570_133_790_573_486_45e-02,
            4.976_877_994_615_932_360_17e-02,
            -3.653_157_274_421_691_552_70e-02,
            1.628_582_011_536_578_236_23e-02,
        ];
        let neg = x < 0.0;
        let mut a = abs(x);
        if a >= 7.378_697_629_483_820_646_4e19 {
            let z = ATANHI[3] + ATANLO[3];
            return if neg { -z } else { z };
        }
        let id: i32;
        if a < 0.4375 {
            if a < 3.725_290_298_461_914e-9 {
                return x;
            }
            id = -1;
            a = x;
        } else if a < 1.1875 {
            if a < 0.6875 {
                id = 0;
                a = (2.0 * a - 1.0) / (2.0 + a);
            } else {
                id = 1;
                a = (a - 1.0) / (a + 1.0);
            }
        } else if a < 2.4375 {
            id = 2;
            a = (a - 1.5) / (1.0 + 1.5 * a);
        } else {
            id = 3;
            a = -1.0 / a;
        }
        let z = a * a;
        let w = z * z;
        let s1 = z * (AT[0] + w * (AT[2] + w * (AT[4] + w * (AT[6] + w * (AT[8] + w * AT[10])))));
        let s2 = w * (AT[1] + w * (AT[3] + w * (AT[5] + w * (AT[7] + w * AT[9]))));
        if id < 0 {
            return a - a * (s1 + s2);
        }
        let i = id as usize;
        let z = ATANHI[i] - ((a * (s1 + s2) - ATANLO[i]) - a);
        if neg {
            -z
        } else {
            z
        }
    }

    pub fn atan2(y: f64, x: f64) -> f64 {
        if x == 1.0 {
            return atan(y);
        }
        let m = ((y.to_bits() >> 63) | ((x.to_bits() >> 63) << 1)) as u32;
        if y == 0.0 {
            return match m {
                0 | 1 => y,
                2 => PI,
                _ => -PI,
            };
        }
        if x == 0.0 {
            return if y < 0.0 { -PI_O_2 } else { PI_O_2 };
        }
        let z = atan(abs(y / x));
        match m {
            0 => z,
            1 => -z,
            2 => PI - (z - PI_LO),
            _ => (z - PI_LO) - PI,
        }
    }
}

// ---- an effect's parameters -------------------------------------------------------------------

/// What SetParameters stored (the DIEFFECT Wine keeps per effect object).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Params {
    /// The coordinate flag the directions were given in.
    pub dir_flags: u32,
    pub duration: u32,
    pub sample_period: u32,
    pub gain: u32,
    /// MAKELONG(usage, page) of the trigger button; 0xFFFFFFFF = none.
    pub trigger_button: u32,
    pub trigger_repeat: u32,
    pub c_axes: u32,
    /// MAKELONG(usage, page) of each axis; 0 = an id / offset that named no axis.
    pub axes: [u32; MAX_AXES],
    pub dirs: [i32; MAX_AXES],
    pub env: DIENVELOPE,
    pub has_env: bool,
    pub cb_ts: u32,
    pub ts: [u8; TS_MAX],
    pub start_delay: u32,
}

impl Params {
    /// A new effect: Wine's calloc'd parameters with dwTriggerButton -1 (joystick_hid.c:3539-3567).
    pub const NEW: Params = Params {
        dir_flags: 0,
        duration: 0,
        sample_period: 0,
        gain: 0,
        trigger_button: 0xFFFF_FFFF,
        trigger_repeat: 0,
        c_axes: 0,
        axes: [0; MAX_AXES],
        dirs: [0; MAX_AXES],
        env: DIENVELOPE { dwSize: DIENVELOPE_SIZE, dwAttackLevel: 0, dwAttackTime: 0, dwFadeLevel: 0, dwFadeTime: 0 },
        has_env: false,
        cb_ts: 0,
        ts: [0; TS_MAX],
        start_delay: 0,
    };

    fn word(&self, i: usize) -> u32 {
        u32::from_le_bytes([self.ts[4 * i], self.ts[4 * i + 1], self.ts[4 * i + 2], self.ts[4 * i + 3]])
    }
}

fn wave(k: Kind) -> u16 {
    match k {
        Kind::Square => FF_SQUARE,
        Kind::Sine => FF_SINE,
        Kind::Triangle => FF_TRIANGLE,
        Kind::SawUp => FF_SAW_UP,
        _ => FF_SAW_DOWN,
    }
}

/// The engine effect for an effect's parameters (spec A; DIFFERENCES above for the durations).
pub fn to_ff(kind: Kind, p: &Params) -> FfEffect {
    let g = pct(p.gain);
    let env = if p.has_env {
        Envelope {
            attack_length: env_ms(p.env.dwAttackTime),
            attack_level: lu(p.env.dwAttackLevel) as u16,
            fade_length: env_ms(p.env.dwFadeTime),
            fade_level: lu(p.env.dwFadeLevel) as u16,
        }
    } else {
        Envelope::NONE
    };
    let level = |w: u32| (ls(w as i32) * g / 100) as i16;
    let mut e = match kind {
        Kind::Constant => FfEffect::constant(level(p.word(0)), env),
        Kind::Ramp => FfEffect::ramp(level(p.word(0)), level(p.word(1)), env),
        Kind::Square | Kind::Sine | Kind::Triangle | Kind::SawUp | Kind::SawDown => FfEffect::periodic(
            wave(kind),
            period_ms(p.word(3)),
            (lu(p.word(0)) * g / 100) as i16,
            ls(p.word(1) as i32) as i16,
            phase(p.word(2)),
            env,
        ),
        // Stored and playable; the engine mixes nothing for them (a pad has no positional force).
        Kind::Spring => FfEffect::new(FF_SPRING, &[]),
        Kind::Damper => FfEffect::new(FF_DAMPER, &[]),
        Kind::Inertia => FfEffect::new(FF_INERTIA, &[]),
        Kind::Friction => FfEffect::new(FF_FRICTION, &[]),
    }
    .replay(length_ms(p.duration, kind == Kind::Ramp), delay_ms(p.start_delay));
    e.direction = direction_word(kind, p);
    e
}

// ---- the device's objects -----------------------------------------------------------------------

/// One device object as Wine's EnumObjects lists it.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ObjRef {
    pub ty: u32,
    pub ofs: u32,
    pub page: u16,
    pub usage: u16,
}

impl ObjRef {
    pub fn is_axis(&self) -> bool {
        didft_gettype(self.ty) & DIDFT_AXIS != 0
    }
    pub fn is_button(&self) -> bool {
        didft_gettype(self.ty) & DIDFT_BUTTON != 0
    }
    /// The force-feedback actuators: X and Y (the PID axes winebus enables, joystick_hid.c
    /// check_pid_effect_axis_caps).
    pub fn is_actuator(&self) -> bool {
        self.is_axis() && self.page == 1 && (self.usage == 0x30 || self.usage == 0x31)
    }
    pub fn usage_long(&self) -> u32 {
        self.usage as u32 | (self.page as u32) << 16
    }
    /// dwType as a device with force feedback reports it (joystick_hid.c:777).
    pub fn reported_type(&self) -> u32 {
        if self.is_actuator() {
            self.ty | DIDFT_FFACTUATOR
        } else {
            self.ty
        }
    }
}

/// Wine's enum_objects with a DIPH_BYID or DIPH_BYOFFSET filter (the device format's offset, which
/// is what Wine compares) over the axes or the buttons: the first match.
pub fn find_obj(objs: &[ObjRef], by_id: bool, key: u32, button: bool) -> Option<usize> {
    objs.iter().position(|o| {
        (if button { o.is_button() } else { o.is_axis() }) && if by_id { (o.ty & 0x00ff_ffff) == (key & 0x00ff_ffff) } else { o.ofs == key }
    })
}

/// The same with DIPH_BYUSAGE (MAKELONG(usage, page)).
pub fn find_usage(objs: &[ObjRef], usage_long: u32, button: bool) -> Option<usize> {
    objs.iter().position(|o| (if button { o.is_button() } else { o.is_axis() }) && o.usage_long() == usage_long)
}

/// get_parameters_object_ofs: the game's data format offset of device object `i`.
pub fn user_offset(user: Option<&UserFormat>, i: usize) -> Option<u32> {
    let u = user?.objs.get(i)?;
    if u.ty == 0 {
        None
    } else {
        Some(u.ofs)
    }
}

/// What the effect calls need to know about the device.
pub struct Ctx<'a> {
    /// Acquired with DISCL_EXCLUSIVE right now.
    pub exclusive: bool,
    pub objs: &'a [ObjRef],
    /// The game's data format (offsets for DIEFF_OBJECTOFFSETS in GetParameters).
    pub user: Option<&'a UserFormat>,
}

/// The engine, for one slot and one owner (the device).
pub trait Backend {
    /// Store (`e.id` -1) or update an effect; sets `e.id`. Err(errno) like the engine.
    fn upload(&mut self, e: &mut FfEffect) -> Result<(), i32>;
    fn erase(&mut self, id: i16);
    /// count > 0: (re)start; 0: stop.
    fn play(&mut self, id: i16, count: i32);
    /// The engine plays it right now (also in its replay delay).
    fn playing(&mut self, id: i16) -> bool;
    fn set_gain(&mut self, gain: u16);
    fn now(&mut self) -> u64;
    /// Effects stored on the slot (every owner).
    fn load(&mut self) -> usize;
}

// ---- effects ----------------------------------------------------------------------------------

const MS: u64 = 1_000_000;
/// What Download needs to have been set (joystick_hid.c:3262).
const COMPLETE: u32 = DIEP_AXES | DIEP_DIRECTION | DIEP_TYPESPECIFICPARAMS;

/// A Start the effect is meant to be playing for.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Play {
    pub start: u64,
    pub count: u32,
    /// Not in the engine: Wine's path has the controller (the live switch).
    pub suspended: bool,
}

impl Play {
    /// Runs not yet over at `now` (counting the one in progress), the engine's arithmetic.
    pub fn runs_left(&self, now: u64, len_ms: u16, delay_ms: u16) -> u32 {
        if len_ms == 0 {
            return self.count;
        }
        let cycle = (len_ms as u64 + delay_ms as u64) * MS;
        let k = now.saturating_sub(self.start) / cycle;
        (self.count as u64).saturating_sub(k) as u32
    }
}

pub struct Effect {
    pub handle: u32,
    /// The COM object (the Windows layer's; opaque here).
    pub com: usize,
    pub kind: Kind,
    pub p: Params,
    /// COMPLETE bits stored so far.
    pub set: u32,
    /// DIEP_* bits changed since the last download (all of them after creation and Unload).
    pub modified: u32,
    /// The engine's id while downloaded.
    pub id: Option<i16>,
    len_ms: u16,
    delay_ms: u16,
    pub play: Option<Play>,
}

impl Effect {
    fn stop_engine(&mut self, be: &mut dyn Backend) {
        if let Some(id) = self.id {
            be.play(id, 0);
        }
        self.play = None;
    }

    fn unload_engine(&mut self, be: &mut dyn Backend) {
        if let Some(id) = self.id.take() {
            be.play(id, 0);
            be.erase(id);
        }
        self.play = None;
        self.modified = !0;
    }
}

/// One device's force feedback: its effects (in creation order: EnumCreatedEffectObjects) and the
/// device state.
pub struct FfDev {
    pub effects: Vec<Effect>,
    next_handle: u32,
    /// DIPROP_FFGAIN (Wine keeps the property; this is the copy the engine gain follows).
    pub gain: u32,
    pub autocenter: u32,
    pub actuators: bool,
    pub paused: bool,
    /// Effects reach the engine (the controller's DirectInput source is this DLL, not Wine).
    pub direct: bool,
}

impl FfDev {
    pub fn new(gain: u32, direct: bool) -> FfDev {
        FfDev { effects: Vec::new(), next_handle: 1, gain, autocenter: DIPROPAUTOCENTER_ON, actuators: true, paused: false, direct }
    }

    fn idx(&self, h: u32) -> Option<usize> {
        self.effects.iter().position(|e| e.handle == h)
    }

    pub fn effect(&self, h: u32) -> Option<&Effect> {
        self.idx(h).map(|i| &self.effects[i])
    }

    /// A new effect object (CreateEffect, before SetParameters). `com` is told the handle.
    pub fn add(&mut self, kind: Kind, com: impl FnOnce(u32) -> usize) -> u32 {
        let h = self.next_handle;
        self.next_handle = self.next_handle.wrapping_add(1).max(1);
        let com = com(h);
        self.effects.push(Effect {
            handle: h,
            com,
            kind,
            p: Params::NEW,
            set: 0,
            modified: !0,
            id: None,
            len_ms: 0,
            delay_ms: 0,
            play: None,
        });
        h
    }

    /// The effect object's last reference went away: stop and erase it (Wine only stops it, and
    /// only when exclusively acquired). Returns its COM pointer.
    pub fn remove(&mut self, h: u32, be: &mut dyn Backend) -> Option<usize> {
        let i = self.idx(h)?;
        let mut e = self.effects.remove(i);
        e.unload_engine(be);
        Some(e.com)
    }

    /// Initialize with a type (an existing effect changing type is unloaded).
    pub fn initialize(&mut self, h: u32, kind: Kind, be: &mut dyn Backend) {
        if let Some(i) = self.idx(h) {
            let e = &mut self.effects[i];
            if e.kind != kind {
                e.unload_engine(be);
            }
            e.kind = kind;
        }
    }

    /// IDirectInputEffect::SetParameters (joystick_hid.c:2917-3086).
    ///
    /// # Safety
    /// `params` is NULL or a DIEFFECT of at least its dwSize bytes whose pointers are valid where
    /// Wine reads them: rgdwAxes for cAxes (<= 2) entries with DIEP_AXES, rglDirection for the
    /// effect's axes with DIEP_DIRECTION, lpEnvelope with DIEP_ENVELOPE, cbTypeSpecificParams bytes
    /// of lpvTypeSpecificParams with DIEP_TYPESPECIFICPARAMS.
    pub unsafe fn set_parameters(&mut self, h: u32, params: *const DIEFFECT, flags: u32, ctx: &Ctx, be: &mut dyn Backend) -> HResult {
        let Some(i) = self.idx(h) else { return DIERR_INVALIDPARAM };
        if params.is_null() {
            return E_POINTER;
        }
        let size = (*params).dwSize;
        if size != DIEFFECT_SIZE && size != DIEFFECT_DX5_SIZE {
            return DIERR_INVALIDPARAM;
        }
        let dw = (*params).dwFlags;
        let object_flags = dw & (DIEFF_OBJECTIDS | DIEFF_OBJECTOFFSETS);
        let direction_flags = dw & DIEFF_DIRS;
        let by_id = object_flags & DIEFF_OBJECTIDS != 0;
        let e = &mut self.effects[i];

        if flags & DIEP_AXES != 0 {
            if object_flags == 0 || (*params).rgdwAxes.is_null() {
                return DIERR_INVALIDPARAM;
            }
            if e.p.c_axes != 0 {
                return DIERR_ALREADYINITIALIZED;
            }
            let n = (*params).cAxes;
            if n as usize > MAX_AXES {
                return DIERR_INVALIDPARAM;
            }
            e.p.c_axes = n;
            for k in 0..n as usize {
                let key = *(*params).rgdwAxes.add(k);
                e.p.axes[k] = find_obj(ctx.objs, by_id, key, false).map(|o| ctx.objs[o].usage_long()).unwrap_or(0);
            }
            e.modified |= DIEP_AXES;
            e.set |= DIEP_AXES;
        }

        if flags & DIEP_DIRECTION != 0 {
            if direction_flags == 0 || (*params).rglDirection.is_null() {
                return DIERR_INVALIDPARAM;
            }
            let count = e.p.c_axes;
            let given = (*params).cAxes;
            if given < count || (direction_flags & DIEFF_POLAR != 0 && count != 2) || (direction_flags & DIEFF_CARTESIAN != 0 && given != count) {
                return DIERR_INVALIDPARAM;
            }
            e.p.dir_flags = direction_flags;
            let mut d = [0i32; MAX_AXES];
            for (k, v) in d.iter_mut().enumerate().take(count as usize) {
                *v = *(*params).rglDirection.add(k);
            }
            let n = count as usize;
            if e.p.dirs[..n] != d[..n] {
                e.modified |= DIEP_DIRECTION;
            }
            e.p.dirs[..n].copy_from_slice(&d[..n]);
            e.set |= DIEP_DIRECTION;
        }

        if flags & DIEP_TYPESPECIFICPARAMS != 0 {
            let src = (*params).lpvTypeSpecificParams;
            if src.is_null() {
                return E_POINTER;
            }
            let cb = (*params).cbTypeSpecificParams;
            if !e.kind.ts_size_ok(cb, e.p.c_axes) {
                return DIERR_INVALIDPARAM;
            }
            let n = cb as usize;
            let given = core::slice::from_raw_parts(src as *const u8, n);
            if e.p.ts[..n] != *given {
                e.modified |= DIEP_TYPESPECIFICPARAMS;
            }
            e.p.ts[..n].copy_from_slice(given);
            e.p.cb_ts = cb;
            e.set |= DIEP_TYPESPECIFICPARAMS;
        }

        if flags & DIEP_ENVELOPE != 0 {
            let env = (*params).lpEnvelope;
            if env.is_null() {
                // removed: the next download goes without it (Wine keeps the device's old one)
                if e.p.has_env {
                    e.modified |= DIEP_ENVELOPE;
                }
                e.p.has_env = false;
            } else {
                if (*env).dwSize != DIENVELOPE_SIZE {
                    return DIERR_INVALIDPARAM;
                }
                let v = *env;
                if !e.p.has_env || e.p.env != v {
                    e.modified |= DIEP_ENVELOPE;
                }
                e.p.env = v;
                e.p.has_env = true;
            }
        }

        if flags & DIEP_DURATION != 0 {
            e.modified |= DIEP_DURATION;
            e.p.duration = (*params).dwDuration;
        }
        if flags & DIEP_GAIN != 0 {
            let v = (*params).dwGain;
            if e.p.gain != v {
                e.modified |= DIEP_GAIN;
            }
            e.p.gain = v;
        }
        if flags & DIEP_SAMPLEPERIOD != 0 {
            let v = (*params).dwSamplePeriod;
            if e.p.sample_period != v {
                e.modified |= DIEP_SAMPLEPERIOD;
            }
            e.p.sample_period = v;
        }
        if flags & DIEP_STARTDELAY != 0 {
            if size != DIEFFECT_SIZE {
                return DIERR_INVALIDPARAM;
            }
            let v = (*params).dwStartDelay;
            if e.p.start_delay != v {
                e.modified |= DIEP_STARTDELAY;
            }
            e.p.start_delay = v;
        }
        if flags & DIEP_TRIGGERREPEATINTERVAL != 0 {
            let v = (*params).dwTriggerRepeatInterval;
            if e.p.trigger_repeat != v {
                e.modified |= DIEP_TRIGGERREPEATINTERVAL;
            }
            e.p.trigger_repeat = v;
        }
        if flags & DIEP_TRIGGERBUTTON != 0 {
            if object_flags == 0 {
                return DIERR_INVALIDPARAM;
            }
            let old = e.p.trigger_button;
            e.p.trigger_button = find_obj(ctx.objs, by_id, (*params).dwTriggerButton, true).map(|o| ctx.objs[o].usage_long()).unwrap_or(0xFFFF_FFFF);
            if e.p.trigger_button != old {
                e.modified |= DIEP_TRIGGERBUTTON;
            }
        }

        if flags & DIEP_NODOWNLOAD != 0 {
            return DI_DOWNLOADSKIPPED;
        }
        let hr = if flags & DIEP_START != 0 { self.start(h, 1, 0, ctx.exclusive, be) } else { self.download_at(i, ctx.exclusive, be) };
        if hr == DIERR_NOTEXCLUSIVEACQUIRED {
            return DI_DOWNLOADSKIPPED;
        }
        if hr < 0 {
            return hr;
        }
        DI_OK
    }

    /// IDirectInputEffect::GetParameters (joystick_hid.c:2807-2907).
    ///
    /// # Safety
    /// `out` is NULL or a DIEFFECT of at least its dwSize bytes whose pointers are valid where Wine
    /// writes them: rgdwAxes / rglDirection for the struct's cAxes entries, lpEnvelope with
    /// DIEP_ENVELOPE, cbTypeSpecificParams bytes of lpvTypeSpecificParams.
    pub unsafe fn get_parameters(&self, h: u32, out: *mut DIEFFECT, flags: u32, ctx: &Ctx) -> HResult {
        let Some(i) = self.idx(h) else { return DIERR_INVALIDPARAM };
        if out.is_null() {
            return DI_OK;
        }
        let size = (*out).dwSize;
        if size != DIEFFECT_SIZE && size != DIEFFECT_DX5_SIZE {
            return DIERR_INVALIDPARAM;
        }
        let p = &self.effects[i].p;
        let capacity = (*out).cAxes;
        let object_flags = (*out).dwFlags & (DIEFF_OBJECTIDS | DIEFF_OBJECTOFFSETS);
        let direction_flags = (*out).dwFlags & DIEFF_DIRS;

        if flags & DIEP_AXES != 0 {
            if object_flags == 0 {
                return DIERR_INVALIDPARAM;
            }
            (*out).cAxes = p.c_axes;
            if capacity < p.c_axes {
                return DIERR_MOREDATA;
            }
            for k in 0..(p.c_axes as usize).min(MAX_AXES) {
                if (*out).rgdwAxes.is_null() {
                    return DIERR_INVALIDPARAM;
                }
                let v = match find_usage(ctx.objs, p.axes[k], false) {
                    Some(j) if object_flags & DIEFF_OBJECTIDS != 0 => ctx.objs[j].reported_type(),
                    Some(j) => user_offset(ctx.user, j).unwrap_or(0),
                    None => 0,
                };
                *(*out).rgdwAxes.add(k) = v;
            }
        }

        if flags & DIEP_DIRECTION != 0 {
            if direction_flags == 0 {
                return DIERR_INVALIDPARAM;
            }
            let count = p.c_axes;
            (*out).cAxes = count;
            if count == 0 {
                (*out).dwFlags &= !DIEFF_DIRS;
            }
            if direction_flags & DIEFF_POLAR != 0 && count != 2 {
                return DIERR_INVALIDPARAM;
            }
            if capacity < count {
                return DIERR_MOREDATA;
            }
            if count == 0 {
                (*out).rglDirection = core::ptr::null_mut();
            } else if (*out).rglDirection.is_null() {
                return DIERR_INVALIDPARAM;
            } else if let Some((n, v)) = convert_directions(p.dir_flags, count, &p.dirs, (*out).dwFlags) {
                for (k, d) in v.iter().enumerate().take((n as usize).min(MAX_AXES)) {
                    *(*out).rglDirection.add(k) = *d;
                }
                (*out).cAxes = n;
            }
        }

        if flags & DIEP_TYPESPECIFICPARAMS != 0 {
            let cap = (*out).cbTypeSpecificParams;
            (*out).cbTypeSpecificParams = p.cb_ts;
            if cap < p.cb_ts {
                return DIERR_MOREDATA;
            }
            let dst = (*out).lpvTypeSpecificParams;
            if dst.is_null() {
                return E_POINTER;
            }
            core::ptr::copy_nonoverlapping(p.ts.as_ptr(), dst, p.cb_ts as usize);
        }

        if flags & DIEP_ENVELOPE != 0 {
            let env = (*out).lpEnvelope;
            if env.is_null() {
                return E_POINTER;
            }
            if (*env).dwSize != DIENVELOPE_SIZE {
                return DIERR_INVALIDPARAM;
            }
            if p.has_env {
                *env = p.env;
            } else {
                (*out).lpEnvelope = core::ptr::null_mut();
            }
        }

        if flags & DIEP_DURATION != 0 {
            (*out).dwDuration = p.duration;
        }
        if flags & DIEP_GAIN != 0 {
            (*out).dwGain = p.gain;
        }
        if flags & DIEP_SAMPLEPERIOD != 0 {
            (*out).dwSamplePeriod = p.sample_period;
        }
        if flags & DIEP_STARTDELAY != 0 {
            if size != DIEFFECT_SIZE {
                return DIERR_INVALIDPARAM;
            }
            (*out).dwStartDelay = p.start_delay;
        }
        if flags & DIEP_TRIGGERREPEATINTERVAL != 0 {
            (*out).dwTriggerRepeatInterval = p.trigger_repeat;
        }
        if flags & DIEP_TRIGGERBUTTON != 0 {
            if object_flags == 0 {
                return DIERR_INVALIDPARAM;
            }
            (*out).dwTriggerButton = match find_usage(ctx.objs, p.trigger_button, true) {
                Some(j) if object_flags & DIEFF_OBJECTIDS != 0 => ctx.objs[j].ty,
                Some(j) => user_offset(ctx.user, j).unwrap_or(0xFFFF_FFFF),
                None => 0xFFFF_FFFF,
            };
        }
        DI_OK
    }

    fn download_at(&mut self, i: usize, exclusive: bool, be: &mut dyn Backend) -> HResult {
        let e = &mut self.effects[i];
        if !exclusive {
            return DIERR_NOTEXCLUSIVEACQUIRED;
        }
        if e.set & COMPLETE != COMPLETE {
            return DIERR_INCOMPLETEEFFECT;
        }
        if e.id.is_some() && e.modified == 0 {
            return DI_NOEFFECT;
        }
        let mut ff = to_ff(e.kind, &e.p);
        ff.id = e.id.unwrap_or(-1);
        let mut r = be.upload(&mut ff);
        if r.is_err() && e.id.is_some() {
            // the engine lost it (it cannot while this device holds it): store it anew
            ff.id = -1;
            r = be.upload(&mut ff);
        }
        match r {
            Ok(()) => {
                e.id = Some(ff.id);
                e.len_ms = ff.replay_length;
                e.delay_ms = ff.replay_delay;
                e.modified = 0;
                DI_OK
            }
            Err(ENOSPC) => {
                e.id = None;
                DIERR_DEVICEFULL
            }
            Err(_) => {
                e.id = None;
                DIERR_INPUTLOST
            }
        }
    }

    /// IDirectInputEffect::Download (joystick_hid.c:3260-3460).
    pub fn download(&mut self, h: u32, exclusive: bool, be: &mut dyn Backend) -> HResult {
        match self.idx(h) {
            Some(i) => self.download_at(i, exclusive, be),
            None => DIERR_INVALIDPARAM,
        }
    }

    /// IDirectInputEffect::Start (joystick_hid.c:3088-3138).
    pub fn start(&mut self, h: u32, n: u32, flags: u32, exclusive: bool, be: &mut dyn Backend) -> HResult {
        let Some(i) = self.idx(h) else { return DIERR_INVALIDPARAM };
        if flags & !(DIES_NODOWNLOAD | DIES_SOLO) != 0 {
            return DIERR_INVALIDPARAM;
        }
        if !exclusive {
            return DIERR_NOTEXCLUSIVEACQUIRED;
        }
        if flags & DIES_NODOWNLOAD != 0 {
            if self.effects[i].id.is_none() {
                return DIERR_NOTDOWNLOADED;
            }
        } else {
            let hr = self.download_at(i, exclusive, be);
            if hr < 0 {
                return hr;
            }
        }
        if flags & DIES_SOLO != 0 {
            for (k, e) in self.effects.iter_mut().enumerate() {
                if k != i {
                    e.stop_engine(be);
                }
            }
        }
        let now = be.now();
        let direct = self.direct;
        let e = &mut self.effects[i];
        let Some(id) = e.id else { return DIERR_NOTDOWNLOADED };
        let count = engine_count(n);
        if count == 0 {
            e.stop_engine(be);
        } else {
            e.play = Some(Play { start: now, count: count as u32, suspended: !direct });
            be.play(id, if direct { count } else { 0 });
        }
        DI_OK
    }

    /// IDirectInputEffect::Stop (joystick_hid.c:3140-3186).
    pub fn stop(&mut self, h: u32, exclusive: bool, be: &mut dyn Backend) -> HResult {
        let Some(i) = self.idx(h) else { return DIERR_INVALIDPARAM };
        if !exclusive {
            return DIERR_NOTEXCLUSIVEACQUIRED;
        }
        if self.effects[i].id.is_none() {
            return DIERR_NOTDOWNLOADED;
        }
        self.effects[i].stop_engine(be);
        DI_OK
    }

    fn playing_at(&self, i: usize, be: &mut dyn Backend) -> bool {
        let e = &self.effects[i];
        match (e.play, e.id) {
            (Some(p), Some(id)) => {
                if p.suspended {
                    p.runs_left(be.now(), e.len_ms, e.delay_ms) > 0
                } else {
                    be.playing(id)
                }
            }
            _ => false,
        }
    }

    /// IDirectInputEffect::GetEffectStatus (joystick_hid.c:3188-3205): DIEGES_PLAYING while it plays.
    pub fn status(&self, h: u32, exclusive: bool, be: &mut dyn Backend) -> Result<u32, HResult> {
        let Some(i) = self.idx(h) else { return Err(DIERR_INVALIDPARAM) };
        if !exclusive {
            return Err(DIERR_NOTEXCLUSIVEACQUIRED);
        }
        if self.effects[i].id.is_none() {
            return Err(DIERR_NOTDOWNLOADED);
        }
        Ok(if self.playing_at(i, be) { DIEGES_PLAYING } else { 0 })
    }

    /// IDirectInputEffect::Unload (joystick_hid.c:3472-3506), erasing the effect from the engine.
    pub fn unload(&mut self, h: u32, exclusive: bool, be: &mut dyn Backend) -> HResult {
        let Some(i) = self.idx(h) else { return DIERR_INVALIDPARAM };
        if self.effects[i].id.is_none() {
            return DI_NOEFFECT;
        }
        let hr = self.stop(h, exclusive, be);
        if hr < 0 {
            return hr;
        }
        self.effects[i].unload_engine(be);
        hr
    }

    /// DISFFC_RESET (also on an exclusive Acquire; `unacquire`: on an exclusive Unacquire / lost
    /// foreground, joystick_hid.c:1363-1406): every effect unloaded; then, unless unacquiring, the
    /// startup state: actuators on, not paused, the device gain.
    pub fn reset(&mut self, be: &mut dyn Backend, unacquire: bool) {
        for e in self.effects.iter_mut() {
            e.unload_engine(be);
        }
        if !unacquire {
            self.actuators = true;
            self.paused = false;
            self.apply_gain(be);
        }
    }

    /// The device was released: its effects leave the engine (the effect objects stay usable).
    pub fn detach(&mut self, be: &mut dyn Backend) {
        for e in self.effects.iter_mut() {
            e.unload_engine(be);
        }
    }

    /// SendForceFeedbackCommand, once Wine's checks passed (a valid command, exclusively acquired).
    pub fn command(&mut self, cmd: u32, be: &mut dyn Backend) {
        match cmd {
            DISFFC_RESET => self.reset(be, false),
            DISFFC_STOPALL => {
                for e in self.effects.iter_mut() {
                    e.stop_engine(be);
                }
            }
            DISFFC_PAUSE => self.paused = true,
            DISFFC_CONTINUE => self.paused = false,
            DISFFC_SETACTUATORSON => self.actuators = true,
            DISFFC_SETACTUATORSOFF => self.actuators = false,
            _ => return,
        }
        if cmd != DISFFC_RESET && cmd != DISFFC_STOPALL {
            self.apply_gain(be);
        }
    }

    /// GetForceFeedbackState, once Wine's checks passed.
    pub fn state(&self, be: &mut dyn Backend) -> u32 {
        let mut s = 0;
        if self.effects.iter().all(|e| e.id.is_none()) {
            s |= DIGFFS_EMPTY;
        }
        if !(0..self.effects.len()).any(|i| self.playing_at(i, be)) {
            s |= DIGFFS_STOPPED;
        }
        if self.paused {
            s |= DIGFFS_PAUSED;
        }
        s | if self.actuators { DIGFFS_ACTUATORSON } else { DIGFFS_ACTUATORSOFF }
    }

    /// DIPROP_FFLOAD: the share of the pad's engine slots in use, in percent.
    pub fn load_percent(be: &mut dyn Backend) -> u32 {
        (be.load().min(MAX_EFFECTS) * 100 / MAX_EFFECTS) as u32
    }

    pub fn apply_gain(&self, be: &mut dyn Backend) {
        be.set_gain(engine_gain(self.gain, self.actuators, self.paused));
    }

    /// The controller's DirectInput source switched (control block `dinput_mode`). To Wine: the
    /// effects leave the engine (Wine's path has no force feedback on this device), keeping what they
    /// are meant to do; back to direct: those still meant to be playing play again (a run that was
    /// under way starts over). Returns (stopped, resumed).
    pub fn set_direct(&mut self, direct: bool, be: &mut dyn Backend) -> (u32, u32) {
        if direct == self.direct {
            return (0, 0);
        }
        self.direct = direct;
        let now = be.now();
        let (mut stopped, mut resumed) = (0, 0);
        for e in self.effects.iter_mut() {
            let Some(mut p) = e.play else { continue };
            let Some(id) = e.id else {
                e.play = None;
                continue;
            };
            if !direct {
                if !p.suspended {
                    if be.playing(id) {
                        stopped += 1;
                    }
                    be.play(id, 0);
                    p.suspended = true;
                    e.play = Some(p);
                }
            } else if p.suspended {
                let left = p.runs_left(now, e.len_ms, e.delay_ms);
                if left > 0 {
                    be.play(id, left.min(i32::MAX as u32) as i32);
                    e.play = Some(Play { start: now, count: left, suspended: false });
                    resumed += 1;
                } else {
                    e.play = None;
                }
            }
        }
        (stopped, resumed)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use bannerin_core::ff::Engine;
    use std::vec;
    use std::vec::Vec;

    struct TestBe {
        en: Engine,
        now: u64,
        uploads: u32,
    }

    const SLOT: usize = 1;
    const OWNER: u32 = 7;

    impl Backend for TestBe {
        fn upload(&mut self, e: &mut FfEffect) -> Result<(), i32> {
            self.uploads += 1;
            self.en.upload(SLOT, OWNER, e, true)
        }
        fn erase(&mut self, id: i16) {
            let _ = self.en.erase(SLOT, id as i32);
        }
        fn play(&mut self, id: i16, count: i32) {
            let _ = self.en.play(SLOT, id as i32, count, self.now);
        }
        fn playing(&mut self, id: i16) -> bool {
            self.en.value(SLOT, id as usize, self.now).is_some()
        }
        fn set_gain(&mut self, gain: u16) {
            let _ = self.en.set_gain(SLOT, gain);
        }
        fn now(&mut self) -> u64 {
            self.now
        }
        fn load(&mut self) -> usize {
            self.en.effects(SLOT)
        }
    }

    impl TestBe {
        fn new() -> TestBe {
            TestBe { en: Engine::new(), now: 1_000_000_000, uploads: 0 }
        }
        fn at_ms(&mut self, ms: u64) {
            self.now += ms * MS;
        }
        /// The motors the mixer computes now.
        fn motors(&mut self) -> (u16, u16) {
            self.en.tick(self.now);
            self.en.motors(SLOT)
        }
    }

    /// The mock pad's objects (test/mock_dinput.c): X Y RX RY Z RZ, a POV, 14 buttons.
    fn objs() -> Vec<ObjRef> {
        let mut v = vec![
            ObjRef { ty: 0x0002, ofs: 0, page: 1, usage: 0x30 },
            ObjRef { ty: 0x0102, ofs: 4, page: 1, usage: 0x31 },
            ObjRef { ty: 0x0302, ofs: 8, page: 1, usage: 0x33 },
            ObjRef { ty: 0x0402, ofs: 12, page: 1, usage: 0x34 },
            ObjRef { ty: 0x0202, ofs: 16, page: 1, usage: 0x32 },
            ObjRef { ty: 0x0502, ofs: 20, page: 1, usage: 0x35 },
            ObjRef { ty: 0x0010, ofs: 24, page: 1, usage: 0x39 },
        ];
        for b in 0..14u32 {
            v.push(ObjRef { ty: 0x0004 | (b << 8), ofs: 28 + b, page: 9, usage: b as u16 + 1 });
        }
        v
    }

    struct Fx {
        axes: [u32; 2],
        dirs: [i32; 2],
        env: DIENVELOPE,
        ts: [u8; TS_MAX],
        d: DIEFFECT,
    }

    impl Fx {
        fn new() -> Box<Fx> {
            let mut f = Box::new(Fx {
                axes: [0, 4], // DIJOFS_X, DIJOFS_Y
                dirs: [1, 0],
                env: DIENVELOPE { dwSize: DIENVELOPE_SIZE, ..Default::default() },
                ts: [0; TS_MAX],
                d: DIEFFECT {
                    dwSize: DIEFFECT_SIZE,
                    dwFlags: DIEFF_OBJECTOFFSETS | DIEFF_CARTESIAN,
                    dwDuration: INFINITE,
                    dwSamplePeriod: 0,
                    dwGain: 10000,
                    dwTriggerButton: 0xFFFF_FFFF,
                    dwTriggerRepeatInterval: 0,
                    cAxes: 2,
                    rgdwAxes: core::ptr::null_mut(),
                    rglDirection: core::ptr::null_mut(),
                    lpEnvelope: core::ptr::null_mut(),
                    cbTypeSpecificParams: 0,
                    lpvTypeSpecificParams: core::ptr::null_mut(),
                    dwStartDelay: 0,
                },
            });
            f.d.rgdwAxes = f.axes.as_mut_ptr();
            f.d.rglDirection = f.dirs.as_mut_ptr();
            f.d.lpvTypeSpecificParams = f.ts.as_mut_ptr();
            f
        }
        fn words(&mut self, w: &[u32]) -> &mut Self {
            for (i, v) in w.iter().enumerate() {
                self.ts[4 * i..4 * i + 4].copy_from_slice(&v.to_le_bytes());
            }
            self.d.cbTypeSpecificParams = 4 * w.len() as u32;
            self
        }
        fn constant(level: i32) -> Box<Fx> {
            let mut f = Fx::new();
            f.words(&[level as u32]);
            f
        }
        fn periodic(mag: u32, offset: i32, phase: u32, period_us: u32) -> Box<Fx> {
            let mut f = Fx::new();
            f.words(&[mag, offset as u32, phase, period_us]);
            f
        }
        fn with_env(&mut self, attack_level: u32, attack_us: u32, fade_level: u32, fade_us: u32) -> &mut Self {
            self.env = DIENVELOPE { dwSize: DIENVELOPE_SIZE, dwAttackLevel: attack_level, dwAttackTime: attack_us, dwFadeLevel: fade_level, dwFadeTime: fade_us };
            self.d.lpEnvelope = &mut self.env;
            self
        }
        fn p(&self) -> *const DIEFFECT {
            &self.d
        }
    }

    fn ctx(objs: &[ObjRef], exclusive: bool) -> Ctx<'_> {
        Ctx { exclusive, objs, user: None }
    }

    /// A device, exclusively acquired and reset (the engine gain set), with one effect of `kind`.
    fn dev_with(kind: Kind) -> (FfDev, TestBe, u32) {
        let mut be = TestBe::new();
        let mut d = FfDev::new(10000, true);
        d.reset(&mut be, false);
        let h = d.add(kind, |h| h as usize * 16);
        (d, be, h)
    }

    #[test]
    fn spec_worked_values() {
        assert_eq!(ls(0), -1);
        assert_eq!(ls(5000), 16383);
        assert_eq!(ls(10000), 32767);
        assert_eq!(ls(-5000), -16385);
        assert_eq!(ls(-10000), -32768);
        assert_eq!(ls(20000), 32767, "clamped");
        assert_eq!(lu(5000), 16383);
        assert_eq!(lu(10000), 32767);
        assert_eq!(lu(0xFFFF_FFFF), 0, "read as LONG -1 like Wine");
        assert_eq!((pct(10000), pct(9999), pct(5000), pct(0xFFFF_FFFF)), (100, 99, 50, 0));
        assert_eq!(t16(INFINITE), 0xFFFF);
        assert_eq!(t16(1_500_000), 1500);
        assert_eq!(t16(999), 0, "the chain's T: under 1 ms is 0 ms (= until stopped)");
        assert_eq!(t16(70_000_000), (70_000u32 & 0xFFFF) as u16, "the chain wraps at 16 bits");
        assert_eq!(c(t16(40_000_000)), 32767);
        // the engine's lengths: the chain's where it is right
        assert_eq!(length_ms(INFINITE, false), 0, "INFINITE: until stopped");
        assert_eq!(length_ms(INFINITE, true), 32767, "a ramp's INFINITE: 32767 ms");
        for us in [1000u32, 1_500_000, 32_767_000] {
            assert_eq!(length_ms(us, false), c(t16(us)), "{us} us as on Wine's chain");
        }
        // ... and correct where it is not
        assert_eq!(length_ms(999, false), 1, "under 1 ms: 1 ms, not forever");
        assert_eq!(length_ms(0, false), 1);
        assert_eq!(length_ms(40_000_000, false), 40000, "no 32767 ms cut");
        assert_eq!(length_ms(65_535_000, false), 65535, "65535 ms is not INFINITE");
        assert_eq!(length_ms(70_000_000, false), 65535, "longer: the engine's most, no wrap");
        assert_eq!(length_ms(0x8000_0000, false), 65535);
        assert_eq!((delay_ms(0), delay_ms(999), delay_ms(250_000), delay_ms(INFINITE)), (0, 0, 250, 32767));
        assert_eq!((period_ms(0), period_ms(500), period_ms(200_000), period_ms(INFINITE)), (0, 1, 200, 32767));
        assert_eq!((phase(0), phase(9000), phase(18000), phase(35900), phase(36000), phase(0xFFFF_FFFF)), (0, 16384, 32768, 65353, 65353, 0));
        assert_eq!((engine_count(0), engine_count(1), engine_count(255), engine_count(256), engine_count(INFINITE)), (0, 1, 255, 256, i32::MAX));
        assert_eq!(engine_gain(10000, true, false), 65535);
        assert_eq!(engine_gain(9999, true, false), 64879);
        assert_eq!(engine_gain(5000, true, false), 32767);
        assert_eq!(engine_gain(0, true, false), 0);
        assert_eq!(engine_gain(10000, false, false), 0);
        assert_eq!(engine_gain(10000, true, true), 0);
    }

    fn params_dir(flags: u32, c_axes: u32, axes: [u32; 2], dirs: [i32; 2]) -> Params {
        Params { dir_flags: flags, c_axes, axes, dirs, ..Params::NEW }
    }

    #[test]
    fn direction_words_follow_the_chain() {
        const X: u32 = 0x0001_0030;
        const Y: u32 = 0x0001_0031;
        const Z: u32 = 0x0001_0032;
        let d = |k: Kind, f: u32, n: u32, a: [u32; 2], v: [i32; 2]| direction_word(k, &params_dir(f, n, a, v));
        assert_eq!(d(Kind::Constant, DIEFF_CARTESIAN, 2, [X, Y], [10000, 0]), 16384, "east");
        assert_eq!(d(Kind::Constant, DIEFF_CARTESIAN, 2, [X, Y], [0, 10000]), 32768, "south");
        assert_eq!(d(Kind::Constant, DIEFF_CARTESIAN, 2, [X, Y], [-1, 0]), 49152, "west");
        assert_eq!(d(Kind::Constant, DIEFF_CARTESIAN, 2, [X, Y], [0, -1]), 0, "north");
        let se = ((1f64.atan2(1.0) * 18000.0 / std::f64::consts::PI) as u32 + 9000) * 32768 / 18000;
        assert_eq!(d(Kind::Constant, DIEFF_CARTESIAN, 2, [X, Y], [1, 1]) as u32, se, "south-east, the C library's angle");
        assert_eq!(d(Kind::Constant, DIEFF_POLAR, 2, [X, Y], [0, 0]), 0, "polar north");
        assert_eq!(d(Kind::Constant, DIEFF_POLAR, 2, [X, Y], [9000, 0]), 16384, "polar east");
        assert_eq!(d(Kind::Constant, DIEFF_POLAR, 2, [X, Y], [-100, 0]), 65353, "C remainder of a negative angle: polar 35900");
        assert_eq!(d(Kind::Constant, DIEFF_SPHERICAL, 2, [X, Y], [26950, 0]), 65353, "R clamped to 35900");
        assert_eq!(d(Kind::Sine, DIEFF_CARTESIAN, 1, [X, 0], [-5000, 0]), 0x4000, "one axis: the sign is lost");
        assert_eq!(d(Kind::Ramp, DIEFF_CARTESIAN, 1, [X, 0], [-5000, 0]), 0x8000, "a ramp skips winebus' -90 degrees");
        assert_eq!(d(Kind::Ramp, DIEFF_CARTESIAN, 2, [X, Y], [10000, 0]), 32768);
        assert_eq!(d(Kind::Constant, DIEFF_CARTESIAN, 1, [Z, 0], [1, 0]), 0, "neither X nor Y: not written");
        assert_eq!(d(Kind::Ramp, DIEFF_CARTESIAN, 1, [Z, 0], [1, 0]), 0x4000);
        assert_eq!(d(Kind::Constant, DIEFF_CARTESIAN | DIEFF_POLAR, 2, [X, Y], [1, 0]), 0, "several flags: nothing converted");
    }

    #[test]
    fn trig_matches_the_c_library() {
        let mut worst = 0f64;
        for i in -2000..=2000 {
            let x = i as f64 * 0.0137;
            let (s, c) = trig::sin_cos(x);
            worst = worst.max((s - x.sin()).abs()).max((c - x.cos()).abs());
            let a = trig::atan(x * 7.3);
            worst = worst.max((a - (x * 7.3).atan()).abs());
        }
        assert!(worst < 4e-16, "sin/cos/atan off by {worst}");
        let vals = [-10000i32, -9999, -5000, -1234, -1, 0, 1, 2, 7, 333, 5000, 7071, 9999, 10000, 123456, -98765];
        for &y in &vals {
            for &x in &vals {
                let ours = trig::atan2(y as f64, x as f64);
                let lib = (y as f64).atan2(x as f64);
                assert!((ours - lib).abs() <= 4e-16 * lib.abs().max(1.0), "atan2({y}, {x}) {ours} vs {lib}");
                let cd = |t: f64| (t * 18000.0 / trig::PI) as i32;
                assert_eq!(cd(ours), cd(lib), "centidegrees of atan2({y}, {x})");
            }
        }
        for v in [0.5f64, 1.5, -0.5, -1.5, 2.4999, 2.5, -2.5, 0.49999999999999994, 12345.5] {
            assert_eq!(trig::round(v), v.round(), "round({v})");
        }
    }

    #[test]
    fn direction_conversions_for_get_parameters() {
        // stored cartesian (3, 4) read back as polar and spherical, like Wine
        let dirs = [3, 4];
        let sph = (trig::atan2(4.0, 3.0) * 18000.0 / trig::PI) as i32;
        assert_eq!(convert_directions(DIEFF_CARTESIAN, 2, &dirs, DIEFF_SPHERICAL), Some((2, [sph, 0])));
        assert_eq!(convert_directions(DIEFF_CARTESIAN, 2, &dirs, DIEFF_POLAR), Some((2, [(sph + 9000) % 36000, 0])));
        assert_eq!(convert_directions(DIEFF_CARTESIAN, 2, &dirs, DIEFF_CARTESIAN), Some((2, [3, 4])), "same form: copied");
        // polar east as cartesian: (cos 0, sin 0) * 10000
        assert_eq!(convert_directions(DIEFF_POLAR, 2, &[9000, 0], DIEFF_CARTESIAN), Some((2, [10000, 0])));
        // polar south-west (22500) as cartesian: the C library's numbers
        let r = 13500f64 * std::f64::consts::PI / 18000.0;
        let want = [(r.cos() * 10000.0) as i32, (r.sin() * 10000.0) as i32];
        assert_eq!(convert_directions(DIEFF_POLAR, 2, &[22500, 0], DIEFF_CARTESIAN), Some((2, want)));
        assert_eq!(convert_directions(DIEFF_SPHERICAL, 2, &[-4500, 7], DIEFF_SPHERICAL), Some((2, [31500, 0])), "normalised, last 0");
        assert_eq!(convert_directions(DIEFF_SPHERICAL, 2, &[0, 0], DIEFF_POLAR), Some((2, [9000, 0])));
        assert_eq!(convert_directions(0, 2, &dirs, DIEFF_POLAR), None, "nothing stored: nothing written");
        assert_eq!(convert_directions(DIEFF_POLAR, 2, &dirs, DIEFF_POLAR | DIEFF_CARTESIAN), None);
    }

    #[test]
    fn effect_values_map_to_the_engine() {
        let mut p = Params { gain: 10000, cb_ts: 4, ..Params::NEW };
        p.ts[..4].copy_from_slice(&10000u32.to_le_bytes());
        let e = to_ff(Kind::Constant, &p);
        assert_eq!((e.kind, e.u[0] as i16, e.replay_length, e.replay_delay), (bannerin_core::ff::FF_CONSTANT, 32767, 1, 0));
        p.gain = 5000;
        assert_eq!(to_ff(Kind::Constant, &p).u[0] as i16, 16383, "per-effect gain scales the level");
        p.ts[..4].copy_from_slice(&(-10000i32).to_le_bytes());
        p.gain = 10000;
        assert_eq!(to_ff(Kind::Constant, &p).u[0] as i16, -32768);
        p.ts[..4].copy_from_slice(&0u32.to_le_bytes());
        assert_eq!(to_ff(Kind::Constant, &p).u[0] as i16, -1, "level 0 is -1 on the chain");
        // periodic: magnitude Lu * P, offset Ls without the gain, phase, period, envelope without the gain
        let mut q = Params { gain: 5000, duration: 2_000_000, start_delay: 300_000, has_env: true, ..Params::NEW };
        for (i, w) in [10000u32, 5000, 9000, 200_000].iter().enumerate() {
            q.ts[4 * i..4 * i + 4].copy_from_slice(&w.to_le_bytes());
        }
        q.env = DIENVELOPE { dwSize: 20, dwAttackLevel: 5000, dwAttackTime: 100_000, dwFadeLevel: 10000, dwFadeTime: INFINITE };
        let e = to_ff(Kind::Sine, &q);
        assert_eq!(e.kind, bannerin_core::ff::FF_PERIODIC);
        assert_eq!(e.u[..9], [FF_SINE, 200, 16383, 16383, 16384, 100, 16383, 32767, 32767]);
        assert_eq!((e.replay_length, e.replay_delay), (2000, 300));
        // a ramp's INFINITE duration
        let mut r = Params { gain: 10000, duration: INFINITE, ..Params::NEW };
        r.ts[..8].copy_from_slice(&[(-10000i32).to_le_bytes(), 10000i32.to_le_bytes()].concat());
        let e = to_ff(Kind::Ramp, &r);
        assert_eq!((e.u[0] as i16, e.u[1] as i16, e.replay_length), (-32768, 32767, 32767));
        assert_eq!(to_ff(Kind::Damper, &r).kind, FF_DAMPER);
    }

    #[test]
    fn caps_and_effect_info_are_wines() {
        assert_eq!(CAPS_FLAGS, 0xCF00);
        assert_eq!(info(Kind::Sine), Info { eff_type: 0x8603, params: 0x3FF });
        assert_eq!(info(Kind::Constant), Info { eff_type: 0x8601, params: 0x3FF });
        assert_eq!(info(Kind::Ramp), Info { eff_type: 0x8602, params: 0x3FF });
        assert_eq!(info(Kind::Spring), Info { eff_type: 0xC804, params: 0x367 });
        assert_eq!(NOT_ON_DEVICE_PARAMS, 0x367);
        assert_eq!(Kind::ALL.iter().filter(|k| enum_matches(DIEFT_ALL, **k)).count(), 11);
        assert_eq!(Kind::ALL.iter().filter(|k| enum_matches(DIEFT_PERIODIC, **k)).count(), 5);
        assert_eq!(Kind::ALL.iter().filter(|k| enum_matches(0x100 | DIEFT_CONDITION, **k)).count(), 4, "DIEFT_GETTYPE");
        assert_eq!(Kind::ALL.iter().filter(|k| enum_matches(5, **k)).count(), 0);
        assert_eq!(lookup(&GUID_SQUARE), Lookup::Kind(Kind::Square));
        assert_eq!(info(Kind::Square), info(Kind::Sine), "square: a periodic type like Wine's");
        assert_eq!(wave(Kind::Square), FF_SQUARE);
        assert_eq!(lookup(&GUID_CUSTOMFORCE), Lookup::NotOnDevice);
        assert_eq!(lookup(&GUID_XAXIS), Lookup::Unknown);
        assert_eq!(lookup(&GUID_FRICTION), Lookup::Kind(Kind::Friction));
        let o = objs();
        assert_eq!(o.iter().filter(|o| o.is_actuator()).count(), 2);
        assert_eq!(o[0].reported_type(), DIDFT_FFACTUATOR | 2);
        assert_eq!(o[4].reported_type(), 0x0202, "Z is no actuator");
    }

    #[test]
    fn set_parameters_checks_in_wines_order() {
        let o = objs();
        let (mut d, mut be, h) = dev_with(Kind::Constant);
        let mut f = Fx::constant(10000);
        unsafe {
            assert_eq!(d.set_parameters(h, core::ptr::null(), DIEP_ALLPARAMS, &ctx(&o, true), &mut be), E_POINTER);
            f.d.dwSize = 12;
            assert_eq!(d.set_parameters(h, f.p(), DIEP_DURATION, &ctx(&o, true), &mut be), DIERR_INVALIDPARAM);
            f.d.dwSize = DIEFFECT_SIZE;
            f.d.dwFlags = DIEFF_CARTESIAN;
            assert_eq!(d.set_parameters(h, f.p(), DIEP_AXES, &ctx(&o, true), &mut be), DIERR_INVALIDPARAM, "axes need ids or offsets");
            f.d.dwFlags = DIEFF_OBJECTOFFSETS | DIEFF_CARTESIAN;
            f.d.cAxes = 3;
            assert_eq!(d.set_parameters(h, f.p(), DIEP_AXES, &ctx(&o, true), &mut be), DIERR_INVALIDPARAM, "3 axes");
            f.d.cAxes = 2;
            // not exclusively acquired: stored, download skipped
            assert_eq!(d.set_parameters(h, f.p(), DIEP_ALLPARAMS, &ctx(&o, false), &mut be), DI_DOWNLOADSKIPPED);
            assert_eq!(d.effect(h).unwrap().p.axes, [0x0001_0030, 0x0001_0031], "offsets 0 / 4 are X / Y");
            assert_eq!(be.uploads, 0);
            assert_eq!(d.set_parameters(h, f.p(), DIEP_AXES, &ctx(&o, true), &mut be), DIERR_ALREADYINITIALIZED);
            // the effect type's size
            f.d.cbTypeSpecificParams = 8;
            assert_eq!(d.set_parameters(h, f.p(), DIEP_TYPESPECIFICPARAMS, &ctx(&o, true), &mut be), DIERR_INVALIDPARAM);
            f.d.cbTypeSpecificParams = 4;
            // DIEP_STARTDELAY needs a DX6 struct; the earlier flags stay applied
            f.d.dwSize = DIEFFECT_DX5_SIZE;
            f.d.dwDuration = 1_000_000;
            assert_eq!(d.set_parameters(h, f.p(), DIEP_DURATION | DIEP_STARTDELAY, &ctx(&o, true), &mut be), DIERR_INVALIDPARAM);
            assert_eq!(d.effect(h).unwrap().p.duration, 1_000_000);
            f.d.dwSize = DIEFFECT_SIZE;
            // polar needs 2 axes; cartesian the effect's count
            f.d.dwFlags = DIEFF_OBJECTOFFSETS | DIEFF_CARTESIAN;
            f.d.cAxes = 1;
            assert_eq!(d.set_parameters(h, f.p(), DIEP_DIRECTION, &ctx(&o, true), &mut be), DIERR_INVALIDPARAM);
            f.d.cAxes = 2;
            // a bad envelope size, and DIEP_TRIGGERBUTTON without ids / offsets
            f.with_env(0, 0, 0, 0);
            f.env.dwSize = 16;
            assert_eq!(d.set_parameters(h, f.p(), DIEP_ENVELOPE, &ctx(&o, true), &mut be), DIERR_INVALIDPARAM);
            f.env.dwSize = DIENVELOPE_SIZE;
            f.d.dwFlags = DIEFF_CARTESIAN;
            assert_eq!(d.set_parameters(h, f.p(), DIEP_TRIGGERBUTTON, &ctx(&o, true), &mut be), DIERR_INVALIDPARAM);
            f.d.dwFlags = DIEFF_OBJECTIDS | DIEFF_CARTESIAN;
            f.d.dwTriggerButton = 0x0304; // button 3 by id
            assert_eq!(d.set_parameters(h, f.p(), DIEP_TRIGGERBUTTON | DIEP_NODOWNLOAD, &ctx(&o, true), &mut be), DI_DOWNLOADSKIPPED);
            assert_eq!(d.effect(h).unwrap().p.trigger_button, 0x0009_0004);
            // exclusive: downloaded once
            assert_eq!(d.download(h, true, &mut be), DI_OK);
            assert_eq!(be.uploads, 1);
            assert_eq!(d.download(h, true, &mut be), DI_NOEFFECT, "nothing changed");
            f.d.dwFlags = DIEFF_OBJECTOFFSETS | DIEFF_CARTESIAN;
            assert_eq!(d.set_parameters(h, f.p(), DIEP_GAIN, &ctx(&o, true), &mut be), DI_OK);
            assert_eq!(be.uploads, 1, "the same gain: no upload");
            assert_eq!(d.set_parameters(h, f.p(), DIEP_DURATION, &ctx(&o, true), &mut be), DI_OK);
            assert_eq!(be.uploads, 2, "DIEP_DURATION always counts as changed (Wine)");
            assert_eq!(d.download(h, false, &mut be), DIERR_NOTEXCLUSIVEACQUIRED);
        }
    }

    #[test]
    fn download_needs_axes_direction_and_type_specific() {
        let o = objs();
        let (mut d, mut be, h) = dev_with(Kind::Constant);
        let f = Fx::constant(10000);
        unsafe {
            assert_eq!(d.set_parameters(h, f.p(), DIEP_AXES | DIEP_TYPESPECIFICPARAMS, &ctx(&o, true), &mut be), DIERR_INCOMPLETEEFFECT);
            assert_eq!(d.stop(h, true, &mut be), DIERR_NOTDOWNLOADED);
            assert_eq!(d.start(h, 1, DIES_NODOWNLOAD, true, &mut be), DIERR_NOTDOWNLOADED);
            assert_eq!(d.status(h, true, &mut be), Err(DIERR_NOTDOWNLOADED));
            assert_eq!(d.unload(h, true, &mut be), DI_NOEFFECT);
            assert_eq!(d.start(h, 1, 0x10, true, &mut be), DIERR_INVALIDPARAM);
            assert_eq!(d.start(h, 1, 0, false, &mut be), DIERR_NOTEXCLUSIVEACQUIRED);
            assert_eq!(d.set_parameters(h, f.p(), DIEP_DIRECTION, &ctx(&o, true), &mut be), DI_OK);
            assert_eq!(be.load(), 1);
        }
    }

    #[test]
    fn a_failed_set_parameters_keeps_what_it_stored() {
        // Wine marks nothing as set then, and the axes can never be set again; here they count
        let o = objs();
        let (mut d, mut be, h) = dev_with(Kind::Constant);
        let mut f = Fx::constant(10000);
        f.d.cbTypeSpecificParams = 5;
        unsafe {
            assert_eq!(d.set_parameters(h, f.p(), DIEP_ALLPARAMS, &ctx(&o, true), &mut be), DIERR_INVALIDPARAM);
            f.d.cbTypeSpecificParams = 4;
            assert_eq!(d.set_parameters(h, f.p(), DIEP_ALLPARAMS & !DIEP_AXES, &ctx(&o, true), &mut be), DI_OK);
        }
        assert_eq!(d.status(h, true, &mut be), Ok(0));
    }

    #[test]
    fn constant_and_fast_periodic_drive_the_motors() {
        let o = objs();
        let (mut d, mut be, h) = dev_with(Kind::Constant);
        let f = Fx::constant(10000);
        unsafe {
            assert_eq!(d.set_parameters(h, f.p(), DIEP_ALLPARAMS | DIEP_START, &ctx(&o, true), &mut be), DI_OK);
        }
        assert_eq!(be.motors(), (65535, 0));
        assert_eq!(d.status(h, true, &mut be), Ok(DIEGES_PLAYING));
        let s = d.add(Kind::Sine, |h| h as usize);
        let g = Fx::periodic(10000, 0, 0, 50_000); // 50 ms: the weak motor's steady buzz
        unsafe {
            assert_eq!(d.set_parameters(s, g.p(), DIEP_ALLPARAMS, &ctx(&o, true), &mut be), DI_OK);
        }
        assert_eq!(d.start(s, 1, 0, true, &mut be), DI_OK);
        // weak = share(|offset| + 0.7 |magnitude|): offset Ls(0) = -1, magnitude 32767
        let weak = ((1 + 32767 * 7 / 10) as u64 * 65535 / 32767) as u16;
        assert_eq!(be.motors(), (65535, weak));
        assert_eq!(d.stop(h, true, &mut be), DI_OK);
        assert_eq!(be.motors(), (0, weak));
        assert_eq!(d.status(h, true, &mut be), Ok(0));
        // DIES_SOLO stops the others
        assert_eq!(d.start(h, 1, DIES_SOLO, true, &mut be), DI_OK);
        assert_eq!(be.motors(), (65535, 0));
        assert_eq!(d.status(s, true, &mut be), Ok(0));
    }

    #[test]
    fn unload_erases_and_status_follows_the_engine() {
        let o = objs();
        let (mut d, mut be, h) = dev_with(Kind::Constant);
        let mut f = Fx::constant(10000);
        f.d.dwDuration = 100_000; // 100 ms
        unsafe {
            assert_eq!(d.set_parameters(h, f.p(), DIEP_ALLPARAMS, &ctx(&o, true), &mut be), DI_OK);
        }
        assert_eq!(d.start(h, 2, 0, true, &mut be), DI_OK);
        be.at_ms(150);
        assert_eq!(d.status(h, true, &mut be), Ok(DIEGES_PLAYING), "second run");
        be.at_ms(60);
        assert_eq!(d.status(h, true, &mut be), Ok(0), "both runs over: stopped without Stop");
        assert_eq!(d.state(&mut be), DIGFFS_STOPPED | DIGFFS_ACTUATORSON);
        assert_eq!(d.unload(h, true, &mut be), DI_OK);
        assert_eq!(be.load(), 0, "Unload erases the engine's effect");
        assert_eq!(d.state(&mut be), DIGFFS_EMPTY | DIGFFS_STOPPED | DIGFFS_ACTUATORSON);
        assert_eq!(d.status(h, true, &mut be), Err(DIERR_NOTDOWNLOADED));
        // Start downloads again
        assert_eq!(d.start(h, INFINITE, 0, true, &mut be), DI_OK);
        assert_eq!(be.load(), 1);
        be.at_ms(100 * 300);
        assert_eq!(d.status(h, true, &mut be), Ok(DIEGES_PLAYING), "INFINITE: still playing after 300 runs");
        assert_eq!(d.start(h, 256, 0, true, &mut be), DI_OK);
        assert_eq!(d.status(h, true, &mut be), Ok(DIEGES_PLAYING), "256 plays (the chain: 256 & 0xFF = 0 stops)");
        assert_eq!(d.start(h, 0, 0, true, &mut be), DI_OK);
        assert_eq!(d.status(h, true, &mut be), Ok(0), "0 runs");
        // the last Release erases it too
        assert_eq!(d.start(h, 1, 0, true, &mut be), DI_OK);
        assert_eq!(d.remove(h, &mut be), Some(h as usize * 16));
        assert_eq!(be.load(), 0);
        assert_eq!(be.motors(), (0, 0));
    }

    #[test]
    fn envelope_removal_reaches_the_engine() {
        let o = objs();
        let (mut d, mut be, h) = dev_with(Kind::Constant);
        let mut f = Fx::constant(10000);
        f.with_env(0, 1_000_000, 0, 0); // attack from 0 over 1 s
        unsafe {
            assert_eq!(d.set_parameters(h, f.p(), DIEP_ALLPARAMS | DIEP_START, &ctx(&o, true), &mut be), DI_OK);
        }
        assert_eq!(be.motors(), (0, 0), "attack starts at level 0");
        f.d.lpEnvelope = core::ptr::null_mut();
        unsafe {
            assert_eq!(d.set_parameters(h, f.p(), DIEP_ENVELOPE, &ctx(&o, true), &mut be), DI_OK);
        }
        assert_eq!(be.uploads, 2, "removing the envelope uploads the effect again");
        assert_eq!(be.motors(), (65535, 0), "and the engine plays it without");
        unsafe {
            assert_eq!(d.set_parameters(h, f.p(), DIEP_ENVELOPE, &ctx(&o, true), &mut be), DI_OK);
        }
        assert_eq!(be.uploads, 2, "no envelope again: nothing changed");
    }

    #[test]
    fn device_full_and_type_change() {
        let o = objs();
        let mut be = TestBe::new();
        let mut d = FfDev::new(10000, true);
        let f = Fx::constant(5000);
        let mut hs = Vec::new();
        for _ in 0..MAX_EFFECTS {
            let h = d.add(Kind::Constant, |h| h as usize);
            unsafe {
                assert_eq!(d.set_parameters(h, f.p(), DIEP_ALLPARAMS, &ctx(&o, true), &mut be), DI_OK);
            }
            hs.push(h);
        }
        assert_eq!(FfDev::load_percent(&mut be), 100);
        let h = d.add(Kind::Constant, |h| h as usize);
        unsafe {
            assert_eq!(d.set_parameters(h, f.p(), DIEP_ALLPARAMS, &ctx(&o, true), &mut be), DIERR_DEVICEFULL);
        }
        assert_eq!(d.unload(hs[0], true, &mut be), DI_OK);
        assert_eq!(d.download(h, true, &mut be), DI_OK, "a freed slot is used again");
        // a new type through Initialize unloads it
        d.initialize(h, Kind::Ramp, &mut be);
        assert_eq!(d.status(h, true, &mut be), Err(DIERR_NOTDOWNLOADED));
        assert_eq!(FfDev::load_percent(&mut be), 93);
    }

    #[test]
    fn commands_reset_stop_pause_and_actuators() {
        let o = objs();
        let (mut d, mut be, h) = dev_with(Kind::Constant);
        let f = Fx::constant(10000);
        unsafe {
            assert_eq!(d.set_parameters(h, f.p(), DIEP_ALLPARAMS | DIEP_START, &ctx(&o, true), &mut be), DI_OK);
        }
        assert_eq!(d.state(&mut be), DIGFFS_ACTUATORSON);
        d.gain = 5000;
        d.apply_gain(&mut be);
        assert_eq!(be.motors(), (32767, 0), "DIPROP_FFGAIN 5000");
        d.command(DISFFC_SETACTUATORSOFF, &mut be);
        assert_eq!(be.motors(), (0, 0));
        assert_eq!(d.state(&mut be), DIGFFS_ACTUATORSOFF);
        d.command(DISFFC_SETACTUATORSON, &mut be);
        assert_eq!(be.motors(), (32767, 0), "back to the property gain, not full");
        d.command(DISFFC_PAUSE, &mut be);
        assert_eq!(be.motors(), (0, 0));
        assert_eq!(d.state(&mut be), DIGFFS_PAUSED | DIGFFS_ACTUATORSON);
        d.command(DISFFC_CONTINUE, &mut be);
        assert_eq!(be.motors(), (32767, 0));
        d.command(DISFFC_STOPALL, &mut be);
        assert_eq!(be.motors(), (0, 0));
        assert_eq!(d.status(h, true, &mut be), Ok(0), "STOPALL ends the playing state");
        assert_eq!(d.start(h, 1, 0, true, &mut be), DI_OK);
        d.command(DISFFC_SETACTUATORSOFF, &mut be);
        d.command(DISFFC_RESET, &mut be);
        assert_eq!(be.load(), 0);
        assert_eq!(d.status(h, true, &mut be), Err(DIERR_NOTDOWNLOADED));
        assert_eq!(d.state(&mut be), DIGFFS_EMPTY | DIGFFS_STOPPED | DIGFFS_ACTUATORSON, "reset: actuators on again");
        assert_eq!(d.start(h, 1, 0, true, &mut be), DI_OK, "effects stay usable after a reset");
        assert_eq!(be.motors(), (32767, 0));
        d.reset(&mut be, true);
        assert_eq!(be.motors(), (0, 0), "an exclusive Unacquire unloads everything");
        assert!(valid_command(DISFFC_SETACTUATORSOFF) && !valid_command(0x40) && !valid_command(0));
    }

    #[test]
    fn the_live_switch_suspends_and_resumes() {
        let o = objs();
        let (mut d, mut be, h) = dev_with(Kind::Constant);
        let f = Fx::constant(10000);
        unsafe {
            assert_eq!(d.set_parameters(h, f.p(), DIEP_ALLPARAMS | DIEP_START, &ctx(&o, true), &mut be), DI_OK);
        }
        let s = d.add(Kind::Sine, |h| h as usize);
        let mut g = Fx::periodic(10000, 0, 0, 50_000);
        g.d.dwDuration = 200_000;
        unsafe {
            assert_eq!(d.set_parameters(s, g.p(), DIEP_ALLPARAMS | DIEP_START, &ctx(&o, true), &mut be), DI_OK);
        }
        assert_eq!(d.set_direct(false, &mut be), (2, 0));
        assert_eq!(be.motors(), (0, 0), "Wine's path: motors off");
        assert_eq!(d.status(h, true, &mut be), Ok(DIEGES_PLAYING), "still meant to be playing");
        assert_eq!(d.start(h, 1, 0, true, &mut be), DI_OK, "calls succeed");
        assert_eq!(be.motors(), (0, 0), "plays suppressed");
        be.at_ms(300);
        assert_eq!(d.status(s, true, &mut be), Ok(0), "the 200 ms sine ended meanwhile");
        assert_eq!(d.set_direct(true, &mut be), (0, 1));
        assert_eq!(be.motors(), (65535, 0), "the endless constant resumes, the sine does not");
        assert_eq!(d.set_direct(true, &mut be), (0, 0));
    }

    #[test]
    fn get_parameters_reads_back_like_wine() {
        let o = objs();
        let (mut d, mut be, h) = dev_with(Kind::Sine);
        let mut f = Fx::periodic(7000, -2000, 9000, 100_000);
        f.d.dwFlags = DIEFF_OBJECTIDS | DIEFF_POLAR;
        f.axes = [0x0002, 0x0102]; // X, Y by id
        f.dirs = [27000, 0];
        f.d.dwStartDelay = 5000;
        f.d.dwTriggerButton = 0x0204;
        f.with_env(1000, 2000, 3000, 4000);
        unsafe {
            assert_eq!(d.set_parameters(h, f.p(), DIEP_ALLPARAMS, &ctx(&o, true), &mut be), DI_OK);
            let mut g = Fx::new();
            g.d.dwFlags = DIEFF_OBJECTIDS | DIEFF_POLAR;
            g.d.cAxes = 1;
            assert_eq!(d.get_parameters(h, &mut g.d, DIEP_AXES, &ctx(&o, true)), DIERR_MOREDATA);
            assert_eq!(g.d.cAxes, 2, "cAxes written before MOREDATA");
            g.d.cbTypeSpecificParams = 16;
            g.with_env(0, 0, 0, 0);
            assert_eq!(d.get_parameters(h, &mut g.d, DIEP_ALLPARAMS, &ctx(&o, true)), DI_OK);
            assert_eq!(g.axes, [DIDFT_FFACTUATOR | 0x0002, DIDFT_FFACTUATOR | 0x0102], "ids as EnumObjects reports them");
            assert_eq!(g.dirs, [27000, 0]);
            assert_eq!(&g.ts[..16], &f.ts[..16]);
            assert_eq!(g.env, f.env);
            assert_eq!((g.d.dwDuration, g.d.dwGain, g.d.dwStartDelay, g.d.dwTriggerButton), (INFINITE, 10000, 5000, 0x0204));
            // as cartesian: polar west = (-10000, 0)
            g.d.dwFlags = DIEFF_OBJECTOFFSETS | DIEFF_CARTESIAN;
            assert_eq!(d.get_parameters(h, &mut g.d, DIEP_DIRECTION | DIEP_AXES, &ctx(&o, true)), DI_OK);
            assert_eq!(g.dirs, [-10000, 0]);
            assert_eq!(g.axes, [0, 0], "no data format: offsets read 0");
            g.d.dwSize = DIEFFECT_DX5_SIZE;
            assert_eq!(d.get_parameters(h, &mut g.d, DIEP_STARTDELAY, &ctx(&o, true)), DIERR_INVALIDPARAM);
            g.d.dwSize = DIEFFECT_SIZE;
            g.d.lpEnvelope = core::ptr::null_mut();
            assert_eq!(d.get_parameters(h, &mut g.d, DIEP_ENVELOPE, &ctx(&o, true)), E_POINTER);
            assert_eq!(d.get_parameters(h, core::ptr::null_mut(), DIEP_ALLPARAMS, &ctx(&o, true)), DI_OK);
            // no envelope stored: lpEnvelope set to NULL
            f.d.lpEnvelope = core::ptr::null_mut();
            assert_eq!(d.set_parameters(h, f.p(), DIEP_ENVELOPE, &ctx(&o, true), &mut be), DI_OK);
            g.with_env(0, 0, 0, 0);
            assert_eq!(d.get_parameters(h, &mut g.d, DIEP_ENVELOPE, &ctx(&o, true)), DI_OK);
            assert!(g.d.lpEnvelope.is_null());
        }
    }
}
