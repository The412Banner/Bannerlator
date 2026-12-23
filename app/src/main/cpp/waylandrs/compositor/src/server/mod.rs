//! The Wayland server: all protocol state lives in `Comp`, owned by the compositor thread. Behaviour is
//! the Classic compositor's (docs/wayland-rust/current-compositor-map.md), with the Rust engine's
//! timing additions behind BANNER_WLRS_* switches (cfg.rs).

pub mod ahb;
pub mod bpresent;
pub mod clipboard;
pub mod color;
pub mod compat;
pub mod desktop;
pub mod dmabuf;
pub mod latch;
pub mod output;
pub mod scene;
pub mod seat;
pub mod shm;
pub mod surface;
pub mod text_input;
pub mod timing;
pub mod xdg;

use std::collections::HashMap;
use std::os::fd::{AsFd, AsRawFd, OwnedFd};
use std::sync::atomic::Ordering::Relaxed;
use std::sync::{Arc, Mutex};

use wayland_server::backend::{ClientData, ClientId, DisconnectReason};
use wayland_server::{Display, DisplayHandle, ListeningSocket};

use crate::cfg;
use crate::host::{self, Msg};
use crate::present::Presenter;
use crate::reactor::{Reactor, Src, Tmr};
use crate::slog;

pub use surface::{Role, Sid, Surface};

pub const INPUT_SPACE_W: i32 = 1920;
pub const INPUT_SPACE_H: i32 = 1080;
pub const BTN_LEFT: u32 = 0x110;
pub const BTN_RIGHT: u32 = 0x111;

/// Which program each client is (from /proc/<pid>/cmdline).
pub struct ClientInfo {
    pub pid: i32,
    pub name: String,
    pub asked_feedback: bool,
    pub shm_gl_said: bool,
    pub declares_opaque: bool,
    pub refresh_paced: bool,
    pub dmabuf_buffers: u32,
    pub shm_frames: u32,
}

/// Per-client data handed to wayland-server: disconnects are queued and handled after dispatch.
pub struct ClientState {
    gone: Arc<Mutex<Vec<ClientId>>>,
}
impl ClientData for ClientState {
    fn disconnected(&self, id: ClientId, _reason: DisconnectReason) {
        if let Ok(mut g) = self.gone.lock() {
            g.push(id);
        }
    }
}

#[derive(Default)]
pub struct Perf {
    pub ticks: u32,
    pub scenes: u32,
    pub scene_ns: i64,
    pub scene_max_ns: i64,
    pub copy_scenes: u32,
    pub releases: u32,
    pub releases_held: u32,
    pub release_ns: i64,
    pub release_max_ns: i64,
    pub unshown: u32,
    pub refresh_paced: u32,
    pub layer_in_flight_max: i32,
    pub late_frames: u32,
    /// Scenes that showed the same picture as the last frame-generation source and presented nothing.
    pub fg_held: u32,
}

/// Present-interval histogram (0.25 ms buckets up to 128 ms), Classic's perf line.
pub struct PresentIntervals {
    hist: [u32; 513],
    count: u32,
    pub max_ns: i64,
    last_ns: i64,
}
impl PresentIntervals {
    fn new() -> Self {
        PresentIntervals { hist: [0; 513], count: 0, max_ns: 0, last_ns: 0 }
    }
    pub fn note(&mut self, t: i64) {
        if self.last_ns != 0 {
            let d = (t - self.last_ns).max(0);
            let bi = (d / 250_000) as usize;
            self.hist[bi.min(512)] += 1;
            self.count += 1;
            if d > self.max_ns {
                self.max_ns = d;
            }
        }
        self.last_ns = t;
    }
    pub fn p99_ms(&self) -> f64 {
        if self.count == 0 {
            return 0.0;
        }
        let target = ((self.count as u64 * 99 + 99) / 100) as u32;
        let mut seen = 0;
        for (i, n) in self.hist.iter().enumerate() {
            seen += n;
            if seen >= target {
                return (if i >= 512 { 512 } else { i + 1 }) as f64 * 250_000.0 / 1e6;
            }
        }
        512.0 * 0.25
    }
    pub fn reset(&mut self) {
        self.hist = [0; 513];
        self.count = 0;
        self.max_ns = 0;
    }
}

