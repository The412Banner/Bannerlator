#pragma once

// What phone the runtime runs on: read from the system, never assumed (testers use other phones than the one this
// port was developed on). The names the game sees (sysctl machdep.cpu.brand_string, MTLDevice.name, CGDisplay
// vendor / model, NSProcessInfo OS version) are built from it, and the log opens with a device line.

#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <string>

namespace machlator::device {

struct DeviceInfo {
    std::string manufacturer;     // ro.product.manufacturer ("OPPO")
    std::string model;            // ro.product.model
    std::string soc_vendor;       // ro.soc.manufacturer ("QTI", "Mediatek", "Google"), "" when the property is empty
    std::string soc_model;        // ro.soc.model ("SM8735", "MT6989", "Tensor G3")
    std::string platform;         // ro.board.platform (Qualcomm code name: "sun", "pineapple", ...)
    std::string soc_raw;          // "Qualcomm SM8735" (vendor + model), or "platform <name>" without ro.soc.*
    std::string android_release;  // ro.build.version.release ("16")
    int sdk = 0;                  // ro.build.version.sdk
    uint64_t ram_bytes = 0;       // what the kernel manages (sysinfo), a little under the advertised size
};

// Read once, on first use (thread-safe).
const DeviceInfo& info();

// The SoC's marketing name ("Snapdragon 8s Gen 4"). The table of names is the launcher's (SocNames.kt, one table for
// the launcher screens and the runtime); GameActivity passes the name before the game starts. Without it: soc_raw.
void set_soc_brand(const char* name);
std::string soc_brand();

// The cores this process may run on right now: the app's cpuset and the launcher's "CPU cores" mask (jni_bridge
// applies it to every thread), as the affinity of the reference thread shows them. At least 1.
int usable_cpu_count();
// The thread whose affinity is the process's: the app's main thread, until the thread placement binds that one to some
// of the cores and names its own thread, which it never binds (darwin/thread_placement.cpp).
inline std::atomic<int> g_cpu_mask_reference{0};
inline void set_cpu_mask_reference(int tid) { g_cpu_mask_reference.store(tid, std::memory_order_relaxed); }
inline int cpu_mask_reference() {
    const int tid = g_cpu_mask_reference.load(std::memory_order_relaxed);
    return tid ? tid : static_cast<int>(getpid());
}

// The GPU, from the Vulkan physical device (vk_context.cpp calls this once the device is chosen).
void set_gpu_identity(uint32_t vendor_id, uint32_t device_id, const char* vk_device_name);
bool gpu_known();
uint32_t gpu_vendor_id();    // Vulkan vendorID (0x5143 Qualcomm, 0x13B5 Arm, ...), 0 before Vulkan
uint32_t gpu_device_id();
// The Vulkan device name without trademark marks ("Adreno (TM) 825" -> "Adreno 825"); "" before Vulkan.
std::string gpu_label();
// A stable number for the GPU model: an Adreno's number read as hex digits (825 -> 0x825, as the runtime always
// reported it), otherwise the low 16 bits of the Vulkan deviceID. 0 before Vulkan.
uint32_t gpu_model_code();

// "Device: <manufacturer> <model> | SoC: Snapdragon 8s Gen 4 (SM8735) [platform sun] | RAM 11466 MiB | Android 16
// (SDK 36) | CPU: 8 cores (8 online, 8 usable by this process)" - logged once by the runner after the start banner.
void log_device_banner();

}  // namespace machlator::device
