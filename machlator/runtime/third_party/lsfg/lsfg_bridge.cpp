// See lsfg_bridge.h. The glue between the host's present path (runtime/graphics/framegen/lsfg_host.cpp, through
// dlopen) and the native LSFG engine (lsfg_engine.h). Adapted from the bridge of the nx2android port.
#define MLR_LSFG_LOG_IMPL 1  // this file implements mlr_lsfg_log: it needs the real __android_log_print
#include "lsfg_bridge.h"
#include "lsfg_dll.h"
#include "lsfg_engine.h"
#include "lsfg_host_table.h"
#include "lsfg_log_redirect.h"
#include "lsfg_probe.h"
#include "lsfg_vkd.h"

#include <android/log.h>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <vector>

// The build force-includes lsfg_log_redirect.h before the first line of this file, so the MLR_LSFG_LOG_IMPL define
// above comes too late to keep the redirect out: undone here, or the logcat fallback below would call mlr_lsfg_log
// itself, forever (latent: the host always sets a sink first; found 2026-11-28).
#undef __android_log_print

namespace {
std::atomic<lsfgb_log_fn> g_log_sink{nullptr};
}

extern "C" int mlr_lsfg_log(int prio, const char *tag, const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (lsfgb_log_fn sink = g_log_sink.load(std::memory_order_acquire)) {
        sink(prio, tag ? tag : "Lsfg", buf);
    } else {
        __android_log_print(prio, tag ? tag : "Lsfg", "%s", buf);
    }
    return n;
}

#define LB_LOGI(...) mlr_lsfg_log(ANDROID_LOG_INFO, "LsfgBridge", __VA_ARGS__)
#define LB_LOGE(...) mlr_lsfg_log(ANDROID_LOG_ERROR, "LsfgBridge", __VA_ARGS__)

namespace {

std::atomic<int> g_status{LSFGB_IDLE};
std::mutex g_mu;                     // g_reason, g_cache, g_dll
char g_reason[240] = "not started";
std::string g_dll, g_cache;
std::unique_ptr<lsfg::Engine> g_engine;
bool g_init_tried = false;
VkTable g_table{};
VkDevice g_dev = VK_NULL_HANDLE;
PFN_vkDeviceWaitIdle g_wait_idle = nullptr;   // before the chain is built again: the old one's images may be in a pending command buffer

void set_reason(const char *fmt, const char *a = "", const char *b = "") {
    std::lock_guard<std::mutex> lk(g_mu);
    snprintf(g_reason, sizeof g_reason, fmt, a, b);
}

bool file_exists(const std::string &p) { struct stat st; return stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode); }

void build_cache(std::string dll, std::string cache) {
    bool matches = false;
    if (file_exists(cache) && lsfg::cacheMatchesSource(cache, dll, matches) == lsfg::DllStatus::Ok && matches) {
        LB_LOGI("shader cache %s is current", cache.c_str());
        set_reason("shaders cached from %s", dll.c_str());
        g_status.store(LSFGB_CACHED);
        return;
    }
    LB_LOGI("translating the LSFG shaders of %s into %s", dll.c_str(), cache.c_str());
    lsfg::DllStatus st = lsfg::DllStatus::Ok;
    try {
        st = lsfg::buildCache(dll, cache, /*preferFp16=*/false);
    } catch (const std::exception &e) {
        // DXVK's translator throws on DXBC it cannot parse (a file that is not Lossless.dll, an unknown version).
        set_reason("Lossless.dll: shader translation threw (%s)", e.what());
        LB_LOGE("cache build threw: %s", e.what());
        g_status.store(LSFGB_FAILED);
        return;
    } catch (...) {
        set_reason("Lossless.dll: shader translation threw (%s)", "unknown exception");
        LB_LOGE("cache build threw an unknown exception");
        g_status.store(LSFGB_FAILED);
        return;
    }
    if (st != lsfg::DllStatus::Ok) {
        set_reason("Lossless.dll: %s (%s)", lsfg::statusName(st), dll.c_str());
        LB_LOGE("cache build failed: %s", lsfg::statusName(st));
        g_status.store(LSFGB_FAILED);
        return;
    }
    set_reason("shaders cached from %s", dll.c_str());
    g_status.store(LSFGB_CACHED);
}

