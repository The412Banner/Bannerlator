// SPDX-License-Identifier: GPL-3.0-or-later
//! Engine facade (Rust port of `waylandcomp/src/framegen_engine.cpp`): probes the device, owns
//! the one running engine and maps the bridge's calls onto LSFG / Win-FG / WFG.

use std::sync::Arc;

use ash::vk;

use crate::log::{lcat, ERROR, INFO};
use crate::lsfg::probe::{self, Caps};
use crate::lsfg;
use crate::{wfg, winfg, ENGINE_WFG, ENGINE_WINFG};

const ELOG_TAG: &str = "BannerWayland";

/// Classic WFG_UPSTREAM / WINFG_UPSTREAM provenance strings.
const WFG_UPSTREAM: &str = "WinNative 72d145bc";
const WINFG_UPSTREAM: &str = "v0.3.0";
const WINFG_CHAIN_HASH: &str = include_str!(concat!(env!("OUT_DIR"), "/winfg_chain_hash.txt"));

pub(crate) enum Running {
    Lsfg(lsfg::Engine),
    WinFg(winfg::Engine),
    Wfg(wfg::Engine),
}

/// Device handles the engines are created on.
pub(crate) struct DeviceRefs {
    pub gipa: vk::PFN_vkGetInstanceProcAddr,
    pub instance: ash::Instance,
    pub pd: vk::PhysicalDevice,
    pub dev: Arc<ash::Device>,
    pub queue_family: u32,
    pub mem: vk::PhysicalDeviceMemoryProperties,
}

pub(crate) struct Host {
    pub caps: Caps,
    ready: bool,
    refs: Option<DeviceRefs>,
    running: Option<Running>,
    /// Generated frames WFG may add per game frame (multiplier - 1). Kept across restarts.
    wfg_cap: u32,
    build: String,
}

impl Host {
    pub fn new() -> Self {
        Host { caps: Caps::default(), ready: false, refs: None, running: None, wfg_cap: 1, build: String::new() }
    }

    /// `fge_probe`: what the LSFG chain needs; `Some((vulkanMemoryModelDeviceScope, shaderFloat16))`
    /// when the device gates pass (the caller then builds the feature chain), None otherwise.
    pub fn probe(&mut self, entry: &ash::Entry, instance: &ash::Instance, pd: vk::PhysicalDevice, ring_fmt: vk::Format) -> Option<(bool, bool)> {
        // SAFETY: valid instance; the name is NUL-terminated.
        let f2 = unsafe { entry.get_instance_proc_addr(instance.handle(), c"vkGetPhysicalDeviceFeatures2".as_ptr()) }.is_some();
        // SAFETY: valid instance and physical device.
        let exts = unsafe { instance.enumerate_device_extension_properties(pd) }.unwrap_or_default();
        self.caps = Caps::default();
        // No Vulkan 1.1 compat here: the compositor only runs on Turnip (1.3+).
        self.caps.features = probe::query_features(instance, f2, pd, &exts, false);
        self.caps.probed_format = ring_fmt;
        self.caps.storage_on_swapchain_format = probe::probe_storage_format(instance, pd, ring_fmt);
        self.caps.linear_blit_on_swapchain_format = probe::probe_linear_blit(instance, pd, ring_fmt);
        if !self.caps.features.device_gates_pass() {
            probe::explain(&mut self.caps);
            lcat!(INFO, ELOG_TAG, "framegen: device gates for the LSFG chain fail: {}", self.caps.reason);
            return None;
        }
        self.caps.lsfg4_missing_format =
            probe::LSFG4_INTERNAL_FORMATS.iter().copied().find(|f| !probe::storage_write_without_format(instance, pd, *f));
        self.caps.lsfg4_rgba16f = probe::storage_write_without_format(instance, pd, vk::Format::R16G16B16A16_SFLOAT);
        Some((self.caps.features.vulkan_memory_model_device_scope, self.caps.features.shader_float16))
    }

    /// What LSFG 4 can use on the created device.
    fn lsfg4_caps(&self) -> lsfg::Lsfg4Caps {
        lsfg::Lsfg4Caps {
            float16: self.caps.features_enabled && self.caps.features.shader_float16,
            missing_format: self.caps.lsfg4_missing_format,
            rgba16f: self.caps.lsfg4_rgba16f,
        }
    }

