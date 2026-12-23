//! End-to-end run of the three passes on Mesa's lavapipe (CPU Vulkan) through the public API, with the
//! real SPIR-V: pipelines build, every mode records and executes, and pixel values match the shader
//! math (constant pictures stay constant through every upscaler, the colour grade / HDR encode / blend
//! give the computed values). Skipped (passes with a note) where no Vulkan driver can be loaded.
//! Not a substitute for the device test: no Adreno, no validation layers here.

use ash::vk;
use bwl_fx::*;
use std::sync::Mutex;

static LOG: Mutex<Vec<String>> = Mutex::new(Vec::new());
/// Validation-layer messages (ERROR and WARNING), when VK_LAYER_KHRONOS_validation is on the layer path.
static VVL: Mutex<Vec<String>> = Mutex::new(Vec::new());

unsafe extern "system" fn vvl_cb(
    severity: vk::DebugUtilsMessageSeverityFlagsEXT,
    _types: vk::DebugUtilsMessageTypeFlagsEXT,
    data: *const vk::DebugUtilsMessengerCallbackDataEXT<'_>,
    _user: *mut std::ffi::c_void,
) -> vk::Bool32 {
    // SAFETY: the layer passes a valid (or null) callback struct for the duration of the call.
    let d = unsafe { data.as_ref() };
    let msg = match d {
        Some(d) if !d.p_message.is_null() => {
            // SAFETY: p_message is a NUL-terminated string owned by the layer for this call.
            unsafe { std::ffi::CStr::from_ptr(d.p_message) }.to_string_lossy().into_owned()
        }
        _ => String::new(),
    };
    if let Ok(mut v) = VVL.lock() {
        v.push(format!("{severity:?}: {msg}"));
    }
    vk::FALSE
}

fn sink(area: &str, msg: &str) {
    if let Ok(mut l) = LOG.lock() {
        l.push(format!("{area}: {msg}"));
    }
}

struct Gpu {
    validation: bool,
    _entry: ash::Entry,
    instance: ash::Instance,
    pd: vk::PhysicalDevice,
    qfam: u32,
    dev: ash::Device,
    queue: vk::Queue,
    pool: vk::CommandPool,
    mp: vk::PhysicalDeviceMemoryProperties,
}

fn gpu() -> Option<Gpu> {
    let icd = "/usr/share/vulkan/icd.d/lvp_icd.json";
    if !std::path::Path::new(icd).exists() {
        return None;
    }
    std::env::set_var("VK_ICD_FILENAMES", icd);
    std::env::set_var("VK_DRIVER_FILES", icd);
    // SAFETY: loads the system Vulkan loader.
    let entry = unsafe { ash::Entry::load() }.ok()?;
    let app = vk::ApplicationInfo::default().api_version(vk::API_VERSION_1_1);
    let vvl = c"VK_LAYER_KHRONOS_validation";
    // SAFETY: plain loader query.
    let validation = unsafe { entry.enumerate_instance_layer_properties() }
        .map(|ls| ls.iter().any(|l| l.layer_name_as_c_str().is_ok_and(|n| n == vvl)))
        .unwrap_or(false);
    if validation && std::env::var_os("VK_KHRONOS_VALIDATION_VALIDATE_SYNC").is_none() {
        std::env::set_var("VK_KHRONOS_VALIDATION_VALIDATE_SYNC", "1");
    }
    let layers = [vvl.as_ptr()];
    let exts = [ash::ext::debug_utils::NAME.as_ptr()];
    let mut ici = vk::InstanceCreateInfo::default().application_info(&app);
    if validation {
        ici = ici.enabled_layer_names(&layers).enabled_extension_names(&exts);
    }
    // SAFETY: valid create info.
    let instance = unsafe { entry.create_instance(&ici, None) }.ok()?;
    if validation {
        let du = ash::ext::debug_utils::Instance::new(&entry, &instance);
        let mi = vk::DebugUtilsMessengerCreateInfoEXT::default()
            .message_severity(vk::DebugUtilsMessageSeverityFlagsEXT::ERROR | vk::DebugUtilsMessageSeverityFlagsEXT::WARNING)
            .message_type(
                vk::DebugUtilsMessageTypeFlagsEXT::GENERAL
                    | vk::DebugUtilsMessageTypeFlagsEXT::VALIDATION
                    | vk::DebugUtilsMessageTypeFlagsEXT::PERFORMANCE,
            )
            .pfn_user_callback(Some(vvl_cb));
        // SAFETY: valid create info; the messenger lives until the instance is destroyed (leaked on purpose).
        let _ = unsafe { du.create_debug_utils_messenger(&mi, None) };
    }
    // SAFETY: live instance.
    let pd = *unsafe { instance.enumerate_physical_devices() }.ok()?.first()?;
    // SAFETY: live handles.
    let qfam = unsafe { instance.get_physical_device_queue_family_properties(pd) }
        .iter()
        .position(|q| q.queue_flags.contains(vk::QueueFlags::GRAPHICS))? as u32;
    let prio = [1.0f32];
    let qci = [vk::DeviceQueueCreateInfo::default().queue_family_index(qfam).queue_priorities(&prio)];
    let dci = vk::DeviceCreateInfo::default().queue_create_infos(&qci);
    // SAFETY: valid create info.
    let dev = unsafe { instance.create_device(pd, &dci, None) }.ok()?;
    // SAFETY: queue 0 of a family the device was created with.
    let queue = unsafe { dev.get_device_queue(qfam, 0) };
    let pci = vk::CommandPoolCreateInfo::default().queue_family_index(qfam).flags(vk::CommandPoolCreateFlags::RESET_COMMAND_BUFFER);
    // SAFETY: valid create info.
    let pool = unsafe { dev.create_command_pool(&pci, None) }.ok()?;
    // SAFETY: live handles.
    let mp = unsafe { instance.get_physical_device_memory_properties(pd) };
    Some(Gpu { validation, _entry: entry, instance, pd, qfam, dev, queue, pool, mp })
}

impl Gpu {
    fn memtype(&self, bits: u32, want: vk::MemoryPropertyFlags) -> u32 {
        (0..self.mp.memory_type_count)
            .find(|i| bits & (1 << i) != 0 && self.mp.memory_types[*i as usize].property_flags.contains(want))
            .unwrap_or(0)
    }

