//! The BANNERIN slot-file reader: the same protocol and layout as ../../core (layout.rs, proto.rs)
//! and the same reads as the XInput DLL's ../../xinput/src/bxi_core.h, over a read-only mapping.
//!
//! ORDERING: every shared word is read with an acquire load, and two explicit full fences bracket
//! the data words of a state copy (one after the first sequence load, one before the second):
//! `dmb ish` on arm64/arm64ec, `mfence` on x86. Natively x86 needs neither, but these DLLs also run
//! as x86 code under FEX, which does not always emulate TSO for plain loads and does turn a fence
//! into a real barrier. 64-bit header fields are read as two 32-bit loads: a 64-bit atomic load on
//! i386 may be a locked cmpxchg8b, which writes and would fault on the read-only mapping.

use core::sync::atomic::{fence, AtomicU32, Ordering};

pub const MAGIC_LO: u32 = 0x4e4e_4142; // "BANN"
pub const MAGIC_HI: u32 = 0x4e49_5245; // "ERIN"
pub const FORMAT_MAJOR: u32 = 1;
pub const FILE_SIZE: usize = 4096;
pub const HEADER_SIZE: u32 = 256;
pub const COPY_SIZE: u32 = 128;
pub const COPY_COUNT: u32 = 4;
pub const COPY_WORDS: usize = 31;
pub const JOURNAL_LEN: u32 = 256;

pub const H_MAGIC: usize = 0;
pub const H_MAJOR: usize = 8;
pub const H_MINOR: usize = 12;
pub const H_FILE_SIZE: usize = 16;
pub const H_HEADER_SIZE: usize = 20;
pub const H_COPY_SIZE: usize = 24;
pub const H_COPY_COUNT: usize = 28;
pub const H_JOURNAL_LEN: usize = 32;
pub const H_SLOT: usize = 36;
pub const H_INSTANCE: usize = 40;
pub const H_RETIRED: usize = 48;
pub const H_WRITER_PID: usize = 52;
pub const H_PUBLISHED: usize = 68;
pub const COPIES_OFF: usize = 256;

/// Data words of one state copy.
pub const W_PUB: usize = 0;
pub const W_FLAGS: usize = 1;
pub const W_UNPLUG: usize = 2;
pub const W_COUNTS: usize = 4;
pub const W_AXES: usize = 15;
pub const FLAG_CONNECTED: u32 = 1;

pub const BUTTONS: usize = 11;
pub const AXES: usize = 8;

/// Canonical button index (core/src/abi.rs: ascending evdev code order).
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

/// Canonical axis index: X, Y, RX, RY, BRAKE (left trigger), GAS (right trigger), HAT0X, HAT0Y.
pub const A_LX: usize = 0;
pub const A_LY: usize = 1;
pub const A_RX: usize = 2;
pub const A_RY: usize = 3;
pub const A_LT: usize = 4;
pub const A_RT: usize = 5;
pub const A_HATX: usize = 6;
pub const A_HATY: usize = 7;

/// The ranges the evdev layer advertises (core/src/abi.rs AXIS_MIN / AXIS_MAX). Nothing outside
/// them ever reaches Wine, so nothing outside them is used here either.
pub const AXIS_MIN: [i32; AXES] = [-32768, -32768, -32768, -32768, 0, 0, -1, -1];
pub const AXIS_MAX: [i32; AXES] = [32767, 32767, 32767, 32767, 255, 255, 1, 1];

/// Control block (core/src/layout.rs, `Control`), read-only here.
pub const CTL_OFF: usize = 0xb00;
pub const CTL_MAGIC: u32 = 0x4c54_4342; // "BCTL"
pub const CTL_SIZE_MIN: u32 = 256;
pub const CTL_MIN_MINOR: u32 = 5;
/// The first header minor whose control block carries `ff_mode` (core/src/layout.rs FF_FIRST_MINOR).
pub const FF_MIN_MINOR: u32 = 6;
/// The first header minor whose control block carries `dinput_mode` / `dinput_flags`.
pub const DI_MIN_MINOR: u32 = 7;
pub const C_MAGIC: usize = 0x00;
pub const C_SIZE: usize = 0x04;
pub const C_SEQ: usize = 0x08;
pub const C_GEN: usize = 0x0c;
pub const C_FF_MODE: usize = 0x24;
pub const C_DI_MODE: usize = 0x28;
pub const C_DI_FLAGS: usize = 0x2c;
pub const C_ID_FLAGS: usize = 0x40;
pub const C_ID_BUS: usize = 0x44;
pub const C_ID_VENDOR: usize = 0x48;
pub const C_ID_PRODUCT: usize = 0x4c;
pub const C_ID_VERSION: usize = 0x50;
pub const C_ID_KEY: usize = 0x54;
pub const ID_KEY_LEN: usize = 16;
pub const ID_FLAG_VALID: u32 = 1;

