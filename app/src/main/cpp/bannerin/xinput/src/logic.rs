//! The parts of the DLL that need no OS: XInputGetKeystroke's key mapping, the rumble send policy,
//! the rumble / status datagrams and the rumble port setting. The Windows side (src/win/) calls
//! these; the host tests check them on Linux.

use crate::reader::*;

// ---- keystrokes ------------------------------------------------------------------------------

pub const TRIGGER_THRESHOLD: u8 = 30;
pub const THUMB_KEY_THRESHOLD: i16 = 20000;
pub const KEYSTROKE_KEYDOWN: u16 = 0x0001;
pub const KEYSTROKE_KEYUP: u16 = 0x0002;

/// The virtual key of each bit of `key_mask`.
pub const KEY_VK: [u16; 16] = [
    0x5800, 0x5801, 0x5802, 0x5803, // VK_PAD_A B X Y
    0x5804, 0x5805, 0x5806, 0x5807, // RSHOULDER LSHOULDER LTRIGGER RTRIGGER
    0x5810, 0x5811, 0x5812, 0x5813, // DPAD_UP DOWN LEFT RIGHT
    0x5814, 0x5815, 0x5816, 0x5817, // START BACK LTHUMB_PRESS RTHUMB_PRESS
];
pub const VK_PAD_LTHUMB_BASE: u16 = 0x5820;
pub const VK_PAD_RTHUMB_BASE: u16 = 0x5830;

/// The keys a report holds down (bit order of KEY_VK).
pub fn key_mask(p: &Pad) -> u32 {
    let mut m = 0u32;
    let b = p.buttons;
    if b & XI_A != 0 {
        m |= 1 << 0;
    }
    if b & XI_B != 0 {
        m |= 1 << 1;
    }
    if b & XI_X != 0 {
        m |= 1 << 2;
    }
    if b & XI_Y != 0 {
        m |= 1 << 3;
    }
    if b & XI_RIGHT_SHOULDER != 0 {
        m |= 1 << 4;
    }
    if b & XI_LEFT_SHOULDER != 0 {
        m |= 1 << 5;
    }
    if p.lt > TRIGGER_THRESHOLD {
        m |= 1 << 6;
    }
    if p.rt > TRIGGER_THRESHOLD {
        m |= 1 << 7;
    }
    if b & XI_DPAD_UP != 0 {
        m |= 1 << 8;
    }
    if b & XI_DPAD_DOWN != 0 {
        m |= 1 << 9;
    }
    if b & XI_DPAD_LEFT != 0 {
        m |= 1 << 10;
    }
    if b & XI_DPAD_RIGHT != 0 {
        m |= 1 << 11;
    }
    if b & XI_START != 0 {
        m |= 1 << 12;
    }
    if b & XI_BACK != 0 {
        m |= 1 << 13;
    }
    if b & XI_LEFT_THUMB != 0 {
        m |= 1 << 14;
    }
    if b & XI_RIGHT_THUMB != 0 {
        m |= 1 << 15;
    }
    m
}

/// VK_PAD_xTHUMB_UP, DOWN, RIGHT, LEFT, UPLEFT, UPRIGHT, DOWNRIGHT, DOWNLEFT = base + 0..7; 0 = centred.
pub fn thumb_key(x: i16, y: i16, base: u16) -> u16 {
    let up = y > THUMB_KEY_THRESHOLD;
    let down = y < -THUMB_KEY_THRESHOLD;
    let right = x > THUMB_KEY_THRESHOLD;
    let left = x < -THUMB_KEY_THRESHOLD;
    if up && left {
        return base + 4;
    }
    if up && right {
        return base + 5;
    }
    if down && right {
        return base + 6;
    }
    if down && left {
        return base + 7;
    }
    if up {
        return base;
    }
    if down {
        return base + 1;
    }
    if right {
        return base + 2;
    }
    if left {
        return base + 3;
    }
    0
}

/// XINPUT_KEYSTROKE
#[repr(C)]
#[derive(Clone, Copy, Default, PartialEq, Eq, Debug)]
pub struct Keystroke {
    pub virtual_key: u16,
    pub unicode: u16,
    pub flags: u16,
    pub user_index: u8,
    pub hid_code: u8,
}

pub fn key_event(vk: u16, down: bool, idx: u32) -> Keystroke {
    Keystroke {
        virtual_key: vk,
        unicode: 0,
        flags: if down { KEYSTROKE_KEYDOWN } else { KEYSTROKE_KEYUP },
        user_index: idx as u8,
        hid_code: 0,
    }
}

/// One slot's XInputGetKeystroke reader: what it reported last.
#[derive(Clone, Copy, Default)]
pub struct KeyReader {
    pub mask: u32,
    pub ldir: u16,
    pub rdir: u16,
    pub valid: bool,
}

impl KeyReader {
    pub const fn new() -> KeyReader {
        KeyReader { mask: 0, ldir: 0, rdir: 0, valid: false }
    }

