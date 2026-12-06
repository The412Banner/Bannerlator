//! The DLL: slot files, rumble, reads, the direct path, the live mode switch and the exports.
//! Section by section the former src/xinput.c, with the same locking: a slot's SRW lock is held
//! (exclusive) for every read of its file, so the view is never unmapped under a reader; the mode
//! lock is held shared by every API call and exclusive while a control change is applied (order:
//! mode lock, then a slot lock).

#![allow(non_snake_case)]

use core::ffi::c_void;
use core::ptr::{null, null_mut, read_unaligned, write_unaligned};
use core::sync::atomic::{AtomicBool, AtomicI32, AtomicUsize, Ordering};

use super::ffi::*;
use super::log::{self, Cz, Hex, Hex08};
use super::rt::*;
use crate::logic::*;
use crate::reader::*;

pub const VERSION: &str = "1.3";

#[cfg(target_arch = "arm64ec")]
pub const BUILD: &str = "arm64ec half of ARM64X";
#[cfg(target_arch = "aarch64")]
pub const BUILD: &str = "aarch64 half of ARM64X";
#[cfg(target_arch = "x86_64")]
pub const BUILD: &str = "x86_64";
#[cfg(target_arch = "x86")]
pub const BUILD: &str = "i386";

/// The status datagram's build byte: 1 x86_64, 2 i386, 3 ARM64EC half of ARM64X, 4 ARM64 half.
#[cfg(target_arch = "arm64ec")]
const BUILD_CODE: u8 = 3;
#[cfg(target_arch = "aarch64")]
const BUILD_CODE: u8 = 4;
#[cfg(target_arch = "x86_64")]
const BUILD_CODE: u8 = 1;
#[cfg(target_arch = "x86")]
const BUILD_CODE: u8 = 2;

/// Marker every DLL carries (build.sh checks it; fwd_load refuses a forward target that has it).
#[used]
static MARKER: [u8; 16] = *b"BANNERIN-XInput\0";

