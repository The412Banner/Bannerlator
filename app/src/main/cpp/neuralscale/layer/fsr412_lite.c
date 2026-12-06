// Winlator Ludashi AMD FSR 4.1.2 Lite INT8 Pipeline (GPU DP4a + Hexagon HTP v81 NPU)
//
// Ported cleanly to C99 from Vela's verified Adreno-compatible LiteContext recorder
// using AMD's genuine FidelityFX SDK v2.4.0 FSR 4.1.2 Lite SPIR-V shaders (0000..0010, 0013)
// and genuine 27,392-byte weights.bin.
#define _GNU_SOURCE
#include "fsr412_lite.h"
#include "fsr4_qnn.h"
#include "fsr_gpu_timer.h"

#include <android/log.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define L4_TAG "WinlatorFSR412Lite"
#define L4_LOGI(...) __android_log_print(ANDROID_LOG_INFO, L4_TAG, __VA_ARGS__)
#define L4_LOGW(...) __android_log_print(ANDROID_LOG_WARN, L4_TAG, __VA_ARGS__)
#define L4_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, L4_TAG, __VA_ARGS__)

enum {
    L4_OUT_W         = 1920u,
    L4_OUT_H         = 1080u,
    L4_NET_W         = 960u,
    L4_NET_H         = 540u,
    L4_MIN_RENDER_W  = 426u,
    L4_MIN_RENDER_H  = 240u,
    L4_PASSES        = 11u,
    L4_SLOTS         = 4u,
    L4_SCRATCH_BYTES = WL_FSR4_LITE_SLOT_STRIDE,
    L4_WEIGHTS_BYTES = 27392u,
    L4_VIEW_CACHE    = 64u,
    L4_IMG_HISTORY   = 0,
    L4_IMG_REPROJ    = 1,
    L4_IMG_RECURRENT = 2,
    L4_IMG_COUNTER   = 3,
    L4_IMG_MIP       = 4,
    L4_IMG_EXPOSURE  = 5,
    L4_IMG_OUT       = 6,
    L4_IMG_COUNT     = 7,
};

typedef struct {
    float inv_size[2];
    float scale[2];
    float inv_scale[2];
    float jitter[2];
    float mv_scale[2];
    float tex_size[2];
    float max_render_size[2];
    float motion_vector_jitter_cancellation[2];
    uint32_t width;
    uint32_t height;
    uint32_t reset;
    uint32_t width_lr;
    uint32_t height_lr;
    float pre_exposure;
    float previous_pre_exposure;
    uint32_t rcas_enabled;
    float rcas_sharpness;
    float padding;
} L4OptConsts;

typedef struct {
    uint32_t mips;
    uint32_t groups;
    uint32_t offset[2];
    float inverse_size[2];
    float pre_exposure;
    float pad;
} L4SpdConsts;

_Static_assert(sizeof(L4OptConsts) == 104, "L4OptConsts size");
_Static_assert(sizeof(L4SpdConsts) == 32, "L4SpdConsts size");

typedef struct {
    uint32_t binding;
    uint32_t type;
} L4Bind;

typedef struct {
    const char *spv_file;
    const char *entry;
    uint32_t groups[3];
    uint32_t ubo_binding;
    uint32_t ubo_size;
    uint32_t binding_count;
    L4Bind bindings[12];
} L4PassDesc;

// Exact AMD FidelityFX SDK v2.4.0 FSR 4.1.2 Lite 1080p tensor sizes (9 x uvec4 = 144 B)
static const uint32_t kL4TensorSizes[36] = {
    960u, 540u, 0u, 0u,
    1920u, 1080u, 0u, 0u,
    960u, 540u, 0u, 0u,
    480u, 270u, 0u, 0u,
    480u, 270u, 0u, 0u,
    960u, 540u, 0u, 0u,
    1920u, 1080u, 0u, 0u,
    1920u, 1080u, 0u, 0u,
    1920u, 1080u, 0u, 0u,
};

static const L4PassDesc kL4Passes[L4_PASSES] = {
    // 0: Aux SPD exposure
    { "0010.spv", "main", {15u, 9u, 1u}, 256u, 32u, 6u,
      {{320u,0u},{0u,2u},{128u,3u},{129u,3u},{130u,3u},{256u,6u}} },
    // 1: Prepass (writes scratch +0 = 962x542x16 int8)
    { "0000.spv", "fsr4_model_v07_fp8_no_scale_prepass", {120u, 68u, 1u}, 257u, 104u, 11u,
      {{320u,0u},{0u,2u},{1u,2u},{2u,2u},{3u,2u},{4u,2u},{17u,2u},{21u,7u},{131u,3u},{141u,7u},{257u,6u}} },
    // 2: pass0_post (halo zero pad)
    { "0001.spv", "fsr4_model_v07_fp8_no_scale_pass0_post", {94u, 1u, 1u}, 256u, 144u, 3u,
      {{320u,0u},{141u,7u},{256u,6u}} },
    // 3: pass1 (Block 1: 960x540x16 -> skip r + down 480x270x32)
    { "0002.spv", "fsr4_model_v07_fp8_no_scale_pass1", {30u, 135u, 1u}, 257u, 0u, 3u,
      {{320u,0u},{21u,7u},{141u,7u}} },
    // 4: pass1_post A
    { "0003.spv", "fsr4_model_v07_fp8_no_scale_pass1_post", {94u, 1u, 1u}, 256u, 144u, 3u,
      {{320u,0u},{141u,7u},{256u,6u}} },
    // 5: pass1_post B
    { "0004.spv", "fsr4_model_v07_fp8_no_scale_pass1_post", {47u, 1u, 1u}, 256u, 144u, 3u,
      {{320u,0u},{141u,7u},{256u,6u}} },
    // 6: pass2 (Block 2: 480x270x32 -> 480x270x32)
    { "0005.spv", "fsr4_model_v07_fp8_no_scale_pass2", {8u, 270u, 1u}, 256u, 144u, 4u,
      {{320u,0u},{21u,7u},{141u,7u},{256u,6u}} },
    // 7: pass2_post
    { "0006.spv", "fsr4_model_v07_fp8_no_scale_pass2_post", {47u, 1u, 1u}, 256u, 144u, 3u,
      {{320u,0u},{141u,7u},{256u,6u}} },
    // 8: pass3 (Block 3: 480x270x32 -> upsample 2x + skip r -> 960x540x16 at +16684928)
    { "0007.spv", "fsr4_model_v07_fp8_no_scale_pass3", {8u, 270u, 1u}, 256u, 144u, 4u,
      {{320u,0u},{21u,7u},{141u,7u},{256u,6u}} },
    // 9: pass3_post
    { "0008.spv", "fsr4_model_v07_fp8_no_scale_pass3_post", {94u, 1u, 1u}, 256u, 144u, 3u,
      {{320u,0u},{141u,7u},{256u,6u}} },
    // 10: K1 Postpass (960x540x16 -> feature plane at scratch +0), followed by K2 (0013.spv)
    { "0009.spv", "fsr4_model_v07_fp8_no_scale_postpass", {60u, 34u, 1u}, 257u, 104u, 9u,
      {{320u,0u},{3u,2u},{9u,2u},{17u,2u},{129u,3u},{130u,3u},{134u,3u},{141u,7u},{257u,6u}} },
};

typedef struct {
    VkBuffer buf;
    VkDeviceMemory mem;
    uint8_t *mapped;
    VkDeviceSize size;
} L4Buf;

typedef struct {
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
    VkFormat fmt;
    uint32_t w, h;
} L4Img;

typedef struct {
    VkImage img;
    VkFormat fmt;
    VkImageAspectFlags aspect;
    VkImageView view;
} L4ViewEnt;

struct WlFsr412Lite {
    WlVkDispatch vk;
    char dir[512];
    char power_mode[32];
    char fail_reason[64];
    int gpu_ready;
    int sg32;
    int initialized;
    int need_reset;
    int spd_was_run;
    int direct_out_logged;
    int skip_spd_logged;
    uint32_t mip_w, mip_h;

    VkDeviceSize ubo_stride;
    VkSampler sampler;
    VkDescriptorSetLayout dsl[L4_PASSES];
    VkPipelineLayout pl[L4_PASSES];
    VkPipeline pipe[L4_PASSES];
    VkPipeline pipe_k2;

    L4Img imgs[L4_IMG_COUNT];
    L4Buf scratch;
    L4Buf weights;
    L4Buf staging;
    L4Buf ubo;

    VkDescriptorPool dpool;
    VkDescriptorSet sets[L4_SLOTS][L4_PASSES];
    uint32_t slot_idx;

    float prev_exposure;
    float prev_jx, prev_jy;
    int have_prev_j;
    uint64_t dispatches;
    WlGpuTimer timer;

    // Optional Hexagon HTP v81 NPU offload for passes 3..9 (initialized lazily when NPU mode selected)
    volatile int npu_init_state; // 0=not started, 1=compiling, 2=ready, -1=failed
    int npu_init_started;
    pthread_t npu_init_thr;
    wl_fsr4_qnn *npu_qnn;
    int npu_vk_bound;
    int npu_ahb_staging;
    char npu_fail_reason[64];

    // Zero-copy AHB-backed scratch[0..1] for Hexagon HTP v81 (ZERO pack/unpack shaders!)
    VkDeviceMemory npu_ahb_mem;
    uint8_t *npu_ahb_mapped;
    VkBuffer npu_scratch_buf[2];
    int npu_scratch_inited;
    L4Buf npu_retire_buf;
    L4Img npu_color_copy[2];
    L4OptConsts npu_prev_c[2];
    int npu_slot_meta_valid[2];
    uint32_t npu_slot_rw[2], npu_slot_rh[2];

    // Sync/Async HTP worker + events for zero-latency Sync & non-blocking Async mode
    VkEvent ev_e1[2];
    VkEvent ev_e2[2];
    VkEvent ev_async_done[2];
    uint32_t diag_frames;
    int64_t diag_t0_ns;
    uint64_t diag_cpu_wait_us;
    uint64_t diag_htp_us;
    uint64_t diag_gpu_us;
    pthread_mutex_t npu_mu;
    pthread_cond_t npu_cv;
    pthread_cond_t npu_done_cv;
    pthread_t npu_thr;
    int npu_thr_started;
    volatile int npu_stop;
    int npu_q_slot[4];
    int npu_q_sync[4];
    uint32_t npu_q_seq[4];
    uint32_t npu_q_head;
    uint32_t npu_q_tail;
    int npu_slot_submitted[2];
    int npu_slot_done[2];
    uint32_t npu_frame_idx;
    uint32_t last_htp_us;

    L4ViewEnt vcache[L4_VIEW_CACHE];
    int vcache_n;
};

