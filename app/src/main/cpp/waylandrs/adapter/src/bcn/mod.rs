//! BCn emulation for GPUs without (some) BC texture formats: Arm Mali (blob and PanVK), Samsung Xclipse,
//! PowerVR, old Qualcomm blobs. Behaviour of the Classic adapter (Pipetto-crypto wrapper_bcdec.c,
//! wrapper_physical_device.c 289-306 and 541-742, wrapper_device.c 515-584 and 932-1053; map section 3.4):
//!
//! - WRAPPER_EMULATE_BCN: 0 off, 1 advertise only, 2 CPU-decode every BC format, 3 (default) auto.
//!   Auto: Qualcomm blob >= 512.530 -> 0 when it has textureCompressionBC else 1; Turnip -> 0; Samsung's
//!   driver keeps BC1-BC3 native and emulates BC4-BC7; any other driver emulates the BC formats it cannot
//!   sample (Classic emulated all of them, even ones the driver has). WRAPPER_EMULATE_BCN=2 forces the
//!   decode path on every driver, Adreno included (device test of the decode on an Adreno phone).
//! - Advertised formats report SAMPLED | BLIT_SRC | FILTER_LINEAR | TRANSFER_DST | TRANSFER_SRC in
//!   optimal tiling through vkGetPhysicalDeviceFormatProperties AND ...FormatProperties2 / VkFormatProperties3
//!   (Classic patched only the first; DXVK reads the second). Image format queries answer for the
//!   replacement format (Classic made numbers up; it still does that here in advertise-only mode).
//! - An emulated BC image or view is created with the replacement format (RGBA8 UNORM/SRGB, R8, RG8,
//!   RGBA16F). vkCmdCopyBufferToImage / vkCmdCopyBufferToImage2(KHR) into such an image reads the source
//!   blocks on the CPU at record time, decodes them (multithreaded, optional file cache, WRAPPER_MARK_BCN
//!   colours) into a host-visible staging buffer and records a copy from that instead. Classic handled only
//!   the v1 command; DXVK 2.x and vkd3d-proton record the v2 one.
//! - Staging memory is suballocated from per-command-buffer chunks and recycled when the command buffer is
//!   begun again, reset or freed, or its pool is reset or destroyed: the GPU is done with it then by
//!   Vulkan's rules. Classic made one buffer + allocation per region and freed them in vkWaitForFences of
//!   the fence the command buffer was submitted with (none = leaked; DXVK 2.x waits on timeline semaphores).
//! - Nothing of this runs on a device that emulates no format: no hook is handed out, no object tracked.
//!
//! The decoders are a Rust port of bcdec (iOrange, MIT; decode.rs).

pub mod decode;
pub mod region;
mod tables;

use crate::device::{device, Device};
use crate::instance::{physdev, PhysicalDevice};
use crate::log::{info, once, warning};
use crate::util;
use crate::wlog::{self, wlog};
use ash::vk;
use region::Kind;
use std::collections::HashMap;
use std::ffi::c_void;
use std::sync::Mutex;

// ---- Modes and per-format masks ----------------------------------------------------------------------

/// Classic wrapper_physical_device.c 289-306.
pub fn resolve_mode(env: Option<i64>, driver_id: vk::DriverId, driver_version: u32, base_bc: bool) -> i64 {
    let mut m = env.unwrap_or(3);
    if m >= 3 {
        if driver_id == vk::DriverId::QUALCOMM_PROPRIETARY && driver_version >= vk::make_api_version(0, 512, 530, 0) {
            m = if base_bc { 0 } else { 1 };
        } else if driver_id == vk::DriverId::MESA_TURNIP {
            m = 0;
        }
    }
    m
}

fn bc1_to_bc3_bits() -> u32 {
    (1 << (region::LAST_BC3 - region::FIRST + 1)) - 1
}

/// (advertised, emulated) format bit masks for a mode, given the formats the driver samples natively.
pub fn masks(mode: i64, driver_id: vk::DriverId, native: u32) -> (u32, u32) {
    let all = region::all_bits();
    match mode {
        m if m <= 0 => (0, 0),
        1 => (all & !native, 0),
        2 => (all, all),
        3 if driver_id == vk::DriverId::SAMSUNG_PROPRIETARY => {
            let e = all & !bc1_to_bc3_bits();
            (e, e)
        }
        3 => {
            let e = all & !native;
            (e, e)
        }
        _ => (all, all),
    }
}

pub fn mask_has(mask: u32, f: vk::Format) -> bool {
    region::bit(f).map(|b| mask & b != 0).unwrap_or(false)
}

/// Format features an advertised BC format reports in optimal tiling.
pub const FEATURES: vk::FormatFeatureFlags = vk::FormatFeatureFlags::from_raw(
    vk::FormatFeatureFlags::SAMPLED_IMAGE.as_raw()
        | vk::FormatFeatureFlags::BLIT_SRC.as_raw()
        | vk::FormatFeatureFlags::SAMPLED_IMAGE_FILTER_LINEAR.as_raw()
        | vk::FormatFeatureFlags::TRANSFER_DST.as_raw()
        | vk::FormatFeatureFlags::TRANSFER_SRC.as_raw(),
);

pub fn fake_format_properties(p: &mut vk::FormatProperties) {
    p.optimal_tiling_features = FEATURES;
    p.linear_tiling_features = vk::FormatFeatureFlags::empty();
    p.buffer_features = vk::FormatFeatureFlags::empty();
}

/// The output chain of vkGetPhysicalDeviceFormatProperties2 for an advertised BC format.
///
/// # Safety
/// `next` must be a valid output chain.
pub unsafe fn fake_format_chain(next: *mut c_void) {
    // SAFETY: forwarded.
    unsafe {
        for s in util::chain_iter_mut(next) {
            match (*s).s_type {
                vk::StructureType::FORMAT_PROPERTIES_3 => {
                    let p = &mut *(s as *mut vk::FormatProperties3);
                    p.optimal_tiling_features = vk::FormatFeatureFlags2::from_raw(FEATURES.as_raw() as u64);
                    p.linear_tiling_features = vk::FormatFeatureFlags2::empty();
                    p.buffer_features = vk::FormatFeatureFlags2::empty();
                }
                vk::StructureType::DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT => {
                    (*(s as *mut vk::DrmFormatModifierPropertiesListEXT)).drm_format_modifier_count = 0;
                }
                vk::StructureType::DRM_FORMAT_MODIFIER_PROPERTIES_LIST_2_EXT => {
                    (*(s as *mut vk::DrmFormatModifierPropertiesList2EXT)).drm_format_modifier_count = 0;
                }
                _ => {}
            }
        }
    }
}

fn floor_log2(v: u32) -> u32 {
    31 - v.max(1).leading_zeros()
}

/// Classic's made-up image format properties (advertise-only mode), with its type tests fixed (it tested
/// `type & VK_IMAGE_TYPE_1D`, which is 0) and maxMipLevels = floor(log2(max)) + 1 (Classic left the + 1 out).
pub fn synth_image_format_properties(
    l: &vk::PhysicalDeviceLimits,
    ty: vk::ImageType,
    tiling: vk::ImageTiling,
    flags: vk::ImageCreateFlags,
) -> vk::ImageFormatProperties {
    let ext = match ty {
        vk::ImageType::TYPE_1D => vk::Extent3D { width: l.max_image_dimension1_d, height: 1, depth: 1 },
        vk::ImageType::TYPE_3D => vk::Extent3D {
            width: l.max_image_dimension3_d,
            height: l.max_image_dimension3_d,
            depth: l.max_image_dimension3_d,
        },
        _ if flags.contains(vk::ImageCreateFlags::CUBE_COMPATIBLE) => {
            vk::Extent3D { width: l.max_image_dimension_cube, height: l.max_image_dimension_cube, depth: 1 }
        }
        _ => vk::Extent3D { width: l.max_image_dimension2_d, height: l.max_image_dimension2_d, depth: 1 },
    };
    let single = tiling == vk::ImageTiling::LINEAR
        || tiling == vk::ImageTiling::DRM_FORMAT_MODIFIER_EXT
        || flags.contains(vk::ImageCreateFlags::SUBSAMPLED_EXT);
    vk::ImageFormatProperties {
        max_extent: ext,
        max_mip_levels: if single { 1 } else { floor_log2(ext.width.max(ext.height)) + 1 },
        max_array_layers: if tiling == vk::ImageTiling::LINEAR || ty == vk::ImageType::TYPE_3D { 1 } else { l.max_image_array_layers },
        sample_counts: vk::SampleCountFlags::TYPE_1,
        max_resource_size: 562_949_953_421_312,
    }
}