// ---- the public XInput types, laid out as the API documents them ----------------------------

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct XGamepad {
    pub wButtons: u16,
    pub bLeftTrigger: u8,
    pub bRightTrigger: u8,
    pub sThumbLX: i16,
    pub sThumbLY: i16,
    pub sThumbRX: i16,
    pub sThumbRY: i16,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct XState {
    pub dwPacketNumber: u32,
    pub Gamepad: XGamepad,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct XVibration {
    pub wLeftMotorSpeed: u16,
    pub wRightMotorSpeed: u16,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct XCapabilities {
    pub Type: u8,
    pub SubType: u8,
    pub Flags: u16,
    pub Gamepad: XGamepad,
    pub Vibration: XVibration,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct XCapabilitiesEx {
    pub Capabilities: XCapabilities,
    pub VendorId: u16,
    pub ProductId: u16,
    pub VersionNumber: u16,
    pub unk1: u16,
    pub unk2: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct XBatteryInformation {
    pub BatteryType: u8,
    pub BatteryLevel: u8,
}

pub type Guid = [u8; 16];

const _: () = {
    assert!(core::mem::size_of::<XGamepad>() == 12);
    assert!(core::mem::size_of::<XState>() == 16);
    assert!(core::mem::size_of::<XVibration>() == 4);
    assert!(core::mem::size_of::<XCapabilities>() == 20);
    assert!(core::mem::size_of::<XCapabilitiesEx>() == 32);
    assert!(core::mem::size_of::<XBatteryInformation>() == 2);
    assert!(core::mem::size_of::<Keystroke>() == 8);
};

const SLOTS: u32 = 4;
const USER_ANY: u32 = 0xff;
const FLAG_GAMEPAD: u32 = 0x1;
const DEVTYPE_GAMEPAD: u8 = 0x01;
const DEVSUBTYPE_GAMEPAD: u8 = 0x01;
const BATTERY_DEVTYPE_GAMEPAD: u8 = 0x00;
const BATTERY_DEVTYPE_HEADSET: u8 = 0x01;
const BATTERY_TYPE_DISCONNECTED: u8 = 0x00;
const BATTERY_TYPE_WIRED: u8 = 0x01;
const BATTERY_LEVEL_EMPTY: u8 = 0x00;
const BATTERY_LEVEL_FULL: u8 = 0x03;
/// What XInputGetCapabilitiesEx reports: the Xbox 360 wired pad the evdev side presents too
/// (FAKE_EVDEV_IDENTITY=xbox360).
const VID: u16 = 0x045e;
const PID: u16 = 0x028e;
const PVER: u16 = 0x0114;

const REOPEN_MS: u64 = 1000;
const SNAP_ATTEMPTS: u32 = 64;

const PATH_AUTO: u32 = 0;
const PATH_WINE: u32 = 1;
const PATH_UNIX: u32 = 2;
const PATH_Z: u32 = 3;
const PATH_MODES: [&str; 4] = ["auto", "wine", "unix", "z"];

fn to_gamepad(p: &Pad) -> XGamepad {
    XGamepad {
        wButtons: p.buttons,
        bLeftTrigger: p.lt,
        bRightTrigger: p.rt,
        sThumbLX: p.lx,
        sThumbLY: p.ly,
        sThumbRX: p.rx,
        sThumbRY: p.ry,
    }
}

// ---- state -----------------------------------------------------------------------------------

/// Set once, in init_once.
struct SlotCfg {
    configured: bool,
    /// UTF-8, NUL-terminated, process heap (kept for the process lifetime)
    unix_path: *mut u8,
}

struct Config {
    slots: [SlotCfg; SLOTS as usize],
    pathmode: u32,
    rumble_port: u32,
    mask: u32,
    wine_dos: usize,
}

static CFG: Racy<Config> = Racy::new(Config {
    slots: [const { SlotCfg { configured: false, unix_path: null_mut() } }; SLOTS as usize],
    pathmode: PATH_AUTO,
    rumble_port: RUMBLE_PORT,
    mask: 0,
    wine_dos: 0,
});

/// The configuration (read only; valid once bxi_init has run).
fn cfg() -> &'static Config {
    unsafe { &*CFG.get() }
}

/// What a slot's lock protects.
struct SlotState {
    /// read-only MAP_SHARED view of the slot file, or null
    view: *const u8,
    instance: u64,
    /// earliest next open attempt (GetTickCount64), 0 = now
    next_open: u64,
    missing_logged: bool,
    words: [u32; COPY_WORDS],
    have_words: bool,
    // XInputGetState / GetStateEx
    seen_counts: [u32; BUTTONS],
    seen_instance: u64,
    seen_valid: bool,
    key_pub: u32,
    key_instance: u64,
    key_taps: u16,
    key_valid: bool,
    packet: u32,
    // XInputGetKeystroke
    keys: KeyReader,
    // rumble
    rumble: Rumble,
    // rumble diagnostics (rate-limited log lines)
    set_logged: bool,
    logged_on: bool,
    motor_log_tick: u32,
    nc_log_tick: u32,
    motor_suppressed: u32,
    nc_suppressed: u32,
    // forward mode: the copy's last packet number (ours stays monotonic across modes)
    fwd_packet: u32,
    fwd_valid: bool,
}

struct Slot {
    lock: Srw,
    st: Racy<SlotState>,
    guide_cancel: AtomicI32,
}

impl Slot {
    const fn new() -> Slot {
        Slot {
            lock: Srw::new(),
            st: Racy::new(SlotState {
                view: null(),
                instance: 0,
                next_open: 0,
                missing_logged: false,
                words: [0; COPY_WORDS],
                have_words: false,
                seen_counts: [0; BUTTONS],
                seen_instance: 0,
                seen_valid: false,
                key_pub: 0,
                key_instance: 0,
                key_taps: 0,
                key_valid: false,
                packet: 0,
                keys: KeyReader::new(),
                rumble: Rumble::new(),
                set_logged: false,
                logged_on: false,
                motor_log_tick: 0,
                nc_log_tick: 0,
                motor_suppressed: 0,
                nc_suppressed: 0,
                fwd_packet: 0,
                fwd_valid: false,
            }),
            guide_cancel: AtomicI32::new(0),
        }
    }
}

static SLOT_TABLE: [Slot; SLOTS as usize] = [const { Slot::new() }; SLOTS as usize];

fn slot(idx: u32) -> &'static Slot {
    &SLOT_TABLE[(idx & 3) as usize]
}

/// The slot's state. Only while holding its lock.
#[allow(clippy::mut_from_ref)]
unsafe fn state(s: &'static Slot) -> &'static mut SlotState {
    &mut *s.st.get()
}

static INIT: Once = Once::new();
static MODULE: AtomicUsize = AtomicUsize::new(0);
static ENABLED: AtomicI32 = AtomicI32::new(1);
/// This DLL's file name for log lines (set in DllMain, while logging is on).
static DLLNAME: Racy<[u8; 64]> = Racy::new(dllname_init());

const fn dllname_init() -> [u8; 64] {
    let mut a = [0u8; 64];
    let s = b"xinput";
    let mut i = 0;
    while i < s.len() {
        a[i] = s[i];
        i += 1;
    }
    a
}

fn dllname() -> Cz<'static> {
    Cz(unsafe { &*DLLNAME.get() })
}

fn enabled() -> bool {
    ENABLED.load(Ordering::Acquire) != 0
}

type WineDosFn = unsafe extern "C" fn(*const u8) -> *mut WCHAR;

/// The length of a NUL-terminated byte string.
fn cstrlen(p: *const u8) -> usize {
    let mut n = 0;
    unsafe {
        while *p.add(n) != 0 {
            n += 1;
        }
    }
    n
}

fn unix_path(idx: u32) -> Cz<'static> {
    let p = cfg().slots[(idx & 3) as usize].unix_path;
    if p.is_null() {
        return Cz(&[]);
    }
    Cz(unsafe { core::slice::from_raw_parts(p, cstrlen(p)) })
}

// ---- configuration ---------------------------------------------------------------------------

fn take_path(c: &mut Config, slot: u32, p: &[WCHAR]) {
    unsafe {
        let n = WideCharToMultiByte(CP_UTF8, 0, p.as_ptr(), p.len() as i32, null_mut(), 0, null(), null_mut());
        if n <= 0 {
            return;
        }
        let Some(u) = HeapBuf::<u8>::alloc(n as usize + 1) else { return };
        WideCharToMultiByte(CP_UTF8, 0, p.as_ptr(), p.len() as i32, u.0, n, null(), null_mut());
        *u.0.add(n as usize) = 0;
        let s = &mut c.slots[(slot & 3) as usize];
        s.unix_path = u.leak();
        s.configured = true;
        c.mask |= 1 << slot;
    }
}

unsafe extern "system" fn init_once(_: *mut INIT_ONCE, _: *mut c_void, _: *mut *mut c_void) -> BOOL {
    let c = &mut *CFG.get();
    if env_is(wide!("BANNERIN_XINPUT_PATHMODE"), wide!("wine")) {
        c.pathmode = PATH_WINE;
    } else if env_is(wide!("BANNERIN_XINPUT_PATHMODE"), wide!("unix")) {
        c.pathmode = PATH_UNIX;
    } else if env_is(wide!("BANNERIN_XINPUT_PATHMODE"), wide!("z")) {
        c.pathmode = PATH_Z;
    }
    if let Some(port) = env_dup(wide!("BANNERIN_XINPUT_RUMBLE_PORT")) {
        if let Some(v) = parse_port(core::slice::from_raw_parts(port.0, wlen(port.0))) {
            c.rumble_port = v;
        }
    }
    let k32 = GetModuleHandleW(wide!("kernel32.dll"));
    if !k32.is_null() {
        c.wine_dos = GetProcAddress(k32, b"wine_get_dos_file_name\0".as_ptr()) as usize;
    }
    if let Some(paths) = env_dup(wide!("FAKE_EVDEV_MEMFD_PATHS")) {
        parse_paths(core::slice::from_raw_parts(paths.0, wlen(paths.0)), |slot, p| take_path(c, slot, p));
    }
    let mut dll = [0u8; MAX_PATH];
    dll[0] = b'?';
    let module = MODULE.load(Ordering::Relaxed) as HMODULE;
    if !module.is_null() {
        let mut w = [0u16; MAX_PATH];
        let n = GetModuleFileNameW(module, w.as_mut_ptr(), MAX_PATH as u32) as usize;
        if n != 0 && n < MAX_PATH {
            let b = base_name(&w, n);
            utf8_into(w.as_ptr().add(b), &mut dll);
        }
    }
    bxi_log!(
        VERSION,
        " ",
        Cz(&dll),
        " (",
        BUILD,
        ") slots 0x",
        Hex(c.mask),
        " from FAKE_EVDEV_MEMFD_PATHS, paths ",
        PATH_MODES[(c.pathmode & 3) as usize],
        if c.wine_dos != 0 { "" } else { " (no wine_get_dos_file_name)" },
        ", rumble udp ",
        c.rumble_port
    );
    TRUE
}

fn bxi_init() {
    INIT.run(init_once);
}

// ---- slot files ------------------------------------------------------------------------------

/// `prefix` + the unix path with '/' turned into '\'.
fn dos_prefixed(u: *const u8, prefix: &[WCHAR]) -> Option<HeapBuf<WCHAR>> {
    unsafe {
        let n = MultiByteToWideChar(CP_UTF8, 0, u, -1, null_mut(), 0);
        if n <= 0 {
            return None;
        }
        let pl = prefix.len();
        let r = HeapBuf::<WCHAR>::alloc(pl + n as usize + 1)?;
        core::ptr::copy_nonoverlapping(prefix.as_ptr(), r.0, pl);
        MultiByteToWideChar(CP_UTF8, 0, u, -1, r.0.add(pl), n);
        let mut c = r.0.add(pl);
        while *c != 0 {
            if *c == b'/' as u16 {
                *c = b'\\' as u16;
            }
            c = c.add(1);
        }
        Some(r)
    }
}

const UNIX_PREFIX: [WCHAR; 8] = [b'\\' as u16, b'\\' as u16, b'?' as u16, b'\\' as u16, b'u' as u16, b'n' as u16, b'i' as u16, b'x' as u16];
const Z_PREFIX: [WCHAR; 2] = [b'Z' as u16, b':' as u16];

fn dos_path(u: *const u8, mode: u32) -> Option<HeapBuf<WCHAR>> {
    match mode {
        PATH_WINE => {
            let f = cfg().wine_dos;
            if f == 0 {
                return None;
            }
            let f: WineDosFn = unsafe { core::mem::transmute(f) };
            let w = unsafe { f(u) }; // process-heap memory; freed when dropped
            if w.is_null() {
                None
            } else {
                Some(HeapBuf(w))
            }
        }
        PATH_UNIX => dos_prefixed(u, &UNIX_PREFIX),
        PATH_Z => dos_prefixed(u, &Z_PREFIX),
        _ => None,
    }
}

/// Map `path` read-only as slot `slot`'s file: 1 = the view is a valid live slot file, 0 = could
/// not open/map it, -1 = there but not a live slot file.
fn map_path(path: *const WCHAR, slot: u32) -> (i32, View) {
    unsafe {
        let f = CreateFileW(
            path,
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            null_mut(),
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            null_mut(),
        );
        if f == INVALID_HANDLE_VALUE {
            return (0, View(null()));
        }
        let mut size = 0i64;
        if GetFileSizeEx(f, &mut size) == 0 || size < FILE_SIZE as i64 {
            CloseHandle(f);
            return (-1, View(null()));
        }
        let m = CreateFileMappingW(f, null_mut(), PAGE_READONLY, 0, FILE_SIZE, null());
        CloseHandle(f);
        if m.is_null() {
            return (0, View(null()));
        }
        let v = MapViewOfFile(m, FILE_MAP_READ, 0, 0, FILE_SIZE as usize) as *const u8;
        CloseHandle(m); // the view keeps the section alive
        if v.is_null() {
            return (0, View(null()));
        }
        let view = View(v);
        if !view.valid(slot) || view.retired() {
            UnmapViewOfFile(v as *const c_void);
            return (-1, View(null()));
        }
        (1, view)
    }
}

/// 1 = mapped and valid, 0 = could not open/map it, -1 = there but not a live slot file.
fn try_open(d: &mut SlotState, idx: u32, path: *const WCHAR) -> i32 {
    let (r, v) = map_path(path, idx);
    if r != 1 {
        return r;
    }
    d.view = v.0;
    d.instance = v.instance();
    d.have_words = false;
    1
}

const PATH_ORDER: [u32; 3] = [PATH_WINE, PATH_UNIX, PATH_Z];

/// A separate read-only view of slot `idx`'s current file (the control block's anchor), or None.
fn map_slot_view(idx: u32) -> Option<View> {
    let c = cfg();
    for mode in PATH_ORDER {
        if c.pathmode != PATH_AUTO && mode != c.pathmode {
            continue;
        }
        let Some(p) = dos_path(c.slots[(idx & 3) as usize].unix_path, mode) else { continue };
        let (r, v) = map_path(p.0, idx);
        drop(p);
        if r == 1 {
            return Some(v);
        }
        if r < 0 {
            break;
        }
    }
    None
}

fn slot_open(d: &mut SlotState, idx: u32) -> bool {
    let c = cfg();
    let mut last = 0;
    for mode in PATH_ORDER {
        if c.pathmode != PATH_AUTO && mode != c.pathmode {
            continue;
        }
        let Some(p) = dos_path(c.slots[(idx & 3) as usize].unix_path, mode) else { continue };
        last = try_open(d, idx, p.0);
        if last == 1 {
            let mut shown = [0u8; 1024];
            utf8_into(p.0, &mut shown);
            shown[1023] = 0;
            let v = View(d.view);
            bxi_log!(
                "slot ",
                idx,
                " attached: ",
                Cz(&shown),
                " (instance ",
                Hex08((d.instance >> 32) as u32),
                Hex08(d.instance as u32),
                ", writer pid ",
                v.ld(H_WRITER_PID),
                ")"
            );
            d.missing_logged = false;
            return true;
        }
        drop(p);
        if last < 0 {
            break; // the file is there but not live: another path form names the same file
        }
    }
    if !d.missing_logged {
        bxi_log!(
            "slot ",
            idx,
            ": ",
            unix_path(idx),
            " ",
            if last < 0 { "is not a live slot file (retired or foreign)" } else { "cannot be opened yet" },
            "; not connected, retrying once a second"
        );
        d.missing_logged = true;
    }
    false
}

fn slot_close(d: &mut SlotState) {
    if !d.view.is_null() {
        unsafe { UnmapViewOfFile(d.view as *const c_void) };
    }
    d.view = null();
    d.have_words = false;
}

/// Under the slot's lock. The current published state into `w`; true if the slot is connected.
fn slot_read(d: &mut SlotState, idx: u32, w: &mut [u32; COPY_WORDS]) -> bool {
    if !cfg().slots[(idx & 3) as usize].configured {
        return false;
    }
    if !d.view.is_null() && View(d.view).retired() {
        bxi_log!("slot ", idx, ": the app retired its file (session end or a new file), re-opening");
        slot_close(d);
    }
    if d.view.is_null() {
        let now = unsafe { GetTickCount64() };
        if d.next_open != 0 && now < d.next_open {
            return false;
        }
        d.next_open = now.wrapping_add(REOPEN_MS);
        if !slot_open(d, idx) {
            return false;
        }
    }
    if View(d.view).snapshot(w, SNAP_ATTEMPTS) {
        d.words = *w;
        d.have_words = true;
    } else if d.have_words {
        *w = d.words; // the writer kept lapping this read: last good state
    } else {
        return false;
    }
    w[W_FLAGS] & FLAG_CONNECTED != 0
}

// ---- rumble ----------------------------------------------------------------------------------

// ws2_32 is a normal import (resolved by the loader); the socket itself is still made on the first
// rumble or mode status.
static NET_INIT: Once = Once::new();
static SOCK: AtomicUsize = AtomicUsize::new(INVALID_SOCKET);
static DST: Racy<SOCKADDR_IN> = Racy::new(SOCKADDR_IN { sin_family: 0, sin_port: 0, sin_addr: 0, sin_zero: [0; 8] });
static SEND_FAILURES: AtomicI32 = AtomicI32::new(0);
static SEND_FAIL_TICK: AtomicI32 = AtomicI32::new(0);

unsafe extern "system" fn net_once(_: *mut INIT_ONCE, _: *mut c_void, _: *mut *mut c_void) -> BOOL {
    let mut wd = WSADATA { bytes: [0; 512] };
    if WSAStartup(0x0202, &mut wd) != 0 {
        bxi_log!("rumble: winsock unusable, rumble off");
        return TRUE;
    }
    let s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if s == INVALID_SOCKET {
        bxi_log!("rumble: no UDP socket, rumble off");
        return TRUE;
    }
    let mut nb = 1u32;
    ioctlsocket(s, FIONBIO, &mut nb);
    let port = cfg().rumble_port;
    *DST.get() = SOCKADDR_IN {
        sin_family: AF_INET as u16,
        sin_port: (((port & 0xff) << 8) | ((port >> 8) & 0xff)) as u16,
        sin_addr: 0x0100_007f, // 127.0.0.1, network order
        sin_zero: [0; 8],
    };
    SOCK.store(s, Ordering::Relaxed);
    bxi_log!(
        "winsock loaded for the first rumble or mode status (",
        dllname(),
        ", ",
        BUILD,
        "), datagrams to 127.0.0.1:",
        port
    );
    TRUE
}

/// The socket, made on first use (INVALID_SOCKET if winsock is unusable).
fn sock() -> SOCKET {
    NET_INIT.run(net_once);
    SOCK.load(Ordering::Relaxed)
}

/// True if the datagram went out. A failure is logged (the first one, then at most every 10 s).
fn rumble_send(slot: u32, l: u16, r: u16) -> bool {
    let s = sock();
    if s == INVALID_SOCKET {
        return false;
    }
    let p = rumble_packet(slot, l, r);
    unsafe {
        if sendto(s, p.as_ptr(), p.len() as i32, 0, DST.get(), core::mem::size_of::<SOCKADDR_IN>() as i32) != SOCKET_ERROR {
            return true;
        }
        let err = WSAGetLastError();
        let n = SEND_FAILURES.fetch_add(1, Ordering::SeqCst).wrapping_add(1);
        let t = GetTickCount();
        let last = SEND_FAIL_TICK.load(Ordering::Relaxed) as u32;
        if n == 1 || t.wrapping_sub(last) >= 10000 {
            SEND_FAIL_TICK.store(t as i32, Ordering::Relaxed);
            bxi_log!(
                "rumble: sendto 127.0.0.1:",
                cfg().rumble_port,
                " failed for slot ",
                slot,
                ", WSAGetLastError ",
                err,
                " (",
                n,
                " failure(s) so far)"
            );
        }
    }
    false
}

/// What a caller does about the motors once it has dropped the slot lock: send, and log a motors
/// on/off change (at most one such line per slot every 500 ms, the skipped ones counted).
#[derive(Default)]
struct RumbleJob {
    send: bool,
    note: bool,
    l: u16,
    r: u16,
    suppressed: u32,
}

/// Under the slot's lock.
fn rumble_plan(d: &mut SlotState) -> RumbleJob {
    let mut j = RumbleJob::default();
    let on_now = enabled();
    let Some((l, r)) = d.rumble.due(on_now, unsafe { GetTickCount64() }) else { return j };
    j.send = true;
    j.l = l;
    j.r = r;
    let on = l != 0 || r != 0;
    if on == d.logged_on {
        return j;
    }
    let t = unsafe { GetTickCount() };
    if d.motor_log_tick != 0 && t.wrapping_sub(d.motor_log_tick) < 500 {
        d.motor_suppressed = d.motor_suppressed.wrapping_add(1);
        return j;
    }
    j.note = true;
    j.suppressed = d.motor_suppressed;
    d.motor_suppressed = 0;
    d.logged_on = on;
    d.motor_log_tick = if t != 0 { t } else { 1 };
    j
}

fn rumble_run(slot: u32, j: &RumbleJob) {
    if !j.send {
        return;
    }
    let ok = rumble_send(slot, j.l, j.r);
    if !j.note {
        return;
    }
    if j.suppressed != 0 {
        bxi_log!(
            "slot ",
            slot,
            ": motors ",
            if j.l != 0 || j.r != 0 { "ON" } else { "off" },
            " (low ",
            j.l as u32,
            ", high ",
            j.r as u32,
            "): datagram ",
            if ok { "sent" } else { "NOT sent" },
            "; ",
            j.suppressed,
            " on/off change(s) before this not logged"
        );
    } else {
        bxi_log!(
            "slot ",
            slot,
            ": motors ",
            if j.l != 0 || j.r != 0 { "ON" } else { "off" },
            " (low ",
            j.l as u32,
            ", high ",
            j.r as u32,
            "): datagram ",
            if ok { "sent" } else { "NOT sent" }
        );
    }
}

// ---- reads -----------------------------------------------------------------------------------

fn get_state(idx: u32, st: *mut XState, guide: bool) -> u32 {
    if idx >= SLOTS || st.is_null() {
        return ERROR_BAD_ARGUMENTS;
    }
    bxi_init();
    let s = slot(idx);
    let mut w = [0u32; COPY_WORDS];
    let ret;
    s.lock.exclusive();
    let d = unsafe { state(s) };
    if slot_read(d, idx, &mut w) {
        let mut taps = 0u16;
        if d.seen_valid && d.seen_instance == d.instance {
            taps = missed_taps(&w, &d.seen_counts);
        }
        d.seen_counts.copy_from_slice(&w[W_COUNTS..W_COUNTS + BUTTONS]);
        d.seen_instance = d.instance;
        d.seen_valid = true;
        // A new packet number for every new publish, a new file, and for a surfaced tap (and the
        // read after it, which shows the button up again).
        if !d.key_valid || d.key_pub != w[W_PUB] || d.key_instance != d.instance || d.key_taps != taps {
            d.packet = d.packet.wrapping_add(1);
            d.key_pub = w[W_PUB];
            d.key_instance = d.instance;
            d.key_taps = taps;
            d.key_valid = true;
        }
        let mut p = map(&w, pressed(&w) | taps, guide);
        if !enabled() {
            p = Pad::default();
        }
        unsafe { write_unaligned(st, XState { dwPacketNumber: d.packet, Gamepad: to_gamepad(&p) }) };
        ret = ERROR_SUCCESS;
    } else {
        d.seen_valid = false;
        d.rumble.want_l = 0;
        d.rumble.want_r = 0;
        ret = ERROR_DEVICE_NOT_CONNECTED;
    }
    let job = rumble_plan(d);
    s.lock.release_exclusive();
    rumble_run(idx, &job);
    ret
}

/// Connected or not, for the APIs that need nothing else (takes the slot lock itself).
fn connected(idx: u32) -> bool {
    bxi_init();
    let s = slot(idx);
    let mut w = [0u32; COPY_WORDS];
    s.lock.exclusive();
    let c = slot_read(unsafe { state(s) }, idx, &mut w);
    s.lock.release_exclusive();
    c
}

// ---- the direct path (BANNERIN slot files); the exports below pick it or the forward path -----

fn direct_set_state(idx: u32, vib: *mut XVibration) -> u32 {
    let s = slot(idx);
    let mut w = [0u32; COPY_WORDS];
    let v = unsafe { read_unaligned(vib) };
    let (vl, vr) = (v.wLeftMotorSpeed, v.wRightMotorSpeed);
    let mut ret = ERROR_SUCCESS;
    let mut first = false;
    let mut nc = false;
    let mut nc_more = 0u32;
    s.lock.exclusive();
    let d = unsafe { state(s) };
    let conn = slot_read(d, idx, &mut w);
    if conn {
        d.rumble.want_l = vl;
        d.rumble.want_r = vr;
    } else {
        d.rumble.want_l = 0;
        d.rumble.want_r = 0;
        ret = ERROR_DEVICE_NOT_CONNECTED;
    }
    // diagnostics: the first call per slot; then calls on a slot without a controller, at most one
    // line per slot every 30 s (games poll all four slots every frame)
    let t = unsafe { GetTickCount() };
    if !d.set_logged {
        d.set_logged = true;
        first = true;
        d.nc_log_tick = t;
    } else if !conn {
        if t.wrapping_sub(d.nc_log_tick) >= 30000 {
            nc = true;
            nc_more = d.nc_suppressed;
            d.nc_suppressed = 0;
            d.nc_log_tick = t;
        } else {
            d.nc_suppressed = d.nc_suppressed.wrapping_add(1);
        }
    }
    let job = rumble_plan(d);
    s.lock.release_exclusive();
    if first {
        bxi_log!(
            "slot ",
            idx,
            ": first XInputSetState in this process (",
            dllname(),
            ", ",
            BUILD,
            "): low ",
            vl as u32,
            ", high ",
            vr as u32,
            " -> ",
            if conn { "ERROR_SUCCESS" } else { "ERROR_DEVICE_NOT_CONNECTED (no controller on this slot)" },
            if enabled() { "" } else { " (XInputEnable(FALSE) in force: motors held off)" }
        );
    }
    if nc {
        bxi_log!(
            "slot ",
            idx,
            ": XInputSetState(low ",
            vl as u32,
            ", high ",
            vr as u32,
            ") on a slot with no controller -> ERROR_DEVICE_NOT_CONNECTED (",
            nc_more,
            " more such call(s) in the last 30 s)"
        );
    }
    rumble_run(idx, &job);
    ret
}

/// After an XInputEnable change in direct mode: hold the motors off, or resume what the game set.
fn direct_enable() {
    for i in 0..SLOTS {
        if !cfg().slots[i as usize].configured {
            continue;
        }
        let s = slot(i);
        s.lock.exclusive();
        let job = rumble_plan(unsafe { state(s) });
        s.lock.release_exclusive();
        rumble_run(i, &job);
    }
}

fn fill_caps() -> XCapabilities {
    XCapabilities {
        Type: DEVTYPE_GAMEPAD,
        SubType: DEVSUBTYPE_GAMEPAD,
        Flags: 0,
        Gamepad: XGamepad {
            wButtons: 0xf3ff, // every button but Guide (and the reserved 0x0800)
            bLeftTrigger: 0xff,
            bRightTrigger: 0xff,
            sThumbLX: 0xffc0u16 as i16,
            sThumbLY: 0xffc0u16 as i16,
            sThumbRX: 0xffc0u16 as i16,
            sThumbRY: 0xffc0u16 as i16,
        },
        Vibration: XVibration { wLeftMotorSpeed: 0xffff, wRightMotorSpeed: 0xffff },
    }
}

fn direct_caps(idx: u32, out: *mut XCapabilities) -> u32 {
    if !connected(idx) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    unsafe { write_unaligned(out, fill_caps()) };
    ERROR_SUCCESS
}

/// The identity XInputGetCapabilitiesEx reports for slot `idx`: the slot file's control-block
/// identity when the app marked it valid, else the Xbox 360 pad.
fn slot_identity(idx: u32) -> (u16, u16, u16) {
    let mut id = (VID, PID, PVER);
    let s = slot(idx);
    let mut w = [0u32; COPY_WORDS];
    s.lock.exclusive();
    let d = unsafe { state(s) };
    if slot_read(d, idx, &mut w) && !d.view.is_null() && View(d.view).ctl_present() {
        if let Some(c) = View(d.view).ctl_read(SNAP_ATTEMPTS) {
            if c.id_flags & IDF_VALID != 0 {
                id = (c.id_vendor as u16, c.id_product as u16, c.id_version as u16);
            }
        }
    }
    s.lock.release_exclusive();
    id
}

fn direct_caps_ex(idx: u32, out: *mut XCapabilitiesEx) -> u32 {
    if !connected(idx) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    let (vid, pid, ver) = slot_identity(idx);
    let c = XCapabilitiesEx { Capabilities: fill_caps(), VendorId: vid, ProductId: pid, VersionNumber: ver, unk1: 0, unk2: 0 };
    unsafe { write_unaligned(out, c) };
    ERROR_SUCCESS
}

/// Battery for a pad `conn` says is connected or not (both modes).
fn battery_for(conn: bool, dev_type: u8, out: *mut XBatteryInformation) -> u32 {
    if !conn {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    let b = if dev_type == BATTERY_DEVTYPE_GAMEPAD {
        XBatteryInformation { BatteryType: BATTERY_TYPE_WIRED, BatteryLevel: BATTERY_LEVEL_FULL }
    } else {
        XBatteryInformation { BatteryType: BATTERY_TYPE_DISCONNECTED, BatteryLevel: BATTERY_LEVEL_EMPTY } // no headset
    };
    unsafe { write_unaligned(out, b) };
    ERROR_SUCCESS
}

fn dsound_for(conn: bool, render: *mut Guid, capture: *mut Guid) -> u32 {
    if !conn {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    unsafe {
        write_unaligned(render, [0; 16]); // GUID_NULL: no headset
        write_unaligned(capture, [0; 16]);
    }
    ERROR_SUCCESS
}

fn audio_ids_for(conn: bool, render_id: *mut WCHAR, render_count: *mut u32, capture_id: *mut WCHAR, capture_count: *mut u32) -> u32 {
    if !conn {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    unsafe {
        if !render_count.is_null() {
            if !render_id.is_null() && read_unaligned(render_count) != 0 {
                write_unaligned(render_id, 0);
            }
            write_unaligned(render_count, 0);
        }
        if !capture_count.is_null() {
            if !capture_id.is_null() && read_unaligned(capture_count) != 0 {
                write_unaligned(capture_id, 0);
            }
            write_unaligned(capture_count, 0);
        }
    }
    ERROR_SUCCESS
}

/// XInputGetKeystroke: one key event per call, from the difference between the state this slot's
/// keystroke reader last reported and the current one.
fn keystroke_one(idx: u32, out: *mut Keystroke) -> u32 {
    let s = slot(idx);
    let mut w = [0u32; COPY_WORDS];
    s.lock.exclusive();
    let d = unsafe { state(s) };
    if !slot_read(d, idx, &mut w) {
        d.keys.valid = false;
        s.lock.release_exclusive();
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    let mut p = map(&w, pressed(&w), false);
    if !enabled() {
        p = Pad::default();
    }
    let mut ret = ERROR_EMPTY;
    if let Some(k) = d.keys.next(&p, idx) {
        unsafe { write_unaligned(out, k) };
        ret = ERROR_SUCCESS;
    }
    s.lock.release_exclusive();
    ret
}

fn direct_keystroke(idx: u32, out: *mut Keystroke) -> u32 {
    if idx == USER_ANY {
        let mut any = false;
        for i in 0..SLOTS {
            let r = keystroke_one(i, out);
            if r == ERROR_SUCCESS {
                return r;
            }
            if r == ERROR_EMPTY {
                any = true;
            }
        }
        return if any { ERROR_EMPTY } else { ERROR_DEVICE_NOT_CONNECTED };
    }
    keystroke_one(idx, out)
}

// ---- live mode: the control block, Wine's own xinput as the forward target, switching ----------

const MODE_DIRECT: i32 = 1;
const MODE_FORWARD: i32 = 2;
const CTL_ATTEMPTS: u32 = 64;
const CTL_ABSENT_RECHECK_MS: u64 = 1000;

// Wine's xinput (a renamed copy of its builtin xinput1_4.dll the app puts next to ours).
type FxState = unsafe extern "system" fn(u32, *mut c_void) -> u32;
type FxSet = unsafe extern "system" fn(u32, *mut XVibration) -> u32;
type FxCaps = unsafe extern "system" fn(u32, u32, *mut XCapabilities) -> u32;
type FxCapsEx = unsafe extern "system" fn(u32, u32, u32, *mut XCapabilitiesEx) -> u32;
type FxEnable = unsafe extern "system" fn(BOOL);
type FxBattery = unsafe extern "system" fn(u32, u8, *mut XBatteryInformation) -> u32;
type FxKeystroke = unsafe extern "system" fn(u32, u32, *mut Keystroke) -> u32;

static FWD_ONCE: Once = Once::new();
static FWD_TRIED: AtomicI32 = AtomicI32::new(0);
static FWD_OK: AtomicBool = AtomicBool::new(false);
static FWD_H: AtomicUsize = AtomicUsize::new(0);
static FWD_GET_STATE: AtomicUsize = AtomicUsize::new(0);
static FWD_GET_STATE_EX: AtomicUsize = AtomicUsize::new(0);
static FWD_SET_STATE: AtomicUsize = AtomicUsize::new(0);
static FWD_CAPS: AtomicUsize = AtomicUsize::new(0);
static FWD_CAPS_EX: AtomicUsize = AtomicUsize::new(0);
static FWD_ENABLE: AtomicUsize = AtomicUsize::new(0);
static FWD_BATTERY: AtomicUsize = AtomicUsize::new(0);
static FWD_KEYSTROKE: AtomicUsize = AtomicUsize::new(0);

fn fwd_ok() -> bool {
    FWD_OK.load(Ordering::Relaxed)
}

// The forward entry points (called only once fwd_ok(), i.e. after a successful fwd_load).
unsafe fn fx_get_state(idx: u32, p: *mut c_void) -> u32 {
    let f: FxState = core::mem::transmute(FWD_GET_STATE.load(Ordering::Relaxed));
    f(idx, p)
}
unsafe fn fx_get_state_ex(idx: u32, p: *mut c_void) -> u32 {
    let f: FxState = core::mem::transmute(FWD_GET_STATE_EX.load(Ordering::Relaxed));
    f(idx, p)
}
unsafe fn fx_set_state(idx: u32, v: *mut XVibration) -> u32 {
    let f: FxSet = core::mem::transmute(FWD_SET_STATE.load(Ordering::Relaxed));
    f(idx, v)
}
unsafe fn fx_caps(idx: u32, flags: u32, c: *mut XCapabilities) -> u32 {
    let f: FxCaps = core::mem::transmute(FWD_CAPS.load(Ordering::Relaxed));
    f(idx, flags, c)
}
unsafe fn fx_enable(on: BOOL) {
    let f: FxEnable = core::mem::transmute(FWD_ENABLE.load(Ordering::Relaxed));
    f(on)
}

/// SHARED for every API call, EXCLUSIVE while a control change is applied: a switch never runs while
/// a call is inside either path, and a call never sees a half-switched DLL. Order: the mode lock,
/// then a slot lock.
static MODE_LOCK: Srw = Srw::new();
/// written under the exclusive lock (and with release)
static MODE: AtomicI32 = AtomicI32::new(MODE_DIRECT);
static HIDDEN: AtomicI32 = AtomicI32::new(0);

fn mode() -> i32 {
    MODE.load(Ordering::Relaxed)
}

fn hidden() -> bool {
    HIDDEN.load(Ordering::Relaxed) != 0
}

/// Read under the mode lock (shared), written under it (exclusive).
struct CtlState {
    /// own read-only view of slot 0's file: the control anchor
    view: *const u8,
    /// earliest (re)open of the anchor
    next_open: u64,
    next_absent_check: u64,
    /// -1 unknown, 0 no usable block (pre-minor-5 file), 1 block
    present: i32,
    /// gen of the last applied block
    gen: u32,
    /// applied at least once in this process
    applied: bool,
    /// last good copy
    #[allow(dead_code)]
    last: Ctl,
}

static CTL: Racy<CtlState> = Racy::new(CtlState {
    view: null(),
    next_open: 0,
    next_absent_check: 0,
    present: 0,
    gen: 0,
    applied: false,
    last: Ctl { gen: 0, xi_mode: 0, xi_flags: 0, id_flags: 0, id_bus: 0, id_vendor: 0, id_product: 0, id_version: 0 },
});

/// True if the file at `path` is one of our own DLLs (it carries our marker).
fn file_is_ours(path: *const WCHAR) -> bool {
    const MARK: &[u8] = b"BANNERIN-XInput";
    const CHUNK: usize = 65536;
    unsafe {
        let f = CreateFileW(
            path,
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            null_mut(),
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            null_mut(),
        );
        if f == INVALID_HANDLE_VALUE {
            return false;
        }
        let Some(b) = HeapBuf::<u8>::alloc(CHUNK + MARK.len() + 1) else {
            CloseHandle(f);
            return false;
        };
        let buf = core::slice::from_raw_parts_mut(b.0, CHUNK + MARK.len() + 1);
        let mut keep = 0usize;
        let mut found = false;
        loop {
            let mut got = 0u32;
            if ReadFile(f, buf.as_mut_ptr().add(keep) as *mut c_void, CHUNK as u32, &mut got, null_mut()) == 0 || got == 0 {
                break;
            }
            let n = keep + got as usize;
            let mut i = 0;
            while i + MARK.len() <= n && !found {
                if buf[i] == b'B' && &buf[i..i + MARK.len()] == MARK {
                    found = true;
                }
                i += 1;
            }
            if found {
                break;
            }
            keep = if MARK.len() < n { MARK.len() } else { n };
            buf.copy_within(n - keep..n, 0);
        }
        drop(b);
        CloseHandle(f);
        found
    }
}

/// Load and resolve the forward target (never from DllMain: the first forward-mode request does it,
/// with no lock of ours held).
fn fwd_load() {
    unsafe {
        let h = LoadLibraryExW(wide!("bannerin_wine_xinput.dll"), null_mut(), LOAD_LIBRARY_SEARCH_SYSTEM32);
        if h.is_null() {
            let err = GetLastError(); // before the log call, as the C argument evaluation did
            bxi_log!("forward: bannerin_wine_xinput.dll does not load from system32 (error ", err, "); staying direct");
            return;
        }
        let mut path = [0u16; MAX_PATH];
        let mut shown = [0u8; MAX_PATH * 3];
        shown[0] = b'?';
        let n = GetModuleFileNameW(h, path.as_mut_ptr(), MAX_PATH as u32) as usize;
        if n != 0 && n < MAX_PATH {
            utf8_into(path.as_ptr(), &mut shown);
        }
        shown[MAX_PATH * 3 - 1] = 0;
        if h as usize == MODULE.load(Ordering::Relaxed) || (n != 0 && n < MAX_PATH && file_is_ours(path.as_ptr())) {
            bxi_log!("forward: ", Cz(&shown), " is one of our own DLLs, not Wine's xinput; staying direct");
            FreeLibrary(h);
            return;
        }
        let gp = |name: &[u8]| GetProcAddress(h, name.as_ptr()) as usize;
        let go = |ord: usize| GetProcAddress(h, ord as *const u8) as usize;
        FWD_GET_STATE.store(gp(b"XInputGetState\0"), Ordering::Relaxed);
        FWD_SET_STATE.store(gp(b"XInputSetState\0"), Ordering::Relaxed);
        FWD_CAPS.store(gp(b"XInputGetCapabilities\0"), Ordering::Relaxed);
        FWD_ENABLE.store(gp(b"XInputEnable\0"), Ordering::Relaxed);
        FWD_BATTERY.store(gp(b"XInputGetBatteryInformation\0"), Ordering::Relaxed);
        FWD_KEYSTROKE.store(gp(b"XInputGetKeystroke\0"), Ordering::Relaxed);
        FWD_GET_STATE_EX.store(go(100), Ordering::Relaxed);
        FWD_CAPS_EX.store(go(108), Ordering::Relaxed);
        if FWD_GET_STATE.load(Ordering::Relaxed) == 0
            || FWD_SET_STATE.load(Ordering::Relaxed) == 0
            || FWD_CAPS.load(Ordering::Relaxed) == 0
            || FWD_ENABLE.load(Ordering::Relaxed) == 0
            || FWD_GET_STATE_EX.load(Ordering::Relaxed) == 0
        {
            bxi_log!("forward: ", Cz(&shown), " lacks XInputGetState/SetState/GetCapabilities/Enable/#100; staying direct");
            FreeLibrary(h);
            return;
        }
        FWD_H.store(h as usize, Ordering::Relaxed);
        FWD_OK.store(true, Ordering::Relaxed);
        bxi_log!(
            "forward: Wine's xinput loaded from ",
            Cz(&shown),
            " (#108 ",
            if FWD_CAPS_EX.load(Ordering::Relaxed) != 0 { "yes" } else { "no" },
            ", battery ",
            if FWD_BATTERY.load(Ordering::Relaxed) != 0 { "yes" } else { "no" },
            ", keystroke ",
            if FWD_KEYSTROKE.load(Ordering::Relaxed) != 0 { "yes" } else { "no" },
            ")"
        );
    }
}

unsafe extern "system" fn fwd_once(_: *mut INIT_ONCE, _: *mut c_void, _: *mut *mut c_void) -> BOOL {
    fwd_load();
    FWD_TRIED.store(1, Ordering::Release);
    TRUE
}

fn fwd_tried() -> bool {
    FWD_TRIED.load(Ordering::Acquire) != 0
}

/// What api_enter does once it has dropped the exclusive lock.
#[derive(Default)]
struct CtlJob {
    load_fwd: bool,
    status: bool,
    log: bool,
    switched: bool,
    req_mode: u32,
    flags: u32,
    gen: u32,
    mode: i32,
    hidden: bool,
    ok: bool,
    old_mode: i32,
    old_hidden: bool,
    zero: [bool; SLOTS as usize],
}

/// Under the shared (or exclusive) lock: does a control change wait to be applied? The common case
/// is one acquire load of ctl_gen plus one of the retired flag.
fn ctl_dirty() -> bool {
    if !cfg().slots[0].configured {
        return false;
    }
    let c = unsafe { &*CTL.get() };
    if c.view.is_null() {
        return unsafe { GetTickCount64() } >= c.next_open;
    }
    let v = View(c.view);
    if v.retired() {
        return true;
    }
    if c.present == 1 {
        return v.ctl_gen() != c.gen;
    }
    if c.present < 0 {
        return true;
    }
    unsafe { GetTickCount64() >= c.next_absent_check } // no block yet: look again once a second
}

/// Exclusive lock held. Stop the motors on the old path, re-arm the new one, swap.
fn switch_mode(new_mode: i32, new_hidden: bool, job: &mut CtlJob) {
    let old_mode = mode();
    for i in 0..SLOTS {
        let s = slot(i);
        s.lock.exclusive();
        let d = unsafe { state(s) };
        if old_mode == MODE_DIRECT && d.rumble.sent_valid && (d.rumble.sent_l != 0 || d.rumble.sent_r != 0) {
            job.zero[i as usize] = true;
        }
        d.rumble.want_l = 0;
        d.rumble.want_r = 0;
        d.rumble.sent_l = 0;
        d.rumble.sent_r = 0;
        d.rumble.sent_valid = false;
        d.seen_valid = false;
        d.key_valid = false; // the next direct read is a new packet
        d.keys.valid = false;
        d.fwd_valid = false;
        d.packet = d.packet.wrapping_add(1); // never repeats: monotonic across modes
        s.lock.release_exclusive();
    }
    unsafe {
        if old_mode == MODE_FORWARD && fwd_ok() {
            let mut z = XVibration { wLeftMotorSpeed: 0, wRightMotorSpeed: 0 };
            for i in 0..SLOTS {
                fx_set_state(i, &mut z);
            }
        }
        if fwd_ok() {
            if new_mode == MODE_FORWARD && old_mode != MODE_FORWARD {
                fx_enable(if enabled() { TRUE } else { FALSE }); // the game's last value
            } else if new_mode == MODE_DIRECT && old_mode == MODE_FORWARD {
                fx_enable(FALSE); // it stops reading its HID devices
            }
        }
    }
    MODE.store(new_mode, Ordering::Release);
    HIDDEN.store(new_hidden as i32, Ordering::Release);
}

/// Exclusive lock held: (re)open the anchor, read the block, decide, switch.
fn ctl_apply(job: &mut CtlJob) {
    let now = unsafe { GetTickCount64() };
    let g = unsafe { &mut *CTL.get() };
    if !g.view.is_null() && View(g.view).retired() {
        unsafe { UnmapViewOfFile(g.view as *const c_void) };
        g.view = null();
        g.next_open = 0;
    }
    if g.view.is_null() {
        if now < g.next_open {
            return;
        }
        g.next_open = now.wrapping_add(REOPEN_MS);
        match map_slot_view(0) {
            Some(v) => g.view = v.0,
            None => return, // keep the mode we have
        }
        g.present = -1;
    }
    let v = View(g.view);
    let present = v.ctl_present();
    let mut c = Ctl::default();
    if present {
        if g.present == 1 && v.ctl_gen() == g.gen {
            return;
        }
        match v.ctl_read(CTL_ATTEMPTS) {
            Some(x) => c = x,
            None => return, // overtaken: last good copy stays
        }
    } else {
        g.next_absent_check = now.wrapping_add(CTL_ABSENT_RECHECK_MS);
        if g.present == 0 {
            return;
        }
    }
    let want_fwd = present && c.xi_mode == XI_MODE_FORWARD;
    let fwd_allowed = want_fwd && (c.xi_flags & XIF_FORWARD_AVAILABLE) != 0;
    if fwd_allowed && !fwd_tried() {
        job.load_fwd = true; // loaded with no lock held, then applied
        return;
    }
    let new_mode = if fwd_allowed && fwd_ok() { MODE_FORWARD } else { MODE_DIRECT };
    let new_hidden = present && (c.xi_flags & XIF_HIDDEN) != 0;
    let first = !g.applied;
    g.present = present as i32;
    g.gen = c.gen;
    g.last = c;
    g.applied = true;
    job.old_mode = mode();
    job.old_hidden = hidden();
    if new_mode != mode() || new_hidden != hidden() {
        switch_mode(new_mode, new_hidden, job);
        job.switched = true;
    }
    job.mode = new_mode;
    job.hidden = new_hidden;
    job.req_mode = c.xi_mode;
    job.flags = c.xi_flags;
    job.gen = c.gen;
    job.ok = !want_fwd || new_mode == MODE_FORWARD;
    job.log = present && (!first || job.switched || c.xi_mode != 0 || c.xi_flags != 0 || (c.id_flags & IDF_VALID) != 0);
    job.status = !first && present; // a change during the session: tell the app it is applied
}

fn send_status(j: &CtlJob) {
    let s = sock();
    if s == INVALID_SOCKET {
        return;
    }
    let pid = unsafe { GetCurrentProcessId() };
    let p = status_packet(j.req_mode, j.mode as u32, j.ok, j.gen, j.flags, pid, BUILD_CODE);
    unsafe {
        if sendto(s, p.as_ptr(), p.len() as i32, 0, DST.get(), core::mem::size_of::<SOCKADDR_IN>() as i32) == SOCKET_ERROR {
            let err = WSAGetLastError();
            bxi_log!("status: sendto failed, WSAGetLastError ", err);
        }
    }
}

fn mode_name(m: i32) -> &'static str {
    if m == MODE_FORWARD {
        "forward (Wine's xinput)"
    } else {
        "direct"
    }
}

/// No lock held: the work a control change asks for outside the lock.
fn ctl_after(j: &CtlJob) {
    if j.load_fwd {
        FWD_ONCE.run(fwd_once);
        return;
    }
    for i in 0..SLOTS {
        if j.zero[i as usize] {
            rumble_send(i, 0, 0); // the motors the direct path had running
        }
    }
    if j.log {
        bxi_log!(
            "control gen ",
            j.gen,
            ": mode ",
            mode_name(j.mode),
            if j.hidden { ", XInput hidden" } else { "" },
            if j.switched { " [switched]" } else { "" },
            " (requested ",
            j.req_mode,
            ", flags 0x",
            Hex(j.flags),
            ")",
            if j.ok { "" } else { " - forward requested but Wine's xinput is unavailable" }
        );
    }
    if j.status {
        send_status(j);
    }
}

/// Every exported call: apply a pending control change, then hold the mode lock shared.
fn api_enter() {
    bxi_init();
    for _ in 0..3 {
        MODE_LOCK.shared();
        if !ctl_dirty() {
            return;
        }
        MODE_LOCK.release_shared();
        let mut job = CtlJob::default();
        MODE_LOCK.exclusive();
        ctl_apply(&mut job);
        MODE_LOCK.release_exclusive();
        ctl_after(&job);
        if !job.load_fwd {
            break;
        }
    }
    MODE_LOCK.shared();
}

fn api_leave() {
    MODE_LOCK.release_shared();
}

/// GetStateEx may write XINPUT_STATE_EX.
#[repr(C)]
#[derive(Default)]
struct FwdState {
    s: XState,
    pad: [u32; 4],
}

/// Forward mode: Wine's state, with our own (monotonic) packet number.
fn fwd_state(idx: u32, st: *mut XState, guide: bool) -> u32 {
    let mut t = FwdState::default();
    let tp = &mut t as *mut FwdState as *mut c_void;
    let r = unsafe { if guide { fx_get_state_ex(idx, tp) } else { fx_get_state(idx, tp) } };
    if r != ERROR_SUCCESS {
        return r;
    }
    if !guide {
        t.s.Gamepad.wButtons &= !XI_GUIDE;
    }
    let s = slot(idx);
    s.lock.exclusive();
    let d = unsafe { state(s) };
    if !d.fwd_valid || d.fwd_packet != t.s.dwPacketNumber {
        d.packet = d.packet.wrapping_add(1);
        d.fwd_packet = t.s.dwPacketNumber;
        d.fwd_valid = true;
    }
    unsafe { write_unaligned(core::ptr::addr_of_mut!((*st).dwPacketNumber), d.packet) };
    s.lock.release_exclusive();
    unsafe { write_unaligned(core::ptr::addr_of_mut!((*st).Gamepad), t.s.Gamepad) };
    ERROR_SUCCESS
}

fn fwd_connected(idx: u32) -> bool {
    let mut t = FwdState::default();
    unsafe { fx_get_state(idx, &mut t as *mut FwdState as *mut c_void) == ERROR_SUCCESS }
}

/// Connected in the current mode (mode lock held shared).
fn mode_connected(idx: u32) -> bool {
    if hidden() {
        return false;
    }
    if mode() == MODE_FORWARD {
        fwd_connected(idx)
    } else {
        connected(idx)
    }
}

// ---- the exports -----------------------------------------------------------------------------

fn api_state(idx: u32, st: *mut XState, guide: bool) -> u32 {
    if idx >= SLOTS || st.is_null() {
        return ERROR_BAD_ARGUMENTS;
    }
    api_enter();
    let r = if hidden() {
        ERROR_DEVICE_NOT_CONNECTED
    } else if mode() == MODE_FORWARD {
        fwd_state(idx, st, guide)
    } else {
        get_state(idx, st, guide)
    };
    api_leave();
    r
}

#[no_mangle]
pub unsafe extern "system" fn XInputGetState(dwUserIndex: u32, pState: *mut XState) -> u32 {
    api_state(dwUserIndex, pState, false)
}

#[no_mangle]
pub unsafe extern "system" fn XInputGetStateEx(dwUserIndex: u32, pState: *mut XState) -> u32 {
    api_state(dwUserIndex, pState, true)
}

#[no_mangle]
pub unsafe extern "system" fn XInputSetState(dwUserIndex: u32, pVibration: *mut XVibration) -> u32 {
    if dwUserIndex >= SLOTS || pVibration.is_null() {
        return ERROR_BAD_ARGUMENTS;
    }
    api_enter();
    let r = if hidden() {
        ERROR_DEVICE_NOT_CONNECTED // rumble dropped
    } else if mode() == MODE_FORWARD {
        fx_set_state(dwUserIndex, pVibration)
    } else {
        direct_set_state(dwUserIndex, pVibration)
    };
    api_leave();
    r
}

#[no_mangle]
pub unsafe extern "system" fn XInputEnable(enable: BOOL) {
    api_enter();
    ENABLED.store(if enable != 0 { 1 } else { 0 }, Ordering::Release);
    if mode() == MODE_FORWARD {
        fx_enable(if enable != 0 { TRUE } else { FALSE });
    } else if !hidden() {
        direct_enable();
    }
    api_leave();
}

#[no_mangle]
pub unsafe extern "system" fn XInputGetCapabilities(dwUserIndex: u32, dwFlags: u32, pCapabilities: *mut XCapabilities) -> u32 {
    if dwUserIndex >= SLOTS || pCapabilities.is_null() || (dwFlags & !FLAG_GAMEPAD) != 0 {
        return ERROR_BAD_ARGUMENTS;
    }
    api_enter();
    let r = if hidden() {
        ERROR_DEVICE_NOT_CONNECTED
    } else if mode() == MODE_FORWARD {
        fx_caps(dwUserIndex, dwFlags, pCapabilities)
    } else {
        direct_caps(dwUserIndex, pCapabilities)
    };
    api_leave();
    r
}

#[no_mangle]
pub unsafe extern "system" fn XInputGetCapabilitiesEx(
    dwReserved: u32,
    dwUserIndex: u32,
    dwFlags: u32,
    pCapabilities: *mut XCapabilitiesEx,
) -> u32 {
    if dwReserved != 1 || dwUserIndex >= SLOTS || pCapabilities.is_null() || (dwFlags & !FLAG_GAMEPAD) != 0 {
        return ERROR_BAD_ARGUMENTS;
    }
    api_enter();
    let r;
    if hidden() {
        r = ERROR_DEVICE_NOT_CONNECTED;
    } else if mode() == MODE_FORWARD {
        let caps_ex = FWD_CAPS_EX.load(Ordering::Relaxed);
        if caps_ex != 0 {
            let f: FxCapsEx = core::mem::transmute(caps_ex);
            r = f(dwReserved, dwUserIndex, dwFlags, pCapabilities);
        } else {
            // a Wine without #108: its capabilities plus the slot's identity
            write_unaligned(pCapabilities, XCapabilitiesEx::default());
            r = fx_caps(dwUserIndex, dwFlags, core::ptr::addr_of_mut!((*pCapabilities).Capabilities));
            if r == ERROR_SUCCESS {
                let (vid, pid, ver) = slot_identity(dwUserIndex);
                write_unaligned(core::ptr::addr_of_mut!((*pCapabilities).VendorId), vid);
                write_unaligned(core::ptr::addr_of_mut!((*pCapabilities).ProductId), pid);
                write_unaligned(core::ptr::addr_of_mut!((*pCapabilities).VersionNumber), ver);
            }
        }
    } else {
        r = direct_caps_ex(dwUserIndex, pCapabilities);
    }
    api_leave();
    r
}

#[no_mangle]
pub unsafe extern "system" fn XInputGetBatteryInformation(dwUserIndex: u32, devType: u8, pInfo: *mut XBatteryInformation) -> u32 {
    if dwUserIndex >= SLOTS || pInfo.is_null() {
        return ERROR_BAD_ARGUMENTS;
    }
    if devType != BATTERY_DEVTYPE_GAMEPAD && devType != BATTERY_DEVTYPE_HEADSET {
        return ERROR_BAD_ARGUMENTS;
    }
    api_enter();
    let battery = FWD_BATTERY.load(Ordering::Relaxed);
    let r = if !hidden() && mode() == MODE_FORWARD && battery != 0 {
        let f: FxBattery = core::mem::transmute(battery);
        f(dwUserIndex, devType, pInfo)
    } else {
        battery_for(mode_connected(dwUserIndex), devType, pInfo)
    };
    api_leave();
    r
}

/// Never forwarded (Wine's xinput1_4 has no #6, and its #10 is a stub that raises).
#[no_mangle]
pub unsafe extern "system" fn XInputGetDSoundAudioDeviceGuids(dwUserIndex: u32, pRender: *mut Guid, pCapture: *mut Guid) -> u32 {
    if dwUserIndex >= SLOTS || pRender.is_null() || pCapture.is_null() {
        return ERROR_BAD_ARGUMENTS;
    }
    api_enter();
    let r = dsound_for(mode_connected(dwUserIndex), pRender, pCapture);
    api_leave();
    r
}

#[no_mangle]
pub unsafe extern "system" fn XInputGetAudioDeviceIds(
    dwUserIndex: u32,
    pRenderDeviceId: *mut WCHAR,
    pRenderCount: *mut u32,
    pCaptureDeviceId: *mut WCHAR,
    pCaptureCount: *mut u32,
) -> u32 {
    if dwUserIndex >= SLOTS {
        return ERROR_BAD_ARGUMENTS;
    }
    api_enter();
    let r = audio_ids_for(mode_connected(dwUserIndex), pRenderDeviceId, pRenderCount, pCaptureDeviceId, pCaptureCount);
    api_leave();
    r
}

#[no_mangle]
pub unsafe extern "system" fn XInputGetKeystroke(dwUserIndex: u32, dwReserved: u32, pKeystroke: *mut Keystroke) -> u32 {
    if pKeystroke.is_null() {
        return ERROR_BAD_ARGUMENTS;
    }
    if dwUserIndex >= SLOTS && dwUserIndex != USER_ANY {
        return ERROR_BAD_ARGUMENTS;
    }
    api_enter();
    let r = if hidden() {
        ERROR_DEVICE_NOT_CONNECTED
    } else if mode() == MODE_FORWARD {
        let k = FWD_KEYSTROKE.load(Ordering::Relaxed);
        if k != 0 {
            let f: FxKeystroke = core::mem::transmute(k);
            f(dwUserIndex, dwReserved, pKeystroke)
        } else {
            ERROR_EMPTY
        }
    } else {
        direct_keystroke(dwUserIndex, pKeystroke)
    };
    api_leave();
    r
}

/// Ordinal 101. dwFlag 0 waits (polling every 8 ms, in whichever mode is current) until Guide is
/// pressed, the slot disconnects or XInputCancelGuideButtonWait is called; the asynchronous form is
/// not supported. The mode lock is never held across the sleep.
#[no_mangle]
pub unsafe extern "system" fn XInputWaitForGuideButton(dwUserIndex: u32, dwFlag: u32, _pVoid: *mut c_void) -> u32 {
    if dwUserIndex >= SLOTS {
        return ERROR_BAD_ARGUMENTS;
    }
    if dwFlag != 0 {
        return ERROR_NOT_SUPPORTED;
    }
    bxi_init();
    let s = slot(dwUserIndex);
    let gen = s.guide_cancel.load(Ordering::Acquire);
    loop {
        let mut pressed_now = false;
        let mut r = ERROR_SUCCESS;
        api_enter();
        if hidden() {
            r = ERROR_DEVICE_NOT_CONNECTED;
        } else if mode() == MODE_FORWARD {
            let mut st = XState::default();
            r = fwd_state(dwUserIndex, &mut st, true);
            pressed_now = r == ERROR_SUCCESS && (st.Gamepad.wButtons & XI_GUIDE) != 0;
        } else {
            let mut w = [0u32; COPY_WORDS];
            s.lock.exclusive();
            let c = slot_read(state(s), dwUserIndex, &mut w);
            s.lock.release_exclusive();
            if !c {
                r = ERROR_DEVICE_NOT_CONNECTED;
            }
            pressed_now = c && (pressed(&w) & (1 << B_MODE)) != 0;
        }
        api_leave();
        if r != ERROR_SUCCESS {
            return r;
        }
        if pressed_now {
            return ERROR_SUCCESS;
        }
        if s.guide_cancel.load(Ordering::Acquire) != gen {
            return ERROR_SUCCESS;
        }
        Sleep(8);
    }
}

/// Ordinal 102.
#[no_mangle]
pub unsafe extern "system" fn XInputCancelGuideButtonWait(dwUserIndex: u32) -> u32 {
    if dwUserIndex >= SLOTS {
        return ERROR_BAD_ARGUMENTS;
    }
    bxi_init();
    slot(dwUserIndex).guide_cancel.fetch_add(1, Ordering::AcqRel);
    ERROR_SUCCESS
}

/// Ordinal 103. The pad is the device's own (or the app's); there is nothing to power off.
#[no_mangle]
pub unsafe extern "system" fn XInputPowerOffController(dwUserIndex: u32) -> u32 {
    if dwUserIndex >= SLOTS {
        return ERROR_BAD_ARGUMENTS;
    }
    api_enter();
    let r = if mode_connected(dwUserIndex) { ERROR_SUCCESS } else { ERROR_DEVICE_NOT_CONNECTED };
    api_leave();
    r
}

/// The line every process that loads the DLL writes once (DllMain, PROCESS_ATTACH).
fn log_attach(module: HMODULE) {
    if log::via() == log::LOG_OFF {
        return; // (the channel name below needs the log set-up)
    }
    let mut w = [0u16; MAX_PATH];
    let mut image = [0u8; MAX_PATH * 3];
    let mut dll = [0u8; MAX_PATH];
    image[0] = b'?';
    dll[0] = b'?';
    unsafe {
        let n = GetModuleFileNameW(null_mut(), w.as_mut_ptr(), MAX_PATH as u32) as usize;
        if n != 0 && n < MAX_PATH {
            utf8_into(w.as_ptr(), &mut image);
        }
        let n = GetModuleFileNameW(module, w.as_mut_ptr(), MAX_PATH as u32) as usize;
        if n != 0 && n < MAX_PATH {
            let b = base_name(&w, n);
            utf8_into(w.as_ptr().add(b), &mut dll);
        }
    }
    image[MAX_PATH * 3 - 1] = 0;
    dll[MAX_PATH - 1] = 0;
    // lstrcpynA(g_dllname, dll, sizeof g_dllname)
    let name = unsafe { &mut *DLLNAME.get() };
    let n = dll.iter().position(|c| *c == 0).unwrap_or(dll.len()).min(name.len() - 1);
    name[..n].copy_from_slice(&dll[..n]);
    name[n] = 0;
    bxi_log!(
        VERSION,
        " ",
        Cz(&dll),
        " (",
        BUILD,
        ") loaded into ",
        Cz(&image),
        " (pid ",
        unsafe { GetCurrentProcessId() },
        ") [log via ",
        log::via_name(),
        "]"
    );
}

#[no_mangle]
pub unsafe extern "system" fn DllMain(instance: HMODULE, reason: u32, _reserved: *mut c_void) -> BOOL {
    if reason == DLL_PROCESS_ATTACH {
        MODULE.store(instance as usize, Ordering::Relaxed);
        DisableThreadLibraryCalls(instance);
        log_attach(instance);
    }
    TRUE
}
