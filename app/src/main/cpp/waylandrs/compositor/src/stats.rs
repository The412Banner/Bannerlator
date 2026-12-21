//! The Rust engine's 10 s timing line (BANNER_WLRS_STATS), after Classic's stats/perf lines:
//! present-to-present p50/p99/max, latch (tick -> SurfaceFlinger latch), late/held frames, zero-copy
//! share, and lag = commit -> real on-screen time p50/p99 from present fences.
//!
//! Units of the zero-copy share: the display takes one new buffer per refresh, so "frames" are the
//! refreshes that got a new frame (a new copy-path image, a new layer copy, or a new zero-copy buffer;
//! several buffers sent within one refresh count once, as the newest), and "zero-copy" / "at commit"
//! are those of them whose newest frame went up zero-copy / from the commit latch. Both sides of the
//! share are the same unit, so it never passes 100 %.

use std::collections::HashMap;

use crate::host::Vsync;
use crate::slog;

#[derive(Default)]
pub struct Stats {
    intervals: Vec<i64>,
    last_present: i64,
    last_presents: u32,
    lags: Vec<i64>,
    latches: Vec<i64>,
    scene_cpu: Vec<i64>,
    /// The newest new frame since the last refresh tick: (zero-copy, from the commit latch).
    pending: Option<(bool, bool)>,
    frames: u32,
    zero_copy: u32,
    late: u32,
    held: u32,
    commit_latched: u32,
    ticks: u32,
    last_tick: i64,
    refresh: i64,
    /// buffer key -> its latest commit time; transaction seq -> that commit time.
    commit_ns: HashMap<u32, i64>,
    tx_commit: HashMap<u64, i64>,
    present_commit: HashMap<u64, i64>,
}

pub(crate) fn pct(v: &mut [i64], p: f64) -> f64 {
    if v.is_empty() {
        return 0.0;
    }
    v.sort_unstable();
    let i = ((v.len() as f64 - 1.0) * p).round() as usize;
    v[i.min(v.len() - 1)] as f64 / 1e6
}

impl Stats {
    pub fn tick(&mut self, now: i64, v: Vsync) {
        self.ticks += 1;
        if let Some((zc, at_commit)) = self.pending.take() {
            self.frames += 1;
            self.zero_copy += zc as u32;
            self.commit_latched += at_commit as u32;
        }
        if self.last_tick > 0 {
            self.refresh = now - self.last_tick;
        }
        self.last_tick = now;
        let _ = v;
    }
    /// A scene was presented; `new_frame` = it put a new image on screen that is not zero-copy (a
    /// copy-path present or a new layer copy). Zero-copy buffers report themselves (zero_copy_frame).
    /// `presents` = swapchain presents of the scene (frame generation: its generated frames + the real
    /// one, shown on as many refreshes): the next scene is late only when it comes more than half a
    /// refresh after those.
    pub fn scene_presented(&mut self, t: i64, new_frame: bool, presents: u32) {
        if new_frame {
            self.pending = Some((false, false));
        }
        if self.last_present > 0 {
            let d = t - self.last_present;
            self.intervals.push(d);
            if self.refresh > 0 && d > self.refresh * self.last_presents.max(1) as i64 + self.refresh / 2 {
                self.late += 1;
            }
        }
        self.last_present = t;
        self.last_presents = presents.max(1);
    }
    pub fn scene_cpu(&mut self, ns: i64) {
        self.scene_cpu.push(ns);
        if crate::cfg::switches().adpf {
            crate::present::adpf::report(ns, if self.refresh > 0 { self.refresh } else { 16_666_667 });
        }
    }
    /// A new zero-copy buffer went on the game layer.
    pub fn zero_copy_frame(&mut self) {
        self.pending = Some((true, false));
    }
    /// The zero-copy buffer just put up came from the commit latch (not from a scene).
    pub fn commit_latched(&mut self) {
        if let Some(p) = self.pending.as_mut() {
            p.1 = true;
        }
    }
    pub fn held(&mut self) {
        self.held += 1;
    }
    pub fn note_buffer_commit(&mut self, key: u32) {
        self.commit_ns.insert(key, bwl_common::time::now_ns() as i64);
    }
    pub fn note_layer_tx(&mut self, seq: u64, key: u32) {
        if let Some(t) = self.commit_ns.get(&key) {
            self.tx_commit.insert(seq, *t);
        }
        if self.tx_commit.len() > 256 {
            self.tx_commit.clear();
        }
    }
    pub fn note_on_screen(&mut self, seq: u64, t: i64) {
        if let Some(c) = self.tx_commit.remove(&seq) {
            if t > c {
                self.lags.push(t - c);
            }
        }
    }
    pub fn note_latch(&mut self, latch_ns: i64) {
        if latch_ns > 0 && self.last_tick > 0 && latch_ns > self.last_tick {
            self.latches.push(latch_ns - self.last_tick);
        }
    }
    pub fn note_commit(&mut self, id: u64, chain: u32) {
        self.present_commit.insert(id ^ ((chain as u64) << 48), bwl_common::time::now_ns() as i64);
        if self.present_commit.len() > 256 {
            self.present_commit.clear();
        }
    }
    pub fn note_presented(&mut self, t: i64, flags: u32) {
        let _ = (t, flags);
    }