/// The compositor: protocol state + presenter, compositor thread only.
pub struct Comp {
    pub dh: DisplayHandle,
    pub reactor: Reactor,
    pub present: Presenter,
    pub clients: HashMap<ClientId, ClientInfo>,
    pub surfaces: HashMap<Sid, Surface>,
    /// Every surface, newest first (Classic g_surfaces order).
    pub surf_order: Vec<Sid>,
    pub next_sid: Sid,
    /// Mapped toplevels and popups, bottom to top.
    pub toplevels: Vec<Sid>,
    pub desktop: Option<Sid>,
    pub zorder: Vec<u32>,
    pub dirty: bool,
    pub last_vsync_ns: i64,
    /// Measured tick interval (pacing only, never reported).
    pub refresh_ns: i64,
    pub last_vsync: host::Vsync,
    pub scene_w: i32,
    pub scene_h: i32,
    pub desktop_w: i32,
    pub desktop_h: i32,
    pub stat_frames: u32,
    pub stat_dmabuf: u32,
    pub stat_shm: u32,
    pub perf: Perf,
    pub pi: PresentIntervals,
    pub zero_copy: bool,
    pub zero_copy_paused: i32,
    pub zero_copy_fx_skip_said: bool,
    pub hud_surface: Option<Sid>,
    pub bufs: surface::Buffers,
    pub seat: seat::SeatState,
    pub xdg_serial: u32,
    pub ahb: ahb::AhbState,
    pub bp: bpresent::PresentState,
    pub dmabuf: dmabuf::DmabufState,
    pub clip: clipboard::ClipState,
    pub ti: text_input::TiState,
    pub color: color::ColorState,
    pub timing: timing::TimingState,
    pub scene_state: scene::SceneState,
    pub latch: latch::Latch,
    pub stats: crate::stats::Stats,
    /// Bumped whenever pixels can change without the draw list changing: a buffer latched on a surface, a
    /// colour description applied, an effect setting, the screen window, HDR output, the zero-copy mode.
    /// Part of the frame-generation scene key (present::fg::FgSourceGate).
    pub content_serial: u64,
    pub fg_gate: crate::present::fg::FgSourceGate,
    gone: Arc<Mutex<Vec<ClientId>>>,
}

impl Comp {
    pub fn next_serial(&mut self) -> u32 {
        self.xdg_serial = self.xdg_serial.wrapping_add(1);
        if self.xdg_serial == 0 {
            self.xdg_serial = 1;
        }
        self.xdg_serial
    }

    pub fn client_name(&self, c: &ClientId) -> String {
        self.clients.get(c).map(|ci| ci.name.clone()).unwrap_or_else(|| "a program".to_string())
    }

    pub fn client_name_of_surface(&self, sid: Sid) -> String {
        match self.surfaces.get(&sid) {
            Some(s) => self.client_name(&s.client),
            None => "a program".to_string(),
        }
    }

    /// "Title" (program) for the log; subsurfaces are named after the window they belong to.
    pub fn describe(&self, sid: Sid) -> String {
        let mut w = sid;
        for _ in 0..32 {
            match self.surfaces.get(&w).and_then(|s| s.parent) {
                Some(p) if self.surfaces.contains_key(&p) => w = p,
                _ => break,
            }
        }
        let Some(s) = self.surfaces.get(&w) else { return "a closed window".to_string() };
        let prog = self.client_name(&s.client);
        match &s.title {
            Some(t) if !t.is_empty() => format!("\"{t}\" ({prog})"),
            _ if s.role == Role::Desktop => format!("the desktop ({prog})"),
            _ => format!("window {:#x} ({prog})", s.hwnd),
        }
    }

