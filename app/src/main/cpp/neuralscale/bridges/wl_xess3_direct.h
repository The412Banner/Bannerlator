// Winlator Ludashi Direct Intel XeSS 3.0 DP4a Execution Helper (Vulkan + DX12)
//
// Dynamically loads Intel's official XeSS 3.0 SDK runtime (wl_xess_official.dll) and
// executes genuine XeSS 3.0 DP4a upscaling on Adreno 840 when the user selects
// "XeSS 3.0 DP4a (GPU)" in Winlator settings or the in-game live sidebar.
//
// On ANY initialization or execution failure (driver mismatch, missing extension, OOM),
// cleanly destroys the XeSS context and returns 0 so the caller falls back seamlessly
// to Winlator's FSR 3.1 GPU upscaler — never crashing or showing a black screen.
#pragma once

#include <windows.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include "wl_seam_client.h"
#include "wl_vkd3d_interop.h"

#pragma pack(push, 8)
typedef struct _wl_xess_ctx_t *wl_xess_ctx_t;

typedef struct { uint32_t x; uint32_t y; } wl_xess_2d_t;
typedef wl_xess_2d_t wl_xess_coord_t;

typedef struct {
    uint32_t aspectMask;
    uint32_t baseMipLevel;
    uint32_t levelCount;
    uint32_t baseArrayLayer;
    uint32_t layerCount;
} wl_xess_vk_subres_t;

typedef struct {
    VkImageView         imageView;
    VkImage             image;
    wl_xess_vk_subres_t subresourceRange;
    uint32_t            format;
    unsigned int        width;
    unsigned int        height;
} wl_xess_vk_img_t;

typedef struct {
    wl_xess_vk_img_t colorTexture;
    wl_xess_vk_img_t velocityTexture;
    wl_xess_vk_img_t depthTexture;
    wl_xess_vk_img_t exposureScaleTexture;
    wl_xess_vk_img_t responsivePixelMaskTexture;
    wl_xess_vk_img_t outputTexture;
    float            jitterOffsetX;
    float            jitterOffsetY;
    float            exposureScale;
    uint32_t         resetHistory;
    uint32_t         inputWidth;
    uint32_t         inputHeight;
    wl_xess_coord_t  inputColorBase;
    wl_xess_coord_t  inputMotionVectorBase;
    wl_xess_coord_t  inputDepthBase;
    wl_xess_coord_t  inputResponsiveMaskBase;
    wl_xess_coord_t  reserved0;
    wl_xess_coord_t  outputColorBase;
} wl_xess_vk_exec_t;

typedef struct {
    wl_xess_2d_t   outputResolution;
    uint32_t       qualitySetting;
    uint32_t       initFlags;
    uint32_t       creationNodeMask;
    uint32_t       visibleNodeMask;
    VkDeviceMemory tempBufferHeap;
    uint64_t       bufferHeapOffset;
    VkDeviceMemory tempTextureHeap;
    uint64_t       textureHeapOffset;
    uint64_t       pipelineCache;
} wl_xess_vk_init_t;

typedef struct {
    void           *pColorTexture;
    void           *pVelocityTexture;
    void           *pDepthTexture;
    void           *pExposureScaleTexture;
    void           *pResponsivePixelMaskTexture;
    void           *pOutputTexture;
    float           jitterOffsetX;
    float           jitterOffsetY;
    float           exposureScale;
    uint32_t        resetHistory;
    uint32_t        inputWidth;
    uint32_t        inputHeight;
    wl_xess_coord_t inputColorBase;
    wl_xess_coord_t inputMotionVectorBase;
    wl_xess_coord_t inputDepthBase;
    wl_xess_coord_t inputResponsiveMaskBase;
    wl_xess_coord_t reserved0;
    wl_xess_coord_t outputColorBase;
    void           *pDescriptorHeap;
    uint32_t        descriptorHeapOffset;
} wl_xess_d3d12_exec_t;

typedef struct {
    wl_xess_2d_t outputResolution;
    uint32_t     qualitySetting;
    uint32_t     initFlags;
    uint32_t     creationNodeMask;
    uint32_t     visibleNodeMask;
    void        *pTempBufferHeap;
    uint64_t     bufferHeapOffset;
    void        *pTempTextureHeap;
    uint64_t     textureHeapOffset;
    void        *pPipelineLibrary;
} wl_xess_d3d12_init_t;
#pragma pack(pop)

