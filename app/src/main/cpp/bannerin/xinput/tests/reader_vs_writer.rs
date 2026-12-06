//! The DLL's slot reader (src/reader.rs) against the app's own writer engine (bannerin-core), on the
//! host: every snapshot it accepts must be one the writer published, buttons / taps / unplug must
//! read back, and the control block (XInput mode, flags, identity) must read back as the app wrote it.

use std::fs::File;
use std::os::unix::io::AsRawFd;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::thread;
use std::time::{Duration, Instant};

use bannerin_core::layout::Identity;
use bannerin_core::pad::PadInput;
use bannerin_core::writer::SlotWriter;
use bannerin_xinput::reader::*;

extern "C" {
    fn mmap(addr: *mut u8, len: usize, prot: i32, flags: i32, fd: i32, off: i64) -> *mut u8;
}

fn map_file(path: &std::path::Path) -> (File, View) {
    let f = File::open(path).expect("slot file");
    let p = unsafe { mmap(std::ptr::null_mut(), FILE_SIZE as usize, 1 /* PROT_READ */, 1 /* MAP_SHARED */, f.as_raw_fd(), 0) };
    assert!(!p.is_null() && p as isize != -1, "mmap");
    (f, View(p))
}

fn tmpdir(tag: &str) -> std::path::PathBuf {
    let d = std::env::temp_dir().join(format!("bxi-{tag}-{}", std::process::id()));
    std::fs::create_dir_all(&d).unwrap();
    d
}

fn snap(v: &View) -> [u32; COPY_WORDS] {
    let mut w = [0u32; COPY_WORDS];
    assert!(v.snapshot(&mut w, 64), "snapshot");
    w
}

#[test]
fn reader_sees_only_published_states_under_load() {
    let dir = tmpdir("stress");
    let mut w = Box::new(SlotWriter::new(0));
    w.prepare(dir.to_str().unwrap().as_bytes()).expect("prepare");
    w.open();
    let (_f, v) = map_file(&dir.join("pad0"));
    assert!(v.valid(0), "a live format-1 file for slot 0");
    assert!(!v.valid(1));
    assert!(!v.retired());
    assert_ne!(v.instance(), 0);
    let stop = Arc::new(AtomicBool::new(false));
    let s2 = stop.clone();
    let writer = thread::spawn(move || {
        let mut k: u32 = 0;
        while !s2.load(Ordering::Relaxed) {
            k = k.wrapping_add(1);
            let low = (k & 0x7fff) as i32;
            // every field derived from one counter: a torn read would break the relation
            w.set_pad(PadInput { buttons: 0, axes: [low, -low, low, -low, low & 0xff, 0, 0, 0] });
        }
        k
    });
    let t0 = Instant::now();
    let (mut ok, mut lapped, mut last) = (0u64, 0u64, 0u32);
    let mut words = [0u32; COPY_WORDS];
    while t0.elapsed() < Duration::from_secs(2) {
        if v.snapshot(&mut words, 64) {
            assert!(ok == 0 || words[W_PUB].wrapping_sub(last) as i32 >= 0, "went backwards");
            last = words[W_PUB];
            let low = axis(&words, A_LX);
            assert_eq!(axis(&words, A_LY), -low, "torn snapshot");
            assert_eq!(axis(&words, A_RX), low);
            assert_eq!(axis(&words, A_LT), low & 0xff);
            let p = map(&words, pressed(&words), false);
            assert_eq!(p.lx as i32, low);
            assert_eq!(p.ly as i32, low.min(32767));
            ok += 1;
        } else {
            lapped += 1;
        }
    }
    stop.store(true, Ordering::Relaxed);
    let published = writer.join().unwrap();
    println!("{ok} snapshots ({lapped} lapped) against {published} publishes");
    assert!(ok > 1000);
}

