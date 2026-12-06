//! Runtime pieces a no_std DLL needs: the heap allocator, the panic handler, a lock, a fixed-size
//! text buffer for log lines, and small UTF-16 helpers.

use core::cell::UnsafeCell;
use core::ffi::c_void;
use core::fmt;
use core::ops::{Deref, DerefMut};
use core::sync::atomic::{AtomicBool, Ordering};

use super::ffi::*;

// ---- allocator: the process heap -----------------------------------------------------------

struct ProcessHeap;

/// HeapAlloc's guaranteed alignment (MEMORY_ALLOCATION_ALIGNMENT).
const HEAP_ALIGN: usize = if cfg!(target_pointer_width = "64") { 16 } else { 8 };

unsafe impl core::alloc::GlobalAlloc for ProcessHeap {
    unsafe fn alloc(&self, l: core::alloc::Layout) -> *mut u8 {
        if l.align() <= HEAP_ALIGN {
            return HeapAlloc(GetProcessHeap(), 0, l.size()) as *mut u8;
        }
        // over-allocate and keep the heap block's address just below the aligned pointer
        let raw = HeapAlloc(GetProcessHeap(), 0, l.size() + l.align()) as usize;
        if raw == 0 {
            return core::ptr::null_mut();
        }
        let p = (raw + core::mem::size_of::<usize>() + l.align() - 1) & !(l.align() - 1);
        *((p - core::mem::size_of::<usize>()) as *mut usize) = raw;
        p as *mut u8
    }
    unsafe fn alloc_zeroed(&self, l: core::alloc::Layout) -> *mut u8 {
        if l.align() <= HEAP_ALIGN {
            return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, l.size()) as *mut u8;
        }
        let p = self.alloc(l);
        if !p.is_null() {
            core::ptr::write_bytes(p, 0, l.size());
        }
        p
    }
    unsafe fn dealloc(&self, p: *mut u8, l: core::alloc::Layout) {
        if l.align() <= HEAP_ALIGN {
            HeapFree(GetProcessHeap(), 0, p as *mut c_void);
        } else {
            let raw = *((p as usize - core::mem::size_of::<usize>()) as *const usize);
            HeapFree(GetProcessHeap(), 0, raw as *mut c_void);
        }
    }
    unsafe fn realloc(&self, p: *mut u8, l: core::alloc::Layout, new: usize) -> *mut u8 {
        if l.align() <= HEAP_ALIGN {
            return HeapReAlloc(GetProcessHeap(), 0, p as *mut c_void, new) as *mut u8;
        }
        let nl = core::alloc::Layout::from_size_align_unchecked(new, l.align());
        let q = self.alloc(nl);
        if !q.is_null() {
            core::ptr::copy_nonoverlapping(p, q, l.size().min(new));
            self.dealloc(p, l);
        }
        q
    }
}

#[global_allocator]
static HEAP: ProcessHeap = ProcessHeap;

// ---- panics: none are expected; if one happens, say so and end the process ---------------

static PANICKED: AtomicBool = AtomicBool::new(false);

#[panic_handler]
fn panic(info: &core::panic::PanicInfo) -> ! {
    if !PANICKED.swap(true, Ordering::SeqCst) {
        let mut b = Text::<512>::new();
        let _ = fmt::write(&mut b, format_args!("internal error, ending the process: {info}"));
        super::log::line(b.as_str());
    }
    unsafe {
        TerminateProcess(GetCurrentProcess(), 0xdead_d1);
    }
    loop {
        core::hint::spin_loop();
    }
}

// ---- a lock (SRW, exclusive) -----------------------------------------------------------------

pub struct Lock<T> {
    srw: UnsafeCell<SRWLOCK>,
    data: UnsafeCell<T>,
}

unsafe impl<T: Send> Sync for Lock<T> {}
unsafe impl<T: Send> Send for Lock<T> {}

pub struct Guard<'a, T> {
    lock: &'a Lock<T>,
}

impl<T> Lock<T> {
    pub const fn new(v: T) -> Lock<T> {
        Lock { srw: UnsafeCell::new(SRWLOCK { ptr: core::ptr::null_mut() }), data: UnsafeCell::new(v) }
    }
    pub fn lock(&self) -> Guard<'_, T> {
        unsafe { AcquireSRWLockExclusive(self.srw.get()) };
        Guard { lock: self }
    }
}

