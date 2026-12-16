// metal_runtime.cpp, part: the window of a game that calls Vulkan itself.
// VkSurfaceKHR, VkSwapchainKHR, acquire and present for such a game (graphics/mvk/mvk_direct.hpp). Its swapchain images
// are ordinary images of ours; an acquire takes a drawable of the CAMetalLayer and a present composites the image into
// it, the way a Metal game's frame goes out: pacing, upscalers, frame generation and statistics are the same code.
// Included by metal_runtime.cpp inside its anonymous namespace, at this point of the file: one translation unit,
// so everything above in metal_runtime.cpp and its earlier parts is visible here (docs/runtime-audit.md,
// phase 5: split without changing the compiled code).

namespace vk_direct {

constexpr uint32_t kMinImages = 2;
constexpr uint32_t kMaxImages = 3;

struct Surface {
    MlrCAMetalLayer* layer = nullptr;  // retained
};

struct Slot {
    vk::VkAllocatedImage img{};          // the game's swapchain image, in the format it asked for
    MlrMTLTexture* tex = nullptr;        // what the present path reads: the same image, sRGB values as they are stored
    MlrCAMetalDrawable* drawable = nullptr;  // between acquire and present; retained
    bool taken = false;
};

struct Swapchain {
    std::mutex mtx;
    std::condition_variable cv;  // a slot came free
    MlrCAMetalLayer* layer = nullptr;  // retained
    VkExtent2D ext{};
    uint32_t layer_w = 0, layer_h = 0;  // the layer's size when the swapchain was made
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t count = 0;
    uint32_t next = 0;      // under mtx
    bool retired = false;   // under mtx: replaced by a newer swapchain
    Slot slots[kMaxImages];
};

Surface* surface_of(VkSurfaceKHR s) { return reinterpret_cast<Surface*>(s); }
Swapchain* swapchain_of(VkSwapchainKHR s) { return reinterpret_cast<Swapchain*>(s); }

bool is_metal_layer(const void* obj) {
    for (const objc::ObjcClass* c = objc::object_class(obj); c; c = c->superclass) {
        if (c == g_cls_layer) return true;
    }
    return false;
}

VkResult new_surface(const void* layer_or_view, const char* how, VkSurfaceKHR* out) {
    if (!out) return VK_ERROR_INITIALIZATION_FAILED;
    void* obj = const_cast<void*>(layer_or_view);
    if (obj && !is_metal_layer(obj)) {
        obj = objc::object_class(obj) ? objc::mlr_objc_msgSend(obj, objc::register_selector("layer")) : nullptr;
    }
    if (!obj || !is_metal_layer(obj)) {
        MLR_LOGE(kTag, "%s: %p is neither a CAMetalLayer nor a view with one", how, layer_or_view);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    auto* s = new Surface;
    s->layer = static_cast<MlrCAMetalLayer*>(obj);
    objc::retain_object(s->layer);
    *out = reinterpret_cast<VkSurfaceKHR>(s);
    MLR_LOGI(kTag, "%s: window surface on the layer %p, %ux%u", how, obj, s->layer->width, s->layer->height);
    return VK_SUCCESS;
}

// VkMetalSurfaceCreateInfoEXT and VkMacOSSurfaceCreateInfoMVK (vulkan_metal.h, vulkan_macos.h): the same layout.
struct AppleSurfaceInfo {
    VkStructureType sType;
    const void* pNext;
    VkFlags flags;
    const void* object;  // CAMetalLayer, or an NSView for VK_MVK_macos_surface
};

VKAPI_ATTR VkResult VKAPI_CALL create_metal_surface(VkInstance, const AppleSurfaceInfo* ci, const VkAllocationCallbacks*,
                                                    VkSurfaceKHR* out) {
    return new_surface(ci ? ci->object : nullptr, "vkCreateMetalSurfaceEXT", out);
}
VKAPI_ATTR VkResult VKAPI_CALL create_macos_surface(VkInstance, const AppleSurfaceInfo* ci, const VkAllocationCallbacks*,
                                                    VkSurfaceKHR* out) {
    return new_surface(ci ? ci->object : nullptr, "vkCreateMacOSSurfaceMVK", out);
}

VKAPI_ATTR void VKAPI_CALL destroy_surface(VkInstance, VkSurfaceKHR surface, const VkAllocationCallbacks*) {
    if (Surface* s = surface_of(surface)) {
        objc::release_object(s->layer);
        delete s;
    }
}

VKAPI_ATTR VkResult VKAPI_CALL surface_support(VkPhysicalDevice, uint32_t family, VkSurfaceKHR, VkBool32* out) {
    if (out) *out = family == g_vk->graphics_queue_family() ? VK_TRUE : VK_FALSE;
    return VK_SUCCESS;
}

void fill_capabilities(const Surface* s, VkSurfaceCapabilitiesKHR& c) {
    VkPhysicalDeviceProperties p{};
    vkGetPhysicalDeviceProperties(g_vk->physical_device(), &p);
    c = {};
    c.minImageCount = kMinImages;
    c.maxImageCount = kMaxImages;
    c.currentExtent = {s->layer->width, s->layer->height};
    c.minImageExtent = {1, 1};
    c.maxImageExtent = {p.limits.maxImageDimension2D, p.limits.maxImageDimension2D};
    c.maxImageArrayLayers = 1;
    c.supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    c.currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    c.supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR | VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    c.supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                            VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
    if (vk_format_features(VK_FORMAT_B8G8R8A8_UNORM) & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) {
        c.supportedUsageFlags |= VK_IMAGE_USAGE_STORAGE_BIT;
    }
}

VKAPI_ATTR VkResult VKAPI_CALL surface_capabilities(VkPhysicalDevice, VkSurfaceKHR surface, VkSurfaceCapabilitiesKHR* out) {
    if (!surface || !out) return VK_ERROR_SURFACE_LOST_KHR;
    fill_capabilities(surface_of(surface), *out);
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL surface_capabilities2(VkPhysicalDevice, const VkPhysicalDeviceSurfaceInfo2KHR* info,
                                                     VkSurfaceCapabilities2KHR* out) {
    if (!info || !info->surface || !out) return VK_ERROR_SURFACE_LOST_KHR;
    fill_capabilities(surface_of(info->surface), out->surfaceCapabilities);
    return VK_SUCCESS;
}

uint64_t mtl_format_of(VkFormat f) {
    switch (f) {
        case VK_FORMAT_B8G8R8A8_SRGB: return 81;
        case VK_FORMAT_R8G8B8A8_UNORM: return 70;
        case VK_FORMAT_R8G8B8A8_SRGB: return 71;
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return 90;
        case VK_FORMAT_R16G16B16A16_SFLOAT: return 115;
        default: return 80;
    }
}

const std::vector<VkSurfaceFormatKHR>& surface_format_list() {
    static const std::vector<VkSurfaceFormatKHR> list = [] {
        std::vector<VkSurfaceFormatKHR> v;
        constexpr VkFormatFeatureFlags kNeed = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        for (VkFormat f : {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_R8G8B8A8_UNORM,
                           VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_R16G16B16A16_SFLOAT}) {
            if ((vk_format_features(f) & kNeed) == kNeed) v.push_back({f, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR});
        }
        return v;
    }();
    return list;
}

VKAPI_ATTR VkResult VKAPI_CALL surface_formats(VkPhysicalDevice, VkSurfaceKHR, uint32_t* count, VkSurfaceFormatKHR* out) {
    const auto& have = surface_format_list();
    if (!count) return VK_SUCCESS;
    if (!out) {
        *count = static_cast<uint32_t>(have.size());
        return VK_SUCCESS;
    }
    *count = std::min<uint32_t>(*count, static_cast<uint32_t>(have.size()));
    std::copy_n(have.begin(), *count, out);
    return *count < have.size() ? VK_INCOMPLETE : VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL surface_formats2(VkPhysicalDevice, const VkPhysicalDeviceSurfaceInfo2KHR*, uint32_t* count,
                                                VkSurfaceFormat2KHR* out) {
    const auto& have = surface_format_list();
    if (!count) return VK_SUCCESS;
    if (!out) {
        *count = static_cast<uint32_t>(have.size());
        return VK_SUCCESS;
    }
    *count = std::min<uint32_t>(*count, static_cast<uint32_t>(have.size()));
    for (uint32_t i = 0; i < *count; ++i) out[i].surfaceFormat = have[i];
    return *count < have.size() ? VK_INCOMPLETE : VK_SUCCESS;
}

// Whether a present waits for the screen is the player's setting (VkContext::present_mode): the game may pick any.
VKAPI_ATTR VkResult VKAPI_CALL surface_present_modes(VkPhysicalDevice, VkSurfaceKHR, uint32_t* count, VkPresentModeKHR* out) {
    static constexpr VkPresentModeKHR kModes[] = {VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR};
    if (!count) return VK_SUCCESS;
    if (!out) {
        *count = 2;
        return VK_SUCCESS;
    }
    *count = std::min<uint32_t>(*count, 2);
    std::copy_n(kModes, *count, out);
    return *count < 2 ? VK_INCOMPLETE : VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL present_rectangles(VkPhysicalDevice, VkSurfaceKHR surface, uint32_t* count, VkRect2D* out) {
    if (!count) return VK_SUCCESS;
    if (out && *count == 0) return VK_INCOMPLETE;
    if (out && surface) out[0] = {{0, 0}, {surface_of(surface)->layer->width, surface_of(surface)->layer->height}};
    *count = 1;
    return VK_SUCCESS;
}

void destroy(Swapchain* sc) {
    if (!sc) return;
    for (Slot& s : sc->slots) {
        // Acquired and never presented: its drawable gives the screen's image back.
        if (s.drawable) objc::release_object(std::exchange(s.drawable, nullptr));
    }
    bool any = false;
    for (const Slot& s : sc->slots) any |= s.img.image != VK_NULL_HANDLE;
    if (any) {
        std::lock_guard qlock(g_vk->queue_mutex());
        vkDeviceWaitIdle(g_vk->device());
    }
    g_fg_stale_present.store(true, std::memory_order_relaxed);  // frame generation starts over with the next swapchain
    for (Slot& s : sc->slots) {
        if (s.tex) {
            fsr_forget_drawable_backing(s.tex);
            if (s.tex->array_view != VK_NULL_HANDLE) vkDestroyImageView(g_vk->device(), s.tex->array_view, nullptr);
            s.tex->array_view = VK_NULL_HANDLE;
            s.tex->vk_img = {};
            objc::release_object(std::exchange(s.tex, nullptr));
        }
        if (s.img.image != VK_NULL_HANDLE) g_vk->destroy_image(s.img);
        s.img = {};
    }
    if (sc->layer) objc::release_object(sc->layer);
    delete sc;
}

VKAPI_ATTR VkResult VKAPI_CALL create_swapchain(VkDevice, const VkSwapchainCreateInfoKHR* ci, const VkAllocationCallbacks*,
                                                VkSwapchainKHR* out) {
    if (!ci || !out || !ci->surface) return VK_ERROR_INITIALIZATION_FAILED;
    *out = VK_NULL_HANDLE;
    if (Swapchain* old = swapchain_of(ci->oldSwapchain)) {
        std::lock_guard lock(old->mtx);
        old->retired = true;
    }
    auto* sc = new Swapchain;
    sc->layer = surface_of(ci->surface)->layer;
    objc::retain_object(sc->layer);
    sc->ext = ci->imageExtent;
    sc->layer_w = sc->layer->width;
    sc->layer_h = sc->layer->height;
    sc->format = ci->imageFormat;
    const uint32_t count = std::clamp(ci->minImageCount, kMinImages, kMaxImages);
    const VkFormat stored = srgb_to_unorm(ci->imageFormat);
    const bool srgb = stored != ci->imageFormat;
    VkImageUsageFlags usage = ci->imageUsage | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkImageCreateFlags flags = 0;
    // sRGB: the present path reads the stored values through a view of the UNORM twin.
    if (srgb || (ci->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR)) flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    VkImageUsageFlags view_usage = 0;
    if (srgb && (usage & VK_IMAGE_USAGE_STORAGE_BIT)) {
        flags |= VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
        view_usage = usage & ~VkImageUsageFlags{VK_IMAGE_USAGE_STORAGE_BIT};
    }
    for (uint32_t i = 0; i < count; ++i) {
        Slot& s = sc->slots[i];
        if (!g_vk->create_image(sc->ext.width, sc->ext.height, 1, 1, ci->imageFormat, usage, VK_IMAGE_ASPECT_COLOR_BIT, s.img,
                                1, flags, view_usage)) {
            MLR_LOGE(kTag, "vkCreateSwapchainKHR: image %ux%u, VkFormat %d, usage 0x%x failed", sc->ext.width,
                     sc->ext.height, static_cast<int>(ci->imageFormat), ci->imageUsage);
            destroy(sc);
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
        s.tex = alloc_with_defaults<MlrMTLTexture>(g_cls_texture);
        s.tex->vk_img = s.img;
        s.tex->vk_img.format = stored;
        s.tex->srgb_image = srgb;
        // Where the game leaves an image it presents, and where it finds it again.
        s.tex->vk_img.current_layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        s.tex->array_view = create_2d_array_view(s.img.image, stored, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, 0, 0,
                                                 VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_IMAGE_USAGE_SAMPLED_BIT);
        s.tex->mtl_pixel_format = mtl_format_of(stored);
        s.tex->width = sc->ext.width;
        s.tex->height = sc->ext.height;
        s.tex->vk_usage = usage;
        if (s.tex->array_view == VK_NULL_HANDLE) {
            MLR_LOGE(kTag, "vkCreateSwapchainKHR: no view of VkFormat %d on a VkFormat %d image", static_cast<int>(stored),
                     static_cast<int>(ci->imageFormat));
            destroy(sc);
            return VK_ERROR_INITIALIZATION_FAILED;
        }
    }
    sc->count = count;
    *out = reinterpret_cast<VkSwapchainKHR>(sc);
    MLR_LOGI(kTag, "vkCreateSwapchainKHR: %u images %ux%u, VkFormat %d, usage 0x%x, present mode %d (the layer is %ux%u, the "
             "phone's swapchain %ux%u)", count, sc->ext.width, sc->ext.height, static_cast<int>(ci->imageFormat),
             ci->imageUsage, static_cast<int>(ci->presentMode), sc->layer_w, sc->layer_h, g_vk->swapchain_extent().width,
             g_vk->swapchain_extent().height);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL destroy_swapchain(VkDevice, VkSwapchainKHR sc, const VkAllocationCallbacks*) {
    destroy(swapchain_of(sc));
}

VKAPI_ATTR VkResult VKAPI_CALL swapchain_images(VkDevice, VkSwapchainKHR handle, uint32_t* count, VkImage* out) {
    const Swapchain* sc = swapchain_of(handle);
    if (!sc || !count) return VK_ERROR_INITIALIZATION_FAILED;
    if (!out) {
        *count = sc->count;
        return VK_SUCCESS;
    }
    *count = std::min(*count, sc->count);
    for (uint32_t i = 0; i < *count; ++i) out[i] = sc->slots[i].img.image;
    return *count < sc->count ? VK_INCOMPLETE : VK_SUCCESS;
}

// The window changed its size since the swapchain was made: the game should make a new one, the old one still shows.
VkResult swapchain_state(const Swapchain* sc) {
    const uint32_t w = sc->layer->width, h = sc->layer->height;
    return (w == sc->layer_w && h == sc->layer_h) || w == 0 || h == 0 ? VK_SUCCESS : VK_SUBOPTIMAL_KHR;
}

VkResult acquire(Swapchain* sc, uint64_t timeout, VkSemaphore sem, VkFence fence, uint32_t* index, const void* caller) {
    if (!sc || !index) return VK_ERROR_INITIALIZATION_FAILED;
    uint32_t idx = UINT32_MAX;
    {
        std::unique_lock lock(sc->mtx);
        if (sc->retired) return VK_ERROR_OUT_OF_DATE_KHR;
        auto free_slot = [&] {
            for (uint32_t i = 0; i < sc->count; ++i) {
                const uint32_t k = (sc->next + i) % sc->count;
                if (!sc->slots[k].taken) {
                    idx = k;
                    return true;
                }
            }
            return false;
        };
        if (!free_slot()) {
            if (timeout == 0) return VK_NOT_READY;
            const auto wait = std::chrono::nanoseconds(std::min<uint64_t>(timeout, 10'000'000'000ULL));
            if (!sc->cv.wait_for(lock, wait, free_slot)) return VK_TIMEOUT;
        }
        sc->slots[idx].taken = true;
        sc->next = (idx + 1) % sc->count;
    }
    // Outside the lock: this is where the game waits for the screen and for the frame rate limit, and a present on
    // another thread is what ends the wait. No drawable (the app is in the background): the frame is drawn and dropped.
    MlrCAMetalDrawable* d = nullptr;
    {
        objc::AutoreleasePoolScope pool;
        d = next_drawable(sc->layer, sc->slots[idx].tex, caller);
        if (d) objc::retain_object(d);
    }
    {
        std::lock_guard lock(sc->mtx);
        sc->slots[idx].drawable = d;
    }
    VkResult r = VK_SUCCESS;
    if (sem != VK_NULL_HANDLE || fence != VK_NULL_HANDLE) {
        // The image is ready once the copy of its last frame is done. That copy was submitted earlier and ends with a
        // barrier against everything after it, so an empty submission says it.
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.signalSemaphoreCount = sem != VK_NULL_HANDLE ? 1 : 0;
        si.pSignalSemaphores = &sem;
        std::lock_guard qlock(g_vk->queue_mutex());
        r = vkQueueSubmit(g_vk->graphics_queue(), 1, &si, fence);
    }
    *index = idx;
    return r != VK_SUCCESS ? r : swapchain_state(sc);
}

VKAPI_ATTR VkResult VKAPI_CALL acquire_next_image(VkDevice, VkSwapchainKHR sc, uint64_t timeout, VkSemaphore sem,
                                                  VkFence fence, uint32_t* index) {
    return acquire(swapchain_of(sc), timeout, sem, fence, index, __builtin_return_address(0));
}
VKAPI_ATTR VkResult VKAPI_CALL acquire_next_image2(VkDevice, const VkAcquireNextImageInfoKHR* info, uint32_t* index) {
    if (!info) return VK_ERROR_INITIALIZATION_FAILED;
    return acquire(swapchain_of(info->swapchain), info->timeout, info->semaphore, info->fence, index,
                   __builtin_return_address(0));
}

void give_back(Swapchain* sc, uint32_t idx) {
    {
        std::lock_guard lock(sc->mtx);
        sc->slots[idx].taken = false;
    }
    sc->cv.notify_all();
}

VKAPI_ATTR VkResult VKAPI_CALL queue_present(VkQueue, const VkPresentInfoKHR* pi) {
    if (!pi) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult all = VK_SUCCESS;
    if (pi->waitSemaphoreCount != 0) {
        // Everything submitted after this waits for the game's frame: the copy into the screen's image below does.
        std::vector<VkPipelineStageFlags> stages(pi->waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.waitSemaphoreCount = pi->waitSemaphoreCount;
        si.pWaitSemaphores = pi->pWaitSemaphores;
        si.pWaitDstStageMask = stages.data();
        std::lock_guard qlock(g_vk->queue_mutex());
        all = vkQueueSubmit(g_vk->graphics_queue(), 1, &si, VK_NULL_HANDLE);
    }
    static MlrMTLCommandQueue* const s_queue = static_cast<MlrMTLCommandQueue*>(dev_new_command_queue(nullptr, nullptr));
    for (uint32_t i = 0; i < pi->swapchainCount; ++i) {
        Swapchain* sc = swapchain_of(pi->pSwapchains[i]);
        const uint32_t idx = pi->pImageIndices[i];
        VkResult r = all;
        if (!sc || idx >= sc->count) {
            r = VK_ERROR_OUT_OF_DATE_KHR;
        } else {
            MlrCAMetalDrawable* d = nullptr;
            {
                std::lock_guard lock(sc->mtx);
                d = std::exchange(sc->slots[idx].drawable, nullptr);
            }
            if (d) {
                objc::AutoreleasePoolScope pool;
                if (r == VK_SUCCESS) {
                    if (auto* cb = static_cast<MlrMTLCommandBuffer*>(queue_command_buffer(s_queue, nullptr))) {
                        cb_present_drawable(cb, nullptr, d);
                        cb_commit(cb, nullptr);
                    }
                }
                objc::release_object(d);
            }
            // After the commit: what the game draws into this image next is submitted behind the copy.
            give_back(sc, idx);
            if (r == VK_SUCCESS) r = swapchain_state(sc);
            mvk::note_present(sc->ext.width, sc->ext.height);
        }
        if (pi->pResults) pi->pResults[i] = r;
        if (all == VK_SUCCESS || (all == VK_SUBOPTIMAL_KHR && r < 0)) all = r;
    }
    return all;
}

VKAPI_ATTR VkResult VKAPI_CALL release_images(VkDevice, const VkReleaseSwapchainImagesInfoEXT* info) {
    Swapchain* sc = info ? swapchain_of(info->swapchain) : nullptr;
    for (uint32_t i = 0; sc && i < info->imageIndexCount; ++i) {
        const uint32_t idx = info->pImageIndices[i];
        if (idx >= sc->count) continue;
        MlrCAMetalDrawable* d = nullptr;
        {
            std::lock_guard lock(sc->mtx);
            d = std::exchange(sc->slots[idx].drawable, nullptr);
        }
        if (d) objc::release_object(d);
        give_back(sc, idx);
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL wait_for_present(VkDevice, VkSwapchainKHR, uint64_t, uint64_t) { return VK_SUCCESS; }
VKAPI_ATTR VkResult VKAPI_CALL wait_for_present2(VkDevice, VkSwapchainKHR, const void*) { return VK_SUCCESS; }
VKAPI_ATTR void VKAPI_CALL set_hdr_metadata(VkDevice, uint32_t, const VkSwapchainKHR*, const VkHdrMetadataEXT*) {}
VKAPI_ATTR VkResult VKAPI_CALL refresh_cycle(VkDevice, VkSwapchainKHR, VkRefreshCycleDurationGOOGLE* out) {
    if (out) out->refreshDuration = static_cast<uint64_t>(std::max<int64_t>(frameworks::panel_refresh_period_ns(), 1));
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL past_timing(VkDevice, VkSwapchainKHR, uint32_t* count, VkPastPresentationTimingGOOGLE*) {
    if (count) *count = 0;
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL group_capabilities(VkDevice, VkDeviceGroupPresentCapabilitiesKHR* out) {
    if (out) {
        std::memset(out->presentMask, 0, sizeof(out->presentMask));
        out->presentMask[0] = 1;
        out->modes = VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR;
    }
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL group_modes(VkDevice, VkSurfaceKHR, VkDeviceGroupPresentModeFlagsKHR* out) {
    if (out) *out = VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR;
    return VK_SUCCESS;
}

PFN_vkVoidFunction function(std::string_view name) {
#define MLR_VKD_FN(n, f) {n, reinterpret_cast<PFN_vkVoidFunction>(&f)}
    static const std::unordered_map<std::string_view, PFN_vkVoidFunction> table = {
        MLR_VKD_FN("vkCreateMetalSurfaceEXT", create_metal_surface),
        MLR_VKD_FN("vkCreateMacOSSurfaceMVK", create_macos_surface),
        MLR_VKD_FN("vkDestroySurfaceKHR", destroy_surface),
        MLR_VKD_FN("vkGetPhysicalDeviceSurfaceSupportKHR", surface_support),
        MLR_VKD_FN("vkGetPhysicalDeviceSurfaceCapabilitiesKHR", surface_capabilities),
        MLR_VKD_FN("vkGetPhysicalDeviceSurfaceCapabilities2KHR", surface_capabilities2),
        MLR_VKD_FN("vkGetPhysicalDeviceSurfaceFormatsKHR", surface_formats),
        MLR_VKD_FN("vkGetPhysicalDeviceSurfaceFormats2KHR", surface_formats2),
        MLR_VKD_FN("vkGetPhysicalDeviceSurfacePresentModesKHR", surface_present_modes),
        MLR_VKD_FN("vkGetPhysicalDevicePresentRectanglesKHR", present_rectangles),
        MLR_VKD_FN("vkCreateSwapchainKHR", create_swapchain),
        MLR_VKD_FN("vkDestroySwapchainKHR", destroy_swapchain),
        MLR_VKD_FN("vkGetSwapchainImagesKHR", swapchain_images),
        MLR_VKD_FN("vkAcquireNextImageKHR", acquire_next_image),
        MLR_VKD_FN("vkAcquireNextImage2KHR", acquire_next_image2),
        MLR_VKD_FN("vkQueuePresentKHR", queue_present),
        MLR_VKD_FN("vkReleaseSwapchainImagesEXT", release_images),
        MLR_VKD_FN("vkReleaseSwapchainImagesKHR", release_images),
        MLR_VKD_FN("vkWaitForPresentKHR", wait_for_present),
        MLR_VKD_FN("vkWaitForPresent2KHR", wait_for_present2),
        MLR_VKD_FN("vkSetHdrMetadataEXT", set_hdr_metadata),
        MLR_VKD_FN("vkGetRefreshCycleDurationGOOGLE", refresh_cycle),
        MLR_VKD_FN("vkGetPastPresentationTimingGOOGLE", past_timing),
        MLR_VKD_FN("vkGetDeviceGroupPresentCapabilitiesKHR", group_capabilities),
        MLR_VKD_FN("vkGetDeviceGroupSurfacePresentModesKHR", group_modes),
    };
#undef MLR_VKD_FN
    const auto it = table.find(name);
    return it != table.end() ? it->second : nullptr;
}

// --- the pipelines of earlier runs (graphics/mvk/pipeline_book.hpp) ---
//
// What the PSO library is for Metal games. The list of what this driver's VkPipelineCache has is the library's
// (psolib_list_path), a line per pipeline: "V <its name in the book>".

// The game's shaders say nothing about which of them a frame would wait for. What was needed in the first minute of a run
// (menus, the first place) is built before the game starts, by every way to start; on the next starts with this driver none
// of it is left. The rest follows in the order it was needed in, last what was asked for and never drawn with.
constexpr uint32_t kFirstSeconds = 60;

// False: it was there before.
bool list_as_built(const std::string& name) {
    const std::string line = "V " + name;
    std::lock_guard lock(g_psolib_mtx);
    if (!psolib_load_locked() || !g_psolib_listed.insert(line).second) return false;
    g_psolib_built.push_back(line);
    return true;
}
bool is_listed(const std::string& name) {
    std::lock_guard lock(g_psolib_mtx);
    return g_psolib_listed.count("V " + name) != 0;
}

// The book was filled on any driver, and what one took another may die of: then every start would end at the same place.
// So each pipeline is noted before this driver builds it and after ("+name", "-name", next to the driver's cache). One that
// was begun and not ended, because the process ended or the driver refused it, is left to the game from then on.
class BegunPipelines {
public:
    BegunPipelines() {
        if (g_debug_opts.pipeline_cache_path.empty()) return;
        const std::string path = std::filesystem::path(g_debug_opts.pipeline_cache_path).replace_extension(".begun.txt").string();
        if (FILE* f = std::fopen(path.c_str(), "r")) {
            char line[80];
            while (std::fgets(line, sizeof(line), f)) {
                const std::string name(line + 1, std::strcspn(line + 1, "\r\n"));
                if (line[0] == '+') not_ended_.insert(name);
                else not_ended_.erase(name);
            }
            std::fclose(f);
        }
        f_ = std::fopen(path.c_str(), "w");
        for (const std::string& name : not_ended_) note('+', name);
    }
    ~BegunPipelines() {
        if (f_) std::fclose(f_);
    }
    BegunPipelines(const BegunPipelines&) = delete;
    BegunPipelines& operator=(const BegunPipelines&) = delete;

    bool left_out(const std::string& name) const { return not_ended_.count(name) != 0; }  // by an earlier run
    size_t left_out() const { return not_ended_.size(); }
    mvk::book::Rebuild::Result build(mvk::book::Rebuild& rebuild, const mvk::book::Id& id) {
        const std::string name = id.text();
        note('+', name);
        const auto r = rebuild.build(id);
        if (r == mvk::book::Rebuild::Result::kBuilt) note('-', name);
        return r;
    }

private:
    void note(char what, const std::string& name) {  // one write: whole lines from any thread
        if (!f_) return;
        std::fprintf(f_, "%c%s\n", what, name.c_str());
        std::fflush(f_);
    }
    std::unordered_set<std::string> not_ended_;
    FILE* f_ = nullptr;
};

// What the start has left, built while the game runs (BgRank::kRest: one at a time, after all the game asks for itself).
struct RestOfTheBook {
    std::shared_ptr<mvk::book::Rebuild> rebuild;
    std::shared_ptr<BegunPipelines> begun;
    const int64_t t0 = steady_now_ns();
    uint32_t built = 0, asked_for = 0, failed = 0;
    size_t left = 0;

    void build(const mvk::book::Id& id) {
        --left;
        const std::string name = id.text();
        if (is_listed(name)) {
            ++asked_for;
            rebuild->leave(id);
            return;
        }
        const int64_t t = steady_now_ns();
        if (begun->build(*rebuild, id) != mvk::book::Rebuild::Result::kBuilt) {
            ++failed;
            return;
        }
        ++built;
        list_as_built(name);
        note_direct_pipelines(1, steady_now_ns() - t);
    }
    ~RestOfTheBook() {
        MLR_LOGI(kTag, "Recorded pipelines the start had left: %u built while the game ran, %u the game had asked for before, %u "
                 "failed, %zu not begun; %.0f s", built, asked_for, failed, left, static_cast<double>(steady_now_ns() - t0) * 1e-9);
        if (left == 0 && built != 0) save_pipeline_cache_now(/*force=*/true, /*wait=*/false);
    }
};

PipelineWarmupResult build_before_start(StartupBuild how, bool game_follows) {
    using mvk::book::Id;
    PipelineWarmupResult res;
    const std::string& dir = g_debug_opts.pso_library_dir;
    {
        std::lock_guard lock(g_psolib_mtx);
        if (!psolib_load_locked()) return res;  // makes the folder
    }
    if (!mvk::open_book(dir + "/vulkan_pipelines.bin")) return res;
    std::vector<mvk::book::Known> known = mvk::book::pipelines();
    std::stable_sort(known.begin(), known.end(), [](const auto& a, const auto& b) { return a.second < b.second; });
    res.recorded = static_cast<uint32_t>(known.size());
    const auto begun = std::make_shared<BegunPipelines>();
    if (begun->left_out() != 0) {
        MLR_LOGW(kTag, "PSO warm-up: %zu recorded pipelines are left to the game: this driver refused them, or an earlier run ended "
                 "while it was building them", begun->left_out());
    }
    std::vector<Id> now, later;
    for (const auto& k : known) {
        if (const std::string name = k.id.text(); is_listed(name) || begun->left_out(name)) continue;
        (how == StartupBuild::kAll || k.second < kFirstSeconds ? now : later).push_back(k.id);
    }
    res.pending = static_cast<uint32_t>(now.size() + later.size());
    if (res.pending == 0) {
        MLR_LOGI(kTag, "PSO warm-up: all %u recorded pipelines are already in the pipeline cache", res.recorded);
        return res;
    }
    MLR_LOGI(kTag, "PSO warm-up: %u of %u recorded pipelines are not in this driver's cache, %zu of them are built before the "
             "start", res.pending, res.recorded, now.size());

    const int64_t t0 = steady_now_ns();
    std::atomic<uint32_t> n_done{0}, built{0}, failed{0}, missing{0};
    if (!now.empty()) {
        std::atomic<int64_t> last_log_ns{t0};
        std::vector<std::string> done_lines;
        std::mutex done_mtx;
        std::vector<uint8_t> gone(now.size(), 0);
        set_startup_stage(StartupStage::WarmupPipelines, 0, static_cast<uint32_t>(now.size()));
        {
            const auto rebuild = mvk::rebuild_from_book(now);
            parallel_for(g_skip_compiling ? 0 : now.size(), [&](size_t i) {
                const auto r = begun->build(*rebuild, now[i]);
                gone[i] = 1;
                if (r == mvk::book::Rebuild::Result::kBuilt) {
                    built.fetch_add(1);
                    g_pipelines_created.fetch_add(1, std::memory_order_relaxed);
                    std::lock_guard lock(done_mtx);
                    done_lines.push_back("V " + now[i].text());
                } else {
                    (r == mvk::book::Rebuild::Result::kMissing ? missing : failed).fetch_add(1);
                }
                const uint32_t n = n_done.fetch_add(1) + 1;
                set_startup_stage(StartupStage::WarmupPipelines, n, static_cast<uint32_t>(now.size()));
                const int64_t t = steady_now_ns();
                int64_t prev = last_log_ns.load(std::memory_order_relaxed);
                if (t - prev < 1'500'000'000LL || !last_log_ns.compare_exchange_strong(prev, t)) return;
                MLR_LOGI(kTag, "PSO warm-up: pipelines %u/%zu (%.0f%%), %.0f s", n, now.size(),
                         100.0 * n / static_cast<double>(now.size()), static_cast<double>(t - t0) * 1e-9);
            });
        }
        save_what_the_start_built(done_lines);
        std::vector<Id> rest;
        for (size_t i = 0; i < now.size(); ++i) {
            if (!gone[i]) rest.push_back(now[i]);  // cut short by the player
        }
        later.insert(later.begin(), rest.begin(), rest.end());
    }
    res.built = built.load();
    res.failed = failed.load();
    res.skipped = missing.load();
    res.seconds = static_cast<double>(steady_now_ns() - t0) * 1e-9;
    MLR_LOGI(kTag, "PSO warm-up done: %u built, %u failed, %u the file did not give back, of %zu in %.1f s%s", res.built, res.failed,
             res.skipped, now.size(), res.seconds, g_skip_compiling ? "; cut short by the player" : "");
    if (!now.empty()) compile_gov::log_summary("the PSO warm-up");

    if (game_follows && !later.empty() && (how == StartupBuild::kRestInGame || g_skip_compiling)) {
        const auto work = std::make_shared<RestOfTheBook>();
        work->rebuild = mvk::rebuild_from_book(later);
        work->begun = begun;
        work->left = later.size();
        MLR_LOGI(kTag, "PSO warm-up: the game starts, %zu recorded pipelines are built while it runs", later.size());
        for (const Id& id : later) bg_submit(nullptr, BgRank::kRest, [work, id] { work->build(id); });
    }
    return res;
}

}  // namespace vk_direct
