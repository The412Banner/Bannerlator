//! Effect settings (effects_chain.c:47-158): written by the JNI setters on any thread, snapshotted by
//! the chain once per frame, one `effects` log line per change.

use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, LazyLock, Mutex};

/// `nativeSetUpscaler` values.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(i32)]
pub enum Scaling {
    None = 0,
    Linear = 1,
    Nearest = 2,
    Sgsr = 3,
    Fsr = 4,
    FsrFit = 5,
    Sharpen = 6,
    Nis = 7,
    SgsrHq = 8,
    /// Our own network on the NPU (npu.rs), the smooth and the crisp one; SGSR HQ where it cannot run.
    NpuSmooth = 9,
    NpuCrisp = 10,
}

impl Scaling {
    pub fn from_i32(m: i32) -> Option<Scaling> {
        Some(match m {
            0 => Scaling::None,
            1 => Scaling::Linear,
            2 => Scaling::Nearest,
            3 => Scaling::Sgsr,
            4 => Scaling::Fsr,
            5 => Scaling::FsrFit,
            6 => Scaling::Sharpen,
            7 => Scaling::Nis,
            8 => Scaling::SgsrHq,
            9 => Scaling::NpuSmooth,
            10 => Scaling::NpuCrisp,
            _ => return None,
        })
    }

    /// Classic `scaling_name` ("?" out of range).
    pub fn name_of(m: i32) -> &'static str {
        const N: [&str; 11] = ["None", "Linear", "Nearest", "SGSR", "FSR", "FSR Fit", "Sharpen", "NIS", "SGSR HQ", "NPU Smooth", "NPU Crisp"];
        usize::try_from(m).ok().and_then(|i| N.get(i)).copied().unwrap_or("?")
    }
}

/// Where the effects run relative to frame generation (NEW; the chain only carries the flag).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum FxOrder {
    /// Scaling + effects on the scene, then frame generation on the result (vk_present.c order).
    #[default]
    Classic,
    /// Frame generation at the scene (game) size, then scaling + effects on every output frame.
    FrameGenFirst,
}

/// One snapshot of the settings (Classic `struct fx_settings`).
#[derive(Clone, Debug, PartialEq)]
pub struct FxSettings {
    /// 0..10 (see [`Scaling`]).
    pub scaling: i32,
    /// 0..100, the upscaler's own slider.
    pub sharp_pct: i32,
    pub cas_on: bool,
    pub cas_pct: i32,
    /// The fake-HDR shader.
    pub hdr_on: bool,
    pub deband_on: bool,
    /// 0..200.
    pub deband_pct: i32,
    /// Derived: the colour grade is not neutral (exact compare of the raw sliders).
    pub color_on: bool,
    /// Shader units (mapped + clamped).
    pub brightness: f32,
    pub contrast: f32,
    pub gamma: f32,
    pub saturation: f32,
    /// Slider units, for the log.
    pub b_raw: f32,
    pub c_raw: f32,
    pub s_raw: f32,
    pub fxaa: bool,
    pub toon: bool,
    pub crt: bool,
    pub ntsc: bool,
    /// At most 47 bytes (Classic `char[48]`).
    pub look: String,
    pub order: FxOrder,
}

impl Default for FxSettings {
    /// Classic `g_set` initialiser (effects_chain.c:63-65).
    fn default() -> Self {
        FxSettings {
            scaling: 0,
            sharp_pct: 75,
            cas_on: false,
            cas_pct: 60,
            hdr_on: false,
            deband_on: false,
            deband_pct: 100,
            color_on: false,
            brightness: 0.0,
            contrast: 0.0,
            gamma: 1.0,
            saturation: 1.0,
            b_raw: 0.0,
            c_raw: 0.0,
            s_raw: 100.0,
            fxaa: false,
            toon: false,
            crt: false,
            ntsc: false,
            look: "Off".to_string(),
            order: FxOrder::Classic,
        }
    }
}

impl FxSettings {
    /// Modes 3..10 (SGSR, FSR, FSR Fit, Sharpen, NIS, SGSR HQ, NPU Smooth, NPU Crisp).
    pub fn spatial_mode(&self) -> bool {
        (3..=10).contains(&self.scaling)
    }

