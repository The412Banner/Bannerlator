// Winlator Ludashi Native Vulkan GPU FSR 3.1 Temporal Upscaler
// 3-pass compute pipeline running synchronously inside the game's VkCommandBuffer:
//   Pass 1: fsr3_prepare.spv    - 3x3 closest-depth MV dilation + MVJittered cancel + disocclusion mask
//   Pass 2: fsr3_accumulate.spv - Jitter-aware Lanczos-2 + 5-tap Catmull-Rom + YCoCg variance AABB clipping
//   Pass 3: fsr3_rcas.spv       - Official AMD RCAS sharpening in perceptual mu-law space
#define _GNU_SOURCE
#include "fsr3_gpu.h"
#include "fsr4_pipeline.h"
#include "fsr_gpu_timer.h"

#include <android/log.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define F3_TAG "WinlatorFSR3GPU"
#define F3_LOGI(...) __android_log_print(ANDROID_LOG_INFO, F3_TAG, __VA_ARGS__)
#define F3_LOGW(...) __android_log_print(ANDROID_LOG_WARN, F3_TAG, __VA_ARGS__)
#define F3_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, F3_TAG, __VA_ARGS__)

typedef struct {
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
    VkFormat fmt;
    uint32_t w, h;
    int inited;
} F3Img;

typedef struct {
    float jitter_x, jitter_y;
    float mv_scale_x, mv_scale_y;
    float jitter_cancel_x, jitter_cancel_y;
    float expo;
    float sharp;
    uint32_t rw, rh;
    uint32_t ow, oh;
    uint32_t flags;
    uint32_t col_base;
    uint32_t dep_base;
    uint32_t mv_base;
    uint32_t react_base;
    uint32_t pad0;
} F3PC;

#define F3_VIEW_CACHE 64
typedef struct {
    VkImage img;
    VkFormat fmt;
    VkImageAspectFlags aspect;
    VkImageView view;
} F3ViewEnt;

struct WlFsr3Gpu {
    WlVkDispatch vk;
    char dir[512];
    int ready;

    VkSampler sampler_linear;
    VkSampler sampler_nearest;

    VkDescriptorSetLayout dsl_prep, dsl_accum, dsl_rcas;
    VkPipelineLayout pl_prep, pl_accum, pl_rcas;
    VkPipeline pipe_prep, pipe_accum, pipe_rcas;

    VkDescriptorPool dpool;
    VkDescriptorSet ds_prep[2], ds_accum[2], ds_rcas[2];

    // Dynamically sized per-render-res & per-output-res GPU images
    F3Img dilated_mv;
    F3Img lock_mask;
    F3Img hist_img[2];
    F3Img out_img;
    F3Img dummy_img;

    uint32_t frame_idx;
    uint64_t dispatches;
    int need_reset;
    float prev_jitter_x, prev_jitter_y;
    int have_prev_jitter;

    F3ViewEnt vcache[F3_VIEW_CACHE];
    int vcache_n;
    WlGpuTimer timer;
};

static int f3_is_depth_fmt(VkFormat fmt) {
    switch (fmt) {
        case VK_FORMAT_D16_UNORM:
        case VK_FORMAT_X8_D24_UNORM_PACK32:
        case VK_FORMAT_D32_SFLOAT:
        case VK_FORMAT_D16_UNORM_S8_UINT:
        case VK_FORMAT_D24_UNORM_S8_UINT:
        case VK_FORMAT_D32_SFLOAT_S8_UINT:
            return 1;
        default:
            return 0;
    }
}

static VkImageAspectFlags f3_depth_bar_aspect(VkFormat fmt) {
    switch (fmt) {
        case VK_FORMAT_D16_UNORM_S8_UINT:
        case VK_FORMAT_D24_UNORM_S8_UINT:
        case VK_FORMAT_D32_SFLOAT_S8_UINT:
            return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        case VK_FORMAT_D16_UNORM:
        case VK_FORMAT_X8_D24_UNORM_PACK32:
        case VK_FORMAT_D32_SFLOAT:
            return VK_IMAGE_ASPECT_DEPTH_BIT;
        default:
            return VK_IMAGE_ASPECT_COLOR_BIT;
    }
}

static uint32_t f3_find_mem(const WlVkDispatch *vk, uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp;
    vk->GetPhysicalDeviceMemoryProperties(vk->phys_dev, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    }
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if (bits & (1u << i)) return i;
    }
    return UINT32_MAX;
}

