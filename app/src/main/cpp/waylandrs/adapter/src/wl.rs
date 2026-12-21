//! The game's own libwayland-client (the one winewayland already loaded, found with RTLD_NOLOAD /
//! dl_iterate_phdr so no second copy is ever loaded), driven through its C API: our own event queue on
//! the foreign wl_display, the banner_present_v1 interfaces built at run time from the protocol XML's
//! message signatures, and one event thread per display that reads with prepare_read_queue/read_events
//! (the cooperative pattern, so winewayland's default-queue events are never stolen) and dispatches only
//! our queue.

use crate::log::{error, info, warning};
use std::ffi::{c_char, c_int, c_void, CStr, CString};
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::{Condvar, Mutex, OnceLock};
use std::time::Duration;

pub type WlProxy = c_void;
pub type WlDisplay = c_void;
pub type WlQueue = c_void;

#[repr(C)]
pub struct WlMessage {
    pub name: *const c_char,
    pub signature: *const c_char,
    pub types: *const *const WlInterface,
}

#[repr(C)]
pub struct WlInterface {
    pub name: *const c_char,
    pub version: c_int,
    pub method_count: c_int,
    pub methods: *const WlMessage,
    pub event_count: c_int,
    pub events: *const WlMessage,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub union WlArgument {
    pub i: i32,
    pub u: u32,
    pub s: *const c_char,
    pub o: *mut c_void,
    pub n: u32,
    pub h: i32,
    pub raw: u64,
}

impl WlArgument {
    pub fn uint(v: u32) -> WlArgument {
        WlArgument { raw: v as u64 }
    }
    pub fn fd(v: i32) -> WlArgument {
        let mut a = WlArgument { raw: 0 };
        a.h = v;
        a
    }
    pub fn obj(p: *mut c_void) -> WlArgument {
        WlArgument { o: p }
    }
    pub fn string(p: *const c_char) -> WlArgument {
        WlArgument { s: p }
    }
    pub fn new_id() -> WlArgument {
        WlArgument { o: std::ptr::null_mut() }
    }
}

pub type Dispatcher = unsafe extern "C" fn(*const c_void, *mut c_void, u32, *const WlMessage, *mut WlArgument) -> c_int;

pub struct Wl {
    pub path: String,
    pub create_queue: unsafe extern "C" fn(*mut WlDisplay) -> *mut WlQueue,
    pub proxy_create_wrapper: unsafe extern "C" fn(*mut c_void) -> *mut c_void,
    pub proxy_wrapper_destroy: unsafe extern "C" fn(*mut c_void),
    pub proxy_set_queue: unsafe extern "C" fn(*mut WlProxy, *mut WlQueue),
    pub marshal_constructor: unsafe extern "C" fn(*mut WlProxy, u32, *mut WlArgument, *const WlInterface, u32) -> *mut WlProxy,
    pub marshal: unsafe extern "C" fn(*mut WlProxy, u32, *mut WlArgument),
    pub marshal_flags: Option<unsafe extern "C" fn(*mut WlProxy, u32, *const WlInterface, u32, u32, *mut WlArgument) -> *mut WlProxy>,
    pub add_dispatcher: unsafe extern "C" fn(*mut WlProxy, Dispatcher, *const c_void, *mut c_void) -> c_int,
    pub proxy_destroy: unsafe extern "C" fn(*mut WlProxy),
    pub prepare_read_queue: unsafe extern "C" fn(*mut WlDisplay, *mut WlQueue) -> c_int,
    pub read_events: unsafe extern "C" fn(*mut WlDisplay) -> c_int,
    pub cancel_read: unsafe extern "C" fn(*mut WlDisplay),
    pub dispatch_queue_pending: unsafe extern "C" fn(*mut WlDisplay, *mut WlQueue) -> c_int,
    pub flush: unsafe extern "C" fn(*mut WlDisplay) -> c_int,
    pub get_fd: unsafe extern "C" fn(*mut WlDisplay) -> c_int,
    pub roundtrip_queue: unsafe extern "C" fn(*mut WlDisplay, *mut WlQueue) -> c_int,
    pub get_error: unsafe extern "C" fn(*mut WlDisplay) -> c_int,
    pub registry_interface: *const WlInterface,
    pub ifaces: Interfaces,
}

// SAFETY: function pointers and static interface tables.
unsafe impl Send for Wl {}
unsafe impl Sync for Wl {}

const MARSHAL_FLAG_DESTROY: u32 = 1;

unsafe extern "C" fn find_wayland_cb(info: *mut libc::dl_phdr_info, _s: usize, data: *mut c_void) -> c_int {
    // SAFETY: valid during the callback; data is our Option<String>.
    unsafe {
        let out = &mut *(data as *mut Option<String>);
        let i = &*info;
        if i.dlpi_name.is_null() {
            return 0;
        }
        let n = CStr::from_ptr(i.dlpi_name).to_string_lossy();
        if n.rsplit('/').next().unwrap_or("").starts_with("libwayland-client.so") {
            *out = Some(n.into_owned());
            return 1;
        }
        0
    }
}

fn open_loaded() -> Option<*mut c_void> {
    for n in [c"libwayland-client.so", c"libwayland-client.so.0"] {
        // SAFETY: NUL-terminated name; RTLD_NOLOAD never loads anything.
        let h = unsafe { libc::dlopen(n.as_ptr(), libc::RTLD_NOW | libc::RTLD_NOLOAD) };
        if !h.is_null() {
            return Some(h);
        }
    }
    let mut path: Option<String> = None;
    // SAFETY: callback signature matches; `path` outlives the call.
    unsafe { libc::dl_iterate_phdr(Some(find_wayland_cb), &mut path as *mut _ as *mut c_void) };
    let c = CString::new(path?).ok()?;
    // SAFETY: NUL-terminated path of an already loaded object.
    let h = unsafe { libc::dlopen(c.as_ptr(), libc::RTLD_NOW | libc::RTLD_NOLOAD) };
    if h.is_null() { None } else { Some(h) }
}

#[allow(clippy::missing_transmute_annotations)] // targets are the typed fields below
fn load() -> Result<Wl, String> {
    let h = match open_loaded() {
        Some(h) => h,
        None => {
            warning!("wayland: no libwayland-client loaded in the process yet; loading libwayland-client.so");
            // SAFETY: NUL-terminated name.
            let h = unsafe { libc::dlopen(c"libwayland-client.so".as_ptr(), libc::RTLD_NOW) };
            if h.is_null() {
                return Err("libwayland-client.so not found".into());
            }
            h
        }
    };
    let sym = |n: &CStr| -> usize {
        // SAFETY: valid handle, NUL-terminated name.
        unsafe { libc::dlsym(h, n.as_ptr()) as usize }
    };
    macro_rules! need {
        ($n:literal) => {{
            let p = sym($n);
            if p == 0 {
                return Err(format!("libwayland-client lacks {}", $n.to_string_lossy()));
            }
            // SAFETY: the symbol has the libwayland-client signature of the target field.
            unsafe { std::mem::transmute(p) }
        }};
    }
    let get_fd: unsafe extern "C" fn(*mut WlDisplay) -> c_int = need!(c"wl_display_get_fd");
    let mut di: libc::Dl_info = unsafe { std::mem::zeroed() };
    // SAFETY: dladdr on a resolved symbol.
    let path = if unsafe { libc::dladdr(get_fd as *const c_void, &mut di) } != 0 && !di.dli_fname.is_null() {
        // SAFETY: dladdr gives a NUL-terminated path.
        unsafe { CStr::from_ptr(di.dli_fname).to_string_lossy().into_owned() }
    } else {
        "?".into()
    };
    let registry_interface = sym(c"wl_registry_interface") as *const WlInterface;
    let surface_interface = sym(c"wl_surface_interface") as *const WlInterface;
    if registry_interface.is_null() || surface_interface.is_null() {
        return Err("libwayland-client lacks wl_registry_interface / wl_surface_interface".into());
    }
    let mf = sym(c"wl_proxy_marshal_array_flags");
    Ok(Wl {
        path,
        create_queue: need!(c"wl_display_create_queue"),
        proxy_create_wrapper: need!(c"wl_proxy_create_wrapper"),
        proxy_wrapper_destroy: need!(c"wl_proxy_wrapper_destroy"),
        proxy_set_queue: need!(c"wl_proxy_set_queue"),
        marshal_constructor: need!(c"wl_proxy_marshal_array_constructor_versioned"),
        marshal: need!(c"wl_proxy_marshal_array"),
        // SAFETY: the symbol has the libwayland-client >= 1.20 signature.
        marshal_flags: if mf != 0 { Some(unsafe { std::mem::transmute::<usize, _>(mf) }) } else { None },
        add_dispatcher: need!(c"wl_proxy_add_dispatcher"),
        proxy_destroy: need!(c"wl_proxy_destroy"),
        prepare_read_queue: need!(c"wl_display_prepare_read_queue"),
        read_events: need!(c"wl_display_read_events"),
        cancel_read: need!(c"wl_display_cancel_read"),
        dispatch_queue_pending: need!(c"wl_display_dispatch_queue_pending"),
        flush: need!(c"wl_display_flush"),
        get_fd,
        roundtrip_queue: need!(c"wl_display_roundtrip_queue"),
        get_error: need!(c"wl_display_get_error"),
        registry_interface,
        ifaces: Interfaces::build(surface_interface),
    })
}

pub fn get() -> Option<&'static Wl> {
    static W: OnceLock<Option<Wl>> = OnceLock::new();
    W.get_or_init(|| match load() {
        Ok(w) => {
            info!("wayland: using the process's libwayland-client {} (marshal_flags {})", w.path, w.marshal_flags.is_some());
            Some(w)
        }
        Err(e) => {
            error!("wayland: {e}");
            None
        }
    })
    .as_ref()
}