#[test]
fn buttons_taps_and_unplug_read_back() {
    let dir = tmpdir("buttons");
    let mut w = Box::new(SlotWriter::new(1));
    w.prepare(dir.to_str().unwrap().as_bytes()).expect("prepare");
    let (_f, v) = map_file(&dir.join("pad1"));
    assert!(v.valid(1));
    let s = snap(&v);
    assert_eq!(s[W_FLAGS] & FLAG_CONNECTED, 0, "prepared but not opened: no controller");
    w.open();
    let s = snap(&v);
    assert_ne!(s[W_FLAGS] & FLAG_CONNECTED, 0, "opened: connected");
    let seen: [u32; BUTTONS] = s[W_COUNTS..W_COUNTS + BUTTONS].try_into().unwrap();
    // A held, then X tapped (pressed and released) between two reads
    let a = 1u16 << B_A;
    let x = 1u16 << B_X;
    w.set_pad(PadInput { buttons: a, axes: [0; AXES] });
    w.set_pad(PadInput { buttons: a | x, axes: [0; AXES] });
    w.set_pad(PadInput { buttons: a, axes: [0; AXES] });
    let s = snap(&v);
    assert_eq!(pressed(&s), a);
    assert_eq!(missed_taps(&s, &seen), x, "the tap of X is visible to the next read");
    let p = map(&s, pressed(&s) | missed_taps(&s, &seen), true);
    assert_eq!(p.buttons, XI_A | XI_X);
    // Guide (BTN_MODE) only through GetStateEx
    w.set_pad(PadInput { buttons: 1 << B_MODE, axes: [0, 0, 0, 0, 0, 0, -1, 1] });
    let s = snap(&v);
    assert_eq!(map(&s, pressed(&s), true).buttons, XI_GUIDE | XI_DPAD_LEFT | XI_DPAD_DOWN);
    assert_eq!(map(&s, pressed(&s), false).buttons, XI_DPAD_LEFT | XI_DPAD_DOWN);
    w.unplug();
    let s = snap(&v);
    assert_eq!(s[W_FLAGS] & FLAG_CONNECTED, 0, "unplugged: not connected");
    w.release();
    assert!(v.retired(), "a released file reads as retired");
}

#[test]
fn control_block_reads_back() {
    let dir = tmpdir("ctl");
    let mut w = Box::new(SlotWriter::new(0));
    w.set_identity(Some(Identity::new(3, 0x054c, 0x09cc, 0x0100, b"dualshock4", b"Wireless Controller")));
    w.prepare(dir.to_str().unwrap().as_bytes()).expect("prepare");
    w.open();
    let (_f, v) = map_file(&dir.join("pad0"));
    assert!(v.ctl_present(), "the app's files carry a control block");
    let c = v.ctl_read(64).expect("control block");
    assert_ne!(c.id_flags & IDF_VALID, 0);
    assert_eq!((c.id_bus, c.id_vendor, c.id_product, c.id_version), (3, 0x054c, 0x09cc, 0x0100));
    assert_eq!((c.xi_mode, c.xi_flags), (XI_MODE_UNSET, 0));
    assert_eq!(c.gen, v.ctl_gen());
    let g = v.ctl_gen();
    w.set_session(0, 0, 0, XI_MODE_FORWARD, XIF_FORWARD_AVAILABLE | XIF_HIDDEN);
    assert_ne!(v.ctl_gen(), g, "a mode change bumps the gen");
    let c = v.ctl_read(64).unwrap();
    assert_eq!((c.xi_mode, c.xi_flags), (XI_MODE_FORWARD, XIF_FORWARD_AVAILABLE | XIF_HIDDEN));
    assert_eq!(c.gen, v.ctl_gen());
    w.set_identity(None);
    let c = v.ctl_read(64).unwrap();
    assert_eq!(c.id_flags & IDF_VALID, 0, "identity cleared");
    w.set_session(0, 0, 0, XI_MODE_DIRECT, XIF_FORWARD_AVAILABLE);
    let c = v.ctl_read(64).unwrap();
    assert_eq!((c.xi_mode, c.xi_flags), (XI_MODE_DIRECT, XIF_FORWARD_AVAILABLE));
}

#[test]
fn control_block_is_never_torn_under_load() {
    let dir = tmpdir("ctlstress");
    let mut w = Box::new(SlotWriter::new(0));
    w.prepare(dir.to_str().unwrap().as_bytes()).expect("prepare");
    w.open();
    let (_f, v) = map_file(&dir.join("pad0"));
    let stop = Arc::new(AtomicBool::new(false));
    let s2 = stop.clone();
    let writer = thread::spawn(move || {
        let mut k = 0u32;
        while !s2.load(Ordering::Relaxed) {
            k = k.wrapping_add(1);
            // mode and flags derived from one counter
            w.set_session(0, 0, 0, k % 3, (k % 3) ^ 3);
            // a short gap now and then, so readers also get through (the app writes rarely)
            if k % 4 == 0 {
                for _ in 0..2000 {
                    std::hint::spin_loop();
                }
            }
        }
        k
    });
    let t0 = Instant::now();
    let (mut ok, mut busy) = (0u64, 0u64);
    while t0.elapsed() < Duration::from_secs(1) {
        match v.ctl_read(64) {
            Some(c) => {
                assert!(c.gen == 0 || c.xi_flags == c.xi_mode ^ 3 || (c.xi_mode, c.xi_flags) == (0, 0), "torn control block {c:?}");
                ok += 1;
            }
            None => busy += 1,
        }
    }
    stop.store(true, Ordering::Relaxed);
    let n = writer.join().unwrap();
    println!("{ok} control reads ({busy} overtaken) against {n} writes");
    assert!(ok > 1000);
}