static uint32_t l4_find_mem(const WlVkDispatch *vk, uint32_t bits, VkMemoryPropertyFlags want) {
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

static int l4_make_buf(const WlVkDispatch *vk, L4Buf *b, VkDeviceSize sz,
                       VkBufferUsageFlags usage, int host) {
    memset(b, 0, sizeof *b);
    b->size = sz;
    VkBufferCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = sz, .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    if (vk->CreateBuffer(vk->device, &ci, NULL, &b->buf) != VK_SUCCESS) return 0;
    VkMemoryRequirements mr;
    vk->GetBufferMemoryRequirements(vk->device, b->buf, &mr);
    VkMemoryPropertyFlags want = host ? (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
                                      : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    uint32_t mt = l4_find_mem(vk, mr.memoryTypeBits, want);
    if (mt == UINT32_MAX) return 0;
    VkMemoryAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size, .memoryTypeIndex = mt,
    };
    if (vk->AllocateMemory(vk->device, &ai, NULL, &b->mem) != VK_SUCCESS) return 0;
    if (vk->BindBufferMemory(vk->device, b->buf, b->mem, 0) != VK_SUCCESS) return 0;
    if (host) {
        void *p = NULL;
        if (vk->MapMemory(vk->device, b->mem, 0, sz, 0, &p) != VK_SUCCESS || !p) return 0;
        b->mapped = (uint8_t *)p;
    }
    return 1;
}

static void l4_free_buf(const WlVkDispatch *vk, L4Buf *b) {
    if (b->mapped && b->mem) vk->UnmapMemory(vk->device, b->mem);
    if (b->buf) vk->DestroyBuffer(vk->device, b->buf, NULL);
    if (b->mem) vk->FreeMemory(vk->device, b->mem, NULL);
    memset(b, 0, sizeof *b);
}

static int l4_make_img(const WlVkDispatch *vk, L4Img *im, uint32_t w, uint32_t h,
                       VkFormat fmt, VkImageUsageFlags usage) {
    memset(im, 0, sizeof *im);
    im->w = w; im->h = h; im->fmt = fmt;
    VkImageCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = fmt, .extent = {w, h, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    if (vk->CreateImage(vk->device, &ci, NULL, &im->img) != VK_SUCCESS) return 0;
    VkMemoryRequirements mr;
    vk->GetImageMemoryRequirements(vk->device, im->img, &mr);
    uint32_t mt = l4_find_mem(vk, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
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

static void l4_free_img(const WlVkDispatch *vk, L4Img *im) {
    if (im->view) vk->DestroyImageView(vk->device, im->view, NULL);
    if (im->img) vk->DestroyImage(vk->device, im->img, NULL);
    if (im->mem) vk->FreeMemory(vk->device, im->mem, NULL);
    memset(im, 0, sizeof *im);
}

static void l4_img_bar_asp(const WlVkDispatch *vk, VkCommandBuffer cb, VkImage img,
                           VkImageAspectFlags asp, VkImageLayout oldL, VkImageLayout newL,
                           VkPipelineStageFlags srcS, VkPipelineStageFlags dstS,
                           VkAccessFlags srcA, VkAccessFlags dstA) {
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = srcA, .dstAccessMask = dstA,
        .oldLayout = oldL, .newLayout = newL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img,
        .subresourceRange = { asp, 0, 1, 0, 1 },
    };
    vk->CmdPipelineBarrier(cb, srcS, dstS, 0, 0, NULL, 0, NULL, 1, &b);
}

static void l4_mem_bar(const WlVkDispatch *vk, VkCommandBuffer cb,
                       VkPipelineStageFlags srcS, VkPipelineStageFlags dstS,
                       VkAccessFlags srcA, VkAccessFlags dstA) {
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = srcA, .dstAccessMask = dstA,
    };
    vk->CmdPipelineBarrier(cb, srcS, dstS, 0, 1, &mb, 0, NULL, 0, NULL);
}

static VkImageAspectFlags l4_depth_aspect(VkFormat fmt) {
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

static VkImageView l4_get_view(WlFsr412Lite *c, VkImage img, VkFormat fmt, VkImageAspectFlags asp) {
    for (int i = 0; i < c->vcache_n; i++) {
        if (c->vcache[i].img == img && c->vcache[i].fmt == fmt && c->vcache[i].aspect == asp)
            return c->vcache[i].view;
    }
    VkImageViewCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
        .subresourceRange = { asp, 0, 1, 0, 1 },
    };
    VkImageView v = VK_NULL_HANDLE;
    if (c->vk.CreateImageView(c->vk.device, &ci, NULL, &v) != VK_SUCCESS) return VK_NULL_HANDLE;
    if (c->vcache_n < L4_VIEW_CACHE) {
        c->vcache[c->vcache_n++] = (L4ViewEnt){ img, fmt, asp, v };
    }
    return v;
}

static uint8_t *l4_read_file(const char *path, size_t *out_sz) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz <= 0 || sz > 16L * 1024L * 1024L) { fclose(f); return NULL; }
    rewind(f);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf || fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        fclose(f); free(buf); return NULL;
    }
    fclose(f);
    *out_sz = (size_t)sz;
    return buf;
}

static VkPipeline l4_load_pipe(const WlVkDispatch *vk, const char *dir, const char *file,
                               const char *entry, VkPipelineLayout layout, int sg32) {
    char path[640];
    snprintf(path, sizeof path, "%s/fsr412_lite/%s", dir, file);
    size_t sz = 0;
    uint8_t *code = l4_read_file(path, &sz);
    if (!code || (sz & 3u) != 0) {
        free(code);
        L4_LOGE("Missing FSR 4.1.2 Lite shader: %s", path);
        return VK_NULL_HANDLE;
    }
    VkShaderModuleCreateInfo sc = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sz, .pCode = (const uint32_t *)code,
    };
    VkShaderModule sm = VK_NULL_HANDLE;
    VkResult r = vk->CreateShaderModule(vk->device, &sc, NULL, &sm);
    free(code);
    if (r != VK_SUCCESS || !sm) {
        L4_LOGE("CreateShaderModule(%s) failed (%d)", file, r);
        return VK_NULL_HANDLE;
    }
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO,
        .requiredSubgroupSize = 32u,
    };
    VkComputePipelineCreateInfo pc = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .pNext = sg32 ? &rs : NULL,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = sm, .pName = entry,
        },
        .layout = layout,
    };
    VkPipeline p = VK_NULL_HANDLE;
    r = vk->CreateComputePipelines(vk->device, VK_NULL_HANDLE, 1, &pc, NULL, &p);
    vk->DestroyShaderModule(vk->device, sm, NULL);
    if (r != VK_SUCCESS) {
        L4_LOGE("CreateComputePipelines(%s:%s) failed (%d)", file, entry, r);
        return VK_NULL_HANDLE;
    }
    return p;
}

// ---- Optional Hexagon HTP v81 NPU offload worker for FSR 4.1.2 Lite (Zero-Copy AHB Scratch) ----
static void *l4_npu_init_worker(void *arg) {
    WlFsr412Lite *c = (WlFsr412Lite *)arg;
    const uint64_t in_offs[2]  = {
        0u,
        (uint64_t)WL_FSR4_LITE_SLOT_STRIDE
    };
    const uint64_t out_offs[2] = {
        (uint64_t)WL_FSR4_LITE_OUT_OFFSET,
        (uint64_t)WL_FSR4_LITE_SLOT_STRIDE + (uint64_t)WL_FSR4_LITE_OUT_OFFSET
    };
    // Prefer pure native SFIXED_POINT_8 graph (0 Convert ops, saves ~33 MB/frame NPU DRAM traffic);
    // automatically fall back to U8-core zero-copy graph if HTP rejects any S8 op.
    const char *used_graph = "S8 (0 Convert ops)";
    wl_fsr4_qnn *q = wl_fsr4_qnn_init_wpack_layout(
        c->dir, "fsr412_lite/fsr412_lite_zc_s8.wpack",
        "v81/fsr412_lite_zc_s8_cache.bin", "fsr412_lite_zc_s8",
        c->power_mode, WL_FSR4_LITE_AHB_BYTES, in_offs, out_offs);
    if (!q) {
        L4_LOGW("FSR 4.1.2 Lite native S8 NPU graph failed (%s); falling back to ZC U8 graph", wl_fsr4_qnn_last_error());
        used_graph = "U8 fallback";
        q = wl_fsr4_qnn_init_wpack_layout(
            c->dir, "fsr412_lite/fsr412_lite_zc_i8.wpack",
            "v81/fsr412_lite_zc_i8_cache.bin", "fsr412_lite_zc_i8",
            c->power_mode, WL_FSR4_LITE_AHB_BYTES, in_offs, out_offs);
    }
    if (!q) {
        snprintf(c->npu_fail_reason, sizeof c->npu_fail_reason, "%s", wl_fsr4_qnn_last_error());
        L4_LOGW("FSR 4.1.2 Lite ZC NPU init failed (%s) — GPU DP4a path remains active", c->npu_fail_reason);
        __atomic_store_n(&c->npu_init_state, -1, __ATOMIC_RELEASE);
        return NULL;
    }
    c->npu_qnn = q;
    __atomic_store_n(&c->npu_init_state, 2, __ATOMIC_RELEASE);
    L4_LOGI("FSR 4.1.2 Lite INT8 Zero-Copy Hexagon HTP v81 NPU graph READY [%s] (0 pack/unpack shaders)!", used_graph);
    return NULL;
}

static const char *l4_htp_gear_mode(int gear, const char *base_mode) {
    if (gear <= 0) return "async_eco";
    if (gear == 1) return "async_mid";
    return (base_mode && *base_mode) ? base_mode : "balanced";
}

