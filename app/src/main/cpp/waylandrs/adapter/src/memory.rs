//! VK_EXT_map_memory_placed emulation for drivers without it (Turnip on KGSL), needed by Wine's wow64
//! Vulkan/GL thunks (32-bit games): host-visible memory gets an fd we own (dma-heap buffer imported as a
//! dma-buf, an exported AHardwareBuffer, or an exported opaque fd; Classic order), and a placed map is
//! mmap(MAP_FIXED) of that fd at the caller's address. Exportable allocations are made as asked and
//! exported once more for our fd. Flush / invalidate of our own mappings are done here (the driver has
//! no CPU mapping of them). Behaviour of Pipetto-crypto's wrapper_device_memory.c + banner
//! placed-export, with its fixes: the dma-buf import memory type is picked correctly, an unmap of a
//! mapping the driver made goes to the driver, and freeing a placed mapping keeps the address reserved.

use crate::device::{device, Device};
use crate::env::{self, ResourceType};
use crate::gralloc;
use crate::log::{info, once, warning};
use crate::util;
use ash::vk;
use bwl_common::ahb::Ahb;
use std::collections::HashMap;
use std::ffi::c_void;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};
use std::sync::Mutex;

struct MemRec {
    fd: Option<OwnedFd>,
    _ahb: Option<Ahb>,
    ahb_fd: RawFd,
    size: u64,
    placed: Option<(usize, usize)>,
}

impl MemRec {
    fn fd(&self) -> RawFd {
        self.fd.as_ref().map(|f| f.as_raw_fd()).unwrap_or(self.ahb_fd)
    }
}

#[derive(Default)]
pub struct DeviceMem {
    recs: Mutex<HashMap<u64, MemRec>>,
}

#[repr(C)]
struct DmaHeapAlloc {
    len: u64,
    fd: u32,
    fd_flags: u32,
    heap_flags: u64,
}

#[repr(C)]
struct IonAlloc {
    len: u64,
    heap_id_mask: u32,
    flags: u32,
    fd: u32,
    unused: u32,
}

const DMA_HEAP_IOCTL_ALLOC: libc::c_ulong = 0xC018_4800; // _IOWR('H', 0, 24 bytes)
const ION_IOC_ALLOC: libc::c_ulong = 0xC018_4900; // _IOWR('I', 0, 24 bytes)

fn open_heap() -> Option<OwnedFd> {
    let cached = env::get().dmaheap_cached;
    let paths: &[&std::ffi::CStr] = if cached {
        &[c"/dev/dma_heap/system", c"/dev/ion"]
    } else {
        &[c"/dev/dma_heap/system-uncached", c"/dev/dma_heap/system", c"/dev/ion"]
    };
    for p in paths {
        // SAFETY: NUL-terminated path.
        let fd = unsafe { libc::open(p.as_ptr(), libc::O_RDONLY | libc::O_CLOEXEC) };
        if fd >= 0 {
            info!("placed memory: allocations from {}", p.to_string_lossy());
            // SAFETY: fresh fd.
            return Some(unsafe { OwnedFd::from_raw_fd(fd) });
        }
    }
    warning!("placed memory: no dma-heap or ion device");
    None
}

fn ioctl_retry<T>(fd: RawFd, req: libc::c_ulong, arg: &mut T) -> i32 {
    loop {
        // SAFETY: arg is the struct the request expects.
        let r = unsafe { libc::ioctl(fd, req as _, arg as *mut T) };
        if r == -1 {
            let e = std::io::Error::last_os_error().raw_os_error();
            if e == Some(libc::EINTR) || e == Some(libc::EAGAIN) {
                continue;
            }
        }
        return r;
    }
}

fn heap_alloc(heap: RawFd, size: u64) -> Option<OwnedFd> {
    let mut d = DmaHeapAlloc { len: size, fd: 0, fd_flags: (libc::O_RDWR | libc::O_CLOEXEC) as u32, heap_flags: 0 };
    if ioctl_retry(heap, DMA_HEAP_IOCTL_ALLOC, &mut d) == 0 {
        // SAFETY: the kernel returned a new fd.
        return Some(unsafe { OwnedFd::from_raw_fd(d.fd as i32) });
    }
    let mut i = IonAlloc { len: size, heap_id_mask: (1 << 0) | (1 << 25), flags: 0, fd: 0, unused: 0 };
    if ioctl_retry(heap, ION_IOC_ALLOC, &mut i) == 0 {
        // SAFETY: the kernel returned a new fd.
        return Some(unsafe { OwnedFd::from_raw_fd(i.fd as i32) });
    }
    None
}

