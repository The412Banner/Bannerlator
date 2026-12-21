// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-FileCopyrightText: Copyright 2025 lsfg-vk
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Rust port of Bannerlator's `winlator/lsfg/lsfg_common.{hpp,cpp}`, ported into Bannerlator's
// compositor from WinNative (GPL-3.0-or-later), whose LSFG port is credited to Camille LaVey /
// the Eden Emulator Project and follows upstream lsfg-vk (PancakeTAS).
//
// The C++ chain objects point at each other's images; here every image lives in one `Arena`
// owned by the chain and is referred to by index, so the layout tracking the barriers rely on
// (`LsfgImage::Layout/SetLayout`) stays in one place.

use std::collections::BTreeMap;
use std::sync::Arc;

use ash::vk;

use super::shaders::Shaders;
use crate::vkutil::{find_memory_type, image_barrier, write_mapped, Mapped, COLOR_RANGE};

pub const DEFAULT_FORMAT: vk::Format = vk::Format::R8G8B8A8_UNORM;
pub const FLOW_FORMAT: vk::Format = vk::Format::R8_UNORM;
pub const MOTION_FORMAT: vk::Format = vk::Format::R16G16B16A16_SFLOAT;

pub const HISTORY_SLOTS: usize = 3;
pub const MAX_TARGETS: usize = 7;
pub const MAX_GENERATIONS: usize = 3;
pub const MIP_LEVELS: usize = 7;
pub const GENERATION_SLOTS: usize = MAX_GENERATIONS * (MAX_GENERATIONS + 1) / 2;

pub const ALPHA_SHADERS: [u32; 4] = [290, 291, 292, 293];
pub const BETA_SHADERS: [u32; 5] = [298, 299, 300, 301, 302];
pub const GAMMA_SHADERS: [u32; 5] = [280, 282, 283, 284, 285];
pub const DELTA_SHADERS: [u32; 10] = [280, 286, 287, 288, 289, 281, 294, 295, 296, 297];

const DESCRIPTORS_PER_TYPE: u32 = 4096;

/// `LsfgGenerationSlot`: slot of generated frame `generation` when `count` are generated.
pub const fn generation_slot(count: usize, generation: usize) -> usize {
    count.saturating_sub(1) * count / 2 + generation
}
pub fn timestamp(generation: usize, count: usize) -> f32 {
    (generation + 1) as f32 / (count + 1) as f32
}
pub const fn slot_count(slot: usize) -> usize {
    let mut count = 1;
    while generation_slot(count + 1, 0) <= slot {
        count += 1;
    }
    count
}
pub fn slot_timestamp(slot: usize) -> f32 {
    let count = slot_count(slot);
    timestamp(slot - generation_slot(count, 0), count)
}

/// `LsfgConstants` (std140 UBO, 48 bytes): input_offset[2], first_iter, first_iter_s,
/// advanced_color_kind, hdr_support, resolution_inv_scale, timestamp, ui_threshold, pad[3].
pub const CONSTANTS_SIZE: u64 = 48;
pub fn constants_bytes(first_iter: bool, first_iter_s: bool, flow_scale: f32, ts: f32) -> [u8; 48] {
    let mut b = [0u8; 48];
    b[8..12].copy_from_slice(&u32::from(first_iter).to_le_bytes());
    b[12..16].copy_from_slice(&u32::from(first_iter_s).to_le_bytes());
    b[24..28].copy_from_slice(&(1.0f32 / flow_scale).to_le_bytes());
    b[28..32].copy_from_slice(&ts.to_le_bytes());
    b[32..36].copy_from_slice(&0.5f32.to_le_bytes());
    b
}

/// What the device offers LSFG 4 beyond the 3.1 gates (probed before vkCreateDevice).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Lsfg4Caps {
    /// shaderFloat16 enabled at device creation (the half-precision shaders need it).
    pub float16: bool,
    /// The first internal format without format-less storage writes, None when all have them.
    pub missing_format: Option<vk::Format>,
    /// RGBA16F (the HDR frames) has format-less storage writes.
    pub rgba16f: bool,
}

