//! Client buffer imports (Classic vk_present.c P5): dma-buf with an explicit modifier, AHardwareBuffer
//! (gralloc) and wl_shm images; the modifier list the dma-buf table advertises.

use ash::vk;

use super::{ImgId, Presenter, MOD_INVALID, MOD_LINEAR, MOD_QCOM_COMPRESSED};
use crate::server::dmabuf::fourcc;
use crate::slog;

pub struct Img {
    pub image: vk::Image,
    pub mem: vk::DeviceMemory,
    pub w: i32,
    pub h: i32,
    /// Imported from outside (dma-buf or AHB): acquired from the foreign queue family per use.
    pub foreign: bool,
    /// A layer pool buffer we blit into (never a source).
    pub blit_dst: bool,
    pub map: *mut u8,
    pub offset: u64,
    pub row_pitch: u64,
    pub in_general: bool,
    pub fmt: vk::Format,
    pub sampled: bool,
    pub reading: i32,
    pub doomed: bool,
}

/// DRM fourcc -> VkFormat (fourccs name the channels of a little-endian word; Turnip's Wayland WSI sends
/// XB24 for R8G8B8A8 swapchains, so reading everything as BGRA would swap red and blue).
pub fn drm_to_vk(f: u32) -> vk::Format {
    match f {
        x if x == fourcc(b'A', b'B', b'2', b'4') || x == fourcc(b'X', b'B', b'2', b'4') => vk::Format::R8G8B8A8_UNORM,
        x if x == fourcc(b'A', b'B', b'3', b'0') || x == fourcc(b'X', b'B', b'3', b'0') => vk::Format::A2B10G10R10_UNORM_PACK32,
        x if x == fourcc(b'A', b'R', b'3', b'0') || x == fourcc(b'X', b'R', b'3', b'0') => vk::Format::A2R10G10B10_UNORM_PACK32,
        x if x == fourcc(b'A', b'B', b'4', b'H') || x == fourcc(b'X', b'B', b'4', b'H') => vk::Format::R16G16B16A16_SFLOAT,
        _ => vk::Format::B8G8R8A8_UNORM,
    }
}

fn fourcc_str(f: u32) -> String {
    f.to_le_bytes().iter().map(|c| *c as char).collect()
}

impl Presenter {
    pub(crate) fn img(&self, id: ImgId) -> Option<&Img> {
        self.images.get(id.0 as usize).and_then(|i| i.as_ref())
    }
    pub(crate) fn img_mut(&mut self, id: ImgId) -> Option<&mut Img> {
        self.images.get_mut(id.0 as usize).and_then(|i| i.as_mut())
    }

    fn insert_img(&mut self, img: Img) -> ImgId {
        if let Some(i) = self.free_ids.pop() {
            self.images[i as usize] = Some(img);
            return ImgId(i);
        }
        self.images.push(Some(img));
        ImgId(self.images.len() as u32 - 1)
    }

    pub fn image_size(&self, id: ImgId) -> (i32, i32) {
        self.img(id).map(|i| (i.w, i.h)).unwrap_or((0, 0))
    }
    pub fn image_in_flight(&self, id: ImgId) -> bool {
        self.img(id).map(|i| i.reading > 0).unwrap_or(false)
    }
    /// vkp_image_is_dmabuf: imported from outside and not a pool buffer.
    pub fn image_is_import(&self, id: ImgId) -> bool {
        self.img(id).map(|i| i.foreign && !i.blit_dst).unwrap_or(false)
    }

    /// Destroy now, or once the last copy-path frame reading it has retired.
    pub fn image_destroy(&mut self, id: ImgId) {
        let reading = match self.img_mut(id) {
            Some(i) if i.reading > 0 => {
                i.doomed = true;
                true
            }
            Some(_) => false,
            None => return,
        };
        if !reading {
            self.image_free(id);
        }
    }

    pub(crate) fn image_free(&mut self, id: ImgId) {
        let Some(img) = self.images.get_mut(id.0 as usize).and_then(|i| i.take()) else { return };
        self.free_ids.push(id.0);
        if let Some(fx) = self.fx.as_mut() {
            fx.forget_image(img.image);
        }
        let Some(d) = self.dev() else { return };
        // SAFETY: our image/memory; no frame reads it any more (reading == 0).
        unsafe {
            if !img.map.is_null() {
                d.device.unmap_memory(img.mem);
            }
            d.device.destroy_image(img.image, None);
            d.device.free_memory(img.mem, None);
        }
    }

