// Shared in-process zero-copy Wine <-> Android Vulkan Layer mailbox/doorbell protocol
// for Winlator Ludashi FSR 4.1.1 on Qualcomm Hexagon HTP v81 NPU.
//
// Used identically by:
//   - Android ARM64 Vulkan Layer: libVkLayer_winlator_fsr4_npu.so
//   - Windows x86_64 Bridge DLLs: amd_fidelityfx_vk.dll, amd_fidelityfx_dx12.dll, nvngx.dll
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Exact buffer creation signatures recognized by libVkLayer_winlator_fsr4_npu.so
// via vkCreateBuffer / vkBindBufferMemory / vkMapMemory / vkCmdUpdateBuffer.
#define WLFSR4_MAILBOX_BYTES        0x2000u   /* 8192 bytes: header + 4 ring slots */
#define WLFSR4_MARKER_BYTES         0x02D0u   /* 720 bytes: doorbell target buffer */
#define WLFSR4_MAILBOX_MAGIC        0x345253464E4C5755ULL /* "UWLNFSR4" */
#define WLFSR4_DOORBELL_MAGIC       0x444246535234574CULL /* "LWR4SFBD" */
#define WLFSR4_HELLO_MAGIC          0x48454C4F46535234ULL /* "4RSFOLEH" */
#define WLFSR4_TELEMETRY_MAGIC      0x54454C4D46535234ULL /* "4RSFMLET" (XeSS 3.0 direct telemetry ping) */
#define WLFSR4_PROTO_VERSION        3u
#define WLFSR4_SLOTS                4u

// Multi-backend IDs shared across Android Vulkan layer, Windows bridge DLLs, and Java/Kotlin UI
enum {
    WL_FSR_BACKEND_FSR3_GPU        = 0, /* FSR 3.1 (GPU) */
    WL_FSR_BACKEND_XESS3_GPU       = 1, /* XeSS 3.0 DP4a (GPU, official libxess.dll) */
    WL_FSR_BACKEND_FSR4_0_NPU      = 2, /* FSR 4.0.2 INT8 (Hexagon HTP NPU) */
    WL_FSR_BACKEND_FSR4_1_LITE_NPU = 3, /* FSR 4.1.2 Lite INT8 (Hexagon HTP NPU) */
    WL_FSR_BACKEND_FSR4_1_FULL_NPU = 4, /* FSR 4.1.1 Full INT8 (Hexagon HTP NPU) */
    WL_FSR_BACKEND_FSR4_1_LITE_GPU = 5, /* FSR 4.1.2 Lite INT8 (Adreno Vulkan DP4a GPU) */
    WL_FSR_BACKEND_FSR4_1_FULL_GPU = 6, /* FSR 4.1.1 Full INT8 (Adreno Vulkan DP4a GPU) */
    WL_FSR_BACKEND_SGSR2_GPU       = 7, /* Qualcomm Snapdragon GSR 2 (3-pass Adreno FP16 GPU) */
    WL_FSR_BACKEND_AUTO            = 8, /* Smart Automatic (30s FPS/power/cap-aware + fault blacklist) */
};

// Packed live control bits written by the Vulkan layer into mailbox->live_ctrl
#define WLFSR4_CTRL_BACKEND_MASK    0xFFULL
#define WLFSR4_CTRL_ENABLED_BIT     (1ULL << 8)
#define WLFSR4_CTRL_SYNC_BIT        (1ULL << 9)
#define WLFSR4_CTRL_SHARP_SHIFT     16u
#define WLFSR4_CTRL_SHARP_MASK      0xFFFFULL /* sharpness * 1000 */

// Ack flags written by the Vulkan layer into mailbox->ack
#define WLFSR4_ACK_WORK_BIT         0x8000000000000000ULL /* real GPU/NPU work recorded */
#define WLFSR4_ACK_NPU_ACTIVE_BIT   0x4000000000000000ULL /* Hexagon HTP NPU path active */
#define WLFSR4_ACK_SEQ_MASK         0x0000FFFFFFFFFFFFULL

// Frame flags
#define WLFSR4_FLAG_RESET           (1u << 0)
#define WLFSR4_FLAG_HDR             (1u << 1)
#define WLFSR4_FLAG_SRGB_OUT        (1u << 2)
#define WLFSR4_FLAG_DEPTH_INVERTED  (1u << 3)
#define WLFSR4_FLAG_DISPLAY_RES_MV  (1u << 4)
#define WLFSR4_FLAG_SHARPEN         (1u << 5)
#define WLFSR4_FLAG_MV_JITTERED     (1u << 6)
#define WLFSR4_FLAG_AUTO_EXPOSURE   (1u << 7)
#define WLFSR4_FLAG_XESS_FALLBACK   (1u << 8) /* Bridge fell back from XeSS 3.0 -> request FSR 3.1 GPU */