    fn image(&self, fmt: vk::Format, w: u32, h: u32) -> (vk::Image, vk::DeviceMemory) {
        let usage = vk::ImageUsageFlags::TRANSFER_DST
            | vk::ImageUsageFlags::TRANSFER_SRC
            | vk::ImageUsageFlags::SAMPLED
            | vk::ImageUsageFlags::COLOR_ATTACHMENT;
        let ii = vk::ImageCreateInfo::default()
            .image_type(vk::ImageType::TYPE_2D)
            .format(fmt)
            .extent(vk::Extent3D { width: w, height: h, depth: 1 })
            .mip_levels(1)
            .array_layers(1)
            .samples(vk::SampleCountFlags::TYPE_1)
            .tiling(vk::ImageTiling::OPTIMAL)
            .usage(usage)
            .initial_layout(vk::ImageLayout::UNDEFINED);
        // SAFETY: test-only Vulkan calls on live handles with valid create infos.
        unsafe {
            let img = self.dev.create_image(&ii, None).unwrap_or_else(|e| panic!("image: {e}"));
            let req = self.dev.get_image_memory_requirements(img);
            let ai = vk::MemoryAllocateInfo::default()
                .allocation_size(req.size)
                .memory_type_index(self.memtype(req.memory_type_bits, vk::MemoryPropertyFlags::DEVICE_LOCAL));
            let mem = self.dev.allocate_memory(&ai, None).unwrap_or_else(|e| panic!("mem: {e}"));
            self.dev.bind_image_memory(img, mem, 0).unwrap_or_else(|e| panic!("bind: {e}"));
            (img, mem)
        }
    }

    fn buffer(&self, size: u64) -> (vk::Buffer, vk::DeviceMemory) {
        let bi = vk::BufferCreateInfo::default()
            .size(size)
            .usage(vk::BufferUsageFlags::TRANSFER_SRC | vk::BufferUsageFlags::TRANSFER_DST);
        // SAFETY: test-only Vulkan calls on live handles.
        unsafe {
            let b = self.dev.create_buffer(&bi, None).unwrap_or_else(|e| panic!("buf: {e}"));
            let req = self.dev.get_buffer_memory_requirements(b);
            let want = vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_COHERENT;
            let ai = vk::MemoryAllocateInfo::default().allocation_size(req.size).memory_type_index(self.memtype(req.memory_type_bits, want));
            let mem = self.dev.allocate_memory(&ai, None).unwrap_or_else(|e| panic!("mem: {e}"));
            self.dev.bind_buffer_memory(b, mem, 0).unwrap_or_else(|e| panic!("bind: {e}"));
            (b, mem)
        }
    }

    /// Record with `f`, submit, wait.
    fn run(&self, f: impl FnOnce(vk::CommandBuffer)) {
        let ai = vk::CommandBufferAllocateInfo::default().command_pool(self.pool).command_buffer_count(1);
        // SAFETY: test-only Vulkan calls on live handles; the queue is waited before returning.
        unsafe {
            let cmd = self.dev.allocate_command_buffers(&ai).unwrap_or_else(|e| panic!("cmd: {e}"))[0];
            self.dev
                .begin_command_buffer(cmd, &vk::CommandBufferBeginInfo::default().flags(vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT))
                .unwrap_or_else(|e| panic!("begin: {e}"));
            f(cmd);
            self.dev.end_command_buffer(cmd).unwrap_or_else(|e| panic!("end: {e}"));
            let cmds = [cmd];
            let si = [vk::SubmitInfo::default().command_buffers(&cmds)];
            self.dev.queue_submit(self.queue, &si, vk::Fence::null()).unwrap_or_else(|e| panic!("submit: {e}"));
            self.dev.queue_wait_idle(self.queue).unwrap_or_else(|e| panic!("wait: {e}"));
            self.dev.free_command_buffers(self.pool, &cmds);
        }
    }

    fn barrier(&self, cmd: vk::CommandBuffer, img: vk::Image, from: vk::ImageLayout, to: vk::ImageLayout) {
        let b = vk::ImageMemoryBarrier::default()
            .old_layout(from)
            .new_layout(to)
            .src_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
            .dst_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
            .image(img)
            .subresource_range(vk::ImageSubresourceRange { aspect_mask: vk::ImageAspectFlags::COLOR, base_mip_level: 0, level_count: 1, base_array_layer: 0, layer_count: 1 })
            .src_access_mask(vk::AccessFlags::MEMORY_WRITE)
            .dst_access_mask(vk::AccessFlags::MEMORY_READ | vk::AccessFlags::MEMORY_WRITE);
        // SAFETY: recording command buffer, live image.
        unsafe {
            self.dev.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::ALL_COMMANDS, vk::PipelineStageFlags::ALL_COMMANDS, vk::DependencyFlags::empty(), &[], &[], &[b]);
        }
    }

    fn region(w: u32, h: u32) -> vk::BufferImageCopy {
        vk::BufferImageCopy {
            buffer_offset: 0,
            buffer_row_length: 0,
            buffer_image_height: 0,
            image_subresource: vk::ImageSubresourceLayers { aspect_mask: vk::ImageAspectFlags::COLOR, mip_level: 0, base_array_layer: 0, layer_count: 1 },
            image_offset: vk::Offset3D::default(),
            image_extent: vk::Extent3D { width: w, height: h, depth: 1 },
        }
    }

    /// Fill `img` (UNDEFINED) with `texel` (4 bytes) repeated; ends in `final_layout`.
    fn fill(&self, img: vk::Image, w: u32, h: u32, texel: [u8; 4], final_layout: vk::ImageLayout) {
        let size = (w * h * 4) as u64;
        let (b, m) = self.buffer(size);
        // SAFETY: host-visible coherent memory of `size` bytes, not in use.
        unsafe {
            let p = self.dev.map_memory(m, 0, size, vk::MemoryMapFlags::empty()).unwrap_or_else(|e| panic!("map: {e}")).cast::<u8>();
            for i in 0..(w * h) as usize {
                std::ptr::copy_nonoverlapping(texel.as_ptr(), p.add(i * 4), 4);
            }
            self.dev.unmap_memory(m);
        }
        self.run(|cmd| {
            self.barrier(cmd, img, vk::ImageLayout::UNDEFINED, vk::ImageLayout::TRANSFER_DST_OPTIMAL);
            // SAFETY: recording; buffer and image live.
            unsafe { self.dev.cmd_copy_buffer_to_image(cmd, b, img, vk::ImageLayout::TRANSFER_DST_OPTIMAL, &[Self::region(w, h)]) };
            if final_layout != vk::ImageLayout::TRANSFER_DST_OPTIMAL {
                self.barrier(cmd, img, vk::ImageLayout::TRANSFER_DST_OPTIMAL, final_layout);
            }
        });
        // SAFETY: the queue is idle.
        unsafe {
            self.dev.destroy_buffer(b, None);
            self.dev.free_memory(m, None);
        }
    }

    /// Read a 4-byte-per-texel image in `layout` back (it ends in the same layout).
    fn read(&self, img: vk::Image, layout: vk::ImageLayout, w: u32, h: u32) -> Vec<[u8; 4]> {
        let size = (w * h * 4) as u64;
        let (b, m) = self.buffer(size);
        self.run(|cmd| {
            self.barrier(cmd, img, layout, vk::ImageLayout::TRANSFER_SRC_OPTIMAL);
            // SAFETY: recording; buffer and image live.
            unsafe { self.dev.cmd_copy_image_to_buffer(cmd, img, vk::ImageLayout::TRANSFER_SRC_OPTIMAL, b, &[Self::region(w, h)]) };
            self.barrier(cmd, img, vk::ImageLayout::TRANSFER_SRC_OPTIMAL, layout);
        });
        let mut out = vec![[0u8; 4]; (w * h) as usize];
        // SAFETY: host-visible coherent memory of `size` bytes, GPU idle.
        unsafe {
            let p = self.dev.map_memory(m, 0, size, vk::MemoryMapFlags::empty()).unwrap_or_else(|e| panic!("map: {e}")).cast::<u8>();
            std::ptr::copy_nonoverlapping(p, out.as_mut_ptr().cast::<u8>(), size as usize);
            self.dev.unmap_memory(m);
            self.dev.destroy_buffer(b, None);
            self.dev.free_memory(m, None);
        }
        out
    }
}

