//! Android NDK calls. Everything newer than API 26 is looked up at runtime (bwl_common::ndk_fn!) so the
//! library loads on every device and simply skips what the platform lacks.

#![allow(non_camel_case_types)]

use std::ffi::c_void;

pub type ANativeWindow = c_void;
pub type ASurfaceControl = c_void;
pub type ASurfaceTransaction = c_void;
pub type ASurfaceTransactionStats = c_void;
pub type AChoreographer = c_void;
pub type AChoreographerFrameCallbackData = c_void;
pub type APerformanceHintManager = c_void;
pub type APerformanceHintSession = c_void;
pub type ALooper = c_void;
pub type AHardwareBuffer = bwl_common::ahb::AHardwareBuffer;

#[repr(C)]
#[derive(Clone, Copy, Default, Debug, PartialEq, Eq)]
pub struct ARect {
    pub left: i32,
    pub top: i32,
    pub right: i32,
    pub bottom: i32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct AColor_xy {
    pub x: f32,
    pub y: f32,
}
#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct AHdrMetadata_smpte2086 {
    pub display_primary_red: AColor_xy,
    pub display_primary_green: AColor_xy,
    pub display_primary_blue: AColor_xy,
    pub white_point: AColor_xy,
    pub max_luminance: f32,
    pub min_luminance: f32,
}
#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct AHdrMetadata_cta861_3 {
    pub max_content_light_level: f32,
    pub max_frame_average_light_level: f32,
}

#[repr(C)]
pub struct NativeHandle {
    pub version: i32,
    pub num_fds: i32,
    pub num_ints: i32,
    pub data: [i32; 0],
}

pub type OnComplete = unsafe extern "C" fn(ctx: *mut c_void, stats: *mut ASurfaceTransactionStats);
pub type VsyncCallback = unsafe extern "C" fn(data: *const AChoreographerFrameCallbackData, ctx: *mut c_void);
pub type FrameCallback64 = unsafe extern "C" fn(frame_time_ns: i64, ctx: *mut c_void);
pub type LooperCallback = unsafe extern "C" fn(fd: i32, events: i32, data: *mut c_void) -> i32;

#[cfg(target_os = "android")]
#[link(name = "android")]
extern "C" {
    pub fn ANativeWindow_fromSurface(env: *mut c_void, surface: *mut c_void) -> *mut ANativeWindow;
    pub fn ANativeWindow_release(w: *mut ANativeWindow);
    pub fn ANativeWindow_acquire(w: *mut ANativeWindow);
    pub fn ANativeWindow_getWidth(w: *mut ANativeWindow) -> i32;
    pub fn ANativeWindow_getHeight(w: *mut ANativeWindow) -> i32;
    pub fn ALooper_prepare(opts: i32) -> *mut ALooper;
    pub fn ALooper_pollOnce(timeout: i32, out_fd: *mut i32, out_events: *mut i32, out_data: *mut *mut c_void) -> i32;
    pub fn AChoreographer_getInstance() -> *mut AChoreographer;
}

#[cfg(target_os = "android")]
#[link(name = "nativewindow")]
extern "C" {
    pub fn AHardwareBuffer_lock(b: *mut AHardwareBuffer, usage: u64, fence: i32, rect: *const ARect, out: *mut *mut c_void) -> i32;
    pub fn AHardwareBuffer_unlock(b: *mut AHardwareBuffer, fence: *mut i32) -> i32;
}

use bwl_common::ndk_fn;

ndk_fn!(pub fn get_native_handle(*const AHardwareBuffer) -> *const NativeHandle; "libnativewindow.so", "AHardwareBuffer_getNativeHandle");

