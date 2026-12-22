//! JNI contract of com.winlator.star.wayland.WaylandCompositor (map §2, J2): the 67 natives (59 compositor
//! + 8 frame generation), exported as Java_* symbols AND registered from one table, which
//! WaylandEngineNative.nativeBind(rust) also uses to switch every native to Rust or back to the Classic
//! libbannerwayland.so. Upcalls: the 10 static callbacks (4 optional) with Classic's signatures.

#![allow(non_snake_case)]

use std::ffi::{c_void, CString};
use std::sync::atomic::Ordering::Relaxed;
use std::sync::OnceLock;

use jni::sys::{jboolean, jbyteArray, jclass, jfloat, jfloatArray, jint, jintArray, jlong, jmethodID, jobject, jstring, JNIEnv, JNINativeMethod, JavaVM, JNI_OK, JNI_VERSION_1_6};

use crate::cfg;
use crate::host::{self, Msg};
use crate::present::osc;
use crate::slog;

const CLASS: &str = "com/winlator/star/wayland/WaylandCompositor";

struct Jvm {
    vm: *mut JavaVM,
    cls: jclass,
    first_frame: jmethodID,
    game_surface: jmethodID,
    game_frame: jmethodID,
    game_program: jmethodID,
    game_api: jmethodID,
    pointer_lock: jmethodID,
    clipboard: jmethodID,
    clipboard_request: jmethodID,
    text_input: jmethodID,
    bring_to_front: jmethodID,
}
// SAFETY: JavaVM pointers, global class refs and method ids are valid on every thread.
unsafe impl Send for Jvm {}
unsafe impl Sync for Jvm {}

static JVM: OnceLock<Jvm> = OnceLock::new();

macro_rules! jcall {
    ($env:expr, $f:ident $(, $a:expr)*) => {{
        // SAFETY: a valid JNIEnv from the JVM; the function table entry exists in every JNI version >= 1.6.
        match (**$env).$f { Some(f) => Some(f($env $(, $a)*)), None => None }
    }};
}

fn clear_exception(env: *mut JNIEnv) {
    // SAFETY: valid env.
    unsafe {
        if jcall!(env, ExceptionCheck) == Some(1) {
            jcall!(env, ExceptionClear);
        }
    }
}

fn find_static(env: *mut JNIEnv, cls: jclass, name: &str, sig: &str, optional: bool) -> jmethodID {
    let (Ok(n), Ok(s)) = (CString::new(name), CString::new(sig)) else { return std::ptr::null_mut() };
    // SAFETY: valid env/class and NUL-terminated strings.
    let id = unsafe { jcall!(env, GetStaticMethodID, cls, n.as_ptr(), s.as_ptr()) }.unwrap_or(std::ptr::null_mut());
    if optional || id.is_null() {
        clear_exception(env);
    }
    id
}

