//! The compositor thread's event loop: poll() over registered fds plus a deadline list of timers. No
//! callbacks: `wait` returns what is ready and the compositor dispatches on the source/timer key.

use std::os::fd::RawFd;

/// What a watched fd belongs to.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum Src {
    Listen,
    Display,
    Wake,
    TestFifo,
    /// The oldest copy-path frame's fence (sync_file).
    FrameFence,
    /// A zero-copy release fence the kernel would not import into the dma-buf (buffer key).
    AhbRelease(u32),
    /// A layer transaction's present fence (transaction sequence).
    PresentFence(u64),
    /// Clipboard transfer pipes (clipboard module's id).
    Clip(u64),
    /// A client's acquire fence the compositor waits for before latching (buffer key).
    Acquire(u32),
}

/// Timers.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum Tmr {
    Fallback,
    PaceNoOutput,
    Stats,
    Release,
    AutoActivate,
    Clip(u64),
    /// wp_commit_timing / wp_fifo barriers re-checked at a target time.
    Timing,
    /// Synthetic vsync when no vsync source ticks (host tests, older Android).
    SoftVsync,
}

pub struct Reactor {
    fds: Vec<(RawFd, i16, Src)>,
    timers: Vec<(u64, Tmr)>,
}

pub struct Ready {
    pub fds: Vec<(Src, i16)>,
    pub timers: Vec<Tmr>,
}

impl Reactor {
    pub fn new() -> Reactor {
        Reactor { fds: Vec::new(), timers: Vec::new() }
    }

    pub fn add_fd(&mut self, fd: RawFd, events: i16, src: Src) {
        if fd < 0 {
            return;
        }
        self.fds.retain(|e| e.2 != src);
        self.fds.push((fd, events, src));
    }

    pub fn remove_fd(&mut self, src: Src) {
        self.fds.retain(|e| e.2 != src);
    }

    pub fn has_fd(&self, src: Src) -> bool {
        self.fds.iter().any(|e| e.2 == src)
    }

    /// Arm (or re-arm) a timer at an absolute CLOCK_MONOTONIC time.
    pub fn set_timer(&mut self, t: Tmr, at_ns: u64) {
        self.timers.retain(|e| e.1 != t);
        self.timers.push((at_ns, t));
    }

    pub fn set_timer_in(&mut self, t: Tmr, ms: u64) {
        self.set_timer(t, bwl_common::time::now_ns() + ms * 1_000_000);
    }

    pub fn cancel(&mut self, t: Tmr) {
        self.timers.retain(|e| e.1 != t);
    }

    pub fn armed(&self, t: Tmr) -> bool {
        self.timers.iter().any(|e| e.1 == t)
    }

    /// Wait up to `max_ms` (or the nearest timer) and report what is ready. Fired timers are removed.
    pub fn wait(&mut self, max_ms: i32) -> Ready {
        let now = bwl_common::time::now_ns();
        let mut timeout = max_ms;
        for (at, _) in &self.timers {
            let ms = if *at <= now { 0 } else { ((*at - now) / 1_000_000 + 1).min(i32::MAX as u64) as i32 };
            if timeout < 0 || ms < timeout {
                timeout = ms;
            }
        }
        let mut pfds: Vec<libc::pollfd> =
            self.fds.iter().map(|(fd, ev, _)| libc::pollfd { fd: *fd, events: *ev, revents: 0 }).collect();
        // SAFETY: pfds is a valid array of pollfd for its length.
        let r = unsafe { libc::poll(pfds.as_mut_ptr(), pfds.len() as libc::nfds_t, timeout) };
        let mut ready = Ready { fds: Vec::new(), timers: Vec::new() };
        if r > 0 {
            for (i, p) in pfds.iter().enumerate() {
                if p.revents != 0 {
                    if let Some(e) = self.fds.get(i) {
                        ready.fds.push((e.2, p.revents));
                    }
                }
            }
        }
        let now = bwl_common::time::now_ns();
        let mut i = 0;
        while i < self.timers.len() {
            if self.timers[i].0 <= now {
                ready.timers.push(self.timers[i].1);
                self.timers.swap_remove(i);
            } else {
                i += 1;
            }
        }
        ready
    }
}

impl Default for Reactor {
    fn default() -> Self {
        Self::new()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn timers_fire_and_rearm() {
        let mut r = Reactor::new();
        r.set_timer_in(Tmr::Stats, 1);
        r.set_timer_in(Tmr::Stats, 1); // re-arm replaces
        let mut fired = 0;
        for _ in 0..50 {
            let rd = r.wait(5);
            fired += rd.timers.iter().filter(|t| **t == Tmr::Stats).count();
            if fired > 0 {
                break;
            }
        }
        assert_eq!(fired, 1);
        assert!(!r.armed(Tmr::Stats));
    }
}