/// Create flags that only mean something for a compressed / mutable image.
fn strip_flags(f: vk::ImageCreateFlags) -> vk::ImageCreateFlags {
    f & !(vk::ImageCreateFlags::MUTABLE_FORMAT
        | vk::ImageCreateFlags::BLOCK_TEXEL_VIEW_COMPATIBLE
        | vk::ImageCreateFlags::EXTENDED_USAGE)
}

// ---- Physical-device queries -------------------------------------------------------------------------

pub unsafe extern "system" fn get_format_properties(pd: vk::PhysicalDevice, f: vk::Format, out: *mut vk::FormatProperties) {
    // SAFETY: pd is ours, out valid.
    unsafe {
        let Some(p) = physdev(pd) else { return };
        let Some(o) = out.as_mut() else { return };
        if mask_has(p.bcn_advertise, f) {
            fake_format_properties(o);
            return;
        }
        if let Some(g) = p.instance().f.get_format_properties {
            g(p.real, f, out);
        }
    }
}

pub unsafe extern "system" fn get_format_properties2(pd: vk::PhysicalDevice, f: vk::Format, out: *mut vk::FormatProperties2) {
    // SAFETY: pd is ours, out a valid output chain.
    unsafe {
        let Some(p) = physdev(pd) else { return };
        let Some(o) = out.as_mut() else { return };
        let inst = p.instance();
        match inst.f.get_format_properties2 {
            Some(g) => g(p.real, f, out),
            None => {
                if let Some(g) = inst.f.get_format_properties {
                    g(p.real, f, &mut o.format_properties);
                }
            }
        }
        if mask_has(p.bcn_advertise, f) {
            fake_format_properties(&mut o.format_properties);
            fake_format_chain(o.p_next);
        }
    }
}

pub unsafe extern "system" fn get_image_format_properties(
    pd: vk::PhysicalDevice,
    f: vk::Format,
    ty: vk::ImageType,
    tiling: vk::ImageTiling,
    usage: vk::ImageUsageFlags,
    flags: vk::ImageCreateFlags,
    out: *mut vk::ImageFormatProperties,
) -> vk::Result {
    // SAFETY: pd is ours, out valid.
    unsafe {
        let Some(p) = physdev(pd) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let Some(g) = p.instance().f.get_image_format_properties else { return vk::Result::ERROR_FORMAT_NOT_SUPPORTED };
        if mask_has(p.bcn_emulate, f) {
            let Some(df) = region::decoded_format(f) else { return vk::Result::ERROR_FORMAT_NOT_SUPPORTED };
            let r = g(p.real, df, ty, tiling, usage, strip_flags(flags), out);
            if r == vk::Result::SUCCESS {
                if let Some(o) = out.as_mut() {
                    o.sample_counts = vk::SampleCountFlags::TYPE_1;
                }
            }
            return r;
        }
        if mask_has(p.bcn_advertise, f) {
            if let Some(o) = out.as_mut() {
                *o = synth_image_format_properties(&p.limits, ty, tiling, flags);
            }
            return vk::Result::SUCCESS;
        }
        g(p.real, f, ty, tiling, usage, flags, out)
    }
}

pub unsafe extern "system" fn get_image_format_properties2(
    pd: vk::PhysicalDevice,
    info: *const vk::PhysicalDeviceImageFormatInfo2,
    out: *mut vk::ImageFormatProperties2,
) -> vk::Result {
    // SAFETY: pd is ours; info/out valid chains.
    unsafe {
        let Some(p) = physdev(pd) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let Some(g) = p.instance().f.get_image_format_properties2 else { return vk::Result::ERROR_FORMAT_NOT_SUPPORTED };
        let (Some(i), Some(o)) = (info.as_ref(), out.as_mut()) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        if mask_has(p.bcn_emulate, i.format) {
            let Some(df) = region::decoded_format(i.format) else { return vk::Result::ERROR_FORMAT_NOT_SUPPORTED };
            let rebuilt = crate::chain::rebuild(i.p_next, |s| s == vk::StructureType::IMAGE_FORMAT_LIST_CREATE_INFO);
            let mut q = *i;
            q.format = df;
            q.flags = strip_flags(i.flags);
            q.p_next = rebuilt.head();
            let r = g(p.real, &q, out);
            drop(rebuilt);
            if r == vk::Result::SUCCESS {
                o.image_format_properties.sample_counts = vk::SampleCountFlags::TYPE_1;
            }
            return r;
        }
        if mask_has(p.bcn_advertise, i.format) {
            o.image_format_properties = synth_image_format_properties(&p.limits, i.ty, i.tiling, i.flags);
            return vk::Result::SUCCESS;
        }
        g(p.real, info, out)
    }
}

/// Which BC formats the driver samples itself (textureCompressionBC and SAMPLED_IMAGE in optimal tiling).
///
/// # Safety
/// `real` must be a valid driver physical device of `fp`'s instance.
pub unsafe fn native_formats(fp: Option<vk::PFN_vkGetPhysicalDeviceFormatProperties>, real: vk::PhysicalDevice, base_bc: bool) -> u32 {
    let Some(fp) = fp.filter(|_| base_bc) else { return 0 };
    let mut m = 0;
    for f in region::formats() {
        let mut props = vk::FormatProperties::default();
        // SAFETY: valid physical device and struct.
        unsafe { fp(real, f, &mut props) };
        if props.optimal_tiling_features.contains(vk::FormatFeatureFlags::SAMPLED_IMAGE) {
            m |= region::bit(f).unwrap_or(0);
        }
    }
    m
}

// ---- Device state ------------------------------------------------------------------------------------

struct ImgRec {
    format: vk::Format,
    array_layers: u32,
}

struct BufRec {
    size: u64,
    memory: vk::DeviceMemory,
    offset: u64,
}

struct MapRec {
    ptr: usize,
    offset: u64,
    size: u64,
}

struct Chunk {
    buffer: vk::Buffer,
    memory: vk::DeviceMemory,
    ptr: usize,
    size: u64,
    coherent: bool,
}

// SAFETY: plain handles and a mapping address owned by this adapter.
unsafe impl Send for Chunk {}

const CHUNK_MIN: u64 = 4 << 20;
const POOL_KEEP: u64 = 64 << 20;
const ALIGN: u64 = 16;

pub struct DevBcn {
    pub emulate: u32,
    images: Mutex<HashMap<u64, ImgRec>>,
    buffers: Mutex<HashMap<u64, BufRec>>,
    maps: Mutex<HashMap<u64, MapRec>>,
    pool: Mutex<Vec<Chunk>>,
    atom: u64,
    cores: usize,
}

impl DevBcn {
    pub fn new(p: &PhysicalDevice) -> DevBcn {
        let cfg = crate::env::get();
        if cfg.use_bcn_cache {
            wlog::make_dir(&cfg.bcn_cache_path);
        }
        // Classic: sysconf(_SC_NPROCESSORS_CONF).
        // SAFETY: plain sysconf.
        let cores = unsafe { libc::sysconf(libc::_SC_NPROCESSORS_CONF) }.max(1) as usize;
        DevBcn {
            emulate: p.bcn_emulate,
            images: Mutex::new(HashMap::new()),
            buffers: Mutex::new(HashMap::new()),
            maps: Mutex::new(HashMap::new()),
            pool: Mutex::new(Vec::new()),
            atom: p.limits.non_coherent_atom_size.max(1),
            cores,
        }
    }
}