static void *l4_npu_exec_worker(void *arg) {
    WlFsr412Lite *c = (WlFsr412Lite *)arg;
    wl_fsr4_pin_worker_non_prime("fsr412_lite_npu");

    const int is_burst_override = (strcmp(c->power_mode, "burst") == 0);
    int htp_gear = is_burst_override ? 2 : 0; // Async starts in async_eco (0 -> async_mid -> balanced)
    int last_was_sync = -1;
    int htp_is_idle = 0;
    double ema_frame_ms = 22.0;
    double ema_htp_ms = 0.0;
    double ema_pre_us = 0.0;
    int high_pressure_frames = 0;
    int low_pressure_frames = 0;
    int64_t last_dispatch_ns = 0;

    for (;;) {
        pthread_mutex_lock(&c->npu_mu);
        while (c->npu_q_head == c->npu_q_tail && !c->npu_stop) {
            if (!htp_is_idle && c->npu_qnn) {
                struct timespec dl;
                clock_gettime(CLOCK_REALTIME, &dl);
                dl.tv_nsec += 500000000L; // 500 ms idle drop-off -> release HTP/Bus/HMX vote
                if (dl.tv_nsec >= 1000000000L) { dl.tv_sec++; dl.tv_nsec -= 1000000000L; }
                int wrc = pthread_cond_timedwait(&c->npu_cv, &c->npu_mu, &dl);
                if (wrc == ETIMEDOUT && c->npu_q_head == c->npu_q_tail && !c->npu_stop) {
                    pthread_mutex_unlock(&c->npu_mu);
                    wl_fsr4_qnn_set_power_mode("idle");
                    htp_is_idle = 1;
                    pthread_mutex_lock(&c->npu_mu);
                }
            } else {
                pthread_cond_wait(&c->npu_cv, &c->npu_mu);
            }
        }
        if (c->npu_stop) {
            pthread_mutex_unlock(&c->npu_mu);
            break;
        }
        uint32_t qi = c->npu_q_head & 3u;
        int slot = c->npu_q_slot[qi];
        int is_sync = c->npu_q_sync[qi];
        uint32_t seq = c->npu_q_seq[qi];
        c->npu_q_head++;
        pthread_mutex_unlock(&c->npu_mu);

        // Align HTP power profile to Sync vs Async and wake cleanly from idle vote drop
        if (c->npu_qnn) {
            if (is_sync) {
                if (last_was_sync != 1 || htp_is_idle) {
                    wl_fsr4_qnn_set_power_mode(c->power_mode);
                    last_was_sync = 1;
                    htp_is_idle = 0;
                    high_pressure_frames = 0;
                    low_pressure_frames = 0;
                }
            } else {
                if (last_was_sync != 0) {
                    htp_gear = is_burst_override ? 2 : 0;
                    last_was_sync = 0;
                    htp_is_idle = 0;
                    high_pressure_frames = 0;
                    low_pressure_frames = 0;
                    ema_frame_ms = 22.0;
                    ema_htp_ms = 0.0;
                    wl_fsr4_qnn_set_power_mode(l4_htp_gear_mode(htp_gear, c->power_mode));
                } else if (htp_is_idle) {
                    wl_fsr4_qnn_set_power_mode(l4_htp_gear_mode(htp_gear, c->power_mode));
                    htp_is_idle = 0;
                }
            }
        }

        // Wait for GPU to finish prepass (0000.spv) directly into npu_scratch[slot]+0 (up to 250 ms)
        int gpu_ready = 0;
        if (is_sync && c->ev_e1[slot] && c->vk.GetEventStatus) {
            // Sync mode: hybrid EMA sleep (0.70 * ema_pre_us) + short 200 us spin + 100 us fallback
            if (c->vk.GetEventStatus(c->vk.device, c->ev_e1[slot]) == VK_EVENT_SET) {
                gpu_ready = 1;
            } else {
                struct timespec t0, now;
                clock_gettime(CLOCK_MONOTONIC, &t0);
                int64_t t0_ns = (int64_t)t0.tv_sec * 1000000000LL + (int64_t)t0.tv_nsec;
                if (ema_pre_us >= 250.0 && !c->npu_stop) {
                    int64_t sleep_us = (int64_t)(ema_pre_us * 0.70);
                    if (sleep_us < 100) sleep_us = 100;
                    if (sleep_us > 12000) sleep_us = 12000;
                    struct timespec st = { 0, (long)(sleep_us * 1000LL) };
                    clock_nanosleep(CLOCK_MONOTONIC, 0, &st, NULL);
                }
                clock_gettime(CLOCK_MONOTONIC, &now);
                int64_t spin_start_ns = (int64_t)now.tv_sec * 1000000000LL + (int64_t)now.tv_nsec;
                const int64_t spin_limit_ns = 200000LL;    // <= 200 us short spin
                const int64_t max_wait_ns   = 250000000LL; // 250 ms hard timeout
                while (!c->npu_stop) {
                    if (c->vk.GetEventStatus(c->vk.device, c->ev_e1[slot]) == VK_EVENT_SET) {
                        gpu_ready = 1;
                        clock_gettime(CLOCK_MONOTONIC, &now);
                        int64_t ready_ns = (int64_t)now.tv_sec * 1000000000LL + (int64_t)now.tv_nsec;
                        double wait_us = (double)(ready_ns - t0_ns) * 1e-3;
                        if (wait_us >= 50.0 && wait_us <= 25000.0) {
                            ema_pre_us = (ema_pre_us <= 0.0) ? wait_us : (0.80 * ema_pre_us + 0.20 * wait_us);
                        }
                        break;
                    }
                    clock_gettime(CLOCK_MONOTONIC, &now);
                    int64_t now_ns = (int64_t)now.tv_sec * 1000000000LL + (int64_t)now.tv_nsec;
                    if ((now_ns - t0_ns) >= max_wait_ns) break;
                    if ((now_ns - spin_start_ns) < spin_limit_ns) {
                        sched_yield();
                    } else {
                        struct timespec ts = { 0, 100000L }; // 100 us fallback sleep
                        clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, NULL);
                    }
                }
            }
        } else if (c->npu_retire_buf.mapped) {
            // Async mode: 1 ms initial sleep + 250 us adaptive poll (~99% fewer CPU timer wakeups!)
            volatile uint32_t *rp = (volatile uint32_t *)c->npu_retire_buf.mapped;
            for (int iter = 0; iter < 1000 && !c->npu_stop; iter++) {
                uint32_t cur_seq = __atomic_load_n(&rp[slot], __ATOMIC_ACQUIRE);
                if ((int32_t)(cur_seq - seq) >= 0) {
                    gpu_ready = 1;
                    break;
                }
                struct timespec ts = { 0, (iter == 0) ? 1000000L : 250000L };
                clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, NULL);
            }
        }

        if (gpu_ready && c->npu_qnn) {
            const uint64_t off_in  = (uint64_t)slot * (uint64_t)WL_FSR4_LITE_SLOT_STRIDE;
            const uint64_t off_out = off_in + (uint64_t)WL_FSR4_LITE_OUT_OFFSET;
            if (c->npu_ahb_staging && c->npu_ahb_mapped) {
                uint8_t *qptr = (uint8_t *)wl_fsr4_qnn_mapped(c->npu_qnn);
                if (qptr) memcpy(qptr + off_in, c->npu_ahb_mapped + off_in, WL_FSR4_LITE_IN_BYTES);
            }
            double ms = 0.0;
            if (wl_fsr4_qnn_exec_offsets_zc(c->npu_qnn, slot,
                                            off_in, WL_FSR4_LITE_IN_BYTES,
                                            off_out, WL_FSR4_LITE_OUT_BYTES,
                                            !c->npu_ahb_staging, &ms)) {
                c->last_htp_us = (uint32_t)(ms * 1000.0 + 0.5);
                if (c->npu_ahb_staging && c->npu_ahb_mapped) {
                    uint8_t *qptr = (uint8_t *)wl_fsr4_qnn_mapped(c->npu_qnn);
                    if (qptr) memcpy(c->npu_ahb_mapped + off_out, qptr + off_out, WL_FSR4_LITE_OUT_BYTES);
                }

                // Closed-loop adaptive HTP gear shifting in Async mode (zero FPS loss, lowest voltage rail)
                struct timespec ts_now;
                clock_gettime(CLOCK_MONOTONIC, &ts_now);
                int64_t now_ns = (int64_t)ts_now.tv_sec * 1000000000LL + (int64_t)ts_now.tv_nsec;
                if (last_dispatch_ns > 0) {
                    double dt_ms = (double)(now_ns - last_dispatch_ns) * 1e-6;
                    if (dt_ms >= 4.0 && dt_ms <= 250.0) {
                        ema_frame_ms = 0.85 * ema_frame_ms + 0.15 * dt_ms;
                    }
                }
                last_dispatch_ns = now_ns;
                ema_htp_ms = (ema_htp_ms <= 0.0) ? ms : (0.80 * ema_htp_ms + 0.20 * ms);

                if (!is_sync && !is_burst_override) {
                    if (ema_htp_ms > 0.68 * ema_frame_ms) {
                        high_pressure_frames++;
                        low_pressure_frames = 0;
                        if (high_pressure_frames >= 10 && htp_gear < 2) {
                            htp_gear++;
                            high_pressure_frames = 0;
                            const char *next_mode = l4_htp_gear_mode(htp_gear, c->power_mode);
                            L4_LOGI("Async HTP upshift -> '%s' (ema_htp=%.2fms > 68%% of frame=%.2fms)",
                                    next_mode, ema_htp_ms, ema_frame_ms);
                            wl_fsr4_qnn_set_power_mode(next_mode);
                        }
                    } else if (ema_htp_ms < 0.42 * ema_frame_ms) {
                        low_pressure_frames++;
                        high_pressure_frames = 0;
                        if (low_pressure_frames >= 60 && htp_gear > 0) {
                            htp_gear--;
                            low_pressure_frames = 0;
                            const char *next_mode = l4_htp_gear_mode(htp_gear, c->power_mode);
                            L4_LOGI("Async HTP downshift -> '%s' (ema_htp=%.2fms < 42%% of frame=%.2fms)",
                                    next_mode, ema_htp_ms, ema_frame_ms);
                            wl_fsr4_qnn_set_power_mode(next_mode);
                        }
                    } else {
                        high_pressure_frames = 0;
                        low_pressure_frames = 0;
                    }
                }
            }
        }

        // ALWAYS signal E2 (Sync) or ev_async_done (Async) even on timeout so GPU can NEVER deadlock!
        if (is_sync && c->ev_e2[slot] && c->vk.SetEvent) {
            c->vk.SetEvent(c->vk.device, c->ev_e2[slot]);
        } else if (!is_sync && c->ev_async_done[slot] && c->vk.SetEvent) {
            c->vk.SetEvent(c->vk.device, c->ev_async_done[slot]);
        }

        pthread_mutex_lock(&c->npu_mu);
        c->npu_slot_done[slot] = 1;
        pthread_cond_broadcast(&c->npu_done_cv);
        pthread_mutex_unlock(&c->npu_mu);
    }
    return NULL;
}

static void l4_free_npu_scratch(WlFsr412Lite *c) {
    const WlVkDispatch *vk = &c->vk;
    if (c->npu_ahb_mapped && c->npu_ahb_mem) {
        vk->UnmapMemory(vk->device, c->npu_ahb_mem);
        c->npu_ahb_mapped = NULL;
    }
    for (int s = 0; s < 2; s++) {
        if (c->npu_scratch_buf[s]) {
            vk->DestroyBuffer(vk->device, c->npu_scratch_buf[s], NULL);
            c->npu_scratch_buf[s] = VK_NULL_HANDLE;
        }
    }
    if (c->npu_ahb_mem) {
        vk->FreeMemory(vk->device, c->npu_ahb_mem, NULL);
        c->npu_ahb_mem = VK_NULL_HANDLE;
    }
    c->npu_scratch_inited = 0;
}

