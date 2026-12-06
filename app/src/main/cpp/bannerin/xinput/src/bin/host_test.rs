//! host_test - the BANNERIN-XInput reader (src/reader.rs, the exact code the DLL ships) on Linux.
//!
//! ```text
//! host_test unit                      the XInput mapping, the path grammar, keystrokes, the rumble
//!                                     send policy, the datagrams and the rumble port setting
//! host_test stress <pad file> <secs>  read a slot file while the feeder ("feeder stress") publishes
//!                                     as fast as it can, checking that no snapshot is torn or goes
//!                                     backwards and that the mapping of each one is exact
//! ```
//!
//! CI runs it on x86_64 and on aarch64 runners: on aarch64 the acquire loads and the two fences are
//! real ldar/dmb instructions, the same ones the arm64ec DLL executes.

use std::time::Instant;

use bannerin_xinput::logic::*;
use bannerin_xinput::reader::*;

struct T {
    checks: u32,
    fails: u32,
}

macro_rules! check {
    ($t:expr, $c:expr, $($arg:tt)*) => {{
        $t.checks += 1;
        if !($c) {
            $t.fails += 1;
            println!("FAIL {}:{}: {}", file!(), line!(), format!($($arg)*));
        }
    }};
}

fn words(pressed: u16, axes: [i32; AXES]) -> [u32; COPY_WORDS] {
    let mut w = [0u32; COPY_WORDS];
    w[W_FLAGS] = FLAG_CONNECTED;
    for b in 0..BUTTONS {
        w[W_COUNTS + b] = ((pressed >> b) & 1) as u32;
    }
    for a in 0..AXES {
        w[W_AXES + a] = axes[a] as u32;
    }
    w
}

