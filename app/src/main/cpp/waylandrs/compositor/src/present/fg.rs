//! Frame generation on the copy path (bwl_framegen): Classic render_impl step 12-16. The copy-path ring
//! keeps at most two frames on the GPU, which is the engines' limit.

use ash::vk;

use super::Presenter;

impl Presenter {
    #[cfg(feature = "framegen")]
    fn fg_mut(&mut self) -> Option<&mut bwl_framegen::FrameGen> {
        match &mut self.dev {
            super::vk::DevState::Up(d) => d.fg.as_mut(),
            _ => None,
        }
    }

    pub fn fg_active(&mut self) -> bool {
        #[cfg(feature = "framegen")]
        {
            self.fg_mut().map(|f| f.active()).unwrap_or(false)
        }
        #[cfg(not(feature = "framegen"))]
        {
            false
        }
    }

    pub(crate) fn fg_extra_images(&mut self) -> u32 {
        #[cfg(feature = "framegen")]
        {
            self.fg_mut().map(|f| f.extra_images()).unwrap_or(0)
        }
        #[cfg(not(feature = "framegen"))]
        {
            0
        }
    }

    pub(crate) fn fg_note_acquire(&mut self, wait_ns: i64) {
        #[cfg(feature = "framegen")]
        if let Some(f) = self.fg_mut() {
            f.note_acquire(wait_ns);
        }
        #[cfg(not(feature = "framegen"))]
        let _ = wait_ns;
    }

    /// The engine can run on frames of this format (FP16 for HDR frames into an HDR10 swapchain).
    pub(crate) fn fg_format_ok(&mut self, fmt: vk::Format) -> bool {
        #[cfg(feature = "framegen")]
        {
            self.fg_mut().map(|f| f.format_ok(fmt)).unwrap_or(false)
        }
        #[cfg(not(feature = "framegen"))]
        {
            let _ = fmt;
            false
        }
    }

    pub(crate) fn fg_presented(&mut self, generated: u32) {
        #[cfg(feature = "framegen")]
        if let Some(f) = self.fg_mut() {
            f.presented(generated);
        }
        #[cfg(not(feature = "framegen"))]
        let _ = generated;
    }

    /// The last vsync tick and the measured refresh period (server on_vsync, every tick).
    pub fn note_vsync(&mut self, v: crate::host::Vsync, refresh_ns: i64) {
        self.vsync = v;
        self.refresh_ns = refresh_ns;
    }

    /// Run the engine on the composed frame `image` (GENERAL, `fmt`). Returns the generated frames, oldest
    /// first, and the desired on-screen time of every present of this frame (generated first, the real
    /// frame last; CLOCK_MONOTONIC ns, 0 = as soon as possible; empty = Classic FIFO order).
    /// `sampled` = a shader pass reads them next (FG-first: the effects chain), else a blit.
    pub(crate) fn fg_run(&mut self, cmd: vk::CommandBuffer, image: vk::Image, w: i32, h: i32, fmt: vk::Format, sampled: bool) -> (Vec<(vk::Image, i32, i32)>, Vec<u64>) {
        #[cfg(feature = "framegen")]
        {
            let now = bwl_common::time::now_ns();
            let tl = self.fg_timeline();
            let Some(f) = self.fg_mut() else { return (Vec::new(), Vec::new()) };
            let consumer = if sampled { bwl_framegen::Consumer::Shader } else { bwl_framegen::Consumer::Transfer };
            let input = bwl_framegen::RunInput { image, width: w.max(0) as u32, height: h.max(0) as u32, format: fmt, consumer };
            let out = match tl {
                Some((period, slot)) => {
                    let slots = [slot];
                    f.run(cmd, &input, Some(&bwl_framegen::VsyncTimeline { now_ns: now, period_ns: period, slots: &slots }))
                }
                None => f.run(cmd, &input, None),
            };
            let gen = (0..out.generated as usize).filter_map(|k| out.image(k).map(|i| (i, out.width as i32, out.height as i32))).collect();
            let when = if tl.is_some() { out.targets.iter().take(out.presents()).map(|t| t.desired_present_ns).collect() } else { Vec::new() };
            (gen, when)
        }
        #[cfg(not(feature = "framegen"))]
        {
            let _ = (cmd, image, w, h, fmt, sampled);
            (Vec::new(), Vec::new())
        }
    }

