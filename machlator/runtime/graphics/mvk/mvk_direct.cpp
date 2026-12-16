#include "mvk_direct.hpp"

#include <dlfcn.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#include "../../core/device_info.hpp"
#include "../../core/logger.hpp"
#include "../../darwin/thread_placement.hpp"
#include "../../darwin/thread_placement_logic.hpp"
#include "../../darwin/thread_policy.hpp"
#include "../../loader/macho_functions.hpp"
#include "../../loader/macho_mapper.hpp"
#include "../metal/compile_governor.hpp"
#include "../metal/metal_api.hpp"
#include "../vulkan/vk_context.hpp"
#include "late_pipelines.hpp"
#include "mvk_names.hpp"
#include "pipeline_book.hpp"
#include "set_fold.hpp"

extern "C" uint64_t darwin_reported_memory_override();

namespace machlator::gfx::mvk {
namespace {

constexpr const char* kTag = "MLR_MVK";

vk::VkContext* g_ctx = nullptr;
bool g_goes_on = false;  // start()

// What the game does, for the "Vulkan direct" log line.
std::atomic<uint64_t> g_submits{0}, g_presents{0};
std::atomic<uint64_t> g_gfx_pipes{0}, g_cs_pipes{0}, g_pipe_fail{0}, g_pipe_ns{0}, g_pipe_max_ns{0}, g_pipe_kept{0};
std::atomic<uint64_t> g_pipe_known{0}, g_pipe_again{0};
std::atomic<uint64_t> g_mem_bytes{0}, g_mem_count{0}, g_mem_fail{0};

int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// --- the driver's functions ---

PFN_vkVoidFunction from_driver(const std::string& name) {
    return instance_level(name) ? vkGetInstanceProcAddr(g_ctx->instance(), name.c_str())
                                : vkGetDeviceProcAddr(g_ctx->device(), name.c_str());
}

// The runtime's own pointers to these may be wrapped with its call accounting, which counts Metal work only.
PFN_vkQueueSubmit g_drv_submit = nullptr;
PFN_vkVoidFunction g_drv_submit2 = nullptr;
PFN_vkCreateGraphicsPipelines g_drv_gfx = nullptr;
PFN_vkCreateComputePipelines g_drv_cs = nullptr;
PFN_vkCreateImage g_drv_image = nullptr;
PFN_vkAllocateMemory g_drv_alloc = nullptr;
PFN_vkFreeMemory g_drv_free = nullptr;
PFN_vkWaitForFences g_drv_wait = nullptr;
PFN_vkGetPhysicalDeviceMemoryProperties2 g_drv_mem2 = nullptr;

template <typename T>
VkResult give(const std::vector<T>& have, uint32_t* count, T* out) {
    if (!count) return VK_SUCCESS;
    if (!out) {
        *count = static_cast<uint32_t>(have.size());
        return VK_SUCCESS;
    }
    const uint32_t n = std::min<uint32_t>(*count, static_cast<uint32_t>(have.size()));
    std::copy_n(have.begin(), n, out);
    *count = n;
    return n < have.size() ? VK_INCOMPLETE : VK_SUCCESS;
}

VkExtensionProperties ext(const char* name, uint32_t version) {
    VkExtensionProperties e{};
    std::strncpy(e.extensionName, name, sizeof(e.extensionName) - 1);
    e.specVersion = version;
    return e;
}

void check_device(VkResult r, const char* where) {
    if (r != VK_ERROR_DEVICE_LOST) return;
    static std::atomic<bool> s_said{false};
    if (s_said.exchange(true)) return;
    MLR_LOGE(kTag, "The GPU device was lost (%s): the driver's report follows", where);
    (void)g_ctx->log_device_fault();
}

// --- instance and physical device ---

VKAPI_ATTR VkResult VKAPI_CALL instance_version(uint32_t* v) {
    if (v) *v = VK_API_VERSION_1_3;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL instance_extensions(const char* layer, uint32_t* count, VkExtensionProperties* out) {
    static const std::vector<VkExtensionProperties> kHave = {
        ext("VK_KHR_surface", 25),
        ext("VK_EXT_metal_surface", 1),
        ext("VK_MVK_macos_surface", 3),
        ext("VK_KHR_get_physical_device_properties2", 2),
        ext("VK_KHR_get_surface_capabilities2", 1),
        ext("VK_KHR_device_group_creation", 1),
        ext("VK_KHR_external_fence_capabilities", 1),
        ext("VK_KHR_external_memory_capabilities", 1),
        ext("VK_KHR_external_semaphore_capabilities", 1),
        ext("VK_KHR_portability_enumeration", 1),
        ext("VK_EXT_debug_report", 10),
        ext("VK_EXT_debug_utils", 2),
        ext("VK_EXT_swapchain_colorspace", 4),
    };
    if (layer && *layer) {
        if (count) *count = 0;
        return VK_ERROR_LAYER_NOT_PRESENT;
    }
    return give(kHave, count, out);
}

VKAPI_ATTR VkResult VKAPI_CALL no_layers(uint32_t* count, VkLayerProperties*) {
    if (count) *count = 0;
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL no_device_layers(VkPhysicalDevice, uint32_t* count, VkLayerProperties*) {
    if (count) *count = 0;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL create_instance(const VkInstanceCreateInfo* ci, const VkAllocationCallbacks*, VkInstance* out) {
    if (!out) return VK_ERROR_INITIALIZATION_FAILED;
    const VkApplicationInfo* app = ci ? ci->pApplicationInfo : nullptr;
    const uint32_t v = app ? app->apiVersion : 0;
    std::string exts;
    for (uint32_t i = 0; ci && i < ci->enabledExtensionCount; ++i) {
        exts += ' ';
        exts += ci->ppEnabledExtensionNames[i];
    }
    MLR_LOGI(kTag, "vkCreateInstance: \"%s\", engine \"%s\", Vulkan %u.%u, extensions:%s | it gets the runtime's instance",
             app && app->pApplicationName ? app->pApplicationName : "", app && app->pEngineName ? app->pEngineName : "",
             VK_API_VERSION_MAJOR(v), VK_API_VERSION_MINOR(v), exts.empty() ? " none" : exts.c_str());
    *out = g_ctx->instance();
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL destroy_instance(VkInstance, const VkAllocationCallbacks*) {}

VKAPI_ATTR VkResult VKAPI_CALL physical_devices(VkInstance, uint32_t* count, VkPhysicalDevice* out) {
    return give(std::vector<VkPhysicalDevice>{g_ctx->physical_device()}, count, out);
}

VKAPI_ATTR VkResult VKAPI_CALL physical_device_groups(VkInstance, uint32_t* count, VkPhysicalDeviceGroupProperties* out) {
    if (!count) return VK_SUCCESS;
    if (out && *count > 0) {
        out[0].physicalDeviceCount = 1;
        out[0].physicalDevices[0] = g_ctx->physical_device();
        out[0].subsetAllocation = VK_FALSE;
    } else if (out) {
        return VK_INCOMPLETE;
    }
    *count = 1;
    return VK_SUCCESS;
}

// The GPU's limits and format support stay the phone's; who made it and what drives it is what a Mac says, as the game
// was written for that.
void as_mac(VkPhysicalDeviceProperties& p) {
    p.apiVersion = std::min<uint32_t>(p.apiVersion, VK_API_VERSION_1_3);
    p.driverVersion = 10400;  // MoltenVK 1.4.0
    p.vendorID = 0x106B;
    p.deviceID = 0x0D0603EF;
    p.deviceType = VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
    const std::string name = metal::mtl_device_name();
    std::memset(p.deviceName, 0, sizeof(p.deviceName));
    std::strncpy(p.deviceName, name.c_str(), sizeof(p.deviceName) - 1);
    p.limits.maxBoundDescriptorSets = fold::sets_offered(p.limits.maxBoundDescriptorSets);
}

VKAPI_ATTR void VKAPI_CALL device_properties(VkPhysicalDevice, VkPhysicalDeviceProperties* out) {
    if (!out) return;
    vkGetPhysicalDeviceProperties(g_ctx->physical_device(), out);
    as_mac(*out);
}

VKAPI_ATTR void VKAPI_CALL device_properties2(VkPhysicalDevice, VkPhysicalDeviceProperties2* out) {
    if (!out) return;
    vkGetPhysicalDeviceProperties2(g_ctx->physical_device(), out);
    as_mac(out->properties);
    auto driver = [](VkDriverId& id, char* name, char* info, VkConformanceVersion& cv) {
        id = VK_DRIVER_ID_MOLTENVK;
        std::memset(name, 0, VK_MAX_DRIVER_NAME_SIZE);
        std::strcpy(name, "MoltenVK");
        std::memset(info, 0, VK_MAX_DRIVER_INFO_SIZE);
        std::strcpy(info, "1.4.0");
        cv = {1, 3, 8, 0};
    };
    for (auto* n = static_cast<VkBaseOutStructure*>(out->pNext); n; n = n->pNext) {
        if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES) {
            auto* d = reinterpret_cast<VkPhysicalDeviceDriverProperties*>(n);
            driver(d->driverID, d->driverName, d->driverInfo, d->conformanceVersion);
        } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES) {
            auto* d = reinterpret_cast<VkPhysicalDeviceVulkan12Properties*>(n);
            driver(d->driverID, d->driverName, d->driverInfo, d->conformanceVersion);
        }
    }
}

VKAPI_ATTR void VKAPI_CALL device_features(VkPhysicalDevice, VkPhysicalDeviceFeatures* out) {
    if (out) *out = g_ctx->game_vulkan_info().core;
}

VKAPI_ATTR void VKAPI_CALL device_features2(VkPhysicalDevice, VkPhysicalDeviceFeatures2* out) {
    if (!out) return;
    vkGetPhysicalDeviceFeatures2(g_ctx->physical_device(), out);
    const auto& on = g_ctx->game_vulkan_info();
    out->features = on.core;
    auto fill = [](VkBaseOutStructure* n, auto value) {
        value.pNext = n->pNext;
        std::memcpy(static_cast<void*>(n), &value, sizeof(value));
    };
    for (auto* n = static_cast<VkBaseOutStructure*>(out->pNext); n; n = n->pNext) {
        if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES) fill(n, on.v11);
        else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) fill(n, on.v12);
        else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES) fill(n, on.v13);
    }
}

// The extensions the device was created with, without the ones that belong to the runtime's own swapchain.
const std::vector<VkExtensionProperties>& device_extension_list() {
    static const std::vector<VkExtensionProperties> list = [] {
        std::unordered_map<std::string, uint32_t> version;
        uint32_t n = 0;
        vkEnumerateDeviceExtensionProperties(g_ctx->physical_device(), nullptr, &n, nullptr);
        std::vector<VkExtensionProperties> all(n);
        vkEnumerateDeviceExtensionProperties(g_ctx->physical_device(), nullptr, &n, all.data());
        for (uint32_t i = 0; i < n; ++i) version[all[i].extensionName] = all[i].specVersion;
        static const std::unordered_set<std::string_view> kHidden = {
            "VK_KHR_swapchain", "VK_GOOGLE_display_timing", "VK_EXT_hdr_metadata", "VK_KHR_incremental_present",
            "VK_KHR_present_id", "VK_KHR_present_wait",
        };
        std::vector<VkExtensionProperties> out{ext("VK_KHR_swapchain", 70)};
        for (const std::string& e : g_ctx->game_vulkan_info().extensions) {
            if (!kHidden.count(e)) out.push_back(ext(e.c_str(), version.count(e) ? version[e] : 1));
        }
        return out;
    }();
    return list;
}

VKAPI_ATTR VkResult VKAPI_CALL device_extensions(VkPhysicalDevice, const char* layer, uint32_t* count,
                                                 VkExtensionProperties* out) {
    if (layer && *layer) {
        if (count) *count = 0;
        return VK_SUCCESS;
    }
    return give(device_extension_list(), count, out);
}

// Our one queue: the runtime and the game submit to it in turn. Families before ours (none on the known drivers) are
// listed without abilities, so that the indices stay the driver's.
std::vector<VkQueueFamilyProperties> queue_family_list() {
    uint32_t n = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_ctx->physical_device(), &n, nullptr);
    std::vector<VkQueueFamilyProperties> q(n);
    vkGetPhysicalDeviceQueueFamilyProperties(g_ctx->physical_device(), &n, q.data());
    const uint32_t ours = g_ctx->graphics_queue_family();
    q.resize(ours + 1);
    for (uint32_t i = 0; i < ours; ++i) q[i].queueFlags = 0;
    q[ours].queueCount = 1;
    q[ours].queueFlags &= VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
    q[ours].queueFlags |= VK_QUEUE_TRANSFER_BIT;
    return q;
}

