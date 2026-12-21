//! Mali (PanVK) switches, all off by default: BANNER_MALI_HIDE_EXTS, BANNER_MALI_NO_SUBMIT_WAITS,
//! BANNER_MALI_NO_ACQUIRE_SIGNAL (the last only together with NO_SUBMIT_WAITS). Same rules as the Classic
//! adapter's banner/mali/banner_mali.h, which ported them from FristOneRR-Wrapperv1 (MIT,
//! github.com/FristOneRR-Admin/FristOneRR-Wrapperv1 commit 834d827e), where they are always on:
//! - HIDE_EXTS: VK_KHR_present_id, VK_KHR_present_wait and the VK_KHR_dynamic_rendering extension are not
//!   offered and the presentId / presentWait features read false (Vulkan 1.3 core dynamic rendering stays)
//!   (instance.rs).
//! - NO_SUBMIT_WAITS: vkQueueSubmit / vkQueueSubmit2 drop every wait semaphore (binary and timeline); the
//!   adapter's own present submit loses its waits too, as in FristOneRR's build (here and wsi.rs). Safe only
//!   on a driver that runs one queue strictly in order.
//! - NO_ACQUIRE_SIGNAL: vkAcquireNextImage(2)KHR leaves the program's semaphore and fence alone, so the
//!   compositor's release fence is not waited for either (wsi.rs).

use crate::device::queue;
use crate::env;
use crate::log::{info, warning};
use ash::vk;

pub fn log_switches() {
    static ONCE: std::sync::Once = std::sync::Once::new();
    ONCE.call_once(log_now);
}

fn log_now() {
    let c = env::get();
    if c.mali_hide_exts || c.mali_no_submit_waits || c.mali_no_acquire_ignored {
        let note = if c.mali_no_acquire_ignored {
            " (BANNER_MALI_NO_ACQUIRE_SIGNAL ignored: needs BANNER_MALI_NO_SUBMIT_WAITS=1, else the next submit waits on a semaphore nothing signals)"
        } else {
            ""
        };
        let line = format!(
            "wrapper-mali: hide_exts={} no_submit_waits={} no_acquire_signal={}{note}",
            c.mali_hide_exts as u8, c.mali_no_submit_waits as u8, c.mali_no_acquire_signal as u8
        );
        if c.mali_no_acquire_ignored {
            warning!("{line}");
        } else {
            info!("{line}");
        }
    }
}

pub unsafe extern "system" fn queue_submit(qh: vk::Queue, n: u32, submits: *const vk::SubmitInfo, fence: vk::Fence) -> vk::Result {
    // SAFETY: qh is ours; app array of n.
    unsafe {
        let Some(q) = queue(qh) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let dev = q.device();
        let Some(f) = dev.f.queue_submit else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        if submits.is_null() || n == 0 {
            return f(q.real(), n, submits, fence);
        }
        let mut v: Vec<vk::SubmitInfo> = std::slice::from_raw_parts(submits, n as usize).to_vec();
        for s in &mut v {
            s.wait_semaphore_count = 0;
            s.p_wait_semaphores = std::ptr::null();
            s.p_wait_dst_stage_mask = std::ptr::null();
        }
        f(q.real(), n, v.as_ptr(), fence)
    }
}

pub unsafe extern "system" fn queue_submit2(qh: vk::Queue, n: u32, submits: *const vk::SubmitInfo2, fence: vk::Fence) -> vk::Result {
    // SAFETY: qh is ours; app array of n.
    unsafe {
        let Some(q) = queue(qh) else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        let dev = q.device();
        let Some(f) = dev.f.queue_submit2 else { return vk::Result::ERROR_INITIALIZATION_FAILED };
        if submits.is_null() || n == 0 {
            return f(q.real(), n, submits, fence);
        }
        let mut v: Vec<vk::SubmitInfo2> = std::slice::from_raw_parts(submits, n as usize).to_vec();
        for s in &mut v {
            s.wait_semaphore_info_count = 0;
            s.p_wait_semaphore_infos = std::ptr::null();
        }
        f(q.real(), n, v.as_ptr(), fence)
    }
}
