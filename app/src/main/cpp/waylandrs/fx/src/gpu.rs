//! Shared Vulkan plumbing for the three passes: the device handle, the frame clock, deferred
//! destruction, and the object builders every pass uses (full-screen-quad pipelines, one-attachment
//! render passes, images, views, shader modules).

use crate::log::fx_log;
use ash::vk;
use std::fmt;
use std::sync::Arc;

/// The Vulkan device the passes build on (one per device; shared by `Arc`).
pub struct FxDevice {
    pub(crate) device: ash::Device,
    physical: vk::PhysicalDevice,
    queue_family: u32,
    pub(crate) memprops: vk::PhysicalDeviceMemoryProperties,
    gpu_name: String,
    pub(crate) max_texel_elements: u32,
    /// VK_ANDROID_external_memory_android_hardware_buffer, when the device was created with it.
    pub(crate) ahb: Option<ash::android::external_memory_android_hardware_buffer::Device>,
}

impl FxDevice {
    /// `device` must have been created from `physical` of `instance`; it is cloned (function table +
    /// handle) and must outlive every pass built on it.
    pub fn new(
        instance: &ash::Instance,
        device: &ash::Device,
        physical: vk::PhysicalDevice,
        queue_family: u32,
    ) -> Arc<FxDevice> {
        // SAFETY: `physical` is a valid handle enumerated from `instance` (caller contract).
        let (memprops, props) = unsafe {
            (
                instance.get_physical_device_memory_properties(physical),
                instance.get_physical_device_properties(physical),
            )
        };
        let gpu_name = props
            .device_name_as_c_str()
            .map(|c| c.to_string_lossy().into_owned())
            .unwrap_or_default();
        // SAFETY: querying a device-level entry point by name.
        let has_ahb = unsafe { instance.get_device_proc_addr(device.handle(), c"vkGetAndroidHardwareBufferPropertiesANDROID".as_ptr()) }.is_some();
        let ahb = has_ahb.then(|| ash::android::external_memory_android_hardware_buffer::Device::new(instance, device));
        Arc::new(FxDevice { device: device.clone(), physical, queue_family, memprops, gpu_name, max_texel_elements: props.limits.max_texel_buffer_elements, ahb })
    }

    /// `VkPhysicalDeviceProperties::deviceName` (Classic `vkp_gpu_name()`).
    pub fn gpu_name(&self) -> &str {
        &self.gpu_name
    }

    pub fn physical_device(&self) -> vk::PhysicalDevice {
        self.physical
    }

    pub fn queue_family(&self) -> u32 {
        self.queue_family
    }

    /// Queue 0 of the family: the queue the caller submits its command buffers to.
    pub(crate) fn queue(&self) -> vk::Queue {
        // SAFETY: the compositor created the device with queue 0 of this family.
        unsafe { self.device.get_device_queue(self.queue_family, 0) }
    }

    pub(crate) fn memtype(&self, bits: u32, want: vk::MemoryPropertyFlags) -> Option<u32> {
        memtype_in(&self.memprops, bits, want)
    }
}

pub(crate) fn memtype_in(mp: &vk::PhysicalDeviceMemoryProperties, bits: u32, want: vk::MemoryPropertyFlags) -> Option<u32> {
    let n = (mp.memory_type_count as usize).min(mp.memory_types.len());
    (0..n).find(|&i| bits & (1u32 << i) != 0 && mp.memory_types[i].property_flags.contains(want)).map(|i| i as u32)
}

/// Why a pass recorded nothing (the caller falls back to its plain path).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum FxError {
    /// The pass could not be built on this driver (sticky for the session, logged once).
    Unavailable,
    /// Null handle, zero size, unsupported format.
    InvalidArgs,
    /// Every cache slot is still used by a frame the GPU may be running (see `begin_frame`).
    NoSlot,
    /// A Vulkan call failed.
    Vk(vk::Result),
}