/// The device plus what `lsfg::Device` cached (memory properties).
#[derive(Clone)]
pub struct Ctx {
    pub dev: Arc<ash::Device>,
    pub mem: vk::PhysicalDeviceMemoryProperties,
    pub lsfg4: Lsfg4Caps,
    /// Queue family of the device's queue (LSFG 4 records its prepass into secondary command buffers).
    pub queue_family: u32,
}

pub type ImgId = usize;

#[derive(Clone, Copy, Debug)]
pub struct Img {
    pub image: vk::Image,
    pub view: vk::ImageView,
    memory: vk::DeviceMemory,
    pub extent: vk::Extent2D,
    pub layout: vk::ImageLayout,
}

/// Every image of one chain (`LsfgImage` instances).
#[derive(Default)]
pub struct Arena {
    imgs: Vec<Img>,
}

impl Arena {
    /// `LsfgImage(device, extent, format)`: TRANSFER_SRC|TRANSFER_DST|STORAGE|SAMPLED,
    /// OPTIMAL, DEVICE_LOCAL, extent clamped to at least 1x1. None when any step fails.
    pub fn create(&mut self, ctx: &Ctx, extent: vk::Extent2D, format: vk::Format) -> Option<ImgId> {
        let extent = vk::Extent2D { width: extent.width.max(1), height: extent.height.max(1) };
        let dev = &ctx.dev;
        let ci = vk::ImageCreateInfo {
            image_type: vk::ImageType::TYPE_2D,
            format,
            extent: vk::Extent3D { width: extent.width, height: extent.height, depth: 1 },
            mip_levels: 1,
            array_layers: 1,
            samples: vk::SampleCountFlags::TYPE_1,
            tiling: vk::ImageTiling::OPTIMAL,
            usage: vk::ImageUsageFlags::TRANSFER_SRC
                | vk::ImageUsageFlags::TRANSFER_DST
                | vk::ImageUsageFlags::STORAGE
                | vk::ImageUsageFlags::SAMPLED,
            sharing_mode: vk::SharingMode::EXCLUSIVE,
            initial_layout: vk::ImageLayout::UNDEFINED,
            ..Default::default()
        };
        let mut img = Img {
            image: vk::Image::null(),
            view: vk::ImageView::null(),
            memory: vk::DeviceMemory::null(),
            extent,
            layout: vk::ImageLayout::UNDEFINED,
        };
        // SAFETY: valid device; every handle made here is kept in the arena or freed below.
        let ok = unsafe {
            (|| -> Option<()> {
                img.image = dev.create_image(&ci, None).ok()?;
                let req = dev.get_image_memory_requirements(img.image);
                let idx = find_memory_type(&ctx.mem, req.memory_type_bits, vk::MemoryPropertyFlags::DEVICE_LOCAL)?;
                let ai = vk::MemoryAllocateInfo { allocation_size: req.size, memory_type_index: idx, ..Default::default() };
                img.memory = dev.allocate_memory(&ai, None).ok()?;
                // Classic ignores the bind result; a failure here shows up as a failed view.
                let _ = dev.bind_image_memory(img.image, img.memory, 0);
                let vi = vk::ImageViewCreateInfo {
                    image: img.image,
                    view_type: vk::ImageViewType::TYPE_2D,
                    format,
                    subresource_range: COLOR_RANGE,
                    ..Default::default()
                };
                img.view = dev.create_image_view(&vi, None).ok()?;
                Some(())
            })()
        };
        if ok.is_none() {
            Self::free(dev, &img);
            return None;
        }
        self.imgs.push(img);
        Some(self.imgs.len() - 1)
    }

    fn free(dev: &ash::Device, img: &Img) {
        // SAFETY: handles belong to `dev`, no command buffer that uses them is pending (the
        // chain is only dropped after the device went idle); null handles are skipped.
        unsafe {
            if img.view != vk::ImageView::null() {
                dev.destroy_image_view(img.view, None);
            }
            if img.image != vk::Image::null() {
                dev.destroy_image(img.image, None);
            }
            if img.memory != vk::DeviceMemory::null() {
                dev.free_memory(img.memory, None);
            }
        }
    }

