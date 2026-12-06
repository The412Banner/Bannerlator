//! The DLL's slot reader against the app's own writer engine (bannerin-core), on the host: every
//! snapshot it accepts must be one the writer published, and the control block must read back.

use std::fs::File;
use std::os::unix::io::AsRawFd;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::thread;
use std::time::{Duration, Instant};

use bannerin_core::layout::Identity;
use bannerin_core::pad::PadInput;
use bannerin_core::writer::SlotWriter;
use bannerin_dinput::slot::*;

fn map(path: &std::path::Path) -> (File, View) {
    let f = File::open(path).expect("slot file");
    let p = unsafe { libc_mmap(f.as_raw_fd()) };
    (f, View(p))
}

unsafe fn libc_mmap(fd: i32) -> *const u8 {
    extern "C" {
        fn mmap(addr: *mut u8, len: usize, prot: i32, flags: i32, fd: i32, off: i64) -> *mut u8;
    }
    let p = mmap(std::ptr::null_mut(), FILE_SIZE, 1 /* PROT_READ */, 1 /* MAP_SHARED */, fd, 0);
    assert!(!p.is_null() && p as isize != -1, "mmap");
    p
}

fn tmpdir(tag: &str) -> std::path::PathBuf {
    let d = std::env::temp_dir().join(format!("bdi-{tag}-{}", std::process::id()));
    std::fs::create_dir_all(&d).unwrap();
    d
}

#[test]
fn reader_sees_only_published_states_under_load() {
    let dir = tmpdir("stress");
    let mut w = Box::new(SlotWriter::new(0));
    w.prepare(dir.to_str().unwrap().as_bytes()).expect("prepare");
    w.open();
    let (_f, v) = map(&dir.join("pad0"));
    assert!(v.valid(0), "a live format-1 file for slot 0");
    assert!(!v.valid(1));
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
    let (mut ok, mut lapped) = (0u64, 0u64);
    let mut words = [0u32; COPY_WORDS];
    while t0.elapsed() < Duration::from_secs(2) {
        if v.snapshot(&mut words, SNAP_ATTEMPTS) {
            let p = Pad::from_words(&words);
            let low = p.axes[A_LX];
            assert_eq!(p.axes[A_LY], -low, "torn snapshot");
            assert_eq!(p.axes[A_RX], low);
            assert_eq!(p.axes[A_LT], low & 0xff);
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
fn control_block_identity_and_dinput_mode_read_back() {
    let dir = tmpdir("ctl");
    let mut w = Box::new(SlotWriter::new(2));
    w.set_identity(Some(Identity::new(3, 0x045e, 0x028e, 0x0110, b"xbox360", b"Xbox 360 Controller (2)")));
    w.prepare(dir.to_str().unwrap().as_bytes()).expect("prepare");
    w.open();
    let (_f, v) = map(&dir.join("pad2"));
    let c = v.ctl_read(CTL_ATTEMPTS).expect("control block");
    assert!(c.id_valid);
    assert_eq!((c.id_vendor, c.id_product, c.id_version), (0x045e, 0x028e, 0x0110));
    assert_eq!(c.key(), b"xbox360");
    assert_eq!(c.di_mode, DI_MODE_UNSET);
    let g = v.ctl_gen();
    w.set_dinput_mode(DI_MODE_FORWARD, 1);
    assert_ne!(v.ctl_gen(), g, "a mode change bumps the gen");
    let c = v.ctl_read(CTL_ATTEMPTS).unwrap();
    assert!(c.forward());
    assert_eq!(c.di_flags, 1);
    assert_eq!(c.ff_mode, 0, "ff_mode unset by default");
    w.set_ff_mode(bannerin_core::layout::CTL_FF_OFF);
    assert_eq!(v.ctl_read(CTL_ATTEMPTS).unwrap().ff_mode, bannerin_core::layout::CTL_FF_OFF);
    w.set_ff_mode(bannerin_core::layout::CTL_FF_ON);
    assert_eq!(v.ctl_read(CTL_ATTEMPTS).unwrap().ff_mode, bannerin_core::layout::CTL_FF_ON);
}