impl fmt::Display for FxError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            FxError::Unavailable => write!(f, "unavailable on this driver"),
            FxError::InvalidArgs => write!(f, "invalid arguments"),
            FxError::NoSlot => write!(f, "no free cache slot (frames in flight)"),
            FxError::Vk(r) => write!(f, "Vulkan error {}", r.as_raw()),
        }
    }
}

impl std::error::Error for FxError {}

impl From<vk::Result> for FxError {
    fn from(r: vk::Result) -> Self {
        FxError::Vk(r)
    }
}

/// Frame serials: `frame` is being recorded, everything up to `done` has finished on the GPU.
#[derive(Clone, Copy, Debug)]
pub(crate) struct Clock {
    pub frame: u64,
    pub done: u64,
}

impl Clock {
    pub fn new() -> Self {
        Clock { frame: 1, done: 0 }
    }

    /// Invariant kept: frame >= 1, done < frame, both never go backwards.
    pub fn begin(&mut self, frame: u64, gpu_done_through: u64) {
        self.frame = frame.max(self.frame).max(1);
        self.done = gpu_done_through.min(self.frame - 1).max(self.done);
    }

    /// An object last used in frame `last_use` may be destroyed / recycled.
    pub fn idle(&self, last_use: u64) -> bool {
        last_use <= self.done
    }
}

pub(crate) type Destroy<D = ash::Device> = Box<dyn FnOnce(&D) + Send>;

/// Objects retired while a frame may still use them; destroyed once the clock passes their last use.
/// `D` = what the destructors get (the device; `()` in tests).
pub(crate) struct Graveyard<D = ash::Device> {
    items: Vec<(u64, Destroy<D>)>,
}

impl<D> Graveyard<D> {
    pub fn new() -> Self {
        Graveyard { items: Vec::new() }
    }

    /// Destroy now when idle, else later. Items always run in the order they were retired (an earlier
    /// item may free a descriptor set from a pool a later item destroys), so an idle item first lets
    /// every earlier idle one run.
    pub fn retire(&mut self, dev: &D, clock: &Clock, last_use: u64, f: Destroy<D>) {
        self.items.push((last_use, f));
        if clock.idle(last_use) {
            self.collect(dev, clock);
        }
    }

    pub fn collect(&mut self, dev: &D, clock: &Clock) {
        if self.items.iter().all(|(t, _)| !clock.idle(*t)) {
            return;
        }
        let items = std::mem::take(&mut self.items);
        for (t, f) in items {
            if clock.idle(t) {
                f(dev);
            } else {
                self.items.push((t, f));
            }
        }
    }

    /// Teardown: the GPU is idle.
    pub fn destroy_all(&mut self, dev: &D) {
        for (_, f) in std::mem::take(&mut self.items) {
            f(dev);
        }
    }

    #[cfg(test)]
    pub fn len(&self) -> usize {
        self.items.len()
    }
}

pub(crate) const COLOR_RANGE: vk::ImageSubresourceRange = vk::ImageSubresourceRange {
    aspect_mask: vk::ImageAspectFlags::COLOR,
    base_mip_level: 0,
    level_count: 1,
    base_array_layer: 0,
    layer_count: 1,
};

pub(crate) const COLOR_LAYERS: vk::ImageSubresourceLayers = vk::ImageSubresourceLayers {
    aspect_mask: vk::ImageAspectFlags::COLOR,
    mip_level: 0,
    base_array_layer: 0,
    layer_count: 1,
};