struct CbRec {
    dev: usize,
    pool: u64,
    chunks: Vec<Chunk>,
    used: u64,
}

/// Command buffers of BCn devices (driver handles; the app holds those) -> owner and staging chunks.
static CBS: Mutex<Option<HashMap<u64, CbRec>>> = Mutex::new(None);

fn raw<H: vk::Handle>(h: H) -> u64 {
    h.as_raw()
}

unsafe fn destroy_chunk(dev: &Device, c: Chunk) {
    // SAFETY: our own objects, idle.
    unsafe {
        if let Some(f) = dev.f.unmap_memory {
            f(dev.real, c.memory);
        }
        if let Some(f) = dev.f.destroy_buffer {
            f(dev.real, c.buffer, std::ptr::null());
        }
        if let Some(f) = dev.f.free_memory {
            f(dev.real, c.memory, std::ptr::null());
        }
    }
}

/// Give a command buffer's chunks back to its device's pool (trimmed to POOL_KEEP bytes).
unsafe fn recycle(dev: &Device, chunks: Vec<Chunk>) {
    let Some(b) = dev.bcn.as_ref() else { return };
    if chunks.is_empty() {
        return;
    }
    let mut extra = Vec::new();
    if let Ok(mut pool) = b.pool.lock() {
        pool.extend(chunks);
        pool.sort_by_key(|c| std::cmp::Reverse(c.size));
        let mut total = 0;
        let mut keep = Vec::new();
        for c in pool.drain(..) {
            if total + c.size <= POOL_KEEP || keep.is_empty() {
                total += c.size;
                keep.push(c);
            } else {
                extra.push(c);
            }
        }
        *pool = keep;
    }
    for c in extra {
        // SAFETY: idle chunk of ours.
        unsafe { destroy_chunk(dev, c) };
    }
}

fn take_cb(cb: u64) -> Option<(usize, Vec<Chunk>)> {
    let mut g = CBS.lock().ok()?;
    let r = g.as_mut()?.get_mut(&cb)?;
    r.used = 0;
    Some((r.dev, std::mem::take(&mut r.chunks)))
}

/// The device a tracked command buffer belongs to.
fn cb_device<'a>(cb: u64) -> Option<&'a Device> {
    let d = CBS.lock().ok()?.as_ref()?.get(&cb)?.dev;
    // SAFETY: a tracked command buffer never outlives its device (Vulkan rules; destroy_device sweeps).
    Some(unsafe { &*(d as *const Device) })
}

fn pick_staging_type(dev: &Device, bits: u32) -> Option<(u32, bool)> {
    let m = &dev.phys().mem;
    let n = m.memory_type_count.min(32);
    let hv = vk::MemoryPropertyFlags::HOST_VISIBLE;
    let hc = vk::MemoryPropertyFlags::HOST_COHERENT;
    let cached = vk::MemoryPropertyFlags::HOST_CACHED;
    let find = |want: vk::MemoryPropertyFlags| (0..n).find(|i| bits & (1 << i) != 0 && m.memory_types[*i as usize].property_flags.contains(want));
    find(hv | hc | cached).map(|t| (t, true)).or_else(|| find(hv | hc).map(|t| (t, true))).or_else(|| find(hv).map(|t| (t, false)))
}

unsafe fn new_chunk(dev: &Device, size: u64) -> Option<Chunk> {
    let (cb, gr, al, bind, map) = (
        dev.f.create_buffer?,
        dev.f.get_buffer_memory_requirements?,
        dev.f.allocate_memory?,
        dev.f.bind_buffer_memory?,
        dev.f.map_memory?,
    );
    // SAFETY: driver calls with valid structs.
    unsafe {
        let ci = vk::BufferCreateInfo {
            size,
            usage: vk::BufferUsageFlags::TRANSFER_SRC,
            sharing_mode: vk::SharingMode::EXCLUSIVE,
            ..Default::default()
        };
        let mut buffer = vk::Buffer::null();
        if cb(dev.real, &ci, std::ptr::null(), &mut buffer) != vk::Result::SUCCESS {
            return None;
        }
        let mut req = vk::MemoryRequirements::default();
        gr(dev.real, buffer, &mut req);
        let fail = |m: vk::DeviceMemory| {
            if let Some(f) = dev.f.destroy_buffer {
                f(dev.real, buffer, std::ptr::null());
            }
            if m != vk::DeviceMemory::null() {
                if let Some(f) = dev.f.free_memory {
                    f(dev.real, m, std::ptr::null());
                }
            }
        };
        let Some((ty, coherent)) = pick_staging_type(dev, req.memory_type_bits) else {
            fail(vk::DeviceMemory::null());
            return None;
        };
        let ai = vk::MemoryAllocateInfo { allocation_size: req.size, memory_type_index: ty, ..Default::default() };
        let mut memory = vk::DeviceMemory::null();
        if al(dev.real, &ai, std::ptr::null(), &mut memory) != vk::Result::SUCCESS {
            fail(vk::DeviceMemory::null());
            return None;
        }
        if bind(dev.real, buffer, memory, 0) != vk::Result::SUCCESS {
            fail(memory);
            return None;
        }
        let mut ptr = std::ptr::null_mut();
        if map(dev.real, memory, 0, vk::WHOLE_SIZE, vk::MemoryMapFlags::empty(), &mut ptr) != vk::Result::SUCCESS || ptr.is_null() {
            fail(memory);
            return None;
        }
        Some(Chunk { buffer, memory, ptr: ptr as usize, size, coherent })
    }
}

/// `bytes` of staging space recorded against `cb`: (buffer, offset, cpu pointer, memory, coherent).
unsafe fn stage(dev: &Device, cb: u64, bytes: u64) -> Option<(vk::Buffer, u64, *mut u8, vk::DeviceMemory, bool)> {
    let b = dev.bcn.as_ref()?;
    {
        let mut g = CBS.lock().ok()?;
        let r = g.as_mut()?.get_mut(&cb)?;
        if let Some(c) = r.chunks.last() {
            let off = r.used.div_ceil(ALIGN) * ALIGN;
            if off + bytes <= c.size {
                r.used = off + bytes;
                return Some((c.buffer, off, (c.ptr + off as usize) as *mut u8, c.memory, c.coherent));
            }
        }
    }
    let reused = b.pool.lock().ok().and_then(|mut p| p.iter().position(|c| c.size >= bytes).map(|i| p.swap_remove(i)));
    // SAFETY: forwarded device.
    let c = match reused {
        Some(c) => c,
        None => unsafe { new_chunk(dev, bytes.max(CHUNK_MIN).div_ceil(1 << 20) << 20) }?,
    };
    let out = (c.buffer, 0, c.ptr as *mut u8, c.memory, c.coherent);
    let mut g = CBS.lock().ok()?;
    let r = g.as_mut()?.get_mut(&cb)?;
    r.chunks.push(c);
    r.used = bytes;
    Some(out)
}

/// Free everything BCn holds for a device (called before the driver's vkDestroyDevice).
///
/// # Safety
/// The device is being destroyed; nothing of it is in use.
pub unsafe fn device_destroyed(dev: &Device) {
    let me = dev as *const Device as usize;
    let mut left = Vec::new();
    if let Ok(mut g) = CBS.lock() {
        if let Some(m) = g.as_mut() {
            m.retain(|_, r| {
                if r.dev == me {
                    left.append(&mut r.chunks);
                    false
                } else {
                    true
                }
            });
        }
    }
    if let Some(b) = dev.bcn.as_ref() {
        if let Ok(mut p) = b.pool.lock() {
            left.append(&mut p);
        }
    }
    for c in left {
        // SAFETY: idle chunks of this device.
        unsafe { destroy_chunk(dev, c) };
    }
}