    /// Which network of the NPU modes: 0 = smooth, 1 = crisp.
    pub fn npu_variant(&self) -> Option<i32> {
        (9..=10).contains(&self.scaling).then_some(self.scaling - 9)
    }

    pub fn cas_active(&self) -> bool {
        self.cas_on && self.cas_pct > 0
    }

    /// fxaa + toon + colour + CAS + HDR + NTSC + CRT + deband.
    pub fn effect_count(&self) -> i32 {
        [self.fxaa, self.toon, self.color_on, self.cas_active(), self.hdr_on, self.ntsc, self.crt, self.deband_on]
            .iter()
            .filter(|b| **b)
            .count() as i32
    }

    /// Classic `vkp_effects_active`: a spatial mode or any effect. None/Linear/Nearest alone = not active.
    pub fn active(&self) -> bool {
        self.spatial_mode() || self.effect_count() > 0
    }

    /// The `effects` session-log line (effects_chain.c:124-147).
    pub fn log_line(&self) -> String {
        if !self.spatial_mode() && self.effect_count() == 0 {
            let mut l = format!("all off: scaling={} (plain blit)", Scaling::name_of(self.scaling));
            if self.order == FxOrder::FrameGenFirst {
                l.push_str(", effects after frame generation");
            }
            return l;
        }
        let mut l = format!("scaling={}", Scaling::name_of(self.scaling));
        if self.spatial_mode() {
            l.push_str(&format!(" {}%", self.sharp_pct));
        }
        if self.cas_active() {
            l.push_str(&format!(", CAS on {}%", self.cas_pct));
        } else {
            l.push_str(", CAS off");
        }
        l.push_str(&format!(", Look=\"{}\"", self.look));
        if self.color_on {
            l.push_str(&format!(
                ", colour b={:+.0} c={:+.0} g={:.2} s={:.0}%",
                self.b_raw, self.c_raw, self.gamma, self.s_raw
            ));
        }
        for (on, what) in [(self.fxaa, ", FXAA on"), (self.toon, ", Toon on"), (self.hdr_on, ", HDR on"), (self.ntsc, ", NTSC on"), (self.crt, ", CRT on")] {
            if on {
                l.push_str(what);
            }
        }
        if self.deband_on {
            l.push_str(&format!(", Deband on {}%", self.deband_pct));
        }
        if self.order == FxOrder::FrameGenFirst {
            l.push_str(", effects after frame generation");
        }
        l
    }
}

fn clampf(v: f32, lo: f32, hi: f32) -> f32 {
    if v < lo {
        lo
    } else if v > hi {
        hi
    } else {
        v
    }
}

/// Classic `snprintf(look, 48, "%s", name && *name ? name : "Custom")`: at most 47 bytes, cut on a
/// character boundary.
fn look_name(name: Option<&str>) -> String {
    let n = match name {
        Some(s) if !s.is_empty() => s,
        _ => "Custom",
    };
    let mut end = n.len().min(47);
    while !n.is_char_boundary(end) {
        end -= 1;
    }
    n[..end].to_string()
}

struct Shared {
    set: Mutex<FxSettings>,
    changed: AtomicBool,
}

/// The settings handle the JNI setters write (cheap to clone; `Send + Sync`).
#[derive(Clone)]
pub struct EffectsControl(Arc<Shared>);

impl Default for EffectsControl {
    fn default() -> Self {
        Self::new()
    }
}

static GLOBAL: LazyLock<EffectsControl> = LazyLock::new(EffectsControl::new);

impl EffectsControl {
    pub fn new() -> Self {
        EffectsControl(Arc::new(Shared { set: Mutex::new(FxSettings::default()), changed: AtomicBool::new(false) }))
    }

