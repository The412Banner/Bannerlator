//! Deterministic frame-generation pacing simulation (host test).
//!
//! A fake panel with Choreographer frame timelines; a game that latches a new frame every `game_ticks`
//! refreshes; a client that commits without a buffer on every frame callback, so every refresh is a scene
//! (what the Odin 3 session of 2026-12-21 shows: ~1160 scenes per 10 s for 600 game frames on a 120 Hz
//! panel); the compositor's frame-generation source gate; bwl_framegen's timeline pacer; the copy path's
//! desired present times; and a display queue that latches timestamped buffers the way Android's
//! BufferQueue does (at most one per refresh, a due buffer dropped when the one behind it is due too).

use std::collections::VecDeque;

use super::fg::{desired_present_time, fg_scene_key, timeline_from_vsync, FgSourceGate};
use super::{Draw, ImgId};
use crate::host::Vsync;
use bwl_framegen::{PresentTarget, TimelinePacer, VsyncSlot, VsyncTimeline};

const P120: i64 = 8_333_333;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Kind {
    Gen,
    Real,
}

#[derive(Clone, Copy, Debug)]
struct Present {
    kind: Kind,
    /// Picture position on the game's timeline: real frame g = g, generated k of n between a and b =
    /// a + (k + 1) / (n + 1) * (b - a). Equal positions = the same picture.
    pos: f64,
    desired: i64,
    queued: i64,
    /// Game frame of the source frame and the tick it was composed on.
    game: u64,
    tick: i64,
}

#[derive(Default, Debug)]
struct Run {
    /// (refresh index, what it showed).
    shown: Vec<(i64, Present)>,
    /// Refreshes that showed no new buffer.
    holds: Vec<i64>,
    /// Per source frame after warm-up: (tick, generated frames the engine wanted, scheduled).
    sources: Vec<(i64, u32, u32)>,
    sf_dropped: u64,
    scenes: u64,
    held: u64,
}

struct Setup {
    mult: u32,
    /// The game latches a new frame every this many refreshes.
    game_ticks: i64,
    /// Choreographer's expected present time of a tick, in refreshes after its vsync.
    latency: i64,
    period: i64,
    ticks: i64,
    /// Deterministic noise: the game's frames now and then one refresh early and the next one late
    /// (same average rate), the tick up to 0.3 ms late and Choreographer's expected present +-0.15 ms.
    jitter: bool,
}

/// Small deterministic pseudo-random numbers (LCG).
struct Lcg(u64);
impl Lcg {
    fn next(&mut self) -> u64 {
        self.0 = self.0.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
        self.0 >> 33
    }
}

