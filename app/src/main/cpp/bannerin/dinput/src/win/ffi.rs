//! The Win32 API this DLL uses (kernel32 only) and the DirectInput structures it reads, laid out
//! like the Windows SDK / Wine headers declare them for the target's pointer size.

#![allow(non_snake_case, non_camel_case_types, clippy::upper_case_acronyms)]

use core::ffi::c_void;

use crate::guid::Guid;

pub type BOOL = i32;
pub type HANDLE = *mut c_void;
pub type HMODULE = *mut c_void;
pub type WCHAR = u16;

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
pub const WAIT_OBJECT_0: u32 = 0;
pub const LOAD_LIBRARY_SEARCH_SYSTEM32: u32 = 0x800;
pub const DLL_PROCESS_ATTACH: u32 = 1;
pub const DLL_PROCESS_DETACH: u32 = 0;
pub const HEAP_ZERO_MEMORY: u32 = 8;
pub const SYNCHRONIZE: u32 = 0x0010_0000;
pub const EVENT_MODIFY_STATE: u32 = 2;
pub const INFINITE: u32 = 0xFFFF_FFFF;
pub const GET_MODULE_HANDLE_EX_FLAG_PIN: u32 = 1;
pub const GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS: u32 = 4;
pub const INVALID_SOCKET: usize = usize::MAX;
pub const AF_INET: i32 = 2;
pub const SOCK_DGRAM: i32 = 2;
pub const IPPROTO_UDP: i32 = 17;

/// Large enough for WSADATA on every target (400 bytes on x64, 398 on x86).
#[repr(C)]
pub struct WSADATA {
    pub _data: [u8; 512],
}

#[repr(C)]
pub struct SOCKADDR_IN {
    pub family: u16,
    /// Network byte order.
    pub port: u16,
    /// Network byte order.
    pub addr: u32,
    pub zero: [u8; 8],
}

#[repr(C)]
pub struct SRWLOCK {
    pub ptr: *mut c_void,
}

pub type ThreadProc = unsafe extern "system" fn(*mut c_void) -> u32;

#[link(name = "kernel32")]
extern "system" {
    pub fn GetEnvironmentVariableW(name: *const WCHAR, buf: *mut WCHAR, size: u32) -> u32;
    pub fn GetModuleHandleW(name: *const WCHAR) -> HMODULE;
    pub fn GetProcAddress(m: HMODULE, name: *const u8) -> *mut c_void;
    pub fn LoadLibraryExW(name: *const WCHAR, file: HANDLE, flags: u32) -> HMODULE;
    pub fn GetModuleFileNameW(m: HMODULE, buf: *mut WCHAR, size: u32) -> u32;
    pub fn DisableThreadLibraryCalls(m: HMODULE) -> BOOL;
    pub fn CreateFileW(name: *const WCHAR, access: u32, share: u32, sa: *mut c_void, disp: u32, flags: u32, tmpl: HANDLE) -> HANDLE;
    pub fn GetFileSizeEx(f: HANDLE, size: *mut i64) -> BOOL;
    pub fn CreateFileMappingW(f: HANDLE, sa: *mut c_void, prot: u32, hi: u32, lo: u32, name: *const WCHAR) -> HANDLE;
    pub fn MapViewOfFile(m: HANDLE, access: u32, hi: u32, lo: u32, size: usize) -> *mut c_void;
    pub fn UnmapViewOfFile(p: *const c_void) -> BOOL;
    pub fn CloseHandle(h: HANDLE) -> BOOL;
    pub fn GetTickCount() -> u32;
    pub fn GetTickCount64() -> u64;
    pub fn GetCurrentProcessId() -> u32;
    pub fn OutputDebugStringA(s: *const u8);
    pub fn GetStdHandle(which: u32) -> HANDLE;
    pub fn WriteFile(f: HANDLE, buf: *const c_void, n: u32, written: *mut u32, ov: *mut c_void) -> BOOL;
    pub fn GetProcessHeap() -> HANDLE;
    pub fn HeapAlloc(h: HANDLE, flags: u32, n: usize) -> *mut c_void;
    pub fn HeapFree(h: HANDLE, flags: u32, p: *mut c_void) -> BOOL;
    pub fn HeapReAlloc(h: HANDLE, flags: u32, p: *mut c_void, n: usize) -> *mut c_void;
    pub fn AcquireSRWLockExclusive(l: *mut SRWLOCK);
    pub fn ReleaseSRWLockExclusive(l: *mut SRWLOCK);
    pub fn CreateThread(sa: *mut c_void, stack: usize, f: ThreadProc, arg: *mut c_void, flags: u32, id: *mut u32) -> HANDLE;
    pub fn Sleep(ms: u32);
    pub fn SetEvent(h: HANDLE) -> BOOL;
    pub fn WaitForSingleObject(h: HANDLE, ms: u32) -> u32;
    pub fn CreateEventA(sa: *mut c_void, manual: BOOL, initial: BOOL, name: *const u8) -> HANDLE;
    pub fn WideCharToMultiByte(cp: u32, flags: u32, w: *const WCHAR, wn: i32, s: *mut u8, sn: i32, def: *const u8, used: *mut BOOL) -> i32;
    pub fn MultiByteToWideChar(cp: u32, flags: u32, s: *const u8, sn: i32, w: *mut WCHAR, wn: i32) -> i32;
    pub fn TerminateProcess(p: HANDLE, code: u32) -> BOOL;
    pub fn GetCurrentProcess() -> HANDLE;
    pub fn QueryPerformanceCounter(c: *mut i64) -> BOOL;
    pub fn QueryPerformanceFrequency(f: *mut i64) -> BOOL;
    pub fn GetModuleHandleExW(flags: u32, name: *const u16, out: *mut HMODULE) -> BOOL;
}