    /// New pixels somewhere that the draw list alone does not show (see `content_serial`).
    pub fn note_content(&mut self) {
        self.content_serial = self.content_serial.wrapping_add(1);
    }

    pub fn schedule_render(&mut self) {
        self.dirty = true;
        self.present.fx_new_content();
        if !cfg::DISPLAY_UP.load(Relaxed) {
            return;
        }
        let now = bwl_common::time::now_ns() as i64;
        if self.last_vsync_ns != 0 && now - self.last_vsync_ns < 100_000_000 {
            return;
        }
        if self.reactor.armed(Tmr::Fallback) {
            return;
        }
        self.reactor.set_timer_in(Tmr::Fallback, 8);
    }

    pub fn is_explorer(&self, sid: Sid) -> bool {
        self.surfaces.get(&sid).map(|s| self.client_name(&s.client) == "explorer.exe").unwrap_or(false)
    }

    pub fn flush(&mut self) {
        let _ = self.dh.flush_clients();
    }

    /// A screen refresh: draw the newest state once.
    fn on_vsync(&mut self, v: host::Vsync) {
        let now = bwl_common::time::now_ns() as i64;
        self.perf.ticks += 1;
        if self.last_vsync_ns != 0 {
            let d = now - self.last_vsync_ns;
            if d > 3_000_000 && d < 40_000_000 {
                self.refresh_ns = (self.refresh_ns * 7 + d) / 8;
            }
        }
        self.last_vsync_ns = now;
        self.last_vsync = v;
        self.present.note_vsync(v, self.refresh_ns);
        self.stats.tick(now, v);
        surface::retire_frames(self, false);
        if self.present.apply_window_request() {
            self.dirty = true;
            self.note_content();
        }
        if self.present.fx_sync() {
            self.dirty = true;
            self.note_content();
        }
        if !self.dirty && self.present.fx_redraw_for_npu() {
            self.dirty = true;
            self.note_content();
        }
        if let Some(at) = self.latch.on_vsync(v, self.refresh_ns, now) {
            self.reactor.set_timer(Tmr::Latch, at as u64);
        }
        bpresent::on_vsync(self, &v);
        timing::on_vsync(self, &v);
        if self.dirty {
            scene::render_scene(self);
        } else {
            scene::idle_vsync(self);
        }
    }

    fn handle_msg(&mut self, m: Msg) {
        match m {
            Msg::Vsync(v) => {
                // Java's Choreographer ticks only drive the loop when our own vsync thread is not running.
                if crate::present::vsync::own_source_active() && !v.source_own {
                    return;
                }
                self.on_vsync(v)
            }
            Msg::Pointer { action, x, y } => seat::deliver_pointer(self, action, x, y),
            Msg::Touch { action, id, x, y } => seat::deliver_touch(self, action, id, x, y),
            Msg::Key { evdev, state } => seat::key_event(self, evdev as u32, state != 0),
            Msg::Scene { ty, a, b } => match ty {
                1 => seat::key_event(self, a as u32, b != 0),
                2 => seat::pointer_input(self, a as f64, b as f64, false, 0, false),
                3 => seat::pointer_input(self, 0.0, 0.0, true, a as u32, b != 0),
                4 => seat::scroll_event(self, a),
                5 => self.on_vsync(host::Vsync { frame_time_ns: ((a as i64) << 32) | (b as u32 as i64), ..Default::default() }),
                6 => seat::pointer_input(self, a as f64 / 256.0, b as f64 / 256.0, true, 0, false),
                7 => seat::deliver_touch(self, 0, a, b, 0),
                8 => seat::deliver_touch(self, 1, a, b, 0),
                9 => seat::deliver_touch(self, 2, a, b, 0),
                10 => seat::deliver_touch(self, 3, a, b, 0),
                _ => seat::deliver_pointer(self, a, b, 0),
            },
            Msg::ClipboardText(t) => clipboard::host_text(self, t),
            Msg::ClipboardPending => clipboard::host_pending(self),
            Msg::TextCommit(t) => text_input::host_commit(self, &t),
            Msg::TextPreedit(t, b, e) => text_input::host_preedit(self, &t, b, e),
            Msg::TextDelete(b, a) => text_input::host_delete(self, b, a),
            Msg::ZeroCopy { on, live } => ahb::set_mode(self, on, live),
            Msg::HdrOutput(on) => {
                color::set_output(on);
                self.note_content();
                self.schedule_render();
            }
            Msg::LayerDone { seq, layer, prev_slot, prev_token, retire_sc, release_fence, present_fence, latch_ns, zero_copy } => {
                let rel = self.present.layer_done(layer, prev_slot, retire_sc, release_fence, present_fence, seq, zero_copy, prev_token != 0, latch_ns);
                if prev_token != 0 {
                    ahb::layer_released(self, prev_token, rel);
                }
                self.stats.note_latch(latch_ns.abs());
                self.drain_present_events();
            }
        }
    }

