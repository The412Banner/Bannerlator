//! Loading the real driver underneath, the same way as the Classic adapter (wrapper_instance.c
//! 98-156): with ADRENOTOOLS_DRIVER_PATH / _NAME / _HOOKS_PATH set and the path present, libadrenotools'
//! adrenotools_open_libvulkan (BSD-2-Clause, Billy Laws; called through dlsym, not copied) gives a
//! private copy of the system Vulkan loader whose HAL is the custom driver; otherwise the system
//! /system/lib64/libvulkan.so (the "System" driver). Either way the "driver" is an Android loader.

use crate::log::{error, info, warning};
use ash::vk;
use std::ffi::{c_char, c_int, c_void, CString};
use std::sync::OnceLock;

pub struct Driver {
    pub gipa: vk::PFN_vkGetInstanceProcAddr,
    pub create_instance: vk::PFN_vkCreateInstance,
    pub enumerate_instance_version: Option<vk::PFN_vkEnumerateInstanceVersion>,
    pub enumerate_instance_extensions: vk::PFN_vkEnumerateInstanceExtensionProperties,
    pub describe: String,
}

// SAFETY: plain function pointers and strings.
unsafe impl Send for Driver {}
unsafe impl Sync for Driver {}

const ADRENOTOOLS_DRIVER_CUSTOM: c_int = 1;
const ADRENOTOOLS_DRIVER_FILE_REDIRECT: c_int = 2;

type OpenLibvulkan = unsafe extern "C" fn(
    c_int,
    c_int,
    *const c_char,
    *const c_char,
    *const c_char,
    *const c_char,
    *const c_char,
    *mut *mut c_void,
) -> *mut c_void;

fn env(name: &str) -> Option<String> {
    std::env::var(name).ok().filter(|s| !s.is_empty())
}

fn dlerror() -> String {
    // SAFETY: dlerror returns NULL or a NUL-terminated static string.
    unsafe {
        let e = libc::dlerror();
        if e.is_null() {
            String::new()
        } else {
            std::ffi::CStr::from_ptr(e).to_string_lossy().into_owned()
        }
    }
}

fn dlopen(path: &str, flags: c_int) -> *mut c_void {
    let Ok(c) = CString::new(path) else { return std::ptr::null_mut() };
    // SAFETY: NUL-terminated path.
    unsafe { libc::dlopen(c.as_ptr(), flags) }
}

fn dlsym(h: *mut c_void, name: &str) -> usize {
    let Ok(c) = CString::new(name) else { return 0 };
    // SAFETY: valid handle and NUL-terminated name.
    unsafe { libc::dlsym(h, c.as_ptr()) as usize }
}

fn open_adrenotools(hooks: &str, path: &str, name: &str, redirect: Option<&str>) -> Result<*mut c_void, String> {
    let mut lib = dlopen(&format!("{hooks}/libadrenotools.so"), libc::RTLD_NOW);
    if lib.is_null() {
        lib = dlopen("libadrenotools.so", libc::RTLD_NOW);
    }
    if lib.is_null() {
        return Err(format!("libadrenotools.so not found ({})", dlerror()));
    }
    let f = dlsym(lib, "adrenotools_open_libvulkan");
    if f == 0 {
        return Err("libadrenotools.so has no adrenotools_open_libvulkan".into());
    }
    // SAFETY: the symbol has the libadrenotools signature (include/adrenotools/driver.h).
    let open: OpenLibvulkan = unsafe { std::mem::transmute(f) };
    let tmp = format!("{path}temp");
    if let Ok(c) = CString::new(tmp.clone()) {
        // SAFETY: NUL-terminated path; EEXIST is fine.
        unsafe { libc::mkdir(c.as_ptr(), 0o755) };
    }
    let c_tmp = CString::new(tmp).map_err(|_| "bad path")?;
    let c_hooks = CString::new(hooks).map_err(|_| "bad hooks path")?;
    let c_path = CString::new(path).map_err(|_| "bad driver path")?;
    let c_name = CString::new(name).map_err(|_| "bad driver name")?;
    let c_redirect = redirect.and_then(|r| CString::new(r).ok());
    let mut flags = ADRENOTOOLS_DRIVER_CUSTOM;
    if c_redirect.is_some() {
        flags |= ADRENOTOOLS_DRIVER_FILE_REDIRECT;
    }
    // SAFETY: all strings are NUL-terminated and outlive the call; no mapping handle requested.
    let h = unsafe {
        open(
            libc::RTLD_NOW,
            flags,
            c_tmp.as_ptr(),
            c_hooks.as_ptr(),
            c_path.as_ptr(),
            c_name.as_ptr(),
            c_redirect.as_ref().map(|c| c.as_ptr()).unwrap_or(std::ptr::null()),
            std::ptr::null_mut(),
        )
    };
    if h.is_null() {
        Err("adrenotools_open_libvulkan failed (see the adrenotools log lines)".into())
    } else {
        Ok(h)
    }
}

