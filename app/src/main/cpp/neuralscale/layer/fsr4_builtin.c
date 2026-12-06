// Built-in self-contained AMD FSR 4.0.2 INT8 + Qualcomm Hexagon HTP v81/v79 NPU pipeline.
// Compiles the verified 103-op FSR 4.0.2 INT8 U-Net on a background thread on first launch
// via Qualcomm libQnnHtpPrepare.so, caches the binary to filesDir/fsr4/v81/fsr4_v07_i8_cache.bin,
// and executes zero-copy AHardwareBuffer GPU <-> Hexagon HTP inference inside the game's VkCommandBuffer.
#define _GNU_SOURCE
#include "fsr4_builtin.h"
#include "fsr4_qnn.h"
#include "fsr_gpu_timer.h"

#include <android/log.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define F4_TAG "WinlatorFSR4Builtin"
#define F4_LOGI(...) __android_log_print(ANDROID_LOG_INFO, F4_TAG, __VA_ARGS__)
#define F4_LOGW(...) __android_log_print(ANDROID_LOG_WARN, F4_TAG, __VA_ARGS__)
#define F4_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, F4_TAG, __VA_ARGS__)

#define BI_OS_W 1920u
#define BI_OS_H 1080u
#define BI_LR_W 960u
#define BI_LR_H 540u

typedef struct {
    VkBuffer buf;
    VkDeviceMemory mem;
    void *mapped;
    VkDeviceSize size;
} BiBuf;

typedef struct {
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
    VkFormat fmt;
    uint32_t w, h;
    int layout_inited;
} BiImg;

typedef struct {
    float jitter_x, jitter_y;
    float mv_scale_x, mv_scale_y;
    float uv_scale_x, uv_scale_y;
    float jitter_cancel_x, jitter_cancel_y;
    float reset;
    float expo;
    uint32_t os_w, os_h;
    uint32_t lr_w, lr_h;
    uint32_t rw, rh;
    uint32_t flags;
    uint32_t pad0;
} BiPrePC;

typedef struct {
    float jitter_x, jitter_y;
    float uv_scale_x, uv_scale_y;
    float bfloor;
    float expo;
    float sharp;
    uint32_t os_w, os_h;
    uint32_t rw, rh;
    uint32_t pad0;
} BiPostPC;

typedef struct {
    float jitter_x, jitter_y;
    float expo;
    float sharp;
    uint32_t rw, rh;
    int valid;
} BiSlotMeta;

#define BI_VIEW_CACHE 64
typedef struct {
    VkImage img;
    VkFormat fmt;
    VkImageAspectFlags aspect;
    VkImageView view;
} BiViewEnt;

struct WlFsr4Builtin {
    WlVkDispatch vk;
    char fsr4_dir[512];
    char power_mode[32];

    // Init state: 0 = compiling, 1 = ready, -1 = failed
    volatile int init_state;
    char fail_reason[64];
    pthread_t init_thr;
    int init_thr_started;
    volatile int stop_requested;

    // QNN NPU handle (initialized on init_thr, bound to Vulkan on first dispatch after init_state==1)
    wl_fsr4_qnn *qnn;
    uint8_t pass0_wb[WL_FSR4_PASS0_WB_BYTES];
    int vk_qnn_bound;
    int ahb_is_staging;

    // Vulkan compute pipelines & descriptors
    VkSampler sampler_linear;
    VkSampler sampler_nearest;
    VkDescriptorSetLayout dsl_pre, dsl_post_a, dsl_post_b;
    VkPipelineLayout pl_pre, pl_post_a, pl_post_b;
    VkPipeline pipe_pre, pipe_post_a, pipe_post_b;
    VkDescriptorPool dpool;
    VkDescriptorSet ds_pre[2], ds_post_a[2], ds_post_b[2];

    // Internal GPU buffers & images (2-slot ring for exact 1-frame temporal alignment)
    BiBuf wb_buf;
    BiBuf hist_buf[2];
    BiBuf rec_buf[2];
    BiBuf rpj_buf[2];
    BiBuf ahb_buf;
    BiBuf retire_buf;
    BiImg color_copy[2];
    BiImg out_img;
    BiImg dummy_img;
    int out_img_init;
    int dummy_img_init;

    BiSlotMeta slot_meta[2];
    float prev_jitter_x, prev_jitter_y;
    int have_prev_jitter;

    // Async GPU-retire-gated HTP worker (4-slot ring queue so jobs are never overwritten)
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_cond_t done_cv;
    pthread_t htp_thr;
    int htp_thr_started;
    int htp_stop;
    int q_slot[4];
    int q_sync[4];
    uint32_t q_seq[4];
    uint32_t q_head;
    uint32_t q_tail;
    int slot_submitted[2];
    int slot_done[2];
    int has_prev_hist;
    int last_was_sync;
    uint32_t last_htp_us;
    uint64_t npu_dispatches;
    uint32_t frame_idx;
    volatile int need_reset;
    VkEvent ev_e1[2];
    VkEvent ev_e2[2];
    WlGpuTimer timer;

    BiViewEnt vcache[BI_VIEW_CACHE];
    int vcache_n;
};

