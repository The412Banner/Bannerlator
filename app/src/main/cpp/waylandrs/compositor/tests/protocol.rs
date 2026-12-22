//! End-to-end protocol test: the real compositor event loop on a temp socket (BWL_TEST_FAKE_OUTPUT: no GPU,
//! every scene "presents" and retires at once) driven by a wayland-client. One test function, sections in
//! order, because the server keeps process-wide state.

use std::os::fd::{AsFd, AsRawFd, FromRawFd, OwnedFd};
use std::os::unix::net::UnixStream;
use std::time::{Duration, Instant};

use bwl_proto::client::banner_present::{banner_present_manager_v1, banner_present_swapchain_v1};
use wayland_client::protocol::{
    wl_buffer, wl_callback, wl_compositor, wl_keyboard, wl_output, wl_registry, wl_seat, wl_shm, wl_shm_pool, wl_surface,
};
use wayland_client::{Connection, Dispatch, EventQueue, QueueHandle, WEnum};
use wayland_protocols::wp::commit_timing::v1::client::{wp_commit_timer_v1, wp_commit_timing_manager_v1};
use wayland_protocols::wp::fifo::v1::client::{wp_fifo_manager_v1, wp_fifo_v1};
use wayland_protocols::wp::linux_dmabuf::zv1::client::{zwp_linux_dmabuf_feedback_v1, zwp_linux_dmabuf_v1};
use wayland_protocols::wp::presentation_time::client::{wp_presentation, wp_presentation_feedback};
use wayland_protocols::wp::viewporter::client::{wp_viewport, wp_viewporter};
use wayland_protocols::xdg::shell::client::{xdg_surface, xdg_toplevel, xdg_wm_base};

#[derive(Default)]
struct St {
    globals: Vec<(u32, String, u32)>,
    log: Vec<String>,
    /// banner_present events with their arrival time: (image, has_fence, when), (present id, flags, when).
    bp_released: Vec<(u32, u32, Instant)>,
    bp_presented: Vec<(u32, u32, Instant)>,
}

impl St {
    fn has(&self, s: &str) -> bool {
        self.log.iter().any(|l| l.starts_with(s))
    }
    fn count(&self, s: &str) -> usize {
        self.log.iter().filter(|l| l.starts_with(s)).count()
    }
    fn version(&self, iface: &str) -> Option<u32> {
        self.globals.iter().find(|g| g.1 == iface).map(|g| g.2)
    }
    fn name(&self, iface: &str) -> u32 {
        self.globals.iter().find(|g| g.1 == iface).map(|g| g.0).unwrap_or(0)
    }
}

impl Dispatch<wl_registry::WlRegistry, ()> for St {
    fn event(st: &mut St, _: &wl_registry::WlRegistry, ev: wl_registry::Event, _: &(), _: &Connection, _: &QueueHandle<St>) {
        if let wl_registry::Event::Global { name, interface, version } = ev {
            st.globals.push((name, interface, version));
        }
    }
}

macro_rules! quiet {
    ($($t:ty),*) => { $(
        impl Dispatch<$t, ()> for St {
            fn event(_: &mut St, _: &$t, _: <$t as wayland_client::Proxy>::Event, _: &(), _: &Connection, _: &QueueHandle<St>) {}
        }
    )* };
}
quiet!(wl_compositor::WlCompositor, wl_shm_pool::WlShmPool, wp_fifo_manager_v1::WpFifoManagerV1, wp_fifo_v1::WpFifoV1,
       wp_commit_timing_manager_v1::WpCommitTimingManagerV1, wp_commit_timer_v1::WpCommitTimerV1, zwp_linux_dmabuf_v1::ZwpLinuxDmabufV1,
       wl_surface::WlSurface, xdg_toplevel::XdgToplevel, wp_viewporter::WpViewporter, wp_viewport::WpViewport);

