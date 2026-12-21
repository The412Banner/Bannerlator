//! Vulkan driver capability probe for the Wayland path: port of the Classic driver_probe.c / driver_probe.h.
//!
//! `probe_driver` loads the given driver the way the compositor loads its own (adrenotools with the driver's
//! folder, file name and the app's native library folder; the system libvulkan for no path) but through a
//! PRIVATE handle and function table: the running compositor's instance and device are never touched, so the
//! probe can run before, beside or without a compositor. It measures in at most ~2 s what the Wayland runtime
//! depends on, destroys instance and device, and returns one JSON object (the same keys, order and value formats
//! as the Classic probe; Java's WaylandDriverProbe parses it). The library handle is kept and reused: a Vulkan
//! driver is never dlclose()d (its threads and thread-local state outlive the handle).
//!
//! Every wait is bounded (2 s), every VkResult is checked, a missing extension only produces `false`. Function
//! pointers are looked up one by one (raw `ash::vk` PFN types) so a command the driver lacks is a checked `None`,
//! never a call.
//!
//! JSON (keys present once the step that fills them ran; `error` says why the probe stopped early):
//! ok, driver_lib, native_lib_dir, loader, device_name, vendor_id, device_id, api_version, driver_version,
//! driver_version_raw, [driver_id, driver_name, driver_info], extensions{external_fence_fd, external_semaphore_fd,
//! external_memory_fd, external_memory_dma_buf, image_drm_format_modifier, android_external_memory_ahb,
//! global_priority, global_priority_query}, drm_modifiers, ahb_export, global_priority{ext, [allowed],
//! high_accepted, [refusal]}, ok, sync_fd_fence, sync_fd_semaphore, kgsl_zero_timeout_samples,
//! kgsl_zero_timeout_conclusive, kgsl_zero_timeout_bug, dmabuf_sync_file_ioctl, dmabuf_sync_file_errno,
//! dmabuf_sync_file_import, [device_leaked], probe_ms, error.

use ash::vk;
use ash::vk::Handle;
use std::ffi::{c_char, c_void, CStr, CString};
use std::sync::Mutex;

const PROBE_BUDGET_MS: i64 = 2000;
/// 2 s: no wait in here is longer.
const WAIT_BOUND_NS: u64 = 2_000_000_000;

/// linux/dma-buf.h `struct dma_buf_sync_file`.
#[repr(C)]
struct DmaBufSyncFile {
    flags: u32,
    fd: i32,
}
const DMA_BUF_SYNC_READ: u32 = 1;
const DMA_BUF_SYNC_WRITE: u32 = 2;
/// _IOWR('b', 2, struct dma_buf_sync_file)
const DMA_BUF_IOCTL_EXPORT_SYNC_FILE: u32 = 0xC008_6202;
/// _IOW('b', 3, struct dma_buf_sync_file)
const DMA_BUF_IOCTL_IMPORT_SYNC_FILE: u32 = 0x4008_6203;

/// adrenotools' ADRENOTOOLS_DRIVER_CUSTOM feature flag (priv.h).
#[cfg(target_os = "android")]
const ADRENOTOOLS_DRIVER_CUSTOM: i32 = 1;

// ---- the JSON writer ----------------------------------------------------------------------------------------

/// Same output as the C writer: no spaces, strings ASCII only ('?' for every control or non-ASCII byte, because
/// Java receives modified UTF-8), `"` and `\` escaped with a backslash, doubles as `%.2f`.
struct Jw {
    buf: String,
    first: bool,
}

impl Jw {
    fn new() -> Jw {
        Jw { buf: String::with_capacity(2048), first: true }
    }

    fn sep(&mut self) {
        if !self.first {
            self.buf.push(',');
        }
        self.first = false;
    }

    fn str_value(&mut self, s: Option<&[u8]>) {
        let Some(s) = s else {
            self.buf.push_str("null");
            return;
        };
        self.buf.push('"');
        for &b in s {
            if b == b'"' || b == b'\\' {
                self.buf.push('\\');
                self.buf.push(b as char);
            } else if !(0x20..0x7f).contains(&b) {
                self.buf.push('?');
            } else {
                self.buf.push(b as char);
            }
        }
        self.buf.push('"');
    }

    fn key(&mut self, key: &str) {
        self.sep();
        self.buf.push('"');
        self.buf.push_str(key);
        self.buf.push_str("\":");
    }

    fn str_b(&mut self, key: &str, s: Option<&[u8]>) {
        self.key(key);
        self.str_value(s);
    }

    fn str(&mut self, key: &str, s: Option<&str>) {
        self.str_b(key, s.map(str::as_bytes));
    }

    fn bool(&mut self, key: &str, v: bool) {
        self.key(key);
        self.buf.push_str(if v { "true" } else { "false" });
    }

    fn uint(&mut self, key: &str, v: u64) {
        self.key(key);
        self.buf.push_str(&v.to_string());
    }

    fn dbl(&mut self, key: &str, v: f64) {
        self.key(key);
        self.buf.push_str(&format!("{v:.2}"));
    }

    fn null(&mut self, key: &str) {
        self.key(key);
        self.buf.push_str("null");
    }

    fn open(&mut self, key: Option<&str>, c: char) {
        match key {
            Some(k) => self.key(k),
            None => self.sep(),
        }
        self.buf.push(c);
        self.first = true;
    }

    /// After a closed container the next item of the parent always needs a separator.
    fn close(&mut self, c: char) {
        self.buf.push(c);
        self.first = false;
    }
}

// ---- helpers ------------------------------------------------------------------------------------------------

fn now_us() -> i64 {
    (bwl_common::time::now_ns() / 1000) as i64
}

fn vk_result_name(r: vk::Result) -> &'static str {
    match r {
        vk::Result::SUCCESS => "VK_SUCCESS",
        vk::Result::NOT_READY => "VK_NOT_READY",
        vk::Result::TIMEOUT => "VK_TIMEOUT",
        vk::Result::INCOMPLETE => "VK_INCOMPLETE",
        vk::Result::ERROR_OUT_OF_HOST_MEMORY => "VK_ERROR_OUT_OF_HOST_MEMORY",
        vk::Result::ERROR_OUT_OF_DEVICE_MEMORY => "VK_ERROR_OUT_OF_DEVICE_MEMORY",
        vk::Result::ERROR_INITIALIZATION_FAILED => "VK_ERROR_INITIALIZATION_FAILED",
        vk::Result::ERROR_DEVICE_LOST => "VK_ERROR_DEVICE_LOST",
        vk::Result::ERROR_EXTENSION_NOT_PRESENT => "VK_ERROR_EXTENSION_NOT_PRESENT",
        vk::Result::ERROR_FEATURE_NOT_PRESENT => "VK_ERROR_FEATURE_NOT_PRESENT",
        vk::Result::ERROR_INCOMPATIBLE_DRIVER => "VK_ERROR_INCOMPATIBLE_DRIVER",
        vk::Result::ERROR_TOO_MANY_OBJECTS => "VK_ERROR_TOO_MANY_OBJECTS",
        vk::Result::ERROR_NOT_PERMITTED_KHR => "VK_ERROR_NOT_PERMITTED_KHR",
        vk::Result::ERROR_INVALID_EXTERNAL_HANDLE => "VK_ERROR_INVALID_EXTERNAL_HANDLE",
        _ => "VK_ERROR_<other>",
    }
}

fn errno_text(e: i32) -> String {
    match e {
        libc::ENOTTY => "ENOTTY".into(),
        libc::EINVAL => "EINVAL".into(),
        libc::EBADF => "EBADF".into(),
        libc::EPERM => "EPERM".into(),
        libc::EACCES => "EACCES".into(),
        libc::ENOSYS => "ENOSYS".into(),
        _ => format!("errno {e}"),
    }
}