    fn on_stats_timer(&mut self) {
        let windows = self.toplevels.len();
        let zero_copy = ahb::stats_take(self);
        let layer_frames = self.present.layer_frames_take();
        cfg::ZERO_COPY_LAST.store(zero_copy, Relaxed);
        let generated = crate::hooks::fg_stats_take();
        if self.stat_frames > 0 || self.stat_dmabuf > 0 || self.stat_shm > 0 || generated > 0 {
            let mut extra = String::new();
            if self.zero_copy || zero_copy > 0 {
                extra.push_str(&format!(" | {zero_copy} zero-copy frames"));
            }
            if layer_frames > 0 {
                extra.push_str(&format!(" | {layer_frames} layer frames"));
            }
            if generated > 0 {
                extra.push_str(&format!(" | {generated} generated frames"));
            }
            let frames = self.stat_frames + generated;
            slog!("stats", "last 10 s: {} frames on screen ({:.1} fps) | {} GPU frames from games | {} window redraws | {} windows open{}",
                  frames, frames as f64 / 10.0, self.stat_dmabuf, self.stat_shm, windows, extra);
        }
        let vp = self.present.perf_take();
        let drops = self.present.layer_drops_take();
        let (zc, ze, zn, zi) = ahb::fence_stats_take(self);
        let zf_ign = if zi > 0 { format!(", ignored {zi}") } else { String::new() };
        let fg_held = if self.perf.fg_held > 0 {
            format!(" | {} scenes held (the same picture: frame generation's presents already queued)", self.perf.fg_held)
        } else {
            String::new()
        };
        let ms = |sum: i64, n: u32| if n > 0 { sum as f64 / 1e6 / n as f64 } else { 0.0 };
        let p = &self.perf;
        if p.scenes > 0 || vp.presents > 0 || p.releases > 0 || drops > 0 {
            slog!("perf", "last 10 s: {} ticks, {} scenes, {} on screen (copy {}, zero-copy {}, layer copy {}) | \
render_scene {:.2}/{:.2} ms | base {} black kept, {} presented | acquire {:.2}/{:.2} ms | \
present {:.2}/{:.2} ms ({}) | fence wait {:.2}/{:.2} ms ({}, {} GPU release waits) | \
release {:.2}/{:.2} ms ({}, {} held) | {} pool drops | \
{} replaced unshown, {} refresh-paced | layer in flight max {} | \
present interval p99 {:.2} ms, max {:.2} ms | slot wait {:.2}/{:.2} ms ({}) | \
{} late frames, {} in flight | copy path {} | zero-copy fences: client {}, exported {}, none {}{}{}",
                p.ticks, p.scenes, self.stat_frames, p.copy_scenes, zero_copy, layer_frames,
                ms(p.scene_ns, p.scenes), p.scene_max_ns as f64 / 1e6, vp.base_kept, vp.base_presents,
                ms(vp.acquire_ns, vp.acquires), vp.acquire_max_ns as f64 / 1e6,
                ms(vp.present_ns, vp.presents), vp.present_max_ns as f64 / 1e6, vp.presents,
                ms(vp.wait_ns, vp.waits), vp.wait_max_ns as f64 / 1e6, vp.waits, vp.gpu_release_waits,
                ms(p.release_ns, p.releases), p.release_max_ns as f64 / 1e6, p.releases, p.releases_held, drops,
                p.unshown, p.refresh_paced, p.layer_in_flight_max,
                self.pi.p99_ms(), self.pi.max_ns as f64 / 1e6,
                ms(vp.slot_wait_ns, vp.slot_waits), vp.slot_wait_max_ns as f64 / 1e6, vp.slot_waits,
                p.late_frames, self.bufs.frames_in_flight.len(),
                if self.present.async_copy() { "async" } else { "sync" }, zc, ze, zn, zf_ign, fg_held);
            self.pi.reset();
            self.perf = Perf::default();
        }
        self.present.fg_debug_window();
        self.stat_frames = 0;
        self.stat_dmabuf = 0;
        self.stat_shm = 0;
        color::stats_tick();
        if cfg::switches().stats {
            self.stats.log_window();
        }
        let main_dev = self.dmabuf.main_device;
        for ci in self.clients.values_mut() {
            if !ci.asked_feedback || ci.dmabuf_buffers > 0 || ci.shm_gl_said || ci.shm_frames < 150 {
                continue;
            }
            ci.shm_gl_said = true;
            slog!("opengl", "{} asked for GPU buffers but has drawn only software (shared-memory) frames: its OpenGL fell back to software rendering, which the Wayland layer cannot draw - expect a black picture (main device {}:{})",
                  ci.name, dmabuf::dev_major(main_dev), dmabuf::dev_minor(main_dev));
        }
        self.reactor.set_timer_in(Tmr::Stats, 10_000);
    }