// ---- Image / view / buffer / memory hooks ------------------------------------------------------------

/// The app's create info rewritten for an emulated format: replacement format, compressed-only flags off,
/// MUTABLE kept only when the app's view formats still map to two or more replacement formats (DXVK's
/// typeless BC textures: UNORM + SRGB), with our own format list. Keep the returned value alive for the
/// driver call.
struct ImageCi {
    ci: vk::ImageCreateInfo<'static>,
    _rebuilt: crate::chain::Rebuilt,
    _list: Box<vk::ImageFormatListCreateInfo<'static>>,
    _formats: Vec<vk::Format>,
}

unsafe fn rewrite_image_ci(b: &DevBcn, ci: &vk::ImageCreateInfo) -> Option<ImageCi> {
    if !mask_has(b.emulate, ci.format) {
        return None;
    }
    let df = region::decoded_format(ci.format)?;
    // SAFETY: valid app chain.
    unsafe {
        let mut formats = vec![df];
        let mut mutable = false;
        if ci.flags.contains(vk::ImageCreateFlags::MUTABLE_FORMAT) {
            match util::find::<vk::ImageFormatListCreateInfo>(ci.p_next).filter(|l| l.view_format_count > 0 && !l.p_view_formats.is_null()) {
                Some(l) => {
                    for f in std::slice::from_raw_parts(l.p_view_formats, l.view_format_count as usize) {
                        let m = if mask_has(b.emulate, *f) { region::decoded_format(*f) } else { None };
                        if let Some(m) = m {
                            if !formats.contains(&m) {
                                formats.push(m);
                            }
                        }
                    }
                    mutable = formats.len() > 1;
                }
                None => mutable = true,
            }
        }
        let rebuilt = crate::chain::rebuild(ci.p_next, |s| s == vk::StructureType::IMAGE_FORMAT_LIST_CREATE_INFO);
        let mut list = Box::new(vk::ImageFormatListCreateInfo::default());
        list.view_format_count = formats.len() as u32;
        list.p_view_formats = formats.as_ptr();
        list.p_next = rebuilt.head();
        let mut c: vk::ImageCreateInfo<'static> = std::mem::transmute(*ci);
        c.format = df;
        c.flags = strip_flags(ci.flags);
        if mutable {
            c.flags |= vk::ImageCreateFlags::MUTABLE_FORMAT;
            c.p_next = if formats.len() > 1 { &*list as *const _ as *const c_void } else { rebuilt.head() };
        } else {
            c.p_next = rebuilt.head();
        }
        Some(ImageCi { ci: c, _rebuilt: rebuilt, _list: list, _formats: formats })
    }
}

pub unsafe extern "system" fn create_image(
    h: vk::Device,
    ci: *const vk::ImageCreateInfo,
    alloc: *const vk::AllocationCallbacks,
    out: *mut vk::Image,
) -> vk::Result {
    // SAFETY: h is ours; app pointers.
    unsafe {
        let Some(dev) = device(h) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let Some(create) = dev.f.create_image else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let (Some(b), Some(c)) = (dev.bcn.as_ref(), ci.as_ref()) else { return create(dev.real, ci, alloc, out) };
        let Some(rw) = rewrite_image_ci(b, c) else { return create(dev.real, ci, alloc, out) };
        let r = create(dev.real, &rw.ci, alloc, out);
        drop(rw);
        if r == vk::Result::SUCCESS {
            once!(info, "bcn: first emulated BC image ({:?} -> {:?}, {}x{}, {} mips, {} layers)",
                c.format, region::decoded_format(c.format).unwrap_or_default(), c.extent.width, c.extent.height, c.mip_levels, c.array_layers);
            if let Ok(mut m) = b.images.lock() {
                m.insert(raw(*out), ImgRec { format: c.format, array_layers: c.array_layers });
            }
        } else {
            warning!("bcn: creating the {:?} image as {:?} failed ({r:?})", c.format, region::decoded_format(c.format).unwrap_or_default());
        }
        r
    }
}

pub unsafe extern "system" fn destroy_image(h: vk::Device, img: vk::Image, alloc: *const vk::AllocationCallbacks) {
    // SAFETY: h is ours.
    unsafe {
        let Some(dev) = device(h) else { return };
        if let Some(b) = dev.bcn.as_ref() {
            if let Ok(mut m) = b.images.lock() {
                m.remove(&raw(img));
            }
        }
        if let Some(f) = dev.f.destroy_image {
            f(dev.real, img, alloc);
        }
    }
}

pub unsafe extern "system" fn create_image_view(
    h: vk::Device,
    ci: *const vk::ImageViewCreateInfo,
    alloc: *const vk::AllocationCallbacks,
    out: *mut vk::ImageView,
) -> vk::Result {
    // SAFETY: h is ours; app pointers.
    unsafe {
        let Some(dev) = device(h) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let Some(f) = dev.f.create_image_view else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let (Some(b), Some(c)) = (dev.bcn.as_ref(), ci.as_ref()) else { return f(dev.real, ci, alloc, out) };
        if mask_has(b.emulate, c.format) {
            let mut v = *c;
            v.format = region::decoded_format(c.format).unwrap_or(c.format);
            return f(dev.real, &v, alloc, out);
        }
        if b.images.lock().map(|m| m.contains_key(&raw(c.image))).unwrap_or(false) {
            once!(warning, "bcn: a {:?} view of an emulated BC image (block-size view): not supported, passed as is", c.format);
        }
        f(dev.real, ci, alloc, out)
    }
}

pub unsafe extern "system" fn get_device_image_memory_requirements(
    h: vk::Device,
    info: *const vk::DeviceImageMemoryRequirements,
    out: *mut vk::MemoryRequirements2,
) {
    // SAFETY: h is ours; app pointers.
    unsafe {
        let Some(dev) = device(h) else { return };
        let Some(f) = dev.f.get_device_image_memory_requirements else { return };
        if let (Some(b), Some(i)) = (dev.bcn.as_ref(), info.as_ref()) {
            if let Some(rw) = i.p_create_info.as_ref().and_then(|c| rewrite_image_ci(b, c)) {
                let mut q = *i;
                q.p_create_info = &rw.ci;
                f(dev.real, &q, out);
                return;
            }
        }
        f(dev.real, info, out)
    }
}

pub unsafe extern "system" fn get_device_image_sparse_memory_requirements(
    h: vk::Device,
    info: *const vk::DeviceImageMemoryRequirements,
    count: *mut u32,
    out: *mut vk::SparseImageMemoryRequirements2,
) {
    // SAFETY: h is ours; app pointers.
    unsafe {
        let Some(dev) = device(h) else { return };
        let Some(f) = dev.f.get_device_image_sparse_memory_requirements else { return };
        if let (Some(b), Some(i)) = (dev.bcn.as_ref(), info.as_ref()) {
            if let Some(rw) = i.p_create_info.as_ref().and_then(|c| rewrite_image_ci(b, c)) {
                let mut q = *i;
                q.p_create_info = &rw.ci;
                f(dev.real, &q, count, out);
                return;
            }
        }
        f(dev.real, info, count, out)
    }
}

pub unsafe extern "system" fn create_buffer(
    h: vk::Device,
    ci: *const vk::BufferCreateInfo,
    alloc: *const vk::AllocationCallbacks,
    out: *mut vk::Buffer,
) -> vk::Result {
    // SAFETY: h is ours; app pointers.
    unsafe {
        let Some(dev) = device(h) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let Some(f) = dev.f.create_buffer else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let r = f(dev.real, ci, alloc, out);
        if r == vk::Result::SUCCESS {
            if let (Some(b), Some(c)) = (dev.bcn.as_ref(), ci.as_ref()) {
                if let Ok(mut m) = b.buffers.lock() {
                    m.insert(raw(*out), BufRec { size: c.size, memory: vk::DeviceMemory::null(), offset: 0 });
                }
            }
        }
        r
    }
}