#[no_mangle]
pub extern "system" fn JNI_OnLoad(vm: *mut JavaVM, _reserved: *mut c_void) -> jint {
    let mut env: *mut JNIEnv = std::ptr::null_mut();
    // SAFETY: the VM passed by the runtime.
    let ok = unsafe { (**vm).GetEnv.map(|f| f(vm, &mut env as *mut *mut JNIEnv as *mut *mut c_void, JNI_VERSION_1_6)) } == Some(JNI_OK);
    if !ok || env.is_null() {
        return JNI_VERSION_1_6;
    }
    let Ok(cname) = CString::new(CLASS) else { return JNI_VERSION_1_6 };
    // SAFETY: valid env, NUL-terminated name.
    let local = unsafe { jcall!(env, FindClass, cname.as_ptr()) }.unwrap_or(std::ptr::null_mut());
    if local.is_null() {
        clear_exception(env);
        return JNI_VERSION_1_6;
    }
    // SAFETY: valid env and local ref.
    let cls = unsafe { jcall!(env, NewGlobalRef, local) }.unwrap_or(std::ptr::null_mut()) as jclass;
    let j = Jvm {
        vm, cls,
        first_frame: find_static(env, cls, "onFirstFramePresented", "()V", false),
        game_surface: find_static(env, cls, "onGameSurface", "(Ljava/lang/String;Ljava/lang/String;)V", false),
        game_frame: find_static(env, cls, "onGameFrame", "()V", false),
        game_program: find_static(env, cls, "onGameProgram", "(ILjava/lang/String;)V", true),
        game_api: find_static(env, cls, "onGameApi", "(Ljava/lang/String;)V", true),
        pointer_lock: find_static(env, cls, "onPointerLock", "(ZII)V", false),
        clipboard: find_static(env, cls, "onClipboardText", "([B)V", false),
        clipboard_request: find_static(env, cls, "onClipboardRequest", "()V", true),
        text_input: find_static(env, cls, "onTextInput", "(ZLjava/lang/String;IIII)V", false),
        bring_to_front: find_static(env, cls, "onBringToFront", "(Ljava/lang/String;J)V", true),
    };
    let _ = JVM.set(j);
    let n = register(env, cls, Engine::Rust);
    slog::logcat_i(&format!("wayland: natives bound to rust at load ({n} methods)"));
    JNI_VERSION_1_6
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum Engine {
    Rust,
    Classic,
}

/// RegisterNatives for every WaylandCompositor native. Returns how many were bound (0 = failed).
fn register(env: *mut JNIEnv, cls: jclass, engine: Engine) -> usize {
    let t = table();
    let mut classic_lib: *mut c_void = std::ptr::null_mut();
    if engine == Engine::Classic {
        // SAFETY: NOLOAD dlopen of the already loaded Classic library.
        classic_lib = unsafe { libc::dlopen(c"libbannerwayland.so".as_ptr(), libc::RTLD_NOW | libc::RTLD_NOLOAD) };
        if classic_lib.is_null() {
            return 0;
        }
    }
    let mut names = Vec::new();
    let mut sigs = Vec::new();
    let mut ptrs = Vec::new();
    for (name, sig, f) in &t {
        let ptr = match engine {
            Engine::Rust => {
                if f.is_null() {
                    return 0;
                }
                *f
            }
            Engine::Classic => {
                let Ok(sym) = CString::new(format!("Java_com_winlator_star_wayland_WaylandCompositor_{name}")) else { return 0 };
                // SAFETY: dlsym on a valid handle.
                let p = unsafe { libc::dlsym(classic_lib, sym.as_ptr()) };
                if p.is_null() {
                    return 0;
                }
                p
            }
        };
        let (Ok(n), Ok(s)) = (CString::new(*name), CString::new(*sig)) else { return 0 };
        names.push(n);
        sigs.push(s);
        ptrs.push(ptr);
    }
    let methods: Vec<JNINativeMethod> = (0..t.len())
        .map(|i| JNINativeMethod { name: names[i].as_ptr() as *mut _, signature: sigs[i].as_ptr() as *mut _, fnPtr: ptrs[i] })
        .collect();
    // SAFETY: valid env/class; the method array and its strings outlive the call.
    let r = unsafe { jcall!(env, RegisterNatives, cls, methods.as_ptr(), methods.len() as jint) };
    if r != Some(0) {
        clear_exception(env);
        return 0;
    }
    methods.len()
}

#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandEngineNative_nativeBind(env: *mut JNIEnv, _c: jclass, rust: jboolean) -> jboolean {
    let Some(j) = JVM.get() else { return 0 };
    let engine = if rust != 0 { Engine::Rust } else { Engine::Classic };
    let n = register(env, j.cls, engine);
    let which = if engine == Engine::Rust { "rust" } else { "classic" };
    slog::logcat_i(&format!("wayland: natives bound to {which} ({n} methods)"));
    if n > 0 {
        slog!("display", "wayland: natives bound to {} ({} methods)", which, n);
    }
    (n == table().len()) as jboolean
}

// ------------------------------------------------------------------ on-screen controls (present::osc)
// On WaylandEngineNative, not in the table: the Classic compositor has no counterpart.

#[repr(C)]
#[derive(Default)]
struct BitmapInfo {
    width: u32,
    height: u32,
    stride: u32,
    format: i32,
    flags: u32,
}
const BITMAP_RGBA_8888: i32 = 1;
bwl_common::ndk_fn!(fn bitmap_info(*mut JNIEnv, jobject, *mut BitmapInfo) -> i32; "libjnigraphics.so", "AndroidBitmap_getInfo");
bwl_common::ndk_fn!(fn bitmap_lock(*mut JNIEnv, jobject, *mut *mut c_void) -> i32; "libjnigraphics.so", "AndroidBitmap_lockPixels");
bwl_common::ndk_fn!(fn bitmap_unlock(*mut JNIEnv, jobject) -> i32; "libjnigraphics.so", "AndroidBitmap_unlockPixels");

#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandEngineNative_nativeControlsUpdate(env: *mut JNIEnv, _c: jclass, bitmap: jobject, l: jint, t: jint, r: jint, b: jint,
                                                                                              x: jint, y: jint, surf_w: jint, surf_h: jint) -> jboolean {
    let (Some(info), Some(lock), Some(unlock)) = (bitmap_info(), bitmap_lock(), bitmap_unlock()) else { return 0 };
    let mut i = BitmapInfo::default();
    let mut px: *mut c_void = std::ptr::null_mut();
    // SAFETY: valid env and Bitmap reference from the VM; the pixels stay locked for the copy.
    unsafe {
        if bitmap.is_null() || info(env, bitmap, &mut i) != 0 || i.format != BITMAP_RGBA_8888 || lock(env, bitmap, &mut px) != 0 {
            return 0;
        }
        osc::update(px as *const u8, i.stride as usize, i.width as i32, i.height as i32, [l, t, r, b], [x, y, surf_w, surf_h]);
        unlock(env, bitmap);
    }
    1
}