    pub fn destroy(&mut self, dev: &ash::Device) {
        for img in &self.imgs {
            Self::free(dev, img);
        }
        self.imgs.clear();
    }

    pub fn get(&self, id: ImgId) -> Option<&Img> {
        self.imgs.get(id)
    }
    pub fn view(&self, id: ImgId) -> vk::ImageView {
        self.imgs.get(id).map_or(vk::ImageView::null(), |i| i.view)
    }
    pub fn extent(&self, id: ImgId) -> vk::Extent2D {
        self.imgs.get(id).map_or(vk::Extent2D::default(), |i| i.extent)
    }
    pub fn set_layout(&mut self, id: ImgId, layout: vk::ImageLayout) {
        if let Some(i) = self.imgs.get_mut(id) {
            i.layout = layout;
        }
    }
}

/// Host-visible uniform buffer, persistently mapped (`lsfg::Buffer`).
struct Buffer {
    buffer: vk::Buffer,
    memory: vk::DeviceMemory,
    mapped: Mapped,
}

impl Buffer {
    fn new(ctx: &Ctx, size: u64) -> Option<Buffer> {
        let dev = &ctx.dev;
        let mut b = Buffer { buffer: vk::Buffer::null(), memory: vk::DeviceMemory::null(), mapped: Mapped::default() };
        let ci = vk::BufferCreateInfo {
            size,
            usage: vk::BufferUsageFlags::UNIFORM_BUFFER | vk::BufferUsageFlags::TRANSFER_DST,
            sharing_mode: vk::SharingMode::EXCLUSIVE,
            ..Default::default()
        };
        // SAFETY: valid device; created handles are returned in `b` or freed on failure.
        let ok = unsafe {
            (|| -> Option<()> {
                b.buffer = dev.create_buffer(&ci, None).ok()?;
                let req = dev.get_buffer_memory_requirements(b.buffer);
                let want = vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_COHERENT;
                let idx = find_memory_type(&ctx.mem, req.memory_type_bits, want)?;
                let ai = vk::MemoryAllocateInfo { allocation_size: req.size, memory_type_index: idx, ..Default::default() };
                b.memory = dev.allocate_memory(&ai, None).ok()?;
                let _ = dev.bind_buffer_memory(b.buffer, b.memory, 0);
                let p = dev.map_memory(b.memory, 0, vk::WHOLE_SIZE, vk::MemoryMapFlags::empty()).ok()?;
                b.mapped = Mapped(p.cast());
                Some(())
            })()
        };
        if ok.is_none() {
            b.destroy(dev);
            return None;
        }
        Some(b)
    }

    fn destroy(&mut self, dev: &ash::Device) {
        // SAFETY: handles belong to `dev` and are idle; null handles are skipped.
        unsafe {
            if !self.mapped.0.is_null() {
                dev.unmap_memory(self.memory);
                self.mapped = Mapped::default();
            }
            if self.buffer != vk::Buffer::null() {
                dev.destroy_buffer(self.buffer, None);
            }
            if self.memory != vk::DeviceMemory::null() {
                dev.free_memory(self.memory, None);
            }
        }
        self.buffer = vk::Buffer::null();
        self.memory = vk::DeviceMemory::null();
    }
}

/// Samplers, constant buffers and 1x1 dummies shared by a chain (`LsfgResources`).
pub struct Resources {
    flow_scale: f32,
    samplers: BTreeMap<u64, vk::Sampler>,
    buffers: BTreeMap<u64, Buffer>,
    dummies: BTreeMap<i32, ImgId>,
    dummies_ready: bool,
}

impl Resources {
    pub fn new(flow_scale: f32) -> Self {
        Resources { flow_scale, samplers: BTreeMap::new(), buffers: BTreeMap::new(), dummies: BTreeMap::new(), dummies_ready: false }
    }