pub unsafe extern "system" fn destroy_buffer(h: vk::Device, buf: vk::Buffer, alloc: *const vk::AllocationCallbacks) {
    // SAFETY: h is ours.
    unsafe {
        let Some(dev) = device(h) else { return };
        if let Some(b) = dev.bcn.as_ref() {
            if let Ok(mut m) = b.buffers.lock() {
                m.remove(&raw(buf));
            }
        }
        if let Some(f) = dev.f.destroy_buffer {
            f(dev.real, buf, alloc);
        }
    }
}

fn note_bind(dev: &Device, buf: vk::Buffer, mem: vk::DeviceMemory, off: u64) {
    if let Some(b) = dev.bcn.as_ref() {
        if let Ok(mut m) = b.buffers.lock() {
            if let Some(r) = m.get_mut(&raw(buf)) {
                r.memory = mem;
                r.offset = off;
            }
        }
    }
}

pub unsafe extern "system" fn bind_buffer_memory(h: vk::Device, buf: vk::Buffer, mem: vk::DeviceMemory, off: u64) -> vk::Result {
    // SAFETY: h is ours.
    unsafe {
        let Some(dev) = device(h) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let Some(f) = dev.f.bind_buffer_memory else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let r = f(dev.real, buf, mem, off);
        if r == vk::Result::SUCCESS {
            note_bind(dev, buf, mem, off);
        }
        r
    }
}

pub unsafe extern "system" fn bind_buffer_memory2(h: vk::Device, n: u32, infos: *const vk::BindBufferMemoryInfo) -> vk::Result {
    // SAFETY: h is ours; app array of n.
    unsafe {
        let Some(dev) = device(h) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let Some(f) = dev.f.bind_buffer_memory2 else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let r = f(dev.real, n, infos);
        if r == vk::Result::SUCCESS && !infos.is_null() {
            for i in std::slice::from_raw_parts(infos, n as usize) {
                note_bind(dev, i.buffer, i.memory, i.memory_offset);
            }
        }
        r
    }
}

/// A CPU mapping of `mem` made by the app (or by the placed-memory emulation): remembered so a decode can
/// read a source buffer the app keeps mapped (DXVK maps its memory for good).
pub fn note_map(dev: &Device, mem: vk::DeviceMemory, offset: u64, size: u64, ptr: *mut c_void) {
    if let Some(b) = dev.bcn.as_ref() {
        if !ptr.is_null() {
            if let Ok(mut m) = b.maps.lock() {
                m.insert(raw(mem), MapRec { ptr: ptr as usize, offset, size });
            }
        }
    }
}

pub fn note_unmap(dev: &Device, mem: vk::DeviceMemory) {
    if let Some(b) = dev.bcn.as_ref() {
        if let Ok(mut m) = b.maps.lock() {
            m.remove(&raw(mem));
        }
    }
}

pub unsafe extern "system" fn map_memory(
    h: vk::Device,
    mem: vk::DeviceMemory,
    off: u64,
    size: u64,
    flags: vk::MemoryMapFlags,
    out: *mut *mut c_void,
) -> vk::Result {
    // SAFETY: h is ours; app pointers.
    unsafe {
        let Some(dev) = device(h) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let Some(f) = dev.f.map_memory else { return vk::Result::ERROR_MEMORY_MAP_FAILED };
        let r = f(dev.real, mem, off, size, flags, out);
        if r == vk::Result::SUCCESS && !out.is_null() {
            note_map(dev, mem, off, size, *out);
        }
        r
    }
}

pub unsafe extern "system" fn map_memory2(h: vk::Device, info: *const vk::MemoryMapInfoKHR, out: *mut *mut c_void) -> vk::Result {
    // SAFETY: h is ours; app pointers.
    unsafe {
        let Some(dev) = device(h) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let Some(i) = info.as_ref() else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let r = match dev.f.map_memory2 {
            Some(f) => f(dev.real, info, out),
            None => match dev.f.map_memory {
                Some(f) => f(dev.real, i.memory, i.offset, i.size, vk::MemoryMapFlags::empty(), out),
                None => vk::Result::ERROR_MEMORY_MAP_FAILED,
            },
        };
        if r == vk::Result::SUCCESS && !out.is_null() {
            note_map(dev, i.memory, i.offset, i.size, *out);
        }
        r
    }
}

pub unsafe extern "system" fn unmap_memory(h: vk::Device, mem: vk::DeviceMemory) {
    // SAFETY: h is ours.
    unsafe {
        let Some(dev) = device(h) else { return };
        note_unmap(dev, mem);
        if let Some(f) = dev.f.unmap_memory {
            f(dev.real, mem);
        }
    }
}

pub unsafe extern "system" fn unmap_memory2(h: vk::Device, info: *const vk::MemoryUnmapInfoKHR) -> vk::Result {
    // SAFETY: h is ours; app pointers.
    unsafe {
        let Some(dev) = device(h) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let Some(i) = info.as_ref() else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        note_unmap(dev, i.memory);
        match (dev.f.unmap_memory2, dev.f.unmap_memory) {
            (Some(f), _) => f(dev.real, info),
            (None, Some(f)) => {
                f(dev.real, i.memory);
                vk::Result::SUCCESS
            }
            _ => vk::Result::SUCCESS,
        }
    }
}

pub unsafe extern "system" fn free_memory(h: vk::Device, mem: vk::DeviceMemory, alloc: *const vk::AllocationCallbacks) {
    // SAFETY: h is ours.
    unsafe {
        let Some(dev) = device(h) else { return };
        note_unmap(dev, mem);
        if let Some(f) = dev.f.free_memory {
            f(dev.real, mem, alloc);
        }
    }
}

// ---- Command buffer tracking -------------------------------------------------------------------------

pub unsafe extern "system" fn allocate_command_buffers(
    h: vk::Device,
    info: *const vk::CommandBufferAllocateInfo,
    out: *mut vk::CommandBuffer,
) -> vk::Result {
    // SAFETY: h is ours; app pointers.
    unsafe {
        let Some(dev) = device(h) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let Some(f) = dev.f.allocate_command_buffers else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let r = f(dev.real, info, out);
        if r == vk::Result::SUCCESS {
            if let (Some(i), false) = (info.as_ref(), out.is_null()) {
                if let Ok(mut g) = CBS.lock() {
                    let m = g.get_or_insert_with(HashMap::new);
                    for cb in std::slice::from_raw_parts(out, i.command_buffer_count as usize) {
                        m.insert(raw(*cb), CbRec { dev: dev as *const Device as usize, pool: raw(i.command_pool), chunks: Vec::new(), used: 0 });
                    }
                }
            }
        }
        r
    }
}

pub unsafe extern "system" fn free_command_buffers(h: vk::Device, pool: vk::CommandPool, n: u32, cbs: *const vk::CommandBuffer) {
    // SAFETY: h is ours; app array of n.
    unsafe {
        let Some(dev) = device(h) else { return };
        if !cbs.is_null() {
            let mut freed = Vec::new();
            if let Ok(mut g) = CBS.lock() {
                if let Some(m) = g.as_mut() {
                    for cb in std::slice::from_raw_parts(cbs, n as usize) {
                        if let Some(mut r) = m.remove(&raw(*cb)) {
                            freed.append(&mut r.chunks);
                        }
                    }
                }
            }
            recycle(dev, freed);
        }
        if let Some(f) = dev.f.free_command_buffers {
            f(dev.real, pool, n, cbs);
        }
    }
}