#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandEngineNative_nativeControlsShow(_e: *mut JNIEnv, _c: jclass, on: jboolean) {
    osc::show(on != 0);
}

#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandEngineNative_nativeControlsForce(_e: *mut JNIEnv, _c: jclass, on: jboolean) {
    osc::force(on != 0);
}

#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandEngineNative_nativeControlsNudge(_e: *mut JNIEnv, _c: jclass) {
    osc::nudge();
}

#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandEngineNative_nativeControlsCapableMs(_e: *mut JNIEnv, _c: jclass) -> jint {
    osc::capable_ms()
}

// ------------------------------------------------------------------ helpers

fn jstr(env: *mut JNIEnv, s: jstring) -> Option<String> {
    if s.is_null() {
        return None;
    }
    // SAFETY: valid env for this native call; the JString borrows a live local ref.
    let mut e = unsafe { jni::JNIEnv::from_raw(env) }.ok()?;
    // SAFETY: s is a java.lang.String local reference passed by the VM.
    let js = unsafe { jni::objects::JString::from_raw(s) };
    let r = e.get_string(&js).ok().map(|v| v.into());
    std::mem::forget(js);
    r
}

fn jbytes(env: *mut JNIEnv, a: jbyteArray) -> Vec<u8> {
    if a.is_null() {
        return Vec::new();
    }
    // SAFETY: valid env and array.
    let n = unsafe { jcall!(env, GetArrayLength, a) }.unwrap_or(0).max(0) as usize;
    let mut v = vec![0u8; n];
    // SAFETY: n bytes into our buffer.
    unsafe { jcall!(env, GetByteArrayRegion, a, 0, n as jint, v.as_mut_ptr() as *mut i8) };
    clear_exception(env);
    v
}

fn new_jstring(env: *mut JNIEnv, s: &str) -> jstring {
    let js = jni::strings::JNIString::from(s);
    // SAFETY: modified UTF-8 from JNIString.
    unsafe { jcall!(env, NewStringUTF, js.as_ptr()) }.unwrap_or(std::ptr::null_mut())
}

fn nan_to(v: f32, d: f32) -> f32 {
    if v.is_nan() { d } else { v }
}

/// The compositor thread stays attached after its first upcall (every game frame has one).
fn thread_env() -> Option<*mut JNIEnv> {
    thread_local! {
        static ENV: std::cell::Cell<*mut JNIEnv> = const { std::cell::Cell::new(std::ptr::null_mut()) };
    }
    let cur = ENV.with(|e| e.get());
    if !cur.is_null() {
        return Some(cur);
    }
    let j = JVM.get()?;
    let mut env: *mut JNIEnv = std::ptr::null_mut();
    // SAFETY: valid VM; out pointer.
    unsafe {
        let vm = j.vm;
        let get = (**vm).GetEnv?;
        if get(vm, &mut env as *mut *mut JNIEnv as *mut *mut c_void, JNI_VERSION_1_6) != JNI_OK {
            let attach = (**vm).AttachCurrentThread?;
            if attach(vm, &mut env as *mut *mut JNIEnv as *mut *mut c_void, std::ptr::null_mut()) != JNI_OK {
                return None;
            }
        }
    }
    ENV.with(|e| e.set(env));
    Some(env)
}

/// Upcalls into Java (compositor thread).
pub mod up {
    use super::*;
    use jni::sys::jvalue;

    fn call(mid: impl Fn(&Jvm) -> jmethodID, args: &[jvalue]) {
        let Some(j) = JVM.get() else { return };
        let m = mid(j);
        if m.is_null() {
            return;
        }
        let Some(env) = thread_env() else { return };
        // SAFETY: valid env/class/method; args match the cached signature.
        unsafe { jcall!(env, CallStaticVoidMethodA, j.cls, m, args.as_ptr()) };
        clear_exception(env);
    }

    fn with_str<R>(s: Option<&str>, f: impl FnOnce(jobject) -> R) -> R {
        let Some(env) = thread_env() else { return f(std::ptr::null_mut()) };
        let js = s.map(|s| new_jstring(env, s)).unwrap_or(std::ptr::null_mut());
        let r = f(js);
        if !js.is_null() {
            // SAFETY: deleting our local ref.
            unsafe { jcall!(env, DeleteLocalRef, js) };
        }
        r
    }

    pub fn first_frame() {
        call(|j| j.first_frame, &[]);
        slog::logcat_i("first client frame presented -> notified app");
    }

    pub fn game_surface(window: Option<&str>, gpu: Option<&str>) {
        with_str(window, |w| with_str(gpu, |g| call(|j| j.game_surface, &[jvalue { l: w }, jvalue { l: g }])));
    }

    pub fn game_program(pid: i32, program: &str) {
        with_str(Some(program), |p| call(|j| j.game_program, &[jvalue { i: pid }, jvalue { l: p }]));
    }

    pub fn game_api(api: &str) {
        with_str(Some(api), |a| call(|j| j.game_api, &[jvalue { l: a }]));
    }