ndk_fn!(pub fn sc_create_from_window(*mut ANativeWindow, *const libc::c_char) -> *mut ASurfaceControl; "libandroid.so", "ASurfaceControl_createFromWindow");
ndk_fn!(pub fn sc_release(*mut ASurfaceControl); "libandroid.so", "ASurfaceControl_release");
ndk_fn!(pub fn tx_create() -> *mut ASurfaceTransaction; "libandroid.so", "ASurfaceTransaction_create");
ndk_fn!(pub fn tx_delete(*mut ASurfaceTransaction); "libandroid.so", "ASurfaceTransaction_delete");
ndk_fn!(pub fn tx_apply(*mut ASurfaceTransaction); "libandroid.so", "ASurfaceTransaction_apply");
ndk_fn!(pub fn tx_set_buffer(*mut ASurfaceTransaction, *mut ASurfaceControl, *mut AHardwareBuffer, i32); "libandroid.so", "ASurfaceTransaction_setBuffer");
ndk_fn!(pub fn tx_set_z_order(*mut ASurfaceTransaction, *mut ASurfaceControl, i32); "libandroid.so", "ASurfaceTransaction_setZOrder");
ndk_fn!(pub fn tx_set_visibility(*mut ASurfaceTransaction, *mut ASurfaceControl, i8); "libandroid.so", "ASurfaceTransaction_setVisibility");
ndk_fn!(pub fn tx_set_geometry(*mut ASurfaceTransaction, *mut ASurfaceControl, *const ARect, *const ARect, i32); "libandroid.so", "ASurfaceTransaction_setGeometry");
ndk_fn!(pub fn tx_set_transparency(*mut ASurfaceTransaction, *mut ASurfaceControl, i8); "libandroid.so", "ASurfaceTransaction_setBufferTransparency");
ndk_fn!(pub fn tx_reparent(*mut ASurfaceTransaction, *mut ASurfaceControl, *mut ASurfaceControl); "libandroid.so", "ASurfaceTransaction_reparent");
ndk_fn!(pub fn tx_set_on_complete(*mut ASurfaceTransaction, *mut c_void, OnComplete); "libandroid.so", "ASurfaceTransaction_setOnComplete");
ndk_fn!(pub fn stats_prev_release_fence(*mut ASurfaceTransactionStats, *mut ASurfaceControl) -> i32; "libandroid.so", "ASurfaceTransactionStats_getPreviousReleaseFenceFd");
ndk_fn!(pub fn stats_present_fence(*mut ASurfaceTransactionStats) -> i32; "libandroid.so", "ASurfaceTransactionStats_getPresentFenceFd");
ndk_fn!(pub fn stats_latch_time(*mut ASurfaceTransactionStats) -> i64; "libandroid.so", "ASurfaceTransactionStats_getLatchTime");
ndk_fn!(pub fn tx_set_frame_rate(*mut ASurfaceTransaction, *mut ASurfaceControl, f32, i8); "libandroid.so", "ASurfaceTransaction_setFrameRate");
ndk_fn!(pub fn tx_set_frame_rate_strategy(*mut ASurfaceTransaction, *mut ASurfaceControl, f32, i8, i8); "libandroid.so", "ASurfaceTransaction_setFrameRateWithChangeStrategy");
ndk_fn!(pub fn tx_set_dataspace(*mut ASurfaceTransaction, *mut ASurfaceControl, i32); "libandroid.so", "ASurfaceTransaction_setBufferDataSpace");
ndk_fn!(pub fn tx_set_hdr_smpte2086(*mut ASurfaceTransaction, *mut ASurfaceControl, *const AHdrMetadata_smpte2086); "libandroid.so", "ASurfaceTransaction_setHdrMetadata_smpte2086");
ndk_fn!(pub fn tx_set_hdr_cta861(*mut ASurfaceTransaction, *mut ASurfaceControl, *const AHdrMetadata_cta861_3); "libandroid.so", "ASurfaceTransaction_setHdrMetadata_cta861_3");
ndk_fn!(pub fn tx_set_desired_headroom(*mut ASurfaceTransaction, *mut ASurfaceControl, f32); "libandroid.so", "ASurfaceTransaction_setDesiredHdrHeadroom");
ndk_fn!(pub fn tx_set_frame_timeline(*mut ASurfaceTransaction, i64); "libandroid.so", "ASurfaceTransaction_setFrameTimeline");
ndk_fn!(pub fn tx_set_back_pressure(*mut ASurfaceTransaction, *mut ASurfaceControl, bool); "libandroid.so", "ASurfaceTransaction_setEnableBackPressure");

