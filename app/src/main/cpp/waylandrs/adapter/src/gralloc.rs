//! Swapchain images as AHardwareBuffers, imported into the driver as the VkImage memory. Two import
//! paths, as in the Classic adapter: drivers with DRM format modifiers (Turnip) import the buffer's
//! dma-buf with the explicit layout read from the QTI gralloc handle (banner_ahb_wsi_mesa242.py:
//! UBWC request first, then plain, then CPU-linear, each test-created); drivers without (Qualcomm's
//! own) import the AHardwareBuffer itself (banner_wayland_system.patch).

use crate::device::Device;
use crate::env::{self, ImportPath};
use crate::log::{info, warning};
use ash::vk;
use bwl_common::ahb::{self as ahbc, AHardwareBuffer, AHardwareBufferDesc, Ahb};
use std::ffi::c_void;
use std::os::fd::{AsRawFd, OwnedFd, RawFd};

pub const USAGE_CPU_READ_RARELY: u64 = 2;
pub const USAGE_VENDOR_0: u64 = 1 << 28;
pub const MOD_LINEAR: u64 = 0;
pub const MOD_QCOM_COMPRESSED: u64 = 0x0500_0000_0000_0001;
const QTI_MAGIC: u32 = u32::from_be_bytes(*b"gmsm");
const QTI_FLAG_UBWC: u32 = 0x0800_0000;
const QTI_FLAG_UBWC_PI: u32 = 0x4000_0000;

#[repr(C)]
pub struct NativeHandle {
    pub version: i32,
    pub num_fds: i32,
    pub num_ints: i32,
}

bwl_common::ndk_fn!(fn get_native_handle(*const AHardwareBuffer) -> *const NativeHandle;
    "libnativewindow.so", "AHardwareBuffer_getNativeHandle");

/// The ints/fds of a native_handle_t (data[] follows the header).
///
/// # Safety
/// `h` must be a valid native_handle_t.
unsafe fn handle_data<'a>(h: *const NativeHandle) -> &'a [i32] {
    // SAFETY: native_handle_t layout: header then numFds + numInts ints.
    unsafe {
        let n = ((*h).num_fds + (*h).num_ints).max(0) as usize;
        std::slice::from_raw_parts((h as *const u8).add(std::mem::size_of::<NativeHandle>()) as *const i32, n)
    }
}

/// The dma-buf fd inside an AHardwareBuffer (owned by the buffer).
pub fn ahb_fd(a: &Ahb) -> Option<RawFd> {
    let f = get_native_handle()?;
    // SAFETY: valid buffer; the handle lives as long as the buffer.
    unsafe {
        let h = f(a.as_ptr());
        if h.is_null() || (*h).num_fds < 1 {
            return None;
        }
        handle_data(h).first().copied()
    }
}

/// QTI gralloc handle layout: 'gmsm' then flags; UBWC = PRIV_FLAGS_UBWC_ALIGNED. None = unreadable.
pub fn sniff_ints(num_fds: usize, data: &[i32]) -> Option<u64> {
    let ints = data.get(num_fds..)?;
    if ints.len() < 2 || ints[0] as u32 != QTI_MAGIC {
        return None;
    }
    let flags = ints[1] as u32;
    if flags & QTI_FLAG_UBWC_PI != 0 {
        return None;
    }
    Some(if flags & QTI_FLAG_UBWC != 0 { MOD_QCOM_COMPRESSED } else { MOD_LINEAR })
}

fn is_qti(a: &Ahb) -> bool {
    let Some(f) = get_native_handle() else { return false };
    // SAFETY: valid buffer.
    unsafe {
        let h = f(a.as_ptr());
        if h.is_null() {
            return false;
        }
        let nf = (*h).num_fds.max(0) as usize;
        handle_data(h).get(nf).map(|v| *v as u32 == QTI_MAGIC).unwrap_or(false)
    }
}

fn import_ahb_possible(dev: &Device) -> bool {
    dev.en.ahb_import && dev.f.get_ahb_properties.is_some()
}

