//! The Rust engine's 10 s timing line (BANNER_WLRS_STATS), after Classic's stats/perf lines:
//! present-to-present p50/p99/max, latch (tick -> SurfaceFlinger latch), late/held frames, zero-copy
//! share, and lag = commit -> real on-screen time p50/p99 from present fences.

use std::collections::HashMap;

use crate::host::Vsync;
use crate::slog;

#[derive(Default)]
pub struct Stats {
    intervals: Vec<i64>,
    last_present: i64,
    lags: Vec<i64>,
    latches: Vec<i64>,
    scene_cpu: Vec<i64>,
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

fn pct(v: &mut [i64], p: f64) -> f64 {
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
        if self.last_tick > 0 {
            self.refresh = now - self.last_tick;
        }
        self.last_tick = now;
        let _ = v;
    }
    pub fn scene_presented(&mut self, t: i64, _copy: bool) {
        self.frames += 1;
        if self.last_present > 0 {
            let d = t - self.last_present;
            self.intervals.push(d);
            if self.refresh > 0 && d > self.refresh * 3 / 2 {
                self.late += 1;
            }
        }
        self.last_present = t;
    }
    pub fn scene_cpu(&mut self, ns: i64) {
        self.scene_cpu.push(ns);
        if crate::cfg::switches().adpf {
            crate::present::adpf::report(ns, if self.refresh > 0 { self.refresh } else { 16_666_667 });
        }
    }
    pub fn zero_copy_frame(&mut self) {
        self.zero_copy += 1;
    }
    pub fn commit_latched(&mut self) {
        self.commit_latched += 1;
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
        if self.frames == 0 && self.ticks == 0 {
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
    fn percentiles() {
        let mut v = vec![10_000_000, 20_000_000, 30_000_000];
        assert!((super::pct(&mut v, 0.5) - 20.0).abs() < 1e-9);
        assert!((super::pct(&mut v, 0.99) - 30.0).abs() < 1e-9);
    }
}
