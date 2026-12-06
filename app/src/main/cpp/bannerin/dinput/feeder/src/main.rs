//! bannerin-dinput-feeder: the app side of the BANNERIN-DInput CI test.
//!
//! ```text
//! bannerin-dinput-feeder script <slot dir> <control file>
//!     Slot 0: a connected pad (no identity: the generic pad, 1234:5678). Writes "<control file>.ready",
//!     then performs one scripted step whenever dinput_test.exe writes a new step number into the
//!     control file ("%08u %08u\n": n, 99999999 - n), until step 999. The states are the ones
//!     test/dinput_test.c expects (keep the two in step).
//! ```

use std::fs::{self, File};
use std::os::unix::fs::FileExt;
use std::thread;
use std::time::{Duration, Instant};

use bannerin_core::abi::*;
use bannerin_core::layout::{CTL_DINPUT_DIRECT, CTL_DINPUT_FORWARD, CTL_DI_FORWARD_AVAILABLE, CTL_FF_OFF, CTL_FF_ON, CTL_FF_UNSET};
use bannerin_core::pad::PadInput;
use bannerin_core::writer::SlotWriter;

fn pad(buttons: u16, axes: [i32; AXES]) -> PadInput {
    PadInput { buttons, axes }
}

fn b(i: usize) -> u16 {
    1 << i
}

fn read_step(f: &File) -> Option<u32> {
    let mut buf = [0u8; 18];
    let n = f.read_at(&mut buf, 0).ok()?;
    if n < 18 || buf[8] != b' ' || buf[17] != b'\n' {
        return None;
    }
    let s = std::str::from_utf8(&buf).ok()?;
    let a: u32 = s[0..8].parse().ok()?;
    let c: u32 = s[9..17].parse().ok()?;
    if a > 99_999_999 || 99_999_999 - a != c {
        return None;
    }
    Some(a)
}

fn script(dir: &str, ctl: &str) -> i32 {
    fs::create_dir_all(dir).expect("slot dir");
    let t0 = Instant::now();
    let log = |m: &str| println!("[feeder {:8.3} s] {m}", t0.elapsed().as_secs_f64());
    let mut w = Box::new(SlotWriter::new(0));
    w.prepare(dir.as_bytes()).expect("prepare slot 0");
    w.open();
    w.set_dinput_mode(CTL_DINPUT_DIRECT, CTL_DI_FORWARD_AVAILABLE);
    w.set_pad(PadInput::NEUTRAL);
    fs::write(ctl, b"").expect("control file");
    fs::write(format!("{ctl}.ready"), b"ready\n").expect("ready file");
    let f = File::open(ctl).expect("control file");
    log("slot 0 connected (neutral, generic pad); waiting for steps");
    let mut last = 0u32;
    loop {
        if t0.elapsed() > Duration::from_secs(180) {
            log("timed out waiting for step 999");
            return 1;
        }
        let n = match read_step(&f) {
            Some(n) if n != last => n,
            _ => {
                thread::sleep(Duration::from_micros(50));
                continue;
            }
        };
        last = n;
        match n {
            // S1: every axis off centre, the d-pad up-left, A and Start
            1 => {
                w.set_pad(pad(b(B_A) | b(B_START), [1000, -2000, 32767, -32768, 255, 10, -1, -1]));
            }
            // S2: the other corners, B, Back, Guide, both stick clicks, d-pad down-right
            2 => {
                w.set_pad(pad(b(B_B) | b(B_SELECT) | b(B_MODE) | b(B_THUMBL) | b(B_THUMBR), [-32768, 32767, 0, 1, 0, 128, 1, 1]));
            }
            // two taps of X that start and end between two polls, then a marker state
            3 => {
                w.set_pad(pad(b(B_X), [0; AXES]));
                w.set_pad(pad(0, [0; AXES]));
                w.set_pad(pad(b(B_X), [0; AXES]));
                w.set_pad(pad(0, [777, 0, 0, 0, 0, 0, 0, 0]));
            }
            4 => {
                w.set_dinput_mode(CTL_DINPUT_FORWARD, CTL_DI_FORWARD_AVAILABLE);
                w.set_pad(pad(b(B_Y), [5000, 0, 0, 0, 0, 0, 0, 0]));
            }
            5 => {
                w.set_dinput_mode(CTL_DINPUT_DIRECT, CTL_DI_FORWARD_AVAILABLE);
            }
            // S3: for the range / dead zone checks
            6 => {
                w.set_pad(pad(0, [3000, -12000, 20000, -300, 64, 200, 0, 1]));
            }
            // DirectInput vibration (ff_mode, taken when a device is opened) and the live switch
            // without a pad change, for the force-feedback part
            10 => w.set_ff_mode(CTL_FF_ON),
            11 => w.set_ff_mode(CTL_FF_OFF),
            12 => w.set_ff_mode(CTL_FF_UNSET),
            13 => w.set_dinput_mode(CTL_DINPUT_FORWARD, CTL_DI_FORWARD_AVAILABLE),
            14 => w.set_dinput_mode(CTL_DINPUT_DIRECT, CTL_DI_FORWARD_AVAILABLE),
            999 => {
                log("step 999: done");
                break;
            }
            _ => log(&format!("step {n}: unknown, ignored")),
        }
        log(&format!("step {n} published"));
    }
    0
}

fn main() {
    let a: Vec<String> = std::env::args().collect();
    let code = match (a.get(1).map(String::as_str), a.len()) {
        (Some("script"), 4) => script(&a[2], &a[3]),
        _ => {
            eprintln!("usage: {} script <slot dir> <control file>", a[0]);
            2
        }
    };
    std::process::exit(code);
}