/// Take back the staging of every command buffer of `pool`; `remove` also forgets them (pool destroyed).
unsafe fn pool_release(dev: &Device, pool: vk::CommandPool, remove: bool) {
    let me = dev as *const Device as usize;
    let p = raw(pool);
    let mut freed = Vec::new();
    if let Ok(mut g) = CBS.lock() {
        if let Some(m) = g.as_mut() {
            m.retain(|_, r| {
                if r.dev == me && r.pool == p {
                    freed.append(&mut r.chunks);
                    r.used = 0;
                    !remove
                } else {
                    true
                }
            });
        }
    }
    // SAFETY: forwarded.
    unsafe { recycle(dev, freed) };
}

pub unsafe extern "system" fn destroy_command_pool(h: vk::Device, pool: vk::CommandPool, alloc: *const vk::AllocationCallbacks) {
    // SAFETY: h is ours.
    unsafe {
        let Some(dev) = device(h) else { return };
        pool_release(dev, pool, true);
        if let Some(f) = dev.f.destroy_command_pool {
            f(dev.real, pool, alloc);
        }
    }
}

pub unsafe extern "system" fn reset_command_pool(h: vk::Device, pool: vk::CommandPool, flags: vk::CommandPoolResetFlags) -> vk::Result {
    // SAFETY: h is ours.
    unsafe {
        let Some(dev) = device(h) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        pool_release(dev, pool, false);
        match dev.f.reset_command_pool {
            Some(f) => f(dev.real, pool, flags),
            None => vk::Result::ERROR_INITIALIZATION_FAILED,
        }
    }
}

/// Any BCn device (for the rare untracked command buffer: one driver serves them all).
static ANY_DEVICE: std::sync::atomic::AtomicUsize = std::sync::atomic::AtomicUsize::new(0);

pub fn device_created(dev: &Device) {
    ANY_DEVICE.store(dev as *const Device as usize, std::sync::atomic::Ordering::Relaxed);
}

pub fn device_gone(dev: &Device) {
    let me = dev as *const Device as usize;
    let _ = ANY_DEVICE.compare_exchange(me, 0, std::sync::atomic::Ordering::Relaxed, std::sync::atomic::Ordering::Relaxed);
}

fn cb_device_or_any<'a>(cb: u64) -> Option<&'a Device> {
    cb_device(cb).or_else(|| {
        once!(warning, "bcn: a command buffer the adapter did not see allocated; using another device's entry points");
        let d = ANY_DEVICE.load(std::sync::atomic::Ordering::Relaxed);
        // SAFETY: cleared when that device is destroyed.
        if d == 0 { None } else { Some(unsafe { &*(d as *const Device) }) }
    })
}

pub unsafe extern "system" fn begin_command_buffer(cb: vk::CommandBuffer, info: *const vk::CommandBufferBeginInfo) -> vk::Result {
    // SAFETY: cb is a driver command buffer of a BCn device.
    unsafe {
        let Some(dev) = cb_device_or_any(raw(cb)) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        if let Some((_, chunks)) = take_cb(raw(cb)) {
            recycle(dev, chunks);
        }
        match dev.f.begin_command_buffer {
            Some(f) => f(cb, info),
            None => vk::Result::ERROR_INITIALIZATION_FAILED,
        }
    }
}

pub unsafe extern "system" fn reset_command_buffer(cb: vk::CommandBuffer, flags: vk::CommandBufferResetFlags) -> vk::Result {
    // SAFETY: cb is a driver command buffer of a BCn device.
    unsafe {
        let Some(dev) = cb_device_or_any(raw(cb)) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        if let Some((_, chunks)) = take_cb(raw(cb)) {
            recycle(dev, chunks);
        }
        match dev.f.reset_command_buffer {
            Some(f) => f(cb, flags),
            None => vk::Result::ERROR_INITIALIZATION_FAILED,
        }
    }
}

// ---- The upload ----------------------------------------------------------------------------------------

/// A CPU view of `len` bytes of a buffer's memory starting `at` bytes into the buffer; unmaps on drop when
/// the adapter had to map it itself.
struct SrcView<'a> {
    dev: &'a Device,
    ptr: *const u8,
    len: usize,
    ours: Option<vk::DeviceMemory>,
}

impl Drop for SrcView<'_> {
    fn drop(&mut self) {
        if let (Some(m), Some(f)) = (self.ours, self.dev.f.unmap_memory) {
            // SAFETY: our own temporary mapping.
            unsafe { f(self.dev.real, m) };
        }
    }
}

impl SrcView<'_> {
    fn bytes(&self) -> &[u8] {
        // SAFETY: ptr..ptr+len is mapped for the view's life.
        unsafe { std::slice::from_raw_parts(self.ptr, self.len) }
    }
}

unsafe fn src_view<'a>(dev: &'a Device, b: &DevBcn, buffer: vk::Buffer, at: u64, len: u64) -> Result<SrcView<'a>, String> {
    let (mem, boff, bsize) = {
        let m = b.buffers.lock().map_err(|_| "lock".to_string())?;
        let r = m.get(&raw(buffer)).ok_or("source buffer unknown")?;
        (r.memory, r.offset, r.size)
    };
    if mem == vk::DeviceMemory::null() {
        return Err("source buffer has no memory bound".into());
    }
    if at.saturating_add(len) > bsize {
        return Err(format!("region reads {len} bytes at {at}, past the {bsize}-byte source buffer"));
    }
    let moff = boff + at;
    if let Some(m) = b.maps.lock().ok().and_then(|g| g.get(&raw(mem)).map(|r| (r.ptr, r.offset, r.size))) {
        let (ptr, mo, ms) = m;
        if moff >= mo && (ms == vk::WHOLE_SIZE || moff + len <= mo + ms) {
            return Ok(SrcView { dev, ptr: (ptr + (moff - mo) as usize) as *const u8, len: len as usize, ours: None });
        }
        return Err("source memory is mapped by the program, but not over the region".into());
    }
    let f = dev.f.map_memory.ok_or("no vkMapMemory")?;
    let mut p = std::ptr::null_mut();
    // SAFETY: driver map of memory nobody has mapped.
    let r = unsafe { f(dev.real, mem, moff, len, vk::MemoryMapFlags::empty(), &mut p) };
    if r != vk::Result::SUCCESS || p.is_null() {
        return Err(format!("mapping the source memory failed ({r:?})"));
    }
    Ok(SrcView { dev, ptr: p as *const u8, len: len as usize, ours: Some(mem) })
}

fn cache_file(dir: &str, f: vk::Format, lay: &region::Layout, hash: u64) -> String {
    format!("{dir}/{}_{hash}_{}_{}x{}x{}.cache", wlog::exe_name(), f.as_raw(), lay.width, lay.height, lay.slices)
}

/// Decoded texels for one region (Classic decompress_bcn_format, region rules in region.rs).
fn produce(b: &DevBcn, f: vk::Format, k: Kind, src: &[u8], lay: &region::Layout, dst: &mut [u8]) {
    let cfg = crate::env::get();
    let fmt = f.as_raw();
    if cfg.mark_bcn {
        wlog!(BCN, "Filling {}x{} BCn {} texture with custom color", lay.width, lay.height, fmt);
        region::fill_mark(f, dst);
        return;
    }
    let file = if cfg.use_bcn_cache { Some(cache_file(&cfg.bcn_cache_path, f, lay, region::hash(k, src, lay))) } else { None };
    if let Some(path) = file.as_deref() {
        match std::fs::read(path) {
            Ok(d) if d.len() == dst.len() => {
                dst.copy_from_slice(&d);
                wlog!(BCN, "Successfully restored texture {path} from cache");
                return;
            }
            Ok(_) => {
                wlog!(BCN, "Failed to restore texture {path} from cache, decompressing from huffer");
                let _ = std::fs::remove_file(path);
            }
            Err(_) => {}
        }
    }
    let n = region::thread_count(lay.block_rows() * lay.slices as usize, b.cores, cfg.no_bcn_thread);
    if n <= 1 && cfg.no_bcn_thread {
        wlog!(BCN, "Decompressing {}x{} BCN {} texture from main thread", lay.width, lay.height, fmt);
    } else {
        wlog!(BCN, "Decompressing {}x{} BCN {} texture using {} threads", lay.width, lay.height, fmt, n);
    }
    region::decode_region(k, src, lay, dst, n);
    if let Some(path) = file.as_deref() {
        if std::fs::metadata(path).is_err() {
            if std::fs::write(path, &*dst).is_ok() {
                wlog!(BCN, "Saved texture {path} to cache");
            } else {
                wlog!(BCN, "Failed to save texture {path} to cache");
                let _ = std::fs::remove_file(path);
            }
        }
    }
}