    fn client_connected(&mut self, client: &wayland_server::Client) {
        let pid = client.get_credentials(&self.dh).map(|c| c.pid).unwrap_or(0);
        let mut name = format!("pid {pid}");
        if let Ok(buf) = std::fs::read(format!("/proc/{pid}/cmdline")) {
            let arg0 = buf.split(|b| *b == 0).next().unwrap_or(&[]);
            let arg0 = &arg0[..arg0.len().min(255)];
            let base = match arg0.iter().rposition(|b| *b == b'\\' || *b == b'/') {
                Some(i) => &arg0[i + 1..],
                None => arg0,
            };
            if !base.is_empty() {
                let s = String::from_utf8_lossy(base).into_owned();
                name = s.chars().take(63).collect();
            }
        }
        let refresh_paced = name.starts_with("gamescope");
        slog!("program", "connected over Wayland: {} (pid {})", name, pid);
        self.clients.insert(client.id(), ClientInfo {
            pid, name, asked_feedback: false, shm_gl_said: false, declares_opaque: false, refresh_paced,
            dmabuf_buffers: 0, shm_frames: 0,
        });
    }

    fn reap_clients(&mut self) {
        let gone: Vec<ClientId> = match self.gone.lock() {
            Ok(mut g) => g.drain(..).collect(),
            Err(_) => Vec::new(),
        };
        for id in gone {
            if let Some(ci) = self.clients.get(&id) {
                slog!("program", "disconnected: {} (pid {})", ci.name, ci.pid);
                let name = ci.name.clone();
                color::client_gone(self, &name);
            }
            clipboard::client_gone(self, &id);
            self.clients.remove(&id);
        }
    }
}