// Source API tag (for logging & heuristics)
enum {
    WLFSR4_API_UNKNOWN    = 0,
    WLFSR4_API_FFX_VK     = 1,
    WLFSR4_API_FFX_DX12   = 2,
    WLFSR4_API_NGX_VK     = 3,
    WLFSR4_API_NGX_DX12   = 4,
    WLFSR4_API_XESS_VK    = 5,
    WLFSR4_API_XESS_DX12  = 6,
    WLFSR4_API_FSR3_VK    = 7,
    WLFSR4_API_FSR3_DX12  = 8,
    WLFSR4_API_FSR2_VK    = 9,
    WLFSR4_API_FSR2_DX12  = 10,
    WLFSR4_API_NGX_DX11   = 11,
};

// Preset hint
enum {
    WLFSR4_PRESET_AUTO       = 0,
    WLFSR4_PRESET_PERF       = 1,
    WLFSR4_PRESET_ULTRAPERF  = 2,
};

// In-game quality mode reported by DLSS / FidelityFX bridge -> Vulkan layer -> Left Sidebar
enum {
    WLFSR4_QUALITY_AUTO       = 0,
    WLFSR4_QUALITY_NATIVE_AA  = 1, /* DLAA / Native AA (1.0x) */
    WLFSR4_QUALITY_QUALITY    = 2, /* Quality (1.5x) */
    WLFSR4_QUALITY_BALANCED   = 3, /* Balanced (1.7x) */
    WLFSR4_QUALITY_PERF       = 4, /* Performance (2.0x) */
    WLFSR4_QUALITY_ULTRA_PERF = 5, /* Ultra Performance (3.0x) */
    WLFSR4_QUALITY_ULTRA_QUAL = 6, /* Ultra Quality (1.3x) */
};

typedef struct WlFsr4ImageRef {
    uint64_t vk_image;      /* non-dispatchable VkImage handle (guest == host under winevulkan) */
    uint64_t vk_view;       /* optional VkImageView handle (0 = layer creates its own view) */
    uint32_t vk_format;     /* VkFormat */
    uint32_t vk_layout;     /* VkImageLayout at dispatch entry & expected at exit */
    uint32_t width;
    uint32_t height;
    uint32_t aspect;        /* VkImageAspectFlags (0 = auto color/depth) */
    uint16_t subrect_x;     /* optional subrect origin X (pixels, e.g. RDR2 DLSS subrect) */
    uint16_t subrect_y;     /* optional subrect origin Y (pixels) */
} WlFsr4ImageRef;           /* 40 bytes */

typedef struct WlFsr4FrameDesc {
    uint64_t seq;
    uint64_t reserved_handle;
    WlFsr4ImageRef color;
    WlFsr4ImageRef depth;
    WlFsr4ImageRef motion;
    WlFsr4ImageRef output;
    uint32_t render_w;
    uint32_t render_h;
    uint32_t output_w;
    uint32_t output_h;
    float jitter_x;
    float jitter_y;
    float mv_scale_x;
    float mv_scale_y;
    float pre_exposure;
    float sharpness;
    float frame_time_ms;
    float camera_near;
    float camera_far;
    float camera_fov_y;
    uint32_t flags;
    uint32_t api_source;
    uint32_t preset_hint;
    uint32_t quality_mode;  /* WLFSR4_QUALITY_* */
    uint32_t pad[2];
    WlFsr4ImageRef reactive; /* optional reactive / DLSS BiasCurrentColorMask */
    WlFsr4ImageRef exposure; /* optional 1x1 ExposureTexture */
} WlFsr4FrameDesc;          /* 336 bytes */

typedef struct WlFsr4Mailbox {
    volatile uint64_t magic;
    volatile uint64_t version;
    volatile uint64_t ack;            /* layer writes seq | flags synchronously inside vkCmdUpdateBuffer */
    volatile uint64_t ack_count;
    volatile uint64_t layer_caps;     /* bit 0: layer alive, bit 1: HTP NPU ready, bit 2: 1080p shaders ready */
    volatile uint64_t npu_dispatches;
    volatile uint32_t last_htp_us;    /* last Hexagon HTP execution time in microseconds */
    volatile uint32_t last_status;    /* 0=ok, 1=fallback-blit, 2=error */
    volatile uint64_t live_ctrl;      /* WLFSR4_CTRL_* packed live control synced from Android UI */
    volatile uint32_t last_gpu_us;    /* last GPU upscaler execution time in microseconds */
    volatile uint32_t tele_gpu_us;    /* bridge-reported XeSS 3.0 GPU/CPU time (us) on TELEMETRY ping */
    uint64_t reserved[6];
    WlFsr4FrameDesc slots[WLFSR4_SLOTS];
} WlFsr4Mailbox;

typedef struct WlFsr4DoorbellPayload {
    uint64_t magic;
    uint64_t seq;
} WlFsr4DoorbellPayload;

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(WlFsr4ImageRef) == 40, "WlFsr4ImageRef size");
_Static_assert(sizeof(WlFsr4FrameDesc) == 336, "WlFsr4FrameDesc size");
_Static_assert(sizeof(WlFsr4Mailbox) <= WLFSR4_MAILBOX_BYTES, "WlFsr4Mailbox fits in 8KB");
_Static_assert(sizeof(WlFsr4DoorbellPayload) == 16, "WlFsr4DoorbellPayload size");
#endif

#ifdef __cplusplus
}
#endif