template <typename T> void load_dev(T &fn, PFN_vkGetDeviceProcAddr gdpa, VkDevice dev, const char *name) { fn = (T)gdpa(dev, name); }
template <typename T> void load_inst(T &fn, PFN_vkGetInstanceProcAddr gipa, VkInstance inst, const char *name) { fn = (T)gipa(inst, name); }

} // namespace

extern "C" {

void lsfgb_set_log(lsfgb_log_fn fn) { g_log_sink.store(fn, std::memory_order_release); }

void lsfgb_start(const char *dll_path, const char *cache_path) {
    int expected = LSFGB_IDLE;
    if (!dll_path || !*dll_path || !cache_path || !*cache_path) {
        if (g_status.compare_exchange_strong(expected, LSFGB_NO_DLL)) set_reason("no Lossless.dll was given");
        return;
    }
    if (!g_status.compare_exchange_strong(expected, LSFGB_BUILDING)) return;
    const std::string dll(dll_path), cache(cache_path);
    if (!file_exists(dll)) {
        set_reason("Lossless.dll not found: %s", dll_path);
        g_status.store(LSFGB_NO_DLL);
        return;
    }
    { std::lock_guard<std::mutex> lk(g_mu); g_dll = dll; g_cache = cache; snprintf(g_reason, sizeof g_reason, "translating the shaders of %s", dll.c_str()); }
    std::thread(build_cache, dll, cache).detach();   // DXVK's translator over 25 shaders: seconds on a phone, never on the present thread
}

int lsfgb_status(void) { return g_status.load(); }

const char *lsfgb_reason(void) { return g_reason; }   // (a snapshot for a log line; it changes only with the status)

int lsfgb_init(PFN_vkGetInstanceProcAddr gipa, VkInstance inst, VkPhysicalDevice pd, VkDevice dev) {
    if (g_engine) return g_engine->valid();
    if (g_status.load() != LSFGB_CACHED || g_init_tried) return 0;
    g_init_tried = true;
    if (!gipa) { set_reason("no vkGetInstanceProcAddr"); g_status.store(LSFGB_FAILED); return 0; }
    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");
    if (!gdpa) { set_reason("no vkGetDeviceProcAddr"); g_status.store(LSFGB_FAILED); return 0; }

    VkTable &t = g_table;
#define D(fn) load_dev(t.fn, gdpa, dev, "vk" #fn)
    D(AllocateDescriptorSets); D(AllocateMemory); D(BindBufferMemory); D(BindImageMemory); D(CmdBindDescriptorSets); D(CmdBindPipeline); D(CmdCopyImage);
    D(CmdDispatch); D(CmdPipelineBarrier); D(CreateBuffer); D(CreateComputePipelines); D(CreateDescriptorPool); D(CreateDescriptorSetLayout); D(CreateImage);
    D(CreateImageView); D(CreatePipelineLayout); D(CreateSampler); D(CreateShaderModule); D(DestroyBuffer); D(DestroyDescriptorPool); D(DestroyDescriptorSetLayout);
    D(DestroyImage); D(DestroyImageView); D(DestroyPipeline); D(DestroyPipelineLayout); D(DestroySampler); D(DestroyShaderModule); D(FreeMemory);
    D(GetBufferMemoryRequirements); D(GetImageMemoryRequirements); D(MapMemory); D(UnmapMemory); D(UpdateDescriptorSets);
#undef D
#define I(fn) load_inst(t.fn, gipa, inst, "vk" #fn)
    I(GetPhysicalDeviceMemoryProperties); I(GetPhysicalDeviceProperties); I(GetPhysicalDeviceFeatures2); I(GetPhysicalDeviceFormatProperties);
#undef I
    if (!t.GetPhysicalDeviceFeatures2) t.GetPhysicalDeviceFeatures2 = (PFN_vkGetPhysicalDeviceFeatures2)gipa(inst, "vkGetPhysicalDeviceFeatures2KHR");
    g_dev = dev; g_wait_idle = (PFN_vkDeviceWaitIdle)gdpa(dev, "vkDeviceWaitIdle");

    // The capability gate: the shaders are SPIR-V 1.6 with VulkanMemoryModel and storage writes without a format. The host (vk_context.cpp) enables every
    // one of these features the device offers, so what the device offers is what is enabled. Below 1.3 the extension path would also need
    // VK_KHR_spirv_1_4 / VK_KHR_vulkan_memory_model enabled at device creation, which the host does not do: 1.3 devices only (allowVk11 = false)
    std::vector<VkExtensionProperties> exts;
    { PFN_vkEnumerateDeviceExtensionProperties en = (PFN_vkEnumerateDeviceExtensionProperties)gipa(inst, "vkEnumerateDeviceExtensionProperties");
      uint32_t n = 0; if (en && en(pd, nullptr, &n, nullptr) == VK_SUCCESS && n) { exts.resize(n); en(pd, nullptr, &n, exts.data()); exts.resize(n); } }
    lsfg::Caps caps;
    caps.features = lsfg::queryFeatures(t, pd, exts, /*allowVk11=*/false);
    caps.featuresEnabled = caps.features.deviceGatesPass();
    caps.probedFormat = VK_FORMAT_R8G8B8A8_UNORM;   // the generated frame's image (metal_runtime.cpp, frame generation targets)
    caps.storageOnSwapchainFormat = lsfg::probeStorageFormat(t, pd, caps.probedFormat);
    lsfg::explain(caps);
    LB_LOGI("%s", caps.reason);
    if (!caps.supported()) { set_reason("%s", caps.reason); g_status.store(LSFGB_FAILED); return 0; }

    if (!lsfgVkdInit(t)) { set_reason("a Vulkan function the chain needs did not resolve"); g_status.store(LSFGB_FAILED); return 0; }
    std::string cache; { std::lock_guard<std::mutex> lk(g_mu); cache = g_cache; }
    auto e = std::make_unique<lsfg::Engine>();
    if (!e->init(dev, pd, cache, caps.features.spirvTarget)) {
        set_reason("the shader cache did not give all modules (%s)", cache.c_str());
        g_status.store(LSFGB_FAILED);
        return 0;
    }
    g_engine = std::move(e);
    set_reason("ready (%s)", caps.reason);
    g_status.store(LSFGB_READY);
    return 1;
}

int lsfgb_prepare(uint32_t w, uint32_t h, VkFormat fmt, uint32_t multiplier, float refresh_hz, float flow_scale, int performance) {
    if (!g_engine || !g_engine->valid()) return 0;
    g_engine->configure(multiplier < 2 ? 2 : multiplier, /*targetRate=*/0, flow_scale, refresh_hz, performance != 0);
    if (g_engine->needsRebuild(w, h, fmt) && g_wait_idle) g_wait_idle(g_dev);   // (the caller holds the queue lock)
    if (!g_engine->prepare(w, h, fmt)) {
        if (g_engine->unavailable()) {
            std::lock_guard<std::mutex> lk(g_mu); snprintf(g_reason, sizeof g_reason, "the chain could not be built at %ux%u (vkCreateComputePipelines)", w, h);
            g_status.store(LSFGB_FAILED);
        }
        return 0;
    }
    return 1;
}

uint32_t lsfgb_plan(uint32_t capacity, uint64_t source_frames) { return g_engine && g_engine->valid() ? g_engine->plan(capacity, source_frames) : 0; }

void lsfgb_process(VkCommandBuffer cb, VkImage src, uint32_t w, uint32_t h, uint32_t generations) { if (g_engine && g_engine->valid()) g_engine->process(cb, src, w, h, generations); }

void lsfgb_generate(VkCommandBuffer cb, uint32_t g, uint32_t target_index, VkImage target, VkImageView target_view, uint32_t w, uint32_t h) {
    if (g_engine && g_engine->valid()) g_engine->generateInto(cb, g, target_index, target, target_view, w, h);
}

void lsfgb_reset(void) { if (g_engine) { g_engine->reset(); g_engine->forgetTargets(); } }   // (forgetTargets: a new target image may come back with an old view's handle)

void lsfgb_destroy(void) {
    g_engine.reset();
    g_init_tried = false;
    if (g_status.load() == LSFGB_READY) g_status.store(LSFGB_CACHED);
}

} // extern "C"