    /// Default sampler: CLAMP_TO_BORDER, compare NEVER, transparent-black border.
    pub fn sampler_default(&mut self, ctx: &Ctx) -> vk::Sampler {
        self.sampler(ctx, vk::SamplerAddressMode::CLAMP_TO_BORDER, vk::CompareOp::NEVER, false)
    }

    pub fn sampler(&mut self, ctx: &Ctx, mode: vk::SamplerAddressMode, compare: vk::CompareOp, white: bool) -> vk::Sampler {
        let key = (mode.as_raw() as u32 as u64) | ((compare.as_raw() as u32 as u64) << 8) | (u64::from(white) << 16);
        if let Some(s) = self.samplers.get(&key) {
            return *s;
        }
        let ci = vk::SamplerCreateInfo {
            mag_filter: vk::Filter::LINEAR,
            min_filter: vk::Filter::LINEAR,
            mipmap_mode: vk::SamplerMipmapMode::LINEAR,
            address_mode_u: mode,
            address_mode_v: mode,
            address_mode_w: mode,
            anisotropy_enable: vk::FALSE,
            compare_enable: vk::FALSE,
            compare_op: compare,
            max_lod: vk::LOD_CLAMP_NONE,
            border_color: if white { vk::BorderColor::FLOAT_OPAQUE_WHITE } else { vk::BorderColor::FLOAT_TRANSPARENT_BLACK },
            unnormalized_coordinates: vk::FALSE,
            ..Default::default()
        };
        // SAFETY: valid device and create info. Classic caches a failed (null) sampler too.
        let s = unsafe { ctx.dev.create_sampler(&ci, None) }.unwrap_or(vk::Sampler::null());
        self.samplers.insert(key, s);
        s
    }

    /// A uniform buffer holding `bytes`, made once per `key` (keys with bit 63 set are free for
    /// callers; the 3.1 constants below never set it). Null when it cannot be made.
    pub fn raw_buffer(&mut self, ctx: &Ctx, key: u64, bytes: &[u8]) -> vk::Buffer {
        let key = key | (1u64 << 63);
        if let Some(b) = self.buffers.get(&key) {
            return b.buffer;
        }
        let Some(b) = Buffer::new(ctx, bytes.len() as u64) else {
            return vk::Buffer::null();
        };
        // SAFETY: `b.mapped` maps the whole buffer of `bytes.len()` just created; nothing else uses it.
        unsafe { write_mapped(b.mapped.0, bytes) };
        let handle = b.buffer;
        self.buffers.insert(key, b);
        handle
    }

    /// Constant buffer for (timestamp, first_iter, first_iter_s); null when it cannot be made.
    pub fn buffer(&mut self, ctx: &Ctx, ts: f32, first_iter: bool, first_iter_s: bool) -> vk::Buffer {
        let key = u64::from(ts.to_bits()) | (u64::from(first_iter) << 32) | (u64::from(first_iter_s) << 33);
        if let Some(b) = self.buffers.get(&key) {
            return b.buffer;
        }
        let Some(b) = Buffer::new(ctx, CONSTANTS_SIZE) else {
            return vk::Buffer::null();
        };
        let bytes = constants_bytes(first_iter, first_iter_s, self.flow_scale, ts);
        // SAFETY: `b.mapped` maps the whole 48-byte buffer just created; nothing else uses it.
        unsafe { write_mapped(b.mapped.0, &bytes) };
        let handle = b.buffer;
        self.buffers.insert(key, b);
        handle
    }

    /// 1x1 image of `format` (descriptor stand-in for a missing input).
    pub fn dummy(&mut self, ctx: &Ctx, arena: &mut Arena, format: vk::Format) -> Option<ImgId> {
        if let Some(id) = self.dummies.get(&format.as_raw()) {
            return Some(*id);
        }
        let id = arena.create(ctx, vk::Extent2D { width: 1, height: 1 }, format)?;
        self.dummies.insert(format.as_raw(), id);
        self.dummies_ready = false;
        Some(id)
    }

