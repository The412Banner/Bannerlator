//! Wayland WSI on banner_present_v1: surfaces, surface queries, swapchains whose images are
//! AHardwareBuffers handed to the compositor once (add_image), presents carrying a render-complete
//! sync_file, releases carrying the compositor's release sync_file (imported into the app's acquire
//! semaphore / fence, never waited on the CPU), and present_wait from the compositor's real on-screen
//! times. Surface rules follow Mesa's Wayland WSI (MIT) as patched for Bannerlator (map section 4):
//! formats per colour space, BGRA hidden for DXVK/VKD3D/Zink/WineD3D while zero-copy is on, extra
//! images for zero-copy MAILBOX/IMMEDIATE, live zero-copy switch -> VK_ERROR_OUT_OF_DATE_KHR.

use crate::device::{device, queue, Device};
use crate::env::{self, PresentModeEnv};
use crate::gralloc::{self, ImageSpec, SwImage};
use crate::instance::{physdev, PhysicalDevice};
use crate::log::{info, once, warning};
use crate::util::{self, fill_out};
use crate::wl::{self, Conn, WlArgument, WlMessage, WlProxy};
use ash::vk;
use bwl_common::time::{join, now_ns, split};
use std::collections::{HashMap, HashSet, VecDeque};
use std::ffi::{c_int, c_void};
use std::os::fd::{AsRawFd, FromRawFd, IntoRawFd, OwnedFd};
use std::sync::{Arc, Condvar, Mutex, Weak};
use std::time::Duration;

const ICD_WSI_PLATFORM_WAYLAND: u32 = 1;

/// Same layout as the loader's VkIcdSurfaceWayland, so a loader-made surface reads the same.
#[repr(C)]
struct IcdSurface {
    platform: u32,
    display: *mut c_void,
    surface: *mut c_void,
}

pub struct SurfaceState {
    display: *mut c_void,
    surface: *mut c_void,
    ours: bool,
    live: Mutex<u64>,
}

// SAFETY: raw Wayland pointers used only through libwayland's thread-safe API.
unsafe impl Send for SurfaceState {}
unsafe impl Sync for SurfaceState {}

static SURFACES: Mutex<Option<HashMap<u64, Arc<SurfaceState>>>> = Mutex::new(None);

fn surface_state(h: vk::SurfaceKHR) -> Option<Arc<SurfaceState>> {
    let raw = vk::Handle::as_raw(h);
    if raw == 0 {
        return None;
    }
    let mut g = SURFACES.lock().ok()?;
    let map = g.get_or_insert_with(HashMap::new);
    if let Some(s) = map.get(&raw) {
        return Some(s.clone());
    }
    // A surface the loader made itself (ICD interface < 3 behaviour): VkIcdSurfaceWayland.
    // SAFETY: the handle is a VkIcdSurfaceBase-headed struct by the loader-ICD contract.
    let s = unsafe { &*(raw as usize as *const IcdSurface) };
    if s.platform != ICD_WSI_PLATFORM_WAYLAND {
        return None;
    }
    let st = Arc::new(SurfaceState { display: s.display, surface: s.surface, ours: false, live: Mutex::new(0) });
    map.insert(raw, st.clone());
    Some(st)
}

pub unsafe extern "system" fn create_wayland_surface(
    _inst: vk::Instance,
    ci: *const vk::WaylandSurfaceCreateInfoKHR,
    _alloc: *const vk::AllocationCallbacks,
    out: *mut vk::SurfaceKHR,
) -> vk::Result {
    // SAFETY: valid app pointers.
    unsafe {
        let (Some(ci), false) = (ci.as_ref(), out.is_null()) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let b = Box::new(IcdSurface { platform: ICD_WSI_PLATFORM_WAYLAND, display: ci.display, surface: ci.surface });
        let raw = Box::into_raw(b) as usize as u64;
        let st = Arc::new(SurfaceState { display: ci.display, surface: ci.surface, ours: true, live: Mutex::new(0) });
        if let Ok(mut g) = SURFACES.lock() {
            g.get_or_insert_with(HashMap::new).insert(raw, st);
        }
        *out = vk::Handle::from_raw(raw);
    }
    vk::Result::SUCCESS
}

pub unsafe extern "system" fn destroy_surface(_inst: vk::Instance, s: vk::SurfaceKHR, _alloc: *const vk::AllocationCallbacks) {
    let raw = vk::Handle::as_raw(s);
    let st = SURFACES.lock().ok().and_then(|mut g| g.as_mut().and_then(|m| m.remove(&raw)));
    if let Some(st) = st {
        if st.ours {
            // SAFETY: we boxed it in create_wayland_surface.
            drop(unsafe { Box::from_raw(raw as usize as *mut IcdSurface) });
        }
    }
}

// ---- Surface queries ---------------------------------------------------------------------------

pub unsafe extern "system" fn surface_support(_pd: vk::PhysicalDevice, _f: u32, _s: vk::SurfaceKHR, out: *mut vk::Bool32) -> vk::Result {
    // SAFETY: app pointer.
    if let Some(o) = unsafe { out.as_mut() } {
        *o = vk::TRUE;
    }
    vk::Result::SUCCESS
}

pub unsafe extern "system" fn wayland_presentation_support(_pd: vk::PhysicalDevice, _f: u32, _d: *mut vk::wl_display) -> vk::Bool32 {
    vk::TRUE
}

fn is_mailboxish(m: vk::PresentModeKHR) -> bool {
    m == vk::PresentModeKHR::MAILBOX || m == vk::PresentModeKHR::IMMEDIATE
}

const MODES: [vk::PresentModeKHR; 3] = [vk::PresentModeKHR::FIFO, vk::PresentModeKHR::MAILBOX, vk::PresentModeKHR::IMMEDIATE];

fn caps(p: &PhysicalDevice, mode: Option<vk::PresentModeKHR>) -> vk::SurfaceCapabilitiesKHR {
    vk::SurfaceCapabilitiesKHR {
        min_image_count: if mode.map(is_mailboxish).unwrap_or(false) { 4 } else { 3 },
        max_image_count: 0,
        current_extent: vk::Extent2D { width: u32::MAX, height: u32::MAX },
        min_image_extent: vk::Extent2D { width: 1, height: 1 },
        max_image_extent: vk::Extent2D { width: p.max_image_dim, height: p.max_image_dim },
        max_image_array_layers: 1,
        supported_transforms: vk::SurfaceTransformFlagsKHR::IDENTITY,
        current_transform: vk::SurfaceTransformFlagsKHR::IDENTITY,
        supported_composite_alpha: vk::CompositeAlphaFlagsKHR::OPAQUE | vk::CompositeAlphaFlagsKHR::PRE_MULTIPLIED,
        supported_usage_flags: vk::ImageUsageFlags::TRANSFER_SRC
            | vk::ImageUsageFlags::TRANSFER_DST
            | vk::ImageUsageFlags::SAMPLED
            | vk::ImageUsageFlags::STORAGE
            | vk::ImageUsageFlags::COLOR_ATTACHMENT
            | vk::ImageUsageFlags::INPUT_ATTACHMENT,
    }
}

pub unsafe extern "system" fn surface_capabilities(pd: vk::PhysicalDevice, _s: vk::SurfaceKHR, out: *mut vk::SurfaceCapabilitiesKHR) -> vk::Result {
    // SAFETY: pd is ours, out valid.
    unsafe {
        let (Some(p), Some(o)) = (physdev(pd), out.as_mut()) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        *o = caps(p, None);
    }
    vk::Result::SUCCESS
}