    fn modifier_importable(&self, fmt: vk::Format, modifier: u64, usage: vk::ImageUsageFlags) -> bool {
        let Some(d) = self.dev() else { return false };
        let mut drm = vk::PhysicalDeviceImageDrmFormatModifierInfoEXT::default().drm_format_modifier(modifier).sharing_mode(vk::SharingMode::EXCLUSIVE);
        let mut ext = vk::PhysicalDeviceExternalImageFormatInfo::default().handle_type(vk::ExternalMemoryHandleTypeFlags::DMA_BUF_EXT);
        let info = vk::PhysicalDeviceImageFormatInfo2::default().format(fmt).ty(vk::ImageType::TYPE_2D)
            .tiling(vk::ImageTiling::DRM_FORMAT_MODIFIER_EXT).usage(usage).push_next(&mut drm).push_next(&mut ext);
        let mut eprops = vk::ExternalImageFormatProperties::default();
        let mut out = vk::ImageFormatProperties2::default().push_next(&mut eprops);
        // SAFETY: valid physical device and chained structs that outlive the call.
        if unsafe { d.instance.get_physical_device_image_format_properties2(d.pd, &info, &mut out) }.is_err() {
            return false;
        }
        eprops.external_memory_properties.external_memory_features.contains(vk::ExternalMemoryFeatureFlags::IMPORTABLE)
    }

    /// The modifiers this driver can import for a DRM format (LINEAR / QCOM_COMPRESSED, single plane,
    /// blit source, importable), in driver order.
    pub fn dmabuf_modifiers(&mut self, drm_format: u32, max: usize) -> Vec<u64> {
        if max == 0 || !self.dev_init() || !self.dev().map(|d| d.dmabuf_mods).unwrap_or(false) {
            return Vec::new();
        }
        let fmt = drm_to_vk(drm_format);
        let list = {
            let Some(d) = self.dev() else { return Vec::new() };
            let mut ml = vk::DrmFormatModifierPropertiesListEXT::default();
            let mut fp = vk::FormatProperties2::default().push_next(&mut ml);
            // SAFETY: first call asks for the count.
            unsafe { d.instance.get_physical_device_format_properties2(d.pd, fmt, &mut fp) };
            let n = ml.drm_format_modifier_count as usize;
            let mut props = vec![vk::DrmFormatModifierPropertiesEXT::default(); n];
            let mut ml = vk::DrmFormatModifierPropertiesListEXT::default().drm_format_modifier_properties(&mut props);
            let mut fp = vk::FormatProperties2::default().push_next(&mut ml);
            // SAFETY: second call fills our array of n entries.
            unsafe { d.instance.get_physical_device_format_properties2(d.pd, fmt, &mut fp) };
            let _ = &ml;
            props
        };
        let mut out = Vec::new();
        for p in list {
            let m = p.drm_format_modifier;
            let why = if m != MOD_LINEAR && m != MOD_QCOM_COMPRESSED {
                Some("unknown layout")
            } else if p.drm_format_modifier_plane_count != 1 {
                Some("not single-plane")
            } else if !p.drm_format_modifier_tiling_features.contains(vk::FormatFeatureFlags::BLIT_SRC) {
                Some("no blit source")
            } else if !self.modifier_importable(fmt, m, vk::ImageUsageFlags::TRANSFER_SRC) {
                Some("not importable as a dma-buf")
            } else {
                None
            };
            match why {
                Some(w) => slog::logcat_i(&format!("dmabuf: {} {} reported by the driver but not advertised: {}", fourcc_str(drm_format), self.modifier_name(m), w)),
                None => {
                    if out.len() < max {
                        out.push(m);
                    }
                }
            }
        }
        out
    }

    pub fn import_dmabuf(&mut self, fd: i32, drm_format: u32, modifier: u64, w: i32, h: i32, stride: u32, offset: u32) -> Option<ImgId> {
        if self.test_fake_output && self.dev().is_none() {
            return self.fake_image(w, h, true);
        }
        self.import_dmabuf_as(fd, drm_format, modifier, w, h, stride, offset, false)
    }