static int l4_bind_npu_vk(WlFsr412Lite *c) {
    if (c->npu_vk_bound) return 1;
    const WlVkDispatch *vk = &c->vk;
    const VkDeviceSize slot_sz = (VkDeviceSize)WL_FSR4_LITE_SLOT_STRIDE;
    const VkDeviceSize ahb_sz  = (VkDeviceSize)WL_FSR4_LITE_AHB_BYTES;
    const VkBufferUsageFlags busage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;

    // Bind npu_scratch_buf[0] (+0) and npu_scratch_buf[1] (+slot_stride) directly onto
    // QNN's zero-copy AHardwareBuffer so 0000.spv writes and 0009.spv reads HTP memory directly!
    int imported = 0;
    struct AHardwareBuffer *ahb = c->npu_qnn ? (struct AHardwareBuffer *)wl_fsr4_qnn_ahb(c->npu_qnn) : NULL;
    if (ahb && vk->has_ext_ahb && vk->GetAndroidHardwareBufferPropertiesANDROID) {
        VkExternalMemoryBufferCreateInfo emci = {
            .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
            .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID,
        };
        VkBufferCreateInfo bci = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .pNext = &emci, .size = slot_sz, .usage = busage,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        };
        if (vk->CreateBuffer(vk->device, &bci, NULL, &c->npu_scratch_buf[0]) == VK_SUCCESS &&
            vk->CreateBuffer(vk->device, &bci, NULL, &c->npu_scratch_buf[1]) == VK_SUCCESS) {
            VkMemoryRequirements mr;
            vk->GetBufferMemoryRequirements(vk->device, c->npu_scratch_buf[0], &mr);
            VkAndroidHardwareBufferPropertiesANDROID ahbp = {
                .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID
            };
            if (vk->GetAndroidHardwareBufferPropertiesANDROID(vk->device, ahb, &ahbp) == VK_SUCCESS &&
                mr.alignment > 0 && (slot_sz % mr.alignment) == 0 &&
                mr.size <= slot_sz && ahbp.allocationSize >= ahb_sz) {
                uint32_t mt = l4_find_mem(vk, ahbp.memoryTypeBits & mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                if (mt == UINT32_MAX) mt = l4_find_mem(vk, ahbp.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                if (mt != UINT32_MAX) {
                    VkImportAndroidHardwareBufferInfoANDROID imp = {
                        .sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID,
                        .buffer = ahb,
                    };
                    VkMemoryAllocateInfo mai = {
                        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                        .pNext = &imp, .allocationSize = ahbp.allocationSize, .memoryTypeIndex = mt,
                    };
                    if (vk->AllocateMemory(vk->device, &mai, NULL, &c->npu_ahb_mem) == VK_SUCCESS &&
                        vk->BindBufferMemory(vk->device, c->npu_scratch_buf[0], c->npu_ahb_mem, 0u) == VK_SUCCESS &&
                        vk->BindBufferMemory(vk->device, c->npu_scratch_buf[1], c->npu_ahb_mem, slot_sz) == VK_SUCCESS) {
                        c->npu_ahb_staging = 0;
                        imported = 1;
                        L4_LOGI("FSR 4.1.2 Lite NPU: ZERO-COPY AHB scratch[0..1] bound (%llu B, stride=%llu B)",
                                (unsigned long long)ahb_sz, (unsigned long long)slot_sz);
                    }
                }
            }
            if (!imported) l4_free_npu_scratch(c);
        } else {
            l4_free_npu_scratch(c);
        }
    }
    if (!imported) {
        VkBufferCreateInfo bci = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = slot_sz, .usage = busage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        };
        if (vk->CreateBuffer(vk->device, &bci, NULL, &c->npu_scratch_buf[0]) != VK_SUCCESS ||
            vk->CreateBuffer(vk->device, &bci, NULL, &c->npu_scratch_buf[1]) != VK_SUCCESS) {
            l4_free_npu_scratch(c);
            return 0;
        }
        VkMemoryRequirements mr;
        vk->GetBufferMemoryRequirements(vk->device, c->npu_scratch_buf[0], &mr);
        uint32_t mt = l4_find_mem(vk, mr.memoryTypeBits,
                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (mt == UINT32_MAX || mr.size > slot_sz || (mr.alignment > 0 && (slot_sz % mr.alignment) != 0)) {
            l4_free_npu_scratch(c);
            return 0;
        }
        VkMemoryAllocateInfo mai = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = ahb_sz, .memoryTypeIndex = mt,
        };
        void *mp = NULL;
        if (vk->AllocateMemory(vk->device, &mai, NULL, &c->npu_ahb_mem) != VK_SUCCESS ||
            vk->BindBufferMemory(vk->device, c->npu_scratch_buf[0], c->npu_ahb_mem, 0u) != VK_SUCCESS ||
            vk->BindBufferMemory(vk->device, c->npu_scratch_buf[1], c->npu_ahb_mem, slot_sz) != VK_SUCCESS ||
            vk->MapMemory(vk->device, c->npu_ahb_mem, 0u, ahb_sz, 0u, &mp) != VK_SUCCESS || !mp) {
            l4_free_npu_scratch(c);
            return 0;
        }
        c->npu_ahb_mapped = (uint8_t *)mp;
        c->npu_ahb_staging = 1;
        L4_LOGI("FSR 4.1.2 Lite NPU: host-coherent scratch[0..1] bound (%llu B, 0 pack/unpack)",
                (unsigned long long)ahb_sz);
    }

    if (!l4_make_buf(vk, &c->npu_retire_buf, 64u, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 1)) {
        l4_free_npu_scratch(c);
        return 0;
    }
    memset(c->npu_retire_buf.mapped, 0, 64u);

    if (vk->CreateEvent) {
        VkEventCreateInfo eci = { VK_STRUCTURE_TYPE_EVENT_CREATE_INFO };
        for (int s = 0; s < 2; s++) {
            vk->CreateEvent(vk->device, &eci, NULL, &c->ev_e1[s]);
            vk->CreateEvent(vk->device, &eci, NULL, &c->ev_e2[s]);
            vk->CreateEvent(vk->device, &eci, NULL, &c->ev_async_done[s]);
        }
    }

    if (!c->npu_thr_started) {
        if (pthread_create(&c->npu_thr, NULL, l4_npu_exec_worker, c) == 0) {
            c->npu_thr_started = 1;
        }
    }

    c->npu_vk_bound = 1;
    return 1;
}

WlFsr412Lite *wl_fsr412_lite_create(const WlVkDispatch *vk, const char *fsr4_dir, const char *power_mode) {
    if (!vk || !vk->device || !fsr4_dir) return NULL;
    WlFsr412Lite *c = (WlFsr412Lite *)calloc(1, sizeof *c);
    if (!c) return NULL;
    c->vk = *vk;
    snprintf(c->dir, sizeof c->dir, "%s", fsr4_dir);
    snprintf(c->power_mode, sizeof c->power_mode, "%s", (power_mode && *power_mode) ? power_mode : "balanced");
    pthread_mutex_init(&c->npu_mu, NULL);
    pthread_cond_init(&c->npu_cv, NULL);
    pthread_cond_init(&c->npu_done_cv, NULL);
    wl_gpu_timer_init(&c->timer, vk);

    if (!vk->has_f16 || !vk->has_int_dot || !vk->has_compute_derivs) {
        snprintf(c->fail_reason, sizeof c->fail_reason, "missing_vk_f16_%d_dot_%d_deriv_%d",
                 vk->has_f16, vk->has_int_dot, vk->has_compute_derivs);
        L4_LOGW("FSR 4.1.2 Lite unavailable on this driver (%s) — will fall back to FSR 3.1 GPU", c->fail_reason);
        return c;
    }

    // Load genuine 27,392-byte weights.bin
    char wpath[640];
    snprintf(wpath, sizeof wpath, "%s/fsr412_lite/weights.bin", fsr4_dir);
    size_t wsz = 0;
    uint8_t *wdata = l4_read_file(wpath, &wsz);
    if (!wdata || wsz != L4_WEIGHTS_BYTES) {
        free(wdata);
        snprintf(c->fail_reason, sizeof c->fail_reason, "missing_lite_weights");
        L4_LOGE("Missing or invalid FSR 4.1.2 Lite weights.bin (%s, %zu B)", wpath, wsz);
        return c;
    }

    VkPhysicalDeviceProperties props;
    memset(&props, 0, sizeof props);
    if (vk->GetPhysicalDeviceProperties) vk->GetPhysicalDeviceProperties(vk->phys_dev, &props);
    VkDeviceSize align = props.limits.minUniformBufferOffsetAlignment ? props.limits.minUniformBufferOffsetAlignment : 256u;
    c->ubo_stride = ((256u + align - 1u) / align) * align;

    // Adreno offers subgroup 64/128 -> leave sg32 = 0 (matches Vela Adreno verification!)
    c->sg32 = (vk->subgroup_min > 0u && vk->subgroup_min <= 32u && vk->subgroup_max >= 32u &&
               (vk->subgroup_req_stages & VK_SHADER_STAGE_COMPUTE_BIT)) ? 1 : 0;

    VkSamplerCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .maxLod = VK_LOD_CLAMP_NONE,
    };
    if (vk->CreateSampler(vk->device, &sci, NULL, &c->sampler) != VK_SUCCESS) {
        free(wdata);
        snprintf(c->fail_reason, sizeof c->fail_reason, "lite_sampler_fail");
        return c;
    }

    // Build all 11 descriptor set layouts, pipeline layouts, and pipelines + K2 (0013.spv)
    for (uint32_t i = 0; i < L4_PASSES; i++) {
        const L4PassDesc *pd = &kL4Passes[i];
        VkDescriptorSetLayoutBinding bs[12];
        memset(bs, 0, sizeof bs);
        for (uint32_t k = 0; k < pd->binding_count; k++) {
            bs[k].binding = pd->bindings[k].binding;
            bs[k].descriptorType = (VkDescriptorType)pd->bindings[k].type;
            bs[k].descriptorCount = 1u;
            bs[k].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            if (bs[k].descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER) {
                bs[k].pImmutableSamplers = &c->sampler;
            }
        }
        VkDescriptorSetLayoutCreateInfo dlci = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount = pd->binding_count, .pBindings = bs,
        };
        if (vk->CreateDescriptorSetLayout(vk->device, &dlci, NULL, &c->dsl[i]) != VK_SUCCESS) {
            free(wdata); snprintf(c->fail_reason, sizeof c->fail_reason, "lite_dsl_%u", i); return c;
        }
        VkPipelineLayoutCreateInfo plci = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount = 1u, .pSetLayouts = &c->dsl[i],
        };
        if (vk->CreatePipelineLayout(vk->device, &plci, NULL, &c->pl[i]) != VK_SUCCESS) {
            free(wdata); snprintf(c->fail_reason, sizeof c->fail_reason, "lite_pl_%u", i); return c;
        }
        // Verified via spirv-dis: passes 2..10 (0001.spv..0009.spv) have ZERO subgroup ops;
        // only 0010.spv (i==0) and 0000.spv (i==1) use quad subgroup ops and keep sg32.
        int pass_sg32 = (i <= 1u) ? c->sg32 : 0;
        c->pipe[i] = l4_load_pipe(vk, fsr4_dir, pd->spv_file, pd->entry, c->pl[i], pass_sg32);
        if (!c->pipe[i]) {
            free(wdata); snprintf(c->fail_reason, sizeof c->fail_reason, "lite_pipe_%u", i); return c;
        }
    }
    // 0013.spv (K2) uses only 4-lane OpGroupNonUniformQuadSwap (wave-width independent) —
    // drop forced sg32 here so Adreno can run native 64/128-wide waves (0000/0009 keep sg32!).
    c->pipe_k2 = l4_load_pipe(vk, fsr4_dir, "0013.spv", kL4Passes[10].entry, c->pl[10], 0);
    if (!c->pipe_k2) {
        free(wdata); snprintf(c->fail_reason, sizeof c->fail_reason, "lite_pipe_k2"); return c;
    }

    // Internal GPU images
    const VkImageUsageFlags iu = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (!l4_make_img(vk, &c->imgs[L4_IMG_HISTORY],   L4_OUT_W, L4_OUT_H, VK_FORMAT_R16G16B16A16_SFLOAT, iu) ||
        !l4_make_img(vk, &c->imgs[L4_IMG_REPROJ],    L4_OUT_W, L4_OUT_H, VK_FORMAT_R16G16B16A16_SFLOAT, iu) ||
        !l4_make_img(vk, &c->imgs[L4_IMG_RECURRENT], L4_OUT_W, L4_OUT_H, VK_FORMAT_R8G8B8A8_UNORM, iu) ||
        !l4_make_img(vk, &c->imgs[L4_IMG_COUNTER],   1u, 1u, VK_FORMAT_R32_UINT, iu) ||
        !l4_make_img(vk, &c->imgs[L4_IMG_MIP],       (L4_OUT_W + 15u) / 16u, (L4_OUT_H + 15u) / 16u, VK_FORMAT_R32_SFLOAT, iu) ||
        !l4_make_img(vk, &c->imgs[L4_IMG_EXPOSURE],  2u, 1u, VK_FORMAT_R32_SFLOAT, iu | VK_IMAGE_USAGE_TRANSFER_SRC_BIT) ||
        !l4_make_img(vk, &c->imgs[L4_IMG_OUT],       L4_OUT_W, L4_OUT_H, VK_FORMAT_R16G16B16A16_SFLOAT, iu | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) {
        free(wdata); snprintf(c->fail_reason, sizeof c->fail_reason, "lite_img_alloc"); return c;
    }
    c->mip_w = (L4_OUT_W + 15u) / 16u;
    c->mip_h = (L4_OUT_H + 15u) / 16u;

    // Scratch (25,027,392 B), weights (27,392 B), staging, and UBO ring
    if (!l4_make_buf(vk, &c->scratch, L4_SCRATCH_BYTES, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0) ||
        !l4_make_buf(vk, &c->weights, L4_WEIGHTS_BYTES, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0) ||
        !l4_make_buf(vk, &c->staging, L4_WEIGHTS_BYTES, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 1) ||
        !l4_make_buf(vk, &c->ubo, c->ubo_stride * L4_PASSES * L4_SLOTS, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, 1)) {
        free(wdata); snprintf(c->fail_reason, sizeof c->fail_reason, "lite_buf_alloc"); return c;
    }
    memcpy(c->staging.mapped, wdata, L4_WEIGHTS_BYTES);
    free(wdata);

    memset(c->ubo.mapped, 0, (size_t)(c->ubo_stride * L4_PASSES * L4_SLOTS));
    for (uint32_t s = 0; s < L4_SLOTS; s++) {
        for (uint32_t i = 2; i < 10; i++) {
            if (kL4Passes[i].ubo_size == 144u) {
                memcpy(c->ubo.mapped + (VkDeviceSize)(s * L4_PASSES + i) * c->ubo_stride,
                       kL4TensorSizes, sizeof kL4TensorSizes);
            }
        }
    }

    VkDescriptorPoolSize ps[5] = {
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  16u * L4_SLOTS },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,  16u * L4_SLOTS },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 16u * L4_SLOTS },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 32u * L4_SLOTS },
        { VK_DESCRIPTOR_TYPE_SAMPLER,        16u * L4_SLOTS },
    };
    VkDescriptorPoolCreateInfo dpci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = L4_PASSES * L4_SLOTS, .poolSizeCount = 5u, .pPoolSizes = ps,
    };
    if (vk->CreateDescriptorPool(vk->device, &dpci, NULL, &c->dpool) != VK_SUCCESS) {
        snprintf(c->fail_reason, sizeof c->fail_reason, "lite_dpool"); return c;
    }
    for (uint32_t s = 0; s < L4_SLOTS; s++) {
        VkDescriptorSetAllocateInfo dsai = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = c->dpool, .descriptorSetCount = L4_PASSES, .pSetLayouts = c->dsl,
        };
        if (vk->AllocateDescriptorSets(vk->device, &dsai, c->sets[s]) != VK_SUCCESS) {
            snprintf(c->fail_reason, sizeof c->fail_reason, "lite_dsets"); return c;
        }
    }

    c->gpu_ready = 1;
    c->need_reset = 1;
    L4_LOGI("AMD FSR 4.1.2 Lite INT8 GPU DP4a pipeline READY (12 passes, classic descriptors, sg32=%d, scratch=%u B)",
            c->sg32, L4_SCRATCH_BYTES);
    return c;
}

