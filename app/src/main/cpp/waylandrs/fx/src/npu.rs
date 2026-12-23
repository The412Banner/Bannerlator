//! Own NPU upscaler (scaling modes 9 and 10: the smooth and the crisp network): the picture goes through a small network on the Hexagon NPU
//! (npusr/npusr.c, `libbanner_npusr.so`), npu_x2.frag puts the result together.
//!
//! The frame being recorded hands its picture over: a copy into memory the GPU and the NPU share, one copy to
//! draw from later, then a GPU event. A worker thread waits for that event and runs the network. The frame
//! itself shows the newest picture that is ready, so nothing here waits for the GPU or the NPU; what is shown
//! is one refresh behind. When a result is ready and no new frame comes, `news()` asks for a redraw.
//!
//! Preparing a size (a second or so the first time) happens on a thread of its own; frames use SGSR HQ
//! until the first result, and for the rest of the session when it failed.

use crate::gpu::{self, Clock, FxDevice, FxError, COLOR_LAYERS};
use crate::log::fx_log;
use crate::shaders as spv;
use ash::vk;
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering};
use std::sync::mpsc::{channel, Receiver, Sender, TryRecvError};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

/// What the network shares with the GPU.
#[derive(Clone, Copy, Debug)]
pub struct NpuInfo {
    /// AHardwareBuffer* (null = host memory, tests only).
    pub ahb: *mut std::ffi::c_void,
    /// Slot 0; slot k is k * slot_bytes further.
    pub in_off: u64,
    pub in_bytes: u64,
    pub out_off: u64,
    pub out_bytes: u64,
    pub slot_bytes: u64,
    pub slots: usize,
    pub detail_scale: f32,
}

/// One prepared size of the network.
pub trait NpuEngine: Send {
    fn info(&self) -> NpuInfo;
    /// The slot's input is in the buffer; its result is there on return. Milliseconds on the NPU.
    /// `host` = the slot's memory (tests only).
    fn run(&mut self, slot: usize, host: Option<&mut [u8]>) -> Result<f64, String>;
}

/// Picture width and height, and which network (0 = smooth, 1 = crisp).
pub type NpuSize = (i32, i32, i32);

/// Opens the network for a picture size (any thread).
pub type NpuOpen = Arc<dyn Fn(NpuSize) -> Result<Box<dyn NpuEngine>, String> + Send + Sync>;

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

/// A frame's picture that never reached the GPU (its command buffer was dropped) is given up after this.
const LOST_MS: u64 = 500;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum Use {
    Free,
    /// On its way: recorded in this frame, then on the GPU and the NPU.
    Busy,
    /// The result of picture `serial`.
    Done(u64),
    /// Last drawn in this frame; free once the GPU is past it.
    Retiring(u64),
}

struct Slot {
    in_buf: vk::Buffer,
    out_buf: vk::Buffer,
    out_view: vk::BufferView,
    img: vk::Image,
    img_mem: vk::DeviceMemory,
    view: vk::ImageView,
    ds: vk::DescriptorSet,
    event: vk::Event,
    used: Use,
}

struct Shared {
    mem: vk::DeviceMemory,
    host: Option<HostMem>,
    pool: vk::DescriptorPool,
    slots: Vec<Slot>,
}

/// The mapped memory (tests only).
#[derive(Clone, Copy)]
struct HostMem(*mut u8);
// SAFETY: a plain mapping; each slot is touched by one side at a time (GPU event / channel order).
unsafe impl Send for HostMem {}

struct Job {
    slot: usize,
    serial: u64,
    event: vk::Event,
}
struct Answer {
    slot: usize,
    serial: u64,
    /// (NPU ms, ms from recording until the NPU started).
    res: Result<(f64, f64), String>,
}