    /// onGameFrame upcalls so far (the HUD's frame count; read by the host tests).
    pub static GAME_FRAMES: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(0);

    pub fn game_frame() {
        GAME_FRAMES.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        call(|j| j.game_frame, &[]);
    }

    pub fn pointer_lock(locked: bool, x: i32, y: i32) {
        call(|j| j.pointer_lock, &[jvalue { z: locked as jboolean }, jvalue { i: x }, jvalue { i: y }]);
    }

    pub fn clipboard_text(utf8: &[u8]) {
        let Some(env) = thread_env() else { return };
        // SAFETY: valid env.
        let arr = unsafe { jcall!(env, NewByteArray, utf8.len() as jint) }.unwrap_or(std::ptr::null_mut());
        if arr.is_null() {
            clear_exception(env);
            return;
        }
        // SAFETY: copying our bytes into the new array.
        unsafe { jcall!(env, SetByteArrayRegion, arr, 0, utf8.len() as jint, utf8.as_ptr() as *const i8) };
        call(|j| j.clipboard, &[jvalue { l: arr }]);
        // SAFETY: our local ref.
        unsafe { jcall!(env, DeleteLocalRef, arr) };
    }

    pub fn clipboard_request() {
        call(|j| j.clipboard_request, &[]);
    }

    pub fn text_input(enabled: bool, program: &str, x: i32, y: i32, w: i32, h: i32) {
        with_str(Some(program), |p| call(|j| j.text_input, &[jvalue { z: enabled as jboolean }, jvalue { l: p }, jvalue { i: x }, jvalue { i: y }, jvalue { i: w }, jvalue { i: h }]));
    }

    pub fn bring_to_front(exe: &str, hwnd: u32) {
        with_str(Some(exe), |e| call(|j| j.bring_to_front, &[jvalue { l: e }, jvalue { j: hwnd as jlong }]));
    }
}

// ------------------------------------------------------------------ start / surface

fn set_runtime_dir(env: *mut JNIEnv, dir: jstring) {
    if let Some(d) = jstr(env, dir) {
        std::env::set_var("XDG_RUNTIME_DIR", d);
    }
}

fn start_thread() {
    if cfg::STARTED.swap(true, Relaxed) {
        slog::logcat_e("compositor thread already running: second start ignored");
        return;
    }
    let r = std::thread::Builder::new().name("wl-compositor".into()).spawn(|| {
        slog::logcat_i("compositor thread starting");
        crate::thread_priority();
        crate::server::run(None);
        slog::logcat_i("compositor thread exited");
    });
    if r.is_err() {
        slog::logcat_e("pthread_create failed");
        cfg::STARTED.store(false, Relaxed);
    }
}

#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeStart(env: *mut JNIEnv, _c: jclass, dir: jstring) {
    set_runtime_dir(env, dir);
    start_thread();
}

#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeStartWithSurface(env: *mut JNIEnv, _c: jclass, surface: jobject, dir: jstring, driver: jstring, lib: jstring, native: jstring) {
    set_runtime_dir(env, dir);
    if let Ok(mut d) = cfg::DRIVER.lock() {
        d.path = jstr(env, driver);
        d.library = jstr(env, lib);
        d.native_lib_dir = jstr(env, native);
    }
    if !surface.is_null() {
        #[cfg(target_os = "android")]
        {
            // SAFETY: valid env and android.view.Surface object.
            let w = unsafe { crate::ndk::ANativeWindow_fromSurface(env as *mut c_void, surface as *mut c_void) };
            crate::present::set_window(w);
            slog::logcat_i(&format!("output window bound ({w:p})"));
        }
    }
    start_thread();
}

#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetSessionLogDir(env: *mut JNIEnv, _c: jclass, dir: jstring) {
    slog::set_dir(jstr(env, dir).as_deref());
}

#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetSurface(env: *mut JNIEnv, _c: jclass, surface: jobject) {
    if surface.is_null() {
        crate::present::set_window(std::ptr::null_mut());
        return;
    }
    #[cfg(target_os = "android")]
    {
        // SAFETY: valid env and Surface.
        let w = unsafe { crate::ndk::ANativeWindow_fromSurface(env as *mut c_void, surface as *mut c_void) };
        crate::present::set_window(w);
    }
    let _ = env;
}

// ------------------------------------------------------------------ input