fn unit() -> i32 {
    let mut t = T { checks: 0, fails: 0 };
    let zero = [0i32; AXES];

    // every canonical button reaches its XInput bit; Guide only with guide=true
    let want: [u16; BUTTONS] = [0x1000, 0x2000, 0x4000, 0x8000, 0x0100, 0x0200, 0x0020, 0x0010, 0x0400, 0x0040, 0x0080];
    for b in 0..BUTTONS {
        let w = words(1 << b, zero);
        let p = map(&w, pressed(&w), true);
        check!(t, p.buttons == want[b], "button {} -> {:04x}, want {:04x}", b, p.buttons, want[b]);
        let p = map(&w, pressed(&w), false);
        check!(t, p.buttons == if b == B_MODE { 0 } else { want[b] }, "button {} without guide -> {:04x}", b, p.buttons);
    }
    // parity: 3 edges = pressed, 4 = released
    let mut w = words(0, zero);
    w[W_COUNTS + B_A] = 3;
    w[W_COUNTS + B_B] = 4;
    check!(t, pressed(&w) == 1, "parity");

    // sticks: evdev +Y down -> XInput +Y up, with the -(-32768) clamp
    let w = words(0, [-32768, -32768, 32767, 32767, 255, 0, 0, 0]);
    let p = map(&w, 0, false);
    check!(t, p.lx == -32768 && p.ly == 32767 && p.rx == 32767 && p.ry == -32767, "sticks {} {} {} {}", p.lx, p.ly, p.rx, p.ry);
    check!(t, p.lt == 255 && p.rt == 0, "triggers {} {}", p.lt, p.rt);
    let w = words(0, [1, 1, -1, -1, 300, -5, 0, 0]);
    let p = map(&w, 0, false);
    check!(t, p.lx == 1 && p.ly == -1 && p.rx == -1 && p.ry == 1 && p.lt == 255 && p.rt == 0, "small values / trigger clamp");
    // out-of-range axis words (never written by the app) clamp like the C version's did
    let w = words(0, [i32::MAX, i32::MIN, i32::MIN, i32::MAX, i32::MIN, i32::MAX, 0, 0]);
    let p = map(&w, 0, false);
    check!(t, p.lx == 32767 && p.ly == 32767 && p.rx == -32768 && p.ry == -32768 && p.lt == 0 && p.rt == 255, "extreme values");

    // hats: HAT0X -1 left, +1 right; HAT0Y -1 up, +1 down
    let w = words(0, [0, 0, 0, 0, 0, 0, -1, -1]);
    let p = map(&w, 0, false);
    check!(t, p.buttons == (XI_DPAD_LEFT | XI_DPAD_UP), "hat up-left -> {:04x}", p.buttons);
    let w = words(0, [0, 0, 0, 0, 0, 0, 1, 1]);
    let p = map(&w, 0, false);
    check!(t, p.buttons == (XI_DPAD_RIGHT | XI_DPAD_DOWN), "hat down-right -> {:04x}", p.buttons);

    // missed taps: released then and now with >= 2 edges between
    let mut seen = [0u32; BUTTONS];
    let mut w = words(0, zero);
    w[W_COUNTS + B_X] = 2; // tapped once
    w[W_COUNTS + B_Y] = 1; // pressed now: not a missed tap
    w[W_COUNTS + B_A] = 4; // tapped twice
    check!(t, missed_taps(&w, &seen) == ((1 << B_X) | (1 << B_A)), "missed taps {:04x}", missed_taps(&w, &seen));
    seen[B_X] = 2;
    seen[B_A] = 4;
    check!(t, missed_taps(&w, &seen) == 0, "taps already seen are not reported again");
    seen[B_B] = 1; // was pressed
    w[W_COUNTS + B_B] = 4;
    check!(t, missed_taps(&w, &seen) == 0, "a release (and re-tap) of a held button is not a missed tap");
    seen[B_TL] = u32::MAX - 1; // the counters wrap
    w[W_COUNTS + B_TL] = 0;
    check!(t, missed_taps(&w, &seen) == 1 << B_TL, "a tap across the counter wrap");

    // FAKE_EVDEV_MEMFD_PATHS grammar (core/src/guest.rs parse_paths)
    let mut got: [String; 4] = Default::default();
    let m = parse_paths(" 0 = /a/pad0 ;1=/b;9=/c;0=/dup;2=;x=/y;; 3=/d/pad3".as_bytes(), |slot, p| {
        got[slot as usize] = String::from_utf8(p.to_vec()).unwrap()
    });
    check!(t, m == 0xb, "mask {:x}", m);
    check!(
        t,
        got[0] == "/a/pad0" && got[1] == "/b" && got[3] == "/d/pad3" && got[2].is_empty(),
        "paths '{}' '{}' '{}' '{}'",
        got[0],
        got[1],
        got[2],
        got[3]
    );
    check!(t, parse_paths(b"", |_, _| {}) == 0, "empty");
    let w16: Vec<u16> = "2=Z:\\x;1=/y\u{0}3=/z".encode_utf16().collect();
    let mut w16got = Vec::new();
    check!(t, parse_paths(&w16, |slot, p| w16got.push((slot, p.len()))) == 0b110, "UTF-16, stops at NUL");
    check!(t, w16got == [(2, 4), (1, 2)], "UTF-16 entries {:?}", w16got);

    // magic
    let mut tag = [0u8; 8];
    tag[..4].copy_from_slice(&MAGIC_LO.to_le_bytes());
    tag[4..].copy_from_slice(&MAGIC_HI.to_le_bytes());
    check!(t, &tag == b"BANNERIN", "magic words spell {:?}", tag);
    check!(t, CTL_MAGIC.to_le_bytes() == *b"BCTL", "control block magic");

    // keystrokes (XInputGetKeystroke): buttons lowest bit first, then sticks; release before press
    let mut k = KeyReader::new();
    let mut p = Pad { buttons: XI_A | XI_B, ..Pad::default() };
    let e1 = k.next(&p, 0).unwrap();
    let e2 = k.next(&p, 0).unwrap();
    check!(t, e1.virtual_key == 0x5800 && e1.flags == KEYSTROKE_KEYDOWN && e2.virtual_key == 0x5801, "A then B down");
    check!(t, k.next(&p, 0).is_none(), "no event without a change");
    p.buttons = XI_B;
    let e = k.next(&p, 2).unwrap();
    check!(t, e.virtual_key == 0x5800 && e.flags == KEYSTROKE_KEYUP && e.user_index == 2, "A up on user 2");
    p.lt = 31;
    check!(t, k.next(&p, 0).map(|e| e.virtual_key) == Some(0x5806), "left trigger above 30 is a key");
    p.lx = 20001;
    p.ly = 20001;
    let e = k.next(&p, 0).unwrap();
    check!(t, e.virtual_key == 0x5825 && e.flags == KEYSTROKE_KEYDOWN, "VK_PAD_LTHUMB_UPRIGHT down, got {:04x}", e.virtual_key);
    p.lx = -20001;
    let e = k.next(&p, 0).unwrap();
    check!(t, e.virtual_key == 0x5825 && e.flags == KEYSTROKE_KEYUP, "the old direction goes up first");
    let e = k.next(&p, 0).unwrap();
    check!(t, e.virtual_key == 0x5824 && e.flags == KEYSTROKE_KEYDOWN, "then the new one goes down");
    check!(t, thumb_key(0, -20001, VK_PAD_RTHUMB_BASE) == 0x5831 && thumb_key(20000, 0, VK_PAD_RTHUMB_BASE) == 0, "right stick keys");
    check!(t, core::mem::size_of::<Keystroke>() == 8, "XINPUT_KEYSTROKE is 8 bytes");

    // rumble send policy: a change at once (after 8 ms), a stop at once, a refresh every 1.5 s
    let mut r = Rumble::new();
    check!(t, r.due(true, 1000).is_none(), "nothing to send at rest");
    r.want_l = 40000;
    r.want_r = 20000;
    check!(t, r.due(true, 1000) == Some((40000, 20000)), "first rumble goes out");
    check!(t, r.due(true, 1001).is_none(), "the same value is not re-sent");
    r.want_l = 30000;
    check!(t, r.due(true, 1004).is_none(), "a change within 8 ms is held");
    check!(t, r.due(true, 1008) == Some((30000, 20000)), "a held change goes out after 8 ms");
    check!(t, r.due(true, 2507).is_none() && r.due(true, 2508) == Some((30000, 20000)), "refresh after 1.5 s");
    check!(t, r.due(false, 2509) == Some((0, 0)), "XInputEnable(FALSE) stops the motors at once");
    check!(t, r.due(false, 9000).is_none(), "a stopped motor is not refreshed");
    r.want_l = 0;
    r.want_r = 0;
    check!(t, r.due(true, 9001).is_none(), "zero after a stop sends nothing");

    // datagrams
    check!(t, rumble_packet(1, 0x1234, 0xabcd) == [14, b'B', b'X', b'R', b'1', 1, 0x34, 0x12, 0xcd, 0xab, 0xb8, 0x0b], "BXR1 datagram");
    let s = status_packet(2, 1, false, 0x0102_0304, 0x3, 0x0a0b_0c0d, 4);
    check!(
        t,
        s == [16, b'B', b'X', b'S', b'1', 2, 1, 0, 4, 3, 2, 1, 3, 0, 0, 0, 0x0d, 0x0c, 0x0b, 0x0a, 4],
        "BXS1 datagram {:?}",
        s
    );

    // BANNERIN_XINPUT_RUMBLE_PORT
    let port = |s: &str| parse_port(&s.encode_utf16().collect::<Vec<u16>>());
    check!(t, port("7947") == Some(7947) && port("65535") == Some(65535) && port("1") == Some(1), "valid ports");
    check!(t, port("0").is_none() && port("65536").is_none() && port("").is_none(), "out of range");
    check!(t, port("12a").is_none() && port(" 12").is_none() && port("-5").is_none() && port("6553599").is_none(), "malformed");

    println!("unit: {} checks, {} failed", t.checks, t.fails);
    if t.fails != 0 {
        1
    } else {
        0
    }
}