struct Ready {
    info: NpuInfo,
    shared: Shared,
    size: NpuSize,
    jobs: Option<Sender<Job>>,
    answers: Receiver<Answer>,
    worker: Option<std::thread::JoinHandle<()>>,
    quit: Arc<AtomicBool>,
    /// Serial of the newest finished picture (worker -> `news`).
    newest: Arc<AtomicU64>,
    serial: u64,
    /// The slot on screen.
    shown: Option<(usize, u64)>,
}

enum State {
    Idle,
    /// The flag goes up when the answer is there.
    Opening(NpuSize, Receiver<Result<Box<dyn NpuEngine>, String>>, Arc<AtomicBool>),
    Ready(Box<Ready>),
    /// This size cannot run (with the opener of that serial).
    Failed(NpuSize, u32),
}

#[derive(Default)]
struct Stats {
    frames: u32,
    skipped: u32,
    npu_ms: f64,
    npu_max: f64,
    wait_ms: f64,
    wait_max: f64,
}

pub(crate) struct NpuPass {
    fxd: Arc<FxDevice>,
    pub dsl: vk::DescriptorSetLayout,
    sampler: vk::Sampler,
    state: State,
    stats: Stats,
    failed_runs: u32,
    /// The next `step` only redraws: its picture was handed over before.
    redraw: bool,
}

/// What to draw: set 0 = the picture and the network's answer, both of the same moment.
#[derive(Clone, Copy)]
pub(crate) struct NpuDraw {
    pub ds: vk::DescriptorSet,
    pub detail_scale: f32,
}

impl NpuPass {
    pub fn new(fxd: Arc<FxDevice>) -> Result<Self, FxError> {
        let bind = |n: u32, t: vk::DescriptorType| {
            vk::DescriptorSetLayoutBinding::default().binding(n).descriptor_type(t).descriptor_count(1).stage_flags(vk::ShaderStageFlags::FRAGMENT)
        };
        let b = [bind(0, vk::DescriptorType::COMBINED_IMAGE_SAMPLER), bind(1, vk::DescriptorType::UNIFORM_TEXEL_BUFFER)];
        // SAFETY: valid create infos on a live device.
        let dsl = unsafe { fxd.device.create_descriptor_set_layout(&vk::DescriptorSetLayoutCreateInfo::default().bindings(&b), None)? };
        match gpu::sampler(&fxd.device, vk::Filter::LINEAR) {
            Ok(sampler) => Ok(NpuPass { fxd, dsl, sampler, state: State::Idle, stats: Stats::default(), failed_runs: 0, redraw: false }),
            Err(e) => {
                // SAFETY: never used.
                unsafe { fxd.device.destroy_descriptor_set_layout(dsl, None) };
                Err(e)
            }
        }
    }

    /// The network is ready for this size (starts preparing it when not).
    fn ready(&mut self, want: NpuSize) -> bool {
        let (w, h, _) = want;
        match &self.state {
            State::Ready(r) if r.size == want => return true,
            State::Failed(s, n) if *s == want && *n == OPEN_SERIAL.load(Ordering::Acquire) => return false,
            State::Opening(size, rx, _) => {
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
                return matches!(&self.state, State::Ready(r) if r.size == want);
            }
            _ => {}
        }
        self.drop_ready();
        let serial = OPEN_SERIAL.load(Ordering::Acquire);
        let open = OPEN.lock().ok().and_then(|g| g.clone());
        self.state = match open {
            None => {
                fx_log("effects", "NPU upscaler: the NPU is not set up (yet): SGSR HQ");
                State::Failed(want, serial)
            }
            Some(open) => {
                let (tx, rx) = channel();
                let there = Arc::new(AtomicBool::new(false));
                let up = there.clone();
                fx_log("effects", &format!("NPU upscaler: preparing {w}x{h}; SGSR HQ until it is ready"));
                match std::thread::Builder::new().name("npusr-open".into()).spawn(move || {
                    let _ = tx.send(open(want));
                    up.store(true, Ordering::Release);
                }) {
                    Ok(_) => State::Opening(want, rx, there),
                    Err(_) => State::Failed(want, serial),
                }
            }
        };
        false
    }