// ---- banner_present_v1 interfaces (proto/protocols/banner-present-v1.xml) ------------------------

pub const MANAGER_NAME: &str = "banner_present_manager_v1";
pub const SWAPCHAIN_NAME: &str = "banner_present_swapchain_v1";

/// (name, signature) per request and event, in XML order; checked against the XML by a test.
pub const MANAGER_REQUESTS: &[(&str, &str)] = &[("destroy", ""), ("get_swapchain", "no")];
pub const MANAGER_EVENTS: &[(&str, &str)] = &[("display", "uuuu"), ("zero_copy", "u")];
pub const SWAPCHAIN_REQUESTS: &[(&str, &str)] = &[
    ("destroy", ""),
    ("add_image", "huuuuu"),
    ("set_color", "uuuuuuuuuuuuu"),
    ("present", "uuuhuuu"),
    ("pace", "u"),
];
pub const SWAPCHAIN_EVENTS: &[(&str, &str)] =
    &[("release", "uuh"), ("presented", "uuuuuu"), ("vsync", "uuuuu"), ("configure", "uu"), ("retired", "u")];

pub const MGR_GET_SWAPCHAIN: u32 = 1;
pub const SC_DESTROY: u32 = 0;
pub const SC_ADD_IMAGE: u32 = 1;
pub const SC_SET_COLOR: u32 = 2;
pub const SC_PRESENT: u32 = 3;
pub const SC_PACE: u32 = 4;
pub const EV_DISPLAY: u32 = 0;
pub const EV_ZERO_COPY: u32 = 1;
pub const EV_RELEASE: u32 = 0;
pub const EV_PRESENTED: u32 = 1;
pub const EV_VSYNC: u32 = 2;
pub const EV_CONFIGURE: u32 = 3;
pub const EV_RETIRED: u32 = 4;

