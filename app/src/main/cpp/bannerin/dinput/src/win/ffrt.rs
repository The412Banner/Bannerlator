//! Direct DirectInput force feedback, runtime half: the app's own effect engine
//! (bannerin-core `ff::Engine`, the one the evdev layer runs on Wine's path) in this process, ticked
//! by one thread, sending the same BXR1 rumble datagrams the BANNERIN-XInput DLL sends (UDP to
//! 127.0.0.1:7947, `BANNERIN_XINPUT_RUMBLE_PORT` overrides). Mirrors core's Linux runtime: one
//! engine behind a short lock, a thread that ticks only while something plays (idle: it waits for
//! a kick with no timeout), datagrams sent with no lock held, send failures logged at most once per
//! `ff::FAIL_LOG_NS`. The app plays each datagram as a one-shot of `ff::DURATION_MS` and the engine
//! refreshes running motors every `ff::REFRESH_NS`, so a process that dies mid-rumble stops by
//! itself. Nothing here blocks the caller.

use core::sync::atomic::Ordering::{AcqRel, Acquire, Relaxed, Release};
use core::sync::atomic::{AtomicI64, AtomicU32, AtomicU64, AtomicUsize};

use bannerin_core::ff::{self, Datagram, Engine, FfEffect};
use bannerin_core::layout::MAX_SLOTS;

use super::ffi::*;
use super::rt::{env, Lock};

static ENGINE: Lock<Engine> = Lock::new(Engine::new());
/// 0 = no thread, 1 = running, 2 = start failed (retried after `RETRY_AT`), 3 = starting.
static THREAD: AtomicU32 = AtomicU32::new(0);
static RETRY_AT: AtomicU64 = AtomicU64::new(0);
/// The ticker's auto-reset kick event (0 until the thread starts).
static KICK: AtomicUsize = AtomicUsize::new(0);
static PORT: AtomicU32 = AtomicU32::new(ff::DEFAULT_PORT as u32);
static SOCK: AtomicUsize = AtomicUsize::new(INVALID_SOCKET);
static WSA_OK: AtomicU32 = AtomicU32::new(0);
static FAILURES: AtomicU64 = AtomicU64::new(0);
static FAIL_LOGGED: AtomicU64 = AtomicU64::new(0);
static QPF: AtomicI64 = AtomicI64::new(0);

/// A monotonic clock in nanoseconds (QueryPerformanceCounter).
pub fn mono_ns() -> u64 {
    let mut f = QPF.load(Relaxed);
    if f <= 0 {
        unsafe { QueryPerformanceFrequency(&mut f) };
        if f <= 0 {
            return unsafe { GetTickCount64() }.saturating_mul(1_000_000);
        }
        QPF.store(f, Relaxed);
    }
    let mut c = 0i64;
    unsafe { QueryPerformanceCounter(&mut c) };
    // in 64 bits (a 128-bit division pulls compiler-builtins code the ARM64X native view cannot link)
    let (c, f) = (c.max(0) as u64, f as u64);
    (c / f).saturating_mul(1_000_000_000).saturating_add((c % f).saturating_mul(1_000_000_000) / f)
}

fn ensure_thread() {
    match THREAD.load(Acquire) {
        1 | 3 => return,
        2 if mono_ns() < RETRY_AT.load(Relaxed) => return,
        _ => {}
    }
    let cur = THREAD.load(Acquire);
    if (cur == 0 || cur == 2) && THREAD.compare_exchange(cur, 3, AcqRel, Acquire).is_err() {
        return;
    }
    if cur != 0 && cur != 2 {
        return;
    }
    // The port, once (an env var cannot change under a running game in a way it would notice).
    let port_bytes = env(crate::wide!("BANNERIN_XINPUT_RUMBLE_PORT")).map(|w| {
        let mut b = alloc::vec::Vec::with_capacity(w.len());
        for c in w {
            b.push(if c < 0x80 { c as u8 } else { b'?' });
        }
        b
    });
    PORT.store(ff::parse_port(port_bytes.as_deref()) as u32, Relaxed);
    unsafe {
        // Pin this DLL: the ticker runs our code until the process ends, so it must never be unloaded.
        let mut m: HMODULE = core::ptr::null_mut();
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, ensure_thread as *const u16, &mut m);
        let ev = CreateEventA(core::ptr::null_mut(), 0, 0, core::ptr::null());
        let h = if ev.is_null() {
            core::ptr::null_mut()
        } else {
            KICK.store(ev as usize, Release);
            CreateThread(core::ptr::null_mut(), 0, ticker, core::ptr::null_mut(), 0, core::ptr::null_mut())
        };
        if h.is_null() {
            RETRY_AT.store(mono_ns().wrapping_add(1_000_000_000), Relaxed);
            THREAD.store(2, Release);
            crate::log!("force feedback: no engine thread (retried in 1 s); effects are stored but do not play yet");
            return;
        }
        CloseHandle(h);
    }
    THREAD.store(1, Release);
}

fn kick() {
    let ev = KICK.load(Acquire);
    if ev != 0 {
        unsafe { SetEvent(ev as HANDLE) };
    }
}