fn near(a: [u8; 4], b: [u8; 4], tol: i32, ch: usize) -> bool {
    (0..ch).all(|i| (a[i] as i32 - b[i] as i32).abs() <= tol)
}

fn all_near(px: &[[u8; 4]], want: [u8; 4], tol: i32, ch: usize) -> Result<(), String> {
    match px.iter().position(|p| !near(*p, want, tol, ch)) {
        None => Ok(()),
        Some(i) => Err(format!("texel {i} = {:?}, want {:?} ±{tol}", px[i], want)),
    }
}

fn unpack1010102(p: [u8; 4]) -> [u32; 4] {
    let v = u32::from_le_bytes(p);
    [v & 0x3ff, (v >> 10) & 0x3ff, (v >> 20) & 0x3ff, v >> 30]
}

// The shader's transfer functions (hdr_encode.frag), in f64.
const M1: f64 = 0.1593017578125;
const M2: f64 = 78.84375;
const C1: f64 = 0.8359375;
const C2: f64 = 18.8515625;
const C3: f64 = 18.6875;
fn linear_to_pq(y: f64) -> f64 {
    let p = y.clamp(0.0, 1.0).powf(M1);
    ((C1 + C2 * p) / (1.0 + C3 * p)).powf(M2)
}
fn pq_to_linear(e: f64) -> f64 {
    let p = e.clamp(0.0, 1.0).powf(1.0 / M2);
    ((p - C1).max(0.0) / (C2 - C3 * p).max(1e-6)).powf(1.0 / M1)
}
fn linear_to_srgb(c: f64) -> f64 {
    if c < 0.0031308 { c * 12.92 } else { 1.055 * c.powf(1.0 / 2.4) - 0.055 }
}
fn tone(x: f64, peak: f64) -> f64 {
    let knee = 0.8;
    if x <= knee {
        return x;
    }
    let span = (peak - knee).max(0.05);
    let rate = (span / 3.912).max(1.0 - knee);
    knee + (1.0 - knee) * (1.0 - (-(x - knee) / rate).exp())
}