fn sniff(a: &Ahb) -> Option<u64> {
    let f = get_native_handle()?;
    // SAFETY: valid buffer.
    unsafe {
        let h = f(a.as_ptr());
        if h.is_null() {
            return None;
        }
        sniff_ints((*h).num_fds.max(0) as usize, handle_data(h))
    }
}

/// VkFormat -> (AHardwareBuffer format, bytes per pixel).
pub fn ahb_format(f: vk::Format) -> Option<(u32, u32)> {
    match f {
        vk::Format::R8G8B8A8_UNORM | vk::Format::R8G8B8A8_SRGB => Some((ahbc::FORMAT_R8G8B8A8_UNORM, 4)),
        vk::Format::B8G8R8A8_UNORM | vk::Format::B8G8R8A8_SRGB => Some((ahbc::FORMAT_B8G8R8A8_UNORM, 4)),
        vk::Format::A2B10G10R10_UNORM_PACK32 => Some((ahbc::FORMAT_R10G10B10A2_UNORM, 4)),
        vk::Format::R16G16B16A16_SFLOAT => Some((ahbc::FORMAT_R16G16B16A16_FLOAT, 8)),
        _ => None,
    }
}

fn unorm_of(f: vk::Format) -> Option<vk::Format> {
    match f {
        vk::Format::R8G8B8A8_SRGB => Some(vk::Format::R8G8B8A8_UNORM),
        vk::Format::B8G8R8A8_SRGB => Some(vk::Format::B8G8R8A8_UNORM),
        _ => None,
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ImportKind {
    DmaBuf,
    Ahb,
    None,
}

impl ImportKind {
    pub fn describe(self) -> &'static str {
        match self {
            ImportKind::DmaBuf => "dma-buf with explicit layout",
            ImportKind::Ahb => "AHardwareBuffer",
            ImportKind::None => "none (driver has neither path)",
        }
    }
}

pub fn import_kind(dev: &Device) -> ImportKind {
    let cfg = env::get();
    let dma = dev.en.dma_buf_import && dev.f.get_memory_fd_properties.is_some();
    let ahb = dev.en.ahb_import && dev.f.get_ahb_properties.is_some();
    match cfg.import_path {
        ImportPath::DmaBuf if dma => ImportKind::DmaBuf,
        ImportPath::Ahb if ahb => ImportKind::Ahb,
        _ if dma && !cfg.no_modifiers => ImportKind::DmaBuf,
        _ if ahb => ImportKind::Ahb,
        _ if dma => ImportKind::DmaBuf,
        _ => ImportKind::None,
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Req {
    Ubwc,
    Plain,
    Cpu,
}

pub struct SwImage {
    pub image: vk::Image,
    pub memory: vk::DeviceMemory,
    pub ahb: Ahb,
}

pub struct Built {
    pub images: Vec<SwImage>,
    pub kind: ImportKind,
    pub req: Req,
    pub modifier: Option<u64>,
    pub stride: u32,
    pub usage: u64,
    pub ahb_format: u32,
    pub why: String,
}

pub struct ImageSpec {
    pub format: vk::Format,
    pub extent: vk::Extent2D,
    pub layers: u32,
    pub usage: vk::ImageUsageFlags,
    pub sharing: vk::SharingMode,
    pub families: Vec<u32>,
    pub view_formats: Vec<vk::Format>,
    pub mutable: bool,
    pub zero_copy: bool,
}

#[cfg(target_os = "android")]
fn allocate(desc: &AHardwareBufferDesc) -> Option<(Ahb, AHardwareBufferDesc)> {
    let a = Ahb::allocate(desc).ok()?;
    let d = a.describe();
    Some((a, d))
}

#[cfg(not(target_os = "android"))]
fn allocate(_desc: &AHardwareBufferDesc) -> Option<(Ahb, AHardwareBufferDesc)> {
    None
}

#[cfg(target_os = "android")]
pub fn send_socket(a: &Ahb) -> Option<OwnedFd> {
    a.send_over_new_socket().ok()
}

#[cfg(not(target_os = "android"))]
pub fn send_socket(_a: &Ahb) -> Option<OwnedFd> {
    None
}

fn lowest_bit_type(dev: &Device, bits: u32) -> Option<u32> {
    let m = &dev.phys().mem;
    let n = m.memory_type_count.min(32);
    (0..n)
        .find(|i| bits & (1 << i) != 0 && m.memory_types[*i as usize].property_flags.contains(vk::MemoryPropertyFlags::DEVICE_LOCAL))
        .or_else(|| (0..n).find(|i| bits & (1 << i) != 0))
}

struct Attempt {
    image: vk::Image,
    memory: vk::DeviceMemory,
}

unsafe fn destroy_attempt(dev: &Device, a: &Attempt) {
    // SAFETY: our own objects on a valid device.
    unsafe {
        if a.image != vk::Image::null() {
            if let Some(f) = dev.f.destroy_image {
                f(dev.real, a.image, std::ptr::null());
            }
        }
        if a.memory != vk::DeviceMemory::null() {
            if let Some(f) = dev.f.free_memory {
                f(dev.real, a.memory, std::ptr::null());
            }
        }
    }
}

/// Create, import and bind one image on `ahb`. `format` may differ from spec.format (sRGB fallback).
#[allow(clippy::too_many_arguments)]
unsafe fn make_image(
    dev: &Device,
    spec: &ImageSpec,
    kind: ImportKind,
    ahb: &Ahb,
    stride: u32,
    bpp: u32,
    modifier: u64,
    format: vk::Format,
) -> Result<Attempt, String> {
    let (Some(create), Some(alloc), Some(bind), Some(reqs_fn)) =
        (dev.f.create_image, dev.f.allocate_memory, dev.f.bind_image_memory, dev.f.get_image_memory_requirements)
    else {
        return Err("driver lacks image entry points".into());
    };
    let mut view_formats = spec.view_formats.clone();
    let mut flags = vk::ImageCreateFlags::empty();
    if spec.mutable || format != spec.format {
        flags |= vk::ImageCreateFlags::MUTABLE_FORMAT | vk::ImageCreateFlags::EXTENDED_USAGE;
        for f in [format, spec.format] {
            if !view_formats.contains(&f) {
                view_formats.push(f);
            }
        }
    }
    let list = vk::ImageFormatListCreateInfo {
        view_format_count: view_formats.len() as u32,
        p_view_formats: view_formats.as_ptr(),
        ..Default::default()
    };
    let list_ptr = if view_formats.is_empty() { std::ptr::null() } else { &list as *const _ as *const c_void };
    let plane = vk::SubresourceLayout { row_pitch: stride as u64 * bpp as u64, ..Default::default() };
    let explicit = vk::ImageDrmFormatModifierExplicitCreateInfoEXT {
        p_next: list_ptr,
        drm_format_modifier: modifier,
        drm_format_modifier_plane_count: 1,
        p_plane_layouts: &plane,
        ..Default::default()
    };
    let ext = vk::ExternalMemoryImageCreateInfo {
        p_next: if kind == ImportKind::DmaBuf { &explicit as *const _ as *const c_void } else { list_ptr },
        handle_types: if kind == ImportKind::DmaBuf {
            vk::ExternalMemoryHandleTypeFlags::DMA_BUF_EXT
        } else {
            vk::ExternalMemoryHandleTypeFlags::ANDROID_HARDWARE_BUFFER_ANDROID
        },
        ..Default::default()
    };
    let ci = vk::ImageCreateInfo {
        p_next: &ext as *const _ as *const c_void,
        flags,
        image_type: vk::ImageType::TYPE_2D,
        format,
        extent: vk::Extent3D { width: spec.extent.width, height: spec.extent.height, depth: 1 },
        mip_levels: 1,
        array_layers: spec.layers.max(1),
        samples: vk::SampleCountFlags::TYPE_1,
        tiling: if kind == ImportKind::DmaBuf { vk::ImageTiling::DRM_FORMAT_MODIFIER_EXT } else { vk::ImageTiling::OPTIMAL },
        usage: spec.usage,
        sharing_mode: spec.sharing,
        queue_family_index_count: spec.families.len() as u32,
        p_queue_family_indices: if spec.families.is_empty() { std::ptr::null() } else { spec.families.as_ptr() },
        initial_layout: vk::ImageLayout::UNDEFINED,
        ..Default::default()
    };
    let mut at = Attempt { image: vk::Image::null(), memory: vk::DeviceMemory::null() };
    // SAFETY: driver calls with valid structs that outlive them.
    unsafe {
        let r = create(dev.real, &ci, std::ptr::null(), &mut at.image);
        if r != vk::Result::SUCCESS {
            return Err(format!("vkCreateImage {r:?}"));
        }
        let Some(fd) = ahb_fd(ahb) else {
            destroy_attempt(dev, &at);
            return Err("gralloc handle without a dma-buf".into());
        };
        let r = match kind {
            ImportKind::DmaBuf => {
                let Some(fdp) = dev.f.get_memory_fd_properties else { destroy_attempt(dev, &at); return Err("no fd properties".into()) };
                let mut props = vk::MemoryFdPropertiesKHR::default();
                let r = fdp(dev.real, vk::ExternalMemoryHandleTypeFlags::DMA_BUF_EXT, fd, &mut props);
                if r != vk::Result::SUCCESS {
                    destroy_attempt(dev, &at);
                    return Err(format!("vkGetMemoryFdPropertiesKHR {r:?}"));
                }
                let mut need = vk::MemoryRequirements::default();
                reqs_fn(dev.real, at.image, &mut need);
                let size = libc::lseek(fd, 0, libc::SEEK_END);
                if modifier == MOD_QCOM_COMPRESSED && (size <= 0 || (size as u64) < need.size) {
                    destroy_attempt(dev, &at);
                    return Err(format!("gralloc's UBWC buffer is {size} bytes, the driver's UBWC image needs {}", need.size));
                }
                let Some(ty) = lowest_bit_type(dev, props.memory_type_bits & need.memory_type_bits) else {
                    destroy_attempt(dev, &at);
                    return Err("no memory type can import the gralloc dma-buf".into());
                };
                let Some(dup) = bwl_common::fence::dup(fd) else {
                    destroy_attempt(dev, &at);
                    return Err("dup failed".into());
                };
                let import = vk::ImportMemoryFdInfoKHR {
                    handle_type: vk::ExternalMemoryHandleTypeFlags::DMA_BUF_EXT,
                    fd: dup.as_raw_fd(),
                    ..Default::default()
                };
                let dedicated = vk::MemoryDedicatedAllocateInfo {
                    p_next: &import as *const _ as *const c_void,
                    image: at.image,
                    ..Default::default()
                };
                let ai = vk::MemoryAllocateInfo {
                    p_next: &dedicated as *const _ as *const c_void,
                    allocation_size: if size > 0 { size as u64 } else { need.size },
                    memory_type_index: ty,
                    ..Default::default()
                };
                let r = alloc(dev.real, &ai, std::ptr::null(), &mut at.memory);
                if r == vk::Result::SUCCESS {
                    std::mem::forget(dup);
                }
                r
            }
            _ => {
                let Some(props_fn) = dev.f.get_ahb_properties else { destroy_attempt(dev, &at); return Err("no AHB properties".into()) };
                let mut fmt = vk::AndroidHardwareBufferFormatPropertiesANDROID::default();
                let mut props = vk::AndroidHardwareBufferPropertiesANDROID {
                    p_next: &mut fmt as *mut _ as *mut c_void,
                    ..Default::default()
                };
                let r = props_fn(dev.real, ahb.as_ptr() as *const vk::AHardwareBuffer, &mut props);
                if r != vk::Result::SUCCESS || fmt.format == vk::Format::UNDEFINED {
                    destroy_attempt(dev, &at);
                    return Err(format!("vkGetAndroidHardwareBufferPropertiesANDROID {r:?} format {:?}", fmt.format));
                }
                let Some(ty) = lowest_bit_type(dev, props.memory_type_bits) else {
                    destroy_attempt(dev, &at);
                    return Err("no memory type for the AHardwareBuffer".into());
                };
                let dedicated = vk::MemoryDedicatedAllocateInfo { image: at.image, ..Default::default() };
                let import = vk::ImportAndroidHardwareBufferInfoANDROID {
                    p_next: &dedicated as *const _ as *const c_void,
                    buffer: ahb.as_ptr() as *mut vk::AHardwareBuffer,
                    ..Default::default()
                };
                let ai = vk::MemoryAllocateInfo {
                    p_next: &import as *const _ as *const c_void,
                    allocation_size: props.allocation_size,
                    memory_type_index: ty,
                    ..Default::default()
                };
                alloc(dev.real, &ai, std::ptr::null(), &mut at.memory)
            }
        };
        if r != vk::Result::SUCCESS {
            at.memory = vk::DeviceMemory::null();
            destroy_attempt(dev, &at);
            return Err(format!("importing the buffer failed ({r:?})"));
        }
        let r = bind(dev.real, at.image, at.memory, 0);
        if r != vk::Result::SUCCESS {
            destroy_attempt(dev, &at);
            return Err(format!("vkBindImageMemory {r:?}"));
        }
    }
    Ok(at)
}

/// Mesa's drivers for GPUs without QTI gralloc. The makers' own drivers know their gralloc's layouts.
fn mesa_driver(id: vk::DriverId) -> bool {
    matches!(id, vk::DriverId::MESA_PANVK | vk::DriverId::MESA_RADV)
}

fn desc(spec: &ImageSpec, ahb_fmt: u32, req: Req) -> AHardwareBufferDesc {
    let mut usage = ahbc::USAGE_GPU_SAMPLED_IMAGE | ahbc::USAGE_GPU_FRAMEBUFFER;
    if spec.zero_copy {
        usage |= ahbc::USAGE_COMPOSER_OVERLAY;
    }
    match req {
        Req::Ubwc => usage |= USAGE_VENDOR_0,
        Req::Cpu => usage |= USAGE_CPU_READ_RARELY,
        Req::Plain => {}
    }
    AHardwareBufferDesc {
        width: spec.extent.width,
        height: spec.extent.height,
        layers: spec.layers.max(1),
        format: ahb_fmt,
        usage,
        ..Default::default()
    }
}

/// Allocate and import `count` swapchain images. The first buffer of the chosen request is the probe.
///
/// # Safety
/// `dev` must be a live device of ours.
pub unsafe fn build(dev: &Device, spec: &ImageSpec, count: u32) -> Result<Built, String> {
    let mut kind = import_kind(dev);
    if kind == ImportKind::None {
        return Err("the driver can import neither dma-bufs with an explicit layout nor AHardwareBuffers".into());
    }
    let Some((ahb_fmt, bpp)) = ahb_format(spec.format) else {
        return Err(format!("format {:?} has no AHardwareBuffer equivalent", spec.format));
    };
    let cfg = env::get();
    // Only QTI's gralloc handle says how a buffer is laid out. On other GPUs (Mali, Xclipse, PowerVR) a
    // dma-buf import could only take the CPU-linear buffer, so the AHardwareBuffer itself is imported when
    // the driver can (its own gralloc layout, as Android's WSI does). Adreno keeps its path unchanged.
    if kind == ImportKind::DmaBuf && !dev.phys().is_adreno() && cfg.import_path != ImportPath::DmaBuf && import_ahb_possible(dev) {
        let qti = allocate(&desc(spec, ahb_fmt, Req::Plain)).map(|(a, _)| is_qti(&a)).unwrap_or(false);
        if !qti {
            crate::log::once!(info, "swapchain: gralloc is not QTI's: importing AHardwareBuffers instead of dma-bufs");
            kind = ImportKind::Ahb;
        }
    }
    let storage = spec.usage.contains(vk::ImageUsageFlags::STORAGE);
    let mut why: Vec<String> = Vec::new();
    if cfg.force_linear {
        why.push("BANNER_WSI_AHB_LINEAR=1".into());
    }
    if storage {
        why.push("a storage swapchain".into());
    }
    if !cfg.ubwc {
        why.push("BANNER_WAYLAND_UBWC=0".into());
    }
    // A Mesa driver on a phone without QTI gralloc (PanVK on Mali) cannot read the compressed layout the
    // phone's gralloc picks for the display: it draws plain rows into it, the display unpacks them, and the
    // picture is scrambled (Mali-G57 + PanVK). With CPU access asked for, gralloc hands out plain rows.
    let plain_for_display = spec.zero_copy
        && kind == ImportKind::Ahb
        && !dev.phys().is_adreno()
        && mesa_driver(dev.phys().driver_id)
        && !cfg.keep_native_layout;
    if plain_for_display && !cfg.force_linear {
        why.push("zero-copy: this driver cannot read the display's own layout".into());
    }
    let mut order = Vec::new();
    if !cfg.force_linear && !storage {
        let ubwc_ok = cfg.ubwc
            && !plain_for_display
            && match kind {
                ImportKind::DmaBuf => true,
                // VENDOR_0 means UBWC only to QTI gralloc: ask only when a plain buffer reads as QTI's.
                _ => allocate(&desc(spec, ahb_fmt, Req::Plain)).map(|(a, _)| sniff(&a).is_some()).unwrap_or(false),
            };
        if ubwc_ok {
            order.push(Req::Ubwc);
        }
        order.push(Req::Plain);
    }
    if plain_for_display {
        order.insert(0, Req::Cpu);
    } else {
        order.push(Req::Cpu);
    }

    for req in order {
        let Some((ahb, d)) = allocate(&desc(spec, ahb_fmt, req)) else {
            why.push(format!("gralloc refused the {req:?} request"));
            continue;
        };
        let modifier = match (sniff(&ahb), kind, req) {
            (Some(m), _, _) => m,
            (None, ImportKind::DmaBuf, Req::Cpu) => MOD_LINEAR,
            (None, ImportKind::DmaBuf, _) => {
                why.push(format!("gralloc handle layout unknown on the {req:?} request"));
                continue;
            }
            (None, _, _) => u64::MAX,
        };
        if req == Req::Ubwc && modifier != MOD_QCOM_COMPRESSED {
            why.push("gralloc answered the UBWC request with a linear buffer".into());
        }
        let mut format = spec.format;
        // SAFETY: forwarded device.
        let first = match unsafe { make_image(dev, spec, kind, &ahb, d.stride, bpp, modifier, format) } {
            Ok(a) => Ok(a),
            Err(e) if kind == ImportKind::Ahb && unorm_of(spec.format).is_some() => {
                format = unorm_of(spec.format).unwrap_or(spec.format);
                // SAFETY: as above.
                unsafe { make_image(dev, spec, kind, &ahb, d.stride, bpp, modifier, format) }.map_err(|e2| format!("{e}; as UNORM: {e2}"))
            }
            Err(e) => Err(e),
        };
        let first = match first {
            Ok(a) => a,
            Err(e) => {
                warning!("swapchain: {req:?} gralloc buffer refused: {e}");
                why.push(format!("{req:?}: {e}"));
                continue;
            }
        };
        let mut images = vec![SwImage { image: first.image, memory: first.memory, ahb }];
        let mut failed = None;
        for _ in 1..count {
            let Some((a, d2)) = allocate(&desc(spec, ahb_fmt, req)) else {
                failed = Some("gralloc refused a later buffer".to_string());
                break;
            };
            if d2.stride != d.stride || (kind == ImportKind::DmaBuf && sniff(&a).unwrap_or(MOD_LINEAR) != modifier) {
                failed = Some(format!("gralloc changed its layout between buffers (stride {} -> {})", d.stride, d2.stride));
                break;
            }
            // SAFETY: as above.
            match unsafe { make_image(dev, spec, kind, &a, d2.stride, bpp, modifier, format) } {
                Ok(at) => images.push(SwImage { image: at.image, memory: at.memory, ahb: a }),
                Err(e) => {
                    failed = Some(e);
                    break;
                }
            }
        }
        if let Some(e) = failed {
            // SAFETY: our own images.
            unsafe { destroy_images(dev, images) };
            return Err(e);
        }
        if format != spec.format {
            info!("swapchain: images created as {format:?} (mutable) for the {:?} swapchain", spec.format);
        }
        return Ok(Built {
            images,
            kind,
            req,
            modifier: if modifier == u64::MAX { None } else { Some(modifier) },
            stride: d.stride,
            usage: d.usage,
            ahb_format: ahb_fmt,
            why: why.join("; "),
        });
    }
    Err(format!("no gralloc buffer the driver takes ({})", why.join("; ")))
}

/// # Safety
/// The images must be ours and idle.
pub unsafe fn destroy_images(dev: &Device, images: Vec<SwImage>) {
    for i in images {
        // SAFETY: forwarded.
        unsafe { destroy_attempt(dev, &Attempt { image: i.image, memory: i.memory }) };
    }
}

/// A sync_file for the buffer's current implicit fences (a signalled stub when there are none).
pub fn dma_buf_sync_file(a: &Ahb) -> Option<OwnedFd> {
    #[repr(C)]
    struct ExportSyncFile {
        flags: u32,
        fd: i32,
    }
    const DMA_BUF_IOCTL_EXPORT_SYNC_FILE: libc::c_ulong = 0xC008_6202;
    let fd = ahb_fd(a)?;
    let mut e = ExportSyncFile { flags: 1, fd: -1 };
    // SAFETY: valid dma-buf fd and argument struct.
    let r = unsafe { libc::ioctl(fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE as _, &mut e as *mut ExportSyncFile) };
    if r == 0 && e.fd >= 0 {
        // SAFETY: the kernel returned a new fd.
        Some(unsafe { std::os::fd::FromRawFd::from_raw_fd(e.fd) })
    } else {
        None
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn qti_sniff() {
        let magic = QTI_MAGIC as i32;
        assert_eq!(sniff_ints(1, &[7, magic, QTI_FLAG_UBWC as i32, 0]), Some(MOD_QCOM_COMPRESSED));
        assert_eq!(sniff_ints(1, &[7, magic, 0, 0]), Some(MOD_LINEAR));
        assert_eq!(sniff_ints(1, &[7, magic, QTI_FLAG_UBWC_PI as i32]), None);
        assert_eq!(sniff_ints(1, &[7, 0x1234, 0]), None);
        assert_eq!(sniff_ints(2, &[7, 8]), None);
    }

    #[test]
    fn mesa_drivers_get_plain_rows_for_the_display() {
        assert!(mesa_driver(vk::DriverId::MESA_PANVK) && mesa_driver(vk::DriverId::MESA_RADV));
        for id in [vk::DriverId::ARM_PROPRIETARY, vk::DriverId::SAMSUNG_PROPRIETARY, vk::DriverId::IMAGINATION_PROPRIETARY,
                   vk::DriverId::QUALCOMM_PROPRIETARY, vk::DriverId::MESA_TURNIP] {
            assert!(!mesa_driver(id), "{id:?}");
        }
    }

    #[test]
    fn format_map() {
        assert_eq!(ahb_format(vk::Format::B8G8R8A8_SRGB), Some((5, 4)));
        assert_eq!(ahb_format(vk::Format::A2B10G10R10_UNORM_PACK32), Some((0x2b, 4)));
        assert_eq!(ahb_format(vk::Format::R16G16B16A16_SFLOAT), Some((0x16, 8)));
        assert_eq!(ahb_format(vk::Format::R5G6B5_UNORM_PACK16), None);
    }
}