extern "C" {
    fn mmap(addr: *mut u8, len: usize, prot: i32, flags: i32, fd: i32, off: i64) -> *mut u8;
}

fn stress(path: &str, secs: f64) -> i32 {
    use std::os::unix::io::AsRawFd;
    let mut t = T { checks: 0, fails: 0 };
    let mut f = None;
    for _ in 0..500 {
        match std::fs::File::open(path) {
            Ok(x) => {
                f = Some(x);
                break;
            }
            Err(_) => std::thread::sleep(std::time::Duration::from_millis(10)),
        }
    }
    let Some(f) = f else {
        println!("{}: cannot open", path);
        return 2;
    };
    let base = unsafe { mmap(std::ptr::null_mut(), FILE_SIZE as usize, 1 /* PROT_READ */, 1 /* MAP_SHARED */, f.as_raw_fd(), 0) };
    drop(f);
    if base.is_null() || base as isize == -1 {
        println!("mmap failed");
        return 2;
    }
    let v = View(base);
    check!(t, v.valid(0), "not a valid slot-0 file");
    check!(t, !v.retired(), "retired");
    check!(t, v.instance() != 0, "instance 0");
    let mut w = [0u32; COPY_WORDS];
    let mut last = 0u32;
    let (mut ok, mut busy, mut torn, mut back, mut changes, mut mapped_bad) = (0u64, 0u64, 0u64, 0u64, 0u64, 0u64);
    let t0 = Instant::now();
    while t0.elapsed().as_secs_f64() < secs {
        for _ in 0..1000 {
            if !v.snapshot(&mut w, 64) {
                busy += 1;
                continue;
            }
            ok += 1;
            if ok > 1 && (w[W_PUB].wrapping_sub(last) as i32) < 0 {
                back += 1;
            }
            if w[W_PUB] != last {
                changes += 1;
            }
            last = w[W_PUB];
            if w[W_FLAGS] & FLAG_CONNECTED == 0 {
                continue; // before the feeder opened the slot
            }
            // the feeder derives every field from the low 16 bits of its counter (feeder/src/main.rs)
            let lx = axis(&w, A_LX);
            if lx == 0 && axis(&w, A_LY) == 0 {
                continue; // the neutral first publish
            }
            let low = (lx + 32768) as u32;
            let good = axis(&w, A_LY) == -1 - lx
                && axis(&w, A_RX) == lx
                && axis(&w, A_RY) == -1 - lx
                && axis(&w, A_LT) == (low & 0xff) as i32
                && axis(&w, A_RT) == 255 - (low & 0xff) as i32
                && axis(&w, A_HATX) == (low % 3) as i32 - 1
                && axis(&w, A_HATY) == ((low / 3) % 3) as i32 - 1
                && pressed(&w) == (low & 0x7ff) as u16;
            if !good {
                if torn < 5 {
                    println!(
                        "torn snapshot: pub {} lx {} ly {} lt {} buttons {:03x}",
                        w[W_PUB],
                        lx,
                        axis(&w, A_LY),
                        axis(&w, A_LT),
                        pressed(&w)
                    );
                }
                torn += 1;
                continue;
            }
            let p = map(&w, pressed(&w), true);
            let ly = -1 - lx;
            let ny = -ly;
            if p.lx as i32 != lx
                || p.ly as i32 != ny.min(32767)
                || p.rx as i32 != lx
                || p.lt as u32 != (low & 0xff)
                || p.rt as u32 != 255 - (low & 0xff)
            {
                mapped_bad += 1;
            }
        }
    }
    println!(
        "stress: {} snapshots ({} distinct publishes seen), {} overtaken, {} torn, {} backwards, {} mis-mapped",
        ok, changes, busy, torn, back, mapped_bad
    );
    check!(t, torn == 0, "{} torn snapshots", torn);
    check!(t, back == 0, "{} snapshots went backwards", back);
    check!(t, mapped_bad == 0, "{} snapshots mapped wrongly", mapped_bad);
    check!(t, ok > 100000, "only {} snapshots", ok);
    check!(t, changes > 1000, "the reader saw only {} publishes (is the mapping live?)", changes);
    check!(t, busy * 4 < ok, "overtaken too often ({} of {})", busy, ok + busy);
    println!("stress: {} checks, {} failed", t.checks, t.fails);
    if t.fails != 0 {
        1
    } else {
        0
    }
}

fn main() {
    let a: Vec<String> = std::env::args().collect();
    let code = if a.len() >= 2 && a[1] == "unit" {
        unit()
    } else if a.len() >= 4 && a[1] == "stress" {
        stress(&a[2], a[3].parse().unwrap_or(0.0))
    } else {
        eprintln!("usage: host_test unit | stress <pad file> <seconds>");
        2
    };
    std::process::exit(code);
}
