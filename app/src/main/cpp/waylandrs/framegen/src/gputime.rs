// SPDX-License-Identifier: GPL-3.0-or-later
//! GPU timestamps around frame generation and the compositor's frame command buffer, plus the CPU
//! time `FrameGen::run` spends recording, summarised every 10 s in the session log
//! (`BANNER_WLRS_FG_GPU_TIMES=0` turns it off, `BANNER_WLRS_FG_GPU_WINDOW=<seconds>` changes the
//! window).
//!
//! Five timestamps per frame, in one query pool used as a ring of `RING` frames:
//! 0 the frame command buffer starts (`scene_begin`, TOP_OF_PIPE), 1 frame generation starts,
//! 2 the per-real-frame part is done (LSFG 4 prepass / LSFG 3.1 shared chain / Win-FG and WFG
//! input), 3 the generated frames are done, 4 the frame command buffer ends (`scene_end`); 1-4 at
//! BOTTOM_OF_PIPE. Results are read without waiting, `RING - 1` frames later (at most two frames
//! are in flight), and a timestamp that is not available yet is skipped.

use std::sync::Arc;

use ash::vk;

const RING: u32 = 8;
const Q: u32 = 5;
const READ_BEHIND: u64 = 3;

#[derive(Clone, Copy, Default)]
struct Slot {
    /// Frame number written into this slot (0 = never).
    frame: u64,
    /// Which timestamps were written.
    written: u8,
    generated: u32,
    cpu_ns: i64,
}

#[derive(Default)]
struct Samples {
    scene: Vec<f32>,
    /// Frames that generated: whole frame generation, its per-real-frame part, the generated frames.
    fg: Vec<f32>,
    first: Vec<f32>,
    gen: Vec<f32>,
    /// Frames that only fed the history (priming, or every generated frame left out by pacing).
    hist: Vec<f32>,
    cpu: Vec<f32>,
    generated: u64,
    frames: u32,
    not_ready: u32,
}

pub(crate) struct GpuTimer {
    dev: Arc<ash::Device>,
    pool: vk::QueryPool,
    period_ns: f64,
    mask: u64,
    frame: u64,
    slots: [Slot; RING as usize],
    open: bool,
    samples: Samples,
    window_start: i64,
    window_ns: i64,
    last_fg_p50: f32,
}

fn pct(v: &mut [f32], q: f64) -> f32 {
    if v.is_empty() {
        return 0.0;
    }
    v.sort_by(|a, b| a.partial_cmp(b).unwrap_or(std::cmp::Ordering::Equal));
    let i = ((v.len() as f64 - 1.0) * q).round() as usize;
    v[i.min(v.len() - 1)]
}

impl GpuTimer {
    /// None when timestamps are switched off or the queue family has none.
    pub fn new(instance: &ash::Instance, pd: vk::PhysicalDevice, dev: Arc<ash::Device>, queue_family: u32) -> Option<GpuTimer> {
        if std::env::var("BANNER_WLRS_FG_GPU_TIMES").is_ok_and(|v| v.trim() == "0") {
            return None;
        }
        // SAFETY: valid instance and physical device handed in by the compositor.
        let props = unsafe { instance.get_physical_device_properties(pd) };
        // SAFETY: as above.
        let families = unsafe { instance.get_physical_device_queue_family_properties(pd) };
        let bits = families.get(queue_family as usize).map_or(0, |f| f.timestamp_valid_bits);
        if bits == 0 || props.limits.timestamp_period <= 0.0 {
            return None;
        }
        let ci = vk::QueryPoolCreateInfo::default().query_type(vk::QueryType::TIMESTAMP).query_count(RING * Q);
        // SAFETY: valid device and create info.
        let pool = unsafe { dev.create_query_pool(&ci, None) }.ok()?;
        Some(GpuTimer {
            dev,
            pool,
            period_ns: f64::from(props.limits.timestamp_period),
            mask: if bits >= 64 { u64::MAX } else { (1u64 << bits) - 1 },
            frame: 0,
            slots: [Slot::default(); RING as usize],
            open: false,
            samples: Samples::default(),
            window_start: bwl_common::time::now_ns() as i64,
            window_ns: std::env::var("BANNER_WLRS_FG_GPU_WINDOW")
                .ok()
                .and_then(|v| v.trim().parse::<f64>().ok())
                .filter(|s| *s > 0.0)
                .map_or(10_000_000_000, |s| (s * 1e9) as i64),
            last_fg_p50: -1.0,
        })
    }

