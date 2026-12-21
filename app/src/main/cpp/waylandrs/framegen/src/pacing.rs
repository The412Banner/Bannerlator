// SPDX-License-Identifier: GPL-3.0-or-later
//! Pacing math (pure, host-tested): Classic's present-queue guard and rate meter, and the new
//! vsync-timeline scheduler.

/// Upcoming vsync as Choreographer reports it (`AChoreographerFrameCallbackData` frame
/// timelines). `deadline_ns` 0 = unknown (the slot counts as reachable while its expected
/// present time is in the future).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct VsyncSlot {
    pub vsync_id: i64,
    pub expected_present_ns: u64,
    pub deadline_ns: u64,
}

/// The caller's view of the display's future, CLOCK_MONOTONIC ns. `slots` ascending by
/// expected present time; may be short (the scheduler extrapolates with `period_ns`).
/// `period_ns` 0 = derive from the slots.
#[derive(Clone, Copy, Debug)]
pub struct VsyncTimeline<'a> {
    pub now_ns: u64,
    pub period_ns: u64,
    pub slots: &'a [VsyncSlot],
}

/// When one present of this source frame should reach the screen.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct PresentTarget {
    /// Choreographer vsync id (`ASurfaceTransaction_setFrameTimeline`); -1 = none
    /// (extrapolated slot or no timeline).
    pub vsync_id: i64,
    /// Expected on-screen time; 0 = as soon as possible (Classic FIFO order).
    pub desired_present_ns: u64,
}

impl PresentTarget {
    pub const ASAP: PresentTarget = PresentTarget { vsync_id: -1, desired_present_ns: 0 };
}

impl Default for PresentTarget {
    fn default() -> Self {
        Self::ASAP
    }
}

/// Classic `guard_period_ns`: whole-ns refresh period from the panel rate, 0 when unknown.
pub(crate) fn period_from_hz(hz: f32) -> i64 {
    if hz > 1.0 {
        (1.0e9f32 / hz) as i64
    } else {
        0
    }
}

fn plural(n: u64) -> &'static str {
    if n == 1 {
        ""
    } else {
        "s"
    }
}

fn guard_line(ahead: i64, trimmed: u64) -> String {
    format!(
        "queue guard: {} image{} ahead, {} generated frame{} left out so far",
        ahead,
        if ahead == 1 { "" } else { "s" },
        trimmed,
        plural(trimmed)
    )
}

/// Present-queue guard ("Idea and model from qwertypower's WinNative PR #797",
/// `framegen_bridge.c:443-487`). FIFO shows one image per refresh and only the swapchain size
/// bounds the queue, so output even slightly above the display rate fills it and every frame
/// reaches the panel several refreshes late. While more than two images wait beyond the next
/// refresh, one generated frame is left out until the queue drains. The panel's top rate is
/// the model's period, so on a panel running slower it trims less than it could, never more.
#[derive(Debug, Default)]
pub(crate) struct QueueGuard {
    queue_end_ns: i64,
    trimmed: u64,
    log_calls: u32,
}

impl QueueGuard {
    /// The frame's first acquire waited `wait_ns`: a blocked acquire proves the queue is full.
    pub fn note_acquire(&mut self, wait_ns: i64, period: i64, now: i64) {
        if period == 0 || wait_ns <= period / 2 {
            return;
        }
        if self.queue_end_ns < now + 2 * period {
            self.queue_end_ns = now + 2 * period;
        }
    }

    /// Classic `guard_trim`: returns the (maybe one lower) count and the log line due now.
    pub fn trim(&mut self, n_gen: u32, period: i64, now: i64) -> (u32, Option<String>) {
        if period == 0 || n_gen == 0 {
            return (n_gen, None);
        }
        let ahead = if self.queue_end_ns > now + period { (self.queue_end_ns - now - period) / period } else { 0 };
        let mut n = n_gen;
        if ahead > 2 {
            n -= 1;
            self.trimmed += 1;
        }
        let call = self.log_calls;
        self.log_calls = self.log_calls.wrapping_add(1);
        let line = (call % 600 == 0).then(|| guard_line(ahead, self.trimmed));
        (n, line)
    }

    /// Classic `guard_presented`: `presents` images were queued just now.
    pub fn presented(&mut self, presents: u32, period: i64, now: i64) {
        if period == 0 {
            return;
        }
        for _ in 0..presents {
            let next = self.queue_end_ns + period;
            self.queue_end_ns = if next > now + period { next } else { now + period };
        }
    }