_Static_assert(sizeof(wl_xess_vk_img_t) == 48, "wl_xess_vk_img_t ABI mismatch");
_Static_assert(sizeof(wl_xess_vk_init_t) == 64, "wl_xess_vk_init_t ABI mismatch");
_Static_assert(sizeof(wl_xess_d3d12_init_t) == 64, "wl_xess_d3d12_init_t ABI mismatch");

typedef int32_t (__cdecl *PFN_xessVKCreateContext)(VkInstance, VkPhysicalDevice, VkDevice, wl_xess_ctx_t *);
typedef int32_t (__cdecl *PFN_xessVKInit)(wl_xess_ctx_t, const wl_xess_vk_init_t *);
typedef int32_t (__cdecl *PFN_xessVKExecute)(wl_xess_ctx_t, VkCommandBuffer, const wl_xess_vk_exec_t *);
typedef int32_t (__cdecl *PFN_xessD3D12CreateContext)(void *, wl_xess_ctx_t *);
typedef int32_t (__cdecl *PFN_xessD3D12Init)(wl_xess_ctx_t, const wl_xess_d3d12_init_t *);
typedef int32_t (__cdecl *PFN_xessD3D12Execute)(wl_xess_ctx_t, void *, const wl_xess_d3d12_exec_t *);
typedef int32_t (__cdecl *PFN_xessSetVelocityScale)(wl_xess_ctx_t, float, float);
typedef int32_t (__cdecl *PFN_xessSetJitterScale)(wl_xess_ctx_t, float, float);
typedef int32_t (__cdecl *PFN_xessDestroyContext)(wl_xess_ctx_t);

typedef struct WlXess3Api {
    int loaded;
    int available;
    DWORD load_err;
    HMODULE mod;
    PFN_xessVKCreateContext    VKCreateContext;
    PFN_xessVKInit             VKInit;
    PFN_xessVKExecute          VKExecute;
    PFN_xessD3D12CreateContext D3D12CreateContext;
    PFN_xessD3D12Init          D3D12Init;
    PFN_xessD3D12Execute       D3D12Execute;
    PFN_xessSetVelocityScale   SetVelocityScale;
    PFN_xessSetJitterScale     SetJitterScale;
    PFN_xessDestroyContext     DestroyContext;
} WlXess3Api;

static WlXess3Api g_wl_xess3_api;

static int wl_xess3_load_api(void) {
    if (g_wl_xess3_api.loaded) return g_wl_xess3_api.available;
    g_wl_xess3_api.loaded = 1;
    SetLastError(0);
    HMODULE m = LoadLibraryA("wl_xess_official.dll");
    if (!m) m = LoadLibraryA("C:\\windows\\system32\\wl_xess_official.dll");
    if (!m) {
        g_wl_xess3_api.load_err = GetLastError();
        return 0;
    }
    g_wl_xess3_api.mod                = m;
    g_wl_xess3_api.VKCreateContext    = (PFN_xessVKCreateContext)(void *)GetProcAddress(m, "xessVKCreateContext");
    g_wl_xess3_api.VKInit             = (PFN_xessVKInit)(void *)GetProcAddress(m, "xessVKInit");
    g_wl_xess3_api.VKExecute          = (PFN_xessVKExecute)(void *)GetProcAddress(m, "xessVKExecute");
    g_wl_xess3_api.D3D12CreateContext = (PFN_xessD3D12CreateContext)(void *)GetProcAddress(m, "xessD3D12CreateContext");
    g_wl_xess3_api.D3D12Init          = (PFN_xessD3D12Init)(void *)GetProcAddress(m, "xessD3D12Init");
    g_wl_xess3_api.D3D12Execute       = (PFN_xessD3D12Execute)(void *)GetProcAddress(m, "xessD3D12Execute");
    g_wl_xess3_api.SetVelocityScale   = (PFN_xessSetVelocityScale)(void *)GetProcAddress(m, "xessSetVelocityScale");
    g_wl_xess3_api.SetJitterScale     = (PFN_xessSetJitterScale)(void *)GetProcAddress(m, "xessSetJitterScale");
    g_wl_xess3_api.DestroyContext     = (PFN_xessDestroyContext)(void *)GetProcAddress(m, "xessDestroyContext");
    if ((g_wl_xess3_api.VKCreateContext && g_wl_xess3_api.VKInit && g_wl_xess3_api.VKExecute) ||
        (g_wl_xess3_api.D3D12CreateContext && g_wl_xess3_api.D3D12Init && g_wl_xess3_api.D3D12Execute)) {
        g_wl_xess3_api.available = 1;
    }
    return g_wl_xess3_api.available;
}

