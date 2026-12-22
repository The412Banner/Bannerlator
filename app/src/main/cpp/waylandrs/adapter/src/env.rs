//! Every environment variable the adapter reads, parsed once. Names and meanings follow the Classic
//! adapter (docs/wayland-rust/current-adapter-map.md section 1.4) where they still apply; new ones are
//! BANNER_VKRS_*.

use std::sync::OnceLock;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ResourceType {
    Auto,
    Ahb,
    DmaBuf,
    Opaque,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ImportPath {
    Auto,
    DmaBuf,
    Ahb,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PresentModeEnv {
    Fifo,
    Mailbox,
    Immediate,
}

#[derive(Debug, Clone)]
pub struct Config {
    pub vk_version: Option<u32>,
    pub device_name: Option<String>,
    pub device_id: u32,
    pub vendor_id: u32,
    pub driver_id: u32,
    pub ext_blacklist: Vec<String>,
    pub disable_placed: bool,
    pub disable_present_wait: bool,
    pub dmaheap_cached: bool,
    pub resource_type: ResourceType,
    pub vmem_max_mb: u64,
    pub safe_create_device: bool,
    pub present_mode: Option<PresentModeEnv>,
    pub present_mode_raw: Option<String>,
    pub force_sync: bool,
    /// BANNER_WSI_AHB: Some(false) = zero-copy off whatever the compositor says.
    pub zero_copy_env: Option<bool>,
    pub extra_images: u32,
    pub force_linear: bool,
    /// BANNER_WSI_AHB_LINEAR=0: zero-copy keeps gralloc's own layout even on a Mesa driver without QTI gralloc.
    pub keep_native_layout: bool,
    pub bgra: Option<bool>,
    pub no_modifiers: bool,
    pub ubwc: bool,
    pub kgsl_poll_fix: bool,
    pub zero_subgroups: bool,
    pub import_path: ImportPath,
    pub max_queued: u32,
    pub present_wait_fallback_ms: u64,
    pub stats: bool,
    pub pace: bool,
    #[cfg_attr(not(target_os = "android"), allow(dead_code))]
    pub stderr: bool,
    /// WRAPPER_EMULATE_BCN: None = unset (Classic default 3, auto), else atoi of the value.
    pub emulate_bcn: Option<i64>,
    /// WRAPPER_MARK_BCN=1: fill emulated BCn uploads with a colour per format instead of decoding.
    pub mark_bcn: bool,
    /// WRAPPER_NO_BCN_THREAD=1: decode on the recording thread only.
    pub no_bcn_thread: bool,
    /// WRAPPER_USE_BCN_CACHE=1: keep decoded textures in files under `bcn_cache_path`.
    pub use_bcn_cache: bool,
    pub bcn_cache_path: String,
    /// WRAPPER_NO_PATCH_OPCONSTCOMP / WRAPPER_NO_REMOVE_CLIP_DISTANCE (ARM blob SPIR-V passes off).
    pub no_patch_opconstcomp: bool,
    pub no_remove_clip_distance: bool,
    /// WRAPPER_SURFACE_FORMAT: Some(true) = rgba8 first, Some(false) = bgra8 first, None = per driver.
    pub surface_rgba_first: Option<bool>,
    /// MESA_VK_WSI_DEBUG=sw (Classic: wl_shm, no dma-buf, CPU wait per present).
    pub wsi_sw: bool,
    /// BANNER_MALI_* switches (off by default; NO_ACQUIRE_SIGNAL only together with NO_SUBMIT_WAITS).
    pub mali_hide_exts: bool,
    pub mali_no_submit_waits: bool,
    pub mali_no_acquire_signal: bool,
    /// BANNER_MALI_NO_ACQUIRE_SIGNAL was asked for without BANNER_MALI_NO_SUBMIT_WAITS (ignored).
    pub mali_no_acquire_ignored: bool,
}

/// Classic `atoi`: optional sign, leading digits, anything after ignored; no digits = 0.
pub fn atoi(s: &str) -> i64 {
    let t = s.trim_start();
    let (neg, rest) = match t.as_bytes().first() {
        Some(b'-') => (true, &t[1..]),
        Some(b'+') => (false, &t[1..]),
        _ => (false, t),
    };
    let digits: String = rest.chars().take_while(|c| c.is_ascii_digit()).collect();
    let v = digits.parse::<i64>().unwrap_or(0);
    if neg { -v } else { v }
}

/// `getenv(name) && atoi(getenv(name))`, the Classic test for its 0/1 switches.
fn atoi_flag(name: &str) -> bool {
    std::env::var(name).map(|v| atoi(&v) != 0).unwrap_or(false)
}

/// banner_mali.h: `v && v[0] == '1'`.
fn first_is_one(name: &str) -> bool {
    std::env::var(name).map(|v| v.as_bytes().first() == Some(&b'1')).unwrap_or(false)
}

/// MESA_VK_WSI_DEBUG tokens the adapter acts on: (forcesync, sw, linear).
pub fn wsi_debug_tokens(s: &str) -> (bool, bool, bool) {
    let mut t = (false, false, false);
    for tok in s.split(',').map(|x| x.trim()) {
        match tok {
            "forcesync" => t.0 = true,
            "sw" => t.1 = true,
            "linear" => t.2 = true,
            _ => {}
        }
    }
    t
}

pub const DEFAULT_BCN_CACHE_PATH: &str = "/data/data/com.winlator.cmod/files/imagefs/usr/cache";

fn var(name: &str) -> Option<String> {
    std::env::var(name).ok().map(|s| s.trim().to_string()).filter(|s| !s.is_empty())
}

fn int(name: &str) -> Option<i64> {
    var(name).and_then(|s| s.parse::<i64>().ok())
}

fn flag(name: &str, default: bool) -> bool {
    match var(name) {
        None => default,
        Some(s) => truthy(&s).unwrap_or(default),
    }
}

/// 1/t/y = true, 0/f/n = false (first letter, any case), like the Classic BANNER_WSI_AHB reader.
pub fn truthy(s: &str) -> Option<bool> {
    match s.as_bytes().first().map(|c| c.to_ascii_lowercase()) {
        Some(b'1') | Some(b't') | Some(b'y') => Some(true),
        Some(b'0') | Some(b'f') | Some(b'n') => Some(false),
        _ => None,
    }
}

/// "x.y.z" -> VK_MAKE_API_VERSION(0, x, y, z).
pub fn parse_version(s: &str) -> Option<u32> {
    let mut it = s.split('.').map(|p| p.trim().parse::<u32>().ok());
    let major = it.next()??;
    let minor = it.next().flatten().unwrap_or(0);
    let patch = it.next().flatten().unwrap_or(0);
    if major == 0 && minor == 0 && patch == 0 {
        return None;
    }
    Some(ash::vk::make_api_version(0, major, minor.min(1023), patch.min(4095)))
}

pub fn parse_list(s: &str) -> Vec<String> {
    s.split([',', ' ', ';']).map(|t| t.trim()).filter(|t| !t.is_empty()).map(|t| t.to_string()).collect()
}

pub fn parse_present_mode(s: &str) -> Option<PresentModeEnv> {
    match s.to_ascii_lowercase().as_str() {
        "fifo" | "relaxed" | "fifo_relaxed" => Some(PresentModeEnv::Fifo),
        "mailbox" => Some(PresentModeEnv::Mailbox),
        "immediate" => Some(PresentModeEnv::Immediate),
        _ => None,
    }
}

fn load() -> Config {
    let present_mode_raw = var("MESA_VK_WSI_PRESENT_MODE");
    let wsi_debug = var("MESA_VK_WSI_DEBUG").unwrap_or_default();
    let (forcesync, wsi_sw, wsi_linear) = wsi_debug_tokens(&wsi_debug);
    let mali_no_submit_waits = first_is_one("BANNER_MALI_NO_SUBMIT_WAITS");
    let want_no_acquire = first_is_one("BANNER_MALI_NO_ACQUIRE_SIGNAL");
    Config {
        vk_version: var("WRAPPER_VK_VERSION").and_then(|s| parse_version(&s)),
        device_name: var("WRAPPER_DEVICE_NAME"),
        device_id: int("WRAPPER_DEVICE_ID").filter(|v| *v > 0).unwrap_or(0) as u32,
        vendor_id: int("WRAPPER_VENDOR_ID").filter(|v| *v > 0).unwrap_or(0) as u32,
        driver_id: int("WRAPPER_DRIVER_ID").filter(|v| *v > 0).unwrap_or(0) as u32,
        ext_blacklist: var("WRAPPER_EXTENSION_BLACKLIST").map(|s| parse_list(&s)).unwrap_or_default(),
        disable_placed: int("WRAPPER_DISABLE_PLACED").unwrap_or(0) != 0,
        disable_present_wait: int("WRAPPER_DISABLE_PRESENT_WAIT").unwrap_or(0) != 0,
        dmaheap_cached: int("WRAPPER_DMAHEAP_CACHED").unwrap_or(0) != 0,
        resource_type: match var("WRAPPER_RESOURCE_TYPE").unwrap_or_default().to_ascii_lowercase() {
            s if s.contains("ahb") => ResourceType::Ahb,
            s if s.contains("dmabuf") => ResourceType::DmaBuf,
            s if s.contains("opaque") => ResourceType::Opaque,
            _ => ResourceType::Auto,
        },
        vmem_max_mb: int("WRAPPER_VMEM_MAX_SIZE").filter(|v| *v > 0).unwrap_or(0) as u64,
        safe_create_device: int("WRAPPER_SAFE_CREATE_DEVICE").unwrap_or(1) != 0,
        present_mode: present_mode_raw.as_deref().and_then(parse_present_mode),
        present_mode_raw,
        // `sw` waited on the CPU after every present in Classic (wsi_common.c), like forcesync.
        force_sync: forcesync || wsi_sw,
        zero_copy_env: var("BANNER_WSI_AHB").and_then(|s| truthy(&s)),
        extra_images: int("BANNER_WSI_AHB_EXTRA_IMAGES").map(|v| v.clamp(0, 4) as u32).unwrap_or(2),
        force_linear: flag("BANNER_WSI_AHB_LINEAR", false) || wsi_linear || wsi_sw,
        keep_native_layout: var("BANNER_WSI_AHB_LINEAR").and_then(|s| truthy(&s)) == Some(false),
        bgra: var("BANNER_WSI_AHB_BGRA").and_then(|s| truthy(&s)),
        no_modifiers: flag("BANNER_WSI_NO_MODIFIERS", false),
        ubwc: flag("BANNER_WAYLAND_UBWC", true),
        kgsl_poll_fix: flag("BANNER_KGSL_POLL_FIX", true),
        zero_subgroups: flag("BANNER_WRAPPER_NO_SUBGROUPS", false),
        import_path: match var("BANNER_VKRS_IMPORT").unwrap_or_default().to_ascii_lowercase().as_str() {
            "dmabuf" | "dma-buf" => ImportPath::DmaBuf,
            "ahb" => ImportPath::Ahb,
            _ => ImportPath::Auto,
        },
        max_queued: int("BANNER_VKRS_MAX_QUEUED").map(|v| v.clamp(0, 16) as u32).unwrap_or(0),
        present_wait_fallback_ms: int("BANNER_VKRS_PRESENT_WAIT_FALLBACK_MS").map(|v| v.max(0) as u64).unwrap_or(1000),
        stats: flag("BANNER_VKRS_STATS", true),
        pace: flag("BANNER_VKRS_PACE", false),
        stderr: flag("BANNER_VKRS_STDERR", true),
        emulate_bcn: std::env::var("WRAPPER_EMULATE_BCN").ok().map(|v| atoi(&v)),
        mark_bcn: atoi_flag("WRAPPER_MARK_BCN"),
        no_bcn_thread: atoi_flag("WRAPPER_NO_BCN_THREAD"),
        use_bcn_cache: atoi_flag("WRAPPER_USE_BCN_CACHE"),
        bcn_cache_path: std::env::var("WRAPPER_CACHE_PATH").ok().filter(|s| !s.is_empty())
            .unwrap_or_else(|| DEFAULT_BCN_CACHE_PATH.to_string()),
        no_patch_opconstcomp: atoi_flag("WRAPPER_NO_PATCH_OPCONSTCOMP"),
        no_remove_clip_distance: atoi_flag("WRAPPER_NO_REMOVE_CLIP_DISTANCE"),
        surface_rgba_first: match std::env::var("WRAPPER_SURFACE_FORMAT").ok().as_deref() {
            Some("rgba8") => Some(true),
            Some("bgra8") => Some(false),
            _ => None,
        },
        wsi_sw,
        mali_hide_exts: first_is_one("BANNER_MALI_HIDE_EXTS"),
        mali_no_submit_waits,
        mali_no_acquire_signal: want_no_acquire && mali_no_submit_waits,
        mali_no_acquire_ignored: want_no_acquire && !mali_no_submit_waits,
    }
}

pub fn get() -> &'static Config {
    static C: OnceLock<Config> = OnceLock::new();
    C.get_or_init(load)
}

#[cfg(test)]
mod tests {
    use super::*;
    use ash::vk;

    #[test]
    fn versions() {
        assert_eq!(parse_version("1.3.284"), Some(vk::make_api_version(0, 1, 3, 284)));
        assert_eq!(parse_version("1.4"), Some(vk::make_api_version(0, 1, 4, 0)));
        assert_eq!(parse_version("junk"), None);
        assert_eq!(parse_version("0.0.0"), None);
    }

    #[test]
    fn lists_and_flags() {
        assert_eq!(parse_list("VK_A, VK_B,,VK_C"), vec!["VK_A", "VK_B", "VK_C"]);
        assert_eq!(truthy("Yes"), Some(true));
        assert_eq!(truthy("0"), Some(false));
        assert_eq!(truthy("?"), None);
        assert_eq!(parse_present_mode("relaxed"), Some(PresentModeEnv::Fifo));
        assert_eq!(parse_present_mode("Mailbox"), Some(PresentModeEnv::Mailbox));
        assert_eq!(parse_present_mode("foo"), None);
    }

    #[test]
    fn classic_atoi_and_wsi_debug() {
        assert_eq!(atoi("3"), 3);
        assert_eq!(atoi(" 2abc"), 2);
        assert_eq!(atoi("abc"), 0);
        assert_eq!(atoi("-1"), -1);
        assert_eq!(atoi(""), 0);
        assert_eq!(wsi_debug_tokens("forcesync"), (true, false, false));
        assert_eq!(wsi_debug_tokens("sw,linear"), (false, true, true));
        assert_eq!(wsi_debug_tokens("buffer, nowlts"), (false, false, false));
    }
}
