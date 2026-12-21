//! Dispatchable handles and the one-hop stubs.
//!
//! The driver underneath is the Android Vulkan loader (system libvulkan, or adrenotools' private copy of
//! it). It keeps its own data pointer in the first word of the VkInstance / VkPhysicalDevice / VkDevice /
//! VkQueue it hands out and reads it back in vkGetDeviceQueue, vkAllocateCommandBuffers, vkDestroyDevice
//! and friends, while the game-side loader writes ITS dispatch pointer into that same first word. So those
//! four handle types are wrapped here (first word reserved for the game-side loader). Command buffers are
//! not: the game holds the driver's VkCommandBuffer and vkGetDeviceProcAddr returns the driver's own
//! function for every VkCommandBuffer command (no hop on the hot path).
//!
//! For wrapped handles, commands we do not intercept go through a generated stub (build.rs): it loads
//! the driver handle and the driver function from the wrapper and tail-jumps, touching only x0/x16/x17,
//! so one stub serves every signature.

use std::collections::HashMap;
use std::ffi::CStr;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::Mutex;

pub const ICD_LOADER_MAGIC: usize = 0x01CD_C0DE;
pub const SLOTS: usize = 1024;
const STUB_STRIDE: usize = 32;

#[cfg(target_arch = "aarch64")]
core::arch::global_asm!(include_str!(concat!(env!("OUT_DIR"), "/stubs.s")));

#[cfg(target_arch = "aarch64")]
extern "C" {
    fn bwl_vk_stubs();
}

/// First bytes of every wrapped dispatchable object. The stubs read `real` at +8 and `table` at +16.
#[repr(C)]
pub struct Dispatchable {
    pub loader_data: usize,
    pub real: usize,
    pub table: *const AtomicUsize,
}

impl Dispatchable {
    pub fn new(real: usize, table: &SlotTable) -> Dispatchable {
        Dispatchable { loader_data: ICD_LOADER_MAGIC, real, table: table.as_ptr() }
    }
}

/// Driver function pointers by slot. Filled lazily; a slot is written before its stub is handed out.
pub struct SlotTable {
    slots: Box<[AtomicUsize]>,
}

impl Default for SlotTable {
    fn default() -> Self {
        SlotTable::new()
    }
}

impl SlotTable {
    pub fn new() -> SlotTable {
        let v: Vec<AtomicUsize> = (0..SLOTS).map(|_| AtomicUsize::new(0)).collect();
        SlotTable { slots: v.into_boxed_slice() }
    }
    pub fn as_ptr(&self) -> *const AtomicUsize {
        self.slots.as_ptr()
    }
    pub fn get(&self, slot: usize) -> usize {
        self.slots.get(slot).map(|s| s.load(Ordering::Acquire)).unwrap_or(0)
    }
    pub fn set(&self, slot: usize, f: usize) {
        if let Some(s) = self.slots.get(slot) {
            s.store(f, Ordering::Release);
        }
    }
}

static REGISTRY: Mutex<Option<HashMap<Vec<u8>, usize>>> = Mutex::new(None);

/// The slot number for a command name (assigned on first use, shared by every table).
pub fn slot_for(name: &CStr) -> Option<usize> {
    let mut g = REGISTRY.lock().ok()?;
    let map = g.get_or_insert_with(HashMap::new);
    if let Some(s) = map.get(name.to_bytes()) {
        return Some(*s);
    }
    let n = map.len();
    if n >= SLOTS {
        return None;
    }
    map.insert(name.to_bytes().to_vec(), n);
    Some(n)
}

/// Address of the stub for `slot`.
#[cfg(target_arch = "aarch64")]
pub fn stub(slot: usize) -> usize {
    bwl_vk_stubs as *const () as usize + slot * STUB_STRIDE
}

#[cfg(not(target_arch = "aarch64"))]
pub fn stub(_slot: usize) -> usize {
    0
}

