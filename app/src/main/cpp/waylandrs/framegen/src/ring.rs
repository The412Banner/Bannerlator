// SPDX-License-Identifier: GPL-3.0-or-later
//! The generation ring (Classic `framegen_bridge.c` `ensure_ring` / `destroy_ring`): the images
//! the engines write generated frames into. Written by the chain through a storage view, read by
//! the caller's present blit (or shader). Kept in GENERAL for their whole life (both uses allow
//! it), so there is no layout dance per frame - only access barriers.

use std::sync::Arc;

use ash::vk;

use crate::log::{lcat, DEBUG};
use crate::vkutil::{find_memory_type, COLOR_RANGE};
use crate::MAX_GENERATIONS;

#[derive(Clone, Copy, Debug, Default)]
pub(crate) struct RingImage {
    pub img: vk::Image,
    pub mem: vk::DeviceMemory,
    pub view: vk::ImageView,
    /// Not yet transitioned out of UNDEFINED.
    pub fresh: bool,
}

#[derive(Default)]
pub(crate) struct Ring {
    pub imgs: Vec<RingImage>,
    pub w: u32,
    pub h: u32,
    pub fmt: vk::Format,
    /// Destroyed images the caller has not been told about yet (`FrameGen::take_dropped`).
    pub dropped: Vec<vk::Image>,
}

impl Ring {
    pub fn len(&self) -> u32 {
        self.imgs.len() as u32
    }

    fn free_one(dev: &ash::Device, r: &RingImage) {
        // SAFETY: handles were created on `dev` by this ring and are no longer in use (the
        // caller waited for the device to go idle); null handles are skipped.
        unsafe {
            if r.view != vk::ImageView::null() {
                dev.destroy_image_view(r.view, None);
            }
            if r.img != vk::Image::null() {
                dev.destroy_image(r.img, None);
            }
            if r.mem != vk::DeviceMemory::null() {
                dev.free_memory(r.mem, None);
            }
        }
    }

    /// Classic `destroy_ring`: waits for the device to go idle, frees everything. Returns true
    /// when there was a ring (the caller then tells the engine to forget its targets).
    pub fn destroy(&mut self, dev: &ash::Device) -> bool {
        if self.imgs.is_empty() {
            return false;
        }
        // SAFETY: valid device; waiting idle is what makes freeing the images legal. A lost
        // device returns an error, after which destroying objects is still allowed.
        let _ = unsafe { dev.device_wait_idle() };
        for r in &self.imgs {
            Self::free_one(dev, r);
        }
        self.dropped.extend(self.imgs.iter().map(|r| r.img));
        self.imgs.clear();
        true
    }

    /// Classic `ensure_ring`: `n` images of `w x h`, `fmt` (STORAGE | SAMPLED | TRANSFER_SRC |
    /// TRANSFER_DST, OPTIMAL, DEVICE_LOCAL memory required). The bool, in `Ok` and in `Err`
    /// (failure: no ring left), says an old ring was destroyed: the engine must forget its
    /// targets (a new view may reuse a destroyed one's handle value).
    pub fn ensure(
        &mut self,
        dev: &Arc<ash::Device>,
        mem_props: &vk::PhysicalDeviceMemoryProperties,
        w: u32,
        h: u32,
        fmt: vk::Format,
        n: u32,
    ) -> Result<bool, bool> {
        let n = n.min(MAX_GENERATIONS);
        if self.len() == n && self.w == w && self.h == h && self.fmt == fmt {
            return Ok(false);
        }
        let had = self.destroy(dev);
        for _ in 0..n {
            match Self::make(dev, mem_props, w, h, fmt) {
                Some(r) => self.imgs.push(r),
                None => {
                    self.destroy(dev);
                    return Err(had || !self.imgs.is_empty());
                }
            }
        }
        self.w = w;
        self.h = h;
        self.fmt = fmt;
        lcat!(DEBUG, "BannerWayland", "framegen: generation ring {}x{} x{}", w, h, n);
        Ok(had)
    }

    fn make(
        dev: &ash::Device,
        mem_props: &vk::PhysicalDeviceMemoryProperties,
        w: u32,
        h: u32,
        fmt: vk::Format,
    ) -> Option<RingImage> {
        let ici = vk::ImageCreateInfo {
            image_type: vk::ImageType::TYPE_2D,
            format: fmt,
            extent: vk::Extent3D { width: w, height: h, depth: 1 },
            mip_levels: 1,
            array_layers: 1,
            samples: vk::SampleCountFlags::TYPE_1,
            tiling: vk::ImageTiling::OPTIMAL,
            usage: vk::ImageUsageFlags::STORAGE
                | vk::ImageUsageFlags::SAMPLED
                | vk::ImageUsageFlags::TRANSFER_SRC
                | vk::ImageUsageFlags::TRANSFER_DST,
            sharing_mode: vk::SharingMode::EXCLUSIVE,
            initial_layout: vk::ImageLayout::UNDEFINED,
            ..Default::default()
        };
        let mut r = RingImage { fresh: true, ..Default::default() };
        // SAFETY: valid device and create infos built above; every handle created here is
        // either returned in `r` or freed before returning None.
        unsafe {
            r.img = dev.create_image(&ici, None).ok()?;
            let req = dev.get_image_memory_requirements(r.img);
            let Some(idx) = find_memory_type(mem_props, req.memory_type_bits, vk::MemoryPropertyFlags::DEVICE_LOCAL)
            else {
                Self::free_one(dev, &r);
                return None;
            };
            let mai = vk::MemoryAllocateInfo { allocation_size: req.size, memory_type_index: idx, ..Default::default() };
            match dev.allocate_memory(&mai, None) {
                Ok(m) => r.mem = m,
                Err(_) => {
                    Self::free_one(dev, &r);
                    return None;
                }
            }
            if dev.bind_image_memory(r.img, r.mem, 0).is_err() {
                Self::free_one(dev, &r);
                return None;
            }
            let vci = vk::ImageViewCreateInfo {
                image: r.img,
                view_type: vk::ImageViewType::TYPE_2D,
                format: fmt,
                subresource_range: COLOR_RANGE,
                ..Default::default()
            };
            match dev.create_image_view(&vci, None) {
                Ok(v) => r.view = v,
                Err(_) => {
                    Self::free_one(dev, &r);
                    return None;
                }
            }
        }
        Some(r)
    }
}
