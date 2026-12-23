//! Own NPU upscaler (scaling mode 9): the picture goes through a small network on the Hexagon NPU
//! (npusr/npusr.c, `libbanner_npusr.so`), npu_x2.frag puts the result together.
//!
//! The NPU works between two GPU steps, so `run()` ends and submits the caller's command buffer, waits for
//! it, runs the network and starts the same command buffer again (its frame has not been submitted yet and
//! its first part is done, so the caller records on as if nothing happened). GPU and NPU share one buffer.
//!
//! Preparing a size (a second or so the first time) happens on a thread of its own; frames use SGSR HQ
//! until it is ready, and for the rest of the session when it failed.

use crate::gpu::{self, FxDevice, FxError, COLOR_LAYERS};
use crate::log::fx_log;
use crate::shaders as spv;
use ash::vk;
use std::sync::atomic::{AtomicU32, Ordering};
use std::sync::mpsc::{channel, Receiver, TryRecvError};
use std::sync::{Arc, Mutex};
use std::time::Instant;

/// What the network shares with the GPU.
#[derive(Clone, Copy, Debug)]
pub struct NpuInfo {
    /// AHardwareBuffer* (null = host memory given by the engine's `host_memory`, tests only).
    pub ahb: *mut std::ffi::c_void,
    pub in_off: u64,
    pub in_bytes: u64,
    pub out_off: u64,
    pub out_bytes: u64,
    pub detail_scale: f32,
}

/// One prepared size of the network.
pub trait NpuEngine: Send {
    fn info(&self) -> NpuInfo;
    /// Input is in the buffer; the result is there on return. Milliseconds on the NPU.
    fn run(&mut self, host: Option<&mut [u8]>) -> Result<f64, String>;
}

/// Opens the network for a picture size (any thread).
pub type NpuOpen = Arc<dyn Fn(i32, i32) -> Result<Box<dyn NpuEngine>, String> + Send + Sync>;

static OPEN: Mutex<Option<NpuOpen>> = Mutex::new(None);
/// Goes up with every `set_npu_open`: a size that could not run is tried again.
static OPEN_SERIAL: AtomicU32 = AtomicU32::new(0);

/// How to open the network; None = no NPU in this session.
pub fn set_npu_open(open: Option<NpuOpen>) {
    if let Ok(mut g) = OPEN.lock() {
        *g = open;
        OPEN_SERIAL.fetch_add(1, Ordering::Release);
    }
}

struct Shared {
    mem: vk::DeviceMemory,
    in_buf: vk::Buffer,
    out_buf: vk::Buffer,
    /// Host pointer of the whole memory (tests only).
    host: Option<(*mut u8, usize)>,
    pool: vk::DescriptorPool,
    ds: vk::DescriptorSet,
}

struct Ready {
    engine: Box<dyn NpuEngine>,
    info: NpuInfo,
    shared: Shared,
    size: (i32, i32),
}

enum State {
    Idle,
    Opening((i32, i32), Receiver<Result<Box<dyn NpuEngine>, String>>),
    Ready(Box<Ready>),
    /// This size cannot run (with the opener of that serial).
    Failed((i32, i32), u32),
}

#[derive(Default)]
struct Stats {
    frames: u32,
    npu_ms: f64,
    npu_max: f64,
    gpu_ms: f64,
    gpu_max: f64,
}

pub(crate) struct NpuPass {
    fxd: Arc<FxDevice>,
    pub dsl: vk::DescriptorSetLayout,
    fence: vk::Fence,
    state: State,
    stats: Stats,
    failed_runs: u32,
}

// SAFETY: raw pointers are the shared buffer's own (AHB / mapped memory); used from the one recording thread.
unsafe impl Send for NpuPass {}

