//! The BANNERIN slot-file reader used by BANNERIN-XInput (formerly src/bxi_core.h, ported as is).
//!
//! No OS calls: the Windows DLL (src/win/) and the Linux host test (src/bin/host_test.rs, cargo
//! test) run the same code, so the protocol and the XInput mapping the CI checks on Linux x86_64
//! and aarch64 are the ones the DLL ships.
//!
//! FILE (format 1, see ../../core/src/layout.rs; every offset below is pinned there by const asserts)
//!   0x000 header: "BANNERIN" tag (u64), major/minor, sizes, slot, instance id (u64), retired flag,
//!         writer pid, creation time; 0x40 bell, 0x44 published index
//!   0x100 4 state copies x 128 bytes: a sequence word, then 31 data words (W_* below)
//!   the file is 4096 bytes and never grows or shrinks while in use
//!
//! PROTOCOL (../../core/src/proto.rs): single writer, lock-free readers. Publish n goes into copy
//! n % 4, whose sequence word is odd while the copy is written; then `published` becomes n. A reader
//! loads `published`, then that copy's sequence word (must be even), the data words, and the
//! sequence word again; it accepts the copy only if the sequence word did not change AND data word 0
//! (the publish number) equals the `published` value it started from. The retry count is bounded.
//!
//! ORDERING: every shared word is read with an acquire load, and two explicit full fences bracket
//! the data words: one after the first sequence load, one before the second. On arm64/arm64ec they
//! are `dmb ish`, on i386 `mfence` (the i686 Rust target has SSE2), on x86_64 a locked `or` to the
//! stack (LLVM's full barrier there, the same instruction the C build had). Natively x86 needs
//! neither (TSO), but this DLL also runs as x86 code under box64/FEX, which do not always emulate
//! TSO for plain loads and do turn a fence into a real barrier. 64-bit
//! header fields are read as two 32-bit loads: a 64-bit atomic load on i386 may be a locked
//! cmpxchg8b, which writes and would fault on the read-only mapping.

use core::sync::atomic::{fence, AtomicU32, Ordering};

// layout (format 1)
pub const MAGIC_LO: u32 = 0x4e4e_4142; // "BANN"
pub const MAGIC_HI: u32 = 0x4e49_5245; // "ERIN"
pub const FORMAT_MAJOR: u32 = 1;
pub const FILE_SIZE: u32 = 4096;
pub const HEADER_SIZE: u32 = 256;
pub const COPY_SIZE: u32 = 128;
pub const COPY_COUNT: u32 = 4;
pub const COPY_WORDS: usize = 31;
pub const JOURNAL_LEN: u32 = 256;

pub const H_MAGIC: u32 = 0;
pub const H_MAJOR: u32 = 8;
pub const H_MINOR: u32 = 12;
pub const H_FILE_SIZE: u32 = 16;
pub const H_HEADER_SIZE: u32 = 20;
pub const H_COPY_SIZE: u32 = 24;
pub const H_COPY_COUNT: u32 = 28;
pub const H_JOURNAL_LEN: u32 = 32;
pub const H_SLOT: u32 = 36;
pub const H_INSTANCE: u32 = 40;
pub const H_RETIRED: u32 = 48;
pub const H_WRITER_PID: u32 = 52;
pub const H_PUBLISHED: u32 = 68;
pub const COPIES_OFF: u32 = 256;

// data words of one state copy
pub const W_PUB: usize = 0;
pub const W_FLAGS: usize = 1;
pub const W_UNPLUG: usize = 2;
pub const W_EDGES: usize = 3;
pub const W_COUNTS: usize = 4;
pub const BUTTONS: usize = 11;
pub const W_AXES: usize = 15;
pub const AXES: usize = 8;
pub const FLAG_CONNECTED: u32 = 1;