fn last_errno() -> i32 {
    std::io::Error::last_os_error().raw_os_error().unwrap_or(0)
}

/// The bytes of a NUL-terminated C char array (up to the first NUL, or all of it).
fn c_bytes(a: &[c_char]) -> &[u8] {
    // SAFETY: c_char and u8 have the same size and alignment; the slice is borrowed for the same lifetime.
    let b = unsafe { std::slice::from_raw_parts(a.as_ptr().cast::<u8>(), a.len()) };
    match b.iter().position(|&c| c == 0) {
        Some(n) => &b[..n],
        None => b,
    }
}

fn has_ext(exts: &[vk::ExtensionProperties], name: &CStr) -> bool {
    exts.iter().any(|e| c_bytes(&e.extension_name) == name.to_bytes())
}

fn close_fd(fd: i32) {
    if fd >= 0 {
        // SAFETY: closes an fd this module owns.
        unsafe { libc::close(fd) };
    }
}

// ---- the driver library: opened once per path, kept -----------------------------------------------------------

struct ProbeLib {
    path: String,
    gipa: vk::PFN_vkGetInstanceProcAddr,
    loader: &'static str,
}

const MAX_LIBS: usize = 4;
static LIBS: Mutex<Vec<ProbeLib>> = Mutex::new(Vec::new());

/// The folder this library lives in = the app's native library folder, where adrenotools' hook libraries are
/// (the same hookLibDir the compositor passes; nativeLibDir from Java).
fn native_lib_dir() -> Option<Vec<u8>> {
    // SAFETY: Dl_info is plain data; zeroed is a valid initial state for dladdr to fill.
    let mut info: libc::Dl_info = unsafe { std::mem::zeroed() };
    let addr = probe_driver as *const () as *const c_void;
    // SAFETY: dladdr on the address of a function of this library, valid out pointer.
    if unsafe { libc::dladdr(addr, &mut info) } == 0 || info.dli_fname.is_null() {
        return None;
    }
    // SAFETY: dladdr returned a NUL-terminated file name owned by the dynamic linker.
    let f = unsafe { CStr::from_ptr(info.dli_fname) }.to_bytes();
    let slash = f.iter().rposition(|&c| c == b'/')?;
    Some(f[..slash].to_vec())
}

#[cfg(target_os = "android")]
fn open_adrenotools(tmp: &str, hook: &[u8], dir: &str, name: &str) -> *mut c_void {
    let (Ok(t), Ok(h), Ok(d), Ok(n)) = (CString::new(tmp), CString::new(hook), CString::new(dir), CString::new(name))
    else {
        return std::ptr::null_mut();
    };
    // SAFETY: NUL-terminated strings that outlive the call; no file redirect dir, no mapping handle.
    unsafe {
        crate::adrenotools_open_libvulkan(
            libc::RTLD_LOCAL | libc::RTLD_NOW,
            ADRENOTOOLS_DRIVER_CUSTOM,
            t.as_ptr(),
            h.as_ptr(),
            d.as_ptr(),
            n.as_ptr(),
            std::ptr::null(),
            std::ptr::null_mut(),
        )
    }
}

/// adrenotools exists only in the Android build; elsewhere the load fails like a refused driver.
#[cfg(not(target_os = "android"))]
fn open_adrenotools(_tmp: &str, _hook: &[u8], _dir: &str, _name: &str) -> *mut c_void {
    std::ptr::null_mut()
}

fn dlerror_text() -> String {
    // SAFETY: dlerror returns NULL or a NUL-terminated string valid until the next dl* call on this thread.
    let e = unsafe { libc::dlerror() };
    if e.is_null() {
        "unknown error".into()
    } else {
        // SAFETY: non-NULL, NUL-terminated (see above).
        unsafe { CStr::from_ptr(e) }.to_string_lossy().into_owned()
    }
}

/// Returns the library's vkGetInstanceProcAddr and how it was opened. Failures do not take a cache slot.
fn probe_lib_open(
    lib_path: Option<&str>,
    nld: Option<&[u8]>,
) -> Result<(vk::PFN_vkGetInstanceProcAddr, &'static str), String> {
    let key = lib_path.unwrap_or("");
    let mut libs = LIBS.lock().unwrap_or_else(|e| e.into_inner());
    if let Some(l) = libs.iter().find(|l| l.path == key) {
        return Ok((l.gipa, l.loader));
    }
    if libs.len() == MAX_LIBS {
        return Err("too many distinct drivers probed in this process".into());
    }
    let (handle, loader) = match lib_path {
        Some(path) => {
            let slash = match path.rfind('/') {
                Some(s) if s + 1 < path.len() => s,
                _ => return Err("driver path is not a /folder/file.so path".into()),
            };
            // vk_loader.c's layout: the folder with its trailing slash, the file name, a temp folder inside it.
            let dir = &path[..=slash];
            let tmpdir = format!("{dir}probe-temp");
            if let Ok(t) = CString::new(tmpdir.as_str()) {
                // SAFETY: NUL-terminated path; failure (exists, read-only) is ignored as in the C probe.
                unsafe { libc::mkdir(t.as_ptr(), 0o770) };
            }
            let Some(nld) = nld else {
                return Err("cannot locate the app's native library folder for adrenotools".into());
            };
            let h = open_adrenotools(&tmpdir, nld, dir, &path[slash + 1..]);
            if h.is_null() {
                return Err(format!("adrenotools_open_libvulkan failed for {path}"));
            }
            (h, "adrenotools")
        }
        None => {
            // SAFETY: plain dlopen of the platform loader with a NUL-terminated name.
            let h = unsafe { libc::dlopen(c"libvulkan.so".as_ptr(), libc::RTLD_LOCAL | libc::RTLD_NOW) };
            if h.is_null() {
                return Err(format!("dlopen(libvulkan.so) failed: {}", dlerror_text()));
            }
            (h, "system")
        }
    };
    // SAFETY: dlsym on a live handle (never closed) with a NUL-terminated name.
    let sym = unsafe { libc::dlsym(handle, c"vkGetInstanceProcAddr".as_ptr()) };
    if sym.is_null() {
        return Err("the library has no vkGetInstanceProcAddr".into());
    }
    // SAFETY: the exported vkGetInstanceProcAddr has exactly this signature (Vulkan ABI).
    let gipa = unsafe { std::mem::transmute::<*mut c_void, vk::PFN_vkGetInstanceProcAddr>(sym) };
    libs.push(ProbeLib { path: key.to_string(), gipa, loader });
    Ok((gipa, loader))
}

// ---- the private function table ---------------------------------------------------------------------------