VKAPI_ATTR void VKAPI_CALL queue_families(VkPhysicalDevice, uint32_t* count, VkQueueFamilyProperties* out) {
    (void)give(queue_family_list(), count, out);
}

VKAPI_ATTR void VKAPI_CALL queue_families2(VkPhysicalDevice, uint32_t* count, VkQueueFamilyProperties2* out) {
    const auto q = queue_family_list();
    if (!count) return;
    if (out) {
        *count = std::min<uint32_t>(*count, static_cast<uint32_t>(q.size()));
        for (uint32_t i = 0; i < *count; ++i) out[i].queueFamilyProperties = q[i];
    } else {
        *count = static_cast<uint32_t>(q.size());
    }
}

// The phone's driver offers most of the RAM as one heap; Android ends a process long before it could use that. The game
// is told a share, as Metal's recommendedMaxWorkingSetSize does on a Mac, and the launcher's memory setting counts.
uint64_t memory_limit() {
    constexpr uint64_t kCap = 4ULL << 30;
    uint64_t ram = darwin_reported_memory_override();
    if (ram == 0) ram = device::info().ram_bytes;
    return ram ? std::min(kCap, ram / 8 * 3) : kCap;
}

void cap_heaps(VkPhysicalDeviceMemoryProperties& m) {
    for (uint32_t i = 0; i < m.memoryHeapCount; ++i) {
        m.memoryHeaps[i].size = std::min<VkDeviceSize>(m.memoryHeaps[i].size, memory_limit());
    }
}