impl NpuPass {
    pub fn new(fxd: Arc<FxDevice>) -> Result<Self, FxError> {
        let b = [vk::DescriptorSetLayoutBinding::default()
            .binding(0)
            .descriptor_type(vk::DescriptorType::STORAGE_BUFFER)
            .descriptor_count(1)
            .stage_flags(vk::ShaderStageFlags::FRAGMENT)];
        // SAFETY: valid create infos on a live device.
        unsafe {
            let dsl = fxd.device.create_descriptor_set_layout(&vk::DescriptorSetLayoutCreateInfo::default().bindings(&b), None)?;
            let fence = match fxd.device.create_fence(&vk::FenceCreateInfo::default(), None) {
                Ok(f) => f,
                Err(e) => {
                    fxd.device.destroy_descriptor_set_layout(dsl, None);
                    return Err(e.into());
                }
            };
            Ok(NpuPass { fxd, dsl, fence, state: State::Idle, stats: Stats::default(), failed_runs: 0 })
        }
    }

    /// The network is ready for this size (starts preparing it when not).
    pub fn ready(&mut self, w: i32, h: i32) -> bool {
        match &self.state {
            State::Ready(r) if r.size == (w, h) => return true,
            State::Failed(s, n) if *s == (w, h) && *n == OPEN_SERIAL.load(Ordering::Acquire) => return false,
            State::Opening(size, rx) => {
                let size = *size;
                let r = match rx.try_recv() {
                    Err(TryRecvError::Empty) => return false,
                    Err(TryRecvError::Disconnected) => Err("the preparing thread ended".to_string()),
                    Ok(r) => r,
                };
                self.state = match r.and_then(|e| self.finish(e, size)) {
                    Ok(r) => {
                        fx_log("effects", &format!("NPU upscaler ready for {}x{} -> {}x{}", size.0, size.1, size.0 * 2, size.1 * 2));
                        State::Ready(Box::new(r))
                    }
                    Err(e) => {
                        fx_log("error", &format!("NPU upscaler not available for {}x{} ({e}): SGSR HQ instead", size.0, size.1));
                        State::Failed(size, OPEN_SERIAL.load(Ordering::Acquire))
                    }
                };
                return matches!(&self.state, State::Ready(r) if r.size == (w, h));
            }
            _ => {}
        }
        self.drop_ready();
        let serial = OPEN_SERIAL.load(Ordering::Acquire);
        let open = OPEN.lock().ok().and_then(|g| g.clone());
        self.state = match open {
            None => {
                fx_log("effects", "NPU upscaler: the NPU is not set up (yet): SGSR HQ");
                State::Failed((w, h), serial)
            }
            Some(open) => {
                let (tx, rx) = channel();
                fx_log("effects", &format!("NPU upscaler: preparing {w}x{h}; SGSR HQ until it is ready"));
                match std::thread::Builder::new().name("npusr-open".into()).spawn(move || {
                    let _ = tx.send(open(w, h));
                }) {
                    Ok(_) => State::Opening((w, h), rx),
                    Err(_) => State::Failed((w, h), serial),
                }
            }
        };
        false
    }

    pub fn detail_scale(&self) -> f32 {
        if let State::Ready(r) = &self.state { r.info.detail_scale } else { 0.0 }
    }

    pub fn ds(&self) -> vk::DescriptorSet {
        if let State::Ready(r) = &self.state { r.shared.ds } else { vk::DescriptorSet::null() }
    }