impl Dispatch<wl_shm::WlShm, ()> for St {
    fn event(st: &mut St, _: &wl_shm::WlShm, ev: wl_shm::Event, _: &(), _: &Connection, _: &QueueHandle<St>) {
        if let wl_shm::Event::Format { format } = ev {
            st.log.push(format!("shm.format {:?}", format));
        }
    }
}
impl Dispatch<wl_output::WlOutput, ()> for St {
    fn event(st: &mut St, _: &wl_output::WlOutput, ev: wl_output::Event, _: &(), _: &Connection, _: &QueueHandle<St>) {
        match ev {
            wl_output::Event::Mode { width, height, refresh, .. } => st.log.push(format!("output.mode {width}x{height}@{refresh}")),
            wl_output::Event::Name { name } => st.log.push(format!("output.name {name}")),
            wl_output::Event::Done => st.log.push("output.done".into()),
            _ => {}
        }
    }
}
impl Dispatch<wl_buffer::WlBuffer, u32> for St {
    fn event(st: &mut St, _: &wl_buffer::WlBuffer, ev: wl_buffer::Event, id: &u32, _: &Connection, _: &QueueHandle<St>) {
        if let wl_buffer::Event::Release = ev {
            st.log.push(format!("buffer.release {id}"));
        }
    }
}
impl Dispatch<wl_callback::WlCallback, u32> for St {
    fn event(st: &mut St, _: &wl_callback::WlCallback, ev: wl_callback::Event, id: &u32, _: &Connection, _: &QueueHandle<St>) {
        if let wl_callback::Event::Done { .. } = ev {
            st.log.push(format!("frame.done {id}"));
        }
    }
}
impl Dispatch<xdg_wm_base::XdgWmBase, ()> for St {
    fn event(_: &mut St, b: &xdg_wm_base::XdgWmBase, ev: xdg_wm_base::Event, _: &(), _: &Connection, _: &QueueHandle<St>) {
        if let xdg_wm_base::Event::Ping { serial } = ev {
            b.pong(serial);
        }
    }
}
impl Dispatch<xdg_surface::XdgSurface, ()> for St {
    fn event(st: &mut St, xs: &xdg_surface::XdgSurface, ev: xdg_surface::Event, _: &(), _: &Connection, _: &QueueHandle<St>) {
        if let xdg_surface::Event::Configure { serial } = ev {
            xs.ack_configure(serial);
            st.log.push("xdg_surface.configure".into());
        }
    }
}
impl Dispatch<xdg_toplevel::XdgToplevel, u32> for St {
    fn event(st: &mut St, _: &xdg_toplevel::XdgToplevel, ev: xdg_toplevel::Event, _: &u32, _: &Connection, _: &QueueHandle<St>) {
        if let xdg_toplevel::Event::Configure { width, height, states } = ev {
            let s: Vec<u32> = states.chunks_exact(4).map(|c| u32::from_ne_bytes([c[0], c[1], c[2], c[3]])).collect();
            st.log.push(format!("toplevel.configure {width}x{height} {s:?}"));
        }
    }
}
impl Dispatch<wp_presentation::WpPresentation, ()> for St {
    fn event(st: &mut St, _: &wp_presentation::WpPresentation, ev: wp_presentation::Event, _: &(), _: &Connection, _: &QueueHandle<St>) {
        if let wp_presentation::Event::ClockId { clk_id } = ev {
            st.log.push(format!("presentation.clock {clk_id}"));
        }
    }
}
impl Dispatch<wp_presentation_feedback::WpPresentationFeedback, u32> for St {
    fn event(st: &mut St, _: &wp_presentation_feedback::WpPresentationFeedback, ev: wp_presentation_feedback::Event, id: &u32, _: &Connection, _: &QueueHandle<St>) {
        match ev {
            wp_presentation_feedback::Event::Presented { refresh, .. } => st.log.push(format!("feedback.presented {id} {refresh}")),
            wp_presentation_feedback::Event::Discarded => st.log.push(format!("feedback.discarded {id}")),
            _ => {}
        }
    }
}
impl Dispatch<wl_seat::WlSeat, ()> for St {
    fn event(st: &mut St, _: &wl_seat::WlSeat, ev: wl_seat::Event, _: &(), _: &Connection, _: &QueueHandle<St>) {
        match ev {
            wl_seat::Event::Capabilities { capabilities } => st.log.push(format!("seat.caps {:?}", capabilities)),
            wl_seat::Event::Name { name } => st.log.push(format!("seat.name {name}")),
            _ => {}
        }
    }
}
impl Dispatch<wl_keyboard::WlKeyboard, ()> for St {
    fn event(st: &mut St, _: &wl_keyboard::WlKeyboard, ev: wl_keyboard::Event, _: &(), _: &Connection, _: &QueueHandle<St>) {
        match ev {
            wl_keyboard::Event::Keymap { size, .. } => st.log.push(format!("kb.keymap {size}")),
            wl_keyboard::Event::RepeatInfo { rate, delay } => st.log.push(format!("kb.repeat {rate} {delay}")),
            wl_keyboard::Event::Enter { .. } => st.log.push("kb.enter".into()),
            wl_keyboard::Event::Key { key, state, .. } => st.log.push(format!("kb.key {key} {:?}", state)),
            wl_keyboard::Event::Modifiers { mods_depressed, .. } => st.log.push(format!("kb.mods {mods_depressed}")),
            _ => {}
        }
    }
}
impl Dispatch<zwp_linux_dmabuf_feedback_v1::ZwpLinuxDmabufFeedbackV1, ()> for St {
    fn event(st: &mut St, _: &zwp_linux_dmabuf_feedback_v1::ZwpLinuxDmabufFeedbackV1, ev: zwp_linux_dmabuf_feedback_v1::Event, _: &(), _: &Connection, _: &QueueHandle<St>) {
        match ev {
            zwp_linux_dmabuf_feedback_v1::Event::FormatTable { size, .. } => st.log.push(format!("dmabuf.table {size}")),
            zwp_linux_dmabuf_feedback_v1::Event::MainDevice { .. } => st.log.push("dmabuf.main_device".into()),
            zwp_linux_dmabuf_feedback_v1::Event::TrancheFormats { indices } => st.log.push(format!("dmabuf.tranche {}", indices.len() / 2)),
            zwp_linux_dmabuf_feedback_v1::Event::Done => st.log.push("dmabuf.done".into()),
            _ => {}
        }
    }
}
impl Dispatch<banner_present_manager_v1::BannerPresentManagerV1, ()> for St {
    fn event(st: &mut St, _: &banner_present_manager_v1::BannerPresentManagerV1, ev: banner_present_manager_v1::Event, _: &(), _: &Connection, _: &QueueHandle<St>) {
        match ev {
            banner_present_manager_v1::Event::Display { width, height, refresh_ns, flags } => st.log.push(format!("bp.display {width}x{height} {refresh_ns} {flags}")),
            banner_present_manager_v1::Event::ZeroCopy { enabled } => st.log.push(format!("bp.zero_copy {enabled}")),
            _ => {}
        }
    }
}
impl Dispatch<banner_present_swapchain_v1::BannerPresentSwapchainV1, ()> for St {
    fn event(st: &mut St, _: &banner_present_swapchain_v1::BannerPresentSwapchainV1, ev: banner_present_swapchain_v1::Event, _: &(), _: &Connection, _: &QueueHandle<St>) {
        match ev {
            banner_present_swapchain_v1::Event::Release { image, has_fence, release_fence } => {
                drop(release_fence);
                st.log.push(format!("bp.release {image} {has_fence}"));
                st.bp_released.push((image, has_fence, Instant::now()));
            }
            banner_present_swapchain_v1::Event::Presented { present_id_lo, flags, refresh_ns, .. } => {
                let f = match flags {
                    WEnum::Value(v) => v.bits(),
                    WEnum::Unknown(v) => v,
                };
                st.log.push(format!("bp.presented {present_id_lo} {f} {refresh_ns}"));
                st.bp_presented.push((present_id_lo, f, Instant::now()));
            }
            banner_present_swapchain_v1::Event::Vsync { interval_ns, .. } => st.log.push(format!("bp.vsync {interval_ns}")),
            banner_present_swapchain_v1::Event::Retired { .. } => st.log.push("bp.retired".into()),
            banner_present_swapchain_v1::Event::Configure { width, height } => st.log.push(format!("bp.configure {width}x{height}")),
            _ => {}
        }
    }
}