#[derive(Default)]
struct Vkt {
    create_instance: Option<vk::PFN_vkCreateInstance>,
    enumerate_instance_version: Option<vk::PFN_vkEnumerateInstanceVersion>,
    destroy_instance: Option<vk::PFN_vkDestroyInstance>,
    enumerate_physical_devices: Option<vk::PFN_vkEnumeratePhysicalDevices>,
    get_physical_device_properties: Option<vk::PFN_vkGetPhysicalDeviceProperties>,
    get_physical_device_properties2: Option<vk::PFN_vkGetPhysicalDeviceProperties2>,
    get_physical_device_queue_family_properties: Option<vk::PFN_vkGetPhysicalDeviceQueueFamilyProperties>,
    get_physical_device_queue_family_properties2: Option<vk::PFN_vkGetPhysicalDeviceQueueFamilyProperties2>,
    enumerate_device_extension_properties: Option<vk::PFN_vkEnumerateDeviceExtensionProperties>,
    get_physical_device_memory_properties: Option<vk::PFN_vkGetPhysicalDeviceMemoryProperties>,
    create_device: Option<vk::PFN_vkCreateDevice>,
    get_device_proc_addr: Option<vk::PFN_vkGetDeviceProcAddr>,
    destroy_device: Option<vk::PFN_vkDestroyDevice>,
    get_device_queue: Option<vk::PFN_vkGetDeviceQueue>,
    create_fence: Option<vk::PFN_vkCreateFence>,
    destroy_fence: Option<vk::PFN_vkDestroyFence>,
    reset_fences: Option<vk::PFN_vkResetFences>,
    wait_for_fences: Option<vk::PFN_vkWaitForFences>,
    create_semaphore: Option<vk::PFN_vkCreateSemaphore>,
    destroy_semaphore: Option<vk::PFN_vkDestroySemaphore>,
    queue_submit: Option<vk::PFN_vkQueueSubmit>,
    device_wait_idle: Option<vk::PFN_vkDeviceWaitIdle>,
    create_command_pool: Option<vk::PFN_vkCreateCommandPool>,
    destroy_command_pool: Option<vk::PFN_vkDestroyCommandPool>,
    allocate_command_buffers: Option<vk::PFN_vkAllocateCommandBuffers>,
    begin_command_buffer: Option<vk::PFN_vkBeginCommandBuffer>,
    end_command_buffer: Option<vk::PFN_vkEndCommandBuffer>,
    cmd_fill_buffer: Option<vk::PFN_vkCmdFillBuffer>,
    create_buffer: Option<vk::PFN_vkCreateBuffer>,
    destroy_buffer: Option<vk::PFN_vkDestroyBuffer>,
    get_buffer_memory_requirements: Option<vk::PFN_vkGetBufferMemoryRequirements>,
    allocate_memory: Option<vk::PFN_vkAllocateMemory>,
    free_memory: Option<vk::PFN_vkFreeMemory>,
    bind_buffer_memory: Option<vk::PFN_vkBindBufferMemory>,
    get_fence_fd_khr: Option<vk::PFN_vkGetFenceFdKHR>,
    get_semaphore_fd_khr: Option<vk::PFN_vkGetSemaphoreFdKHR>,
    get_memory_fd_khr: Option<vk::PFN_vkGetMemoryFdKHR>,
}

/// Look up one command through a vk*ProcAddr function. The target PFN type comes from the field it is stored
/// in; the name decides which command that is.
macro_rules! load_fn {
    ($proc_addr:expr, $handle:expr, $name:literal) => {{
        let f = $proc_addr;
        // SAFETY: vk*ProcAddr with a live (or null for globals) handle and a NUL-terminated name; the returned
        // pointer is the named command, whose signature is the PFN type it is transmuted into.
        unsafe { f($handle, concat!($name, "\0").as_ptr().cast::<c_char>()).map(|p| std::mem::transmute(p)) }
    }};
}

/// Call a command that returns VkResult; a missing command reads as VK_ERROR_INITIALIZATION_FAILED.
macro_rules! vkr {
    ($f:expr $(, $a:expr)*) => {
        match $f {
            // SAFETY: the pointer came from the driver for this command; every argument is a live handle or a
            // pointer to a properly initialised (s_type set) structure that outlives the call.
            Some(f) => unsafe { f($($a),*) },
            None => vk::Result::ERROR_INITIALIZATION_FAILED,
        }
    };
}

/// Call a command that returns nothing; a missing command is skipped.
macro_rules! vkv {
    ($f:expr $(, $a:expr)*) => {
        if let Some(f) = $f {
            // SAFETY: as in vkr!.
            unsafe { f($($a),*) };
        }
    };
}

// ---- the probe ----------------------------------------------------------------------------------------------

struct Probe {
    vk: Vkt,
    inst: vk::Instance,
    pd: vk::PhysicalDevice,
    dev: vk::Device,
    queue: vk::Queue,
    qfam: u32,
    mem: vk::PhysicalDeviceMemoryProperties,
    t0_us: i64,
    /// Every fence so far signalled: the device may be waited idle and destroyed.
    gpu_ok: bool,
    err: String,
}

impl Probe {
    fn past_budget(&self) -> bool {
        (now_us() - self.t0_us) / 1000 > PROBE_BUDGET_MS
    }

    /// The first error wins.
    fn set_err(&mut self, msg: String) {
        if self.err.is_empty() {
            self.err = msg;
        }
    }

    /// A fence wait with the probe's bound. 1 = signalled, 0 = not within the bound (gpu_ok drops: the device
    /// is then left alone, never waited idle), -1 = error.
    fn wait_fence(&mut self, f: vk::Fence) -> i32 {
        let r = vkr!(self.vk.wait_for_fences, self.dev, 1, &f, vk::TRUE, WAIT_BOUND_NS);
        if r == vk::Result::SUCCESS {
            return 1;
        }
        self.gpu_ok = false;
        if r == vk::Result::TIMEOUT {
            self.set_err("the GPU did not finish the probe's work within 2 s".into());
            return 0;
        }
        self.set_err(format!("vkWaitForFences: {}", vk_result_name(r)));
        -1
    }

    fn pick_memory_type(&self, bits: u32, want: vk::MemoryPropertyFlags) -> Option<u32> {
        let n = (self.mem.memory_type_count as usize).min(vk::MAX_MEMORY_TYPES);
        let types = &self.mem.memory_types[..n];
        let fits = |i: usize| bits & (1u32 << i) != 0;
        (0..n)
            .find(|&i| fits(i) && types[i].property_flags.contains(want))
            .or_else(|| (0..n).find(|&i| fits(i)))
            .map(|i| i as u32)
    }