    #[cfg(test)]
    pub fn queue_end(&self) -> i64 {
        self.queue_end_ns
    }
}

/// Presented / source rates over half-second windows, EMA 0.25 (Classic
/// `vkp_framegen_presented`, "half-second window, like the X11 renderer").
#[derive(Debug, Default)]
pub(crate) struct RateMeter {
    window_start_ns: i64,
    present_accum: u32,
    source_accum: u32,
    pub presented_rate: f32,
    pub source_rate: f32,
}

impl RateMeter {
    /// One source frame went out with `generated` generated frames before it.
    /// Returns true when the rates were updated.
    pub fn presented(&mut self, generated: u32, now: i64) -> bool {
        if self.window_start_ns == 0 {
            self.window_start_ns = now;
            self.present_accum = 0;
            self.source_accum = 0;
        }
        self.present_accum = self.present_accum.wrapping_add(generated + 1);
        self.source_accum = self.source_accum.wrapping_add(1);
        let elapsed = (now - self.window_start_ns) as f32 / 1e9f32;
        if elapsed < 0.5 {
            return false;
        }
        let rate = self.present_accum as f32 / elapsed;
        let src = self.source_accum as f32 / elapsed;
        self.presented_rate = if self.presented_rate > 0.0 {
            self.presented_rate + (rate - self.presented_rate) * 0.25
        } else {
            rate
        };
        self.source_rate = if self.source_rate > 0.0 { self.source_rate + (src - self.source_rate) * 0.25 } else { src };
        self.window_start_ns = now;
        self.present_accum = 0;
        self.source_accum = 0;
        true
    }
}

/// Source frames further apart than this are a discontinuity (same threshold as the LSFG
/// pacer): the interval estimate restarts.
const DISCONTINUITY_NS: u64 = 250_000_000;
/// The scheduler walks at most this many slots past the first free one.
const MAX_SLOT_WALK: usize = 64;
/// Timeline mode: the real frame lands at most this many refreshes later than it would with
/// nothing queued (the source frame's own presents on consecutive slots from the first reachable
/// one). Classic gets a bound from the swapchain size (minImageCount + 1 + multiplier - 1).
const MAX_BACKLOG_PERIODS: u64 = 2;

/// Vsync-timeline scheduler (new). Spreads the presents of one source frame (generated first,
/// real last) evenly over the source frame interval, snapped to real vsync slots, instead of
/// consecutive vblanks: e.g. 30 fps x2 on 120 Hz shows gen/real every 16.7 ms instead of
/// 8.3 ms + 25 ms. It never presents two frames on one slot and never drops the real frame.
/// The multiplier is still not clamped to the panel (the user's decision on the LSFG pacer):
/// when the presents do not fit they go on consecutive slots and the queue-guard rule (more
/// than two images queued beyond the next refresh → one generated frame left out) trims, as
/// Classic does. Because nothing blocks a timeline-paced caller the way a full FIFO swapchain
/// blocks Classic, the queue is also hard-bounded ([`MAX_BACKLOG_PERIODS`] behind the first
/// slot reachable now, sized by the presents the engine planned, so x3/x4 keep room for all
/// their presents whatever Choreographer's latency).
#[derive(Debug, Default)]
pub struct TimelinePacer {
    /// Expected on-screen time given to the last present (the previous real frame); 0 = none.
    last_target_ns: u64,
    last_source_ns: u64,
    /// EMA of the source frame interval, ns (0 = unknown).
    interval_ns: f64,
    trimmed: u64,
    log_calls: u32,
    /// Generated frames the last `schedule` left out: by the queue rule, by the bound.
    left_queue: u32,
    left_bound: u32,
}

/// One candidate slot: a reported vsync or one extrapolated past the reported ones.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct Slot {
    vsync_id: i64,
    expected: u64,
}

/// The first slot a present queued now can still make (deadline ahead), ignoring what is queued;
/// past the reported slots the grid is extrapolated by `period`.
fn first_reachable(tl: &VsyncTimeline<'_>, period: u64) -> u64 {
    let now = tl.now_ns;
    if let Some(s) = tl.slots.iter().find(|s| if s.deadline_ns > 0 { s.deadline_ns > now } else { s.expected_present_ns > now }) {
        return s.expected_present_ns;
    }
    let mut b = match tl.slots.last() {
        Some(s) => s.expected_present_ns.saturating_add(period),
        None => now,
    };
    while b <= now {
        b += period;
    }
    b
}