fn load() -> Result<Driver, String> {
    let mut path = env("ADRENOTOOLS_DRIVER_PATH");
    if let Some(p) = path.as_mut() {
        if !p.ends_with('/') {
            p.push('/');
        }
    }
    let name = env("ADRENOTOOLS_DRIVER_NAME");
    let hooks = env("ADRENOTOOLS_HOOKS_PATH").or_else(|| env("PREFIX").map(|p| format!("{p}/lib")));
    let redirect = env("ADRENOTOOLS_REDIRECT_DIR");

    let mut handle = std::ptr::null_mut();
    let mut describe = String::new();
    if let (Some(path), Some(hooks), Some(name)) = (path.as_deref(), hooks.as_deref(), name.as_deref()) {
        if std::path::Path::new(path).exists() {
            match open_adrenotools(hooks, path, name, redirect.as_deref()) {
                Ok(h) => {
                    handle = h;
                    describe = format!("adrenotools {path}{name} (hooks {hooks}{})",
                        redirect.as_deref().map(|r| format!(", redirect {r}")).unwrap_or_default());
                }
                Err(e) => error!("driver: {e}; falling back to the system Vulkan driver"),
            }
        } else {
            warning!("driver: ADRENOTOOLS_DRIVER_PATH {path} does not exist; using the system Vulkan driver");
        }
    }
    if handle.is_null() {
        handle = dlopen("/system/lib64/libvulkan.so", libc::RTLD_NOW | libc::RTLD_LOCAL);
        if handle.is_null() {
            return Err(format!("dlopen(/system/lib64/libvulkan.so) failed: {}", dlerror()));
        }
        describe = "system /system/lib64/libvulkan.so".into();
    }
    let gipa = dlsym(handle, "vkGetInstanceProcAddr");
    if gipa == 0 {
        return Err("the driver has no vkGetInstanceProcAddr".into());
    }
    // SAFETY: the symbol has the Vulkan signature.
    let gipa: vk::PFN_vkGetInstanceProcAddr = unsafe { std::mem::transmute(gipa) };
    let global = |n: &std::ffi::CStr| -> usize {
        // SAFETY: global commands are queried with a NULL instance.
        let p = unsafe { gipa(vk::Instance::null(), n.as_ptr()) };
        let p = crate::util::from_pfn(p);
        if p != 0 { p } else { dlsym(handle, n.to_str().unwrap_or("")) }
    };
    let ci = global(c"vkCreateInstance");
    let ee = global(c"vkEnumerateInstanceExtensionProperties");
    if ci == 0 || ee == 0 {
        return Err("the driver lacks vkCreateInstance / vkEnumerateInstanceExtensionProperties".into());
    }
    let ev = global(c"vkEnumerateInstanceVersion");
    // SAFETY: Vulkan signatures of the named commands.
    unsafe {
        Ok(Driver {
            gipa,
            create_instance: std::mem::transmute::<usize, vk::PFN_vkCreateInstance>(ci),
            enumerate_instance_version: if ev != 0 {
                Some(std::mem::transmute::<usize, vk::PFN_vkEnumerateInstanceVersion>(ev))
            } else {
                None
            },
            enumerate_instance_extensions: std::mem::transmute::<usize, vk::PFN_vkEnumerateInstanceExtensionProperties>(ee),
            describe,
        })
    }
}

/// The game-side loader dlcloses its ICDs with the last VkInstance; the adapter keeps a driver, an event
/// thread and an atexit handler, so it stays loaded once used.
fn pin_self() {
    let mut di: libc::Dl_info = unsafe { std::mem::zeroed() };
    // SAFETY: dladdr on one of our functions; dlopen of our own already-loaded path.
    unsafe {
        if libc::dladdr(pin_self as *const c_void, &mut di) != 0 && !di.dli_fname.is_null() {
            let h = libc::dlopen(di.dli_fname, libc::RTLD_NOW | libc::RTLD_NOLOAD | libc::RTLD_NODELETE);
            if h.is_null() {
                warning!("could not pin the adapter in memory ({})", dlerror());
            }
        }
    }
}

pub fn get() -> Option<&'static Driver> {
    static D: OnceLock<Option<Driver>> = OnceLock::new();
    D.get_or_init(|| {
        pin_self();
        load_logged()
    })
    .as_ref()
}

fn load_logged() -> Option<Driver> {
    match load() {
        Ok(d) => {
            info!("driver: {} (adapter {})", d.describe, env!("CARGO_PKG_VERSION"));
            Some(d)
        }
        Err(e) => {
            error!("driver: not loaded: {e}");
            None
        }
    }
}
