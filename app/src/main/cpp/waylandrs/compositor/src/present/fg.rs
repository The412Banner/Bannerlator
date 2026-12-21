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

    /// The order for this frame (frame generation and effects both on): `None` switch = LSFG goes
    /// first when that costs less; Win-FG, WFG and HDR output keep effects first.
    pub(crate) fn fg_goes_first(&mut self, scene: (i32, i32), out: (i32, i32), hdr: bool) -> bool {
        if let Some(v) = crate::cfg::switches().fg_first {
            return v;
        }
        #[cfg(feature = "framegen")]
        if !hdr {
            use bwl_framegen::controls::{running, Running};
            let (engine, g) = running();
            let cost = match engine {
                Running::Lsfg4 => LSFG4_COST,
                Running::Lsfg31 => LSFG31_COST,
                Running::WinFg | Running::Wfg => return false,
            };
            if let Some(fx) = self.fx.as_ref() {
                let plan = bwl_fx::plan_chain(fx.effects.settings(), scene.0, scene.1, out.0, out.1);
                return plan.runs && fg_before_effects(cost, g, scene, (plan.width, plan.height), plan.passes);
            }
        }
        let _ = (scene, out, hdr);
        false
    }

    /// Generated-frame images were destroyed: the effects chain drops its views of them.
    pub(crate) fn fg_forget_dropped(&mut self) {
        #[cfg(feature = "framegen")]
        {
            let gone = self.fg_mut().map(|f| f.take_dropped()).unwrap_or_default();
            if let Some(fx) = self.fx.as_mut() {
                for img in gone {
                    fx.forget_image(img);
                }
            }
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

    /// GPU timestamps around the frame's first command buffer while frame generation runs (the
    /// framegen "GPU time" 10 s line): at its start, and before it ends.
    pub(crate) fn fg_scene_begin(&mut self, cmd: vk::CommandBuffer) {
        #[cfg(feature = "framegen")]
        if let Some(f) = self.fg_mut() {
            f.scene_begin(cmd);
        }
        #[cfg(not(feature = "framegen"))]
        let _ = cmd;
    }

    pub(crate) fn fg_scene_end(&mut self, cmd: vk::CommandBuffer) {
        #[cfg(feature = "framegen")]
        if let Some(f) = self.fg_mut() {
            f.scene_end(cmd);
        }
        #[cfg(not(feature = "framegen"))]
        let _ = cmd;
    }

    /// The last vsync tick and the measured refresh period (server on_vsync, every tick).
    pub fn note_vsync(&mut self, v: crate::host::Vsync, refresh_ns: i64) {
        self.vsync = v;
        self.refresh_ns = refresh_ns;
    }

    /// Run the engine on the composed frame `image` (GENERAL, `fmt`): the generated frames, oldest first,
    /// and the wanted on-screen time of every present of this frame (generated first, the real frame
    /// last; CLOCK_MONOTONIC ns, 0 = as soon as possible; empty = Classic FIFO order).
    /// `sampled` = a shader pass reads them next (FG-first: the effects chain), else a blit.
    pub(crate) fn fg_run(&mut self, cmd: vk::CommandBuffer, image: vk::Image, w: i32, h: i32, fmt: vk::Format, sampled: bool) -> FgFrame {
        #[cfg(feature = "framegen")]
        {
            let now = bwl_common::time::now_ns();
            let tl = self.fg_timeline();
            let Some(f) = self.fg_mut() else { return FgFrame::default() };
            let consumer = if sampled { bwl_framegen::Consumer::Shader } else { bwl_framegen::Consumer::Transfer };
            let input = bwl_framegen::RunInput { image, width: w.max(0) as u32, height: h.max(0) as u32, format: fmt, consumer };
            let out = match tl {
                Some((period, slot)) => {
                    let slots = [slot];
                    f.run(cmd, &input, Some(&bwl_framegen::VsyncTimeline { now_ns: now, period_ns: period, slots: &slots }))
                }
                None => f.run(cmd, &input, None),
            };
            FgFrame {
                gen: (0..out.generated as usize).filter_map(|k| out.image(k).map(|i| (i, out.width as i32, out.height as i32))).collect(),
                when: if tl.is_some() { out.targets.iter().take(out.presents()).map(|t| t.desired_present_ns).collect() } else { Vec::new() },
                source: out.source,
                wanted: out.wanted,
                left_queue: out.left_out_queue,
                left_bound: out.left_out_bound,
            }
        }
        #[cfg(not(feature = "framegen"))]
        {
            let _ = (cmd, image, w, h, fmt, sampled);
            FgFrame::default()
        }
    }

    /// A scene showed the same picture as the last frame-generation source and presented nothing.
    pub fn fg_debug_held(&mut self) {
        if crate::cfg::switches().fg_debug {
            self.fg_dbg.held();
        }
    }

    /// The 10 s frame-generation debug summary (stats timer).
    pub fn fg_debug_window(&mut self) {
        if crate::cfg::switches().fg_debug {
            self.fg_dbg.window_line(self.refresh_ns);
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

/// GPU time per pixel relative to one effect pass: per real frame, per generated frame. Adreno 830,
/// DiRT 1280x720 -> 1920x1080, 12-21: effect pass 0.18 ms/Mpix, LSFG 4 1.67 + 0.28, LSFG 3.1 0.28 + 0.34.
#[cfg_attr(not(feature = "framegen"), allow(dead_code))]
const LSFG4_COST: (f64, f64) = (9.0, 1.5);
#[cfg_attr(not(feature = "framegen"), allow(dead_code))]
const LSFG31_COST: (f64, f64) = (1.55, 1.9);

/// Frame generation before the screen effects (at game size, the effects then run on every shown frame)
/// instead of after them (at output size)? True when the pixels it saves outweigh the repeated passes.
#[cfg_attr(not(feature = "framegen"), allow(dead_code))]
pub(crate) fn fg_before_effects(cost: (f64, f64), generations: u32, scene: (i32, i32), out: (i32, i32), passes: i32) -> bool {
    let px = |(w, h): (i32, i32)| f64::from(w.max(0)) * f64::from(h.max(0));
    let g = f64::from(generations);
    let saved = (px(out) - px(scene)) * (cost.0 + cost.1 * g);
    generations > 0 && saved > px(out) * f64::from(passes.max(0)) * g
}

/// One composed frame through frame generation (Presenter::fg_run).
#[derive(Default)]
pub(crate) struct FgFrame {
    /// Generated frames, oldest first: (image, width, height).
    pub gen: Vec<(vk::Image, i32, i32)>,
    /// Wanted on-screen time per present (generated first, real last); empty = Classic FIFO order.
    pub when: Vec<u64>,
    /// The engine's source frame number, the generated frames it planned and what pacing left out
    /// (queue rule, bound on how far ahead).
    pub source: u64,
    pub wanted: u32,
    pub left_queue: u32,
    pub left_bound: u32,
}

/// Per-frame debug lines stop after this many per arming (the 10 s summary goes on).
const DEBUG_LINES: u32 = 3000;
const DEBUG_PENDING: usize = 256;

#[derive(Clone, Copy)]
struct DbgPresent {
    seq: u64,
    id: u32,
    real: bool,
    k: u32,
    n: u32,
    source: u64,
    target: u64,
}

#[derive(Default)]
struct DbgWindow {
    sources: u32,
    unplanned: u32,
    wanted: u32,
    left_queue: u32,
    left_bound: u32,
    queued_gen: u32,
    queued_real: u32,
    held: u32,
    shown: u32,
    shown_gen: u32,
    out_of_order: u32,
    same_refresh: u32,
    late: u32,
    not_shown: u32,
    gaps: Vec<i64>,
}

/// BANNER_WLRS_FG_DEBUG=1: proof of the frame-generation cadence in the session log ("framegen"):
/// one line per present (sequence, real or generated, source frame, wanted on-screen time), one per
/// on-screen time read back through VK_GOOGLE_display_timing (with LATE / OUT OF ORDER / SAME REFRESH
/// marks), one per source frame whose generated frames were left out or not planned (and why), one per
/// held scene, and a summary every 10 s. Generated frames carry their own present ids (high bit set)
/// only while this is on.
#[derive(Default)]
pub(crate) struct FgDebug {
    lines: u32,
    seq: u64,
    gen_ids: u32,
    was_on: bool,
    pending: std::collections::VecDeque<DbgPresent>,
    /// The last present read back: (seq, actual on-screen time).
    last_shown: Option<(u64, i64)>,
    win: DbgWindow,
}

fn ms(ns: i64) -> f64 {
    ns as f64 / 1e6
}

impl FgDebug {
    fn line(&mut self, msg: std::fmt::Arguments<'_>) {
        if self.lines < DEBUG_LINES {
            self.lines += 1;
            crate::slog::log("framegen", &format!("fg debug: {msg}"));
        }
    }

    /// Every copy-path frame: frame generation on or off for it. Off -> on starts a new line budget.
    pub fn armed(&mut self, on: bool) {
        if on && !self.was_on {
            self.lines = 0;
            self.pending.clear();
            self.last_shown = None;
        }
        self.was_on = on;
    }

    /// A present id for a generated frame (high bit set; real frames keep the ring sequence id).
    pub fn gen_id(&mut self) -> u32 {
        self.gen_ids = self.gen_ids.wrapping_add(1);
        0x8000_0000 | (self.gen_ids & 0x7fff_ffff)
    }

    /// Present ids are waiting for their on-screen time.
    pub fn waiting(&self) -> bool {
        !self.pending.is_empty()
    }

    pub fn source(&mut self, f: &FgFrame) {
        self.win.sources += 1;
        self.win.wanted += f.wanted;
        self.win.left_queue += f.left_queue;
        self.win.left_bound += f.left_bound;
        if f.wanted == 0 {
            self.win.unplanned += 1;
            self.line(format_args!("source #{}: the engine planned no generated frame (warming up, or re-priming its history)", f.source));
        } else if f.left_queue + f.left_bound > 0 {
            self.line(format_args!("source #{}: {} generated frame(s) planned, left out {} (more than two images queued past the next refresh) + {} (the real frame would land too far ahead)",
                                   f.source, f.wanted, f.left_queue, f.left_bound));
        }
    }

    pub fn held(&mut self) {
        self.win.held += 1;
        self.line(format_args!("scene held: the same picture as the last source frame (its presents are queued)"));
    }

    /// Present `k` of `n + 1` of a source frame went to the swapchain. `id` 0 = no on-screen time will
    /// come back (no VK_GOOGLE_display_timing).
    #[allow(clippy::too_many_arguments)]
    pub fn queued(&mut self, id: u32, real: bool, k: u32, n: u32, source: u64, target: u64, desired: u64, now: i64) {
        self.seq += 1;
        if real {
            self.win.queued_real += 1;
        } else {
            self.win.queued_gen += 1;
        }
        let what = if real { "real".to_string() } else { format!("generated {}/{}", k + 1, n) };
        let seq = self.seq;
        if target > 0 {
            self.line(format_args!("queued #{} {} of source #{} at {:.2} ms: wanted on screen at {:.2} ms (+{:.2} ms), desired present time {:.2} ms",
                                   seq, what, source, ms(now), ms(target as i64), ms(target as i64 - now), ms(desired as i64)));
        } else {
            self.line(format_args!("queued #{} {} of source #{} at {:.2} ms: as soon as possible (FIFO order)", seq, what, source, ms(now)));
        }
        if id == 0 {
            return;
        }
        if self.pending.len() >= DEBUG_PENDING {
            self.pending.pop_front();
            self.win.not_shown += 1;
        }
        self.pending.push_back(DbgPresent { seq: self.seq, id, real, k, n, source, target });
    }

    /// A VK_GOOGLE_display_timing record. `actual` 0 = never shown.
    pub fn shown(&mut self, id: u32, actual: i64, period: i64) {
        let Some(pos) = self.pending.iter().position(|p| p.id == id) else { return };
        let Some(p) = self.pending.remove(pos) else { return };
        // Presents queued before this one that never came back were not shown.
        while self.pending.front().map(|q| q.seq < p.seq).unwrap_or(false) {
            self.pending.pop_front();
            self.win.not_shown += 1;
        }
        let what = if p.real { "real".to_string() } else { format!("generated {}/{}", p.k + 1, p.n) };
        if actual <= 0 {
            self.win.not_shown += 1;
            self.line(format_args!("shown #{} {} of source #{}: never (dropped by the display)", p.seq, what, p.source));
            return;
        }
        self.win.shown += 1;
        if !p.real {
            self.win.shown_gen += 1;
        }
        let mut marks = String::new();
        let mut gap_txt = String::new();
        if let Some((lseq, lt)) = self.last_shown {
            let gap = actual - lt;
            if p.seq > lseq && gap < 0 {
                self.win.out_of_order += 1;
                marks.push_str(" OUT OF ORDER");
            } else if p.seq > lseq && period > 0 && gap < period / 2 {
                self.win.same_refresh += 1;
                marks.push_str(" SAME REFRESH");
            }
            if p.seq == lseq + 1 && gap >= 0 {
                self.win.gaps.push(gap);
            }
            gap_txt = format!("; +{:.2} ms after #{}", ms(gap), lseq);
        }
        let mut target_txt = String::new();
        if p.target > 0 {
            let err = actual - p.target as i64;
            if period > 0 && err > period / 2 {
                self.win.late += 1;
                marks.push_str(" LATE");
            }
            target_txt = format!(" (wanted {:.2} ms, {:+.2} ms)", ms(p.target as i64), ms(err));
        }
        if self.last_shown.map(|(s, _)| p.seq > s).unwrap_or(true) {
            self.last_shown = Some((p.seq, actual));
        }
        self.line(format_args!("shown #{} {} of source #{} at {:.2} ms{}{}{}", p.seq, what, p.source, ms(actual), target_txt, gap_txt, marks));
    }

    pub fn window_line(&mut self, period: i64) {
        let mut w = std::mem::take(&mut self.win);
        if w.sources == 0 && w.held == 0 && w.shown == 0 {
            return;
        }
        let (p50, p99) = (crate::stats::pct(&mut w.gaps, 0.5), crate::stats::pct(&mut w.gaps, 0.99));
        crate::slog::log("framegen", &format!(
            "fg debug last 10 s: {} source frames ({} with nothing planned), {} generated planned, {} queued (left out: {} queue rule, {} bound) + {} real | {} scenes held (same picture) | on screen: {} read back ({} generated), {} out of order, {} on the same refresh as the one before, {} late (over half a refresh after the wanted time), {} never shown | between consecutive presents p50 {:.2} / p99 {:.2} ms (refresh {:.2} ms)",
            w.sources, w.unplanned, w.wanted, w.queued_gen, w.left_queue, w.left_bound, w.queued_real, w.held, w.shown, w.shown_gen,
            w.out_of_order, w.same_refresh, w.late, w.not_shown, p50, p99, ms(period)));
    }
}

/// Frame generation takes every picture once. The compositor composes a scene on every refresh some
/// client commits on, and many commit without a new buffer (frame-callback loops): at 120 Hz with a
/// 60 fps game every second scene shows the same game frame. Handed to the engine, such a repeat is a
/// "new" source frame half a game frame after the last one: it interpolates the frame with itself, asks
/// for its own presents on top of the previous frame's, and the queue guard then leaves the real
/// generated frames out (Odin 3, 2026-12-21: ~1160 scenes per 10 s for 600 game frames, ~50 of every 60
/// generated frames left out). A repeat scene presents nothing instead: what frame generation queued for
/// the coming refreshes is the picture. The key is [`fg_scene_key`].
#[derive(Debug, Default)]
pub struct FgSourceGate {
    last: Option<u64>,
}

impl FgSourceGate {
    /// False = the same picture as the last source frame: present nothing.
    pub fn admit(&self, key: u64) -> bool {
        self.last != Some(key)
    }

    /// The scene with this key went through frame generation and was presented.
    pub fn taken(&mut self, key: u64) {
        self.last = Some(key);
    }

    /// Frame generation off, or the scene took another route: the next scene is a source frame.
    pub fn reset(&mut self) {
        self.last = None;
    }
}

/// What a composed scene shows: `content` (bumped whenever a buffer, colour description, effect setting
/// or output changes; nothing else changes pixels without changing the draw list), the scene size, its
/// HDR route and every draw (image, source and destination rectangles, blending, surface) in order.
pub(crate) fn fg_scene_key(content: u64, w: i32, h: i32, route: i32, draws: &[super::Draw]) -> u64 {
    use std::hash::{Hash, Hasher};
    let mut s = std::collections::hash_map::DefaultHasher::new();
    (content, w, h, route, draws.len()).hash(&mut s);
    for d in draws {
        (d.img.0, d.sx.to_bits(), d.sy.to_bits(), d.sw.to_bits(), d.sh.to_bits(), d.dx, d.dy, d.dw, d.dh, d.blend, d.sid).hash(&mut s);
    }
    s.finish()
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
    fn lsfg_goes_before_the_effects_when_cheaper() {
        use super::{LSFG31_COST, LSFG4_COST};
        let first = |g, scene, out, passes| super::fg_before_effects(LSFG4_COST, g, scene, out, passes);
        let first31 = |g, scene, out, passes| super::fg_before_effects(LSFG31_COST, g, scene, out, passes);
        let (hd, fhd) = ((1280, 720), (1920, 1080));
        for g in 1..=3 {
            assert!(first(g, hd, fhd, 1), "upscaler only, x{}", g + 1);
            assert!(first(g, hd, fhd, 2), "upscaler + one effect, x{}", g + 1);
            assert!(!first(g, fhd, fhd, 1), "nothing to save at the same size");
            assert!(!first(g, fhd, hd, 1), "game larger than the output");
        }
        assert!(!first(3, hd, fhd, 4), "many effects on 3 generated frames cost more than LSFG saves");
        assert!(!first(1, (1800, 1012), fhd, 2), "small size gap");
        assert!(!first(0, hd, fhd, 1), "nothing generated");
        for g in 1..=3 {
            assert!(first31(g, hd, fhd, 1), "3.1, upscaler only, x{}", g + 1);
        }
        assert!(!first31(1, hd, fhd, 2), "3.1 is light: a second effect pass costs more than it saves");
    }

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
    fn source_gate_holds_repeats_only() {
        use super::{fg_scene_key, FgSourceGate};
        use crate::present::{Draw, ImgId};
        let d = |img: u32, dx: i32| Draw { img: ImgId(img), sx: 0.0, sy: 0.0, sw: 1280.0, sh: 720.0, dx, dy: 0, dw: 1280, dh: 720, blend: false, sid: 3 };
        let k1 = fg_scene_key(7, 1280, 720, 0, &[d(1, 0)]);
        assert_eq!(k1, fg_scene_key(7, 1280, 720, 0, &[d(1, 0)]), "deterministic");
        assert_ne!(k1, fg_scene_key(8, 1280, 720, 0, &[d(1, 0)]), "new content");
        assert_ne!(k1, fg_scene_key(7, 1280, 720, 0, &[d(2, 0)]), "another buffer");
        assert_ne!(k1, fg_scene_key(7, 1280, 720, 0, &[d(1, 4)]), "moved");
        assert_ne!(k1, fg_scene_key(7, 1280, 720, 2, &[d(1, 0)]), "HDR route");
        assert_ne!(k1, fg_scene_key(7, 1920, 1080, 0, &[d(1, 0)]), "scene size");
        let mut g = FgSourceGate::default();
        assert!(g.admit(k1));
        g.taken(k1);
        assert!(!g.admit(k1), "the same picture again is held");
        assert!(g.admit(fg_scene_key(8, 1280, 720, 0, &[d(1, 0)])));
        g.reset();
        assert!(g.admit(k1), "after a reset the next scene is a source frame");
    }

    #[test]
    fn debug_readback_marks_order_refresh_and_lateness() {
        use super::{FgDebug, FgFrame};
        let mut d = FgDebug::default();
        d.armed(true);
        d.source(&FgFrame { source: 1, wanted: 1, ..Default::default() });
        let t0 = 1_000_000_000i64;
        let target = |k: i64| (t0 + 3 * P + k * P) as u64;
        // Four presents queued: generated, real, generated, real (ids as the copy path gives them).
        let g1 = d.gen_id();
        d.queued(g1, false, 0, 1, 1, target(0), target(0) - P as u64 / 2, t0);
        d.queued(7, true, 1, 1, 1, target(1), target(1) - P as u64 / 2, t0);
        let g2 = d.gen_id();
        d.queued(g2, false, 0, 1, 2, target(2), 0, t0 + 2 * P);
        d.queued(8, true, 1, 1, 2, target(3), 0, t0 + 2 * P);
        assert!(g1 & 0x8000_0000 != 0 && g2 != g1);
        assert!(d.waiting());
        d.shown(99, t0, P); // not ours: ignored
        d.shown(g1, target(0) as i64 + 100_000, P);
        d.shown(7, target(1) as i64, P);
        // The next generated frame comes back on the same refresh as the real one before it (a refresh
        // early), the real frame after it a whole refresh late.
        d.shown(g2, target(1) as i64 + 200_000, P);
        d.shown(8, target(3) as i64 + P, P);
        assert!(!d.waiting());
        let w = &d.win;
        assert_eq!((w.sources, w.wanted, w.queued_gen, w.queued_real), (1, 1, 2, 2));
        assert_eq!((w.shown, w.shown_gen, w.same_refresh, w.late, w.out_of_order, w.not_shown), (4, 2, 1, 1, 0, 0));
        // A present that never comes back is counted once a later one does.
        let g3 = d.gen_id();
        d.queued(g3, false, 0, 1, 3, target(4), 0, t0 + 4 * P);
        d.queued(9, true, 1, 1, 3, target(5), 0, t0 + 4 * P);
        d.shown(9, target(5) as i64, P);
        assert_eq!(d.win.not_shown, 1);
        d.window_line(P);
        assert_eq!(d.win.shown, 0, "the summary starts a new window");
    }

    #[test]
    fn desired_present_time_lands_on_the_target_refresh() {
        assert_eq!(desired_present_time(0, P), 0, "ASAP stays ASAP");
        assert_eq!(desired_present_time(100_000_000, P), 100_000_000 - (P / 2) as u64);
        assert!(desired_present_time(100_000_000, P) > 100_000_000 - P as u64, "never as early as the refresh before");
    }
}