    /// A result newer than the picture on screen is ready.
    pub fn news(&self) -> bool {
        matches!(&self.state, State::Ready(r) if r.newest.load(Ordering::Acquire) > r.shown.map_or(0, |s| s.1))
    }

    /// The network just got ready (or cannot run): a still picture has to be drawn again to use it.
    pub fn opened(&self) -> bool {
        matches!(&self.state, State::Opening(_, _, there) if there.load(Ordering::Acquire))
    }

    /// The next frame only redraws (nothing new in the scene), or not after all.
    pub fn redraw_only(&mut self, on: bool) {
        self.redraw = on;
    }

    /// `img` (RGBA8, `w` x `h`, in `layout`: TRANSFER_SRC_OPTIMAL or GENERAL, readable by transfer) goes to the network;
    /// returns the newest picture that is ready (None = none yet).
    pub fn step(&mut self, cmd: vk::CommandBuffer, img: vk::Image, layout: vk::ImageLayout, size: NpuSize, clock: &Clock) -> Option<NpuDraw> {
        let (w, h, _) = size;
        let redraw = std::mem::take(&mut self.redraw);
        if !self.ready(size) {
            return None;
        }
        self.collect(clock);
        let State::Ready(r) = &mut self.state else { return None };
        if !redraw {
            self.stats.frames += 1;
            match r.shared.slots.iter().position(|s| s.used == Use::Free) {
                None => self.stats.skipped += 1,
                Some(i) => {
                    r.serial += 1;
                    hand_over(&self.fxd.device, cmd, &r.shared.slots[i], img, layout, w, h);
                    let job = Job { slot: i, serial: r.serial, event: r.shared.slots[i].event };
                    if r.jobs.as_ref().is_some_and(|t| t.send(job).is_ok()) {
                        r.shared.slots[i].used = Use::Busy;
                    }
                }
            }
        }
        r.shown.map(|(i, _)| NpuDraw { ds: r.shared.slots[i].ds, detail_scale: r.info.detail_scale })
    }

    /// Takes the worker's answers: the newest result becomes the shown one, slots the GPU is done with become free.
    fn collect(&mut self, clock: &Clock) {
        let State::Ready(r) = &mut self.state else { return };
        let mut stop = None;
        while let Ok(a) = r.answers.try_recv() {
            match a.res {
                Ok((ms, wait)) => {
                    self.failed_runs = 0;
                    r.shared.slots[a.slot].used = Use::Done(a.serial);
                    let s = &mut self.stats;
                    s.npu_ms += ms;
                    s.npu_max = s.npu_max.max(ms);
                    s.wait_ms += wait;
                    s.wait_max = s.wait_max.max(wait);
                }
                Err(e) => {
                    r.shared.slots[a.slot].used = Use::Retiring(clock.frame);
                    self.failed_runs += 1;
                    if self.failed_runs >= 5 {
                        stop = Some(e);
                    }
                }
            }
        }
        let best = r.shared.slots.iter().enumerate().filter_map(|(i, s)| if let Use::Done(n) = s.used { Some((i, n)) } else { None }).max_by_key(|b| b.1);
        if let Some(best) = best {
            if r.shown.is_none_or(|s| best.1 > s.1) {
                r.shown = Some(best);
            }
        }
        let shown = r.shown.map(|s| s.0);
        for (i, s) in r.shared.slots.iter_mut().enumerate() {
            match s.used {
                // Drawn in the frame before this one at the latest.
                Use::Done(_) if Some(i) != shown => s.used = Use::Retiring(clock.frame.saturating_sub(1)),
                Use::Retiring(f) if clock.idle(f) => s.used = Use::Free,
                _ => {}
            }
        }
        let n = self.stats.frames;
        if n == 60 || n >= 1200 {
            let s = &mut self.stats;
            let k = f64::from((n - s.skipped).max(1));
            fx_log("effects", &format!(
                "NPU upscaler {}x{}: NPU {:.2} ms (max {:.2}), {:.2} ms until the picture is there (max {:.2}), {} frames, {} left out",
                r.size.0, r.size.1, s.npu_ms / k, s.npu_max, s.wait_ms / k, s.wait_max, n, s.skipped));
            if n >= 1200 {
                *s = Stats::default();
            } else {
                s.frames += 1; // said once
            }
        }
        if let Some(e) = stop {
            fx_log("error", &format!("NPU upscaler stopped ({e}): SGSR HQ instead"));
            let size = r.size;
            self.drop_ready();
            self.state = State::Failed(size, OPEN_SERIAL.load(Ordering::Acquire));
        }
    }

