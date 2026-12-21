//! sync_file fences (Linux/Android explicit sync): merge, non-blocking checks, waits and the
//! kernel's signal timestamp (used as the real on-screen time of a display present fence).

use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};

#[repr(C)]
struct SyncMergeData {
    name: [u8; 32],
    fd2: i32,
    fence: i32,
    flags: u32,
    pad: u32,
}

#[repr(C)]
struct SyncFileInfo {
    name: [u8; 32],
    status: i32,
    flags: u32,
    num_fences: u32,
    pad: u32,
    sync_fence_info: u64,
}

#[repr(C)]
#[derive(Clone, Copy)]
struct SyncFenceInfo {
    obj_name: [u8; 32],
    driver_name: [u8; 32],
    status: i32,
    flags: u32,
    timestamp_ns: u64,
}

// _IOWR('>', 3, struct sync_merge_data) and _IOWR('>', 4, struct sync_file_info)
const SYNC_IOC_MERGE: libc::c_ulong = 0xC030_3E03;
const SYNC_IOC_FILE_INFO: libc::c_ulong = 0xC038_3E04;

/// Fence state as the kernel reports it.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum State {
    Signaled,
    Pending,
    Error,
}

/// Merge two fences into a new one that signals when both have. Either may be None.
pub fn merge(a: Option<OwnedFd>, b: Option<OwnedFd>) -> Option<OwnedFd> {
    match (a, b) {
        (None, None) => None,
        (Some(x), None) | (None, Some(x)) => Some(x),
        (Some(x), Some(y)) => {
            let mut d = SyncMergeData { name: [0; 32], fd2: y.as_raw_fd(), fence: -1, flags: 0, pad: 0 };
            d.name[..4].copy_from_slice(b"bwlm");
            // SAFETY: valid fds and struct for the ioctl.
            let r = unsafe { libc::ioctl(x.as_raw_fd(), SYNC_IOC_MERGE as _, &mut d) };
            if r < 0 || d.fence < 0 {
                // Fall back to waiting order: keep the later-signalling guess (y) and drop x after a wait.
                let _ = wait(x.as_raw_fd(), -1);
                Some(y)
            } else {
                // SAFETY: the kernel returned a new fd we now own.
                Some(unsafe { OwnedFd::from_raw_fd(d.fence) })
            }
        }
    }
}

/// poll() the fence; timeout_ms < 0 waits forever. Returns true when signalled.
pub fn wait(fd: RawFd, timeout_ms: i32) -> bool {
    let mut p = libc::pollfd { fd, events: libc::POLLIN, revents: 0 };
    loop {
        // SAFETY: one valid pollfd.
        let r = unsafe { libc::poll(&mut p, 1, timeout_ms) };
        if r < 0 {
            if std::io::Error::last_os_error().raw_os_error() == Some(libc::EINTR) {
                continue;
            }
            return false;
        }
        return r > 0 && (p.revents & (libc::POLLIN | libc::POLLERR)) != 0;
    }
}

/// Non-blocking state check.
pub fn state(fd: RawFd) -> State {
    let mut p = libc::pollfd { fd, events: libc::POLLIN, revents: 0 };
    // SAFETY: one valid pollfd, zero timeout.
    let r = unsafe { libc::poll(&mut p, 1, 0) };
    if r < 0 || (p.revents & (libc::POLLERR | libc::POLLNVAL)) != 0 {
        State::Error
    } else if r > 0 {
        State::Signaled
    } else {
        State::Pending
    }
}

/// When the fence signalled (CLOCK_MONOTONIC ns): the latest timestamp of its signalled points.
/// None while pending or when the driver gives no timestamps.
pub fn signal_time_ns(fd: RawFd) -> Option<u64> {
    let mut info = SyncFileInfo { name: [0; 32], status: 0, flags: 0, num_fences: 0, pad: 0, sync_fence_info: 0 };
    // SAFETY: first call asks for the fence count only.
    if unsafe { libc::ioctl(fd, SYNC_IOC_FILE_INFO as _, &mut info) } < 0 || info.num_fences == 0 {
        return None;
    }
    if info.status != 1 {
        return None;
    }
    let n = info.num_fences.min(64) as usize;
    let mut fences = vec![
        SyncFenceInfo { obj_name: [0; 32], driver_name: [0; 32], status: 0, flags: 0, timestamp_ns: 0 };
        n
    ];
    info.num_fences = n as u32;
    info.sync_fence_info = fences.as_mut_ptr() as u64;
    // SAFETY: buffer of n entries provided.
    if unsafe { libc::ioctl(fd, SYNC_IOC_FILE_INFO as _, &mut info) } < 0 {
        return None;
    }
    fences.iter().filter(|f| f.status == 1).map(|f| f.timestamp_ns).max().filter(|t| *t > 0)
}

/// dup() an fd we only borrow.
pub fn dup(fd: RawFd) -> Option<OwnedFd> {
    if fd < 0 {
        return None;
    }
    // SAFETY: F_DUPFD_CLOEXEC on a caller-provided fd.
    let n = unsafe { libc::fcntl(fd, libc::F_DUPFD_CLOEXEC, 0) };
    if n < 0 { None } else { Some(unsafe { OwnedFd::from_raw_fd(n) }) }
}