VKAPI_ATTR void VKAPI_CALL memory_properties(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties* out) {
    if (!out) return;
    vkGetPhysicalDeviceMemoryProperties(g_ctx->physical_device(), out);
    cap_heaps(*out);
}

VKAPI_ATTR void VKAPI_CALL memory_properties2(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties2* out) {
    if (!out) return;
    if (g_drv_mem2) {
        g_drv_mem2(g_ctx->physical_device(), out);
    } else {
        vkGetPhysicalDeviceMemoryProperties(g_ctx->physical_device(), &out->memoryProperties);
    }
    cap_heaps(out->memoryProperties);
    for (auto* n = static_cast<VkBaseOutStructure*>(out->pNext); n; n = n->pNext) {
        if (n->sType != VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT) continue;
        auto* b = reinterpret_cast<VkPhysicalDeviceMemoryBudgetPropertiesEXT*>(n);
        for (uint32_t i = 0; i < out->memoryProperties.memoryHeapCount; ++i) {
            b->heapBudget[i] = out->memoryProperties.memoryHeaps[i].size;
            b->heapUsage[i] = i == 0 ? g_ctx->memory_stats().device_total() : 0;
        }
    }
}

VKAPI_ATTR VkResult VKAPI_CALL no_tools(VkPhysicalDevice, uint32_t* count, void*) {
    if (count) *count = 0;
    return VK_SUCCESS;
}

// --- device ---

constexpr const char* kCoreFeatureNames[] = {
    "robustBufferAccess", "fullDrawIndexUint32", "imageCubeArray", "independentBlend", "geometryShader",
    "tessellationShader", "sampleRateShading", "dualSrcBlend", "logicOp", "multiDrawIndirect",
    "drawIndirectFirstInstance", "depthClamp", "depthBiasClamp", "fillModeNonSolid", "depthBounds", "wideLines",
    "largePoints", "alphaToOne", "multiViewport", "samplerAnisotropy", "textureCompressionETC2",
    "textureCompressionASTC_LDR", "textureCompressionBC", "occlusionQueryPrecise", "pipelineStatisticsQuery",
    "vertexPipelineStoresAndAtomics", "fragmentStoresAndAtomics", "shaderTessellationAndGeometryPointSize",
    "shaderImageGatherExtended", "shaderStorageImageExtendedFormats", "shaderStorageImageMultisample",
    "shaderStorageImageReadWithoutFormat", "shaderStorageImageWriteWithoutFormat",
    "shaderUniformBufferArrayDynamicIndexing", "shaderSampledImageArrayDynamicIndexing",
    "shaderStorageBufferArrayDynamicIndexing", "shaderStorageImageArrayDynamicIndexing", "shaderClipDistance",
    "shaderCullDistance", "shaderFloat64", "shaderInt64", "shaderInt16", "shaderResourceResidency",
    "shaderResourceMinLod", "sparseBinding", "sparseResidencyBuffer", "sparseResidencyImage2D",
    "sparseResidencyImage3D", "sparseResidency2Samples", "sparseResidency4Samples", "sparseResidency8Samples",
    "sparseResidency16Samples", "sparseResidencyAliased", "variableMultisampleRate", "inheritedQueries",
};
static_assert(std::size(kCoreFeatureNames) * sizeof(VkBool32) == sizeof(VkPhysicalDeviceFeatures));

void list_missing_core(const VkPhysicalDeviceFeatures& want, std::string& missing) {
    const VkPhysicalDeviceFeatures& on = g_ctx->game_vulkan_info().core;
    const auto* w = reinterpret_cast<const VkBool32*>(&want);
    const auto* h = reinterpret_cast<const VkBool32*>(&on);
    for (size_t i = 0; i < std::size(kCoreFeatureNames); ++i) {
        if (w[i] && !h[i]) (missing += ' ') += kCoreFeatureNames[i];
    }
}

// The features of one of the Vulkan 1.1 - 1.3 structures, by number: all of them are VkBool32 after the header.
template <typename T>
void list_missing_numbered(const VkBaseInStructure* want, const T& on, size_t fields, const char* what, std::string& missing) {
    const auto* w = reinterpret_cast<const VkBool32*>(reinterpret_cast<const uint8_t*>(want) + sizeof(VkBaseInStructure));
    const auto* h = reinterpret_cast<const VkBool32*>(reinterpret_cast<const uint8_t*>(&on) + sizeof(VkBaseInStructure));
    for (size_t i = 0; i < fields; ++i) {
        if (w[i] && !h[i]) missing += " Vulkan" + std::string(what) + "#" + std::to_string(i + 1);
    }
}