    /// A device-local buffer for the GPU workload and the dma-buf export. `external` = add the DMA_BUF handle
    /// type (export). Err = a VkResult name or "no memory type".
    fn make_buffer(&self, size: vk::DeviceSize, external: bool) -> Result<(vk::Buffer, vk::DeviceMemory), &'static str> {
        let embci = vk::ExternalMemoryBufferCreateInfo {
            handle_types: vk::ExternalMemoryHandleTypeFlags::DMA_BUF_EXT,
            ..Default::default()
        };
        let bci = vk::BufferCreateInfo {
            p_next: if external { (&embci as *const vk::ExternalMemoryBufferCreateInfo).cast() } else { std::ptr::null() },
            size,
            usage: vk::BufferUsageFlags::TRANSFER_DST,
            sharing_mode: vk::SharingMode::EXCLUSIVE,
            ..Default::default()
        };
        let mut buf = vk::Buffer::null();
        let r = vkr!(self.vk.create_buffer, self.dev, &bci, std::ptr::null(), &mut buf);
        if r != vk::Result::SUCCESS {
            return Err(vk_result_name(r));
        }
        let mut req = vk::MemoryRequirements::default();
        vkv!(self.vk.get_buffer_memory_requirements, self.dev, buf, &mut req);
        let Some(type_index) = self.pick_memory_type(req.memory_type_bits, vk::MemoryPropertyFlags::DEVICE_LOCAL) else {
            vkv!(self.vk.destroy_buffer, self.dev, buf, std::ptr::null());
            return Err("no memory type");
        };
        let emai = vk::ExportMemoryAllocateInfo {
            handle_types: vk::ExternalMemoryHandleTypeFlags::DMA_BUF_EXT,
            ..Default::default()
        };
        let mai = vk::MemoryAllocateInfo {
            p_next: if external { (&emai as *const vk::ExportMemoryAllocateInfo).cast() } else { std::ptr::null() },
            allocation_size: req.size,
            memory_type_index: type_index,
            ..Default::default()
        };
        let mut mem = vk::DeviceMemory::null();
        let r = vkr!(self.vk.allocate_memory, self.dev, &mai, std::ptr::null(), &mut mem);
        if r != vk::Result::SUCCESS {
            vkv!(self.vk.destroy_buffer, self.dev, buf, std::ptr::null());
            return Err(vk_result_name(r));
        }
        let r = vkr!(self.vk.bind_buffer_memory, self.dev, buf, mem, 0);
        if r != vk::Result::SUCCESS {
            vkv!(self.vk.free_memory, self.dev, mem, std::ptr::null());
            vkv!(self.vk.destroy_buffer, self.dev, buf, std::ptr::null());
            return Err(vk_result_name(r));
        }
        Ok((buf, mem))
    }

    /// sync_fd_fence: a signalled fence (empty submit) exports as a SYNC_FD. Returns the exported fd (-1 when
    /// the driver reported "already signalled" with no fd, or on failure) for the dma-buf import test.
    fn test_fence_fd(&mut self, j: &mut Jw) -> i32 {
        let Some(get_fence_fd) = self.vk.get_fence_fd_khr else {
            j.bool("sync_fd_fence", false);
            return -1;
        };
        let efci = vk::ExportFenceCreateInfo {
            handle_types: vk::ExternalFenceHandleTypeFlags::SYNC_FD,
            ..Default::default()
        };
        let fci = vk::FenceCreateInfo { p_next: (&efci as *const vk::ExportFenceCreateInfo).cast(), ..Default::default() };
        let mut f = vk::Fence::null();
        let r = vkr!(self.vk.create_fence, self.dev, &fci, std::ptr::null(), &mut f);
        if r != vk::Result::SUCCESS {
            j.bool("sync_fd_fence", false);
            j.str("sync_fd_fence_error", Some(vk_result_name(r)));
            return -1;
        }
        let mut ok = false;
        let mut out_fd = -1;
        let r = vkr!(self.vk.queue_submit, self.queue, 0, std::ptr::null(), f);
        if r != vk::Result::SUCCESS {
            j.str("sync_fd_fence_error", Some(vk_result_name(r)));
        } else if self.wait_fence(f) == 1 {
            let gi = vk::FenceGetFdInfoKHR {
                fence: f,
                handle_type: vk::ExternalFenceHandleTypeFlags::SYNC_FD,
                ..Default::default()
            };
            let mut fd = -1;
            // SAFETY: the driver's vkGetFenceFdKHR with a valid info struct and out pointer.
            let r = unsafe { get_fence_fd(self.dev, &gi, &mut fd) };
            if r == vk::Result::SUCCESS {
                ok = true;
                out_fd = fd;
            } else {
                j.str("sync_fd_fence_error", Some(vk_result_name(r)));
            }
        }
        j.bool("sync_fd_fence", ok);
        if self.gpu_ok {
            vkv!(self.vk.destroy_fence, self.dev, f, std::ptr::null());
        }
        out_fd
    }

    /// sync_fd_semaphore: a semaphore signalled by an (otherwise empty) submit exports as a SYNC_FD.
    fn test_semaphore_fd(&mut self, j: &mut Jw) {
        let Some(get_sem_fd) = self.vk.get_semaphore_fd_khr else {
            j.bool("sync_fd_semaphore", false);
            return;
        };
        let esci = vk::ExportSemaphoreCreateInfo {
            handle_types: vk::ExternalSemaphoreHandleTypeFlags::SYNC_FD,
            ..Default::default()
        };
        let sci = vk::SemaphoreCreateInfo {
            p_next: (&esci as *const vk::ExportSemaphoreCreateInfo).cast(),
            ..Default::default()
        };
        let mut s = vk::Semaphore::null();
        let r = vkr!(self.vk.create_semaphore, self.dev, &sci, std::ptr::null(), &mut s);
        if r != vk::Result::SUCCESS {
            j.bool("sync_fd_semaphore", false);
            j.str("sync_fd_semaphore_error", Some(vk_result_name(r)));
            return;
        }
        let fci = vk::FenceCreateInfo::default();
        let mut f = vk::Fence::null();
        let mut ok = false;
        if vkr!(self.vk.create_fence, self.dev, &fci, std::ptr::null(), &mut f) == vk::Result::SUCCESS {
            let si = vk::SubmitInfo { signal_semaphore_count: 1, p_signal_semaphores: &s, ..Default::default() };
            let r = vkr!(self.vk.queue_submit, self.queue, 1, &si, f);
            if r != vk::Result::SUCCESS {
                j.str("sync_fd_semaphore_error", Some(vk_result_name(r)));
            } else if self.wait_fence(f) == 1 {
                let gi = vk::SemaphoreGetFdInfoKHR {
                    semaphore: s,
                    handle_type: vk::ExternalSemaphoreHandleTypeFlags::SYNC_FD,
                    ..Default::default()
                };
                let mut fd = -1;
                // SAFETY: the driver's vkGetSemaphoreFdKHR with a valid info struct and out pointer.
                let r = unsafe { get_sem_fd(self.dev, &gi, &mut fd) };
                if r == vk::Result::SUCCESS {
                    ok = true;
                    close_fd(fd);
                } else {
                    j.str("sync_fd_semaphore_error", Some(vk_result_name(r)));
                }
            }
            if self.gpu_ok {
                vkv!(self.vk.destroy_fence, self.dev, f, std::ptr::null());
            }
        }
        j.bool("sync_fd_semaphore", ok);
        if self.gpu_ok {
            vkv!(self.vk.destroy_semaphore, self.dev, s, std::ptr::null());
        }
    }

    /// kgsl_zero_timeout_bug: time vkWaitForFences(timeout 0) right after submitting real GPU work. Correct:
    /// VK_TIMEOUT at once. The KGSL "poll" bug: the call blocks until the work is done and answers VK_SUCCESS.
    /// A sample where the work had already finished (VK_SUCCESS in under 1 ms) says nothing: the batch is
    /// doubled and tried again.
    fn test_zero_timeout(&mut self, j: &mut Jw) {
        let (buf, mem) = match self.make_buffer(32 << 20, false) {
            Ok(b) => b,
            Err(_) => match self.make_buffer(8 << 20, false) {
                Ok(b) => b,
                Err(why) => {
                    j.str("kgsl_zero_timeout_error", Some(why));
                    return;
                }
            },
        };
        let pci = vk::CommandPoolCreateInfo {
            flags: vk::CommandPoolCreateFlags::RESET_COMMAND_BUFFER,
            queue_family_index: self.qfam,
            ..Default::default()
        };
        let mut pool = vk::CommandPool::null();
        let mut cmd = vk::CommandBuffer::null();
        let mut f = vk::Fence::null();
        let mut r = vkr!(self.vk.create_command_pool, self.dev, &pci, std::ptr::null(), &mut pool);
        if r == vk::Result::SUCCESS {
            let cai = vk::CommandBufferAllocateInfo {
                command_pool: pool,
                level: vk::CommandBufferLevel::PRIMARY,
                command_buffer_count: 1,
                ..Default::default()
            };
            r = vkr!(self.vk.allocate_command_buffers, self.dev, &cai, &mut cmd);
        }
        if r == vk::Result::SUCCESS {
            let fci = vk::FenceCreateInfo::default();
            r = vkr!(self.vk.create_fence, self.dev, &fci, std::ptr::null(), &mut f);
        }
        if r != vk::Result::SUCCESS {
            j.str("kgsl_zero_timeout_error", Some(vk_result_name(r)));
        } else {
            self.zero_timeout_samples(j, buf, cmd, f);
        }
        if self.gpu_ok {
            if f.as_raw() != 0 {
                vkv!(self.vk.destroy_fence, self.dev, f, std::ptr::null());
            }
            if pool.as_raw() != 0 {
                vkv!(self.vk.destroy_command_pool, self.dev, pool, std::ptr::null());
            }
            vkv!(self.vk.destroy_buffer, self.dev, buf, std::ptr::null());
            vkv!(self.vk.free_memory, self.dev, mem, std::ptr::null());
        }
    }

    fn zero_timeout_samples(&mut self, j: &mut Jw, buf: vk::Buffer, cmd: vk::CommandBuffer, f: vk::Fence) {
        // 16 x 32 MB = 512 MB of writes: ~10 ms on an Adreno 750, longer on anything older.
        let mut fills: u32 = 16;
        let (mut yes, mut no, mut conclusive, mut tries) = (0u32, 0u32, 0u32, 0u32);
        j.open(Some("kgsl_zero_timeout_samples"), '[');
        while conclusive < 3 && tries < 6 && !self.past_budget() && self.gpu_ok {
            tries += 1;
            let bi = vk::CommandBufferBeginInfo { flags: vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT, ..Default::default() };
            if vkr!(self.vk.reset_fences, self.dev, 1, &f) != vk::Result::SUCCESS
                || vkr!(self.vk.begin_command_buffer, cmd, &bi) != vk::Result::SUCCESS
            {
                break;
            }
            for i in 0..fills {
                vkv!(self.vk.cmd_fill_buffer, cmd, buf, 0, vk::WHOLE_SIZE, 0x0102_0304u32.wrapping_add(i));
            }
            if vkr!(self.vk.end_command_buffer, cmd) != vk::Result::SUCCESS {
                break;
            }
            let si = vk::SubmitInfo { command_buffer_count: 1, p_command_buffers: &cmd, ..Default::default() };
            let r = vkr!(self.vk.queue_submit, self.queue, 1, &si, f);
            if r != vk::Result::SUCCESS {
                j.close(']');
                j.str("kgsl_zero_timeout_error", Some(vk_result_name(r)));
                return;
            }
            let t1 = now_us();
            // The measurement itself: a zero-timeout query, which a KGSL Turnip with the bug turns into a wait.
            let zr = vkr!(self.vk.wait_for_fences, self.dev, 1, &f, vk::TRUE, 0);
            let t2 = now_us();
            let done = self.wait_fence(f); // bounded; the device is never left with the probe's work pending
            let t3 = now_us();
            let call_ms = (t2 - t1) as f64 / 1000.0;
            let gpu_ms = (t3 - t1) as f64 / 1000.0;
            let verdict = if zr == vk::Result::TIMEOUT {
                no += 1;
                conclusive += 1;
                "correct"
            } else if zr == vk::Result::SUCCESS && call_ms >= 1.0 {
                yes += 1;
                conclusive += 1;
                "blocked"
            } else if zr == vk::Result::SUCCESS {
                if fills < 256 {
                    fills *= 2;
                }
                "inconclusive (work already done)"
            } else {
                "error"
            };
            j.open(None, '{');
            j.str("result", Some(vk_result_name(zr)));
            j.dbl("call_ms", call_ms);
            j.dbl("gpu_ms", gpu_ms);
            j.uint("fills", fills as u64);
            j.str("verdict", Some(verdict));
            j.close('}');
            if done != 1 {
                break;
            }
            if zr != vk::Result::TIMEOUT && zr != vk::Result::SUCCESS {
                break;
            }
        }
        j.close(']');
        j.uint("kgsl_zero_timeout_conclusive", conclusive as u64);
        if conclusive > 0 {
            j.bool("kgsl_zero_timeout_bug", yes > no);
        } else {
            j.null("kgsl_zero_timeout_bug");
        }
    }

    /// dmabuf_sync_file_ioctl: export a small allocation as a dma-buf and try the sync_file ioctls on it. The
    /// import test needs a sync_file to import: the fence fd from test_fence_fd (consumed and closed here).
    fn test_dmabuf_ioctls(&mut self, j: &mut Jw, has_mem_fd: bool, has_dma_buf: bool, fence_fd: i32) {
        let get_memory_fd = match self.vk.get_memory_fd_khr {
            Some(g) if has_mem_fd && has_dma_buf => g,
            _ => {
                j.bool("dmabuf_sync_file_ioctl", false);
                j.bool("dmabuf_sync_file_import", false);
                j.str("dmabuf_sync_file_errno", Some("no dma-buf export on this driver"));
                close_fd(fence_fd);
                return;
            }
        };
        let (buf, mem) = match self.make_buffer(4096, true) {
            Ok(b) => b,
            Err(why) => {
                j.bool("dmabuf_sync_file_ioctl", false);
                j.bool("dmabuf_sync_file_import", false);
                j.str("dmabuf_sync_file_errno", Some(why));
                close_fd(fence_fd);
                return;
            }
        };
        let gi = vk::MemoryGetFdInfoKHR {
            memory: mem,
            handle_type: vk::ExternalMemoryHandleTypeFlags::DMA_BUF_EXT,
            ..Default::default()
        };
        let mut dmabuf = -1;
        // SAFETY: the driver's vkGetMemoryFdKHR with a valid info struct and out pointer.
        let r = unsafe { get_memory_fd(self.dev, &gi, &mut dmabuf) };
        if r != vk::Result::SUCCESS || dmabuf < 0 {
            j.bool("dmabuf_sync_file_ioctl", false);
            j.bool("dmabuf_sync_file_import", false);
            j.str("dmabuf_sync_file_errno", Some(vk_result_name(r)));
        } else {
            let mut exp = DmaBufSyncFile { flags: DMA_BUF_SYNC_READ, fd: -1 };
            // SAFETY: DMA_BUF_IOCTL_EXPORT_SYNC_FILE on our own dma-buf fd with a properly sized struct.
            let export_ok = unsafe { libc::ioctl(dmabuf, DMA_BUF_IOCTL_EXPORT_SYNC_FILE as _, &mut exp) } == 0;
            let export_errno = last_errno();
            if export_ok {
                close_fd(exp.fd);
            }
            j.bool("dmabuf_sync_file_ioctl", export_ok);
            if !export_ok {
                j.str("dmabuf_sync_file_errno", Some(errno_text(export_errno).as_str()));
            }
            if fence_fd >= 0 {
                let mut imp = DmaBufSyncFile { flags: DMA_BUF_SYNC_WRITE, fd: fence_fd };
                // SAFETY: DMA_BUF_IOCTL_IMPORT_SYNC_FILE on our own dma-buf fd; the kernel only reads the fence fd.
                let import_ok = unsafe { libc::ioctl(dmabuf, DMA_BUF_IOCTL_IMPORT_SYNC_FILE as _, &mut imp) } == 0;
                let import_errno = last_errno();
                j.bool("dmabuf_sync_file_import", import_ok);
                if !import_ok {
                    j.str("dmabuf_sync_file_import_errno", Some(errno_text(import_errno).as_str()));
                }
            } else {
                j.null("dmabuf_sync_file_import"); // no sync_fd fence to import: untested
            }
            close_fd(dmabuf);
        }
        close_fd(fence_fd);
        vkv!(self.vk.destroy_buffer, self.dev, buf, std::ptr::null());
        vkv!(self.vk.free_memory, self.dev, mem, std::ptr::null());
    }
}