typedef struct WlXess3State {
    wl_xess_ctx_t ctx;
    int is_vk;
    int initialized;
    int failed;
    uint32_t fail_stage; /* 1=load_dll, 2=proc, 3=create_ctx, 4=init, 5=exec, 6=missing_handles */
    int32_t  fail_rc;
    uint32_t out_w, out_h;
    uint32_t quality;
    uint32_t init_flags;
    float last_mv_sx, last_mv_sy;
} WlXess3State;

static void wl_xess3_destroy(WlXess3State *st) {
    if (!st) return;
    if (st->ctx && g_wl_xess3_api.DestroyContext) {
        g_wl_xess3_api.DestroyContext(st->ctx);
    }
    memset(st, 0, sizeof *st);
}

static void wl_xess3_mark_fail(WlXess3State *st, uint32_t stage, int32_t rc) {
    if (!st) return;
    st->failed = 1;
    st->fail_stage = stage;
    st->fail_rc = rc;
}

static void wl_xess3_tag_fallback(const WlXess3State *st, WlFsr4FrameDesc *f) {
    if (!f) return;
    f->flags |= WLFSR4_FLAG_XESS_FALLBACK;
    f->pad[0] = st ? st->fail_stage : 6u;
    f->pad[1] = st ? (uint32_t)st->fail_rc : 0u;
}

static void wl_xess3_on_inactive(WlXess3State *st) {
    if (!st) return;
    // Allow clean retry when user toggles away from XeSS 3 and back
    st->failed = 0;
}

static uint32_t wl_xess3_map_quality(uint32_t wl_q) {
    switch (wl_q) {
        case WLFSR4_QUALITY_ULTRA_PERF: return 100u; /* XESS_QUALITY_SETTING_ULTRA_PERFORMANCE */
        case WLFSR4_QUALITY_PERF:       return 101u; /* XESS_QUALITY_SETTING_PERFORMANCE */
        case WLFSR4_QUALITY_BALANCED:   return 102u; /* XESS_QUALITY_SETTING_BALANCED */
        case WLFSR4_QUALITY_QUALITY:    return 103u; /* XESS_QUALITY_SETTING_QUALITY */
        case WLFSR4_QUALITY_ULTRA_QUAL: return 104u; /* XESS_QUALITY_SETTING_ULTRA_QUALITY */
        case WLFSR4_QUALITY_NATIVE_AA:  return 106u; /* XESS_QUALITY_SETTING_AA */
        default:                        return 103u;
    }
}

static uint32_t wl_xess3_map_init_flags(uint32_t wl_flags) {
    uint32_t xf = 0u;
    if (wl_flags & WLFSR4_FLAG_DISPLAY_RES_MV) xf |= (1u << 0); /* HIGH_RES_MV */
    if (wl_flags & WLFSR4_FLAG_DEPTH_INVERTED) xf |= (1u << 1); /* INVERTED_DEPTH */
    if (!(wl_flags & WLFSR4_FLAG_HDR))         xf |= (1u << 6); /* LDR_INPUT_COLOR */
    if (wl_flags & WLFSR4_FLAG_MV_JITTERED)    xf |= (1u << 7); /* JITTERED_MV */
    if (wl_flags & WLFSR4_FLAG_AUTO_EXPOSURE)  xf |= (1u << 8); /* ENABLE_AUTOEXPOSURE */
    return xf;
}