/// `dinput_mode` values (core/src/layout.rs CTL_DINPUT_*).
pub const DI_MODE_UNSET: u32 = 0; // = direct
pub const DI_MODE_DIRECT: u32 = 1;
pub const DI_MODE_FORWARD: u32 = 2;

pub const SNAP_ATTEMPTS: u32 = 64;
pub const CTL_ATTEMPTS: u32 = 64;

/// A read-only view of a slot file (at least FILE_SIZE bytes). Copyable: it is only a pointer;
/// whoever maps the file keeps it mapped while views are in use.
#[derive(Clone, Copy)]
pub struct View(pub *const u8);

unsafe impl Send for View {}
unsafe impl Sync for View {}

#[inline(always)]
fn pause() {
    core::hint::spin_loop();
}

impl View {
    #[inline(always)]
    pub fn ld(&self, off: usize) -> u32 {
        // SAFETY: `off` is a 4-aligned offset inside the FILE_SIZE mapping (every caller passes a
        // constant from above or one derived from a bounded index), and an atomic load never writes.
        unsafe { (*(self.0.add(off) as *const AtomicU32)).load(Ordering::Acquire) }
    }

    /// True if this is a format-1 slot file for `slot`. The tag is read first: the writer stores
    /// it last, with release, after the rest of the header.
    pub fn valid(&self, slot: u32) -> bool {
        if self.ld(H_MAGIC) != MAGIC_LO || self.ld(H_MAGIC + 4) != MAGIC_HI {
            return false;
        }
        fence(Ordering::SeqCst);
        self.ld(H_MAJOR) == FORMAT_MAJOR
            && self.ld(H_HEADER_SIZE) == HEADER_SIZE
            && self.ld(H_COPY_SIZE) == COPY_SIZE
            && self.ld(H_COPY_COUNT) == COPY_COUNT
            && self.ld(H_JOURNAL_LEN) == JOURNAL_LEN
            && self.ld(H_FILE_SIZE) as usize >= FILE_SIZE
            && self.ld(H_SLOT) == slot
    }

    pub fn retired(&self) -> bool {
        self.ld(H_RETIRED) != 0
    }

    pub fn minor(&self) -> u32 {
        self.ld(H_MINOR)
    }

    pub fn writer_pid(&self) -> u32 {
        self.ld(H_WRITER_PID)
    }

    /// The file's instance id (never 0 for a live file; constant for the file's lifetime).
    pub fn instance(&self) -> u64 {
        self.ld(H_INSTANCE) as u64 | ((self.ld(H_INSTANCE + 4) as u64) << 32)
    }

    /// The writer's latest publish number (one acquire load): unchanged means nothing new.
    pub fn published(&self) -> u32 {
        self.ld(H_PUBLISHED)
    }

    /// A consistent copy of the latest published state into `out`, or false if every one of
    /// `attempts` reads was overtaken by the writer lapping the ring (the caller keeps its last).
    pub fn snapshot(&self, out: &mut [u32; COPY_WORDS], attempts: u32) -> bool {
        for _ in 0..attempts {
            let n = self.ld(H_PUBLISHED);
            let c = COPIES_OFF + (n % COPY_COUNT) as usize * COPY_SIZE as usize;
            let s1 = self.ld(c);
            if s1 & 1 != 0 {
                pause();
                continue;
            }
            fence(Ordering::SeqCst);
            for (k, w) in out.iter_mut().enumerate() {
                *w = self.ld(c + 4 + 4 * k);
            }
            fence(Ordering::SeqCst);
            if self.ld(c) == s1 && out[W_PUB] == n {
                return true;
            }
            pause();
        }
        false
    }