void wl_fsr412_lite_reset(WlFsr412Lite *c) {
    if (!c) return;
    c->need_reset = 1;
    c->have_prev_j = 0;
    c->npu_slot_meta_valid[0] = 0;
    c->npu_slot_meta_valid[1] = 0;
}

void wl_fsr412_lite_release_sync_events(WlFsr412Lite *c) {
    if (!c) return;
    c->npu_stop = 1;
    if (c->vk.SetEvent) {
        for (int s = 0; s < 2; s++) {
            if (c->ev_e2[s]) c->vk.SetEvent(c->vk.device, c->ev_e2[s]);
            if (c->ev_async_done[s]) c->vk.SetEvent(c->vk.device, c->ev_async_done[s]);
        }
    }
}

int wl_fsr412_lite_is_gpu_ready(const WlFsr412Lite *c) { return c && c->gpu_ready; }
int wl_fsr412_lite_is_npu_ready(const WlFsr412Lite *c) {
    return c && c->gpu_ready && __atomic_load_n(&c->npu_init_state, __ATOMIC_ACQUIRE) == 2;
}
const char *wl_fsr412_lite_npu_state(const WlFsr412Lite *c) {
    if (!c) return "standby";
    int st = __atomic_load_n(&c->npu_init_state, __ATOMIC_ACQUIRE);
    if (st == 2) return "ready";
    if (st == 1) return "compiling";
    if (st < 0) return c->npu_fail_reason[0] ? c->npu_fail_reason : "failed";
    return "standby";
}
const char *wl_fsr412_lite_fail_reason(const WlFsr412Lite *c) {
    return (c && c->fail_reason[0]) ? c->fail_reason : "ok";
}

static int l4_fmt_storage_ok(VkFormat fmt) {
    switch (fmt) {
        case VK_FORMAT_R16G16B16A16_SFLOAT:
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
        case VK_FORMAT_R32G32B32A32_SFLOAT:
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
            return 1;
        default:
            return 0;
    }
}

static void l4_write_sets(WlFsr412Lite *c, uint32_t slot, VkBuffer scratch_buf,
                          VkImageView vcol, VkImageView vdep, VkImageView vmv,
                          VkImageView vout, VkImageView vpost_col, VkImageLayout post_col_lay,
                          uint32_t pass_mask) {
    VkWriteDescriptorSet ws[80];
    VkDescriptorImageInfo ii[48];
    VkDescriptorBufferInfo bi[48];
    uint32_t nw = 0, ni = 0, nb = 0;

    for (uint32_t i = 0; i < L4_PASSES; i++) {
        if ((pass_mask & (1u << i)) == 0u) continue;
        const L4PassDesc *pd = &kL4Passes[i];
        for (uint32_t k = 0; k < pd->binding_count; k++) {
            uint32_t bn = pd->bindings[k].binding;
            VkDescriptorType ty = (VkDescriptorType)pd->bindings[k].type;
            if (ty == VK_DESCRIPTOR_TYPE_SAMPLER) continue;
            VkWriteDescriptorSet *w = &ws[nw++];
            memset(w, 0, sizeof *w);
            w->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w->dstSet = c->sets[slot][i];
            w->dstBinding = bn;
            w->descriptorCount = 1u;
            w->descriptorType = ty;
            if (ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
                bi[nb] = (VkDescriptorBufferInfo){ (bn == 21u) ? c->weights.buf : scratch_buf, 0u, VK_WHOLE_SIZE };
                w->pBufferInfo = &bi[nb++];
            } else if (ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
                bi[nb] = (VkDescriptorBufferInfo){ c->ubo.buf, (VkDeviceSize)(slot * L4_PASSES + i) * c->ubo_stride, pd->ubo_size };
                w->pBufferInfo = &bi[nb++];
            } else {
                VkImageView v = VK_NULL_HANDLE;
                VkImageLayout lay = VK_IMAGE_LAYOUT_GENERAL;
                if (i == 0u) {
                    if (bn == 0u) { v = vcol; lay = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; }
                    else if (bn == 128u) v = c->imgs[L4_IMG_COUNTER].view;
                    else if (bn == 129u) v = c->imgs[L4_IMG_MIP].view;
                    else if (bn == 130u) v = c->imgs[L4_IMG_EXPOSURE].view;
                } else if (i == 1u) {
                    switch (bn) {
                        case 0u:   v = c->imgs[L4_IMG_HISTORY].view; break;
                        case 1u:   v = vmv; lay = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; break;
                        case 2u:   v = vdep; lay = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; break;
                        case 3u:   v = vcol; lay = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; break;
                        case 4u:   v = c->imgs[L4_IMG_RECURRENT].view; break;
                        case 17u:  v = c->imgs[L4_IMG_EXPOSURE].view; break;
                        case 131u: v = c->imgs[L4_IMG_REPROJ].view; break;
                        default: break;
                    }
                } else if (i == 10u) {
                    switch (bn) {
                        case 3u:   v = vpost_col; lay = post_col_lay; break;
                        case 9u:   v = c->imgs[L4_IMG_REPROJ].view; break;
                        case 17u:  v = c->imgs[L4_IMG_EXPOSURE].view; break;
                        case 129u: v = c->imgs[L4_IMG_HISTORY].view; break;
                        case 130u: v = vout; break;
                        case 134u: v = c->imgs[L4_IMG_RECURRENT].view; break;
                        default: break;
                    }
                }
                ii[ni] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, v, lay };
                w->pImageInfo = &ii[ni++];
            }
        }
    }
    c->vk.UpdateDescriptorSets(c->vk.device, nw, ws, 0u, NULL);
}

static void l4_run_pass(WlFsr412Lite *c, VkCommandBuffer cb, VkPipeline pipe,
                        uint32_t pass, uint32_t slot, uint32_t rw, uint32_t rh, int need_bar) {
    if (need_bar) {
        l4_mem_bar(&c->vk, cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    }
    c->vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    c->vk.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->pl[pass], 0u, 1u, &c->sets[slot][pass], 0u, NULL);
    if (pass == 0u) {
        c->vk.CmdDispatch(cb, (rw + 63u) / 64u, (rh + 63u) / 64u, 1u);
    } else {
        const uint32_t *g = kL4Passes[pass].groups;
        c->vk.CmdDispatch(cb, g[0], g[1], g[2]);
    }
}