    /// First use: UNDEFINED → GENERAL for every dummy.
    pub fn prepare_dummies(&mut self, dev: &ash::Device, cmd: vk::CommandBuffer, arena: &mut Arena) {
        if self.dummies_ready || self.dummies.is_empty() {
            return;
        }
        let mut bars = Vec::new();
        for id in self.dummies.values() {
            if let Some(img) = arena.get(*id) {
                bars.push(image_barrier(
                    img.image,
                    vk::AccessFlags::empty(),
                    vk::AccessFlags::SHADER_READ,
                    vk::ImageLayout::UNDEFINED,
                    vk::ImageLayout::GENERAL,
                ));
                arena.set_layout(*id, vk::ImageLayout::GENERAL);
            }
        }
        if !bars.is_empty() {
            // SAFETY: `cmd` is the caller's command buffer in the recording state.
            unsafe {
                dev.cmd_pipeline_barrier(
                    cmd,
                    vk::PipelineStageFlags::TOP_OF_PIPE,
                    vk::PipelineStageFlags::COMPUTE_SHADER,
                    vk::DependencyFlags::empty(),
                    &[],
                    &[],
                    &bars,
                )
            };
        }
        self.dummies_ready = true;
    }

    pub fn destroy(&mut self, dev: &ash::Device) {
        for s in self.samplers.values() {
            if *s != vk::Sampler::null() {
                // SAFETY: sampler created on `dev`, idle.
                unsafe { dev.destroy_sampler(*s, None) };
            }
        }
        self.samplers.clear();
        for b in self.buffers.values_mut() {
            b.destroy(dev);
        }
        self.buffers.clear();
        self.dummies.clear();
    }
}

/// Batched image barriers (`LsfgBarriers`): every image moves to GENERAL, the recorded old
/// layout is the arena's, COMPUTE → COMPUTE.
#[derive(Default)]
pub struct Barriers {
    list: Vec<vk::ImageMemoryBarrier<'static>>,
}

impl Barriers {
    fn push(&mut self, a: &mut Arena, id: ImgId, src: vk::AccessFlags, dst: vk::AccessFlags) -> &mut Self {
        if let Some(img) = a.get(id) {
            self.list.push(image_barrier(img.image, src, dst, img.layout, vk::ImageLayout::GENERAL));
            a.set_layout(id, vk::ImageLayout::GENERAL);
        }
        self
    }
    pub fn w2r(&mut self, a: &mut Arena, id: ImgId) -> &mut Self {
        self.push(a, id, vk::AccessFlags::SHADER_WRITE, vk::AccessFlags::SHADER_READ)
    }
    pub fn r2w(&mut self, a: &mut Arena, id: ImgId) -> &mut Self {
        self.push(a, id, vk::AccessFlags::SHADER_READ, vk::AccessFlags::SHADER_WRITE)
    }
    pub fn w2r_opt(&mut self, a: &mut Arena, id: Option<ImgId>) -> &mut Self {
        match id {
            Some(i) => self.w2r(a, i),
            None => self,
        }
    }
    pub fn w2r_all(&mut self, a: &mut Arena, ids: &[ImgId]) -> &mut Self {
        for id in ids {
            self.w2r(a, *id);
        }
        self
    }
    pub fn r2w_all(&mut self, a: &mut Arena, ids: &[ImgId]) -> &mut Self {
        for id in ids {
            self.r2w(a, *id);
        }
        self
    }
    /// UNDEFINED → GENERAL for an external target (contents discarded).
    pub fn discard_to_write(&mut self, image: vk::Image) -> &mut Self {
        self.list.push(image_barrier(
            image,
            vk::AccessFlags::empty(),
            vk::AccessFlags::SHADER_WRITE,
            vk::ImageLayout::UNDEFINED,
            vk::ImageLayout::GENERAL,
        ));
        self
    }
    pub fn build(&mut self, dev: &ash::Device, cmd: vk::CommandBuffer) {
        if self.list.is_empty() {
            return;
        }
        // SAFETY: `cmd` is recording; the barriers reference live images of this chain or the
        // caller's ring.
        unsafe {
            dev.cmd_pipeline_barrier(
                cmd,
                vk::PipelineStageFlags::COMPUTE_SHADER,
                vk::PipelineStageFlags::COMPUTE_SHADER,
                vk::DependencyFlags::empty(),
                &[],
                &[],
                &self.list,
            )
        };
        self.list.clear();
    }
}

