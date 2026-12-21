//! wl_shm: client memory pools (mmap of the client's fd) and their buffers. Only the two mandatory
//! formats ARGB8888 / XRGB8888 are advertised, as libwayland's wl_display_init_shm does in Classic.

use std::os::fd::{AsRawFd, OwnedFd};
use std::sync::{Arc, Mutex};

use wayland_server::protocol::{wl_shm::{self, WlShm}, wl_shm_pool::{self, WlShmPool}};
use wayland_server::{Client, DataInit, Dispatch, DisplayHandle, GlobalDispatch, New, Resource, WEnum};

use super::surface::BufData;
use super::Comp;

pub struct PoolMap {
    fd: Option<OwnedFd>,
    ptr: *mut u8,
    size: usize,
}

// SAFETY: the mapping is only read on the compositor thread; the raw pointer is owned by this value.
unsafe impl Send for PoolMap {}
unsafe impl Sync for PoolMap {}

impl PoolMap {
    fn empty() -> PoolMap {
        PoolMap { fd: None, ptr: std::ptr::null_mut(), size: 0 }
    }

    fn map(fd: OwnedFd, size: usize) -> Option<PoolMap> {
        if size == 0 {
            return None;
        }
        // SAFETY: read-only shared mapping of the client's fd; failure checked.
        let p = unsafe { libc::mmap(std::ptr::null_mut(), size, libc::PROT_READ, libc::MAP_SHARED, fd.as_raw_fd(), 0) };
        if p == libc::MAP_FAILED {
            return None;
        }
        Some(PoolMap { fd: Some(fd), ptr: p as *mut u8, size })
    }

    fn resize(&mut self, size: usize) -> bool {
        if size <= self.size {
            return true;
        }
        let Some(fd) = self.fd.as_ref().map(|f| f.as_raw_fd()) else { return false };
        // SAFETY: new mapping of the same fd; the old one is unmapped only on success.
        let p = unsafe { libc::mmap(std::ptr::null_mut(), size, libc::PROT_READ, libc::MAP_SHARED, fd, 0) };
        if p == libc::MAP_FAILED {
            return false;
        }
        // SAFETY: unmapping our previous mapping.
        unsafe { libc::munmap(self.ptr as *mut libc::c_void, self.size) };
        self.ptr = p as *mut u8;
        self.size = size;
        true
    }
}

impl Drop for PoolMap {
    fn drop(&mut self) {
        if self.ptr.is_null() {
            return;
        }
        // SAFETY: our own mapping.
        unsafe { libc::munmap(self.ptr as *mut libc::c_void, self.size) };
    }
}

#[derive(Clone)]
pub struct ShmBuf {
    pub pool: Arc<Mutex<PoolMap>>,
    pub offset: i32,
    pub width: i32,
    pub height: i32,
    pub stride: i32,
    /// wl_shm format code (0 = ARGB8888, 1 = XRGB8888).
    pub format: u32,
}

impl ShmBuf {
    /// Run `f` on the buffer's bytes (stride * height from offset), bounds-checked against the pool.
    pub fn with_data<R>(&self, f: impl FnOnce(&[u8]) -> R) -> Option<R> {
        let g = self.pool.lock().ok()?;
        let len = (self.stride as usize).checked_mul(self.height as usize)?;
        let end = (self.offset as usize).checked_add(len)?;
        if self.offset < 0 || end > g.size {
            return None;
        }
        // SAFETY: the range lies inside our live read-only mapping.
        let s = unsafe { std::slice::from_raw_parts(g.ptr.add(self.offset as usize), len) };
        Some(f(s))
    }
}

pub fn init_globals(dh: &DisplayHandle) {
    dh.create_global::<Comp, WlShm, ()>(1, ());
}

impl GlobalDispatch<WlShm, ()> for Comp {
    fn bind(_: &mut Comp, _: &DisplayHandle, _: &Client, r: New<WlShm>, _: &(), di: &mut DataInit<'_, Comp>) {
        let shm = di.init(r, ());
        shm.format(wl_shm::Format::Argb8888);
        shm.format(wl_shm::Format::Xrgb8888);
    }
}

impl Dispatch<WlShm, ()> for Comp {
    fn request(_: &mut Comp, _: &Client, r: &WlShm, req: wl_shm::Request, _: &(), _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        if let wl_shm::Request::CreatePool { id, fd, size } = req {
            let map = if size > 0 { PoolMap::map(fd, size as usize) } else { None };
            match map {
                Some(m) => {
                    di.init(id, Arc::new(Mutex::new(m)));
                }
                None => {
                    // Every new object must be initialised (wayland-server), even one the error kills.
                    di.init(id, Arc::new(Mutex::new(PoolMap::empty())));
                    if size <= 0 {
                        r.post_error(wl_shm::Error::InvalidStride, format!("invalid size ({size})"));
                    } else {
                        r.post_error(wl_shm::Error::InvalidFd, "failed mmap fd".to_string());
                    }
                }
            }
        }
    }
}

impl Dispatch<WlShmPool, Arc<Mutex<PoolMap>>> for Comp {
    fn request(_: &mut Comp, _: &Client, r: &WlShmPool, req: wl_shm_pool::Request, pool: &Arc<Mutex<PoolMap>>, _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        match req {
            wl_shm_pool::Request::CreateBuffer { id, offset, width, height, stride, format } => {
                let fmt = match format {
                    WEnum::Value(wl_shm::Format::Argb8888) => Some(0),
                    WEnum::Value(wl_shm::Format::Xrgb8888) => Some(1),
                    _ => None,
                };
                let size = pool.lock().map(|g| g.size).unwrap_or(0) as i64;
                let bad = offset < 0 || width <= 0 || height <= 0 || stride < width
                    || (i32::MAX / stride.max(1)) < height
                    || offset as i64 > size - stride as i64 * height as i64;
                di.init(id, BufData::Shm(ShmBuf { pool: pool.clone(), offset, width, height, stride, format: fmt.unwrap_or(1) }));
                if fmt.is_none() {
                    r.post_error(wl_shm::Error::InvalidFormat, "invalid format".to_string());
                } else if bad {
                    r.post_error(wl_shm::Error::InvalidStride, format!("invalid width, height or stride ({width}x{height}, {stride})"));
                }
            }
            wl_shm_pool::Request::Resize { size } => {
                let ok = pool.lock().map(|mut g| size > 0 && g.resize(size as usize)).unwrap_or(false);
                if !ok {
                    r.post_error(wl_shm::Error::InvalidFd, "failed mremap".to_string());
                }
            }
            _ => {}
        }
    }
}