// canonical button index (core/src/abi.rs: ascending evdev code order)
pub const B_A: usize = 0;
pub const B_B: usize = 1;
pub const B_X: usize = 2;
pub const B_Y: usize = 3;
pub const B_TL: usize = 4;
pub const B_TR: usize = 5;
pub const B_SELECT: usize = 6;
pub const B_START: usize = 7;
pub const B_MODE: usize = 8;
pub const B_THUMBL: usize = 9;
pub const B_THUMBR: usize = 10;
// canonical axis index: X, Y, RX, RY, BRAKE (left trigger), GAS (right trigger), HAT0X, HAT0Y
pub const A_LX: usize = 0;
pub const A_LY: usize = 1;
pub const A_RX: usize = 2;
pub const A_RY: usize = 3;
pub const A_LT: usize = 4;
pub const A_RT: usize = 5;
pub const A_HATX: usize = 6;
pub const A_HATY: usize = 7;

// XINPUT_GAMEPAD wButtons bits (public XInput API values)
pub const XI_DPAD_UP: u16 = 0x0001;
pub const XI_DPAD_DOWN: u16 = 0x0002;
pub const XI_DPAD_LEFT: u16 = 0x0004;
pub const XI_DPAD_RIGHT: u16 = 0x0008;
pub const XI_START: u16 = 0x0010;
pub const XI_BACK: u16 = 0x0020;
pub const XI_LEFT_THUMB: u16 = 0x0040;
pub const XI_RIGHT_THUMB: u16 = 0x0080;
pub const XI_LEFT_SHOULDER: u16 = 0x0100;
pub const XI_RIGHT_SHOULDER: u16 = 0x0200;
pub const XI_GUIDE: u16 = 0x0400;
pub const XI_A: u16 = 0x1000;
pub const XI_B: u16 = 0x2000;
pub const XI_X: u16 = 0x4000;
pub const XI_Y: u16 = 0x8000;

/// canonical button index -> XInput bit
pub const BUTTON_BITS: [u16; BUTTONS] = [
    XI_A,
    XI_B,
    XI_X,
    XI_Y,
    XI_LEFT_SHOULDER,
    XI_RIGHT_SHOULDER,
    XI_BACK,
    XI_START,
    XI_GUIDE,
    XI_LEFT_THUMB,
    XI_RIGHT_THUMB,
];

/// One XInput gamepad report, in XINPUT_GAMEPAD field order.
#[derive(Clone, Copy, Default, PartialEq, Eq, Debug)]
pub struct Pad {
    pub buttons: u16,
    pub lt: u8,
    pub rt: u8,
    pub lx: i16,
    pub ly: i16,
    pub rx: i16,
    pub ry: i16,
}

/// The CPU's spin-wait hint, as bxi_core.h wrote it: `yield` on arm64/arm64ec, `pause` on x86.
#[inline(always)]
pub fn pause() {
    // SAFETY: a hint instruction; no operands, no memory access. Without `nomem` the asm block is
    // also a compiler barrier, as the C version's "memory" clobber was.
    #[cfg(any(target_arch = "aarch64", target_arch = "arm64ec"))]
    unsafe {
        core::arch::asm!("yield", options(nostack, preserves_flags));
    }
    #[cfg(any(target_arch = "x86", target_arch = "x86_64"))]
    unsafe {
        core::arch::asm!("pause", options(nostack, preserves_flags));
    }
    #[cfg(not(any(target_arch = "aarch64", target_arch = "arm64ec", target_arch = "x86", target_arch = "x86_64")))]
    core::sync::atomic::compiler_fence(Ordering::SeqCst);
}

#[inline(always)]
fn full_fence() {
    fence(Ordering::SeqCst);
}

/// A read-only view of a slot file (a mapping of at least FILE_SIZE bytes). Only a pointer:
/// whoever maps the file keeps it mapped while the view is used.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct View(pub *const u8);

unsafe impl Send for View {}
unsafe impl Sync for View {}