    /// True if the file carries a usable control block.
    pub fn ctl_present(&self) -> bool {
        self.ld(H_MINOR) >= CTL_MIN_MINOR
            && self.ld(CTL_OFF + C_MAGIC) == CTL_MAGIC
            && self.ld(CTL_OFF + C_SIZE) >= CTL_SIZE_MIN
    }

    /// The control block's change counter (one acquire load).
    pub fn ctl_gen(&self) -> u32 {
        self.ld(CTL_OFF + C_GEN)
    }

    /// A consistent copy of the control block fields used here, or None if every attempt was
    /// overtaken (the caller keeps its last good copy) or there is no control block.
    pub fn ctl_read(&self, attempts: u32) -> Option<Ctl> {
        if !self.ctl_present() {
            return None;
        }
        let di = self.ld(H_MINOR) >= DI_MIN_MINOR;
        let ff = self.ld(H_MINOR) >= FF_MIN_MINOR;
        for _ in 0..attempts {
            let s1 = self.ld(CTL_OFF + C_SEQ);
            if s1 & 1 != 0 {
                pause();
                continue;
            }
            fence(Ordering::SeqCst);
            let mut key = [0u8; ID_KEY_LEN];
            for i in 0..ID_KEY_LEN / 4 {
                let w = self.ld(CTL_OFF + C_ID_KEY + 4 * i);
                key[4 * i..4 * i + 4].copy_from_slice(&w.to_le_bytes());
            }
            let c = Ctl {
                gen: self.ld(CTL_OFF + C_GEN),
                ff_mode: if ff { self.ld(CTL_OFF + C_FF_MODE) } else { 0 },
                di_mode: if di { self.ld(CTL_OFF + C_DI_MODE) } else { DI_MODE_UNSET },
                di_flags: if di { self.ld(CTL_OFF + C_DI_FLAGS) } else { 0 },
                id_valid: self.ld(CTL_OFF + C_ID_FLAGS) & ID_FLAG_VALID != 0,
                id_bus: self.ld(CTL_OFF + C_ID_BUS) as u16,
                id_vendor: self.ld(CTL_OFF + C_ID_VENDOR) as u16,
                id_product: self.ld(CTL_OFF + C_ID_PRODUCT) as u16,
                id_version: self.ld(CTL_OFF + C_ID_VERSION) as u16,
                id_key: key,
            };
            fence(Ordering::SeqCst);
            if self.ld(CTL_OFF + C_SEQ) == s1 {
                let mut c = c;
                c.id_key[ID_KEY_LEN - 1] = 0;
                return Some(c);
            }
            pause();
        }
        None
    }
}

/// The control block fields this DLL reads.
#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub struct Ctl {
    pub gen: u32,
    /// CTL_FF_* (core/src/layout.rs; 0 = unset in older blocks): DirectInput force feedback for the
    /// slot, taken when a device is opened.
    pub ff_mode: u32,
    pub di_mode: u32,
    pub di_flags: u32,
    pub id_valid: bool,
    pub id_bus: u16,
    pub id_vendor: u16,
    pub id_product: u16,
    pub id_version: u16,
    /// ASCII identity key ("xbox360", "dinputpad", ...), NUL-terminated.
    pub id_key: [u8; ID_KEY_LEN],
}

impl Ctl {
    /// True if the app asked for Wine's own DirectInput path (pass-through) for this slot.
    pub fn forward(&self) -> bool {
        self.di_mode == DI_MODE_FORWARD
    }

    pub fn key(&self) -> &[u8] {
        let n = self.id_key.iter().position(|c| *c == 0).unwrap_or(ID_KEY_LEN);
        &self.id_key[..n]
    }
}

/// One published pad state, decoded.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Pad {
    pub pub_seq: u32,
    pub connected: bool,
    pub unplugs: u32,
    /// Per-button edge counters (every button starts released: odd = pressed).
    pub counts: [u32; BUTTONS],
    /// Axes clamped to the ranges the evdev layer advertises.
    pub axes: [i32; AXES],
}

impl Pad {
    pub const NEUTRAL: Pad = Pad { pub_seq: 0, connected: false, unplugs: 0, counts: [0; BUTTONS], axes: [0; AXES] };