/// One region of an upload, in the shape both copy commands share.
#[derive(Clone, Copy)]
struct Region {
    buffer_offset: u64,
    row_length: u32,
    image_height: u32,
    sub: vk::ImageSubresourceLayers,
    extent: vk::Extent3D,
}

/// Decode every region into one staging run; returns the staging buffer and each region's new offset.
unsafe fn upload(dev: &Device, cb: vk::CommandBuffer, src: vk::Buffer, img: vk::Image, regions: &[Region]) -> Option<(vk::Buffer, Vec<u64>)> {
    let b = dev.bcn.as_ref()?;
    let (format, layers_total) = b.images.lock().ok()?.get(&raw(img)).map(|r| (r.format, r.array_layers))?;
    let k = region::kind(format)?;
    let lays: Vec<region::Layout> = regions
        .iter()
        .map(|r| {
            let layers = if r.sub.layer_count == vk::REMAINING_ARRAY_LAYERS {
                layers_total.saturating_sub(r.sub.base_array_layer)
            } else {
                r.sub.layer_count
            };
            region::Layout::new(k, r.extent, r.row_length, r.image_height, layers)
        })
        .collect();
    let mut offs = Vec::with_capacity(regions.len());
    let mut total = 0u64;
    for l in &lays {
        total = total.div_ceil(ALIGN) * ALIGN;
        offs.push(total);
        total += l.dst_bytes(k) as u64;
    }
    // SAFETY: forwarded device / command buffer.
    let Some((sbuf, base, ptr, smem, coherent)) = (unsafe { stage(dev, raw(cb), total.max(ALIGN)) }) else {
        once!(warning, "bcn: no host-visible staging memory for a BC upload: texture left undecoded");
        return None;
    };
    for (i, (r, l)) in regions.iter().zip(&lays).enumerate() {
        let n = l.dst_bytes(k);
        let mut out = vec![0u8; n];
        let need = l.src_bytes(k) as u64;
        if need > 0 {
            // SAFETY: forwarded.
            match unsafe { src_view(dev, b, src, r.buffer_offset, need) } {
                Ok(v) => produce(b, format, k, v.bytes(), l, &mut out),
                Err(e) => once!(warning, "bcn: cannot read a BC upload on the CPU ({e}): that texture stays black"),
            }
        }
        // SAFETY: the staging run has `total` bytes from `ptr`.
        unsafe { std::ptr::copy_nonoverlapping(out.as_ptr(), ptr.add(offs[i] as usize), n) };
        offs[i] += base;
    }
    if !coherent {
        if let Some(fl) = dev.f.flush_ranges {
            let start = base / b.atom * b.atom;
            let range = vk::MappedMemoryRange {
                memory: smem,
                offset: start,
                size: (base + total - start).div_ceil(b.atom) * b.atom,
                ..Default::default()
            };
            // SAFETY: our own mapped memory.
            let _ = unsafe { fl(dev.real, 1, &range) };
        }
    }
    once!(info, "bcn: first BC upload decoded on the CPU ({:?}, {} region(s), {} bytes)", format, regions.len(), total);
    Some((sbuf, offs))
}

fn is_emulated_image(dev: &Device, img: vk::Image) -> bool {
    dev.bcn.as_ref().map(|b| b.images.lock().map(|m| m.contains_key(&raw(img))).unwrap_or(false)).unwrap_or(false)
}

pub unsafe extern "system" fn cmd_copy_buffer_to_image(
    cb: vk::CommandBuffer,
    src: vk::Buffer,
    dst: vk::Image,
    layout: vk::ImageLayout,
    n: u32,
    regions: *const vk::BufferImageCopy,
) {
    // SAFETY: cb is a driver command buffer of a BCn device; app array of n.
    unsafe {
        let Some(dev) = cb_device_or_any(raw(cb)) else { return };
        let Some(f) = dev.f.cmd_copy_buffer_to_image else { return };
        if !is_emulated_image(dev, dst) || regions.is_null() || n == 0 {
            return f(cb, src, dst, layout, n, regions);
        }
        let rs = std::slice::from_raw_parts(regions, n as usize);
        let conv: Vec<Region> = rs
            .iter()
            .map(|r| Region {
                buffer_offset: r.buffer_offset,
                row_length: r.buffer_row_length,
                image_height: r.buffer_image_height,
                sub: r.image_subresource,
                extent: r.image_extent,
            })
            .collect();
        let Some((sbuf, offs)) = upload(dev, cb, src, dst, &conv) else { return f(cb, src, dst, layout, n, regions) };
        let mut out: Vec<vk::BufferImageCopy> = rs.to_vec();
        for (o, off) in out.iter_mut().zip(offs) {
            o.buffer_offset = off;
            o.buffer_row_length = 0;
            o.buffer_image_height = 0;
        }
        f(cb, sbuf, dst, layout, n, out.as_ptr())
    }
}