/// One image barrier on the colour subresource (Classic `barrier()`).
#[allow(clippy::too_many_arguments)]
pub(crate) fn barrier(
    dev: &ash::Device,
    cmd: vk::CommandBuffer,
    img: vk::Image,
    from: vk::ImageLayout,
    to: vk::ImageLayout,
    src_stage: vk::PipelineStageFlags,
    src_access: vk::AccessFlags,
    dst_stage: vk::PipelineStageFlags,
    dst_access: vk::AccessFlags,
) {
    let b = vk::ImageMemoryBarrier::default()
        .old_layout(from)
        .new_layout(to)
        .src_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
        .dst_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
        .image(img)
        .subresource_range(COLOR_RANGE)
        .src_access_mask(src_access)
        .dst_access_mask(dst_access);
    // SAFETY: `cmd` is in the recording state on this thread (caller contract), `img` a live image.
    unsafe {
        dev.cmd_pipeline_barrier(cmd, src_stage, dst_stage, vk::DependencyFlags::empty(), &[], &[], &[b]);
    }
}

pub(crate) fn make_view(dev: &ash::Device, img: vk::Image, fmt: vk::Format) -> Result<vk::ImageView, FxError> {
    let ci = vk::ImageViewCreateInfo::default()
        .image(img)
        .view_type(vk::ImageViewType::TYPE_2D)
        .format(fmt)
        .subresource_range(COLOR_RANGE);
    // SAFETY: valid create info; `img` is a live image of this device.
    Ok(unsafe { dev.create_image_view(&ci, None) }?)
}

pub(crate) fn shader(dev: &ash::Device, code: &[u32]) -> Result<vk::ShaderModule, FxError> {
    let ci = vk::ShaderModuleCreateInfo::default().code(code);
    // SAFETY: `code` is a complete SPIR-V module (build.rs checked the magic; tests check the bytes).
    Ok(unsafe { dev.create_shader_module(&ci, None) }?)
}

/// Linear or nearest sampler, clamp-to-edge on U/V/W, mipmap nearest.
pub(crate) fn sampler(dev: &ash::Device, filter: vk::Filter) -> Result<vk::Sampler, FxError> {
    let ci = vk::SamplerCreateInfo::default()
        .mag_filter(filter)
        .min_filter(filter)
        .mipmap_mode(vk::SamplerMipmapMode::NEAREST)
        .address_mode_u(vk::SamplerAddressMode::CLAMP_TO_EDGE)
        .address_mode_v(vk::SamplerAddressMode::CLAMP_TO_EDGE)
        .address_mode_w(vk::SamplerAddressMode::CLAMP_TO_EDGE);
    // SAFETY: valid create info.
    Ok(unsafe { dev.create_sampler(&ci, None) }?)
}

/// Descriptor set layout: binding 0 = one combined image sampler for the fragment stage.
pub(crate) fn cis_layout(dev: &ash::Device) -> Result<vk::DescriptorSetLayout, FxError> {
    let b = [vk::DescriptorSetLayoutBinding::default()
        .binding(0)
        .descriptor_type(vk::DescriptorType::COMBINED_IMAGE_SAMPLER)
        .descriptor_count(1)
        .stage_flags(vk::ShaderStageFlags::FRAGMENT)];
    let ci = vk::DescriptorSetLayoutCreateInfo::default().bindings(&b);
    // SAFETY: valid create info.
    Ok(unsafe { dev.create_descriptor_set_layout(&ci, None) }?)
}

pub(crate) fn pipeline_layout(
    dev: &ash::Device,
    sets: &[vk::DescriptorSetLayout],
    stages: vk::ShaderStageFlags,
    push_size: u32,
) -> Result<vk::PipelineLayout, FxError> {
    let pcr = [vk::PushConstantRange::default().stage_flags(stages).offset(0).size(push_size)];
    let ci = vk::PipelineLayoutCreateInfo::default().set_layouts(sets).push_constant_ranges(&pcr);
    // SAFETY: valid create info; the set layouts are live.
    Ok(unsafe { dev.create_pipeline_layout(&ci, None) }?)
}