VKAPI_ATTR VkResult VKAPI_CALL create_device(VkPhysicalDevice, const VkDeviceCreateInfo* ci, const VkAllocationCallbacks*,
                                             VkDevice* out) {
    if (!ci || !out) return VK_ERROR_INITIALIZATION_FAILED;
    const auto& on = g_ctx->game_vulkan_info();
    std::string asked, missing, other;
    std::unordered_set<std::string> have;
    for (const auto& e : device_extension_list()) have.insert(e.extensionName);
    for (uint32_t i = 0; i < ci->enabledExtensionCount; ++i) {
        const char* e = ci->ppEnabledExtensionNames[i];
        (asked += ' ') += e;
        if (!have.count(e)) (missing += ' ') += e;
    }
    if (ci->pEnabledFeatures) list_missing_core(*ci->pEnabledFeatures, missing);
    for (auto* n = static_cast<const VkBaseInStructure*>(ci->pNext); n; n = n->pNext) {
        switch (n->sType) {
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2:
                list_missing_core(reinterpret_cast<const VkPhysicalDeviceFeatures2*>(n)->features, missing);
                break;
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES:
                list_missing_numbered(n, on.v11, 12, "1.1", missing);
                break;
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES:
                list_missing_numbered(n, on.v12, 47, "1.2", missing);
                break;
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES:
                list_missing_numbered(n, on.v13, 15, "1.3", missing);
                break;
            default: (other += ' ') += std::to_string(static_cast<int>(n->sType)); break;
        }
    }
    MLR_LOGI(kTag, "vkCreateDevice: extensions:%s | other structures (sType):%s | it gets the runtime's device",
             asked.empty() ? " none" : asked.c_str(), other.empty() ? " none" : other.c_str());
    if (!missing.empty()) {
        MLR_LOGW(kTag, "vkCreateDevice: asked for, but not on in the device:%s", missing.c_str());
    }
    if (!on.core.textureCompressionBC) {
        MLR_LOGW(kTag, "This driver has no BC textures (textureCompressionBC): a Mac always has them, so pictures may be "
                 "missing. Turnip has them on Adreno");
    }
    for (uint32_t i = 0; i < ci->queueCreateInfoCount; ++i) {
        const auto& q = ci->pQueueCreateInfos[i];
        if (q.queueFamilyIndex != g_ctx->graphics_queue_family() || q.queueCount > 1) {
            MLR_LOGW(kTag, "vkCreateDevice: %u queues of family %u asked for, there is one, of family %u", q.queueCount,
                     q.queueFamilyIndex, g_ctx->graphics_queue_family());
        }
    }
    *out = g_ctx->device();
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL device_wait_idle(VkDevice) {
    std::lock_guard lock(g_ctx->queue_mutex());
    const VkResult r = vkDeviceWaitIdle(g_ctx->device());
    check_device(r, "vkDeviceWaitIdle");
    return r;
}

// The device stays: the runtime draws with it too. What the game made and did not destroy stays with it.
VKAPI_ATTR void VKAPI_CALL destroy_device(VkDevice d, const VkAllocationCallbacks*) {
    MLR_LOGI(kTag, "vkDestroyDevice: the runtime keeps the device");
    (void)device_wait_idle(d);
}

VKAPI_ATTR void VKAPI_CALL get_queue(VkDevice, uint32_t, uint32_t, VkQueue* out) {
    if (out) *out = g_ctx->graphics_queue();
}
VKAPI_ATTR void VKAPI_CALL get_queue2(VkDevice, const VkDeviceQueueInfo2*, VkQueue* out) {
    if (out) *out = g_ctx->graphics_queue();
}

// --- queue: one lock with the runtime's own submits and presents ---

VKAPI_ATTR VkResult VKAPI_CALL queue_submit(VkQueue, uint32_t n, const VkSubmitInfo* s, VkFence fence) {
    g_submits.fetch_add(1, std::memory_order_relaxed);
    VkResult r;
    {
        std::lock_guard lock(g_ctx->queue_mutex());
        r = g_drv_submit(g_ctx->graphics_queue(), n, s, fence);
    }
    check_device(r, "vkQueueSubmit");
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL queue_submit2(VkQueue, uint32_t n, const VkSubmitInfo2* s, VkFence fence) {
    g_submits.fetch_add(1, std::memory_order_relaxed);
    VkResult r;
    {
        std::lock_guard lock(g_ctx->queue_mutex());
        r = reinterpret_cast<PFN_vkQueueSubmit2>(g_drv_submit2)(g_ctx->graphics_queue(), n, s, fence);
    }
    check_device(r, "vkQueueSubmit2");
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL queue_wait_idle(VkQueue) {
    std::lock_guard lock(g_ctx->queue_mutex());
    const VkResult r = vkQueueWaitIdle(g_ctx->graphics_queue());
    check_device(r, "vkQueueWaitIdle");
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL queue_bind_sparse(VkQueue, uint32_t, const VkBindSparseInfo*, VkFence) {
    return VK_ERROR_FEATURE_NOT_PRESENT;  // sparseBinding is reported off
}

VKAPI_ATTR VkResult VKAPI_CALL wait_for_fences(VkDevice d, uint32_t n, const VkFence* f, VkBool32 all, uint64_t timeout) {
    const VkResult r = g_drv_wait(d, n, f, all, timeout);
    check_device(r, "vkWaitForFences");
    return r;
}

// --- memory, images, pipelines: the driver's, counted and their failures written down ---

std::mutex g_mem_mtx;
std::unordered_map<uint64_t, uint64_t> g_mem_sizes;  // VkDeviceMemory -> bytes, under g_mem_mtx

VKAPI_ATTR VkResult VKAPI_CALL allocate_memory(VkDevice d, const VkMemoryAllocateInfo* ai, const VkAllocationCallbacks* a,
                                               VkDeviceMemory* out) {
    const VkResult r = g_drv_alloc(d, ai, a, out);
    if (r == VK_SUCCESS) {
        const uint64_t bytes = ai->allocationSize;
        {
            std::lock_guard lock(g_mem_mtx);
            g_mem_sizes[reinterpret_cast<uint64_t>(*out)] = bytes;
        }
        g_mem_bytes.fetch_add(bytes, std::memory_order_relaxed);
        g_mem_count.fetch_add(1, std::memory_order_relaxed);
        g_ctx->count_game_memory(static_cast<int64_t>(bytes));
    } else if (const uint64_t n = g_mem_fail.fetch_add(1, std::memory_order_relaxed) + 1; n <= 5 || (n & (n - 1)) == 0) {
        MLR_LOGW(kTag, "vkAllocateMemory of %llu KiB, type %u: VkResult %d (x%llu; the game holds %llu MiB in %llu pieces)",
                 static_cast<unsigned long long>(ai->allocationSize >> 10), ai->memoryTypeIndex, static_cast<int>(r),
                 static_cast<unsigned long long>(n),
                 static_cast<unsigned long long>(g_mem_bytes.load(std::memory_order_relaxed) >> 20),
                 static_cast<unsigned long long>(g_mem_count.load(std::memory_order_relaxed)));
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL free_memory(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks* a) {
    if (m != VK_NULL_HANDLE) {
        uint64_t bytes = 0;
        {
            std::lock_guard lock(g_mem_mtx);
            if (auto it = g_mem_sizes.find(reinterpret_cast<uint64_t>(m)); it != g_mem_sizes.end()) {
                bytes = it->second;
                g_mem_sizes.erase(it);
            }
        }
        if (bytes) {
            g_mem_bytes.fetch_sub(bytes, std::memory_order_relaxed);
            g_mem_count.fetch_sub(1, std::memory_order_relaxed);
            g_ctx->count_game_memory(-static_cast<int64_t>(bytes));
        }
    }
    g_drv_free(d, m, a);
}

VKAPI_ATTR VkResult VKAPI_CALL create_image(VkDevice d, const VkImageCreateInfo* ci, const VkAllocationCallbacks* a,
                                            VkImage* out) {
    const VkResult r = g_drv_image(d, ci, a, out);
    if (r < 0) {
        static std::atomic<uint32_t> s_n{0};
        if (s_n.fetch_add(1, std::memory_order_relaxed) < 20) {
            MLR_LOGW(kTag, "vkCreateImage: VkResult %d, VkFormat %d, %ux%ux%u, mips %u, layers %u, samples %d, usage 0x%x, "
                     "flags 0x%x", static_cast<int>(r), static_cast<int>(ci->format), ci->extent.width, ci->extent.height,
                     ci->extent.depth, ci->mipLevels, ci->arrayLayers, static_cast<int>(ci->samples), ci->usage, ci->flags);
        }
    }
    return r;
}

// A game may bring a VkPipelineCache or none. Path of Exile has none (MoltenVK and Metal keep the Mac's shaders) and
// compiled the same thousands of pipelines at every start, for minutes on two cores. Such a game gets the runtime's
// cache, which is kept in a file per game and driver, and its pipelines are written down so that the start can build them
// for another driver (pipeline_book.hpp). A cache of the game's own is the game's to keep.
VkPipelineCache cache_for(VkPipelineCache games) { return games != VK_NULL_HANDLE ? games : g_ctx->pipeline_cache(); }

// Faster than any compile: the driver had the pipeline in the cache. Slower than any answer from the cache, also on a slow
// core: it was compiled.
constexpr uint64_t kFromCacheNs = 3'000'000, kCompiledNs = 25'000'000;

void note_kept(const book::Id& id, uint32_t n, uint64_t dt) {
    if (!id || !metal::note_direct_pipeline(id.text())) return;
    // The cache was to have it.
    g_pipe_known.fetch_add(1, std::memory_order_relaxed);
    if (n == 1 && dt > kCompiledNs) g_pipe_again.fetch_add(1, std::memory_order_relaxed);
}

void count_pipelines(const char* kind, VkResult r, uint32_t n, uint64_t dt, std::atomic<uint64_t>& made) {
    if (r >= 0 && dt < kFromCacheNs * n) g_pipe_kept.fetch_add(n, std::memory_order_relaxed);
    metal::note_direct_pipelines(n, static_cast<int64_t>(dt));
    g_pipe_ns.fetch_add(dt, std::memory_order_relaxed);
    uint64_t seen = g_pipe_max_ns.load(std::memory_order_relaxed);
    while (dt > seen && !g_pipe_max_ns.compare_exchange_weak(seen, dt, std::memory_order_relaxed)) {}
    made.fetch_add(n, std::memory_order_relaxed);
    if (r < 0) {
        const uint64_t f = g_pipe_fail.fetch_add(1, std::memory_order_relaxed) + 1;
        if (f <= 20) MLR_LOGW(kTag, "%s: VkResult %d for %u pipelines", kind, static_cast<int>(r), n);
    }
}

template <typename Info>
void note_pipelines(const char* kind, VkResult r, VkPipelineCache games, uint32_t n, const Info* ci, int64_t t0,
                    std::atomic<uint64_t>& made) {
    const uint64_t dt = static_cast<uint64_t>(now_ns() - t0);
    if (r == VK_SUCCESS && games == VK_NULL_HANDLE) {
        for (uint32_t i = 0; i < n; ++i) note_kept(book::made(ci[i]), n, dt);
    }
    darwin::placement::compiled(static_cast<int64_t>(dt));
    count_pipelines(kind, r, n, dt, made);
}

constexpr const char* kGraphicsCall = "vkCreateGraphicsPipelines";

// One pipeline of a game without a cache of its own: from the driver's cache, put off (late_pipelines.hpp), or built here.
VkResult create_one(VkDevice d, const VkGraphicsPipelineCreateInfo& ci, const VkAllocationCallbacks* a, VkPipeline* out) {
    const int64_t t0 = now_ns();
    const uint64_t frame = late::frames();
    const late::Made how = a ? late::Made::kNo : late::create(ci, out);
    if (how == late::Made::kLate) return VK_SUCCESS;
    VkResult r = VK_SUCCESS;
    if (how == late::Made::kNo) {
        // The one it is derived from may be in the same call, or not there yet. Leaning on it only saves time.
        VkGraphicsPipelineCreateInfo alone = ci;
        alone.flags &= ~VkPipelineCreateFlags{VK_PIPELINE_CREATE_DERIVATIVE_BIT};
        alone.basePipelineHandle = VK_NULL_HANDLE;
        alone.basePipelineIndex = -1;
        r = g_drv_gfx(d, cache_for(VK_NULL_HANDLE), 1, &alone, a, out);
        if (r == VK_SUCCESS) late::made_by_call(ci, *out, frame);
    }
    note_pipelines(kGraphicsCall, r, VK_NULL_HANDLE, 1, &ci, t0, g_gfx_pipes);
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL create_graphics(VkDevice d, VkPipelineCache c, uint32_t n,
                                               const VkGraphicsPipelineCreateInfo* ci, const VkAllocationCallbacks* a,
                                               VkPipeline* out) {
    if (c == VK_NULL_HANDLE && late::on()) {
        VkResult all = VK_SUCCESS;
        for (uint32_t i = 0; i < n; ++i) {
            const VkResult r = create_one(d, ci[i], a, &out[i]);
            if (all == VK_SUCCESS || (all > 0 && r < 0)) all = r;
        }
        return all;
    }
    const int64_t t0 = now_ns();
    const VkResult r = g_drv_gfx(d, cache_for(c), n, ci, a, out);
    note_pipelines(kGraphicsCall, r, c, n, ci, t0, g_gfx_pipes);
    return r;
}

// On the thread that built it: one of the runtime's, or one of the game's that could not do without it.
void late_built(const book::Id& id, VkResult r, int64_t ns) {
    const auto dt = static_cast<uint64_t>(ns);
    if (r == VK_SUCCESS) note_kept(id, 1, dt);
    count_pipelines(kGraphicsCall, r, 1, dt, g_gfx_pipes);
}

// The threads that build them. None of them is waited for by a frame: below the game's own threads, and what nothing has
// drawn with yet further below. Those beyond the usual number only work while the game shows nothing.
uint32_t g_late_usual = 2;
void late_thread(uint32_t index, int urgency) {
    char name[16];
    std::snprintf(name, sizeof(name), "mlr-late-%u", index);
    pthread_setname_np(pthread_self(), name);
    static constexpr int kNice[] = {10, 4, 0};
    using darwin::placement::CompileCores;
    darwin::apply_compile_thread_policy(index >= g_late_usual ? CompileCores::kFast : CompileCores::kMiddle, name,
                                        kNice[std::clamp(urgency, 0, 2)]);
}

void start_late_pipelines() {
    late::Hooks h;
    h.next = [](const char* n) -> PFN_vkVoidFunction {
        if (PFN_vkVoidFunction f = fold::function(n)) return f;
        return vkGetDeviceProcAddr(g_ctx->device(), n);
    };
    h.log = [](bool warning, const char* text) {
        if (warning) MLR_LOGW(kTag, "%s", text);
        else MLR_LOGI(kTag, "%s", text);
    };
    h.create = g_drv_gfx;
    h.cache = g_ctx->pipeline_cache();
    h.cache_only = g_ctx->supports_cache_control();
    h.goes_on = g_goes_on;
    // As for the pipelines of Metal games (metal_runtime_pso_compile_pool.inl).
    const unsigned hc = static_cast<unsigned>(device::usable_cpu_count());
    h.usual = g_late_usual = std::clamp<unsigned>(hc > 2 ? hc - 2 : 1, 2u, 4u);
    h.most = std::max(h.usual, std::min(hc > 1 ? hc - 1 : 1u, 6u));
    h.allowed = &metal::render_pipelines_no_wait;
    h.cached = [](const book::Id& id) { return metal::direct_pipeline_noted(id.text()); };
    h.heat = &metal::compile_gov::look;
    h.thread = &late_thread;
    h.built = &late_built;
    if (!late::start(g_ctx->device(), h)) {
        MLR_LOGW(kTag, "The driver lacks a function for pipelines that are built after the game's call: each is built during it");
        return;
    }
    MLR_LOGI(kTag, "Pipelines of the scene: %s, by %u threads, %u while nothing is shown; %s", g_goes_on
             ? "put off from the start (the game's profile: it leaves out what is not there yet)"
             : "put off once the game is seen to go on without them", h.usual, h.most,
             h.cache_only ? "what the driver's cache has is taken at once" : "the driver cannot be asked for its cache alone");
}

VKAPI_ATTR VkResult VKAPI_CALL create_compute(VkDevice d, VkPipelineCache c, uint32_t n,
                                              const VkComputePipelineCreateInfo* ci, const VkAllocationCallbacks* a,
                                              VkPipeline* out) {
    const int64_t t0 = now_ns();
    const VkResult r = g_drv_cs(d, cache_for(c), n, ci, a, out);
    note_pipelines("vkCreateComputePipelines", r, c, n, ci, t0, g_cs_pipes);
    return r;
}

// --- developers' tools, and what nothing here can answer ---

VKAPI_ATTR VkResult VKAPI_CALL debug_create(VkInstance, const void*, const VkAllocationCallbacks*, uint64_t* out) {
    if (out) *out = 1;  // a handle to give back to the matching vkDestroy
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL debug_nothing() { return VK_SUCCESS; }

// In place of a function the driver does not have (encode_named_stub).
extern "C" VkResult mlr_mvk_missing(const char* name) {
    static std::mutex mtx;
    static std::unordered_set<const char*> said;
    std::lock_guard lock(mtx);
    if (said.insert(name).second) {
        MLR_LOGW(kTag, "%s was called: this driver does not have it, VK_ERROR_EXTENSION_NOT_PRESENT returned",
                 name ? name : "a function");
    }
    return VK_ERROR_EXTENSION_NOT_PRESENT;
}

PFN_vkVoidFunction lookup(const std::string& name);

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL asked_by_name(const char* name) {
    if (!name) return nullptr;
    PFN_vkVoidFunction f = lookup(name);
    if (!f) {
        static std::mutex mtx;
        static std::unordered_set<std::string> said;
        std::lock_guard lock(mtx);
        if (said.size() < 60 && said.insert(name).second) {
            MLR_LOGI(kTag, "The game asked for %s by name: not there", name);
        }
    }
    return f;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL instance_proc(VkInstance, const char* name) { return asked_by_name(name); }
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL device_proc(VkDevice, const char* name) { return asked_by_name(name); }

// --- which function a name leads to ---

#define MLR_MVK_FN(name, fn) {name, reinterpret_cast<PFN_vkVoidFunction>(&fn)}

PFN_vkVoidFunction ours(std::string_view name) {
    static const std::unordered_map<std::string_view, PFN_vkVoidFunction> table = {
        MLR_MVK_FN("vkEnumerateInstanceVersion", instance_version),
        MLR_MVK_FN("vkEnumerateInstanceExtensionProperties", instance_extensions),
        MLR_MVK_FN("vkEnumerateInstanceLayerProperties", no_layers),
        MLR_MVK_FN("vkEnumerateDeviceLayerProperties", no_device_layers),
        MLR_MVK_FN("vkCreateInstance", create_instance),
        MLR_MVK_FN("vkDestroyInstance", destroy_instance),
        MLR_MVK_FN("vkEnumeratePhysicalDevices", physical_devices),
        MLR_MVK_FN("vkEnumeratePhysicalDeviceGroups", physical_device_groups),
        MLR_MVK_FN("vkGetPhysicalDeviceProperties", device_properties),
        MLR_MVK_FN("vkGetPhysicalDeviceProperties2", device_properties2),
        MLR_MVK_FN("vkGetPhysicalDeviceFeatures", device_features),
        MLR_MVK_FN("vkGetPhysicalDeviceFeatures2", device_features2),
        MLR_MVK_FN("vkEnumerateDeviceExtensionProperties", device_extensions),
        MLR_MVK_FN("vkGetPhysicalDeviceQueueFamilyProperties", queue_families),
        MLR_MVK_FN("vkGetPhysicalDeviceQueueFamilyProperties2", queue_families2),
        MLR_MVK_FN("vkGetPhysicalDeviceMemoryProperties", memory_properties),
        MLR_MVK_FN("vkGetPhysicalDeviceMemoryProperties2", memory_properties2),
        MLR_MVK_FN("vkGetPhysicalDeviceToolProperties", no_tools),
        MLR_MVK_FN("vkCreateDevice", create_device),
        MLR_MVK_FN("vkDestroyDevice", destroy_device),
        MLR_MVK_FN("vkDeviceWaitIdle", device_wait_idle),
        MLR_MVK_FN("vkGetDeviceQueue", get_queue),
        MLR_MVK_FN("vkGetDeviceQueue2", get_queue2),
        MLR_MVK_FN("vkQueueSubmit", queue_submit),
        MLR_MVK_FN("vkQueueWaitIdle", queue_wait_idle),
        MLR_MVK_FN("vkQueueBindSparse", queue_bind_sparse),
        MLR_MVK_FN("vkWaitForFences", wait_for_fences),
        MLR_MVK_FN("vkAllocateMemory", allocate_memory),
        MLR_MVK_FN("vkFreeMemory", free_memory),
        MLR_MVK_FN("vkCreateImage", create_image),
        MLR_MVK_FN("vkCreateGraphicsPipelines", create_graphics),
        MLR_MVK_FN("vkCreateComputePipelines", create_compute),
        MLR_MVK_FN("vkGetInstanceProcAddr", instance_proc),
        MLR_MVK_FN("vkGetDeviceProcAddr", device_proc),
        MLR_MVK_FN("vk_icdGetInstanceProcAddr", instance_proc),
        MLR_MVK_FN("vk_icdGetPhysicalDeviceProcAddr", instance_proc),
    };
    if (auto it = table.find(name); it != table.end()) return it->second;
    // A driver without vkQueueSubmit2 must not seem to have it.
    if (name == "vkQueueSubmit2") return g_drv_submit2 ? reinterpret_cast<PFN_vkVoidFunction>(&queue_submit2) : nullptr;
    if (PFN_vkVoidFunction f = late::function(name)) return f;
    if (PFN_vkVoidFunction f = book::function(name)) return f;
    if (PFN_vkVoidFunction f = fold::function(name)) return f;
    return metal::vk_direct_function(name);
}

// Null when there is no such function here.
PFN_vkVoidFunction lookup(const std::string& name) {
    if (PFN_vkVoidFunction f = ours(name)) return f;
    const std::string core(core_name(name));
    if (core != name) {
        if (PFN_vkVoidFunction f = ours(core)) return f;
    }
    if (debug_name(name)) {
        return name.starts_with("vkCreate") ? reinterpret_cast<PFN_vkVoidFunction>(&debug_create)
                                            : reinterpret_cast<PFN_vkVoidFunction>(&debug_nothing);
    }
    if (moltenvk_private(name) || !name.starts_with("vk") || name.starts_with("vk_")) return nullptr;
    // Windows of their own, which the runtime's swapchain does not know, and a swapchain function not answered above
    // would be given a handle that is not the driver's.
    if (name.find("Swapchain") != std::string::npos || name.find("Surface") != std::string::npos ||
        name.find("Present") != std::string::npos) {
        return nullptr;
    }
    if (PFN_vkVoidFunction f = from_driver(name)) return f;
    return core != name ? from_driver(core) : nullptr;
}

bool exports_vulkan(const loader::ParsedImage& p) {
    uint64_t off = 0;
    bool weak = false;
    return p.find_export("_vkCreateInstance", off, weak) && p.find_export("_vkGetInstanceProcAddr", off, weak);
}

}  // namespace

std::string find_in_bundle(const std::string& exe_path, const std::string& bundle_dir) {
    namespace fs = std::filesystem;
    auto has = [](const std::string& path) {
        loader::ParsedImage p;
        std::string err;
        return loader::parse_macho_file(path, p, err) && exports_vulkan(p);
    };
    if (!exe_path.empty() && has(exe_path)) return exe_path;
    if (bundle_dir.empty()) return {};
    std::error_code ec;
    uint32_t looked = 0, entries = 0;
    for (const char* sub : {"/Contents/MacOS", "/Contents/Frameworks"}) {
        const bool programs = std::strcmp(sub, "/Contents/MacOS") == 0;
        fs::recursive_directory_iterator it(bundle_dir + sub, fs::directory_options::skip_permission_denied, ec), end;
        for (; !ec && it != end; it.increment(ec)) {
            // A game may keep all of its data next to the executable: only where a library can be, and not for long.
            if (it.depth() >= (programs ? 1 : 3)) it.disable_recursion_pending();
            if (++entries > 4000) break;
            std::error_code fe;
            if (!it->is_regular_file(fe) || fe) continue;
            const std::string file = it->path().filename().string();
            const bool by_name = file.find("MoltenVK") != std::string::npos || file.starts_with("libvulkan");
            // Another program next to the executable (a launcher that starts the game): programs have no extension.
            const bool program = programs && it.depth() == 0 && it->path().extension().empty();
            if (!by_name && !(program && ++looked <= 32)) continue;
            const std::string path = it->path().string();
            if (path != exe_path && has(path)) return path;
        }
        ec.clear();
    }
    return {};
}

void start(vk::VkContext* ctx, bool goes_on_without_pipelines) {
    if (!ctx || ctx->device() == VK_NULL_HANDLE) return;
    g_ctx = ctx;
    g_goes_on = goes_on_without_pipelines;
    const VkDevice d = ctx->device();
    auto dev = [d](const char* n) { return vkGetDeviceProcAddr(d, n); };
    g_drv_submit = reinterpret_cast<PFN_vkQueueSubmit>(dev("vkQueueSubmit"));
    g_drv_submit2 = dev("vkQueueSubmit2");
    if (!g_drv_submit2) g_drv_submit2 = dev("vkQueueSubmit2KHR");
    g_drv_gfx = reinterpret_cast<PFN_vkCreateGraphicsPipelines>(dev("vkCreateGraphicsPipelines"));
    g_drv_cs = reinterpret_cast<PFN_vkCreateComputePipelines>(dev("vkCreateComputePipelines"));
    g_drv_image = reinterpret_cast<PFN_vkCreateImage>(dev("vkCreateImage"));
    g_drv_alloc = reinterpret_cast<PFN_vkAllocateMemory>(dev("vkAllocateMemory"));
    g_drv_free = reinterpret_cast<PFN_vkFreeMemory>(dev("vkFreeMemory"));
    g_drv_wait = reinterpret_cast<PFN_vkWaitForFences>(dev("vkWaitForFences"));
    g_drv_mem2 = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties2>(
        vkGetInstanceProcAddr(ctx->instance(), "vkGetPhysicalDeviceMemoryProperties2"));
    if (!g_drv_submit || !g_drv_gfx || !g_drv_cs || !g_drv_image || !g_drv_alloc || !g_drv_free || !g_drv_wait) {
        MLR_LOGE(kTag, "The driver does not give its basic functions by name: the game stays on its own MoltenVK");
        g_ctx = nullptr;
        return;
    }
    // Pipelines go through the folding of descriptor sets, which knows the game's layouts.
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(ctx->physical_device(), &props);
    const uint32_t sets = props.limits.maxBoundDescriptorSets;
    const bool folds = fold::start(
        d, sets, [](const char* n) { return vkGetDeviceProcAddr(g_ctx->device(), n); },
        [](bool warning, const char* text) {
            if (warning) MLR_LOGW(kTag, "%s", text);
            else MLR_LOGI(kTag, "%s", text);
        });
    if (folds) {
        g_drv_gfx = reinterpret_cast<PFN_vkCreateGraphicsPipelines>(fold::function("vkCreateGraphicsPipelines"));
        g_drv_cs = reinterpret_cast<PFN_vkCreateComputePipelines>(fold::function("vkCreateComputePipelines"));
    }
    MLR_LOGI(kTag, "The driver has %u descriptor sets in a pipeline layout%s", sets,
             folds ? "; layouts with more are folded into that many" : "");
}

bool open_book(const std::string& path) {
    if (!g_ctx) return false;
    // Android's libz.so, a public NDK library.
    static const auto* const s_compress = [] {
        struct Zlib {
            int (*compress2)(uint8_t*, unsigned long*, const uint8_t*, unsigned long, int) = nullptr;
            int (*uncompress)(uint8_t*, unsigned long*, const uint8_t*, unsigned long) = nullptr;
        };
        auto* z = new Zlib;
        if (void* lib = dlopen("libz.so", RTLD_NOW)) {
            z->compress2 = reinterpret_cast<decltype(z->compress2)>(dlsym(lib, "compress2"));
            z->uncompress = reinterpret_cast<decltype(z->uncompress)>(dlsym(lib, "uncompress"));
        }
        return z;
    }();
    book::Packing packing;
    if (s_compress->compress2 && s_compress->uncompress) {
        packing.pack = [](const void* from, size_t size, void* to, size_t room) -> size_t {
            unsigned long n = room;
            return s_compress->compress2(static_cast<uint8_t*>(to), &n, static_cast<const uint8_t*>(from), size, 1) == 0 ? n : 0;
        };
        packing.unpack = [](const void* from, size_t size, void* to, size_t result) {
            unsigned long n = result;
            return s_compress->uncompress(static_cast<uint8_t*>(to), &n, static_cast<const uint8_t*>(from), size) == 0 && n == result;
        };
    }
    const bool ok = book::open(
        g_ctx->device(), path,
        [](const char* n) -> PFN_vkVoidFunction {
            if (PFN_vkVoidFunction f = fold::function(n)) return f;
            return vkGetDeviceProcAddr(g_ctx->device(), n);
        },
        [](bool warning, const char* text) {
            if (warning) MLR_LOGW(kTag, "%s", text);
            else MLR_LOGI(kTag, "%s", text);
        },
        packing);
    if (ok) MLR_LOGI(kTag, "Pipelines of the game's earlier runs: %s (%s%s)", path.c_str(), book::summary().c_str(),
                     packing.pack ? "" : "; no libz, not packed");
    else MLR_LOGW(kTag, "%s cannot be used (errno %d): the game's pipelines are not written down", path.c_str(), errno);
    if (ok) start_late_pipelines();
    return ok;
}

std::shared_ptr<book::Rebuild> rebuild_from_book(const std::vector<book::Id>& pipelines) {
    return std::make_shared<book::Rebuild>(pipelines, g_drv_gfx, g_drv_cs, g_ctx->pipeline_cache());
}

size_t patch_image(loader::LoadedImage& img) {
    if (!exports_vulkan(img.parsed)) return 0;
    std::vector<std::pair<std::string, uint64_t>> exports;
    img.parsed.for_each_trie_export([&](const std::string& name, uint64_t off, bool) {
        if (name.starts_with("_vk") && img.base + off < img.span_start + img.span_size) exports.emplace_back(name, off);
    });
    const char* path = img.parsed.path.c_str();
    if (!g_ctx) {
        MLR_LOGI(kTag, "%s has its own Vulkan (MoltenVK, %zu functions): it draws through Metal", path, exports.size());
        return 0;
    }

    const std::vector<Entry> plan = plan_entries(exports, loader::function_starts(img));
    struct Write {
        uint64_t off;
        size_t words;
        uint32_t code[8];
    };
    std::vector<Write> writes;
    size_t to_us = 0, to_driver = 0, left = 0, absent = 0, small = 0;
    std::string absent_names;
    static std::vector<std::unique_ptr<std::string>> s_names;  // named by the stubs, for the rest of the run
    for (const Entry& e : plan) {
        if (std::any_of(e.names.begin(), e.names.end(), [](const std::string& n) { return left_to_moltenvk(n); })) {
            ++left;
            continue;
        }
        if (e.room < kJumpBytes) {
            ++small;
            continue;
        }
        PFN_vkVoidFunction target = nullptr;
        for (const std::string& n : e.names) {
            if ((target = lookup(n))) {
                ++(target == ours(n) || target == ours(core_name(n)) ? to_us : to_driver);
                break;
            }
        }
        Write w{e.off, kJumpBytes / 4, {}};
        if (target) {
            encode_jump(w.code, reinterpret_cast<uint64_t>(target));
        } else {
            ++absent;
            if (absent_names.size() < 1500) (absent_names += ' ') += e.names.front();
            if (e.room >= kNamedStubBytes) {
                s_names.push_back(std::make_unique<std::string>(e.names.front()));
                w.words = kNamedStubBytes / 4;
                encode_named_stub(w.code, reinterpret_cast<uint64_t>(s_names.back()->c_str()),
                                  reinterpret_cast<uint64_t>(&mlr_mvk_missing));
            } else {
                encode_jump(w.code, reinterpret_cast<uint64_t>(&debug_nothing));
            }
        }
        writes.push_back(w);
    }
    if (writes.empty()) {
        MLR_LOGW(kTag, "%s has its own Vulkan, but no entry point could be changed (no list of functions in the file?): "
                 "it draws through Metal", path);
        return 0;
    }

    // Writable, changed, executable again: never both at once, and nothing is written unless every page opened.
    const uintptr_t page = static_cast<uintptr_t>(sysconf(_SC_PAGESIZE));
    std::vector<uintptr_t> pages;
    for (const Write& w : writes) {
        for (uintptr_t p = (img.base + w.off) & ~(page - 1); p < img.base + w.off + w.words * 4; p += page) pages.push_back(p);
    }
    std::sort(pages.begin(), pages.end());
    pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
    size_t opened = 0;
    for (; opened < pages.size(); ++opened) {
        if (mprotect(reinterpret_cast<void*>(pages[opened]), page, PROT_READ | PROT_WRITE) != 0) {
            MLR_LOGE(kTag, "mprotect(0x%llx, RW) failed (errno %d): the game stays on its own MoltenVK",
                     static_cast<unsigned long long>(pages[opened]), errno);
            break;
        }
    }
    const bool writable = opened == pages.size();
    if (writable) {
        for (const Write& w : writes) {
            auto* at = reinterpret_cast<char*>(img.base + w.off);
            std::memcpy(at, w.code, w.words * 4);
            __builtin___clear_cache(at, at + w.words * 4);
        }
    }
    for (size_t i = 0; i < opened; ++i) {
        if (mprotect(reinterpret_cast<void*>(pages[i]), page, PROT_READ | PROT_EXEC) != 0) {
            MLR_LOGE(kTag, "mprotect(0x%llx, RX) failed (errno %d): the game will crash in its Vulkan code",
                     static_cast<unsigned long long>(pages[i]), errno);
        }
    }
    if (!writable) return 0;
    MLR_LOGI(kTag, "VULKAN DIRECT: %s draws with Vulkan through MoltenVK; its %zu Vulkan functions now go straight to the "
             "phone's driver (%zu driver, %zu runtime, %zu not available, %zu left as they are, %zu too short), without "
             "Metal in between", path, plan.size(), to_driver, to_us, absent, left, small);
    if (!absent_names.empty()) MLR_LOGI(kTag, "Not available:%s", absent_names.c_str());
    return writes.size();
}

void note_present(uint32_t width, uint32_t height) {
    const uint64_t frames = g_presents.fetch_add(1, std::memory_order_relaxed) + 1;
    late::note_frame(width, height);
    static std::atomic<int64_t> s_next{0};
    static std::atomic<uint64_t> s_frames{0}, s_submits{0};
    const int64_t now = now_ns();
    int64_t next = s_next.load(std::memory_order_relaxed);
    if (now < next || !s_next.compare_exchange_strong(next, now + 10'000'000'000LL)) return;
    const uint64_t submits = g_submits.load(std::memory_order_relaxed);
    const uint64_t df = frames - s_frames.exchange(frames), ds = submits - s_submits.exchange(submits);
    if (next == 0) {
        MLR_LOGI(kTag, "Vulkan direct: first frame of the game presented (after %llu submits)",
                 static_cast<unsigned long long>(submits));
        return;
    }
    MLR_LOGI(kTag, "Vulkan direct, last 10 s: %llu frames, %.1f submits per frame | so far: %llu graphics and %llu compute "
             "pipelines in %.1f s (longest call %.0f ms, %llu from the cache, %llu failed), game's GPU memory %llu MiB in %llu pieces of %llu MiB "
             "offered (%llu refused)",
             static_cast<unsigned long long>(df), df ? static_cast<double>(ds) / static_cast<double>(df) : 0.0,
             static_cast<unsigned long long>(g_gfx_pipes.load()), static_cast<unsigned long long>(g_cs_pipes.load()),
             static_cast<double>(g_pipe_ns.load()) / 1e9, static_cast<double>(g_pipe_max_ns.load()) / 1e6,
             static_cast<unsigned long long>(g_pipe_kept.load()), static_cast<unsigned long long>(g_pipe_fail.load()),
             static_cast<unsigned long long>(g_mem_bytes.load() >> 20),
             static_cast<unsigned long long>(g_mem_count.load()), static_cast<unsigned long long>(memory_limit() >> 20),
             static_cast<unsigned long long>(g_mem_fail.load()));
    if (const std::string kept = book::summary(); !kept.empty()) {
        MLR_LOGI(kTag, "Vulkan direct, pipelines %s | the driver's cache was to have %llu of those asked for, %llu of them were "
                 "compiled again", kept.c_str(), static_cast<unsigned long long>(g_pipe_known.load()),
                 static_cast<unsigned long long>(g_pipe_again.load()));
    }
    if (const std::string put_off = late::summary(); !put_off.empty()) MLR_LOGI(kTag, "Vulkan direct, %s", put_off.c_str());
    if (const std::string scene = late::scene_summary(); !scene.empty()) MLR_LOGI(kTag, "Vulkan direct, %s", scene.c_str());
    if (const std::string folded = fold::summary(); !folded.empty()) MLR_LOGI(kTag, "Vulkan direct, %s", folded.c_str());
}

}  // namespace machlator::gfx::mvk