pub struct Interfaces {
    pub manager: *const WlInterface,
    pub swapchain: *const WlInterface,
}

fn leak_cstr(s: &str) -> *const c_char {
    CString::new(s).map(|c| c.into_raw() as *const c_char).unwrap_or(std::ptr::null())
}

fn messages(list: &[(&str, &str)], null_types: *const *const WlInterface, special: &[(usize, *const *const WlInterface)]) -> *const WlMessage {
    let v: Vec<WlMessage> = list
        .iter()
        .enumerate()
        .map(|(i, (n, s))| WlMessage {
            name: leak_cstr(n),
            signature: leak_cstr(s),
            types: special.iter().find(|(k, _)| *k == i).map(|(_, t)| *t).unwrap_or(null_types),
        })
        .collect();
    Box::leak(v.into_boxed_slice()).as_ptr()
}

impl Interfaces {
    fn build(surface: *const WlInterface) -> Interfaces {
        let nulls: &'static [*const WlInterface] = Box::leak(vec![std::ptr::null(); 16].into_boxed_slice());
        let sc = Box::leak(Box::new(WlInterface {
            name: leak_cstr(SWAPCHAIN_NAME),
            version: 1,
            method_count: SWAPCHAIN_REQUESTS.len() as c_int,
            methods: messages(SWAPCHAIN_REQUESTS, nulls.as_ptr(), &[]),
            event_count: SWAPCHAIN_EVENTS.len() as c_int,
            events: messages(SWAPCHAIN_EVENTS, nulls.as_ptr(), &[]),
        })) as *const WlInterface;
        let get_sc_types: &'static [*const WlInterface] = Box::leak(vec![sc, surface].into_boxed_slice());
        let mgr = Box::leak(Box::new(WlInterface {
            name: leak_cstr(MANAGER_NAME),
            version: 1,
            method_count: MANAGER_REQUESTS.len() as c_int,
            methods: messages(MANAGER_REQUESTS, nulls.as_ptr(), &[(MGR_GET_SWAPCHAIN as usize, get_sc_types.as_ptr())]),
            event_count: MANAGER_EVENTS.len() as c_int,
            events: messages(MANAGER_EVENTS, nulls.as_ptr(), &[]),
        })) as *const WlInterface;
        Interfaces { manager: mgr, swapchain: sc }
    }
}

