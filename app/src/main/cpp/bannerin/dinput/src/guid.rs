//! GUIDs and constants of the DirectInput API (values from proton-wine include/dinput.h).

#[repr(C)]
#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub struct Guid {
    pub d1: u32,
    pub d2: u16,
    pub d3: u16,
    pub d4: [u8; 8],
}

const fn g(d1: u32, d2: u16, d3: u16, d4: [u8; 8]) -> Guid {
    Guid { d1, d2, d3, d4 }
}

const BF: [u8; 8] = [0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00];
const D7: [u8; 8] = [0x8E, 0x9D, 0x00, 0xC0, 0x4F, 0x68, 0x44, 0xAE];
const D8: [u8; 8] = [0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00];
const DD8: [u8; 8] = [0xA4, 0x1B, 0x74, 0x8F, 0x73, 0xA3, 0x81, 0x79];

pub const IID_IUNKNOWN: Guid = g(0x00000000, 0x0000, 0x0000, [0xC0, 0, 0, 0, 0, 0, 0, 0x46]);
pub const IID_ICLASSFACTORY: Guid = g(0x00000001, 0x0000, 0x0000, [0xC0, 0, 0, 0, 0, 0, 0, 0x46]);

pub const CLSID_DIRECTINPUT: Guid = g(0x25E609E0, 0xB259, 0x11CF, BF);
pub const CLSID_DIRECTINPUTDEVICE: Guid = g(0x25E609E1, 0xB259, 0x11CF, BF);
pub const CLSID_DIRECTINPUT8: Guid = g(0x25E609E4, 0xB259, 0x11CF, BF);
pub const CLSID_DIRECTINPUTDEVICE8: Guid = g(0x25E609E5, 0xB259, 0x11CF, BF);

pub const IID_IDIRECTINPUTA: Guid = g(0x89521360, 0xAA8A, 0x11CF, BF);
pub const IID_IDIRECTINPUTW: Guid = g(0x89521361, 0xAA8A, 0x11CF, BF);
pub const IID_IDIRECTINPUT2A: Guid = g(0x5944E662, 0xAA8A, 0x11CF, BF);
pub const IID_IDIRECTINPUT2W: Guid = g(0x5944E663, 0xAA8A, 0x11CF, BF);
pub const IID_IDIRECTINPUT7A: Guid = g(0x9A4CB684, 0x236D, 0x11D3, D7);
pub const IID_IDIRECTINPUT7W: Guid = g(0x9A4CB685, 0x236D, 0x11D3, D7);
pub const IID_IDIRECTINPUT8A: Guid = g(0xBF798030, 0x483A, 0x4DA2, D8);
pub const IID_IDIRECTINPUT8W: Guid = g(0xBF798031, 0x483A, 0x4DA2, D8);

pub const IID_IDIRECTINPUTDEVICEA: Guid = g(0x5944E680, 0xC92E, 0x11CF, BF);
pub const IID_IDIRECTINPUTDEVICEW: Guid = g(0x5944E681, 0xC92E, 0x11CF, BF);
pub const IID_IDIRECTINPUTDEVICE2A: Guid = g(0x5944E682, 0xC92E, 0x11CF, BF);
pub const IID_IDIRECTINPUTDEVICE2W: Guid = g(0x5944E683, 0xC92E, 0x11CF, BF);
pub const IID_IDIRECTINPUTDEVICE7A: Guid = g(0x57D7C6BC, 0x2356, 0x11D3, D7);
pub const IID_IDIRECTINPUTDEVICE7W: Guid = g(0x57D7C6BD, 0x2356, 0x11D3, D7);
pub const IID_IDIRECTINPUTDEVICE8A: Guid = g(0x54D41080, 0xDC15, 0x4833, DD8);
pub const IID_IDIRECTINPUTDEVICE8W: Guid = g(0x54D41081, 0xDC15, 0x4833, DD8);

pub const GUID_XAXIS: Guid = g(0xA36D02E0, 0xC9F3, 0x11CF, BF);
pub const GUID_YAXIS: Guid = g(0xA36D02E1, 0xC9F3, 0x11CF, BF);
pub const GUID_ZAXIS: Guid = g(0xA36D02E2, 0xC9F3, 0x11CF, BF);
pub const GUID_RXAXIS: Guid = g(0xA36D02F4, 0xC9F3, 0x11CF, BF);
pub const GUID_RYAXIS: Guid = g(0xA36D02F5, 0xC9F3, 0x11CF, BF);
pub const GUID_RZAXIS: Guid = g(0xA36D02E3, 0xC9F3, 0x11CF, BF);
pub const GUID_SLIDER: Guid = g(0xA36D02E4, 0xC9F3, 0x11CF, BF);
pub const GUID_BUTTON: Guid = g(0xA36D02F0, 0xC9F3, 0x11CF, BF);
pub const GUID_KEY: Guid = g(0x55728220, 0xD33C, 0x11CF, BF);
pub const GUID_POV: Guid = g(0xA36D02F2, 0xC9F3, 0x11CF, BF);
pub const GUID_UNKNOWN: Guid = g(0xA36D02F3, 0xC9F3, 0x11CF, BF);

