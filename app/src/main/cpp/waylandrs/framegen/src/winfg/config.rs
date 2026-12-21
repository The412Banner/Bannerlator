// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The412Banner (win-fg, see licenses/LICENSE.win-fg)
//! win-fg configuration and uniform layouts (port of `winlator/winfg/config.hpp`). Only what the
//! compositor path uses: the env / conf.toml readers (`load_config`) are never called on this
//! path in Classic either, so they are not ported; capture settings are not used here.

/// `winfg::Config` (the fields the chain reads).
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Config {
    pub enabled: bool,
    /// 3 = symmetric flow, 4 = bidir + occlusion gate.
    pub model: i32,
    pub multiplier: i32,
    pub extra_images: i32,
    /// 0 quality, 1 balanced (default), 2 performance.
    pub perf_preset: i32,
    pub flow_scale: f32,
    /// 0 auto, 1 on, 2 off.
    pub gm_mode: i32,
    pub fr_mode: i32,
    pub fr_iters: i32,
    pub fr_lambda: f32,
    pub fr_dt: f32,
    pub fr_edge: f32,
    pub fr_eps: f32,
    pub beta: f32,
    pub lambda: f32,
    pub epsilon: f32,
    pub photo_scale: f32,
    pub hud_x0: f32,
    pub hud_y0: f32,
    pub hud_x1: f32,
    pub hud_y1: f32,
}

impl Default for Config {
    fn default() -> Self {
        Config {
            enabled: false,
            model: 4,
            multiplier: 2,
            extra_images: 2,
            perf_preset: 1,
            flow_scale: 1.0,
            gm_mode: 0,
            fr_mode: 0,
            fr_iters: 4,
            fr_lambda: 2.0,
            fr_dt: 0.25,
            fr_edge: 8.0,
            fr_eps: 0.05,
            beta: 8.0,
            lambda: 0.6,
            epsilon: 0.07,
            photo_scale: 7.5,
            hud_x0: 0.0,
            hud_y0: 0.0,
            hud_x1: 0.0,
            hud_y1: 0.0,
        }
    }
}

impl Config {
    /// `Config::sanitize` (the fields kept here).
    pub fn sanitize(&mut self) {
        self.model = self.model.clamp(3, 4);
        self.multiplier = self.multiplier.clamp(2, 4);
        self.extra_images = self.extra_images.clamp(0, 8);
        if !(0..=2).contains(&self.perf_preset) {
            self.perf_preset = 1;
        }
        self.gm_mode = self.gm_mode.clamp(0, 2);
        self.fr_mode = self.fr_mode.clamp(0, 2);
        self.fr_iters = self.fr_iters.clamp(0, 16);
        if self.fr_lambda < 0.0 {
            self.fr_lambda = 0.0;
        }
        if self.fr_dt < 0.01 {
            self.fr_dt = 0.01;
        }
        if self.fr_dt > 4.0 {
            self.fr_dt = 4.0;
        }
        if self.fr_edge < 0.0 {
            self.fr_edge = 0.0;
        }
        if self.fr_eps < 1e-3 {
            self.fr_eps = 1e-3;
        }
        if self.flow_scale < 0.05 {
            self.flow_scale = 0.05;
        }
        if self.flow_scale > 4.0 {
            self.flow_scale = 4.0;
        }
        if self.beta < 0.0 {
            self.beta = 0.0;
        }
        if self.lambda < 0.0 {
            self.lambda = 0.0;
        }
    }

    /// SynthUBO: flowScale, alpha, beta, lambda, epsilon, photoScale, pad0, pad1, hudX0, hudY0,
    /// hudX1, hudY1 (48 bytes).
    pub fn synth_ubo(&self, alpha: f32) -> [f32; 12] {
        [
            self.flow_scale,
            alpha,
            self.beta,
            self.lambda,
            self.epsilon,
            self.photo_scale,
            0.0,
            0.0,
            self.hud_x0,
            self.hud_y0,
            self.hud_x1,
            self.hud_y1,
        ]
    }

    /// FlowRegUBO: dt, lambda, edgeAlpha, epsTV (16 bytes).
    pub fn flow_reg_ubo(&self) -> [f32; 4] {
        [self.fr_dt, self.fr_lambda, self.fr_edge, self.fr_eps]
    }
}

/// FlowUBO { float flowScale; uint32 level; float occlLo; float occlHi; } (16 bytes).
pub fn flow_ubo_bytes(flow_scale: f32, level: u32, occl_lo: f32, occl_hi: f32) -> [u8; 16] {
    let mut b = [0u8; 16];
    b[0..4].copy_from_slice(&flow_scale.to_le_bytes());
    b[4..8].copy_from_slice(&level.to_le_bytes());
    b[8..12].copy_from_slice(&occl_lo.to_le_bytes());
    b[12..16].copy_from_slice(&occl_hi.to_le_bytes());
    b
}

pub const SYNTH_UBO_SIZE: u64 = 48;
pub const FLOW_UBO_SIZE: u64 = 16;
/// GMUBO { vec4 lin; vec4 linT; vec4 app; vec4 appT; } (64 bytes).
pub const GM_UBO_SIZE: u64 = 64;
pub const FLOW_REG_UBO_SIZE: u64 = 16;

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn sanitize_matches_classic() {
        let mut c = Config { model: 9, multiplier: 1, perf_preset: 7, fr_iters: 99, fr_dt: 0.0, flow_scale: 9.0, ..Default::default() };
        c.sanitize();
        assert_eq!((c.model, c.multiplier, c.perf_preset, c.fr_iters), (4, 2, 1, 16));
        assert_eq!((c.fr_dt, c.flow_scale), (0.01, 4.0));
        let d = Config::default();
        let mut e = d;
        e.sanitize();
        assert_eq!(d, e, "defaults are already sane");
    }

    #[test]
    fn ubo_layouts() {
        let c = Config::default();
        let s = c.synth_ubo(0.35);
        assert_eq!(s.len() * 4, SYNTH_UBO_SIZE as usize);
        assert_eq!(s[1], 0.35);
        assert_eq!(s[2], 8.0);
        let f = flow_ubo_bytes(1.0, 3, 0.6, 1.6);
        assert_eq!(u32::from_le_bytes([f[4], f[5], f[6], f[7]]), 3);
        assert_eq!(c.flow_reg_ubo(), [0.25, 2.0, 8.0, 0.05]);
    }
}