/// A FREE_DESCRIPTOR_SET pool of `n` sets of `ty`.
pub(crate) fn descriptor_pool(dev: &ash::Device, ty: vk::DescriptorType, n: u32, free: bool) -> Result<vk::DescriptorPool, FxError> {
    let ps = [vk::DescriptorPoolSize { ty, descriptor_count: n }];
    let flags = if free { vk::DescriptorPoolCreateFlags::FREE_DESCRIPTOR_SET } else { vk::DescriptorPoolCreateFlags::empty() };
    let ci = vk::DescriptorPoolCreateInfo::default().flags(flags).max_sets(n).pool_sizes(&ps);
    // SAFETY: valid create info.
    Ok(unsafe { dev.create_descriptor_pool(&ci, None) }?)
}

/// One set from `pool`, binding 0 = `view` sampled through `sampler` in `layout`.
pub(crate) fn image_set(
    dev: &ash::Device,
    pool: vk::DescriptorPool,
    dsl: vk::DescriptorSetLayout,
    sampler: vk::Sampler,
    view: vk::ImageView,
    layout: vk::ImageLayout,
) -> Result<vk::DescriptorSet, FxError> {
    let layouts = [dsl];
    let ai = vk::DescriptorSetAllocateInfo::default().descriptor_pool(pool).set_layouts(&layouts);
    // SAFETY: valid allocate info; pool and layout are live.
    let ds = unsafe { dev.allocate_descriptor_sets(&ai) }?.into_iter().next().ok_or(FxError::Vk(vk::Result::ERROR_OUT_OF_POOL_MEMORY))?;
    let ii = [vk::DescriptorImageInfo { sampler, image_view: view, image_layout: layout }];
    let wr = [vk::WriteDescriptorSet::default()
        .dst_set(ds)
        .dst_binding(0)
        .descriptor_type(vk::DescriptorType::COMBINED_IMAGE_SAMPLER)
        .image_info(&ii)];
    // SAFETY: `ds` was just allocated and is not in use by any command buffer.
    unsafe { dev.update_descriptor_sets(&wr, &[]) };
    Ok(ds)
}

/// The dependency pair of a one-attachment render pass: `ext_stages/ext_access` = who touched the
/// target before (first) and who touches it after (second); the subpass writes the colour attachment
/// (and reads it with LOAD: `read_attachment`).
pub(crate) struct RpDeps {
    pub ext_stages_in: vk::PipelineStageFlags,
    pub ext_access_in: vk::AccessFlags,
    pub ext_stages_out: vk::PipelineStageFlags,
    pub ext_access_out: vk::AccessFlags,
    pub read_attachment: bool,
}

pub(crate) fn render_pass(
    dev: &ash::Device,
    fmt: vk::Format,
    load: vk::AttachmentLoadOp,
    initial: vk::ImageLayout,
    final_layout: vk::ImageLayout,
    deps: &RpDeps,
) -> Result<vk::RenderPass, FxError> {
    let att = [vk::AttachmentDescription::default()
        .format(fmt)
        .samples(vk::SampleCountFlags::TYPE_1)
        .load_op(load)
        .store_op(vk::AttachmentStoreOp::STORE)
        .stencil_load_op(vk::AttachmentLoadOp::DONT_CARE)
        .stencil_store_op(vk::AttachmentStoreOp::DONT_CARE)
        .initial_layout(initial)
        .final_layout(final_layout)];
    let refs = [vk::AttachmentReference { attachment: 0, layout: vk::ImageLayout::COLOR_ATTACHMENT_OPTIMAL }];
    let sub = [vk::SubpassDescription::default()
        .pipeline_bind_point(vk::PipelineBindPoint::GRAPHICS)
        .color_attachments(&refs)];
    let att_access = if deps.read_attachment {
        vk::AccessFlags::COLOR_ATTACHMENT_READ | vk::AccessFlags::COLOR_ATTACHMENT_WRITE
    } else {
        vk::AccessFlags::COLOR_ATTACHMENT_WRITE
    };
    let dp = [
        vk::SubpassDependency::default()
            .src_subpass(vk::SUBPASS_EXTERNAL)
            .dst_subpass(0)
            .src_stage_mask(deps.ext_stages_in)
            .dst_stage_mask(vk::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT)
            .src_access_mask(deps.ext_access_in)
            .dst_access_mask(att_access),
        vk::SubpassDependency::default()
            .src_subpass(0)
            .dst_subpass(vk::SUBPASS_EXTERNAL)
            .src_stage_mask(vk::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT)
            .dst_stage_mask(deps.ext_stages_out)
            .src_access_mask(vk::AccessFlags::COLOR_ATTACHMENT_WRITE)
            .dst_access_mask(deps.ext_access_out),
    ];
    let ci = vk::RenderPassCreateInfo::default().attachments(&att).subpasses(&sub).dependencies(&dp);
    // SAFETY: valid create info.
    Ok(unsafe { dev.create_render_pass(&ci, None) }?)
}