static int bi_is_depth_fmt(VkFormat fmt) {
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

static VkImageAspectFlags bi_depth_bar_aspect(VkFormat fmt) {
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

static uint32_t bi_find_mem(const WlVkDispatch *vk, uint32_t bits, VkMemoryPropertyFlags want) {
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

static int bi_create_buf(const WlVkDispatch *vk, BiBuf *b, VkDeviceSize sz,
                         VkBufferUsageFlags usage, VkMemoryPropertyFlags props, int map_it) {
    memset(b, 0, sizeof *b);
    b->size = sz;
    VkBufferCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = sz, .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    if (vk->CreateBuffer(vk->device, &ci, NULL, &b->buf) != VK_SUCCESS) return 0;
    VkMemoryRequirements mr;
    vk->GetBufferMemoryRequirements(vk->device, b->buf, &mr);
    uint32_t mt = bi_find_mem(vk, mr.memoryTypeBits, props);
    if (mt == UINT32_MAX) return 0;
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = mt };
    if (vk->AllocateMemory(vk->device, &ai, NULL, &b->mem) != VK_SUCCESS) return 0;
    if (vk->BindBufferMemory(vk->device, b->buf, b->mem, 0) != VK_SUCCESS) return 0;
    if (map_it) {
        if (vk->MapMemory(vk->device, b->mem, 0, sz, 0, &b->mapped) != VK_SUCCESS) return 0;
        memset(b->mapped, 0, (size_t)sz);
    }
    return 1;
}

static void bi_destroy_buf(const WlVkDispatch *vk, BiBuf *b) {
    if (b->mapped && b->mem) vk->UnmapMemory(vk->device, b->mem);
    if (b->buf) vk->DestroyBuffer(vk->device, b->buf, NULL);
    if (b->mem) vk->FreeMemory(vk->device, b->mem, NULL);
    memset(b, 0, sizeof *b);
}

static int bi_create_img(const WlVkDispatch *vk, BiImg *im, uint32_t w, uint32_t h,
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
    uint32_t mt = bi_find_mem(vk, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX) return 0;
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = mt };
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

static void bi_destroy_img(const WlVkDispatch *vk, BiImg *im) {
    if (im->view) vk->DestroyImageView(vk->device, im->view, NULL);
    if (im->img) vk->DestroyImage(vk->device, im->img, NULL);
    if (im->mem) vk->FreeMemory(vk->device, im->mem, NULL);
    memset(im, 0, sizeof *im);
}

static int bi_import_ahb_buf(const WlVkDispatch *vk, BiBuf *b, void *ahb, VkDeviceSize sz) {
    memset(b, 0, sizeof *b);
    b->size = sz;
    if (!vk->has_ext_ahb || !vk->GetAndroidHardwareBufferPropertiesANDROID || !ahb) return 0;

    VkExternalMemoryBufferCreateInfo em = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID,
    };
    VkBufferCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &em,
        .size = sz,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    if (vk->CreateBuffer(vk->device, &ci, NULL, &b->buf) != VK_SUCCESS) return 0;

    VkAndroidHardwareBufferPropertiesANDROID ap = { .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID };
    if (vk->GetAndroidHardwareBufferPropertiesANDROID(vk->device, (const struct AHardwareBuffer *)ahb, &ap) != VK_SUCCESS) {
        bi_destroy_buf(vk, b);
        return 0;
    }
    uint32_t mt = bi_find_mem(vk, ap.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX) mt = bi_find_mem(vk, ap.memoryTypeBits, 0);
    if (mt == UINT32_MAX) { bi_destroy_buf(vk, b); return 0; }

    VkImportAndroidHardwareBufferInfoANDROID imp = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID,
        .buffer = (struct AHardwareBuffer *)ahb,
    };
    VkMemoryDedicatedAllocateInfo ded = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .pNext = &imp, .buffer = b->buf,
    };
    VkMemoryAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &ded,
        .allocationSize = ap.allocationSize, .memoryTypeIndex = mt,
    };
    if (vk->AllocateMemory(vk->device, &ai, NULL, &b->mem) != VK_SUCCESS) {
        bi_destroy_buf(vk, b);
        return 0;
    }
    if (vk->BindBufferMemory(vk->device, b->buf, b->mem, 0) != VK_SUCCESS) {
        bi_destroy_buf(vk, b);
        return 0;
    }
    return 1;
}

static VkShaderModule bi_load_spv(const WlVkDispatch *vk, const char *dir, const char *name) {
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
    VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = (size_t)sz, .pCode = (const uint32_t *)buf };
    VkShaderModule sm = VK_NULL_HANDLE;
    vk->CreateShaderModule(vk->device, &ci, NULL, &sm);
    free(buf);
    return sm;
}

static int bi_create_pipe(const WlVkDispatch *vk, const char *dir, const char *spv_name,
                          const VkDescriptorSetLayoutBinding *binds, uint32_t nbinds,
                          uint32_t pc_bytes,
                          VkDescriptorSetLayout *out_dsl, VkPipelineLayout *out_pl, VkPipeline *out_pipe) {
    VkShaderModule sm = bi_load_spv(vk, dir, spv_name);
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

static void *bi_init_worker(void *arg) {
    WlFsr4Builtin *b = (WlFsr4Builtin *)arg;
    wl_fsr4_qnn *q = wl_fsr4_qnn_init_builtin(b->fsr4_dir, b->power_mode, b->pass0_wb);
    if (!q || b->stop_requested) {
        if (q) wl_fsr4_qnn_free(q);
        const char *err = wl_fsr4_qnn_last_error();
        snprintf(b->fail_reason, sizeof b->fail_reason, "%s", (err && *err && strcmp(err, "none") != 0) ? err : "npu_compile_failed");
        __sync_synchronize();
        b->init_state = -1;
        return NULL;
    }
    b->qnn = q;
    __sync_synchronize();
    b->init_state = 1;
    return NULL;
}

static void *bi_htp_worker(void *arg) {
    WlFsr4Builtin *b = (WlFsr4Builtin *)arg;
    for (;;) {
        pthread_mutex_lock(&b->mu);
        while (!b->htp_stop && b->q_head == b->q_tail) {
            pthread_cond_wait(&b->cv, &b->mu);
        }
        if (b->htp_stop) {
            pthread_mutex_unlock(&b->mu);
            break;
        }
        uint32_t qi = b->q_head & 3u;
        int slot = b->q_slot[qi];
        int is_sync = b->q_sync[qi];
        uint32_t seq = b->q_seq[qi];
        b->q_head++;
        pthread_mutex_unlock(&b->mu);

        // Wait for GPU to retire pre-pass into AHB slot (up to 250 ms)
        int gpu_ready = 0;
        if (is_sync && b->ev_e1[slot] && b->vk.GetEventStatus) {
            for (int iter = 0; iter < 5000 && !b->htp_stop; iter++) {
                if (b->vk.GetEventStatus(b->vk.device, b->ev_e1[slot]) == VK_EVENT_SET) {
                    gpu_ready = 1;
                    break;
                }
                usleep(50);
            }
        } else {
            volatile uint32_t *retire = (volatile uint32_t *)b->retire_buf.mapped;
            int waited_us = 0;
            while (retire && !b->htp_stop && waited_us < 250000) {
                uint32_t cur_seq = __atomic_load_n(&retire[slot], __ATOMIC_ACQUIRE);
                if ((int32_t)(cur_seq - seq) >= 0) {
                    gpu_ready = 1;
                    break;
                }
                usleep(100);
                waited_us += 100;
            }
        }
        if (b->htp_stop) {
            if (is_sync && b->ev_e2[slot] && b->vk.SetEvent) b->vk.SetEvent(b->vk.device, b->ev_e2[slot]);
            break;
        }

        int ok = 0;
        double ms = 0.0;
        if (gpu_ready) {
            uint8_t *qmap = b->ahb_is_staging ? (uint8_t *)wl_fsr4_qnn_mapped(b->qnn) : NULL;
            uint8_t *smap = b->ahb_is_staging ? (uint8_t *)b->ahb_buf.mapped : NULL;
            size_t off_in  = (size_t)slot * WL_FSR4_BUILTIN_IN_BYTES;
            size_t off_out = 2u * (size_t)WL_FSR4_BUILTIN_IN_BYTES + (size_t)slot * WL_FSR4_BUILTIN_OUT_BYTES;
            if (b->ahb_is_staging && qmap && smap) {
                memcpy(qmap + off_in, smap + off_in, WL_FSR4_BUILTIN_IN_BYTES);
            }

            ok = wl_fsr4_qnn_exec_builtin(b->qnn, slot, &ms);
            if (ok && b->ahb_is_staging && qmap && smap) {
                memcpy(smap + off_out, qmap + off_out, WL_FSR4_BUILTIN_OUT_BYTES);
                __sync_synchronize();
            }
        }
        // ALWAYS release E2 in Sync mode (even on timeout) so GPU can never deadlock!
        if (is_sync && b->ev_e2[slot] && b->vk.SetEvent) {
            b->vk.SetEvent(b->vk.device, b->ev_e2[slot]);
        }
        pthread_mutex_lock(&b->mu);
        if (ok) {
            b->slot_done[slot] = 1;
            b->last_htp_us = (uint32_t)(ms * 1000.0);
            b->npu_dispatches++;
        } else {
            b->slot_submitted[slot] = 0;
        }
        pthread_cond_broadcast(&b->done_cv);
        pthread_mutex_unlock(&b->mu);
    }
    return NULL;
}

static VkImageView bi_get_view(WlFsr4Builtin *b, VkImage img, VkFormat fmt, VkImageAspectFlags aspect) {
    for (int i = 0; i < b->vcache_n; i++) {
        if (b->vcache[i].img == img && b->vcache[i].fmt == fmt && b->vcache[i].aspect == aspect)
            return b->vcache[i].view;
    }
    VkImageViewCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
        .subresourceRange = { aspect, 0, 1, 0, 1 },
    };
    VkImageView v = VK_NULL_HANDLE;
    if (b->vk.CreateImageView(b->vk.device, &ci, NULL, &v) != VK_SUCCESS) return VK_NULL_HANDLE;
    if (b->vcache_n >= BI_VIEW_CACHE) {
        b->vk.DestroyImageView(b->vk.device, b->vcache[0].view, NULL);
        memmove(&b->vcache[0], &b->vcache[1], (BI_VIEW_CACHE - 1) * sizeof(BiViewEnt));
        b->vcache_n--;
    }
    b->vcache[b->vcache_n++] = (BiViewEnt){ img, fmt, aspect, v };
    return v;
}