/// Fill `slot` of `table` with `driver_fn` (if not already) and return the stub, or 0 when the driver
/// has no such command.
pub fn stub_for(table: &SlotTable, name: &CStr, driver_fn: impl FnOnce() -> usize) -> usize {
    let Some(slot) = slot_for(name) else {
        return 0;
    };
    if table.get(slot) == 0 {
        let f = driver_fn();
        if f == 0 {
            return 0;
        }
        table.set(slot, f);
    }
    stub(slot)
}

/// Which object a Vulkan command dispatches on (its first parameter), from its name.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Level {
    Global,
    Instance,
    PhysicalDevice,
    Device,
    Queue,
    CommandBuffer,
}

pub fn classify(name: &[u8]) -> Level {
    let s = std::str::from_utf8(name).unwrap_or("");
    match s {
        "vkCreateInstance" | "vkEnumerateInstanceExtensionProperties" | "vkEnumerateInstanceLayerProperties"
        | "vkEnumerateInstanceVersion" => return Level::Global,
        "vkDestroyInstance" | "vkEnumeratePhysicalDevices" | "vkEnumeratePhysicalDeviceGroups"
        | "vkEnumeratePhysicalDeviceGroupsKHR" | "vkGetInstanceProcAddr" | "vkDestroySurfaceKHR"
        | "vkDebugReportMessageEXT" | "vkSubmitDebugUtilsMessageEXT" => return Level::Instance,
        "vkEnumerateDeviceExtensionProperties" | "vkEnumerateDeviceLayerProperties" | "vkCreateDevice"
        | "vkReleaseDisplayEXT" | "vkGetRandROutputDisplayEXT" | "vkGetDrmDisplayEXT" | "vkGetWinrtDisplayNV" => {
            return Level::PhysicalDevice
        }
        "vkBeginCommandBuffer" | "vkEndCommandBuffer" | "vkResetCommandBuffer" => return Level::CommandBuffer,
        "vkGetQueueCheckpointDataNV" | "vkGetQueueCheckpointData2NV" => return Level::Queue,
        _ => {}
    }
    if s.starts_with("vkCmd") {
        return Level::CommandBuffer;
    }
    if s.starts_with("vkQueue") {
        return Level::Queue;
    }
    // vkEnumeratePhysicalDevices / ...Groups(KHR) are instance commands (matched above); every other
    // vkEnumeratePhysicalDevice* (e.g. ...QueueFamilyPerformanceQueryCountersKHR) takes a VkPhysicalDevice.
    if s.starts_with("vkGetPhysicalDevice")
        || s.starts_with("vkEnumeratePhysicalDevice")
        || s.starts_with("vkGetDisplayModeProperties")
        || s.starts_with("vkGetDisplayPlane")
        || s.starts_with("vkCreateDisplayMode")
        || (s.starts_with("vkAcquire") && s.contains("Display"))
    {
        return Level::PhysicalDevice;
    }
    if (s.starts_with("vkCreate") && s.contains("Surface"))
        || s.starts_with("vkCreateDebug")
        || s.starts_with("vkDestroyDebug")
    {
        return Level::Instance;
    }
    Level::Device
}

