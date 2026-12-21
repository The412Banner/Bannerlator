// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Rust port of Bannerlator's `winlator/lsfg/lsfg_pacer.cpp`, itself ported from WinNative
// (GPL-3.0-or-later), whose LSFG port is credited to Camille LaVey / the Eden Emulator Project
// and follows upstream lsfg-vk.

pub const MAX_MULTIPLIER: usize = 4;

const INTERVAL_SMOOTHING: f32 = 0.25;
const SOURCE_SMOOTHING: f32 = 0.15;
const SOURCE_STALE_SECONDS: f32 = 0.5;
const DISCONTINUITY_SECONDS: f32 = 0.25;
const HEADROOM_EPSILON: f32 = 0.02;
const CREDIT_EPSILON: f32 = 1.0e-4;
const SOURCE_ACCUM_FLOOR: f32 = 0.01;
const MIN_RATE_SAMPLES: u32 = 12;

#[derive(Clone, Copy, Debug, PartialEq)]
pub struct PacerConfig {
    pub multiplier: u32,
    pub target_rate: u32,
    pub refresh_rate: f32,
}
impl Default for PacerConfig {
    fn default() -> Self {
        PacerConfig { multiplier: 2, target_rate: 0, refresh_rate: 0.0 }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Plan {
    pub generations: usize,
    pub warm: bool,
}

#[derive(Clone, Copy, Debug, Default)]
pub struct PacerStats {
    pub source_rate: f32,
    pub loop_rate: f32,
    pub refresh_rate: f32,
    pub target_rate: f32,
    pub slots: f32,
    pub rates_settled: bool,
    pub last_drawn: u64,
}

#[derive(Debug, Default)]
pub struct Pacer {
    pub config: PacerConfig,
    last_frame_ns: Option<u64>,
    last_source_sample_ns: Option<u64>,
    last_source_frames: u64,
    source_interval: f32,
    source_frame_accum: f32,
    source_time_accum: f32,
    loop_interval: f32,
    source_samples: u32,
    loop_samples: u32,
    last_drawn: u64,
    output_credit: f32,
}

fn secs(later: u64, earlier: u64) -> f32 {
    // steady_clock durations as float seconds; a clock that went backwards gives <= 0.
    (later as i64 - earlier as i64) as f32 / 1.0e9
}

impl Pacer {
    pub fn max_generations(&self) -> usize {
        if self.config.multiplier < 2 {
            return 0;
        }
        if self.config.target_rate != 0 {
            return MAX_MULTIPLIER - 1;
        }
        (self.config.multiplier as usize).min(MAX_MULTIPLIER) - 1
    }

    fn track_source_rate(&mut self, now: u64, source_frames: u64) {
        let Some(last) = self.last_source_sample_ns else {
            self.last_source_sample_ns = Some(now);
            self.last_source_frames = source_frames;
            return;
        };
        let elapsed = secs(now, last);
        if elapsed <= 0.0 {
            return;
        }
        self.last_source_sample_ns = Some(now);
        let drawn = source_frames.saturating_sub(self.last_source_frames);
        self.last_source_frames = source_frames;
        if elapsed > SOURCE_STALE_SECONDS {
            self.source_frame_accum = 0.0;
            self.source_time_accum = 0.0;
            self.source_interval = 0.0;
            self.source_samples = 0;
            return;
        }
        self.last_drawn = drawn;
        self.source_frame_accum += (drawn as f32 - self.source_frame_accum) * SOURCE_SMOOTHING;
        self.source_time_accum += (elapsed - self.source_time_accum) * SOURCE_SMOOTHING;
        self.source_interval = if self.source_frame_accum > SOURCE_ACCUM_FLOOR {
            self.source_time_accum / self.source_frame_accum
        } else {
            0.0
        };
        if self.source_samples < MIN_RATE_SAMPLES {
            self.source_samples += 1;
        }
    }

    fn track_loop_rate(&mut self, interval: f32) {
        self.loop_interval = if self.loop_interval > 0.0 {
            self.loop_interval + (interval - self.loop_interval) * INTERVAL_SMOOTHING
        } else {
            interval
        };
        if self.loop_samples < MIN_RATE_SAMPLES {
            self.loop_samples += 1;
        }
    }

    fn rates_settled(&self) -> bool {
        self.source_samples >= MIN_RATE_SAMPLES && self.loop_samples >= MIN_RATE_SAMPLES
    }

    fn headroom_limit(&self) -> usize {
        if self.config.refresh_rate <= 0.0 || self.source_interval <= 0.0 || self.source_samples < MIN_RATE_SAMPLES {
            return MAX_MULTIPLIER - 1;
        }
        let budget = (self.config.refresh_rate * self.source_interval - HEADROOM_EPSILON).ceil();
        if budget < 2.0 {
            0
        } else {
            budget as usize - 1
        }
    }

    pub fn plan(&mut self, capacity: usize, source_frames: u64) -> Plan {
        self.plan_at(capacity, source_frames, bwl_common::time::now_ns())
    }

    pub fn plan_at(&mut self, capacity: usize, source_frames: u64, now: u64) -> Plan {
        let ceiling = capacity.min(self.max_generations());
        if ceiling == 0 {
            self.reset();
            return Plan::default();
        }
        self.track_source_rate(now, source_frames);
        let Some(last) = self.last_frame_ns else {
            self.last_frame_ns = Some(now);
            return Plan::default();
        };
        let interval = secs(now, last);
        self.last_frame_ns = Some(now);
        if interval <= 0.0 || interval > DISCONTINUITY_SECONDS {
            self.output_credit = 0.0;
            return Plan { generations: 0, warm: true };
        }
        self.track_loop_rate(interval);

        let mut target_rate = self.config.target_rate as f32;
        if target_rate > 0.0 && self.config.refresh_rate > 0.0 {
            target_rate = target_rate.min(self.config.refresh_rate);
        }
        if target_rate == 0.0 {
            // No explicit target rate: the multiplier is the multiplier, full stop (the
            // panel-headroom clamp was removed at the user's decision; upstream behaves the same).
            self.output_credit = 0.0;
            return Plan { generations: ceiling, warm: true };
        }

        let allowed = ceiling.min(self.headroom_limit());
        let desired_outputs = self.loop_interval * target_rate;
        if allowed == 0 || desired_outputs <= 1.0 {
            self.output_credit = 0.0;
            return Plan::default();
        }
        self.output_credit += desired_outputs;
        let outputs = ((self.output_credit + CREDIT_EPSILON).floor() as usize).max(1);
        let generations = (outputs - 1).min(allowed);
        self.output_credit -= (generations + 1) as f32;
        if self.output_credit < 0.0 {
            self.output_credit = 0.0;
        } else if generations == allowed && self.output_credit >= 1.0 {
            self.output_credit %= 1.0;
        }
        Plan { generations, warm: true }
    }

    pub fn stats(&self) -> PacerStats {
        PacerStats {
            source_rate: if self.source_interval > 0.0 { 1.0 / self.source_interval } else { 0.0 },
            loop_rate: if self.loop_interval > 0.0 { 1.0 / self.loop_interval } else { 0.0 },
            refresh_rate: self.config.refresh_rate,
            target_rate: self.config.target_rate as f32,
            slots: self.config.refresh_rate * self.source_interval,
            rates_settled: self.rates_settled(),
            last_drawn: self.last_drawn,
        }
    }

    pub fn reset(&mut self) {
        let config = self.config;
        *self = Pacer { config, ..Default::default() };
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn max_generations_follows_multiplier() {
        let mut p = Pacer::default();
        for (m, g) in [(0, 0), (1, 0), (2, 1), (3, 2), (4, 3), (9, 3)] {
            p.config.multiplier = m;
            assert_eq!(p.max_generations(), g, "x{m}");
        }
        p.config.target_rate = 90;
        p.config.multiplier = 2;
        assert_eq!(p.max_generations(), 3);
    }

    #[test]
    fn plan_is_cold_first_then_the_multiplier() {
        let mut p = Pacer { config: PacerConfig { multiplier: 3, target_rate: 0, refresh_rate: 120.0 }, ..Default::default() };
        let step = 25_000_000u64; // 40 fps
        let mut t = 1_000_000_000u64;
        assert_eq!(p.plan_at(3, 1, t), Plan { generations: 0, warm: false });
        for f in 2..30 {
            t += step;
            let plan = p.plan_at(3, f, t);
            assert_eq!(plan, Plan { generations: 2, warm: true }, "frame {f}");
        }
        assert!(p.stats().rates_settled);
        assert!((p.stats().source_rate - 40.0).abs() < 0.5);
        // Capacity caps it; a hitch over 250 ms is a discontinuity (warm, nothing generated).
        t += step;
        assert_eq!(p.plan_at(1, 31, t).generations, 1);
        t += 300_000_000;
        assert_eq!(p.plan_at(3, 32, t), Plan { generations: 0, warm: true });
        // Zero ceiling resets.
        assert_eq!(p.plan_at(0, 33, t + step), Plan::default());
        assert!(!p.stats().rates_settled);
    }

    #[test]
    fn target_rate_credit_paces_outputs() {
        // 60 fps source, target 120: one generated frame per source frame once settled.
        let mut p = Pacer { config: PacerConfig { multiplier: 4, target_rate: 120, refresh_rate: 120.0 }, ..Default::default() };
        let step = 16_666_667u64;
        let mut t = 1_000_000_000u64;
        let mut last = Plan::default();
        for f in 1..40 {
            last = p.plan_at(3, f, t);
            t += step;
        }
        assert_eq!(last.generations, 1);
    }
}