// Force feedback: the effect interface and the effect types.
const FX: [u8; 8] = [0x9A, 0xD0, 0x00, 0xA0, 0xC9, 0xA0, 0x6E, 0x35];
pub const IID_IDIRECTINPUTEFFECT: Guid = g(0xE7E1F7C0, 0x88D2, 0x11D0, FX);
pub const GUID_CONSTANTFORCE: Guid = g(0x13541C20, 0x8E33, 0x11D0, FX);
pub const GUID_RAMPFORCE: Guid = g(0x13541C21, 0x8E33, 0x11D0, FX);
pub const GUID_SQUARE: Guid = g(0x13541C22, 0x8E33, 0x11D0, FX);
pub const GUID_SINE: Guid = g(0x13541C23, 0x8E33, 0x11D0, FX);
pub const GUID_TRIANGLE: Guid = g(0x13541C24, 0x8E33, 0x11D0, FX);
pub const GUID_SAWTOOTHUP: Guid = g(0x13541C25, 0x8E33, 0x11D0, FX);
pub const GUID_SAWTOOTHDOWN: Guid = g(0x13541C26, 0x8E33, 0x11D0, FX);
pub const GUID_SPRING: Guid = g(0x13541C27, 0x8E33, 0x11D0, FX);
pub const GUID_DAMPER: Guid = g(0x13541C28, 0x8E33, 0x11D0, FX);
pub const GUID_INERTIA: Guid = g(0x13541C29, 0x8E33, 0x11D0, FX);
pub const GUID_FRICTION: Guid = g(0x13541C2A, 0x8E33, 0x11D0, FX);
pub const GUID_CUSTOMFORCE: Guid = g(0x13541C2B, 0x8E33, 0x11D0, FX);

/// Data4 of the guidProduct Windows (and Wine) give HID devices: VID in Data1's low word, PID in
/// its high word, Data4 ending in "PIDVID".
/// dinputd.h IID_IDirectInputPIDDriver: the guidFFDriver Wine's joystick_hid.c gives a device with
/// force feedback (and the mark Wine's EnumDevices filters on for DIEDFL_FORCEFEEDBACK).
pub const IID_IDIRECTINPUTPIDDRIVER: Guid = g(0xEEC6993A, 0xB3FD, 0x11D2, [0xA9, 0x16, 0x00, 0xC0, 0x4F, 0xB9, 0x86, 0x38]);

pub const PIDVID_D4: [u8; 8] = [0x00, 0x00, b'P', b'I', b'D', b'V', b'I', b'D'];

/// Wine's `object_instance_guid` (dlls/dinput/device.c): the pguid a device object carries in the
/// device data format.
pub fn object_instance_guid(guid_type: &Guid) -> Guid {
    const KNOWN: [Guid; 10] =
        [GUID_XAXIS, GUID_YAXIS, GUID_ZAXIS, GUID_RXAXIS, GUID_RYAXIS, GUID_RZAXIS, GUID_SLIDER, GUID_BUTTON, GUID_KEY, GUID_POV];
    if KNOWN.contains(guid_type) {
        *guid_type
    } else {
        GUID_UNKNOWN
    }
}