fn pump(conn: &Connection, q: &mut EventQueue<St>, st: &mut St, ms: u64, until: impl Fn(&St) -> bool) -> bool {
    let end = Instant::now() + Duration::from_millis(ms);
    loop {
        let _ = q.dispatch_pending(st);
        if until(st) {
            return true;
        }
        let _ = conn.flush();
        let Some(guard) = q.prepare_read() else { continue };
        let left = end.saturating_duration_since(Instant::now());
        if left.is_zero() {
            drop(guard);
            let _ = q.dispatch_pending(st);
            return until(st);
        }
        let mut p = libc::pollfd { fd: guard.connection_fd().as_raw_fd(), events: libc::POLLIN, revents: 0 };
        // SAFETY: one valid pollfd.
        let r = unsafe { libc::poll(&mut p, 1, left.as_millis().min(50) as i32) };
        if r > 0 {
            let _ = guard.read();
        } else {
            drop(guard);
        }
    }
}

fn memfd(size: usize) -> OwnedFd {
    // SAFETY: memfd_create with a static name, then ftruncate our fd.
    unsafe {
        let fd = libc::syscall(libc::SYS_memfd_create, c"test".as_ptr(), libc::MFD_CLOEXEC) as i32;
        assert!(fd >= 0);
        assert_eq!(libc::ftruncate(fd, size as i64), 0);
        OwnedFd::from_raw_fd(fd)
    }
}

/// A "signalled fence": a pipe read end with a byte waiting (poll says readable).
fn ready_fence() -> OwnedFd {
    let mut p = [0i32; 2];
    // SAFETY: pipe + one byte write into our own pipe.
    unsafe {
        assert_eq!(libc::pipe2(p.as_mut_ptr(), libc::O_CLOEXEC), 0);
        libc::write(p[1], b"x".as_ptr() as *const libc::c_void, 1);
        libc::close(p[1]);
        OwnedFd::from_raw_fd(p[0])
    }
}

/// The AHB socket of add_image: the host build reads only "something is there".
fn ahb_socket() -> OwnedFd {
    let (a, b) = UnixStream::pair().expect("socketpair");
    use std::io::Write;
    let mut a2 = a;
    let _ = a2.write_all(b"h");
    std::mem::forget(a2);
    OwnedFd::from(b)
}

fn vsync() {
    bannerwayland_rs::host::post(bannerwayland_rs::host::Msg::Vsync(bannerwayland_rs::host::Vsync {
        frame_time_ns: bwl_common::time::now_ns() as i64, ..Default::default()
    }));
}