    /// The next key event for report `p` (the difference to what was reported), or None (ERROR_EMPTY).
    /// Buttons and triggers first (lowest bit first), then the left stick, then the right stick.
    pub fn next(&mut self, p: &Pad, idx: u32) -> Option<Keystroke> {
        if !self.valid {
            self.mask = 0;
            self.ldir = 0;
            self.rdir = 0;
            self.valid = true;
        }
        let cur = key_mask(p);
        let diff = cur ^ self.mask;
        let ld = thumb_key(p.lx, p.ly, VK_PAD_LTHUMB_BASE);
        let rd = thumb_key(p.rx, p.ry, VK_PAD_RTHUMB_BASE);
        if diff != 0 {
            let b = diff.trailing_zeros();
            self.mask ^= 1 << b;
            return Some(key_event(KEY_VK[b as usize], (cur >> b) & 1 != 0, idx));
        }
        if ld != self.ldir {
            return Some(if self.ldir != 0 {
                let k = key_event(self.ldir, false, idx);
                self.ldir = 0;
                k
            } else {
                self.ldir = ld;
                key_event(ld, true, idx)
            });
        }
        if rd != self.rdir {
            return Some(if self.rdir != 0 {
                let k = key_event(self.rdir, false, idx);
                self.rdir = 0;
                k
            } else {
                self.rdir = rd;
                key_event(rd, true, idx)
            });
        }
        None
    }
}

// ---- rumble ----------------------------------------------------------------------------------

pub const RUMBLE_CODE: u8 = 14;
pub const RUMBLE_PORT: u32 = 7947;
pub const RUMBLE_DURATION_MS: u32 = 3000;
pub const RUMBLE_REFRESH_MS: u64 = 1500;
pub const RUMBLE_MIN_GAP_MS: u64 = 8;
pub const STATUS_CODE: u8 = 16;

/// One slot's rumble: what the game wants and what the motors were last told.
#[derive(Clone, Copy, Default)]
pub struct Rumble {
    pub want_l: u16,
    pub want_r: u16,
    pub sent_l: u16,
    pub sent_r: u16,
    pub sent_at: u64,
    pub sent_valid: bool,
}

impl Rumble {
    pub const fn new() -> Rumble {
        Rumble { want_l: 0, want_r: 0, sent_l: 0, sent_r: 0, sent_at: 0, sent_valid: false }
    }

    /// Whether the motors should be told something now (`now` in ms, GetTickCount64), and what.
    /// Only changes are sent: a stop at once, other changes at most every 8 ms, plus a refresh every
    /// 1.5 s while a motor runs (the app's vibration is a one-shot of 3 s). `enabled` = XInputEnable.
    pub fn due(&mut self, enabled: bool, now: u64) -> Option<(u16, u16)> {
        let wl = if enabled { self.want_l } else { 0 };
        let wr = if enabled { self.want_r } else { 0 };
        let active = wl != 0 || wr != 0;
        if !self.sent_valid {
            if !active {
                return None;
            }
        } else if wl == self.sent_l && wr == self.sent_r {
            if !active || now.wrapping_sub(self.sent_at) < RUMBLE_REFRESH_MS {
                return None;
            }
        } else if active && now.wrapping_sub(self.sent_at) < RUMBLE_MIN_GAP_MS {
            return None;
        }
        self.sent_l = wl;
        self.sent_r = wr;
        self.sent_at = now;
        self.sent_valid = true;
        Some((wl, wr))
    }
}

/// The 12-byte rumble datagram: code 14, "BXR1", slot, low-frequency motor, high-frequency motor
/// (u16 LE each, the raw XInput values), duration ms (u16 LE).
pub fn rumble_packet(slot: u32, l: u16, r: u16) -> [u8; 12] {
    let d = RUMBLE_DURATION_MS;
    [
        RUMBLE_CODE,
        b'B',
        b'X',
        b'R',
        b'1',
        slot as u8,
        (l & 0xff) as u8,
        (l >> 8) as u8,
        (r & 0xff) as u8,
        (r >> 8) as u8,
        (d & 0xff) as u8,
        (d >> 8) as u8,
    ]
}

/// The 21-byte status datagram that tells the app a control change is applied: code 16, "BXS1",
/// requested mode, applied mode, ok, gen (u32 LE), flags (u32 LE), pid (u32 LE), build
/// (1 x86_64, 2 i386, 3 ARM64EC half of ARM64X, 4 ARM64 half).
pub fn status_packet(req_mode: u32, mode: u32, ok: bool, gen: u32, flags: u32, pid: u32, build: u8) -> [u8; 21] {
    let g = gen.to_le_bytes();
    let f = flags.to_le_bytes();
    let p = pid.to_le_bytes();
    [
        STATUS_CODE,
        b'B',
        b'X',
        b'S',
        b'1',
        req_mode as u8,
        mode as u8,
        ok as u8,
        g[0],
        g[1],
        g[2],
        g[3],
        f[0],
        f[1],
        f[2],
        f[3],
        p[0],
        p[1],
        p[2],
        p[3],
        build,
    ]
}

/// BANNERIN_XINPUT_RUMBLE_PORT: decimal digits only, 1..65535; anything else keeps the default.
/// `s` is the value without its NUL (the scan stops at an embedded NUL, as the C version's did).
pub fn parse_port<C: Copy + Into<u32>>(s: &[C]) -> Option<u32> {
    let mut v = 0u32;
    let mut i = 0usize;
    let at = |i: usize| -> u32 {
        match s.get(i) {
            Some(c) => (*c).into(),
            None => 0,
        }
    };
    while (b'0' as u32..=b'9' as u32).contains(&at(i)) && v < 65536 {
        v = v * 10 + (at(i) - b'0' as u32);
        i += 1;
    }
    if at(i) == 0 && v > 0 && v < 65536 {
        Some(v)
    } else {
        None
    }
}