static void wl_xess3_vk_barrier(WlSeamClient *seam, VkCommandBuffer cb,
                                VkImage img, uint32_t aspect,
                                uint32_t old_lay, uint32_t new_lay) {
    if (!seam || !seam->CmdPipelineBarrier || !img || old_lay == new_lay) return;
    WlVkImageMemoryBarrier b;
    memset(&b, 0, sizeof b);
    b.sType = 45u; /* VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER */
    b.srcAccessMask = 0x00018000u; /* MEMORY_READ | MEMORY_WRITE */
    b.dstAccessMask = 0x00018000u;
    b.oldLayout = old_lay;
    b.newLayout = new_lay;
    b.srcQueueFamilyIndex = 0xFFFFFFFFu;
    b.dstQueueFamilyIndex = 0xFFFFFFFFu;
    b.image = img;
    b.subresourceRange.aspectMask = aspect ? aspect : 1u;
    b.subresourceRange.levelCount = 1u;
    b.subresourceRange.layerCount = 1u;
    seam->CmdPipelineBarrier(cb, 0x00010000u, 0x00010000u, 0, 0, NULL, 0, NULL, 1, &b);
}

static int wl_xess3_eval_vk(WlXess3State *st, WlSeamClient *seam,
                            VkCommandBuffer cb, const WlFsr4FrameDesc *f,
                            const wl_xess_vk_img_t *col,
                            const wl_xess_vk_img_t *dep,
                            const wl_xess_vk_img_t *mv,
                            const wl_xess_vk_img_t *out) {
    if (!st || st->failed || !seam || !seam->ready || !cb || !f || !col || !mv || !out) {
        if (st && !st->failed) wl_xess3_mark_fail(st, 6u, 1);
        return 0;
    }
    if (!col->image || !col->imageView || !mv->image || !mv->imageView || !out->image || !out->imageView) {
        wl_xess3_mark_fail(st, 6u, 2);
        return 0;
    }
    if (!wl_xess3_load_api()) {
        wl_xess3_mark_fail(st, 1u, (int32_t)g_wl_xess3_api.load_err);
        return 0;
    }
    if (!g_wl_xess3_api.VKCreateContext || !g_wl_xess3_api.VKInit || !g_wl_xess3_api.VKExecute) {
        wl_xess3_mark_fail(st, 2u, 1);
        return 0;
    }

    uint32_t quality = wl_xess3_map_quality(f->quality_mode);
    uint32_t init_flags = wl_xess3_map_init_flags(f->flags);
    if (!dep || !dep->image || !dep->imageView) init_flags |= (1u << 0); /* HIGH_RES_MV if no depth */

    if (!st->ctx) {
        if (!seam->inst || !seam->phys || !seam->dev) {
            wl_xess3_mark_fail(st, 6u, 3);
            return 0;
        }
        int32_t rc = g_wl_xess3_api.VKCreateContext(seam->inst, seam->phys, seam->dev, &st->ctx);
        if (rc < 0 || !st->ctx) {
            wl_xess3_mark_fail(st, 3u, rc);
            return 0;
        }
        st->is_vk = 1;
    }

    if (!st->initialized || st->out_w != f->output_w || st->out_h != f->output_h ||
        st->quality != quality || st->init_flags != init_flags) {
        wl_xess_vk_init_t ip;
        memset(&ip, 0, sizeof ip);
        ip.outputResolution.x = f->output_w;
        ip.outputResolution.y = f->output_h;
        ip.qualitySetting     = quality;
        ip.initFlags          = init_flags;
        ip.creationNodeMask   = 1u;
        ip.visibleNodeMask    = 1u;
        int32_t rc = g_wl_xess3_api.VKInit(st->ctx, &ip);
        if (rc < 0) {
            wl_xess3_destroy(st);
            wl_xess3_mark_fail(st, 4u, rc);
            return 0;
        }
        st->initialized = 1;
        st->out_w       = f->output_w;
        st->out_h       = f->output_h;
        st->quality     = quality;
        st->init_flags  = init_flags;
        st->last_mv_sx  = 1e9f;
        st->last_mv_sy  = 1e9f;
    }

    if (g_wl_xess3_api.SetVelocityScale && (st->last_mv_sx != f->mv_scale_x || st->last_mv_sy != f->mv_scale_y)) {
        g_wl_xess3_api.SetVelocityScale(st->ctx, f->mv_scale_x, f->mv_scale_y);
        st->last_mv_sx = f->mv_scale_x;
        st->last_mv_sy = f->mv_scale_y;
    }

    // Ensure XeSS VK layout contract: inputs = SHADER_READ_ONLY_OPTIMAL (5), output = GENERAL (1)
    uint32_t col_lay = f->color.vk_layout  ? f->color.vk_layout  : 5u;
    uint32_t dep_lay = f->depth.vk_layout  ? f->depth.vk_layout  : 5u;
    uint32_t mv_lay  = f->motion.vk_layout ? f->motion.vk_layout : 5u;
    uint32_t out_lay = f->output.vk_layout ? f->output.vk_layout : 1u;

    wl_xess3_vk_barrier(seam, cb, col->image, 1u, col_lay, 5u);
    if (dep && dep->image) wl_xess3_vk_barrier(seam, cb, dep->image, dep->subresourceRange.aspectMask ? dep->subresourceRange.aspectMask : 2u, dep_lay, 5u);
    wl_xess3_vk_barrier(seam, cb, mv->image, 1u, mv_lay, 5u);
    wl_xess3_vk_barrier(seam, cb, out->image, 1u, out_lay, 1u);

    wl_xess_vk_exec_t ep;
    memset(&ep, 0, sizeof ep);
    ep.colorTexture    = *col;
    ep.velocityTexture = *mv;
    if (dep && dep->image && dep->imageView) ep.depthTexture = *dep;
    ep.outputTexture   = *out;
    ep.jitterOffsetX   = f->jitter_x;
    ep.jitterOffsetY   = f->jitter_y;
    ep.exposureScale   = (f->pre_exposure > 0.0f) ? f->pre_exposure : 1.0f;
    ep.resetHistory    = (f->flags & WLFSR4_FLAG_RESET) ? 1u : 0u;
    ep.inputWidth      = f->render_w;
    ep.inputHeight     = f->render_h;

    LARGE_INTEGER t0, t1, freq;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    wl_seam_telemetry_begin(seam, cb);
    int32_t rc = g_wl_xess3_api.VKExecute(st->ctx, cb, &ep);

    // Restore caller layouts
    wl_xess3_vk_barrier(seam, cb, col->image, 1u, 5u, col_lay);
    if (dep && dep->image) wl_xess3_vk_barrier(seam, cb, dep->image, dep->subresourceRange.aspectMask ? dep->subresourceRange.aspectMask : 2u, 5u, dep_lay);
    wl_xess3_vk_barrier(seam, cb, mv->image, 1u, 5u, mv_lay);
    wl_xess3_vk_barrier(seam, cb, out->image, 1u, 1u, out_lay);

    QueryPerformanceCounter(&t1);
    uint32_t cpu_us = (freq.QuadPart > 0) ? (uint32_t)(((t1.QuadPart - t0.QuadPart) * 1000000ULL) / (uint64_t)freq.QuadPart) : 0u;

    if (rc < 0) {
        wl_xess3_destroy(st);
        wl_xess3_mark_fail(st, 5u, rc);
        return 0;
    }

    wl_seam_telemetry_end(seam, cb, f, cpu_us);
    return 1;
}

