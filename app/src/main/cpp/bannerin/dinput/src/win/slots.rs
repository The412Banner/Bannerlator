//! The four slot files, opened the way the XInput DLL opens them (xinput.c slot_open / slot_read):
//! FAKE_EVDEV_MEMFD_PATHS names them as unix paths; each is mapped read-only (Wine maps read-only
//! file views MAP_SHARED, so every publish is visible at once) through the first DOS path form
//! that works (kernel32's wine_get_dos_file_name, then "\\?\unix\...", then "Z:\..."). A retired,
//! replaced or missing file is re-opened lazily, at most once a second.
//!
//! BANNERIN_DINPUT_PATHMODE   auto (default) | wine | unix | z

use alloc::vec::Vec;
use core::ffi::c_void;
use core::sync::atomic::{AtomicU32, AtomicUsize, Ordering};

use super::ffi::*;
use super::rt::{env, env_is, Lock, W};
use crate::slot::*;

pub const SLOTS: usize = 4;
const REOPEN_MS: u64 = 1000;

#[derive(Clone, Copy, PartialEq, Eq)]
enum PathMode {
    Auto,
    Wine,
    Unix,
    Z,
}

struct Slot {
    index: u32,
    configured: bool,
    unix_path: Vec<u8>,
    view: Option<View>,
    instance: u64,
    next_open: u64,
    missing_logged: bool,
    words: [u32; COPY_WORDS],
    have_words: bool,
    ctl: Option<Ctl>,
    ctl_gen: u32,
}

impl Slot {
    const fn new(index: u32) -> Slot {
        Slot {
            index,
            configured: false,
            unix_path: Vec::new(),
            view: None,
            instance: 0,
            next_open: 0,
            missing_logged: false,
            words: [0; COPY_WORDS],
            have_words: false,
            ctl: None,
            ctl_gen: 0,
        }
    }
}

static SLOT0: Lock<Slot> = Lock::new(Slot::new(0));
static SLOT1: Lock<Slot> = Lock::new(Slot::new(1));
static SLOT2: Lock<Slot> = Lock::new(Slot::new(2));
static SLOT3: Lock<Slot> = Lock::new(Slot::new(3));

fn slot_lock(i: usize) -> Option<&'static Lock<Slot>> {
    match i {
        0 => Some(&SLOT0),
        1 => Some(&SLOT1),
        2 => Some(&SLOT2),
        3 => Some(&SLOT3),
        _ => None,
    }
}

static INIT: AtomicU32 = AtomicU32::new(0); // 0 not yet, 1 running, 2 done
static MASK: AtomicU32 = AtomicU32::new(0);
static PATHMODE: AtomicU32 = AtomicU32::new(0);
static WINE_DOS: AtomicUsize = AtomicUsize::new(0);

type WineDos = unsafe extern "C" fn(*const u8) -> *mut WCHAR;

fn pathmode() -> PathMode {
    match PATHMODE.load(Ordering::Relaxed) {
        1 => PathMode::Wine,
        2 => PathMode::Unix,
        3 => PathMode::Z,
        _ => PathMode::Auto,
    }
}

/// Read FAKE_EVDEV_MEMFD_PATHS once (thread-safe; later callers wait for the first).
pub fn init() {
    if INIT.load(Ordering::Acquire) == 2 {
        return;
    }
    if INIT.compare_exchange(0, 1, Ordering::AcqRel, Ordering::Acquire).is_err() {
        while INIT.load(Ordering::Acquire) != 2 {
            unsafe { Sleep(0) };
        }
        return;
    }
    let pm = if env_is(wide!("BANNERIN_DINPUT_PATHMODE"), "wine") {
        1
    } else if env_is(wide!("BANNERIN_DINPUT_PATHMODE"), "unix") {
        2
    } else if env_is(wide!("BANNERIN_DINPUT_PATHMODE"), "z") {
        3
    } else {
        0
    };
    PATHMODE.store(pm, Ordering::Relaxed);
    let k32 = unsafe { GetModuleHandleW(wide!("kernel32.dll")) };
    if !k32.is_null() {
        let f = unsafe { GetProcAddress(k32, b"wine_get_dos_file_name\0".as_ptr()) };
        WINE_DOS.store(f as usize, Ordering::Relaxed);
    }
    let mut mask = 0u32;
    if let Some(paths) = env(wide!("FAKE_EVDEV_MEMFD_PATHS")) {
        mask = parse_paths(&paths, |slot, p| {
            if let Some(l) = slot_lock(slot as usize) {
                let mut s = l.lock();
                s.unix_path = utf16_to_utf8(p);
                s.configured = true;
            }
        });
    }
    MASK.store(mask, Ordering::Relaxed);
    let modes = ["auto", "wine", "unix", "z"];
    log!(
        "slots {:#x} from FAKE_EVDEV_MEMFD_PATHS, paths {}{}",
        mask,
        modes[pm as usize],
        if WINE_DOS.load(Ordering::Relaxed) == 0 { " (no wine_get_dos_file_name)" } else { "" }
    );
    INIT.store(2, Ordering::Release);
}