// ---- Connection per wl_display -----------------------------------------------------------------

#[derive(Debug, Default, Clone, Copy)]
pub struct DisplayInfo {
    pub width: u32,
    pub height: u32,
    pub refresh_ns: u32,
    pub hdr: bool,
    pub zero_copy_capable: bool,
    pub zero_copy: bool,
    pub have_display: bool,
    pub lost: bool,
}

pub struct Conn {
    pub wl: &'static Wl,
    pub display: *mut WlDisplay,
    pub queue: *mut WlQueue,
    registry: Mutex<*mut WlProxy>,
    pub manager: Mutex<*mut WlProxy>,
    manager_name: Mutex<u32>,
    /// Held by the event thread while it dispatches our queue, and by anyone creating or destroying one
    /// of our proxies, so a dispatcher never runs on a half-made or destroyed proxy.
    pub dispatch_lock: Mutex<()>,
    pub info: Mutex<DisplayInfo>,
    pub cond: Condvar,
}

// SAFETY: libwayland proxies/displays are thread-safe for marshalling; our dispatch is serialised.
unsafe impl Send for Conn {}
unsafe impl Sync for Conn {}

impl Conn {
    pub fn info(&self) -> DisplayInfo {
        self.info.lock().map(|g| *g).unwrap_or_default()
    }

    pub fn manager(&self) -> *mut WlProxy {
        self.manager.lock().map(|g| *g).unwrap_or(std::ptr::null_mut())
    }

    pub fn flush(&self) {
        // SAFETY: valid display.
        unsafe { (self.wl.flush)(self.display) };
    }

    pub fn mark_lost(&self) {
        if let Ok(mut g) = self.info.lock() {
            g.lost = true;
        }
        self.cond.notify_all();
        crate::wsi::conn_lost(self);
    }

    /// Send a request on one of our proxies.
    ///
    /// # Safety
    /// `proxy` must be live and `args` match the request's signature.
    pub unsafe fn request(&self, proxy: *mut WlProxy, opcode: u32, args: &mut [WlArgument]) {
        // SAFETY: forwarded.
        unsafe { (self.wl.marshal)(proxy, opcode, args.as_mut_ptr()) };
    }

    /// Send a destructor request and destroy the proxy (caller holds dispatch_lock).
    ///
    /// # Safety
    /// `proxy` must be live and ours.
    pub unsafe fn destroy_proxy(&self, proxy: *mut WlProxy, opcode: u32) {
        // SAFETY: forwarded.
        unsafe {
            match self.wl.marshal_flags {
                Some(f) => {
                    f(proxy, opcode, std::ptr::null(), 1, MARSHAL_FLAG_DESTROY, std::ptr::null_mut());
                }
                None => {
                    (self.wl.marshal)(proxy, opcode, std::ptr::null_mut());
                    (self.wl.proxy_destroy)(proxy);
                }
            }
        }
    }
}