    /// The frame-generation timeline (bwl_framegen's vsync-timeline pacer) from the Choreographer data of
    /// the last tick: its preferred frame timeline (vsync id, expected present time, deadline) and the
    /// refresh interval; the pacer extrapolates the slots after it. None = Classic FIFO pacing: no frame
    /// timeline (Java ticks, Android below 13), no VK_GOOGLE_display_timing (the targets could not reach
    /// the screen), or BANNER_WLRS_FG_TIMELINE=0.
    #[cfg(feature = "framegen")]
    fn fg_timeline(&self) -> Option<(u64, bwl_framegen::VsyncSlot)> {
        if !crate::cfg::switches().fg_timeline || self.dev().map(|d| d.display_timing.is_none()).unwrap_or(true) {
            return None;
        }
        let (period, slot) = timeline_from_vsync(&self.vsync, self.refresh_ns)?;
        Some((period, bwl_framegen::VsyncSlot { vsync_id: slot.0, expected_present_ns: slot.1, deadline_ns: slot.2 }))
    }
}

/// The refresh interval and the preferred frame timeline (vsync id, expected present, deadline) of a tick,
/// or None when the tick carries no frame timeline. The interval is the tick-to-tick Choreographer
/// interval unless that skipped a refresh (then the measured average period).
#[cfg_attr(not(feature = "framegen"), allow(dead_code))]
pub(crate) fn timeline_from_vsync(v: &crate::host::Vsync, refresh_ns: i64) -> Option<(u64, (i64, u64, u64))> {
    if v.expected_present_ns <= 0 {
        return None;
    }
    let period = if v.interval_ns > 0 && (refresh_ns <= 0 || v.interval_ns < refresh_ns + refresh_ns / 2) { v.interval_ns } else { refresh_ns };
    if period <= 0 {
        return None;
    }
    Some((period as u64, (if v.vsync_id > 0 { v.vsync_id } else { -1 }, v.expected_present_ns as u64, v.deadline_ns.max(0) as u64)))
}

/// The desiredPresentTime handed to VK_GOOGLE_display_timing for a pacer target: half a refresh early,
/// so SurfaceFlinger shows the frame on the target's own vsync even when its expected present time
/// differs by a little from Choreographer's (a later time would hold the frame one refresh longer).
pub(crate) fn desired_present_time(target_ns: u64, period_ns: i64) -> u64 {
    if target_ns == 0 {
        return 0;
    }
    target_ns.saturating_sub((period_ns.max(0) / 2) as u64).max(1)
}

#[cfg(test)]
mod tests {
    use super::{desired_present_time, timeline_from_vsync};
    use crate::host::Vsync;

    const P: i64 = 8_333_333;

    #[test]
    fn timeline_comes_from_the_choreographer_tick() {
        let v = Vsync { frame_time_ns: 1_000, vsync_id: 77, expected_present_ns: 25_000_000, deadline_ns: 20_000_000, interval_ns: P, source_own: true };
        assert_eq!(timeline_from_vsync(&v, P), Some((P as u64, (77, 25_000_000, 20_000_000))));
        // A tick that skipped a refresh reports twice the interval: the measured period wins.
        let skipped = Vsync { interval_ns: 2 * P, ..v };
        assert_eq!(timeline_from_vsync(&skipped, P).map(|t| t.0), Some(P as u64));
        // First tick (no interval yet): the measured period.
        let first = Vsync { interval_ns: 0, ..v };
        assert_eq!(timeline_from_vsync(&first, P).map(|t| t.0), Some(P as u64));
        // No frame timeline (Java ticks, postFrameCallback64 below Android 13): Classic FIFO pacing.
        assert_eq!(timeline_from_vsync(&Vsync { expected_present_ns: 0, ..v }, P), None);
        assert_eq!(timeline_from_vsync(&Vsync { interval_ns: 0, ..v }, 0), None);
        assert_eq!(timeline_from_vsync(&Vsync { vsync_id: 0, ..v }, P).map(|t| (t.1).0), Some(-1));
    }

    #[test]
    fn desired_present_time_lands_on_the_target_refresh() {
        assert_eq!(desired_present_time(0, P), 0, "ASAP stays ASAP");
        assert_eq!(desired_present_time(100_000_000, P), 100_000_000 - (P / 2) as u64);
        assert!(desired_present_time(100_000_000, P) > 100_000_000 - P as u64, "never as early as the refresh before");
    }
}