enum Entry {
    Image { ty: vk::DescriptorType, sampler: vk::Sampler, view: vk::ImageView },
    Buffer { buffer: vk::Buffer, size: u64 },
}

/// Fills one descriptor set binding by binding, 0..n in call order (`LsfgDescriptorWriter`).
pub struct Writer {
    set: vk::DescriptorSet,
    entries: Vec<Entry>,
}

impl Writer {
    pub fn new(set: vk::DescriptorSet) -> Self {
        Writer { set, entries: Vec::with_capacity(12) }
    }
    pub fn sampler(mut self, s: vk::Sampler) -> Self {
        self.entries.push(Entry::Image { ty: vk::DescriptorType::SAMPLER, sampler: s, view: vk::ImageView::null() });
        self
    }
    pub fn sampled(mut self, view: vk::ImageView) -> Self {
        self.entries.push(Entry::Image { ty: vk::DescriptorType::SAMPLED_IMAGE, sampler: vk::Sampler::null(), view });
        self
    }
    pub fn sampled_ids(mut self, a: &Arena, ids: &[ImgId]) -> Self {
        for id in ids {
            self = self.sampled(a.view(*id));
        }
        self
    }
    pub fn storage(mut self, view: vk::ImageView) -> Self {
        self.entries.push(Entry::Image { ty: vk::DescriptorType::STORAGE_IMAGE, sampler: vk::Sampler::null(), view });
        self
    }
    pub fn storage_ids(mut self, a: &Arena, ids: &[ImgId]) -> Self {
        for id in ids {
            self = self.storage(a.view(*id));
        }
        self
    }
    pub fn ubo(mut self, buffer: vk::Buffer, size: u64) -> Self {
        self.entries.push(Entry::Buffer { buffer, size });
        self
    }
    pub fn build(self, dev: &ash::Device) {
        if self.entries.is_empty() {
            return;
        }
        let mut images = Vec::new();
        let mut buffers = Vec::new();
        for e in &self.entries {
            match e {
                Entry::Image { sampler, view, .. } => images.push(vk::DescriptorImageInfo {
                    sampler: *sampler,
                    image_view: *view,
                    image_layout: if *view == vk::ImageView::null() {
                        vk::ImageLayout::UNDEFINED
                    } else {
                        vk::ImageLayout::GENERAL
                    },
                }),
                Entry::Buffer { buffer, size } => {
                    buffers.push(vk::DescriptorBufferInfo { buffer: *buffer, offset: 0, range: *size })
                }
            }
        }
        let (mut ii, mut bi) = (0usize, 0usize);
        let mut writes = Vec::with_capacity(self.entries.len());
        for (binding, e) in self.entries.iter().enumerate() {
            let w = vk::WriteDescriptorSet::default().dst_set(self.set).dst_binding(binding as u32);
            match e {
                Entry::Image { ty, .. } => {
                    writes.push(w.descriptor_type(*ty).image_info(&images[ii..ii + 1]));
                    ii += 1;
                }
                Entry::Buffer { .. } => {
                    writes.push(w.descriptor_type(vk::DescriptorType::UNIFORM_BUFFER).buffer_info(&buffers[bi..bi + 1]));
                    bi += 1;
                }
            }
        }
        // SAFETY: the set and every referenced handle are live; the info arrays outlive the call.
        unsafe { dev.update_descriptor_sets(&writes, &[]) };
    }
}

/// One compute pipeline + its single set layout (`LsfgPass`).
pub struct Pass {
    pub set_layout: vk::DescriptorSetLayout,
    layout: vk::PipelineLayout,
    pipeline: vk::Pipeline,
}