#[test]
fn lavapipe_end_to_end() {
    let Some(g) = gpu() else {
        eprintln!("no lavapipe / Vulkan loader: skipped");
        return;
    };
    set_log_sink(sink);
    let fxd = FxDevice::new(&g.instance, &g.dev, g.pd, g.qfam);
    eprintln!("running on {} (validation layer: {})", fxd.gpu_name(), if g.validation { "ON, sync validation" } else { "not found" });
    if g.validation {
        // Self-check: a deliberately invalid call must reach the messenger.
        let bad = vk::ImageCreateInfo::default()
            .image_type(vk::ImageType::TYPE_2D)
            .format(FX_FORMAT)
            .extent(vk::Extent3D { width: 4, height: 4, depth: 1 })
            .mip_levels(1)
            .array_layers(1)
            .samples(vk::SampleCountFlags::TYPE_1)
            .usage(vk::ImageUsageFlags::empty());
        // SAFETY: invalid on purpose (usage 0); the layer reports it, the image (if any) is destroyed.
        if let Ok(i) = unsafe { g.dev.create_image(&bad, None) } {
            // SAFETY: never used.
            unsafe { g.dev.destroy_image(i, None) };
        }
        // ... and sync validation is on: two clears of one image without a barrier = WAW hazard.
        let (hz, hz_mem) = g.image(FX_FORMAT, 4, 4);
        g.run(|cmd| {
            g.barrier(cmd, hz, vk::ImageLayout::UNDEFINED, vk::ImageLayout::TRANSFER_DST_OPTIMAL);
            let range = [vk::ImageSubresourceRange { aspect_mask: vk::ImageAspectFlags::COLOR, base_mip_level: 0, level_count: 1, base_array_layer: 0, layer_count: 1 }];
            let c = vk::ClearColorValue { float32: [0.0; 4] };
            // SAFETY: recording; the missing barrier between the clears is the point.
            unsafe {
                g.dev.cmd_clear_color_image(cmd, hz, vk::ImageLayout::TRANSFER_DST_OPTIMAL, &c, &range);
                g.dev.cmd_clear_color_image(cmd, hz, vk::ImageLayout::TRANSFER_DST_OPTIMAL, &c, &range);
            }
        });
        // SAFETY: GPU idle.
        unsafe {
            g.dev.destroy_image(hz, None);
            g.dev.free_memory(hz_mem, None);
        }
        let mut v = VVL.lock().unwrap_or_else(|p| p.into_inner());
        assert!(v.iter().any(|m| m.starts_with("ERROR") && m.contains("usage")), "messenger works: {v:?}");
        assert!(v.iter().any(|m| m.contains("hazard detected")), "sync validation is on: {v:?}");
        v.clear();
    }
    let ctl = EffectsControl::new();
    let mut fx = Fx::new(fxd.clone(), ctl.clone());
    let frame = std::cell::Cell::new(1u64);
    let step = |fx: &mut Fx| {
        frame.set(frame.get() + 1);
        fx.begin_frame(frame.get(), frame.get() - 1); // every frame waited (Gpu::run)
    };

    // ---- effects: constant picture through every mode
    let (sw, sh) = (64u32, 36u32);
    let (scene, scene_mem) = g.image(FX_FORMAT, sw, sh);
    let color = [200u8, 100, 50, 255];
    let (mw, mh) = mapped_size(sw as i32, sh as i32, 1.5, 1.5); // 96 x 54
    assert_eq!((mw, mh), (96, 54));
    let mut prev_out = vk::Image::null();
    for mode in [3, 4, 5, 6, 7, 8] {
        ctl.set_scaling(mode);
        step(&mut fx);
        g.fill(scene, sw, sh, color, vk::ImageLayout::TRANSFER_DST_OPTIMAL);
        assert!(fx.effects.active());
        let mut out = None;
        g.run(|cmd| out = Some(fx.effects.record(cmd, &FxInput::after_composite(scene, sw as i32, sh as i32), mw, mh)));
        let out = out.unwrap_or_else(|| panic!("recorded"));
        assert!(!out.is_input, "mode {mode}: the chain ran");
        assert_eq!((out.width, out.height, out.layout), (mw, mh, vk::ImageLayout::TRANSFER_SRC_OPTIMAL), "mode {mode}");
        assert_ne!(out.image, prev_out, "mode {mode}: double-buffered targets alternate");
        prev_out = out.image;
        let px = g.read(out.image, out.layout, out.width as u32, out.height as u32);
        all_near(&px, color, 2, 3).unwrap_or_else(|e| panic!("{} keeps a constant picture: {e}", Scaling::name_of(mode)));
    }
    // FSR at the same size: no upscaling to do -> the scene comes back as is (TRANSFER_SRC)
    ctl.set_scaling(4);
    step(&mut fx);
    g.fill(scene, sw, sh, color, vk::ImageLayout::TRANSFER_DST_OPTIMAL);
    let mut out = None;
    g.run(|cmd| out = Some(fx.effects.record(cmd, &FxInput::after_composite(scene, sw as i32, sh as i32), sw as i32, sh as i32)));
    let out = out.unwrap_or_else(|| panic!("recorded"));
    assert!(out.is_input && out.image == scene && out.layout == vk::ImageLayout::TRANSFER_SRC_OPTIMAL);

    // Effects at the mapped size after a Linear resize: FXAA + CAS keep a constant picture; full
    // brightness gives white with the input alpha.
    ctl.set_scaling(1);
    ctl.set_cas(true, 60);
    ctl.set_screen(0.0, 0.0, 1.0, 100.0, true, false, false, false);
    step(&mut fx);
    g.fill(scene, sw, sh, color, vk::ImageLayout::TRANSFER_DST_OPTIMAL);
    let mut out = None;
    g.run(|cmd| out = Some(fx.effects.record(cmd, &FxInput::after_composite(scene, sw as i32, sh as i32), mw, mh)));
    let out = out.unwrap_or_else(|| panic!("recorded"));
    assert_eq!((out.width, out.height, out.input_layout), (mw, mh, vk::ImageLayout::TRANSFER_SRC_OPTIMAL));
    all_near(&g.read(out.image, out.layout, mw as u32, mh as u32), color, 2, 3).unwrap_or_else(|e| panic!("resize+FXAA+CAS: {e}"));
    ctl.set_cas(false, 60);
    ctl.set_screen(100.0, 0.0, 1.0, 100.0, false, false, false, false);
    step(&mut fx);
    g.fill(scene, sw, sh, [10, 20, 30, 128], vk::ImageLayout::TRANSFER_DST_OPTIMAL);
    let mut out = None;
    g.run(|cmd| out = Some(fx.effects.record(cmd, &FxInput::after_composite(scene, sw as i32, sh as i32), 0, 0)));
    let out = out.unwrap_or_else(|| panic!("recorded"));
    assert_eq!((out.width, out.height), (sw as i32, sh as i32), "no mapped size: input size");
    all_near(&g.read(out.image, out.layout, sw, sh), [255, 255, 255, 128], 1, 4).unwrap_or_else(|e| panic!("brightness +100: {e}"));

    // Every other effect at once records and runs (values not checked: CRT/NTSC/Toon/HDR change them).
    ctl.set_screen(10.0, 20.0, 1.2, 110.0, true, true, true, true);
    ctl.set_hdr(true);
    ctl.set_deband(true, 100);
    ctl.set_cas(true, 50);
    ctl.set_scaling(8);
    for _ in 0..3 {
        step(&mut fx);
        g.fill(scene, sw, sh, color, vk::ImageLayout::TRANSFER_DST_OPTIMAL);
        let mut out = None;
        g.run(|cmd| out = Some(fx.effects.record(cmd, &FxInput::after_composite(scene, sw as i32, sh as i32), mw, mh)));
        let out = out.unwrap_or_else(|| panic!("recorded"));
        assert!(!out.is_input && out.width == mw);
        let px = g.read(out.image, out.layout, mw as u32, mh as u32);
        assert!(px.iter().any(|p| p[0] > 0), "a picture came out");
    }

    // NEW order: a GENERAL input (a frame-generation output) is sampled in GENERAL and stays there.
    ctl.set_screen(0.0, 0.0, 1.0, 100.0, false, false, false, false);
    ctl.set_hdr(false);
    ctl.set_deband(false, 100);
    ctl.set_cas(false, 50);
    ctl.set_scaling(4);
    ctl.set_order(FxOrder::FrameGenFirst);
    let (genimg, gen_mem) = g.image(FX_FORMAT, sw, sh);
    for _ in 0..2 {
        step(&mut fx);
        assert_eq!(fx.effects.order(), FxOrder::FrameGenFirst);
        g.fill(genimg, sw, sh, color, vk::ImageLayout::GENERAL);
        let mut out = None;
        g.run(|cmd| out = Some(fx.effects.record(cmd, &FxInput::general(genimg, FX_FORMAT, sw as i32, sh as i32), mw, mh)));
        let out = out.unwrap_or_else(|| panic!("recorded"));
        assert_eq!((out.input_layout, out.width), (vk::ImageLayout::GENERAL, mw));
        all_near(&g.read(out.image, out.layout, mw as u32, mh as u32), color, 2, 3).unwrap_or_else(|e| panic!("FSR on a GENERAL input: {e}"));
    }
    // ... and passed through untouched when nothing runs.
    ctl.set_scaling(0);
    step(&mut fx);
    let mut out = None;
    g.run(|cmd| out = Some(fx.effects.record(cmd, &FxInput::general(genimg, FX_FORMAT, sw as i32, sh as i32), mw, mh)));
    let out = out.unwrap_or_else(|| panic!("recorded"));
    assert!(out.is_input && out.layout == vk::ImageLayout::GENERAL);

    // A target-format switch rebuilds the chain (10-bit HDR picture).
    ctl.set_scaling(6);
    step(&mut fx);
    fx.effects.set_formats(MIXED_FORMAT, MIXED_FORMAT);
    let (hdrpic, hdrpic_mem) = g.image(MIXED_FORMAT, sw, sh);
    let v1010 = (900u32 | (500 << 10) | (100 << 20) | (3 << 30)).to_le_bytes();
    g.fill(hdrpic, sw, sh, v1010, vk::ImageLayout::TRANSFER_DST_OPTIMAL);
    let mut out = None;
    g.run(|cmd| out = Some(fx.effects.record(cmd, &FxInput::after_composite(hdrpic, sw as i32, sh as i32), sw as i32, sh as i32)));
    let out = out.unwrap_or_else(|| panic!("recorded"));
    assert!(!out.is_input, "Sharpen runs at any size");
    let px = g.read(out.image, out.layout, sw, sh);
    let u = unpack1010102(px[100]);
    assert!((u[0] as i32 - 900).abs() <= 3 && (u[1] as i32 - 500).abs() <= 3 && (u[2] as i32 - 100).abs() <= 3, "10-bit kept: {u:?}");
    fx.effects.set_formats(FX_FORMAT, FX_FORMAT);
    step(&mut fx);

    // ---- HDR encode
    let (mixed, mixed_mem) = g.image(MIXED_FORMAT, sw, sh);
    let (out8, out8_mem) = g.image(vk::Format::R8G8B8A8_UNORM, sw, sh);
    let white = (1023u32 | (1023 << 10) | (1023 << 20) | (3 << 30)).to_le_bytes();
    // PQ out, all SDR: sRGB white -> 203 nits in PQ
    g.fill(mixed, sw, sh, white, vk::ImageLayout::TRANSFER_DST_OPTIMAL);
    let p = fx.hdr.params_from_stack(HdrMode::Pq, 203.0, 1000.0, &[HdrDraw { rect: [0.0, 0.0, sw as f32, sh as f32], is_hdr: false }]);
    let mut r = Err(FxError::Unavailable);
    g.run(|cmd| r = fx.hdr.encode(cmd, mixed, out8, vk::Format::R8G8B8A8_UNORM, sw as i32, sh as i32, &p));
    r.unwrap_or_else(|e| panic!("encode: {e}"));
    let want = (linear_to_pq(203.0 / 10000.0) * 255.0).round() as u8;
    all_near(&g.read(out8, vk::ImageLayout::TRANSFER_DST_OPTIMAL, sw, sh), [want, want, want, 255], 1, 4)
        .unwrap_or_else(|e| panic!("SDR white in PQ: {e}"));
    // SDR out, left half HDR (PQ code of 203 nits), right half SDR: tone-mapped vs passed through
    step(&mut fx);
    let code = (linear_to_pq(203.0 / 10000.0) * 1023.0).round() as u32;
    g.fill(mixed, sw, sh, (code | (code << 10) | (code << 20) | (3 << 30)).to_le_bytes(), vk::ImageLayout::TRANSFER_DST_OPTIMAL);
    let draws = [
        HdrDraw { rect: [0.0, 0.0, sw as f32, sh as f32], is_hdr: false },
        HdrDraw { rect: [0.0, 0.0, (sw / 2) as f32, sh as f32], is_hdr: true },
    ];
    let p = fx.hdr.params_from_stack(HdrMode::Sdr, 203.0, 1000.0, &draws);
    let mut r = Err(FxError::Unavailable);
    g.run(|cmd| r = fx.hdr.encode(cmd, mixed, out8, vk::Format::R8G8B8A8_UNORM, sw as i32, sh as i32, &p));
    r.unwrap_or_else(|e| panic!("encode: {e}"));
    let px = g.read(out8, vk::ImageLayout::TRANSFER_DST_OPTIMAL, sw, sh);
    let rel = pq_to_linear(code as f64 / 1023.0) * 10000.0 / 203.0; // ~1.0 (BT.2020->709 of grey = grey)
    let mapped = linear_to_srgb((tone(rel, 1000.0 / 203.0)).clamp(0.0, 1.0));
    let hdr_want = (mapped * 255.0).round() as u8;
    let sdr_want = ((code as f64 / 1023.0) * 255.0).round() as u8;
    let left = px[(sh / 2 * sw + 3) as usize];
    let right = px[(sh / 2 * sw + sw - 3) as usize];
    assert!(near(left, [hdr_want, hdr_want, hdr_want, 255], 2, 4), "HDR half tone-mapped: {left:?} want {hdr_want}");
    assert!(near(right, [sdr_want, sdr_want, sdr_want, 255], 1, 4), "SDR half passed: {right:?} want {sdr_want}");
    // into the 10-bit and FP16 outputs too (all three render passes)
    let (out10, out10_mem) = g.image(MIXED_FORMAT, sw, sh);
    let mut r = Err(FxError::Unavailable);
    step(&mut fx);
    g.fill(mixed, sw, sh, white, vk::ImageLayout::TRANSFER_DST_OPTIMAL);
    let p = HdrParams::new(HdrMode::Pq, 203.0, 1000.0);
    g.run(|cmd| r = fx.hdr.encode(cmd, mixed, out10, MIXED_FORMAT, sw as i32, sh as i32, &p));
    r.unwrap_or_else(|e| panic!("encode 10-bit: {e}"));
    let u = unpack1010102(g.read(out10, vk::ImageLayout::TRANSFER_DST_OPTIMAL, sw, sh)[7]);
    let w10 = (linear_to_pq(203.0 / 10000.0) * 1023.0).round() as i32;
    assert!((u[0] as i32 - w10).abs() <= 2 && u[3] == 3, "10-bit PQ white {u:?} want {w10}");
    assert_eq!(
        fx.hdr.encode(vk::CommandBuffer::null(), mixed, out10, vk::Format::B8G8R8A8_UNORM, sw as i32, sh as i32, &p),
        Err(FxError::InvalidArgs),
        "unsupported output format records nothing"
    );

    // ---- blend: premultiplied source-over, target alpha untouched
    step(&mut fx);
    let (dst, dst_mem) = g.image(FX_FORMAT, 32, 32);
    let (src, src_mem) = g.image(FX_FORMAT, 16, 16);
    for src_general in [true, false] {
        step(&mut fx);
        g.fill(dst, 32, 32, [200, 200, 200, 10], vk::ImageLayout::TRANSFER_DST_OPTIMAL);
        let src_layout = if src_general { vk::ImageLayout::GENERAL } else { vk::ImageLayout::TRANSFER_SRC_OPTIMAL };
        g.fill(src, 16, 16, [64, 64, 64, 128], src_layout);
        let off = |x, y| vk::Offset3D { x, y, z: 0 };
        let blit = vk::ImageBlit {
            src_subresource: vk::ImageSubresourceLayers { aspect_mask: vk::ImageAspectFlags::COLOR, mip_level: 0, base_array_layer: 0, layer_count: 1 },
            src_offsets: [off(0, 0), vk::Offset3D { x: 16, y: 16, z: 1 }],
            dst_subresource: vk::ImageSubresourceLayers { aspect_mask: vk::ImageAspectFlags::COLOR, mip_level: 0, base_array_layer: 0, layer_count: 1 },
            dst_offsets: [off(8, 8), vk::Offset3D { x: 24, y: 24, z: 1 }],
        };
        let d = BlendDraw {
            src,
            src_format: FX_FORMAT,
            src_width: 16,
            src_height: 16,
            src_general,
            dst,
            dst_format: FX_FORMAT,
            dst_width: 32,
            dst_height: 32,
            blit,
        };
        let mut r = Err(FxError::Unavailable);
        g.run(|cmd| r = fx.blend.draw(cmd, &d));
        r.unwrap_or_else(|e| panic!("blend: {e}"));
        let px = g.read(dst, vk::ImageLayout::TRANSFER_DST_OPTIMAL, 32, 32);
        let v = 64.0 / 255.0 + (200.0 / 255.0) * (1.0 - 128.0 / 255.0);
        let inside = (v * 255.0f64).round() as u8;
        assert!(near(px[16 * 32 + 16], [inside, inside, inside, 10], 1, 4), "inside {:?} want {inside} (alpha 10 kept)", px[16 * 32 + 16]);
        assert!(near(px[2 * 32 + 2], [200, 200, 200, 10], 0, 4), "outside untouched {:?}", px[2 * 32 + 2]);
        // the source is back in its own layout: a plain read from it works
        let s = g.read(src, src_layout, 16, 16);
        assert_eq!(s[0], [64, 64, 64, 128]);
    }

    // ---- no CPU waits: a 3-deep frame ring. One submission + fence per frame, two record() calls per
    // frame (frame-generation-first style: generated + real), a resize in the middle (old targets are
    // retired while frames that used them are still queued), the CPU waits only for frame k-3's fence.
    // Results are blitted out with a precise barrier only, so nothing masks the chain's own
    // synchronisation from sync validation.
    ctl.set_order(FxOrder::FrameGenFirst);
    ctl.set_scaling(4);
    ctl.set_screen(0.0, 0.0, 1.0, 100.0, true, false, false, false);
    ctl.set_deband(true, 100);
    step(&mut fx);
    let (gen2, gen2_mem) = g.image(FX_FORMAT, sw, sh);
    g.fill(genimg, sw, sh, color, vk::ImageLayout::GENERAL);
    g.fill(gen2, sw, sh, color, vk::ImageLayout::GENERAL);
    let sizes = [(mw, mh), (mw, mh), (mw, mh), (mw + 16, mh + 8), (mw + 16, mh + 8), (mw + 16, mh + 8)];
    let mut presents = Vec::new();
    let mut outs = Vec::new();
    let mut ring: Vec<(u64, vk::CommandBuffer, vk::Fence)> = Vec::new();
    for (k, (w, h)) in sizes.iter().enumerate() {
        let f = frame.get() + 1;
        frame.set(f);
        // SAFETY: test-only; fences/command buffers are ours.
        unsafe {
            if let Some((_, _, fence)) = ring.iter().find(|(n, _, _)| *n + 3 == f) {
                g.dev.wait_for_fences(&[*fence], true, u64::MAX).unwrap_or_else(|e| panic!("fence: {e}"));
            }
        }
        fx.begin_frame(f, f.saturating_sub(3)); // frames <= f-3 are known done (fence above)
        let ai = vk::CommandBufferAllocateInfo::default().command_pool(g.pool).command_buffer_count(1);
        // SAFETY: test-only Vulkan calls on live handles.
        let (cmd, fence) = unsafe {
            let cmd = g.dev.allocate_command_buffers(&ai).unwrap_or_else(|e| panic!("cmd: {e}"))[0];
            let fence = g.dev.create_fence(&vk::FenceCreateInfo::default(), None).unwrap_or_else(|e| panic!("fence: {e}"));
            g.dev
                .begin_command_buffer(cmd, &vk::CommandBufferBeginInfo::default().flags(vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT))
                .unwrap_or_else(|e| panic!("begin: {e}"));
            (cmd, fence)
        };
        for (j, src) in [gen2, genimg].into_iter().enumerate() {
            let out = fx.effects.record(cmd, &FxInput::general(src, FX_FORMAT, sw as i32, sh as i32), *w, *h);
            assert!(!out.is_input && (out.width, out.height) == (*w, *h), "frame {k} run {j}");
            let (dst, dst_mem) = g.image(FX_FORMAT, *w as u32, *h as u32);
            let b = vk::ImageMemoryBarrier::default()
                .old_layout(vk::ImageLayout::UNDEFINED)
                .new_layout(vk::ImageLayout::TRANSFER_DST_OPTIMAL)
                .src_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
                .dst_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
                .image(dst)
                .subresource_range(vk::ImageSubresourceRange { aspect_mask: vk::ImageAspectFlags::COLOR, base_mip_level: 0, level_count: 1, base_array_layer: 0, layer_count: 1 })
                .dst_access_mask(vk::AccessFlags::TRANSFER_WRITE);
            let l = vk::ImageSubresourceLayers { aspect_mask: vk::ImageAspectFlags::COLOR, mip_level: 0, base_array_layer: 0, layer_count: 1 };
            let o = vk::Offset3D { x: 0, y: 0, z: 0 };
            let e = vk::Offset3D { x: *w, y: *h, z: 1 };
            let bl = vk::ImageBlit { src_subresource: l, src_offsets: [o, e], dst_subresource: l, dst_offsets: [o, e] };
            // SAFETY: recording; images live and in the stated layouts.
            unsafe {
                g.dev.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::TOP_OF_PIPE, vk::PipelineStageFlags::TRANSFER, vk::DependencyFlags::empty(), &[], &[], &[b]);
                g.dev.cmd_blit_image(cmd, out.image, out.layout, dst, vk::ImageLayout::TRANSFER_DST_OPTIMAL, &[bl], vk::Filter::NEAREST);
            }
            presents.push((dst, dst_mem, *w, *h));
            outs.push(out.image);
        }
        // SAFETY: submit without waiting; the fence is waited three frames later / at the end.
        unsafe {
            g.dev.end_command_buffer(cmd).unwrap_or_else(|e| panic!("end: {e}"));
            let cmds = [cmd];
            let si = [vk::SubmitInfo::default().command_buffers(&cmds)];
            g.dev.queue_submit(g.queue, &si, fence).unwrap_or_else(|e| panic!("submit: {e}"));
        }
        ring.push((f, cmd, fence));
    }
    // SAFETY: wait for everything, then free the ring.
    unsafe {
        g.dev.queue_wait_idle(g.queue).unwrap_or_else(|e| panic!("wait: {e}"));
        for (_, cmd, fence) in &ring {
            g.dev.free_command_buffers(g.pool, &[*cmd]);
            g.dev.destroy_fence(*fence, None);
        }
    }
    // two record() per frame alternate the two slots; a slot is reused one record later; the resize
    // (frame 3) made new targets
    assert!(outs[0] != outs[1] && outs[0] == outs[2] && outs[1] == outs[3], "slots alternate: {outs:?}");
    // frame 2's targets were retired at frame 3 but still queued, so they still exist: new handles
    assert!(outs[6] != outs[4] && outs[7] != outs[5], "resized targets are new images");
    step(&mut fx); // everything above is done now: the retired targets go
    for (k, (img, _, w, h)) in presents.iter().enumerate() {
        all_near(&g.read(*img, vk::ImageLayout::TRANSFER_DST_OPTIMAL, *w as u32, *h as u32), color, 2, 3)
            .unwrap_or_else(|e| panic!("in-flight run {k}: {e}"));
    }
    // SAFETY: GPU idle.
    unsafe {
        for (i, m, _, _) in &presents {
            g.dev.destroy_image(*i, None);
            g.dev.free_memory(*m, None);
        }
        g.dev.destroy_image(gen2, None);
        g.dev.free_memory(gen2_mem, None);
    }
    fx.forget_image(gen2);

    // forget + teardown
    fx.forget_image(scene);
    fx.forget_image(genimg);
    fx.forget_image(mixed);
    step(&mut fx);
    // SAFETY: the queue is idle (every run waited).
    unsafe { g.dev.device_wait_idle().unwrap_or_else(|e| panic!("idle: {e}")) };
    drop(fx);
    let log = LOG.lock().map(|l| l.clone()).unwrap_or_default();
    for l in &log {
        eprintln!("  log: {l}");
    }
    assert!(log.iter().any(|l| l.starts_with("effects: chain ready: 13 passes")), "chain ready line");
    assert!(log.iter().any(|l| l.contains("half-precision shaders")));
    assert!(log.iter().any(|l| l.starts_with("color: HDR composition ready on")));
    assert!(log.iter().any(|l| l.starts_with("gpu: alpha composition ready on")));
    assert!(log.iter().any(|l| l.starts_with("effects: chain now works in 10-bit RGB")));
    assert!(log.iter().any(|l| l.ends_with(", effects after frame generation")));
    assert!(!log.iter().any(|l| l.starts_with("error:")), "no error lines");
    let vvl = VVL.lock().map(|v| v.clone()).unwrap_or_default();
    if g.validation {
        eprintln!("validation messages (errors + warnings): {}", vvl.len());
    }
    for m in &vvl {
        eprintln!("  validation: {m}");
    }
    assert!(!vvl.iter().any(|m| m.starts_with("ERROR")), "validation errors: {}", vvl.len());
    // SAFETY: GPU idle, every pass dropped.
    unsafe {
        for (i, m) in [(scene, scene_mem), (genimg, gen_mem), (hdrpic, hdrpic_mem), (mixed, mixed_mem), (out8, out8_mem), (out10, out10_mem), (dst, dst_mem), (src, src_mem)] {
            g.dev.destroy_image(i, None);
            g.dev.free_memory(m, None);
        }
        g.dev.destroy_command_pool(g.pool, None);
        g.dev.destroy_device(None);
        g.instance.destroy_instance(None);
    }
}

