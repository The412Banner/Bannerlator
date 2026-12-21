//! Turnip on KGSL: make zero-timeout timestamp waits real polls (port of banner/kgsl/banner_kgsl_poll.h).
//! KGSL reads IOCTL_KGSL_DEVICE_WAITTIMESTAMP_CTXTID with timeout 0 as "wait forever", so Mesa's
//! emulated-timeline garbage collection blocks inside vkQueueSubmit until the GPU catches up (measured
//! D3D12 demo 614 -> 4335 fps with the fix). The driver's ioctl GOT slots are pointed at kgsl_ioctl,
//! which answers exactly that case with READTIMESTAMP(RETIRED) + a wrap-safe compare.
//! BANNER_KGSL_POLL_FIX=0 = off.

use crate::log::{info, warning};
use std::ffi::{c_char, c_int, c_void, CStr};
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};

const WAITTIMESTAMP_CTXTID: u32 = 0x400c_0907; // _IOW(0x09, 0x07, 12 bytes)
const READTIMESTAMP_CTXTID: u32 = 0xc00c_0916; // _IOWR(0x09, 0x16, 12 bytes)
const TIMESTAMP_RETIRED: u32 = 2;

#[repr(C)]
struct WaitTs {
    context_id: u32,
    timestamp: u32,
    timeout: u32,
}

#[repr(C)]
struct ReadTs {
    context_id: u32,
    kind: u32,
    timestamp: u32,
}

fn set_errno(v: c_int) {
    // SAFETY: errno location of this thread.
    #[cfg(target_os = "android")]
    unsafe {
        *libc::__errno() = v
    };
    // SAFETY: errno location of this thread.
    #[cfg(not(target_os = "android"))]
    unsafe {
        *libc::__errno_location() = v
    };
}

type IoctlFn = unsafe extern "C" fn(c_int, c_int, ...) -> c_int;

static NEXT: AtomicUsize = AtomicUsize::new(0);
static SAID: AtomicBool = AtomicBool::new(false);

/// The ioctl the driver now calls. AAPCS64 passes variadic arguments like fixed ones on Linux, so this
/// fixed-argument definition matches the driver's `ioctl(fd, req, arg)` call.
unsafe extern "C" fn kgsl_ioctl(fd: c_int, req: c_int, arg: *mut c_void) -> c_int {
    let next = NEXT.load(Ordering::Acquire);
    if next == 0 {
        // SAFETY: plain libc ioctl.
        return unsafe { libc::ioctl(fd, req as _, arg) };
    }
    // SAFETY: next is the driver's previous ioctl target.
    let next: IoctlFn = unsafe { std::mem::transmute(next) };
    if req as u32 == WAITTIMESTAMP_CTXTID && !arg.is_null() {
        // SAFETY: the request's argument is a kgsl_device_waittimestamp_ctxtid.
        let w = unsafe { &*(arg as *const WaitTs) };
        if w.timeout == 0 {
            let mut r = ReadTs { context_id: w.context_id, kind: TIMESTAMP_RETIRED, timestamp: 0 };
            // SAFETY: READTIMESTAMP_CTXTID with its own argument struct.
            if unsafe { next(fd, READTIMESTAMP_CTXTID as c_int, &mut r as *mut ReadTs) } == 0 {
                if !SAID.swap(true, Ordering::Relaxed) {
                    info!("kgsl: zero-timeout timestamp wait answered as a poll (ctx {} ts {} retired {})",
                        w.context_id, w.timestamp, r.timestamp);
                }
                if r.timestamp.wrapping_sub(w.timestamp) as i32 >= 0 {
                    return 0;
                }
                set_errno(libc::ETIMEDOUT);
                return -1;
            }
        }
    }
    // SAFETY: forward unchanged.
    unsafe { next(fd, req, arg) }
}

#[repr(C)]
struct Dyn {
    tag: i64,
    val: u64,
}

#[repr(C)]
struct Rela {
    offset: u64,
    info: u64,
    addend: i64,
}

#[repr(C)]
struct Sym {
    name: u32,
    info: u8,
    other: u8,
    shndx: u16,
    value: u64,
    size: u64,
}

const DT_NULL: i64 = 0;
const DT_PLTRELSZ: i64 = 2;
const DT_STRTAB: i64 = 5;
const DT_SYMTAB: i64 = 6;
const DT_RELA: i64 = 7;
const DT_RELASZ: i64 = 8;
const DT_JMPREL: i64 = 23;
const R_AARCH64_GLOB_DAT: u32 = 1025;
const R_AARCH64_JUMP_SLOT: u32 = 1026;

struct Found {
    base: usize,
    phdr: *const libc::Elf64_Phdr,
    phnum: usize,
    name: String,
}

unsafe extern "C" fn find_cb(info: *mut libc::dl_phdr_info, _size: usize, data: *mut c_void) -> c_int {
    // SAFETY: data is our (&str, &mut Option<Found>, self base); info is valid during the callback.
    unsafe {
        let (want, out, self_base) = &mut *(data as *mut (&str, Option<Found>, usize));
        let i = &*info;
        if i.dlpi_name.is_null() || i.dlpi_addr as usize == *self_base {
            return 0;
        }
        let name = CStr::from_ptr(i.dlpi_name).to_string_lossy();
        let base = name.rsplit('/').next().unwrap_or("");
        if base != *want {
            return 0;
        }
        *out = Some(Found { base: i.dlpi_addr as usize, phdr: i.dlpi_phdr, phnum: i.dlpi_phnum as usize, name: name.into_owned() });
        1
    }
}

