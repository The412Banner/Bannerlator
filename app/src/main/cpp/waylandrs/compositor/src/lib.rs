//! Bannerlator Wayland compositor (Rust). Drop-in for libbannerwayland.so: the same JNI contract
//! (jni.rs), protocols (server/), present paths (present/) and session log (slog.rs); design:
//! docs/superpowers/specs/2026-12-20-wayland-rust-design.md.

pub mod cfg;
pub mod color_types;
pub mod hooks;
pub mod host;
pub mod input;
pub mod jni;
pub mod ndk;
pub mod present;
pub mod probe;
pub mod reactor;
pub mod server;
pub mod slog;
pub mod stats;

#[cfg(target_os = "android")]
extern "C" {
    pub fn adrenotools_open_libvulkan(
        dlopen_mode: i32, feature_flags: i32, tmp_lib_dir: *const libc::c_char, hook_lib_dir: *const libc::c_char,
        custom_driver_dir: *const libc::c_char, custom_driver_name: *const libc::c_char,
        file_redirect_dir: *const libc::c_char, user_mapping_handle: *mut *mut libc::c_void,
    ) -> *mut libc::c_void;
}

/// The compositor thread at display priority (nice -8 = THREAD_PRIORITY_URGENT_DISPLAY), never lowered.
pub fn thread_priority() {
    const NICE: i32 = -8;
    // SAFETY: plain syscalls on our own thread id.
    let (tid, before) = unsafe { (libc::gettid(), libc::getpriority(libc::PRIO_PROCESS, libc::gettid() as libc::id_t)) };
    let mut refused = None;
    if before > NICE {
        // SAFETY: as above.
        if unsafe { libc::setpriority(libc::PRIO_PROCESS, tid as libc::id_t, NICE) } != 0 {
            refused = Some(std::io::Error::last_os_error());
        }
    }
    // SAFETY: as above.
    let after = unsafe { libc::getpriority(libc::PRIO_PROCESS, tid as libc::id_t) };
    match refused {
        Some(e) => slog!("perf", "compositor thread {} \"wl-compositor\": stays at nice {}, a higher priority was refused ({})", tid, after, e),
        None => slog!("perf", "compositor thread {} \"wl-compositor\": nice {} -> {}", tid, before, after),
    }
}