static int f3_create_img(const WlVkDispatch *vk, F3Img *im, uint32_t w, uint32_t h,
                         VkFormat fmt, VkImageUsageFlags usage) {
    memset(im, 0, sizeof *im);
    im->w = w; im->h = h; im->fmt = fmt;
    VkImageCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = fmt,
        .extent = {w, h, 1},
        .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    if (vk->CreateImage(vk->device, &ci, NULL, &im->img) != VK_SUCCESS) return 0;
    VkMemoryRequirements mr;
    vk->GetImageMemoryRequirements(vk->device, im->img, &mr);
    uint32_t mt = f3_find_mem(vk, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX) return 0;
    VkMemoryAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size, .memoryTypeIndex = mt,
    };
    if (vk->AllocateMemory(vk->device, &ai, NULL, &im->mem) != VK_SUCCESS) return 0;
    if (vk->BindImageMemory(vk->device, im->img, im->mem, 0) != VK_SUCCESS) return 0;
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = im->img, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    if (vk->CreateImageView(vk->device, &vci, NULL, &im->view) != VK_SUCCESS) return 0;
    return 1;
}

static void f3_destroy_img(const WlVkDispatch *vk, F3Img *im) {
    if (im->view) vk->DestroyImageView(vk->device, im->view, NULL);
    if (im->img) vk->DestroyImage(vk->device, im->img, NULL);
    if (im->mem) vk->FreeMemory(vk->device, im->mem, NULL);
    memset(im, 0, sizeof *im);
}

static VkShaderModule f3_load_spv(const WlVkDispatch *vk, const char *dir, const char *name) {
    char path[640];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) return VK_NULL_HANDLE;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz <= 0 || (sz & 3) != 0) { fclose(f); return VK_NULL_HANDLE; }
    rewind(f);
    void *buf = malloc((size_t)sz);
    if (!buf || fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        fclose(f); free(buf); return VK_NULL_HANDLE;
    }
    fclose(f);
    VkShaderModuleCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = (size_t)sz, .pCode = (const uint32_t *)buf,
    };
    VkShaderModule sm = VK_NULL_HANDLE;
    vk->CreateShaderModule(vk->device, &ci, NULL, &sm);
    free(buf);
    return sm;
}

static int f3_create_pipe(const WlVkDispatch *vk, const char *dir, const char *spv_name,
                          const VkDescriptorSetLayoutBinding *binds, uint32_t nbinds,
                          uint32_t pc_bytes,
                          VkDescriptorSetLayout *out_dsl, VkPipelineLayout *out_pl, VkPipeline *out_pipe) {
    VkShaderModule sm = f3_load_spv(vk, dir, spv_name);
    if (!sm) return 0;
    VkDescriptorSetLayoutCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = nbinds, .pBindings = binds,
    };
    if (vk->CreateDescriptorSetLayout(vk->device, &dci, NULL, out_dsl) != VK_SUCCESS) {
        vk->DestroyShaderModule(vk->device, sm, NULL);
        return 0;
    }
    VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, pc_bytes };
    VkPipelineLayoutCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = out_dsl,
        .pushConstantRangeCount = pc_bytes ? 1u : 0u, .pPushConstantRanges = pc_bytes ? &pcr : NULL,
    };
    if (vk->CreatePipelineLayout(vk->device, &pci, NULL, out_pl) != VK_SUCCESS) {
        vk->DestroyShaderModule(vk->device, sm, NULL);
        return 0;
    }
    VkComputePipelineCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main" },
        .layout = *out_pl,
    };
    VkResult r = vk->CreateComputePipelines(vk->device, VK_NULL_HANDLE, 1, &cpci, NULL, out_pipe);
    vk->DestroyShaderModule(vk->device, sm, NULL);
    return r == VK_SUCCESS;
}

static void f3_img_bar_asp(const WlVkDispatch *vk, VkCommandBuffer cb, VkImage img,
                           VkImageAspectFlags aspect,
                           VkImageLayout oldL, VkImageLayout newL,
                           VkPipelineStageFlags srcS, VkPipelineStageFlags dstS,
                           VkAccessFlags srcA, VkAccessFlags dstA) {
    VkImageMemoryBarrier bar = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = srcA, .dstAccessMask = dstA,
        .oldLayout = oldL, .newLayout = newL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img,
        .subresourceRange = { aspect, 0, 1, 0, 1 },
    };
    vk->CmdPipelineBarrier(cb, srcS, dstS, 0, 0, NULL, 0, NULL, 1, &bar);
}