    /// Host tests without a GPU: an image record with no Vulkan objects behind it.
    pub(crate) fn fake_image(&mut self, w: i32, h: i32, foreign: bool) -> Option<ImgId> {
        if w <= 0 || h <= 0 {
            return None;
        }
        Some(self.insert_img(Img { image: vk::Image::null(), mem: vk::DeviceMemory::null(), w, h, foreign, blit_dst: false, map: std::ptr::null_mut(),
                                   offset: 0, row_pitch: 0, in_general: false, fmt: vk::Format::B8G8R8A8_UNORM, sampled: false, reading: 0, doomed: false }))
    }

    #[allow(clippy::too_many_arguments)]
    pub(crate) fn import_dmabuf_as(&mut self, fd: i32, drm_format: u32, modifier: u64, w: i32, h: i32, stride: u32, offset: u32, blit_dst: bool) -> Option<ImgId> {
        if modifier == MOD_INVALID || w <= 0 || h <= 0 || fd < 0 || !self.dev_init() || !self.dev()?.dmabuf_mods {
            return None;
        }
        let role = if blit_dst { "layer" } else { "dmabuf" };
        let fmt = drm_to_vk(drm_format);
        let sampled = !blit_dst && self.modifier_importable(fmt, modifier, vk::ImageUsageFlags::TRANSFER_SRC | vk::ImageUsageFlags::SAMPLED);
        let usage = if blit_dst { vk::ImageUsageFlags::TRANSFER_DST }
            else if sampled { vk::ImageUsageFlags::TRANSFER_SRC | vk::ImageUsageFlags::SAMPLED }
            else { vk::ImageUsageFlags::TRANSFER_SRC };
        let d = self.dev()?;
        let planes = [vk::SubresourceLayout { offset: offset as u64, size: 0, row_pitch: stride as u64, array_pitch: 0, depth_pitch: 0 }];
        let mut explicit = vk::ImageDrmFormatModifierExplicitCreateInfoEXT::default().drm_format_modifier(modifier).plane_layouts(&planes);
        let mut ext = vk::ExternalMemoryImageCreateInfo::default().handle_types(vk::ExternalMemoryHandleTypeFlags::DMA_BUF_EXT);
        let ici = vk::ImageCreateInfo::default().image_type(vk::ImageType::TYPE_2D).format(fmt)
            .extent(vk::Extent3D { width: w as u32, height: h as u32, depth: 1 }).mip_levels(1).array_layers(1)
            .samples(vk::SampleCountFlags::TYPE_1).tiling(vk::ImageTiling::DRM_FORMAT_MODIFIER_EXT).usage(usage)
            .sharing_mode(vk::SharingMode::EXCLUSIVE).initial_layout(vk::ImageLayout::UNDEFINED)
            .push_next(&mut ext).push_next(&mut explicit);
        // SAFETY: valid create info with chained structs alive for the call.
        let image = match unsafe { d.device.create_image(&ici, None) } {
            Ok(i) => i,
            Err(e) => {
                let ubwc = !blit_dst && modifier == MOD_QCOM_COMPRESSED;
                slog!("error", "{}: vkCreateImage({}, {}x{}, pitch {}, offset {}) -> {}{}", role, self.modifier_name(modifier), w, h, stride, offset,
                      super::vk::result_name(e), if ubwc { ": the game's UBWC layout was refused; BANNER_WAYLAND_UBWC=0 forces linear buffers" } else { "" });
                return None;
            }
        };
        let d = self.dev()?;
        // SAFETY: F_DUPFD_CLOEXEC on the caller's fd; the driver takes ownership on a successful import.
        let dupfd = unsafe { libc::fcntl(fd, libc::F_DUPFD_CLOEXEC, 0) };
        let allowed = match &d.mem_fd {
            Some(mf) => {
                let mut fp = vk::MemoryFdPropertiesKHR::default();
                // SAFETY: valid fd and out struct.
                match unsafe { mf.get_memory_fd_properties(vk::ExternalMemoryHandleTypeFlags::DMA_BUF_EXT, dupfd, &mut fp) } {
                    Ok(()) => fp.memory_type_bits,
                    Err(_) => u32::MAX,
                }
            }
            None => u32::MAX,
        };
        // SAFETY: valid image.
        let req = unsafe { d.device.get_image_memory_requirements(image) };
        let bits = req.memory_type_bits & allowed;
        if bits == 0 || dupfd < 0 {
            slog!("error", "{}: no memory type can import the {} dma-buf (image types {:#x}, fd types {:#x})", role, self.modifier_name(modifier), req.memory_type_bits, allowed);
            // SAFETY: closing our dup and destroying our image.
            unsafe {
                if dupfd >= 0 {
                    libc::close(dupfd);
                }
                d.device.destroy_image(image, None);
            }
            return None;
        }
        let mt = bits.trailing_zeros();
        let mut ded = vk::MemoryDedicatedAllocateInfo::default().image(image);
        let mut imp = vk::ImportMemoryFdInfoKHR::default().handle_type(vk::ExternalMemoryHandleTypeFlags::DMA_BUF_EXT).fd(dupfd);
        let mai = vk::MemoryAllocateInfo::default().allocation_size(req.size).memory_type_index(mt).push_next(&mut imp).push_next(&mut ded);
        // SAFETY: valid allocate info; on success the driver owns dupfd.
        let mem = match unsafe { d.device.allocate_memory(&mai, None) } {
            Ok(m) => m,
            Err(e) => {
                slog!("error", "{}: importing the {} dma-buf ({}x{}, {} bytes) -> {}", role, self.modifier_name(modifier), w, h, req.size, super::vk::result_name(e));
                // SAFETY: our dup and image.
                unsafe {
                    libc::close(dupfd);
                    d.device.destroy_image(image, None);
                }
                return None;
            }
        };
        // SAFETY: binding imported memory to its image.
        if let Err(e) = unsafe { d.device.bind_image_memory(image, mem, 0) } {
            slog!("error", "{}: vkBindImageMemory({} dma-buf) -> {}", role, self.modifier_name(modifier), super::vk::result_name(e));
            // SAFETY: our objects.
            unsafe {
                d.device.destroy_image(image, None);
                d.device.free_memory(mem, None);
            }
            return None;
        }
        Some(self.insert_img(Img { image, mem, w, h, foreign: true, blit_dst, map: std::ptr::null_mut(), offset: 0, row_pitch: 0,
                                   in_general: false, fmt, sampled, reading: 0, doomed: false }))
    }

