//! AHardwareBuffer (gralloc) handles: allocation, description, references, and passing a buffer
//! to another process over a Unix socket (how both banner_ahb_v1 and banner_present_v1 carry it).

#[cfg_attr(not(target_os = "android"), allow(unused_imports))]
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};

#[repr(C)]
pub struct AHardwareBuffer {
    _p: [u8; 0],
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct AHardwareBufferDesc {
    pub width: u32,
    pub height: u32,
    pub layers: u32,
    pub format: u32,
    pub usage: u64,
    pub stride: u32,
    pub rfu0: u32,
    pub rfu1: u64,
}

pub const FORMAT_R8G8B8A8_UNORM: u32 = 1;
pub const FORMAT_R8G8B8X8_UNORM: u32 = 2;
pub const FORMAT_R10G10B10A2_UNORM: u32 = 0x2b;
pub const FORMAT_R16G16B16A16_FLOAT: u32 = 0x16;
pub const FORMAT_B8G8R8A8_UNORM: u32 = 5; // AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM (vendor-visible, HAL_PIXEL_FORMAT_BGRA_8888)

pub const USAGE_GPU_SAMPLED_IMAGE: u64 = 1 << 8;
pub const USAGE_GPU_FRAMEBUFFER: u64 = 1 << 9; // == GPU_COLOR_OUTPUT
pub const USAGE_COMPOSER_OVERLAY: u64 = 1 << 11;
pub const USAGE_PROTECTED_CONTENT: u64 = 1 << 14;

#[cfg(target_os = "android")]
#[link(name = "nativewindow")]
extern "C" {
    fn AHardwareBuffer_allocate(desc: *const AHardwareBufferDesc, out: *mut *mut AHardwareBuffer) -> i32;
    fn AHardwareBuffer_acquire(b: *mut AHardwareBuffer);
    fn AHardwareBuffer_release(b: *mut AHardwareBuffer);
    fn AHardwareBuffer_describe(b: *const AHardwareBuffer, desc: *mut AHardwareBufferDesc);
    fn AHardwareBuffer_sendHandleToUnixSocket(b: *const AHardwareBuffer, fd: i32) -> i32;
    fn AHardwareBuffer_recvHandleFromUnixSocket(fd: i32, out: *mut *mut AHardwareBuffer) -> i32;
}

/// One owned reference to an AHardwareBuffer.
pub struct Ahb(*mut AHardwareBuffer);

// SAFETY: AHardwareBuffer references are thread-safe (refcounted gralloc handles).
unsafe impl Send for Ahb {}
unsafe impl Sync for Ahb {}

impl Ahb {
    pub fn as_ptr(&self) -> *mut AHardwareBuffer {
        self.0
    }

    /// Take ownership of a reference the caller already holds.
    ///
    /// # Safety
    /// `p` must be a valid AHardwareBuffer with one reference transferred to the result.
    pub unsafe fn from_raw(p: *mut AHardwareBuffer) -> Option<Ahb> {
        if p.is_null() { None } else { Some(Ahb(p)) }
    }

    #[cfg(target_os = "android")]
    pub fn allocate(desc: &AHardwareBufferDesc) -> Result<Ahb, i32> {
        let mut out = std::ptr::null_mut();
        // SAFETY: valid desc and out pointer.
        let r = unsafe { AHardwareBuffer_allocate(desc, &mut out) };
        if r != 0 || out.is_null() { Err(r) } else { Ok(Ahb(out)) }
    }

    #[cfg(target_os = "android")]
    pub fn describe(&self) -> AHardwareBufferDesc {
        let mut d = AHardwareBufferDesc::default();
        // SAFETY: valid buffer, out struct.
        unsafe { AHardwareBuffer_describe(self.0, &mut d) };
        d
    }

    /// Send this buffer's handle into a new socketpair; returns the end to pass to the peer.
    #[cfg(target_os = "android")]
    pub fn send_over_new_socket(&self) -> Result<OwnedFd, i32> {
        let mut sv = [-1i32; 2];
        // SAFETY: valid out array.
        if unsafe { libc::socketpair(libc::AF_UNIX, libc::SOCK_SEQPACKET | libc::SOCK_CLOEXEC, 0, sv.as_mut_ptr()) } < 0 {
            return Err(-libc::EIO);
        }
        // SAFETY: fresh fds from socketpair.
        let (a, b) = unsafe { (OwnedFd::from_raw_fd(sv[0]), OwnedFd::from_raw_fd(sv[1])) };
        // SAFETY: valid buffer and socket.
        let r = unsafe { AHardwareBuffer_sendHandleToUnixSocket(self.0, a.as_raw_fd()) };
        if r != 0 { Err(r) } else { Ok(b) }
    }

    /// Read a buffer handle the peer wrote into `sock`.
    #[cfg(target_os = "android")]
    pub fn recv_from_socket(sock: RawFd) -> Result<Ahb, i32> {
        let mut out = std::ptr::null_mut();
        // SAFETY: valid socket fd, out pointer.
        let r = unsafe { AHardwareBuffer_recvHandleFromUnixSocket(sock, &mut out) };
        if r != 0 || out.is_null() { Err(r) } else { Ok(Ahb(out)) }
    }
}

#[cfg(target_os = "android")]
impl Clone for Ahb {
    fn clone(&self) -> Ahb {
        // SAFETY: valid buffer; adds one reference owned by the clone.
        unsafe { AHardwareBuffer_acquire(self.0) };
        Ahb(self.0)
    }
}

#[cfg(target_os = "android")]
impl Drop for Ahb {
    fn drop(&mut self) {
        // SAFETY: releases the one reference this value owns.
        unsafe { AHardwareBuffer_release(self.0) };
    }
}