fn simulate(s: &Setup) -> Run {
    let p = s.period;
    let mut pacer = TimelinePacer::default();
    let mut gate = FgSourceGate::default();
    let mut content = 0u64;
    let mut queue: VecDeque<Present> = VecDeque::new();
    let mut run = Run::default();
    let mut game = 0u64;
    let mut prev_source: Option<u64> = None;
    let mut rng = Lcg(0x5eed);
    let mut next_game = 0i64;
    let mut late_due = false;
    for m in 0..s.ticks {
        let vsync = m * p;
        // The display at refresh m: SurfaceFlinger latches for this refresh what was queued at least half a
        // refresh before it and whose desired present time has come.
        let due = |q: &Present| q.queued <= vsync - p / 2 && q.desired <= vsync;
        while queue.len() > 1 && due(&queue[1]) {
            queue.pop_front();
            run.sf_dropped += 1;
        }
        match queue.front().copied() {
            Some(q) if due(&q) => {
                queue.pop_front();
                run.shown.push((m, q));
            }
            _ => run.holds.push(m),
        }

        // The Choreographer tick of refresh m, just after its vsync.
        let noise = |r: &mut Lcg| if s.jitter { r.next() as i64 % 300_000 } else { 0 };
        let t = vsync + 200_000 + noise(&mut rng);
        let latch = if s.jitter {
            if m == next_game {
                // one game frame in six comes a refresh early, the one after it a refresh late
                let step = if late_due {
                    late_due = false;
                    s.game_ticks + 1
                } else if rng.next() % 6 == 0 {
                    late_due = true;
                    s.game_ticks - 1
                } else {
                    s.game_ticks
                };
                next_game = m + step;
                true
            } else {
                false
            }
        } else {
            m % s.game_ticks == 0
        };
        if latch {
            // The game's new swapchain image is latched (bpresent latch: note_content).
            game += 1;
            content += 1;
        }
        // Every tick is a scene: a client commits (no buffer) on every frame callback. The game's draw shows
        // its newest swapchain image (three in rotation).
        run.scenes += 1;
        let draws = [Draw { img: ImgId((game % 3) as u32 + 1), sx: 0.0, sy: 0.0, sw: 1280.0, sh: 720.0, dx: 0, dy: 0, dw: 1280, dh: 720, blend: false, sid: 5 }];
        let key = fg_scene_key(content, 1280, 720, 0, &draws);
        if !gate.admit(key) {
            run.held += 1;
            continue;
        }
        let planned = if prev_source.is_some() { s.mult - 1 } else { 0 };
        let v = Vsync {
            frame_time_ns: vsync,
            vsync_id: m + 1,
            expected_present_ns: vsync + s.latency * p + noise(&mut rng) - 150_000 * s.jitter as i64,
            deadline_ns: vsync + (s.latency - 1) * p,
            interval_ns: p,
            source_own: true,
        };
        let (period, slot) = timeline_from_vsync(&v, p).expect("timeline");
        let slots = [VsyncSlot { vsync_id: slot.0, expected_present_ns: slot.1, deadline_ns: slot.2 }];
        let tl = VsyncTimeline { now_ns: t as u64, period_ns: period, slots: &slots };
        let mut targets = [PresentTarget::ASAP; bwl_framegen::MAX_GENERATIONS as usize + 1];
        let (n, _) = pacer.schedule(planned, &tl, &mut targets);
        if prev_source.is_some() {
            run.sources.push((m, planned, n));
        }
        let a = prev_source.unwrap_or(game) as f64;
        let b = game as f64;
        for (k, target) in targets.iter().enumerate().take(n as usize + 1) {
            let (kind, pos) = if k < n as usize { (Kind::Gen, a + (k + 1) as f64 / (n + 1) as f64 * (b - a)) } else { (Kind::Real, b) };
            let desired = desired_present_time(target.desired_present_ns, p) as i64;
            queue.push_back(Present { kind, pos, desired, queued: t, game, tick: m });
        }
        gate.taken(key);
        prev_source = Some(game);
    }
    run
}

/// Steady state from `from` (refresh index) on: every refresh shows a new, later picture; the pattern is
/// (mult - 1) generated frames then the real frame; no generated frame left out; nothing dropped by the
/// display queue.
fn assert_steady(s: &Setup, r: &Run, from: i64) {
    let to = s.ticks - 8;
    let holds: Vec<_> = r.holds.iter().filter(|m| **m >= from && **m < to).collect();
    assert!(holds.is_empty(), "x{} game every {} refreshes, timeline {} refreshes out: {} refreshes showed no new frame (first {:?})",
            s.mult, s.game_ticks, s.latency, holds.len(), &holds[..holds.len().min(6)]);
    let shown: Vec<&(i64, Present)> = r.shown.iter().filter(|(m, _)| *m >= from && *m < to).collect();
    for w in shown.windows(2) {
        assert!(w[1].1.pos > w[0].1.pos, "x{}: refresh {} shows {:?} at {:.3} after {:?} at {:.3} (out of order or the same picture twice)",
                s.mult, w[1].0, w[1].1.kind, w[1].1.pos, w[0].1.kind, w[0].1.pos);
    }
    let mut gens = 0;
    let mut seen_real = false;
    for (m, q) in &shown {
        match q.kind {
            Kind::Gen => gens += 1,
            Kind::Real => {
                if seen_real {
                    assert_eq!(gens, s.mult - 1, "x{}: {} generated frames before the real frame on refresh {}", s.mult, gens, m);
                }
                seen_real = true;
                gens = 0;
            }
        }
    }
    let left_out: u32 = r.sources.iter().filter(|(m, _, _)| *m >= from && *m < to).map(|(_, want, got)| want - got).sum();
    assert_eq!(left_out, 0, "x{}: {} generated frames left out by the pacer", s.mult, left_out);
    assert_eq!(r.sf_dropped, 0, "x{}: {} presents dropped by the display queue", s.mult, r.sf_dropped);
}