pub fn mask() -> u32 {
    init();
    MASK.load(Ordering::Relaxed)
}

fn utf16_to_utf8(w: &[WCHAR]) -> Vec<u8> {
    let n = unsafe { WideCharToMultiByte(CP_UTF8, 0, w.as_ptr(), w.len() as i32, core::ptr::null_mut(), 0, core::ptr::null(), core::ptr::null_mut()) };
    if n <= 0 {
        return Vec::new();
    }
    let mut v = alloc::vec![0u8; n as usize];
    unsafe { WideCharToMultiByte(CP_UTF8, 0, w.as_ptr(), w.len() as i32, v.as_mut_ptr(), n, core::ptr::null(), core::ptr::null_mut()) };
    v
}

/// `prefix` + the unix path with '/' turned into '\', NUL-terminated.
fn dos_prefixed(u: &[u8], prefix: &str) -> Option<Vec<WCHAR>> {
    let n = unsafe { MultiByteToWideChar(CP_UTF8, 0, u.as_ptr(), u.len() as i32, core::ptr::null_mut(), 0) };
    if n <= 0 {
        return None;
    }
    let mut v: Vec<WCHAR> = prefix.encode_utf16().collect();
    let start = v.len();
    v.resize(start + n as usize, 0);
    unsafe { MultiByteToWideChar(CP_UTF8, 0, u.as_ptr(), u.len() as i32, v.as_mut_ptr().add(start), n) };
    for c in v[start..].iter_mut() {
        if *c == b'/' as u16 {
            *c = b'\\' as u16;
        }
    }
    v.push(0);
    Some(v)
}

fn dos_path(u: &[u8], mode: PathMode) -> Option<Vec<WCHAR>> {
    match mode {
        PathMode::Wine => {
            let f = WINE_DOS.load(Ordering::Relaxed);
            if f == 0 {
                return None;
            }
            let mut c: Vec<u8> = u.to_vec();
            c.push(0);
            let f: WineDos = unsafe { core::mem::transmute(f) };
            let p = unsafe { f(c.as_ptr()) };
            if p.is_null() {
                return None;
            }
            let n = super::rt::wlen(p, 32768);
            let mut v = unsafe { core::slice::from_raw_parts(p, n) }.to_vec();
            v.push(0);
            unsafe { HeapFree(GetProcessHeap(), 0, p as *mut c_void) }; // process-heap memory
            Some(v)
        }
        PathMode::Unix => dos_prefixed(u, "\\\\?\\unix"),
        PathMode::Z => dos_prefixed(u, "Z:"),
        PathMode::Auto => None,
    }
}