#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSendPointer(_e: *mut JNIEnv, _c: jclass, action: jint, x: jint, y: jint) {
    host::post(Msg::Pointer { action, x, y });
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSendTouch(_e: *mut JNIEnv, _c: jclass, action: jint, id: jint, x: jint, y: jint) {
    host::post(Msg::Touch { action, id, x, y });
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSendKey(_e: *mut JNIEnv, _c: jclass, evdev: jint, state: jint) {
    host::post(Msg::Key { evdev, state });
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSendSceneInput(_e: *mut JNIEnv, _c: jclass, ty: jint, a: jint, b: jint) {
    host::post(Msg::Scene { ty, a, b });
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeVsync(_e: *mut JNIEnv, _c: jclass, t: jlong) {
    host::post(Msg::Vsync(host::Vsync { frame_time_ns: t, ..Default::default() }));
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeCursorSnapshot(env: *mut JNIEnv, _c: jclass, out: jintArray) -> jint {
    if out.is_null() {
        return 0;
    }
    // SAFETY: valid env/array.
    let cap = unsafe { jcall!(env, GetArrayLength, out) }.unwrap_or(0).max(0) as usize;
    let mut buf = vec![0i32; cap.min(6 + crate::server::seat::CURSOR_MAX_PX)];
    let n = crate::server::seat::cursor_snapshot(&mut buf);
    if n > 0 {
        // SAFETY: n <= cap ints into the Java array.
        unsafe { jcall!(env, SetIntArrayRegion, out, 0, n, buf.as_ptr()) };
        clear_exception(env);
    }
    n
}

// ------------------------------------------------------------------ settings

#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetHideShell(_e: *mut JNIEnv, _c: jclass, v: jboolean) {
    cfg::HIDE_SHELL.store(v != 0, Relaxed);
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetOutputRefreshRate(_e: *mut JNIEnv, _c: jclass, hz: jfloat) {
    cfg::OUTPUT_REFRESH_MHZ.store(if hz > 1.0 { (hz * 1000.0 + 0.5) as i32 } else { 0 }, Relaxed);
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetOutputSize(_e: *mut JNIEnv, _c: jclass, w: jint, h: jint) {
    cfg::OUTPUT_W.store(w.max(0), Relaxed);
    cfg::OUTPUT_H.store(h.max(0), Relaxed);
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeResetFirstFrame(_e: *mut JNIEnv, _c: jclass) {
    cfg::FIRST_FRAME_DONE.store(false, Relaxed);
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetZeroCopy(_e: *mut JNIEnv, _c: jclass, on: jboolean) {
    let live = cfg::DISPLAY_UP.load(Relaxed);
    if !live {
        cfg::ZERO_COPY.store(on != 0, Relaxed);
    }
    host::post(Msg::ZeroCopy { on: on != 0, live });
    slog::logcat_i(&format!("zero-copy layer mode {}{}", if on != 0 { "on" } else { "off" }, if live { " (live)" } else { "" }));
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeZeroCopyFrames(_e: *mut JNIEnv, _c: jclass) -> jint {
    cfg::ZERO_COPY_LAST.load(Relaxed) as jint
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeZeroCopyLastFrameAgeMs(_e: *mut JNIEnv, _c: jclass) -> jint {
    cfg::last_zero_copy_age_ms()
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetUbwc(_e: *mut JNIEnv, _c: jclass, on: jboolean) {
    cfg::UBWC.store(on != 0, Relaxed);
    slog::logcat_i(&format!("compressed (UBWC) game buffers {}", if on != 0 { "on" } else { "off" }));
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetAsyncCopy(_e: *mut JNIEnv, _c: jclass, on: jboolean) {
    cfg::ASYNC_COPY.store(on != 0, Relaxed);
    slog::logcat_i(&format!("asynchronous copy path {}", if on != 0 { "on" } else { "off" }));
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetZeroCopyClientFence(_e: *mut JNIEnv, _c: jclass, on: jboolean) {
    cfg::ZC_CLIENT_FENCE.store(on != 0, Relaxed);
    slog::logcat_i(&format!("zero-copy client render fences {}", if on != 0 { "on" } else { "off" }));
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetAutoActivate(_e: *mut JNIEnv, _c: jclass, mode: jint) {
    cfg::AUTO_ACTIVATE.store(mode, Relaxed);
    slog::logcat_i(&format!("activation of windows the compositor focuses: {}",
                            if mode == 0 { "off" } else if mode == 2 { "synthetic click" } else { "bring to front via winhandler" }));
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetNoRenderNode(_e: *mut JNIEnv, _c: jclass, on: jboolean) {
    cfg::NO_RENDER_NODE.store(on != 0, Relaxed);
    if on != 0 {
        slog::logcat_i("debug: advertising no DRM device (main device 0:0)");
    }
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetLayerFrameRate(_e: *mut JNIEnv, _c: jclass, hz: jfloat) {
    crate::present::layer::set_frame_rate(hz);
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetScaleMode(_e: *mut JNIEnv, _c: jclass, mode: jint, align: jint) {
    cfg::SCALE_MODE.store(if (0..=4).contains(&mode) { mode } else { 1 }, Relaxed);
    cfg::SCALE_ALIGN.store(if (0..=2).contains(&align) { align } else { 0 }, Relaxed);
    slog::logcat_i(&format!("scale mode {mode} alignment {align}"));
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetFpsLimit(_e: *mut JNIEnv, _c: jclass, fps: jint) {
    cfg::FPS_LIMIT.store(fps.max(0), Relaxed);
    slog::logcat_i(&format!("fps limit {fps}"));
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeProbeDriver(env: *mut JNIEnv, _c: jclass, path: jstring) -> jstring {
    let p = jstr(env, path);
    let json = crate::probe::probe_driver(p.as_deref());
    new_jstring(env, &json)
}

// ------------------------------------------------------------------ logs

#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeLogDisplay(env: *mut JNIEnv, _c: jclass, m: jstring) {
    if let Some(s) = jstr(env, m) {
        slog::log("display", &s);
    }
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeLogPerf(env: *mut JNIEnv, _c: jclass, m: jstring) {
    if let Some(s) = jstr(env, m) {
        slog::log("perf", &s);
    }
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeLogColor(env: *mut JNIEnv, _c: jclass, m: jstring) {
    if let Some(s) = jstr(env, m) {
        slog::log("color", &s);
    }
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeLog(env: *mut JNIEnv, _c: jclass, area: jstring, m: jstring) {
    let a = jstr(env, area).filter(|a| !a.is_empty()).unwrap_or_else(|| "app".into());
    if let Some(s) = jstr(env, m) {
        slog::log(&a, &s);
    }
}

// ------------------------------------------------------------------ HDR10 output

#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetHdrRequest(env: *mut JNIEnv, _c: jclass, mode: jint, source: jstring, dxvk: jboolean, zc: jboolean) {
    let s = jstr(env, source).unwrap_or_else(|| "environment".into());
    crate::server::color::set_request(mode, &s, dxvk != 0, zc != 0);
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetHdrDisplay(env: *mut JNIEnv, _c: jclass, id: jint, name: jstring, formats: jstring, hdr10: jboolean,
    max: jfloat, max_avg: jfloat, min: jfloat, ratio_avail: jboolean, ratio: jfloat, api: jint) {
    let n = jstr(env, name).unwrap_or_default();
    let f = jstr(env, formats).unwrap_or_default();
    crate::server::color::set_display(id, &n, &f, hdr10 != 0, max, max_avg, min, ratio_avail != 0, ratio, api);
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeHdrSdrRatioSample(_e: *mut JNIEnv, _c: jclass, ratio: jfloat, listener: jboolean) {
    crate::server::color::ratio_sample(ratio, listener != 0);
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeHdrLastFrameAgeMs(_e: *mut JNIEnv, _c: jclass) -> jint {
    crate::server::color::last_frame_age_ms()
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeHdrGateState(_e: *mut JNIEnv, _c: jclass) -> jint {
    crate::server::color::gate_state()
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeHdrSessionEnd(_e: *mut JNIEnv, _c: jclass) {
    crate::server::color::session_end();
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeHdrOnScreen(_e: *mut JNIEnv, _c: jclass) -> jboolean {
    crate::server::color::hdr_on_screen() as jboolean
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetHdrSdrWhite(_e: *mut JNIEnv, _c: jclass, nits: jfloat) {
    crate::server::color::set_sdr_white(nits);
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetHdrOutput(_e: *mut JNIEnv, _c: jclass, on: jboolean) {
    if cfg::DISPLAY_UP.load(Relaxed) {
        host::post(Msg::HdrOutput(on != 0));
    } else {
        crate::server::color::set_output(on != 0);
    }
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeHdrOutput(_e: *mut JNIEnv, _c: jclass) -> jboolean {
    crate::server::color::output() as jboolean
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeHdrToneMappedOnScreen(_e: *mut JNIEnv, _c: jclass) -> jboolean {
    crate::server::color::tonemapped_on_screen() as jboolean
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeHdrState(_e: *mut JNIEnv, _c: jclass) -> jint {
    crate::server::color::hdr_state()
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeHdrEnvSample(_e: *mut JNIEnv, _c: jclass, thermal: jint, headroom: jfloat, brightness: jint, mode: jint) {
    crate::server::color::env_sample(thermal, nan_to(headroom, -1.0), brightness, mode);
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetHdrHighestRatio(_e: *mut JNIEnv, _c: jclass, r: jfloat) {
    crate::server::color::set_highest_ratio(nan_to(r, -1.0));
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeHdrScreenHeadroom(_e: *mut JNIEnv, _c: jclass) -> jfloat {
    crate::server::color::screen_headroom().0
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeHdrScreenHeadroomWhy(env: *mut JNIEnv, _c: jclass) -> jstring {
    let why: String = crate::server::color::screen_headroom().1.chars().take(199).collect();
    new_jstring(env, &why)
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeHdrNoteHeadroomRequest(_e: *mut JNIEnv, _c: jclass, r: jfloat) {
    crate::server::color::note_headroom_request(r);
}

// ------------------------------------------------------------------ screen effects (bwl_fx)

#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetUpscaler(_e: *mut JNIEnv, _c: jclass, mode: jint) {
    bwl_fx::EffectsControl::global().set_scaling(mode);
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetUpscaleSharpness(_e: *mut JNIEnv, _c: jclass, v: jint) {
    bwl_fx::EffectsControl::global().set_upscale_sharpness(v);
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetCas(_e: *mut JNIEnv, _c: jclass, on: jboolean, v: jint) {
    bwl_fx::EffectsControl::global().set_cas(on != 0, v);
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetHdr(_e: *mut JNIEnv, _c: jclass, on: jboolean) {
    bwl_fx::EffectsControl::global().set_hdr(on != 0);
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetDeband(_e: *mut JNIEnv, _c: jclass, on: jboolean, v: jint) {
    bwl_fx::EffectsControl::global().set_deband(on != 0, v);
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetScreenEffects(_e: *mut JNIEnv, _c: jclass, b: jfloat, c: jfloat, g: jfloat, s: jfloat, fxaa: jboolean, toon: jboolean, crt: jboolean, ntsc: jboolean) {
    bwl_fx::EffectsControl::global().set_screen(b, c, g, s, fxaa != 0, toon != 0, crt != 0, ntsc != 0);
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetLookName(env: *mut JNIEnv, _c: jclass, name: jstring) {
    let n = jstr(env, name);
    bwl_fx::EffectsControl::global().set_look(n.as_deref());
}

// ------------------------------------------------------------------ clipboard + IME

#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetClipboardText(env: *mut JNIEnv, _c: jclass, a: jbyteArray) {
    host::post(Msg::ClipboardText(jbytes(env, a)));
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetClipboardPending(_e: *mut JNIEnv, _c: jclass) {
    host::post(Msg::ClipboardPending);
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeTextInputCommit(env: *mut JNIEnv, _c: jclass, a: jbyteArray) {
    let v = jbytes(env, a);
    if !v.is_empty() {
        host::post(Msg::TextCommit(v));
    }
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeTextInputPreedit(env: *mut JNIEnv, _c: jclass, a: jbyteArray, b: jint, e: jint) {
    host::post(Msg::TextPreedit(jbytes(env, a), b, e));
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeTextInputDelete(_e: *mut JNIEnv, _c: jclass, before: jint, after: jint) {
    host::post(Msg::TextDelete(before, after));
}

// ------------------------------------------------------------------ frame generation

#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetFrameGenEngine(_e: *mut JNIEnv, _c: jclass, kind: jint) {
    crate::hooks::fg_set_engine(kind);
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetFrameGenArmed(_e: *mut JNIEnv, _c: jclass, armed: jboolean, mult: jint) {
    crate::hooks::fg_set_armed(armed != 0, mult);
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetLsfgCachePath(env: *mut JNIEnv, _c: jclass, p: jstring) {
    let p = jstr(env, p);
    crate::hooks::fg_set_cache_path(p.as_deref());
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetFrameGenTuning(_e: *mut JNIEnv, _c: jclass, flow: jfloat, hz: jfloat) {
    crate::hooks::fg_set_tuning(flow, hz);
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetWinFgTuning(_e: *mut JNIEnv, _c: jclass, model: jint, preset: jint) {
    crate::hooks::fg_set_winfg_tuning(model, preset);
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeSetLsfgModel(_e: *mut JNIEnv, _c: jclass, model: jint, detail: jint) {
    crate::hooks::fg_set_lsfg_model(model, detail);
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeFrameGenProblem(_e: *mut JNIEnv, _c: jclass) -> jint {
    crate::hooks::fg_problem()
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeFrameGenCapsReason(env: *mut JNIEnv, _c: jclass) -> jstring {
    new_jstring(env, &crate::hooks::fg_caps_reason())
}
#[no_mangle]
pub extern "system" fn Java_com_winlator_star_wayland_WaylandCompositor_nativeFrameGenStats(env: *mut JNIEnv, _c: jclass) -> jfloatArray {
    let st = crate::hooks::fg_stats();
    let n = st.len() as jint;
    // SAFETY: valid env.
    let arr = unsafe { jcall!(env, NewFloatArray, n) }.unwrap_or(std::ptr::null_mut());
    if arr.is_null() {
        clear_exception(env);
        return arr;
    }
    // SAFETY: `n` floats into the new array of `n`.
    unsafe { jcall!(env, SetFloatArrayRegion, arr, 0, n, st.as_ptr()) };
    arr
}

// ------------------------------------------------------------------ the table

macro_rules! entries {
    ($($name:ident: $sig:literal),* $(,)?) => {
        vec![$( (stringify!($name), $sig, paste_fn!($name)) ),*]
    };
}
macro_rules! paste_fn {
    ($name:ident) => { native_ptr(stringify!($name)) };
}

/// The Rust implementation of a native by name (the Java_* function of this library).
fn native_ptr(name: &str) -> *mut c_void {
    let Ok(sym) = CString::new(format!("Java_com_winlator_star_wayland_WaylandCompositor_{name}")) else { return std::ptr::null_mut() };
    let mut info: libc::Dl_info = unsafe_zeroed();
    // SAFETY: dladdr on a function of this library finds our own handle; dlsym looks the symbol up there.
    unsafe {
        if libc::dladdr(native_ptr as *const c_void, &mut info) == 0 || info.dli_fname.is_null() {
            return std::ptr::null_mut();
        }
        let h = libc::dlopen(info.dli_fname, libc::RTLD_NOW | libc::RTLD_NOLOAD);
        if h.is_null() {
            return std::ptr::null_mut();
        }
        libc::dlsym(h, sym.as_ptr())
    }
}

fn unsafe_zeroed() -> libc::Dl_info {
    // SAFETY: Dl_info is a plain C struct; all-zero is a valid (empty) value.
    unsafe { std::mem::zeroed() }
}

/// (name, JNI signature, Rust function) for every native, the same list both nativeBind directions use.
pub fn table() -> Vec<(&'static str, &'static str, *mut c_void)> {
    entries! {
        nativeSetClipboardText: "([B)V",
        nativeSetClipboardPending: "()V",
        nativeTextInputCommit: "([B)V",
        nativeTextInputPreedit: "([BII)V",
        nativeTextInputDelete: "(II)V",
        nativeStart: "(Ljava/lang/String;)V",
        nativeSetSessionLogDir: "(Ljava/lang/String;)V",
        nativeStartWithSurface: "(Landroid/view/Surface;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V",
        nativeSetSurface: "(Landroid/view/Surface;)V",
        nativeSendPointer: "(III)V",
        nativeSendKey: "(II)V",
        nativeVsync: "(J)V",
        nativeSetHideShell: "(Z)V",
        nativeSetOutputRefreshRate: "(F)V",
        nativeResetFirstFrame: "()V",
        nativeSetZeroCopy: "(Z)V",
        nativeZeroCopyFrames: "()I",
        nativeZeroCopyLastFrameAgeMs: "()I",
        nativeSetUbwc: "(Z)V",
        nativeSetAsyncCopy: "(Z)V",
        nativeSetZeroCopyClientFence: "(Z)V",
        nativeProbeDriver: "(Ljava/lang/String;)Ljava/lang/String;",
        nativeSetAutoActivate: "(I)V",
        nativeSetNoRenderNode: "(Z)V",
        nativeSetLayerFrameRate: "(F)V",
        nativeLogDisplay: "(Ljava/lang/String;)V",
        nativeLogPerf: "(Ljava/lang/String;)V",
        nativeSetOutputSize: "(II)V",
        nativeSetHdrRequest: "(ILjava/lang/String;ZZ)V",
        nativeSetHdrDisplay: "(ILjava/lang/String;Ljava/lang/String;ZFFFZFI)V",
        nativeHdrSdrRatioSample: "(FZ)V",
        nativeHdrLastFrameAgeMs: "()I",
        nativeHdrGateState: "()I",
        nativeHdrSessionEnd: "()V",
        nativeHdrOnScreen: "()Z",
        nativeLogColor: "(Ljava/lang/String;)V",
        nativeLog: "(Ljava/lang/String;Ljava/lang/String;)V",
        nativeSetHdrSdrWhite: "(F)V",
        nativeSetHdrOutput: "(Z)V",
        nativeHdrOutput: "()Z",
        nativeHdrToneMappedOnScreen: "()Z",
        nativeHdrState: "()I",
        nativeHdrEnvSample: "(IFII)V",
        nativeSetHdrHighestRatio: "(F)V",
        nativeHdrScreenHeadroom: "()F",
        nativeHdrScreenHeadroomWhy: "()Ljava/lang/String;",
        nativeHdrNoteHeadroomRequest: "(F)V",
        nativeSetScaleMode: "(II)V",
        nativeSetUpscaler: "(I)V",
        nativeSetUpscaleSharpness: "(I)V",
        nativeSetCas: "(ZI)V",
        nativeSetHdr: "(Z)V",
        nativeSetDeband: "(ZI)V",
        nativeSetScreenEffects: "(FFFFZZZZ)V",
        nativeSetLookName: "(Ljava/lang/String;)V",
        nativeSetFpsLimit: "(I)V",
        nativeSendSceneInput: "(III)V",
        nativeSetFrameGenEngine: "(I)V",
        nativeSetFrameGenArmed: "(ZI)V",
        nativeSetLsfgCachePath: "(Ljava/lang/String;)V",
        nativeSetFrameGenTuning: "(FF)V",
        nativeSetWinFgTuning: "(II)V",
        nativeSetLsfgModel: "(II)V",
        nativeFrameGenProblem: "()I",
        nativeFrameGenCapsReason: "()Ljava/lang/String;",
        nativeFrameGenStats: "()[F",
        nativeCursorSnapshot: "([I)I",
        nativeSendTouch: "(IIII)V",
    }
}

#[cfg(test)]
mod tests {
    #[test]
    fn table_has_all_68_unique_natives() {
        let t = super::table();
        assert_eq!(t.len(), 68);
        let mut names: Vec<&str> = t.iter().map(|e| e.0).collect();
        names.sort();
        names.dedup();
        assert_eq!(names.len(), 68);
    }
}