static void f3_img_bar(const WlVkDispatch *vk, VkCommandBuffer cb, VkImage img,
                       VkImageLayout oldL, VkImageLayout newL,
                       VkPipelineStageFlags srcS, VkPipelineStageFlags dstS,
                       VkAccessFlags srcA, VkAccessFlags dstA) {
    f3_img_bar_asp(vk, cb, img, VK_IMAGE_ASPECT_COLOR_BIT, oldL, newL, srcS, dstS, srcA, dstA);
}

static VkImageView f3_get_view(WlFsr3Gpu *g, VkImage img, VkFormat fmt, VkImageAspectFlags aspect) {
    for (int i = 0; i < g->vcache_n; i++) {
        if (g->vcache[i].img == img && g->vcache[i].fmt == fmt && g->vcache[i].aspect == aspect)
            return g->vcache[i].view;
    }
    VkImageViewCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
        .subresourceRange = { aspect, 0, 1, 0, 1 },
    };
    VkImageView v = VK_NULL_HANDLE;
    if (g->vk.CreateImageView(g->vk.device, &ci, NULL, &v) != VK_SUCCESS) return VK_NULL_HANDLE;
    if (g->vcache_n >= F3_VIEW_CACHE) {
        g->vk.DestroyImageView(g->vk.device, g->vcache[0].view, NULL);
        memmove(&g->vcache[0], &g->vcache[1], (F3_VIEW_CACHE - 1) * sizeof(F3ViewEnt));
        g->vcache_n--;
    }
    g->vcache[g->vcache_n++] = (F3ViewEnt){ img, fmt, aspect, v };
    return v;
}

static int f3_ensure_targets(WlFsr3Gpu *g, uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh) {
    int lr_changed = (!g->dilated_mv.img || g->dilated_mv.w != rw || g->dilated_mv.h != rh);
    int hr_changed = (!g->out_img.img || g->out_img.w != ow || g->out_img.h != oh);
    if (!lr_changed && !hr_changed) return 1;

    if (g->vk.DeviceWaitIdle) g->vk.DeviceWaitIdle(g->vk.device);

    const VkImageUsageFlags rw_use = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    const VkImageUsageFlags out_use = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

    if (lr_changed) {
        f3_destroy_img(&g->vk, &g->dilated_mv);
        f3_destroy_img(&g->vk, &g->lock_mask);
        if (!f3_create_img(&g->vk, &g->dilated_mv, rw, rh, VK_FORMAT_R16G16_SFLOAT, rw_use) ||
            !f3_create_img(&g->vk, &g->lock_mask,  rw, rh, VK_FORMAT_R16G16B16A16_SFLOAT, rw_use)) {
            return 0;
        }
    }
    if (hr_changed) {
        f3_destroy_img(&g->vk, &g->hist_img[0]);
        f3_destroy_img(&g->vk, &g->hist_img[1]);
        f3_destroy_img(&g->vk, &g->out_img);
        if (!f3_create_img(&g->vk, &g->hist_img[0], ow, oh, VK_FORMAT_R16G16B16A16_SFLOAT, rw_use) ||
            !f3_create_img(&g->vk, &g->hist_img[1], ow, oh, VK_FORMAT_R16G16B16A16_SFLOAT, rw_use) ||
            !f3_create_img(&g->vk, &g->out_img,     ow, oh, VK_FORMAT_R16G16B16A16_SFLOAT, out_use)) {
            return 0;
        }
        g->need_reset = 1;
    }

    // Bind static internal images for both ping-pong slots
    for (int s = 0; s < 2; s++) {
        int prev = s ^ 1;
        VkDescriptorImageInfo mv_st  = { VK_NULL_HANDLE, g->dilated_mv.view, VK_IMAGE_LAYOUT_GENERAL };
        VkDescriptorImageInfo lk_st  = { VK_NULL_HANDLE, g->lock_mask.view,  VK_IMAGE_LAYOUT_GENERAL };
        VkWriteDescriptorSet w_prep[2] = {
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g->ds_prep[s], .dstBinding = 3, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &mv_st },
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g->ds_prep[s], .dstBinding = 4, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &lk_st },
        };
        g->vk.UpdateDescriptorSets(g->vk.device, 2, w_prep, 0, NULL);

        VkDescriptorImageInfo mv_ro   = { g->sampler_nearest, g->dilated_mv.view,    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        VkDescriptorImageInfo lk_ro   = { g->sampler_nearest, g->lock_mask.view,     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        VkDescriptorImageInfo hp_ro   = { g->sampler_linear,  g->hist_img[prev].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        VkDescriptorImageInfo hc_st   = { VK_NULL_HANDLE,     g->hist_img[s].view,    VK_IMAGE_LAYOUT_GENERAL };
        VkWriteDescriptorSet w_acc[4] = {
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g->ds_accum[s], .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &mv_ro },
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g->ds_accum[s], .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &lk_ro },
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g->ds_accum[s], .dstBinding = 3, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &hp_ro },
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g->ds_accum[s], .dstBinding = 4, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          .pImageInfo = &hc_st },
        };
        g->vk.UpdateDescriptorSets(g->vk.device, 4, w_acc, 0, NULL);

        VkDescriptorImageInfo hc_ro  = { g->sampler_nearest, g->hist_img[s].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        VkDescriptorImageInfo out_st = { VK_NULL_HANDLE,     g->out_img.view,     VK_IMAGE_LAYOUT_GENERAL };
        VkWriteDescriptorSet w_rcas[2] = {
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g->ds_rcas[s], .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &hc_ro },
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g->ds_rcas[s], .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          .pImageInfo = &out_st },
        };
        g->vk.UpdateDescriptorSets(g->vk.device, 2, w_rcas, 0, NULL);
    }

    F3_LOGI("GPU FSR 3.1 targets ready (render=%ux%u -> output=%ux%u)", rw, rh, ow, oh);
    return 1;
}