impl Pass {
    /// `bindings`: (count, type) runs, numbered 0..n in order.
    pub fn new(ctx: &Ctx, shaders: &Shaders, shader_id: u32, bindings: &[(u32, vk::DescriptorType)]) -> Option<Pass> {
        Self::with_module(ctx, shaders.get(shader_id)?, bindings)
    }

    /// The same from a shader module the caller owns (it may be destroyed once this returns).
    pub fn with_module(ctx: &Ctx, module: vk::ShaderModule, bindings: &[(u32, vk::DescriptorType)]) -> Option<Pass> {
        let dev = &ctx.dev;
        let mut lb = Vec::new();
        for (count, ty) in bindings {
            for _ in 0..*count {
                lb.push(vk::DescriptorSetLayoutBinding {
                    binding: lb.len() as u32,
                    descriptor_type: *ty,
                    descriptor_count: 1,
                    stage_flags: vk::ShaderStageFlags::COMPUTE,
                    ..Default::default()
                });
            }
        }
        let mut p = Pass { set_layout: vk::DescriptorSetLayout::null(), layout: vk::PipelineLayout::null(), pipeline: vk::Pipeline::null() };
        // SAFETY: valid device; created handles are kept in `p` or destroyed on failure.
        let ok = unsafe {
            (|| -> Option<()> {
                p.set_layout =
                    dev.create_descriptor_set_layout(&vk::DescriptorSetLayoutCreateInfo::default().bindings(&lb), None).ok()?;
                let layouts = [p.set_layout];
                p.layout = dev.create_pipeline_layout(&vk::PipelineLayoutCreateInfo::default().set_layouts(&layouts), None).ok()?;
                let stage = vk::PipelineShaderStageCreateInfo::default()
                    .stage(vk::ShaderStageFlags::COMPUTE)
                    .module(module)
                    .name(c"main");
                let ci = vk::ComputePipelineCreateInfo::default().stage(stage).layout(p.layout);
                p.pipeline = dev.create_compute_pipelines(vk::PipelineCache::null(), &[ci], None).ok()?.first().copied()?;
                Some(())
            })()
        };
        if ok.is_none() {
            p.destroy(dev);
            return None;
        }
        Some(p)
    }

    pub fn destroy(&mut self, dev: &ash::Device) {
        // SAFETY: handles belong to `dev` and are idle; null handles are skipped.
        unsafe {
            if self.pipeline != vk::Pipeline::null() {
                dev.destroy_pipeline(self.pipeline, None);
            }
            if self.layout != vk::PipelineLayout::null() {
                dev.destroy_pipeline_layout(self.layout, None);
            }
            if self.set_layout != vk::DescriptorSetLayout::null() {
                dev.destroy_descriptor_set_layout(self.set_layout, None);
            }
        }
        self.pipeline = vk::Pipeline::null();
        self.layout = vk::PipelineLayout::null();
        self.set_layout = vk::DescriptorSetLayout::null();
    }

    pub fn bind(&self, dev: &ash::Device, cmd: vk::CommandBuffer, set: vk::DescriptorSet) {
        self.bind_pipeline(dev, cmd);
        self.bind_set(dev, cmd, set);
    }
    pub fn bind_pipeline(&self, dev: &ash::Device, cmd: vk::CommandBuffer) {
        // SAFETY: `cmd` is recording and the pipeline is live.
        unsafe { dev.cmd_bind_pipeline(cmd, vk::PipelineBindPoint::COMPUTE, self.pipeline) };
    }
    pub fn pipeline(&self) -> vk::Pipeline {
        self.pipeline
    }
    pub fn bind_set(&self, dev: &ash::Device, cmd: vk::CommandBuffer, set: vk::DescriptorSet) {
        // SAFETY: `cmd` is recording; `set` was allocated against this pass's layout.
        unsafe { dev.cmd_bind_descriptor_sets(cmd, vk::PipelineBindPoint::COMPUTE, self.layout, 0, &[set], &[]) };
    }
}