    fn finish(&self, engine: Box<dyn NpuEngine>, size: NpuSize) -> Result<Ready, String> {
        let info = engine.info();
        let shared = share(&self.fxd, self.dsl, self.sampler, &info, (size.0, size.1)).map_err(|e| format!("shared GPU/NPU memory: {e}"))?;
        let (jobs, job_rx) = channel();
        let (answer_tx, answers) = channel();
        let quit = Arc::new(AtomicBool::new(false));
        let newest = Arc::new(AtomicU64::new(0));
        let w = Worker { dev: self.fxd.device.clone(), engine, host: shared.host, slot_bytes: info.slot_bytes as usize, quit: quit.clone(), newest: newest.clone() };
        let worker = std::thread::Builder::new().name("npusr".into()).spawn(move || w.run(&job_rx, &answer_tx));
        let worker = match worker {
            Ok(t) => t,
            Err(e) => {
                shared.destroy(&self.fxd.device);
                return Err(e.to_string());
            }
        };
        Ok(Ready { info, shared, size, jobs: Some(jobs), answers, worker: Some(worker), quit, newest, serial: 0, shown: None })
    }

    /// Ends the worker, then waits for the queue: the last frames may still use the slots.
    fn drop_ready(&mut self) {
        if let State::Ready(mut r) = std::mem::replace(&mut self.state, State::Idle) {
            r.quit.store(true, Ordering::Release);
            r.jobs = None;
            if let Some(t) = r.worker.take() {
                let _ = t.join();
            }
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
        self.redraw = false;
    }

    pub fn destroy(&mut self) {
        self.drop_ready();
        // SAFETY: teardown, nothing pending.
        unsafe {
            self.fxd.device.destroy_sampler(self.sampler, None);
            self.fxd.device.destroy_descriptor_set_layout(self.dsl, None);
        }
    }
}

struct Worker {
    dev: ash::Device,
    engine: Box<dyn NpuEngine>,
    host: Option<HostMem>,
    slot_bytes: usize,
    quit: Arc<AtomicBool>,
    newest: Arc<AtomicU64>,
}

impl Worker {
    fn run(mut self, jobs: &Receiver<Job>, answers: &Sender<Answer>) {
        while let Ok(j) = jobs.recv() {
            let t0 = Instant::now();
            let res = self.wait(j.event, t0).and_then(|()| {
                let waited = t0.elapsed().as_secs_f64() * 1000.0;
                let host = self.host.map(|m| {
                    // SAFETY: this slot's part of the mapping; the GPU is done with it (event) and the recording thread leaves
                    // it alone until the answer.
                    unsafe { std::slice::from_raw_parts_mut(m.0.add(j.slot * self.slot_bytes), self.slot_bytes) }
                });
                self.engine.run(j.slot, host).map(|ms| (ms, waited))
            });
            if self.quit.load(Ordering::Acquire) {
                return;
            }
            let ok = res.is_ok();
            if answers.send(Answer { slot: j.slot, serial: j.serial, res }).is_err() {
                return;
            }
            if ok {
                self.newest.store(j.serial, Ordering::Release);
            }
        }
    }