pub const MAX_PATH: usize = 260;

/// DIDEVICEINSTANCEW
#[repr(C)]
pub struct DIDEVICEINSTANCEW {
    pub dwSize: u32,
    pub guidInstance: Guid,
    pub guidProduct: Guid,
    pub dwDevType: u32,
    pub tszInstanceName: [WCHAR; MAX_PATH],
    pub tszProductName: [WCHAR; MAX_PATH],
    pub guidFFDriver: Guid,
    pub wUsagePage: u16,
    pub wUsage: u16,
}

/// DIDEVICEOBJECTINSTANCEW
#[repr(C)]
pub struct DIDEVICEOBJECTINSTANCEW {
    pub dwSize: u32,
    pub guidType: Guid,
    pub dwOfs: u32,
    pub dwType: u32,
    pub dwFlags: u32,
    pub tszName: [WCHAR; MAX_PATH],
    pub dwFFMaxForce: u32,
    pub dwFFForceResolution: u32,
    pub wCollectionNumber: u16,
    pub wDesignatorIndex: u16,
    pub wUsagePage: u16,
    pub wUsage: u16,
    pub dwDimension: u32,
    pub wExponent: u16,
    pub wReportId: u16,
}

/// DIDEVCAPS (DIDEVCAPS_DX3 = its first 24 bytes).
#[repr(C)]
pub struct DIDEVCAPS {
    pub dwSize: u32,
    pub dwFlags: u32,
    pub dwDevType: u32,
    pub dwAxes: u32,
    pub dwButtons: u32,
    pub dwPOVs: u32,
    pub dwFFSamplePeriod: u32,
    pub dwFFMinTimeResolution: u32,
    pub dwFirmwareRevision: u32,
    pub dwHardwareRevision: u32,
    pub dwFFDriverVersion: u32,
}

/// DIEFFECTINFOW
#[repr(C)]
pub struct DIEFFECTINFOW {
    pub dwSize: u32,
    pub guid: Guid,
    pub dwEffType: u32,
    pub dwStaticParams: u32,
    pub dwDynamicParams: u32,
    pub tszName: [WCHAR; MAX_PATH],
}