    /// `img` (RGBA8, `w` x `h`, in `layout`, TRANSFER_SRC_OPTIMAL or GENERAL, readable by transfer) through the
    /// network. See the module docs for what happens to `cmd`. False = no result, but `cmd` records on.
    /// Err = `cmd` is unusable.
    pub fn run(&mut self, cmd: vk::CommandBuffer, img: vk::Image, layout: vk::ImageLayout, w: i32, h: i32) -> Result<bool, FxError> {
        let State::Ready(r) = &mut self.state else { return Ok(false) };
        let dev = &self.fxd.device;
        let t0 = Instant::now();
        // SAFETY: `cmd` records outside a render pass; image, buffers and fence are live. The command buffer is only
        // reset after its fence signalled.
        unsafe {
            let copy = vk::BufferImageCopy {
                buffer_offset: 0,
                buffer_row_length: 0,
                buffer_image_height: 0,
                image_subresource: COLOR_LAYERS,
                image_offset: vk::Offset3D::default(),
                image_extent: vk::Extent3D { width: w as u32, height: h as u32, depth: 1 },
            };
            dev.cmd_copy_image_to_buffer(cmd, img, layout, r.shared.in_buf, &[copy]);
            let b = vk::BufferMemoryBarrier::default()
                .src_access_mask(vk::AccessFlags::TRANSFER_WRITE)
                .dst_access_mask(vk::AccessFlags::HOST_READ)
                .src_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
                .dst_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
                .buffer(r.shared.in_buf)
                .size(vk::WHOLE_SIZE);
            dev.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::TRANSFER, vk::PipelineStageFlags::HOST, vk::DependencyFlags::empty(), &[], &[b], &[]);
            dev.end_command_buffer(cmd)?;
            dev.reset_fences(&[self.fence])?;
            let cmds = [cmd];
            dev.queue_submit(self.fxd.queue(), &[vk::SubmitInfo::default().command_buffers(&cmds)], self.fence)?;
            dev.wait_for_fences(&[self.fence], true, 2_000_000_000)?;
        }
        let gpu_ms = t0.elapsed().as_secs_f64() * 1000.0;
        let host = r.shared.host.map(|(p, n)| {
            // SAFETY: the mapping of the whole shared memory; the GPU is done with it.
            unsafe { std::slice::from_raw_parts_mut(p, n) }
        });
        let res = r.engine.run(host);
        // SAFETY: the command buffer finished (fence above).
        unsafe {
            dev.reset_command_buffer(cmd, vk::CommandBufferResetFlags::empty())?;
            dev.begin_command_buffer(cmd, &vk::CommandBufferBeginInfo::default().flags(vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT))?;
            let b = vk::BufferMemoryBarrier::default()
                .src_access_mask(vk::AccessFlags::HOST_WRITE)
                .dst_access_mask(vk::AccessFlags::SHADER_READ)
                .src_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
                .dst_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
                .buffer(r.shared.out_buf)
                .size(vk::WHOLE_SIZE);
            dev.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::HOST, vk::PipelineStageFlags::FRAGMENT_SHADER, vk::DependencyFlags::empty(), &[], &[b], &[]);
        }
        match res {
            Ok(ms) => {
                self.failed_runs = 0;
                let s = &mut self.stats;
                s.frames += 1;
                s.npu_ms += ms;
                s.npu_max = s.npu_max.max(ms);
                s.gpu_ms += gpu_ms;
                s.gpu_max = s.gpu_max.max(gpu_ms);
                if s.frames == 60 || s.frames >= 1200 {
                    let n = f64::from(s.frames);
                    fx_log("effects", &format!(
                        "NPU upscaler {w}x{h}: NPU {:.2} ms (max {:.2}), waiting for the GPU {:.2} ms (max {:.2}), {} frames",
                        s.npu_ms / n, s.npu_max, s.gpu_ms / n, s.gpu_max, s.frames));
                    if s.frames >= 1200 {
                        *s = Stats::default();
                    }
                }
                Ok(true)
            }
            Err(e) => {
                self.failed_runs += 1;
                if self.failed_runs >= 3 {
                    fx_log("error", &format!("NPU upscaler stopped ({e}): SGSR HQ instead"));
                    self.drop_ready();
                    self.state = State::Failed((w, h), OPEN_SERIAL.load(Ordering::Acquire));
                }
                Ok(false)
            }
        }
    }

    fn finish(&self, engine: Box<dyn NpuEngine>, size: (i32, i32)) -> Result<Ready, String> {
        let info = engine.info();
        let shared = share(&self.fxd, self.dsl, &info).map_err(|e| format!("shared GPU/NPU memory: {e}"))?;
        Ok(Ready { engine, info, shared, size })
    }

    /// The queue is idle on the shared buffer after a wait: the last frame's draw may still read it.
    fn drop_ready(&mut self) {
        if let State::Ready(r) = std::mem::replace(&mut self.state, State::Idle) {
            // SAFETY: our queue, used from this thread.
            unsafe {
                let _ = self.fxd.device.queue_wait_idle(self.fxd.queue());
            }
            r.shared.destroy(&self.fxd.device);
        }
    }

    /// Another scaling mode was picked: let go of the NPU.
    pub fn release(&mut self) {
        self.drop_ready();
        self.state = State::Idle;
        self.stats = Stats::default();
        self.failed_runs = 0;
    }

    pub fn destroy(&mut self) {
        self.drop_ready();
        // SAFETY: teardown, nothing pending.
        unsafe {
            self.fxd.device.destroy_fence(self.fence, None);
            self.fxd.device.destroy_descriptor_set_layout(self.dsl, None);
        }
    }
}