impl<T> Deref for Guard<'_, T> {
    type Target = T;
    fn deref(&self) -> &T {
        unsafe { &*self.lock.data.get() }
    }
}

impl<T> DerefMut for Guard<'_, T> {
    fn deref_mut(&mut self) -> &mut T {
        unsafe { &mut *self.lock.data.get() }
    }
}

impl<T> Drop for Guard<'_, T> {
    fn drop(&mut self) {
        unsafe { ReleaseSRWLockExclusive(self.lock.srw.get()) };
    }
}

// ---- fixed-size text -----------------------------------------------------------------------

/// A NUL-terminated byte buffer with `core::fmt::Write`; overlong text is cut (at a UTF-8 boundary).
pub struct Text<const N: usize> {
    buf: [u8; N],
    len: usize,
}

impl<const N: usize> Text<N> {
    pub const fn new() -> Self {
        Text { buf: [0; N], len: 0 }
    }
    pub fn as_str(&self) -> &str {
        core::str::from_utf8(&self.buf[..self.len]).unwrap_or("?")
    }
    pub fn as_bytes(&self) -> &[u8] {
        &self.buf[..self.len]
    }
    /// The text with a trailing newline and NUL (for the log sinks).
    pub fn c_line(&mut self) -> *const u8 {
        let n = self.len.min(N.saturating_sub(2));
        self.buf[n] = b'\n';
        self.buf[n + 1] = 0;
        self.len = n + 1;
        self.buf.as_ptr()
    }
    pub fn clear(&mut self) {
        self.len = 0;
    }
}

impl<const N: usize> fmt::Display for Text<N> {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(self.as_str())
    }
}

impl<const N: usize> fmt::Write for Text<N> {
    fn write_str(&mut self, s: &str) -> fmt::Result {
        let room = N.saturating_sub(2).saturating_sub(self.len);
        let mut n = s.len().min(room);
        while n > 0 && !s.is_char_boundary(n) {
            n -= 1;
        }
        self.buf[self.len..self.len + n].copy_from_slice(&s.as_bytes()[..n]);
        self.len += n;
        Ok(())
    }
}

/// Write `$($arg)*` into a fresh Text<N>.
#[macro_export]
macro_rules! text {
    ($n:literal, $($arg:tt)*) => {{
        let mut t = $crate::win::rt::Text::<$n>::new();
        let _ = core::fmt::Write::write_fmt(&mut t, format_args!($($arg)*));
        t
    }};
}

// ---- UTF-16 ----------------------------------------------------------------------------------

/// The length of a NUL-terminated UTF-16 string (at most `max`).
pub fn wlen(p: *const WCHAR, max: usize) -> usize {
    if p.is_null() {
        return 0;
    }
    let mut n = 0;
    while n < max && unsafe { *p.add(n) } != 0 {
        n += 1;
    }
    n
}

/// A UTF-16 slice as `core::fmt::Display` (lossy, for logs).
pub struct W<'a>(pub &'a [WCHAR]);

impl fmt::Display for W<'_> {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        for c in core::char::decode_utf16(self.0.iter().copied()) {
            fmt::Write::write_char(f, c.unwrap_or('?'))?;
        }
        Ok(())
    }
}

/// An environment variable as UTF-16 (without the NUL), or None.
pub fn env(name: *const WCHAR) -> Option<alloc::vec::Vec<WCHAR>> {
    let n = unsafe { GetEnvironmentVariableW(name, core::ptr::null_mut(), 0) };
    if n == 0 {
        return None;
    }
    let mut v = alloc::vec![0u16; n as usize + 1];
    let got = unsafe { GetEnvironmentVariableW(name, v.as_mut_ptr(), n + 1) };
    if got == 0 || got > n {
        return None;
    }
    v.truncate(got as usize);
    Some(v)
}

/// True if environment variable `name` equals `value` (ASCII, case-insensitive).
pub fn env_is(name: *const WCHAR, value: &str) -> bool {
    match env(name) {
        Some(v) => v.len() == value.len() && v.iter().zip(value.bytes()).all(|(a, b)| (*a as u8).eq_ignore_ascii_case(&b) && *a < 0x80),
        None => false,
    }
}