pub unsafe extern "system" fn cmd_copy_buffer_to_image2(cb: vk::CommandBuffer, info: *const vk::CopyBufferToImageInfo2) {
    // SAFETY: cb is a driver command buffer of a BCn device; info a valid app struct.
    unsafe {
        let Some(dev) = cb_device_or_any(raw(cb)) else { return };
        let Some(f) = dev.f.cmd_copy_buffer_to_image2 else { return };
        let Some(i) = info.as_ref() else { return f(cb, info) };
        if !is_emulated_image(dev, i.dst_image) || i.p_regions.is_null() || i.region_count == 0 {
            return f(cb, info);
        }
        let rs = std::slice::from_raw_parts(i.p_regions, i.region_count as usize);
        let conv: Vec<Region> = rs
            .iter()
            .map(|r| Region {
                buffer_offset: r.buffer_offset,
                row_length: r.buffer_row_length,
                image_height: r.buffer_image_height,
                sub: r.image_subresource,
                extent: r.image_extent,
            })
            .collect();
        let Some((sbuf, offs)) = upload(dev, cb, i.src_buffer, i.dst_image, &conv) else { return f(cb, info) };
        let mut out: Vec<vk::BufferImageCopy2> = rs.to_vec();
        for (o, off) in out.iter_mut().zip(offs) {
            o.buffer_offset = off;
            o.buffer_row_length = 0;
            o.buffer_image_height = 0;
        }
        let mut ni = *i;
        ni.src_buffer = sbuf;
        ni.p_regions = out.as_ptr();
        f(cb, &ni)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn modes_like_classic() {
        let qc = vk::DriverId::QUALCOMM_PROPRIETARY;
        assert_eq!(resolve_mode(None, vk::DriverId::ARM_PROPRIETARY, 0, false), 3);
        assert_eq!(resolve_mode(None, vk::DriverId::MESA_TURNIP, 0, true), 0);
        assert_eq!(resolve_mode(Some(2), vk::DriverId::MESA_TURNIP, 0, true), 2, "forced decode on Turnip");
        assert_eq!(resolve_mode(None, qc, vk::make_api_version(0, 512, 615, 0), true), 0);
        assert_eq!(resolve_mode(None, qc, vk::make_api_version(0, 512, 615, 0), false), 1);
        assert_eq!(resolve_mode(None, qc, vk::make_api_version(0, 512, 502, 0), true), 3, "old blob stays auto");
        assert_eq!(resolve_mode(Some(0), vk::DriverId::ARM_PROPRIETARY, 0, false), 0);
    }

    #[test]
    fn masks_per_mode() {
        let all = region::all_bits();
        let arm = vk::DriverId::ARM_PROPRIETARY;
        assert_eq!(masks(0, arm, 0), (0, 0));
        assert_eq!(masks(1, arm, 0), (all, 0));
        assert_eq!(masks(2, arm, all), (all, all), "mode 2 decodes even native formats");
        assert_eq!(masks(3, arm, 0), (all, all));
        let native_bc7 = region::bit(vk::Format::BC7_UNORM_BLOCK).unwrap();
        assert_eq!(masks(3, arm, native_bc7).1, all & !native_bc7, "auto leaves native formats alone");
        let (adv, emu) = masks(3, vk::DriverId::SAMSUNG_PROPRIETARY, all);
        assert_eq!(adv, emu);
        assert!(!mask_has(emu, vk::Format::BC3_SRGB_BLOCK) && mask_has(emu, vk::Format::BC4_UNORM_BLOCK), "Samsung: BC1-3 native");
        assert_eq!(masks(4, arm, all), (all, all));
    }

    #[test]
    fn format_property_shaping() {
        let mut p = vk::FormatProperties {
            linear_tiling_features: vk::FormatFeatureFlags::STORAGE_IMAGE,
            optimal_tiling_features: vk::FormatFeatureFlags::COLOR_ATTACHMENT,
            buffer_features: vk::FormatFeatureFlags::VERTEX_BUFFER,
        };
        fake_format_properties(&mut p);
        assert_eq!(p.optimal_tiling_features, FEATURES);
        assert!(p.optimal_tiling_features.contains(vk::FormatFeatureFlags::SAMPLED_IMAGE | vk::FormatFeatureFlags::TRANSFER_DST));
        assert!(p.linear_tiling_features.is_empty() && p.buffer_features.is_empty());
        let mut p3 = vk::FormatProperties3 {
            optimal_tiling_features: vk::FormatFeatureFlags2::HOST_IMAGE_TRANSFER_EXT,
            ..Default::default()
        };
        let mut l = vk::DrmFormatModifierPropertiesListEXT { drm_format_modifier_count: 3, ..Default::default() };
        p3.p_next = &mut l as *mut _ as *mut c_void;
        // SAFETY: valid local chain.
        unsafe { fake_format_chain(&mut p3 as *mut _ as *mut c_void) };
        assert_eq!(p3.optimal_tiling_features.as_raw(), FEATURES.as_raw() as u64, "no host image copy for emulated BC");
        assert_eq!(l.drm_format_modifier_count, 0);
    }

    #[test]
    fn synthesized_limits() {
        let l = vk::PhysicalDeviceLimits {
            max_image_dimension1_d: 16384,
            max_image_dimension2_d: 8192,
            max_image_dimension3_d: 2048,
            max_image_dimension_cube: 4096,
            max_image_array_layers: 256,
            ..Default::default()
        };
        let p = synth_image_format_properties(&l, vk::ImageType::TYPE_2D, vk::ImageTiling::OPTIMAL, vk::ImageCreateFlags::empty());
        assert_eq!((p.max_extent.width, p.max_mip_levels, p.max_array_layers), (8192, 14, 256));
        let p = synth_image_format_properties(&l, vk::ImageType::TYPE_1D, vk::ImageTiling::OPTIMAL, vk::ImageCreateFlags::empty());
        assert_eq!((p.max_extent.width, p.max_extent.height), (16384, 1));
        let p = synth_image_format_properties(&l, vk::ImageType::TYPE_2D, vk::ImageTiling::OPTIMAL, vk::ImageCreateFlags::CUBE_COMPATIBLE);
        assert_eq!(p.max_extent.width, 4096);
        let p = synth_image_format_properties(&l, vk::ImageType::TYPE_3D, vk::ImageTiling::OPTIMAL, vk::ImageCreateFlags::empty());
        assert_eq!((p.max_extent.depth, p.max_array_layers), (2048, 1));
        let p = synth_image_format_properties(&l, vk::ImageType::TYPE_2D, vk::ImageTiling::LINEAR, vk::ImageCreateFlags::empty());
        assert_eq!((p.max_mip_levels, p.max_array_layers), (1, 1));
        assert_eq!(p.sample_counts, vk::SampleCountFlags::TYPE_1);
    }

    #[test]
    fn image_create_rewrite() {
        let b = DevBcn {
            emulate: region::all_bits(),
            images: Mutex::new(HashMap::new()),
            buffers: Mutex::new(HashMap::new()),
            maps: Mutex::new(HashMap::new()),
            pool: Mutex::new(Vec::new()),
            atom: 64,
            cores: 4,
        };
        // DXVK typeless BC1: mutable with UNORM + SRGB views -> mutable RGBA8 with both replacement formats.
        let views = [vk::Format::BC1_RGBA_UNORM_BLOCK, vk::Format::BC1_RGBA_SRGB_BLOCK];
        let list = vk::ImageFormatListCreateInfo { view_format_count: 2, p_view_formats: views.as_ptr(), ..Default::default() };
        let ci = vk::ImageCreateInfo {
            p_next: &list as *const _ as *const c_void,
            flags: vk::ImageCreateFlags::MUTABLE_FORMAT | vk::ImageCreateFlags::BLOCK_TEXEL_VIEW_COMPATIBLE,
            format: vk::Format::BC1_RGBA_UNORM_BLOCK,
            ..Default::default()
        };
        // SAFETY: valid local structs.
        let rw = unsafe { rewrite_image_ci(&b, &ci) }.unwrap();
        assert_eq!(rw.ci.format, vk::Format::R8G8B8A8_UNORM);
        assert!(rw.ci.flags.contains(vk::ImageCreateFlags::MUTABLE_FORMAT));
        assert!(!rw.ci.flags.contains(vk::ImageCreateFlags::BLOCK_TEXEL_VIEW_COMPATIBLE));
        // SAFETY: our own chain.
        let l = unsafe { util::find::<vk::ImageFormatListCreateInfo>(rw.ci.p_next) }.unwrap();
        // SAFETY: our own array.
        let fs = unsafe { std::slice::from_raw_parts(l.p_view_formats, l.view_format_count as usize) };
        assert_eq!(fs, &[vk::Format::R8G8B8A8_UNORM, vk::Format::R8G8B8A8_SRGB]);
        // A single view format: plain image, no list, no MUTABLE (Classic dropped MUTABLE always).
        let one = [vk::Format::BC4_UNORM_BLOCK];
        let list1 = vk::ImageFormatListCreateInfo { view_format_count: 1, p_view_formats: one.as_ptr(), ..Default::default() };
        let ci1 = vk::ImageCreateInfo { p_next: &list1 as *const _ as *const c_void, flags: vk::ImageCreateFlags::MUTABLE_FORMAT, format: vk::Format::BC4_UNORM_BLOCK, ..Default::default() };
        // SAFETY: as above.
        let rw1 = unsafe { rewrite_image_ci(&b, &ci1) }.unwrap();
        assert_eq!(rw1.ci.format, vk::Format::R8_UNORM);
        assert!(!rw1.ci.flags.contains(vk::ImageCreateFlags::MUTABLE_FORMAT));
        // SAFETY: our own chain.
        assert!(unsafe { util::find::<vk::ImageFormatListCreateInfo>(rw1.ci.p_next) }.is_none());
        assert_eq!(list1.view_format_count, 1, "the app's struct is not written");
        // Not emulated: untouched.
        let ci2 = vk::ImageCreateInfo { format: vk::Format::R8G8B8A8_UNORM, ..Default::default() };
        // SAFETY: as above.
        assert!(unsafe { rewrite_image_ci(&b, &ci2) }.is_none());
    }
}