    fn slot(&self) -> u32 {
        (self.frame % u64::from(RING)) as u32
    }

    fn write(&mut self, cmd: vk::CommandBuffer, q: u32, stage: vk::PipelineStageFlags) {
        if !self.open {
            return;
        }
        let s = self.slot();
        // SAFETY: `cmd` is recording outside a render pass; the query was reset in this frame's
        // first command buffer, earlier in submission order.
        unsafe { self.dev.cmd_write_timestamp(cmd, stage, self.pool, s * Q + q) };
        self.slots[s as usize].written |= 1 << q;
    }

    /// The frame's first command buffer starts (or, without a call, `fg_begin` opens the frame).
    pub fn scene_begin(&mut self, cmd: vk::CommandBuffer) {
        self.open_frame(cmd);
        self.write(cmd, 0, vk::PipelineStageFlags::TOP_OF_PIPE);
    }

    /// A new slot, reset in `cmd`. A frame left open (recorded but never submitted) is dropped.
    fn open_frame(&mut self, cmd: vk::CommandBuffer) {
        self.frame += 1;
        let s = self.slot();
        // SAFETY: `cmd` is recording outside a render pass; this slot's queries were read (or
        // skipped) at least READ_BEHIND frames ago, and a frame that used it has completed: at
        // most two frames are in flight.
        unsafe { self.dev.cmd_reset_query_pool(cmd, self.pool, s * Q, Q) };
        self.slots[s as usize] = Slot { frame: self.frame, ..Slot::default() };
        self.open = true;
    }

    pub fn fg_begin(&mut self, cmd: vk::CommandBuffer) {
        if !self.open || self.slots[self.slot() as usize].written & 0b1110 != 0 {
            self.open_frame(cmd);
        }
        self.write(cmd, 1, vk::PipelineStageFlags::BOTTOM_OF_PIPE);
    }
    pub fn fg_first_done(&mut self, cmd: vk::CommandBuffer) {
        self.write(cmd, 2, vk::PipelineStageFlags::BOTTOM_OF_PIPE);
    }
    pub fn fg_done(&mut self, cmd: vk::CommandBuffer, generated: u32, cpu_ns: i64) {
        self.write(cmd, 3, vk::PipelineStageFlags::BOTTOM_OF_PIPE);
        let s = self.slot() as usize;
        self.slots[s].generated = generated;
        self.slots[s].cpu_ns = cpu_ns;
    }
    pub fn scene_end(&mut self, cmd: vk::CommandBuffer) {
        self.write(cmd, 4, vk::PipelineStageFlags::BOTTOM_OF_PIPE);
    }

    /// The frame was submitted: close it and read an older one. Returns the 10 s summary line
    /// when a window ends (`what` names the engine for it).
    pub fn frame_done(&mut self, what: &str) -> Option<String> {
        if !self.open {
            return None;
        }
        self.open = false;
        if self.frame > READ_BEHIND {
            self.read(self.frame - READ_BEHIND);
        }
        let now = bwl_common::time::now_ns() as i64;
        if now - self.window_start < self.window_ns {
            return None;
        }
        self.window_start = now;
        Some(self.summary(what))
    }