pub unsafe extern "system" fn surface_capabilities2(
    pd: vk::PhysicalDevice,
    info: *const vk::PhysicalDeviceSurfaceInfo2KHR,
    out: *mut vk::SurfaceCapabilities2KHR,
) -> vk::Result {
    // SAFETY: pd is ours; info/out valid chains.
    unsafe {
        let (Some(p), Some(i), Some(o)) = (physdev(pd), info.as_ref(), out.as_mut()) else {
            return vk::Result::ERROR_INITIALIZATION_FAILED;
        };
        let mode = util::find::<vk::SurfacePresentModeEXT>(i.p_next).map(|m| m.present_mode);
        o.surface_capabilities = caps(p, mode);
        for s in util::chain_iter_mut(o.p_next) {
            match (*s).s_type {
                vk::StructureType::SURFACE_PROTECTED_CAPABILITIES_KHR => {
                    (*(s as *mut vk::SurfaceProtectedCapabilitiesKHR)).supports_protected = vk::FALSE;
                }
                vk::StructureType::SURFACE_PRESENT_SCALING_CAPABILITIES_EXT => {
                    let c = &mut *(s as *mut vk::SurfacePresentScalingCapabilitiesEXT);
                    c.supported_present_scaling = vk::PresentScalingFlagsEXT::empty();
                    c.supported_present_gravity_x = vk::PresentGravityFlagsEXT::empty();
                    c.supported_present_gravity_y = vk::PresentGravityFlagsEXT::empty();
                    c.min_scaled_image_extent = o.surface_capabilities.min_image_extent;
                    c.max_scaled_image_extent = o.surface_capabilities.max_image_extent;
                }
                vk::StructureType::SURFACE_PRESENT_MODE_COMPATIBILITY_EXT => {
                    let c = &mut *(s as *mut vk::SurfacePresentModeCompatibilityEXT);
                    if c.p_present_modes.is_null() {
                        c.present_mode_count = MODES.len() as u32;
                    } else {
                        let n = (c.present_mode_count as usize).min(MODES.len());
                        std::ptr::copy_nonoverlapping(MODES.as_ptr(), c.p_present_modes, n);
                        c.present_mode_count = n as u32;
                    }
                }
                vk::StructureType::SHARED_PRESENT_SURFACE_CAPABILITIES_KHR => {
                    (*(s as *mut vk::SharedPresentSurfaceCapabilitiesKHR)).shared_present_supported_usage_flags =
                        vk::ImageUsageFlags::empty();
                }
                _ => {}
            }
        }
    }
    vk::Result::SUCCESS
}

/// Zero-copy wanted for new swapchains: the compositor's wish unless BANNER_WSI_AHB=0 or
/// MESA_VK_WSI_DEBUG=sw (Classic's wl_shm path: never a buffer on a display layer).
fn zero_copy_wanted(c: Option<&Conn>) -> bool {
    let cfg = env::get();
    cfg.zero_copy_env != Some(false) && !cfg.wsi_sw && c.map(|c| c.info().zero_copy).unwrap_or(false)
}

/// RGBA ahead of BGRA when zero-copy is off: Classic's force_bgra8_unorm_first was set for every driver
/// but the Arm blob (wrapper_physical_device.c 323-338); WRAPPER_SURFACE_FORMAT=rgba8 / bgra8 overrides.
pub fn rgba_first(arm_blob: bool) -> bool {
    env::get().surface_rgba_first.unwrap_or(arm_blob)
}

pub fn hide_bgra(zero_copy: bool, engine: &str) -> bool {
    match env::get().bgra {
        Some(true) => false,
        Some(false) => true,
        None => {
            let e = engine.to_ascii_lowercase();
            zero_copy && ["dxvk", "vkd3d", "zink", "wined3d"].iter().any(|n| e.contains(n))
        }
    }
}

/// Surface formats in the Classic order: colour spaces outer, gralloc-friendly RGBA first while
/// zero-copy is on (BGRA last or hidden), BGRA first otherwise (RGBA first with `rgba_first`).
pub fn format_list(
    zero_copy: bool,
    hide_bgra: bool,
    hdr: bool,
    colorspace_ext: bool,
    rgba_first: bool,
    supported: impl Fn(vk::Format) -> bool,
) -> Vec<vk::SurfaceFormatKHR> {
    let bgra = [vk::Format::B8G8R8A8_UNORM, vk::Format::B8G8R8A8_SRGB];
    let rgba = [vk::Format::R8G8B8A8_UNORM, vk::Format::R8G8B8A8_SRGB];
    let mut formats: Vec<vk::Format> = Vec::new();
    if zero_copy {
        formats.extend(rgba);
        if !hide_bgra {
            formats.extend(bgra);
        }
    } else if rgba_first {
        formats.extend(rgba);
        formats.extend(bgra);
    } else {
        formats.extend(bgra);
        formats.extend(rgba);
    }
    // 10-bit only while the display offers HDR (Classic: the HDR gate); otherwise DXVK/vkd3d pick it
    // for SDR games and the compositor gets 10-bit buffers for 8-bit content.
    if hdr {
        formats.push(vk::Format::A2B10G10R10_UNORM_PACK32);
    }
    formats.retain(|f| supported(*f));
    let mut spaces = vec![vk::ColorSpaceKHR::SRGB_NONLINEAR];
    if colorspace_ext {
        spaces.push(vk::ColorSpaceKHR::PASS_THROUGH_EXT);
        if hdr {
            spaces.push(vk::ColorSpaceKHR::HDR10_ST2084_EXT);
        }
    }
    let mut out = Vec::new();
    for cs in spaces {
        for f in &formats {
            out.push(vk::SurfaceFormatKHR { format: *f, color_space: cs });
        }
    }
    out
}

unsafe fn formats_for(pd: vk::PhysicalDevice, s: vk::SurfaceKHR) -> Option<Vec<vk::SurfaceFormatKHR>> {
    // SAFETY: pd is ours.
    let p = unsafe { physdev(pd) }?;
    let inst = p.instance();
    let conn = surface_state(s).and_then(|st| wl::conn(st.display));
    let zc = zero_copy_wanted(conn);
    let hdr = conn.map(|c| c.info().hdr).unwrap_or(false);
    let fp = inst.f.get_format_properties;
    let supported = |f: vk::Format| -> bool {
        let Some(fp) = fp else { return true };
        let mut props = vk::FormatProperties::default();
        // SAFETY: valid physical device.
        unsafe { fp(p.real, f, &mut props) };
        props.optimal_tiling_features.contains(vk::FormatFeatureFlags::COLOR_ATTACHMENT)
    };
    // Colour spaces are listed whether or not the app enabled VK_EXT_swapchain_colorspace, as Classic does
    // (current-adapter-map 4.3): DXVK under winevulkan never enables it, yet relies on HDR10 being listed.
    let list = format_list(zc, hide_bgra(zc, &inst.app.engine_name), hdr, true, rgba_first(p.is_arm_blob()), supported);
    once!(info, "surface: {} formats (zero-copy {zc}, hdr {hdr}, engine \"{}\", BGRA {}, app enabled VK_EXT_swapchain_colorspace {})", list.len(), inst.app.engine_name,
        if hide_bgra(zc, &inst.app.engine_name) { "hidden" } else { "offered" }, inst.swapchain_colorspace);
    Some(list)
}

pub unsafe extern "system" fn surface_formats(pd: vk::PhysicalDevice, s: vk::SurfaceKHR, count: *mut u32, out: *mut vk::SurfaceFormatKHR) -> vk::Result {
    // SAFETY: forwarded app pointers.
    unsafe {
        match formats_for(pd, s) {
            Some(l) => fill_out(&l, count, out),
            None => vk::Result::ERROR_SURFACE_LOST_KHR,
        }
    }
}

pub unsafe extern "system" fn surface_formats2(
    pd: vk::PhysicalDevice,
    info: *const vk::PhysicalDeviceSurfaceInfo2KHR,
    count: *mut u32,
    out: *mut vk::SurfaceFormat2KHR,
) -> vk::Result {
    // SAFETY: forwarded app pointers.
    unsafe {
        let Some(i) = info.as_ref() else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let Some(l) = formats_for(pd, i.surface) else { return vk::Result::ERROR_SURFACE_LOST_KHR };
        if count.is_null() {
            return vk::Result::ERROR_INITIALIZATION_FAILED;
        }
        if out.is_null() {
            *count = l.len() as u32;
            return vk::Result::SUCCESS;
        }
        let n = (*count as usize).min(l.len());
        for (k, f) in l.iter().take(n).enumerate() {
            (*out.add(k)).surface_format = *f;
        }
        *count = n as u32;
        if n < l.len() { vk::Result::INCOMPLETE } else { vk::Result::SUCCESS }
    }
}

pub unsafe extern "system" fn surface_present_modes(_pd: vk::PhysicalDevice, _s: vk::SurfaceKHR, count: *mut u32, out: *mut vk::PresentModeKHR) -> vk::Result {
    // SAFETY: forwarded app pointers.
    unsafe { fill_out(&MODES, count, out) }
}

pub unsafe extern "system" fn present_rectangles(_pd: vk::PhysicalDevice, _s: vk::SurfaceKHR, count: *mut u32, out: *mut vk::Rect2D) -> vk::Result {
    let r = [vk::Rect2D { offset: vk::Offset2D { x: 0, y: 0 }, extent: vk::Extent2D { width: u32::MAX, height: u32::MAX } }];
    // SAFETY: forwarded app pointers.
    unsafe { fill_out(&r, count, out) }
}

