#include "vk_context.hpp"

#ifdef __ANDROID__
#include <android/native_window.h>
#include <dlfcn.h>
#include <unistd.h>

#include "vk_driver_loader.hpp"
#else
#include "../../core/host_window.hpp"
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iterator>
#include <mutex>
#include <unordered_map>
#include <string>
#include <string_view>
#include <unordered_set>

#include "../../core/device_info.hpp"
#include "../../core/logger.hpp"
#include "../../core/thread_annotations.hpp"
#include "gpu_allocator.hpp"
#include "gpu_turbo.hpp"
#include "mali_counters.hpp"

namespace machlator::gfx::vk {
namespace {
constexpr const char* kTag = "MLR_VK";

#ifndef __ANDROID__
bool create_xcb_surface(VkInstance instance, ANativeWindow* window, VkSurfaceKHR* out) {
    VkXcbSurfaceCreateInfoKHR sci{VK_STRUCTURE_TYPE_XCB_SURFACE_CREATE_INFO_KHR};
    sci.connection = static_cast<xcb_connection_t*>(window->xcb_connection);
    sci.window = window->xcb_window;
    if (!vkCreateXcbSurfaceKHR || vkCreateXcbSurfaceKHR(instance, &sci, nullptr, out) != VK_SUCCESS) {
        MLR_LOGE(kTag, "vkCreateXcbSurfaceKHR failed (window 0x%x)", window->xcb_window);
        *out = VK_NULL_HANDLE;
        return false;
    }
    return true;
}
#endif

// GpuAllocator's reserve thread: its vkAllocateMemory / vkFreeMemory are background work (VkContext::note_alloc_call).
thread_local bool t_background_alloc = false;

// Bytes a sub-allocated resource holds in its block (GpuAllocator rounds every range up to its granule).
VkDeviceSize pooled_bytes(VkDeviceSize req_size) {
    return (std::max<VkDeviceSize>(1, req_size) + GpuAllocator::kGranule - 1) & ~(GpuAllocator::kGranule - 1);
}

// Names of the results the swapchain and memory paths log (the number is logged next to it).
const char* result_name(VkResult r) {
    switch (r) {
        case VK_SUCCESS: return "VK_SUCCESS";
        case VK_NOT_READY: return "VK_NOT_READY";
        case VK_TIMEOUT: return "VK_TIMEOUT";
        case VK_SUBOPTIMAL_KHR: return "VK_SUBOPTIMAL_KHR";
        case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
        case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
        case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
        case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
        case VK_ERROR_MEMORY_MAP_FAILED: return "VK_ERROR_MEMORY_MAP_FAILED";
        case VK_ERROR_SURFACE_LOST_KHR: return "VK_ERROR_SURFACE_LOST_KHR";
        case VK_ERROR_NATIVE_WINDOW_IN_USE_KHR: return "VK_ERROR_NATIVE_WINDOW_IN_USE_KHR";
        case VK_ERROR_OUT_OF_DATE_KHR: return "VK_ERROR_OUT_OF_DATE_KHR";
        default: return "other";
    }
}
}  // namespace

VkContext::VkContext() = default;

VkContext::~VkContext() {
    shutdown();
}

bool VkContext::create_instance(const std::vector<const char*>& requested_exts, const VkDriverConfig* driver) {
    // The requested extensions plus, when the loader in use offers it (each try_create checks its own loader),
    // VK_EXT_swapchain_colorspace: without it a surface lists only SRGB_NONLINEAR, so HDR output cannot even be seen.
    std::vector<const char*> inst_exts = requested_exts;
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "Machlator";
    app.apiVersion = VK_API_VERSION_1_3;

    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = static_cast<uint32_t>(inst_exts.size());
    ici.ppEnabledExtensionNames = inst_exts.empty() ? nullptr : inst_exts.data();

    // DIAGNOSTIC (marker machlator_vk_validation -> MACHLATOR_VK_VALIDATION, 2026-12-05, Adreno 830 DEVICE_LOST hunt): the
    // Khronos validation layer, bundled only in debug APKs (tools/build_apk.py --validation-layer), with
    // synchronization validation: hazards between passes, copies and dispatches that lack a barrier. "sync" turns the
    // other checks off (they would flood the log about the bindless design and cost more time); "core" keeps them.
    // Accesses through buffer device addresses (argument buffers) are invisible to it.
    const char* val_mode = std::getenv("MACHLATOR_VK_VALIDATION");
    const char* kValLayer = "VK_LAYER_KHRONOS_validation";
    std::vector<const char*> exts_val;
    VkValidationFeatureEnableEXT val_enable[] = {VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT};
    VkValidationFeatureDisableEXT val_disable[] = {
        VK_VALIDATION_FEATURE_DISABLE_CORE_CHECKS_EXT, VK_VALIDATION_FEATURE_DISABLE_SHADERS_EXT,
        VK_VALIDATION_FEATURE_DISABLE_THREAD_SAFETY_EXT, VK_VALIDATION_FEATURE_DISABLE_API_PARAMETERS_EXT,
        VK_VALIDATION_FEATURE_DISABLE_OBJECT_LIFETIMES_EXT};
    VkValidationFeaturesEXT val_features{VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT};
    val_features.enabledValidationFeatureCount = 1;
    val_features.pEnabledValidationFeatures = val_enable;
    const bool val_core = val_mode && std::strcmp(val_mode, "core") == 0;
    val_features.disabledValidationFeatureCount = val_core ? 0u : static_cast<uint32_t>(std::size(val_disable));
    val_features.pDisabledValidationFeatures = val_disable;
    auto setup_validation = [&](const char* label) {
        ici.enabledLayerCount = 0;
        ici.ppEnabledLayerNames = nullptr;
        ici.pNext = nullptr;
        ici.enabledExtensionCount = static_cast<uint32_t>(inst_exts.size());
        ici.ppEnabledExtensionNames = inst_exts.empty() ? nullptr : inst_exts.data();
        validation_ = false;
        if (!val_mode || !vkGetInstanceProcAddr) return;
        auto enum_layers = reinterpret_cast<PFN_vkEnumerateInstanceLayerProperties>(
            vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceLayerProperties"));
        auto enum_exts = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
            vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties"));
        uint32_t n = 0;
        std::vector<VkLayerProperties> layers;
        if (enum_layers && enum_layers(&n, nullptr) == VK_SUCCESS && n) {
            layers.resize(n);
            enum_layers(&n, layers.data());
            layers.resize(n);
        }
        std::string names;
        bool found = false;
        for (const auto& l : layers) {
            names += names.empty() ? "" : ", ";
            names += l.layerName;
            found = found || std::strcmp(l.layerName, kValLayer) == 0;
        }
        if (!found) {
            MLR_LOGE(kTag, "Validation requested (%s) but %s is not available on the %s loader (layers: %s): this APK "
                     "has no layer inside (build with --validation-layer)", val_mode, kValLayer, label,
                     names.empty() ? "none" : names.c_str());
            return;
        }
        bool debug_utils = false;
        if (enum_exts && enum_exts(kValLayer, &n, nullptr) == VK_SUCCESS && n) {
            std::vector<VkExtensionProperties> le(n);
            enum_exts(kValLayer, &n, le.data());
            for (uint32_t i = 0; i < n; ++i) {
                debug_utils = debug_utils || std::strcmp(le[i].extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME) == 0;
            }
        }
        exts_val = inst_exts;
        if (debug_utils) exts_val.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        exts_val.push_back(VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME);
        ici.enabledExtensionCount = static_cast<uint32_t>(exts_val.size());
        ici.ppEnabledExtensionNames = exts_val.data();
        ici.enabledLayerCount = 1;
        ici.ppEnabledLayerNames = &kValLayer;
        ici.pNext = &val_features;
        validation_ = debug_utils;
        MLR_LOGW(kTag, "Validation layer %s ON (%s checks, %s loader): messages are logged as MLR_VKVAL%s", kValLayer,
                 val_core ? "core + synchronization" : "synchronization only", label,
                 debug_utils ? "" : " - NOT: the layer has no VK_EXT_debug_utils, it reports to logcat only");
    };

    auto try_create = [&](const char* label) -> bool {
        inst_exts = requested_exts;
        has_swapchain_colorspace_ = false;
        if (!requested_exts.empty() && vkGetInstanceProcAddr) {  // only with a window (surface extensions requested)
            auto enum_inst_exts = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
                vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties"));
            uint32_t n = 0;
            std::vector<VkExtensionProperties> avail;
            if (enum_inst_exts && enum_inst_exts(nullptr, &n, nullptr) == VK_SUCCESS && n) {
                avail.resize(n);
                if (enum_inst_exts(nullptr, &n, avail.data()) != VK_SUCCESS) n = 0;
                avail.resize(n);
            }
            std::string names;
            for (const auto& e : avail) {
                names += names.empty() ? "" : " ";
                names += e.extensionName;
                if (std::strcmp(e.extensionName, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME) == 0) {
                    has_swapchain_colorspace_ = true;
                }
            }
            if (has_swapchain_colorspace_) inst_exts.push_back(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
            MLR_LOGI(kTag, "Instance extensions (%s loader, %zu): %s; VK_EXT_swapchain_colorspace %s", label,
                     avail.size(), names.empty() ? "none" : names.c_str(),
                     has_swapchain_colorspace_ ? "enabled" : "not offered");
        }
        setup_validation(label);
        app.apiVersion = VK_API_VERSION_1_3;
        VkResult r = vkCreateInstance(&ici, nullptr, &instance_);
        if (r != VK_SUCCESS && ici.enabledLayerCount) {
            MLR_LOGE(kTag, "vkCreateInstance with the validation layer failed: %d; retrying without it", r);
            setup_validation(label);  // resets the layer fields first
            ici.enabledLayerCount = 0;
            ici.ppEnabledLayerNames = nullptr;
            ici.pNext = nullptr;
            ici.enabledExtensionCount = static_cast<uint32_t>(inst_exts.size());
            ici.ppEnabledExtensionNames = inst_exts.empty() ? nullptr : inst_exts.data();
            validation_ = false;
            r = vkCreateInstance(&ici, nullptr, &instance_);
        }
        if (r != VK_SUCCESS) {
            MLR_LOGW(kTag, "vkCreateInstance(api 1.3) on %s driver failed: %d, retrying api 1.1", label, r);
            app.apiVersion = VK_API_VERSION_1_1;
            r = vkCreateInstance(&ici, nullptr, &instance_);
        }
        if (r != VK_SUCCESS) {
            MLR_LOGE(kTag, "vkCreateInstance on %s driver failed: %d", label, r);
            instance_ = VK_NULL_HANDLE;
            return false;
        }
        return true;
    };

#ifdef __ANDROID__
    if (driver && !driver->driver_lib.empty()) {
        const std::string label = "custom:" + driver->driver_lib;
        void* loader = open_custom_vulkan_loader(*driver);
        if (!loader) {
            MLR_LOGE(kTag, "Custom driver %s/%s not loaded, falling back to the system driver",
                     driver->driver_dir.c_str(), driver->driver_lib.c_str());
        } else if (!load_vulkan_global_functions(loader, label.c_str())) {
            MLR_LOGE(kTag, "Custom loader copy has no usable entry points, falling back to the system driver");
        } else if (try_create(label.c_str())) {
            const std::string status = custom_driver_status();
            MLR_LOGI(kTag, "Custom driver hook status: %s", status.c_str());
            if (custom_driver_hal_loaded()) {
                driver_label_ = label;
                load_vulkan_instance_functions(instance_);
                install_validation_messenger();
                return true;
            }
            // The loader copy found a HAL, but not through our hook: that is the system driver.
            MLR_LOGE(kTag, "Instance was created but the custom HAL was not loaded by the hook; "
                           "dropping it and using the system driver");
            vkDestroyInstance(instance_, nullptr);
            instance_ = VK_NULL_HANDLE;
        } else {
            MLR_LOGE(kTag, "Custom driver rejected vkCreateInstance (hook status: %s), falling back "
                           "to the system driver", custom_driver_status().c_str());
        }
    }
#else
    (void)driver;
#endif

    void* sys = open_system_vulkan_loader();
    if (!load_vulkan_global_functions(sys, "system")) return false;
    if (!try_create("system")) return false;
    driver_label_ = "system";
    load_vulkan_instance_functions(instance_);
    install_validation_messenger();
    return true;
}

namespace {

// The device of a game that calls Vulkan itself (VkContext::set_game_vulkan). Such a game was written against
// MoltenVK on an Apple GPU: it gets the features and extensions MoltenVK offers there, as far as this driver has them.
// The runtime's own choices (`core`, en11 .. en13, dev_exts) are only added to.
void widen_for_game_vulkan(const VkPhysicalDeviceFeatures& have, const VkPhysicalDeviceVulkan11Features& have11,
                           const VkPhysicalDeviceVulkan12Features& have12, const VkPhysicalDeviceVulkan13Features& have13,
                           const std::unordered_set<std::string>& offered, VkPhysicalDeviceFeatures& core,
                           VkPhysicalDeviceVulkan11Features& en11, VkPhysicalDeviceVulkan12Features& en12,
                           VkPhysicalDeviceVulkan13Features& en13, std::vector<const char*>& exts) {
    static constexpr VkBool32 VkPhysicalDeviceFeatures::* kCore[] = {
        &VkPhysicalDeviceFeatures::sampleRateShading,
        &VkPhysicalDeviceFeatures::largePoints,
        &VkPhysicalDeviceFeatures::alphaToOne,
        &VkPhysicalDeviceFeatures::multiViewport,
        &VkPhysicalDeviceFeatures::inheritedQueries,
        &VkPhysicalDeviceFeatures::textureCompressionETC2,
        &VkPhysicalDeviceFeatures::textureCompressionASTC_LDR,
        &VkPhysicalDeviceFeatures::shaderTessellationAndGeometryPointSize,
        &VkPhysicalDeviceFeatures::shaderUniformBufferArrayDynamicIndexing,
        &VkPhysicalDeviceFeatures::shaderSampledImageArrayDynamicIndexing,
        &VkPhysicalDeviceFeatures::shaderStorageBufferArrayDynamicIndexing,
        &VkPhysicalDeviceFeatures::shaderStorageImageArrayDynamicIndexing,
        &VkPhysicalDeviceFeatures::shaderResourceMinLod,
    };
    for (auto f : kCore) core.*f = have.*f;
    // Everything of 1.1 - 1.3 but capture / replay, protected memory and several devices (each costs something, no game
    // asks MoltenVK for them). robustImageAccess and subgroupSizeControl: subgroupSizeControl is on where offered, the
    // image one stays what the runtime chose.
    const VkBool32 robust_image = en13.robustImageAccess;
    en11 = have11;
    en11.protectedMemory = VK_FALSE;
    en12 = have12;
    en12.bufferDeviceAddressCaptureReplay = VK_FALSE;
    en12.bufferDeviceAddressMultiDevice = VK_FALSE;
    void* const next13 = en13.pNext;
    en13 = have13;
    en13.robustImageAccess = robust_image;
    en13.pNext = next13;
    en12.pNext = &en13;

    // Extensions that need no feature structure of their own, or whose features are in the 1.1 - 1.3 structures above.
    static constexpr const char* kExts[] = {
        "VK_KHR_16bit_storage", "VK_KHR_8bit_storage", "VK_KHR_bind_memory2", "VK_KHR_buffer_device_address",
        "VK_KHR_calibrated_timestamps", "VK_KHR_copy_commands2", "VK_KHR_create_renderpass2",
        "VK_KHR_dedicated_allocation", "VK_KHR_depth_stencil_resolve", "VK_KHR_descriptor_update_template",
        "VK_KHR_device_group", "VK_KHR_draw_indirect_count", "VK_KHR_driver_properties", "VK_KHR_dynamic_rendering",
        "VK_KHR_external_fence", "VK_KHR_external_memory", "VK_KHR_external_semaphore", "VK_KHR_format_feature_flags2",
        "VK_KHR_get_memory_requirements2", "VK_KHR_image_format_list", "VK_KHR_imageless_framebuffer",
        "VK_KHR_incremental_present", "VK_KHR_maintenance1", "VK_KHR_maintenance2", "VK_KHR_maintenance3",
        "VK_KHR_maintenance4", "VK_KHR_multiview", "VK_KHR_push_descriptor", "VK_KHR_relaxed_block_layout",
        "VK_KHR_sampler_mirror_clamp_to_edge", "VK_KHR_sampler_ycbcr_conversion",
        "VK_KHR_separate_depth_stencil_layouts", "VK_KHR_shader_draw_parameters", "VK_KHR_shader_float16_int8",
        "VK_KHR_shader_float_controls", "VK_KHR_shader_integer_dot_product", "VK_KHR_shader_non_semantic_info",
        "VK_KHR_shader_subgroup_extended_types", "VK_KHR_spirv_1_4", "VK_KHR_storage_buffer_storage_class",
        "VK_KHR_swapchain_mutable_format", "VK_KHR_synchronization2", "VK_KHR_timeline_semaphore",
        "VK_KHR_uniform_buffer_standard_layout", "VK_KHR_variable_pointers", "VK_KHR_vulkan_memory_model",
        "VK_EXT_calibrated_timestamps", "VK_EXT_descriptor_indexing", "VK_EXT_host_query_reset",
        "VK_EXT_inline_uniform_block", "VK_EXT_memory_budget", "VK_EXT_pipeline_creation_cache_control",
        "VK_EXT_pipeline_creation_feedback", "VK_EXT_post_depth_coverage", "VK_EXT_private_data",
        "VK_EXT_sampler_filter_minmax", "VK_EXT_separate_stencil_usage", "VK_EXT_shader_demote_to_helper_invocation",
        "VK_EXT_shader_stencil_export", "VK_EXT_shader_subgroup_ballot", "VK_EXT_shader_subgroup_vote",
        "VK_EXT_shader_viewport_index_layer", "VK_EXT_subgroup_size_control", "VK_EXT_texture_compression_astc_hdr",
        "VK_EXT_tooling_info", "VK_GOOGLE_decorate_string", "VK_GOOGLE_hlsl_functionality1", "VK_GOOGLE_user_type",
    };
    // An extension with its feature in the 1.1 / 1.2 structure may be enabled only together with that feature.
    const bool swapchain = std::any_of(exts.begin(), exts.end(), [](const char* x) { return std::strcmp(x, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0; });
    auto refused = [&](const std::string_view n) {
        return ((n == "VK_KHR_incremental_present" || n == "VK_KHR_swapchain_mutable_format") && !swapchain) ||
               (n == "VK_KHR_draw_indirect_count" && !en12.drawIndirectCount) ||
               (n == "VK_KHR_sampler_mirror_clamp_to_edge" && !en12.samplerMirrorClampToEdge) ||
               (n == "VK_EXT_descriptor_indexing" && !en12.descriptorIndexing) ||
               (n == "VK_EXT_sampler_filter_minmax" && !en12.samplerFilterMinmax) ||
               (n == "VK_EXT_shader_viewport_index_layer" &&
                (!en12.shaderOutputLayer || !en12.shaderOutputViewportIndex)) ||
               (n == "VK_KHR_shader_draw_parameters" && !en11.shaderDrawParameters);
    };
    const size_t before = exts.size();
    for (const char* e : kExts) {
        if (!offered.count(e) || refused(e)) continue;
        if (std::any_of(exts.begin(), exts.end(), [e](const char* x) { return std::strcmp(x, e) == 0; })) continue;
        exts.push_back(e);
    }
    MLR_LOGI(kTag, "Device for a game that calls Vulkan itself: %zu more extensions, all Vulkan 1.1 - 1.3 features the "
             "driver has (textureCompressionBC=%u)", exts.size() - before, core.textureCompressionBC);
}

}  // namespace

bool VkContext::init(ANativeWindow* window, uint32_t width, uint32_t height, const VkDriverConfig* driver) {
    if (device_ != VK_NULL_HANDLE) return true;

    std::vector<const char*> inst_exts;
#ifdef __ANDROID__
    // Also without a window yet (the surface went away while the game was starting): replace_surface brings it later,
    // and an instance made without these extensions could never show a picture.
    inst_exts.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
    inst_exts.push_back(VK_KHR_ANDROID_SURFACE_EXTENSION_NAME);
#else
    inst_exts.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
    inst_exts.push_back(VK_KHR_XCB_SURFACE_EXTENSION_NAME);
#endif
    if (!window) {
        has_headless_ = true;
        MLR_LOGW(kTag, "Vulkan starts without a window: the picture appears when the surface comes");
    }

    if (!create_instance(inst_exts, driver)) return false;

    uint32_t gpu_count = 0;
    vkEnumeratePhysicalDevices(instance_, &gpu_count, nullptr);
    if (gpu_count == 0) {
        MLR_LOGE(kTag, "No Vulkan physical devices");
        return false;
    }
    std::vector<VkPhysicalDevice> gpus(gpu_count);
    vkEnumeratePhysicalDevices(instance_, &gpu_count, gpus.data());
    physical_device_ = gpus[0];

    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(physical_device_, &props);
    vkGetPhysicalDeviceMemoryProperties(physical_device_, &mem_props_);
    max_sampler_aniso_ = props.limits.maxSamplerAnisotropy;
    buffer_image_granularity_ = std::max<VkDeviceSize>(1, props.limits.bufferImageGranularity);
    // vendorID / deviceID: on Turnip the deviceID carries the chip id (0x44030000 Adreno 825 = A8xx gen1;
    // 0x44030a20 829 / 0x44050a31 840 = gen2; docs/device_compat.md), which tells the GPU generation apart.
    MLR_LOGI(kTag, "Selected GPU: %s (api %u.%u.%u) vendorID 0x%x deviceID 0x%x",
             props.deviceName,
             VK_VERSION_MAJOR(props.apiVersion),
             VK_VERSION_MINOR(props.apiVersion),
             VK_VERSION_PATCH(props.apiVersion), props.vendorID, props.deviceID);
    device::set_gpu_identity(props.vendorID, props.deviceID, props.deviceName);
    {
        // Which memory a CPU-visible buffer gets (find_memory_type takes the first type that has the flags). Turnip
        // lists a write-combined type first and a cached, IO-coherent one second, the latter only when the kernel
        // supports it.
        std::string types;
        char tb[32];
        for (uint32_t i = 0; i < mem_props_.memoryTypeCount; ++i) {
            std::snprintf(tb, sizeof(tb), "%s%u=0x%x", i ? ", " : "", i, mem_props_.memoryTypes[i].propertyFlags);
            types += tb;
        }
        const VkMemoryPropertyFlags coh = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        MLR_LOGI(kTag, "Memory types (1 device-local, 2 host-visible, 4 host-coherent, 8 host-cached): %s | mapped "
                 "buffers use type %d, CPU-cached ones type %d (-1 = the driver has none, they stay uncached)",
                 types.c_str(), static_cast<int>(find_memory_type(~0u, coh)),
                 static_cast<int>(find_memory_type(~0u, coh | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)));
    }
    if (props.apiVersion >= VK_API_VERSION_1_2 && vkGetPhysicalDeviceProperties2) {
        VkPhysicalDeviceDriverProperties drv{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        p2.pNext = &drv;
        vkGetPhysicalDeviceProperties2(physical_device_, &p2);
        driver_is_turnip_ = drv.driverID == VK_DRIVER_ID_MESA_TURNIP;
        driver_is_qualcomm_ = drv.driverID == VK_DRIVER_ID_QUALCOMM_PROPRIETARY;
        MLR_LOGI(kTag, "Driver [%s]: id=%d name='%s' info='%s' driverVersion=0x%08x conformance=%u.%u.%u.%u",
                 driver_label_.c_str(), static_cast<int>(drv.driverID), drv.driverName, drv.driverInfo,
                 props.driverVersion, drv.conformanceVersion.major, drv.conformanceVersion.minor,
                 drv.conformanceVersion.subminor, drv.conformanceVersion.patch);
    } else {
        MLR_LOGI(kTag, "Driver [%s]: driverVersion=0x%08x", driver_label_.c_str(), props.driverVersion);
    }

#ifdef __ANDROID__
    if (window) {
        VkAndroidSurfaceCreateInfoKHR sci{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};
        sci.window = window;
        window_ = window;  // its dataspace is read back after an HDR10 swapchain (create_swapchain)
        if (vkCreateAndroidSurfaceKHR(instance_, &sci, nullptr, &surface_) != VK_SUCCESS) {
            MLR_LOGE(kTag, "vkCreateAndroidSurfaceKHR failed");
            return false;
        }
    }
#else
    if (window) {
        window_ = window;
        if (!create_xcb_surface(instance_, window, &surface_)) return false;
    }
#endif

    uint32_t qf_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical_device_, &qf_count, nullptr);
    std::vector<VkQueueFamilyProperties> qfs(qf_count);
    vkGetPhysicalDeviceQueueFamilyProperties(physical_device_, &qf_count, qfs.data());
    graphics_qf_ = UINT32_MAX;
    for (uint32_t i = 0; i < qf_count; ++i) {
        if (!(qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
        if (surface_ != VK_NULL_HANDLE) {
            VkBool32 present = VK_FALSE;
            vkGetPhysicalDeviceSurfaceSupportKHR(physical_device_, i, surface_, &present);
            if (!present) continue;
        }
        graphics_qf_ = i;
        break;
    }
    if (graphics_qf_ == UINT32_MAX) {
        MLR_LOGE(kTag, "No suitable graphics queue family");
        return false;
    }

    uint32_t ext_count = 0;
    vkEnumerateDeviceExtensionProperties(physical_device_, nullptr, &ext_count, nullptr);
    std::vector<VkExtensionProperties> avail_exts(ext_count);
    vkEnumerateDeviceExtensionProperties(physical_device_, nullptr, &ext_count, avail_exts.data());
    std::unordered_set<std::string> avail_set;
    for (const auto& e : avail_exts) avail_set.insert(e.extensionName);
    {
        // The driver's whole extension list, sorted, in lines of ~900 chars: what could be used directly (pipeline
        // libraries, shading rate, descriptor buffers, QCOM extensions...) is read from here, not guessed.
        std::vector<std::string> names;
        names.reserve(avail_exts.size());
        for (const auto& e : avail_exts) names.emplace_back(e.extensionName);
        std::sort(names.begin(), names.end());
        std::string line;
        uint32_t part = 0;
        for (size_t i = 0; i < names.size(); ++i) {
            line += line.empty() ? "" : " ";
            line += names[i];
            if (line.size() > 900 || i + 1 == names.size()) {
                MLR_LOGI(kTag, "Device extensions (%zu) [%u]: %s", names.size(), ++part, line.c_str());
                line.clear();
            }
        }
    }

    std::vector<const char*> dev_exts;
    if (!inst_exts.empty() && avail_set.count(VK_KHR_SWAPCHAIN_EXTENSION_NAME)) {
        dev_exts.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
        // When each present reached the screen (Android's own swapchain offers it for every driver): the
        // "Display timing" log line and the swapchain's refresh cycle (0.1.182). Android only: on Linux gamescope's
        // WSI layer offers it, and its vkGetPastPresentationTimingGOOGLE dispatches the layer's Wayland queue on the
        // caller's thread; with it, heap memory was overwritten within 10-80 s of DREDGE (a std::mutex of the GPU
        // allocator turned invalid, Turnip crashed on the present thread), without it 5 minutes ran clean.
#ifdef __ANDROID__
        if (avail_set.count(VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME)) {
#else
        if (false) {
#endif
            dev_exts.push_back(VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME);
            has_display_timing_ = true;
        }
        // HDR output (set_hdr_output): the mastering metadata of an HDR10 swapchain. Needs the instance's
        // VK_EXT_swapchain_colorspace; enabling it changes nothing for an SDR swapchain.
        if (has_swapchain_colorspace_ && avail_set.count(VK_EXT_HDR_METADATA_EXTENSION_NAME)) {
            dev_exts.push_back(VK_EXT_HDR_METADATA_EXTENSION_NAME);
            has_hdr_metadata_ = true;
        }
    }
    if (avail_set.count(VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME)) {
        dev_exts.push_back(VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME);
        has_depth_clip_control_ = true;
    }
    if (avail_set.count(VK_EXT_SCALAR_BLOCK_LAYOUT_EXTENSION_NAME)) {
        dev_exts.push_back(VK_EXT_SCALAR_BLOCK_LAYOUT_EXTENSION_NAME);
    }
    // VK_AMD_buffer_marker (Turnip has it, the Qualcomm driver does not): the only buffer write a command buffer may
    // record INSIDE a render pass. Forensic GPU breadcrumbs use it to mark every draw (draw_breadcrumb, metal
    // runtime); enabling it changes nothing else.
    if (avail_set.count(VK_AMD_BUFFER_MARKER_EXTENSION_NAME)) {
        dev_exts.push_back(VK_AMD_BUFFER_MARKER_EXTENSION_NAME);
        has_buffer_marker_ = true;
    }

    VkPhysicalDeviceVulkan11Features vk11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    VkPhysicalDeviceVulkan12Features vk12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan13Features vk13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    vk11.pNext = &vk12;
    vk12.pNext = &vk13;
    // VK_EXT_device_fault: GPU fault address / vendor report after DEVICE_LOST.
    const bool fault_ext = avail_set.count(VK_EXT_DEVICE_FAULT_EXTENSION_NAME) != 0;
    VkPhysicalDeviceFaultFeaturesEXT fault_feat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
    const bool eds3_ext = avail_set.count(VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME) != 0;
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT eds3_feat{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
    // VK_KHR_pipeline_executable_properties: the driver's own compile statistics per shader (registers,
    // waves, spills, preamble size), logged next to the GPU profile (docs/performance.md).
    const bool exec_ext = avail_set.count(VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME) != 0;
    VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR exec_feat{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR};
    void** query_tail = &vk13.pNext;
    // VK_EXT_texel_buffer_alignment: views of texel buffers at any element (Vulkan 1.3 took over its properties only).
    const bool tba_ext = avail_set.count(VK_EXT_TEXEL_BUFFER_ALIGNMENT_EXTENSION_NAME) != 0;
    VkPhysicalDeviceTexelBufferAlignmentFeaturesEXT tba_feat{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TEXEL_BUFFER_ALIGNMENT_FEATURES_EXT};
    if (tba_ext) {
        *query_tail = &tba_feat;
        query_tail = &tba_feat.pNext;
    }
    if (exec_ext) {
        *query_tail = &exec_feat;
        query_tail = &exec_feat.pNext;
    }
    if (fault_ext) {
        *query_tail = &fault_feat;
        query_tail = &fault_feat.pNext;
    }
    if (eds3_ext) {
        *query_tail = &eds3_feat;
        query_tail = &eds3_feat.pNext;
    }
    // Graphics pipeline libraries (DXVK's answer to compile stutter): each shader stage compiled once as a library,
    // pipelines linked from them in milliseconds (metal_runtime_pso_gpl.inl).
    const bool gpl_ext = avail_set.count(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME) != 0 &&
                         avail_set.count(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME) != 0;
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gpl_feat{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
    if (gpl_ext) {
        *query_tail = &gpl_feat;
        query_tail = &gpl_feat.pNext;
    }
    // Framebuffer fetch in primitive order (Metal [[color(n)]] fragment inputs; metal runtime kFetchSet): the EXT
    // extension, or the ARM one it was promoted from (same structure and values).
    const char* rao_name = avail_set.count(VK_EXT_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_EXTENSION_NAME)
                               ? VK_EXT_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_EXTENSION_NAME
                               : avail_set.count("VK_ARM_rasterization_order_attachment_access")
                                     ? "VK_ARM_rasterization_order_attachment_access"
                                     : nullptr;
    VkPhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT rao_feat{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_FEATURES_EXT};
    if (rao_name) {
        *query_tail = &rao_feat;
        query_tail = &rao_feat.pNext;
    }
    // Shader module identifiers (DXVK / vkd3d-proton): a stage names its module by the driver's identifier, so a
    // pipeline the cache already has is created without reading SPIR-V from disk (metal_runtime_pso_library.inl).
    const bool smi_ext = avail_set.count(VK_EXT_SHADER_MODULE_IDENTIFIER_EXTENSION_NAME) != 0;
    VkPhysicalDeviceShaderModuleIdentifierFeaturesEXT smi_feat{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_MODULE_IDENTIFIER_FEATURES_EXT};
    if (smi_ext) {
        *query_tail = &smi_feat;
        query_tail = &smi_feat.pNext;
    }
    // Image compression control: only its query (vkGetImageSubresourceLayout2EXT + VkImageCompressionPropertiesEXT), to log
    // whether the driver keeps its framebuffer compression (UBWC on Adreno) on the game's images. Defaults unchanged.
    const bool icc_ext = avail_set.count(VK_EXT_IMAGE_COMPRESSION_CONTROL_EXTENSION_NAME) != 0;
    VkPhysicalDeviceImageCompressionControlFeaturesEXT icc_feat{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_COMPRESSION_CONTROL_FEATURES_EXT};
    if (icc_ext) {
        *query_tail = &icc_feat;
        query_tail = &icc_feat.pNext;
    }
    // 64-bit image atomics: Metal's atomic_max / atomic_min on RG32Uint textures read as ulong (UE5's Nanite visibility
    // buffer) go to R64_UINT views of those textures (bindless binding kR64Binding, metal_shaders.hpp).
    const bool ia64_ext = avail_set.count(VK_EXT_SHADER_IMAGE_ATOMIC_INT64_EXTENSION_NAME) != 0;
    VkPhysicalDeviceShaderImageAtomicInt64FeaturesEXT ia64_feat{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_IMAGE_ATOMIC_INT64_FEATURES_EXT};
    if (ia64_ext) {
        *query_tail = &ia64_feat;
        query_tail = &ia64_feat.pNext;
    }
    // Ray tracing (docs/raytracing.md): ray queries over acceleration structures. VK_KHR_deferred_host_operations
    // is a dependency of VK_KHR_acceleration_structure and has to be enabled with it.
    const bool rt_ext = avail_set.count(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) != 0 &&
                        avail_set.count(VK_KHR_RAY_QUERY_EXTENSION_NAME) != 0 &&
                        avail_set.count(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME) != 0;
    VkPhysicalDeviceAccelerationStructureFeaturesKHR as_feat{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
    VkPhysicalDeviceRayQueryFeaturesKHR rq_feat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
    if (rt_ext) {
        as_feat.pNext = &rq_feat;
        *query_tail = &as_feat;
        query_tail = &rq_feat.pNext;
    }
    VkPhysicalDeviceFeatures2 feat2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    feat2.pNext = &vk11;
    vkGetPhysicalDeviceFeatures2(physical_device_, &feat2);

    has_dynamic_rendering_ = (vk13.dynamicRendering == VK_TRUE);
    has_bda_ = (vk12.bufferDeviceAddress == VK_TRUE);

    {
        // Wave width of translated shaders (kTranslatorWave, vk_context.hpp). Adreno 825 / 830 (a8xx gen1): 64 only
        // (min == max == 64), nothing to do. Adreno 6xx / 7xx and the Adreno 840 (a8xx gen2; Turnip: min 64, max 128,
        // required-size stages fragment + compute only): 64 or 128; Turnip reports subgroupSize 128 and, without a
        // required size, compiles fragment / compute shaders for SubgroupSize 128 (Mesa tu_shader_key_subgroup_size:
        // api wavesize DOUBLE_ONLY), so the two-cluster SIMD-group model reads the wrong lanes (artifacts, garbage per
        // pixel). VK_EXT_subgroup_size_control (core in 1.3) pins those stages to 64 per pipeline. Vertex shaders
        // cannot be pinned there and need not be: the translator emits no subgroup operation or subgroup built-in in a
        // vertex shader (air_lower_builtins.cpp: a vertex invocation is a one-lane SIMD-group; Cyberpunk's 14 735
        // vertex shaders of the regression corpus have none).
        // A/B (marker file machlator_wave64_pin -> MACHLATOR_WAVE64_PIN, 2026-12-07, Adreno 840 without interface):
        // "off" pins no stage, "nofs" leaves fragment shaders unpinned, "nocs" compute shaders. Diagnostic only: an
        // unpinned stage runs 128-lane waves and its SIMD-group operations read wrong lanes.
        uint32_t pin_skip = 0;
        if (const char* e = std::getenv("MACHLATOR_WAVE64_PIN")) {
            const std::string w(e);
            if (w.find("off") != std::string::npos) pin_skip = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
            if (w.find("nofs") != std::string::npos) pin_skip |= VK_SHADER_STAGE_FRAGMENT_BIT;
            if (w.find("nocs") != std::string::npos) pin_skip |= VK_SHADER_STAGE_COMPUTE_BIT;
        }
        const bool has13 = props.apiVersion >= VK_API_VERSION_1_3;
        VkPhysicalDeviceSubgroupProperties sgp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
        VkPhysicalDeviceVulkan13Properties p13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES};
        VkPhysicalDeviceProperties2 sp2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        sp2.pNext = &sgp;
        if (has13) sgp.pNext = &p13;
        vkGetPhysicalDeviceProperties2(physical_device_, &sp2);
        const uint32_t min_sg = has13 ? p13.minSubgroupSize : sgp.subgroupSize;
        const uint32_t max_sg = has13 ? p13.maxSubgroupSize : sgp.subgroupSize;
        constexpr VkShaderStageFlags kNeed = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
        // SPIR-V 1.5 without ALLOW_VARYING_SUBGROUP_SIZE: SubgroupSize equals the reported subgroupSize, so a
        // device reporting 64 already gives the translator its 64-lane wave.
        const bool native64 = sgp.subgroupSize == kTranslatorWave;
        const bool can_pin = has13 && vk13.subgroupSizeControl && min_sg <= kTranslatorWave &&
                             kTranslatorWave <= max_sg;
        if (!native64 && can_pin) wave64_pinned_stages_ = p13.requiredSubgroupSizeStages & kNeed;
        if (pin_skip != 0) {
            MLR_LOGW(kTag, "Wave size: MACHLATOR_WAVE64_PIN='%s' (marker machlator_wave64_pin): stages 0x%x NOT pinned to "
                     "64 lanes (A/B diagnostic; pinned before: 0x%x)", std::getenv("MACHLATOR_WAVE64_PIN"), pin_skip,
                     wave64_pinned_stages_);
            wave64_pinned_stages_ &= ~pin_skip;
        }
        if ((wave64_pinned_stages_ & VK_SHADER_STAGE_COMPUTE_BIT) && p13.maxComputeWorkgroupSubgroups) {
            wave64_max_invocations_ = p13.maxComputeWorkgroupSubgroups * kTranslatorWave;
        }
        const bool all64 = native64 || (wave64_pinned_stages_ & kNeed) == kNeed;
        translated_subgroup_size_ = all64 ? kTranslatorWave : sgp.subgroupSize;
        MLR_LOGI(kTag, "Wave size: subgroupSize %u (min %u, max %u, required-size stages 0x%x, %u subgroups per "
                 "workgroup) -> translated shaders %s", sgp.subgroupSize, min_sg, max_sg,
                 has13 ? p13.requiredSubgroupSizeStages : 0u, has13 ? p13.maxComputeWorkgroupSubgroups : 0u,
                 native64 ? "run 64-lane waves natively"
                          : (all64 ? "pinned to 64 lanes (fragment + compute)" : "NOT at 64 lanes"));
        if (has13) {
            // INT8 inference on the GPU (a network upscaler): which dot products the hardware does in one instruction.
            MLR_LOGI(kTag, "Integer dot product (VK 1.3 properties), accelerated: 8-bit u/s/mixed %u/%u/%u, 4x8-bit "
                     "packed u/s/mixed %u/%u/%u, 16-bit u/s %u/%u, 32-bit u/s %u/%u; 8-bit accumulating sat u/s %u/%u, "
                     "4x8-bit packed accumulating sat u/s %u/%u",
                     p13.integerDotProduct8BitUnsignedAccelerated, p13.integerDotProduct8BitSignedAccelerated,
                     p13.integerDotProduct8BitMixedSignednessAccelerated,
                     p13.integerDotProduct4x8BitPackedUnsignedAccelerated,
                     p13.integerDotProduct4x8BitPackedSignedAccelerated,
                     p13.integerDotProduct4x8BitPackedMixedSignednessAccelerated,
                     p13.integerDotProduct16BitUnsignedAccelerated, p13.integerDotProduct16BitSignedAccelerated,
                     p13.integerDotProduct32BitUnsignedAccelerated, p13.integerDotProduct32BitSignedAccelerated,
                     p13.integerDotProductAccumulatingSaturating8BitUnsignedAccelerated,
                     p13.integerDotProductAccumulatingSaturating8BitSignedAccelerated,
                     p13.integerDotProductAccumulatingSaturating4x8BitPackedUnsignedAccelerated,
                     p13.integerDotProductAccumulatingSaturating4x8BitPackedSignedAccelerated);
            int_dot_accel_ = p13.integerDotProduct4x8BitPackedSignedAccelerated == VK_TRUE;
        }
        if (!all64) {
            MLR_LOGE(kTag, "Wave size: fragment / compute shaders run %u-lane waves here (pinned stages 0x%x, "
                     "subgroupSizeControl %u); SIMD-group operations of translated shaders assume 64 and will read "
                     "wrong lanes (artifacts)", sgp.subgroupSize, wave64_pinned_stages_,
                     has13 ? vk13.subgroupSizeControl : 0u);
        }
    }

    // Enable supported subset cleanly
    VkPhysicalDeviceFeatures2 enable_feat2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    enable_feat2.features.textureCompressionBC = feat2.features.textureCompressionBC;
    enable_feat2.features.samplerAnisotropy = feat2.features.samplerAnisotropy;
    has_sampler_aniso_ = feat2.features.samplerAnisotropy == VK_TRUE;
    MLR_LOGI(kTag, "Sampler: anisotropy=%u (max %.0f) mirrorClampToEdge=%u", feat2.features.samplerAnisotropy,
             max_sampler_aniso_, vk12.samplerMirrorClampToEdge);
    // robustBufferAccess (launcher Debug switch, Adreno 830 DEVICE_LOST hunt, from CyPort 0.1.296): out-of-range vertex
    // attribute fetches and descriptor buffer accesses read zeros instead of faulting. Off by default (bounds checks).
    enable_feat2.features.robustBufferAccess = robust_buffer_on_ ? feat2.features.robustBufferAccess : VK_FALSE;
    MLR_LOGI(kTag, "robustBufferAccess=%u -> %s", feat2.features.robustBufferAccess,
             !robust_buffer_on_ ? "off" : feat2.features.robustBufferAccess ? "ON (launcher Debug switch)" : "unsupported");
    enable_feat2.features.multiDrawIndirect = feat2.features.multiDrawIndirect;
    // Metal's indirect draws take baseInstance from the argument buffer, and GPU-driven engines put each draw's
    // instance-data offset there (RE Engine's G-buffer draws are all drawIndexedIndirect). Without this feature a
    // nonzero firstInstance in VkDraw(Indexed)IndirectCommand is invalid. Not enabled before 0.2.65. It is NOT the cause
    // of RE Village's missing geometry on Qualcomm's driver: 0.2.66 ran with it on and the picture stayed the same.
    // fullDrawIndexUint32: index values above 2^24 - 1 (Metal has no such limit).
    enable_feat2.features.drawIndirectFirstInstance = feat2.features.drawIndirectFirstInstance;
    enable_feat2.features.fullDrawIndexUint32 = feat2.features.fullDrawIndexUint32;
    MLR_LOGI(kTag, "Draw features: drawIndirectFirstInstance=%u fullDrawIndexUint32=%u multiDrawIndirect=%u",
             feat2.features.drawIndirectFirstInstance, feat2.features.fullDrawIndexUint32,
             feat2.features.multiDrawIndirect);
    if (feat2.features.drawIndirectFirstInstance != VK_TRUE) {
        MLR_LOGE(kTag, "drawIndirectFirstInstance is not offered: indirect draws with a base instance will read the "
                 "wrong instance data on this driver");
    }
    enable_feat2.features.independentBlend = feat2.features.independentBlend;
    enable_feat2.features.fillModeNonSolid = feat2.features.fillModeNonSolid;
    enable_feat2.features.shaderInt16 = feat2.features.shaderInt16;
    enable_feat2.features.shaderInt64 = feat2.features.shaderInt64;
    enable_feat2.features.shaderStorageImageWriteWithoutFormat = feat2.features.shaderStorageImageWriteWithoutFormat;
    enable_feat2.features.shaderStorageImageReadWithoutFormat = feat2.features.shaderStorageImageReadWithoutFormat;
    // Frame generation (LSFG, graphics/framegen): its shaders are SPIR-V 1.6 with the Vulkan memory model and write
    // storage images of the extended formats; the engine's capability check assumes that what the device offers
    // here is enabled. None of the three changes how other shaders are compiled.
    enable_feat2.features.shaderStorageImageExtendedFormats = feat2.features.shaderStorageImageExtendedFormats;
    MLR_LOGI(kTag, "Frame generation features: vulkanMemoryModel=%u (deviceScope=%u) storageImageExtendedFormats=%u",
             vk12.vulkanMemoryModel, vk12.vulkanMemoryModelDeviceScope,
             feat2.features.shaderStorageImageExtendedFormats);
    enable_feat2.features.imageCubeArray = feat2.features.imageCubeArray;
    enable_feat2.features.shaderImageGatherExtended = feat2.features.shaderImageGatherExtended;
    enable_feat2.features.fragmentStoresAndAtomics = feat2.features.fragmentStoresAndAtomics;
    enable_feat2.features.vertexPipelineStoresAndAtomics = feat2.features.vertexPipelineStoresAndAtomics;
    enable_feat2.features.depthBiasClamp = feat2.features.depthBiasClamp;  // MTL setDepthBias:slopeScale:clamp:
    enable_feat2.features.depthClamp = feat2.features.depthClamp;          // MTL setDepthClipMode:Clamp
    has_depth_bias_clamp_ = feat2.features.depthBiasClamp == VK_TRUE;
    has_depth_clamp_ = feat2.features.depthClamp == VK_TRUE;
    // Metal occlusion queries (setVisibilityResultMode:offset:) -> VK_QUERY_TYPE_OCCLUSION; Counting mode wants
    // exact sample counts (VK_QUERY_CONTROL_PRECISE_BIT).
    enable_feat2.features.occlusionQueryPrecise = feat2.features.occlusionQueryPrecise;
    has_occlusion_precise_ = feat2.features.occlusionQueryPrecise == VK_TRUE;
    MLR_LOGI(kTag, "Queries: occlusionQueryPrecise=%u", feat2.features.occlusionQueryPrecise);
    enable_feat2.features.dualSrcBlend = feat2.features.dualSrcBlend;  // MTLBlendFactorSource1*, [[color(0), index(1)]]
    has_dual_src_blend_ = feat2.features.dualSrcBlend == VK_TRUE;
    MLR_LOGI(kTag, "Blend: dualSrcBlend=%u", feat2.features.dualSrcBlend);
    MLR_LOGI(kTag, "Depth: depthBiasClamp=%u depthClamp=%u", feat2.features.depthBiasClamp, feat2.features.depthClamp);
    // Metal tessellation (drawPatches with a post-tessellation vertex function: Lies of P's UE4 flat tessellation)
    // -> generated vertex + control stages and the translated evaluation stage (metal_tess.hpp).
    enable_feat2.features.tessellationShader = feat2.features.tessellationShader;
    has_tessellation_ = feat2.features.tessellationShader == VK_TRUE;
    {
        VkPhysicalDeviceProperties tp{};
        vkGetPhysicalDeviceProperties(physical_device_, &tp);
        MLR_LOGI(kTag, "Tessellation: tessellationShader=%u maxTessellationGenerationLevel=%u "
                 "maxTessellationPatchSize=%u", feat2.features.tessellationShader,
                 tp.limits.maxTessellationGenerationLevel, tp.limits.maxTessellationPatchSize);
    }
    // [[clip_distance]] vertex outputs (12592 vertex shaders in the main cache) -> BuiltIn ClipDistance.
    enable_feat2.features.shaderClipDistance = feat2.features.shaderClipDistance;
    MLR_LOGI(kTag, "Clip: shaderClipDistance=%u maxClipDistances=%u; varyings: maxVertexOutputComponents=%u "
             "maxFragmentInputComponents=%u (translator uses Locations <= 30)", feat2.features.shaderClipDistance,
             props.limits.maxClipDistances, props.limits.maxVertexOutputComponents,
             props.limits.maxFragmentInputComponents);
    // Without it (Mali) the translator emulates clip distances: a vec4 varying at Location 31 and a fragment demote
    // (metal_shaders.hpp set_clip_distance_emulated). Location 31 needs 32 vec4 varyings in both stages.
    clip_distance_emulated_ = !feat2.features.shaderClipDistance &&
                              props.limits.maxVertexOutputComponents >= 128 &&
                              props.limits.maxFragmentInputComponents >= 128;
    if (clip_distance_emulated_) {
        MLR_LOGW(kTag, "shaderClipDistance unsupported: clip distances EMULATED (varying at Location 31 + fragment "
                 "demote; shader cache variant _q32)");
    } else if (!feat2.features.shaderClipDistance) {
        MLR_LOGE(kTag, "shaderClipDistance unsupported and too few varyings to emulate it: pipelines with "
                 "clip-distance vertex shaders will fail");
    }
    MLR_LOGI(kTag, "Features: BC=%u ETC2=%u ASTC=%u cubeArray=%u gatherExt=%u storageWriteNoFmt=%u storageReadNoFmt=%u "
             "fragStores=%u int64=%u int16=%u float16=%u",
             feat2.features.textureCompressionBC, feat2.features.textureCompressionETC2,
             feat2.features.textureCompressionASTC_LDR, feat2.features.imageCubeArray,
             feat2.features.shaderImageGatherExtended, feat2.features.shaderStorageImageWriteWithoutFormat,
             feat2.features.shaderStorageImageReadWithoutFormat, feat2.features.fragmentStoresAndAtomics,
             feat2.features.shaderInt64, feat2.features.shaderInt16, vk12.shaderFloat16);
    VkPhysicalDeviceVulkan12Features en12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    en12.bufferDeviceAddress = vk12.bufferDeviceAddress;
    en12.scalarBlockLayout = vk12.scalarBlockLayout;
    en12.samplerMirrorClampToEdge = vk12.samplerMirrorClampToEdge;
    has_mirror_clamp_ = vk12.samplerMirrorClampToEdge == VK_TRUE;
    en12.descriptorIndexing = vk12.descriptorIndexing;
    en12.timelineSemaphore = vk12.timelineSemaphore;
    en12.shaderFloat16 = vk12.shaderFloat16;
    en12.shaderInt8 = vk12.shaderInt8;
    en12.storageBuffer8BitAccess = vk12.storageBuffer8BitAccess;
    en12.uniformAndStorageBuffer8BitAccess = vk12.uniformAndStorageBuffer8BitAccess;
    en12.descriptorBindingSampledImageUpdateAfterBind = vk12.descriptorBindingSampledImageUpdateAfterBind;
    en12.descriptorBindingStorageImageUpdateAfterBind = vk12.descriptorBindingStorageImageUpdateAfterBind;
    en12.descriptorBindingPartiallyBound = vk12.descriptorBindingPartiallyBound;
    en12.descriptorBindingUpdateUnusedWhilePending = vk12.descriptorBindingUpdateUnusedWhilePending;
    update_unused_while_pending_ = vk12.descriptorBindingUpdateUnusedWhilePending == VK_TRUE;
    en12.runtimeDescriptorArray = vk12.runtimeDescriptorArray;
    en12.shaderSampledImageArrayNonUniformIndexing = vk12.shaderSampledImageArrayNonUniformIndexing;
    en12.shaderStorageImageArrayNonUniformIndexing = vk12.shaderStorageImageArrayNonUniformIndexing;
    // Native texel-buffer views (metal_shaders.hpp kTexelBufferBinding): Metal texture buffers read as uniform texel
    // buffers from the bindless set, which is update-after-bind and indexed per draw / per lane.
    en12.descriptorBindingUniformTexelBufferUpdateAfterBind = vk12.descriptorBindingUniformTexelBufferUpdateAfterBind;
    en12.shaderUniformTexelBufferArrayDynamicIndexing = vk12.shaderUniformTexelBufferArrayDynamicIndexing;
    en12.shaderUniformTexelBufferArrayNonUniformIndexing = vk12.shaderUniformTexelBufferArrayNonUniformIndexing;
    texel_buffer_views_ = vk12.descriptorBindingUniformTexelBufferUpdateAfterBind == VK_TRUE &&
                          vk12.shaderUniformTexelBufferArrayDynamicIndexing == VK_TRUE &&
                          vk12.shaderUniformTexelBufferArrayNonUniformIndexing == VK_TRUE;
    min_texel_buffer_align_ = props.limits.minTexelBufferOffsetAlignment;
    max_texel_buffer_elems_ = props.limits.maxTexelBufferElements;
    // The same table for writes (storage texel buffers without a format in the shader; which formats the device takes is
    // checked where the table is made, metal_runtime_core_bindless.inl).
    en12.descriptorBindingStorageTexelBufferUpdateAfterBind = vk12.descriptorBindingStorageTexelBufferUpdateAfterBind;
    en12.shaderStorageTexelBufferArrayDynamicIndexing = vk12.shaderStorageTexelBufferArrayDynamicIndexing;
    en12.shaderStorageTexelBufferArrayNonUniformIndexing = vk12.shaderStorageTexelBufferArrayNonUniformIndexing;
    storage_texel_buffers_ = texel_buffer_views_ &&
                             vk12.descriptorBindingStorageTexelBufferUpdateAfterBind == VK_TRUE &&
                             vk12.shaderStorageTexelBufferArrayDynamicIndexing == VK_TRUE &&
                             vk12.shaderStorageTexelBufferArrayNonUniformIndexing == VK_TRUE &&
                             feat2.features.shaderStorageImageReadWithoutFormat == VK_TRUE &&
                             feat2.features.shaderStorageImageWriteWithoutFormat == VK_TRUE;
    MLR_LOGI(kTag, "Texel buffers: updateAfterBind=%u dynamicIndexing=%u nonUniformIndexing=%u "
             "minTexelBufferOffsetAlignment=%llu maxTexelBufferElements=%u -> native texture-buffer reads %s",
             vk12.descriptorBindingUniformTexelBufferUpdateAfterBind,
             vk12.shaderUniformTexelBufferArrayDynamicIndexing,
             vk12.shaderUniformTexelBufferArrayNonUniformIndexing,
             static_cast<unsigned long long>(props.limits.minTexelBufferOffsetAlignment),
             props.limits.maxTexelBufferElements, texel_buffer_views_ ? "ON" : "off");
    en12.vulkanMemoryModel = vk12.vulkanMemoryModel;  // LSFG shaders (see storageImageExtendedFormats above)
    en12.vulkanMemoryModelDeviceScope = vk12.vulkanMemoryModelDeviceScope;
    // [[render_target_array_index]] vertex outputs -> BuiltIn Layer from the vertex stage (layered render passes).
    en12.shaderOutputLayer = vk12.shaderOutputLayer;
    en12.shaderOutputViewportIndex = vk12.shaderOutputViewportIndex;
    MLR_LOGI(kTag, "Layered rendering: shaderOutputLayer=%u shaderOutputViewportIndex=%u maxFramebufferLayers=%u",
             vk12.shaderOutputLayer, vk12.shaderOutputViewportIndex, props.limits.maxFramebufferLayers);

    VkPhysicalDeviceVulkan13Features en13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    // A texel-buffer view may start at any element where the device allows it (Turnip, PanVK), instead of only at
    // multiples of minTexelBufferOffsetAlignment.
    VkPhysicalDeviceTexelBufferAlignmentFeaturesEXT en_tba{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TEXEL_BUFFER_ALIGNMENT_FEATURES_EXT};
    const bool tba_on = tba_ext && tba_feat.texelBufferAlignment && props.apiVersion >= VK_API_VERSION_1_3;
    if (tba_on) {
        VkPhysicalDeviceVulkan13Properties tp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES};
        VkPhysicalDeviceProperties2 tp2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        tp2.pNext = &tp;
        vkGetPhysicalDeviceProperties2(physical_device_, &tp2);
        min_texel_buffer_align_ =
            std::max(tp.uniformTexelBufferOffsetAlignmentBytes, tp.storageTexelBufferOffsetAlignmentBytes);
        texel_buffer_align_single_ =
            tp.uniformTexelBufferOffsetSingleTexelAlignment && tp.storageTexelBufferOffsetSingleTexelAlignment;
    }
    MLR_LOGI(kTag, "Texel buffers: storage table %s, views start at multiples of %llu bytes%s",
             storage_texel_buffers_ ? "possible" : "not possible", static_cast<unsigned long long>(min_texel_buffer_align_),
             texel_buffer_align_single_ ? " or of their element" : "");
    en13.dynamicRendering = vk13.dynamicRendering;
    en13.synchronization2 = vk13.synchronization2;
    en13.subgroupSizeControl = wave64_pinned_stages_ ? VK_TRUE : VK_FALSE;  // wave size pin (see above)
    // Out-of-bounds image reads/writes (e.g. a shader writing a full-size grid into a 1x1 fallback
    // descriptor) become well defined instead of faulting the GPU.
    en13.robustImageAccess = robust_image_off_ ? VK_FALSE : vk13.robustImageAccess;
    // Fragment discard is translated to OpDemoteToHelperInvocation (air_lower_builtins.cpp, demote_fn).
    en13.shaderDemoteToHelperInvocation = vk13.shaderDemoteToHelperInvocation;
    // FAIL_ON_PIPELINE_COMPILE_REQUIRED: "is this pipeline in the cache?" without compiling it (vkd3d-proton's trick).
    en13.pipelineCreationCacheControl = vk13.pipelineCreationCacheControl;
    has_cache_control_ = vk13.pipelineCreationCacheControl == VK_TRUE;
    // OpSDot for INT8 inference (runtime/graphics/nn): enabled when offered; it changes nothing for other shaders.
    en13.shaderIntegerDotProduct = vk13.shaderIntegerDotProduct;
    has_int_dot_ = vk13.shaderIntegerDotProduct == VK_TRUE;
    MLR_LOGI(kTag, "shaderDemoteToHelperInvocation=%u", vk13.shaderDemoteToHelperInvocation);
    if (!vk13.shaderDemoteToHelperInvocation) {
        MLR_LOGW(kTag, "shaderDemoteToHelperInvocation unsupported: fragment shaders with discard will fail to build");
    }
    MLR_LOGI(kTag, "robustImageAccess=%u -> %s", vk13.robustImageAccess,
             robust_image_off_ ? "OFF (launcher A/B experiment)" : vk13.robustImageAccess ? "on" : "unsupported");
    en12.pNext = &en13;
    VkPhysicalDeviceFaultFeaturesEXT en_fault{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
    void** enable_tail = &en13.pNext;
    if (tba_on) {
        en_tba.texelBufferAlignment = VK_TRUE;
        *enable_tail = &en_tba;
        enable_tail = &en_tba.pNext;
        dev_exts.push_back(VK_EXT_TEXEL_BUFFER_ALIGNMENT_EXTENSION_NAME);
    }
    if (fault_ext && fault_feat.deviceFault) {
        en_fault.deviceFault = VK_TRUE;
        en_fault.deviceFaultVendorBinary = VK_FALSE;
        *enable_tail = &en_fault;
        enable_tail = &en_fault.pNext;
        dev_exts.push_back(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
        has_device_fault_ = true;
    }
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT en_eds3{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
    if (eds3_ext && eds3_feat.extendedDynamicState3DepthClampEnable && feat2.features.depthClamp) {
        en_eds3.extendedDynamicState3DepthClampEnable = VK_TRUE;
        *enable_tail = &en_eds3;
        enable_tail = &en_eds3.pNext;
        dev_exts.push_back(VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME);
        has_dyn_depth_clamp_ = true;
    }
    VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR en_exec{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR};
    if (exec_ext && exec_feat.pipelineExecutableInfo) {
        en_exec.pipelineExecutableInfo = VK_TRUE;
        *enable_tail = &en_exec;
        enable_tail = &en_exec.pNext;
        dev_exts.push_back(VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME);
        has_exec_props_ = true;
    }
    VkPhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT en_rao{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_FEATURES_EXT};
    if (rao_name && rao_feat.rasterizationOrderColorAttachmentAccess) {
        en_rao.rasterizationOrderColorAttachmentAccess = VK_TRUE;
        *enable_tail = &en_rao;
        enable_tail = &en_rao.pNext;
        dev_exts.push_back(rao_name);
        has_raster_order_color_ = true;
    }
    MLR_LOGI(kTag, "Framebuffer fetch: input attachments; rasterization order: %s (color=%u depth=%u stencil=%u)%s",
             rao_name ? rao_name : "no extension", rao_name ? rao_feat.rasterizationOrderColorAttachmentAccess : 0u,
             rao_name ? rao_feat.rasterizationOrderDepthAttachmentAccess : 0u,
             rao_name ? rao_feat.rasterizationOrderStencilAttachmentAccess : 0u,
             has_raster_order_color_ ? "" : " -> by-region barriers between fetch draws");
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT en_gpl{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
    if (gpl_ext && gpl_feat.graphicsPipelineLibrary) {
        en_gpl.graphicsPipelineLibrary = VK_TRUE;
        *enable_tail = &en_gpl;
        enable_tail = &en_gpl.pNext;
        dev_exts.push_back(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
        dev_exts.push_back(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
        has_gpl_ = true;
        VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT gpl_props{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 gp2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        gp2.pNext = &gpl_props;
        vkGetPhysicalDeviceProperties2(physical_device_, &gp2);
        gpl_fast_linking_ = gpl_props.graphicsPipelineLibraryFastLinking == VK_TRUE;
        MLR_LOGI(kTag, "Pipeline libraries: VK_EXT_graphics_pipeline_library enabled (fastLinking=%u, "
                 "independentInterpolationDecoration=%u) | pipelineCreationCacheControl=%u",
                 gpl_props.graphicsPipelineLibraryFastLinking,
                 gpl_props.graphicsPipelineLibraryIndependentInterpolationDecoration,
                 has_cache_control_ ? 1u : 0u);
    } else {
        MLR_LOGI(kTag, "Pipeline libraries: not offered (extension=%u feature=%u) | pipelineCreationCacheControl=%u",
                 gpl_ext ? 1u : 0u, gpl_ext ? gpl_feat.graphicsPipelineLibrary : 0u, has_cache_control_ ? 1u : 0u);
    }
    MLR_LOGI(kTag, "VK_EXT_device_fault: available=%u deviceFault=%u | dynDepthClamp=%u | pipelineExecutableInfo=%u | "
             "bufferMarker=%u (per-draw breadcrumbs)",
             fault_ext ? 1u : 0u, fault_ext ? fault_feat.deviceFault : 0u, has_dyn_depth_clamp_ ? 1u : 0u,
             has_exec_props_ ? 1u : 0u, has_buffer_marker_ ? 1u : 0u);
    // Constant buffers through push-descriptor UBOs (metal_shaders.hpp kUboSet; default since 0.1.279), on Qualcomm's
    // proprietary driver only. Needs VK_KHR_push_descriptor, std430 / scalar uniform blocks (uint arrays of stride 4),
    // 64 KiB per binding and an offset alignment the runtime's 256-byte rounding satisfies.
    // Not on Turnip: LoP 0.1.50 A/B on Adreno 825 (marker machlator_no_ubo_cbuffers, logs 111515 / 112256, same scene):
    // with UBOs the G-buffer cost 31 us/draw against 27, the depth prepass 8.1 against 7.0, the GPU frame 49.8 ms
    // against 45.8 (~1500 push-descriptor updates a frame), and render PSOs no longer took the GPL fast link.
    if (ubo_cbuffers_requested_) {
        const bool pd_ext = avail_set.count(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME) != 0;
        const bool layout_ok = vk12.uniformBufferStandardLayout == VK_TRUE || vk12.scalarBlockLayout == VK_TRUE;
        const bool range_ok = props.limits.maxUniformBufferRange >= 65536u &&
                              props.limits.minUniformBufferOffsetAlignment <= 256u;
        if (driver_is_qualcomm_ && pd_ext && layout_ok && range_ok) {
            dev_exts.push_back(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
            en12.uniformBufferStandardLayout = vk12.uniformBufferStandardLayout;
            ubo_cbuffers_ = true;
        }
        MLR_LOGI(kTag, "Constant buffers as UBOs: Qualcomm driver=%u Turnip=%u push_descriptor=%u "
                 "uniformBufferStandardLayout=%u scalarBlockLayout=%u maxUniformBufferRange=%u "
                 "minUniformBufferOffsetAlignment=%llu -> %s",
                 driver_is_qualcomm_ ? 1u : 0u, driver_is_turnip_ ? 1u : 0u, pd_ext ? 1u : 0u,
                 vk12.uniformBufferStandardLayout,
                 vk12.scalarBlockLayout, props.limits.maxUniformBufferRange,
                 static_cast<unsigned long long>(props.limits.minUniformBufferOffsetAlignment),
                 ubo_cbuffers_ ? "ON" : "off (needs all of them)");
    }
    VkPhysicalDeviceShaderModuleIdentifierFeaturesEXT en_smi{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_MODULE_IDENTIFIER_FEATURES_EXT};
    if (smi_ext && smi_feat.shaderModuleIdentifier && has_cache_control_ && module_ids_requested_) {
        en_smi.shaderModuleIdentifier = VK_TRUE;
        *enable_tail = &en_smi;
        enable_tail = &en_smi.pNext;
        dev_exts.push_back(VK_EXT_SHADER_MODULE_IDENTIFIER_EXTENSION_NAME);
        has_module_ids_ = true;
    }
    MLR_LOGI(kTag, "Shader module identifiers: extension=%u feature=%u requested=%u -> %s", smi_ext ? 1u : 0u,
             smi_ext ? smi_feat.shaderModuleIdentifier : 0u, module_ids_requested_ ? 1u : 0u,
             has_module_ids_ ? "ON (cache hits need no SPIR-V)" : "off");
    VkPhysicalDeviceImageCompressionControlFeaturesEXT en_icc{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_COMPRESSION_CONTROL_FEATURES_EXT};
    if (icc_ext && icc_feat.imageCompressionControl) {
        en_icc.imageCompressionControl = VK_TRUE;
        *enable_tail = &en_icc;
        enable_tail = &en_icc.pNext;
        dev_exts.push_back(VK_EXT_IMAGE_COMPRESSION_CONTROL_EXTENSION_NAME);
        has_img_compression_query_ = true;
    }
    MLR_LOGI(kTag, "Image compression query (VK_EXT_image_compression_control): %s",
             has_img_compression_query_ ? "on (log lines \"Image compression\")" : "unavailable");
    VkPhysicalDeviceShaderImageAtomicInt64FeaturesEXT en_ia64{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_IMAGE_ATOMIC_INT64_FEATURES_EXT};
    {
        // The R64_UINT views are storage images that take atomics; the shaders need Int64 as well.
        VkFormatProperties r64{};
        vkGetPhysicalDeviceFormatProperties(physical_device_, VK_FORMAT_R64_UINT, &r64);
        constexpr VkFormatFeatureFlags kR64Need =
            VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_STORAGE_IMAGE_ATOMIC_BIT;
        const bool r64_ok = (r64.optimalTilingFeatures & kR64Need) == kR64Need;
        if (ia64_ext && ia64_feat.shaderImageInt64Atomics && feat2.features.shaderInt64 && r64_ok) {
            en_ia64.shaderImageInt64Atomics = VK_TRUE;
            *enable_tail = &en_ia64;
            enable_tail = &en_ia64.pNext;
            dev_exts.push_back(VK_EXT_SHADER_IMAGE_ATOMIC_INT64_EXTENSION_NAME);
            has_image_atomic64_ = true;
        }
        MLR_LOGI(kTag, "64-bit image atomics: extension=%u shaderImageInt64Atomics=%u shaderInt64=%u R64_UINT storage "
                 "atomics=%u -> %s", ia64_ext ? 1u : 0u, ia64_ext ? ia64_feat.shaderImageInt64Atomics : 0u,
                 feat2.features.shaderInt64, r64_ok ? 1u : 0u,
                 has_image_atomic64_ ? "on (ulong texture atomics, UE5 Nanite)" : "off (such shaders stay stubs)");
    }
    VkPhysicalDeviceAccelerationStructureFeaturesKHR en_as{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
    VkPhysicalDeviceRayQueryFeaturesKHR en_rq{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
    const bool rt_usable = rt_ext && as_feat.accelerationStructure && rq_feat.rayQuery && vk12.bufferDeviceAddress &&
                           feat2.features.shaderInt64;
    // Every driver that offers ray queries gets them, Turnip included (0.1.199, user's decision; the game's own
    // setting decides whether it traces). Known risk: Turnip v27.0.0-20261123-A8xx hangs for ~10 s in every structure
    // build above 8192 leaves (tools/qgl_probe/turnip_rt_checks.py, docs/workarounds.md item 23). Up to 0.1.230 a
    // driver self-test in its own process could keep such a build out; it was unused since 0.1.199 and is gone.
    // ARM Mali (PLAN "Mali support" item 6): off unless the marker machlator_mali_rt asks for it. Unverified on Mali:
    // CyPort 0.1.283 on Mali-G720 / G615 created ~100 ray tracing pipelines whose functionHandleWithFunction handles
    // were id 0, and both Mali runs lost the device (translation faults) with ray query enabled. Without the
    // extensions the game sees no ray tracing support and keeps its rasterised paths. Other vendors: unchanged.
    const bool mali_rt_blocked = props.vendorID == 0x13B5 && !mali_ray_query_;
    if (rt_usable && ray_query_requested_ && mali_rt_blocked) {
        MLR_LOGW(kTag, "Ray query: ARM Mali -> NOT enabled (ray tracing on Mali is unverified)");
    }
    if (rt_usable && ray_query_requested_ && !mali_rt_blocked) {
        en_as.accelerationStructure = VK_TRUE;
        en_rq.rayQuery = VK_TRUE;
        en_as.pNext = &en_rq;
        *enable_tail = &en_as;
        enable_tail = &en_rq.pNext;
        dev_exts.push_back(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
        dev_exts.push_back(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
        dev_exts.push_back(VK_KHR_RAY_QUERY_EXTENSION_NAME);
        has_ray_query_ = true;
    }
    // Logged on every run, requested or not: this line is how a device's ray tracing support is read from a log.
    MLR_LOGI(kTag, "Ray query: extensions=%u (ray_tracing_pipeline=%u position_fetch=%u) accelerationStructure=%u "
             "rayQuery=%u | requested=%u enabled=%u",
             rt_ext ? 1u : 0u, avail_set.count(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME) ? 1u : 0u,
             avail_set.count("VK_KHR_ray_tracing_position_fetch") ? 1u : 0u,
             rt_ext ? as_feat.accelerationStructure : 0u, rt_ext ? rq_feat.rayQuery : 0u,
             ray_query_requested_ ? 1u : 0u, has_ray_query_ ? 1u : 0u);
    // [[base_vertex]] / [[base_instance]] -> BuiltIn BaseVertex / BaseInstance (air_lower_interface.cpp).
    VkPhysicalDeviceVulkan11Features en11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    en11.shaderDrawParameters = vk11.shaderDrawParameters;
    MLR_LOGI(kTag, "shaderDrawParameters=%u", vk11.shaderDrawParameters);
    if (!vk11.shaderDrawParameters) {
        MLR_LOGE(kTag, "shaderDrawParameters unsupported: vertex shaders reading [[base_vertex]] / [[base_instance]] will fail");
    }
    if (game_vulkan_) {
        // Before the chain is linked: the 1.1 / 1.2 / 1.3 structures are replaced whole, their links put back below.
        widen_for_game_vulkan(feat2.features, vk11, vk12, vk13, avail_set, enable_feat2.features, en11, en12, en13,
                              dev_exts);
    }
    en11.pNext = &en12;
    enable_feat2.pNext = &en11;

    float q_prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = graphics_qf_;
    qci.queueCount = 1;
    qci.pQueuePriorities = &q_prio;

    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext = &enable_feat2;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = static_cast<uint32_t>(dev_exts.size());
    dci.ppEnabledExtensionNames = dev_exts.empty() ? nullptr : dev_exts.data();

    if (vkCreateDevice(physical_device_, &dci, nullptr, &device_) != VK_SUCCESS) {
        MLR_LOGE(kTag, "vkCreateDevice failed");
        return false;
    }
    // First thing after the device exists, before vkGetDeviceQueue and before any other thread can record: the
    // device-level entry points switch from the loader's trampolines to this device's table (R11; vk_dispatch.hpp).
    // One device per process (the game's), so the global pointers may belong to it.
    load_vulkan_device_functions(device_);
    vkGetDeviceQueue(device_, graphics_qf_, 0, &graphics_queue_);
    if (game_vulkan_) {
        game_vulkan_info_.core = enable_feat2.features;
        game_vulkan_info_.v11 = en11;
        game_vulkan_info_.v12 = en12;
        game_vulkan_info_.v13 = en13;
        game_vulkan_info_.v11.pNext = game_vulkan_info_.v12.pNext = game_vulkan_info_.v13.pNext = nullptr;
        game_vulkan_info_.extensions.assign(dev_exts.begin(), dev_exts.end());
    }
    // ARM Mali: GPU load and clock from the GPU's hardware counters into the log (sysfs is closed on MediaTek phones).
    if (props.vendorID == 0x13B5) mali::start();
    if (has_display_timing_) {
        get_refresh_cycle_ = reinterpret_cast<PFN_vkGetRefreshCycleDurationGOOGLE>(
            vkGetDeviceProcAddr(device_, "vkGetRefreshCycleDurationGOOGLE"));
        get_past_timing_ = reinterpret_cast<PFN_vkGetPastPresentationTimingGOOGLE>(
            vkGetDeviceProcAddr(device_, "vkGetPastPresentationTimingGOOGLE"));
        if (!get_refresh_cycle_ || !get_past_timing_) {
            MLR_LOGW(kTag, "VK_GOOGLE_display_timing enabled, but vkGetDeviceProcAddr gave %s / %s: display timing off",
                     get_refresh_cycle_ ? "vkGetRefreshCycleDurationGOOGLE" : "null",
                     get_past_timing_ ? "vkGetPastPresentationTimingGOOGLE" : "null");
            has_display_timing_ = false;
        }
    }
    if (has_hdr_metadata_) {
        set_hdr_metadata_ = reinterpret_cast<PFN_vkSetHdrMetadataEXT>(vkGetDeviceProcAddr(device_, "vkSetHdrMetadataEXT"));
        if (!set_hdr_metadata_) {
            MLR_LOGW(kTag, "VK_EXT_hdr_metadata enabled, but vkSetHdrMetadataEXT = NULL: HDR swapchains get no metadata");
            has_hdr_metadata_ = false;
        }
    }
    if (ubo_cbuffers_) {
        push_descriptor_set_ = reinterpret_cast<PFN_vkCmdPushDescriptorSetKHR>(
            vkGetDeviceProcAddr(device_, "vkCmdPushDescriptorSetKHR"));
        if (!push_descriptor_set_) {
            MLR_LOGW(kTag, "Constant buffers as UBOs: vkCmdPushDescriptorSetKHR = NULL, experiment off");
            ubo_cbuffers_ = false;
        }
    }
    if (has_module_ids_) {
        get_module_identifier_ = reinterpret_cast<PFN_vkGetShaderModuleIdentifierEXT>(
            vkGetDeviceProcAddr(device_, "vkGetShaderModuleIdentifierEXT"));
        if (!get_module_identifier_) {
            MLR_LOGW(kTag, "Shader module identifiers: vkGetShaderModuleIdentifierEXT = NULL, not used");
            has_module_ids_ = false;
        }
    }
    if (has_img_compression_query_) {
        get_image_layout2_ = reinterpret_cast<PFN_vkGetImageSubresourceLayout2EXT>(
            vkGetDeviceProcAddr(device_, "vkGetImageSubresourceLayout2EXT"));
        has_img_compression_query_ = get_image_layout2_ != nullptr;
    }
    if (has_buffer_marker_) {
        write_buffer_marker_ = reinterpret_cast<PFN_vkCmdWriteBufferMarkerAMD>(
            vkGetDeviceProcAddr(device_, "vkCmdWriteBufferMarkerAMD"));
        if (!write_buffer_marker_) {
            MLR_LOGW(kTag, "VK_AMD_buffer_marker enabled, but vkGetDeviceProcAddr(vkCmdWriteBufferMarkerAMD) = NULL: "
                           "no per-draw GPU breadcrumbs");
            has_buffer_marker_ = false;
        }
    }
    if (has_ray_query_) {
        if (!load_vulkan_ray_tracing_functions(device_)) {
            MLR_LOGE(kTag, "Ray query: the driver lacks entry points of VK_KHR_acceleration_structure; ray tracing off");
            has_ray_query_ = false;
        } else {
            VkPhysicalDeviceAccelerationStructurePropertiesKHR as_props{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
            VkPhysicalDeviceProperties2 props2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
            props2.pNext = &as_props;
            vkGetPhysicalDeviceProperties2(physical_device_, &props2);
            accel_scratch_align_ = std::max(as_props.minAccelerationStructureScratchOffsetAlignment, 1u);
            MLR_LOGI(kTag, "Ray query: maxPrimitiveCount=%llu maxInstanceCount=%llu scratch alignment=%u",
                     static_cast<unsigned long long>(as_props.maxPrimitiveCount),
                     static_cast<unsigned long long>(as_props.maxInstanceCount), accel_scratch_align_);
        }
    }

    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.queueFamilyIndex = graphics_qf_;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    vkCreateCommandPool(device_, &cpci, nullptr, &command_pool_);

    VkPipelineCacheCreateInfo pcci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    vkCreatePipelineCache(device_, &pcci, nullptr, &pipeline_cache_);

    if (suballoc_requested_) {
        allocator_ = std::make_unique<GpuAllocator>(*this);
        allocator_->start();
    } else {
        MLR_LOGI(kTag, "GPU allocator (M1): off - every buffer and image gets an allocation of its own (launcher A/B "
                 "switch \"Old memory allocation\")");
    }

    if (surface_ != VK_NULL_HANDLE) {
        if (!create_swapchain(window, width, height)) {
            return false;
        }
    }
    return true;
}

bool VkContext::create_swapchain(ANativeWindow* /*window*/, uint32_t width, uint32_t height) {
    if (surface_ == VK_NULL_HANDLE || device_ == VK_NULL_HANDLE) return false;
    // The swapchain this one replaces (recreate_swapchain: OUT_OF_DATE, a resize, a rotation) is named as oldSwapchain
    // and destroyed only once the new one exists: Android refuses a second swapchain on a window that still has one
    // unless it names it (VK_ERROR_NATIVE_WINDOW_IN_USE_KHR), and hands the window's buffers over from the old one.
    // vkCreateSwapchainKHR retires the old swapchain even when it fails, so every failure below drops it as well: the
    // caller is left without a swapchain, as when the old one was destroyed first. Callers guarantee the device is
    // idle (no GPU work on the old images). replace_surface destroys the old swapchain itself (another surface).
    VkSwapchainKHR old_swapchain = swapchain_;
    const bool replacing = old_swapchain != VK_NULL_HANDLE;
    std::vector<VkImageView> old_views;
    old_views.swap(swapchain_views_);
    swapchain_images_.clear();
    swapchain_ = VK_NULL_HANDLE;
    auto drop_old = [&] {
        for (VkImageView iv : old_views) {
            if (iv != VK_NULL_HANDLE) vkDestroyImageView(device_, iv, nullptr);
        }
        old_views.clear();
        if (old_swapchain != VK_NULL_HANDLE) vkDestroySwapchainKHR(device_, old_swapchain, nullptr);
        old_swapchain = VK_NULL_HANDLE;
        // Timings of the old swapchain's presents are gone with it: the next interval starts afresh.
        dt_last_id_ = 0;
        dt_last_actual_ns_ = 0;
    };

    VkSurfaceCapabilitiesKHR caps{};
    const VkResult caps_res = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_device_, surface_, &caps);
    if (caps_res != VK_SUCCESS) {
        MLR_LOGE(kTag, "create_swapchain: vkGetPhysicalDeviceSurfaceCapabilitiesKHR failed: %s (%d)%s",
                 result_name(caps_res), static_cast<int>(caps_res),
                 caps_res == VK_ERROR_SURFACE_LOST_KHR ? ": the Android window behind the surface is gone" : "");
        drop_old();
        return false;
    }

    uint32_t fmt_cnt = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device_, surface_, &fmt_cnt, nullptr);
    std::vector<VkSurfaceFormatKHR> fmts(fmt_cnt);
    vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device_, surface_, &fmt_cnt, fmts.data());
    fmts.resize(fmt_cnt);
    if (fmts.empty()) {
        MLR_LOGE(kTag, "create_swapchain: surface reports no formats (surface lost?)");
        drop_old();
        return false;
    }
    if (!surface_formats_logged_) {
        // Evidence for HDR output: which format / color space pairs the surface offers (HDR10_ST2084 = 1000104008 with
        // A2B10G10R10 = 64, EXTENDED_SRGB_LINEAR = 1000104002 with R16G16B16A16_SFLOAT = 97, ...).
        surface_formats_logged_ = true;
        std::string list;
        for (const auto& sf : fmts) {
            char item[48];
            std::snprintf(item, sizeof(item), "%s%d/%d", list.empty() ? "" : " ", static_cast<int>(sf.format),
                          static_cast<int>(sf.colorSpace));
            list += item;
        }
        MLR_LOGI(kTag, "Surface formats (VkFormat/VkColorSpaceKHR, %zu, swapchain colorspace ext %s): %s", fmts.size(),
                 has_swapchain_colorspace_ ? "on" : "off", list.c_str());
    }
    VkSurfaceFormatKHR chosen = fmts[0];
    for (const auto& sf : fmts) {
        // SRGB_NONLINEAR only: with VK_EXT_swapchain_colorspace the same 8-bit formats are also listed with other
        // color spaces (Display P3, ...), which would change the picture.
        if ((sf.format == VK_FORMAT_B8G8R8A8_UNORM || sf.format == VK_FORMAT_R8G8B8A8_UNORM) &&
            sf.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            chosen = sf;
            break;
        }
    }
    // HDR output: HDR10 (A2B10G10R10 + SMPTE ST 2084 PQ, BT.2020). Android composes it as an HDR layer (dataspace
    // BT2020_PQ) and switches the panel into HDR on its own; an extended-sRGB RGBA16F layer would also need the
    // window's HDR headroom (SurfaceControl / Window API 34+), which the runtime cannot set.
    bool hdr10 = false;
    for (const auto& sf : fmts) {
        hdr10 = hdr10 || (sf.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 && sf.colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT);
    }
    hdr10_surface_.store(hdr10, std::memory_order_release);
    const bool hdr_out = hdr10 && want_hdr_.load(std::memory_order_acquire);
    if (hdr_out) chosen = {VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT};
    swapchain_format_ = chosen.format;

    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX) {
        extent.width = std::clamp(width, caps.minImageExtent.width, caps.maxImageExtent.width);
        extent.height = std::clamp(height, caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    // Kept for the SDR retries below (create_swapchain again): they must ask for the same size.
    const VkExtent2D forced_req = forced_extent_;
    if (forced_extent_.width != 0 && forced_extent_.height != 0) {
        // The size the Android surface was just given (recreate_swapchain(w, h)). currentExtent lags behind
        // SurfaceHolder's size change: in log 222855 a swapchain rebuilt right after "surface resized to 1280x720"
        // still came out 2560x1440, and the next resize got the size of the one before.
        if (forced_extent_.width != extent.width || forced_extent_.height != extent.height) {
            MLR_LOGI(kTag, "Swapchain: surface reports %ux%u, using the requested %ux%u", extent.width, extent.height,
                     forced_extent_.width, forced_extent_.height);
        }
        extent.width = std::clamp(forced_extent_.width, caps.minImageExtent.width, caps.maxImageExtent.width);
        extent.height = std::clamp(forced_extent_.height, caps.minImageExtent.height, caps.maxImageExtent.height);
        forced_extent_ = {0, 0};
    }
    swapchain_extent_ = extent;

    // Pre-rotation. Android reports currentExtent in the CURRENT (landscape) orientation, while currentTransform is
    // the rotation from the panel's natural (portrait) orientation. With preTransform IDENTITY (up to 0.1.171) the
    // compositor turned every frame: measured with `dumpsys SurfaceFlinger` on the target phone the game layer was
    // "Comp Type CLIENT, Transform ROT_90", i.e. SurfaceFlinger composed the whole screen on the GPU every frame,
    // outside our own GPU time. With preTransform = currentTransform the images are portrait-sized and hold the
    // picture already turned (the present pass draws it so: metal_runtime_present.inl), and the display controller can
    // scan the buffer out as it is.
    VkExtent2D image_extent = extent;
    uint32_t rotation = 0;
    const VkSurfaceTransformFlagBitsKHR cur = caps.currentTransform;
    if (prerotate_ && (caps.supportedTransforms & cur) &&
        (cur == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR || cur == VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR ||
         cur == VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR)) {
        rotation = cur == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR ? 1 : cur == VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR ? 2 : 3;
        if (rotation != 2) image_extent = {extent.height, extent.width};
        if (image_extent.width < caps.minImageExtent.width || image_extent.width > caps.maxImageExtent.width ||
            image_extent.height < caps.minImageExtent.height || image_extent.height > caps.maxImageExtent.height) {
            MLR_LOGW(kTag, "Swapchain pre-rotation off: %ux%u outside the surface's image extent range %ux%u..%ux%u",
                     image_extent.width, image_extent.height, caps.minImageExtent.width, caps.minImageExtent.height,
                     caps.maxImageExtent.width, caps.maxImageExtent.height);
            image_extent = extent;
            rotation = 0;
        }
    }
    swapchain_image_extent_ = image_extent;
    swapchain_rotation_ = rotation;
    swapchain_created_for_ = cur;
    rotation_stale_.store(false, std::memory_order_relaxed);

    // extra_swapchain_images_: frame generation presents two or three images per game frame, and each of them is
    // held from its acquire until the display took it.
    uint32_t img_cnt = std::max(caps.minImageCount, 2u) + extra_swapchain_images_;
    if (caps.maxImageCount > 0) img_cnt = std::min(img_cnt, caps.maxImageCount);

    VkSwapchainCreateInfoKHR swci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    swci.surface = surface_;
    swci.minImageCount = img_cnt;
    swci.imageFormat = chosen.format;
    swci.imageColorSpace = chosen.colorSpace;
    swci.imageExtent = image_extent;
    swci.imageArrayLayers = 1;
    swci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    // TRANSFER_SRC lets the present-brightness diagnostic (metal_runtime flash_probe) read a few pixels back.
    swapchain_readable_ = (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
    if (swapchain_readable_) swci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    // Framebuffer fetch in a pass into the drawable (metal runtime kFetchSet): its color attachment is also an input
    // attachment.
    swapchain_input_attachment_ = (caps.supportedUsageFlags & VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT) != 0;
    if (swapchain_input_attachment_) swci.imageUsage |= VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
    swci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    // Without pre-rotation: IDENTITY lets the compositor do the rotation; present then returns VK_SUBOPTIMAL_KHR on
    // Android 10+, which acquire/present treat as success.
    swci.preTransform = rotation != 0 ? cur
                        : (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
                            ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
                            : caps.currentTransform;
    swapchain_pre_transform_ = swci.preTransform;
    // A CAMetalLayer is opaque by default: the game's alpha (its swap passes clear to (0,0,0,0)) must never let the
    // compositor show what is behind the surface. OPAQUE says so explicitly; INHERIT left it to the SurfaceView's
    // format.
    swci.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
                              ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                              : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    // FIFO waits for the display's refresh: with the game's FSR 3 frame generation two images per game frame then
    // cap the game at half the refresh rate (60 Hz panel -> 30 game fps, 120 Hz -> 60). Unlocked: MAILBOX / IMMEDIATE.
    VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;
    if (present_unlocked_) {
        uint32_t pm_n = 0;
        vkGetPhysicalDeviceSurfacePresentModesKHR(physical_device_, surface_, &pm_n, nullptr);
        std::vector<VkPresentModeKHR> pms(pm_n);
        if (pm_n) vkGetPhysicalDeviceSurfacePresentModesKHR(physical_device_, surface_, &pm_n, pms.data());
        auto has = [&](VkPresentModeKHR m) { return std::find(pms.begin(), pms.end(), m) != pms.end(); };
        if (has(VK_PRESENT_MODE_MAILBOX_KHR)) {
            present_mode = VK_PRESENT_MODE_MAILBOX_KHR;
        } else if (has(VK_PRESENT_MODE_IMMEDIATE_KHR)) {
            present_mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
        }
        std::string list;
        for (VkPresentModeKHR m : pms) list += (list.empty() ? "" : " ") + std::to_string(static_cast<int>(m));
        MLR_LOGI(kTag, "Swapchain present mode: refresh-rate cap unlocked -> %s (surface offers modes: %s; 0 IMMEDIATE, "
                 "1 MAILBOX, 2 FIFO, 3 FIFO_RELAXED)",
                 present_mode == VK_PRESENT_MODE_MAILBOX_KHR     ? "MAILBOX"
                 : present_mode == VK_PRESENT_MODE_IMMEDIATE_KHR ? "IMMEDIATE"
                                                                 : "FIFO (no other mode offered)",
                 list.c_str());
    }
    swci.presentMode = present_mode;
    present_mode_ = present_mode;
    swci.clipped = VK_TRUE;
    swci.oldSwapchain = old_swapchain;

    const VkResult sc_res = vkCreateSwapchainKHR(device_, &swci, nullptr, &swapchain_);
    drop_old();  // retired by the call whatever it returned; the new one (if any) owns the window now
    if (sc_res != VK_SUCCESS) {
        swapchain_ = VK_NULL_HANDLE;
        MLR_LOGE(kTag, "vkCreateSwapchainKHR failed: %s (%d)%s%s", result_name(sc_res), static_cast<int>(sc_res),
                 replacing ? ", the previous swapchain is gone too" : "",
                 hdr_out ? " (HDR10 swapchain: HDR output off, retrying SDR)" : "");
        hdr_active_.store(false, std::memory_order_release);
        if (hdr_out && sc_res != VK_ERROR_SURFACE_LOST_KHR) {
            want_hdr_.store(false, std::memory_order_release);
            forced_extent_ = forced_req;  // cleared above: the retry would fall back to the surface's lagging size
            return create_swapchain(nullptr, width, height);
        }
        return false;
    }
#ifdef __ANDROID__
    if (hdr_out) {
        // HDR10 only when the platform took it: the Android loader gives the window the dataspace of the color space
        // at vkCreateSwapchainKHR (BT2020_PQ for HDR10_ST2084). A window left with an SDR dataspace would show the PQ
        // code values as SDR - a pale, washed-out picture. Transfer field (bits 22-26) 7 = SMPTE ST 2084.
        // ANativeWindow_getBuffersDataSpace lives in libnativewindow (NDK, API 28), which the runtime does not link.
        using GetDataSpace = int32_t (*)(ANativeWindow*);
        static const GetDataSpace s_get_ds = [] {
            void* lib = dlopen("libnativewindow.so", RTLD_NOW | RTLD_NOLOAD);
            if (!lib) lib = dlopen("libnativewindow.so", RTLD_NOW);
            return lib ? reinterpret_cast<GetDataSpace>(dlsym(lib, "ANativeWindow_getBuffersDataSpace")) : nullptr;
        }();
        const int32_t ds = (window_ && s_get_ds) ? s_get_ds(window_) : -1;
        const bool pq_ds = ds >= 0 && ((static_cast<uint32_t>(ds) >> 22) & 0x1Fu) == 7u;
        if (!pq_ds) {
            MLR_LOGW(kTag, "HDR output: the HDR10 swapchain's window has dataspace 0x%x%s, not ST 2084 PQ: the compositor "
                     "would show the frame as SDR. HDR output off, swapchain recreated as SDR", static_cast<unsigned>(ds),
                     !window_ ? " (no window known)" : !s_get_ds ? " (ANativeWindow_getBuffersDataSpace not found)" : "");
            hdr_active_.store(false, std::memory_order_release);
            hdr_refused_.store(true, std::memory_order_release);
            want_hdr_.store(false, std::memory_order_release);
            forced_extent_ = forced_req;  // the same size as this attempt
            return create_swapchain(nullptr, width, height);  // this swapchain becomes the old one and is dropped
        }
        MLR_LOGI(kTag, "HDR output: window dataspace 0x%x (ST 2084 PQ) confirmed by the platform", static_cast<unsigned>(ds));
    }
#endif
    hdr_active_.store(hdr_out, std::memory_order_release);
    MLR_LOGI(kTag, "Swapchain: %ux%u VkFormat %d, color space %d (%s), %u images requested, compositeAlpha %s "
             "(supported 0x%x), readable %d%s", extent.width, extent.height, static_cast<int>(chosen.format),
             static_cast<int>(chosen.colorSpace), hdr_out ? "HDR10 PQ BT.2020: HDR output" : "SDR", img_cnt,
             swci.compositeAlpha == VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR ? "OPAQUE" : "INHERIT",
             static_cast<unsigned>(caps.supportedCompositeAlpha), swapchain_readable_ ? 1 : 0,
             replacing ? ", replaces the previous swapchain (oldSwapchain)" : "");
    if (hdr_out && has_hdr_metadata_ && set_hdr_metadata_) {
        // The panel's own luminances (Display.getHdrCapabilities) as the content's mastering display: the picture is
        // made for this screen, so the compositor has nothing to tone-map. Primaries: BT.2020, D65 white.
        VkHdrMetadataEXT md{VK_STRUCTURE_TYPE_HDR_METADATA_EXT};
        md.displayPrimaryRed = {0.708f, 0.292f};
        md.displayPrimaryGreen = {0.170f, 0.797f};
        md.displayPrimaryBlue = {0.131f, 0.046f};
        md.whitePoint = {0.3127f, 0.3290f};
        md.maxLuminance = hdr_max_nits_ > 0.0f ? hdr_max_nits_ : 1000.0f;
        md.minLuminance = hdr_min_nits_;
        md.maxContentLightLevel = md.maxLuminance;
        md.maxFrameAverageLightLevel = hdr_max_avg_nits_ > 0.0f ? hdr_max_avg_nits_ : md.maxLuminance;
        set_hdr_metadata_(device_, 1, &swapchain_, &md);
        MLR_LOGI(kTag, "HDR metadata (vkSetHdrMetadataEXT): max %.0f nits, min %.3f, MaxCLL %.0f, MaxFALL %.0f, BT.2020 D65",
                 static_cast<double>(md.maxLuminance), static_cast<double>(md.minLuminance),
                 static_cast<double>(md.maxContentLightLevel), static_cast<double>(md.maxFrameAverageLightLevel));
    } else if (hdr_out) {
        MLR_LOGW(kTag, "HDR10 swapchain without metadata (VK_EXT_hdr_metadata %s)", has_hdr_metadata_ ? "has no entry point" : "not enabled");
    }

    // Any failure from here on leaves no swapchain (destroy_swapchain): a half-made one would hand out images
    // without views.
    uint32_t sc_cnt = 0;
    VkResult img_res = vkGetSwapchainImagesKHR(device_, swapchain_, &sc_cnt, nullptr);
    if (img_res == VK_SUCCESS) {
        swapchain_images_.resize(sc_cnt);
        img_res = vkGetSwapchainImagesKHR(device_, swapchain_, &sc_cnt, swapchain_images_.data());
        swapchain_images_.resize(sc_cnt);
    }
    if (img_res != VK_SUCCESS || sc_cnt == 0) {
        MLR_LOGE(kTag, "create_swapchain: vkGetSwapchainImagesKHR failed: %s (%d), %u images", result_name(img_res),
                 static_cast<int>(img_res), sc_cnt);
        destroy_swapchain();
        return false;
    }
    swapchain_views_.assign(sc_cnt, VK_NULL_HANDLE);
    for (uint32_t i = 0; i < sc_cnt; ++i) {
        VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        ivci.image = swapchain_images_[i];
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = swapchain_format_;
        ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        const VkResult view_res = vkCreateImageView(device_, &ivci, nullptr, &swapchain_views_[i]);
        if (view_res != VK_SUCCESS) {
            swapchain_views_[i] = VK_NULL_HANDLE;
            MLR_LOGE(kTag, "create_swapchain: vkCreateImageView failed for swapchain image %u of %u: %s (%d)", i, sc_cnt,
                     result_name(view_res), static_cast<int>(view_res));
            destroy_swapchain();
            return false;
        }
    }
    MLR_LOGI(kTag, "Swapchain created: %ux%u, fmt=%d, images=%u, currentTransform=0x%x preTransform=0x%x, "
             "pre-rotation %s (images %ux%u)", extent.width, extent.height, static_cast<int>(swapchain_format_), sc_cnt,
             static_cast<unsigned>(caps.currentTransform), static_cast<unsigned>(swci.preTransform),
             rotation == 0 ? (prerotate_ ? "not needed" : "off (marker)")
                           : rotation == 1 ? "90" : rotation == 2 ? "180" : "270",
             image_extent.width, image_extent.height);
    return true;
}

void VkContext::destroy_swapchain() {
    if (device_ == VK_NULL_HANDLE) return;
    for (auto iv : swapchain_views_) {
        if (iv != VK_NULL_HANDLE) vkDestroyImageView(device_, iv, nullptr);
    }
    swapchain_views_.clear();
    swapchain_images_.clear();
    if (swapchain_ != VK_NULL_HANDLE) {
        vkDestroySwapchainKHR(device_, swapchain_, nullptr);
        swapchain_ = VK_NULL_HANDLE;
    }
    // Timings of the old swapchain's presents are gone with it: the next interval starts afresh.
    dt_last_id_ = 0;
    dt_last_actual_ns_ = 0;
}

void VkContext::shutdown() {
    if (device_ != VK_NULL_HANDLE) {
        {
            std::lock_guard lock(queue_mtx_);
            vkDeviceWaitIdle(device_);
        }
        destroy_swapchain();
        if (allocator_) {
            // Its blocks go with the device; resources still bound to them are not destroyed after this (device_ is
            // null for destroy_buffer / destroy_image).
            allocator_->shutdown();
            allocator_.reset();
        }
        if (pipeline_cache_ != VK_NULL_HANDLE) {
            vkDestroyPipelineCache(device_, pipeline_cache_, nullptr);
            pipeline_cache_ = VK_NULL_HANDLE;
        }
        if (command_pool_ != VK_NULL_HANDLE) {
            vkDestroyCommandPool(device_, command_pool_, nullptr);
            command_pool_ = VK_NULL_HANDLE;
        }
        vkDestroyDevice(device_, nullptr);
        device_ = VK_NULL_HANDLE;
    }
    if (surface_ != VK_NULL_HANDLE && instance_ != VK_NULL_HANDLE) {
        vkDestroySurfaceKHR(instance_, surface_, nullptr);
        surface_ = VK_NULL_HANDLE;
    }
    if (instance_ != VK_NULL_HANDLE) {
        if (val_messenger_ != VK_NULL_HANDLE) {
            if (auto destroy = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
                    vkGetInstanceProcAddr(instance_, "vkDestroyDebugUtilsMessengerEXT"))) {
                destroy(instance_, val_messenger_, nullptr);
            }
            val_messenger_ = VK_NULL_HANDLE;
        }
        vkDestroyInstance(instance_, nullptr);
        instance_ = VK_NULL_HANDLE;
    }
}

namespace {
// Validation messages: each message id is logged in full its first 3 times, then at powers of two with its count, so
// a hazard repeated every frame does not drown the log. Synchronization hazards are what this run is for.
std::mutex g_val_mtx;
std::unordered_map<int32_t, uint64_t> g_val_counts;
VKAPI_ATTR VkBool32 VKAPI_CALL validation_message(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                                  VkDebugUtilsMessageTypeFlagsEXT /*types*/,
                                                  const VkDebugUtilsMessengerCallbackDataEXT* data, void* /*user*/) {
    if (!data) return VK_FALSE;
    uint64_t n = 0;
    {
        std::lock_guard lock(g_val_mtx);
        n = ++g_val_counts[data->messageIdNumber];
    }
    if (n > 3 && (n & (n - 1)) != 0) return VK_FALSE;
    const char* msg = data->pMessage ? data->pMessage : "";
    const bool err = severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    if (err) {
        MLR_LOGE("MLR_VKVAL", "[%s x%llu] %.1800s", data->pMessageIdName ? data->pMessageIdName : "?",
                 static_cast<unsigned long long>(n), msg);
    } else {
        MLR_LOGW("MLR_VKVAL", "[%s x%llu] %.1800s", data->pMessageIdName ? data->pMessageIdName : "?",
                 static_cast<unsigned long long>(n), msg);
    }
    return VK_FALSE;
}
}  // namespace

void VkContext::install_validation_messenger() {
    if (!validation_ || instance_ == VK_NULL_HANDLE) return;
    auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
        vkGetInstanceProcAddr(instance_, "vkCreateDebugUtilsMessengerEXT"));
    if (!create) {
        MLR_LOGE(kTag, "Validation: vkCreateDebugUtilsMessengerEXT missing; messages go to logcat only");
        return;
    }
    VkDebugUtilsMessengerCreateInfoEXT ci{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
    ci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    ci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT;
    ci.pfnUserCallback = validation_message;
    const VkResult r = create(instance_, &ci, nullptr, &val_messenger_);
    MLR_LOGW(kTag, "Validation messenger: %s (%d)", r == VK_SUCCESS ? "installed" : "FAILED", static_cast<int>(r));
}

bool VkContext::acquire_next_image(uint32_t& out_image_idx, VkSemaphore signal_sem, VkResult* out_result,
                                   uint64_t timeout_ns) {
    if (swapchain_ == VK_NULL_HANDLE) {
        if (out_result) *out_result = VK_ERROR_OUT_OF_DATE_KHR;
        return false;
    }
    // SUBOPTIMAL still returns a usable image (and signals the semaphore). With a finite timeout VK_TIMEOUT /
    // VK_NOT_READY mean "no image yet": nothing was acquired and the semaphore is untouched.
    // "Forever" (UINT64_MAX, the default) is waited for in slices of kAcquireForeverSliceNs: Vulkan does not allow
    // UINT64_MAX on a surface that cannot guarantee forward progress, and a swapchain that stops handing out images is
    // then logged (note_acquire_result) instead of hanging without a word. The caller still sees one call that returns
    // with an image or an error, never VK_TIMEOUT. (The Metal runtime's callers pass short timeouts and retry.)
    const bool forever = timeout_ns == UINT64_MAX;
    VkResult r = VK_TIMEOUT;
    for (;;) {
        r = vkAcquireNextImageKHR(device_, swapchain_, forever ? kAcquireForeverSliceNs : timeout_ns, signal_sem,
                                  VK_NULL_HANDLE, &out_image_idx);
        note_acquire_result(r);
        if (!forever || r != VK_TIMEOUT) break;
    }
    if (out_result) *out_result = r;
    if (r == VK_SUBOPTIMAL_KHR) note_suboptimal();
    return r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR;
}

void VkContext::note_suboptimal() {
    if (!prerotate_) return;
    // With pre-rotation the swapchain matches the display, so SUBOPTIMAL means the orientation changed: the phone
    // turned over (ROTATE_90 <-> ROTATE_270), or a start that stood upright turned on its side when the game had its
    // first frame (IDENTITY -> ROTATE_90: the game screen of the launcher). The picture is still right (the
    // compositor turns the rest) but composed on the GPU again: ask for a rebuild. Surface capabilities are read at
    // most twice a second. Asked from acquire and from present: Android reports the mismatch at present.
    const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
    if (now - last_transform_check_ns_.load(std::memory_order_relaxed) <= 500'000'000LL) return;
    last_transform_check_ns_.store(now, std::memory_order_relaxed);
    VkSurfaceCapabilitiesKHR caps{};
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_device_, surface_, &caps) == VK_SUCCESS &&
        caps.currentTransform != swapchain_pre_transform_ &&
        // A swapchain built while the display already had this orientation (pre-rotation not possible for it):
        // rebuilding would give the same swapchain again.
        caps.currentTransform != swapchain_created_for_ &&
        !rotation_stale_.exchange(true, std::memory_order_acq_rel)) {
        MLR_LOGI(kTag, "Display orientation changed (currentTransform 0x%x, swapchain preTransform 0x%x): "
                 "swapchain rebuild requested", static_cast<unsigned>(caps.currentTransform),
                 static_cast<unsigned>(swapchain_pre_transform_));
    }
}

bool VkContext::recreate_swapchain(uint32_t width, uint32_t height) {
    if (surface_ == VK_NULL_HANDLE) return false;
    forced_extent_ = {width, height};  // (0, 0): the size the surface reports
    return create_swapchain(nullptr, swapchain_extent_.width ? swapchain_extent_.width : 1920,
                            swapchain_extent_.height ? swapchain_extent_.height : 1080);
}

bool VkContext::replace_surface(ANativeWindow* window) {
#ifdef __ANDROID__
    if (!window || instance_ == VK_NULL_HANDLE || device_ == VK_NULL_HANDLE) return false;
    destroy_swapchain();
    if (surface_ != VK_NULL_HANDLE) {
        vkDestroySurfaceKHR(instance_, surface_, nullptr);
        surface_ = VK_NULL_HANDLE;
    }
    VkAndroidSurfaceCreateInfoKHR sci{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};
    sci.window = window;
    window_ = window;  // its dataspace is read back after an HDR10 swapchain (create_swapchain)
    if (vkCreateAndroidSurfaceKHR(instance_, &sci, nullptr, &surface_) != VK_SUCCESS) {
        MLR_LOGE(kTag, "replace_surface: vkCreateAndroidSurfaceKHR failed");
        surface_ = VK_NULL_HANDLE;
        return false;
    }
    VkBool32 supported = VK_FALSE;
    vkGetPhysicalDeviceSurfaceSupportKHR(physical_device_, graphics_qf_, surface_, &supported);
    if (!supported) MLR_LOGW(kTag, "replace_surface: queue family %u reports no present support", graphics_qf_);
    return create_swapchain(window, swapchain_extent_.width ? swapchain_extent_.width : 1920,
                            swapchain_extent_.height ? swapchain_extent_.height : 1080);
#else
    if (!window || instance_ == VK_NULL_HANDLE || device_ == VK_NULL_HANDLE) return false;
    destroy_swapchain();
    if (surface_ != VK_NULL_HANDLE) {
        vkDestroySurfaceKHR(instance_, surface_, nullptr);
        surface_ = VK_NULL_HANDLE;
    }
    window_ = window;
    if (!create_xcb_surface(instance_, window, &surface_)) return false;
    return create_swapchain(window, swapchain_extent_.width ? swapchain_extent_.width : 1920,
                            swapchain_extent_.height ? swapchain_extent_.height : 1080);
#endif
}

bool VkContext::present(uint32_t image_idx, VkSemaphore wait_sem, VkResult* out_result) {
    if (swapchain_ == VK_NULL_HANDLE) {
        if (out_result) *out_result = VK_ERROR_OUT_OF_DATE_KHR;
        return false;
    }
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    if (wait_sem != VK_NULL_HANDLE) {
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &wait_sem;
    }
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain_;
    pi.pImageIndices = &image_idx;
    // Every present carries an id (no desired time: the pacer decides when to call), so its time on screen can be
    // read back afterwards.
    VkPresentTimeGOOGLE ptime{0, 0};
    VkPresentTimesInfoGOOGLE ptimes{VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE};
    const int64_t call_ns = steady_ns();
    if (has_display_timing_) {
        ptime.presentID = ++dt_present_id_;
        if (ptime.presentID == 0) ptime.presentID = ++dt_present_id_;  // 0 after a wrap-around: not a valid id here
        ptimes.swapchainCount = 1;
        ptimes.pTimes = &ptime;
        pi.pNext = &ptimes;
        dt_calls_[ptime.presentID % kDtCalls] = {ptime.presentID, call_ns};
    }
    const VkResult r = vkQueuePresentKHR(graphics_queue_, &pi);  // caller holds queue_mtx_
    gpu_turbo_note_present();  // GPU Turbo MAX CLOCK holds the clock only while frames are shown
    if (out_result) *out_result = r;
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_ERROR_SURFACE_LOST_KHR) log_swapchain_error("present", r);
    if (r == VK_SUBOPTIMAL_KHR) note_suboptimal();
    if (has_display_timing_ && (ptime.presentID % 8) == 0) collect_display_timing_locked(call_ns);
    return r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR;
}

// Acquire results, for the log: a run of VK_TIMEOUT / VK_NOT_READY with no image in between (the callers retry
// short timeouts back to back while they wait) is reported once it lasts kAcquireStallLogNs, then at every doubling,
// and its end once it had been reported. A pause of more than kAcquireStallGapNs between two attempts (nobody was
// waiting) starts a new run. The fields are atomics: acquires come from the presenting and the pacer thread.
void VkContext::note_acquire_result(VkResult r) {
    const int64_t now = steady_ns();
    const int64_t last = acquire_last_try_ns_.exchange(now, std::memory_order_relaxed);
    if (r == VK_TIMEOUT || r == VK_NOT_READY) {
        int64_t since = acquire_wait_since_ns_.load(std::memory_order_relaxed);
        if (since == 0 || now - last > kAcquireStallGapNs) {
            acquire_wait_since_ns_.store(now, std::memory_order_relaxed);
            acquire_wait_next_log_ns_.store(kAcquireStallLogNs, std::memory_order_relaxed);
            return;
        }
        const int64_t waited = now - since;
        const int64_t next = acquire_wait_next_log_ns_.load(std::memory_order_relaxed);
        if (waited >= next) {
            acquire_wait_next_log_ns_.store(next * 2, std::memory_order_relaxed);
            MLR_LOGW(kTag, "Swapchain: no image acquired for %.1f s (every attempt %s): still trying",
                     static_cast<double>(waited) / 1e9, result_name(r));
        }
        return;
    }
    const int64_t since = acquire_wait_since_ns_.exchange(0, std::memory_order_relaxed);
    if (since != 0 && acquire_wait_next_log_ns_.load(std::memory_order_relaxed) > kAcquireStallLogNs) {
        MLR_LOGI(kTag, "Swapchain: the wait for an image ended after %.1f s: %s (%d)",
                 static_cast<double>(now - since) / 1e9, result_name(r), static_cast<int>(r));
    }
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_ERROR_SURFACE_LOST_KHR) log_swapchain_error("acquire", r);
}

// VK_ERROR_OUT_OF_DATE_KHR / VK_ERROR_SURFACE_LOST_KHR from an acquire or a present: what it means, the first three
// times of each and then at every power of two (the callers meet it every frame until they rebuild or the surface
// is replaced).
void VkContext::log_swapchain_error(const char* op, VkResult r) {
    const bool out_of_date = r == VK_ERROR_OUT_OF_DATE_KHR;
    std::atomic<uint64_t>& count = out_of_date ? swapchain_out_of_date_ : swapchain_surface_lost_;
    const uint64_t n = count.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n > 3 && (n & (n - 1)) != 0) return;
    if (out_of_date) {
        MLR_LOGW(kTag, "Swapchain %s: VK_ERROR_OUT_OF_DATE_KHR (x%llu): the surface no longer matches the swapchain "
                 "(size or orientation); it must be rebuilt (recreate_swapchain)", op, static_cast<unsigned long long>(n));
    } else {
        MLR_LOGW(kTag, "Swapchain %s: VK_ERROR_SURFACE_LOST_KHR (x%llu): the Android window behind the surface is gone; "
                 "nothing can be presented until a new window replaces it (replace_surface)", op,
                 static_cast<unsigned long long>(n));
    }
}

int64_t VkContext::steady_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000LL + ts.tv_nsec;
}

void VkContext::note_alloc_call(AllocKind kind, uint64_t bytes, uint32_t mem_type, int64_t t0, int64_t t1,
                                bool is_free) {
    const uint64_t d = t1 > t0 ? static_cast<uint64_t>(t1 - t0) : 0;
    const int k = kind < kAllocKinds ? kind : kAllocBlock;
    if (!t_background_alloc) alloc_busy_ns_.fetch_add(d, std::memory_order_relaxed);
    std::lock_guard lk(alloc_stats_mtx_);
    AllocWindow& w = alloc_win_;
    if (t_background_alloc) {
        ++w.bg_n;
        w.bg_ns += d;
    }
    if (is_free) {
        ++w.free_n[k];
        w.free_ns[k] += d;
        w.free_max_ns = std::max(w.free_max_ns, d);
    } else {
        ++w.n[k];
        w.ns[k] += d;
        w.bytes[k] += bytes;
        w.max_ns = std::max(w.max_ns, d);
        static constexpr uint64_t kTimeEdges[kAllocTimeBuckets - 1] = {100'000, 500'000, 2'000'000, 8'000'000,
                                                                       32'000'000};
        int tb = 0;
        while (tb < kAllocTimeBuckets - 1 && d >= kTimeEdges[tb]) ++tb;
        ++w.time_hist[tb];
        static constexpr uint64_t kSizeEdges[kAllocSizeBuckets - 1] = {64ULL << 10, 1ULL << 20, 4ULL << 20,
                                                                       16ULL << 20, 64ULL << 20};
        int sb = 0;
        while (sb < kAllocSizeBuckets - 1 && bytes >= kSizeEdges[sb]) ++sb;
        ++w.size_hist[sb];
        w.size_ns[sb] += d;
    }
    if (d < 2'000'000) return;
    AllocSlow s;
    s.end_ns = t1;
    s.us = static_cast<uint32_t>(std::min<uint64_t>(d / 1000, UINT32_MAX));
    s.bytes = bytes;
    s.kind = static_cast<uint8_t>(k);
    s.mem_type = static_cast<uint8_t>(std::min<uint32_t>(mem_type, 255));
    s.is_free = is_free;
#ifdef __ANDROID__
    s.tid = static_cast<int>(gettid());
#endif
    if (w.slow.size() < kAllocSlowKept) {
        w.slow.push_back(s);
        return;
    }
    // Keep the longest: replace the shortest kept one.
    size_t lo = 0;
    for (size_t i = 1; i < w.slow.size(); ++i) {
        if (w.slow[i].us < w.slow[lo].us) lo = i;
    }
    if (w.slow[lo].us < s.us) w.slow[lo] = s;
}

VkContext::AllocWindow VkContext::take_alloc_window() {
    std::lock_guard lk(alloc_stats_mtx_);
    AllocWindow w = std::move(alloc_win_);
    alloc_win_ = AllocWindow{};
    return w;
}

VkResult VkContext::alloc_memory(const VkMemoryAllocateInfo& mai, VkDeviceMemory& out, AllocKind kind) {
    const int64_t t0 = steady_ns();
    const VkResult r = vkAllocateMemory(device_, &mai, nullptr, &out);
    note_alloc_call(kind, mai.allocationSize, mai.memoryTypeIndex, t0, steady_ns(), false);
    return r;
}

void VkContext::free_memory(VkDeviceMemory mem, VkDeviceSize bytes, AllocKind kind) {
    const int64_t t0 = steady_ns();
    vkFreeMemory(device_, mem, nullptr);
    note_alloc_call(kind, bytes, 255, t0, steady_ns(), true);
}

// Reads back when the last presents reached the screen (VK_GOOGLE_display_timing; on Android the times are
// CLOCK_MONOTONIC, the clock of steady_ns) and logs a summary every 10 s: the interval between consecutive frames on
// screen in refreshes of the swapchain's own refresh cycle, how long a present took from its call to the screen,
// and how many frames were shown later than the compositor could have shown them. Caller holds queue_mtx_.
void VkContext::collect_display_timing_locked(int64_t now) {
    if (swapchain_ == VK_NULL_HANDLE) return;
    if (dt_win_start_ns_ == 0 || now - dt_refresh_checked_ns_ > 2'000'000'000LL) {
        dt_refresh_checked_ns_ = now;
        VkRefreshCycleDurationGOOGLE rc{};
        if (get_refresh_cycle_(device_, swapchain_, &rc) == VK_SUCCESS && rc.refreshDuration > 0) {
            const int64_t prev = refresh_cycle_ns_.exchange(static_cast<int64_t>(rc.refreshDuration),
                                                            std::memory_order_relaxed);
            const int64_t d = static_cast<int64_t>(rc.refreshDuration) - prev;
            if (prev == 0 || d > 100'000 || d < -100'000) {
                MLR_LOGI(kTag, "Display timing: swapchain refresh cycle %.3f -> %.3f ms (%.1f Hz)",
                         static_cast<double>(prev) / 1e6, static_cast<double>(rc.refreshDuration) / 1e6,
                         1e9 / static_cast<double>(rc.refreshDuration));
            }
        }
    }
    VkPastPresentationTimingGOOGLE t[kDtCalls];
    uint32_t n = kDtCalls;
    const VkResult r = get_past_timing_(device_, swapchain_, &n, t);
    if (r != VK_SUCCESS && r != VK_INCOMPLETE) return;
    const int64_t cycle = refresh_cycle_ns_.load(std::memory_order_relaxed);
    if (dt_win_start_ns_ == 0) dt_win_start_ns_ = now;
    for (uint32_t i = 0; i < n; ++i) {
        const VkPastPresentationTimingGOOGLE& p = t[i];
        if (p.actualPresentTime == 0) continue;
        const int64_t actual = static_cast<int64_t>(p.actualPresentTime);
        ++dt_frames_;
        const DtCall& c = dt_calls_[p.presentID % kDtCalls];
        if (c.id == p.presentID && actual > c.call_ns) {
            const double ms = static_cast<double>(actual - c.call_ns) / 1e6;
            dt_lat_sum_ms_ += ms;
            dt_lat_max_ms_ = std::max(dt_lat_max_ms_, ms);
            ++dt_lat_n_;
        }
        // Later than possible: the frame was ready for an earlier refresh than the one it was shown at.
        if (cycle > 0 && p.earliestPresentTime > 0 &&
            actual - static_cast<int64_t>(p.earliestPresentTime) > cycle / 2) {
            ++dt_late_;
        }
        if (dt_last_id_ != 0 && p.presentID == dt_last_id_ + 1 && actual > dt_last_actual_ns_) {
            const int64_t iv = actual - dt_last_actual_ns_;
            const double ms = static_cast<double>(iv) / 1e6;
            dt_iv_sum_ms_ += ms;
            dt_iv_min_ms_ = dt_iv_n_ ? std::min(dt_iv_min_ms_, ms) : ms;
            dt_iv_max_ms_ = std::max(dt_iv_max_ms_, ms);
            ++dt_iv_n_;
            if (cycle > 0) {
                const int64_t k = (iv + cycle / 2) / cycle;
                ++dt_refreshes_[k <= 0 ? 0 : k >= 4 ? 4 : k];
            }
        }
        dt_last_id_ = p.presentID;
        dt_last_actual_ns_ = actual;
    }
    if (now - dt_win_start_ns_ < 10'000'000'000LL) return;
    MLR_LOGI(kTag, "Display timing %.1fs: %llu frames on screen, refresh cycle %.2f ms | between frames on screen avg "
             "%.1f min %.1f max %.1f ms; refreshes 1: %llu, 2: %llu, 3: %llu, 4+: %llu (0: %llu) | present call to screen "
             "avg %.1f max %.1f ms | shown a refresh or more after it could have been %llu",
             static_cast<double>(now - dt_win_start_ns_) / 1e9, static_cast<unsigned long long>(dt_frames_),
             static_cast<double>(cycle) / 1e6, dt_iv_n_ ? dt_iv_sum_ms_ / static_cast<double>(dt_iv_n_) : 0.0,
             dt_iv_min_ms_, dt_iv_max_ms_, static_cast<unsigned long long>(dt_refreshes_[1]),
             static_cast<unsigned long long>(dt_refreshes_[2]), static_cast<unsigned long long>(dt_refreshes_[3]),
             static_cast<unsigned long long>(dt_refreshes_[4]), static_cast<unsigned long long>(dt_refreshes_[0]),
             dt_lat_n_ ? dt_lat_sum_ms_ / static_cast<double>(dt_lat_n_) : 0.0, dt_lat_max_ms_,
             static_cast<unsigned long long>(dt_late_));
    dt_win_start_ns_ = now;
    dt_frames_ = dt_late_ = dt_iv_n_ = dt_lat_n_ = 0;
    for (auto& k : dt_refreshes_) k = 0;
    dt_iv_sum_ms_ = dt_iv_min_ms_ = dt_iv_max_ms_ = dt_lat_sum_ms_ = dt_lat_max_ms_ = 0.0;
}

bool VkContext::load_pipeline_cache(const std::string& path) {
    if (device_ == VK_NULL_HANDLE || path.empty()) return false;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        MLR_LOGI("MLR_VK", "Pipeline cache: no file at %s (cold start)", path.c_str());
        return false;
    }
    std::vector<uint8_t> data;
    std::fseek(f, 0, SEEK_END);
    long sz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (sz >= kMaxPipelineCacheFile) {
        // Until 0.1.61 this case read nothing and was logged as "truncated: 0 bytes" (log 185930: 596 MiB).
        std::fclose(f);
        MLR_LOGW("MLR_VK", "Pipeline cache %s ignored: %ld MiB, over the %ld MiB read limit (cold start)", path.c_str(),
                 sz >> 20, kMaxPipelineCacheFile >> 20);
        return false;
    }
    if (sz > 32) {
        data.resize(static_cast<size_t>(sz));
        if (std::fread(data.data(), 1, data.size(), f) != data.size()) data.clear();
    }
    std::fclose(f);
    // Header: u32 length, u32 version, u32 vendorID, u32 deviceID, u8[16] pipelineCacheUUID.
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(physical_device_, &props);
    if (data.size() < 32) {
        MLR_LOGW("MLR_VK", "Pipeline cache %s ignored (truncated: %zu bytes)", path.c_str(), data.size());
        return false;
    }
    const bool vendor_ok = std::memcmp(data.data() + 8, &props.vendorID, 4) == 0;
    const bool device_ok = std::memcmp(data.data() + 12, &props.deviceID, 4) == 0;
    const bool uuid_ok = std::memcmp(data.data() + 16, props.pipelineCacheUUID, VK_UUID_SIZE) == 0;
    if (!vendor_ok || !device_ok || !uuid_ok) {
        auto hex = [](const uint8_t* b) {
            char s[2 * VK_UUID_SIZE + 1] = {};
            for (uint32_t i = 0; i < VK_UUID_SIZE; ++i) std::snprintf(s + 2 * i, 3, "%02x", static_cast<unsigned>(b[i]));
            return std::string(s);
        };
        uint32_t fv = 0, fd = 0;
        std::memcpy(&fv, data.data() + 8, 4);
        std::memcpy(&fd, data.data() + 12, 4);
        MLR_LOGW("MLR_VK", "Pipeline cache %s ignored (%zu KiB), header mismatch:%s%s%s | file vendor 0x%x device 0x%x "
                 "uuid %s | driver vendor 0x%x device 0x%x uuid %s", path.c_str(), data.size() / 1024,
                 vendor_ok ? "" : " vendorID", device_ok ? "" : " deviceID", uuid_ok ? "" : " pipelineCacheUUID", fv, fd,
                 hex(data.data() + 16).c_str(), props.vendorID, props.deviceID, hex(props.pipelineCacheUUID).c_str());
        return false;
    }
    VkPipelineCacheCreateInfo pcci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    pcci.initialDataSize = data.size();
    pcci.pInitialData = data.data();
    VkPipelineCache cache = VK_NULL_HANDLE;
    if (vkCreatePipelineCache(device_, &pcci, nullptr, &cache) != VK_SUCCESS || cache == VK_NULL_HANDLE) {
        MLR_LOGW("MLR_VK", "Pipeline cache %s rejected by driver", path.c_str());
        return false;
    }
    if (pipeline_cache_ != VK_NULL_HANDLE) vkDestroyPipelineCache(device_, pipeline_cache_, nullptr);
    pipeline_cache_ = cache;
    size_t loaded_sz = data.size();
    vkGetPipelineCacheData(device_, pipeline_cache_, &loaded_sz, nullptr);
    last_saved_cache_size_.store(loaded_sz, std::memory_order_relaxed);
    MLR_LOGI("MLR_VK", "Pipeline cache loaded: %s (%zu KiB)", path.c_str(), data.size() / 1024);
    return true;
}

bool VkContext::save_pipeline_cache(const std::string& path) {
    if (device_ == VK_NULL_HANDLE || pipeline_cache_ == VK_NULL_HANDLE || path.empty()) return false;
    size_t sz = 0;
    if (vkGetPipelineCacheData(device_, pipeline_cache_, &sz, nullptr) != VK_SUCCESS || sz == 0) return false;
    if (sz == last_saved_cache_size_.load(std::memory_order_relaxed)) {
        return true;  // Cache binary size unchanged (all created PSOs hit existing cache entries): skip 135 MB disk write
    }
    std::vector<uint8_t> data(sz);
    if (vkGetPipelineCacheData(device_, pipeline_cache_, &sz, data.data()) != VK_SUCCESS) return false;
    data.resize(sz);
    const std::string tmp = path + ".tmp";
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) {
        MLR_LOGW("MLR_VK", "Pipeline cache: cannot write %s", tmp.c_str());
        return false;
    }
    bool ok = std::fwrite(data.data(), 1, data.size(), f) == data.size();
    ok = (std::fclose(f) == 0) && ok;
    if (!ok || std::rename(tmp.c_str(), path.c_str()) != 0) {
        MLR_LOGW("MLR_VK", "Pipeline cache: write/rename failed for %s", path.c_str());
        std::remove(tmp.c_str());
        return false;
    }
    last_saved_cache_size_.store(data.size(), std::memory_order_relaxed);
    MLR_LOGI("MLR_VK", "Pipeline cache saved: %s (%zu KiB)", path.c_str(), data.size() / 1024);
    if (data.size() >= static_cast<size_t>(kMaxPipelineCacheFile)) {
        MLR_LOGW("MLR_VK", "Pipeline cache %s is %zu MiB, over the %ld MiB read limit: the next start ignores it",
                 path.c_str(), data.size() >> 20, kMaxPipelineCacheFile >> 20);
    }
    return true;
}
uint32_t VkContext::find_memory_type(uint32_t type_filter, VkMemoryPropertyFlags props) const {
    for (uint32_t i = 0; i < mem_props_.memoryTypeCount; ++i) {
        if ((type_filter & (1u << i)) && ((mem_props_.memoryTypes[i].propertyFlags & props) == props)) {
            return i;
        }
    }
    return UINT32_MAX;
}

bool VkContext::create_buffer(
    VkDeviceSize size,
    VkBufferUsageFlags usage,
    VkMemoryPropertyFlags mem_props,
    VkAllocatedBuffer& out_buf,
    const MemoryPlacer* placer,
    MemoryReuse reuse) {
    if (size == 0) size = 16;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = size;
    bci.usage = usage | (has_bda_ ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0);
    // With ray queries any buffer of the game may be the vertex / index / transform / instance input of an
    // acceleration structure build; Metal has no usage to announce it.
    if (has_ray_query_ && !(usage & VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR)) {
        bci.usage |= VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    }
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    if (vkCreateBuffer(device_, &bci, nullptr, &out_buf.buffer) != VK_SUCCESS) return false;

    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(device_, out_buf.buffer, &req);
    // Constant buffers as UBOs (EXP): the runtime binds a buffer at its address rounded down to 256 bytes, which must
    // not fall before the buffer's start.
    if (ubo_cbuffers_ && (usage & VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT)) {
        req.alignment = std::max<VkDeviceSize>(req.alignment, 256);
    }
    uint32_t mem_type = find_memory_type(req.memoryTypeBits, mem_props);
    if (mem_type == UINT32_MAX) {
        mem_type = find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    }
    if (mem_type == UINT32_MAX) {
        vkDestroyBuffer(device_, out_buf.buffer, nullptr);
        out_buf.buffer = VK_NULL_HANDLE;
        return false;
    }

    out_buf.suballoc = 0;
    out_buf.memory_bytes = 0;
    out_buf.lazily_mapped = false;
    out_buf.host_mappable = (memory_type_flags(mem_type) & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
    if (placer && placer->place) {
        MemoryPlaceRequest pr;
        pr.handle = reinterpret_cast<uint64_t>(out_buf.buffer);
        pr.req = req;
        pr.mem_type = mem_type;
        pr.is_buffer = true;
        pr.need_map = (mem_props & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
        MemoryPlacement pl;
        if (placer->place(placer->ctx, pr, pl)) {
            if ((!pr.need_map || pl.mapped) &&
                vkBindBufferMemory(device_, out_buf.buffer, pl.memory, pl.offset) == VK_SUCCESS) {
                out_buf.memory = VK_NULL_HANDLE;  // the placer's
                out_buf.bound_memory = pl.memory;
                out_buf.bound_offset = pl.offset;
                out_buf.mem_type = mem_type;
                out_buf.size = size;
                out_buf.alloc_bytes = req.size;
                out_buf.mapped = pl.mapped;
                if (has_bda_) {
                    VkBufferDeviceAddressInfo bda_info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
                    bda_info.buffer = out_buf.buffer;
                    out_buf.device_address = vkGetBufferDeviceAddress(device_, &bda_info);
                }
                return true;
            }
            if (placer->cancel) placer->cancel(placer->ctx, pr.handle);
            // A failed bind leaves the buffer unbound: a dedicated allocation below.
        }
    }

    // A buffer that is not bound, or asked for host-visible memory and has no mapping, is no buffer: many callers
    // write through `mapped` without checking it.
    const bool host_visible = (mem_props & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
    if (allocator_) {
        GpuAllocator::Allocation a;
        if (allocator_->allocate(GpuAllocator::kLinear, mem_type, host_visible, req, a)) {
            if ((!host_visible || a.mapped) &&
                vkBindBufferMemory(device_, out_buf.buffer, a.memory, a.offset) == VK_SUCCESS) {
                out_buf.memory = VK_NULL_HANDLE;  // the allocator's block
                out_buf.bound_memory = a.memory;
                out_buf.bound_offset = a.offset;
                out_buf.mem_type = mem_type;
                out_buf.suballoc = a.handle;
                out_buf.size = size;
                out_buf.alloc_bytes = req.size;
                out_buf.mapped = a.mapped;
                mem_buffers_.fetch_add(req.size, std::memory_order_relaxed);
                if (a.mapped) mem_buffers_mapped_.fetch_add(req.size, std::memory_order_relaxed);
                mem_pool_used_.fetch_add(a.size, std::memory_order_relaxed);
                if (has_bda_) {
                    VkBufferDeviceAddressInfo bda_info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
                    bda_info.buffer = out_buf.buffer;
                    out_buf.device_address = vkGetBufferDeviceAddress(device_, &bda_info);
                }
                return true;
            }
            allocator_->release(a.handle);  // not bound: a dedicated allocation below
        }
    }

    VkMemoryAllocateFlagsInfo flags_info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    flags_info.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mem_type;
    if (has_bda_) mai.pNext = &flags_info;

    out_buf.memory_bytes = req.size;
    const bool reused = reuse != kFreshMemory && allocator_ &&
                        allocator_->reuse_buffer_memory(mem_type, req.size,
                                                        req.size + req.size / (reuse == kReuseShortLived ? 2 : 4),
                                                        out_buf.memory, out_buf.memory_bytes);
    if (!reused && alloc_memory(mai, out_buf.memory, kAllocBuffer) != VK_SUCCESS) {
        out_buf.memory = VK_NULL_HANDLE;
        vkDestroyBuffer(device_, out_buf.buffer, nullptr);
        out_buf.buffer = VK_NULL_HANDLE;
        return false;
    }
    const VkResult bind_res = vkBindBufferMemory(device_, out_buf.buffer, out_buf.memory, 0);
    void* mapped = nullptr;
    const VkResult map_res = bind_res == VK_SUCCESS && host_visible
                                 ? vkMapMemory(device_, out_buf.memory, 0, size, 0, &mapped)
                                 : VK_SUCCESS;
    if (bind_res != VK_SUCCESS || map_res != VK_SUCCESS || (host_visible && !mapped)) {
        const VkResult bad = bind_res != VK_SUCCESS ? bind_res : map_res;
        MLR_LOGE(kTag, "create_buffer: %s failed: %s (%d), %llu bytes, memory type %u, usage 0x%x",
                 bind_res != VK_SUCCESS ? "vkBindBufferMemory" : "vkMapMemory", result_name(bad), static_cast<int>(bad),
                 static_cast<unsigned long long>(req.size), mem_type, static_cast<unsigned>(bci.usage));
        vkDestroyBuffer(device_, out_buf.buffer, nullptr);
        free_memory(out_buf.memory, out_buf.memory_bytes, kAllocBuffer);
        out_buf.buffer = VK_NULL_HANDLE;
        out_buf.memory = VK_NULL_HANDLE;
        return false;
    }
    out_buf.size = size;
    out_buf.alloc_bytes = req.size;
    out_buf.mapped = mapped;
    out_buf.bound_memory = out_buf.memory;
    out_buf.bound_offset = 0;
    out_buf.mem_type = mem_type;
    mem_buffers_.fetch_add(req.size, std::memory_order_relaxed);
    if (host_visible) mem_buffers_mapped_.fetch_add(req.size, std::memory_order_relaxed);
    if (has_bda_) {
        VkBufferDeviceAddressInfo bda_info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
        bda_info.buffer = out_buf.buffer;
        out_buf.device_address = vkGetBufferDeviceAddress(device_, &bda_info);
    }
    return true;
}

void VkContext::destroy_buffer(VkAllocatedBuffer& buf) {
    if (device_ == VK_NULL_HANDLE) return;
    const bool own_memory = buf.memory != VK_NULL_HANDLE;
    const VkDeviceSize bytes = buf.alloc_bytes;
    if ((own_memory || buf.suballoc != 0) && bytes != 0) {
        mem_buffers_.fetch_sub(bytes, std::memory_order_relaxed);
        if (buf.mapped && !buf.lazily_mapped) mem_buffers_mapped_.fetch_sub(bytes, std::memory_order_relaxed);
    }
    if (buf.mapped) {
        // A placed or sub-allocated buffer (memory == null) points into its block's mapping: nothing of its own to
        // unmap.
        if (own_memory) vkUnmapMemory(device_, buf.memory);
        buf.mapped = nullptr;
    }
    if (buf.buffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(device_, buf.buffer, nullptr);
        buf.buffer = VK_NULL_HANDLE;
    }
    if (buf.suballoc != 0) {
        if (allocator_) allocator_->release(buf.suballoc);
        mem_pool_used_.fetch_sub(pooled_bytes(bytes), std::memory_order_relaxed);
        buf.suballoc = 0;
    }
    if (own_memory) {
        // Kept for the next large buffer, then freed on the allocator's thread: vkFreeMemory of a large allocation takes
        // milliseconds.
        const VkDeviceSize whole = std::max(buf.memory_bytes, bytes);
        if (allocator_) {
            allocator_->release_buffer_memory(buf.memory, whole, buf.mem_type, kAllocBuffer);
        } else {
            free_memory(buf.memory, whole, kAllocBuffer);
        }
        buf.memory = VK_NULL_HANDLE;
    }
    buf.alloc_bytes = 0;
    buf.lazily_mapped = false;
}

bool VkContext::allocate_pool_block(VkDeviceSize size, uint32_t mem_type, VkDeviceMemory& out) {
    out = VK_NULL_HANDLE;
    if (device_ == VK_NULL_HANDLE || size == 0 || mem_type >= mem_props_.memoryTypeCount) return false;
    VkMemoryAllocateFlagsInfo flags_info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    flags_info.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = size;
    mai.memoryTypeIndex = mem_type;
    if (has_bda_) mai.pNext = &flags_info;
    if (alloc_memory(mai, out, kAllocPool) != VK_SUCCESS) {
        out = VK_NULL_HANDLE;
        return false;
    }
    mem_pool_blocks_.fetch_add(size, std::memory_order_relaxed);
    return true;
}

void VkContext::free_pool_block(VkDeviceMemory mem, VkDeviceSize size, bool /*mapped: unmapped by the caller*/) {
    if (device_ == VK_NULL_HANDLE || mem == VK_NULL_HANDLE) return;
    free_memory(mem, size, kAllocPool);
    mem_pool_blocks_.fetch_sub(std::min<uint64_t>(size, mem_pool_blocks_.load(std::memory_order_relaxed)),
                               std::memory_order_relaxed);
}

void VkContext::free_device_memory(VkDeviceMemory mem, VkDeviceSize bytes, uint8_t kind) {
    if (device_ == VK_NULL_HANDLE || mem == VK_NULL_HANDLE) return;
    free_memory(mem, bytes, static_cast<AllocKind>(kind < kAllocKinds ? kind : kAllocBlock));
}

void VkContext::mark_background_alloc_thread() { t_background_alloc = true; }

bool VkContext::suballoc_range(uint64_t handle, VkBuffer& whole, VkDeviceSize& offset, VkDeviceSize& size) const {
    whole = VK_NULL_HANDLE;
    offset = size = 0;
    return allocator_ && handle != 0 && allocator_->range(handle, whole, offset, size);
}

void* VkContext::map_lazily(VkAllocatedBuffer& buf) {
    void* p = __atomic_load_n(&buf.mapped, __ATOMIC_ACQUIRE);
    if (p || !buf.host_mappable || device_ == VK_NULL_HANDLE) return p;
    std::lock_guard lk(lazy_map_mtx_);
    p = __atomic_load_n(&buf.mapped, __ATOMIC_ACQUIRE);
    if (p) return p;
    if (buf.suballoc != 0) {
        if (allocator_) p = allocator_->map(buf.suballoc);
    } else if (buf.memory != VK_NULL_HANDLE) {
        if (vkMapMemory(device_, buf.memory, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS) p = nullptr;
    }
    if (!p) return nullptr;
    buf.lazily_mapped = true;
    __atomic_store_n(&buf.mapped, p, __ATOMIC_RELEASE);
    return p;
}

void VkContext::trim_memory() {
    if (allocator_) allocator_->trim();
}

bool VkContext::allocate_block(VkDeviceSize size, uint32_t mem_type, VkDeviceMemory& out) {
    out = VK_NULL_HANDLE;
    if (device_ == VK_NULL_HANDLE || size == 0 || mem_type >= mem_props_.memoryTypeCount) return false;
    VkMemoryAllocateFlagsInfo flags_info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    flags_info.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = size;
    mai.memoryTypeIndex = mem_type;
    if (has_bda_) mai.pNext = &flags_info;
    if (alloc_memory(mai, out, kAllocBlock) != VK_SUCCESS) {
        out = VK_NULL_HANDLE;
        return false;
    }
    mem_heaps_.fetch_add(size, std::memory_order_relaxed);
    return true;
}

void* VkContext::map_block(VkDeviceMemory mem, VkDeviceSize size) {
    if (device_ == VK_NULL_HANDLE || mem == VK_NULL_HANDLE) return nullptr;
    void* p = nullptr;
    if (vkMapMemory(device_, mem, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS) return nullptr;
    mem_heaps_mapped_.fetch_add(size, std::memory_order_relaxed);
    return p;
}

void VkContext::free_block(VkDeviceMemory mem, VkDeviceSize size, bool mapped) {
    if (device_ == VK_NULL_HANDLE || mem == VK_NULL_HANDLE) return;
    if (mapped) {
        vkUnmapMemory(device_, mem);
        mem_heaps_mapped_.fetch_sub(size, std::memory_order_relaxed);
    }
    free_memory(mem, size, kAllocBlock);
    mem_heaps_.fetch_sub(size, std::memory_order_relaxed);
}

std::string VkContext::pipeline_executable_stats(VkPipeline pipe) {
    if (!has_exec_props_ || device_ == VK_NULL_HANDLE || pipe == VK_NULL_HANDLE) return {};
    static auto get_props = reinterpret_cast<PFN_vkGetPipelineExecutablePropertiesKHR>(
        vkGetDeviceProcAddr(device_, "vkGetPipelineExecutablePropertiesKHR"));
    static auto get_stats = reinterpret_cast<PFN_vkGetPipelineExecutableStatisticsKHR>(
        vkGetDeviceProcAddr(device_, "vkGetPipelineExecutableStatisticsKHR"));
    if (!get_props || !get_stats) return {};

    VkPipelineInfoKHR pinfo{VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR};
    pinfo.pipeline = pipe;
    uint32_t exe_count = 0;
    if (get_props(device_, &pinfo, &exe_count, nullptr) != VK_SUCCESS || exe_count == 0) return {};
    std::vector<VkPipelineExecutablePropertiesKHR> exes(exe_count, {VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR});
    if (get_props(device_, &pinfo, &exe_count, exes.data()) != VK_SUCCESS) return {};

    auto initials = [](const char* name) {
        std::string s;
        bool word_start = true;
        for (const char* p = name; *p; ++p) {
            const char c = *p;
            const bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
            if (!alnum) { word_start = true; continue; }
            if (word_start || (c >= '0' && c <= '9')) s += static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
            word_start = false;
        }
        return s;
    };

    std::string out, legend;
    const bool want_legend = !exec_legend_logged_.exchange(true);
    for (uint32_t i = 0; i < exe_count; ++i) {
        VkPipelineExecutableInfoKHR einfo{VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR};
        einfo.pipeline = pipe;
        einfo.executableIndex = i;
        uint32_t n = 0;
        if (get_stats(device_, &einfo, &n, nullptr) != VK_SUCCESS || n == 0) continue;
        std::vector<VkPipelineExecutableStatisticKHR> st(n, {VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR});
        if (get_stats(device_, &einfo, &n, st.data()) != VK_SUCCESS) continue;
        if (!out.empty()) out += ' ';
        out += exes[i].name;
        out += '[';
        for (uint32_t k = 0; k < n; ++k) {
            char val[48];
            switch (st[k].format) {
                case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_BOOL32_KHR:
                    std::snprintf(val, sizeof(val), "%u", st[k].value.b32 ? 1u : 0u); break;
                case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR:
                    std::snprintf(val, sizeof(val), "%lld", static_cast<long long>(st[k].value.i64)); break;
                case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR:
                    std::snprintf(val, sizeof(val), "%llu", static_cast<unsigned long long>(st[k].value.u64)); break;
                default:
                    std::snprintf(val, sizeof(val), "%.2f", st[k].value.f64); break;
            }
            const std::string key = initials(st[k].name);
            if (k) out += ' ';
            out += key + "=" + val;
            if (want_legend && i == 0) legend += key + "='" + st[k].name + "' ";
        }
        out += ']';
    }
    if (!legend.empty()) MLR_LOGI(kTag, "Driver shader statistics legend: %s", legend.c_str());
    return out;
}

std::vector<VkContext::ExecutableIr> VkContext::pipeline_executable_ir(VkPipeline pipe, const char* ir_filter) {
    std::vector<ExecutableIr> out;
    if (!has_exec_props_ || device_ == VK_NULL_HANDLE || pipe == VK_NULL_HANDLE) return out;
    static auto get_props = reinterpret_cast<PFN_vkGetPipelineExecutablePropertiesKHR>(
        vkGetDeviceProcAddr(device_, "vkGetPipelineExecutablePropertiesKHR"));
    static auto get_ir = reinterpret_cast<PFN_vkGetPipelineExecutableInternalRepresentationsKHR>(
        vkGetDeviceProcAddr(device_, "vkGetPipelineExecutableInternalRepresentationsKHR"));
    if (!get_props || !get_ir) return out;
    VkPipelineInfoKHR pinfo{VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR};
    pinfo.pipeline = pipe;
    uint32_t exe_count = 0;
    if (get_props(device_, &pinfo, &exe_count, nullptr) != VK_SUCCESS || exe_count == 0) return out;
    std::vector<VkPipelineExecutablePropertiesKHR> exes(exe_count, {VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR});
    if (get_props(device_, &pinfo, &exe_count, exes.data()) != VK_SUCCESS) return out;
    for (uint32_t i = 0; i < exe_count; ++i) {
        VkPipelineExecutableInfoKHR einfo{VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR};
        einfo.pipeline = pipe;
        einfo.executableIndex = i;
        uint32_t n = 0;
        if (get_ir(device_, &einfo, &n, nullptr) != VK_SUCCESS || n == 0) continue;
        std::vector<VkPipelineExecutableInternalRepresentationKHR> irs(
            n, {VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INTERNAL_REPRESENTATION_KHR});
        if (get_ir(device_, &einfo, &n, irs.data()) != VK_SUCCESS) continue;  // sizes only
        std::vector<std::string> bufs(n);
        for (uint32_t k = 0; k < n; ++k) {
            bufs[k].assign(irs[k].dataSize, '\0');
            irs[k].pData = irs[k].dataSize ? bufs[k].data() : nullptr;
        }
        const VkResult r = get_ir(device_, &einfo, &n, irs.data());
        if (r != VK_SUCCESS && r != VK_INCOMPLETE) continue;
        for (uint32_t k = 0; k < n; ++k) {
            if (ir_filter && !std::strstr(irs[k].name, ir_filter)) continue;
            std::string text = bufs[k];
            while (!text.empty() && text.back() == '\0') text.pop_back();
            out.push_back({exes[i].name, irs[k].name, std::move(text)});
        }
    }
    return out;
}

std::vector<uint64_t> VkContext::log_device_fault() {
    std::vector<uint64_t> out;
    if (!has_device_fault_ || device_ == VK_NULL_HANDLE) {
#ifdef __ANDROID__
        if (custom_driver_hal_loaded()) return log_kgsl_faults();  // Turnip: the kernel's own record
#endif
        MLR_LOGW(kTag, "Device fault report unavailable (VK_EXT_device_fault not enabled)");
        return out;
    }
    auto get_info = reinterpret_cast<PFN_vkGetDeviceFaultInfoEXT>(vkGetDeviceProcAddr(device_, "vkGetDeviceFaultInfoEXT"));
    if (!get_info) return out;
    VkDeviceFaultCountsEXT counts{VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
    if (get_info(device_, &counts, nullptr) != VK_SUCCESS) {
        MLR_LOGW(kTag, "vkGetDeviceFaultInfoEXT(counts) failed");
        return out;
    }
    std::vector<VkDeviceFaultAddressInfoEXT> addrs(counts.addressInfoCount);
    std::vector<VkDeviceFaultVendorInfoEXT> vendors(counts.vendorInfoCount);
    counts.vendorBinarySize = 0;
    VkDeviceFaultInfoEXT info{VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT};
    info.pAddressInfos = addrs.empty() ? nullptr : addrs.data();
    info.pVendorInfos = vendors.empty() ? nullptr : vendors.data();
    VkResult r = get_info(device_, &counts, &info);
    MLR_LOGE(kTag, "GPU fault report (r=%d): \"%s\" addresses=%u vendor=%u", static_cast<int>(r), info.description,
             counts.addressInfoCount, counts.vendorInfoCount);
    static const char* kAddrType[] = {"none", "read-invalid", "write-invalid", "execute-invalid",
                                      "ip-unknown", "ip-invalid", "ip-fault"};
    for (uint32_t i = 0; i < counts.addressInfoCount && i < addrs.size(); ++i) {
        const auto& a = addrs[i];
        const uint64_t mask = a.addressPrecision ? ~(a.addressPrecision - 1) : ~0ULL;
        MLR_LOGE(kTag, "  fault[%u] %s addr=0x%llx (range 0x%llx..0x%llx)", i,
                 a.addressType < 7 ? kAddrType[a.addressType] : "?",
                 static_cast<unsigned long long>(a.reportedAddress),
                 static_cast<unsigned long long>(a.reportedAddress & mask),
                 static_cast<unsigned long long>((a.reportedAddress & mask) + (a.addressPrecision ? a.addressPrecision : 1) - 1));
        if (a.reportedAddress != 0) out.push_back(a.reportedAddress);
    }
    for (uint32_t i = 0; i < counts.vendorInfoCount && i < vendors.size(); ++i) {
        MLR_LOGE(kTag, "  vendor[%u] \"%s\" code=0x%llx data=0x%llx", i, vendors[i].description,
                 static_cast<unsigned long long>(vendors[i].vendorFaultCode),
                 static_cast<unsigned long long>(vendors[i].vendorFaultData));
    }
    return out;
}

std::vector<VkFormat> reinterpret_view_formats(VkFormat f) {
    // Size classes with RGBA channel order only. 2-byte R8G8 and R16 are separate lists: Turnip demotes an image
    // that reinterprets between them to linear tiling.
    static const std::vector<VkFormat> k4 = {
        VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SNORM,   VK_FORMAT_R8G8B8A8_UINT, VK_FORMAT_R8G8B8A8_SINT,
        VK_FORMAT_R8G8B8A8_SRGB,  VK_FORMAT_R16G16_UNORM,     VK_FORMAT_R16G16_SNORM,  VK_FORMAT_R16G16_UINT,
        VK_FORMAT_R16G16_SINT,    VK_FORMAT_R16G16_SFLOAT,    VK_FORMAT_R32_UINT,      VK_FORMAT_R32_SINT,
        VK_FORMAT_R32_SFLOAT,
    };
    static const std::vector<VkFormat> k8 = {
        VK_FORMAT_R16G16B16A16_UNORM, VK_FORMAT_R16G16B16A16_SNORM, VK_FORMAT_R16G16B16A16_UINT,
        VK_FORMAT_R16G16B16A16_SINT,  VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R32G32_UINT,
        VK_FORMAT_R32G32_SINT,        VK_FORMAT_R32G32_SFLOAT,
    };
    static const std::vector<VkFormat> k16 = {
        VK_FORMAT_R32G32B32A32_UINT, VK_FORMAT_R32G32B32A32_SINT, VK_FORMAT_R32G32B32A32_SFLOAT,
    };
    static const std::vector<VkFormat> k2rg = {
        VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_SNORM, VK_FORMAT_R8G8_UINT, VK_FORMAT_R8G8_SINT,
    };
    static const std::vector<VkFormat> k2r = {
        VK_FORMAT_R16_UNORM, VK_FORMAT_R16_SNORM, VK_FORMAT_R16_UINT, VK_FORMAT_R16_SINT, VK_FORMAT_R16_SFLOAT,
    };
    static const std::vector<VkFormat> k1 = {
        VK_FORMAT_R8_UNORM, VK_FORMAT_R8_SNORM, VK_FORMAT_R8_UINT, VK_FORMAT_R8_SINT,
    };
    for (const auto* cls : {&k4, &k8, &k16, &k2rg, &k2r, &k1}) {
        for (VkFormat c : *cls) {
            if (c == f) return *cls;
        }
    }
    return {};
}

bool VkContext::create_image(
    uint32_t width,
    uint32_t height,
    uint32_t mip_levels,
    uint32_t array_layers,
    VkFormat format,
    VkImageUsageFlags usage,
    VkImageAspectFlags aspect,
    VkAllocatedImage& out_img,
    uint32_t depth,
    VkImageCreateFlags flags,
    VkImageUsageFlags view_usage,
    bool reinterpret_views,
    const MemoryPlacer* placer,
    bool force_3d,
    VkFormat extra_view_format) {
    const bool is_3d = depth > 1 || force_3d;
    if (is_3d) depth = std::max(1u, depth);
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.flags = flags;
    ici.imageType = is_3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    ici.format = format;
    ici.extent = {std::max(1u, width), std::max(1u, height), is_3d ? depth : 1u};
    ici.mipLevels = std::max(1u, mip_levels);
    ici.arrayLayers = is_3d ? 1u : std::max(1u, array_layers);
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    // MUTABLE_FORMAT images list the formats their views use (sRGB <-> UNORM twin): a bounded format
    // list lets the driver keep framebuffer compression (UBWC on Adreno) instead of disabling it. The pairs are those
    // of srgb_to_unorm / srgb_twin in metal_runtime.cpp.
    VkFormat view_formats[2] = {format, format};
    switch (format) {
        case VK_FORMAT_R8G8B8A8_SRGB: view_formats[1] = VK_FORMAT_R8G8B8A8_UNORM; break;
        case VK_FORMAT_R8G8B8A8_UNORM: view_formats[1] = VK_FORMAT_R8G8B8A8_SRGB; break;
        case VK_FORMAT_B8G8R8A8_SRGB: view_formats[1] = VK_FORMAT_B8G8R8A8_UNORM; break;
        case VK_FORMAT_B8G8R8A8_UNORM: view_formats[1] = VK_FORMAT_B8G8R8A8_SRGB; break;
        case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: view_formats[1] = VK_FORMAT_BC1_RGBA_UNORM_BLOCK; break;
        case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: view_formats[1] = VK_FORMAT_BC1_RGBA_SRGB_BLOCK; break;
        case VK_FORMAT_BC2_SRGB_BLOCK: view_formats[1] = VK_FORMAT_BC2_UNORM_BLOCK; break;
        case VK_FORMAT_BC2_UNORM_BLOCK: view_formats[1] = VK_FORMAT_BC2_SRGB_BLOCK; break;
        case VK_FORMAT_BC3_SRGB_BLOCK: view_formats[1] = VK_FORMAT_BC3_UNORM_BLOCK; break;
        case VK_FORMAT_BC3_UNORM_BLOCK: view_formats[1] = VK_FORMAT_BC3_SRGB_BLOCK; break;
        case VK_FORMAT_BC7_SRGB_BLOCK: view_formats[1] = VK_FORMAT_BC7_UNORM_BLOCK; break;
        case VK_FORMAT_BC7_UNORM_BLOCK: view_formats[1] = VK_FORMAT_BC7_SRGB_BLOCK; break;
        case VK_FORMAT_ASTC_4x4_SRGB_BLOCK: view_formats[1] = VK_FORMAT_ASTC_4x4_UNORM_BLOCK; break;
        case VK_FORMAT_ASTC_4x4_UNORM_BLOCK: view_formats[1] = VK_FORMAT_ASTC_4x4_SRGB_BLOCK; break;
        // One-way pairs (srgb_to_unorm only): the sRGB image is MUTABLE_FORMAT, its UNORM twin stays plain.
        case VK_FORMAT_R8_SRGB: view_formats[1] = VK_FORMAT_R8_UNORM; break;
        case VK_FORMAT_R8G8_SRGB: view_formats[1] = VK_FORMAT_R8G8_UNORM; break;
        default: break;
    }
    VkImageFormatListCreateInfo fmt_list{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
    std::vector<VkFormat> class_formats =
        reinterpret_views ? reinterpret_view_formats(format) : std::vector<VkFormat>{};
    if ((flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) && extra_view_format != VK_FORMAT_UNDEFINED) {
        // The list the image would have had, plus the extra format.
        if (class_formats.empty()) {
            class_formats.push_back(format);
            if (view_formats[1] != format) class_formats.push_back(view_formats[1]);
        }
        if (std::find(class_formats.begin(), class_formats.end(), extra_view_format) == class_formats.end()) {
            class_formats.push_back(extra_view_format);
        }
    }
    if ((flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) && !class_formats.empty()) {
        fmt_list.viewFormatCount = static_cast<uint32_t>(class_formats.size());
        fmt_list.pViewFormats = class_formats.data();
        ici.pNext = &fmt_list;
    } else if ((flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) && view_formats[1] != format) {
        fmt_list.viewFormatCount = 2;
        fmt_list.pViewFormats = view_formats;
        ici.pNext = &fmt_list;
    }

    if (VkResult r = vkCreateImage(device_, &ici, nullptr, &out_img.image); r != VK_SUCCESS) {
        static int warn = 0;
        if (warn++ < 20) {
            MLR_LOGW(kTag, "vkCreateImage failed (%d): fmt=%d %ux%ux%u mips=%u layers=%u usage=0x%x flags=0x%x",
                     static_cast<int>(r), static_cast<int>(format), ici.extent.width, ici.extent.height,
                     ici.extent.depth, ici.mipLevels, ici.arrayLayers, usage, flags);
        }
        out_img.image = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(device_, out_img.image, &req);
    uint32_t mem_type = find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mem_type == UINT32_MAX) mem_type = find_memory_type(req.memoryTypeBits, 0);

    out_img.suballoc = 0;
    bool prefers_dedicated = false, requires_dedicated = false;
    if (((placer && placer->place) || allocator_) && mem_type != UINT32_MAX && vkGetImageMemoryRequirements2) {
        VkMemoryDedicatedRequirements dr{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
        VkMemoryRequirements2 r2{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
        r2.pNext = &dr;
        VkImageMemoryRequirementsInfo2 ri{VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2};
        ri.image = out_img.image;
        vkGetImageMemoryRequirements2(device_, &ri, &r2);
        prefers_dedicated = dr.prefersDedicatedAllocation == VK_TRUE;
        requires_dedicated = dr.requiresDedicatedAllocation == VK_TRUE;
    }

    bool placed = false;  // in the placer's memory (a MTLHeap's block)
    if (placer && placer->place && mem_type != UINT32_MAX) {
        MemoryPlaceRequest pr;
        pr.handle = reinterpret_cast<uint64_t>(out_img.image);
        pr.req = req;
        pr.mem_type = mem_type;
        pr.prefers_dedicated = prefers_dedicated;
        pr.requires_dedicated = requires_dedicated;
        MemoryPlacement pl;
        if (placer->place(placer->ctx, pr, pl)) {
            if (vkBindImageMemory(device_, out_img.image, pl.memory, pl.offset) == VK_SUCCESS) {
                placed = true;
                out_img.memory = VK_NULL_HANDLE;  // the placer's
                out_img.alloc_bytes = req.size;
            } else if (placer->cancel) {
                placer->cancel(placer->ctx, pr.handle);
            }
        }
    }
    // Phase 3 M1/M3: a range of the allocator's image blocks. Lazily allocated memory (transient attachments) and
    // images the driver wants alone keep a dedicated allocation.
    if (!placed && allocator_ && mem_type != UINT32_MAX &&
        (memory_type_flags(mem_type) & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT) == 0) {
        if (prefers_dedicated || requires_dedicated) {
            img_dedicated_pref_.fetch_add(1, std::memory_order_relaxed);
        } else {
            GpuAllocator::Allocation a;
            if (allocator_->allocate(GpuAllocator::kOptimal, mem_type, false, req, a)) {
                if (vkBindImageMemory(device_, out_img.image, a.memory, a.offset) == VK_SUCCESS) {
                    out_img.memory = VK_NULL_HANDLE;  // the allocator's block
                    out_img.suballoc = a.handle;
                    out_img.alloc_bytes = req.size;
                    mem_images_.fetch_add(req.size, std::memory_order_relaxed);
                    mem_pool_used_.fetch_add(pooled_bytes(req.size), std::memory_order_relaxed);
                } else {
                    allocator_->release(a.handle);
                }
            }
        }
    }
    if (!placed && out_img.suballoc == 0) {
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = mem_type;
        if (alloc_memory(mai, out_img.memory, kAllocImage) != VK_SUCCESS) {
            vkDestroyImage(device_, out_img.image, nullptr);
            out_img.image = VK_NULL_HANDLE;
            return false;
        }
        if (const VkResult br = vkBindImageMemory(device_, out_img.image, out_img.memory, 0); br != VK_SUCCESS) {
            MLR_LOGE(kTag, "create_image: vkBindImageMemory failed (VkResult %d, %llu bytes)", static_cast<int>(br),
                     static_cast<unsigned long long>(req.size));
            free_memory(out_img.memory, req.size, kAllocImage);
            out_img.memory = VK_NULL_HANDLE;
            vkDestroyImage(device_, out_img.image, nullptr);
            out_img.image = VK_NULL_HANDLE;
            return false;
        }
        out_img.alloc_bytes = req.size;
        mem_images_.fetch_add(req.size, std::memory_order_relaxed);
    }

    VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    ivci.image = out_img.image;
    ivci.viewType = is_3d ? VK_IMAGE_VIEW_TYPE_3D : ((array_layers > 1) ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D);
    ivci.format = format;
    ivci.subresourceRange = {aspect, 0, ici.mipLevels, 0, ici.arrayLayers};
    VkImageViewUsageCreateInfo ivuci{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
    if (view_usage != 0) {
        ivuci.usage = view_usage & usage;
        ivci.pNext = &ivuci;
    }
    if (vkCreateImageView(device_, &ivci, nullptr, &out_img.view) != VK_SUCCESS) {
        if (placed && placer->cancel) placer->cancel(placer->ctx, reinterpret_cast<uint64_t>(out_img.image));
        destroy_image(out_img);
        return false;
    }

    out_img.format = format;
    out_img.width = ici.extent.width;
    out_img.height = ici.extent.height;
    out_img.depth = ici.extent.depth;
    out_img.mip_levels = ici.mipLevels;
    out_img.array_layers = ici.arrayLayers;
    out_img.current_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    return true;
}

bool VkContext::create_linear_alias_image(const VkAllocatedBuffer& buf, VkDeviceSize offset, VkDeviceSize row_pitch,
                                          uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage,
                                          VkImageAspectFlags aspect, VkImageCreateFlags flags,
                                          VkImageUsageFlags view_usage, bool reinterpret_views,
                                          VkAllocatedImage& out_img, const char*& why) {
    out_img = {};
    why = nullptr;
    if (device_ == VK_NULL_HANDLE || buf.buffer == VK_NULL_HANDLE) return why = "no device or buffer", false;
    if (buf.bound_memory == VK_NULL_HANDLE || buf.mem_type == UINT32_MAX) {
        return why = "the buffer's memory is not known", false;
    }
    width = std::max(1u, width);
    height = std::max(1u, height);
    if (offset >= buf.size) return why = "the offset is past the buffer's end", false;
    VkImageFormatProperties ifp{};
    if (vkGetPhysicalDeviceImageFormatProperties(physical_device_, format, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_LINEAR,
                                                 usage, flags, &ifp) != VK_SUCCESS) {
        return why = "the format with this usage is not supported in linear tiling", false;
    }
    if (ifp.maxExtent.width < width || ifp.maxExtent.height < height) {
        return why = "the size is over the device's linear-tiling limit", false;
    }
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.flags = flags;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = format;
    ici.extent = {width, height, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_LINEAR;
    ici.usage = usage;
    // PREINITIALIZED: the first transition keeps the memory's bytes (from UNDEFINED they would be undefined).
    ici.initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED;
    VkImageFormatListCreateInfo fmt_list{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
    const std::vector<VkFormat> class_formats =
        reinterpret_views ? reinterpret_view_formats(format) : std::vector<VkFormat>{};
    if ((flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) && !class_formats.empty()) {
        fmt_list.viewFormatCount = static_cast<uint32_t>(class_formats.size());
        fmt_list.pViewFormats = class_formats.data();
        ici.pNext = &fmt_list;
    }
    if (vkCreateImage(device_, &ici, nullptr, &out_img.image) != VK_SUCCESS) {
        out_img.image = VK_NULL_HANDLE;
        return why = "vkCreateImage failed", false;
    }
    auto fail = [&](const char* w) {
        vkDestroyImage(device_, out_img.image, nullptr);
        out_img = {};
        why = w;
        return false;
    };
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(device_, out_img.image, &req);
    if (!(req.memoryTypeBits & (1u << buf.mem_type))) return fail("the image cannot live in the buffer's memory type");
    const VkDeviceSize mem_off = buf.bound_offset + offset;
    if (req.alignment > 1 && mem_off % req.alignment != 0) return fail("the offset is not aligned for the image");
    if (req.size > buf.size - offset) return fail("the image needs more bytes than the buffer has after the offset");
    VkImageSubresource sub{aspect, 0, 0};
    VkSubresourceLayout lay{};
    vkGetImageSubresourceLayout(device_, out_img.image, &sub, &lay);
    if (lay.offset != 0) return fail("the driver puts the texels at an offset of the image's memory");
    if (height > 1 && lay.rowPitch != row_pitch) return fail("the driver's row pitch differs from bytesPerRow");
    if (vkBindImageMemory(device_, out_img.image, buf.bound_memory, mem_off) != VK_SUCCESS) {
        return fail("vkBindImageMemory failed");
    }
    VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    ivci.image = out_img.image;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = format;
    ivci.subresourceRange = {aspect, 0, 1, 0, 1};
    VkImageViewUsageCreateInfo ivuci{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
    if (view_usage != 0) {
        ivuci.usage = view_usage & usage;
        ivci.pNext = &ivuci;
    }
    if (vkCreateImageView(device_, &ivci, nullptr, &out_img.view) != VK_SUCCESS) {
        out_img.view = VK_NULL_HANDLE;
        return fail("vkCreateImageView failed");
    }
    out_img.memory = VK_NULL_HANDLE;  // the buffer's
    out_img.alloc_bytes = 0;
    out_img.format = format;
    out_img.width = width;
    out_img.height = height;
    out_img.depth = 1;
    out_img.mip_levels = 1;
    out_img.array_layers = 1;
    out_img.current_layout = VK_IMAGE_LAYOUT_PREINITIALIZED;
    return true;
}

void VkContext::destroy_image(VkAllocatedImage& img) {
    if (device_ == VK_NULL_HANDLE) return;
    if (img.view != VK_NULL_HANDLE) {
        vkDestroyImageView(device_, img.view, nullptr);
        img.view = VK_NULL_HANDLE;
    }
    if (img.image != VK_NULL_HANDLE) {
        vkDestroyImage(device_, img.image, nullptr);
        img.image = VK_NULL_HANDLE;
    }
    if (img.suballoc != 0) {
        if (allocator_) allocator_->release(img.suballoc);
        if (img.alloc_bytes != 0) {
            mem_images_.fetch_sub(img.alloc_bytes, std::memory_order_relaxed);
            mem_pool_used_.fetch_sub(pooled_bytes(img.alloc_bytes), std::memory_order_relaxed);
            img.alloc_bytes = 0;
        }
        img.suballoc = 0;
    }
    if (img.memory != VK_NULL_HANDLE) {
        const VkDeviceSize freed_bytes = img.alloc_bytes;
        if (img.alloc_bytes != 0) {
            mem_images_.fetch_sub(img.alloc_bytes, std::memory_order_relaxed);
            img.alloc_bytes = 0;
        }
        // On the allocator's thread when it runs: vkFreeMemory of a large image takes milliseconds.
        if (allocator_) {
            allocator_->queue_free(img.memory, freed_bytes, kAllocImage);
        } else {
            free_memory(img.memory, freed_bytes, kAllocImage);
        }
        img.memory = VK_NULL_HANDLE;
    }
}

// command_pool_ is shared: a command pool and the buffers recorded from it need external synchronisation from the
// allocation to the free, so one one-time command buffer exists at a time (one_time_mtx_, held from begin to end).
// one_time_mtx_ is taken here and given back in end_one_time_commands: a pair the lock analysis cannot follow across
// the two functions (it reported the lock as "still held" here and "not held" there).
MLR_NO_THREAD_SAFETY_ANALYSIS VkCommandBuffer VkContext::begin_one_time_commands() {
    one_time_mtx_.lock();  // released by end_one_time_commands
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = command_pool_;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    vkAllocateCommandBuffers(device_, &cbai, &cmd);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);
    return cmd;
}

MLR_NO_THREAD_SAFETY_ANALYSIS void VkContext::end_one_time_commands(VkCommandBuffer cmd) {
    vkEndCommandBuffer(cmd);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    {
        std::lock_guard lock(queue_mtx_);
        vkQueueSubmit(graphics_queue_, 1, &si, VK_NULL_HANDLE);
        vkQueueWaitIdle(graphics_queue_);
    }
    vkFreeCommandBuffers(device_, command_pool_, 1, &cmd);
    one_time_mtx_.unlock();
}

}  // namespace machlator::gfx::vk
