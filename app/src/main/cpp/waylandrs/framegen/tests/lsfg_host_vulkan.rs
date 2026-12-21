// SPDX-License-Identifier: GPL-3.0-or-later
//! LSFG Native end to end through the public API on a host Vulkan driver (lavapipe works), the way
//! the compositor drives it: device features, device, `run` per composed frame, the generated
//! frames read back. Off unless LSFG_TEST_CACHE points at a shaders.cache the app's builder made
//! (tools/lsfg4-fp16/hostcheck). Switches:
//!   LSFG_TEST_MODEL     4 (default) | 3.1 | auto
//!   LSFG_TEST_MULT      2 (default) .. 4
//!   LSFG_TEST_FRAMES    frames to run (default 10)
//!   LSFG_TEST_SIZE      WxH of the composed frame (default 256x144)
//!   LSFG_TEST_VALIDATE  1 = VK_LAYER_KHRONOS_validation with synchronization validation; any
//!                       validation error fails the test
//!   LSFG_TEST_FORMAT    rgba8 (default) | rgba16f (the compositor's FP16 HDR frames)
//!   LSFG_TEST_SWITCH    1 = switch to the other model (4 <-> 3.1) halfway, live, as the in-game
//!                       menu does
//!   LSFG_TEST_REFINED   LSFG 4 motion detail (refined levels) 1..3, default 3
//!   BANNER_LSFG4_FP16 / BANNER_LSFG4_SECONDARY are read by the engine as on the device.
//! Run: VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json LSFG_TEST_CACHE=... \
//!      cargo test -p bwl_framegen --test lsfg_host_vulkan -- --nocapture

use std::ffi::{c_void, CStr};
use std::sync::atomic::{AtomicU32, Ordering};

use ash::vk;
use bwl_framegen::{controls, Consumer, FrameGen, RunInput};

static VALIDATION_ERRORS: AtomicU32 = AtomicU32::new(0);

unsafe extern "system" fn on_message(
    severity: vk::DebugUtilsMessageSeverityFlagsEXT,
    _ty: vk::DebugUtilsMessageTypeFlagsEXT,
    data: *const vk::DebugUtilsMessengerCallbackDataEXT<'_>,
    _user: *mut c_void,
) -> vk::Bool32 {
    // SAFETY: the layer passes a valid callback data struct with a NUL-terminated message.
    let msg = unsafe { data.as_ref().and_then(|d| d.message_as_c_str()).map(|m| m.to_string_lossy().into_owned()) }.unwrap_or_default();
    if severity.contains(vk::DebugUtilsMessageSeverityFlagsEXT::ERROR) {
        VALIDATION_ERRORS.fetch_add(1, Ordering::SeqCst);
        eprintln!("VALIDATION ERROR: {msg}");
    } else if severity.contains(vk::DebugUtilsMessageSeverityFlagsEXT::WARNING) {
        eprintln!("validation warning: {msg}");
    }
    vk::FALSE
}

fn env_or(name: &str, default: &str) -> String {
    std::env::var(name).unwrap_or_else(|_| default.to_owned())
}

fn find_memory(props: &vk::PhysicalDeviceMemoryProperties, bits: u32, want: vk::MemoryPropertyFlags) -> u32 {
    (0..props.memory_type_count).find(|i| bits & (1 << i) != 0 && props.memory_types[*i as usize].property_flags.contains(want)).expect("memory type")
}

fn f16_bits(v: f32) -> u16 {
    // Values in [0, 1]: normal or zero halves.
    if v <= 0.0 {
        return 0;
    }
    let b = v.to_bits();
    let exp = ((b >> 23) & 0xff) as i32 - 127 + 15;
    if exp <= 0 {
        return 0;
    }
    ((exp as u16) << 10) | ((b >> 13) & 0x3ff) as u16
}