    /// Import an AHardwareBuffer: through VK_ANDROID_external_memory_android_hardware_buffer when the
    /// driver has it, else through the dma-buf in its gralloc handle (QTI layout sniffed like Mesa).
    pub fn import_ahb(&mut self, ahb: &bwl_common::ahb::Ahb, w: i32, h: i32) -> Option<ImgId> {
        if self.test_fake_output && self.dev().is_none() {
            return self.fake_image(w, h, true);
        }
        self.import_ahb_as(ahb, w, h, false)
    }

    pub(crate) fn import_ahb_as(&mut self, ahb: &bwl_common::ahb::Ahb, w: i32, h: i32, blit_dst: bool) -> Option<ImgId> {
        if !self.dev_init() {
            return None;
        }
        if self.dev()?.ahb.is_some() {
            if let Some(i) = self.import_ahb_vk(ahb, w, h, blit_dst) {
                return Some(i);
            }
        }
        let (fd, modifier, stride, format) = super::layer::native_handle_layout(ahb)?;
        let drm = match format {
            bwl_common::ahb::FORMAT_R10G10B10A2_UNORM => fourcc(b'A', b'B', b'3', b'0'),
            bwl_common::ahb::FORMAT_R16G16B16A16_FLOAT => fourcc(b'A', b'B', b'4', b'H'),
            bwl_common::ahb::FORMAT_R8G8B8X8_UNORM => fourcc(b'X', b'B', b'2', b'4'),
            _ => fourcc(b'A', b'B', b'2', b'4'),
        };
        let bpp = if format == bwl_common::ahb::FORMAT_R16G16B16A16_FLOAT { 8 } else { 4 };
        self.import_dmabuf_as(fd, drm, modifier, w, h, stride * bpp, 0, blit_dst)
    }

