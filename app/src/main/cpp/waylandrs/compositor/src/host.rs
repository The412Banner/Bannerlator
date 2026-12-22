//! Messages from any thread (JNI callers, the vsync thread, SurfaceFlinger's binder callbacks) to the
//! compositor thread: one FIFO under a mutex plus a non-blocking wake pipe the event loop watches.
//! One queue for input, vsync ticks and host requests keeps them in arrival order, as the Classic
//! input pipe did for input and ticks.

use std::collections::VecDeque;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};
use std::sync::Mutex;

/// One display refresh as the vsync source saw it.
#[derive(Debug, Clone, Copy, Default)]
pub struct Vsync {
    /// Choreographer frame time (CLOCK_MONOTONIC ns).
    pub frame_time_ns: i64,
    /// Preferred frame timeline: vsync id (0 = none), expected present time, deadline (0 = unknown).
    pub vsync_id: i64,
    pub expected_present_ns: i64,
    pub deadline_ns: i64,
    /// Interval reported by the source (0 = unknown).
    pub interval_ns: i64,
    /// From the compositor's own Choreographer thread (not Java's nativeVsync).
    pub source_own: bool,
}

#[derive(Debug)]
pub enum Msg {
    Pointer { action: i32, x: i32, y: i32 },
    Touch { action: i32, id: i32, x: i32, y: i32 },
    Key { evdev: i32, state: i32 },
    /// nativeSendSceneInput: the type goes straight through like the Classic pipe.
    Scene { ty: i32, a: i32, b: i32 },
    Vsync(Vsync),
    ClipboardText(Vec<u8>),
    ClipboardPending,
    TextCommit(Vec<u8>),
    TextPreedit(Vec<u8>, i32, i32),
    TextDelete(i32, i32),
    ZeroCopy { on: bool, live: bool },
    HdrOutput(bool),
    /// The on-screen controls changed and no game frame is on its way (present::osc).
    Controls,
    /// A layer transaction completed (binder thread): the replaced buffer's release fence (pool slot or
    /// zero-copy token), the SurfaceControl to release, the present fence (real on-screen time) and latch.
    LayerDone {
        seq: u64,
        layer: i32,
        prev_slot: i32,
        prev_token: u64,
        retire_sc: usize,
        release_fence: Option<OwnedFd>,
        present_fence: Option<OwnedFd>,
        latch_ns: i64,
        zero_copy: bool,
    },
}

struct Queue {
    q: VecDeque<Msg>,
    wake_w: RawFd,
}

static Q: Mutex<Queue> = Mutex::new(Queue { q: VecDeque::new(), wake_w: -1 });

/// Whether input-type messages are accepted (Classic drops input written before its pipe exists).
static INPUT_OPEN: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);

pub fn post(m: Msg) {
    let is_input = matches!(m, Msg::Pointer { .. } | Msg::Touch { .. } | Msg::Key { .. } | Msg::Scene { .. } | Msg::Vsync(_));
    if is_input && !INPUT_OPEN.load(std::sync::atomic::Ordering::Acquire) {
        return;
    }
    let Ok(mut g) = Q.lock() else { return };
    g.q.push_back(m);
    let w = g.wake_w;
    drop(g);
    if w >= 0 {
        let b = 1u8;
        // SAFETY: writing one byte from a valid buffer into our non-blocking pipe.
        unsafe { libc::write(w, &b as *const u8 as *const libc::c_void, 1) };
    }
}

/// The compositor thread's end: a readable fd plus the drain.
pub struct Wake {
    r: OwnedFd,
    _w: OwnedFd,
}

impl Wake {
    /// Create the pipe, publish the write end, and kick once for anything queued before.
    pub fn open() -> Option<Wake> {
        let mut fds = [-1i32; 2];
        // SAFETY: valid out array.
        if unsafe { libc::pipe2(fds.as_mut_ptr(), libc::O_CLOEXEC | libc::O_NONBLOCK) } != 0 {
            return None;
        }
        // SAFETY: fresh fds owned from here on.
        let (r, w) = unsafe { (OwnedFd::from_raw_fd(fds[0]), OwnedFd::from_raw_fd(fds[1])) };
        if let Ok(mut g) = Q.lock() {
            g.wake_w = w.as_raw_fd();
            if !g.q.is_empty() {
                let b = 1u8;
                // SAFETY: one byte into our own pipe.
                unsafe { libc::write(w.as_raw_fd(), &b as *const u8 as *const libc::c_void, 1) };
            }
        }
        INPUT_OPEN.store(true, std::sync::atomic::Ordering::Release);
        Some(Wake { r, _w: w })
    }

    pub fn fd(&self) -> RawFd {
        self.r.as_raw_fd()
    }

    /// Empty the pipe and take everything queued.
    pub fn drain(&self) -> Vec<Msg> {
        let mut buf = [0u8; 256];
        loop {
            // SAFETY: reading into a local buffer from our non-blocking pipe.
            let n = unsafe { libc::read(self.r.as_raw_fd(), buf.as_mut_ptr() as *mut libc::c_void, buf.len()) };
            if n <= 0 {
                break;
            }
        }
        match Q.lock() {
            Ok(mut g) => g.q.drain(..).collect(),
            Err(_) => Vec::new(),
        }
    }
}