    /// `fge_device_ready`.
    pub fn device_ready(&mut self, refs: DeviceRefs, features_enabled: bool) {
        // Never probed: the caps stay at their defaults (nothing available), as in Classic.
        self.refs = Some(refs);
        self.caps.features_enabled = features_enabled;
        probe::explain(&mut self.caps);
        self.ready = true;
        lcat!(
            INFO,
            ELOG_TAG,
            "framegen: device ready: lsfg caps '{}', storage on ring format {}",
            self.caps.reason,
            i32::from(self.caps.storage_on_swapchain_format)
        );
    }

    pub fn caps_ok(&self, kind: i32) -> bool {
        if !self.ready {
            return false;
        }
        match kind {
            ENGINE_WINFG | ENGINE_WFG => self.caps.storage_on_swapchain_format,
            _ => self.caps.supported(),
        }
    }

    /// `fge_format_ok`: storage + linear sampling on `fmt` (the FP16 HDR scene).
    pub fn format_ok(&self, fmt: vk::Format) -> bool {
        let Some(r) = self.refs.as_ref().filter(|_| self.ready) else { return false };
        if fmt == vk::Format::UNDEFINED {
            return false;
        }
        probe::probe_storage_format(&r.instance, r.pd, fmt) && probe::probe_linear_blit(&r.instance, r.pd, fmt)
    }

    /// `fge_start`: create engine `kind` (LSFG needs the cache path). The old one is stopped
    /// first. False on failure (logged).
    pub fn start(&mut self, kind: i32, cache_path: Option<&str>) -> bool {
        self.stop();
        if !self.ready {
            return false;
        }
        let Some(r) = self.refs.as_ref() else { return false };
        match kind {
            ENGINE_WFG => {
                let gdpa = r.instance.fp_v1_0().get_device_proc_addr;
                match wfg::Engine::init(r.gipa, r.instance.handle(), gdpa, r.dev.clone(), r.pd) {
                    Some(e) => {
                        self.running = Some(Running::Wfg(e));
                        self.build = WFG_UPSTREAM.to_owned();
                        true
                    }
                    None => {
                        lcat!(ERROR, ELOG_TAG, "framegen: wfg-native: engine init failed");
                        false
                    }
                }
            }
            ENGINE_WINFG => match winfg::Engine::init(r.dev.clone(), r.mem, r.queue_family) {
                Some(e) => {
                    self.running = Some(Running::WinFg(e));
                    self.build = format!("chain {}, src rs-{}", WINFG_UPSTREAM, WINFG_CHAIN_HASH.trim());
                    true
                }
                None => {
                    lcat!(ERROR, ELOG_TAG, "framegen: winfg-native: engine init failed");
                    false
                }
            },
            _ => {
                let Some(path) = cache_path.filter(|p| !p.is_empty()) else { return false };
                let target = self.caps.features.spirv_target;
                let ctx = lsfg::Ctx { dev: r.dev.clone(), mem: r.mem, lsfg4: self.lsfg4_caps(), queue_family: r.queue_family };
                match lsfg::Engine::init(ctx, path, target) {
                    Some(e) => {
                        self.running = Some(Running::Lsfg(e));
                        self.build = format!("spirv target 0x{:x}, cache {}", target, path);
                        true
                    }
                    None => {
                        lcat!(ERROR, ELOG_TAG, "framegen: lsfg-native: engine init failed (cache {}, spirv target 0x{:x})", path, target);
                        false
                    }
                }
            }
        }
    }

    /// `fge_stop`: wait idle (when an engine runs) and free it.
    pub fn stop(&mut self) {
        if self.running.is_some() {
            if let Some(r) = self.refs.as_ref() {
                // SAFETY: valid device; idle before the engine frees its objects.
                let _ = unsafe { r.dev.device_wait_idle() };
            }
        }
        self.running = None;
    }

    /// `fge_unavailable`: the running engine came up but cannot build its chain.
    pub fn unavailable(&self) -> bool {
        match &self.running {
            Some(Running::Lsfg(e)) => e.unavailable(),
            Some(Running::WinFg(e)) => e.unavailable(),
            Some(Running::Wfg(e)) => e.unavailable(),
            None => false,
        }
    }