    pub fn from_words(w: &[u32; COPY_WORDS]) -> Pad {
        let mut counts = [0u32; BUTTONS];
        counts.copy_from_slice(&w[W_COUNTS..W_COUNTS + BUTTONS]);
        let mut axes = [0i32; AXES];
        for (i, a) in axes.iter_mut().enumerate() {
            *a = (w[W_AXES + i] as i32).clamp(AXIS_MIN[i], AXIS_MAX[i]);
        }
        Pad { pub_seq: w[W_PUB], connected: w[W_FLAGS] & FLAG_CONNECTED != 0, unplugs: w[W_UNPLUG], counts, axes }
    }

    /// Pressed-button mask (bit = canonical index) from the edge counters.
    pub fn pressed(&self) -> u16 {
        let mut m = 0u16;
        for b in 0..BUTTONS {
            m |= ((self.counts[b] & 1) as u16) << b;
        }
        m
    }

    /// Buttons pressed AND released again since `seen` (the counters a previous read saw), i.e.
    /// taps a poll would otherwise miss: released then and now, but at least two edges between.
    pub fn missed_taps(&self, seen: &[u32; BUTTONS]) -> u16 {
        let mut m = 0u16;
        for b in 0..BUTTONS {
            let now = self.counts[b];
            if now & 1 == 0 && seen[b] & 1 == 0 && now.wrapping_sub(seen[b]) >= 2 {
                m |= 1 << b;
            }
        }
        m
    }
}

/// `FAKE_EVDEV_MEMFD_PATHS` ("<slot>=<path>[;<slot>=<path>...]", the grammar of core/src/guest.rs:
/// blanks around keys and paths trimmed, malformed entries skipped, the first entry for a slot
/// wins). Calls `f(slot, path)` for each accepted entry; returns the mask of slots.
pub fn parse_paths<C: Copy + PartialEq + Into<u32>>(s: &[C], mut f: impl FnMut(u32, &[C])) -> u32 {
    let is_blank = |c: C| matches!(c.into(), 0x20 | 0x09 | 0x0d | 0x0a);
    let mut mask = 0u32;
    for entry in s.split(|c| (*c).into() == b';' as u32) {
        let Some(eq) = entry.iter().position(|c| (*c).into() == b'=' as u32) else { continue };
        let (mut k0, mut k1) = (0usize, eq);
        while k0 < k1 && is_blank(entry[k0]) {
            k0 += 1;
        }
        while k1 > k0 && is_blank(entry[k1 - 1]) {
            k1 -= 1;
        }
        let (mut p0, mut p1) = (eq + 1, entry.len());
        while p0 < p1 && is_blank(entry[p0]) {
            p0 += 1;
        }
        while p1 > p0 && is_blank(entry[p1 - 1]) {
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
        if mask & (1 << slot) != 0 {
            continue;
        }
        mask |= 1 << slot;
        f(slot, &entry[p0..p1]);
    }
    mask
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::vec::Vec;

    #[test]
    fn path_grammar_matches_the_guest() {
        let mut got: Vec<(u32, std::string::String)> = Vec::new();
        let s: Vec<u8> = b" 0 = /a/pad0 ;1=/b/pad1;;x=/c;2=;12=/d;1=/dup;3=/e/pad3 ".to_vec();
        let mask = parse_paths(&s, |slot, p| got.push((slot, std::string::String::from_utf8(p.to_vec()).unwrap())));
        assert_eq!(mask, 0b1011);
        assert_eq!(got, [(0, "/a/pad0".into()), (1, "/b/pad1".into()), (3, "/e/pad3".into())]);
        let w: Vec<u16> = "2=C:\\x".encode_utf16().collect();
        let mut wgot = Vec::new();
        assert_eq!(parse_paths(&w, |slot, p| wgot.push((slot, p.len()))), 0b100);
        assert_eq!(wgot, [(2, 4)]);
    }

    #[test]
    fn missed_taps_need_two_edges_and_released_ends() {
        let mut p = Pad::NEUTRAL;
        let seen = [0u32; BUTTONS];
        p.counts[B_A] = 2; // pressed and released
        p.counts[B_B] = 1; // pressed now
        p.counts[B_X] = 4;
        assert_eq!(p.missed_taps(&seen), (1 << B_A) | (1 << B_X));
        assert_eq!(p.pressed(), 1 << B_B);
    }
}
