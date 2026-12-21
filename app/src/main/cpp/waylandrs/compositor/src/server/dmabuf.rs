//! zwp_linux_dmabuf_v1 (v4 + feedback, v5 when BANNER_WLRS_DMABUF_V5) - Classic compositor.c:2254-2567.

use std::os::fd::{AsFd, AsRawFd, FromRawFd, OwnedFd};
use std::sync::atomic::Ordering::Relaxed;
use std::sync::Mutex;

use wayland_protocols::wp::linux_dmabuf::zv1::server::{
    zwp_linux_buffer_params_v1::{self, ZwpLinuxBufferParamsV1},
    zwp_linux_dmabuf_feedback_v1::{self, ZwpLinuxDmabufFeedbackV1},
    zwp_linux_dmabuf_v1::{self, ZwpLinuxDmabufV1},
};
use wayland_server::{Client, DataInit, Dispatch, DisplayHandle, GlobalDispatch, New, Resource};

use super::surface::{BufData, DmaBuf, Owner};
use super::{color, Comp};
use crate::cfg;
use crate::present::{MOD_INVALID, MOD_LINEAR, MOD_QCOM_COMPRESSED};
use crate::slog;

pub const fn fourcc(a: u8, b: u8, c: u8, d: u8) -> u32 {
    (a as u32) | ((b as u32) << 8) | ((c as u32) << 16) | ((d as u32) << 24)
}
pub const DRM_ARGB8888: u32 = fourcc(b'A', b'R', b'2', b'4');
pub const DRM_XRGB8888: u32 = fourcc(b'X', b'R', b'2', b'4');
pub const DRM_ABGR8888: u32 = fourcc(b'A', b'B', b'2', b'4');
pub const DRM_XBGR8888: u32 = fourcc(b'X', b'B', b'2', b'4');
pub const DRM_ABGR2101010: u32 = fourcc(b'A', b'B', b'3', b'0');
pub const DRM_XBGR2101010: u32 = fourcc(b'X', b'B', b'3', b'0');
const NFMT_SDR: usize = 4;
const NMOD: usize = 4;
const FORMATS: [u32; 6] = [DRM_ARGB8888, DRM_XRGB8888, DRM_ABGR8888, DRM_XBGR8888, DRM_ABGR2101010, DRM_XBGR2101010];

pub fn dev_major(d: u64) -> u32 {
    (((d >> 32) & 0xffff_f000) | ((d >> 8) & 0x0000_0fff)) as u32
}
pub fn dev_minor(d: u64) -> u32 {
    (((d >> 12) & 0xffff_ff00) | (d & 0x0000_00ff)) as u32
}

#[derive(Default)]
pub struct DmabufState {
    pub ready: bool,
    pub rows: Vec<(u32, Vec<u64>)>,
    pub table: Option<OwnedFd>,
    pub table_size: u32,
    pub table_n: u16,
    pub main_device: u64,
}

pub fn init_globals(dh: &DisplayHandle) {
    let v = if cfg::switches().dmabuf_v5 { 5 } else { 4 };
    dh.create_global::<Comp, ZwpLinuxDmabufV1, ()>(v, ());
}

fn render_node() -> u64 {
    if cfg::NO_RENDER_NODE.load(Relaxed) {
        return 0;
    }
    for n in ["/dev/dri/renderD128", "/dev/dri/renderD129", "/dev/dri/card0"] {
        if let Ok(c) = std::ffi::CString::new(n) {
            // SAFETY: zeroed stat is a valid out struct.
            let mut st: libc::stat = unsafe { std::mem::zeroed() };
            // SAFETY: valid path and out pointer.
            if unsafe { libc::stat(c.as_ptr(), &mut st) } == 0 && (st.st_mode & libc::S_IFMT) == libc::S_IFCHR {
                return st.st_rdev as u64;
            }
        }
    }
    0
}

fn fourcc_str(f: u32) -> String {
    f.to_le_bytes().iter().map(|c| *c as char).collect()
}