    fn read(&mut self, frame: u64) {
        let s = (frame % u64::from(RING)) as u32;
        let slot = self.slots[s as usize];
        if slot.frame != frame || slot.written == 0 {
            return;
        }
        let mut data = [[0u64; 2]; Q as usize];
        // SAFETY: valid pool; `data` holds Q (value, availability) pairs of u64.
        let r = unsafe {
            self.dev.get_query_pool_results(
                self.pool,
                s * Q,
                &mut data,
                vk::QueryResultFlags::TYPE_64 | vk::QueryResultFlags::WITH_AVAILABILITY,
            )
        };
        if matches!(r, Err(e) if e != vk::Result::NOT_READY) {
            return;
        }
        let ts = |q: usize| -> Option<u64> { (slot.written & (1 << q) != 0 && data[q][1] != 0).then(|| data[q][0] & self.mask) };
        let ms = |a: Option<u64>, b: Option<u64>| -> Option<f32> {
            let (a, b) = (a?, b?);
            (b >= a).then(|| ((b - a) as f64 * self.period_ns / 1e6) as f32)
        };
        let t: Vec<Option<u64>> = (0..Q as usize).map(ts).collect();
        if slot.written & (1 << 3) != 0 && t[3].is_none() {
            self.samples.not_ready += 1;
            return;
        }
        let sm = &mut self.samples;
        sm.frames += 1;
        sm.generated += u64::from(slot.generated);
        if let Some(v) = ms(t[0], t[4]) {
            sm.scene.push(v);
        }
        if slot.generated > 0 {
            if let Some(v) = ms(t[1], t[3]) {
                sm.fg.push(v);
            }
            if let Some(v) = ms(t[1], t[2]) {
                sm.first.push(v);
            }
            if let Some(v) = ms(t[2], t[3]) {
                sm.gen.push(v);
            }
        } else if let Some(v) = ms(t[1], t[3]) {
            sm.hist.push(v);
        }
        if slot.written & (1 << 3) != 0 {
            sm.cpu.push(slot.cpu_ns as f32 / 1e6);
        }
    }

    fn summary(&mut self, what: &str) -> String {
        let sm = std::mem::take(&mut self.samples);
        let (mut scene, mut fg, mut first, mut gen, mut hist, mut cpu) = (sm.scene, sm.fg, sm.first, sm.gen, sm.hist, sm.cpu);
        let fg50 = pct(&mut fg, 0.5);
        self.last_fg_p50 = if fg.is_empty() { -1.0 } else { fg50 };
        let gen_frames = fg.len();
        let per_gen = if gen_frames > 0 { sm.generated as f64 / gen_frames as f64 } else { 0.0 };
        format!(
            "GPU time last {:.0} s ({} frames measured{}): {} on {} real frames with {:.2} generated each: p50 {:.2} / p99 {:.2} ms per real frame (per real frame part {:.2} / {:.2}, generated frames {:.2} / {:.2}); {} frames feeding history only {:.2} / {:.2} | frame command buffer {:.2} / {:.2} ms | frame generation CPU recording {:.3} / {:.3} ms",
            self.window_ns as f64 / 1e9,
            sm.frames,
            if sm.not_ready > 0 { format!(", {} not ready in time", sm.not_ready) } else { String::new() },
            what,
            gen_frames,
            per_gen,
            fg50,
            pct(&mut fg, 0.99),
            pct(&mut first, 0.5),
            pct(&mut first, 0.99),
            pct(&mut gen, 0.5),
            pct(&mut gen, 0.99),
            hist.len(),
            pct(&mut hist, 0.5),
            pct(&mut hist, 0.99),
            pct(&mut scene, 0.5),
            pct(&mut scene, 0.99),
            pct(&mut cpu, 0.5),
            pct(&mut cpu, 0.99),
        )
    }

    /// Frame generation GPU ms per real frame, p50 of the last window (-1 = none yet).
    pub fn fg_p50(&self) -> f32 {
        self.last_fg_p50
    }

}

impl Drop for GpuTimer {
    fn drop(&mut self) {
        // SAFETY: the owner made the device idle before dropping the frame generation.
        unsafe { self.dev.destroy_query_pool(self.pool, None) };
    }
}

#[cfg(test)]
mod tests {
    use super::pct;

    #[test]
    fn percentiles() {
        let mut v = vec![5.0, 1.0, 3.0, 2.0, 4.0];
        assert_eq!(pct(&mut v, 0.5), 3.0);
        assert_eq!(pct(&mut v, 0.99), 5.0);
        assert_eq!(pct(&mut Vec::new(), 0.5), 0.0);
    }
}
