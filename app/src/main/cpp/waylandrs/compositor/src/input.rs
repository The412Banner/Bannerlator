//! The scripted-test input FIFO `$XDG_RUNTIME_DIR/test-input` (scene coordinates):
//! move/click/rclick/dclick/down/up/rdown/rup X Y, rel DX DY, key/keydown/keyup CODE.

use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};

use crate::server::{seat, Comp, BTN_LEFT, BTN_RIGHT};
use crate::slog;

pub fn open_test_fifo(rt: &str) -> Option<OwnedFd> {
    if rt.is_empty() {
        return None;
    }
    let path = format!("{rt}/test-input");
    let _ = std::fs::remove_file(&path);
    let c = std::ffi::CString::new(path).ok()?;
    // SAFETY: mkfifo/open with a NUL-terminated path; O_RDWR keeps a writer open ourselves, so a closing
    // test shell never leaves us at EOF.
    unsafe {
        if libc::mkfifo(c.as_ptr(), 0o600) != 0 {
            return None;
        }
        let fd = libc::open(c.as_ptr(), libc::O_RDWR | libc::O_NONBLOCK | libc::O_CLOEXEC);
        if fd < 0 { None } else { Some(OwnedFd::from_raw_fd(fd)) }
    }
}

/// Read what is there; complete lines come back, lines over 511 bytes are dropped.
pub fn read_test_lines(fd: &OwnedFd, buf: &mut Vec<u8>) -> Vec<String> {
    let mut tmp = [0u8; 512];
    loop {
        // SAFETY: reading into a local buffer from our non-blocking fd.
        let n = unsafe { libc::read(fd.as_raw_fd(), tmp.as_mut_ptr() as *mut libc::c_void, tmp.len()) };
        if n <= 0 {
            break;
        }
        buf.extend_from_slice(&tmp[..n as usize]);
    }
    let mut out = Vec::new();
    while let Some(p) = buf.iter().position(|b| *b == b'\n') {
        let line: Vec<u8> = buf.drain(..=p).collect();
        if line.len() <= 512 {
            out.push(String::from_utf8_lossy(&line[..line.len() - 1]).trim().to_string());
        }
    }
    if buf.len() >= 511 {
        buf.clear();
    }
    out
}

pub fn test_input_line(comp: &mut Comp, line: &str) {
    let mut it = line.split_whitespace();
    let Some(cmd) = it.next() else { return };
    let Some(x) = it.next().and_then(|v| v.parse::<f64>().ok()) else { return };
    slog!("test", "input: {}", line);
    if cmd == "key" || cmd == "keydown" || cmd == "keyup" {
        let code = x as u32;
        if cmd != "keyup" {
            seat::key_event(comp, code, true);
        }
        if cmd != "keydown" {
            seat::key_event(comp, code, false);
        }
        return;
    }
    let Some(y) = it.next().and_then(|v| v.parse::<f64>().ok()) else { return };
    match cmd {
        "move" => seat::pointer_input(comp, x, y, false, 0, false),
        "rel" => seat::pointer_input(comp, x, y, true, 0, false),
        "down" => seat::pointer_input(comp, x, y, false, BTN_LEFT, true),
        "up" => seat::pointer_input(comp, x, y, false, BTN_LEFT, false),
        "rdown" => seat::pointer_input(comp, x, y, false, BTN_RIGHT, true),
        "rup" => seat::pointer_input(comp, x, y, false, BTN_RIGHT, false),
        "click" | "rclick" | "dclick" => {
            let b = if cmd.starts_with('r') { BTN_RIGHT } else { BTN_LEFT };
            let times = if cmd.starts_with('d') { 2 } else { 1 };
            seat::pointer_input(comp, x, y, false, 0, false);
            for _ in 0..times {
                seat::pointer_input(comp, x, y, false, b, true);
                seat::pointer_input(comp, x, y, false, b, false);
            }
        }
        _ => {}
    }
}