    /// One process-wide handle (Classic's globals): settings made before the device exists stay.
    pub fn global() -> &'static EffectsControl {
        &GLOBAL
    }

    fn edit(&self, f: impl FnOnce(&mut FxSettings)) {
        let mut g = match self.0.set.lock() {
            Ok(g) => g,
            Err(p) => p.into_inner(),
        };
        f(&mut g);
        self.0.changed.store(true, Ordering::Release);
    }

    /// 0=None 1=Linear 2=Nearest 3=SGSR 4=FSR 5=FSR Fit 6=Sharpen 7=NIS 8=SGSR HQ 9=NPU Smooth 10=NPU Crisp; out of range -> 0.
    pub fn set_scaling(&self, mode: i32) {
        let m = if (0..=10).contains(&mode) { mode } else { 0 };
        self.edit(|s| s.scaling = m);
    }

    /// 0..100: RCAS lobe (FSR/Sharpen), SGSR EdgeSharpness 0.5..4.5, NIS sharpness.
    pub fn set_upscale_sharpness(&self, pct: i32) {
        let p = pct.clamp(0, 100);
        self.edit(|s| s.sharp_pct = p);
    }

    pub fn set_cas(&self, enabled: bool, pct: i32) {
        let p = pct.clamp(0, 100);
        self.edit(|s| {
            s.cas_on = enabled;
            s.cas_pct = p;
        });
    }

    /// The fake-HDR SDR effect (hdr.frag), NOT the HDR composition.
    pub fn set_hdr(&self, enabled: bool) {
        self.edit(|s| s.hdr_on = enabled);
    }

    /// 0..200 -> strength/100 LSBs.
    pub fn set_deband(&self, enabled: bool, pct: i32) {
        let p = pct.clamp(0, 200);
        self.edit(|s| {
            s.deband_on = enabled;
            s.deband_pct = p;
        });
    }

    /// Slider units: brightness/contrast -100..100, gamma 0.5..3, saturation 0..200 %; 0/0/1/100 =
    /// neutral (colour pass off). Same mapping as VulkanRendererContext::setColorGrade (E6-4).
    #[allow(clippy::too_many_arguments)]
    pub fn set_screen(&self, brightness: f32, contrast: f32, gamma: f32, saturation: f32, fxaa: bool, toon: bool, crt: bool, ntsc: bool) {
        #[allow(clippy::float_cmp)]
        let on = !(brightness == 0.0 && contrast == 0.0 && gamma == 1.0 && saturation == 100.0);
        self.edit(|s| {
            s.color_on = on;
            s.b_raw = brightness;
            s.c_raw = contrast;
            s.s_raw = saturation;
            s.brightness = clampf(brightness / 100.0, -1.0, 1.0);
            s.contrast = clampf(contrast / 100.0, 0.0, 2.0);
            s.saturation = clampf(saturation / 100.0, 0.0, 2.0);
            s.gamma = clampf(gamma, 0.1, 5.0);
            s.fxaa = fxaa;
            s.toon = toon;
            s.crt = crt;
            s.ntsc = ntsc;
        });
    }

    /// The Look the controls match (None / "" = "Custom"); log only.
    pub fn set_look(&self, name: Option<&str>) {
        let n = look_name(name);
        self.edit(|s| s.look = n);
    }

    /// NEW: effects before (Classic) or after frame generation; the present path reads it back
    /// through `EffectsChain::order()`.
    pub fn set_order(&self, order: FxOrder) {
        self.edit(|s| s.order = order);
    }

    pub fn snapshot(&self) -> FxSettings {
        match self.0.set.lock() {
            Ok(g) => g.clone(),
            Err(p) => p.into_inner().clone(),
        }
    }

    /// The chain's per-frame pickup: Some(snapshot) when anything was set since the last take.
    pub(crate) fn take_if_changed(&self, force: bool) -> Option<FxSettings> {
        if !force && !self.0.changed.load(Ordering::Acquire) {
            return None;
        }
        let g = match self.0.set.lock() {
            Ok(g) => g,
            Err(p) => p.into_inner(),
        };
        self.0.changed.store(false, Ordering::Release);
        Some(g.clone())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn defaults_are_classic() {
        let s = FxSettings::default();
        assert_eq!((s.scaling, s.sharp_pct, s.cas_pct, s.deband_pct, s.look.as_str()), (0, 75, 60, 100, "Off"));
        assert!(!s.active());
        assert_eq!(s.log_line(), "all off: scaling=None (plain blit)");
    }

    #[test]
    fn setter_clamps() {
        let c = EffectsControl::new();
        c.set_scaling(11);
        assert_eq!(c.snapshot().scaling, 0);
        c.set_scaling(-1);
        assert_eq!(c.snapshot().scaling, 0);
        c.set_scaling(8);
        assert_eq!(c.snapshot().scaling, 8);
        c.set_upscale_sharpness(130);
        assert_eq!(c.snapshot().sharp_pct, 100);
        c.set_cas(true, -5);
        assert_eq!((c.snapshot().cas_on, c.snapshot().cas_pct), (true, 0));
        assert!(!c.snapshot().cas_active(), "CAS at 0 % is off");
        c.set_deband(true, 500);
        assert_eq!(c.snapshot().deband_pct, 200);
    }

    #[test]
    fn colour_mapping_is_setcolorgrade() {
        let c = EffectsControl::new();
        c.set_screen(0.0, 0.0, 1.0, 100.0, false, false, false, false);
        assert!(!c.snapshot().color_on, "neutral sliders = colour pass off");
        c.set_screen(150.0, -40.0, 9.0, 250.0, false, false, false, false);
        let s = c.snapshot();
        assert!(s.color_on);
        assert_eq!((s.brightness, s.contrast, s.gamma, s.saturation), (1.0, 0.0, 5.0, 2.0));
        assert_eq!((s.b_raw, s.c_raw, s.s_raw), (150.0, -40.0, 250.0));
        c.set_screen(-20.0, 30.0, 0.05, 50.0, true, false, true, false);
        let s = c.snapshot();
        assert_eq!((s.brightness, s.contrast, s.gamma, s.saturation), (-0.2, 0.3, 0.1, 0.5));
        assert!(s.fxaa && s.crt && !s.toon && !s.ntsc);
        // a tiny change off neutral turns the pass on (exact compare)
        c.set_screen(0.0, 0.0, 1.0, 100.5, false, false, false, false);
        assert!(c.snapshot().color_on);
    }

    #[test]
    fn effect_count_and_active() {
        let mut s = FxSettings { scaling: 2, ..Default::default() }; // Nearest alone: not active
        assert!(!s.active());
        s.scaling = 6;
        assert!(s.active() && s.spatial_mode());
        s.scaling = 0;
        s.fxaa = true;
        s.deband_on = true;
        s.cas_on = true;
        s.cas_pct = 0;
        assert_eq!(s.effect_count(), 2);
        s.cas_pct = 1;
        assert_eq!(s.effect_count(), 3);
    }

    #[test]
    fn log_line_format() {
        let c = EffectsControl::new();
        c.set_scaling(4);
        c.set_upscale_sharpness(80);
        c.set_cas(true, 40);
        c.set_screen(10.0, -25.0, 1.2, 120.0, true, true, true, true);
        c.set_hdr(true);
        c.set_deband(true, 150);
        c.set_look(Some("Vivid"));
        assert_eq!(
            c.snapshot().log_line(),
            "scaling=FSR 80%, CAS on 40%, Look=\"Vivid\", colour b=+10 c=-25 g=1.20 s=120%, FXAA on, Toon on, HDR on, NTSC on, CRT on, Deband on 150%"
        );
        c.set_look(None);
        c.set_order(FxOrder::FrameGenFirst);
        c.set_screen(0.0, 0.0, 1.0, 100.0, false, false, false, false);
        c.set_cas(false, 40);
        c.set_hdr(false);
        c.set_deband(false, 150);
        c.set_scaling(1);
        assert_eq!(c.snapshot().log_line(), "all off: scaling=Linear (plain blit), effects after frame generation");
        c.set_scaling(7);
        assert_eq!(c.snapshot().log_line(), "scaling=NIS 80%, CAS off, Look=\"Custom\", effects after frame generation");
    }

    #[test]
    fn look_is_cut_like_snprintf_48() {
        assert_eq!(look_name(Some("")), "Custom");
        let long = "x".repeat(60);
        assert_eq!(look_name(Some(&long)).len(), 47);
        let multi = "é".repeat(30); // 60 bytes, cut on a boundary
        let cut = look_name(Some(&multi));
        assert!(cut.len() <= 47 && cut.chars().all(|c| c == 'é'));
    }

    #[test]
    fn change_flag_batches() {
        let c = EffectsControl::new();
        assert!(c.take_if_changed(false).is_none());
        assert!(c.take_if_changed(true).is_some(), "first snapshot is forced");
        c.set_hdr(true);
        c.set_hdr(true);
        assert!(c.take_if_changed(false).is_some());
        assert!(c.take_if_changed(false).is_none());
        c.set_cas(false, 60); // equal value still counts (Classic)
        assert!(c.take_if_changed(false).is_some());
    }
}