    pub fn log_window(&mut self) {
        if self.frames == 0 && self.ticks == 0 && self.intervals.is_empty() {
            return;
        }
        let share = if self.frames > 0 { 100.0 * self.zero_copy as f64 / self.frames as f64 } else { 0.0 };
        let n_lag = self.lags.len();
        let max = self.intervals.iter().copied().max().unwrap_or(0) as f64 / 1e6;
        slog!("stats", "timing last 10 s: present-to-present p50 {:.2} / p99 {:.2} / max {:.2} ms | latch p50 {:.2} ms | {} late, {} held | zero-copy {} of {} frames ({:.0}%), {} at commit | commit->on-screen p50 {:.2} / p99 {:.2} ms ({} samples) | scene CPU p99 {:.2} ms | {} ticks",
              pct(&mut self.intervals, 0.5), pct(&mut self.intervals, 0.99), max, pct(&mut self.latches, 0.5), self.late, self.held,
              self.zero_copy, self.frames, share, self.commit_latched, pct(&mut self.lags, 0.5), pct(&mut self.lags, 0.99), n_lag,
              pct(&mut self.scene_cpu, 0.99), self.ticks);
        self.intervals.clear();
        self.lags.clear();
        self.latches.clear();
        self.scene_cpu.clear();
        self.frames = 0;
        self.zero_copy = 0;
        self.late = 0;
        self.held = 0;
        self.commit_latched = 0;
        self.ticks = 0;
    }
}

#[cfg(test)]
mod tests {
    #[test]
    fn zero_copy_share_is_per_refresh() {
        let mut s = super::Stats::default();
        let v = crate::host::Vsync::default();
        // three zero-copy buffers (two from the commit latch) inside one refresh, then a copy frame
        s.zero_copy_frame();
        s.zero_copy_frame();
        s.commit_latched();
        s.zero_copy_frame();
        s.commit_latched();
        s.tick(1_000_000, v);
        s.scene_presented(2_000_000, true, 1);
        s.tick(9_000_000, v);
        // a refresh with nothing new
        s.scene_presented(10_000_000, false, 1);
        s.tick(17_000_000, v);
        assert_eq!((s.frames, s.zero_copy, s.commit_latched), (2, 1, 1));
        assert!(s.zero_copy <= s.frames && s.commit_latched <= s.frames);
    }

    #[test]
    fn frame_generation_scenes_are_late_only_after_their_presents() {
        let mut s = super::Stats::default();
        let v = crate::host::Vsync::default();
        let p = 8_333_333;
        s.tick(1, v);
        s.tick(1 + p, v);
        // x2: a scene every two refreshes is on time, three refreshes later is late.
        s.scene_presented(10 * p, true, 2);
        s.scene_presented(12 * p, true, 2);
        assert_eq!(s.late, 0);
        s.scene_presented(15 * p, true, 1);
        assert_eq!(s.late, 1);
        // a single present: late after one and a half refreshes, as before.
        s.scene_presented(17 * p, true, 1);
        assert_eq!(s.late, 2);
    }

    #[test]
    fn percentiles() {
        let mut v = vec![10_000_000, 20_000_000, 30_000_000];
        assert!((super::pct(&mut v, 0.5) - 20.0).abs() < 1e-9);
        assert!((super::pct(&mut v, 0.99) - 30.0).abs() < 1e-9);
    }
}
