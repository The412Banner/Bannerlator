//! BANNERIN-XInput: replacement XInput DLLs for Bannerlator's Wine, answering from the BANNERIN slot
//! files (see src/win/mod.rs for the whole story).
//!
//! * [`reader`]  the slot-file reader and the XInput mapping (the protocol of ../core/src/proto.rs)
//! * [`logic`]   keystroke mapping, rumble send policy, the rumble and status datagrams
//! * `win`       the DLL itself (Windows targets only)

#![cfg_attr(not(test), no_std)]

pub mod logic;
pub mod reader;

#[cfg(all(windows, not(test)))]
pub mod win;
