//! BANNERIN-DInput: replacement dinput8.dll / dinput.dll for Bannerlator's Wine.
//!
//! The DLLs wrap Wine's own DirectInput (a renamed copy of Wine's builtin DLL the app installs
//! next to them, loaded on first use). Everything is forwarded to it unchanged, except for the
//! BANNERIN controllers: a game that creates one gets a wrapper around Wine's device object whose
//! GetDeviceState, GetDeviceData and Poll answer from the controller's live slot file (the same
//! files the XInput DLL and the evdev layer read), computed exactly the way Wine's own path would
//! compute them from the HID report, without Wine's report queue in between. Device lists,
//! objects, properties, effects, cooperative levels and acquisition stay Wine's own. The app can
//! switch a controller back to Wine's path live (control block `dinput_mode`).

#![cfg_attr(not(test), no_std)]

extern crate alloc;

pub mod engine;
pub mod format;
pub mod fx;
pub mod guid;
pub mod hid;
pub mod queue;
pub mod scale;
pub mod slot;

#[cfg(all(windows, not(test)))]
pub mod win;