pub fn build_formats(comp: &mut Comp) {
    let ubwc = cfg::UBWC.load(Relaxed);
    let nfmt = if color::hdr_open() { FORMATS.len() } else { NFMT_SDR };
    let mut rows = Vec::new();
    let mut line = String::new();
    let mut compressed = 0;
    for (f, fmt) in FORMATS.iter().take(nfmt).enumerate() {
        let got = comp.present.dmabuf_modifiers(*fmt, NMOD);
        let mut mods = vec![MOD_LINEAR];
        for m in got {
            if mods.len() >= NMOD - 1 {
                break;
            }
            if m == MOD_LINEAR || (m == MOD_QCOM_COMPRESSED && !ubwc) {
                continue;
            }
            mods.push(m);
            if m == MOD_QCOM_COMPRESSED {
                compressed += 1;
            }
        }
        mods.push(MOD_INVALID);
        if f > 0 {
            line.push_str(", ");
        }
        line.push_str(&fourcc_str(*fmt));
        for (i, m) in mods.iter().take(mods.len() - 1).enumerate() {
            line.push_str(if i > 0 { "+" } else { " " });
            line.push_str(&comp.present.modifier_name(*m));
        }
        rows.push((*fmt, mods));
    }
    slog!("dmabuf", "formats: {}{}", line, if !ubwc { " (BANNER_WAYLAND_UBWC=0: qcom_compressed not advertised)" } else { "" });
    if ubwc && compressed == 0 {
        slog!("dmabuf", "the compositor's driver ({}) reports no importable qcom_compressed layout: game swapchains stay linear", comp.present.gpu_name());
    }
    if nfmt > NFMT_SDR {
        let got = comp.present.dmabuf_modifiers(DRM_XBGR2101010, NMOD);
        let ubwc10 = got.contains(&MOD_QCOM_COMPRESSED);
        slog!("color", "10-bit dma-buf formats AB30/XB30 advertised for HDR10; the compositor's driver ({}) imports XB30 {}",
              comp.present.gpu_name(),
              if got.is_empty() { "with no layout it reports (copy path unlikely; display layer only)" }
              else if ubwc10 { "linear and UBWC" } else { "linear only (UBWC 10-bit frames: display layer only)" });
    }
    comp.dmabuf.rows = rows;
    comp.dmabuf.ready = true;
    build_feedback(comp);
}

fn build_feedback(comp: &mut Comp) {
    comp.dmabuf.main_device = render_node();
    let mut entries: Vec<u8> = Vec::new();
    let mut n = 0u16;
    for (fmt, mods) in &comp.dmabuf.rows {
        for m in mods {
            if *m == MOD_INVALID {
                continue;
            }
            entries.extend_from_slice(&fmt.to_ne_bytes());
            entries.extend_from_slice(&0u32.to_ne_bytes());
            entries.extend_from_slice(&m.to_ne_bytes());
            n += 1;
        }
    }
    if n == 0 {
        return;
    }
    let name = c"banner-dmabuf-formats";
    // SAFETY: memfd_create with a static NUL-terminated name.
    let fd = unsafe { libc::syscall(libc::SYS_memfd_create, name.as_ptr(), libc::MFD_CLOEXEC | libc::MFD_ALLOW_SEALING) } as i32;
    if fd < 0 {
        slog::logcat_e(&format!("dmabuf feedback: memfd_create failed ({})", std::io::Error::last_os_error()));
        return;
    }
    // SAFETY: fresh fd we own.
    let fd = unsafe { OwnedFd::from_raw_fd(fd) };
    // SAFETY: writing our buffer into our memfd.
    let w = unsafe { libc::write(fd.as_raw_fd(), entries.as_ptr() as *const libc::c_void, entries.len()) };
    if w != entries.len() as isize {
        slog::logcat_e(&format!("dmabuf feedback: could not write the format table ({})", std::io::Error::last_os_error()));
        return;
    }
    // SAFETY: plain fcntl on our fd.
    unsafe { libc::fcntl(fd.as_raw_fd(), libc::F_ADD_SEALS, libc::F_SEAL_SEAL | libc::F_SEAL_SHRINK | libc::F_SEAL_GROW | libc::F_SEAL_WRITE) };
    comp.dmabuf.table_size = entries.len() as u32;
    comp.dmabuf.table = Some(fd);
    comp.dmabuf.table_n = n;
    let d = comp.dmabuf.main_device;
    slog!("dmabuf", "feedback ready: {} format/modifier pairs, main device {}:{}", n, dev_major(d), dev_minor(d));
    if d == 0 {
        slog!("dmabuf", "{}: OpenGL games need Wayland layer versionCode 9 or newer, which runs OpenGL on the GPU without a DRM node; older layers show a black window",
              if cfg::NO_RENDER_NODE.load(Relaxed) { "no DRM device named (forced by BANNER_WAYLAND_NO_RENDER_NODE=1)" }
              else { "this device gives apps no display (DRM) device (/dev/dri)" });
    }
}

fn feedback_send(comp: &Comp, fb: &ZwpLinuxDmabufFeedbackV1) {
    let Some(table) = comp.dmabuf.table.as_ref() else {
        fb.done();
        return;
    };
    fb.format_table(table.as_fd(), comp.dmabuf.table_size);
    let dev = (comp.dmabuf.main_device as libc::dev_t).to_ne_bytes().to_vec();
    fb.main_device(dev.clone());
    fb.tranche_target_device(dev);
    let mut idx = Vec::with_capacity(comp.dmabuf.table_n as usize * 2);
    for i in 0..comp.dmabuf.table_n {
        idx.extend_from_slice(&i.to_ne_bytes());
    }
    fb.tranche_formats(idx);
    fb.tranche_flags(zwp_linux_dmabuf_feedback_v1::TrancheFlags::empty());
    fb.tranche_done();
    fb.done();
}