/// A memory type the import may use: the app's own if allowed, else one with at least its properties.
pub fn pick_import_type(props: &vk::PhysicalDeviceMemoryProperties, want: u32, bits: u32) -> Option<u32> {
    if want < 32 && bits & (1 << want) != 0 {
        return Some(want);
    }
    let need = props.memory_types.get(want as usize).map(|t| t.property_flags).unwrap_or(vk::MemoryPropertyFlags::HOST_VISIBLE);
    let n = props.memory_type_count.min(32);
    (0..n)
        .find(|i| bits & (1 << i) != 0 && props.memory_types[*i as usize].property_flags.contains(need))
        .or_else(|| {
            (0..n).find(|i| {
                bits & (1 << i) != 0 && props.memory_types[*i as usize].property_flags.contains(vk::MemoryPropertyFlags::HOST_VISIBLE)
            })
        })
}

unsafe fn alloc_dmabuf(dev: &Device, info: &vk::MemoryAllocateInfo, alloc: *const vk::AllocationCallbacks) -> Result<(vk::DeviceMemory, MemRec), vk::Result> {
    let p = dev.phys();
    let heap = p.dma_heap.get_or_init(open_heap).as_ref().ok_or(vk::Result::ERROR_INVALID_EXTERNAL_HANDLE)?;
    let fd = heap_alloc(heap.as_raw_fd(), info.allocation_size).ok_or(vk::Result::ERROR_OUT_OF_DEVICE_MEMORY)?;
    let props_fn = dev.f.get_memory_fd_properties.ok_or(vk::Result::ERROR_INVALID_EXTERNAL_HANDLE)?;
    let alloc_fn = dev.f.allocate_memory.ok_or(vk::Result::ERROR_INITIALIZATION_FAILED)?;
    let mut fdp = vk::MemoryFdPropertiesKHR::default();
    // SAFETY: driver calls with valid structs; ownership of the dup moves to the driver on success.
    unsafe {
        let r = props_fn(dev.real, vk::ExternalMemoryHandleTypeFlags::DMA_BUF_EXT, fd.as_raw_fd(), &mut fdp);
        if r != vk::Result::SUCCESS {
            return Err(vk::Result::ERROR_INVALID_EXTERNAL_HANDLE);
        }
        let ty = pick_import_type(&p.mem, info.memory_type_index, fdp.memory_type_bits).ok_or(vk::Result::ERROR_INVALID_EXTERNAL_HANDLE)?;
        let dup = bwl_common::fence::dup(fd.as_raw_fd()).ok_or(vk::Result::ERROR_TOO_MANY_OBJECTS)?;
        let import = vk::ImportMemoryFdInfoKHR {
            p_next: info.p_next,
            handle_type: vk::ExternalMemoryHandleTypeFlags::DMA_BUF_EXT,
            fd: dup.as_raw_fd(),
            ..Default::default()
        };
        let mut ai = *info;
        ai.p_next = &import as *const _ as *const c_void;
        ai.memory_type_index = ty;
        let mut mem = vk::DeviceMemory::null();
        let r = alloc_fn(dev.real, &ai, alloc, &mut mem);
        if r != vk::Result::SUCCESS {
            return Err(r);
        }
        std::mem::forget(dup);
        Ok((mem, MemRec { fd: Some(fd), _ahb: None, ahb_fd: -1, size: info.allocation_size, placed: None }))
    }
}

