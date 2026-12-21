// SPDX-License-Identifier: GPL-3.0-or-later
//! Small Vulkan helpers shared by the bridge and the engines.

use ash::vk;

/// Whole colour subresource (mip 0, layer 0).
pub(crate) const COLOR_RANGE: vk::ImageSubresourceRange = vk::ImageSubresourceRange {
    aspect_mask: vk::ImageAspectFlags::COLOR,
    base_mip_level: 0,
    level_count: 1,
    base_array_layer: 0,
    layer_count: 1,
};

pub(crate) const COLOR_LAYERS: vk::ImageSubresourceLayers =
    vk::ImageSubresourceLayers { aspect_mask: vk::ImageAspectFlags::COLOR, mip_level: 0, base_array_layer: 0, layer_count: 1 };

/// First memory type in `bits` whose flags include `want` (Classic `memory_type`).
pub(crate) fn find_memory_type(
    props: &vk::PhysicalDeviceMemoryProperties,
    bits: u32,
    want: vk::MemoryPropertyFlags,
) -> Option<u32> {
    let count = (props.memory_type_count as usize).min(props.memory_types.len());
    (0..count)
        .find(|&i| bits & (1u32 << i) != 0 && props.memory_types[i].property_flags.contains(want))
        .map(|i| i as u32)
}

pub(crate) fn image_barrier(
    image: vk::Image,
    src: vk::AccessFlags,
    dst: vk::AccessFlags,
    old: vk::ImageLayout,
    new: vk::ImageLayout,
) -> vk::ImageMemoryBarrier<'static> {
    vk::ImageMemoryBarrier {
        src_access_mask: src,
        dst_access_mask: dst,
        old_layout: old,
        new_layout: new,
        src_queue_family_index: vk::QUEUE_FAMILY_IGNORED,
        dst_queue_family_index: vk::QUEUE_FAMILY_IGNORED,
        image,
        subresource_range: COLOR_RANGE,
        ..Default::default()
    }
}

/// SPIR-V bytes → words (the files are little-endian words; `include_bytes!` gives no
/// alignment guarantee, so copy). Trailing bytes that do not make a word are ignored.
pub(crate) fn words_from_le(bytes: &[u8]) -> Vec<u32> {
    bytes.chunks_exact(4).map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]])).collect()
}

/// Bytes for a host-visible uniform buffer: f32/u32 fields, little-endian, in order.
pub(crate) fn f32s_le(vals: &[f32]) -> Vec<u8> {
    vals.iter().flat_map(|v| v.to_le_bytes()).collect()
}

/// Copy `bytes` into a persistently mapped allocation.
///
/// # Safety
/// `dst` must be a live mapping of at least `bytes.len()` bytes that no other thread writes.
pub(crate) unsafe fn write_mapped(dst: *mut u8, bytes: &[u8]) {
    if !dst.is_null() {
        std::ptr::copy_nonoverlapping(bytes.as_ptr(), dst, bytes.len());
    }
}

/// A persistent mapping pointer. Only ever touched by the thread that owns the engine; moving
/// the engine to another thread moves the mapping with it.
#[derive(Clone, Copy, Debug)]
pub(crate) struct Mapped(pub *mut u8);
// SAFETY: the pointer is a Vulkan host mapping owned by exactly one engine object; it is only
// dereferenced by that object's methods (`&mut self`), so it is never shared across threads.
unsafe impl Send for Mapped {}
impl Default for Mapped {
    fn default() -> Self {
        Mapped(std::ptr::null_mut())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn memory_type_search() {
        let mut p = vk::PhysicalDeviceMemoryProperties { memory_type_count: 3, ..Default::default() };
        p.memory_types[0].property_flags = vk::MemoryPropertyFlags::HOST_VISIBLE;
        p.memory_types[1].property_flags = vk::MemoryPropertyFlags::DEVICE_LOCAL;
        p.memory_types[2].property_flags =
            vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_COHERENT;
        assert_eq!(find_memory_type(&p, 0b111, vk::MemoryPropertyFlags::DEVICE_LOCAL), Some(1));
        assert_eq!(find_memory_type(&p, 0b101, vk::MemoryPropertyFlags::DEVICE_LOCAL), None);
        let hvc = vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_COHERENT;
        assert_eq!(find_memory_type(&p, 0b111, hvc), Some(2));
        p.memory_type_count = 99; // malformed count never indexes out of bounds
        assert_eq!(find_memory_type(&p, 0, hvc), None);
    }

    #[test]
    fn le_words() {
        assert_eq!(words_from_le(&[0x03, 0x02, 0x23, 0x07, 1, 0, 0, 0, 9]), vec![0x0723_0203, 1]);
        assert_eq!(f32s_le(&[1.0]), 1.0f32.to_le_bytes().to_vec());
    }
}