WlFsr3Gpu *wl_fsr3_gpu_create(const WlVkDispatch *vk, const char *fsr4_dir) {
    if (!vk || !fsr4_dir || !*fsr4_dir) return NULL;
    if (!vk->CreateDescriptorPool || !vk->AllocateDescriptorSets ||
        !vk->UpdateDescriptorSets || !vk->CmdBindDescriptorSets) return NULL;

    char test_p[640];
    snprintf(test_p, sizeof test_p, "%s/fsr3_prepare.spv", fsr4_dir);
    if (access(test_p, R_OK) != 0) return NULL;

    WlFsr3Gpu *g = (WlFsr3Gpu *)calloc(1, sizeof *g);
    if (!g) return NULL;
    g->vk = *vk;
    snprintf(g->dir, sizeof g->dir, "%s", fsr4_dir);
    g->need_reset = 1;

    VkSamplerCreateInfo sci_lin = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
    };
    VkSamplerCreateInfo sci_near = sci_lin;
    sci_near.magFilter = VK_FILTER_NEAREST;
    sci_near.minFilter = VK_FILTER_NEAREST;
    if (vk->CreateSampler(vk->device, &sci_lin, NULL, &g->sampler_linear) != VK_SUCCESS ||
        vk->CreateSampler(vk->device, &sci_near, NULL, &g->sampler_nearest) != VK_SUCCESS) goto fail;

    VkDescriptorSetLayoutBinding b_prep[7] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {6, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
    };
    VkDescriptorSetLayoutBinding b_accum[6] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
    };
    VkDescriptorSetLayoutBinding b_rcas[3] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
    };

    if (!f3_create_pipe(vk, fsr4_dir, "fsr3_prepare.spv",    b_prep,  7, sizeof(F3PC), &g->dsl_prep,  &g->pl_prep,  &g->pipe_prep) ||
        !f3_create_pipe(vk, fsr4_dir, "fsr3_accumulate.spv", b_accum, 6, sizeof(F3PC), &g->dsl_accum, &g->pl_accum, &g->pipe_accum) ||
        !f3_create_pipe(vk, fsr4_dir, "fsr3_rcas.spv",       b_rcas,  3, sizeof(F3PC), &g->dsl_rcas,  &g->pl_rcas,  &g->pipe_rcas)) {
        F3_LOGE("failed to create GPU FSR 3.1 compute pipelines (dir=%s)", fsr4_dir);
        goto fail;
    }

    VkDescriptorPoolSize psizes[2] = {
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 32 },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 12 },
    };
    VkDescriptorPoolCreateInfo dpci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 6, .poolSizeCount = 2, .pPoolSizes = psizes,
    };
    if (vk->CreateDescriptorPool(vk->device, &dpci, NULL, &g->dpool) != VK_SUCCESS) goto fail;

    VkDescriptorSetLayout layouts[6] = {
        g->dsl_prep, g->dsl_prep, g->dsl_accum, g->dsl_accum, g->dsl_rcas, g->dsl_rcas
    };
    VkDescriptorSet sets[6];
    VkDescriptorSetAllocateInfo dsai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = g->dpool, .descriptorSetCount = 6, .pSetLayouts = layouts,
    };
    if (vk->AllocateDescriptorSets(vk->device, &dsai, sets) != VK_SUCCESS) goto fail;
    g->ds_prep[0]  = sets[0]; g->ds_prep[1]  = sets[1];
    g->ds_accum[0] = sets[2]; g->ds_accum[1] = sets[3];
    g->ds_rcas[0]  = sets[4]; g->ds_rcas[1]  = sets[5];

    if (!f3_create_img(vk, &g->dummy_img, 1, 1, VK_FORMAT_R16G16_SFLOAT,
                       VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        goto fail;
    }

    wl_gpu_timer_init(&g->timer, vk);
    g->ready = 1;
    F3_LOGI("Native Vulkan GPU FSR 3.1 temporal upscaler READY (0 NPU watts, 0 extra frame latency)");
    return g;

fail:
    wl_fsr3_gpu_destroy(g);
    return NULL;
}