impl Shared {
    fn destroy(&self, dev: &ash::Device) {
        // SAFETY: no pending use (caller); null handles are ignored. Freeing the memory unmaps it.
        unsafe {
            dev.destroy_descriptor_pool(self.pool, None);
            dev.destroy_buffer(self.in_buf, None);
            dev.destroy_buffer(self.out_buf, None);
            dev.free_memory(self.mem, None);
        }
    }
}

fn share(fxd: &FxDevice, dsl: vk::DescriptorSetLayout, info: &NpuInfo) -> Result<Shared, FxError> {
    let dev = &fxd.device;
    let mut s = Shared {
        mem: vk::DeviceMemory::null(),
        in_buf: vk::Buffer::null(),
        out_buf: vk::Buffer::null(),
        host: None,
        pool: vk::DescriptorPool::null(),
        ds: vk::DescriptorSet::null(),
    };
    let r = (|| -> Result<(), FxError> {
        let ahb = !info.ahb.is_null();
        let buffer = |bytes: u64, usage: vk::BufferUsageFlags| -> Result<vk::Buffer, FxError> {
            let mut ext = vk::ExternalMemoryBufferCreateInfo::default()
                .handle_types(vk::ExternalMemoryHandleTypeFlags::ANDROID_HARDWARE_BUFFER_ANDROID);
            let mut ci = vk::BufferCreateInfo::default().size(bytes).usage(usage).sharing_mode(vk::SharingMode::EXCLUSIVE);
            if ahb {
                ci = ci.push_next(&mut ext);
            }
            // SAFETY: valid create info.
            Ok(unsafe { dev.create_buffer(&ci, None) }?)
        };
        s.in_buf = buffer(info.in_bytes, vk::BufferUsageFlags::TRANSFER_DST)?;
        s.out_buf = buffer(info.out_bytes, vk::BufferUsageFlags::STORAGE_BUFFER)?;
        // SAFETY: live buffers.
        let (ri, ro) = unsafe { (dev.get_buffer_memory_requirements(s.in_buf), dev.get_buffer_memory_requirements(s.out_buf)) };
        if !info.in_off.is_multiple_of(ri.alignment.max(1)) || !info.out_off.is_multiple_of(ro.alignment.max(1)) {
            return Err(FxError::Unavailable);
        }
        let need = (info.in_off + ri.size).max(info.out_off + ro.size);
        let bits = ri.memory_type_bits & ro.memory_type_bits;
        if ahb {
            let ext = fxd.ahb.as_ref().ok_or(FxError::Unavailable)?;
            let mut p = vk::AndroidHardwareBufferPropertiesANDROID::default();
            // SAFETY: the engine's live AHardwareBuffer; the extension is enabled (FxDevice::new).
            unsafe { ext.get_android_hardware_buffer_properties(info.ahb.cast(), &mut p) }?;
            if p.allocation_size < need {
                return Err(FxError::Unavailable);
            }
            let idx = fxd
                .memtype(p.memory_type_bits & bits, vk::MemoryPropertyFlags::DEVICE_LOCAL)
                .or_else(|| fxd.memtype(p.memory_type_bits, vk::MemoryPropertyFlags::DEVICE_LOCAL))
                .ok_or(FxError::Unavailable)?;
            let mut imp = vk::ImportAndroidHardwareBufferInfoANDROID::default().buffer(info.ahb.cast());
            let ai = vk::MemoryAllocateInfo::default().allocation_size(p.allocation_size).memory_type_index(idx).push_next(&mut imp);
            // SAFETY: importing takes its own reference on the buffer.
            s.mem = unsafe { dev.allocate_memory(&ai, None) }?;
        } else {
            let idx = fxd
                .memtype(bits, vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_COHERENT)
                .ok_or(FxError::Unavailable)?;
            // SAFETY: valid allocate info; mapped once, unmapped by freeing.
            unsafe {
                s.mem = dev.allocate_memory(&vk::MemoryAllocateInfo::default().allocation_size(need).memory_type_index(idx), None)?;
                s.host = Some((dev.map_memory(s.mem, 0, need, vk::MemoryMapFlags::empty())?.cast(), need as usize));
            }
        }
        // SAFETY: fresh buffers, offsets checked above.
        unsafe {
            dev.bind_buffer_memory(s.in_buf, s.mem, info.in_off)?;
            dev.bind_buffer_memory(s.out_buf, s.mem, info.out_off)?;
        }
        s.pool = gpu::descriptor_pool(dev, vk::DescriptorType::STORAGE_BUFFER, 1, false)?;
        let layouts = [dsl];
        // SAFETY: valid infos; fresh set.
        unsafe {
            s.ds = dev
                .allocate_descriptor_sets(&vk::DescriptorSetAllocateInfo::default().descriptor_pool(s.pool).set_layouts(&layouts))?
                .into_iter()
                .next()
                .ok_or(FxError::Unavailable)?;
            let bi = [vk::DescriptorBufferInfo { buffer: s.out_buf, offset: 0, range: vk::WHOLE_SIZE }];
            let wr = [vk::WriteDescriptorSet::default()
                .dst_set(s.ds)
                .dst_binding(0)
                .descriptor_type(vk::DescriptorType::STORAGE_BUFFER)
                .buffer_info(&bi)];
            dev.update_descriptor_sets(&wr, &[]);
        }
        Ok(())
    })();
    match r {
        Ok(()) => Ok(s),
        Err(e) => {
            s.destroy(dev);
            Err(e)
        }
    }
}