    /// `fge_configure` (multiplier < 2 → 2).
    pub fn configure(&mut self, multiplier: u32, flow: f32, refresh_hz: f32, model: i32, preset: i32) {
        let m = multiplier.max(2);
        match &mut self.running {
            Some(Running::Wfg(e)) => {
                // WFG paces itself; the multiplier caps how many frames it may add per game frame
                // and the preset picks its flow resolution.
                self.wfg_cap = m - 1;
                let side = if preset >= 2 { wfg::MIN_SIDE_FAST } else { wfg::MIN_SIDE_BALANCE };
                e.configure(side, 0, if refresh_hz > 1.0 { refresh_hz } else { 60.0 });
            }
            Some(Running::WinFg(e)) => e.configure(m, model, preset, flow),
            Some(Running::Lsfg(e)) => e.configure(m, 0, flow, refresh_hz, crate::controls::lsfg_model()),
            None => {}
        }
    }

    /// `fge_prepare`. LSFG's guest extent is the input size (X11 passes its screen size for the
    /// same reason).
    pub fn prepare(&mut self, w: u32, h: u32, fmt: vk::Format) -> bool {
        match &mut self.running {
            Some(Running::Wfg(e)) => e.prepare(w, h, fmt),
            Some(Running::WinFg(e)) => e.prepare(w, h, fmt),
            Some(Running::Lsfg(e)) => {
                e.set_guest_extent(w, h);
                e.prepare(w, h, fmt)
            }
            None => false,
        }
    }

    /// `fge_plan`.
    pub fn plan(&mut self, capacity: u32, source_frames: u64, presented_rate: f32) -> u32 {
        match &mut self.running {
            Some(Running::Wfg(e)) => e.plan(capacity.min(self.wfg_cap), source_frames),
            Some(Running::WinFg(e)) => e.plan(capacity),
            Some(Running::Lsfg(e)) => {
                e.set_presented_rate(presented_rate);
                e.plan(capacity, source_frames)
            }
            None => 0,
        }
    }

    /// `keep_history` = the engine planned generated frames for this frame and pacing left them all
    /// out: the frame still feeds the history (LSFG; Win-FG always does, WFG decides itself).
    pub fn process(&mut self, cmd: vk::CommandBuffer, source: vk::Image, w: u32, h: u32, gens: u32, keep_history: bool) {
        match &mut self.running {
            Some(Running::Wfg(e)) => e.process(cmd, source, w, h, gens),
            Some(Running::WinFg(e)) => e.process(cmd, source, w, h),
            Some(Running::Lsfg(e)) => e.process(cmd, source, w, h, gens, keep_history),
            None => {}
        }
    }

    #[allow(clippy::too_many_arguments)]
    pub fn generate(&mut self, cmd: vk::CommandBuffer, g: u32, count: u32, img: vk::Image, view: vk::ImageView, w: u32, h: u32) {
        match &mut self.running {
            Some(Running::Wfg(e)) => e.generate_into(cmd, g, g, img, view, w, h),
            Some(Running::WinFg(e)) => e.generate_into(cmd, g, count, img, view),
            Some(Running::Lsfg(e)) => e.generate_into(cmd, g, g, img, view, w, h),
            None => {}
        }
    }

    /// The generation targets were recreated: drop cached descriptors.
    pub fn forget_targets(&mut self) {
        match &mut self.running {
            Some(Running::Lsfg(e)) => e.forget_targets(),
            Some(Running::Wfg(e)) => e.forget_targets(),
            _ => {}
        }
    }

    /// What runs, for the GPU time line: "LSFG 4 (half precision)", "LSFG 3.1", "Win-FG Native"...
    pub fn label(&self) -> String {
        match &self.running {
            Some(Running::Lsfg(e)) => e.label(),
            Some(Running::WinFg(_)) => crate::engine_name(ENGINE_WINFG).to_owned(),
            Some(Running::Wfg(_)) => crate::engine_name(ENGINE_WFG).to_owned(),
            None => "frame generation".to_owned(),
        }
    }

    pub fn build_info(&self) -> &str {
        &self.build
    }

}
