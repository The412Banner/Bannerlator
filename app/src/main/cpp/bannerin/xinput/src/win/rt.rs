//! Runtime pieces a no_std DLL needs: the panic handler, process-global cells, process-heap
//! buffers, environment reads, and the symbol that keeps the CRT's TLS support out of the ARM64X
//! image. Nothing here allocates except where the C version did (configuration at first use, a DOS
//! path per open attempt, the forward-target marker scan).

use core::cell::UnsafeCell;
use core::ffi::c_void;
use core::sync::atomic::{AtomicBool, Ordering};

use super::ffi::*;

// ---- no TLS directory in the ARM64X image ----------------------------------------------------
//
// The CRT's DLL start-up (dllcrt2.o) references __dyn_tls_init_callback, which pulls tlssup.o and
// with it _tls_used, the TLS directory. An ARM64X image has one TLS directory for both views (the
// linker takes the native view's and emits no ARM64X relocation for it), so its callbacks are the
// native ARM64 ones. In an x64 process (the EC view) Wine treats non-EC code as x64 and the emulator
// runs those ARM64 bytes as x86 on every thread start: a stray write to the image header (base+0x42)
// that the loader catches, but a game's own first-chance exception handler sees first (Cyberpunk
// 2077's crash reporter exits on it). Defining the symbol here keeps tlssup.o out, so the image has
// no TLS directory (build.sh checks it). The CRT checks the pointer for NULL before calling it; this
// DLL has no thread-local variables. Only the two halves of the ARM64X image define it (what
// src/notls.c did for the C build, which ../dinput still links); x86_64 and i386 keep the CRT's.
#[cfg(any(target_arch = "aarch64", target_arch = "arm64ec"))]
#[no_mangle]
#[used]
pub static __dyn_tls_init_callback: Option<unsafe extern "system" fn(*mut c_void, u32, *mut c_void)> = None;

// ---- panics: none are expected; if one happens, say so and end the process ---------------

static PANICKED: AtomicBool = AtomicBool::new(false);

#[panic_handler]
fn panic(info: &core::panic::PanicInfo) -> ! {
    if !PANICKED.swap(true, Ordering::SeqCst) {
        match info.location() {
            Some(l) => crate::bxi_log!("internal error at ", l.file(), ":", l.line(), ", ending the process"),
            None => crate::bxi_log!("internal error, ending the process"),
        }
    }
    unsafe {
        TerminateProcess(GetCurrentProcess(), 0xdead_d1);
    }
    loop {
        core::hint::spin_loop();
    }
}

// ---- process-global cells --------------------------------------------------------------------

/// A process-global the C version kept as a plain static: written once at initialisation (under an
/// INIT_ONCE or in DllMain) or only under one of the DLL's locks, as documented where it is used.
pub struct Racy<T>(UnsafeCell<T>);

unsafe impl<T> Sync for Racy<T> {}

impl<T> Racy<T> {
    pub const fn new(v: T) -> Racy<T> {
        Racy(UnsafeCell::new(v))
    }
    pub fn get(&self) -> *mut T {
        self.0.get()
    }
}

/// An SRW lock with explicit shared / exclusive calls (the C code's own pattern).
pub struct Srw(UnsafeCell<SRWLOCK>);

unsafe impl Sync for Srw {}

impl Srw {
    pub const fn new() -> Srw {
        Srw(UnsafeCell::new(SRWLOCK { ptr: core::ptr::null_mut() }))
    }
    pub fn exclusive(&self) {
        unsafe { AcquireSRWLockExclusive(self.0.get()) }
    }
    pub fn release_exclusive(&self) {
        unsafe { ReleaseSRWLockExclusive(self.0.get()) }
    }
    pub fn shared(&self) {
        unsafe { AcquireSRWLockShared(self.0.get()) }
    }
    pub fn release_shared(&self) {
        unsafe { ReleaseSRWLockShared(self.0.get()) }
    }
}

/// INIT_ONCE + InitOnceExecuteOnce, exactly as the C version used them (a concurrent caller waits
/// until the first one's callback has returned).
pub struct Once(UnsafeCell<INIT_ONCE>);

unsafe impl Sync for Once {}

impl Once {
    pub const fn new() -> Once {
        Once(UnsafeCell::new(INIT_ONCE { ptr: core::ptr::null_mut() }))
    }
    pub fn run(&self, f: InitOnceFn) {
        unsafe {
            InitOnceExecuteOnce(self.0.get(), f, core::ptr::null_mut(), core::ptr::null_mut());
        }
    }
}

// ---- process-heap buffers --------------------------------------------------------------------

/// A process-heap block of `T`s, freed with HeapFree when dropped (also for blocks Wine allocated
/// on the process heap, e.g. wine_get_dos_file_name's result).
pub struct HeapBuf<T>(pub *mut T);

impl<T> HeapBuf<T> {
    pub fn alloc(count: usize) -> Option<HeapBuf<T>> {
        let p = unsafe { HeapAlloc(GetProcessHeap(), 0, count.checked_mul(core::mem::size_of::<T>())?) } as *mut T;
        if p.is_null() {
            None
        } else {
            Some(HeapBuf(p))
        }
    }
    /// Keep the block for the process lifetime.
    pub fn leak(self) -> *mut T {
        let p = self.0;
        core::mem::forget(self);
        p
    }
}

impl<T> Drop for HeapBuf<T> {
    fn drop(&mut self) {
        if !self.0.is_null() {
            unsafe { HeapFree(GetProcessHeap(), 0, self.0 as *mut c_void) };
        }
    }
}

// ---- environment -----------------------------------------------------------------------------

/// The variable's value as a NUL-terminated UTF-16 process-heap block, or None if it is unset or
/// empty (the C version's env_dup).
pub(crate) fn env_dup(name: *const WCHAR) -> Option<HeapBuf<WCHAR>> {
    let n = unsafe { GetEnvironmentVariableW(name, core::ptr::null_mut(), 0) };
    if n == 0 {
        return None;
    }
    let v = HeapBuf::<WCHAR>::alloc(n as usize + 1)?;
    let got = unsafe { GetEnvironmentVariableW(name, v.0, n + 1) };
    if got == 0 || got > n {
        return None;
    }
    unsafe { *v.0.add(got as usize) = 0 };
    Some(v)
}

/// True if the variable is set to `value` (kernel32's lstrcmpiW, as before).
pub(crate) fn env_is(name: *const WCHAR, value: *const WCHAR) -> bool {
    match env_dup(name) {
        Some(v) => unsafe { lstrcmpiW(v.0, value) == 0 },
        None => false,
    }
}

/// The length of a NUL-terminated UTF-16 string.
pub(crate) fn wlen(p: *const WCHAR) -> usize {
    let mut n = 0;
    unsafe {
        while *p.add(n) != 0 {
            n += 1;
        }
    }
    n
}

/// `w` (NUL-terminated) as UTF-8 into `out` with WideCharToMultiByte, as the C code converted for
/// its log lines (the callers force the last byte to NUL where it did).
pub(crate) fn utf8_into(w: *const WCHAR, out: &mut [u8]) {
    unsafe {
        WideCharToMultiByte(CP_UTF8, 0, w, -1, out.as_mut_ptr(), out.len() as i32, core::ptr::null(), core::ptr::null_mut());
    }
}

/// The file name part of the first `n` characters of `w` (after the last '\\' or '/').
pub(crate) fn base_name(w: &[WCHAR], n: usize) -> usize {
    let mut b = n;
    while b > 0 && w[b - 1] != b'\\' as u16 && w[b - 1] != b'/' as u16 {
        b -= 1;
    }
    b
}