/// Classic's full-quad post pipeline (`createPostPipeline`): `vert` + `frag`, no vertex input,
/// TRIANGLE_STRIP (4 vertices), dynamic viewport + scissor, fill, no culling, CCW, 1 sample, no
/// pipeline cache. `blend` = None: opaque, write mask RGBA; Some: that attachment state.
pub(crate) fn quad_pipeline(
    dev: &ash::Device,
    vert: vk::ShaderModule,
    frag: vk::ShaderModule,
    layout: vk::PipelineLayout,
    rp: vk::RenderPass,
    blend: Option<vk::PipelineColorBlendAttachmentState>,
) -> Result<vk::Pipeline, FxError> {
    let entry = c"main";
    let st = [
        vk::PipelineShaderStageCreateInfo::default().stage(vk::ShaderStageFlags::VERTEX).module(vert).name(entry),
        vk::PipelineShaderStageCreateInfo::default().stage(vk::ShaderStageFlags::FRAGMENT).module(frag).name(entry),
    ];
    let vi = vk::PipelineVertexInputStateCreateInfo::default();
    let ia = vk::PipelineInputAssemblyStateCreateInfo::default().topology(vk::PrimitiveTopology::TRIANGLE_STRIP);
    let dyn_states = [vk::DynamicState::VIEWPORT, vk::DynamicState::SCISSOR];
    let ds = vk::PipelineDynamicStateCreateInfo::default().dynamic_states(&dyn_states);
    let vp = vk::PipelineViewportStateCreateInfo::default().viewport_count(1).scissor_count(1);
    let rs = vk::PipelineRasterizationStateCreateInfo::default()
        .polygon_mode(vk::PolygonMode::FILL)
        .cull_mode(vk::CullModeFlags::NONE)
        .front_face(vk::FrontFace::COUNTER_CLOCKWISE)
        .line_width(1.0);
    let ms = vk::PipelineMultisampleStateCreateInfo::default().rasterization_samples(vk::SampleCountFlags::TYPE_1);
    let ba = [blend.unwrap_or(vk::PipelineColorBlendAttachmentState {
        blend_enable: vk::FALSE,
        color_write_mask: vk::ColorComponentFlags::RGBA,
        ..Default::default()
    })];
    let cb = vk::PipelineColorBlendStateCreateInfo::default().attachments(&ba);
    let pi = [vk::GraphicsPipelineCreateInfo::default()
        .stages(&st)
        .vertex_input_state(&vi)
        .input_assembly_state(&ia)
        .viewport_state(&vp)
        .rasterization_state(&rs)
        .multisample_state(&ms)
        .color_blend_state(&cb)
        .dynamic_state(&ds)
        .layout(layout)
        .render_pass(rp)
        .subpass(0)];
    // SAFETY: valid create info; modules, layout and render pass are live.
    match unsafe { dev.create_graphics_pipelines(vk::PipelineCache::null(), &pi, None) } {
        Ok(v) => v.into_iter().next().ok_or(FxError::Vk(vk::Result::ERROR_UNKNOWN)),
        Err((v, r)) => {
            for p in v {
                if p != vk::Pipeline::null() {
                    // SAFETY: a pipeline this call created; never used.
                    unsafe { dev.destroy_pipeline(p, None) };
                }
            }
            Err(FxError::Vk(r))
        }
    }
}