static void bi_img_barrier_asp(const WlVkDispatch *vk, VkCommandBuffer cb, VkImage img,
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

static void bi_img_barrier(const WlVkDispatch *vk, VkCommandBuffer cb, VkImage img,
                           VkImageLayout oldL, VkImageLayout newL,
                           VkPipelineStageFlags srcS, VkPipelineStageFlags dstS,
                           VkAccessFlags srcA, VkAccessFlags dstA) {
    bi_img_barrier_asp(vk, cb, img, VK_IMAGE_ASPECT_COLOR_BIT, oldL, newL, srcS, dstS, srcA, dstA);
}

static void bi_buf_barrier(const WlVkDispatch *vk, VkCommandBuffer cb, VkBuffer buf,
                           VkDeviceSize off, VkDeviceSize sz,
                           VkPipelineStageFlags srcS, VkPipelineStageFlags dstS,
                           VkAccessFlags srcA, VkAccessFlags dstA) {
    VkBufferMemoryBarrier bar = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = srcA, .dstAccessMask = dstA,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = buf, .offset = off, .size = sz,
    };
    vk->CmdPipelineBarrier(cb, srcS, dstS, 0, 0, NULL, 1, &bar, 0, NULL);
}

static int bi_ensure_color_copy(WlFsr4Builtin *b, int slot, uint32_t rw, uint32_t rh) {
    BiImg *im = &b->color_copy[slot];
    if (im->img && im->w == rw && im->h == rh) return 1;
    if (im->img) {
        if (b->vk.DeviceWaitIdle) b->vk.DeviceWaitIdle(b->vk.device);
        bi_destroy_img(&b->vk, im);
    }
    if (!bi_create_img(&b->vk, im, rw, rh, VK_FORMAT_R16G16B16A16_SFLOAT,
                       VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        return 0;
    }
    // Bind color_copy[slot] to ds_post_a[slot] binding 0
    VkDescriptorImageInfo c_ii = { b->sampler_nearest, im->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkWriteDescriptorSet w = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = b->ds_post_a[slot], .dstBinding = 0,
        .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &c_ii,
    };
    b->vk.UpdateDescriptorSets(b->vk.device, 1, &w, 0, NULL);
    return 1;
}

WlFsr4Builtin *wl_fsr4_builtin_create(const WlVkDispatch *vk, const char *fsr4_dir, const char *power_mode) {
    if (!vk || !fsr4_dir || !*fsr4_dir) return NULL;
    if (!vk->CreateDescriptorPool || !vk->AllocateDescriptorSets ||
        !vk->UpdateDescriptorSets || !vk->CmdBindDescriptorSets) return NULL;

    // Verify bundled self-contained files exist
    char test_p[640];
    snprintf(test_p, sizeof test_p, "%s/fsr4_v07_i8.wpack", fsr4_dir);
    if (access(test_p, R_OK) != 0) return NULL;
    snprintf(test_p, sizeof test_p, "%s/fsr4_builtin_pre.spv", fsr4_dir);
    if (access(test_p, R_OK) != 0) return NULL;

    WlFsr4Builtin *b = (WlFsr4Builtin *)calloc(1, sizeof *b);
    if (!b) return NULL;
    b->vk = *vk;
    snprintf(b->fsr4_dir, sizeof b->fsr4_dir, "%s", fsr4_dir);
    snprintf(b->power_mode, sizeof b->power_mode, "%s", power_mode ? power_mode : "turbo");
    pthread_mutex_init(&b->mu, NULL);
    pthread_cond_init(&b->cv, NULL);
    pthread_cond_init(&b->done_cv, NULL);
    b->need_reset = 1;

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
    if (vk->CreateSampler(vk->device, &sci_lin, NULL, &b->sampler_linear) != VK_SUCCESS ||
        vk->CreateSampler(vk->device, &sci_near, NULL, &b->sampler_nearest) != VK_SUCCESS) goto fail;

    VkDescriptorSetLayoutBinding b_pre[8] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {6, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {7, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
    };
    VkDescriptorSetLayoutBinding b_pa[5] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
    };
    VkDescriptorSetLayoutBinding b_pb[2] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,  1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
    };

    if (!bi_create_pipe(vk, fsr4_dir, "fsr4_builtin_pre.spv", b_pre, 8, sizeof(BiPrePC),
                        &b->dsl_pre, &b->pl_pre, &b->pipe_pre) ||
        !bi_create_pipe(vk, fsr4_dir, "fsr4_builtin_post_a.spv", b_pa, 5, sizeof(BiPostPC),
                        &b->dsl_post_a, &b->pl_post_a, &b->pipe_post_a) ||
        !bi_create_pipe(vk, fsr4_dir, "fsr4_builtin_post_b.spv", b_pb, 2, sizeof(BiPostPC),
                        &b->dsl_post_b, &b->pl_post_b, &b->pipe_post_b)) {
        F4_LOGE("failed to create built-in FSR 4 compute pipelines");
        goto fail;
    }

    VkDescriptorPoolSize psizes[3] = {
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 12 },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 24 },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 4 },
    };
    VkDescriptorPoolCreateInfo dpci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 6, .poolSizeCount = 3, .pPoolSizes = psizes,
    };
    if (vk->CreateDescriptorPool(vk->device, &dpci, NULL, &b->dpool) != VK_SUCCESS) goto fail;

    VkDescriptorSetLayout layouts[6] = {
        b->dsl_pre, b->dsl_pre, b->dsl_post_a, b->dsl_post_a, b->dsl_post_b, b->dsl_post_b
    };
    VkDescriptorSet sets[6];
    VkDescriptorSetAllocateInfo dsai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = b->dpool, .descriptorSetCount = 6, .pSetLayouts = layouts,
    };
    if (vk->AllocateDescriptorSets(vk->device, &dsai, sets) != VK_SUCCESS) goto fail;
    b->ds_pre[0] = sets[0]; b->ds_pre[1] = sets[1];
    b->ds_post_a[0] = sets[2]; b->ds_post_a[1] = sets[3];
    b->ds_post_b[0] = sets[4]; b->ds_post_b[1] = sets[5];

    const VkDeviceSize hist_bytes = (VkDeviceSize)BI_OS_W * BI_OS_H * 8u;
    const VkDeviceSize rec_bytes  = (VkDeviceSize)BI_OS_W * BI_OS_H * 4u;
    const VkMemoryPropertyFlags host_coh = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const VkMemoryPropertyFlags dev_loc  = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;

    if (!bi_create_buf(vk, &b->wb_buf, WL_FSR4_PASS0_WB_BYTES, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, host_coh, 1) ||
        !bi_create_buf(vk, &b->retire_buf, 16, VK_BUFFER_USAGE_TRANSFER_DST_BIT, host_coh, 1) ||
        !bi_create_buf(vk, &b->hist_buf[0], hist_bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, dev_loc, 0) ||
        !bi_create_buf(vk, &b->hist_buf[1], hist_bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, dev_loc, 0) ||
        !bi_create_buf(vk, &b->rec_buf[0],  rec_bytes,  VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, dev_loc, 0) ||
        !bi_create_buf(vk, &b->rec_buf[1],  rec_bytes,  VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, dev_loc, 0) ||
        !bi_create_buf(vk, &b->rpj_buf[0],  hist_bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, dev_loc, 0) ||
        !bi_create_buf(vk, &b->rpj_buf[1],  hist_bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, dev_loc, 0) ||
        !bi_create_img(vk, &b->out_img, BI_OS_W, BI_OS_H, VK_FORMAT_R16G16B16A16_SFLOAT,
                       VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT) ||
        !bi_create_img(vk, &b->dummy_img, 1, 1, VK_FORMAT_R16G16_SFLOAT,
                       VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        F4_LOGE("failed to allocate built-in FSR 4 GPU buffers/images");
        goto fail;
    }

    wl_gpu_timer_init(&b->timer, vk);
    if (vk->CreateEvent) {
        VkEventCreateInfo eci = { VK_STRUCTURE_TYPE_EVENT_CREATE_INFO };
        vk->CreateEvent(vk->device, &eci, NULL, &b->ev_e1[0]);
        vk->CreateEvent(vk->device, &eci, NULL, &b->ev_e1[1]);
        vk->CreateEvent(vk->device, &eci, NULL, &b->ev_e2[0]);
        vk->CreateEvent(vk->device, &eci, NULL, &b->ev_e2[1]);
    }

    // Launch non-blocking background thread to load cache or compile QNN HTP v81/v79 graph
    b->init_state = 0;
    if (pthread_create(&b->init_thr, NULL, bi_init_worker, b) == 0) {
        b->init_thr_started = 1;
    } else {
        b->init_state = -1;
        goto fail;
    }

    F4_LOGI("Built-in FSR 4.0.2 pipeline created (QNN HTP graph init running in background)");
    return b;

fail:
    wl_fsr4_builtin_destroy(b);
    return NULL;
}