/// `CreateLsfgDescriptorPool`: `max_sets`, 4096 of each of UBO / SAMPLER / SAMPLED / STORAGE.
pub fn create_pool(ctx: &Ctx, max_sets: u32) -> Option<vk::DescriptorPool> {
    let sizes = [
        vk::DescriptorType::UNIFORM_BUFFER,
        vk::DescriptorType::SAMPLER,
        vk::DescriptorType::SAMPLED_IMAGE,
        vk::DescriptorType::STORAGE_IMAGE,
    ]
    .map(|ty| vk::DescriptorPoolSize { ty, descriptor_count: DESCRIPTORS_PER_TYPE });
    let ci = vk::DescriptorPoolCreateInfo::default().max_sets(max_sets).pool_sizes(&sizes);
    // SAFETY: valid device and create info.
    unsafe { ctx.dev.create_descriptor_pool(&ci, None) }.ok()
}

/// One set per layout; None unless all were allocated.
pub fn alloc_sets(ctx: &Ctx, pool: vk::DescriptorPool, layouts: &[vk::DescriptorSetLayout]) -> Option<Vec<vk::DescriptorSet>> {
    if pool == vk::DescriptorPool::null() || layouts.is_empty() || layouts.iter().any(|l| *l == vk::DescriptorSetLayout::null()) {
        return None;
    }
    let ai = vk::DescriptorSetAllocateInfo::default().descriptor_pool(pool).set_layouts(layouts);
    // SAFETY: valid device, pool and layouts.
    let sets = unsafe { ctx.dev.allocate_descriptor_sets(&ai) }.ok()?;
    (sets.len() == layouts.len()).then_some(sets)
}

pub fn dispatch(dev: &ash::Device, cmd: vk::CommandBuffer, x: u32, y: u32) {
    // SAFETY: `cmd` is recording with a compute pipeline and set bound by the caller.
    unsafe { dev.cmd_dispatch(cmd, x, y, 1) };
}

/// `(size + (1 << shift) - 1) >> shift`.
pub const fn groups(size: u32, shift: u32) -> u32 {
    (size + (1 << shift) - 1) >> shift
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn generation_slots_match_classic() {
        assert_eq!(GENERATION_SLOTS, 6);
        // count 1 → slot 0; count 2 → 1,2; count 3 → 3,4,5.
        assert_eq!(generation_slot(1, 0), 0);
        assert_eq!((generation_slot(2, 0), generation_slot(2, 1)), (1, 2));
        assert_eq!((generation_slot(3, 0), generation_slot(3, 2)), (3, 5));
        let counts: Vec<usize> = (0..6).map(slot_count).collect();
        assert_eq!(counts, vec![1, 2, 2, 3, 3, 3]);
        let ts: Vec<f32> = (0..6).map(slot_timestamp).collect();
        assert_eq!(ts, vec![0.5, 1.0 / 3.0, 2.0 / 3.0, 0.25, 0.5, 0.75]);
    }

    #[test]
    fn constants_layout_is_48_bytes_std140() {
        let b = constants_bytes(true, false, 0.5, 0.25);
        assert_eq!(b.len() as u64, CONSTANTS_SIZE);
        assert_eq!(&b[0..8], &[0; 8]);
        assert_eq!(u32::from_le_bytes([b[8], b[9], b[10], b[11]]), 1);
        assert_eq!(u32::from_le_bytes([b[12], b[13], b[14], b[15]]), 0);
        assert_eq!(f32::from_le_bytes([b[24], b[25], b[26], b[27]]), 2.0);
        assert_eq!(f32::from_le_bytes([b[28], b[29], b[30], b[31]]), 0.25);
        assert_eq!(f32::from_le_bytes([b[32], b[33], b[34], b[35]]), 0.5);
        assert_eq!(&b[36..48], &[0; 12]);
    }

    #[test]
    fn group_counts() {
        assert_eq!(groups(1920, 3), 240);
        assert_eq!(groups(1921, 3), 241);
        assert_eq!(groups(1080, 6), 17);
        assert_eq!(groups(1, 5), 1);
    }
}