/// A device-local (else any type, else type 0 — Classic) 2D image with bound memory.
pub(crate) fn create_image(
    fxd: &FxDevice,
    fmt: vk::Format,
    w: u32,
    h: u32,
    usage: vk::ImageUsageFlags,
    what: &str,
) -> Result<(vk::Image, vk::DeviceMemory), FxError> {
    let dev = &fxd.device;
    let ii = vk::ImageCreateInfo::default()
        .image_type(vk::ImageType::TYPE_2D)
        .format(fmt)
        .extent(vk::Extent3D { width: w, height: h, depth: 1 })
        .mip_levels(1)
        .array_layers(1)
        .samples(vk::SampleCountFlags::TYPE_1)
        .tiling(vk::ImageTiling::OPTIMAL)
        .usage(usage)
        .sharing_mode(vk::SharingMode::EXCLUSIVE)
        .initial_layout(vk::ImageLayout::UNDEFINED);
    // SAFETY: valid create info.
    let img = match unsafe { dev.create_image(&ii, None) } {
        Ok(i) => i,
        Err(r) => {
            fx_log("error", &format!("effects: {what} image {w}x{h}: vkCreateImage {}", r.as_raw()));
            return Err(FxError::Vk(r));
        }
    };
    // SAFETY: `img` was just created.
    let req = unsafe { dev.get_image_memory_requirements(img) };
    let idx = fxd
        .memtype(req.memory_type_bits, vk::MemoryPropertyFlags::DEVICE_LOCAL)
        .or_else(|| fxd.memtype(req.memory_type_bits, vk::MemoryPropertyFlags::empty()))
        .unwrap_or(0);
    let mai = vk::MemoryAllocateInfo::default().allocation_size(req.size).memory_type_index(idx);
    // SAFETY: valid allocate info.
    let mem = match unsafe { dev.allocate_memory(&mai, None) } {
        Ok(m) => m,
        Err(r) => {
            fx_log(
                "error",
                &format!("effects: {what} image {w}x{h} ({} bytes): vkAllocateMemory {}", req.size, r.as_raw()),
            );
            // SAFETY: never used.
            unsafe { dev.destroy_image(img, None) };
            return Err(FxError::Vk(r));
        }
    };
    // SAFETY: fresh image and memory of the required size/type.
    if let Err(r) = unsafe { dev.bind_image_memory(img, mem, 0) } {
        // SAFETY: never used.
        unsafe {
            dev.destroy_image(img, None);
            dev.free_memory(mem, None);
        }
        return Err(FxError::Vk(r));
    }
    Ok((img, mem))
}

/// A render pass over the whole of a `w x h` framebuffer with viewport + scissor set to it.
pub(crate) fn begin_full_pass(
    dev: &ash::Device,
    cmd: vk::CommandBuffer,
    rp: vk::RenderPass,
    fb: vk::Framebuffer,
    w: u32,
    h: u32,
) {
    let area = vk::Rect2D { offset: vk::Offset2D { x: 0, y: 0 }, extent: vk::Extent2D { width: w, height: h } };
    let rpi = vk::RenderPassBeginInfo::default().render_pass(rp).framebuffer(fb).render_area(area);
    let vp = vk::Viewport { x: 0.0, y: 0.0, width: w as f32, height: h as f32, min_depth: 0.0, max_depth: 1.0 };
    // SAFETY: `cmd` is recording outside a render pass; rp/fb are live and compatible.
    unsafe {
        dev.cmd_begin_render_pass(cmd, &rpi, vk::SubpassContents::INLINE);
        dev.cmd_set_viewport(cmd, 0, &[vp]);
        dev.cmd_set_scissor(cmd, 0, &[area]);
    }
}