/// Stands in for the network: keeps what the GPU handed over and answers with a detail made from it.
struct FakeNpu {
    w: usize,
    h: usize,
    seen: std::sync::Arc<Mutex<Vec<u8>>>,
}

const DETAIL: f32 = 0.004;

fn detail_byte(rgba: &[u8], at: usize, c: usize, sub: usize) -> u8 {
    ((rgba[at * 4 + c] as usize * 7 + sub * 31 + at * 13) % 200 + 28) as u8
}

impl NpuEngine for FakeNpu {
    fn info(&self) -> NpuInfo {
        let n = (self.w * self.h) as u64;
        NpuInfo { ahb: std::ptr::null_mut(), in_off: 0, in_bytes: n * 4, out_off: 65536, out_bytes: n * 12, slot_bytes: 131072, slots: 6, detail_scale: DETAIL }
    }
    fn run(&mut self, _slot: usize, host: Option<&mut [u8]>) -> Result<f64, String> {
        let host = host.ok_or("no host memory")?;
        let (input, out) = host.split_at_mut(65536);
        for at in 0..self.w * self.h {
            for c in 0..3 {
                for sub in 0..4 {
                    out[at * 12 + c * 4 + sub] = detail_byte(input, at, c, sub);
                }
            }
        }
        if let Ok(mut s) = self.seen.lock() {
            *s = input[..self.w * self.h * 4].to_vec();
        }
        Ok(1.0)
    }
}