static int wl_xess3_eval_d3d12(WlXess3State *st, WlSeamClient *seam,
                               WlID3D12DXVKInteropDevice1 *interop,
                               void *d3d12_dev, void *d3d12_cmdlist,
                               const WlFsr4FrameDesc *f,
                               void *res_col, void *res_dep,
                               void *res_mv, void *res_out) {
    if (!st || st->failed || !d3d12_dev || !d3d12_cmdlist || !f || !res_col || !res_mv || !res_out) {
        if (st && !st->failed) wl_xess3_mark_fail(st, 6u, 4);
        return 0;
    }
    if (!wl_xess3_load_api()) {
        wl_xess3_mark_fail(st, 1u, (int32_t)g_wl_xess3_api.load_err);
        return 0;
    }
    if (!g_wl_xess3_api.D3D12CreateContext || !g_wl_xess3_api.D3D12Init || !g_wl_xess3_api.D3D12Execute) {
        wl_xess3_mark_fail(st, 2u, 2);
        return 0;
    }

    uint32_t quality = wl_xess3_map_quality(f->quality_mode);
    uint32_t init_flags = wl_xess3_map_init_flags(f->flags);
    if (!res_dep) init_flags |= (1u << 0); /* HIGH_RES_MV if no depth */

    if (!st->ctx) {
        int32_t rc = g_wl_xess3_api.D3D12CreateContext(d3d12_dev, &st->ctx);
        if (rc < 0 || !st->ctx) {
            wl_xess3_mark_fail(st, 3u, rc);
            return 0;
        }
        st->is_vk = 0;
    }

    if (!st->initialized || st->out_w != f->output_w || st->out_h != f->output_h ||
        st->quality != quality || st->init_flags != init_flags) {
        wl_xess_d3d12_init_t ip;
        memset(&ip, 0, sizeof ip);
        ip.outputResolution.x = f->output_w;
        ip.outputResolution.y = f->output_h;
        ip.qualitySetting     = quality;
        ip.initFlags          = init_flags;
        ip.creationNodeMask   = 1u;
        ip.visibleNodeMask    = 1u;
        int32_t rc = g_wl_xess3_api.D3D12Init(st->ctx, &ip);
        if (rc < 0) {
            wl_xess3_destroy(st);
            wl_xess3_mark_fail(st, 4u, rc);
            return 0;
        }
        st->initialized = 1;
        st->out_w       = f->output_w;
        st->out_h       = f->output_h;
        st->quality     = quality;
        st->init_flags  = init_flags;
        st->last_mv_sx  = 1e9f;
        st->last_mv_sy  = 1e9f;
    }

    if (g_wl_xess3_api.SetVelocityScale && (st->last_mv_sx != f->mv_scale_x || st->last_mv_sy != f->mv_scale_y)) {
        g_wl_xess3_api.SetVelocityScale(st->ctx, f->mv_scale_x, f->mv_scale_y);
        st->last_mv_sx = f->mv_scale_x;
        st->last_mv_sy = f->mv_scale_y;
    }

    wl_xess_d3d12_exec_t ep;
    memset(&ep, 0, sizeof ep);
    ep.pColorTexture    = res_col;
    ep.pVelocityTexture = res_mv;
    ep.pDepthTexture    = res_dep;
    ep.pOutputTexture   = res_out;
    ep.jitterOffsetX    = f->jitter_x;
    ep.jitterOffsetY    = f->jitter_y;
    ep.exposureScale    = (f->pre_exposure > 0.0f) ? f->pre_exposure : 1.0f;
    ep.resetHistory     = (f->flags & WLFSR4_FLAG_RESET) ? 1u : 0u;
    ep.inputWidth       = f->render_w;
    ep.inputHeight      = f->render_h;

    // Bracket with Vulkan timestamp telemetry if interop is available
    if (seam && seam->ready && interop) {
        void *vk_cb = NULL;
        if (interop->lpVtbl->BeginVkCommandBufferInterop(interop, d3d12_cmdlist, &vk_cb) == S_OK && vk_cb) {
            wl_seam_telemetry_begin(seam, (VkCommandBuffer)vk_cb);
            interop->lpVtbl->EndVkCommandBufferInterop(interop, d3d12_cmdlist);
        }
    }

    LARGE_INTEGER t0, t1, freq;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    int32_t rc = g_wl_xess3_api.D3D12Execute(st->ctx, d3d12_cmdlist, &ep);

    QueryPerformanceCounter(&t1);
    uint32_t cpu_us = (freq.QuadPart > 0) ? (uint32_t)(((t1.QuadPart - t0.QuadPart) * 1000000ULL) / (uint64_t)freq.QuadPart) : 0u;

    if (rc < 0) {
        wl_xess3_destroy(st);
        wl_xess3_mark_fail(st, 5u, rc);
        return 0;
    }

    if (seam && seam->ready && interop) {
        void *vk_cb = NULL;
        if (interop->lpVtbl->BeginVkCommandBufferInterop(interop, d3d12_cmdlist, &vk_cb) == S_OK && vk_cb) {
            wl_seam_telemetry_end(seam, (VkCommandBuffer)vk_cb, f, cpu_us);
            interop->lpVtbl->EndVkCommandBufferInterop(interop, d3d12_cmdlist);
        }
    }
    return 1;
}