impl GlobalDispatch<ZwpLinuxDmabufV1, ()> for Comp {
    fn bind(comp: &mut Comp, _: &DisplayHandle, _: &Client, r: New<ZwpLinuxDmabufV1>, _: &(), di: &mut DataInit<'_, Comp>) {
        let res = di.init(r, ());
        if !comp.dmabuf.ready {
            build_formats(comp);
        }
        if res.version() >= 4 {
            return;
        }
        for (fmt, mods) in &comp.dmabuf.rows {
            res.format(*fmt);
            if res.version() >= 3 {
                for m in mods {
                    res.modifier(*fmt, (*m >> 32) as u32, *m as u32);
                }
            }
        }
    }
}

impl Dispatch<ZwpLinuxDmabufV1, ()> for Comp {
    fn request(comp: &mut Comp, client: &Client, _: &ZwpLinuxDmabufV1, req: zwp_linux_dmabuf_v1::Request, _: &(), _: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        match req {
            zwp_linux_dmabuf_v1::Request::CreateParams { params_id } => {
                di.init(params_id, Mutex::new(Params::default()));
            }
            zwp_linux_dmabuf_v1::Request::GetDefaultFeedback { id } => {
                if let Some(ci) = comp.clients.get_mut(&client.id()) {
                    ci.asked_feedback = true;
                }
                let fb = di.init(id, ());
                if !comp.dmabuf.ready {
                    build_formats(comp);
                }
                feedback_send(comp, &fb);
            }
            zwp_linux_dmabuf_v1::Request::GetSurfaceFeedback { id, .. } => {
                let fb = di.init(id, ());
                if !comp.dmabuf.ready {
                    build_formats(comp);
                }
                feedback_send(comp, &fb);
            }
            _ => {}
        }
    }
}

impl Dispatch<ZwpLinuxDmabufFeedbackV1, ()> for Comp {
    fn request(_: &mut Comp, _: &Client, _: &ZwpLinuxDmabufFeedbackV1, _: zwp_linux_dmabuf_feedback_v1::Request, _: &(), _: &DisplayHandle, _: &mut DataInit<'_, Comp>) {}
}

#[derive(Default)]
pub struct Params {
    fds: [Option<OwnedFd>; 4],
    offset: [u32; 4],
    stride: [u32; 4],
    modifier: [u64; 4],
    n_planes: usize,
}

fn create_buffer(comp: &mut Comp, client: &Client, p: &mut Params, w: i32, h: i32, format: u32) -> (DmaBuf, u32) {
    let n = p.n_planes;
    let mut fds = Vec::new();
    for i in 0..n {
        fds.push(p.fds[i].take());
    }
    if let Some(ci) = comp.clients.get_mut(&client.id()) {
        ci.dmabuf_buffers += 1;
    }
    let key = comp.bufs.new_key();
    (DmaBuf {
        fds, offsets: p.offset[..n].to_vec(), strides: p.stride[..n].to_vec(), width: w, height: h, format,
        modifier: p.modifier[0], img: None, import_failed: false, refs: 1, ahb: None, reading: 0, rel_pending: false,
        rel_owner: None, rel_surface: None, rel_since_ns: 0, owner: None, acquire: None,
    }, key)
}

impl Dispatch<ZwpLinuxBufferParamsV1, Mutex<Params>> for Comp {
    fn request(comp: &mut Comp, client: &Client, r: &ZwpLinuxBufferParamsV1, req: zwp_linux_buffer_params_v1::Request, data: &Mutex<Params>, dh: &DisplayHandle, di: &mut DataInit<'_, Comp>) {
        let Ok(mut p) = data.lock() else { return };
        match req {
            zwp_linux_buffer_params_v1::Request::Add { fd, plane_idx, offset, stride, modifier_hi, modifier_lo } => {
                let i = plane_idx as usize;
                if i >= 4 {
                    return;
                }
                p.fds[i] = Some(fd);
                p.offset[i] = offset;
                p.stride[i] = stride;
                p.modifier[i] = ((modifier_hi as u64) << 32) | modifier_lo as u64;
                if i + 1 > p.n_planes {
                    p.n_planes = i + 1;
                }
            }
            zwp_linux_buffer_params_v1::Request::Create { width, height, format, .. } => {
                let (mut b, key) = create_buffer(comp, client, &mut p, width, height, format);
                match client.create_resource::<wayland_server::protocol::wl_buffer::WlBuffer, BufData, Comp>(dh, 1, BufData::Dmabuf(key)) {
                    Ok(buf) => {
                        b.owner = Some(Owner::Wl(buf.clone()));
                        comp.bufs.dmabufs.insert(key, b);
                        r.created(&buf);
                    }
                    Err(_) => r.failed(),
                }
            }
            zwp_linux_buffer_params_v1::Request::CreateImmed { buffer_id, width, height, format, .. } => {
                let (mut b, key) = create_buffer(comp, client, &mut p, width, height, format);
                let buf = di.init(buffer_id, BufData::Dmabuf(key));
                b.owner = Some(Owner::Wl(buf));
                comp.bufs.dmabufs.insert(key, b);
            }
            _ => {}
        }
    }
}