fn setup(mult: u32, game_ticks: i64, latency: i64) -> Setup {
    Setup { mult, game_ticks, latency, period: P120, ticks: 600, jitter: false }
}

#[test]
fn x2_60fps_on_120hz_alternates_generated_and_real() {
    for latency in [2, 3, 5] {
        let s = setup(2, 2, latency);
        let r = simulate(&s);
        assert_steady(&s, &r, 120);
    }
}

#[test]
fn x3_40fps_and_x4_30fps_on_120hz_fill_every_refresh() {
    for latency in [2, 3, 5] {
        let s = setup(3, 3, latency);
        assert_steady(&s, &simulate(&s), 120);
        let s = setup(4, 4, latency);
        assert_steady(&s, &simulate(&s), 120);
    }
}

#[test]
fn x3_60fps_on_120hz_stays_in_order_and_keeps_every_real_frame() {
    // The panel cannot show 180 frames per second: generated frames are left out, but what is shown stays in
    // order, each picture once, every real frame on screen, latency bounded.
    for latency in [2, 3, 5] {
        let s = setup(3, 2, latency);
        let r = simulate(&s);
        let from = 120;
        let shown: Vec<&(i64, Present)> = r.shown.iter().filter(|(m, _)| *m >= from).collect();
        for w in shown.windows(2) {
            assert!(w[1].1.pos > w[0].1.pos, "refresh {}: out of order or repeated", w[1].0);
        }
        assert_eq!(r.sf_dropped, 0);
        let reals: Vec<_> = shown.iter().filter(|(_, q)| q.kind == Kind::Real).collect();
        let games = (s.ticks - 8 - from) / s.game_ticks;
        assert!(reals.len() as i64 >= games - 2, "{} real frames shown for {} game frames", reals.len(), games);
        for (m, q) in &reals {
            assert!(*m - q.tick <= s.latency + 5, "real frame of game frame {} shown {} refreshes after its tick", q.game, *m - q.tick);
        }
    }
}


#[test]
fn x2_with_an_uneven_game_and_timeline_noise_stays_in_order() {
    // Game frames 2 refreshes apart on average, now and then 1 (and the next one 3): frames stay in
    // order, nothing is dropped by the display, no generated frame is left out, and a refresh goes
    // without a new picture only where the game itself left a 3-refresh gap.
    for latency in [2, 3, 5] {
        let s = Setup { jitter: true, ..setup(2, 2, latency) };
        let r = simulate(&s);
        let from = 120;
        let to = s.ticks - 8;
        let shown: Vec<&(i64, Present)> = r.shown.iter().filter(|(m, _)| *m >= from && *m < to).collect();
        for w in shown.windows(2) {
            assert!(w[1].1.pos > w[0].1.pos, "timeline {latency}: refresh {} out of order or repeated", w[1].0);
        }
        assert_eq!(r.sf_dropped, 0, "timeline {latency}");
        let left_out: u32 = r.sources.iter().filter(|(m, _, _)| *m >= from && *m < to).map(|(_, want, got)| want - got).sum();
        assert_eq!(left_out, 0, "timeline {latency}: generated frames left out");
        let holds = r.holds.iter().filter(|m| **m >= from && **m < to).count();
        assert!(holds * 20 < shown.len(), "timeline {latency}: {holds} refreshes without a new picture of {}", shown.len());
    }
}