unsafe fn alloc_ahb(dev: &Device, info: &vk::MemoryAllocateInfo, alloc: *const vk::AllocationCallbacks) -> Result<(vk::DeviceMemory, MemRec), vk::Result> {
    let alloc_fn = dev.f.allocate_memory.ok_or(vk::Result::ERROR_INITIALIZATION_FAILED)?;
    let get_ahb = dev.f.get_memory_ahb.ok_or(vk::Result::ERROR_INVALID_EXTERNAL_HANDLE)?;
    // SAFETY: driver calls with valid structs.
    unsafe {
        let export = vk::ExportMemoryAllocateInfo {
            p_next: info.p_next,
            handle_types: vk::ExternalMemoryHandleTypeFlags::ANDROID_HARDWARE_BUFFER_ANDROID,
            ..Default::default()
        };
        let mut ai = *info;
        ai.p_next = &export as *const _ as *const c_void;
        if let Some(d) = util::find::<vk::MemoryDedicatedAllocateInfo>(info.p_next) {
            if d.image != vk::Image::null() {
                ai.allocation_size = 0;
            }
        }
        let mut mem = vk::DeviceMemory::null();
        let r = alloc_fn(dev.real, &ai, alloc, &mut mem);
        if r != vk::Result::SUCCESS {
            return Err(r);
        }
        let gi = vk::MemoryGetAndroidHardwareBufferInfoANDROID { memory: mem, ..Default::default() };
        let mut raw: *mut vk::AHardwareBuffer = std::ptr::null_mut();
        let r = get_ahb(dev.real, &gi, &mut raw);
        let ahb = if r == vk::Result::SUCCESS { Ahb::from_raw(raw as *mut _) } else { None };
        let fd = ahb.as_ref().and_then(gralloc::ahb_fd);
        match (ahb, fd) {
            (Some(a), Some(fd)) => Ok((mem, MemRec { fd: None, _ahb: Some(a), ahb_fd: fd, size: info.allocation_size, placed: None })),
            _ => {
                if let Some(f) = dev.f.free_memory {
                    f(dev.real, mem, alloc);
                }
                Err(vk::Result::ERROR_INVALID_EXTERNAL_HANDLE)
            }
        }
    }
}

unsafe fn export_fd(dev: &Device, mem: vk::DeviceMemory, ty: vk::ExternalMemoryHandleTypeFlags) -> Option<OwnedFd> {
    let f = dev.f.get_memory_fd?;
    let gi = vk::MemoryGetFdInfoKHR { memory: mem, handle_type: ty, ..Default::default() };
    let mut fd = -1;
    // SAFETY: driver call with valid structs.
    if unsafe { f(dev.real, &gi, &mut fd) } == vk::Result::SUCCESS && fd >= 0 {
        // SAFETY: the driver handed us a new fd.
        Some(unsafe { OwnedFd::from_raw_fd(fd) })
    } else {
        None
    }
}

unsafe fn alloc_opaque(dev: &Device, info: &vk::MemoryAllocateInfo, alloc: *const vk::AllocationCallbacks) -> Result<(vk::DeviceMemory, MemRec), vk::Result> {
    let alloc_fn = dev.f.allocate_memory.ok_or(vk::Result::ERROR_INITIALIZATION_FAILED)?;
    // SAFETY: driver calls with valid structs.
    unsafe {
        let export = vk::ExportMemoryAllocateInfo {
            p_next: info.p_next,
            handle_types: vk::ExternalMemoryHandleTypeFlags::OPAQUE_FD,
            ..Default::default()
        };
        let mut ai = *info;
        ai.p_next = &export as *const _ as *const c_void;
        let mut mem = vk::DeviceMemory::null();
        let r = alloc_fn(dev.real, &ai, alloc, &mut mem);
        if r != vk::Result::SUCCESS {
            return Err(r);
        }
        match export_fd(dev, mem, vk::ExternalMemoryHandleTypeFlags::OPAQUE_FD) {
            Some(fd) => Ok((mem, MemRec { fd: Some(fd), _ahb: None, ahb_fd: -1, size: info.allocation_size, placed: None })),
            None => {
                if let Some(f) = dev.f.free_memory {
                    f(dev.real, mem, alloc);
                }
                Err(vk::Result::ERROR_INVALID_EXTERNAL_HANDLE)
            }
        }
    }
}