void wl_fsr4_builtin_release_sync_events(WlFsr4Builtin *b) {
    if (!b) return;
    b->htp_stop = 1;
    if (b->vk.SetEvent) {
        for (int s = 0; s < 2; s++) {
            if (b->ev_e2[s]) b->vk.SetEvent(b->vk.device, b->ev_e2[s]);
        }
    }
}

void wl_fsr4_builtin_reset(WlFsr4Builtin *b) {
    if (!b) return;
    pthread_mutex_lock(&b->mu);
    b->need_reset = 1;
    b->has_prev_hist = 0;
    b->slot_submitted[0] = 0;
    b->slot_submitted[1] = 0;
    b->slot_done[0] = 0;
    b->slot_done[1] = 0;
    b->slot_meta[0].valid = 0;
    b->slot_meta[1].valid = 0;
    b->have_prev_jitter = 0;
    pthread_mutex_unlock(&b->mu);
}

static int bi_finish_qnn_bind(WlFsr4Builtin *b) {
    if (b->vk_qnn_bound) return 1;
    if (b->init_state != 1 || !b->qnn) return 0;

    b->ahb_is_staging = 0;
    if (!bi_import_ahb_buf(&b->vk, &b->ahb_buf, wl_fsr4_qnn_ahb(b->qnn), WL_FSR4_BUILTIN_AHB_BYTES)) {
        const VkMemoryPropertyFlags host_coh = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        const VkBufferUsageFlags stg_usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (!bi_create_buf(&b->vk, &b->ahb_buf, WL_FSR4_BUILTIN_AHB_BYTES, stg_usage, host_coh, 1)) {
            F4_LOGE("failed to import QNN AHB or allocate HOST_VISIBLE staging fallback");
            b->init_state = -1;
            return 0;
        }
        b->ahb_is_staging = 1;
        F4_LOGW("AHB VkBuffer import unavailable on this driver; using HOST_VISIBLE staging fallback for Hexagon HTP NPU");
    }
    memcpy(b->wb_buf.mapped, b->pass0_wb, WL_FSR4_PASS0_WB_BYTES);

    // Bind static descriptor buffers for both ping-pong slots (0 and 1):
    //   ds_pre[s]:    reads hist_buf[prev] & rec_buf[prev] (just produced by post_a(prev)), writes ahb_in[s] & rpj_buf[s]
    //   ds_post_a[s]: reads color_copy[s], ahb_out[s], rpj_buf[s] (ALL from frame s!), writes hist_buf[s] & rec_buf[s]
    //   ds_post_b[s]: reads hist_buf[s], writes out_img
    for (int s = 0; s < 2; s++) {
        int prev = s ^ 1;
        VkDescriptorBufferInfo wb_i   = { b->wb_buf.buf, 0, WL_FSR4_PASS0_WB_BYTES };
        VkDescriptorBufferInfo rec_in = { b->rec_buf[prev].buf, 0, b->rec_buf[prev].size };
        VkDescriptorBufferInfo hst_in = { b->hist_buf[prev].buf, 0, b->hist_buf[prev].size };
        VkDescriptorBufferInfo ahb_in = { b->ahb_buf.buf, (VkDeviceSize)s * WL_FSR4_BUILTIN_IN_BYTES, WL_FSR4_BUILTIN_IN_BYTES };
        VkDescriptorBufferInfo rpj_s  = { b->rpj_buf[s].buf, 0, b->rpj_buf[s].size };

        VkWriteDescriptorSet w_pre[5] = {
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = b->ds_pre[s], .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &wb_i },
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = b->ds_pre[s], .dstBinding = 3, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &rec_in },
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = b->ds_pre[s], .dstBinding = 4, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &hst_in },
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = b->ds_pre[s], .dstBinding = 5, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &ahb_in },
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = b->ds_pre[s], .dstBinding = 6, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &rpj_s },
        };
        b->vk.UpdateDescriptorSets(b->vk.device, 5, w_pre, 0, NULL);

        VkDescriptorBufferInfo npu_out = { b->ahb_buf.buf, 2u * (VkDeviceSize)WL_FSR4_BUILTIN_IN_BYTES + (VkDeviceSize)s * WL_FSR4_BUILTIN_OUT_BYTES, WL_FSR4_BUILTIN_OUT_BYTES };
        VkDescriptorBufferInfo hst_out = { b->hist_buf[s].buf, 0, b->hist_buf[s].size };
        VkDescriptorBufferInfo rec_out = { b->rec_buf[s].buf, 0, b->rec_buf[s].size };
        VkWriteDescriptorSet w_pa[4] = {
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = b->ds_post_a[s], .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &npu_out },
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = b->ds_post_a[s], .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &rpj_s },
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = b->ds_post_a[s], .dstBinding = 3, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &hst_out },
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = b->ds_post_a[s], .dstBinding = 4, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &rec_out },
        };
        b->vk.UpdateDescriptorSets(b->vk.device, 4, w_pa, 0, NULL);

        VkDescriptorImageInfo out_ii = { VK_NULL_HANDLE, b->out_img.view, VK_IMAGE_LAYOUT_GENERAL };
        VkWriteDescriptorSet w_pb[2] = {
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = b->ds_post_b[s], .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &hst_out },
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = b->ds_post_b[s], .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,  .pImageInfo  = &out_ii },
        };
        b->vk.UpdateDescriptorSets(b->vk.device, 2, w_pb, 0, NULL);
    }

    if (pthread_create(&b->htp_thr, NULL, bi_htp_worker, b) == 0) {
        b->htp_thr_started = 1;
    }
    b->vk_qnn_bound = 1;
    F4_LOGI("Built-in AMD FSR 4.0.2 INT8 Hexagon HTP NPU path ACTIVE (aligned 1-frame ring, native-res post_a)!");
    return 1;
}