pub(crate) fn framebuffer(dev: &ash::Device, rp: vk::RenderPass, view: vk::ImageView, w: u32, h: u32) -> Result<vk::Framebuffer, FxError> {
    let views = [view];
    let ci = vk::FramebufferCreateInfo::default().render_pass(rp).attachments(&views).width(w).height(h).layers(1);
    // SAFETY: valid create info; render pass and view are live.
    Ok(unsafe { dev.create_framebuffer(&ci, None) }?)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn clock_keeps_done_below_frame() {
        let mut c = Clock::new();
        assert_eq!((c.frame, c.done), (1, 0));
        c.begin(5, 9);
        assert_eq!((c.frame, c.done), (5, 4));
        c.begin(3, 1); // never backwards
        assert_eq!((c.frame, c.done), (5, 4));
        c.begin(8, 5);
        assert!(c.idle(5) && !c.idle(6) && !c.idle(8));
    }

    #[test]
    fn graveyard_waits_for_last_use() {
        use std::sync::atomic::{AtomicU32, Ordering};
        use std::sync::Arc;
        let hits = Arc::new(AtomicU32::new(0));
        let mut g: Graveyard<()> = Graveyard::new();
        let mut c = Clock::new();
        c.begin(10, 7);
        let h = hits.clone();
        g.retire(&(), &c, 7, Box::new(move |_| { h.fetch_add(1, Ordering::SeqCst); })); // idle: now
        assert_eq!((hits.load(Ordering::SeqCst), g.len()), (1, 0));
        for last in [8u64, 9, 10] {
            let h = hits.clone();
            g.retire(&(), &c, last, Box::new(move |_| { h.fetch_add(1, Ordering::SeqCst); }));
        }
        assert_eq!((hits.load(Ordering::SeqCst), g.len()), (1, 3));
        c.begin(11, 9);
        g.collect(&(), &c);
        assert_eq!((hits.load(Ordering::SeqCst), g.len()), (3, 1));
        g.destroy_all(&());
        assert_eq!((hits.load(Ordering::SeqCst), g.len()), (4, 0));
    }

    #[test]
    fn graveyard_keeps_retire_order() {
        use std::sync::{Arc, Mutex};
        let log = Arc::new(Mutex::new(Vec::new()));
        let push = |tag: &'static str| {
            let l = log.clone();
            Box::new(move |_: &()| l.lock().unwrap_or_else(|p| p.into_inner()).push(tag)) as Destroy<()>
        };
        let mut g: Graveyard<()> = Graveyard::new();
        let mut c = Clock::new();
        c.begin(5, 3);
        g.retire(&(), &c, 4, push("set freed from pool")); // pending
        c.begin(6, 4); // frame 4 done, nobody collected yet
        g.retire(&(), &c, 4, push("pool destroyed")); // idle: must not overtake the first
        assert_eq!(*log.lock().unwrap_or_else(|p| p.into_inner()), vec!["set freed from pool", "pool destroyed"]);
        assert_eq!(g.len(), 0);
    }

    #[test]
    fn memtype_picks_first_match() {
        let mut mp = vk::PhysicalDeviceMemoryProperties { memory_type_count: 3, ..Default::default() };
        mp.memory_types[0].property_flags = vk::MemoryPropertyFlags::HOST_VISIBLE;
        mp.memory_types[1].property_flags = vk::MemoryPropertyFlags::DEVICE_LOCAL;
        mp.memory_types[2].property_flags =
            vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_COHERENT;
        assert_eq!(memtype_in(&mp, 0b111, vk::MemoryPropertyFlags::DEVICE_LOCAL), Some(1));
        assert_eq!(memtype_in(&mp, 0b101, vk::MemoryPropertyFlags::DEVICE_LOCAL), None);
        let hc = vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_COHERENT;
        assert_eq!(memtype_in(&mp, 0b111, hc), Some(2));
        assert_eq!(memtype_in(&mp, 0b110, vk::MemoryPropertyFlags::empty()), Some(1));
    }
}