/// DIEFFECTINFOA
#[repr(C)]
pub struct DIEFFECTINFOA {
    pub dwSize: u32,
    pub guid: Guid,
    pub dwEffType: u32,
    pub dwStaticParams: u32,
    pub dwDynamicParams: u32,
    pub tszName: [u8; MAX_PATH],
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct DIPROPHEADER {
    pub dwSize: u32,
    pub dwHeaderSize: u32,
    pub dwObj: u32,
    pub dwHow: u32,
}

#[repr(C)]
pub struct DIPROPDWORD {
    pub diph: DIPROPHEADER,
    pub dwData: u32,
}

#[repr(C)]
pub struct DIPROPRANGE {
    pub diph: DIPROPHEADER,
    pub lMin: i32,
    pub lMax: i32,
}

#[repr(C)]
pub struct DIPROPPOINTER {
    pub diph: DIPROPHEADER,
    pub uData: usize,
}

#[repr(C)]
pub struct DIPROPGUIDANDPATH {
    pub diph: DIPROPHEADER,
    pub guidClass: Guid,
    pub wszPath: [WCHAR; MAX_PATH],
}

#[repr(C)]
pub struct DIOBJECTDATAFORMAT {
    pub pguid: *const Guid,
    pub dwOfs: u32,
    pub dwType: u32,
    pub dwFlags: u32,
}

#[repr(C)]
pub struct DIDATAFORMAT {
    pub dwSize: u32,
    pub dwObjSize: u32,
    pub dwFlags: u32,
    pub dwDataSize: u32,
    pub dwNumObjs: u32,
    pub rgodf: *const DIOBJECTDATAFORMAT,
}

/// DIACTIONW / DIACTIONA (the same layout: the action name is a pointer either way).
#[repr(C)]
pub struct DIACTION {
    pub uAppData: usize,
    pub dwSemantic: u32,
    pub dwFlags: u32,
    pub lptszActionName: *const c_void,
    pub guidInstance: Guid,
    pub dwObjID: u32,
    pub dwHow: u32,
}

/// The head of DIACTIONFORMATW / DIACTIONFORMATA (identical up to the action map name).
#[repr(C)]
pub struct DIACTIONFORMAT_HEAD {
    pub dwSize: u32,
    pub dwActionSize: u32,
    pub dwDataSize: u32,
    pub dwNumActions: u32,
    pub rgoAction: *const DIACTION,
}

/// The size of the platform's DIDATAFORMAT / DIOBJECTDATAFORMAT (what Wine checks dwSize against).
pub const DIDATAFORMAT_SIZE: u32 = core::mem::size_of::<DIDATAFORMAT>() as u32;
pub const DIOBJECTDATAFORMAT_SIZE: u32 = core::mem::size_of::<DIOBJECTDATAFORMAT>() as u32;
pub const DIDEVICEOBJECTDATA_SIZE: u32 = core::mem::size_of::<crate::queue::ObjData>() as u32;

const _: () = {
    assert!(core::mem::size_of::<DIDEVICEINSTANCEW>() == 1100);
    assert!(core::mem::size_of::<DIDEVICEOBJECTINSTANCEW>() == 576);
    assert!(core::mem::size_of::<DIPROPGUIDANDPATH>() == 552);
    assert!(core::mem::size_of::<DIPROPRANGE>() == 24);
    assert!(core::mem::size_of::<DIPROPDWORD>() == 20);
    assert!(core::mem::size_of::<DIDEVCAPS>() == 44);
    assert!(core::mem::size_of::<DIEFFECTINFOW>() == 552);
    assert!(core::mem::size_of::<DIEFFECTINFOA>() == 292);
    #[cfg(target_pointer_width = "64")]
    {
        assert!(core::mem::size_of::<DIDATAFORMAT>() == 32);
        assert!(core::mem::size_of::<DIOBJECTDATAFORMAT>() == 24);
        assert!(core::mem::size_of::<DIACTION>() == 48);
        assert!(core::mem::size_of::<crate::queue::ObjData>() == 24);
        assert!(core::mem::size_of::<DIPROPPOINTER>() == 24);
    }
    #[cfg(target_pointer_width = "32")]
    {
        assert!(core::mem::size_of::<DIDATAFORMAT>() == 24);
        assert!(core::mem::size_of::<DIOBJECTDATAFORMAT>() == 16);
        assert!(core::mem::size_of::<DIACTION>() == 40);
        assert!(core::mem::size_of::<crate::queue::ObjData>() == 20);
        assert!(core::mem::size_of::<DIPROPPOINTER>() == 20);
    }
};

/// A NUL-terminated UTF-16 literal.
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

#[link(name = "ws2_32")]
extern "system" {
    pub fn WSAStartup(version: u16, data: *mut WSADATA) -> i32;
    pub fn WSAGetLastError() -> i32;
    pub fn socket(af: i32, ty: i32, proto: i32) -> usize;
    pub fn sendto(s: usize, buf: *const u8, len: i32, flags: i32, to: *const c_void, tolen: i32) -> i32;
}