pub unsafe extern "system" fn allocate_memory(
    h: vk::Device,
    info: *const vk::MemoryAllocateInfo,
    alloc: *const vk::AllocationCallbacks,
    out: *mut vk::DeviceMemory,
) -> vk::Result {
    // SAFETY: h is ours; info/out are valid app pointers.
    unsafe {
        let Some(dev) = device(h) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let Some(alloc_fn) = dev.f.allocate_memory else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let (Some(i), false) = (info.as_ref(), out.is_null()) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let p = dev.phys();
        let flags = p.mem.memory_types.get(i.memory_type_index as usize).map(|t| t.property_flags).unwrap_or_default();
        let imported = util::find::<vk::ImportAndroidHardwareBufferInfoANDROID>(i.p_next).is_some()
            || util::find::<vk::ImportMemoryFdInfoKHR>(i.p_next).is_some()
            || util::find::<vk::ImportMemoryHostPointerInfoEXT>(i.p_next).is_some();
        if !dev.en.placed_emulated || !flags.contains(vk::MemoryPropertyFlags::HOST_VISIBLE) || imported {
            return alloc_fn(dev.real, info, alloc, out);
        }
        if let Some(e) = util::find::<vk::ExportMemoryAllocateInfo>(i.p_next) {
            let r = alloc_fn(dev.real, info, alloc, out);
            if r != vk::Result::SUCCESS {
                return r;
            }
            let ty = if e.handle_types.contains(vk::ExternalMemoryHandleTypeFlags::DMA_BUF_EXT) {
                Some(vk::ExternalMemoryHandleTypeFlags::DMA_BUF_EXT)
            } else if e.handle_types.contains(vk::ExternalMemoryHandleTypeFlags::OPAQUE_FD) {
                Some(vk::ExternalMemoryHandleTypeFlags::OPAQUE_FD)
            } else {
                None
            };
            if let Some(fd) = ty.and_then(|t| export_fd(dev, *out, t)) {
                if let Ok(mut m) = dev.mem.recs.lock() {
                    m.insert(vk::Handle::as_raw(*out), MemRec { fd: Some(fd), _ahb: None, ahb_fd: -1, size: i.allocation_size, placed: None });
                }
            } else {
                once!(info, "placed memory: exportable memory without an fd: placed mapping not available for it");
            }
            return vk::Result::SUCCESS;
        }
        let order: &[ResourceType] = match env::get().resource_type {
            ResourceType::Ahb => &[ResourceType::Ahb],
            ResourceType::DmaBuf => &[ResourceType::DmaBuf],
            ResourceType::Opaque => &[ResourceType::Opaque],
            ResourceType::Auto => &[ResourceType::DmaBuf, ResourceType::Ahb, ResourceType::Opaque],
        };
        let mut last = vk::Result::ERROR_OUT_OF_DEVICE_MEMORY;
        for b in order {
            let r = match b {
                ResourceType::DmaBuf => alloc_dmabuf(dev, i, alloc),
                ResourceType::Ahb => alloc_ahb(dev, i, alloc),
                _ => alloc_opaque(dev, i, alloc),
            };
            match r {
                Ok((mem, rec)) => {
                    once!(info, "placed memory: host-visible allocations through the {b:?} backend");
                    if let Ok(mut m) = dev.mem.recs.lock() {
                        m.insert(vk::Handle::as_raw(mem), rec);
                    }
                    *out = mem;
                    return vk::Result::SUCCESS;
                }
                Err(e) => last = e,
            }
        }
        once!(warning, "placed memory: no backend could allocate ({last:?}); plain driver allocation");
        alloc_fn(dev.real, info, alloc, out)
    }
}

fn reserve(addr: usize, len: usize) {
    // SAFETY: replaces our own mapping at addr with an inaccessible anonymous one.
    unsafe {
        libc::mmap(addr as *mut c_void, len, libc::PROT_NONE, libc::MAP_PRIVATE | libc::MAP_ANONYMOUS | libc::MAP_FIXED, -1, 0);
    }
}

pub unsafe extern "system" fn free_memory(h: vk::Device, mem: vk::DeviceMemory, alloc: *const vk::AllocationCallbacks) {
    // SAFETY: h is ours.
    unsafe {
        let Some(dev) = device(h) else { return };
        if mem == vk::DeviceMemory::null() {
            return;
        }
        crate::bcn::note_unmap(dev, mem);
        let rec = dev.mem.recs.lock().ok().and_then(|mut m| m.remove(&vk::Handle::as_raw(mem)));
        if let Some((addr, len)) = rec.as_ref().and_then(|r| r.placed) {
            reserve(addr, len);
        }
        if let Some(f) = dev.f.free_memory {
            f(dev.real, mem, alloc);
        }
        drop(rec);
    }
}