/// Scaling mode 9: the picture reaches the network byte for byte, its answer lands on the right pixels (exact 2x and
/// another size), frames use SGSR HQ until it is ready, and a finished picture asks for one redraw only.
#[test]
fn npu_upscaler() {
    let Some(g) = gpu() else { return };
    let fxd = FxDevice::new(&g.instance, &g.dev, g.pd, g.qfam);
    let (w, h) = (40usize, 24usize);
    let px: Vec<u8> = (0..w * h * 4).map(|i| if i % 4 == 3 { 255 } else { ((i * 37 + i / 7) % 256) as u8 }).collect();
    let (img, img_mem) = g.image(FX_FORMAT, w as u32, h as u32);
    let (buf, buf_mem) = g.buffer((w * h * 4) as u64);
    // SAFETY: host-visible test buffer of this size.
    unsafe {
        let p = g.dev.map_memory(buf_mem, 0, vk::WHOLE_SIZE, vk::MemoryMapFlags::empty()).unwrap_or_else(|e| panic!("{e}"));
        std::ptr::copy_nonoverlapping(px.as_ptr(), p.cast(), px.len());
        g.dev.unmap_memory(buf_mem);
    }
    let seen = std::sync::Arc::new(Mutex::new(Vec::new()));
    let s2 = seen.clone();
    set_npu_open(Some(std::sync::Arc::new(move |(w, h, _)| Ok(Box::new(FakeNpu { w: w as usize, h: h as usize, seen: s2.clone() }) as Box<dyn NpuEngine>))));
    let ctl = EffectsControl::new();
    ctl.set_scaling(9);
    ctl.set_upscale_sharpness(0);
    let mut fx = EffectsChain::new(fxd, ctl.clone());
    let mut frame = 0;
    let mut one = |out_w: i32, out_h: i32| {
        frame += 1;
        fx.begin_frame(frame, frame - 1);
        let mut o = None;
        g.run(|cmd| {
            g.barrier(cmd, img, vk::ImageLayout::UNDEFINED, vk::ImageLayout::TRANSFER_DST_OPTIMAL);
            // SAFETY: recording a copy between live objects.
            unsafe { g.dev.cmd_copy_buffer_to_image(cmd, buf, img, vk::ImageLayout::TRANSFER_DST_OPTIMAL, &[Gpu::region(w as u32, h as u32)]) };
            o = Some(fx.record(cmd, &FxInput::after_composite(img, w as i32, h as i32), out_w, out_h));
        });
        let o = o.unwrap_or_else(|| panic!("nothing recorded"));
        assert_eq!((o.width, o.height, o.is_input), (out_w, out_h, false));
        g.read(o.image, o.layout, out_w as u32, out_h as u32)
    };
    // Frames until the network's picture is on screen (the scene never changes, so any finished one is right).
    let settle = |one: &mut dyn FnMut(i32, i32) -> Vec<[u8; 4]>| {
        for _ in 0..4 {
            one(80, 48);
            std::thread::sleep(std::time::Duration::from_millis(8));
        }
    };
    // The first frame has no network yet; it is there soon after.
    one(80, 48);
    assert!(seen.lock().is_ok_and(|s| s.is_empty()));
    for _ in 0..200 {
        std::thread::sleep(std::time::Duration::from_millis(5));
        one(80, 48);
        if seen.lock().is_ok_and(|s| !s.is_empty()) {
            break;
        }
    }
    assert!(seen.lock().is_ok_and(|s| *s == px), "the network got the picture unchanged");
    settle(&mut one);
    let parts = |x: i32, y: i32, c: usize| -> (f32, f32) {
        let (x, y) = (x.clamp(0, 2 * w as i32 - 1), y.clamp(0, 2 * h as i32 - 1));
        let at = |ix: i32, iy: i32| px[(iy.clamp(0, h as i32 - 1) as usize * w + ix.clamp(0, w as i32 - 1) as usize) * 4 + c] as f32 / 255.0;
        let (fx, fy) = ((x as f32 + 0.5) / 2.0 - 0.5, (y as f32 + 0.5) / 2.0 - 0.5);
        let (ix, iy) = (fx.floor(), fy.floor());
        let (tx, ty, ix, iy) = (fx - ix, fy - iy, ix as i32, iy as i32);
        let base = (at(ix, iy) * (1.0 - tx) + at(ix + 1, iy) * tx) * (1.0 - ty) + (at(ix, iy + 1) * (1.0 - tx) + at(ix + 1, iy + 1) * tx) * ty;
        let d = detail_byte(&px, (y / 2) as usize * w + (x / 2) as usize, c, ((y & 1) * 2 + (x & 1)) as usize);
        (base, (d as f32 - 128.0) * DETAIL)
    };
    let x2 = |x: i32, y: i32, c: usize| { let p = parts(x, y, c); (p.0 + p.1).clamp(0.0, 1.0) };
    let mut worst = 0.0f32;
    for (i, p) in one(80, 48).iter().enumerate() {
        for (c, v) in p.iter().take(3).enumerate() {
            worst = worst.max((x2((i % 80) as i32, (i / 80) as i32, c) * 255.0 - *v as f32).abs());
        }
    }
    assert!(worst <= 2.0, "exact 2x: off by {worst}");
    let (ow, oh) = (60usize, 36usize);
    let mut worst = 0.0f32;
    for (i, p) in one(ow as i32, oh as i32).iter().enumerate() {
        let (ax, ay) = (((i % ow) as f32 + 0.5) * 80.0 / ow as f32 - 0.5, ((i / ow) as f32 + 0.5) * 48.0 / oh as f32 - 0.5);
        let (ix, iy) = (ax.floor() as i32, ay.floor() as i32);
        let (tx, ty) = (ax - ix as f32, ay - iy as f32);
        for (c, v) in p.iter().take(3).enumerate() {
            let mix = |f: &dyn Fn(i32, i32) -> f32| (f(ix, iy) * (1.0 - tx) + f(ix + 1, iy) * tx) * (1.0 - ty) + (f(ix, iy + 1) * (1.0 - tx) + f(ix + 1, iy + 1) * tx) * ty;
            let (sx, sy) = (((i % ow) as f32 + 0.5) * w as f32 / ow as f32 - 0.5, ((i / ow) as f32 + 0.5) * h as f32 / oh as f32 - 0.5);
            let (bx, by) = (sx.floor(), sy.floor());
            let at = |ix: f32, iy: f32| px[(iy.clamp(0.0, h as f32 - 1.0) as usize * w + ix.clamp(0.0, w as f32 - 1.0) as usize) * 4 + c] as f32 / 255.0;
            let (fx, fy) = (sx - bx, sy - by);
            let base = (at(bx, by) * (1.0 - fx) + at(bx + 1.0, by) * fx) * (1.0 - fy) + (at(bx, by + 1.0) * (1.0 - fx) + at(bx + 1.0, by + 1.0) * fx) * fy;
            let e = (base + mix(&|x, y| parts(x, y, c).1)).clamp(0.0, 1.0);
            worst = worst.max((e * 255.0 - *v as f32).abs());
        }
    }
    assert!(worst <= 2.5, "1.5x: off by {worst}");
    // One more frame, then nothing new: exactly one redraw once its picture is ready.
    one(80, 48);
    let mut redraws = 0;
    for _ in 0..40 {
        std::thread::sleep(std::time::Duration::from_millis(3));
        if fx.redraw_for_npu() {
            redraws += 1;
            frame += 1;
            fx.begin_frame(frame, frame - 1);
            g.run(|cmd| {
                g.barrier(cmd, img, vk::ImageLayout::UNDEFINED, vk::ImageLayout::TRANSFER_DST_OPTIMAL);
                fx.record(cmd, &FxInput::after_composite(img, w as i32, h as i32), 80, 48);
            });
        }
    }
    assert_eq!(redraws, 1, "one redraw for the last picture");
    // Paused game: the mode is picked again and no new frame ever comes. The network's picture still gets on screen.
    ctl.set_scaling(1);
    fx.sync();
    ctl.set_scaling(9);
    if let Ok(mut s) = seen.lock() {
        s.clear();
    }
    let mut last = Vec::new();
    for tick in 0..200 {
        if fx.sync() | fx.redraw_for_npu() {
            frame += 1;
            fx.begin_frame(frame, frame - 1);
            let mut o = None;
            g.run(|cmd| {
                g.barrier(cmd, img, vk::ImageLayout::UNDEFINED, vk::ImageLayout::TRANSFER_DST_OPTIMAL);
                // SAFETY: recording a copy between live objects.
                unsafe { g.dev.cmd_copy_buffer_to_image(cmd, buf, img, vk::ImageLayout::TRANSFER_DST_OPTIMAL, &[Gpu::region(w as u32, h as u32)]) };
                o = Some(fx.record(cmd, &FxInput::after_composite(img, w as i32, h as i32), 80, 48));
            });
            let o = o.unwrap_or_else(|| panic!("nothing recorded"));
            last = g.read(o.image, o.layout, 80, 48);
        }
        if tick > 60 && !fx.redraw_for_npu() {
            break;
        }
        std::thread::sleep(std::time::Duration::from_millis(3));
    }
    let worst = last.iter().enumerate().flat_map(|(i, p)| (0..3).map(move |c| (i, c, p[c]))).map(|(i, c, v)| (x2((i % 80) as i32, (i / 80) as i32, c) * 255.0 - v as f32).abs()).fold(0.0f32, f32::max);
    assert!(!last.is_empty() && worst <= 2.0, "a paused game still gets the network's picture: off by {worst}");
    drop(fx);
    // SAFETY: GPU idle.
    unsafe {
        g.dev.destroy_image(img, None);
        g.dev.free_memory(img_mem, None);
        g.dev.destroy_buffer(buf, None);
        g.dev.free_memory(buf_mem, None);
    }
}