unsafe extern "C" fn registry_dispatch(data: *const c_void, proxy: *mut c_void, op: u32, _m: *const WlMessage, a: *mut WlArgument) -> c_int {
    // SAFETY: data is the &'static Conn registered with this proxy; args follow the wl_registry signatures.
    unsafe {
        let c = &*(data as *const Conn);
        match op {
            0 => {
                let name = (*a).u;
                let iface = (*a.add(1)).s;
                let ver = (*a.add(2)).u;
                if iface.is_null() || CStr::from_ptr(iface).to_bytes() != MANAGER_NAME.as_bytes() || ver < 1 {
                    return 0;
                }
                if !c.manager().is_null() {
                    return 0;
                }
                let mut args = [WlArgument::uint(name), WlArgument::string((*c.wl.ifaces.manager).name), WlArgument::uint(1), WlArgument::new_id()];
                let m = (c.wl.marshal_constructor)(proxy, 0, args.as_mut_ptr(), c.wl.ifaces.manager, 1);
                if m.is_null() {
                    return 0;
                }
                (c.wl.add_dispatcher)(m, manager_dispatch, c as *const Conn as *const c_void, std::ptr::null_mut());
                if let Ok(mut g) = c.manager.lock() {
                    *g = m;
                }
                if let Ok(mut g) = c.manager_name.lock() {
                    *g = name;
                }
            }
            1 => {
                let name = (*a).u;
                if c.manager_name.lock().map(|g| *g == name && name != 0).unwrap_or(false) {
                    warning!("wayland: the compositor removed {MANAGER_NAME}");
                    c.mark_lost();
                }
            }
            _ => {}
        }
        0
    }
}

unsafe extern "C" fn manager_dispatch(data: *const c_void, _p: *mut c_void, op: u32, _m: *const WlMessage, a: *mut WlArgument) -> c_int {
    // SAFETY: data is the &'static Conn; args follow the manager event signatures.
    unsafe {
        let c = &*(data as *const Conn);
        let mut changed_zc = None;
        if let Ok(mut g) = c.info.lock() {
            match op {
                EV_DISPLAY => {
                    g.width = (*a).u;
                    g.height = (*a.add(1)).u;
                    g.refresh_ns = (*a.add(2)).u;
                    let flags = (*a.add(3)).u;
                    g.hdr = flags & 1 != 0;
                    g.zero_copy_capable = flags & 2 != 0;
                    g.have_display = true;
                }
                EV_ZERO_COPY => {
                    let on = (*a).u != 0;
                    if on != g.zero_copy {
                        changed_zc = Some(on);
                    }
                    g.zero_copy = on;
                }
                _ => {}
            }
        }
        if let Some(on) = changed_zc {
            info!("wayland: compositor zero-copy {}", if on { "on" } else { "off" });
        }
        c.cond.notify_all();
        0
    }
}

static STOP: AtomicBool = AtomicBool::new(false);
static RUNNING: AtomicUsize = AtomicUsize::new(0);

/// At exit, stop the event threads before anything tears the display down (atexit handlers run in
/// reverse order, and ours is registered after winewayland connected).
extern "C" fn stop_at_exit() {
    STOP.store(true, Ordering::SeqCst);
    for _ in 0..50 {
        if RUNNING.load(Ordering::SeqCst) == 0 {
            break;
        }
        std::thread::sleep(Duration::from_millis(5));
    }
}

fn event_thread(c: &'static Conn) {
    RUNNING.fetch_add(1, Ordering::SeqCst);
    event_loop(c);
    RUNNING.fetch_sub(1, Ordering::SeqCst);
}