pub unsafe extern "system" fn device_group_present_capabilities(_d: vk::Device, out: *mut vk::DeviceGroupPresentCapabilitiesKHR) -> vk::Result {
    // SAFETY: app pointer.
    if let Some(o) = unsafe { out.as_mut() } {
        o.present_mask = [0; vk::MAX_DEVICE_GROUP_SIZE];
        o.present_mask[0] = 1;
        o.modes = vk::DeviceGroupPresentModeFlagsKHR::LOCAL;
    }
    vk::Result::SUCCESS
}

pub unsafe extern "system" fn device_group_surface_present_modes(_d: vk::Device, _s: vk::SurfaceKHR, out: *mut vk::DeviceGroupPresentModeFlagsKHR) -> vk::Result {
    // SAFETY: app pointer.
    if let Some(o) = unsafe { out.as_mut() } {
        *o = vk::DeviceGroupPresentModeFlagsKHR::LOCAL;
    }
    vk::Result::SUCCESS
}

// ---- Swapchains --------------------------------------------------------------------------------

enum Img {
    Free(Option<OwnedFd>),
    Acquired,
    Queued,
}

struct Inflight {
    seq: u64,
    app_id: u64,
    sent_ns: u64,
}

#[derive(Default)]
struct Stats {
    start_ns: u64,
    presents: u64,
    released: u64,
    shown: u64,
    zero_copy: u64,
    composited: u64,
    discarded: u64,
    estimated: u64,
    lat_sum_ns: u64,
    lat_n: u64,
    lat_max_ns: u64,
    acquire_wait_ns: u64,
}

struct State {
    proxy: *mut WlProxy,
    proxy_ref: *const Shared,
    imgs: Vec<Img>,
    retired: Option<String>,
    lost: bool,
    inflight: VecDeque<Inflight>,
    presented_app_id: u64,
    max_app_id_sent: u64,
    last_progress_ns: u64,
    preferred: (u32, u32),
    vsync_interval: u32,
    first_presented_said: bool,
    stats: Stats,
}

struct Shared {
    state: Mutex<State>,
    cond: Condvar,
}

// SAFETY: the raw proxy pointer is only used under the state mutex / dispatch lock.
unsafe impl Send for Shared {}
unsafe impl Sync for Shared {}

pub struct Swapchain {
    conn: &'static Conn,
    surface: Arc<SurfaceState>,
    sh: Arc<Shared>,
    images: Vec<SwImage>,
    handles: Vec<vk::Image>,
    extent: vk::Extent2D,
    format: vk::Format,
    color_space: vk::ColorSpaceKHR,
    zero_copy: bool,
    modes: Vec<vk::PresentModeKHR>,
    mode: std::sync::atomic::AtomicI32,
    seq: std::sync::atomic::AtomicU64,
}

// SAFETY: device pointer outlives the swapchain; mutable state behind Mutex/atomics.
unsafe impl Send for Swapchain {}
unsafe impl Sync for Swapchain {}