/// The pipeline that puts the result on the bilinear picture (set 0 = the image, set 1 = the buffer).
pub(crate) fn pipeline(
    dev: &ash::Device,
    vert: vk::ShaderModule,
    dsl_image: vk::DescriptorSetLayout,
    dsl_buffer: vk::DescriptorSetLayout,
    rp: vk::RenderPass,
    pc_size: u32,
) -> Result<(vk::PipelineLayout, vk::Pipeline), FxError> {
    let pl = gpu::pipeline_layout(dev, &[dsl_image, dsl_buffer], vk::ShaderStageFlags::VERTEX | vk::ShaderStageFlags::FRAGMENT, pc_size)?;
    let r = gpu::shader(dev, &spv::NPU_X2_FRAG).and_then(|frag| {
        let p = gpu::quad_pipeline(dev, vert, frag, pl, rp, None);
        // SAFETY: the module is only needed while the pipeline is built.
        unsafe { dev.destroy_shader_module(frag, None) };
        p
    });
    match r {
        Ok(p) => Ok((pl, p)),
        Err(e) => {
            // SAFETY: never used.
            unsafe { dev.destroy_pipeline_layout(pl, None) };
            Err(e)
        }
    }
}

#[cfg(target_os = "android")]
pub use lib::open_library;

/// `libbanner_npusr.so` (npusr/npusr.h).
#[cfg(target_os = "android")]
mod lib {
    use super::*;
    use std::ffi::{c_char, c_int, c_void, CStr, CString};

    #[repr(C)]
    #[derive(Clone, Copy)]
    struct Info {
        ahb: *mut c_void,
        ahb_bytes: u64,
        in_off: u64,
        in_bytes: u64,
        out_off: u64,
        out_bytes: u64,
        detail_scale: f32,
    }
    type Open = unsafe extern "C" fn(*const c_char, *const c_char, *const c_char, c_int, c_int, *const c_char) -> *mut c_void;
    type GetInfo = unsafe extern "C" fn(*const c_void, *mut Info);
    type Run = unsafe extern "C" fn(*mut c_void, c_int, *mut f64) -> c_int;
    type Close = unsafe extern "C" fn(*mut c_void);
    type Error = unsafe extern "C" fn() -> *const c_char;

