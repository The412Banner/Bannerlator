//! Bannerlator Wayland adapter (Rust): the game's Vulkan ICD for the Rust Wayland engine; see
//! docs/superpowers/specs/2026-12-20-wayland-rust-design.md and docs/wayland-rust/current-adapter-map.md.
//!
//! It loads the picked driver underneath exactly like the Classic adapter (an AdrenoTools driver through
//! libadrenotools, or the phone's own driver), passes the driver's own function pointers through for
//! VkCommandBuffer commands, shapes the instance / physical device / device the same way, emulates
//! placed memory mapping for 32-bit WoW64, and serves a Wayland WSI that presents AHardwareBuffers to
//! Bannerlator's Rust compositor over banner_present_v1.
//!
//! Behaviour replicated from the Classic adapter's lineage: xMeM's Android Vulkan wrapper, extended by
//! Pipetto-crypto (mesa "wrapper-25"), Mesa's Vulkan runtime and Wayland WSI (MIT, Intel Corporation
//! and Mesa contributors), and The412Banner's banner patches (KGSL poll fix, gralloc swapchains, System
//! driver path, placed export, Mali switches from FristOneRR-Wrapperv1, MIT). libadrenotools
//! (BSD-2-Clause, Billy Laws) is called at run time. No code was copied from those projects; this crate is
//! GPL-3.0-or-later. Exception: the BCn block decoders (src/bcn/decode.rs, src/bcn/tables.rs) are a port of
//! bcdec by Sergii "iOrange" Kudlai (MIT; licenses/bcdec-LICENSE.txt).

#![allow(clippy::missing_safety_doc)]

mod bcn;
mod chain;
mod device;
mod dispatch;
mod driver;
mod env;
mod gralloc;
mod instance;
mod kgsl;
mod log;
mod mali;
mod memory;
mod promote;
mod spirv;
mod util;
mod wl;
mod wlog;
mod wsi;

use ash::vk;
use std::ffi::{c_char, CStr};

/// Loader <-> ICD interface version: up to 7 (the ICD makes its own surfaces and exports
/// vk_icdGetPhysicalDeviceProcAddr), like the Mesa runtime.
#[no_mangle]
pub unsafe extern "system" fn vk_icdNegotiateLoaderICDInterfaceVersion(version: *mut u32) -> vk::Result {
    // SAFETY: loader-provided pointer.
    match unsafe { version.as_mut() } {
        Some(v) => {
            *v = (*v).min(7);
            vk::Result::SUCCESS
        }
        None => vk::Result::ERROR_INCOMPATIBLE_DRIVER,
    }
}

pub unsafe extern "system" fn icd_get_instance_proc_addr(inst: vk::Instance, name: *const c_char) -> vk::PFN_vkVoidFunction {
    if name.is_null() {
        return None;
    }
    // SAFETY: name is a C string; inst NULL or ours.
    unsafe { instance::get_instance_proc_addr(instance::instance(inst), CStr::from_ptr(name)) }
}

#[no_mangle]
pub unsafe extern "system" fn vk_icdGetInstanceProcAddr(inst: vk::Instance, name: *const c_char) -> vk::PFN_vkVoidFunction {
    // SAFETY: forwarded.
    unsafe { icd_get_instance_proc_addr(inst, name) }
}

#[no_mangle]
pub unsafe extern "system" fn vk_icdGetPhysicalDeviceProcAddr(inst: vk::Instance, name: *const c_char) -> vk::PFN_vkVoidFunction {
    if name.is_null() {
        return None;
    }
    // SAFETY: name is a C string; inst NULL or ours.
    unsafe { instance::get_physical_device_proc_addr(instance::instance(inst), CStr::from_ptr(name)) }
}