pub unsafe extern "system" fn map_memory2(h: vk::Device, info: *const vk::MemoryMapInfoKHR, out: *mut *mut c_void) -> vk::Result {
    // SAFETY: h is ours; info/out valid app pointers.
    unsafe {
        let Some(dev) = device(h) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let (Some(i), false) = (info.as_ref(), out.is_null()) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let placed = if i.flags.contains(vk::MemoryMapFlags::PLACED_EXT) {
            util::find::<vk::MemoryMapPlacedInfoEXT>(i.p_next)
        } else {
            None
        };
        let Some(pl) = placed.filter(|_| dev.en.placed_emulated) else {
            let r = match (dev.en.map_memory2_emulated, dev.f.map_memory2, dev.f.map_memory) {
                (false, Some(f), _) => f(dev.real, info, out),
                (_, _, Some(f)) => f(dev.real, i.memory, i.offset, i.size, vk::MemoryMapFlags::empty(), out),
                _ => vk::Result::ERROR_MEMORY_MAP_FAILED,
            };
            if r == vk::Result::SUCCESS {
                crate::bcn::note_map(dev, i.memory, i.offset, i.size, *out);
            }
            return r;
        };
        let Ok(mut recs) = dev.mem.recs.lock() else { return vk::Result::ERROR_MEMORY_MAP_FAILED };
        let Some(rec) = recs.get_mut(&vk::Handle::as_raw(i.memory)) else {
            once!(warning, "placed memory: placed map of memory the adapter does not track: cannot place it");
            return vk::Result::ERROR_MEMORY_MAP_FAILED;
        };
        let want = pl.p_placed_address as usize;
        if let Some((addr, _)) = rec.placed {
            if addr == want {
                *out = addr as *mut c_void;
                return vk::Result::SUCCESS;
            }
            return vk::Result::ERROR_MEMORY_MAP_FAILED;
        }
        let fd = rec.fd();
        let page = util::page_size() as u64;
        let len = if i.size == vk::WHOLE_SIZE {
            let total = if rec.size > 0 { rec.size } else { libc::lseek(fd, 0, libc::SEEK_END).max(0) as u64 };
            total.saturating_sub(i.offset)
        } else {
            i.size
        };
        let len = len.div_ceil(page) * page;
        let p = libc::mmap(want as *mut c_void, len as usize, libc::PROT_READ | libc::PROT_WRITE, libc::MAP_SHARED | libc::MAP_FIXED, fd, i.offset as libc::off_t);
        if p == libc::MAP_FAILED {
            warning!("placed memory: mmap at {want:#x} ({len} bytes) failed: {}", std::io::Error::last_os_error());
            return vk::Result::ERROR_MEMORY_MAP_FAILED;
        }
        rec.placed = Some((p as usize, len as usize));
        *out = p;
        drop(recs);
        crate::bcn::note_map(dev, i.memory, i.offset, len, p);
        vk::Result::SUCCESS
    }
}

unsafe fn unmap_common(dev: &Device, mem: vk::DeviceMemory, flags: vk::MemoryUnmapFlagsKHR, info: *const vk::MemoryUnmapInfoKHR) -> vk::Result {
    crate::bcn::note_unmap(dev, mem);
    let ours = dev.mem.recs.lock().ok().and_then(|mut m| m.get_mut(&vk::Handle::as_raw(mem)).and_then(|r| r.placed.take()));
    if let Some((addr, len)) = ours {
        if flags.contains(vk::MemoryUnmapFlagsKHR::RESERVE_EXT) {
            reserve(addr, len);
        } else {
            // SAFETY: our own mapping.
            unsafe { libc::munmap(addr as *mut c_void, len) };
        }
        return vk::Result::SUCCESS;
    }
    // SAFETY: driver calls on a valid device.
    unsafe {
        if !info.is_null() && !dev.en.map_memory2_emulated {
            if let Some(f) = dev.f.unmap_memory2 {
                return f(dev.real, info);
            }
        }
        if let Some(f) = dev.f.unmap_memory {
            f(dev.real, mem);
        }
    }
    vk::Result::SUCCESS
}

pub unsafe extern "system" fn unmap_memory(h: vk::Device, mem: vk::DeviceMemory) {
    // SAFETY: h is ours.
    unsafe {
        if let Some(dev) = device(h) {
            let _ = unmap_common(dev, mem, vk::MemoryUnmapFlagsKHR::empty(), std::ptr::null());
        }
    }
}

