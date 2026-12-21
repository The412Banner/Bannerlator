//! Where the passes' `banner_log(area, ...)` lines go. The compositor routes them into its session log
//! (Classic format `HH:MM:SS.mmm  <area, 9 wide> <message>` + logcat); until it does, they go to
//! logcat as `I/BannerWayland: [<area>] <message>` (Classic's mirror line).

use std::sync::RwLock;

type Sink = fn(area: &str, message: &str);

static SINK: RwLock<Option<Sink>> = RwLock::new(None);

/// Route every line of this crate through `sink(area, message)` (any thread; replaces the previous sink).
pub fn set_log_sink(sink: fn(area: &str, message: &str)) {
    if let Ok(mut g) = SINK.write() {
        *g = Some(sink);
    }
}

pub(crate) fn fx_log(area: &str, message: &str) {
    let sink = SINK.read().ok().and_then(|g| *g);
    match sink {
        Some(f) => f(area, message),
        None => bwl_common::log::write(bwl_common::log::INFO, "BannerWayland", &format!("[{area}] {message}")),
    }
}