static LIVE: Mutex<Vec<(&'static Conn, Weak<Shared>)>> = Mutex::new(Vec::new());

/// The display connection died: every swapchain on it reports SURFACE_LOST.
pub fn conn_lost(c: &Conn) {
    let list: Vec<Arc<Shared>> = LIVE
        .lock()
        .map(|g| g.iter().filter(|(cc, _)| std::ptr::eq(*cc, c)).filter_map(|(_, w)| w.upgrade()).collect())
        .unwrap_or_default();
    for sh in list {
        if let Ok(mut s) = sh.state.lock() {
            s.lost = true;
        }
        sh.cond.notify_all();
    }
}

/// Handles of the swapchains alive right now. A handle that is not here (already destroyed, or never
/// ours) is never dereferenced: winewayland swapchain rebuilds can hand in an oldSwapchain that is gone
/// (TurnipOS 0006: Mesa read it unchecked and crashed).
static CHAINS: Mutex<Option<HashSet<u64>>> = Mutex::new(None);

fn chain_is_live(raw: u64) -> bool {
    raw != 0 && CHAINS.lock().map(|g| g.as_ref().is_some_and(|s| s.contains(&raw))).unwrap_or(false)
}

fn chain_add(raw: u64) {
    if let Ok(mut g) = CHAINS.lock() {
        g.get_or_insert_with(HashSet::new).insert(raw);
    }
}

/// Forget a handle; false when it was not live.
fn chain_remove(raw: u64) -> bool {
    CHAINS.lock().map(|mut g| g.as_mut().is_some_and(|s| s.remove(&raw))).unwrap_or(false)
}

unsafe fn swapchain<'a>(h: vk::SwapchainKHR) -> Option<&'a Swapchain> {
    let raw = vk::Handle::as_raw(h);
    if !chain_is_live(raw) {
        None
    } else {
        // SAFETY: a live handle is a Box<Swapchain> we leaked and have not freed yet.
        Some(unsafe { &*(raw as usize as *const Swapchain) })
    }
}

fn mode_proto(m: vk::PresentModeKHR) -> u32 {
    match m {
        vk::PresentModeKHR::MAILBOX => 1,
        vk::PresentModeKHR::IMMEDIATE => 2,
        _ => 0,
    }
}

fn normalize_mode(m: vk::PresentModeKHR) -> vk::PresentModeKHR {
    if MODES.contains(&m) { m } else { vk::PresentModeKHR::FIFO }
}

pub fn image_count(requested: u32, modes: &[vk::PresentModeKHR], zero_copy: bool, extra: u32) -> u32 {
    let mailbox = modes.iter().any(|m| is_mailboxish(*m));
    let mut n = requested.max(if mailbox { 4 } else { 3 });
    if zero_copy && mailbox {
        n += extra;
    }
    n.min(12)
}

/// VkHdrMetadataEXT in banner_present_v1.set_color units (primaries 0.00002, min 0.0001 nit, rest nits).
pub fn hdr_units(m: &vk::HdrMetadataEXT) -> [u32; 12] {
    let c = |v: f32| (v.max(0.0) * 50_000.0).round() as u32;
    let nits = |v: f32| v.max(0.0).round() as u32;
    [
        c(m.display_primary_red.x),
        c(m.display_primary_red.y),
        c(m.display_primary_green.x),
        c(m.display_primary_green.y),
        c(m.display_primary_blue.x),
        c(m.display_primary_blue.y),
        c(m.white_point.x),
        c(m.white_point.y),
        nits(m.max_luminance),
        (m.min_luminance.max(0.0) * 10_000.0).round() as u32,
        nits(m.max_content_light_level),
        nits(m.max_frame_average_light_level),
    ]
}

unsafe extern "C" fn chain_dispatch(data: *const c_void, _p: *mut c_void, op: u32, _m: *const WlMessage, a: *mut WlArgument) -> c_int {
    // SAFETY: data is the Shared registered with this proxy (kept alive by proxy_ref); args follow the
    // banner_present_swapchain_v1 event signatures.
    unsafe {
        let sh = &*(data as *const Shared);
        let Ok(mut s) = sh.state.lock() else { return 0 };
        match op {
            wl::EV_RELEASE => {
                let img = (*a).u as usize;
                let has = (*a.add(1)).u != 0;
                let fd = (*a.add(2)).h;
                let owned = if fd >= 0 { Some(OwnedFd::from_raw_fd(fd)) } else { None };
                let fence = if has { owned } else { None };
                match s.imgs.get_mut(img) {
                    Some(slot @ (Img::Queued | Img::Free(_))) => {
                        *slot = Img::Free(fence);
                        s.stats.released += 1;
                    }
                    Some(Img::Acquired) => {
                        once!(warning, "swapchain: the compositor released image {img}, which the program holds: ignored");
                    }
                    None => {}
                }
            }
            wl::EV_PRESENTED => {
                let seq = join((*a).u, (*a.add(1)).u);
                let t = join((*a.add(2)).u, (*a.add(3)).u);
                let flags = (*a.add(5)).u;
                let now = now_ns();
                s.last_progress_ns = now;
                while let Some(f) = s.inflight.front() {
                    if f.seq > seq {
                        break;
                    }
                    let f = s.inflight.pop_front().unwrap_or(Inflight { seq: 0, app_id: 0, sent_ns: 0 });
                    if f.app_id > s.presented_app_id {
                        s.presented_app_id = f.app_id;
                    }
                    if f.seq == seq && t > f.sent_ns && flags & 4 == 0 {
                        let l = t - f.sent_ns;
                        s.stats.lat_sum_ns += l;
                        s.stats.lat_n += 1;
                        s.stats.lat_max_ns = s.stats.lat_max_ns.max(l);
                    }
                }
                if flags & 4 != 0 {
                    s.stats.discarded += 1;
                } else {
                    s.stats.shown += 1;
                }
                if flags & 1 != 0 {
                    s.stats.zero_copy += 1;
                }
                if flags & 2 != 0 {
                    s.stats.composited += 1;
                }
                if flags & 8 != 0 {
                    s.stats.estimated += 1;
                }
                if !s.first_presented_said {
                    s.first_presented_said = true;
                    info!("swapchain: first frame on screen ({}{}{})",
                        if flags & 1 != 0 { "zero-copy" } else if flags & 2 != 0 { "composited" } else { "shown" },
                        if flags & 8 != 0 { ", estimated time" } else { "" },
                        if flags & 4 != 0 { ", discarded" } else { "" });
                }
            }
            wl::EV_VSYNC => {
                s.vsync_interval = (*a.add(4)).u;
            }
            wl::EV_CONFIGURE => {
                let p = ((*a).u, (*a.add(1)).u);
                if p != s.preferred {
                    s.preferred = p;
                    info!("swapchain: compositor prefers {}x{}", p.0, p.1);
                }
            }
            wl::EV_RETIRED => {
                let why = match (*a).u {
                    0 => "zero-copy mode changed",
                    1 => "the surface wants another size",
                    2 => "the compositor lost its display",
                    _ => "retired",
                };
                if s.retired.is_none() {
                    info!("swapchain: retired by the compositor ({why})");
                    s.retired = Some(why.to_string());
                }
            }
            _ => {}
        }
        drop(s);
        sh.cond.notify_all();
        0
    }
}

/// Destroy a swapchain's protocol object (if still alive) and drop the reference its dispatcher held.
fn detach(conn: &Conn, sh: &Shared) {
    let _d = conn.dispatch_lock.lock();
    let Ok(mut s) = sh.state.lock() else { return };
    if !s.proxy.is_null() {
        // SAFETY: live proxy of ours; the dispatch lock keeps the event thread out of its dispatcher.
        unsafe { conn.destroy_proxy(s.proxy, wl::SC_DESTROY) };
        s.proxy = std::ptr::null_mut();
    }
    if !s.proxy_ref.is_null() {
        // SAFETY: the reference given to the dispatcher; the proxy is gone, so nothing uses it any more.
        drop(unsafe { Arc::from_raw(s.proxy_ref) });
        s.proxy_ref = std::ptr::null();
    }
}

fn retire_old(old: &Swapchain) {
    detach(old.conn, &old.sh);
    if let Ok(mut s) = old.sh.state.lock() {
        if s.retired.is_none() {
            s.retired = Some("replaced by a new swapchain".into());
        }
    }
    old.sh.cond.notify_all();
    if let Ok(mut l) = old.surface.live.lock() {
        let me = old as *const Swapchain as usize as u64;
        if *l == me {
            *l = 0;
        }
    }
}

pub unsafe extern "system" fn create_swapchain(
    h: vk::Device,
    ci: *const vk::SwapchainCreateInfoKHR,
    _alloc: *const vk::AllocationCallbacks,
    out: *mut vk::SwapchainKHR,
) -> vk::Result {
    // SAFETY: h is ours; ci/out are valid app pointers.
    unsafe {
        let Some(dev) = device(h) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let (Some(ci), false) = (ci.as_ref(), out.is_null()) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let cfg = env::get();
        let Some(surf) = surface_state(ci.surface) else {
            warning!("swapchain: unknown surface");
            return vk::Result::ERROR_SURFACE_LOST_KHR;
        };
        let Some(conn) = wl::conn(surf.display) else { return vk::Result::ERROR_SURFACE_LOST_KHR };
        let mgr = conn.manager();
        let dinfo = conn.info();
        if mgr.is_null() || dinfo.lost {
            once!(warning, "swapchain: the compositor has no {} (is the Rust Wayland engine on?)", wl::MANAGER_NAME);
            return vk::Result::ERROR_SURFACE_LOST_KHR;
        }
        if let Some(old) = swapchain(ci.old_swapchain) {
            retire_old(old);
        } else if ci.old_swapchain != vk::SwapchainKHR::null() {
            once!(warning, "swapchain: oldSwapchain {:#x} is not a live swapchain: ignored", vk::Handle::as_raw(ci.old_swapchain));
        }
        if let Ok(l) = surf.live.lock() {
            if *l != 0 {
                warning!("swapchain: the surface already has a live swapchain");
                return vk::Result::ERROR_NATIVE_WINDOW_IN_USE_KHR;
            }
        }
        let mut mode = normalize_mode(ci.present_mode);
        if let Some(m) = cfg.present_mode {
            mode = match m {
                PresentModeEnv::Fifo => vk::PresentModeKHR::FIFO,
                PresentModeEnv::Mailbox => vk::PresentModeKHR::MAILBOX,
                PresentModeEnv::Immediate => vk::PresentModeKHR::IMMEDIATE,
            };
        } else if let Some(raw) = cfg.present_mode_raw.as_deref() {
            once!(warning, "Unsupported MESA_VK_WSI_PRESENT_MODE value {raw}");
        }
        let mut modes = vec![mode];
        if let Some(pm) = util::find::<vk::SwapchainPresentModesCreateInfoEXT>(ci.p_next) {
            if !pm.p_present_modes.is_null() {
                for m in std::slice::from_raw_parts(pm.p_present_modes, pm.present_mode_count as usize) {
                    let m = normalize_mode(*m);
                    if !modes.contains(&m) {
                        modes.push(m);
                    }
                }
            }
        }
        let zero_copy = zero_copy_wanted(Some(conn));
        let count = image_count(ci.min_image_count, &modes, zero_copy, cfg.extra_images);
        let mut view_formats = Vec::new();
        let mutable = ci.flags.contains(vk::SwapchainCreateFlagsKHR::MUTABLE_FORMAT);
        if mutable {
            if let Some(l) = util::find::<vk::ImageFormatListCreateInfo>(ci.p_next) {
                if !l.p_view_formats.is_null() {
                    view_formats.extend_from_slice(std::slice::from_raw_parts(l.p_view_formats, l.view_format_count as usize));
                }
            }
        }
        let families = if ci.image_sharing_mode == vk::SharingMode::CONCURRENT && !ci.p_queue_family_indices.is_null() {
            std::slice::from_raw_parts(ci.p_queue_family_indices, ci.queue_family_index_count as usize).to_vec()
        } else {
            Vec::new()
        };
        let spec = ImageSpec {
            format: ci.image_format,
            extent: ci.image_extent,
            layers: ci.image_array_layers,
            usage: ci.image_usage,
            sharing: ci.image_sharing_mode,
            families,
            view_formats,
            mutable,
            zero_copy,
        };
        let built = match gralloc::build(dev, &spec, count) {
            Ok(b) => b,
            Err(e) => {
                warning!("swapchain: {}x{} {:?}: {e}", ci.image_extent.width, ci.image_extent.height, ci.image_format);
                return if gralloc::ahb_format(ci.image_format).is_none() {
                    vk::Result::ERROR_FORMAT_NOT_SUPPORTED
                } else {
                    vk::Result::ERROR_OUT_OF_DEVICE_MEMORY
                };
            }
        };
        let n = built.images.len();
        let sh = Arc::new(Shared {
            state: Mutex::new(State {
                proxy: std::ptr::null_mut(),
                proxy_ref: std::ptr::null(),
                imgs: (0..n).map(|_| Img::Free(None)).collect(),
                retired: None,
                lost: false,
                inflight: VecDeque::new(),
                presented_app_id: 0,
                max_app_id_sent: 0,
                last_progress_ns: now_ns(),
                preferred: (0, 0),
                vsync_interval: 0,
                first_presented_said: false,
                stats: Stats { start_ns: now_ns(), ..Default::default() },
            }),
            cond: Condvar::new(),
        });
        // The protocol object, its dispatcher, then the images.
        let proxy = {
            let _d = conn.dispatch_lock.lock();
            let mut args = [WlArgument::new_id(), WlArgument::obj(surf.surface)];
            let p = (conn.wl.marshal_constructor)(mgr, wl::MGR_GET_SWAPCHAIN, args.as_mut_ptr(), conn.wl.ifaces.swapchain, 1);
            if !p.is_null() {
                let r = Arc::into_raw(sh.clone());
                (conn.wl.add_dispatcher)(p, chain_dispatch, r as *const c_void, std::ptr::null_mut());
                if let Ok(mut s) = sh.state.lock() {
                    s.proxy = p;
                    s.proxy_ref = r;
                }
            }
            p
        };
        if proxy.is_null() {
            gralloc::destroy_images(dev, built.images);
            return vk::Result::ERROR_SURFACE_LOST_KHR;
        }
        let (hi, lo) = split(built.usage);
        for img in &built.images {
            let Some(sock) = gralloc::send_socket(&img.ahb) else {
                warning!("swapchain: could not send an image to the compositor");
                detach(conn, &sh);
                gralloc::destroy_images(dev, built.images);
                return vk::Result::ERROR_OUT_OF_DEVICE_MEMORY;
            };
            let mut args = [
                WlArgument::fd(sock.as_raw_fd()),
                WlArgument::uint(ci.image_extent.width),
                WlArgument::uint(ci.image_extent.height),
                WlArgument::uint(built.ahb_format),
                WlArgument::uint(hi),
                WlArgument::uint(lo),
            ];
            conn.request(proxy, wl::SC_ADD_IMAGE, &mut args);
            drop(sock);
        }
        let mut color = [WlArgument::uint(0); 13];
        color[0] = WlArgument::uint(ci.image_color_space.as_raw() as u32);
        conn.request(proxy, wl::SC_SET_COLOR, &mut color);
        if cfg.pace {
            let mut a = [WlArgument::uint(1)];
            conn.request(proxy, wl::SC_PACE, &mut a);
        }
        conn.flush();
        let handles = built.images.iter().map(|i| i.image).collect();
        let layout = match (built.kind, built.modifier) {
            (gralloc::ImportKind::DmaBuf, Some(gralloc::MOD_QCOM_COMPRESSED)) => "UBWC".to_string(),
            (gralloc::ImportKind::DmaBuf, _) => "linear".to_string(),
            (_, Some(gralloc::MOD_QCOM_COMPRESSED)) => "UBWC (gralloc)".to_string(),
            (_, Some(_)) => "linear (gralloc)".to_string(),
            _ => "gralloc's own layout".to_string(),
        };
        let (kind, stride, ahb_format, usage, req, why) =
            (built.kind, built.stride, built.ahb_format, built.usage, built.req, built.why.clone());
        let sc = Box::new(Swapchain {
            conn,
            surface: surf.clone(),
            sh: sh.clone(),
            images: built.images,
            handles,
            extent: ci.image_extent,
            format: ci.image_format,
            color_space: ci.image_color_space,
            zero_copy,
            modes: modes.clone(),
            mode: std::sync::atomic::AtomicI32::new(mode.as_raw()),
            seq: std::sync::atomic::AtomicU64::new(0),
        });
        info!(
            "swapchain {}x{} fmt {} ({:?}, colour space {:?}) {} images mode {:?}{} zero-copy {}; {} via {}, stride {} px, \
             ahb format {:#x} usage {:#x}, {:?} request{}",
            ci.image_extent.width,
            ci.image_extent.height,
            ci.image_format.as_raw(),
            ci.image_format,
            ci.image_color_space,
            n,
            mode,
            if modes.len() > 1 { format!(" (switchable {modes:?})") } else { String::new() },
            if zero_copy { "on" } else { "off" },
            layout,
            kind.describe(),
            stride,
            ahb_format,
            usage,
            req,
            if why.is_empty() { String::new() } else { format!(" ({why})") }
        );
        let raw = Box::into_raw(sc);
        let handle = raw as usize as u64;
        chain_add(handle);
        if let Ok(mut l) = surf.live.lock() {
            *l = handle;
        }
        if let Ok(mut g) = LIVE.lock() {
            g.retain(|(_, w)| w.strong_count() > 0);
            g.push((conn, Arc::downgrade(&sh)));
        }
        *out = vk::Handle::from_raw(handle);
        vk::Result::SUCCESS
    }
}

fn log_stats(sc: &Swapchain, s: &mut State, final_: bool) {
    if !env::get().stats {
        return;
    }
    let now = now_ns();
    let el = now.saturating_sub(s.stats.start_ns);
    if !final_ && el < 10_000_000_000 {
        return;
    }
    let st = &s.stats;
    if st.presents > 0 || final_ {
        let secs = el as f64 / 1e9;
        info!(
            "swapchain {}x{} {:?} stats {:.1}s: {} presents ({:.1}/s), {} released, {} shown (zero-copy {}, composited {}, \
             estimated {}), {} discarded, present->screen avg {:.2} ms max {:.2} ms, acquire wait {:.1} ms{}",
            sc.extent.width,
            sc.extent.height,
            sc.format,
            secs,
            st.presents,
            if secs > 0.0 { st.presents as f64 / secs } else { 0.0 },
            st.released,
            st.shown,
            st.zero_copy,
            st.composited,
            st.estimated,
            st.discarded,
            if st.lat_n > 0 { st.lat_sum_ns as f64 / st.lat_n as f64 / 1e6 } else { 0.0 },
            st.lat_max_ns as f64 / 1e6,
            st.acquire_wait_ns as f64 / 1e6,
            if s.vsync_interval > 0 { format!(", vsync {:.3} ms", s.vsync_interval as f64 / 1e6) } else { String::new() }
        );
    }
    s.stats = Stats { start_ns: now, ..Default::default() };
}

pub unsafe extern "system" fn destroy_swapchain(h: vk::Device, sc: vk::SwapchainKHR, _alloc: *const vk::AllocationCallbacks) {
    // SAFETY: h and sc are ours; the app no longer uses the swapchain.
    unsafe {
        let Some(dev) = device(h) else { return };
        let raw = vk::Handle::as_raw(sc);
        if raw == 0 {
            return;
        }
        if !chain_remove(raw) {
            once!(warning, "swapchain: vkDestroySwapchainKHR on {raw:#x}, which is not a live swapchain: ignored");
            return;
        }
        let b = Box::from_raw(raw as usize as *mut Swapchain);
        detach(b.conn, &b.sh);
        b.conn.flush();
        if let Ok(mut s) = b.sh.state.lock() {
            log_stats(&b, &mut s, true);
        }
        if let Ok(mut l) = b.surface.live.lock() {
            if *l == raw {
                *l = 0;
            }
        }
        let mut b = b;
        let images = std::mem::take(&mut b.images);
        gralloc::destroy_images(dev, images);
        if let Ok(mut g) = LIVE.lock() {
            g.retain(|(_, w)| w.strong_count() > 0 && !std::ptr::eq(w.as_ptr(), Arc::as_ptr(&b.sh)));
        }
        drop(b);
    }
}

pub unsafe extern "system" fn get_swapchain_images(_h: vk::Device, sc: vk::SwapchainKHR, count: *mut u32, out: *mut vk::Image) -> vk::Result {
    // SAFETY: sc is ours; app pointers.
    unsafe {
        let Some(sc) = swapchain(sc) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        fill_out(&sc.handles, count, out)
    }
}

fn effective_zero_copy(conn: &Conn) -> bool {
    zero_copy_wanted(Some(conn))
}

/// OUT_OF_DATE / SURFACE_LOST checks shared by acquire and present.
fn chain_status(sc: &Swapchain, s: &mut State) -> vk::Result {
    if s.lost || sc.conn.info().lost {
        return vk::Result::ERROR_SURFACE_LOST_KHR;
    }
    if s.proxy.is_null() || s.retired.is_some() {
        return vk::Result::ERROR_OUT_OF_DATE_KHR;
    }
    if effective_zero_copy(sc.conn) != sc.zero_copy {
        info!("swapchain: zero-copy switched {}: retiring the {}x{} swapchain so the program rebuilds it",
            if sc.zero_copy { "off" } else { "on" }, sc.extent.width, sc.extent.height);
        s.retired = Some("zero-copy switched".into());
        return vk::Result::ERROR_OUT_OF_DATE_KHR;
    }
    vk::Result::SUCCESS
}

unsafe fn import_acquire(dev: &Device, fence_fd: Option<OwnedFd>, sem: vk::Semaphore, fence: vk::Fence) -> vk::Result {
    let need_sem = sem != vk::Semaphore::null();
    let need_fence = fence != vk::Fence::null();
    let (sem_fd, fence_fd) = match (fence_fd, need_sem, need_fence) {
        (Some(f), true, true) => {
            let d = bwl_common::fence::dup(f.as_raw_fd());
            (Some(f), d)
        }
        (Some(f), true, false) => (Some(f), None),
        (Some(f), false, true) => (None, Some(f)),
        _ => (None, None),
    };
    // SAFETY: driver import calls; on success the driver owns the fd.
    unsafe {
        if need_sem {
            let Some(imp) = dev.f.import_semaphore_fd else { return vk::Result::ERROR_INITIALIZATION_FAILED };
            let raw = sem_fd.as_ref().map(|f| f.as_raw_fd()).unwrap_or(-1);
            let info = vk::ImportSemaphoreFdInfoKHR {
                semaphore: sem,
                flags: vk::SemaphoreImportFlags::TEMPORARY,
                handle_type: vk::ExternalSemaphoreHandleTypeFlags::SYNC_FD,
                fd: raw,
                ..Default::default()
            };
            let r = imp(dev.real, &info);
            if r == vk::Result::SUCCESS {
                if let Some(f) = sem_fd {
                    let _ = f.into_raw_fd();
                }
            } else {
                once!(warning, "acquire: semaphore sync_fd import failed ({r:?}); waiting for the release on the CPU");
                if let Some(f) = sem_fd {
                    bwl_common::fence::wait(f.as_raw_fd(), 1000);
                }
                let info = vk::ImportSemaphoreFdInfoKHR { fd: -1, ..info };
                let r2 = imp(dev.real, &info);
                if r2 != vk::Result::SUCCESS {
                    return r2;
                }
            }
        }
        if need_fence {
            let Some(imp) = dev.f.import_fence_fd else { return vk::Result::ERROR_INITIALIZATION_FAILED };
            let raw = fence_fd.as_ref().map(|f| f.as_raw_fd()).unwrap_or(-1);
            let info = vk::ImportFenceFdInfoKHR {
                fence,
                flags: vk::FenceImportFlags::TEMPORARY,
                handle_type: vk::ExternalFenceHandleTypeFlags::SYNC_FD,
                fd: raw,
                ..Default::default()
            };
            let r = imp(dev.real, &info);
            if r == vk::Result::SUCCESS {
                if let Some(f) = fence_fd {
                    let _ = f.into_raw_fd();
                }
            } else {
                once!(warning, "acquire: fence sync_fd import failed ({r:?}); waiting for the release on the CPU");
                if let Some(f) = fence_fd {
                    bwl_common::fence::wait(f.as_raw_fd(), 1000);
                }
                let info = vk::ImportFenceFdInfoKHR { fd: -1, ..info };
                let r2 = imp(dev.real, &info);
                if r2 != vk::Result::SUCCESS {
                    return r2;
                }
            }
        }
    }
    vk::Result::SUCCESS
}

/// The free image to hand out: an idle one first, then one whose release fence is still pending.
fn pick_free(imgs: &[Img]) -> Option<usize> {
    let mut pending = None;
    for (i, img) in imgs.iter().enumerate() {
        if let Img::Free(f) = img {
            match f {
                None => return Some(i),
                Some(fd) if bwl_common::fence::state(fd.as_raw_fd()) == bwl_common::fence::State::Signaled => return Some(i),
                Some(_) => {
                    if pending.is_none() {
                        pending = Some(i);
                    }
                }
            }
        }
    }
    pending
}

unsafe fn acquire(dev: &Device, sc: &Swapchain, timeout: u64, sem: vk::Semaphore, fence: vk::Fence, out: *mut u32) -> vk::Result {
    let cfg = env::get();
    let t0 = now_ns();
    let deadline = if timeout == u64::MAX { u64::MAX } else { t0.saturating_add(timeout) };
    let Ok(mut s) = sc.sh.state.lock() else { return vk::Result::ERROR_SURFACE_LOST_KHR };
    let (idx, fd) = loop {
        let st = chain_status(sc, &mut s);
        if st != vk::Result::SUCCESS {
            return st;
        }
        let throttled = cfg.max_queued > 0 && s.inflight.len() >= cfg.max_queued as usize;
        if !throttled {
            if let Some(i) = pick_free(&s.imgs) {
                let fd = match std::mem::replace(&mut s.imgs[i], Img::Acquired) {
                    Img::Free(f) => f,
                    _ => None,
                };
                break (i, fd);
            }
        }
        if timeout == 0 {
            return vk::Result::NOT_READY;
        }
        let now = now_ns();
        if now >= deadline {
            return vk::Result::TIMEOUT;
        }
        if now.saturating_sub(t0) > 2_000_000_000 {
            let queued = s.imgs.iter().filter(|i| matches!(i, Img::Queued)).count();
            let held = s.imgs.iter().filter(|i| matches!(i, Img::Acquired)).count();
            once!(warning, "acquire: no free image for 2 s ({queued} of {} at the compositor, {held} held by the program, {} presents in flight)",
                s.imgs.len(), s.inflight.len());
        }
        let wait = (deadline - now).min(100_000_000);
        s = match sc.sh.cond.wait_timeout(s, Duration::from_nanos(wait)) {
            Ok((g, _)) => g,
            Err(_) => return vk::Result::ERROR_SURFACE_LOST_KHR,
        };
    };
    s.stats.acquire_wait_ns += now_ns().saturating_sub(t0);
    drop(s);
    if cfg.mali_no_acquire_signal {
        // BANNER_MALI_NO_ACQUIRE_SIGNAL (with NO_SUBMIT_WAITS): the app's semaphore / fence stay as they
        // are and the release fence is not waited for (Classic skipped its dma-buf wait the same way).
        once!(info, "wrapper-mali: acquire semaphore / fence left unsignalled (first acquire)");
        drop(fd);
        // SAFETY: app pointer.
        unsafe { *out = idx as u32 };
        return vk::Result::SUCCESS;
    }
    // SAFETY: forwarded.
    let r = unsafe { import_acquire(dev, fd, sem, fence) };
    if r != vk::Result::SUCCESS {
        if let Ok(mut s) = sc.sh.state.lock() {
            s.imgs[idx] = Img::Free(None);
        }
        return r;
    }
    // SAFETY: app pointer.
    unsafe { *out = idx as u32 };
    vk::Result::SUCCESS
}

pub unsafe extern "system" fn acquire_next_image(
    h: vk::Device,
    sc: vk::SwapchainKHR,
    timeout: u64,
    sem: vk::Semaphore,
    fence: vk::Fence,
    out: *mut u32,
) -> vk::Result {
    // SAFETY: ours / app pointers.
    unsafe {
        let (Some(dev), Some(sc), false) = (device(h), swapchain(sc), out.is_null()) else {
            return vk::Result::ERROR_INITIALIZATION_FAILED;
        };
        acquire(dev, sc, timeout, sem, fence, out)
    }
}

pub unsafe extern "system" fn acquire_next_image2(h: vk::Device, info: *const vk::AcquireNextImageInfoKHR, out: *mut u32) -> vk::Result {
    // SAFETY: ours / app pointers.
    unsafe {
        let (Some(dev), Some(i), false) = (device(h), info.as_ref(), out.is_null()) else {
            return vk::Result::ERROR_INITIALIZATION_FAILED;
        };
        let Some(sc) = swapchain(i.swapchain) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        acquire(dev, sc, i.timeout, i.semaphore, i.fence, out)
    }
}

unsafe fn pool_semaphore(dev: &Device) -> Option<vk::Semaphore> {
    if let Some(s) = dev.sem_pool.lock().ok().and_then(|mut p| p.pop()) {
        return Some(s);
    }
    let f = dev.f.create_semaphore?;
    let export = vk::ExportSemaphoreCreateInfo { handle_types: vk::ExternalSemaphoreHandleTypeFlags::SYNC_FD, ..Default::default() };
    let ci = vk::SemaphoreCreateInfo { p_next: &export as *const _ as *const c_void, ..Default::default() };
    let mut s = vk::Semaphore::null();
    // SAFETY: valid structs.
    if unsafe { f(dev.real, &ci, std::ptr::null(), &mut s) } == vk::Result::SUCCESS { Some(s) } else { None }
}

/// Submit the app's waits on `q` and give back a sync_file that signals when they are done.
unsafe fn render_done_fence(dev: &Device, q: vk::Queue, waits: &[vk::Semaphore], fences: &[vk::Fence], any_image: Option<&bwl_common::ahb::Ahb>) -> Option<OwnedFd> {
    let submit = dev.f.queue_submit?;
    let stages = vec![vk::PipelineStageFlags::ALL_COMMANDS; waits.len()];
    let exportable = dev.phys().sem_sync_fd.0 && dev.f.get_semaphore_fd.is_some();
    // SAFETY: driver calls on the app's queue (externally synchronised by vkQueuePresentKHR's rules).
    unsafe {
        let sem = if exportable { pool_semaphore(dev) } else { None };
        let first_fence = fences.first().copied().unwrap_or(vk::Fence::null());
        let mut cpu_fence = vk::Fence::null();
        if sem.is_none() && first_fence == vk::Fence::null() {
            if let Some(cf) = dev.f.create_fence {
                let ci = vk::FenceCreateInfo::default();
                let _ = cf(dev.real, &ci, std::ptr::null(), &mut cpu_fence);
            }
        }
        let si = vk::SubmitInfo {
            wait_semaphore_count: waits.len() as u32,
            p_wait_semaphores: waits.as_ptr(),
            p_wait_dst_stage_mask: stages.as_ptr(),
            signal_semaphore_count: sem.is_some() as u32,
            p_signal_semaphores: sem.as_ref().map(|s| s as *const _).unwrap_or(std::ptr::null()),
            ..Default::default()
        };
        let f0 = if first_fence != vk::Fence::null() { first_fence } else { cpu_fence };
        let r = submit(q, 1, &si, f0);
        if r != vk::Result::SUCCESS {
            warning!("present: vkQueueSubmit failed ({r:?})");
        }
        for f in fences.iter().skip(1).filter(|f| **f != vk::Fence::null()) {
            let empty = vk::SubmitInfo::default();
            let _ = submit(q, 1, &empty, *f);
        }
        let mut out = None;
        if let (Some(s), Some(get)) = (sem, dev.f.get_semaphore_fd) {
            let gi = vk::SemaphoreGetFdInfoKHR { semaphore: s, handle_type: vk::ExternalSemaphoreHandleTypeFlags::SYNC_FD, ..Default::default() };
            let mut fd = -1;
            if r == vk::Result::SUCCESS && get(dev.real, &gi, &mut fd) == vk::Result::SUCCESS && fd >= 0 {
                out = Some(OwnedFd::from_raw_fd(fd));
                if let Ok(mut p) = dev.sem_pool.lock() {
                    p.push(s);
                }
            } else {
                once!(warning, "present: exporting the render-done sync_file failed; falling back to a CPU wait");
                // The semaphore may still hold a pending signal: never reuse it.
                if let Some(qw) = dev.gdpa_queue_wait_idle() {
                    let _ = qw(q);
                }
                if let Some(d) = dev.f.destroy_semaphore {
                    d(dev.real, s, std::ptr::null());
                }
            }
        }
        if out.is_none() {
            once!(warning, "present: no exportable render-done fence; waiting on the CPU (slower)");
            let wf = dev.f.wait_for_fences;
            if f0 != vk::Fence::null() {
                if let Some(wf) = wf {
                    let _ = wf(dev.real, 1, &f0, vk::TRUE, 5_000_000_000);
                }
            } else if let Some(qw) = dev.gdpa_queue_wait_idle() {
                let _ = qw(q);
            }
            out = any_image.and_then(gralloc::dma_buf_sync_file);
        }
        if cpu_fence != vk::Fence::null() {
            if let Some(d) = dev.f.destroy_fence {
                if let Some(wf) = dev.f.wait_for_fences {
                    let _ = wf(dev.real, 1, &cpu_fence, vk::TRUE, 5_000_000_000);
                }
                d(dev.real, cpu_fence, std::ptr::null());
            }
        }
        out
    }
}

impl Device {
    /// vkQueueWaitIdle through the driver (used only on the rare fallback paths).
    fn gdpa_queue_wait_idle(&self) -> Option<vk::PFN_vkQueueWaitIdle> {
        // SAFETY: driver GDPA lookup of a core command.
        let p = unsafe { (self.gdpa)(self.real, c"vkQueueWaitIdle".as_ptr()) };
        // SAFETY: the address is vkQueueWaitIdle.
        p.map(|f| unsafe { std::mem::transmute::<unsafe extern "system" fn(), vk::PFN_vkQueueWaitIdle>(f) })
    }
}

pub unsafe extern "system" fn queue_present(qh: vk::Queue, info: *const vk::PresentInfoKHR) -> vk::Result {
    // SAFETY: qh is ours; info is a valid app present info.
    unsafe {
        let (Some(q), Some(pi)) = (queue(qh), info.as_ref()) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let dev = q.device();
        let n = pi.swapchain_count as usize;
        if n == 0 || pi.p_swapchains.is_null() || pi.p_image_indices.is_null() {
            return vk::Result::ERROR_INITIALIZATION_FAILED;
        }
        let chains = std::slice::from_raw_parts(pi.p_swapchains, n);
        let indices = std::slice::from_raw_parts(pi.p_image_indices, n);
        // BANNER_MALI_NO_SUBMIT_WAITS: Classic's present submit went through its own vkQueueSubmit and lost
        // the waits too.
        let waits = if pi.p_wait_semaphores.is_null() || env::get().mali_no_submit_waits {
            &[][..]
        } else {
            std::slice::from_raw_parts(pi.p_wait_semaphores, pi.wait_semaphore_count as usize)
        };
        let ids = util::find::<vk::PresentIdKHR>(pi.p_next)
            .filter(|p| !p.p_present_ids.is_null() && p.swapchain_count as usize == n)
            .map(|p| std::slice::from_raw_parts(p.p_present_ids, n));
        let fences = util::find::<vk::SwapchainPresentFenceInfoEXT>(pi.p_next)
            .filter(|p| !p.p_fences.is_null() && p.swapchain_count as usize == n)
            .map(|p| std::slice::from_raw_parts(p.p_fences, n).to_vec())
            .unwrap_or_default();
        let modes = util::find::<vk::SwapchainPresentModeInfoEXT>(pi.p_next)
            .filter(|p| !p.p_present_modes.is_null() && p.swapchain_count as usize == n)
            .map(|p| std::slice::from_raw_parts(p.p_present_modes, n));

        let first_img = swapchain(chains[0]).and_then(|sc| sc.images.get(indices[0] as usize)).map(|i| &i.ahb);
        let fd = render_done_fence(dev, q.real(), waits, &fences, first_img);
        if let Some(f) = fd.as_ref() {
            if env::get().force_sync {
                bwl_common::fence::wait(f.as_raw_fd(), -1);
            }
        }
        let mut overall = vk::Result::SUCCESS;
        for k in 0..n {
            let r = match swapchain(chains[k]) {
                Some(sc) => present_one(sc, indices[k], ids.map(|i| i[k]).unwrap_or(0), modes.map(|m| m[k]), fd.as_ref()),
                None => vk::Result::ERROR_INITIALIZATION_FAILED,
            };
            if !pi.p_results.is_null() {
                *pi.p_results.add(k) = r;
            }
            if r != vk::Result::SUCCESS && (overall == vk::Result::SUCCESS || r.as_raw() < 0) {
                overall = r;
            }
        }
        overall
    }
}

fn present_one(sc: &Swapchain, image: u32, app_id: u64, mode: Option<vk::PresentModeKHR>, fd: Option<&OwnedFd>) -> vk::Result {
    let Ok(mut s) = sc.sh.state.lock() else { return vk::Result::ERROR_SURFACE_LOST_KHR };
    let st = chain_status(sc, &mut s);
    if st != vk::Result::SUCCESS {
        if (image as usize) < s.imgs.len() {
            // The app's rendering into it may still run: whoever acquires it next waits for that.
            s.imgs[image as usize] = Img::Free(fd.and_then(|f| bwl_common::fence::dup(f.as_raw_fd())));
        }
        return st;
    }
    if image as usize >= s.imgs.len() {
        return vk::Result::ERROR_OUT_OF_DATE_KHR;
    }
    let Some(dup) = fd.and_then(|f| bwl_common::fence::dup(f.as_raw_fd())) else {
        once!(warning, "present: no render-done fence to send; frame dropped");
        s.imgs[image as usize] = Img::Free(None);
        // Never shown, but done: a vkWaitForPresentKHR on its id must not wait for an event that never comes.
        s.max_app_id_sent = s.max_app_id_sent.max(app_id);
        s.presented_app_id = s.presented_app_id.max(app_id);
        drop(s);
        sc.sh.cond.notify_all();
        return vk::Result::SUCCESS;
    };
    // MESA_VK_WSI_PRESENT_MODE (the container's present mode setting) wins over the app's per-present
    // mode switches (VK_EXT_swapchain_maintenance1), as it wins at swapchain creation: DXVK asks for FIFO
    // on every vsync present, which would otherwise undo a "mailbox" setting.
    let forced = env::get().present_mode.is_some();
    if forced && mode.is_some() {
        once!(info, "present: MESA_VK_WSI_PRESENT_MODE is set: the app's per-present mode switches are ignored");
    }
    let mode = match mode {
        Some(m) if !forced && sc.modes.contains(&normalize_mode(m)) => {
            let m = normalize_mode(m);
            sc.mode.store(m.as_raw(), std::sync::atomic::Ordering::Relaxed);
            m
        }
        _ => vk::PresentModeKHR::from_raw(sc.mode.load(std::sync::atomic::Ordering::Relaxed)),
    };
    let seq = sc.seq.fetch_add(1, std::sync::atomic::Ordering::Relaxed) + 1;
    let (ih, il) = split(seq);
    let mut args = [
        WlArgument::uint(image),
        WlArgument::uint(ih),
        WlArgument::uint(il),
        WlArgument::fd(dup.as_raw_fd()),
        WlArgument::uint(0),
        WlArgument::uint(0),
        WlArgument::uint(mode_proto(mode)),
    ];
    // SAFETY: live proxy (checked by chain_status), args match the present signature.
    unsafe { sc.conn.request(s.proxy, wl::SC_PRESENT, &mut args) };
    drop(dup);
    s.imgs[image as usize] = Img::Queued;
    let now = now_ns();
    s.inflight.push_back(Inflight { seq, app_id, sent_ns: now });
    if app_id > s.max_app_id_sent {
        s.max_app_id_sent = app_id;
    }
    if s.inflight.len() > 256 {
        if let Some(old) = s.inflight.pop_front() {
            s.presented_app_id = s.presented_app_id.max(old.app_id);
        }
    }
    s.stats.presents += 1;
    log_stats(sc, &mut s, false);
    drop(s);
    sc.conn.flush();
    vk::Result::SUCCESS
}

pub unsafe extern "system" fn wait_for_present(_h: vk::Device, sc: vk::SwapchainKHR, id: u64, timeout: u64) -> vk::Result {
    // SAFETY: sc is ours.
    let Some(sc) = (unsafe { swapchain(sc) }) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
    let fallback = env::get().present_wait_fallback_ms * 1_000_000;
    let t0 = now_ns();
    let deadline = if timeout == u64::MAX { u64::MAX } else { t0.saturating_add(timeout) };
    let Ok(mut s) = sc.sh.state.lock() else { return vk::Result::ERROR_SURFACE_LOST_KHR };
    loop {
        if s.presented_app_id >= id {
            return vk::Result::SUCCESS;
        }
        if s.lost {
            return vk::Result::ERROR_SURFACE_LOST_KHR;
        }
        if s.retired.is_some() || s.proxy.is_null() {
            return vk::Result::ERROR_OUT_OF_DATE_KHR;
        }
        if id <= s.max_app_id_sent && s.inflight.is_empty() {
            return vk::Result::SUCCESS;
        }
        let now = now_ns();
        if fallback > 0 && id <= s.max_app_id_sent {
            let since = s.inflight.front().map(|f| f.sent_ns).unwrap_or(now).max(s.last_progress_ns);
            if now.saturating_sub(since) > fallback {
                once!(warning, "present wait: no presented event from the compositor for {} ms; treating present {id} as shown",
                    fallback / 1_000_000);
                s.presented_app_id = s.max_app_id_sent;
                s.inflight.clear();
                return vk::Result::SUCCESS;
            }
        }
        if timeout == 0 || now >= deadline {
            return vk::Result::TIMEOUT;
        }
        let wait = (deadline - now).min(50_000_000);
        s = match sc.sh.cond.wait_timeout(s, Duration::from_nanos(wait)) {
            Ok((g, _)) => g,
            Err(_) => return vk::Result::ERROR_SURFACE_LOST_KHR,
        };
    }
}

pub unsafe extern "system" fn release_swapchain_images(_h: vk::Device, info: *const vk::ReleaseSwapchainImagesInfoEXT) -> vk::Result {
    // SAFETY: app pointers.
    unsafe {
        let Some(i) = info.as_ref() else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let Some(sc) = swapchain(i.swapchain) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        if i.p_image_indices.is_null() {
            return vk::Result::SUCCESS;
        }
        let idx = std::slice::from_raw_parts(i.p_image_indices, i.image_index_count as usize);
        if let Ok(mut s) = sc.sh.state.lock() {
            for k in idx {
                if let Some(img @ Img::Acquired) = s.imgs.get_mut(*k as usize) {
                    *img = Img::Free(None);
                }
            }
        }
        sc.sh.cond.notify_all();
    }
    vk::Result::SUCCESS
}

pub unsafe extern "system" fn set_hdr_metadata(_h: vk::Device, n: u32, chains: *const vk::SwapchainKHR, md: *const vk::HdrMetadataEXT) {
    if chains.is_null() || md.is_null() {
        return;
    }
    // SAFETY: app arrays of n entries.
    unsafe {
        for k in 0..n as usize {
            let Some(sc) = swapchain(*chains.add(k)) else { continue };
            let u = hdr_units(&*md.add(k));
            let mut args = [WlArgument::uint(0); 13];
            args[0] = WlArgument::uint(sc.color_space.as_raw() as u32);
            for (i, v) in u.iter().enumerate() {
                args[i + 1] = WlArgument::uint(*v);
            }
            let Ok(s) = sc.sh.state.lock() else { continue };
            if !s.proxy.is_null() {
                sc.conn.request(s.proxy, wl::SC_SET_COLOR, &mut args);
            }
            drop(s);
            sc.conn.flush();
            info!("swapchain: HDR metadata {:?}: max {} nits, min {:.4} nits, max CLL {}, max FALL {}",
                sc.color_space, u[8], u[9] as f64 / 10_000.0, u[10], u[11]);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn counts() {
        assert_eq!(image_count(2, &[vk::PresentModeKHR::FIFO], true, 2), 3);
        assert_eq!(image_count(3, &[vk::PresentModeKHR::MAILBOX], false, 2), 4);
        assert_eq!(image_count(3, &[vk::PresentModeKHR::MAILBOX], true, 2), 6);
        assert_eq!(image_count(5, &[vk::PresentModeKHR::FIFO, vk::PresentModeKHR::IMMEDIATE], true, 4), 9);
        assert_eq!(image_count(40, &[vk::PresentModeKHR::FIFO], false, 0), 12);
    }

    #[test]
    fn formats_order() {
        let l = format_list(true, true, false, false, false, |_| true);
        assert_eq!(l.len(), 2);
        assert_eq!(l[0].format, vk::Format::R8G8B8A8_UNORM);
        let l = format_list(false, false, true, true, false, |f| f != vk::Format::A2B10G10R10_UNORM_PACK32);
        assert_eq!(l[0].format, vk::Format::B8G8R8A8_UNORM);
        assert_eq!(l.len(), 4 * 3);
        assert_eq!(l.last().map(|f| f.color_space), Some(vk::ColorSpaceKHR::HDR10_ST2084_EXT));
        // The Arm blob (or WRAPPER_SURFACE_FORMAT=rgba8): RGBA first without zero-copy too.
        let l = format_list(false, false, false, false, true, |_| true);
        assert_eq!(l[0].format, vk::Format::R8G8B8A8_UNORM);
        assert_eq!(l[2].format, vk::Format::B8G8R8A8_UNORM);
        let l = format_list(false, false, true, false, false, |_| true);
        assert!(l.iter().all(|f| f.color_space == vk::ColorSpaceKHR::SRGB_NONLINEAR));
    }

    #[test]
    fn hdr_conversion() {
        let m = vk::HdrMetadataEXT {
            display_primary_red: vk::XYColorEXT { x: 0.708, y: 0.292 },
            white_point: vk::XYColorEXT { x: 0.3127, y: 0.329 },
            max_luminance: 1000.0,
            min_luminance: 0.005,
            max_content_light_level: 800.0,
            max_frame_average_light_level: 400.0,
            ..Default::default()
        };
        let u = hdr_units(&m);
        assert_eq!(u[0], 35400);
        assert_eq!(u[6], 15635);
        assert_eq!(u[8], 1000);
        assert_eq!(u[9], 50);
        assert_eq!((u[10], u[11]), (800, 400));
    }

    #[test]
    fn dead_swapchain_handles_are_not_dereferenced() {
        // A handle that was never ours (or is gone) must not be read: this one points nowhere.
        let bogus = 0x0000_dead_beef_0000u64;
        // SAFETY: swapchain() must reject the handle before touching it.
        assert!(unsafe { swapchain(vk::Handle::from_raw(bogus)) }.is_none());
        assert!(!chain_remove(bogus), "a second destroy of an unknown handle is refused");
        let live = 0x0000_1234_5678_0000u64;
        chain_add(live);
        assert!(chain_is_live(live));
        assert!(chain_remove(live));
        assert!(!chain_is_live(live) && !chain_remove(live), "destroyed once only");
        // SAFETY: as above.
        assert!(unsafe { swapchain(vk::SwapchainKHR::null()) }.is_none());
    }

    #[test]
    fn free_image_choice() {
        let imgs = vec![Img::Queued, Img::Acquired, Img::Free(None)];
        assert_eq!(pick_free(&imgs), Some(2));
        assert_eq!(pick_free(&[Img::Queued]), None);
        assert_eq!(mode_proto(vk::PresentModeKHR::FIFO_RELAXED), 0);
        assert_eq!(normalize_mode(vk::PresentModeKHR::FIFO_RELAXED), vk::PresentModeKHR::FIFO);
    }
}