    #[derive(Clone, Copy)]
    struct Fns {
        open: Open,
        info: GetInfo,
        run: Run,
        close: Close,
        error: Error,
    }

    struct Engine {
        f: Fns,
        h: *mut c_void,
        info: NpuInfo,
    }
    // SAFETY: the library takes one call at a time from any thread (its own lock); the handle is ours alone.
    unsafe impl Send for Engine {}

    impl NpuEngine for Engine {
        fn info(&self) -> NpuInfo {
            self.info
        }
        fn run(&mut self, _host: Option<&mut [u8]>) -> Result<f64, String> {
            let mut ms = 0.0;
            // SAFETY: live handle.
            if unsafe { (self.f.run)(self.h, 1, &mut ms) } == 1 { Ok(ms) } else { Err("the NPU run failed".into()) }
        }
    }
    impl Drop for Engine {
        fn drop(&mut self) {
            // SAFETY: live handle, closed once.
            unsafe { (self.f.close)(self.h) }
        }
    }

    fn load() -> Result<Fns, String> {
        // SAFETY: loading our own library by name and resolving its functions with their C signatures (npusr.h).
        unsafe {
            let lib = libc::dlopen(c"libbanner_npusr.so".as_ptr(), libc::RTLD_NOW | libc::RTLD_LOCAL);
            if lib.is_null() {
                return Err("libbanner_npusr.so is missing".into());
            }
            let sym = |n: &CStr| {
                let p = libc::dlsym(lib, n.as_ptr());
                if p.is_null() { Err(format!("{} is missing", n.to_string_lossy())) } else { Ok(p) }
            };
            Ok(Fns {
                open: std::mem::transmute::<*mut c_void, Open>(sym(c"npusr_open")?),
                info: std::mem::transmute::<*mut c_void, GetInfo>(sym(c"npusr_get_info")?),
                run: std::mem::transmute::<*mut c_void, Run>(sym(c"npusr_run")?),
                close: std::mem::transmute::<*mut c_void, Close>(sym(c"npusr_close")?),
                error: std::mem::transmute::<*mut c_void, Error>(sym(c"npusr_error")?),
            })
        }
    }

    /// Networks from the library: `data_dir` = the NeuralScale data folder, `model` = the .wpk file.
    pub fn open_library(data_dir: String, model: String, tag: String, power: String) -> NpuOpen {
        Arc::new(move |w, h| {
            let f = load()?;
            let c = |s: &str| CString::new(s).map_err(|_| "bad path".to_string());
            let (d, m, t, p) = (c(&data_dir)?, c(&model)?, c(&tag)?, c(&power)?);
            // SAFETY: NUL-terminated strings, live for the call.
            let h_ = unsafe { (f.open)(d.as_ptr(), m.as_ptr(), t.as_ptr(), w, h, p.as_ptr()) };
            if h_.is_null() {
                // SAFETY: a static NUL-terminated buffer of the library.
                return Err(unsafe { CStr::from_ptr((f.error)()) }.to_string_lossy().into_owned());
            }
            let mut i = Info { ahb: std::ptr::null_mut(), ahb_bytes: 0, in_off: 0, in_bytes: 0, out_off: 0, out_bytes: 0, detail_scale: 0.0 };
            // SAFETY: live handle, matching struct.
            unsafe { (f.info)(h_, &mut i) };
            let e = Engine { f, h: h_, info: NpuInfo { ahb: i.ahb, in_off: i.in_off, in_bytes: i.in_bytes, out_off: i.out_off, out_bytes: i.out_bytes, detail_scale: i.detail_scale } };
            if i.ahb.is_null() {
                return Err("no memory the GPU and the NPU can share".into());
            }
            Ok(Box::new(e) as Box<dyn NpuEngine>)
        })
    }
}