fn event_loop(c: &'static Conn) {
    let wl = c.wl;
    // SAFETY: display/queue are valid until exit (stop_at_exit ends this loop first).
    let fd = unsafe { (wl.get_fd)(c.display) };
    loop {
        if STOP.load(Ordering::Relaxed) {
            return;
        }
        {
            let _g = c.dispatch_lock.lock();
            // SAFETY: our queue on a valid display.
            unsafe {
                while (wl.prepare_read_queue)(c.display, c.queue) != 0 {
                    if (wl.dispatch_queue_pending)(c.display, c.queue) < 0 {
                        drop(_g);
                        error!("wayland: dispatch failed (display error {}); stopping", (wl.get_error)(c.display));
                        c.mark_lost();
                        return;
                    }
                }
            }
        }
        // SAFETY: valid display.
        unsafe { (wl.flush)(c.display) };
        let mut p = libc::pollfd { fd, events: libc::POLLIN, revents: 0 };
        // SAFETY: one valid pollfd.
        let r = unsafe { libc::poll(&mut p, 1, 20) };
        if STOP.load(Ordering::Relaxed) {
            // SAFETY: we prepared a read above.
            unsafe { (wl.cancel_read)(c.display) };
            return;
        }
        if r > 0 && p.revents & (libc::POLLIN | libc::POLLERR | libc::POLLHUP) != 0 {
            // SAFETY: we prepared a read above.
            if unsafe { (wl.read_events)(c.display) } < 0 {
                error!("wayland: reading events failed (display error {}); stopping", unsafe { (wl.get_error)(c.display) });
                c.mark_lost();
                return;
            }
        } else {
            // SAFETY: we prepared a read above.
            unsafe { (wl.cancel_read)(c.display) };
        }
        let _g = c.dispatch_lock.lock();
        // SAFETY: our queue on a valid display.
        if unsafe { (wl.dispatch_queue_pending)(c.display, c.queue) } < 0 {
            drop(_g);
            error!("wayland: dispatch failed; stopping");
            c.mark_lost();
            return;
        }
    }
}

unsafe fn connect(wl: &'static Wl, display: *mut WlDisplay) -> Result<&'static Conn, String> {
    // SAFETY: display is winewayland's live wl_display.
    unsafe {
        let queue = (wl.create_queue)(display);
        if queue.is_null() {
            return Err("wl_display_create_queue failed".into());
        }
        let c: &'static Conn = Box::leak(Box::new(Conn {
            wl,
            display,
            queue,
            registry: Mutex::new(std::ptr::null_mut()),
            manager: Mutex::new(std::ptr::null_mut()),
            manager_name: Mutex::new(0),
            dispatch_lock: Mutex::new(()),
            info: Mutex::new(DisplayInfo::default()),
            cond: Condvar::new(),
        }));
        let wrapper = (wl.proxy_create_wrapper)(display);
        if wrapper.is_null() {
            return Err("wl_proxy_create_wrapper failed".into());
        }
        (wl.proxy_set_queue)(wrapper, queue);
        let mut args = [WlArgument::new_id()];
        let reg = (wl.marshal_constructor)(wrapper, 1, args.as_mut_ptr(), wl.registry_interface, 1);
        (wl.proxy_wrapper_destroy)(wrapper);
        if reg.is_null() {
            return Err("wl_display.get_registry failed".into());
        }
        (wl.add_dispatcher)(reg, registry_dispatch, c as *const Conn as *const c_void, std::ptr::null_mut());
        if let Ok(mut g) = c.registry.lock() {
            *g = reg;
        }
        // Globals, then the manager's first display + zero_copy events.
        if (wl.roundtrip_queue)(display, queue) < 0 || (wl.roundtrip_queue)(display, queue) < 0 {
            return Err(format!("roundtrip failed (display error {})", (wl.get_error)(display)));
        }
        let i = c.info();
        if c.manager().is_null() {
            warning!("wayland: the compositor offers no {MANAGER_NAME} (not the Rust compositor?): no swapchains");
        } else {
            info!(
                "wayland: {MANAGER_NAME} bound; display {}x{} refresh {:.3} ms hdr {} zero-copy capable {} wanted {}",
                i.width,
                i.height,
                i.refresh_ns as f64 / 1e6,
                i.hdr,
                i.zero_copy_capable,
                i.zero_copy
            );
        }
        static ATEXIT: std::sync::Once = std::sync::Once::new();
        ATEXIT.call_once(|| {
            libc::atexit(stop_at_exit);
        });
        std::thread::Builder::new()
            .name("bvkrs-wayland".into())
            .spawn(move || event_thread(c))
            .map_err(|e| format!("event thread: {e}"))?;
        Ok(c)
    }
}