impl View {
    /// One shared word, acquire.
    #[inline(always)]
    pub fn ld(&self, off: u32) -> u32 {
        // SAFETY: `off` is a 4-aligned offset inside the FILE_SIZE mapping (every caller passes a
        // constant from above or one derived from a bounded index); an atomic load never writes.
        unsafe { (*(self.0.add(off as usize) as *const AtomicU32)).load(Ordering::Acquire) }
    }

    /// True if this is a format-1 slot file for `slot`. The tag is read first: the writer stores it
    /// last, with release, after the rest of the header.
    pub fn valid(&self, slot: u32) -> bool {
        if self.ld(H_MAGIC) != MAGIC_LO || self.ld(H_MAGIC + 4) != MAGIC_HI {
            return false;
        }
        full_fence();
        self.ld(H_MAJOR) == FORMAT_MAJOR
            && self.ld(H_HEADER_SIZE) == HEADER_SIZE
            && self.ld(H_COPY_SIZE) == COPY_SIZE
            && self.ld(H_COPY_COUNT) == COPY_COUNT
            && self.ld(H_JOURNAL_LEN) == JOURNAL_LEN
            && self.ld(H_FILE_SIZE) >= FILE_SIZE
            && self.ld(H_SLOT) == slot
    }

    pub fn retired(&self) -> bool {
        self.ld(H_RETIRED) != 0
    }

    /// The file's instance id (never 0 for a live file; constant for the file's lifetime).
    pub fn instance(&self) -> u64 {
        self.ld(H_INSTANCE) as u64 | ((self.ld(H_INSTANCE + 4) as u64) << 32)
    }

    /// A consistent copy of the latest published state into `out`. True, or false if every one of
    /// `attempts` reads was overtaken by the writer lapping the ring (the caller keeps its last state).
    pub fn snapshot(&self, out: &mut [u32; COPY_WORDS], attempts: u32) -> bool {
        let mut i = 0;
        while i < attempts {
            i += 1;
            let n = self.ld(H_PUBLISHED);
            let c = COPIES_OFF + (n % COPY_COUNT) * COPY_SIZE;
            let s1 = self.ld(c);
            if s1 & 1 != 0 {
                pause();
                continue;
            }
            full_fence();
            for (k, w) in out.iter_mut().enumerate() {
                *w = self.ld(c + 4 + 4 * k as u32);
            }
            full_fence();
            if self.ld(c) == s1 && out[W_PUB] == n {
                return true;
            }
            pause();
        }
        false
    }

    /// True if the file carries a usable control block.
    pub fn ctl_present(&self) -> bool {
        self.ld(H_MINOR) >= CTL_MIN_MINOR && self.ld(CTL_OFF + C_MAGIC) == CTL_MAGIC && self.ld(CTL_OFF + C_SIZE) >= CTL_SIZE_MIN
    }

    /// The change counter: one acquire load, the per-call check.
    pub fn ctl_gen(&self) -> u32 {
        self.ld(CTL_OFF + C_GEN)
    }

    /// A consistent copy of the block. Some, or None if every attempt was overtaken by the writer
    /// (the caller keeps its last good copy). Never blocks, never writes.
    pub fn ctl_read(&self, attempts: u32) -> Option<Ctl> {
        let mut i = 0;
        while i < attempts {
            i += 1;
            let s1 = self.ld(CTL_OFF + C_SEQ);
            if s1 & 1 != 0 {
                pause();
                continue;
            }
            full_fence();
            let c = Ctl {
                gen: self.ld(CTL_OFF + C_GEN),
                xi_mode: self.ld(CTL_OFF + C_XI_MODE),
                xi_flags: self.ld(CTL_OFF + C_XI_FLAGS),
                id_flags: self.ld(CTL_OFF + C_ID_FLAGS),
                id_bus: self.ld(CTL_OFF + C_ID_BUS),
                id_vendor: self.ld(CTL_OFF + C_ID_VENDOR),
                id_product: self.ld(CTL_OFF + C_ID_PRODUCT),
                id_version: self.ld(CTL_OFF + C_ID_VERSION),
            };
            full_fence();
            if self.ld(CTL_OFF + C_SEQ) == s1 {
                return Some(c);
            }
            pause();
        }
        None
    }
}