static void l4_ensure_color_copy(WlFsr412Lite *c, VkCommandBuffer cb, int s, VkFormat fmt, uint32_t rw, uint32_t rh) {
    if (c->npu_color_copy[s].img && c->npu_color_copy[s].fmt == fmt &&
        c->npu_color_copy[s].w == rw && c->npu_color_copy[s].h == rh) {
        return;
    }
    l4_free_img(&c->vk, &c->npu_color_copy[s]);
    if (l4_make_img(&c->vk, &c->npu_color_copy[s], rw, rh, fmt,
                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        l4_img_bar_asp(&c->vk, cb, c->npu_color_copy[s].img, VK_IMAGE_ASPECT_COLOR_BIT,
                       VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                       VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       0, VK_ACCESS_TRANSFER_WRITE_BIT);
    }
}

int wl_fsr412_lite_dispatch(WlFsr412Lite *c, VkCommandBuffer cb,
                            const WlFsr4FrameDesc *frame,
                            VkImage color_img, VkFormat color_fmt, uint32_t cw, uint32_t ch,
                            VkImage depth_img, VkFormat depth_fmt,
                            VkImage motion_img, VkFormat motion_fmt,
                            VkImage exp_img, VkFormat exp_fmt,
                            VkImage out_img, VkFormat out_fmt, VkImageUsageFlags out_usage,
                            uint32_t ow, uint32_t oh,
                            int use_npu, int npu_sync, float sharpness,
                            int *out_used_npu,
                            uint32_t *out_gpu_us,
                            uint32_t *out_htp_us,
                            uint64_t *out_dispatches,
                            const char **out_reason) {
    (void)cw; (void)ch;
    if (out_used_npu) *out_used_npu = 0;
    if (!c || !c->gpu_ready || !frame || !color_img || !depth_img || !motion_img || !out_img) {
        if (out_reason) *out_reason = (c && c->fail_reason[0]) ? c->fail_reason : "lite_unavailable";
        return 0;
    }

    const WlVkDispatch *vk = &c->vk;
    uint32_t rw = frame->render_w, rh = frame->render_h;
    if (rw < L4_MIN_RENDER_W || rh < L4_MIN_RENDER_H || rw > L4_OUT_W || rh > L4_OUT_H) {
        if (out_reason) *out_reason = "lite_res_unsupported";
        return 0;
    }

    // Lazily start background HTP v81 compilation if NPU mode was requested
    int active_npu = 0;
    if (use_npu) {
        int st = __atomic_load_n(&c->npu_init_state, __ATOMIC_ACQUIRE);
        if (st == 0 && !c->npu_init_started) {
            c->npu_init_started = 1;
            __atomic_store_n(&c->npu_init_state, 1, __ATOMIC_RELEASE);
            if (pthread_create(&c->npu_init_thr, NULL, l4_npu_init_worker, c) != 0) {
                __atomic_store_n(&c->npu_init_state, -1, __ATOMIC_RELEASE);
            }
        } else if (st == 2) {
            if (l4_bind_npu_vk(c)) active_npu = 1;
        }
    }

    VkImageView vcol = frame->color.vk_view ? (VkImageView)(uintptr_t)frame->color.vk_view
                                            : l4_get_view(c, color_img, color_fmt, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView vdep = frame->depth.vk_view ? (VkImageView)(uintptr_t)frame->depth.vk_view
                                            : l4_get_view(c, depth_img, depth_fmt, VK_IMAGE_ASPECT_DEPTH_BIT);
    VkImageView vmv  = frame->motion.vk_view ? (VkImageView)(uintptr_t)frame->motion.vk_view
                                             : l4_get_view(c, motion_img, motion_fmt, VK_IMAGE_ASPECT_COLOR_BIT);
    if (!vcol || !vdep || !vmv) {
        if (out_reason) *out_reason = "lite_view_fail";
        return 0;
    }

    // Tier 1.1: Direct output write from 0013.spv straight into game's out_img (skip CmdBlitImage!)
    int direct_out = (ow == L4_OUT_W && oh == L4_OUT_H &&
                      (out_usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0u &&
                      l4_fmt_storage_ok(out_fmt) &&
                      frame->output.subrect_x == 0u && frame->output.subrect_y == 0u);
    VkImageView vout_target = c->imgs[L4_IMG_OUT].view;
    if (direct_out) {
        VkImageView vdir = frame->output.vk_view ? (VkImageView)(uintptr_t)frame->output.vk_view
                                                 : l4_get_view(c, out_img, out_fmt, VK_IMAGE_ASPECT_COLOR_BIT);
        if (vdir) {
            vout_target = vdir;
            if (!c->direct_out_logged) {
                c->direct_out_logged = 1;
                L4_LOGI("Tier 1.1 active: direct 0013.spv output write -> game out_img (fmt=%d, 0 blit)", (int)out_fmt);
            }
        } else {
            direct_out = 0;
        }
    }

    VkImageLayout c_old = frame->color.vk_layout  ? (VkImageLayout)frame->color.vk_layout  : VK_IMAGE_LAYOUT_GENERAL;
    VkImageLayout d_old = frame->depth.vk_layout  ? (VkImageLayout)frame->depth.vk_layout  : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkImageLayout m_old = frame->motion.vk_layout ? (VkImageLayout)frame->motion.vk_layout : VK_IMAGE_LAYOUT_GENERAL;
    VkImageLayout o_old = frame->output.vk_layout ? (VkImageLayout)frame->output.vk_layout : VK_IMAGE_LAYOUT_GENERAL;
    VkImageLayout e_old = frame->exposure.vk_layout ? (VkImageLayout)frame->exposure.vk_layout : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkImageAspectFlags dep_asp = l4_depth_aspect(depth_fmt);

    uint32_t tslot = wl_gpu_timer_begin(&c->timer, vk, cb);

    // One-time GPU resource zero-init & weights upload
    if (!c->initialized) {
        VkClearColorValue zero;
        memset(&zero, 0, sizeof zero);
        VkClearColorValue ones = { .float32 = { 1.0f, 1.0f, 1.0f, 1.0f } };
        VkImageSubresourceRange rng = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        for (int i = 0; i < L4_IMG_COUNT; i++) {
            l4_img_bar_asp(vk, cb, c->imgs[i].img, VK_IMAGE_ASPECT_COLOR_BIT,
                           VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                           VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           0, VK_ACCESS_TRANSFER_WRITE_BIT);
            vk->CmdClearColorImage(cb, c->imgs[i].img, VK_IMAGE_LAYOUT_GENERAL,
                                   (i == L4_IMG_EXPOSURE) ? &ones : &zero, 1, &rng);
        }
        vk->CmdFillBuffer(cb, c->scratch.buf, 0, VK_WHOLE_SIZE, 0u);
        VkBufferCopy cp = { 0, 0, L4_WEIGHTS_BYTES };
        vk->CmdCopyBuffer(cb, c->staging.buf, c->weights.buf, 1, &cp);
        l4_mem_bar(vk, cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        c->initialized = 1;
        c->need_reset = 1;
        c->spd_was_run = 0;
    }

    // One-time clear of zero-copy NPU scratch buffers so halo/padding bytes start at 0
    if (active_npu && !c->npu_scratch_inited) {
        vk->CmdFillBuffer(cb, c->npu_scratch_buf[0], 0, VK_WHOLE_SIZE, 0u);
        vk->CmdFillBuffer(cb, c->npu_scratch_buf[1], 0, VK_WHOLE_SIZE, 0u);
        l4_mem_bar(vk, cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        c->npu_scratch_inited = 1;
    }

    // Transition game inputs -> SHADER_READ_ONLY_OPTIMAL
    if (c_old != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        l4_img_bar_asp(vk, cb, color_img, VK_IMAGE_ASPECT_COLOR_BIT, c_old, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    if (d_old != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        l4_img_bar_asp(vk, cb, depth_img, dep_asp, d_old, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    if (m_old != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        l4_img_bar_asp(vk, cb, motion_img, VK_IMAGE_ASPECT_COLOR_BIT, m_old, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    if (direct_out) {
        l4_img_bar_asp(vk, cb, out_img, VK_IMAGE_ASPECT_COLOR_BIT, o_old, VK_IMAGE_LAYOUT_GENERAL,
                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    }

    // Build OptimizedConstants (104 B) & SPD constants (32 B)
    int do_reset = c->need_reset || ((frame->flags & WLFSR4_FLAG_RESET) != 0);
    c->need_reset = 0;

    int disp_res_mv = (frame->flags & WLFSR4_FLAG_DISPLAY_RES_MV) != 0;
    float mv_w = (float)(disp_res_mv ? ow : rw);
    float mv_h = (float)(disp_res_mv ? oh : rh);
    float mvsx = (frame->mv_scale_x != 0.0f ? frame->mv_scale_x : 1.0f) / mv_w;
    float mvsy = (frame->mv_scale_y != 0.0f ? frame->mv_scale_y : 1.0f) / mv_h;

    float jcx = 0.0f, jcy = 0.0f;
    if ((frame->flags & WLFSR4_FLAG_MV_JITTERED) && c->have_prev_j && !do_reset) {
        jcx = (c->prev_jx - frame->jitter_x) / (float)rw;
        jcy = (c->prev_jy - frame->jitter_y) / (float)rh;
    }
    c->prev_jx = frame->jitter_x;
    c->prev_jy = frame->jitter_y;
    c->have_prev_j = 1;

    float pe = (isfinite(frame->pre_exposure) && frame->pre_exposure > 1e-4f) ? frame->pre_exposure : 1.0f;
    float sh = sharpness;
    if (!isfinite(sh) || sh < 0.0f) sh = (isfinite(frame->sharpness) && frame->sharpness > 0.01f) ? frame->sharpness : 0.55f;
    if (sh > 1.0f) sh = 1.0f;

    // Tier 1.2: Skip 0010.spv Auto-Exposure SPD when the game supplies ExposureTexture,
    // explicit pre_exposure, or LDR input (saving ~0.2-0.3 ms GPU every frame!),
    // UNLESS per-game compatibility quirks explicitly force Auto-Exposure ON.
    int force_auto_exp = (frame->flags & WLFSR4_FLAG_AUTO_EXPOSURE) != 0u;
    int have_ext_exp  = !force_auto_exp && (exp_img != VK_NULL_HANDLE && exp_fmt != VK_FORMAT_UNDEFINED);
    int is_hdr        = (frame->flags & WLFSR4_FLAG_HDR) != 0u;
    int has_custom_pe = (isfinite(frame->pre_exposure) && frame->pre_exposure > 1e-4f && fabsf(frame->pre_exposure - 1.0f) > 1e-3f);
    int run_spd       = force_auto_exp || !(have_ext_exp || !is_hdr || has_custom_pe);

    if (have_ext_exp) {
        // Shift previous exposure (0,0)->(1,0) and copy current game ExposureTexture -> (0,0)
        l4_img_bar_asp(vk, cb, exp_img, VK_IMAGE_ASPECT_COLOR_BIT, e_old, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        if (!do_reset) {
            l4_img_bar_asp(vk, cb, c->imgs[L4_IMG_EXPOSURE].img, VK_IMAGE_ASPECT_COLOR_BIT,
                           VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                           VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
            VkImageCopy shift = {
                .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .srcOffset = { 0, 0, 0 },
                .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .dstOffset = { 1, 0, 0 },
                .extent = { 1, 1, 1 },
            };
            vk->CmdCopyImage(cb, c->imgs[L4_IMG_EXPOSURE].img, VK_IMAGE_LAYOUT_GENERAL,
                             c->imgs[L4_IMG_EXPOSURE].img, VK_IMAGE_LAYOUT_GENERAL, 1, &shift);
        }
        VkImageBlit eblit = {
            .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .srcOffsets = { {0, 0, 0}, {1, 1, 1} },
            .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .dstOffsets = { {0, 0, 0}, { do_reset ? 2 : 1, 1, 1 } },
        };
        vk->CmdBlitImage(cb, exp_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         c->imgs[L4_IMG_EXPOSURE].img, VK_IMAGE_LAYOUT_GENERAL, 1, &eblit, VK_FILTER_NEAREST);
        l4_img_bar_asp(vk, cb, exp_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, e_old,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        l4_img_bar_asp(vk, cb, c->imgs[L4_IMG_EXPOSURE].img, VK_IMAGE_ASPECT_COLOR_BIT,
                       VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        c->spd_was_run = 1;
        if (!c->skip_spd_logged) {
            c->skip_spd_logged = 1;
            L4_LOGI("Tier 1.2 active: skipped 0010.spv SPD using game ExposureTexture");
        }
    } else if (!run_spd) {
        if (c->spd_was_run) {
            VkClearColorValue ones = { .float32 = { 1.0f, 1.0f, 1.0f, 1.0f } };
            VkImageSubresourceRange rng = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            vk->CmdClearColorImage(cb, c->imgs[L4_IMG_EXPOSURE].img, VK_IMAGE_LAYOUT_GENERAL, &ones, 1, &rng);
            l4_mem_bar(vk, cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
            c->spd_was_run = 0;
        }
        if (!c->skip_spd_logged) {
            c->skip_spd_logged = 1;
            L4_LOGI("Tier 1.2 active: skipped 0010.spv SPD (hdr=%d pre_exp=%.3f)", is_hdr, pe);
        }
    } else {
        c->spd_was_run = 1;
    }

    L4OptConsts k;
    memset(&k, 0, sizeof k);
    k.inv_size[0] = 1.0f / (float)L4_OUT_W; k.inv_size[1] = 1.0f / (float)L4_OUT_H;
    k.scale[0] = (float)L4_OUT_W / (float)rw; k.scale[1] = (float)L4_OUT_H / (float)rh;
    k.inv_scale[0] = 1.0f / k.scale[0]; k.inv_scale[1] = 1.0f / k.scale[1];
    k.jitter[0] = frame->jitter_x; k.jitter[1] = frame->jitter_y;
    k.mv_scale[0] = mvsx; k.mv_scale[1] = mvsy;
    k.tex_size[0] = (float)L4_OUT_W; k.tex_size[1] = (float)L4_OUT_H;
    k.max_render_size[0] = (float)rw; k.max_render_size[1] = (float)rh;
    k.motion_vector_jitter_cancellation[0] = jcx;
    k.motion_vector_jitter_cancellation[1] = jcy;
    k.width = L4_OUT_W; k.height = L4_OUT_H;
    k.reset = do_reset ? 1u : 0u;
    k.width_lr = rw; k.height_lr = rh;
    k.pre_exposure = pe;
    k.previous_pre_exposure = (do_reset || c->prev_exposure <= 0.0f) ? pe : c->prev_exposure;
    // CRITICAL: 0013.spv (K2) skips inverse Mu-Law de-log when rcas_enabled != 0, leaving raw log-space (grey filter)!
    // Always keep rcas_enabled = 0 so 0013.spv converts Mu-Law back to true linear HDR RGB (matching AMD Vela).
    k.rcas_enabled = 0u;
    k.rcas_sharpness = 0.0f;
    (void)sh;
    c->prev_exposure = pe;

    uint32_t gx = (rw + 63u) / 64u, gy = (rh + 63u) / 64u;
    uint32_t mips = (uint32_t)floor(log2((double)(rw > rh ? rw : rh)));
    if (mips > 12u) mips = 12u;
    L4SpdConsts spd = { mips, gx * gy, {0u, 0u}, {1.0f / (float)rw, 1.0f / (float)rh}, pe, 0.0f };

    uint32_t slot = c->slot_idx;
    c->slot_idx = (c->slot_idx + 1u) % L4_SLOTS;
    uint8_t *ub = c->ubo.mapped + (VkDeviceSize)(slot * L4_PASSES) * c->ubo_stride;
    memcpy(ub + 0u * c->ubo_stride, &spd, sizeof spd);
    memcpy(ub + 1u * c->ubo_stride, &k, sizeof k);
    memcpy(ub + 10u * c->ubo_stride, &k, sizeof k);

    int wrote_out = 0;
    // Non-blocking GPU-event Async is strictly superior; Sync mode is disabled for production.
    npu_sync = 0;
    if (active_npu && npu_sync && vk->CmdSetEvent && vk->CmdWaitEvents && c->ev_e1[0] && c->ev_e2[0]) {
        // ---- FSR 4.1.2 Lite INT8 NPU (SYNC / ZERO-COPY AHB SCRATCH — ONLY 3 GPU SHADERS!) ----
        c->npu_slot_meta_valid[0] = 0;
        c->npu_slot_meta_valid[1] = 0;
        int ns = (int)(c->npu_frame_idx & 1u);
        uint32_t seq = ++c->npu_frame_idx;
        if (vk->ResetEvent) {
            vk->ResetEvent(vk->device, c->ev_e1[ns]);
            vk->ResetEvent(vk->device, c->ev_e2[ns]);
        }
        uint32_t sync_mask = (run_spd ? (1u << 0) : 0u) | (1u << 1) | (1u << 10);
        l4_write_sets(c, slot, c->npu_scratch_buf[ns], vcol, vdep, vmv, vout_target,
                      vcol, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, sync_mask);
        l4_mem_bar(vk, cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

        // Optional SPD (skipped when Tier 1.2 active) + Prepass (0000.spv) straight into AHB scratch[ns]+0!
        // NO 0001.spv halo pad, NO lite_npu_pack.spv!
        if (run_spd) l4_run_pass(c, cb, c->pipe[0], 0u, slot, rw, rh, 0);
        l4_run_pass(c, cb, c->pipe[1], 1u, slot, rw, rh, run_spd ? 1 : 0);

        l4_mem_bar(vk, cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                   VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
        vk->CmdSetEvent(cb, c->ev_e1[ns], VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

        // Kick HTP worker to wait for E1, execute HTP directly on scratch[ns]+0 -> +16687104, and signal E2
        pthread_mutex_lock(&c->npu_mu);
        c->npu_slot_done[ns] = 0;
        {
            uint32_t qi = c->npu_q_tail & 3u;
            c->npu_q_slot[qi] = ns;
            c->npu_q_sync[qi] = 1;
            c->npu_q_seq[qi] = seq;
            c->npu_q_tail++;
        }
        pthread_cond_signal(&c->npu_cv);
        pthread_mutex_unlock(&c->npu_mu);

        // GPU pauses briefly inside the SAME frame until HTP finishes and sets E2.
        // Pause/resume GPU timestamp around CmdWaitEvents so HUD GPU ms shows active GPU work (~3 ms)
        // instead of double-counting the NPU execution time inside GPU ms!
        wl_gpu_timer_pause(&c->timer, vk, cb, tslot);
        VkMemoryBarrier mb_e2 = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT };
        vk->CmdWaitEvents(cb, 1u, &c->ev_e2[ns], VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                          1u, &mb_e2, 0u, NULL, 0u, NULL);
        wl_gpu_timer_resume(&c->timer, vk, cb, tslot);

        // K1 (0009.spv) reads scratch[ns]+16687104 directly (NO lite_npu_unpack.spv!) -> K2 (0013.spv) -> vout_target!
        l4_run_pass(c, cb, c->pipe[10], 10u, slot, rw, rh, 0);
        l4_run_pass(c, cb, c->pipe_k2,  10u, slot, rw, rh, 1);
        wrote_out = 1;
        if (out_used_npu) *out_used_npu = 1;
    } else if (active_npu) {
        // ---- FSR 4.1.2 Lite INT8 NPU (TRUE NON-BLOCKING ASYNC / ZERO-COPY AHB — 0 ms CPU STALL!) ----
        int cur = (int)(c->npu_frame_idx & 1u);
        int prev = cur ^ 1;
        uint32_t seq = ++c->npu_frame_idx;

        int use_gpu_event_async = (vk->CmdWaitEvents && vk->CmdResetEvent && vk->SetEvent &&
                                   c->ev_async_done[0] && c->ev_async_done[1]);
        int prev_ready = 0;
        struct timespec cw0, cw1;
        clock_gettime(CLOCK_MONOTONIC, &cw0);
        if (use_gpu_event_async) {
            // Only wait on `cur` (Frame N-2, 2 frames ago!) if still in flight so we never overwrite AHB[cur]
            // while HTP is reading it. In steady state Frame N-2 finished >20ms ago -> 0.00 ms CPU stall!
            if (c->npu_slot_submitted[cur]) {
                pthread_mutex_lock(&c->npu_mu);
                if (!c->npu_slot_done[cur] && !c->npu_stop) {
                    struct timespec dl;
                    clock_gettime(CLOCK_REALTIME, &dl);
                    dl.tv_nsec += 200000000L;
                    if (dl.tv_nsec >= 1000000000L) { dl.tv_sec++; dl.tv_nsec -= 1000000000L; }
                    while (!c->npu_slot_done[cur] && !c->npu_stop) {
                        if (pthread_cond_timedwait(&c->npu_done_cv, &c->npu_mu, &dl) == ETIMEDOUT) break;
                    }
                }
                pthread_mutex_unlock(&c->npu_mu);
            }
            prev_ready = (c->npu_slot_submitted[prev] && c->npu_slot_meta_valid[prev]);
        } else if (c->npu_slot_submitted[prev] && c->npu_slot_meta_valid[prev]) {
            pthread_mutex_lock(&c->npu_mu);
            struct timespec dl;
            clock_gettime(CLOCK_REALTIME, &dl);
            dl.tv_nsec += 200000000L;
            if (dl.tv_nsec >= 1000000000L) { dl.tv_sec++; dl.tv_nsec -= 1000000000L; }
            while (!c->npu_slot_done[prev] && !c->npu_stop) {
                if (pthread_cond_timedwait(&c->npu_done_cv, &c->npu_mu, &dl) == ETIMEDOUT) break;
            }
            prev_ready = c->npu_slot_done[prev];
            pthread_mutex_unlock(&c->npu_mu);
        }
        clock_gettime(CLOCK_MONOTONIC, &cw1);
        uint64_t cw_us = (uint64_t)(((int64_t)cw1.tv_sec - (int64_t)cw0.tv_sec) * 1000000LL +
                                    ((int64_t)cw1.tv_nsec - (int64_t)cw0.tv_nsec) / 1000LL);
        c->diag_cpu_wait_us += cw_us;

        // 1. Run K1/K2 on prev slot's HTP output (GPU waits on ev_async_done[prev] — ZERO CPU freeze!)
        if (prev_ready && c->npu_color_copy[prev].view) {
            uint32_t pslot = c->slot_idx;
            c->slot_idx = (c->slot_idx + 1u) % L4_SLOTS;
            uint8_t *pub = c->ubo.mapped + (VkDeviceSize)(pslot * L4_PASSES) * c->ubo_stride;
            memcpy(pub + 10u * c->ubo_stride, &c->npu_prev_c[prev], sizeof(L4OptConsts));
            l4_write_sets(c, pslot, c->npu_scratch_buf[prev], vcol, vdep, vmv, vout_target,
                          c->npu_color_copy[prev].view, VK_IMAGE_LAYOUT_GENERAL, (1u << 10));

            if (use_gpu_event_async) {
                wl_gpu_timer_pause(&c->timer, vk, cb, tslot);
                VkMemoryBarrier mb_async = {
                    VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL,
                    VK_ACCESS_HOST_WRITE_BIT,
                    VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT
                };
                vk->CmdWaitEvents(cb, 1u, &c->ev_async_done[prev],
                                  VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                  1u, &mb_async, 0u, NULL, 0u, NULL);
                wl_gpu_timer_resume(&c->timer, vk, cb, tslot);
            } else {
                // HTP already wrote padded S8 into npu_scratch_buf[prev]+16687104 — run K1 + K2 directly!
                l4_mem_bar(vk, cb, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
            }
            l4_run_pass(c, cb, c->pipe[10], 10u, pslot, c->npu_slot_rw[prev], c->npu_slot_rh[prev], 0);
            l4_run_pass(c, cb, c->pipe_k2,  10u, pslot, c->npu_slot_rw[prev], c->npu_slot_rh[prev], 1);
            wrote_out = 1;
        }

        // Reset ev_async_done[cur] on the GPU strictly BEFORE prepass + retire_buf write so the worker
        // cannot possibly signal ev_async_done[cur] before the GPU has reset it!
        if (use_gpu_event_async) {
            vk->CmdResetEvent(cb, c->ev_async_done[cur], VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        }

        // 2. Run prepass(N) directly into npu_scratch_buf[cur]+0 (NO 0001.spv, NO pack!) + save color_copy[cur]
        uint32_t pre_mask = (run_spd ? (1u << 0) : 0u) | (1u << 1);
        l4_write_sets(c, slot, c->npu_scratch_buf[cur], vcol, vdep, vmv, vout_target,
                      vcol, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, pre_mask);
        l4_mem_bar(vk, cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        if (run_spd) l4_run_pass(c, cb, c->pipe[0], 0u, slot, rw, rh, 0);
        l4_run_pass(c, cb, c->pipe[1], 1u, slot, rw, rh, run_spd ? 1 : 0);

        l4_mem_bar(vk, cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                   VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        vk->CmdFillBuffer(cb, c->npu_retire_buf.buf, (VkDeviceSize)cur * 4u, 4u, seq);
        l4_mem_bar(vk, cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                   VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);

        // Save frame N's native color for next frame's K1/K2
        l4_ensure_color_copy(c, cb, cur, color_fmt, rw, rh);
        if (c->npu_color_copy[cur].img) {
            l4_img_bar_asp(vk, cb, color_img, VK_IMAGE_ASPECT_COLOR_BIT,
                           VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            VkImageCopy ic = {
                .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .extent = { rw, rh, 1 },
            };
            vk->CmdCopyImage(cb, color_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             c->npu_color_copy[cur].img, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
            l4_img_bar_asp(vk, cb, color_img, VK_IMAGE_ASPECT_COLOR_BIT,
                           VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT);
        }
        c->npu_prev_c[cur] = k;
        c->npu_slot_rw[cur] = rw;
        c->npu_slot_rh[cur] = rh;
        c->npu_slot_meta_valid[cur] = 1;

        pthread_mutex_lock(&c->npu_mu);
        c->npu_slot_submitted[cur] = 1;
        c->npu_slot_done[cur] = 0;
        {
            uint32_t qi = c->npu_q_tail & 3u;
            c->npu_q_slot[qi] = cur;
            c->npu_q_sync[qi] = 0;
            c->npu_q_seq[qi] = seq;
            c->npu_q_tail++;
        }
        pthread_cond_signal(&c->npu_cv);
        pthread_mutex_unlock(&c->npu_mu);

        if (!wrote_out) {
            // Warmup frame 0: finish pass0_post + passes 3..9 + K1 + K2 on GPU into a separate scratch
            // (use c->scratch.buf so we never race with HTP reading npu_scratch_buf[cur]!)
            uint32_t wslot = c->slot_idx;
            c->slot_idx = (c->slot_idx + 1u) % L4_SLOTS;
            uint8_t *wub = c->ubo.mapped + (VkDeviceSize)(wslot * L4_PASSES) * c->ubo_stride;
            memcpy(wub + 1u * c->ubo_stride, &k, sizeof k);
            memcpy(wub + 10u * c->ubo_stride, &k, sizeof k);
            l4_write_sets(c, wslot, c->scratch.buf, vcol, vdep, vmv, vout_target,
                          vcol, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, ~0u & ~1u);
            for (uint32_t p = 1u; p <= 10u; p++) l4_run_pass(c, cb, c->pipe[p], p, wslot, rw, rh, 1);
            l4_run_pass(c, cb, c->pipe_k2, 10u, wslot, rw, rh, 1);
            wrote_out = 1;
        }
        if (out_used_npu) *out_used_npu = 1;
    } else {
        // ---- FSR 4.1.2 Lite INT8 GPU (PURE ADRENO DP4a — Tier 1.1 direct-out + Tier 1.2 SPD skip + wave64/128!) ----
        c->npu_slot_meta_valid[0] = 0;
        c->npu_slot_meta_valid[1] = 0;
        uint32_t gpu_mask = run_spd ? ~0u : (~0u & ~1u);
        l4_write_sets(c, slot, c->scratch.buf, vcol, vdep, vmv, vout_target,
                      vcol, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, gpu_mask);
        l4_mem_bar(vk, cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        uint32_t p0 = run_spd ? 0u : 1u;
        for (uint32_t p = p0; p < L4_PASSES; p++) {
            l4_run_pass(c, cb, c->pipe[p], p, slot, rw, rh, (p == p0) ? 0 : 1);
        }
        l4_run_pass(c, cb, c->pipe_k2, 10u, slot, rw, rh, 1);
        wrote_out = 1;
    }

    // Transition game output back to o_old (or blit from L4_IMG_OUT when direct_out wasn't eligible)
    if (wrote_out && direct_out) {
        l4_img_bar_asp(vk, cb, out_img, VK_IMAGE_ASPECT_COLOR_BIT,
                       VK_IMAGE_LAYOUT_GENERAL, o_old,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    } else if (wrote_out) {
        l4_img_bar_asp(vk, cb, c->imgs[L4_IMG_OUT].img, VK_IMAGE_ASPECT_COLOR_BIT,
                       VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        l4_img_bar_asp(vk, cb, out_img, VK_IMAGE_ASPECT_COLOR_BIT,
                       o_old, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageBlit blit = {
            .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .srcOffsets = { {0, 0, 0}, {(int32_t)L4_OUT_W, (int32_t)L4_OUT_H, 1} },
            .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .dstOffsets = { {0, 0, 0}, {(int32_t)ow, (int32_t)oh, 1} },
        };
        VkFilter filt = (ow == L4_OUT_W && oh == L4_OUT_H) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
        vk->CmdBlitImage(cb, c->imgs[L4_IMG_OUT].img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         out_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, filt);
        l4_img_bar_asp(vk, cb, c->imgs[L4_IMG_OUT].img, VK_IMAGE_ASPECT_COLOR_BIT,
                       VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
        l4_img_bar_asp(vk, cb, out_img, VK_IMAGE_ASPECT_COLOR_BIT,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, o_old,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    }

    // Restore game input layouts
    if (c_old != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        l4_img_bar_asp(vk, cb, color_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, c_old,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    }
    if (d_old != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        l4_img_bar_asp(vk, cb, depth_img, dep_asp, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, d_old,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    }
    if (m_old != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        l4_img_bar_asp(vk, cb, motion_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, m_old,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    }

    wl_gpu_timer_end(&c->timer, vk, cb, tslot);

    c->dispatches++;
#ifdef WL_FSR4_DIAG
    if (active_npu) {
        if (c->diag_frames == 0u) {
            struct timespec dts;
            clock_gettime(CLOCK_MONOTONIC, &dts);
            c->diag_t0_ns = (int64_t)dts.tv_sec * 1000000000LL + (int64_t)dts.tv_nsec;
        }
        c->diag_frames++;
        c->diag_htp_us += c->last_htp_us;
        c->diag_gpu_us += c->timer.last_us;
        if (c->diag_frames >= 120u) {
            struct timespec dts;
            clock_gettime(CLOCK_MONOTONIC, &dts);
            int64_t dt_ns = ((int64_t)dts.tv_sec * 1000000000LL + (int64_t)dts.tv_nsec) - c->diag_t0_ns;
            double fps = (dt_ns > 0) ? ((double)c->diag_frames * 1e9 / (double)dt_ns) : 0.0;
            L4_LOGI("DIAG(%s,nb=%d,stg=%d,dir=%d,%ux%u->%ux%u): fps=%.1f cpuWait=%.2fms htp=%.2fms gpuUp=%.2fms",
                    npu_sync ? "sync" : "async",
                    (!npu_sync && vk->CmdWaitEvents && vk->CmdResetEvent && c->ev_async_done[0]) ? 1 : 0,
                    c->npu_ahb_staging, direct_out, rw, rh, ow, oh, fps,
                    (double)c->diag_cpu_wait_us / (1000.0 * c->diag_frames),
                    (double)c->diag_htp_us / (1000.0 * c->diag_frames),
                    (double)c->diag_gpu_us / (1000.0 * c->diag_frames));
            c->diag_frames = 0u;
            c->diag_cpu_wait_us = 0u;
            c->diag_htp_us = 0u;
            c->diag_gpu_us = 0u;
        }
    }
#endif
    if (out_gpu_us) *out_gpu_us = c->timer.last_us;
    if (out_htp_us) *out_htp_us = active_npu ? c->last_htp_us : 0u;
    if (out_dispatches) *out_dispatches = c->dispatches;
    if (out_reason) {
        if (active_npu) *out_reason = npu_sync ? "ok_fsr412_lite_npu_sync" : "ok_fsr412_lite_npu_async";
        else if (use_npu) *out_reason = "ok_fsr412_lite_gpu_while_npu_init";
        else *out_reason = "ok_fsr412_lite_gpu";
    }
    return 2;
}

void wl_fsr412_lite_destroy(WlFsr412Lite *c) {
    if (!c) return;
    const WlVkDispatch *vk = &c->vk;
    wl_fsr412_lite_release_sync_events(c);
    if (c->npu_thr_started) {
        pthread_mutex_lock(&c->npu_mu);
        c->npu_stop = 1;
        pthread_cond_broadcast(&c->npu_cv);
        pthread_cond_broadcast(&c->npu_done_cv);
        pthread_mutex_unlock(&c->npu_mu);
        pthread_join(c->npu_thr, NULL);
    }
    if (c->npu_init_started) {
        pthread_join(c->npu_init_thr, NULL);
    }
    if (c->npu_qnn) wl_fsr4_qnn_free(c->npu_qnn);
    if (vk->DestroyEvent) {
        for (int s = 0; s < 2; s++) {
            if (c->ev_e1[s]) vk->DestroyEvent(vk->device, c->ev_e1[s], NULL);
            if (c->ev_e2[s]) vk->DestroyEvent(vk->device, c->ev_e2[s], NULL);
            if (c->ev_async_done[s]) vk->DestroyEvent(vk->device, c->ev_async_done[s], NULL);
        }
    }
    l4_free_npu_scratch(c);
    l4_free_buf(vk, &c->npu_retire_buf);
    l4_free_img(vk, &c->npu_color_copy[0]);
    l4_free_img(vk, &c->npu_color_copy[1]);

    wl_gpu_timer_destroy(&c->timer, vk);
    for (int i = 0; i < c->vcache_n; i++) {
        if (c->vcache[i].view) vk->DestroyImageView(vk->device, c->vcache[i].view, NULL);
    }
    if (c->dpool) vk->DestroyDescriptorPool(vk->device, c->dpool, NULL);
    l4_free_buf(vk, &c->scratch);
    l4_free_buf(vk, &c->weights);
    l4_free_buf(vk, &c->staging);
    l4_free_buf(vk, &c->ubo);
    for (int i = 0; i < L4_IMG_COUNT; i++) l4_free_img(vk, &c->imgs[i]);
    if (c->pipe_k2) vk->DestroyPipeline(vk->device, c->pipe_k2, NULL);
    for (uint32_t i = 0; i < L4_PASSES; i++) {
        if (c->pipe[i]) vk->DestroyPipeline(vk->device, c->pipe[i], NULL);
        if (c->pl[i]) vk->DestroyPipelineLayout(vk->device, c->pl[i], NULL);
        if (c->dsl[i]) vk->DestroyDescriptorSetLayout(vk->device, c->dsl[i], NULL);
    }
    if (c->sampler) vk->DestroySampler(vk->device, c->sampler, NULL);
    pthread_mutex_destroy(&c->npu_mu);
    pthread_cond_destroy(&c->npu_cv);
    pthread_cond_destroy(&c->npu_done_cv);
    free(c);
}