fn api<R>(f: impl FnOnce(&mut Engine) -> R) -> R {
    ensure_thread();
    let (r, k) = {
        let mut en = ENGINE.lock();
        let r = f(&mut en);
        (r, en.wants_kick())
    };
    if k {
        kick();
    }
    r
}

/// Stores (or updates, `e.id` >= 0) an effect on `slot` for `owner`; `e.id` is set on success.
pub fn upload(slot: usize, owner: u32, e: &mut FfEffect) -> Result<(), i32> {
    api(|en| en.upload(slot, owner, e, true))
}

pub fn erase(slot: usize, id: i32) -> Result<(), i32> {
    api(|en| en.erase(slot, id))
}

/// Plays effect `id` `n` times (0 stops it).
pub fn play(slot: usize, id: i32, n: i32) -> Result<(), i32> {
    let now = mono_ns();
    api(|en| en.play(slot, id, n, now))
}

/// The slot's gain, 0..0xFFFF.
pub fn set_gain(slot: usize, gain: u16) -> Result<(), i32> {
    api(|en| en.set_gain(slot, gain))
}

/// Stops and erases every effect `owner` stored on `slot`.
pub fn detach(slot: usize, owner: u32) {
    api(|en| en.detach(slot, owner));
}

/// Starts the engine thread now (outside any lock of the caller's), so later calls find it running.
pub fn start() {
    ensure_thread();
}

/// The engine plays effect `id` right now (also during its replay delay).
pub fn playing(slot: usize, id: i32) -> bool {
    let Ok(i) = usize::try_from(id) else { return false };
    let now = mono_ns();
    ENGINE.lock().value(slot, i, now).is_some()
}

/// Effects stored on `slot` (every owner in this process).
pub fn effects(slot: usize) -> usize {
    ENGINE.lock().effects(slot)
}

unsafe extern "system" fn ticker(_arg: *mut core::ffi::c_void) -> u32 {
    loop {
        let now = mono_ns();
        let t = ENGINE.lock().tick(now);
        let mut wake = t.wake;
        if !t.datagrams().is_empty() {
            let mut ok = [false; MAX_SLOTS];
            for (i, d) in t.datagrams().iter().enumerate() {
                match send(d) {
                    Ok(()) => ok[i] = true,
                    Err(e) => note_failure(d, e, now),
                }
            }
            wake = {
                let mut en = ENGINE.lock();
                for (i, d) in t.datagrams().iter().enumerate() {
                    en.sent(d.slot as usize, ok[i], now);
                }
                en.wake_at(now)
            };
        }
        // Idle: no timeout, the next API call that matters kicks (an auto-reset event: a kick that
        // lands between the tick and the wait makes the wait return at once).
        let ms = match wake {
            None => INFINITE,
            Some(w) => {
                let ns = w.saturating_sub(mono_ns()).max(100_000);
                (ns.div_ceil(1_000_000)).min(u64::from(INFINITE - 1)) as u32
            }
        };
        WaitForSingleObject(KICK.load(Acquire) as HANDLE, ms);
    }
}

/// A 13th byte after the 12-byte BXR1 datagram naming its sender for the app's controller report
/// (WinHandler XINPUT_RUMBLE): 2 = this DLL. The BANNERIN-XInput DLL and the evdev layer send 12
/// bytes; an app that reads 12 ignores it.
const BXR1_SOURCE_DINPUT: u8 = 2;

fn send(d: &Datagram) -> Result<(), i32> {
    unsafe {
        if WSA_OK.load(Relaxed) == 0 {
            let mut wd = WSADATA { _data: [0; 512] };
            let r = WSAStartup(0x0202, &mut wd);
            if r != 0 {
                return Err(r);
            }
            WSA_OK.store(1, Relaxed);
        }
        let mut s = SOCK.load(Relaxed);
        if s == INVALID_SOCKET {
            s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if s == INVALID_SOCKET {
                return Err(WSAGetLastError());
            }
            SOCK.store(s, Relaxed);
        }
        let port = PORT.load(Relaxed) as u16;
        let to = SOCKADDR_IN { family: AF_INET as u16, port: port.to_be(), addr: 0x7f00_0001u32.to_be(), zero: [0; 8] };
        let mut b = [0u8; ff::BXR1_SIZE + 1];
        b[..ff::BXR1_SIZE].copy_from_slice(&d.bytes());
        b[ff::BXR1_SIZE] = BXR1_SOURCE_DINPUT;
        let n = sendto(s, b.as_ptr(), b.len() as i32, 0, &to as *const SOCKADDR_IN as *const core::ffi::c_void, core::mem::size_of::<SOCKADDR_IN>() as i32);
        if n == b.len() as i32 {
            Ok(())
        } else {
            Err(WSAGetLastError())
        }
    }
}

fn note_failure(d: &Datagram, err: i32, now: u64) {
    let n = FAILURES.fetch_add(1, Relaxed) + 1;
    let last = FAIL_LOGGED.load(Relaxed);
    if n != 1 && now.saturating_sub(last) < ff::FAIL_LOG_NS {
        return;
    }
    FAIL_LOGGED.store(now, Relaxed);
    crate::log!(
        "force feedback: datagram to 127.0.0.1:{} for slot {} failed, WSA error {} ({} failure(s) so far)",
        PORT.load(Relaxed),
        d.slot,
        err,
        n
    );
}