void wl_fsr3_gpu_reset(WlFsr3Gpu *g) {
    if (!g) return;
    g->need_reset = 1;
    g->have_prev_jitter = 0;
}

int wl_fsr3_gpu_is_ready(const WlFsr3Gpu *g) {
    return g && g->ready;
}

int wl_fsr3_gpu_dispatch(WlFsr3Gpu *g, VkCommandBuffer cb,
                         const WlFsr4FrameDesc *frame,
                         VkImage color_img, VkFormat color_fmt, uint32_t cw, uint32_t ch,
                         VkImage depth_img, VkFormat depth_fmt,
                         VkImage motion_img, VkFormat motion_fmt,
                         VkImage out_img, uint32_t ow, uint32_t oh,
                         float sharpness,
                         uint32_t *out_gpu_us,
                         uint64_t *out_dispatches,
                         const char **out_reason) {
    if (!g || !g->ready || !cb || !frame) return 0;

    uint32_t rw = frame->render_w ? frame->render_w : cw;
    uint32_t rh = frame->render_h ? frame->render_h : ch;
    if (cw && rw > cw) rw = cw;
    if (ch && rh > ch) rh = ch;
    if (!rw || !rh || !ow || !oh) return 0;

    if (!f3_ensure_targets(g, rw, rh, ow, oh)) {
        if (out_reason) *out_reason = "fsr3_alloc_failed";
        return 0;
    }

    VkImageView color_v = f3_get_view(g, color_img, color_fmt, VK_IMAGE_ASPECT_COLOR_BIT);
    if (!color_v) {
        if (out_reason) *out_reason = "fsr3_view_failed";
        return 0;
    }
    VkImageView mv_v = (motion_img != VK_NULL_HANDLE && motion_fmt != VK_FORMAT_UNDEFINED)
        ? f3_get_view(g, motion_img, motion_fmt, VK_IMAGE_ASPECT_COLOR_BIT)
        : g->dummy_img.view;
    if (!mv_v) mv_v = g->dummy_img.view;

    int has_depth = 0;
    VkImageView dep_v = g->dummy_img.view;
    VkImageAspectFlags dep_bar_asp = VK_IMAGE_ASPECT_COLOR_BIT;
    if (depth_img != VK_NULL_HANDLE && depth_fmt != VK_FORMAT_UNDEFINED) {
        VkImageAspectFlags v_asp = f3_is_depth_fmt(depth_fmt) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        VkImageView dv = f3_get_view(g, depth_img, depth_fmt, v_asp);
        if (dv) {
            dep_v = dv;
            dep_bar_asp = f3_depth_bar_aspect(depth_fmt);
            has_depth = 1;
        }
    }

    // Optional Reactive / DLSS BiasCurrentColorMask + 1x1 ExposureTexture (eliminates RDR2 DLSS artifacts!)
    int has_reactive = 0;
    VkImage react_img = (VkImage)(uintptr_t)frame->reactive.vk_image;
    VkFormat react_fmt = (VkFormat)frame->reactive.vk_format;
    VkImageView react_v = g->dummy_img.view;
    if (react_img != VK_NULL_HANDLE) {
        if (react_fmt == VK_FORMAT_UNDEFINED) {
            wl_fsr4_lookup_image_info(g->vk.device, react_img, &react_fmt, NULL, NULL, NULL);
        }
        VkImageView rv = frame->reactive.vk_view ? (VkImageView)(uintptr_t)frame->reactive.vk_view
                         : (react_fmt != VK_FORMAT_UNDEFINED ? f3_get_view(g, react_img, react_fmt, VK_IMAGE_ASPECT_COLOR_BIT) : VK_NULL_HANDLE);
        if (rv) { react_v = rv; has_reactive = 1; }
    }

    int has_expo_tex = 0;
    VkImage expo_img = (VkImage)(uintptr_t)frame->exposure.vk_image;
    VkFormat expo_fmt = (VkFormat)frame->exposure.vk_format;
    VkImageView expo_v = g->dummy_img.view;
    if (expo_img != VK_NULL_HANDLE) {
        if (expo_fmt == VK_FORMAT_UNDEFINED) {
            wl_fsr4_lookup_image_info(g->vk.device, expo_img, &expo_fmt, NULL, NULL, NULL);
        }
        VkImageView ev = frame->exposure.vk_view ? (VkImageView)(uintptr_t)frame->exposure.vk_view
                         : (expo_fmt != VK_FORMAT_UNDEFINED ? f3_get_view(g, expo_img, expo_fmt, VK_IMAGE_ASPECT_COLOR_BIT) : VK_NULL_HANDLE);
        if (ev) { expo_v = ev; has_expo_tex = 1; }
    }

    const WlVkDispatch *vk = &g->vk;
    if (!g->dummy_img.inited) {
        f3_img_bar(vk, cb, g->dummy_img.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkClearColorValue z = { .float32 = {0.f, 0.f, 0.f, 0.f} };
        VkImageSubresourceRange sr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vk->CmdClearColorImage(cb, g->dummy_img.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &z, 1, &sr);
        f3_img_bar(vk, cb, g->dummy_img.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        g->dummy_img.inited = 1;
    }

    int cur = (int)(g->frame_idx & 1u);
    int prev = cur ^ 1;
    int do_reset = g->need_reset || !g->hist_img[prev].inited || ((frame->flags & WLFSR4_FLAG_RESET) != 0);
    g->need_reset = 0;

    // Ensure prev history image is in a valid SHADER_READ_ONLY_OPTIMAL layout on frame 0
    if (!g->hist_img[prev].inited) {
        f3_img_bar(vk, cb, g->hist_img[prev].img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkClearColorValue z = { .float32 = {0.f, 0.f, 0.f, 0.f} };
        VkImageSubresourceRange sr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vk->CmdClearColorImage(cb, g->hist_img[prev].img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &z, 1, &sr);
        f3_img_bar(vk, cb, g->hist_img[prev].img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        g->hist_img[prev].inited = 1;
    }

    // Bind current frame's game images into slot[cur] descriptors
    VkDescriptorImageInfo c_ii   = { g->sampler_nearest, color_v, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkDescriptorImageInfo d_ii   = { g->sampler_nearest, dep_v,   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkDescriptorImageInfo mv_ii  = { g->sampler_nearest, mv_v,    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkDescriptorImageInfo re_ii  = { g->sampler_nearest, react_v, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkDescriptorImageInfo ex_ii  = { g->sampler_nearest, expo_v,  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkWriteDescriptorSet w_imgs[8] = {
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g->ds_prep[cur],  .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &c_ii },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g->ds_prep[cur],  .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &d_ii },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g->ds_prep[cur],  .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &mv_ii },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g->ds_prep[cur],  .dstBinding = 5, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &re_ii },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g->ds_prep[cur],  .dstBinding = 6, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ex_ii },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g->ds_accum[cur], .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &c_ii },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g->ds_accum[cur], .dstBinding = 5, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ex_ii },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g->ds_rcas[cur],  .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ex_ii },
    };
    vk->UpdateDescriptorSets(vk->device, 8, w_imgs, 0, NULL);

    // Transition game inputs -> SHADER_READ_ONLY_OPTIMAL
    VkImageLayout c_old  = frame->color.vk_layout    ? (VkImageLayout)frame->color.vk_layout    : VK_IMAGE_LAYOUT_GENERAL;
    VkImageLayout m_old  = frame->motion.vk_layout   ? (VkImageLayout)frame->motion.vk_layout   : VK_IMAGE_LAYOUT_GENERAL;
    VkImageLayout d_old  = frame->depth.vk_layout    ? (VkImageLayout)frame->depth.vk_layout    : VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    VkImageLayout re_old = frame->reactive.vk_layout ? (VkImageLayout)frame->reactive.vk_layout : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkImageLayout ex_old = frame->exposure.vk_layout ? (VkImageLayout)frame->exposure.vk_layout : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    if (c_old != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        f3_img_bar(vk, cb, color_img, c_old, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                   VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    if (motion_img != VK_NULL_HANDLE && m_old != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        f3_img_bar(vk, cb, motion_img, m_old, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                   VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    if (has_depth && d_old != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        f3_img_bar_asp(vk, cb, depth_img, dep_bar_asp, d_old, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    if (has_reactive && re_old != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        f3_img_bar(vk, cb, react_img, re_old, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                   VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    if (has_expo_tex && ex_old != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        f3_img_bar(vk, cb, expo_img, ex_old, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                   VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    }

    int disp_res_mv = (frame->flags & WLFSR4_FLAG_DISPLAY_RES_MV) != 0;
    float mv_res_w = (float)(disp_res_mv ? ow : rw);
    float mv_res_h = (float)(disp_res_mv ? oh : rh);
    float mvsx = (frame->mv_scale_x != 0.f ? frame->mv_scale_x : 1.f) / mv_res_w;
    float mvsy = (frame->mv_scale_y != 0.f ? frame->mv_scale_y : 1.f) / mv_res_h;

    float jcx = 0.f, jcy = 0.f;
    if ((frame->flags & WLFSR4_FLAG_MV_JITTERED) && g->have_prev_jitter && !do_reset) {
        jcx = (g->prev_jitter_x - frame->jitter_x) / (float)rw;
        jcy = (g->prev_jitter_y - frame->jitter_y) / (float)rh;
    }
    g->prev_jitter_x = frame->jitter_x;
    g->prev_jitter_y = frame->jitter_y;
    g->have_prev_jitter = 1;

    float expo = (isfinite(frame->pre_exposure) && frame->pre_exposure > 1e-4f) ? frame->pre_exposure : 1.f;
    float sharp = sharpness;
    if (!isfinite(sharp) || sharp < 0.0f) sharp = (isfinite(frame->sharpness) && frame->sharpness >= 0.05f) ? frame->sharpness : 0.55f;
    if (sharp > 1.0f) sharp = 1.0f;

    uint32_t tslot = wl_gpu_timer_begin(&g->timer, vk, cb);

    uint32_t pc_flags = 0u;
    if (has_depth) pc_flags |= 1u;
    if (frame->flags & WLFSR4_FLAG_DEPTH_INVERTED) pc_flags |= 2u;
    if (disp_res_mv) pc_flags |= 4u;
    if (do_reset) pc_flags |= 8u;
    if (has_reactive) pc_flags |= 16u;
    if (has_expo_tex) pc_flags |= 32u;

    uint32_t col_base   = (uint32_t)frame->color.subrect_x    | ((uint32_t)frame->color.subrect_y    << 16);
    uint32_t dep_base   = (uint32_t)frame->depth.subrect_x    | ((uint32_t)frame->depth.subrect_y    << 16);
    uint32_t mv_base    = (uint32_t)frame->motion.subrect_x   | ((uint32_t)frame->motion.subrect_y   << 16);
    uint32_t react_base = (uint32_t)frame->reactive.subrect_x | ((uint32_t)frame->reactive.subrect_y << 16);

    F3PC pc = {
        frame->jitter_x, frame->jitter_y,
        mvsx, mvsy, jcx, jcy,
        expo, sharp,
        rw, rh, ow, oh,
        pc_flags, col_base, dep_base, mv_base, react_base, 0u,
    };

    // Pass 1: Prepare & Dilate Motion Vectors (rw x rh)
    f3_img_bar(vk, cb, g->dilated_mv.img,
               g->dilated_mv.inited ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
               VK_IMAGE_LAYOUT_GENERAL,
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
               VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    f3_img_bar(vk, cb, g->lock_mask.img,
               g->lock_mask.inited ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
               VK_IMAGE_LAYOUT_GENERAL,
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
               VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);

    vk->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g->pipe_prep);
    vk->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g->pl_prep, 0, 1, &g->ds_prep[cur], 0, NULL);
    vk->CmdPushConstants(cb, g->pl_prep, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vk->CmdDispatch(cb, (rw + 7u) / 8u, (rh + 7u) / 8u, 1u);
    g->dilated_mv.inited = 1;
    g->lock_mask.inited = 1;

    // Pass 2: Temporal Super-Resolution Accumulation (ow x oh)
    f3_img_bar(vk, cb, g->dilated_mv.img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
               VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    f3_img_bar(vk, cb, g->lock_mask.img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
               VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    f3_img_bar(vk, cb, g->hist_img[cur].img,
               g->hist_img[cur].inited ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
               VK_IMAGE_LAYOUT_GENERAL,
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
               VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);

    vk->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g->pipe_accum);
    vk->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g->pl_accum, 0, 1, &g->ds_accum[cur], 0, NULL);
    vk->CmdPushConstants(cb, g->pl_accum, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vk->CmdDispatch(cb, (ow + 7u) / 8u, (oh + 7u) / 8u, 1u);
    g->hist_img[cur].inited = 1;

    // Pass 3: Official AMD RCAS Sharpening (ow x oh)
    f3_img_bar(vk, cb, g->hist_img[cur].img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
               VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    f3_img_bar(vk, cb, g->out_img.img,
               g->out_img.inited ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
               VK_IMAGE_LAYOUT_GENERAL,
               VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
               VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);

    vk->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g->pipe_rcas);
    vk->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g->pl_rcas, 0, 1, &g->ds_rcas[cur], 0, NULL);
    vk->CmdPushConstants(cb, g->pl_rcas, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vk->CmdDispatch(cb, (ow + 7u) / 8u, (oh + 7u) / 8u, 1u);
    g->out_img.inited = 1;

    // 1:1 exact pixel copy/format-convert into the game's output image (any VkFormat!)
    VkImageLayout o_old = frame->output.vk_layout ? (VkImageLayout)frame->output.vk_layout : VK_IMAGE_LAYOUT_GENERAL;
    f3_img_bar(vk, cb, g->out_img.img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
               VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    f3_img_bar(vk, cb, out_img, o_old, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
               VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);

    int32_t ox = (int32_t)frame->output.subrect_x;
    int32_t oy = (int32_t)frame->output.subrect_y;
    VkImageBlit blit = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .srcOffsets = { {0, 0, 0}, {(int32_t)ow, (int32_t)oh, 1} },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .dstOffsets = { {ox, oy, 0}, {ox + (int32_t)ow, oy + (int32_t)oh, 1} },
    };
    vk->CmdBlitImage(cb, g->out_img.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     out_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);

    f3_img_bar(vk, cb, out_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, o_old,
               VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
               VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);

    // Restore game input layouts
    if (c_old != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        f3_img_bar(vk, cb, color_img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, c_old,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                   VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    }
    if (motion_img != VK_NULL_HANDLE && m_old != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        f3_img_bar(vk, cb, motion_img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, m_old,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                   VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    }
    if (has_depth && d_old != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        f3_img_bar_asp(vk, cb, depth_img, dep_bar_asp, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, d_old,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    }
    if (has_reactive && re_old != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        f3_img_bar(vk, cb, react_img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, re_old,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                   VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    }
    if (has_expo_tex && ex_old != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        f3_img_bar(vk, cb, expo_img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, ex_old,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                   VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    }

    wl_gpu_timer_end(&g->timer, vk, cb, tslot);
    g->frame_idx++;
    g->dispatches++;
    if (out_gpu_us) *out_gpu_us = g->timer.last_us;
    if (out_dispatches) *out_dispatches = g->dispatches;
    if (out_reason) *out_reason = "ok_fsr3_gpu";
    return 2;
}

void wl_fsr3_gpu_destroy(WlFsr3Gpu *g) {
    if (!g) return;
    const WlVkDispatch *vk = &g->vk;
    wl_gpu_timer_destroy(&g->timer, vk);
    for (int i = 0; i < g->vcache_n; i++) {
        if (g->vcache[i].view) vk->DestroyImageView(vk->device, g->vcache[i].view, NULL);
    }
    f3_destroy_img(vk, &g->dilated_mv);
    f3_destroy_img(vk, &g->lock_mask);
    f3_destroy_img(vk, &g->hist_img[0]);
    f3_destroy_img(vk, &g->hist_img[1]);
    f3_destroy_img(vk, &g->out_img);
    f3_destroy_img(vk, &g->dummy_img);
    if (g->dpool) vk->DestroyDescriptorPool(vk->device, g->dpool, NULL);
    if (g->pipe_prep) vk->DestroyPipeline(vk->device, g->pipe_prep, NULL);
    if (g->pipe_accum) vk->DestroyPipeline(vk->device, g->pipe_accum, NULL);
    if (g->pipe_rcas) vk->DestroyPipeline(vk->device, g->pipe_rcas, NULL);
    if (g->pl_prep) vk->DestroyPipelineLayout(vk->device, g->pl_prep, NULL);
    if (g->pl_accum) vk->DestroyPipelineLayout(vk->device, g->pl_accum, NULL);
    if (g->pl_rcas) vk->DestroyPipelineLayout(vk->device, g->pl_rcas, NULL);
    if (g->dsl_prep) vk->DestroyDescriptorSetLayout(vk->device, g->dsl_prep, NULL);
    if (g->dsl_accum) vk->DestroyDescriptorSetLayout(vk->device, g->dsl_accum, NULL);
    if (g->dsl_rcas) vk->DestroyDescriptorSetLayout(vk->device, g->dsl_rcas, NULL);
    if (g->sampler_linear) vk->DestroySampler(vk->device, g->sampler_linear, NULL);
    if (g->sampler_nearest) vk->DestroySampler(vk->device, g->sampler_nearest, NULL);
    free(g);
}