fn priority_name(p: vk::QueueGlobalPriorityKHR) -> &'static str {
    match p {
        vk::QueueGlobalPriorityKHR::LOW => "low",
        vk::QueueGlobalPriorityKHR::MEDIUM => "medium",
        vk::QueueGlobalPriorityKHR::HIGH => "high",
        vk::QueueGlobalPriorityKHR::REALTIME => "realtime",
        _ => "other",
    }
}

fn version_text(v: u32) -> String {
    format!("{}.{}.{}", vk::api_version_major(v), vk::api_version_minor(v), vk::api_version_patch(v))
}

/// Everything up to and including the measurements. Returns whether instance + device came up (`ok`).
fn run(p: &mut Probe, j: &mut Jw, lib_path: Option<&str>, nld: Option<&[u8]>) -> bool {
    let (gipa, loader) = match probe_lib_open(lib_path, nld) {
        Ok(l) => l,
        Err(e) => {
            p.set_err(e);
            return false;
        }
    };
    j.str("loader", Some(loader));
    let null_inst = vk::Instance::null();
    p.vk.create_instance = load_fn!(gipa, null_inst, "vkCreateInstance");
    p.vk.enumerate_instance_version = load_fn!(gipa, null_inst, "vkEnumerateInstanceVersion");
    if p.vk.create_instance.is_none() {
        p.set_err("no vkCreateInstance".into());
        return false;
    }

    // The instance: 1.3 like the compositor's, capped at what the loader reports. No surface extensions - the
    // probe never presents.
    let mut loader_version = vk::API_VERSION_1_0;
    if p.vk.enumerate_instance_version.is_some() {
        let _ = vkr!(p.vk.enumerate_instance_version, &mut loader_version);
    }
    let api = if loader_version >= vk::API_VERSION_1_3 {
        vk::API_VERSION_1_3
    } else if loader_version >= vk::API_VERSION_1_1 {
        loader_version
    } else {
        vk::API_VERSION_1_0
    };
    let app = vk::ApplicationInfo {
        p_application_name: c"banner-driver-probe".as_ptr(),
        api_version: api,
        ..Default::default()
    };
    let ici = vk::InstanceCreateInfo { p_application_info: &app, ..Default::default() };
    let r = vkr!(p.vk.create_instance, &ici, std::ptr::null(), &mut p.inst);
    if r != vk::Result::SUCCESS {
        p.inst = vk::Instance::null();
        p.set_err(format!("vkCreateInstance: {}", vk_result_name(r)));
        return false;
    }
    let inst = p.inst;
    p.vk.destroy_instance = load_fn!(gipa, inst, "vkDestroyInstance");
    p.vk.enumerate_physical_devices = load_fn!(gipa, inst, "vkEnumeratePhysicalDevices");
    p.vk.get_physical_device_properties = load_fn!(gipa, inst, "vkGetPhysicalDeviceProperties");
    p.vk.get_physical_device_properties2 = load_fn!(gipa, inst, "vkGetPhysicalDeviceProperties2");
    p.vk.get_physical_device_queue_family_properties = load_fn!(gipa, inst, "vkGetPhysicalDeviceQueueFamilyProperties");
    p.vk.get_physical_device_queue_family_properties2 =
        load_fn!(gipa, inst, "vkGetPhysicalDeviceQueueFamilyProperties2");
    p.vk.enumerate_device_extension_properties = load_fn!(gipa, inst, "vkEnumerateDeviceExtensionProperties");
    p.vk.get_physical_device_memory_properties = load_fn!(gipa, inst, "vkGetPhysicalDeviceMemoryProperties");
    p.vk.create_device = load_fn!(gipa, inst, "vkCreateDevice");
    p.vk.get_device_proc_addr = load_fn!(gipa, inst, "vkGetDeviceProcAddr");
    let Some(gdpa) = p.vk.get_device_proc_addr else {
        p.set_err("instance entry points missing".into());
        return false;
    };
    if p.vk.enumerate_physical_devices.is_none()
        || p.vk.get_physical_device_properties.is_none()
        || p.vk.create_device.is_none()
        || p.vk.enumerate_device_extension_properties.is_none()
        || p.vk.get_physical_device_memory_properties.is_none()
        || p.vk.get_physical_device_queue_family_properties.is_none()
    {
        p.set_err("instance entry points missing".into());
        return false;
    }

    let mut npd: u32 = 0;
    let _ = vkr!(p.vk.enumerate_physical_devices, inst, &mut npd, std::ptr::null_mut());
    let mut pds = [vk::PhysicalDevice::null(); 8];
    npd = npd.min(8);
    if npd == 0 {
        p.set_err("no physical devices".into());
        return false;
    }
    let _ = vkr!(p.vk.enumerate_physical_devices, inst, &mut npd, pds.as_mut_ptr());
    npd = npd.min(8);
    p.pd = vk::PhysicalDevice::null();
    'devices: for &pd in &pds[..npd as usize] {
        let mut nq: u32 = 0;
        vkv!(p.vk.get_physical_device_queue_family_properties, pd, &mut nq, std::ptr::null_mut());
        let mut qs = [vk::QueueFamilyProperties::default(); 16];
        nq = nq.min(16);
        vkv!(p.vk.get_physical_device_queue_family_properties, pd, &mut nq, qs.as_mut_ptr());
        for (q, fam) in qs.iter().enumerate().take(nq.min(16) as usize) {
            if fam.queue_flags.contains(vk::QueueFlags::GRAPHICS) {
                p.pd = pd;
                p.qfam = q as u32;
                break 'devices;
            }
        }
    }
    if p.pd.as_raw() == 0 {
        p.set_err("no graphics queue".into());
        return false;
    }

    // Identity.
    let mut props = vk::PhysicalDeviceProperties::default();
    vkv!(p.vk.get_physical_device_properties, p.pd, &mut props);
    vkv!(p.vk.get_physical_device_memory_properties, p.pd, &mut p.mem);
    j.str_b("device_name", Some(c_bytes(&props.device_name)));
    j.uint("vendor_id", props.vendor_id as u64);
    j.uint("device_id", props.device_id as u64);
    j.str("api_version", Some(version_text(props.api_version).as_str()));
    j.str("driver_version", Some(version_text(props.driver_version).as_str()));
    j.uint("driver_version_raw", props.driver_version as u64);

    let mut ne: u32 = 0;
    let _ = vkr!(p.vk.enumerate_device_extension_properties, p.pd, std::ptr::null(), &mut ne, std::ptr::null_mut());
    let mut exts = vec![vk::ExtensionProperties::default(); ne.max(1) as usize];
    if vkr!(p.vk.enumerate_device_extension_properties, p.pd, std::ptr::null(), &mut ne, exts.as_mut_ptr())
        != vk::Result::SUCCESS
    {
        ne = 0;
    }
    exts.truncate((ne as usize).min(exts.len()));
    let has_fence_fd = has_ext(&exts, c"VK_KHR_external_fence_fd");
    let has_sem_fd = has_ext(&exts, c"VK_KHR_external_semaphore_fd");
    let has_mem_fd = has_ext(&exts, c"VK_KHR_external_memory_fd");
    let has_dma_buf = has_ext(&exts, c"VK_EXT_external_memory_dma_buf");
    let has_modifiers = has_ext(&exts, c"VK_EXT_image_drm_format_modifier");
    let has_ahb = has_ext(&exts, c"VK_ANDROID_external_memory_android_hardware_buffer");
    let has_driver_props = props.api_version >= vk::API_VERSION_1_2 || has_ext(&exts, c"VK_KHR_driver_properties");
    let gp_ext: Option<&'static CStr> = if has_ext(&exts, c"VK_KHR_global_priority") {
        Some(c"VK_KHR_global_priority")
    } else if has_ext(&exts, c"VK_EXT_global_priority") {
        Some(c"VK_EXT_global_priority")
    } else {
        None
    };
    let gp_name = gp_ext.and_then(|e| e.to_str().ok());
    let has_gp_query = has_ext(&exts, c"VK_EXT_global_priority_query");
    drop(exts);

    if has_driver_props && p.vk.get_physical_device_properties2.is_some() && api >= vk::API_VERSION_1_1 {
        let mut dp = vk::PhysicalDeviceDriverProperties::default();
        let mut p2 = vk::PhysicalDeviceProperties2 {
            p_next: (&mut dp as *mut vk::PhysicalDeviceDriverProperties).cast(),
            ..Default::default()
        };
        vkv!(p.vk.get_physical_device_properties2, p.pd, &mut p2);
        j.uint("driver_id", dp.driver_id.as_raw() as u32 as u64);
        j.str_b("driver_name", Some(c_bytes(&dp.driver_name)));
        j.str_b("driver_info", Some(c_bytes(&dp.driver_info)));
    }
    j.open(Some("extensions"), '{');
    j.bool("external_fence_fd", has_fence_fd);
    j.bool("external_semaphore_fd", has_sem_fd);
    j.bool("external_memory_fd", has_mem_fd);
    j.bool("external_memory_dma_buf", has_dma_buf);
    j.bool("image_drm_format_modifier", has_modifiers);
    j.bool("android_external_memory_ahb", has_ahb);
    j.str("global_priority", gp_name);
    j.bool("global_priority_query", has_gp_query);
    j.close('}');
    j.bool("drm_modifiers", has_modifiers && has_dma_buf);
    j.bool("ahb_export", has_ahb);

    // The device: every extension the tests need that the driver has; HIGH global priority first, then without.
    let mut dev_exts: Vec<*const c_char> = Vec::with_capacity(8);
    if has_fence_fd {
        dev_exts.push(c"VK_KHR_external_fence_fd".as_ptr());
    }
    if has_sem_fd {
        dev_exts.push(c"VK_KHR_external_semaphore_fd".as_ptr());
    }
    if has_mem_fd {
        dev_exts.push(c"VK_KHR_external_memory_fd".as_ptr());
    }
    if has_mem_fd && has_dma_buf {
        dev_exts.push(c"VK_EXT_external_memory_dma_buf".as_ptr());
    }
    if let Some(e) = gp_ext {
        dev_exts.push(e.as_ptr());
        if has_gp_query {
            dev_exts.push(c"VK_EXT_global_priority_query".as_ptr());
        }
    }

    j.open(Some("global_priority"), '{');
    j.str("ext", gp_name);
    if gp_ext.is_some() && has_gp_query && p.vk.get_physical_device_queue_family_properties2.is_some()
        && api >= vk::API_VERSION_1_1
    {
        let mut nq: u32 = 0;
        vkv!(p.vk.get_physical_device_queue_family_properties2, p.pd, &mut nq, std::ptr::null_mut());
        nq = nq.min(16);
        let mut gpp = vec![vk::QueueFamilyGlobalPriorityPropertiesKHR::default(); 16];
        let mut q2 = vec![vk::QueueFamilyProperties2::default(); 16];
        for (q, g) in q2.iter_mut().zip(gpp.iter_mut()) {
            q.p_next = (g as *mut vk::QueueFamilyGlobalPriorityPropertiesKHR).cast();
        }
        vkv!(p.vk.get_physical_device_queue_family_properties2, p.pd, &mut nq, q2.as_mut_ptr());
        if p.qfam < nq.min(16) {
            let g = &gpp[p.qfam as usize];
            j.open(Some("allowed"), '[');
            for pr in g.priorities.iter().take((g.priority_count as usize).min(vk::MAX_GLOBAL_PRIORITY_SIZE_KHR)) {
                j.sep();
                j.str_value(Some(priority_name(*pr).as_bytes()));
            }
            j.close(']');
        }
    }
    let prio: f32 = 1.0;
    let gpci = vk::DeviceQueueGlobalPriorityCreateInfoKHR {
        global_priority: vk::QueueGlobalPriorityKHR::HIGH,
        ..Default::default()
    };
    let mut qci = vk::DeviceQueueCreateInfo {
        p_next: if gp_ext.is_some() {
            (&gpci as *const vk::DeviceQueueGlobalPriorityCreateInfoKHR).cast()
        } else {
            std::ptr::null()
        },
        queue_family_index: p.qfam,
        queue_count: 1,
        p_queue_priorities: &prio,
        ..Default::default()
    };
    let qci_ptr: *mut vk::DeviceQueueCreateInfo = &mut qci;
    let dci = vk::DeviceCreateInfo {
        queue_create_info_count: 1,
        p_queue_create_infos: qci_ptr,
        enabled_extension_count: dev_exts.len() as u32,
        pp_enabled_extension_names: dev_exts.as_ptr(),
        ..Default::default()
    };
    let mut r = vkr!(p.vk.create_device, p.pd, &dci, std::ptr::null(), &mut p.dev);
    if gp_ext.is_some() {
        j.bool("high_accepted", r == vk::Result::SUCCESS);
        if r != vk::Result::SUCCESS {
            j.str("refusal", Some(vk_result_name(r)));
            // SAFETY: qci_ptr points at qci, alive on this stack frame; dci only holds the raw pointer.
            unsafe { (*qci_ptr).p_next = std::ptr::null() };
            p.dev = vk::Device::null();
            r = vkr!(p.vk.create_device, p.pd, &dci, std::ptr::null(), &mut p.dev);
        }
    } else {
        j.bool("high_accepted", false);
    }
    j.close('}');
    if r != vk::Result::SUCCESS {
        p.dev = vk::Device::null();
        p.set_err(format!("vkCreateDevice: {}", vk_result_name(r)));
        return false;
    }
    let dev = p.dev;
    p.vk.destroy_device = load_fn!(gdpa, dev, "vkDestroyDevice");
    p.vk.get_device_queue = load_fn!(gdpa, dev, "vkGetDeviceQueue");
    p.vk.create_fence = load_fn!(gdpa, dev, "vkCreateFence");
    p.vk.destroy_fence = load_fn!(gdpa, dev, "vkDestroyFence");
    p.vk.reset_fences = load_fn!(gdpa, dev, "vkResetFences");
    p.vk.wait_for_fences = load_fn!(gdpa, dev, "vkWaitForFences");
    p.vk.create_semaphore = load_fn!(gdpa, dev, "vkCreateSemaphore");
    p.vk.destroy_semaphore = load_fn!(gdpa, dev, "vkDestroySemaphore");
    p.vk.queue_submit = load_fn!(gdpa, dev, "vkQueueSubmit");
    p.vk.device_wait_idle = load_fn!(gdpa, dev, "vkDeviceWaitIdle");
    p.vk.create_command_pool = load_fn!(gdpa, dev, "vkCreateCommandPool");
    p.vk.destroy_command_pool = load_fn!(gdpa, dev, "vkDestroyCommandPool");
    p.vk.allocate_command_buffers = load_fn!(gdpa, dev, "vkAllocateCommandBuffers");
    p.vk.begin_command_buffer = load_fn!(gdpa, dev, "vkBeginCommandBuffer");
    p.vk.end_command_buffer = load_fn!(gdpa, dev, "vkEndCommandBuffer");
    p.vk.cmd_fill_buffer = load_fn!(gdpa, dev, "vkCmdFillBuffer");
    p.vk.create_buffer = load_fn!(gdpa, dev, "vkCreateBuffer");
    p.vk.destroy_buffer = load_fn!(gdpa, dev, "vkDestroyBuffer");
    p.vk.get_buffer_memory_requirements = load_fn!(gdpa, dev, "vkGetBufferMemoryRequirements");
    p.vk.allocate_memory = load_fn!(gdpa, dev, "vkAllocateMemory");
    p.vk.free_memory = load_fn!(gdpa, dev, "vkFreeMemory");
    p.vk.bind_buffer_memory = load_fn!(gdpa, dev, "vkBindBufferMemory");
    p.vk.get_fence_fd_khr = load_fn!(gdpa, dev, "vkGetFenceFdKHR");
    p.vk.get_semaphore_fd_khr = load_fn!(gdpa, dev, "vkGetSemaphoreFdKHR");
    p.vk.get_memory_fd_khr = load_fn!(gdpa, dev, "vkGetMemoryFdKHR");
    if p.vk.destroy_device.is_none()
        || p.vk.get_device_queue.is_none()
        || p.vk.create_fence.is_none()
        || p.vk.wait_for_fences.is_none()
        || p.vk.queue_submit.is_none()
        || p.vk.create_buffer.is_none()
        || p.vk.allocate_memory.is_none()
        || p.vk.cmd_fill_buffer.is_none()
        || p.vk.device_wait_idle.is_none()
    {
        p.set_err("device entry points missing".into());
        return false;
    }
    if !has_fence_fd {
        p.vk.get_fence_fd_khr = None;
    }
    if !has_sem_fd {
        p.vk.get_semaphore_fd_khr = None;
    }
    if !(has_mem_fd && has_dma_buf) {
        p.vk.get_memory_fd_khr = None;
    }
    vkv!(p.vk.get_device_queue, dev, p.qfam, 0, &mut p.queue);
    j.bool("ok", true);

    // The measurements, each skipped once the budget is spent (the JSON then says so).
    let mut fence_fd = -1;
    if !p.past_budget() {
        fence_fd = p.test_fence_fd(j);
    }
    if !p.past_budget() && p.gpu_ok {
        p.test_semaphore_fd(j);
    }
    if !p.past_budget() && p.gpu_ok {
        p.test_zero_timeout(j);
    }
    if !p.past_budget() && p.gpu_ok {
        p.test_dmabuf_ioctls(j, has_mem_fd, has_dma_buf, fence_fd);
    } else {
        close_fd(fence_fd);
    }
    if p.past_budget() {
        p.set_err(format!("probe budget of {PROBE_BUDGET_MS} ms spent; later steps skipped"));
    }
    true
}

