//! The Win32 API this DLL uses: kernel32 and ws2_32 (both normal imports, as before), declared the
//! way the Windows SDK declares them for the target's pointer size.

#![allow(non_snake_case, non_camel_case_types, clippy::upper_case_acronyms)]

use core::ffi::c_void;

pub type BOOL = i32;
pub type HANDLE = *mut c_void;
pub type HMODULE = *mut c_void;
pub type WCHAR = u16;
pub type SOCKET = usize;

pub const TRUE: BOOL = 1;
pub const FALSE: BOOL = 0;
pub const MAX_PATH: usize = 260;
pub const INVALID_HANDLE_VALUE: HANDLE = usize::MAX as HANDLE;
pub const GENERIC_READ: u32 = 0x8000_0000;
pub const FILE_SHARE_READ: u32 = 1;
pub const FILE_SHARE_WRITE: u32 = 2;
pub const FILE_SHARE_DELETE: u32 = 4;
pub const OPEN_EXISTING: u32 = 3;
pub const FILE_ATTRIBUTE_NORMAL: u32 = 0x80;
pub const PAGE_READONLY: u32 = 2;
pub const FILE_MAP_READ: u32 = 4;
pub const CP_UTF8: u32 = 65001;
pub const STD_ERROR_HANDLE: u32 = -12i32 as u32;
pub const LOAD_LIBRARY_SEARCH_SYSTEM32: u32 = 0x800;
pub const DLL_PROCESS_ATTACH: u32 = 1;

pub const ERROR_SUCCESS: u32 = 0;
pub const ERROR_BAD_ARGUMENTS: u32 = 160;
pub const ERROR_DEVICE_NOT_CONNECTED: u32 = 1167;
pub const ERROR_EMPTY: u32 = 4306;
pub const ERROR_NOT_SUPPORTED: u32 = 50;

pub const AF_INET: i32 = 2;
pub const SOCK_DGRAM: i32 = 2;
pub const IPPROTO_UDP: i32 = 17;
pub const FIONBIO: i32 = 0x8004_667eu32 as i32;
pub const INVALID_SOCKET: SOCKET = !0;
pub const SOCKET_ERROR: i32 = -1;

#[repr(C)]
pub struct SRWLOCK {
    pub ptr: *mut c_void,
}

#[repr(C)]
pub struct INIT_ONCE {
    pub ptr: *mut c_void,
}

pub type InitOnceFn = unsafe extern "system" fn(*mut INIT_ONCE, *mut c_void, *mut *mut c_void) -> BOOL;

/// sockaddr_in
#[repr(C)]
#[derive(Clone, Copy)]
pub struct SOCKADDR_IN {
    pub sin_family: u16,
    pub sin_port: u16,
    pub sin_addr: u32,
    pub sin_zero: [u8; 8],
}

/// WSADATA is 400 bytes on 32-bit Windows and 408 on 64-bit; nothing in it is read here.
#[repr(C, align(8))]
pub struct WSADATA {
    pub bytes: [u8; 512],
}

#[link(name = "kernel32")]
extern "system" {
    pub fn GetEnvironmentVariableW(name: *const WCHAR, buf: *mut WCHAR, size: u32) -> u32;
    pub fn lstrcmpiW(a: *const WCHAR, b: *const WCHAR) -> i32;
    pub fn GetModuleHandleW(name: *const WCHAR) -> HMODULE;
    pub fn GetProcAddress(m: HMODULE, name: *const u8) -> *mut c_void;
    pub fn LoadLibraryExW(name: *const WCHAR, file: HANDLE, flags: u32) -> HMODULE;
    pub fn FreeLibrary(m: HMODULE) -> BOOL;
    pub fn GetModuleFileNameW(m: HMODULE, buf: *mut WCHAR, size: u32) -> u32;
    pub fn DisableThreadLibraryCalls(m: HMODULE) -> BOOL;
    pub fn CreateFileW(name: *const WCHAR, access: u32, share: u32, sa: *mut c_void, disp: u32, flags: u32, tmpl: HANDLE) -> HANDLE;
    pub fn GetFileSizeEx(f: HANDLE, size: *mut i64) -> BOOL;
    pub fn ReadFile(f: HANDLE, buf: *mut c_void, n: u32, got: *mut u32, ov: *mut c_void) -> BOOL;
    pub fn CreateFileMappingW(f: HANDLE, sa: *mut c_void, prot: u32, hi: u32, lo: u32, name: *const WCHAR) -> HANDLE;
    pub fn MapViewOfFile(m: HANDLE, access: u32, hi: u32, lo: u32, size: usize) -> *mut c_void;
    pub fn UnmapViewOfFile(p: *const c_void) -> BOOL;
    pub fn CloseHandle(h: HANDLE) -> BOOL;
    pub fn GetTickCount() -> u32;
    pub fn GetTickCount64() -> u64;
    pub fn GetCurrentProcessId() -> u32;
    pub fn GetLastError() -> u32;
    pub fn OutputDebugStringA(s: *const u8);
    pub fn GetStdHandle(which: u32) -> HANDLE;
    pub fn WriteFile(f: HANDLE, buf: *const c_void, n: u32, written: *mut u32, ov: *mut c_void) -> BOOL;
    pub fn GetProcessHeap() -> HANDLE;
    pub fn HeapAlloc(h: HANDLE, flags: u32, n: usize) -> *mut c_void;
    pub fn HeapFree(h: HANDLE, flags: u32, p: *mut c_void) -> BOOL;
    pub fn AcquireSRWLockExclusive(l: *mut SRWLOCK);
    pub fn ReleaseSRWLockExclusive(l: *mut SRWLOCK);
    pub fn AcquireSRWLockShared(l: *mut SRWLOCK);
    pub fn ReleaseSRWLockShared(l: *mut SRWLOCK);
    pub fn InitOnceExecuteOnce(once: *mut INIT_ONCE, f: InitOnceFn, param: *mut c_void, ctx: *mut *mut c_void) -> BOOL;
    pub fn Sleep(ms: u32);
    pub fn WideCharToMultiByte(cp: u32, flags: u32, w: *const WCHAR, wn: i32, s: *mut u8, sn: i32, def: *const u8, used: *mut BOOL) -> i32;
    pub fn MultiByteToWideChar(cp: u32, flags: u32, s: *const u8, sn: i32, w: *mut WCHAR, wn: i32) -> i32;
    pub fn TerminateProcess(p: HANDLE, code: u32) -> BOOL;
    pub fn GetCurrentProcess() -> HANDLE;
}

#[link(name = "ws2_32")]
extern "system" {
    pub fn WSAStartup(version: u16, data: *mut WSADATA) -> i32;
    pub fn socket(af: i32, ty: i32, proto: i32) -> SOCKET;
    pub fn ioctlsocket(s: SOCKET, cmd: i32, arg: *mut u32) -> i32;
    pub fn sendto(s: SOCKET, buf: *const u8, len: i32, flags: i32, to: *const SOCKADDR_IN, tolen: i32) -> i32;
    pub fn WSAGetLastError() -> i32;
}

/// A NUL-terminated UTF-16 literal (ASCII only).
#[macro_export]
macro_rules! wide {
    ($s:literal) => {{
        const S: &str = concat!($s, "\0");
        const N: usize = S.len();
        static W: [u16; N] = {
            let b = S.as_bytes();
            let mut w = [0u16; N];
            let mut i = 0;
            while i < N {
                w[i] = b[i] as u16;
                i += 1;
            }
            w
        };
        W.as_ptr()
    }};
}