int wl_fsr4_builtin_is_ready(const WlFsr4Builtin *b) {
    return b && b->init_state == 1;
}

int wl_fsr4_builtin_is_compiling(const WlFsr4Builtin *b) {
    return b && b->init_state == 0;
}

int wl_fsr4_builtin_is_staging(const WlFsr4Builtin *b) {
    return b && b->ahb_is_staging;
}

int wl_fsr4_builtin_state(const WlFsr4Builtin *b) {
    return b ? (int)b->init_state : -2;
}

int wl_fsr4_builtin_dispatch(WlFsr4Builtin *b, VkCommandBuffer cb,
                             const WlFsr4FrameDesc *frame,
                             VkImage color_img, VkFormat color_fmt, uint32_t cw, uint32_t ch,
                             VkImage depth_img, VkFormat depth_fmt,
                             VkImage motion_img, VkFormat motion_fmt,
                             VkImage out_img, uint32_t ow, uint32_t oh,
                             int npu_sync, float sharpness,
                             uint32_t *out_gpu_us,
                             uint32_t *out_htp_us, uint64_t *out_npu_dispatches,
                             const char **out_reason) {
    if (!b) return 0;
    if (b->init_state == 0) {
        if (out_reason) *out_reason = "compiling_npu_graph";
        return 1;
    }
    if (b->init_state < 0) {
        if (out_reason) *out_reason = b->fail_reason[0] ? b->fail_reason : "npu_compile_failed";
        return 0;
    }
    if (!bi_finish_qnn_bind(b)) {
        if (out_reason) *out_reason = "ahb_import_failed";
        return 0;
    }

    VkImageView color_v = bi_get_view(b, color_img, color_fmt, VK_IMAGE_ASPECT_COLOR_BIT);
    if (!color_v) {
        if (out_reason) *out_reason = "view_create_failed";
        return 0;
    }
    VkImageView mv_v = (motion_img != VK_NULL_HANDLE && motion_fmt != VK_FORMAT_UNDEFINED)
        ? bi_get_view(b, motion_img, motion_fmt, VK_IMAGE_ASPECT_COLOR_BIT)
        : b->dummy_img.view;
    if (!mv_v) mv_v = b->dummy_img.view;

    int has_depth = 0;
    VkImageView dep_v = b->dummy_img.view;
    VkImageAspectFlags dep_bar_asp = VK_IMAGE_ASPECT_COLOR_BIT;
    if (depth_img != VK_NULL_HANDLE && depth_fmt != VK_FORMAT_UNDEFINED) {
        VkImageAspectFlags v_asp = bi_is_depth_fmt(depth_fmt) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        VkImageView dv = bi_get_view(b, depth_img, depth_fmt, v_asp);
        if (dv) {
            dep_v = dv;
            dep_bar_asp = bi_depth_bar_aspect(depth_fmt);
            has_depth = 1;
        }
    }

    const WlVkDispatch *vk = &b->vk;
    if (!b->dummy_img_init) {
        bi_img_barrier(vk, cb, b->dummy_img.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkClearColorValue z = { .float32 = {0.f, 0.f, 0.f, 0.f} };
        VkImageSubresourceRange sr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vk->CmdClearColorImage(cb, b->dummy_img.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &z, 1, &sr);
        bi_img_barrier(vk, cb, b->dummy_img.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        b->dummy_img_init = 1;
    }
    if (!b->out_img_init) {
        bi_img_barrier(vk, cb, b->out_img.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                       VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, VK_ACCESS_SHADER_WRITE_BIT);
        b->out_img_init = 1;
    }

    uint32_t rw = frame->render_w ? frame->render_w : cw;
    uint32_t rh = frame->render_h ? frame->render_h : ch;
    if (cw && rw > cw) rw = cw;
    if (ch && rh > ch) rh = ch;
    if (rw == 0) rw = BI_LR_W;
    if (rh == 0) rh = BI_LR_H;

    int cur = (int)(b->frame_idx & 1u);
    int prev = cur ^ 1;
    int do_reset = b->need_reset || ((frame->flags & WLFSR4_FLAG_RESET) != 0);
    b->need_reset = 0;

    if (!bi_ensure_color_copy(b, cur, rw, rh)) {
        if (out_reason) *out_reason = "color_copy_alloc_failed";
        return 0;
    }

    uint32_t tslot = wl_gpu_timer_begin(&b->timer, vk, cb);

    // User-adjustable RCAS sharpness override (0.0..1.0; negative = default 0.55)
    float sharp = sharpness;
    if (!isfinite(sharp) || sharp < 0.0f) sharp = (isfinite(frame->sharpness) && frame->sharpness >= 0.05f) ? frame->sharpness : 0.55f;
    if (sharp > 1.0f) sharp = 1.0f;

    int do_sync = (npu_sync && vk->CmdSetEvent && vk->CmdWaitEvents && b->ev_e1[cur] && b->ev_e2[cur]) ? 1 : 0;
    if (b->has_prev_hist && b->last_was_sync != do_sync) {
        // Clean history reset on live Sync <-> Async toggle
        do_reset = 1;
        b->has_prev_hist = 0;
        pthread_mutex_lock(&b->mu);
        b->slot_submitted[0] = b->slot_submitted[1] = 0;
        b->slot_done[0] = b->slot_done[1] = 0;
        b->slot_meta[0].valid = b->slot_meta[1].valid = 0;
        pthread_mutex_unlock(&b->mu);
    }
    b->last_was_sync = do_sync;

    // Wait for previous slot's HTP NPU inference in Async mode (200 ms cap prevents 25-33 ms GPU frames from ever timing out/flickering!)
    pthread_mutex_lock(&b->mu);
    if (!do_sync && b->slot_submitted[prev] && !b->slot_done[prev] && !b->htp_stop) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 200000000L; // 200 ms cap
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec += 1; ts.tv_nsec -= 1000000000L; }
        while (b->slot_submitted[prev] && !b->slot_done[prev] && !b->htp_stop) {
            if (pthread_cond_timedwait(&b->done_cv, &b->mu, &ts) == ETIMEDOUT) break;
        }
    }
    int prev_ready = (!do_sync) && b->slot_done[prev] && b->slot_meta[prev].valid && b->color_copy[prev].img != VK_NULL_HANDLE;
    uint32_t htp_us = b->last_htp_us;
    uint64_t disps = b->npu_dispatches;
    pthread_mutex_unlock(&b->mu);

    // =========================================================================
    // STEP A: Finish Frame N-1 FIRST (post_a[prev] -> post_b[prev] -> dst_img)
    // Uses 100% Frame N-1 inputs: color_copy[prev] (full native rw x rh!),
    // ahb_out[prev] (Hexagon HTP NPU mask), rpj_buf[prev], and slot_meta[prev].
    // Updates hist_buf[prev] & rec_buf[prev] BEFORE pre_pass[cur] reads them!
    // =========================================================================
    if (prev_ready) {
        const BiSlotMeta *pm = &b->slot_meta[prev];
        bi_buf_barrier(vk, cb, b->ahb_buf.buf,
                       2u * (VkDeviceSize)WL_FSR4_BUILTIN_IN_BYTES + (VkDeviceSize)prev * WL_FSR4_BUILTIN_OUT_BYTES,
                       WL_FSR4_BUILTIN_OUT_BYTES,
                       VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);

        BiPostPC post_pc = {
            pm->jitter_x, pm->jitter_y, 1.0f, 1.0f,
            0.0f, // bfloor = 0.0: zero forced ghost trails behind moving characters!
            pm->expo, pm->sharp,
            BI_OS_W, BI_OS_H, pm->rw, pm->rh, 0u,
        };
        vk->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, b->pipe_post_a);
        vk->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, b->pl_post_a, 0, 1, &b->ds_post_a[prev], 0, NULL);
        vk->CmdPushConstants(cb, b->pl_post_a, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof post_pc, &post_pc);
        vk->CmdDispatch(cb, (BI_OS_W + 7u) / 8u, (BI_OS_H + 7u) / 8u, 1u);

        // Make hist_buf[prev] & rec_buf[prev] visible to BOTH post_b[prev] AND pre_pass[cur]
        bi_buf_barrier(vk, cb, b->hist_buf[prev].buf, 0, b->hist_buf[prev].size,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        bi_buf_barrier(vk, cb, b->rec_buf[prev].buf, 0, b->rec_buf[prev].size,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);

        vk->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, b->pipe_post_b);
        vk->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, b->pl_post_b, 0, 1, &b->ds_post_b[prev], 0, NULL);
        vk->CmdPushConstants(cb, b->pl_post_b, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof post_pc, &post_pc);
        vk->CmdDispatch(cb, (BI_OS_W + 7u) / 8u, (BI_OS_H + 7u) / 8u, 1u);

        // Blit internal 1920x1080 RGBA16F -> game's exact output image
        VkImageLayout o_old = frame->output.vk_layout ? (VkImageLayout)frame->output.vk_layout : VK_IMAGE_LAYOUT_GENERAL;
        bi_img_barrier(vk, cb, b->out_img.img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        bi_img_barrier(vk, cb, out_img, o_old, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);

        VkImageBlit blit = {
            .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .srcOffsets = { {0, 0, 0}, {(int32_t)BI_OS_W, (int32_t)BI_OS_H, 1} },
            .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .dstOffsets = { {0, 0, 0}, {(int32_t)ow, (int32_t)oh, 1} },
        };
        vk->CmdBlitImage(cb, b->out_img.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         out_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                         (ow == BI_OS_W && oh == BI_OS_H) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);

        bi_img_barrier(vk, cb, b->out_img.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
        bi_img_barrier(vk, cb, out_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, o_old,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    }

    // =========================================================================
    // STEP B: Run Pre-Pass for Frame N (reads JUST-UPDATED hist[prev]/rec[prev]!)
    // =========================================================================
    VkDescriptorImageInfo c_ii   = { b->sampler_linear,  color_v, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkDescriptorImageInfo mv_ii  = { b->sampler_nearest, mv_v,    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkDescriptorImageInfo dep_ii = { b->sampler_nearest, dep_v,   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkWriteDescriptorSet w_imgs[3] = {
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = b->ds_pre[cur], .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &c_ii },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = b->ds_pre[cur], .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &mv_ii },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = b->ds_pre[cur], .dstBinding = 7, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &dep_ii },
    };
    vk->UpdateDescriptorSets(vk->device, 3, w_imgs, 0, NULL);

    VkImageLayout c_old = frame->color.vk_layout ? (VkImageLayout)frame->color.vk_layout : VK_IMAGE_LAYOUT_GENERAL;
    VkImageLayout m_old = frame->motion.vk_layout ? (VkImageLayout)frame->motion.vk_layout : VK_IMAGE_LAYOUT_GENERAL;
    VkImageLayout d_old = frame->depth.vk_layout ? (VkImageLayout)frame->depth.vk_layout : VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    if (c_old != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        bi_img_barrier(vk, cb, color_img, c_old, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    if (motion_img != VK_NULL_HANDLE && m_old != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        bi_img_barrier(vk, cb, motion_img, m_old, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    if (has_depth && d_old != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        bi_img_barrier_asp(vk, cb, depth_img, dep_bar_asp, d_old, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    }

    // Exact NGX/FFX MV scaling: raw_mv * mv_scale is in pixels of mv_res (rw,rh or ow,oh)
    int disp_res_mv = (frame->flags & WLFSR4_FLAG_DISPLAY_RES_MV) != 0;
    float mv_res_w = (float)(disp_res_mv ? ow : rw);
    float mv_res_h = (float)(disp_res_mv ? oh : rh);
    float mvsx = (frame->mv_scale_x != 0.f ? frame->mv_scale_x : 1.f) / mv_res_w;
    float mvsy = (frame->mv_scale_y != 0.f ? frame->mv_scale_y : 1.f) / mv_res_h;

    // Optional MVJittered cancellation (official AMD FSR formula)
    float jcx = 0.f, jcy = 0.f;
    if ((frame->flags & WLFSR4_FLAG_MV_JITTERED) && b->have_prev_jitter && !do_reset) {
        jcx = (b->prev_jitter_x - frame->jitter_x) / (float)rw;
        jcy = (b->prev_jitter_y - frame->jitter_y) / (float)rh;
    }
    b->prev_jitter_x = frame->jitter_x;
    b->prev_jitter_y = frame->jitter_y;
    b->have_prev_jitter = 1;

    float expo = (isfinite(frame->pre_exposure) && frame->pre_exposure > 1e-4f) ? frame->pre_exposure : 1.f;
    float uvsx = cw ? ((float)rw / (float)cw) : 1.f;
    float uvsy = ch ? ((float)rh / (float)ch) : 1.f;

    uint32_t pre_flags = 0u;
    if (has_depth) pre_flags |= 1u;
    if (frame->flags & WLFSR4_FLAG_DEPTH_INVERTED) pre_flags |= 2u;
    if (disp_res_mv) pre_flags |= 4u;

    // CRITICAL FIX: In Sync mode, post_a[prev] ALREADY updated hist_buf[prev]/rec_buf[prev] in the previous frame!
    // Previously `(!prev_ready)` was ALWAYS 1 in Sync mode, resetting temporal history every frame and destroying AA!
    int pre_reset = do_reset || (do_sync ? !b->has_prev_hist : !prev_ready);

    BiPrePC pre_pc = {
        frame->jitter_x, frame->jitter_y,
        mvsx, mvsy, uvsx, uvsy,
        jcx, jcy,
        pre_reset ? 1.f : 0.f, expo,
        BI_OS_W, BI_OS_H, BI_LR_W, BI_LR_H,
        rw, rh, pre_flags, 0u,
    };
    vk->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, b->pipe_pre);
    vk->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, b->pl_pre, 0, 1, &b->ds_pre[cur], 0, NULL);
    vk->CmdPushConstants(cb, b->pl_pre, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pre_pc, &pre_pc);
    vk->CmdDispatch(cb, (BI_LR_W + 7u) / 8u, (BI_LR_H + 7u) / 8u, 1u);

    // =========================================================================
    // STEP C: Snapshot Frame N's native rw x rh color into color_copy[cur]
    // so Frame N+1's post_a[cur] has exact temporally matched native pixels!
    // =========================================================================
    bi_img_barrier(vk, cb, color_img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                   VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    bi_img_barrier(vk, cb, b->color_copy[cur].img,
                   b->color_copy[cur].layout_inited ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                   VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageBlit ccopy = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .srcOffsets = { {0, 0, 0}, {(int32_t)rw, (int32_t)rh, 1} },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .dstOffsets = { {0, 0, 0}, {(int32_t)rw, (int32_t)rh, 1} },
    };
    vk->CmdBlitImage(cb, color_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     b->color_copy[cur].img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ccopy, VK_FILTER_NEAREST);
    bi_img_barrier(vk, cb, b->color_copy[cur].img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    b->color_copy[cur].layout_inited = 1;

    // Restore game input image layouts
    bi_img_barrier(vk, cb, color_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, c_old,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                   VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    if (motion_img != VK_NULL_HANDLE && m_old != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        bi_img_barrier(vk, cb, motion_img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, m_old,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    }
    if (has_depth && d_old != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        bi_img_barrier_asp(vk, cb, depth_img, dep_bar_asp, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, d_old,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                           VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    }

    // Save current slot metadata
    b->slot_meta[cur] = (BiSlotMeta){
        .jitter_x = frame->jitter_x,
        .jitter_y = frame->jitter_y,
        .expo = expo,
        .sharp = sharp,
        .rw = rw,
        .rh = rh,
        .valid = 1,
    };

    // =========================================================================
    // STEP D: Signal GPU retire & wake Hexagon HTP NPU worker for slot[cur]
    // =========================================================================
    bi_buf_barrier(vk, cb, b->ahb_buf.buf, (VkDeviceSize)cur * WL_FSR4_BUILTIN_IN_BYTES, WL_FSR4_BUILTIN_IN_BYTES,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                   VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT);

    uint32_t seq = ++b->frame_idx;
    if (do_sync) {
        if (vk->ResetEvent) {
            vk->ResetEvent(vk->device, b->ev_e1[cur]);
            vk->ResetEvent(vk->device, b->ev_e2[cur]);
        }
        vk->CmdSetEvent(cb, b->ev_e1[cur], VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    } else {
        vk->CmdFillBuffer(cb, b->retire_buf.buf, (VkDeviceSize)cur * 4u, 4u, seq);
        bi_buf_barrier(vk, cb, b->retire_buf.buf, (VkDeviceSize)cur * 4u, 4u,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                       VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
    }

    pthread_mutex_lock(&b->mu);
    b->slot_submitted[cur] = 1;
    b->slot_done[cur] = 0;
    {
        uint32_t qi = b->q_tail & 3u;
        b->q_slot[qi] = cur;
        b->q_sync[qi] = do_sync;
        b->q_seq[qi] = seq;
        b->q_tail++;
    }
    pthread_cond_signal(&b->cv);
    pthread_mutex_unlock(&b->mu);

    // SYNC MODE: Wait inside the SAME command buffer for HTP E2 (~3.5 ms) and immediately run post_a/post_b[cur]!
    if (do_sync) {
        VkMemoryBarrier mb_e2 = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT };
        vk->CmdWaitEvents(cb, 1u, &b->ev_e2[cur], VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                          1u, &mb_e2, 0u, NULL, 0u, NULL);

        BiPostPC post_pc = {
            frame->jitter_x, frame->jitter_y, 1.0f, 1.0f,
            0.0f, expo, sharp,
            BI_OS_W, BI_OS_H, rw, rh, 0u,
        };
        vk->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, b->pipe_post_a);
        vk->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, b->pl_post_a, 0, 1, &b->ds_post_a[cur], 0, NULL);
        vk->CmdPushConstants(cb, b->pl_post_a, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof post_pc, &post_pc);
        vk->CmdDispatch(cb, (BI_OS_W + 7u) / 8u, (BI_OS_H + 7u) / 8u, 1u);

        bi_buf_barrier(vk, cb, b->hist_buf[cur].buf, 0, b->hist_buf[cur].size,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        bi_buf_barrier(vk, cb, b->rec_buf[cur].buf, 0, b->rec_buf[cur].size,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);

        vk->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, b->pipe_post_b);
        vk->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, b->pl_post_b, 0, 1, &b->ds_post_b[cur], 0, NULL);
        vk->CmdPushConstants(cb, b->pl_post_b, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof post_pc, &post_pc);
        vk->CmdDispatch(cb, (BI_OS_W + 7u) / 8u, (BI_OS_H + 7u) / 8u, 1u);

        VkImageLayout o_old = frame->output.vk_layout ? (VkImageLayout)frame->output.vk_layout : VK_IMAGE_LAYOUT_GENERAL;
        bi_img_barrier(vk, cb, b->out_img.img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        bi_img_barrier(vk, cb, out_img, o_old, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);

        VkImageBlit blit = {
            .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .srcOffsets = { {0, 0, 0}, {(int32_t)BI_OS_W, (int32_t)BI_OS_H, 1} },
            .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .dstOffsets = { {0, 0, 0}, {(int32_t)ow, (int32_t)oh, 1} },
        };
        vk->CmdBlitImage(cb, b->out_img.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         out_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                         (ow == BI_OS_W && oh == BI_OS_H) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);

        bi_img_barrier(vk, cb, b->out_img.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
        bi_img_barrier(vk, cb, out_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, o_old,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);

        b->has_prev_hist = 1;
        wl_gpu_timer_end(&b->timer, vk, cb, tslot);
        if (out_gpu_us) *out_gpu_us = b->timer.last_us;
        if (out_htp_us) *out_htp_us = htp_us;
        if (out_npu_dispatches) *out_npu_dispatches = disps;
        if (out_reason) *out_reason = b->ahb_is_staging ? "ok_builtin_sync_staging" : "ok_builtin_sync";
        return 2;
    }

    if (prev_ready) b->has_prev_hist = 1;
    wl_gpu_timer_end(&b->timer, vk, cb, tslot);
    if (out_gpu_us) *out_gpu_us = b->timer.last_us;
    if (out_htp_us) *out_htp_us = htp_us;
    if (out_npu_dispatches) *out_npu_dispatches = disps;

    if (!prev_ready) {
        if (out_reason) *out_reason = "warmup";
        return 1;
    }

    if (out_reason) *out_reason = b->ahb_is_staging ? "ok_builtin_async_staging" : "ok_builtin_async";
    return 2;
}

void wl_fsr4_builtin_destroy(WlFsr4Builtin *b) {
    if (!b) return;
    wl_fsr4_builtin_release_sync_events(b);
    b->stop_requested = 1;
    if (b->init_thr_started) {
        pthread_join(b->init_thr, NULL);
        b->init_thr_started = 0;
    }
    if (b->htp_thr_started) {
        pthread_mutex_lock(&b->mu);
        b->htp_stop = 1;
        pthread_cond_broadcast(&b->cv);
        pthread_cond_broadcast(&b->done_cv);
        pthread_mutex_unlock(&b->mu);
        pthread_join(b->htp_thr, NULL);
        b->htp_thr_started = 0;
    }
    const WlVkDispatch *vk = &b->vk;
    wl_gpu_timer_destroy(&b->timer, vk);
    if (vk->DestroyEvent) {
        for (int s = 0; s < 2; s++) {
            if (b->ev_e1[s]) vk->DestroyEvent(vk->device, b->ev_e1[s], NULL);
            if (b->ev_e2[s]) vk->DestroyEvent(vk->device, b->ev_e2[s], NULL);
        }
    }
    for (int i = 0; i < b->vcache_n; i++) {
        if (b->vcache[i].view) vk->DestroyImageView(vk->device, b->vcache[i].view, NULL);
    }
    bi_destroy_img(vk, &b->color_copy[0]);
    bi_destroy_img(vk, &b->color_copy[1]);
    bi_destroy_img(vk, &b->out_img);
    bi_destroy_img(vk, &b->dummy_img);
    bi_destroy_buf(vk, &b->wb_buf);
    bi_destroy_buf(vk, &b->retire_buf);
    bi_destroy_buf(vk, &b->hist_buf[0]);
    bi_destroy_buf(vk, &b->hist_buf[1]);
    bi_destroy_buf(vk, &b->rec_buf[0]);
    bi_destroy_buf(vk, &b->rec_buf[1]);
    bi_destroy_buf(vk, &b->rpj_buf[0]);
    bi_destroy_buf(vk, &b->rpj_buf[1]);
    bi_destroy_buf(vk, &b->ahb_buf);
    if (b->dpool) vk->DestroyDescriptorPool(vk->device, b->dpool, NULL);
    if (b->pipe_pre) vk->DestroyPipeline(vk->device, b->pipe_pre, NULL);
    if (b->pipe_post_a) vk->DestroyPipeline(vk->device, b->pipe_post_a, NULL);
    if (b->pipe_post_b) vk->DestroyPipeline(vk->device, b->pipe_post_b, NULL);
    if (b->pl_pre) vk->DestroyPipelineLayout(vk->device, b->pl_pre, NULL);
    if (b->pl_post_a) vk->DestroyPipelineLayout(vk->device, b->pl_post_a, NULL);
    if (b->pl_post_b) vk->DestroyPipelineLayout(vk->device, b->pl_post_b, NULL);
    if (b->dsl_pre) vk->DestroyDescriptorSetLayout(vk->device, b->dsl_pre, NULL);
    if (b->dsl_post_a) vk->DestroyDescriptorSetLayout(vk->device, b->dsl_post_a, NULL);
    if (b->dsl_post_b) vk->DestroyDescriptorSetLayout(vk->device, b->dsl_post_b, NULL);
    if (b->sampler_linear) vk->DestroySampler(vk->device, b->sampler_linear, NULL);
    if (b->sampler_nearest) vk->DestroySampler(vk->device, b->sampler_nearest, NULL);
    if (b->qnn) wl_fsr4_qnn_free(b->qnn);
    pthread_cond_destroy(&b->done_cv);
    pthread_cond_destroy(&b->cv);
    pthread_mutex_destroy(&b->mu);
    free(b);
}
