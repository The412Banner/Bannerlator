//! CLOCK_MONOTONIC nanoseconds, the clock Wayland presentation, Choreographer and sync_file use.

pub fn now_ns() -> u64 {
    let mut ts = libc::timespec { tv_sec: 0, tv_nsec: 0 };
    // SAFETY: valid pointer to a timespec; CLOCK_MONOTONIC always exists.
    unsafe { libc::clock_gettime(libc::CLOCK_MONOTONIC, &mut ts) };
    ts.tv_sec as u64 * 1_000_000_000 + ts.tv_nsec as u64
}

/// Split a u64 into (hi, lo) protocol halves.
pub fn split(v: u64) -> (u32, u32) {
    ((v >> 32) as u32, v as u32)
}

/// Join protocol (hi, lo) halves.
pub fn join(hi: u32, lo: u32) -> u64 {
    ((hi as u64) << 32) | lo as u64
}

#[cfg(test)]
mod tests {
    #[test]
    fn split_join_roundtrip() {
        for v in [0u64, 1, u32::MAX as u64, 1 << 40, u64::MAX] {
            let (h, l) = super::split(v);
            assert_eq!(super::join(h, l), v);
        }
    }
    #[test]
    fn monotonic_moves_forward() {
        let a = super::now_ns();
        let b = super::now_ns();
        assert!(b >= a);
    }
}