impl TimelinePacer {
    /// Frame generation stopped (disarmed, engine gone): forget the cadence.
    pub fn reset(&mut self) {
        self.last_target_ns = 0;
        self.last_source_ns = 0;
        self.interval_ns = 0.0;
    }

    #[cfg(test)]
    pub fn interval_ns(&self) -> f64 {
        self.interval_ns
    }

    /// Generated frames the last [`TimelinePacer::schedule`] left out: (queue rule, bound).
    pub fn last_left_out(&self) -> (u32, u32) {
        (self.left_queue, self.left_bound)
    }

    /// Slots this source frame may use: reachable (deadline ahead of now) and strictly after
    /// the last present already given out; then extrapolated by `period`.
    fn candidates(&self, tl: &VsyncTimeline<'_>, period: u64) -> Vec<Slot> {
        let now = tl.now_ns;
        let after = if self.last_target_ns > 0 { self.last_target_ns + period / 2 } else { now };
        let mut out: Vec<Slot> = tl
            .slots
            .iter()
            .filter(|s| {
                let reachable = if s.deadline_ns > 0 { s.deadline_ns > now } else { s.expected_present_ns > now };
                reachable && s.expected_present_ns > after
            })
            .map(|s| Slot { vsync_id: s.vsync_id, expected: s.expected_present_ns })
            .collect();
        let mut last = match out.last() {
            Some(s) => s.expected,
            None => {
                // Nothing reported is usable: continue the grid from the last reported slot or
                // the last given-out present, whichever is later, so the first extrapolated slot
                // lies after both `now` and `after`.
                let base = tl.slots.last().map(|s| s.expected_present_ns).unwrap_or(now).max(self.last_target_ns);
                let mut b = base;
                while b <= after || b <= now {
                    b += period;
                }
                out.push(Slot { vsync_id: -1, expected: b });
                b
            }
        };
        while out.len() < MAX_SLOT_WALK {
            last += period;
            out.push(Slot { vsync_id: -1, expected: last });
        }
        out
    }