/// The wrapper behind a wrapped handle.
///
/// # Safety
/// `h` must be a handle this adapter created as a `T` whose first field is a `Dispatchable`.
pub unsafe fn from_handle<'a, T>(h: u64) -> Option<&'a T> {
    if h == 0 {
        None
    } else {
        // SAFETY: caller guarantees the handle came from Box<T> leaked by us and is alive.
        Some(unsafe { &*(h as usize as *const T) })
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn classify_names() {
        assert_eq!(classify(b"vkCmdDraw"), Level::CommandBuffer);
        assert_eq!(classify(b"vkBeginCommandBuffer"), Level::CommandBuffer);
        assert_eq!(classify(b"vkQueueSubmit2"), Level::Queue);
        assert_eq!(classify(b"vkQueuePresentKHR"), Level::Queue);
        assert_eq!(classify(b"vkGetQueueCheckpointDataNV"), Level::Queue);
        assert_eq!(classify(b"vkCreateBuffer"), Level::Device);
        assert_eq!(classify(b"vkAcquireNextImageKHR"), Level::Device);
        assert_eq!(classify(b"vkCreateSharedSwapchainsKHR"), Level::Device);
        assert_eq!(classify(b"vkGetDeviceGroupSurfacePresentModesKHR"), Level::Device);
        assert_eq!(classify(b"vkGetPhysicalDeviceSurfaceSupportKHR"), Level::PhysicalDevice);
        assert_eq!(classify(b"vkAcquireDrmDisplayEXT"), Level::PhysicalDevice);
        assert_eq!(classify(b"vkCreateDevice"), Level::PhysicalDevice);
        assert_eq!(classify(b"vkCreateWaylandSurfaceKHR"), Level::Instance);
        assert_eq!(classify(b"vkCreateDisplayPlaneSurfaceKHR"), Level::Instance);
        assert_eq!(classify(b"vkCreateDebugUtilsMessengerEXT"), Level::Instance);
        assert_eq!(classify(b"vkEnumerateInstanceVersion"), Level::Global);
        assert_eq!(classify(b"vkAcquireProfilingLockKHR"), Level::Device);
        assert_eq!(classify(b"vkEnumeratePhysicalDevices"), Level::Instance);
        assert_eq!(classify(b"vkEnumeratePhysicalDeviceGroupsKHR"), Level::Instance);
        assert_eq!(classify(b"vkEnumeratePhysicalDeviceQueueFamilyPerformanceQueryCountersKHR"), Level::PhysicalDevice);
    }

    #[test]
    fn slots_are_stable() {
        let a = slot_for(c"vkTestSlotA").unwrap();
        let b = slot_for(c"vkTestSlotB").unwrap();
        assert_ne!(a, b);
        assert_eq!(slot_for(c"vkTestSlotA"), Some(a));
    }

    // The stub must hand the driver function the real handle in x0 and every other argument
    // (registers and stack) untouched.
    #[cfg(target_arch = "aarch64")]
    extern "C" fn probe(h: usize, a: u64, b: u64, c: u64, d: u64, e: u64, f: u64, g: u64, s1: u64, s2: u64) -> u64 {
        assert_eq!(h, 0xABCD);
        assert_eq!((a, b, c, d, e, f, g, s1, s2), (1, 2, 3, 4, 5, 6, 7, 8, 9));
        0x55
    }

    #[cfg(target_arch = "aarch64")]
    extern "C" fn probe_float(h: usize, x: f32, y: f64, n: u32) -> f64 {
        assert_eq!(h, 0x1234);
        x as f64 + y + n as f64
    }

    #[cfg(target_arch = "aarch64")]
    #[test]
    fn stub_swaps_first_argument_only() {
        let table = SlotTable::new();
        let s = stub_for(&table, c"vkTestStubProbe", || probe as *const () as usize);
        assert_ne!(s, 0);
        let obj = Dispatchable::new(0xABCD, &table);
        type F = extern "C" fn(*const Dispatchable, u64, u64, u64, u64, u64, u64, u64, u64, u64) -> u64;
        // SAFETY: the stub tail-calls `probe`, which has this signature with a usize first argument.
        let f: F = unsafe { std::mem::transmute(s) };
        assert_eq!(f(&obj, 1, 2, 3, 4, 5, 6, 7, 8, 9), 0x55);

        let s2 = stub_for(&table, c"vkTestStubFloat", || probe_float as *const () as usize);
        let obj2 = Dispatchable::new(0x1234, &table);
        type G = extern "C" fn(*const Dispatchable, f32, f64, u32) -> f64;
        // SAFETY: as above.
        let g: G = unsafe { std::mem::transmute(s2) };
        assert_eq!(g(&obj2, 1.5, 2.25, 3), 6.75);
    }
}