/// banner_wayland_run(): the compositor thread body. Returns only on a fatal start error.
pub fn run(test_ready: Option<std::sync::mpsc::Sender<()>>) -> i32 {
    slog::open_session();
    let mut present = Presenter::new();
    if !present.ready() {
        slog::logcat_e("renderer unavailable; clients will connect but nothing is drawn");
    }
    let mut display: Display<Comp> = match Display::new() {
        Ok(d) => d,
        Err(_) => {
            slog::logcat_e("wl_display_create failed");
            return 1;
        }
    };
    let rt = std::env::var("XDG_RUNTIME_DIR").unwrap_or_default();
    if !rt.is_empty() {
        let _ = std::fs::remove_file(format!("{rt}/wayland-0"));
        let _ = std::fs::remove_file(format!("{rt}/wayland-0.lock"));
    }
    let base = if rt.is_empty() { ".".to_string() } else { rt.clone() };
    let listener = match ListeningSocket::bind_absolute(std::path::PathBuf::from(format!("{base}/wayland-0"))) {
        Ok(l) => l,
        Err(_) => {
            slog::logcat_e(&format!("add_socket(wayland-0) failed in XDG_RUNTIME_DIR={} (errno path/perms?)",
                                    if rt.is_empty() { "(null)" } else { &rt }));
            return 1;
        }
    };
    slog!("display", "Wayland compositor listening on {}/wayland-0", if rt.is_empty() { "?" } else { &rt });
    slog!("display", "{}", cfg::switches_line());

    let dh = display.handle();
    let gone = Arc::new(Mutex::new(Vec::new()));
    let mut comp = Comp {
        dh: dh.clone(),
        reactor: Reactor::new(),
        present,
        clients: HashMap::new(),
        surfaces: HashMap::new(),
        surf_order: Vec::new(),
        next_sid: 1,
        toplevels: Vec::new(),
        desktop: None,
        zorder: Vec::new(),
        dirty: false,
        last_vsync_ns: 0,
        refresh_ns: 16_666_667,
        last_vsync: host::Vsync::default(),
        scene_w: 0,
        scene_h: 0,
        desktop_w: 0,
        desktop_h: 0,
        stat_frames: 0,
        stat_dmabuf: 0,
        stat_shm: 0,
        perf: Perf::default(),
        pi: PresentIntervals::new(),
        zero_copy: cfg::ZERO_COPY.load(Relaxed),
        zero_copy_paused: 0,
        zero_copy_fx_skip_said: false,
        hud_surface: None,
        bufs: surface::Buffers::default(),
        seat: seat::SeatState::default(),
        xdg_serial: 0,
        ahb: ahb::AhbState::default(),
        bp: bpresent::PresentState::default(),
        dmabuf: dmabuf::DmabufState::default(),
        clip: clipboard::ClipState::default(),
        ti: text_input::TiState::default(),
        color: color::ColorState::default(),
        timing: timing::TimingState::default(),
        scene_state: scene::SceneState::default(),
        latch: latch::Latch::default(),
        stats: crate::stats::Stats::default(),
        content_serial: 0,
        fg_gate: crate::present::fg::FgSourceGate::default(),
        gone: gone.clone(),
    };

    surface::init_globals(&dh);
    shm::init_globals(&dh);
    output::init_globals(&dh);
    xdg::init_globals(&dh);
    dmabuf::init_globals(&dh);
    seat::init_globals(&dh);
    desktop::init_globals(&dh);
    clipboard::init(&dh);
    text_input::init(&dh);
    compat::init_globals(&dh);
    ahb::init(&mut comp);
    bpresent::init(&mut comp);
    timing::init_globals(&dh);
    color::init(&mut comp);

    cfg::DISPLAY_UP.store(true, Relaxed);
    let wake = match host::Wake::open() {
        Some(w) => w,
        None => {
            slog::logcat_e("input pipe creation failed");
            return 1;
        }
    };
    comp.reactor.add_fd(listener.as_raw_fd(), libc::POLLIN, Src::Listen);
    let display_fd = display.backend().poll_fd().as_raw_fd();
    comp.reactor.add_fd(display_fd, libc::POLLIN, Src::Display);
    comp.reactor.add_fd(wake.fd(), libc::POLLIN, Src::Wake);
    let test_fifo = crate::input::open_test_fifo(&rt);
    if let Some(f) = test_fifo.as_ref() {
        comp.reactor.add_fd(f.as_fd().as_raw_fd(), libc::POLLIN, Src::TestFifo);
    }
    let mut test_buf: Vec<u8> = Vec::new();
    comp.reactor.set_timer_in(Tmr::Stats, 10_000);
    if cfg::switches().choreographer {
        crate::present::vsync::start();
    }
    if cfg::switches().adpf {
        crate::present::adpf::start_session();
    }
    if let Some(tx) = test_ready {
        let _ = tx.send(());
    }

    loop {
        let ready = comp.reactor.wait(-1);
        for (src, revents) in ready.fds {
            match src {
                Src::Listen => {
                    while let Ok(Some(stream)) = listener.accept() {
                        let data = Arc::new(ClientState { gone: gone.clone() });
                        if let Ok(client) = display.handle().insert_client(stream, data) {
                            comp.client_connected(&client);
                        }
                    }
                }
                Src::Display => {
                    let _ = display.dispatch_clients(&mut comp);
                    comp.reap_clients();
                }
                Src::Wake => {
                    for m in wake.drain() {
                        comp.handle_msg(m);
                    }
                }
                Src::TestFifo => {
                    if let Some(f) = test_fifo.as_ref() {
                        for line in crate::input::read_test_lines(f, &mut test_buf) {
                            crate::input::test_input_line(&mut comp, &line);
                        }
                    }
                }
                Src::FrameFence => surface::retire_frames(&mut comp, false),
                Src::AhbRelease(key) => ahb::on_release_fence(&mut comp, key),
                Src::PresentFence(seq) => {
                    comp.present.present_fence_ready(seq);
                    comp.reactor.remove_fd(Src::PresentFence(seq));
                    surface::drain_presented(&mut comp);
                }
                Src::Clip(id) => clipboard::on_fd(&mut comp, id, revents),
                Src::Acquire(key) => surface::on_acquire_ready(&mut comp, key),
            }
        }
        for t in ready.timers {
            match t {
                Tmr::Fallback => {
                    if comp.dirty {
                        scene::render_scene(&mut comp);
                    }
                }
                Tmr::PaceNoOutput => scene::on_frame_timer(&mut comp),
                Tmr::Stats => comp.on_stats_timer(),
                Tmr::Release => surface::on_release_timer(&mut comp),
                Tmr::AutoActivate => seat::on_auto_activate_timer(&mut comp),
                Tmr::Clip(id) => clipboard::on_timer(&mut comp, id),
                Tmr::Timing => timing::on_timer(&mut comp),
                Tmr::Latch => scene::latch_due(&mut comp),
            }
        }
        comp.drain_present_events();
        let _ = display.flush_clients();
    }
}

impl Comp {
    /// Everything the presenter finished since the last call: retired copy-path frames, transaction
    /// completions, release fences.
    pub fn drain_present_events(&mut self) {
        surface::drain_retired(self);
        surface::drain_presented(self);
        if let Some(fd) = self.present.frame_wait_fd_changed() {
            match fd {
                Some(raw) => self.reactor.add_fd(raw, libc::POLLIN, Src::FrameFence),
                None => self.reactor.remove_fd(Src::FrameFence),
            }
        }
        let fences: Vec<(u64, i32)> = self.present.take_fence_watches();
        for (seq, fd) in fences {
            self.reactor.add_fd(fd, libc::POLLIN, Src::PresentFence(seq));
        }
    }
}

/// Keep an owned fd alive in a holder the reactor can name.
pub struct FdHold(pub OwnedFd);