/// Pressed-button mask (bit = canonical index) from the per-button edge counters: every button
/// starts released, so an odd count means pressed.
pub fn pressed(w: &[u32; COPY_WORDS]) -> u16 {
    let mut m = 0u16;
    for b in 0..BUTTONS {
        m |= ((w[W_COUNTS + b] & 1) as u16) << b;
    }
    m
}

/// Buttons pressed AND released again since `seen` (the counters a previous read saw), i.e. taps a
/// poll would otherwise miss: released then and now, but at least two edges in between.
pub fn missed_taps(w: &[u32; COPY_WORDS], seen: &[u32; BUTTONS]) -> u16 {
    let mut m = 0u16;
    for b in 0..BUTTONS {
        let now = w[W_COUNTS + b];
        if now & 1 == 0 && seen[b] & 1 == 0 && now.wrapping_sub(seen[b]) >= 2 {
            m |= 1 << b;
        }
    }
    m
}

pub fn axis(w: &[u32; COPY_WORDS], a: usize) -> i32 {
    w[W_AXES + a] as i32
}

pub fn clamp16(v: i32) -> i16 {
    v.clamp(-32768, 32767) as i16
}

pub fn clamp8(v: i32) -> u8 {
    v.clamp(0, 255) as u8
}

/// XInput Y: up is positive. evdev Y (what BANNERIN carries): down is positive. -(-32768) = 32768
/// does not fit a SHORT and clamps to 32767.
pub fn stick_y(v: i32) -> i16 {
    clamp16(if v == i32::MIN { i32::MAX } else { -v })
}

/// The XInput report for a snapshot. `buttons` is the canonical pressed mask to show (pressed, plus
/// any missed taps the caller wants to surface); `guide` = false hides the Guide button
/// (XInputGetState), true reports it (XInputGetStateEx).
pub fn map(w: &[u32; COPY_WORDS], buttons: u16, guide: bool) -> Pad {
    let mut xb = 0u16;
    for (b, bit) in BUTTON_BITS.iter().enumerate() {
        if buttons & (1 << b) != 0 {
            xb |= *bit;
        }
    }
    let (hx, hy) = (axis(w, A_HATX), axis(w, A_HATY));
    if hx < 0 {
        xb |= XI_DPAD_LEFT;
    }
    if hx > 0 {
        xb |= XI_DPAD_RIGHT;
    }
    if hy < 0 {
        xb |= XI_DPAD_UP;
    }
    if hy > 0 {
        xb |= XI_DPAD_DOWN;
    }
    if !guide {
        xb &= !XI_GUIDE;
    }
    Pad {
        buttons: xb,
        lt: clamp8(axis(w, A_LT)),
        rt: clamp8(axis(w, A_RT)),
        lx: clamp16(axis(w, A_LX)),
        ly: stick_y(axis(w, A_LY)),
        rx: clamp16(axis(w, A_RX)),
        ry: stick_y(axis(w, A_RY)),
    }
}