/// Probe the driver at `lib_path` (full path of the .so; None or "" = the system libvulkan) and return one
/// complete JSON object. `ok` is true when instance + device came up; `error` says why the probe stopped early
/// (whatever was measured before is still in the JSON). Runs synchronously, at most ~2 s, without touching the
/// running compositor. Java: WaylandCompositor.nativeProbeDriver(String libPath).
pub fn probe_driver(lib_path: Option<&str>) -> String {
    let lib_path = lib_path.filter(|s| !s.is_empty());
    let mut j = Jw::new();
    let mut p = Probe {
        vk: Vkt::default(),
        inst: vk::Instance::null(),
        pd: vk::PhysicalDevice::null(),
        dev: vk::Device::null(),
        queue: vk::Queue::null(),
        qfam: 0,
        mem: vk::PhysicalDeviceMemoryProperties::default(),
        t0_us: now_us(),
        gpu_ok: true,
        err: String::new(),
    };
    j.open(None, '{');
    j.str("driver_lib", lib_path);
    let nld = native_lib_dir();
    j.str_b("native_lib_dir", nld.as_deref());

    let ok = run(&mut p, &mut j, lib_path, nld.as_deref());

    // Tear down - unless the GPU never finished the probe's work: then the device is left as it is (a wait for
    // idle could park this thread for good) and the JSON says so.
    if p.dev.as_raw() != 0 {
        if p.gpu_ok {
            let _ = vkr!(p.vk.device_wait_idle, p.dev);
            vkv!(p.vk.destroy_device, p.dev, std::ptr::null());
        } else {
            j.bool("device_leaked", true);
        }
    }
    if p.inst.as_raw() != 0 && (p.gpu_ok || p.dev.as_raw() == 0) {
        vkv!(p.vk.destroy_instance, p.inst, std::ptr::null());
    }
    if !ok {
        j.bool("ok", false);
    }
    j.uint("probe_ms", ((now_us() - p.t0_us) / 1000).max(0) as u64);
    if p.err.is_empty() {
        j.null("error");
    } else {
        j.str("error", Some(p.err.as_str()));
    }
    j.close('}');
    let what = lib_path.unwrap_or("system libvulkan");
    let level = if ok { bwl_common::log::INFO } else { bwl_common::log::WARN };
    let result = if ok { "done" } else { p.err.as_str() };
    bwl_common::log::write(level, "BannerWayland", &format!("driver probe ({what}): {result}"));
    j.buf
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn probe_json_escapes_and_replaces_non_ascii() {
        let mut j = Jw::new();
        j.open(None, '{');
        j.str("a", Some("q\"b\\c"));
        j.str("n", Some("tab\there é"));
        j.str("z", None);
        j.close('}');
        assert_eq!(j.buf, r#"{"a":"q\"b\\c","n":"tab?here ??","z":null}"#);
    }

    #[test]
    fn probe_json_nesting_order_and_numbers() {
        let mut j = Jw::new();
        j.open(None, '{');
        j.bool("ok", true);
        j.open(Some("ext"), '{');
        j.bool("x", false);
        j.str("y", Some("Y"));
        j.close('}');
        j.open(Some("arr"), '[');
        j.open(None, '{');
        j.dbl("call_ms", 0.015);
        j.uint("fills", 16);
        j.close('}');
        j.open(None, '{');
        j.dbl("call_ms", 12.346);
        j.close('}');
        j.close(']');
        j.open(Some("allowed"), '[');
        for n in ["low", "high"] {
            j.sep();
            j.str_value(Some(n.as_bytes()));
        }
        j.close(']');
        j.null("error");
        j.close('}');
        assert_eq!(
            j.buf,
            r#"{"ok":true,"ext":{"x":false,"y":"Y"},"arr":[{"call_ms":0.01,"fills":16},{"call_ms":12.35}],"allowed":["low","high"],"error":null}"#
        );
    }

    fn key_pos(s: &str, k: &str) -> usize {
        s.find(&format!("\"{k}\":")).unwrap_or(usize::MAX)
    }

    #[test]
    fn probe_missing_driver_reports_error() {
        let out = probe_driver(Some("/nonexistent/libx.so"));
        assert!(out.starts_with(r#"{"driver_lib":"/nonexistent/libx.so","native_lib_dir":"#), "{out}");
        assert!(out.ends_with('}'), "{out}");
        assert!(out.contains(r#""ok":false"#), "{out}");
        assert!(!out.contains(r#""error":null"#), "{out}");
        assert!(!out.contains(r#""loader":"#), "{out}");
        assert!(key_pos(&out, "ok") < key_pos(&out, "probe_ms"));
        assert!(key_pos(&out, "probe_ms") < key_pos(&out, "error"));
        assert_eq!(out.matches('{').count(), out.matches('}').count());
    }

    #[test]
    fn probe_bad_paths_never_fill_the_cache() {
        let out = probe_driver(Some("libx.so"));
        assert!(out.contains(r#""error":"driver path is not a /folder/file.so path""#), "{out}");
        let out = probe_driver(Some("/folder/"));
        assert!(out.contains(r#""error":"driver path is not a /folder/file.so path""#), "{out}");
        // Failed loads take no cache slot: more than four distinct failing drivers still fail on their own.
        for i in 0..6 {
            let out = probe_driver(Some(&format!("/nonexistent/{i}/libvk.so")));
            assert!(!out.contains("too many distinct drivers"), "{out}");
            assert!(out.contains(r#""ok":false"#), "{out}");
        }
    }

    #[test]
    fn probe_dma_buf_ioctl_numbers() {
        let size = std::mem::size_of::<DmaBufSyncFile>() as u32;
        let iowr = (3u32 << 30) | (size << 16) | ((b'b' as u32) << 8) | 2;
        let iow = (1u32 << 30) | (size << 16) | ((b'b' as u32) << 8) | 3;
        assert_eq!(DMA_BUF_IOCTL_EXPORT_SYNC_FILE, iowr);
        assert_eq!(DMA_BUF_IOCTL_IMPORT_SYNC_FILE, iow);
    }
}
