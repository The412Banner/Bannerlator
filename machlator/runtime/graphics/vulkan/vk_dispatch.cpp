#include "vk_context.hpp"

#include <dlfcn.h>

#include <atomic>
#include <cstring>

#include "../../core/logger.hpp"

#define MLR_VK_DEFINE_PFN(name) __attribute__((visibility("hidden"))) PFN_##name name = nullptr;
MLR_VK_FUNCTIONS(MLR_VK_DEFINE_PFN)
MLR_VK_RT_FUNCTIONS(MLR_VK_DEFINE_PFN)
#undef MLR_VK_DEFINE_PFN

namespace machlator::gfx::vk {
namespace {
constexpr const char* kTag = "MLR_VK";

#define MLR_VK_COUNT(name) +1u
constexpr unsigned kDeviceFunctionCount = 0u MLR_VK_DEVICE_FUNCTIONS(MLR_VK_COUNT);
#undef MLR_VK_COUNT

// set_device_dispatch(); atomic only because the setter may run on another thread than VkContext::init.
std::atomic<bool> g_device_dispatch{true};

// File name of the library `fn` lies in ("?" when unknown): shows in the log whether vkCmdDraw goes to the loader
// (libvulkan.so) or straight to the driver (vulkan.adreno.so, a custom HAL).
const char* library_of(const void* fn) {
    Dl_info info{};
    if (!fn || !dladdr(fn, &info) || !info.dli_fname) return "?";
    const char* slash = std::strrchr(info.dli_fname, '/');
    return slash ? slash + 1 : info.dli_fname;
}
}  // namespace

void set_device_dispatch(bool device_table) {
    g_device_dispatch.store(device_table, std::memory_order_relaxed);
}

void load_vulkan_device_functions(VkDevice device) {
    if (!g_device_dispatch.load(std::memory_order_relaxed)) {
        MLR_LOGI(kTag, "Vulkan dispatch: loader trampolines (device table off by setting): 0 of %u device-level entry "
                 "points re-resolved; vkCmdDraw in %s", kDeviceFunctionCount,
                 library_of(reinterpret_cast<const void*>(vkCmdDraw)));
        return;
    }
    if (device == VK_NULL_HANDLE || !vkGetDeviceProcAddr) {
        MLR_LOGE(kTag, "Vulkan dispatch: no device / vkGetDeviceProcAddr, staying on the loader trampolines");
        return;
    }
    // Runs on the thread that creates the device, before the Metal runtime, the game's threads and the frame
    // generation libraries exist (game_runner: VkContext::init precedes register_metal_framework). So nothing reads
    // these pointers while they change, and wrappers installed later (the call-accounting thunks of
    // install_vk_call_accounting) wrap the device's addresses instead of being overwritten by them. LSFG
    // resolves its own tables from vkGetInstanceProcAddr and never see these pointers.
    unsigned resolved = 0, moved = 0, kept = 0;
#define MLR_VK_DEVICE(name)                                                                                    \
    if (auto fn = reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr(device, #name))) {                          \
        if (fn != name) ++moved;                                                                               \
        name = fn;                                                                                             \
        ++resolved;                                                                                            \
    } else {                                                                                                   \
        ++kept;                                                                                                \
        MLR_LOGW(kTag, "Vulkan dispatch: vkGetDeviceProcAddr(%s) = NULL, keeping the loader's %p", #name,      \
                 reinterpret_cast<const void*>(name));                                                         \
    }
    MLR_VK_DEVICE_FUNCTIONS(MLR_VK_DEVICE)
#undef MLR_VK_DEVICE
    MLR_LOGI(kTag, "Vulkan dispatch: device table (vkGetDeviceProcAddr): %u of %u device-level entry points "
             "re-resolved (%u at a new address), %u kept on the loader; vkCmdDraw in %s",
             resolved, kDeviceFunctionCount, moved, kept, library_of(reinterpret_cast<const void*>(vkCmdDraw)));
}

void* open_system_vulkan_loader() {
#ifdef __ANDROID__
    constexpr const char* kLoader = "libvulkan.so";
#else
    // glibc systems ship the Khronos loader under its soname only; libvulkan.so is the -dev package's link.
    constexpr const char* kLoader = "libvulkan.so.1";
#endif
    void* h = dlopen(kLoader, RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        const char* err = dlerror();
        MLR_LOGE(kTag, "dlopen(%s) failed: %s", kLoader, err ? err : "?");
    }
    return h;
}

void reset_vulkan_functions() {
#define MLR_VK_RESET(name) name = nullptr;
    MLR_VK_FUNCTIONS(MLR_VK_RESET)
    MLR_VK_RT_FUNCTIONS(MLR_VK_RESET)
#undef MLR_VK_RESET
}

bool load_vulkan_ray_tracing_functions(VkDevice device) {
    unsigned unresolved = 0;
#define MLR_VK_DEVICE(name)                                                                       \
    name = reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr(device, #name));                      \
    if (!name) {                                                                                  \
        ++unresolved;                                                                             \
        MLR_LOGE(kTag, "Ray tracing entry point %s is not provided by the driver", #name);        \
    }
    MLR_VK_RT_FUNCTIONS(MLR_VK_DEVICE)
#undef MLR_VK_DEVICE
    return unresolved == 0;
}

bool load_vulkan_global_functions(void* loader, const char* label) {
    reset_vulkan_functions();
    if (!loader) return false;
    unsigned found = 0, missing = 0;
#define MLR_VK_DLSYM(name)                                                   \
    name = reinterpret_cast<PFN_##name>(dlsym(loader, #name));               \
    if (name) ++found; else ++missing;
    MLR_VK_FUNCTIONS(MLR_VK_DLSYM)
#undef MLR_VK_DLSYM
    MLR_LOGI(kTag, "Vulkan loader [%s]: %u entry points exported, %u left for vkGetInstanceProcAddr",
             label ? label : "?", found, missing);
    if (!vkGetInstanceProcAddr || !vkCreateInstance) {
        MLR_LOGE(kTag, "Vulkan loader [%s] lacks vkGetInstanceProcAddr/vkCreateInstance", label ? label : "?");
        return false;
    }
    return true;
}

void load_vulkan_instance_functions(VkInstance instance) {
    unsigned unresolved = 0;
#define MLR_VK_INSTANCE(name)                                                                     \
    if (!name) {                                                                                  \
        name = reinterpret_cast<PFN_##name>(vkGetInstanceProcAddr(instance, #name));              \
        if (name) {                                                                               \
            MLR_LOGI(kTag, "Vulkan entry point %s resolved via vkGetInstanceProcAddr", #name);    \
        } else {                                                                                  \
            ++unresolved;                                                                         \
            MLR_LOGE(kTag, "Vulkan entry point %s is not provided by the loader/driver", #name);  \
        }                                                                                         \
    }
    MLR_VK_FUNCTIONS(MLR_VK_INSTANCE)
#undef MLR_VK_INSTANCE
    if (unresolved) MLR_LOGE(kTag, "%u Vulkan entry points unresolved", unresolved);
}

}  // namespace machlator::gfx::vk