static CONNS: Mutex<Vec<(usize, &'static Conn)>> = Mutex::new(Vec::new());

/// The connection for a foreign wl_display (made on first use, kept for the process lifetime).
pub fn conn(display: *mut WlDisplay) -> Option<&'static Conn> {
    if display.is_null() {
        return None;
    }
    let wl = get()?;
    let mut g = CONNS.lock().ok()?;
    if let Some((_, c)) = g.iter().find(|(d, _)| *d == display as usize) {
        return Some(*c);
    }
    // SAFETY: display came from the app's VkWaylandSurfaceCreateInfoKHR.
    match unsafe { connect(wl, display) } {
        Ok(c) => {
            g.push((display as usize, c));
            Some(c)
        }
        Err(e) => {
            error!("wayland: cannot use the display: {e}");
            None
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    type Msgs = Vec<(String, String)>;

    /// Requests and events with their signatures, from the XML, in order.
    fn parse(xml: &str, iface: &str) -> (Msgs, Msgs) {
        let start = xml.find(&format!("<interface name=\"{iface}\"")).expect("interface");
        let body = &xml[start..];
        let body = &body[..body.find("</interface>").expect("end")];
        let mut reqs = Vec::new();
        let mut evs = Vec::new();
        let mut rest = body;
        loop {
            let r = rest.find("<request name=\"");
            let e = rest.find("<event name=\"");
            let (pos, is_req) = match (r, e) {
                (Some(a), Some(b)) => if a < b { (a, true) } else { (b, false) },
                (Some(a), None) => (a, true),
                (None, Some(b)) => (b, false),
                (None, None) => break,
            };
            let tag_len = if is_req { "<request name=\"".len() } else { "<event name=\"".len() };
            let after = &rest[pos + tag_len..];
            let name = after[..after.find('"').unwrap()].to_string();
            let open_end = after.find('>').unwrap();
            let self_closing = after[..open_end].ends_with('/');
            let close = if is_req { "</request>" } else { "</event>" };
            let elem = if self_closing { "" } else { &after[..after.find(close).unwrap()] };
            let mut sig = String::new();
            let mut a = elem;
            while let Some(p) = a.find("<arg ") {
                let t = &a[p..];
                let ty = t.find("type=\"").map(|q| &t[q + 6..]).unwrap();
                let ty = &ty[..ty.find('"').unwrap()];
                sig.push(match ty {
                    "uint" => 'u',
                    "int" => 'i',
                    "fd" => 'h',
                    "new_id" => 'n',
                    "object" => 'o',
                    "string" => 's',
                    "fixed" => 'f',
                    "array" => 'a',
                    _ => '?',
                });
                a = &t[5..];
            }
            if is_req { reqs.push((name, sig)) } else { evs.push((name, sig)) }
            rest = &after[if self_closing { open_end } else { after.find(close).unwrap() }..];
        }
        (reqs, evs)
    }

    fn own(v: &[(&str, &str)]) -> Msgs {
        v.iter().map(|(a, b)| (a.to_string(), b.to_string())).collect()
    }

    #[test]
    fn tables_match_protocol_xml() {
        let path = concat!(env!("CARGO_MANIFEST_DIR"), "/../proto/protocols/banner-present-v1.xml");
        let xml = std::fs::read_to_string(path).expect("protocol xml");
        let (r, e) = parse(&xml, MANAGER_NAME);
        assert_eq!(r, own(MANAGER_REQUESTS));
        assert_eq!(e, own(MANAGER_EVENTS));
        let (r, e) = parse(&xml, SWAPCHAIN_NAME);
        assert_eq!(r, own(SWAPCHAIN_REQUESTS));
        assert_eq!(e, own(SWAPCHAIN_EVENTS));
        assert!(xml.contains(&format!("<interface name=\"{MANAGER_NAME}\" version=\"1\"")));
        assert!(xml.contains(&format!("<interface name=\"{SWAPCHAIN_NAME}\" version=\"1\"")));
    }
}
