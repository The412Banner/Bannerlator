//! When a zero-copy frame goes to the display (scene.rs commit_latch).
//!
//! A game at or below the refresh rate: every frame goes up at commit. A game that makes several frames
//! per refresh (vsync off): only the newest one goes up, just before SurfaceFlinger's deadline, and the
//! ones it replaced go back at once. Sending all of them kept each buffer in SurfaceFlinger for more than
//! a refresh, so the game ran out of buffers and its frame rate was capped (Balatro 360 fps instead of 900).

use super::surface::Sid;
use crate::host::Vsync;

/// The newest frame is sent this long before the deadline (the reactor's timers fire up to 1 ms late).
const LEAD_NS: i64 = 2_000_000;
/// Refreshes in a row with two or more frames before the newest-frame mode starts.
const ENTER: u8 = 3;

#[derive(Default)]
pub struct Latch {
    sid: Option<Sid>,
    /// Frames of `sid` since the last vsync.
    commits: u32,
    busy: u8,
    fast: bool,
    /// The deadline of this refresh came with nothing new to send: the next frame goes up at commit.
    open: bool,
    prev: Vsync,
    cur: Vsync,
    pub said: bool,
}

impl Latch {
    /// More frames than refreshes: only the newest of a refresh goes up.
    pub fn fast(&self) -> bool {
        self.fast
    }

    /// A refresh begins. Some(t) = send the newest frame at `t` (CLOCK_MONOTONIC). Without frame timelines
    /// (below Android 13) there is no deadline to aim at: None, and the refresh's scene sends it.
    pub fn on_vsync(&mut self, v: Vsync, refresh_ns: i64, now: i64) -> Option<i64> {
        self.prev = std::mem::replace(&mut self.cur, v);
        let n = std::mem::take(&mut self.commits);
        self.busy = if n >= 2 { self.busy.saturating_add(1) } else { 0 };
        self.fast = self.busy >= ENTER;
        self.open = false;
        if !self.fast || v.deadline_ns <= 0 || refresh_ns <= 0 {
            return None;
        }
        let p = if (v.interval_ns - refresh_ns).abs() < refresh_ns / 5 { v.interval_ns } else { refresh_ns };
        // The first deadline still ahead: the timeline of a tick is often two refreshes away.
        let first = v.deadline_ns - LEAD_NS;
        Some(first + (now - first).div_euclid(p) * p + p)
    }

    /// A frame of `sid` that could go up now. true = send it, false = it waits (and may be replaced).
    pub fn on_commit(&mut self, sid: Sid) -> bool {
        if self.sid != Some(sid) {
            *self = Latch { sid: Some(sid), prev: self.prev, cur: self.cur, said: self.said, ..Default::default() };
        }
        self.commits += 1;
        !self.fast || std::mem::take(&mut self.open)
    }

    /// The deadline came and there was nothing new.
    pub fn nothing_new(&mut self) {
        self.open = self.fast;
    }

    /// The frame timeline whose deadline comes next (0 = none known). A later one would make
    /// SurfaceFlinger keep the frame for one more refresh.
    pub fn target_id(&self, now: i64) -> i64 {
        [self.prev, self.cur].iter().find(|v| v.deadline_ns > now).map(|v| v.vsync_id).unwrap_or(0)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const P: i64 = 8_333_333;

    /// The Odin 3's timelines: a tick's deadline is 13.6 ms ahead.
    fn tick(n: i64) -> Vsync {
        Vsync { frame_time_ns: n * P, vsync_id: 100 + n, expected_present_ns: n * P + 24_600_000, deadline_ns: n * P + 13_600_000, interval_ns: P, source_own: true }
    }

    /// `per_refresh` frames per refresh for `n` refreshes; returns the last on_vsync's answer.
    fn run(l: &mut Latch, from: i64, n: i64, per_refresh: u32) -> Option<i64> {
        let mut r = None;
        for i in from..from + n {
            for _ in 0..per_refresh {
                l.on_commit(7);
            }
            r = l.on_vsync(tick(i), P, i * P + 50_000);
        }
        r
    }

    #[test]
    fn one_frame_per_refresh_goes_up_at_commit() {
        let mut l = Latch::default();
        assert_eq!(run(&mut l, 1, 20, 1), None);
        assert!(!l.fast() && l.on_commit(7));
        // Now and then two in one refresh (130 fps on 120 Hz) is still not a fast game.
        for i in 0..10 {
            run(&mut l, 21 + i * 3, 2, 1);
            run(&mut l, 23 + i * 3, 1, 2);
            assert!(!l.fast());
        }
    }

    #[test]
    fn a_fast_game_sends_its_newest_frame_before_the_next_deadline() {
        let mut l = Latch::default();
        assert_eq!(run(&mut l, 1, 2, 3), None);
        let at = run(&mut l, 3, 1, 3).expect("fast after three busy refreshes");
        assert!(l.fast() && !l.on_commit(7), "frames wait for the deadline");
        // SurfaceFlinger's next deadline belongs to the previous tick's timeline (3 P - P + 13.6 ms).
        assert_eq!(at, 2 * P + 13_600_000 - LEAD_NS);
        assert_eq!(l.target_id(at), 102);
        // Past that deadline the current tick's timeline is the next one.
        assert_eq!(l.target_id(2 * P + 13_600_000), 103);
        assert_eq!(l.target_id(3 * P + 13_600_000), 0);
    }

    #[test]
    fn a_late_frame_goes_up_at_commit_once() {
        let mut l = Latch::default();
        run(&mut l, 1, 4, 2);
        l.nothing_new();
        assert!(l.on_commit(7), "the deadline passed with nothing to send");
        assert!(!l.on_commit(7));
        run(&mut l, 5, 1, 1); // 3 frames this refresh: still fast, a new deadline
        assert!(l.fast() && !l.on_commit(7));
    }

    #[test]
    fn slowing_down_or_another_game_ends_it() {
        let mut l = Latch::default();
        run(&mut l, 1, 5, 4);
        assert!(l.fast());
        run(&mut l, 6, 1, 1);
        assert!(!l.fast() && l.on_commit(7));
        run(&mut l, 7, 5, 4);
        assert!(l.fast() && l.on_commit(8), "a new surface starts at commit");
        assert!(!l.fast());
    }

    #[test]
    fn no_timelines_leaves_it_to_the_scene() {
        let mut l = Latch::default();
        for i in 1..6 {
            l.on_commit(7);
            l.on_commit(7);
            assert_eq!(l.on_vsync(Vsync { frame_time_ns: i * P, interval_ns: P, ..Default::default() }, P, i * P), None);
        }
        assert!(l.fast() && !l.on_commit(7));
        assert_eq!(l.target_id(0), 0);
    }

    #[test]
    fn the_send_time_is_always_ahead_and_within_a_refresh() {
        for lead in [1_000_000, 5_000_000, 9_000_000, 13_600_000, 22_000_000] {
            let mut l = Latch::default();
            for i in 1..8 {
                l.on_commit(7);
                l.on_commit(7);
                let now = i * P + 70_000;
                if let Some(at) = l.on_vsync(Vsync { deadline_ns: i * P + lead, ..tick(i) }, P, now) {
                    assert!(at > now && at <= now + P, "lead {lead}: {at} vs {now}");
                }
            }
        }
    }
}