/// Map `path` read-only as slot `slot`'s file: Ok(view) = a live slot file, Err(false) = could not
/// open/map it, Err(true) = there but not a live slot file.
fn map_path(path: &[WCHAR], slot: u32) -> Result<View, bool> {
    unsafe {
        let f = CreateFileW(
            path.as_ptr(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            core::ptr::null_mut(),
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            core::ptr::null_mut(),
        );
        if f == INVALID_HANDLE_VALUE {
            return Err(false);
        }
        let mut size = 0i64;
        if GetFileSizeEx(f, &mut size) == 0 || size < FILE_SIZE as i64 {
            CloseHandle(f);
            return Err(true);
        }
        let m = CreateFileMappingW(f, core::ptr::null_mut(), PAGE_READONLY, 0, FILE_SIZE as u32, core::ptr::null());
        CloseHandle(f);
        if m.is_null() {
            return Err(false);
        }
        let v = MapViewOfFile(m, FILE_MAP_READ, 0, 0, FILE_SIZE);
        CloseHandle(m); // the view keeps the section alive
        if v.is_null() {
            return Err(false);
        }
        let view = View(v as *const u8);
        if !view.valid(slot) || view.retired() {
            UnmapViewOfFile(v);
            return Err(true);
        }
        Ok(view)
    }
}

fn slot_open(s: &mut Slot) -> bool {
    const ORDER: [PathMode; 3] = [PathMode::Wine, PathMode::Unix, PathMode::Z];
    let pm = pathmode();
    let mut there = false;
    for mode in ORDER {
        if pm != PathMode::Auto && mode != pm {
            continue;
        }
        let Some(p) = dos_path(&s.unix_path, mode) else { continue };
        match map_path(&p, s.index) {
            Ok(v) => {
                s.view = Some(v);
                s.instance = v.instance();
                s.have_words = false;
                s.ctl = None;
                s.missing_logged = false;
                log!(
                    "slot {} attached: {} (instance {:016x}, writer pid {}, format minor {})",
                    s.index,
                    W(&p[..p.len() - 1]),
                    s.instance,
                    v.writer_pid(),
                    v.minor()
                );
                return true;
            }
            Err(t) => {
                there = t;
                if t {
                    break; // the file is there but not live: another path form names the same file
                }
            }
        }
    }
    if !s.missing_logged {
        log!(
            "slot {}: {} {}; retrying once a second",
            s.index,
            core::str::from_utf8(&s.unix_path).unwrap_or("?"),
            if there { "is not a live slot file (retired or foreign)" } else { "cannot be opened yet" }
        );
        s.missing_logged = true;
    }
    false
}

fn slot_close(s: &mut Slot) {
    if let Some(v) = s.view.take() {
        unsafe { UnmapViewOfFile(v.0 as *const c_void) };
    }
    s.have_words = false;
    s.ctl = None;
}

/// Under the slot lock: a usable view, (re)opening it if due.
fn view_of(s: &mut Slot) -> Option<View> {
    if !s.configured {
        return None;
    }
    if let Some(v) = s.view {
        if v.retired() {
            log!("slot {}: the app retired its file (session end or a new file), re-opening", s.index);
            slot_close(s);
        }
    }
    if s.view.is_none() {
        let now = unsafe { GetTickCount64() };
        if s.next_open != 0 && now < s.next_open {
            return None;
        }
        s.next_open = now + REOPEN_MS;
        if !slot_open(s) {
            return None;
        }
    }
    s.view
}

/// The slot's current pad state: Some(pad) with the latest published state (the last good one if
/// the writer kept lapping this read), None while the slot has no live file.
pub fn pad(slot: usize) -> Option<Pad> {
    init();
    let l = slot_lock(slot)?;
    let mut s = l.lock();
    let v = view_of(&mut s)?;
    let mut w = [0u32; COPY_WORDS];
    if v.snapshot(&mut w, SNAP_ATTEMPTS) {
        s.words = w;
        s.have_words = true;
    } else if s.have_words {
        w = s.words;
    } else {
        return None;
    }
    Some(Pad::from_words(&w))
}

/// The slot's latest publish number without reading the state (one acquire load), or None.
pub fn published(slot: usize) -> Option<u32> {
    init();
    let l = slot_lock(slot)?;
    let mut s = l.lock();
    let v = view_of(&mut s)?;
    Some(v.published())
}

/// The slot's control block (re-read only when its gen changed), or None without one.
pub fn ctl(slot: usize) -> Option<Ctl> {
    init();
    let l = slot_lock(slot)?;
    let mut s = l.lock();
    let v = view_of(&mut s)?;
    if !v.ctl_present() {
        return None;
    }
    let g = v.ctl_gen();
    if s.ctl.is_none() || g != s.ctl_gen {
        if let Some(c) = v.ctl_read(CTL_ATTEMPTS) {
            s.ctl = Some(c);
            s.ctl_gen = c.gen;
        }
    }
    s.ctl
}

pub fn configured(slot: usize) -> bool {
    mask() & (1 << slot) != 0
}
