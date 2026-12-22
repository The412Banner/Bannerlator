//! Log lines go to logcat (tag BannerVkRs) and, unless BANNER_VKRS_STDERR=0, to stderr, which
//! Bannerlator keeps in the game's Wine log. BANNER_VKRS_LOG_FILE=<path> adds a file: Bannerlator names the
//! Wayland session log there, so the adapter's lines are in it whatever the Wine debug switch says.

use std::sync::Once;

pub const TAG: &str = "BannerVkRs";

fn init() {
    static ONCE: Once = Once::new();
    ONCE.call_once(|| {
        if let Ok(p) = std::env::var("BANNER_VKRS_LOG_FILE") {
            if !p.is_empty() {
                bwl_common::log::set_file(Some(&p), "adapter");
                let comm = std::fs::read_to_string("/proc/self/comm").unwrap_or_default();
                bwl_common::log::write(bwl_common::log::INFO, TAG, &format!("loaded in {} (pid {})", comm.trim(), std::process::id()));
            }
        }
    });
}

pub fn write(prio: i32, msg: &str) {
    init();
    bwl_common::log::write(prio, TAG, msg);
    #[cfg(target_os = "android")]
    if prio >= bwl_common::log::INFO && crate::env::get().stderr {
        use std::io::Write;
        let _ = writeln!(std::io::stderr(), "bannervkrs: {msg}");
    }
}

macro_rules! info { ($($a:tt)*) => { $crate::log::write(bwl_common::log::INFO, &format!($($a)*)) } }
macro_rules! warning { ($($a:tt)*) => { $crate::log::write(bwl_common::log::WARN, &format!($($a)*)) } }
macro_rules! error { ($($a:tt)*) => { $crate::log::write(bwl_common::log::ERROR, &format!($($a)*)) } }

/// Log a line at most once per call site.
macro_rules! once {
    ($lvl:ident, $($a:tt)*) => {{
        static SAID: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);
        if !SAID.swap(true, std::sync::atomic::Ordering::Relaxed) {
            $lvl!($($a)*);
        }
    }};
}

pub(crate) use {error, info, once, warning};