fn f16_value(h: u16) -> f32 {
    let exp = ((h >> 10) & 0x1f) as i32;
    let man = (h & 0x3ff) as u32;
    if exp == 0 {
        return man as f32 * 2f32.powi(-24);
    }
    if exp == 31 {
        return f32::NAN;
    }
    f32::from_bits((((exp - 15 + 127) as u32) << 23) | (man << 13))
}

/// A frame of the test scene: a gradient with a square that moves `t` pixels to the right.
fn scene(w: u32, h: u32, t: u32) -> Vec<u8> {
    let mut px = vec![0u8; (w * h * 4) as usize];
    for y in 0..h {
        for x in 0..w {
            let i = ((y * w + x) * 4) as usize;
            let inside = x >= 20 + t && x < 60 + t && y >= h / 3 && y < h / 3 + 40;
            px[i] = if inside { 250 } else { (x * 255 / w) as u8 };
            px[i + 1] = if inside { 40 } else { (y * 255 / h) as u8 };
            px[i + 2] = if inside { 40 } else { 128 };
            px[i + 3] = 255;
        }
    }
    px
}

#[test]
fn lsfg_runs_on_a_host_driver() {
    let Ok(cache) = std::env::var("LSFG_TEST_CACHE") else {
        eprintln!("LSFG_TEST_CACHE not set: skipped");
        return;
    };
    let model = match env_or("LSFG_TEST_MODEL", "4").as_str() {
        "3.1" => controls::LSFG_MODEL_3_1,
        "auto" => controls::LSFG_MODEL_AUTO,
        _ => controls::LSFG_MODEL_4,
    };
    let mult: i32 = env_or("LSFG_TEST_MULT", "2").parse().unwrap_or(2);
    let frames: u32 = env_or("LSFG_TEST_FRAMES", "10").parse().unwrap_or(10);
    let size = env_or("LSFG_TEST_SIZE", "256x144");
    let (w, h) = size.split_once('x').map(|(a, b)| (a.parse().unwrap_or(256), b.parse().unwrap_or(144))).unwrap_or((256, 144));
    let validate = env_or("LSFG_TEST_VALIDATE", "0") == "1";
    let hdr = env_or("LSFG_TEST_FORMAT", "rgba8") == "rgba16f";
    let switch = env_or("LSFG_TEST_SWITCH", "0") == "1";
    let refined: i32 = env_or("LSFG_TEST_REFINED", "3").parse().unwrap_or(3);
    let other = if model == controls::LSFG_MODEL_3_1 { controls::LSFG_MODEL_4 } else { controls::LSFG_MODEL_3_1 };
    let mut final_model = model;
    let format = if hdr { vk::Format::R16G16B16A16_SFLOAT } else { vk::Format::R8G8B8A8_UNORM };
    let bpp: u32 = if hdr { 8 } else { 4 };

    // SAFETY: the whole test is a sequence of Vulkan calls on objects it creates and destroys
    // itself, on one thread.
    unsafe {
        let entry = ash::Entry::load().expect("libvulkan");
        let app = vk::ApplicationInfo::default().api_version(vk::API_VERSION_1_3);
        let layers = [c"VK_LAYER_KHRONOS_validation".as_ptr()];
        let exts = [ash::ext::debug_utils::NAME.as_ptr()];
        let enables = [vk::ValidationFeatureEnableEXT::SYNCHRONIZATION_VALIDATION];
        let mut features = vk::ValidationFeaturesEXT::default().enabled_validation_features(&enables);
        let mut ici = vk::InstanceCreateInfo::default().application_info(&app);
        if validate {
            ici = ici.enabled_layer_names(&layers).enabled_extension_names(&exts).push_next(&mut features);
        }
        let instance = entry.create_instance(&ici, None).expect("instance");
        let messenger = if validate {
            let du = ash::ext::debug_utils::Instance::new(&entry, &instance);
            let mci = vk::DebugUtilsMessengerCreateInfoEXT::default()
                .message_severity(vk::DebugUtilsMessageSeverityFlagsEXT::ERROR | vk::DebugUtilsMessageSeverityFlagsEXT::WARNING)
                .message_type(vk::DebugUtilsMessageTypeFlagsEXT::VALIDATION | vk::DebugUtilsMessageTypeFlagsEXT::PERFORMANCE)
                .pfn_user_callback(Some(on_message));
            Some((du.create_debug_utils_messenger(&mci, None).expect("messenger"), du))
        } else {
            None
        };
        let pd = instance.enumerate_physical_devices().expect("devices")[0];
        let props = instance.get_physical_device_properties(pd);
        eprintln!("device: {:?}", CStr::from_ptr(props.device_name.as_ptr()));
        let mem = instance.get_physical_device_memory_properties(pd);
        let qfam = instance
            .get_physical_device_queue_family_properties(pd)
            .iter()
            .position(|q| q.queue_flags.contains(vk::QueueFlags::COMPUTE | vk::QueueFlags::TRANSFER))
            .expect("compute queue") as u32;

        let mut fg = FrameGen::new();
        let mut chain = fg.device_features(&entry, &instance, pd).expect("the device passes the LSFG gates");
        let prio = [1.0f32];
        let qci = [vk::DeviceQueueCreateInfo::default().queue_family_index(qfam).queue_priorities(&prio)];
        let mut dci = vk::DeviceCreateInfo::default().queue_create_infos(&qci);
        dci.p_next = chain.p_next();
        let device = instance.create_device(pd, &dci, None).expect("device with the LSFG feature chain");
        let queue = device.get_device_queue(qfam, 0);
        fg.device_ready(&entry, &instance, pd, &device, queue, qfam, true);

        controls::set_engine(bwl_framegen::ENGINE_LSFG);
        controls::set_lsfg_cache_path(Some(&cache));
        controls::set_tuning(0.8, 60.0);
        controls::set_lsfg_model(model, refined);
        controls::set_armed(true, mult);
        assert!(fg.format_ok(format), "the engine takes {format:?} here");

        let ici = vk::ImageCreateInfo::default()
            .image_type(vk::ImageType::TYPE_2D)
            .format(format)
            .extent(vk::Extent3D { width: w, height: h, depth: 1 })
            .mip_levels(1)
            .array_layers(1)
            .samples(vk::SampleCountFlags::TYPE_1)
            .tiling(vk::ImageTiling::OPTIMAL)
            .usage(vk::ImageUsageFlags::TRANSFER_SRC | vk::ImageUsageFlags::TRANSFER_DST | vk::ImageUsageFlags::SAMPLED);
        let input = device.create_image(&ici, None).expect("input image");
        let req = device.get_image_memory_requirements(input);
        let imem = device
            .allocate_memory(
                &vk::MemoryAllocateInfo::default()
                    .allocation_size(req.size)
                    .memory_type_index(find_memory(&mem, req.memory_type_bits, vk::MemoryPropertyFlags::DEVICE_LOCAL)),
                None,
            )
            .expect("input memory");
        device.bind_image_memory(input, imem, 0).expect("bind");

        let bytes = (w * h * bpp) as u64;
        let mk_buffer = |usage: vk::BufferUsageFlags, size: u64| {
            let b = device.create_buffer(&vk::BufferCreateInfo::default().size(size).usage(usage), None).expect("buffer");
            let r = device.get_buffer_memory_requirements(b);
            let m = device
                .allocate_memory(
                    &vk::MemoryAllocateInfo::default().allocation_size(r.size).memory_type_index(find_memory(
                        &mem,
                        r.memory_type_bits,
                        vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_COHERENT,
                    )),
                    None,
                )
                .expect("buffer memory");
            device.bind_buffer_memory(b, m, 0).expect("bind");
            let p = device.map_memory(m, 0, vk::WHOLE_SIZE, vk::MemoryMapFlags::empty()).expect("map") as *mut u8;
            (b, m, p)
        };
        let (upload, upload_mem, upload_ptr) = mk_buffer(vk::BufferUsageFlags::TRANSFER_SRC, bytes);
        let (readback, readback_mem, readback_ptr) = mk_buffer(vk::BufferUsageFlags::TRANSFER_DST, bytes * 3);

        let pool = device
            .create_command_pool(&vk::CommandPoolCreateInfo::default().queue_family_index(qfam).flags(vk::CommandPoolCreateFlags::RESET_COMMAND_BUFFER), None)
            .expect("pool");
        let cmd = device
            .allocate_command_buffers(&vk::CommandBufferAllocateInfo::default().command_pool(pool).command_buffer_count(1))
            .expect("cmd")[0];
        let fence = device.create_fence(&vk::FenceCreateInfo::default(), None).expect("fence");
        let range = vk::ImageSubresourceRange { aspect_mask: vk::ImageAspectFlags::COLOR, base_mip_level: 0, level_count: 1, base_array_layer: 0, layer_count: 1 };
        let layers1 = vk::ImageSubresourceLayers { aspect_mask: vk::ImageAspectFlags::COLOR, mip_level: 0, base_array_layer: 0, layer_count: 1 };
        let region = vk::BufferImageCopy { image_subresource: layers1, image_extent: vk::Extent3D { width: w, height: h, depth: 1 }, ..Default::default() };

        let mut generated_total = 0u32;
        let mut checked = 0u32;
        let mut input_layout = vk::ImageLayout::UNDEFINED;
        for f in 0..frames {
            if switch && f == frames / 2 {
                eprintln!("switching the model live");
                controls::set_lsfg_model(other, refined);
                final_model = other;
            }
            let px = scene(w, h, f * 6);
            if hdr {
                let halves: Vec<u8> = px.iter().flat_map(|c| f16_bits(*c as f32 / 255.0).to_le_bytes()).collect();
                std::ptr::copy_nonoverlapping(halves.as_ptr(), upload_ptr, halves.len());
            } else {
                std::ptr::copy_nonoverlapping(px.as_ptr(), upload_ptr, px.len());
            }
            device.begin_command_buffer(cmd, &vk::CommandBufferBeginInfo::default()).expect("begin");
            fg.scene_begin(cmd);
            let to_dst = vk::ImageMemoryBarrier::default()
                .image(input)
                .subresource_range(range)
                .old_layout(input_layout)
                .new_layout(vk::ImageLayout::TRANSFER_DST_OPTIMAL)
                .src_access_mask(vk::AccessFlags::TRANSFER_READ | vk::AccessFlags::SHADER_READ)
                .dst_access_mask(vk::AccessFlags::TRANSFER_WRITE);
            device.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::ALL_COMMANDS, vk::PipelineStageFlags::TRANSFER, vk::DependencyFlags::empty(), &[], &[], &[to_dst]);
            device.cmd_copy_buffer_to_image(cmd, upload, input, vk::ImageLayout::TRANSFER_DST_OPTIMAL, &[region]);
            let to_general = vk::ImageMemoryBarrier::default()
                .image(input)
                .subresource_range(range)
                .old_layout(vk::ImageLayout::TRANSFER_DST_OPTIMAL)
                .new_layout(vk::ImageLayout::GENERAL)
                .src_access_mask(vk::AccessFlags::TRANSFER_WRITE)
                .dst_access_mask(vk::AccessFlags::MEMORY_READ);
            device.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::TRANSFER, vk::PipelineStageFlags::ALL_COMMANDS, vk::DependencyFlags::empty(), &[], &[], &[to_general]);
            input_layout = vk::ImageLayout::GENERAL;

            let out = fg.run(cmd, &RunInput { image: input, width: w, height: h, format, consumer: Consumer::Transfer }, None);
            for k in 0..out.generated as usize {
                let r = vk::BufferImageCopy { buffer_offset: bytes * k as u64, ..region };
                device.cmd_copy_image_to_buffer(cmd, out.images[k], vk::ImageLayout::GENERAL, readback, &[r]);
            }
            let host = vk::MemoryBarrier::default().src_access_mask(vk::AccessFlags::TRANSFER_WRITE).dst_access_mask(vk::AccessFlags::HOST_READ);
            device.cmd_pipeline_barrier(cmd, vk::PipelineStageFlags::TRANSFER, vk::PipelineStageFlags::HOST, vk::DependencyFlags::empty(), &[host], &[], &[]);
            fg.scene_end(cmd);
            device.end_command_buffer(cmd).expect("end");
            let started = std::time::Instant::now();
            let cmds = [cmd];
            device.queue_submit(queue, &[vk::SubmitInfo::default().command_buffers(&cmds)], fence).expect("submit");
            device.wait_for_fences(&[fence], true, u64::MAX).expect("wait");
            device.reset_fences(&[fence]).expect("reset");
            let st = controls::stats();
            eprintln!(
                "frame {f}: generated {} (planned {}), model code {}, half precision {}, {:.0} ms on this driver",
                out.generated,
                out.wanted,
                st[6],
                st[7],
                started.elapsed().as_secs_f64() * 1000.0
            );
            fg.presented(out.generated);
            generated_total += out.generated;
            for k in 0..out.generated as usize {
                let raw = std::slice::from_raw_parts(readback_ptr.add((bytes as usize) * k), bytes as usize);
                let decoded: Vec<u8>;
                let img: &[u8] = if hdr {
                    decoded = raw
                        .chunks_exact(2)
                        .map(|c| {
                            let v = f16_value(u16::from_le_bytes([c[0], c[1]]));
                            assert!(v.is_finite(), "generated frame {k} has a non-finite value");
                            (v.clamp(0.0, 1.0) * 255.0).round() as u8
                        })
                        .collect();
                    &decoded
                } else {
                    raw
                };
                let nonzero = img.chunks_exact(4).filter(|p| p[0] != 0 || p[1] != 0 || p[2] != 0).count();
                // The square is (250, 40, 40) and the background's blue is always 128, so these
                // pixels can only come from the square.
                let mut sq = 0u32;
                let mut sx = 0u64;
                for (i, p) in img.chunks_exact(4).enumerate() {
                    if p[0] > 200 && p[1] < 80 && p[2] < 80 {
                        sq += 1;
                        sx += (i as u32 % w) as u64;
                    }
                }
                let alpha = img.chunks_exact(4).filter(|p| p[3] > 200).count();
                let centre = if sq > 0 { sx as f64 / sq as f64 } else { -1.0 };
                // Frame f has the square over x = 20 + 6f .. 60 + 6f: centre 40 + 6f; the generated
                // frame lies between frames f-1 and f.
                eprintln!(
                    "  generated {k}: {nonzero} of {} pixels lit, {alpha} opaque, square {sq} px (1600 in a real frame), centre x {centre:.1} (real frames {} and {})",
                    w * h,
                    40 + 6 * (f.max(1) - 1),
                    40 + 6 * f
                );
                assert!(nonzero as u32 > w * h / 2, "generated frame {k} is mostly black");
                checked += 1;
            }
        }
        let st = controls::stats();
        let want_code = if final_model == controls::LSFG_MODEL_3_1 { 31.0 } else { 40.0 };
        assert_eq!(st[6], want_code, "the model that runs");
        assert!(generated_total > 0 && checked > 0, "nothing was generated in {frames} frames");
        eprintln!("generated {generated_total} frames in {frames}; validation errors {}", VALIDATION_ERRORS.load(Ordering::SeqCst));

        drop(fg);
        device.device_wait_idle().ok();
        device.destroy_fence(fence, None);
        device.destroy_command_pool(pool, None);
        device.destroy_buffer(upload, None);
        device.free_memory(upload_mem, None);
        device.destroy_buffer(readback, None);
        device.free_memory(readback_mem, None);
        device.destroy_image(input, None);
        device.free_memory(imem, None);
        device.destroy_device(None);
        if let Some((m, du)) = messenger {
            du.destroy_debug_utils_messenger(m, None);
        }
        instance.destroy_instance(None);
        assert_eq!(VALIDATION_ERRORS.load(Ordering::SeqCst), 0, "validation errors");
    }
}