// HRESULTs (winerror.h / dinput.h).
pub type HResult = i32;
pub const S_OK: HResult = 0;
pub const S_FALSE: HResult = 1;
pub const DI_OK: HResult = S_OK;
pub const DI_NOEFFECT: HResult = S_FALSE;
pub const DI_BUFFEROVERFLOW: HResult = S_FALSE;
pub const E_NOTIMPL: HResult = 0x80004001u32 as i32;
pub const E_NOINTERFACE: HResult = 0x80004002u32 as i32;
pub const E_POINTER: HResult = 0x80004003u32 as i32;
pub const E_FAIL: HResult = 0x80004005u32 as i32;
pub const E_OUTOFMEMORY: HResult = 0x8007000Eu32 as i32;
pub const E_INVALIDARG: HResult = 0x80070057u32 as i32;
pub const CLASS_E_NOAGGREGATION: HResult = 0x80040110u32 as i32;
pub const CLASS_E_CLASSNOTAVAILABLE: HResult = 0x80040111u32 as i32;
pub const DIERR_INVALIDPARAM: HResult = E_INVALIDARG;
pub const DIERR_NOINTERFACE: HResult = E_NOINTERFACE;
pub const DIERR_GENERIC: HResult = E_FAIL;
pub const DIERR_OUTOFMEMORY: HResult = E_OUTOFMEMORY;
pub const E_ACCESSDENIED: HResult = 0x80070005u32 as i32;
pub const DI_DOWNLOADSKIPPED: HResult = 3;
pub const DIERR_UNSUPPORTED: HResult = E_NOTIMPL;
pub const DIERR_READONLY: HResult = E_ACCESSDENIED;
pub const DIERR_DEVICENOTREG: HResult = 0x80040154u32 as i32; // REGDB_E_CLASSNOTREG
pub const DIERR_NOTFOUND: HResult = 0x80070002u32 as i32; // ERROR_FILE_NOT_FOUND
pub const DIERR_ALREADYINITIALIZED: HResult = 0x800704DFu32 as i32; // ERROR_ALREADY_INITIALIZED
pub const DIERR_INPUTLOST: HResult = 0x8007001Eu32 as i32; // ERROR_READ_FAULT
pub const DIERR_ACQUIRED: HResult = 0x800700AAu32 as i32; // ERROR_BUSY
pub const DIERR_NOTACQUIRED: HResult = 0x8007000Cu32 as i32; // ERROR_INVALID_ACCESS
pub const DIERR_DEVICEFULL: HResult = 0x80040201u32 as i32;
pub const DIERR_MOREDATA: HResult = 0x80040202u32 as i32;
pub const DIERR_NOTDOWNLOADED: HResult = 0x80040203u32 as i32;
pub const DIERR_NOTEXCLUSIVEACQUIRED: HResult = 0x80040205u32 as i32;
pub const DIERR_INCOMPLETEEFFECT: HResult = 0x80040206u32 as i32;

pub fn succeeded(hr: HResult) -> bool {
    hr >= 0
}

// Data format and object type bits (dinput.h).
pub const DIDFT_RELAXIS: u32 = 0x01;
pub const DIDFT_ABSAXIS: u32 = 0x02;
pub const DIDFT_AXIS: u32 = 0x03;
pub const DIDFT_PSHBUTTON: u32 = 0x04;
pub const DIDFT_BUTTON: u32 = 0x0C;
pub const DIDFT_POV: u32 = 0x10;
pub const DIDFT_FFACTUATOR: u32 = 0x0100_0000;
pub const DIDFT_FFEFFECTTRIGGER: u32 = 0x0200_0000;
pub const DIDFT_OPTIONAL: u32 = 0x8000_0000;
pub const DIDOI_FFACTUATOR: u32 = 0x01;
pub const DIDOI_FFEFFECTTRIGGER: u32 = 0x02;
pub const DISCL_EXCLUSIVE: u32 = 0x01;
pub const DIENUM_STOP: i32 = 0;
pub const DIENUM_CONTINUE: i32 = 1;
pub const DIDF_ABSAXIS: u32 = 0x01;
pub const DIGDD_PEEK: u32 = 0x01;
pub const DIA_APPNOMAP: u32 = 0x04;
pub const DIPH_DEVICE: u32 = 0;
pub const DIPH_BYOFFSET: u32 = 1;
pub const DIPH_BYID: u32 = 2;
pub const DIPH_BYUSAGE: u32 = 3;

pub const fn didft_gettype(n: u32) -> u32 {
    n & 0xff
}

pub const fn didft_getinstance(n: u32) -> u32 {
    (n >> 8) & 0xffff
}

// Property identifiers (MAKEDIPROP(n): the GUID pointer's value is n).
pub const DIPROP_BUFFERSIZE: usize = 1;
pub const DIPROP_AXISMODE: usize = 2;
pub const DIPROP_RANGE: usize = 4;
pub const DIPROP_DEADZONE: usize = 5;
pub const DIPROP_SATURATION: usize = 6;
pub const DIPROP_FFGAIN: usize = 7;
pub const DIPROP_FFLOAD: usize = 8;
pub const DIPROP_AUTOCENTER: usize = 9;
pub const DIPROP_CALIBRATIONMODE: usize = 10;
pub const DIPROP_GUIDANDPATH: usize = 12;
pub const DIPROP_LOGICALRANGE: usize = 19;
pub const DIPROP_APPDATA: usize = 22;

// Device types (dinput.h).
pub const DI8DEVTYPE_GAMEPAD: u32 = 0x15;
pub const DIDEVTYPE_JOYSTICK: u32 = 4;
pub const DIDEVTYPEJOYSTICK_GAMEPAD: u32 = 4;
pub const DIDEVTYPE_HID: u32 = 0x0001_0000;

/// Wine's `hid_joystick_is_gamepad` (dlls/dinput/joystick_hid.c).
pub fn is_gamepad_type(dev_type: u32, version: u32) -> bool {
    if version >= 0x0800 {
        return dev_type & 0xff == DI8DEVTYPE_GAMEPAD;
    }
    dev_type == DIDEVTYPE_JOYSTICK | (DIDEVTYPEJOYSTICK_GAMEPAD << 8) | DIDEVTYPE_HID
}