    /// Until the GPU has copied the picture. Vulkan has no blocking wait for an event: short sleeps.
    fn wait(&self, event: vk::Event, t0: Instant) -> Result<(), String> {
        loop {
            // SAFETY: a live event of our own.
            match unsafe { self.dev.get_event_status(event) } {
                Ok(true) => return Ok(()),
                Ok(false) => {}
                Err(e) => return Err(format!("GPU event: {e}")),
            }
            if self.quit.load(Ordering::Acquire) || t0.elapsed() > Duration::from_millis(LOST_MS) {
                return Err("the picture never came".into());
            }
            std::thread::sleep(Duration::from_micros(300));
        }
    }
}

/// Records the copy of `img` into the slot (NPU input + the picture to draw from) and the event that says so.
fn hand_over(dev: &ash::Device, cmd: vk::CommandBuffer, s: &Slot, img: vk::Image, layout: vk::ImageLayout, w: i32, h: i32) {
    let extent = vk::Extent3D { width: w as u32, height: h as u32, depth: 1 };
    let (t, f) = (vk::PipelineStageFlags::TRANSFER, vk::PipelineStageFlags::FRAGMENT_SHADER);
    // SAFETY: `cmd` records outside a render pass; the slot is free (no GPU or NPU use), all handles are live. Nobody waits for
    // the event on the GPU, so the host may reset it.
    unsafe {
        let _ = dev.reset_event(s.event);
        gpu::barrier(dev, cmd, s.img, vk::ImageLayout::UNDEFINED, vk::ImageLayout::TRANSFER_DST_OPTIMAL, f, vk::AccessFlags::empty(), t, vk::AccessFlags::TRANSFER_WRITE);
        let ic = vk::ImageCopy { src_subresource: COLOR_LAYERS, dst_subresource: COLOR_LAYERS, extent, ..Default::default() };
        dev.cmd_copy_image(cmd, img, layout, s.img, vk::ImageLayout::TRANSFER_DST_OPTIMAL, &[ic]);
        let bc = vk::BufferImageCopy { image_subresource: COLOR_LAYERS, image_extent: extent, ..Default::default() };
        dev.cmd_copy_image_to_buffer(cmd, img, layout, s.in_buf, &[bc]);
        gpu::barrier(dev, cmd, s.img, vk::ImageLayout::TRANSFER_DST_OPTIMAL, vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL, t, vk::AccessFlags::TRANSFER_WRITE, f, vk::AccessFlags::SHADER_READ);
        let b = vk::BufferMemoryBarrier::default()
            .src_access_mask(vk::AccessFlags::TRANSFER_WRITE)
            .dst_access_mask(vk::AccessFlags::HOST_READ)
            .src_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
            .dst_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
            .buffer(s.in_buf)
            .size(vk::WHOLE_SIZE);
        dev.cmd_pipeline_barrier(cmd, t, vk::PipelineStageFlags::HOST, vk::DependencyFlags::empty(), &[], &[b], &[]);
        dev.cmd_set_event(cmd, s.event, t);
    }
}

impl Shared {
    fn destroy(&self, dev: &ash::Device) {
        // SAFETY: no pending use (caller); null handles are ignored. Freeing the memory unmaps it.
        unsafe {
            dev.destroy_descriptor_pool(self.pool, None);
            for s in &self.slots {
                dev.destroy_event(s.event, None);
                dev.destroy_image_view(s.view, None);
                dev.destroy_image(s.img, None);
                dev.free_memory(s.img_mem, None);
                dev.destroy_buffer_view(s.out_view, None);
                dev.destroy_buffer(s.in_buf, None);
                dev.destroy_buffer(s.out_buf, None);
            }
            dev.free_memory(self.mem, None);
        }
    }
}

fn share(fxd: &FxDevice, dsl: vk::DescriptorSetLayout, sampler: vk::Sampler, info: &NpuInfo, size: (i32, i32)) -> Result<Shared, FxError> {
    let dev = &fxd.device;
    let mut s = Shared { mem: vk::DeviceMemory::null(), host: None, pool: vk::DescriptorPool::null(), slots: Vec::new() };
    let r = (|| -> Result<(), FxError> {
        if info.out_bytes / 4 > u64::from(fxd.max_texel_elements) {
            return Err(FxError::Unavailable);
        }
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
        for _ in 0..info.slots {
            s.slots.push(Slot {
                in_buf: vk::Buffer::null(), out_buf: vk::Buffer::null(), out_view: vk::BufferView::null(), img: vk::Image::null(), img_mem: vk::DeviceMemory::null(),
                view: vk::ImageView::null(), ds: vk::DescriptorSet::null(), event: vk::Event::null(), used: Use::Free,
            });
        }
        let mut bits = u32::MAX;
        let mut need = 0;
        for (k, sl) in s.slots.iter_mut().enumerate() {
            sl.in_buf = buffer(info.in_bytes, vk::BufferUsageFlags::TRANSFER_DST)?;
            sl.out_buf = buffer(info.out_bytes, vk::BufferUsageFlags::UNIFORM_TEXEL_BUFFER)?;
            // SAFETY: live buffers.
            let (ri, ro) = unsafe { (dev.get_buffer_memory_requirements(sl.in_buf), dev.get_buffer_memory_requirements(sl.out_buf)) };
            let at = k as u64 * info.slot_bytes;
            if !(at + info.in_off).is_multiple_of(ri.alignment.max(1)) || !(at + info.out_off).is_multiple_of(ro.alignment.max(1)) {
                return Err(FxError::Unavailable);
            }
            need = need.max(at + info.in_off + ri.size).max(at + info.out_off + ro.size);
            bits &= ri.memory_type_bits & ro.memory_type_bits;
        }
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
                s.host = Some(HostMem(dev.map_memory(s.mem, 0, vk::WHOLE_SIZE, vk::MemoryMapFlags::empty())?.cast()));
            }
        }
        let n = info.slots as u32;
        let sizes = [
            vk::DescriptorPoolSize { ty: vk::DescriptorType::COMBINED_IMAGE_SAMPLER, descriptor_count: n },
            vk::DescriptorPoolSize { ty: vk::DescriptorType::UNIFORM_TEXEL_BUFFER, descriptor_count: n },
        ];
        // SAFETY: valid create info.
        s.pool = unsafe { dev.create_descriptor_pool(&vk::DescriptorPoolCreateInfo::default().max_sets(n).pool_sizes(&sizes), None) }?;
        let (mem, pool) = (s.mem, s.pool);
        for (k, sl) in s.slots.iter_mut().enumerate() {
            let at = k as u64 * info.slot_bytes;
            let usage = vk::ImageUsageFlags::TRANSFER_DST | vk::ImageUsageFlags::SAMPLED;
            (sl.img, sl.img_mem) = gpu::create_image(fxd, vk::Format::R8G8B8A8_UNORM, size.0 as u32, size.1 as u32, usage, "NPU picture")?;
            sl.view = gpu::make_view(dev, sl.img, vk::Format::R8G8B8A8_UNORM)?;
            let layouts = [dsl];
            // SAFETY: fresh buffers (offsets checked above), valid infos, a fresh set.
            unsafe {
                dev.bind_buffer_memory(sl.in_buf, mem, at + info.in_off)?;
                dev.bind_buffer_memory(sl.out_buf, mem, at + info.out_off)?;
                sl.out_view = dev.create_buffer_view(&vk::BufferViewCreateInfo::default().buffer(sl.out_buf).format(vk::Format::R8G8B8A8_UNORM).range(info.out_bytes), None)?;
                sl.event = dev.create_event(&vk::EventCreateInfo::default(), None)?;
                sl.ds = dev
                    .allocate_descriptor_sets(&vk::DescriptorSetAllocateInfo::default().descriptor_pool(pool).set_layouts(&layouts))?
                    .into_iter()
                    .next()
                    .ok_or(FxError::Unavailable)?;
                let ii = [vk::DescriptorImageInfo { sampler, image_view: sl.view, image_layout: vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL }];
                let bi = [sl.out_view];
                let wr = |b: u32, t: vk::DescriptorType| vk::WriteDescriptorSet::default().dst_set(sl.ds).dst_binding(b).descriptor_type(t);
                dev.update_descriptor_sets(&[
                    wr(0, vk::DescriptorType::COMBINED_IMAGE_SAMPLER).image_info(&ii),
                    wr(1, vk::DescriptorType::UNIFORM_TEXEL_BUFFER).texel_buffer_view(&bi),
                ], &[]);
            }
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

/// The pipeline that puts the result on the bilinear picture (set 0: 0 = the image, 1 = the buffer).
pub(crate) fn pipeline(
    dev: &ash::Device,
    vert: vk::ShaderModule,
    dsl: vk::DescriptorSetLayout,
    rp: vk::RenderPass,
    pc_size: u32,
) -> Result<(vk::PipelineLayout, vk::Pipeline), FxError> {
    let pl = gpu::pipeline_layout(dev, &[dsl], vk::ShaderStageFlags::VERTEX | vk::ShaderStageFlags::FRAGMENT, pc_size)?;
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
        slot_bytes: u64,
        slots: c_int,
        detail_scale: f32,
    }
    type Open = unsafe extern "C" fn(*const c_char, *const c_char, *const c_char, c_int, c_int, *const c_char) -> *mut c_void;
    type GetInfo = unsafe extern "C" fn(*const c_void, *mut Info);
    type Run = unsafe extern "C" fn(*mut c_void, c_int, c_int, *mut f64) -> c_int;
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
        fn run(&mut self, slot: usize, _host: Option<&mut [u8]>) -> Result<f64, String> {
            let mut ms = 0.0;
            // SAFETY: live handle.
            if unsafe { (self.f.run)(self.h, slot as c_int, 1, &mut ms) } == 1 { Ok(ms) } else { Err("the NPU run failed".into()) }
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

    /// The small smooth network from this picture size on: the large one takes the NPU ~7 ms at 1280x720.
    const LARGE_PICTURE: i32 = 640_000;

    /// Networks from the library: `data_dir` = the NeuralScale data folder, `models` = the .wpk files
    /// "smooth|smooth for large pictures|crisp".
    pub fn open_library(data_dir: String, models: String, tag: String, power: String) -> NpuOpen {
        Arc::new(move |(w, h, variant)| {
            let f = load()?;
            let which = if variant == 1 { 2 } else { usize::from(w * h >= LARGE_PICTURE) };
            let model = models.split('|').nth(which).ok_or("no such network")?.to_string();
            let c = |s: &str| CString::new(s).map_err(|_| "bad path".to_string());
            let (d, m, t, p) = (c(&data_dir)?, c(&model)?, c(&tag)?, c(&power)?);
            // SAFETY: NUL-terminated strings, live for the call.
            let h_ = unsafe { (f.open)(d.as_ptr(), m.as_ptr(), t.as_ptr(), w, h, p.as_ptr()) };
            if h_.is_null() {
                // SAFETY: a static NUL-terminated buffer of the library.
                return Err(unsafe { CStr::from_ptr((f.error)()) }.to_string_lossy().into_owned());
            }
            let mut i = Info { ahb: std::ptr::null_mut(), ahb_bytes: 0, in_off: 0, in_bytes: 0, out_off: 0, out_bytes: 0, slot_bytes: 0, slots: 0, detail_scale: 0.0 };
            // SAFETY: live handle, matching struct.
            unsafe { (f.info)(h_, &mut i) };
            let e = Engine { f, h: h_, info: NpuInfo { ahb: i.ahb, in_off: i.in_off, in_bytes: i.in_bytes, out_off: i.out_off, out_bytes: i.out_bytes, slot_bytes: i.slot_bytes, slots: i.slots.max(0) as usize, detail_scale: i.detail_scale } };
            if i.ahb.is_null() {
                return Err("no memory the GPU and the NPU can share".into());
            }
            Ok(Box::new(e) as Box<dyn NpuEngine>)
        })
    }
}