ndk_fn!(pub fn choreo_post_vsync(*mut AChoreographer, VsyncCallback, *mut c_void) -> i32; "libandroid.so", "AChoreographer_postVsyncCallback");
ndk_fn!(pub fn choreo_post_frame64(*mut AChoreographer, FrameCallback64, *mut c_void) -> i32; "libandroid.so", "AChoreographer_postFrameCallback64");
ndk_fn!(pub fn cbdata_frame_time(*const AChoreographerFrameCallbackData) -> i64; "libandroid.so", "AChoreographerFrameCallbackData_getFrameTimeNanos");
ndk_fn!(pub fn cbdata_timelines_len(*const AChoreographerFrameCallbackData) -> usize; "libandroid.so", "AChoreographerFrameCallbackData_getFrameTimelinesLength");
ndk_fn!(pub fn cbdata_preferred_index(*const AChoreographerFrameCallbackData) -> usize; "libandroid.so", "AChoreographerFrameCallbackData_getPreferredFrameTimelineIndex");
ndk_fn!(pub fn cbdata_vsync_id(*const AChoreographerFrameCallbackData, usize) -> i64; "libandroid.so", "AChoreographerFrameCallbackData_getFrameTimelineVsyncId");
ndk_fn!(pub fn cbdata_expected_present(*const AChoreographerFrameCallbackData, usize) -> i64; "libandroid.so", "AChoreographerFrameCallbackData_getFrameTimelineExpectedPresentationTimeNanos");
ndk_fn!(pub fn cbdata_deadline(*const AChoreographerFrameCallbackData, usize) -> i64; "libandroid.so", "AChoreographerFrameCallbackData_getFrameTimelineDeadlineNanos");

ndk_fn!(pub fn adpf_manager() -> *mut APerformanceHintManager; "libandroid.so", "APerformanceHint_getManager");
ndk_fn!(pub fn adpf_create(*mut APerformanceHintManager, *const i32, usize, i64) -> *mut APerformanceHintSession; "libandroid.so", "APerformanceHint_createSession");
ndk_fn!(pub fn adpf_report(*mut APerformanceHintSession, i64) -> i32; "libandroid.so", "APerformanceHint_reportActualWorkDuration");
ndk_fn!(pub fn adpf_update_target(*mut APerformanceHintSession, i64) -> i32; "libandroid.so", "APerformanceHint_updateTargetWorkDuration");

/// Host stand-ins for the linked API 26 calls (host builds never reach them).
#[cfg(not(target_os = "android"))]
#[allow(non_snake_case, clippy::missing_safety_doc)]
pub unsafe fn AHardwareBuffer_lock(_b: *mut AHardwareBuffer, _u: u64, _f: i32, _r: *const ARect, _o: *mut *mut c_void) -> i32 {
    -1
}
#[cfg(not(target_os = "android"))]
#[allow(non_snake_case, clippy::missing_safety_doc)]
pub unsafe fn AHardwareBuffer_unlock(_b: *mut AHardwareBuffer, _f: *mut i32) -> i32 {
    -1
}
#[cfg(not(target_os = "android"))]
#[allow(non_snake_case, clippy::missing_safety_doc)]
pub unsafe fn ANativeWindow_release(_w: *mut ANativeWindow) {}
#[cfg(not(target_os = "android"))]
#[allow(non_snake_case, clippy::missing_safety_doc)]
pub unsafe fn ANativeWindow_getWidth(_w: *mut ANativeWindow) -> i32 {
    0
}
#[cfg(not(target_os = "android"))]
#[allow(non_snake_case, clippy::missing_safety_doc)]
pub unsafe fn ANativeWindow_getHeight(_w: *mut ANativeWindow) -> i32 {
    0
}
