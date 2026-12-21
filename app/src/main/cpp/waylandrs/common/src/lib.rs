//! Shared helpers for Bannerlator's Rust Wayland pair (compositor + adapter):
//! monotonic time, Android logging, sync_file fences, AHardwareBuffer handles over sockets,
//! and runtime symbol lookup for NDK calls newer than the link level (API 26).

pub mod ahb;
pub mod dl;
pub mod fence;
pub mod log;
pub mod time;