    fn import_ahb_vk(&mut self, ahb: &bwl_common::ahb::Ahb, w: i32, h: i32, blit_dst: bool) -> Option<ImgId> {
        let role = if blit_dst { "layer" } else { "gralloc" };
        let d = self.dev()?;
        let ahbx = d.ahb.as_ref()?;
        let mut fp = vk::AndroidHardwareBufferFormatPropertiesANDROID::default();
        let mut ap = vk::AndroidHardwareBufferPropertiesANDROID::default().push_next(&mut fp);
        // SAFETY: valid AHB pointer (held by the caller) and out structs.
        let r = unsafe { ahbx.get_android_hardware_buffer_properties(ahb.as_ptr() as *const vk::AHardwareBuffer, &mut ap) };
        let (alloc_size, type_bits) = (ap.allocation_size, ap.memory_type_bits);
        if r.is_err() || fp.format == vk::Format::UNDEFINED {
            slog!("error", "{}: vkGetAndroidHardwareBufferPropertiesANDROID -> {} (format {})", role,
                  r.err().map(super::vk::result_name).unwrap_or_else(|| "ok".into()), fp.format.as_raw());
            return None;
        }
        let fmt = fp.format;
        let sampled = !blit_dst && fp.format_features.contains(vk::FormatFeatureFlags::SAMPLED_IMAGE | vk::FormatFeatureFlags::SAMPLED_IMAGE_FILTER_LINEAR);
        let usage = if blit_dst { vk::ImageUsageFlags::TRANSFER_DST }
            else if sampled { vk::ImageUsageFlags::TRANSFER_SRC | vk::ImageUsageFlags::SAMPLED }
            else { vk::ImageUsageFlags::TRANSFER_SRC };
        let mut ext = vk::ExternalMemoryImageCreateInfo::default().handle_types(vk::ExternalMemoryHandleTypeFlags::ANDROID_HARDWARE_BUFFER_ANDROID);
        let ici = vk::ImageCreateInfo::default().image_type(vk::ImageType::TYPE_2D).format(fmt)
            .extent(vk::Extent3D { width: w as u32, height: h as u32, depth: 1 }).mip_levels(1).array_layers(1)
            .samples(vk::SampleCountFlags::TYPE_1).tiling(vk::ImageTiling::OPTIMAL).usage(usage)
            .sharing_mode(vk::SharingMode::EXCLUSIVE).initial_layout(vk::ImageLayout::UNDEFINED).push_next(&mut ext);
        // SAFETY: valid create info.
        let image = match unsafe { d.device.create_image(&ici, None) } {
            Ok(i) => i,
            Err(e) => {
                slog!("error", "{}: vkCreateImage(gralloc {}x{}, format {}) -> {}", role, w, h, fmt.as_raw(), super::vk::result_name(e));
                return None;
            }
        };
        // SAFETY: valid image.
        let req = unsafe { d.device.get_image_memory_requirements(image) };
        let bits = if type_bits & req.memory_type_bits != 0 { type_bits & req.memory_type_bits } else { type_bits };
        if bits == 0 {
            slog!("error", "{}: no memory type can import the gralloc buffer (buffer types {:#x})", role, type_bits);
            // SAFETY: our image.
            unsafe { d.device.destroy_image(image, None) };
            return None;
        }
        let mut ded = vk::MemoryDedicatedAllocateInfo::default().image(image);
        let mut imp = vk::ImportAndroidHardwareBufferInfoANDROID::default().buffer(ahb.as_ptr() as *mut vk::AHardwareBuffer);
        let mai = vk::MemoryAllocateInfo::default().allocation_size(alloc_size).memory_type_index(bits.trailing_zeros())
            .push_next(&mut imp).push_next(&mut ded);
        // SAFETY: valid allocate info; the memory keeps its own AHB reference.
        let mem = match unsafe { d.device.allocate_memory(&mai, None) } {
            Ok(m) => m,
            Err(e) => {
                slog!("error", "{}: importing the gralloc buffer ({}x{}, {} bytes) -> {}", role, w, h, alloc_size, super::vk::result_name(e));
                // SAFETY: our image.
                unsafe { d.device.destroy_image(image, None) };
                return None;
            }
        };
        // SAFETY: binding imported memory.
        if let Err(e) = unsafe { d.device.bind_image_memory(image, mem, 0) } {
            slog!("error", "{}: vkBindImageMemory(gralloc) -> {}", role, super::vk::result_name(e));
            // SAFETY: our objects.
            unsafe {
                d.device.destroy_image(image, None);
                d.device.free_memory(mem, None);
            }
            return None;
        }
        Some(self.insert_img(Img { image, mem, w, h, foreign: true, blit_dst, map: std::ptr::null_mut(), offset: 0, row_pitch: 0,
                                   in_general: false, fmt, sampled, reading: 0, doomed: false }))
    }