pub unsafe extern "system" fn unmap_memory2(h: vk::Device, info: *const vk::MemoryUnmapInfoKHR) -> vk::Result {
    // SAFETY: h is ours, info valid.
    unsafe {
        let (Some(dev), Some(i)) = (device(h), info.as_ref()) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        unmap_common(dev, i.memory, i.flags, info)
    }
}

#[cfg(target_arch = "aarch64")]
fn sync_cache(addr: usize, len: usize, to_gpu: bool) {
    let ctr: u64;
    // SAFETY: reading CTR_EL0 is allowed at EL0 on Linux.
    unsafe { core::arch::asm!("mrs {0}, ctr_el0", out(reg) ctr) };
    let line = 4usize << ((ctr >> 16) & 0xf);
    let mut p = addr & !(line - 1);
    let end = addr + len;
    while p < end {
        // SAFETY: cache maintenance by VA on our own mapping.
        unsafe {
            if to_gpu {
                core::arch::asm!("dc cvac, {0}", in(reg) p);
            } else {
                core::arch::asm!("dc civac, {0}", in(reg) p);
            }
        }
        p += line;
    }
    // SAFETY: barrier only.
    unsafe { core::arch::asm!("dsb sy") };
}

#[cfg(not(target_arch = "aarch64"))]
fn sync_cache(_addr: usize, _len: usize, _to_gpu: bool) {}

unsafe fn sync_ranges(h: vk::Device, n: u32, ranges: *const vk::MappedMemoryRange, to_gpu: bool) -> vk::Result {
    // SAFETY: h is ours; ranges valid for n entries.
    unsafe {
        let Some(dev) = device(h) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let ranges = if ranges.is_null() || n == 0 { &[][..] } else { std::slice::from_raw_parts(ranges, n as usize) };
        let mut rest: Vec<vk::MappedMemoryRange> = Vec::new();
        {
            let recs = dev.mem.recs.lock().ok();
            for r in ranges {
                match recs.as_ref().and_then(|m| m.get(&vk::Handle::as_raw(r.memory))).and_then(|m| m.placed) {
                    Some((addr, len)) if r.offset < len as u64 => {
                        let size = if r.size == vk::WHOLE_SIZE || r.offset + r.size > len as u64 { len as u64 - r.offset } else { r.size };
                        sync_cache(addr + r.offset as usize, size as usize, to_gpu);
                    }
                    Some(_) => {}
                    None => rest.push(*r),
                }
            }
        }
        if rest.is_empty() {
            return vk::Result::SUCCESS;
        }
        let f = if to_gpu { dev.f.flush_ranges } else { dev.f.invalidate_ranges };
        match f {
            Some(f) => f(dev.real, rest.len() as u32, rest.as_ptr()),
            None => vk::Result::SUCCESS,
        }
    }
}

pub unsafe extern "system" fn flush_ranges(h: vk::Device, n: u32, r: *const vk::MappedMemoryRange) -> vk::Result {
    // SAFETY: forwarded.
    unsafe { sync_ranges(h, n, r, true) }
}

pub unsafe extern "system" fn invalidate_ranges(h: vk::Device, n: u32, r: *const vk::MappedMemoryRange) -> vk::Result {
    // SAFETY: forwarded.
    unsafe { sync_ranges(h, n, r, false) }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn import_type_choice() {
        let mut p = vk::PhysicalDeviceMemoryProperties { memory_type_count: 3, ..Default::default() };
        p.memory_types[0].property_flags = vk::MemoryPropertyFlags::DEVICE_LOCAL;
        p.memory_types[1].property_flags = vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_COHERENT;
        p.memory_types[2].property_flags =
            vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_COHERENT | vk::MemoryPropertyFlags::HOST_CACHED;
        assert_eq!(pick_import_type(&p, 2, 0b110), Some(2));
        assert_eq!(pick_import_type(&p, 1, 0b100), Some(2));
        assert_eq!(pick_import_type(&p, 2, 0b010), Some(1));
        assert_eq!(pick_import_type(&p, 1, 0b001), None);
    }

    #[cfg(target_arch = "aarch64")]
    #[test]
    fn cache_ops_run() {
        let v = vec![0u8; 8192];
        sync_cache(v.as_ptr() as usize, v.len(), true);
        sync_cache(v.as_ptr() as usize, v.len(), false);
    }
}