#[test]
fn compositor_end_to_end() {
    let dir = std::env::temp_dir().join(format!("bwl-test-{}", std::process::id()));
    let _ = std::fs::create_dir_all(&dir);
    std::fs::write(dir.join("keymap.xkb"), b"xkb_keymap { };\n").expect("keymap");
    std::env::set_var("XDG_RUNTIME_DIR", &dir);
    std::env::set_var("BWL_TEST_FAKE_OUTPUT", "1");
    bannerwayland_rs::slog::set_dir(Some(dir.to_str().unwrap_or(".")));
    let (tx, rx) = std::sync::mpsc::channel();
    std::thread::spawn(move || bannerwayland_rs::server::run(Some(tx)));
    rx.recv_timeout(Duration::from_secs(10)).expect("server up");

    let stream = UnixStream::connect(dir.join("wayland-0")).expect("connect wayland-0");
    let conn = Connection::from_socket(stream).expect("connection");
    let mut q: EventQueue<St> = conn.new_event_queue();
    let qh = q.handle();
    let reg = conn.display().get_registry(&qh, ());
    let mut st = St::default();
    q.roundtrip(&mut st).expect("roundtrip");

    // ---- globals and versions (Classic + the Rust engine's additions)
    for (iface, v) in [("wl_compositor", 6), ("wl_subcompositor", 1), ("wp_viewporter", 1), ("wl_shm", 1), ("wl_output", 4),
                       ("xdg_wm_base", 6), ("zwp_linux_dmabuf_v1", 5), ("wl_seat", 9), ("banner_desktop_v1", 2), ("wp_presentation", 2),
                       ("zwp_pointer_constraints_v1", 1), ("zwp_relative_pointer_manager_v1", 1), ("xdg_toplevel_icon_manager_v1", 1),
                       ("banner_present_manager_v1", 1), ("wp_fifo_manager_v1", 1), ("wp_commit_timing_manager_v1", 1),
                       ("zxdg_output_manager_v1", 3), ("wp_fractional_scale_manager_v1", 1),
                       ("wp_single_pixel_buffer_manager_v1", 1), ("wp_alpha_modifier_v1", 1), ("wp_content_type_manager_v1", 1),
                       ("wp_pointer_warp_v1", 1), ("wl_fixes", 1)] {
        assert_eq!(st.version(iface), Some(v), "global {iface}");
    }
    assert_eq!(st.version("banner_ahb_v1"), None, "no display layer on the host: banner_ahb_v1 must not be advertised");
    assert_eq!(st.version("wp_cursor_shape_manager_v1"), None,
               "cursor-shape is off by default (BANNER_WLRS_CURSOR_SHAPE=1): Wine sends cursor images, as with Classic");

    let comp: wl_compositor::WlCompositor = reg.bind(st.name("wl_compositor"), 6, &qh, ());
    let shm: wl_shm::WlShm = reg.bind(st.name("wl_shm"), 1, &qh, ());
    let wm: xdg_wm_base::XdgWmBase = reg.bind(st.name("xdg_wm_base"), 3, &qh, ());
    let pres: wp_presentation::WpPresentation = reg.bind(st.name("wp_presentation"), 2, &qh, ());
    let seat: wl_seat::WlSeat = reg.bind(st.name("wl_seat"), 9, &qh, ());
    let _out: wl_output::WlOutput = reg.bind(st.name("wl_output"), 4, &qh, ());
    let dmabuf: zwp_linux_dmabuf_v1::ZwpLinuxDmabufV1 = reg.bind(st.name("zwp_linux_dmabuf_v1"), 4, &qh, ());
    q.roundtrip(&mut st).expect("roundtrip");
    assert!(st.has("shm.format Value(Argb8888)") && st.has("shm.format Value(Xrgb8888)"));
    assert!(st.has("presentation.clock 1"), "CLOCK_MONOTONIC");
    assert!(st.has("seat.name bannerlator-seat"));
    assert!(st.has("output.mode 1920x1080@60000") && st.has("output.name Bannerlator-1") && st.has("output.done"));

    // ---- dma-buf feedback v4: format table + one tranche + done
    let _fb = dmabuf.get_default_feedback(&qh, ());
    q.roundtrip(&mut st).expect("roundtrip");
    assert!(st.has("dmabuf.done"));

    // ---- xdg handshake: configure at once with ACTIVATED
    let surf = comp.create_surface(&qh, ());
    let xs = wm.get_xdg_surface(&surf, &qh, ());
    let tl = xs.get_toplevel(&qh, 1u32);
    tl.set_title("test window".into());
    q.roundtrip(&mut st).expect("roundtrip");
    assert!(st.log.iter().any(|l| l.starts_with("toplevel.configure 0x0") && l.contains('4')), "ACTIVATED state: {:?}", st.log);
    assert!(st.has("xdg_surface.configure"));

    // ---- keyboard: keymap from $XDG_RUNTIME_DIR/keymap.xkb + repeat info
    let _kb = seat.get_keyboard(&qh, ());
    q.roundtrip(&mut st).expect("roundtrip");
    assert!(st.has("kb.keymap 16") && st.has("kb.repeat 25 500"), "{:?}", st.log);

    // ---- shm commit: released at once, maps the window, frame callback + presentation feedback answered
    let (w, h) = (320i32, 240i32);
    let fd = memfd((w * h * 4 * 2) as usize);
    let pool = shm.create_pool(fd.as_fd(), w * h * 4 * 2, &qh, ());
    let b1 = pool.create_buffer(0, w, h, w * 4, wl_shm::Format::Xrgb8888, &qh, 1u32);
    surf.attach(Some(&b1), 0, 0);
    surf.frame(&qh, 10u32);
    let _f1 = pres.feedback(&surf, &qh, 100u32);
    surf.commit();
    assert!(pump(&conn, &mut q, &mut st, 2000, |s| s.has("frame.done 10") && s.has("buffer.release 1")), "{:?}", st.log);
    assert!(pump(&conn, &mut q, &mut st, 2000, |s| s.has("feedback.presented 100")), "{:?}", st.log);
    assert!(st.has("kb.enter"), "a new 320x240 window takes keyboard focus");

    // replaced before any scene: the old content's feedback is discarded
    let b2 = pool.create_buffer(w * h * 4, w, h, w * 4, wl_shm::Format::Xrgb8888, &qh, 2u32);
    let _f2 = pres.feedback(&surf, &qh, 101u32);
    surf.attach(Some(&b2), 0, 0);
    surf.commit();
    let _f3 = pres.feedback(&surf, &qh, 102u32);
    surf.attach(Some(&b1), 0, 0);
    surf.commit();
    assert!(pump(&conn, &mut q, &mut st, 2000, |s| s.has("feedback.discarded 101") && s.has("feedback.presented 102")), "{:?}", st.log);

    // ---- input from Java: a key reaches the focused window
    bannerwayland_rs::host::post(bannerwayland_rs::host::Msg::Key { evdev: 30, state: 1 });
    bannerwayland_rs::host::post(bannerwayland_rs::host::Msg::Key { evdev: 42, state: 1 });
    assert!(pump(&conn, &mut q, &mut st, 2000, |s| s.has("kb.key 30 Value(Pressed)") && s.has("kb.mods 1")), "{:?}", st.log);

    // ---- wp_fifo_v1: a commit that waits on the barrier is held until a refresh
    let fifo_mgr: wp_fifo_manager_v1::WpFifoManagerV1 = reg.bind(st.name("wp_fifo_manager_v1"), 1, &qh, ());
    let fifo = fifo_mgr.get_fifo(&surf, &qh, ());
    fifo.set_barrier();
    surf.attach(Some(&b2), 0, 0);
    surf.frame(&qh, 20u32);
    surf.commit();
    q.roundtrip(&mut st).expect("roundtrip");
    fifo.wait_barrier();
    fifo.set_barrier();
    surf.attach(Some(&b1), 0, 0);
    surf.frame(&qh, 21u32);
    surf.commit();
    assert!(pump(&conn, &mut q, &mut st, 1000, |s| s.has("frame.done 20")), "{:?}", st.log);
    assert!(!pump(&conn, &mut q, &mut st, 300, |s| s.has("frame.done 21")), "the held commit must not apply before a refresh");
    vsync();
    assert!(pump(&conn, &mut q, &mut st, 2000, |s| s.has("frame.done 21")), "{:?}", st.log);
    fifo.destroy();

    // ---- wp_commit_timing_v1: a commit with a target 150 ms ahead applies after it
    let ct_mgr: wp_commit_timing_manager_v1::WpCommitTimingManagerV1 = reg.bind(st.name("wp_commit_timing_manager_v1"), 1, &qh, ());
    let timer = ct_mgr.get_timer(&surf, &qh, ());
    let target = bwl_common::time::now_ns() + 150_000_000;
    let sec = target / 1_000_000_000;
    timer.set_timestamp((sec >> 32) as u32, sec as u32, (target % 1_000_000_000) as u32);
    surf.attach(Some(&b2), 0, 0);
    surf.frame(&qh, 30u32);
    surf.commit();
    assert!(!pump(&conn, &mut q, &mut st, 60, |s| s.has("frame.done 30")), "held until its target time");
    assert!(pump(&conn, &mut q, &mut st, 2000, |s| s.has("frame.done 30")), "{:?}", st.log);
    assert!(bwl_common::time::now_ns() + 20_000_000 >= target, "applied no earlier than its target (minus half a refresh)");

    // ---- banner_present_v1: display + zero_copy at bind; add_image x3; presents, releases, presented, vsync
    let bpm: banner_present_manager_v1::BannerPresentManagerV1 = reg.bind(st.name("banner_present_manager_v1"), 1, &qh, ());
    q.roundtrip(&mut st).expect("roundtrip");
    assert!(st.has("bp.display 1920x1080 16666666 0") && st.has("bp.zero_copy 0"), "{:?}", st.log);
    let s2 = comp.create_surface(&qh, ());
    let xs2 = wm.get_xdg_surface(&s2, &qh, ());
    let _tl2 = xs2.get_toplevel(&qh, 2u32);
    // Shown at 1280x720 (the largest window = the scene) while its images are 640x360: configure asks for 1280x720.
    let vpr: wp_viewporter::WpViewporter = reg.bind(st.name("wp_viewporter"), 1, &qh, ());
    let vp = vpr.get_viewport(&s2, &qh, ());
    vp.set_destination(1280, 720);
    s2.commit();
    let sc = bpm.get_swapchain(&s2, &qh, ());
    let hud0 = bannerwayland_rs::jni::up::GAME_FRAMES.load(std::sync::atomic::Ordering::Relaxed);
    for _ in 0..3 {
        let sock = ahb_socket();
        sc.add_image(sock.as_fd(), 640, 360, 1, 0, 0x300);
    }
    sc.pace(1);
    let f = ready_fence();
    sc.present(0, 0, 1, f.as_fd(), 0, 0, banner_present_swapchain_v1::Mode::Mailbox);
    assert!(pump(&conn, &mut q, &mut st, 2000, |s| s.has("bp.presented 1 ")), "{:?}", st.log);
    let f = ready_fence();
    sc.present(1, 0, 2, f.as_fd(), 0, 0, banner_present_swapchain_v1::Mode::Mailbox);
    assert!(pump(&conn, &mut q, &mut st, 2000, |s| s.has("bp.presented 2 ") && s.has("bp.release 0 0")), "{:?}", st.log);
    // two mailbox presents before a scene: the first is discarded (flag 4) and its image released
    let f = ready_fence();
    sc.present(2, 0, 3, f.as_fd(), 0, 0, banner_present_swapchain_v1::Mode::Mailbox);
    let f = ready_fence();
    sc.present(0, 0, 4, f.as_fd(), 0, 0, banner_present_swapchain_v1::Mode::Mailbox);
    assert!(pump(&conn, &mut q, &mut st, 2000, |s| s.has("bp.presented 3 4 ") && s.has("bp.presented 4 ")), "{:?}", st.log);
    // FIFO: latched at the next refresh; pacing clients get vsync events
    let f = ready_fence();
    sc.present(1, 0, 5, f.as_fd(), 0, 0, banner_present_swapchain_v1::Mode::Fifo);
    q.roundtrip(&mut st).expect("roundtrip");
    assert!(!st.has("bp.presented 5 "), "a FIFO present waits for the next refresh");
    vsync();
    assert!(pump(&conn, &mut q, &mut st, 2000, |s| s.has("bp.presented 5 ") && s.has("bp.vsync ")), "{:?}", st.log);
    // presents of one swapchain are answered in present order
    let order: Vec<u32> = st.log.iter().filter_map(|l| l.strip_prefix("bp.presented ")).filter_map(|r| r.split(' ').next()?.parse().ok()).collect();
    assert_eq!(order, vec![1, 2, 3, 4, 5], "presented order");
    assert_eq!(st.count("bp.presented 3 4 "), 1);
    // The HUD counts every present of its window (no wl_surface.commit on this path): 5 presents, 5 frames.
    let hud = bannerwayland_rs::jni::up::GAME_FRAMES.load(std::sync::atomic::Ordering::Relaxed) - hud0;
    assert_eq!(hud, 5, "HUD game frames for 5 banner_present presents");
    assert!(st.has("bp.configure 1280x720"), "{:?}", st.log);
    assert_eq!(st.count("bp.configure "), 1, "configure once per change");
    sc.destroy();
    q.roundtrip(&mut st).expect("roundtrip");

    // ---- FIFO overflow: the dropped present is discarded and its image comes back WITH its acquire fence
    let s3 = comp.create_surface(&qh, ());
    let xs3 = wm.get_xdg_surface(&s3, &qh, ());
    let _tl3 = xs3.get_toplevel(&qh, 3u32);
    s3.commit();
    let sc3 = bpm.get_swapchain(&s3, &qh, ());
    for _ in 0..2 {
        let sock = ahb_socket();
        sc3.add_image(sock.as_fd(), 320, 200, 1, 0, 0x300);
    }
    q.roundtrip(&mut st).expect("roundtrip");
    let before = st.log.len();
    for (img, id) in [(0u32, 20u32), (1, 21), (0, 22)] {
        let f = ready_fence();
        sc3.present(img, 0, id, f.as_fd(), 0, 0, banner_present_swapchain_v1::Mode::Fifo);
    }
    assert!(pump(&conn, &mut q, &mut st, 2000, |s| s.has("bp.presented 20 4 ")), "{:?}", st.log);
    assert!(st.log[before..].iter().any(|l| l == "bp.release 0 1"), "the dropped image is released with a fence: {:?}", &st.log[before..]);
    sc3.destroy();
    q.roundtrip(&mut st).expect("roundtrip");

    // ---- wl_surface.frame on banner_present: Mesa's EGL (OpenGL with vsync on) asks for a frame callback before
    // each present and waits for it before the next one. A present commits the surface, so it answers the
    // callback; nobody sends wl_surface.commit here.
    let s6 = comp.create_surface(&qh, ());
    let xs6 = wm.get_xdg_surface(&s6, &qh, ());
    let _tl6 = xs6.get_toplevel(&qh, 6u32);
    s6.commit();
    let sc6 = bpm.get_swapchain(&s6, &qh, ());
    for _ in 0..2 {
        let sock = ahb_socket();
        sc6.add_image(sock.as_fd(), 320, 200, 1, 0, 0x300);
    }
    q.roundtrip(&mut st).expect("roundtrip");
    let _c = s6.frame(&qh, 60u32);
    let f = ready_fence();
    sc6.present(0, 0, 60, f.as_fd(), 0, 0, banner_present_swapchain_v1::Mode::Mailbox);
    q.roundtrip(&mut st).expect("roundtrip");
    vsync();
    assert!(pump(&conn, &mut q, &mut st, 2000, |s| s.has("frame.done 60")), "mailbox present answers its frame callback: {:?}", st.log);
    // FIFO: answered when the present goes up at a refresh, not before.
    let _c = s6.frame(&qh, 61u32);
    let f = ready_fence();
    sc6.present(1, 0, 61, f.as_fd(), 0, 0, banner_present_swapchain_v1::Mode::Fifo);
    pump(&conn, &mut q, &mut st, 60, |s| s.has("frame.done 61"));
    assert!(!st.has("frame.done 61"), "a queued FIFO present is not on screen yet");
    vsync();
    assert!(pump(&conn, &mut q, &mut st, 2000, |s| s.has("frame.done 61")), "FIFO present answers its frame callback: {:?}", st.log);
    // Presents dropped from an overfull FIFO queue still answer theirs.
    for (img, id) in [(0u32, 62u32), (1, 63), (0, 64)] {
        let _c = s6.frame(&qh, id);
        let f = ready_fence();
        sc6.present(img, 0, id, f.as_fd(), 0, 0, banner_present_swapchain_v1::Mode::Fifo);
    }
    q.roundtrip(&mut st).expect("roundtrip");
    vsync();
    assert!(pump(&conn, &mut q, &mut st, 2000, |s| s.has("frame.done 62")), "a dropped present answers its frame callback: {:?}", st.log);
    // The swapchain is rebuilt (resize) while presents are queued: their callbacks are answered, or the client
    // would wait for them before its first present on the new swapchain.
    let sc7 = bpm.get_swapchain(&s6, &qh, ());
    sc6.destroy();
    q.roundtrip(&mut st).expect("roundtrip");
    vsync();
    assert!(pump(&conn, &mut q, &mut st, 2000, |s| s.has("frame.done 63") && s.has("frame.done 64")), "queued presents of a replaced swapchain answer theirs: {:?}", st.log);
    for id in 60..=64 {
        assert_eq!(st.count(&format!("frame.done {id}")), 1, "callback {id} fires once");
    }
    sc7.destroy();
    q.roundtrip(&mut st).expect("roundtrip");

    // ---- FPS limit on banner_present: every release goes out on the limiter's cadence, fence kept
    bannerwayland_rs::cfg::FPS_LIMIT.store(30, std::sync::atomic::Ordering::Relaxed);
    let s4 = comp.create_surface(&qh, ());
    let xs4 = wm.get_xdg_surface(&s4, &qh, ());
    let _tl4 = xs4.get_toplevel(&qh, 4u32);
    s4.commit();
    let sc4 = bpm.get_swapchain(&s4, &qh, ());
    for _ in 0..3 {
        let sock = ahb_socket();
        sc4.add_image(sock.as_fd(), 320, 200, 1, 0, 0x300);
    }
    q.roundtrip(&mut st).expect("roundtrip");
    // Mailbox presents whose acquire fences have not signalled: each newer one replaces the waiting one,
    // which is discarded. The discarded images come back WITH their fences, one per limiter interval
    // (33 ms at 30 fps), not all at once.
    let rel0 = st.bp_released.len();
    let mut unsignalled = Vec::new();
    for (img, id) in [(0u32, 40u32), (1, 41), (2, 42)] {
        let mut p = [0i32; 2];
        // SAFETY: a pipe nobody writes: a fence that never signals.
        unsafe { assert_eq!(libc::pipe2(p.as_mut_ptr(), libc::O_CLOEXEC), 0) };
        // SAFETY: both ends are ours.
        let (r, w) = unsafe { (OwnedFd::from_raw_fd(p[0]), OwnedFd::from_raw_fd(p[1])) };
        sc4.present(img, 0, id, r.as_fd(), 0, 0, banner_present_swapchain_v1::Mode::Mailbox);
        unsignalled.push((r, w));
    }
    assert!(pump(&conn, &mut q, &mut st, 2000, |s| s.bp_released.len() >= rel0 + 2), "{:?}", st.log);
    let rel = st.bp_released[rel0..].to_vec();
    assert_eq!((rel[0].0, rel[0].1, rel[1].0, rel[1].1), (0, 1, 1, 1), "discarded images 0 and 1 come back with their fences: {rel:?}");
    let gap = rel[1].2.duration_since(rel[0].2);
    assert!(gap >= Duration::from_millis(25), "the second discard waits for the next limiter slot (33 ms), got {gap:?}");
    assert!(st.has("bp.presented 40 4 ") && st.has("bp.presented 41 4 "), "{:?}", st.log);
    sc4.destroy();
    drop(unsignalled);
    q.roundtrip(&mut st).expect("roundtrip");

    // FIFO on a 120 Hz panel (fake vsyncs every 8.3 ms) with a 30 cap: the game gets one image back per
    // interval, so about 30 presents a second reach the screen - not 120.
    let s5 = comp.create_surface(&qh, ());
    let xs5 = wm.get_xdg_surface(&s5, &qh, ());
    let _tl5 = xs5.get_toplevel(&qh, 5u32);
    s5.commit();
    let sc5 = bpm.get_swapchain(&s5, &qh, ());
    for _ in 0..3 {
        let sock = ahb_socket();
        sc5.add_image(sock.as_fd(), 320, 200, 1, 0, 0x300);
    }
    q.roundtrip(&mut st).expect("roundtrip");
    let stop = std::sync::Arc::new(std::sync::atomic::AtomicBool::new(false));
    let ticker = {
        let stop = stop.clone();
        std::thread::spawn(move || {
            while !stop.load(std::sync::atomic::Ordering::Relaxed) {
                vsync();
                std::thread::sleep(Duration::from_nanos(8_333_333));
            }
        })
    };
    let (rel5, pres5) = (st.bp_released.len(), st.bp_presented.len());
    let mut next_id = 100u32;
    let mut free: Vec<u32> = vec![0, 1, 2];
    let mut seen = rel5;
    let t0 = Instant::now();
    while t0.elapsed() < Duration::from_millis(1600) {
        for img in free.drain(..) {
            let f = ready_fence();
            sc5.present(img, 0, next_id, f.as_fd(), 0, 0, banner_present_swapchain_v1::Mode::Fifo);
            next_id += 1;
        }
        pump(&conn, &mut q, &mut st, 20, |s| s.bp_released.len() > seen);
        for r in &st.bp_released[seen..] {
            free.push(r.0);
        }
        seen = st.bp_released.len();
    }
    stop.store(true, std::sync::atomic::Ordering::Relaxed);
    let _ = ticker.join();
    bannerwayland_rs::cfg::FPS_LIMIT.store(0, std::sync::atomic::Ordering::Relaxed);
    // The last second, after the start-up burst of the first three images.
    let from = t0 + Duration::from_millis(500);
    let to = t0 + Duration::from_millis(1500);
    let shown = st.bp_presented[pres5..].iter().filter(|p| p.1 & 4 == 0 && p.2 >= from && p.2 < to).count();
    let released = st.bp_released[rel5..].iter().filter(|r| r.2 >= from && r.2 < to).count();
    assert!((24..=36).contains(&shown), "30 fps cap on 120 Hz FIFO: {shown} presents shown in 1 s");
    assert!((24..=36).contains(&released), "30 fps cap: {released} images back in 1 s");
    sc5.destroy();
    q.roundtrip(&mut st).expect("roundtrip");

    // ---- a client that hits a protocol error is cut off; the server and other clients carry on
    {
        let bad = UnixStream::connect(dir.join("wayland-0")).expect("connect");
        let bconn = Connection::from_socket(bad).expect("connection");
        let mut bq: EventQueue<St> = bconn.new_event_queue();
        let bqh = bq.handle();
        let breg = bconn.display().get_registry(&bqh, ());
        let mut bst = St::default();
        bq.roundtrip(&mut bst).expect("roundtrip");
        let bshm: wl_shm::WlShm = breg.bind(bst.name("wl_shm"), 1, &bqh, ());
        let fd = memfd(4096);
        let pool = bshm.create_pool(fd.as_fd(), 4096, &bqh, ());
        let _b = pool.create_buffer(0, 64, 64, 64 * 4, wl_shm::Format::Xrgb8888, &bqh, 9u32);
        assert!(bq.roundtrip(&mut bst).is_err(), "a buffer larger than its pool is a protocol error");
        let fifo2: wp_fifo_manager_v1::WpFifoManagerV1 = reg.bind(st.name("wp_fifo_manager_v1"), 1, &qh, ());
        let _ = fifo2;
    }
    q.roundtrip(&mut st).expect("the server survives another client's protocol error");

    // ---- the session log carries the Classic header and lines
    let log = std::fs::read_dir(&dir).expect("dir").filter_map(|e| e.ok()).map(|e| e.path())
        .find(|p| p.file_name().and_then(|n| n.to_str()).map(|n| n.starts_with("wayland-") && n.ends_with(".log")).unwrap_or(false))
        .expect("session log file wayland-YYYY-MM-DD_HH-MM-SS.log");
    let name = log.file_name().and_then(|n| n.to_str()).unwrap_or("").to_string();
    assert_eq!(name.len(), "wayland-2026-12-20_22-00-00.log".len(), "{name}");
    let text = std::fs::read_to_string(&log).expect("log");
    assert!(text.starts_with("Bannerlator Wayland session\n===========================\nStarted   "));
    assert!(text.contains("display   Wayland compositor listening on "));
    assert!(text.contains("program   connected over Wayland: "));
    assert!(text.contains("window    opened \"test window\""));
    let _ = (tl, xs, xs2, xs3, xs4, xs5, vp);
}