    /// Schedule this source frame. `planned` = generated frames the engine wants. Fills
    /// `targets[0..=n]` and returns `(n, queue-guard log line due now)`.
    pub fn schedule(&mut self, planned: u32, tl: &VsyncTimeline<'_>, targets: &mut [PresentTarget]) -> (u32, Option<String>) {
        for t in targets.iter_mut() {
            *t = PresentTarget::ASAP;
        }
        self.left_queue = 0;
        self.left_bound = 0;
        if targets.is_empty() {
            return (0, None);
        }
        let period = if tl.period_ns > 0 {
            tl.period_ns
        } else {
            tl.slots
                .windows(2)
                .find_map(|w| w[1].expected_present_ns.checked_sub(w[0].expected_present_ns).filter(|d| *d > 0))
                .unwrap_or(0)
        };
        let now = tl.now_ns;
        if self.last_source_ns > 0 && now > self.last_source_ns {
            let dt = (now - self.last_source_ns) as f64;
            if dt <= DISCONTINUITY_NS as f64 {
                self.interval_ns = if self.interval_ns > 0.0 { self.interval_ns + (dt - self.interval_ns) * 0.25 } else { dt };
            } else {
                self.interval_ns = 0.0;
            }
        }
        self.last_source_ns = now;
        if period == 0 {
            // No period known: nothing to align to; Classic order, no guard data.
            return (planned.min(targets.len().saturating_sub(1) as u32), None);
        }

        // Backlog: how many refreshes past the first slot a present queued now can make the last
        // given-out present lies (Classic: images queued beyond the next refresh). Measured from that
        // slot, not from now: presents waiting for their own slot inside Choreographer's latency
        // (two to three refreshes at 120 Hz, more on faster panels) are not a backlog.
        let p = period as i64;
        let earliest = first_reachable(tl, period);
        let (first_i, last_i) = (earliest as i64, self.last_target_ns as i64);
        let ahead = if last_i > first_i { (last_i - first_i + p / 4) / p } else { 0 };
        let cand = self.candidates(tl, period);
        let mut n = planned.min(targets.len().saturating_sub(1) as u32);
        // The bound: the real frame of `n + 1` planned presents may land up to MAX_BACKLOG_PERIODS
        // refreshes after its slot with nothing queued (consecutive slots from the first reachable
        // one), half a refresh of tolerance for timeline jitter.
        let limit = earliest.saturating_add((u64::from(n) + MAX_BACKLOG_PERIODS) * period + period / 2);
        let mut line = None;
        if n > 0 {
            // Classic rule: more than two images queued beyond the next refresh → one
            // generated frame left out.
            if ahead > 2 {
                n -= 1;
                self.trimmed += 1;
                self.left_queue = 1;
            }
            // A timeline-paced caller has no FIFO back-pressure (nothing blocks on acquire), so
            // the queue is bounded here instead, like a swapchain of minImageCount + 1 + extra
            // images.
            let fit = cand.iter().take_while(|s| s.expected <= limit).count().max(1);
            if n as usize + 1 > fit {
                let keep = (fit - 1) as u32;
                self.trimmed += u64::from(n - keep);
                self.left_bound = n - keep;
                n = keep;
            }
            let call = self.log_calls;
            self.log_calls = self.log_calls.wrapping_add(1);
            if call % 600 == 0 {
                line = Some(guard_line(ahead, self.trimmed));
            }
        }

        let presents = n as usize + 1;
        let fit = cand.iter().take_while(|s| s.expected <= limit).count().max(presents);
        let first = cand[0].expected as f64;
        let spaced = self.last_target_ns > 0 && self.interval_ns > 0.0;
        let step = self.interval_ns / presents as f64;
        // Even spacing: present k sits k+1 steps after the anchor - the previous real frame, or,
        // when that is too far back for the first present to make its step, one step before the
        // first free slot (the cadence shifts later instead of bunching: at 30 fps x2 on 120 Hz
        // that is gen/real 16.7 ms apart instead of 8.3 + 25 ms, for one refresh more latency).
        let anchor = (self.last_target_ns as f64).max(first - step);
        let half = period as f64 / 2.0;
        let mut cursor = 0usize;
        for (k, target) in targets.iter_mut().enumerate().take(presents) {
            if spaced {
                let ideal = anchor + (k + 1) as f64 * step;
                while cursor + 1 < cand.len() && (cand[cursor].expected as f64) + half < ideal {
                    cursor += 1;
                }
            }
            // Leave a slot inside the bound for every present still to come.
            cursor = cursor.min(fit - (presents - k));
            let s = cand[cursor.min(cand.len() - 1)];
            *target = PresentTarget { vsync_id: s.vsync_id, desired_present_ns: s.expected };
            cursor += 1;
        }
        self.last_target_ns = targets[presents - 1].desired_present_ns;
        (n, line)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const P120: u64 = 8_333_333;

    fn grid(now: u64, first: u64, period: u64, count: usize, id0: i64) -> Vec<VsyncSlot> {
        (0..count)
            .map(|i| VsyncSlot {
                vsync_id: id0 + i as i64,
                expected_present_ns: first + i as u64 * period,
                deadline_ns: (first + i as u64 * period).saturating_sub(period).max(now + 1),
            })
            .collect()
    }

    #[test]
    fn period_matches_classic_float_math() {
        assert_eq!(period_from_hz(0.0), 0);
        assert_eq!(period_from_hz(1.0), 0);
        assert_eq!(period_from_hz(120.0), (1.0e9f32 / 120.0f32) as i64);
        assert_eq!(period_from_hz(60.0), (1.0e9f32 / 60.0f32) as i64);
    }

    #[test]
    fn guard_trims_only_with_more_than_two_ahead() {
        let mut g = QueueGuard::default();
        let p = period_from_hz(120.0);
        let now = 10_000_000_000i64;
        // Empty queue: nothing trimmed, first call logs.
        let (n, line) = g.trim(2, p, now);
        assert_eq!(n, 2);
        assert_eq!(line.as_deref(), Some("queue guard: 0 images ahead, 0 generated frames left out so far"));
        // Queue 4 presents in a row at the same instant: end = now + 4p.
        g.presented(4, p, now);
        assert_eq!(g.queue_end(), now + 4 * p);
        // ahead = (4p - p)/p = 3 > 2 → trim one, no log (not the 600th call).
        let (n, line) = g.trim(2, p, now);
        assert_eq!((n, line), (1, None));
        // A generated count of 0 is never touched and is not a guard call.
        assert_eq!(g.trim(0, p, now), (0, None));
        // Refresh unknown: guard off.
        assert_eq!(g.trim(3, 0, now), (3, None));
    }

    #[test]
    fn guard_blocked_acquire_extends_queue() {
        let mut g = QueueGuard::default();
        let p = 8_333_333i64;
        g.note_acquire(p / 2, p, 1_000); // not over half a period: ignored
        assert_eq!(g.queue_end(), 0);
        g.note_acquire(p, p, 1_000);
        assert_eq!(g.queue_end(), 1_000 + 2 * p);
        // presented() never moves the end before now + period.
        let mut g = QueueGuard::default();
        g.presented(1, p, 5_000_000_000);
        assert_eq!(g.queue_end(), 5_000_000_000 + p);
    }

    #[test]
    fn guard_logs_every_600th_call() {
        let mut g = QueueGuard::default();
        let p = 8_333_333;
        let mut lines = 0;
        for _ in 0..1201 {
            if g.trim(1, p, 1).1.is_some() {
                lines += 1;
            }
        }
        assert_eq!(lines, 3); // calls 0, 600, 1200
    }

    #[test]
    fn guard_line_plurals() {
        assert_eq!(guard_line(1, 1), "queue guard: 1 image ahead, 1 generated frame left out so far");
    }

    #[test]
    fn rate_meter_half_second_ema() {
        let mut r = RateMeter::default();
        let ns = |s: f64| (s * 1e9) as i64 + 1;
        // 60 source frames per second, 1 generated each → 120 presented/s.
        let mut t = 0.0;
        let mut updated = 0;
        while t < 1.01 {
            if r.presented(1, ns(t)) {
                updated += 1;
            }
            t += 1.0 / 60.0;
        }
        assert_eq!(updated, 2);
        assert!((r.source_rate - 60.0).abs() < 2.5, "source {}", r.source_rate);
        assert!((r.presented_rate - 120.0).abs() < 5.0, "presented {}", r.presented_rate);
    }

    #[test]
    fn timeline_spreads_presents_over_the_source_interval() {
        // 30 fps source, x2, 120 Hz: steady state = gen at +16.7 ms, real at +33.3 ms.
        let mut tp = TimelinePacer::default();
        let mut targets = [PresentTarget::ASAP; 4];
        let mut t = 1_000_000_000u64;
        let src = 33_333_333u64;
        let mut last_pair = (0u64, 0u64);
        for i in 0..20 {
            let first = (t / P120 + 1) * P120;
            let slots = grid(t, first, P120, 7, i * 100);
            let tl = VsyncTimeline { now_ns: t, period_ns: P120, slots: &slots };
            let (n, _) = tp.schedule(1, &tl, &mut targets);
            assert_eq!(n, 1);
            assert!(targets[0].desired_present_ns < targets[1].desired_present_ns);
            last_pair = (targets[0].desired_present_ns, targets[1].desired_present_ns);
            t += src;
        }
        let gap = last_pair.1 - last_pair.0;
        assert!(gap >= 2 * P120 - 2 && gap <= 2 * P120 + 2, "gen→real gap {gap} should be ~16.7 ms");
        assert!((tp.interval_ns() - src as f64).abs() < 1.0);
    }

    #[test]
    fn timeline_consecutive_when_source_fills_the_panel() {
        // 60 fps x2 on 120 Hz: presents land on consecutive slots.
        let mut tp = TimelinePacer::default();
        let mut targets = [PresentTarget::ASAP; 4];
        let mut t = 2_000_000_000u64;
        for i in 0..10 {
            let first = (t / P120 + 1) * P120;
            let slots = grid(t, first, P120, 5, i * 10);
            let tl = VsyncTimeline { now_ns: t, period_ns: P120, slots: &slots };
            let (n, _) = tp.schedule(1, &tl, &mut targets);
            assert_eq!(n, 1);
            let gap = targets[1].desired_present_ns - targets[0].desired_present_ns;
            assert_eq!(gap, P120);
            t += 2 * P120;
        }
    }

    #[test]
    fn timeline_never_reuses_a_slot_and_trims_a_backlog() {
        // 60 fps x4 on 120 Hz: 4 presents per 2 vblanks → the queue grows, then the guard rule
        // and the hard bound leave generated frames out; latency stays bounded.
        let mut tp = TimelinePacer::default();
        let mut targets = [PresentTarget::ASAP; 4];
        let mut t = 3_000_000_000u64;
        let mut seen_trim = false;
        let mut prev_last = 0u64;
        for i in 0..12 {
            let first = (t / P120 + 1) * P120;
            let slots = grid(t, first, P120, 6, i * 10);
            let tl = VsyncTimeline { now_ns: t, period_ns: P120, slots: &slots };
            let (n, _) = tp.schedule(3, &tl, &mut targets);
            if n < 3 {
                seen_trim = true;
            }
            for k in 0..=n as usize {
                assert!(targets[k].desired_present_ns > prev_last, "slot reused or out of order");
                prev_last = targets[k].desired_present_ns;
            }
            // Bound: at most MAX_BACKLOG_PERIODS behind the slot the real frame of the planned
            // presents would get with nothing queued (first + 3 refreshes).
            assert!(prev_last <= first + (3 + MAX_BACKLOG_PERIODS) * P120 + P120 / 2, "real frame {} ns ahead", prev_last - t);
            t += 2 * P120;
        }
        assert!(seen_trim);
    }

    #[test]
    fn timeline_x4_keeps_all_presents_with_a_late_timeline() {
        // 30 fps x4 on 120 Hz when Choreographer's preferred timeline is three refreshes out: the four
        // presents sit on four consecutive slots from it and nothing is left out (the old bound,
        // now + 5 refreshes, cut the fourth one).
        let mut tp = TimelinePacer::default();
        let mut targets = [PresentTarget::ASAP; 4];
        let mut t = 4_000_000_000u64;
        for i in 0..16 {
            let first = (t / P120 + 3) * P120;
            let slots = [VsyncSlot { vsync_id: i, expected_present_ns: first, deadline_ns: first - P120 }];
            let tl = VsyncTimeline { now_ns: t, period_ns: P120, slots: &slots };
            let (n, _) = tp.schedule(3, &tl, &mut targets);
            assert_eq!((n, tp.last_left_out()), (3, (0, 0)), "source {i}");
            for k in 1..4 {
                assert_eq!(targets[k].desired_present_ns - targets[k - 1].desired_present_ns, P120);
            }
            t += 4 * P120;
        }
    }

    #[test]
    fn timeline_extrapolates_past_reported_slots() {
        let mut tp = TimelinePacer::default();
        let mut targets = [PresentTarget::ASAP; 4];
        let now = 5_000_000_000u64;
        let first = now + P120 / 2;
        let slots = grid(now, first, P120, 2, 50);
        let tl = VsyncTimeline { now_ns: now, period_ns: 0, slots: &slots };
        let (n, _) = tp.schedule(3, &tl, &mut targets);
        assert_eq!(n, 3);
        assert_eq!(targets[0], PresentTarget { vsync_id: 50, desired_present_ns: first });
        assert_eq!(targets[1].vsync_id, 51);
        assert_eq!(targets[2], PresentTarget { vsync_id: -1, desired_present_ns: first + 2 * P120 });
        assert_eq!(targets[3].desired_present_ns, first + 3 * P120);
    }

    #[test]
    fn timeline_without_slots_or_period_is_classic() {
        let mut tp = TimelinePacer::default();
        let mut targets = [PresentTarget::ASAP; 4];
        let tl = VsyncTimeline { now_ns: 1, period_ns: 0, slots: &[] };
        let (n, line) = tp.schedule(2, &tl, &mut targets);
        assert_eq!((n, line), (2, None));
        assert!(targets.iter().all(|t| *t == PresentTarget::ASAP));
        // No reported slot but a period: a grid after now.
        let tl = VsyncTimeline { now_ns: 1_000, period_ns: P120, slots: &[] };
        let (n, _) = tp.schedule(1, &tl, &mut targets);
        assert_eq!(n, 1);
        assert!(targets[0].desired_present_ns > 1_000);
        assert_eq!(targets[1].desired_present_ns - targets[0].desired_present_ns, P120);
    }

    #[test]
    fn timeline_skips_unreachable_slots() {
        let mut tp = TimelinePacer::default();
        let mut targets = [PresentTarget::ASAP; 4];
        let now = 9_000_000_000u64;
        let slots = [
            VsyncSlot { vsync_id: 1, expected_present_ns: now + 1_000_000, deadline_ns: now - 1 },
            VsyncSlot { vsync_id: 2, expected_present_ns: now + 1_000_000 + P120, deadline_ns: now + 2_000_000 },
        ];
        let tl = VsyncTimeline { now_ns: now, period_ns: P120, slots: &slots };
        let (n, _) = tp.schedule(0, &tl, &mut targets);
        assert_eq!(n, 0);
        assert_eq!(targets[0].vsync_id, 2);
    }
}