/// Point every ioctl GOT slot of the object at kgsl_ioctl; returns how many were changed.
unsafe fn hook(f: &Found) -> usize {
    let bias = f.base;
    // SAFETY: program headers of a loaded object.
    let phdrs = unsafe { std::slice::from_raw_parts(f.phdr, f.phnum) };
    let Some(dynph) = phdrs.iter().find(|p| p.p_type == libc::PT_DYNAMIC) else { return 0 };
    let relro = phdrs.iter().find(|p| p.p_type == libc::PT_GNU_RELRO);
    let fix = |v: u64| -> usize { if (v as usize) < bias { bias + v as usize } else { v as usize } };
    let (mut symtab, mut strtab) = (0usize, 0usize);
    let mut rel = [(0usize, 0usize); 2];
    let mut d = (bias + dynph.p_vaddr as usize) as *const Dyn;
    // SAFETY: walking the loaded dynamic section until DT_NULL.
    unsafe {
        while (*d).tag != DT_NULL {
            match (*d).tag {
                DT_SYMTAB => symtab = fix((*d).val),
                DT_STRTAB => strtab = fix((*d).val),
                DT_JMPREL => rel[0].0 = fix((*d).val),
                DT_PLTRELSZ => rel[0].1 = (*d).val as usize,
                DT_RELA => rel[1].0 = fix((*d).val),
                DT_RELASZ => rel[1].1 = (*d).val as usize,
                _ => {}
            }
            d = d.add(1);
        }
    }
    if symtab == 0 || strtab == 0 {
        return 0;
    }
    let page = crate::util::page_size();
    let mut n = 0;
    for (start, size) in rel {
        if start == 0 {
            continue;
        }
        let count = size / std::mem::size_of::<Rela>();
        for k in 0..count {
            // SAFETY: relocation table of the loaded object.
            unsafe {
                let r = &*((start as *const Rela).add(k));
                let ty = (r.info & 0xffff_ffff) as u32;
                if ty != R_AARCH64_JUMP_SLOT && ty != R_AARCH64_GLOB_DAT {
                    continue;
                }
                let si = (r.info >> 32) as usize;
                if si == 0 {
                    continue;
                }
                let sym = &*((symtab as *const Sym).add(si));
                let nm = CStr::from_ptr((strtab + sym.name as usize) as *const c_char);
                if nm.to_bytes() != b"ioctl" {
                    continue;
                }
                let slot = (bias + r.offset as usize) as *mut usize;
                if *slot == kgsl_ioctl as *const () as usize {
                    continue;
                }
                let pg = (slot as usize) & !(page - 1);
                if libc::mprotect(pg as *mut c_void, page, libc::PROT_READ | libc::PROT_WRITE) != 0 {
                    continue;
                }
                let _ = NEXT.compare_exchange(0, *slot, Ordering::AcqRel, Ordering::Acquire);
                std::ptr::write_volatile(slot, kgsl_ioctl as *const () as usize);
                std::sync::atomic::fence(Ordering::Release);
                if let Some(rr) = relro {
                    let lo = bias + rr.p_vaddr as usize;
                    if (slot as usize) >= lo && (slot as usize) < lo + rr.p_memsz as usize {
                        libc::mprotect(pg as *mut c_void, page, libc::PROT_READ);
                    }
                }
                n += 1;
            }
        }
    }
    n
}

/// Called once the driver underneath is known to be Turnip (it is loaded by then).
pub fn apply() {
    static DONE: AtomicBool = AtomicBool::new(false);
    if DONE.swap(true, Ordering::AcqRel) {
        return;
    }
    if !crate::env::get().kgsl_poll_fix {
        info!("kgsl: zero-timeout poll fix off (BANNER_KGSL_POLL_FIX=0)");
        return;
    }
    let Ok(name) = std::env::var("ADRENOTOOLS_DRIVER_NAME") else {
        info!("kgsl: zero-timeout poll fix not applied (no ADRENOTOOLS_DRIVER_NAME)");
        return;
    };
    let mut self_info: libc::Dl_info = unsafe { std::mem::zeroed() };
    // SAFETY: dladdr on one of our own functions.
    let self_base = if unsafe { libc::dladdr(apply as *const c_void, &mut self_info) } != 0 { self_info.dli_fbase as usize } else { 0 };
    let mut data: (&str, Option<Found>, usize) = (name.as_str(), None, self_base);
    // SAFETY: callback signature matches; data outlives the call.
    unsafe { libc::dl_iterate_phdr(Some(find_cb), &mut data as *mut _ as *mut c_void) };
    let Some(found) = data.1 else {
        warning!("kgsl: zero-timeout poll fix not applied ({name} not loaded)");
        return;
    };
    // SAFETY: found describes a loaded object.
    let n = unsafe { hook(&found) };
    info!("kgsl: zero-timeout poll fix {} ({}: {n} ioctl slot{})", if n > 0 { "on" } else { "not applied" }, found.name,
        if n == 1 { "" } else { "s" });
}