// CONTROL BLOCK (format minor 5, 0x0B00..0x0BFF; written by the app, read-only here). All u32 LE.
// Seqlock: the writer makes ctl_seq odd, writes the fields, bumps ctl_gen, makes ctl_seq even again
// (release). A reader checks ctl_gen with one acquire load per call and re-reads the block only when
// it changed: ctl_seq even, fence, the fields, fence, ctl_seq unchanged, at most `attempts` times;
// when every attempt is overtaken it keeps its last good copy. Used only if the header's minor is at
// least 5, the magic is "BCTL" and the size at least 256; otherwise the DLL behaves as before it.
pub const CTL_MIN_MINOR: u32 = 5;
pub const CTL_OFF: u32 = 0xb00;
pub const CTL_MAGIC: u32 = 0x4c54_4342; // "BCTL"
pub const CTL_SIZE_MIN: u32 = 256;
pub const C_MAGIC: u32 = 0x00;
pub const C_SIZE: u32 = 0x04;
pub const C_SEQ: u32 = 0x08;
pub const C_GEN: u32 = 0x0c;
pub const C_AXIS_MODE: u32 = 0x10;
pub const C_AXIS_HZ: u32 = 0x14;
pub const C_AXIS_AUTO_MAX: u32 = 0x18;
pub const C_XI_MODE: u32 = 0x1c;
pub const C_XI_FLAGS: u32 = 0x20;
pub const C_ID_FLAGS: u32 = 0x40;
pub const C_ID_BUS: u32 = 0x44;
pub const C_ID_VENDOR: u32 = 0x48;
pub const C_ID_PRODUCT: u32 = 0x4c;
pub const C_ID_VERSION: u32 = 0x50;

pub const XI_MODE_UNSET: u32 = 0; // = direct
pub const XI_MODE_DIRECT: u32 = 1;
pub const XI_MODE_FORWARD: u32 = 2;
pub const XIF_FORWARD_AVAILABLE: u32 = 0x1;
pub const XIF_HIDDEN: u32 = 0x2;
pub const IDF_VALID: u32 = 0x1;

/// The control block fields this DLL reads.
#[derive(Clone, Copy, Default, PartialEq, Eq, Debug)]
pub struct Ctl {
    pub gen: u32,
    pub xi_mode: u32,
    pub xi_flags: u32,
    pub id_flags: u32,
    pub id_bus: u32,
    pub id_vendor: u32,
    pub id_product: u32,
    pub id_version: u32,
}

fn is_blank(c: u32) -> bool {
    c == b' ' as u32 || c == b'\t' as u32 || c == b'\r' as u32 || c == b'\n' as u32
}

/// "<slot>=<path>[;<slot>=<path>...]" (FAKE_EVDEV_MEMFD_PATHS, the grammar of core/src/guest.rs:
/// blanks around keys and paths are trimmed, malformed entries skipped, the first entry for a slot
/// wins). `s` is the text without its terminating NUL; the scan also stops at an embedded NUL, as
/// the C string version did. Calls `f(slot, path)` for each accepted entry; returns the mask of slots.
pub fn parse_paths<C: Copy + Into<u32>>(s: &[C], mut f: impl FnMut(u32, &[C])) -> u32 {
    let end = s.iter().position(|c| (*c).into() == 0).unwrap_or(s.len());
    let s = &s[..end];
    let mut mask = 0u32;
    for entry in s.split(|c| (*c).into() == b';' as u32) {
        let Some(eq) = entry.iter().position(|c| (*c).into() == b'=' as u32) else { continue };
        let (mut k0, mut k1) = (0usize, eq);
        while k0 < k1 && is_blank(entry[k0].into()) {
            k0 += 1;
        }
        while k1 > k0 && is_blank(entry[k1 - 1].into()) {
            k1 -= 1;
        }
        let (mut p0, mut p1) = (eq + 1, entry.len());
        while p0 < p1 && is_blank(entry[p0].into()) {
            p0 += 1;
        }
        while p1 > p0 && is_blank(entry[p1 - 1].into()) {
            p1 -= 1;
        }
        if k1 - k0 != 1 || p1 <= p0 {
            continue;
        }
        let k = entry[k0].into();
        if !(b'0' as u32..=b'3' as u32).contains(&k) {
            continue;
        }
        let slot = k - b'0' as u32;
        if mask & (1 << slot) == 0 {
            mask |= 1 << slot;
            f(slot, &entry[p0..p1]);
        }
    }
    mask
}