    fn shm_sampled(&self) -> bool {
        let Some(d) = self.dev() else { return false };
        // SAFETY: plain format query.
        let fp = unsafe { d.instance.get_physical_device_format_properties(d.pd, vk::Format::B8G8R8A8_UNORM) };
        fp.linear_tiling_features.contains(vk::FormatFeatureFlags::SAMPLED_IMAGE | vk::FormatFeatureFlags::SAMPLED_IMAGE_FILTER_LINEAR)
    }

    /// A linear, host-visible BGRA8 image the compositor copies wl_shm content into.
    pub fn create_shm(&mut self, w: i32, h: i32) -> Option<ImgId> {
        if self.test_fake_output && !self.dev_init() {
            return self.fake_image(w, h, false);
        }
        if w <= 0 || h <= 0 || !self.dev_init() {
            return None;
        }
        let sampled = self.shm_sampled();
        let d = self.dev()?;
        let usage = if sampled { vk::ImageUsageFlags::TRANSFER_SRC | vk::ImageUsageFlags::SAMPLED } else { vk::ImageUsageFlags::TRANSFER_SRC };
        let ici = vk::ImageCreateInfo::default().image_type(vk::ImageType::TYPE_2D).format(vk::Format::B8G8R8A8_UNORM)
            .extent(vk::Extent3D { width: w as u32, height: h as u32, depth: 1 }).mip_levels(1).array_layers(1)
            .samples(vk::SampleCountFlags::TYPE_1).tiling(vk::ImageTiling::LINEAR).usage(usage)
            .initial_layout(vk::ImageLayout::PREINITIALIZED);
        // SAFETY: valid create info.
        let image = unsafe { d.device.create_image(&ici, None) }.ok()?;
        // SAFETY: valid image.
        let req = unsafe { d.device.get_image_memory_requirements(image) };
        let Some(mt) = self.memory_type(req.memory_type_bits, vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_COHERENT) else {
            let d = self.dev()?;
            // SAFETY: our image.
            unsafe { d.device.destroy_image(image, None) };
            return None;
        };
        let d = self.dev()?;
        // SAFETY: valid allocate info.
        let mem = match unsafe { d.device.allocate_memory(&vk::MemoryAllocateInfo::default().allocation_size(req.size).memory_type_index(mt), None) } {
            Ok(m) => m,
            Err(_) => {
                // SAFETY: our image.
                unsafe { d.device.destroy_image(image, None) };
                return None;
            }
        };
        // SAFETY: bind + layout query + persistent map of our host-visible memory.
        let (layout, map) = unsafe {
            if d.device.bind_image_memory(image, mem, 0).is_err() {
                d.device.destroy_image(image, None);
                d.device.free_memory(mem, None);
                return None;
            }
            let sub = vk::ImageSubresource { aspect_mask: vk::ImageAspectFlags::COLOR, mip_level: 0, array_layer: 0 };
            let layout = d.device.get_image_subresource_layout(image, sub);
            match d.device.map_memory(mem, 0, req.size, vk::MemoryMapFlags::empty()) {
                Ok(p) => (layout, p as *mut u8),
                Err(_) => {
                    d.device.destroy_image(image, None);
                    d.device.free_memory(mem, None);
                    return None;
                }
            }
        };
        Some(self.insert_img(Img { image, mem, w, h, foreign: false, blit_dst: false, map, offset: layout.offset,
                                   row_pitch: layout.row_pitch, in_general: false, fmt: vk::Format::B8G8R8A8_UNORM, sampled,
                                   reading: 0, doomed: false }))
    }

    /// Row copy into the mapped linear image (XRGB/ARGB8888 are B,G,R,A in memory = BGRA8).
    pub fn upload_shm(&mut self, id: ImgId, data: &[u8], stride: i32) {
        let Some(img) = self.img(id) else { return };
        if img.map.is_null() || stride <= 0 {
            return;
        }
        let row = (img.w as usize * 4).min(stride as usize);
        for y in 0..img.h as usize {
            let src = y * stride as usize;
            if src + row > data.len() {
                break;
            }
            // SAFETY: destination row lies within the mapped image (offset + y*pitch + row <= size).
            unsafe {
                std::ptr::copy_nonoverlapping(data.as_ptr().add(src), img.map.add(img.offset as usize + y * img.row_pitch as usize), row);
            }
        }
    }
}
