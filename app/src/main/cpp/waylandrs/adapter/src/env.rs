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
}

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
        force_sync: wsi_debug.split(',').any(|t| t.trim() == "forcesync"),
        zero_copy_env: var("BANNER_WSI_AHB").and_then(|s| truthy(&s)),
        extra_images: int("BANNER_WSI_AHB_EXTRA_IMAGES").map(|v| v.clamp(0, 4) as u32).unwrap_or(2),
        force_linear: flag("BANNER_WSI_AHB_LINEAR", false),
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
}
