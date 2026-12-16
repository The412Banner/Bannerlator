// Part of metal_runtime.cpp: MetalFX temporal / spatial scaler.
// Included there, inside namespace machlator::gfx::metal and its anonymous namespace, at the place the code
// used to stand: it is not a translation unit of its own and relies on everything defined above the include.

// --- MetalFX (MTLFXTemporalScaler / MTLFXSpatialScaler) -----------------------------------------------------------
// The game renders the world at a reduced resolution and upscales it with MetalFX ("ApplyMetalFXUpscaling"): the
// scaler's output texture is the only writer of the full-resolution scene color that motion blur, exposure, bloom
// and tonemapping read. The temporal scaler runs as AMD FSR 3.1 (namespace mtlfx::fsr3, the default) or as Snapdragon
// Game Super Resolution 2 (namespace mtlfx::sgsr2), the player's choice (set_mtlfx_upscaler). The spatial scaler, and a
// temporal one that neither can run for, go through a two-pass Vulkan compute pipeline of the port:
//   Pass 1 (shaders/mtlfx_upscale.comp): dynamic-resolution-clamped Blackman-Harris jittered reconstruction,
//          3x3 closest-depth velocity dilation (depthTexture + motionTexture), 5-tap Jimenez Catmull-Rom history,
//          Karis-tonemapped YCoCg variance ray-clipping, and reactiveMaskTexture modulation -> clean RGBA16F history.
//   Pass 2 (shaders/mtlfx_rcas.comp): HDR-safe AMD RCAS contrast-adaptive sharpening with denoise -> outputTexture.
namespace mtlfx::fsr3 {
struct State;
}

struct MlrMTLFXScalerDescriptor : objc::ObjcObject {
    uint64_t color_fmt = 0, depth_fmt = 0, motion_fmt = 0, output_fmt = 0, reactive_fmt = 0;
    uint64_t in_w = 0, in_h = 0, out_w = 0, out_h = 0;
    bool auto_exposure = false, content_props = false, reactive_enabled = false, sync_init = false;
    float min_scale = 1.0f, max_scale = 1.0f;
    uint64_t color_processing_mode = 0;
};

struct MlrMTLFXScaler : objc::ObjcObject {
    MlrMTLFXScalerDescriptor desc{};
    bool temporal = true;
    MlrMTLTexture* color = nullptr;
    MlrMTLTexture* depth = nullptr;
    MlrMTLTexture* motion = nullptr;
    MlrMTLTexture* output = nullptr;
    MlrMTLTexture* exposure = nullptr;
    MlrMTLTexture* reactive = nullptr;
    void* fence = nullptr;
    float pre_exposure = 1.0f;
    float jitter_x = 0.0f, jitter_y = 0.0f;
    float mv_scale_x = 1.0f, mv_scale_y = 1.0f;
    bool reset = false;
    bool depth_reversed = false;
    uint64_t content_w = 0, content_h = 0;
    // Ping-pong history (RGBA16F, output size): hist[hist_cur] holds the last clean (unsharpened) result.
    vk::VkAllocatedImage hist[2]{};
    VkImageView hist_view[2]{VK_NULL_HANDLE, VK_NULL_HANDLE};
    uint32_t hist_w = 0, hist_h = 0;
    uint32_t hist_cur = 0;
    bool hist_valid = false;
    uint64_t encodes = 0;
    // The choice at the last encode (mtlfx::kImplSgsr2 / kImplFsr3 / kImplFsr4; 0 = none yet): a change restarts the
    // history (FSR 3.1 <-> FSR 4 keeps FSR 3.1's).
    uint32_t impl = 0;
    // SGSR 2 (mtlfx::sgsr2), made on its first encode: history (RGBA16F, output size, ping-pong), pass 1 images
    // (input size + 1: motion / depth clip / colour max RGBA16F, packed YCoCg R32_UINT) and, when the output is no
    // storage texture, an RGBA16F result that is copied into it.
    vk::VkAllocatedImage sg_hist[2]{};
    VkImageView sg_hist_view[2]{VK_NULL_HANDLE, VK_NULL_HANDLE};
    vk::VkAllocatedImage sg_mdc{}, sg_luma{}, sg_out{};
    VkImageView sg_mdc_view = VK_NULL_HANDLE, sg_luma_view = VK_NULL_HANDLE, sg_out_view = VK_NULL_HANDLE;
    uint32_t sg_hist_w = 0, sg_hist_h = 0, sg_in_w = 0, sg_in_h = 0, sg_out_w = 0, sg_out_h = 0;
    uint32_t sg_hist_cur = 0;
    bool sg_hist_valid = false;
    // FSR 3.1 (mtlfx::fsr3): its images and the values it carries from frame to frame, made on its first encode.
    mtlfx::fsr3::State* fsr3 = nullptr;
};

objc::ObjcClass* g_cls_fx_temporal_desc = nullptr;
objc::ObjcClass* g_cls_fx_spatial_desc = nullptr;
objc::ObjcClass* g_cls_fx_temporal = nullptr;
objc::ObjcClass* g_cls_fx_spatial = nullptr;

namespace mtlfx {

constexpr uint32_t kUpscaleSpv[] = {
#include "shaders/mtlfx_upscale.spv.inc"
};

constexpr uint32_t kRcasSpv[] = {
#include "shaders/mtlfx_rcas.spv.inc"
};

struct UpscalePush {
    float content[2], color[2], motion[2], depth[2], reactive[2], out[2], jitter[2], mscale[2];
    float history_weight, use_motion, depth_mode, use_reactive;
};
static_assert(sizeof(UpscalePush) == 80, "push constant block must match mtlfx_upscale.comp");

struct RcasPush {
    int32_t out[2];
    float sharp;
    float pad;
};
static_assert(sizeof(RcasPush) == 16, "push constant block must match mtlfx_rcas.comp");

constexpr uint32_t kSetRing = 64;     // descriptor sets reused round-robin with UPDATE_AFTER_BIND
constexpr float kHistoryWeight = 0.90f;
constexpr float kRcasSharp = 0.80f;   // exp2(-0.32 stops): crisp detail recovery without HDR edge ringing

// Implementation of the temporal scaler (set_mtlfx_upscaler). kImplBasic is no choice: the port's two passes, which the
// spatial scaler always uses and a temporal one only when neither FSR 3.1 nor SGSR 2 can run for it.
constexpr uint32_t kImplBasic = 0;
constexpr uint32_t kImplSgsr2 = 1;
constexpr uint32_t kImplFsr3 = 2;
// FSR 3.1 followed by the port's INT8 network (runtime/graphics/nn, nn_vk.hpp); FSR 3.1 alone when the network cannot run.
constexpr uint32_t kImplFsr4 = 3;
constexpr const char* kImplNames[4] = {"basic passes (TAAU + RCAS)", "SGSR 2", "FSR 3.1", "FSR 4 (FSR 3.1 + network)"};
constexpr bool is_fsr3_based(uint32_t impl) { return impl == kImplFsr3 || impl == kImplFsr4; }
std::atomic<uint32_t> g_impl{kImplFsr3};
// What the last temporal encode did, for the in-game panel (get_mtlfx_upscale_state).
std::atomic<int64_t> g_last_temporal_ns{0};
std::atomic<uint32_t> g_last_impl{kImplBasic};
std::atomic<uint64_t> g_last_sizes{0};  // content w << 48 | h << 32 | output w << 16 | h
// set_mtlfx_temporal_hook: told the sizes of every temporal encode (the runner: FSR 3 frame generation sizes).
std::atomic<MtlfxTemporalHook> g_temporal_hook{nullptr};

std::mutex g_mtx;
VkDevice g_pipe_dev = VK_NULL_HANDLE;
bool g_ready = false;
bool g_failed = false;
VkSampler g_linear_sampler = VK_NULL_HANDLE;
VkSampler g_nearest_sampler = VK_NULL_HANDLE;
VkDescriptorSetLayout g_dsl = VK_NULL_HANDLE;
VkDescriptorSetLayout g_rcas_dsl = VK_NULL_HANDLE;
VkPipelineLayout g_layout = VK_NULL_HANDLE;
VkPipelineLayout g_rcas_layout = VK_NULL_HANDLE;
VkPipeline g_pipe = VK_NULL_HANDLE;
VkPipeline g_rcas_pipe = VK_NULL_HANDLE;
VkDescriptorPool g_pool = VK_NULL_HANDLE;
VkDescriptorSet g_sets[kSetRing]{};
VkDescriptorSet g_rcas_sets[kSetRing]{};
std::atomic<uint32_t> g_set_next{0};

// --- Game frame generation: depth / motion of each frame, copied on the render thread (0.1.201) ---------------------
// docs/metalfx_frame_interpolation.md, section 9. The game's depth and motion textures are single textures that every
// frame renders into again, while its interpolator runs on the present thread up to a frame later (log 074741: scaler
// encode #k+1 came before interpolator encode #k). Reading them there can give the next frame's depth and motion with
// this frame's colour. So they are copied (mtlfx_fg_snapshot.comp) into a ring of three snapshots on the render thread:
//   * with the MetalFX upscaler: at its encode (from_scaler) - its depth / motion inputs are exactly this frame's;
//   * without it: when a render pass writes one of the interpolator's colour textures, from the interpolator's depth.
// Which snapshot an interpolator encode reads (lookup):
//   * with the upscaler (0.1.205): the one of its own frame by count - the game creates the upscaler and the
//     interpolator together and calls each once per frame, so interpolator encode n goes with the encode
//     n + game_fg::g_pair_offset of the scaler bound to it (log 213434, every start: scaler #0, #1, interpolator #0,
//     scaler #2, interpolator #1 ...). Until 0.1.203 the colour was to be tied to its snapshot by the render pass
//     writing it, but the game writes that colour some other way (0 of 3000 found in log 213434), and the newest
//     snapshot used instead was the NEXT frame's;
//   * without it: a render pass that writes one of the interpolator's colour textures takes the snapshot from the
//     interpolator's depth and tags the colour with it (tag_color, metal_runtime.cpp cb_render_encoder_impl).
// Otherwise the newest snapshot. The functions are defined with the interpolator.
namespace fg_snap {

constexpr int kRing = 4;  // the paired snapshot and the next one or two the render thread has taken meanwhile
struct Slot {
    vk::VkAllocatedImage depth{}, mv{};  // R32_SFLOAT depth as stored, R32_UINT motion (packHalf2x16, content UV)
    VkImageView depth_view = VK_NULL_HANDLE, mv_view = VK_NULL_HANDLE;
    uint32_t w = 0, h = 0;    // image size; the content of a snapshot sits top-left
    uint32_t cw = 0, ch = 0;  // content of the snapshot
    bool has_mv = false, reversed = true;
    uint64_t seq = 0;  // which snapshot it holds (0 = none)
    uint64_t epoch = 0;  // interpolator encodes when it was taken
    int64_t taken_ns = 0;
    const void* owner = nullptr;  // the scaler it came from (nullptr: the interpolator's depth, no upscaler)
    uint64_t index = 0;           // that scaler's encode number
};
// Images replaced by larger ones: kept for a few frames (a command buffer being recorded on the present thread may still
// name them), then released once the GPU is done with what was submitted (DeferredRelease).
struct Retired {
    vk::VkAllocatedImage img{};
    VkImageView view = VK_NULL_HANDLE;
    uint64_t epoch = 0;
};
constexpr int kColors = 2;  // the game's two HUD-free colour textures (current / previous, swapped every frame)
struct Tag {
    VkImage color = VK_NULL_HANDLE;
    uint64_t seq = 0;    // the snapshot of the frame that wrote it
    uint64_t epoch = 0;  // interpolator encodes when it was tagged
};
// Guards everything below that is not atomic. Taken before a RecGuard and never while one is held (a RecGuard holds
// g_vk_cmd_mtx shared: waiting for this mutex under it could stall a thread that wants g_vk_cmd_mtx exclusively).
std::mutex g_mtx;
Slot g_ring[kRing];
uint64_t g_seq = 0;            // the newest snapshot
int64_t g_scaler_ns = 0;       // when the upscaler last gave one (then the colour hook only tags)
Tag g_tags[kColors];
std::vector<Retired> g_retired;
MlrMTLTexture* g_fi_depth = nullptr;  // the interpolator's depth texture (retained): the source without an upscaler
bool g_fi_reversed = true;
// A game may give its interpolator no motion texture of its own (the depth texture in its place) although it renders
// one: an RG16Float target next to the scene depth. Where that holds is knowledge about one game, so only its profile
// turns the capture on (set_velocity_pass_capture; Cyberpunk 2077 without the MetalFX upscaler): the pair and the
// pass's dynamic-resolution viewport are kept for from_interpolator. Off: such a game's frames have no motion vectors.
std::atomic<bool> g_vel_capture{false};
MlrMTLTexture* g_vel_depth = nullptr;
MlrMTLTexture* g_vel_motion = nullptr;
std::atomic<uint32_t> g_vel_cw{0}, g_vel_ch{0};
std::atomic<uint64_t> g_watch[kColors]{};  // VkImage handles of the interpolator's colour / previous colour
std::atomic<bool> g_on{false};             // an interpolator exists or has encoded in this run
std::atomic<int64_t> g_created_ns{0};      // when the latest interpolator was created (snapshots start immediately)
std::atomic<uint64_t> g_epoch{0};          // interpolator encodes
uint64_t g_consumed_seq = 0;               // latest snapshot seq consumed by fg_snap::lookup

// Keeps a texture the game may release while a snapshot is still to be taken from it.
void hold(MlrMTLTexture*& slot, MlrMTLTexture* t) {
    if (slot == t) return;
    if (t) objc::retain_object(t);
    if (slot) objc::release_object(slot);
    slot = t;
}

void note_velocity(MlrMTLTexture* depth, MlrMTLTexture* motion) {
    if (!depth || !motion) return;
    std::lock_guard lk(g_mtx);
    if (g_vel_depth != depth || g_vel_motion != motion) {
        hold(g_vel_depth, depth);
        hold(g_vel_motion, motion);
        g_vel_cw.store(static_cast<uint32_t>(depth->width), std::memory_order_relaxed);
        g_vel_ch.store(static_cast<uint32_t>(depth->height), std::memory_order_relaxed);
    }
}

void note_velocity_viewport(uint32_t cw, uint32_t ch) {
    g_vel_cw.store(cw, std::memory_order_relaxed);
    g_vel_ch.store(ch, std::memory_order_relaxed);
}

void note_created() {
    g_created_ns.store(mono_now_ns(), std::memory_order_relaxed);
    g_on.store(true, std::memory_order_relaxed);
}

// The game's frame generation is running (an interpolator encode in the last 250 ms, or within 2 s of creation so the
// very first frames after startup take their snapshot before interpolation #0 runs at the end of Frame 1).
bool active() {
    if (!g_on.load(std::memory_order_relaxed)) return false;
    const int64_t now = mono_now_ns();
    return game_fg::active(now) || (now - g_created_ns.load(std::memory_order_relaxed) < 2'000'000'000LL);
}

bool watched(VkImage img) {
    const uint64_t k = reinterpret_cast<uint64_t>(img);
    return k != 0 && (g_watch[0].load(std::memory_order_relaxed) == k || g_watch[1].load(std::memory_order_relaxed) == k);
}

// The temporal scaler's encodeToCommandBuffer: (render thread, no RecGuard held): a snapshot of its depth / motion.
void from_scaler(const MlrMTLFXScaler* s, MlrMTLCommandBuffer* cb);

}  // namespace fg_snap

bool ensure_pipeline() {
    std::lock_guard lock(g_mtx);
    if (!g_vk || g_vk->device() == VK_NULL_HANDLE || !ensure_bindless_infra()) return false;
    VkDevice dev = g_vk->device();
    if (g_pipe_dev != dev) {
        g_pipe_dev = dev;
        g_ready = false;
        g_failed = false;
        g_linear_sampler = VK_NULL_HANDLE;
        g_nearest_sampler = VK_NULL_HANDLE;
        g_dsl = VK_NULL_HANDLE;
        g_rcas_dsl = VK_NULL_HANDLE;
        g_layout = VK_NULL_HANDLE;
        g_rcas_layout = VK_NULL_HANDLE;
        g_pipe = VK_NULL_HANDLE;
        g_rcas_pipe = VK_NULL_HANDLE;
        g_pool = VK_NULL_HANDLE;
        g_set_next.store(0, std::memory_order_relaxed);
    }
    if (g_ready) return true;
    if (g_failed) return false;
    g_failed = true;  // until everything below succeeds

    auto make_sampler = [&](VkFilter flt, VkSampler& out) {
        VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sci.magFilter = flt;
        sci.minFilter = flt;
        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.minLod = 0.0f;
        sci.maxLod = 0.0f;
        return vkCreateSampler(dev, &sci, nullptr, &out) == VK_SUCCESS;
    };
    if (!make_sampler(VK_FILTER_LINEAR, g_linear_sampler) || !make_sampler(VK_FILTER_NEAREST, g_nearest_sampler)) {
        MLR_LOGE(kTag, "MTLFX: sampler creation failed; MetalFX upscaling disabled");
        return false;
    }

    VkShaderModule sm_up = VK_NULL_HANDLE, sm_rcas = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = sizeof(kUpscaleSpv);
    smci.pCode = kUpscaleSpv;
    if (vkCreateShaderModule(dev, &smci, nullptr, &sm_up) != VK_SUCCESS) {
        MLR_LOGE(kTag, "MTLFX: upscale shader module creation failed");
        return false;
    }
    smci.codeSize = sizeof(kRcasSpv);
    smci.pCode = kRcasSpv;
    if (vkCreateShaderModule(dev, &smci, nullptr, &sm_rcas) != VK_SUCCESS) {
        vkDestroyShaderModule(dev, sm_up, nullptr);
        MLR_LOGE(kTag, "MTLFX: RCAS shader module creation failed");
        return false;
    }

    // Pass 1 layout: 5 sampled images + 1 storage image, with UPDATE_AFTER_BIND so ring updates are valid in flight.
    VkDescriptorSetLayoutBinding b1[6]{};
    VkDescriptorBindingFlags bf1[6]{};
    for (uint32_t i = 0; i < 6; ++i) {
        b1[i].binding = i;
        b1[i].descriptorType = i < 5 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        b1[i].descriptorCount = 1;
        b1[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        bf1[i] = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
    }
    VkDescriptorSetLayoutBindingFlagsCreateInfo dbf1{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
    dbf1.bindingCount = 6;
    dbf1.pBindingFlags = bf1;
    VkDescriptorSetLayoutCreateInfo dlci1{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dlci1.pNext = &dbf1;
    dlci1.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
    dlci1.bindingCount = 6;
    dlci1.pBindings = b1;

    // Pass 2 layout: 1 sampled image + 1 storage image.
    VkDescriptorSetLayoutBinding b2[2]{};
    VkDescriptorBindingFlags bf2[2]{VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT,
                                    VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT};
    b2[0] = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    b2[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutBindingFlagsCreateInfo dbf2{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
    dbf2.bindingCount = 2;
    dbf2.pBindingFlags = bf2;
    VkDescriptorSetLayoutCreateInfo dlci2{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dlci2.pNext = &dbf2;
    dlci2.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
    dlci2.bindingCount = 2;
    dlci2.pBindings = b2;

    bool ok = vkCreateDescriptorSetLayout(dev, &dlci1, nullptr, &g_dsl) == VK_SUCCESS &&
              vkCreateDescriptorSetLayout(dev, &dlci2, nullptr, &g_rcas_dsl) == VK_SUCCESS;
    if (ok) {
        VkPushConstantRange pcr1{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(UpscalePush)};
        VkPipelineLayoutCreateInfo plci1{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &g_dsl, 1, &pcr1};
        VkPushConstantRange pcr2{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(RcasPush)};
        VkPipelineLayoutCreateInfo plci2{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &g_rcas_dsl, 1, &pcr2};
        ok = vkCreatePipelineLayout(dev, &plci1, nullptr, &g_layout) == VK_SUCCESS &&
             vkCreatePipelineLayout(dev, &plci2, nullptr, &g_rcas_layout) == VK_SUCCESS;
    }
    if (ok) {
        VkComputePipelineCreateInfo cpci[2]{};
        cpci[0].sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        cpci[0].stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT,
                         sm_up, "main", nullptr};
        cpci[0].layout = g_layout;
        cpci[1].sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        cpci[1].stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT,
                         sm_rcas, "main", nullptr};
        cpci[1].layout = g_rcas_layout;
        VkPipeline pipes[2]{};
        ok = vkCreateComputePipelines(dev, g_vk->pipeline_cache(), 2, cpci, nullptr, pipes) == VK_SUCCESS;
        g_pipe = pipes[0];
        g_rcas_pipe = pipes[1];
    }
    vkDestroyShaderModule(dev, sm_up, nullptr);
    vkDestroyShaderModule(dev, sm_rcas, nullptr);

    if (ok) {
        const VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 6 * kSetRing},
                                            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 * kSetRing}};
        VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpci.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
        dpci.maxSets = 2 * kSetRing;
        dpci.poolSizeCount = 2;
        dpci.pPoolSizes = ps;
        ok = vkCreateDescriptorPool(dev, &dpci, nullptr, &g_pool) == VK_SUCCESS;
    }
    if (ok) {
        VkDescriptorSetLayout layouts1[kSetRing], layouts2[kSetRing];
        for (uint32_t i = 0; i < kSetRing; ++i) {
            layouts1[i] = g_dsl;
            layouts2[i] = g_rcas_dsl;
        }
        VkDescriptorSetAllocateInfo dsai1{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, g_pool, kSetRing, layouts1};
        VkDescriptorSetAllocateInfo dsai2{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, g_pool, kSetRing, layouts2};
        ok = vkAllocateDescriptorSets(dev, &dsai1, g_sets) == VK_SUCCESS &&
             vkAllocateDescriptorSets(dev, &dsai2, g_rcas_sets) == VK_SUCCESS;
    }
    if (!ok) {
        MLR_LOGE(kTag, "MTLFX: Vulkan pipeline / descriptor setup failed; MetalFX upscaling disabled");
        return false;
    }
    g_failed = false;
    g_ready = true;
    MLR_LOGI(kTag, "MTLFX: 2-pass TAAU+RCAS compute pipeline ready (Catmull-Rom + closest-depth + YCoCg + RCAS)");
    return true;
}

namespace sgsr2 {
void retire(vk::VkAllocatedImage& img, VkImageView& view);
void sweep();
}  // namespace sgsr2

// Creates the scaler's history images for an output of w x h (not under g_vk_cmd_mtx).
bool ensure_history(MlrMTLFXScaler* s, uint32_t w, uint32_t h) {
    if (s->hist[0].image != VK_NULL_HANDLE && s->hist_w == w && s->hist_h == h) return true;
    if (s->hist[0].image != VK_NULL_HANDLE || s->hist[1].image != VK_NULL_HANDLE) {
        // The old ones go to the deferred release a few encodes later (frames in flight may still read them); until
        // 2026-12-09 they were dropped and leaked at every output size change.
        MLR_LOGI(kTag, "MTLFX: output size changed %ux%u -> %ux%u; previous history images retired", s->hist_w,
                 s->hist_h, w, h);
        for (int i = 0; i < 2; ++i) sgsr2::retire(s->hist[i], s->hist_view[i]);
    }
    const VkImageUsageFlags u = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    for (int i = 0; i < 2; ++i) {
        if (!g_vk->create_image(w, h, 1, 1, VK_FORMAT_R16G16B16A16_SFLOAT, u, VK_IMAGE_ASPECT_COLOR_BIT, s->hist[i])) {
            MLR_LOGE(kTag, "MTLFX: history image %ux%u creation failed", w, h);
            return false;
        }
        s->hist_view[i] = create_2d_array_view(s->hist[i].image, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1);
        if (s->hist_view[i] == VK_NULL_HANDLE) {
            MLR_LOGE(kTag, "MTLFX: history view creation failed");
            return false;
        }
        s->hist[i].current_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    }
    s->hist_w = w;
    s->hist_h = h;
    s->hist_valid = false;
    return true;
}

const char* tex_desc(const MlrMTLTexture* t, char* buf, size_t n) {
    if (!t) {
        std::snprintf(buf, n, "nil");
    } else {
        std::snprintf(buf, n, "%llx:%llux%llu:fmt%llu%s", static_cast<unsigned long long>(t->gpu_id),
                      static_cast<unsigned long long>(t->width), static_cast<unsigned long long>(t->height),
                      static_cast<unsigned long long>(t->mtl_pixel_format), t->storage ? ":storage" : "");
    }
    return buf;
}

// Brings a texture the shader reads into its home layout (where its descriptors expect it).
void interp_to_home(VkCommandBuffer cmd, MlrMTLTexture* t) {
    if (!t || t->vk_img.image == VK_NULL_HANDLE) return;
    const VkImageLayout home = tex_home_layout(t);
    const VkImageLayout cur = layout_now(t->vk_img);  // recording mode: other threads' render passes update it
    if (cur == home) return;
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    const VkFormat fmt = t->vk_img.format;
    if (fmt == VK_FORMAT_D32_SFLOAT || fmt == VK_FORMAT_D16_UNORM) {
        aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    } else if (fmt == VK_FORMAT_D32_SFLOAT_S8_UINT || fmt == VK_FORMAT_D24_UNORM_S8_UINT) {
        aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    }
    cmd_transition_image(cmd, t->vk_img.image, aspect, t->vk_img.mip_levels, t->vk_img.array_layers, cur, home);
    set_layout(t->vk_img, home);
}

// The output texture is not a storage texture: the finished result (`src`, GENERAL, w x h) is blitted into it.
void copy_to_output(VkCommandBuffer cmd, VkImage src, MlrMTLTexture* o, uint32_t out_w, uint32_t out_h) {
    VkMemoryBarrier cb2{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    cb2.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    cb2.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &cb2, 0,
                         nullptr, 0, nullptr);
    const VkImageLayout home = tex_home_layout(o);
    // An output nothing has used yet is still UNDEFINED (its first layout change has not been recorded): the barrier
    // must start there, not at its home layout (until 2026-12-09 always home). Only a one-subresource image is
    // tracked as a whole by this barrier, so only then is its layout updated below.
    const bool single = o->vk_img.mip_levels <= 1 && o->vk_img.array_layers <= 1;
    const bool fresh = single && layout_now(o->vk_img) == VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageMemoryBarrier ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    ib.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    ib.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    ib.oldLayout = fresh ? VK_IMAGE_LAYOUT_UNDEFINED : home;
    ib.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    ib.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.image = o->vk_img.image;
    ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, o->view_base_mip, 1, o->view_base_layer, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &ib);
    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = {static_cast<int32_t>(out_w), static_cast<int32_t>(out_h), 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, o->view_base_mip, o->view_base_layer, 1};
    blit.dstOffsets[1] = {static_cast<int32_t>(out_w), static_cast<int32_t>(out_h), 1};
    vkCmdBlitImage(cmd, src, VK_IMAGE_LAYOUT_GENERAL, o->vk_img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                   VK_FILTER_NEAREST);
    ib.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    ib.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    ib.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    ib.newLayout = home;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &ib);
    if (fresh) set_layout(o->vk_img, home);
}

// Records what a temporal encode did, for the in-game panel.
void note_temporal(uint32_t impl, uint32_t cw, uint32_t ch, uint32_t out_w, uint32_t out_h) {
    g_last_impl.store(impl, std::memory_order_relaxed);
    g_last_sizes.store((static_cast<uint64_t>(cw & 0xFFFF) << 48) | (static_cast<uint64_t>(ch & 0xFFFF) << 32) |
                           (static_cast<uint64_t>(out_w & 0xFFFF) << 16) | (out_h & 0xFFFF),
                       std::memory_order_relaxed);
    g_last_temporal_ns.store(steady_now_ns(), std::memory_order_relaxed);
}

// --- SGSR 2: an implementation of the temporal scaler (0.1.237) ----------------------------------------------------
// Snapdragon Game Super Resolution 2 (Qualcomm, BSD-3-Clause, THIRD_PARTY_NOTICES.md), its two-pass compute variant:
// shaders/sgsr2_convert.comp (input size: dilated motion, depth clip, simple tonemap, packed YCoCg) and
// shaders/sgsr2_upscale.comp (output size: 5-sample reconstruction, history clamp and blend); the changes made for the
// game are listed in their headers. Qualcomm's compute variant is the one built for HDR input (the game's colour is
// linear HDR); the fragment variant clamps with fixed offsets meant for 0..1 colour. No sharpening pass follows.
// The player picks it in the launcher or the in-game panel (set_mtlfx_upscaler); it also stands in for an FSR 3.1 that
// cannot run (no depth, motion vectors at output resolution). Per scaler
// its images are made on the first SGSR 2 encode and kept, so switching back and forth costs nothing; images replaced
// after a size change go to the deferred release four SGSR 2 encodes later.
namespace sgsr2 {

constexpr uint32_t kConvertSpv[] = {
#include "shaders/sgsr2_convert.spv.inc"
};
constexpr uint32_t kUpscaleSpv[] = {
#include "shaders/sgsr2_upscale.spv.inc"
};

struct ConvertPush {
    float content[2], depth_rcp[2], mv_scale[2], mv_texel[2];
    float depth_mode, depth_sep, pre_exposure, pad;
};
static_assert(sizeof(ConvertPush) == 48, "push constant block must match sgsr2_convert.comp");

struct UpscalePush {
    float render[2], inter_rcp[2], display[2], jitter[2];
    float pre_exposure, min_lerp, reset, pad;
};
static_assert(sizeof(UpscalePush) == 48, "push constant block must match sgsr2_upscale.comp");

// Values of the original's uniform block that the MetalFX scaler is not given (docs/workarounds.md):
//   Kfov = tan(horizontal field of view / 2): MetalFX passes no camera; the game's default 80 degrees is assumed. It
//          only scales the depth-clip threshold.
//   preExposure = 1: the original wants previous / current pre-exposure; the game sets 1.0 every frame
//          (logs 194215, 212611, 213434), so the ratio is 1.
//   MinLerpContribution = 0.3: how much unclamped history a pixel without motion keeps; Qualcomm gives no value.
constexpr float kKsep = 1.37e-05f;  // the original's constant
constexpr float kKfov = 0.8391f;    // tan(40 degrees)
constexpr float kPreExposure = 1.0f;
constexpr float kMinLerp = 0.3f;

enum Pass : uint32_t { kConvert = 0, kUpscale = 1, kPasses = 2 };

std::mutex g_pmtx;
VkDevice g_dev = VK_NULL_HANDLE;
bool g_ready = false, g_failed = false;
VkDescriptorSetLayout g_dsl = VK_NULL_HANDLE;
VkPipelineLayout g_layout = VK_NULL_HANDLE;
VkPipeline g_pipe[kPasses]{};
VkDescriptorPool g_pool = VK_NULL_HANDLE;
VkDescriptorSet g_sets[kPasses][kSetRing]{};
std::atomic<uint32_t> g_set_next{0};

struct Retired {
    vk::VkAllocatedImage img;
    VkImageView view;
    uint64_t epoch;
};
std::mutex g_rmtx;
std::vector<Retired> g_retired;
std::atomic<uint64_t> g_epoch{0};  // SGSR 2 encodes so far

// Both passes: bindings 0-2 sampled images, 3-4 storage images; one push block of 48 bytes. Needs ensure_pipeline()
// (its samplers) first.
bool ensure() {
    std::lock_guard lock(g_pmtx);
    VkDevice dev = g_vk->device();
    if (g_dev != dev) {
        g_dev = dev;
        g_ready = g_failed = false;
        g_dsl = VK_NULL_HANDLE;
        g_layout = VK_NULL_HANDLE;
        g_pool = VK_NULL_HANDLE;
        for (VkPipeline& p : g_pipe) p = VK_NULL_HANDLE;
        g_set_next.store(0, std::memory_order_relaxed);
    }
    if (g_ready) return true;
    if (g_failed) return false;
    g_failed = true;  // until everything below succeeds
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    const VkFormatFeatureFlags u32 = vk_format_features(VK_FORMAT_R32_UINT);
    const VkFormatFeatureFlags f16 = vk_format_features(VK_FORMAT_R16G16B16A16_SFLOAT);
    if ((u32 & need) != need || (f16 & need) != need || !(f16 & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) {
        MLR_LOGE(kTag, "MTLFX SGSR 2: R32_UINT / RGBA16F lack storage or sampling (features 0x%x / 0x%x); the "
                 "temporal scaler stays ours", static_cast<unsigned>(u32), static_cast<unsigned>(f16));
        return false;
    }
    VkDescriptorSetLayoutBinding b[5]{};
    VkDescriptorBindingFlags bf[5]{};
    for (uint32_t i = 0; i < 5; ++i) {
        b[i] = {i, i < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1,
                VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        bf[i] = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
    }
    VkDescriptorSetLayoutBindingFlagsCreateInfo dbf{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
    dbf.bindingCount = 5;
    dbf.pBindingFlags = bf;
    VkDescriptorSetLayoutCreateInfo dlci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dlci.pNext = &dbf;
    dlci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
    dlci.bindingCount = 5;
    dlci.pBindings = b;
    bool ok = vkCreateDescriptorSetLayout(dev, &dlci, nullptr, &g_dsl) == VK_SUCCESS;
    if (ok) {
        VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(ConvertPush)};
        VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &g_dsl, 1, &pcr};
        ok = vkCreatePipelineLayout(dev, &plci, nullptr, &g_layout) == VK_SUCCESS;
    }
    VkShaderModule sm[kPasses]{};
    if (ok) {
        const uint32_t* code[kPasses] = {kConvertSpv, kUpscaleSpv};
        const size_t size[kPasses] = {sizeof(kConvertSpv), sizeof(kUpscaleSpv)};
        for (uint32_t i = 0; i < kPasses && ok; ++i) {
            VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            smci.codeSize = size[i];
            smci.pCode = code[i];
            ok = vkCreateShaderModule(dev, &smci, nullptr, &sm[i]) == VK_SUCCESS;
        }
    }
    if (ok) {
        VkComputePipelineCreateInfo cpci[kPasses]{};
        for (uint32_t i = 0; i < kPasses; ++i) {
            cpci[i].sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
            cpci[i].stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT,
                             sm[i], "main", nullptr};
            cpci[i].layout = g_layout;
        }
        ok = vkCreateComputePipelines(dev, g_vk->pipeline_cache(), kPasses, cpci, nullptr, g_pipe) == VK_SUCCESS;
    }
    for (VkShaderModule m : sm) {
        if (m != VK_NULL_HANDLE) vkDestroyShaderModule(dev, m, nullptr);
    }
    if (ok) {
        const VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3 * kPasses * kSetRing},
                                            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 * kPasses * kSetRing}};
        VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpci.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
        dpci.maxSets = kPasses * kSetRing;
        dpci.poolSizeCount = 2;
        dpci.pPoolSizes = ps;
        ok = vkCreateDescriptorPool(dev, &dpci, nullptr, &g_pool) == VK_SUCCESS;
    }
    for (uint32_t i = 0; i < kPasses && ok; ++i) {
        VkDescriptorSetLayout layouts[kSetRing];
        for (VkDescriptorSetLayout& l : layouts) l = g_dsl;
        VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, g_pool, kSetRing, layouts};
        ok = vkAllocateDescriptorSets(dev, &dsai, g_sets[i]) == VK_SUCCESS;
    }
    if (!ok) {
        MLR_LOGE(kTag, "MTLFX SGSR 2: Vulkan pipeline / descriptor setup failed");
        return false;
    }
    g_failed = false;
    g_ready = true;
    MLR_LOGI(kTag, "MTLFX SGSR 2: 2-pass compute pipeline ready (convert %zu + upscale %zu bytes of SPIR-V)",
             sizeof(kConvertSpv), sizeof(kUpscaleSpv));
    return true;
}

// An image (layout UNDEFINED) with a 2D-array view for the shaders.
bool make_image(uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage, vk::VkAllocatedImage& img,
                VkImageView& view, const char* what) {
    if (!g_vk->create_image(w, h, 1, 1, fmt, usage, VK_IMAGE_ASPECT_COLOR_BIT, img)) {
        MLR_LOGE(kTag, "MTLFX SGSR 2: %s image %ux%u (VkFormat %d) creation failed", what, w, h, static_cast<int>(fmt));
        img = {};
        return false;
    }
    img.current_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    view = create_2d_array_view(img.image, fmt, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1);
    if (view == VK_NULL_HANDLE) {
        MLR_LOGE(kTag, "MTLFX SGSR 2: %s view creation failed", what);
        return false;  // the image stays in `img` and is retired with it later
    }
    return true;
}

// Hands an image to the deferred release (it goes once the command buffers submitted so far are done).
void release_now(Retired& r) {
    DeferredRelease d;
    d.ticket = make_retire_ticket();
    d.image = r.img.image;
    d.owner.memory = r.img.memory;
    d.owner.alloc_bytes = r.img.alloc_bytes;
    d.owner.suballoc = r.img.suballoc;
    if (r.img.view != VK_NULL_HANDLE) d.owner.views.push_back(r.img.view);
    if (r.view != VK_NULL_HANDLE) d.owner.views.push_back(r.view);
    std::lock_guard lock(g_release_mtx);
    g_releases.push_back(std::move(d));
}

// A replaced image may still be used by a command buffer that is being recorded: it waits four encodes.
void retire(vk::VkAllocatedImage& img, VkImageView& view) {
    if (img.image != VK_NULL_HANDLE) {
        std::lock_guard lock(g_rmtx);
        g_retired.push_back({img, view, g_epoch.load(std::memory_order_relaxed)});
    }
    img = {};
    view = VK_NULL_HANDLE;
}

void sweep() {
    const uint64_t e = g_epoch.fetch_add(1, std::memory_order_relaxed) + 1;
    std::lock_guard lock(g_rmtx);
    for (size_t i = 0; i < g_retired.size();) {
        if (g_retired[i].epoch + 4 <= e) {
            release_now(g_retired[i]);
            g_retired[i] = g_retired.back();
            g_retired.pop_back();
        } else {
            ++i;
        }
    }
}

// The scaler's images for an input frame of up to in_w x in_h texels (one more column / row is added here) and an
// output of out_w x out_h; `need_out` = the output texture is no storage texture.
bool ensure_images(MlrMTLFXScaler* s, uint32_t in_w, uint32_t in_h, uint32_t out_w, uint32_t out_h, bool need_out) {
    const VkImageUsageFlags st = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (s->sg_hist[0].image == VK_NULL_HANDLE || s->sg_hist[1].image == VK_NULL_HANDLE ||
        s->sg_hist_view[0] == VK_NULL_HANDLE || s->sg_hist_view[1] == VK_NULL_HANDLE || s->sg_hist_w != out_w ||
        s->sg_hist_h != out_h) {
        for (int i = 0; i < 2; ++i) retire(s->sg_hist[i], s->sg_hist_view[i]);
        s->sg_hist_valid = false;
        s->sg_hist_w = s->sg_hist_h = 0;
        for (int i = 0; i < 2; ++i) {
            if (!make_image(out_w, out_h, VK_FORMAT_R16G16B16A16_SFLOAT, st | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                            s->sg_hist[i], s->sg_hist_view[i], "history")) {
                return false;
            }
        }
        s->sg_hist_w = out_w;
        s->sg_hist_h = out_h;
    }
    const uint32_t iw = in_w + 1, ih = in_h + 1;
    if (s->sg_mdc.image == VK_NULL_HANDLE || s->sg_luma.image == VK_NULL_HANDLE || s->sg_mdc_view == VK_NULL_HANDLE ||
        s->sg_luma_view == VK_NULL_HANDLE || s->sg_in_w < iw || s->sg_in_h < ih) {
        const uint32_t nw = std::max(iw, s->sg_in_w), nh = std::max(ih, s->sg_in_h);
        retire(s->sg_mdc, s->sg_mdc_view);
        retire(s->sg_luma, s->sg_luma_view);
        s->sg_in_w = s->sg_in_h = 0;
        if (!make_image(nw, nh, VK_FORMAT_R16G16B16A16_SFLOAT, st, s->sg_mdc, s->sg_mdc_view, "motion / depth clip") ||
            !make_image(nw, nh, VK_FORMAT_R32_UINT, st, s->sg_luma, s->sg_luma_view, "YCoCg colour")) {
            return false;
        }
        s->sg_in_w = nw;
        s->sg_in_h = nh;
    }
    if (need_out && (s->sg_out.image == VK_NULL_HANDLE || s->sg_out_view == VK_NULL_HANDLE || s->sg_out_w != out_w ||
                     s->sg_out_h != out_h)) {
        retire(s->sg_out, s->sg_out_view);
        s->sg_out_w = s->sg_out_h = 0;
        if (!make_image(out_w, out_h, VK_FORMAT_R16G16B16A16_SFLOAT,
                        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                        s->sg_out, s->sg_out_view, "output")) {
            return false;
        }
        s->sg_out_w = out_w;
        s->sg_out_h = out_h;
    }
    return true;
}

void to_general(VkCommandBuffer cmd, vk::VkAllocatedImage& img) {
    if (img.image == VK_NULL_HANDLE || img.current_layout == VK_IMAGE_LAYOUT_GENERAL) return;
    cmd_transition_image(cmd, img.image, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, VK_IMAGE_LAYOUT_UNDEFINED,
                         VK_IMAGE_LAYOUT_GENERAL);
    img.current_layout = VK_IMAGE_LAYOUT_GENERAL;
}

// Records SGSR 2 for a temporal scaler with motion vectors. False = nothing recorded (pipeline or images could not be
// made): the caller then runs the basic passes for this frame.
bool encode(MlrMTLFXScaler* s, MlrMTLCommandBuffer* cb, MlrMTLTexture* motion, MlrMTLTexture* depth, bool direct_out,
            uint32_t cw, uint32_t ch, uint32_t out_w, uint32_t out_h) {
    if (!ensure()) return false;
    sweep();
    if (!ensure_images(s, cw, ch, out_w, out_h, !direct_out)) return false;
    const bool use_depth = depth && depth->array_view != VK_NULL_HANDLE && depth->width > 0 && depth->height > 0;
    const bool reset = s->reset || !s->sg_hist_valid;

    // Full-size motion vectors (motion texture of the output's size, not the colour's): as in mtlfx_upscale.comp.
    const bool mv_fullres = std::abs(static_cast<float>(motion->width) - static_cast<float>(out_w)) < 1.0f &&
                            std::abs(static_cast<float>(motion->height) - static_cast<float>(out_h)) < 1.0f &&
                            std::abs(static_cast<float>(motion->width) - static_cast<float>(s->color->width)) > 1.0f;
    ConvertPush cp{};
    cp.content[0] = static_cast<float>(cw);
    cp.content[1] = static_cast<float>(ch);
    cp.depth_rcp[0] = use_depth ? 1.0f / static_cast<float>(depth->width) : 1.0f;
    cp.depth_rcp[1] = use_depth ? 1.0f / static_cast<float>(depth->height) : 1.0f;
    cp.mv_scale[0] = s->mv_scale_x;
    cp.mv_scale[1] = s->mv_scale_y;
    cp.mv_texel[0] = mv_fullres ? static_cast<float>(out_w) / static_cast<float>(cw) : 1.0f;
    cp.mv_texel[1] = mv_fullres ? static_cast<float>(out_h) / static_cast<float>(ch) : 1.0f;
    cp.depth_mode = use_depth ? (s->depth_reversed ? 1.0f : -1.0f) : 0.0f;
    cp.depth_sep = kKsep * kKfov * std::sqrt(static_cast<float>(cw) * cw + static_cast<float>(ch) * ch);
    cp.pre_exposure = kPreExposure;

    UpscalePush up{};
    up.render[0] = static_cast<float>(cw);
    up.render[1] = static_cast<float>(ch);
    up.inter_rcp[0] = 1.0f / static_cast<float>(s->sg_in_w);
    up.inter_rcp[1] = 1.0f / static_cast<float>(s->sg_in_h);
    up.display[0] = static_cast<float>(out_w);
    up.display[1] = static_cast<float>(out_h);
    // MetalFX's jitter is the shift of the image in input pixels (right, down), the same value and sign as SGSR's and
    // FSR's: the sample of a texel lies at its centre - jitter. Until 2026-12-10 it was passed on negated, which put
    // every sample up to a pixel off. Evidence: Cyberpunk gives its FSR dispatches and MetalFX the same (x, -y) of its
    // camera; Unreal Engine gives MetalFX TemporalJitterPixels, the shift it adds to the projection; and the shift
    // measured between an upscaler's input and output in frame dumps of two games has this sign.
    up.jitter[0] = s->jitter_x;
    up.jitter[1] = s->jitter_y;
    up.pre_exposure = kPreExposure;
    up.min_lerp = kMinLerp;
    up.reset = reset ? 1.0f : 0.0f;

    const uint64_t n = s->encodes++;
    g_stat_mtlfx_temporal.fetch_add(1, std::memory_order_relaxed);
    if (n < 4 || (n & 1023) == 0) {
        char c[64], m[64], d[64], o[64];
        MLR_LOGI(kTag,
                 "MTLFX encode #%llu temporal SGSR 2: color=%s depth=%s(rev=%d) motion=%s%s output=%s content=%ux%u "
                 "out=%ux%u jitter=(%.3f,%.3f) mvscale=(%.3f,%.3f) preExposure(game)=%.3f reset=%d write=%s",
                 static_cast<unsigned long long>(n), tex_desc(s->color, c, sizeof(c)), tex_desc(depth, d, sizeof(d)),
                 s->depth_reversed ? 1 : 0, tex_desc(motion, m, sizeof(m)), mv_fullres ? "(full size)" : "",
                 tex_desc(s->output, o, sizeof(o)), cw, ch, out_w, out_h, s->jitter_x, s->jitter_y, s->mv_scale_x,
                 s->mv_scale_y, s->pre_exposure, reset ? 1 : 0, direct_out ? "storage" : "blit");
    }

    const uint32_t slot = g_set_next.fetch_add(1, std::memory_order_relaxed) % kSetRing;
    VkDescriptorSet set_c = g_sets[kConvert][slot];
    VkDescriptorSet set_u = g_sets[kUpscale][slot];
    const uint32_t rd = s->sg_hist_cur;
    const uint32_t wr = rd ^ 1u;
    const VkDescriptorImageInfo color_ii{g_nearest_sampler, s->color->array_view, tex_home_layout(s->color)};
    VkDescriptorImageInfo ii[10]{};
    ii[0] = color_ii;
    ii[1] = use_depth ? VkDescriptorImageInfo{g_nearest_sampler, depth->array_view, tex_home_layout(depth)} : color_ii;
    ii[2] = {g_nearest_sampler, motion->array_view, tex_home_layout(motion)};
    ii[3] = {VK_NULL_HANDLE, s->sg_mdc_view, VK_IMAGE_LAYOUT_GENERAL};
    ii[4] = {VK_NULL_HANDLE, s->sg_luma_view, VK_IMAGE_LAYOUT_GENERAL};
    ii[5] = {g_linear_sampler, s->sg_hist_view[rd], VK_IMAGE_LAYOUT_GENERAL};
    ii[6] = {g_linear_sampler, s->sg_mdc_view, VK_IMAGE_LAYOUT_GENERAL};
    ii[7] = {g_nearest_sampler, s->sg_luma_view, VK_IMAGE_LAYOUT_GENERAL};
    ii[8] = {VK_NULL_HANDLE, direct_out ? s->output->storage_view : s->sg_out_view, VK_IMAGE_LAYOUT_GENERAL};
    ii[9] = {VK_NULL_HANDLE, s->sg_hist_view[wr], VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet writes[10]{};
    for (uint32_t i = 0; i < 10; ++i) {
        const uint32_t binding = i % 5;
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = i < 5 ? set_c : set_u;
        writes[i].dstBinding = binding;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = binding < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[i].pImageInfo = &ii[i];
    }
    vkUpdateDescriptorSets(g_vk->device(), 10, writes, 0, nullptr);

    RecGuard rg(cb);
    upload_run_close_locked(cb);
    VkCommandBuffer cmd = cb->cmd;
    ScopedBarrierBatch bb(cmd);  // the transitions and the barrier before pass 1: one call
    interp_to_home(cmd, s->color);
    interp_to_home(cmd, motion);
    if (use_depth) interp_to_home(cmd, depth);
    if (direct_out) interp_to_home(cmd, s->output);
    to_general(cmd, s->sg_mdc);
    to_general(cmd, s->sg_luma);
    if (!direct_out) to_general(cmd, s->sg_out);
    for (int i = 0; i < 2; ++i) to_general(cmd, s->sg_hist[i]);
    if (!s->sg_hist_valid) {
        bb.flush();  // the clears need the GENERAL layout
        // New history: its weight channel (w) is read before anything is written there, so it starts at zero.
        const VkClearColorValue zero{};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        for (int i = 0; i < 2; ++i) {
            vkCmdClearColorImage(cmd, s->sg_hist[i].image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
        }
    }

    // Earlier command-buffer writes (the game's inputs, the clear) before pass 1.
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    bb.flush(&mb,
             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_HOST_BIT,
             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

    // Pass 1, Convert: the frame plus one column and row.
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_pipe[kConvert]);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_layout, 0, 1, &set_c, 0, nullptr);
    vkCmdPushConstants(cmd, g_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(cp), &cp);
    vkCmdDispatch(cmd, (cw + 1 + 7) / 8, (ch + 1 + 7) / 8, 1);

    VkMemoryBarrier mb2{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb2.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb2.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb2, 0,
                         nullptr, 0, nullptr);

    // Pass 2, Upscale: output and history.
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_pipe[kUpscale]);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_layout, 0, 1, &set_u, 0, nullptr);
    vkCmdPushConstants(cmd, g_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(up), &up);
    vkCmdDispatch(cmd, (out_w + 7) / 8, (out_h + 7) / 8, 1);

    cb->compute_desc_bound = false;
    cb->pc_known = 0;
    if (!direct_out) copy_to_output(cmd, s->sg_out.image, s->output, out_w, out_h);
    cenc_finish_dispatch(cmd);
    // Its own row in the GPU profile ("GPU top"), apart from the other implementations.
    if (bc_wanted(cb)) {
        char d[96];
        std::snprintf(d, sizeof(d), "MetalFX temporal upscale SGSR 2 %ux%u->%ux%u", cw, ch, out_w, out_h);
        breadcrumb(cb, cmd, d);
    }
    s->sg_hist_cur = wr;
    s->sg_hist_valid = true;
    s->reset = false;
    return true;
}

}  // namespace sgsr2

// --- FSR 3.1: the default implementation of the temporal scaler ----------------------------------------------------
// AMD FidelityFX Super Resolution 3.1.4 upscaler (MIT; runtime/third_party/fsr3, THIRD_PARTY_NOTICES.md): AMD's own
// compute passes, compiled by tools/build_fsr3_shaders.py into shaders/fsr3_*.spv.inc, recorded the way AMD's host code
// records them (ffx_fsr3upscaler.cpp, fsr3upscalerDispatch): prepare inputs -> luma pyramid (SPD) -> shading change
// pyramid -> shading change -> prepare reactivity -> luma instability -> accumulate -> RCAS. The set layouts come from
// the bindings the script read back from each pass (shaders/fsr3_bindings.inc); AMD's resource names are mapped to
// images by res_of(). The changes to AMD's shader callbacks are listed in runtime/third_party/README.md.
// Values the MetalFX scaler is not given, assumed as for SGSR 2:
//   * camera: horizontal field of view 80 degrees (the game's default, as SGSR 2's Kfov); reversed depth as infinite
//     with the near plane at 0.1, standard depth (flipped in the shader) with near 0.1 and far 1000; one view unit is
//     one metre. They only move FSR's depth-based thresholds (disocclusion, small-motion cut-off);
//   * frame time: measured between encodes (clamped to 1 s, as AMD does);
//   * exposure: FSR's own (luma pyramid) when the scaler was made with autoExposure, otherwise 1 (the game's exposure
//     texture is not read); pre-exposure: the scaler's preExposure (the ratio to the previous frame's);
//   * no reactive / transparency mask (AMD's defaults: 0), sharpening as ours (RCAS, 0.8 stops).
// Per scaler its images (about 20, AMD's list in fsr3upscalerCreate) are made on the first FSR 3 encode for the colour
// texture's and the output's size; a size change replaces them all (the old ones go to the deferred release four FSR 3
// encodes later).
namespace fsr3 {

constexpr uint32_t kPrepareInputsSpv[] = {
#include "shaders/fsr3_prepare_inputs.spv.inc"
};
constexpr uint32_t kLumaPyramidSpv[] = {
#include "shaders/fsr3_luma_pyramid.spv.inc"
};
constexpr uint32_t kShadingChangePyramidSpv[] = {
#include "shaders/fsr3_shading_change_pyramid.spv.inc"
};
constexpr uint32_t kShadingChangeSpv[] = {
#include "shaders/fsr3_shading_change.spv.inc"
};
constexpr uint32_t kPrepareReactivitySpv[] = {
#include "shaders/fsr3_prepare_reactivity.spv.inc"
};
constexpr uint32_t kLumaInstabilitySpv[] = {
#include "shaders/fsr3_luma_instability.spv.inc"
};
constexpr uint32_t kAccumulateSpv[] = {
#include "shaders/fsr3_accumulate.spv.inc"
};
constexpr uint32_t kRcasSpv[] = {
#include "shaders/fsr3_rcas.spv.inc"
};

// Dispatch order = the order of PASSES in tools/build_fsr3_shaders.py (the pass numbers of fsr3_bindings.inc).
enum Pass : uint32_t {
    kPrepareInputs, kLumaPyramid, kShadingChangePyramid, kShadingChange, kPrepareReactivity, kLumaInstability,
    kAccumulate, kRcas, kPasses
};
constexpr const uint32_t* kSpv[kPasses] = {kPrepareInputsSpv,  kLumaPyramidSpv,      kShadingChangePyramidSpv,
                                           kShadingChangeSpv,  kPrepareReactivitySpv, kLumaInstabilitySpv,
                                           kAccumulateSpv,     kRcasSpv};
constexpr size_t kSpvBytes[kPasses] = {sizeof(kPrepareInputsSpv),  sizeof(kLumaPyramidSpv),
                                       sizeof(kShadingChangePyramidSpv), sizeof(kShadingChangeSpv),
                                       sizeof(kPrepareReactivitySpv), sizeof(kLumaInstabilitySpv),
                                       sizeof(kAccumulateSpv),     sizeof(kRcasSpv)};

enum Kind : uint8_t { kSampled, kStorage, kSampler, kUniform };
struct Binding {
    uint8_t pass, binding;
    Kind kind;
    const char* name;
};
constexpr Binding kBindings[] = {
#include "shaders/fsr3_bindings.inc"
};

// What a binding is given. Read / Write pairs are AMD's ping-pong resources (SRV = last frame's, UAV = this frame's).
enum Res : uint8_t {
    kColor, kDepth, kMotion, kOutput, kExposure, kNoMask, kDilatedMv, kDilatedDepth, kReconDepth, kIntermediate,
    kCurLuma, kPrevLuma, kSpdAtomic, kFrameInfo, kSpdMips, kSpdMip0, kFarMip1 = kSpdMip0 + 6, kShading, kAccumRead,
    kAccumWrite, kReactiveMasks, kNewLocks, kLumaHistRead, kLumaHistWrite, kUpscaledRead, kUpscaledWrite, kCbMain,
    kCbSpd, kCbRcas, kLinearSampler, kResCount
};
struct Named {
    const char* name;
    Res res;
};
// AMD's names (ffx_fsr3upscaler_callbacks_glsl.h) and the resource identifiers ffx_fsr3upscaler.cpp gives them.
constexpr Named kNames[] = {
    {"r_input_color_jittered", kColor}, {"r_input_depth", kDepth}, {"r_input_motion_vectors", kMotion},
    {"rw_upscaled_output", kOutput}, {"r_input_exposure", kExposure}, {"r_reactive_mask", kNoMask},
    {"r_transparency_and_composition_mask", kNoMask}, {"r_dilated_motion_vectors", kDilatedMv},
    {"rw_dilated_motion_vectors", kDilatedMv}, {"r_dilated_depth", kDilatedDepth}, {"rw_dilated_depth", kDilatedDepth},
    {"r_reconstructed_previous_nearest_depth", kReconDepth}, {"rw_reconstructed_previous_nearest_depth", kReconDepth},
    {"r_farthest_depth", kIntermediate}, {"rw_farthest_depth", kIntermediate}, {"r_luma_instability", kIntermediate},
    {"rw_luma_instability", kIntermediate}, {"r_current_luma", kCurLuma}, {"rw_current_luma", kCurLuma},
    {"r_previous_luma", kPrevLuma}, {"rw_spd_global_atomic", kSpdAtomic}, {"rw_frame_info", kFrameInfo},
    {"r_frame_info", kFrameInfo}, {"r_spd_mips", kSpdMips}, {"rw_spd_mip0", Res(kSpdMip0)},
    {"rw_spd_mip1", Res(kSpdMip0 + 1)}, {"rw_spd_mip2", Res(kSpdMip0 + 2)}, {"rw_spd_mip3", Res(kSpdMip0 + 3)},
    {"rw_spd_mip4", Res(kSpdMip0 + 4)}, {"rw_spd_mip5", Res(kSpdMip0 + 5)}, {"r_farthest_depth_mip1", kFarMip1},
    {"rw_farthest_depth_mip1", kFarMip1}, {"r_shading_change", kShading}, {"rw_shading_change", kShading},
    {"r_accumulation", kAccumRead}, {"rw_accumulation", kAccumWrite}, {"r_dilated_reactive_masks", kReactiveMasks},
    {"rw_dilated_reactive_masks", kReactiveMasks}, {"r_new_locks", kNewLocks}, {"rw_new_locks", kNewLocks},
    {"r_luma_history", kLumaHistRead}, {"rw_luma_history", kLumaHistWrite}, {"r_internal_upscaled_color", kUpscaledRead},
    {"rw_internal_upscaled_color", kUpscaledWrite}, {"r_rcas_input", kUpscaledWrite}, {"cbFSR3Upscaler", kCbMain},
    {"cbSPD", kCbSpd}, {"cbRCAS", kCbRcas}, {"s_LinearClamp", kLinearSampler},
};

// cbFSR3Upscaler (std140) = AMD's Fsr3UpscalerConstants (ffx_fsr3upscaler_private.h).
struct Constants {
    int32_t render[2], prev_render[2], upscale[2], prev_upscale[2], max_render[2], max_upscale[2];
    float device_to_view[4];
    float jitter[2], prev_jitter[2];
    float mv_scale[2], downscale[2];
    float mv_jitter_cancel[2];
    float tan_half_fov, jitter_phases;
    float delta_time, delta_pre_exposure, meters_factor, frame_index;
    float velocity_factor, reactiveness_scale, shading_change_scale, accumulation_per_frame, min_disocclusion;
};
static_assert(sizeof(Constants) == 148, "must match cbFSR3Upscaler in ffx_fsr3upscaler_callbacks_glsl.h");
struct SpdConstants {
    uint32_t mips, groups, offset[2], render[2];
};
struct RcasConstants {
    uint32_t con[4];
};
// Uniform blocks of one ring slot: main, SPD, RCAS, each at a 256-byte offset (minUniformBufferOffsetAlignment).
constexpr VkDeviceSize kBlock = 256, kSlotBytes = 3 * kBlock;

constexpr float kTanHalfFovX = 0.8391f;  // tan(40 degrees)
constexpr float kNear = 0.1f, kFar = 1000.0f;
constexpr float kSharpness = 0.6f;  // AMD's 0..1; RCAS gets 2 - 2 * 0.6 = 0.8 stops, ours' amount (kRcasSharp)

struct Img {
    vk::VkAllocatedImage img{};  // img.view: 2D view of all its mips
};
struct State {
    Img accum[2], luma[2], luma_hist[2], upscaled[2];
    Img intermediate, shading, new_locks, spd, far_mip1, spd_atomic, reactive_masks, dil_depth, dil_mv, recon_depth;
    Img no_mask, def_exposure, frame_info, out;
    VkImageView spd_mip[6]{};
    VkImageView out_array = VK_NULL_HANDLE;  // 2D-array view of `out` (the output binding is an image2DArray)
    uint32_t rw = 0, rh = 0, uw = 0, uh = 0;  // AMD's max render / upscale size: the size of the images
    uint32_t frame = 0;      // AMD's resourceFrameIndex: its parity picks the ping-pong halves
    bool cleared = false;    // the images have been cleared once (their memory starts undefined)
    bool history = false;    // the last encode of this scaler was FSR 3's
    Constants c{};
    float pre_exposure = 0.0f;
    int64_t last_ns = 0;
};

std::mutex g_pmtx;
VkDevice g_dev = VK_NULL_HANDLE;
bool g_ready = false, g_failed = false;
VkSampler g_sampler = VK_NULL_HANDLE;  // AMD's s_LinearClamp: linear, clamp, all mips (r_spd_mips is read per mip)
VkDescriptorSetLayout g_dsl[kPasses]{};
VkPipelineLayout g_layout[kPasses]{};
VkPipeline g_pipe[kPasses]{};
VkPipeline g_pipe_std_depth = VK_NULL_HANDLE;  // prepare inputs for standard (not reversed) depth
VkDescriptorPool g_pool = VK_NULL_HANDLE;
VkDescriptorSet g_sets[kPasses][kSetRing]{};
vk::VkAllocatedBuffer g_ubo{};  // kSetRing slots of kSlotBytes, host-coherent
std::atomic<uint32_t> g_set_next{0};
struct Use {
    uint32_t binding;
    Kind kind;
    Res res;
};
std::vector<Use> g_uses[kPasses];

struct Retired {
    State* st;
    uint64_t epoch;
};
std::mutex g_rmtx;
std::vector<Retired> g_retired;
std::atomic<uint64_t> g_epoch{0};  // FSR 3 encodes so far

VkDescriptorType vk_type(Kind k) {
    switch (k) {
        case kSampled: return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        case kStorage: return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        case kSampler: return VK_DESCRIPTOR_TYPE_SAMPLER;
        default: return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    }
}

// Formats AMD's images use, the storage format qualifiers of its shaders included (they need
// shaderStorageImageExtendedFormats), and the output's unformatted store.
bool device_supports() {
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    vkGetPhysicalDeviceFeatures2(g_vk->physical_device(), &f2);  // VkContext enables both when the device has them
    const VkPhysicalDeviceFeatures& f = f2.features;
    if (!f.shaderStorageImageExtendedFormats || !f.shaderStorageImageWriteWithoutFormat) {
        MLR_LOGE(kTag, "MTLFX FSR 3: shaderStorageImageExtendedFormats=%u shaderStorageImageWriteWithoutFormat=%u; "
                 "the temporal scaler stays ours", f.shaderStorageImageExtendedFormats,
                 f.shaderStorageImageWriteWithoutFormat);
        return false;
    }
    const VkFormat fmts[] = {VK_FORMAT_R8_UNORM, VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R32_UINT,
                             VK_FORMAT_R32_SFLOAT, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R16G16B16A16_SFLOAT,
                             VK_FORMAT_R32G32B32A32_SFLOAT};
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    for (VkFormat fmt : fmts) {
        const VkFormatFeatureFlags have = vk_format_features(fmt);
        const bool filter = fmt == VK_FORMAT_R32_UINT || fmt == VK_FORMAT_R32_SFLOAT || fmt == VK_FORMAT_R32G32B32A32_SFLOAT ||
                            (have & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT);
        const bool atomic = fmt != VK_FORMAT_R32_UINT || (have & VK_FORMAT_FEATURE_STORAGE_IMAGE_ATOMIC_BIT);
        if ((have & need) != need || !filter || !atomic) {
            MLR_LOGE(kTag, "MTLFX FSR 3: VkFormat %d lacks storage / sampling / filtering / atomics (features 0x%x); "
                     "the temporal scaler stays ours", static_cast<int>(fmt), static_cast<unsigned>(have));
            return false;
        }
    }
    return true;
}

// Pipelines, set layouts (from fsr3_bindings.inc), the descriptor ring and its uniform buffer.
bool ensure() {
    std::lock_guard lock(g_pmtx);
    VkDevice dev = g_vk->device();
    if (g_dev != dev) {
        g_dev = dev;
        g_ready = g_failed = false;
        g_sampler = VK_NULL_HANDLE;
        g_pool = VK_NULL_HANDLE;
        g_pipe_std_depth = VK_NULL_HANDLE;
        g_ubo = {};
        for (uint32_t p = 0; p < kPasses; ++p) {
            g_dsl[p] = VK_NULL_HANDLE;
            g_layout[p] = VK_NULL_HANDLE;
            g_pipe[p] = VK_NULL_HANDLE;
            g_uses[p].clear();
        }
        g_set_next.store(0, std::memory_order_relaxed);
    }
    if (g_ready) return true;
    if (g_failed) return false;
    g_failed = true;  // until everything below succeeds
    if (!device_supports()) return false;

    // Every binding of every pass must be one this file knows (a new AMD version may add some).
    for (const Binding& b : kBindings) {
        const Named* n = std::find_if(std::begin(kNames), std::end(kNames),
                                      [&](const Named& x) { return std::strcmp(x.name, b.name) == 0; });
        if (n == std::end(kNames)) {
            MLR_LOGE(kTag, "MTLFX FSR 3: pass %u binding %u '%s' is not mapped to a resource; the temporal scaler stays "
                     "ours", b.pass, b.binding, b.name);
            return false;
        }
        g_uses[b.pass].push_back({b.binding, b.kind, n->res});
    }

    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = VK_LOD_CLAMP_NONE;
    bool ok = vkCreateSampler(dev, &sci, nullptr, &g_sampler) == VK_SUCCESS;

    uint32_t counts[4]{};
    for (uint32_t p = 0; p < kPasses && ok; ++p) {
        VkDescriptorSetLayoutBinding lb[16]{};
        VkDescriptorBindingFlags bf[16]{};
        const uint32_t n = static_cast<uint32_t>(g_uses[p].size());
        if (n > 16) return false;
        for (uint32_t i = 0; i < n; ++i) {
            const Use& u = g_uses[p][i];
            lb[i] = {u.binding, vk_type(u.kind), 1, VK_SHADER_STAGE_COMPUTE_BIT,
                     u.kind == kSampler ? &g_sampler : nullptr};
            // Images change every frame in a ring slot that an older command buffer may still use: update-after-bind
            // (as ours and SGSR 2). The uniform buffer descriptors are written once and the sampler is immutable.
            bf[i] = (u.kind == kSampled || u.kind == kStorage) ? VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT : 0;
            ++counts[u.kind];
        }
        VkDescriptorSetLayoutBindingFlagsCreateInfo dbf{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
        dbf.bindingCount = n;
        dbf.pBindingFlags = bf;
        VkDescriptorSetLayoutCreateInfo dlci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        dlci.pNext = &dbf;
        dlci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
        dlci.bindingCount = n;
        dlci.pBindings = lb;
        ok = vkCreateDescriptorSetLayout(dev, &dlci, nullptr, &g_dsl[p]) == VK_SUCCESS;
        VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &g_dsl[p], 0, nullptr};
        ok = ok && vkCreatePipelineLayout(dev, &plci, nullptr, &g_layout[p]) == VK_SUCCESS;
    }

    // Specialization constant 0 of the callbacks: standard depth, flipped on load (one more prepare-inputs pipeline).
    const VkSpecializationMapEntry spec_entry{0, 0, sizeof(VkBool32)};
    const VkBool32 spec_values[2] = {VK_FALSE, VK_TRUE};
    VkSpecializationInfo spec[2] = {{1, &spec_entry, sizeof(VkBool32), &spec_values[0]},
                                    {1, &spec_entry, sizeof(VkBool32), &spec_values[1]}};
    VkShaderModule sm[kPasses]{};
    for (uint32_t p = 0; p < kPasses && ok; ++p) {
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = kSpvBytes[p];
        smci.pCode = kSpv[p];
        ok = vkCreateShaderModule(dev, &smci, nullptr, &sm[p]) == VK_SUCCESS;
    }
    if (ok) {
        VkComputePipelineCreateInfo cpci[kPasses + 1]{};
        for (uint32_t i = 0; i <= kPasses; ++i) {
            const uint32_t p = i < kPasses ? i : static_cast<uint32_t>(kPrepareInputs);
            cpci[i].sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
            cpci[i].stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT,
                             sm[p], "main", &spec[i < kPasses ? 0 : 1]};
            cpci[i].layout = g_layout[p];
        }
        VkPipeline pipes[kPasses + 1]{};
        ok = vkCreateComputePipelines(dev, g_vk->pipeline_cache(), kPasses + 1, cpci, nullptr, pipes) == VK_SUCCESS;
        for (uint32_t p = 0; p < kPasses; ++p) g_pipe[p] = pipes[p];
        g_pipe_std_depth = pipes[kPasses];
    }
    for (VkShaderModule m : sm) {
        if (m != VK_NULL_HANDLE) vkDestroyShaderModule(dev, m, nullptr);
    }

    if (ok) {
        VkDescriptorPoolSize ps[4];
        uint32_t nps = 0;
        for (uint32_t k = 0; k < 4; ++k) {
            if (counts[k]) ps[nps++] = {vk_type(static_cast<Kind>(k)), counts[k] * kSetRing};
        }
        VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpci.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
        dpci.maxSets = kPasses * kSetRing;
        dpci.poolSizeCount = nps;
        dpci.pPoolSizes = ps;
        ok = vkCreateDescriptorPool(dev, &dpci, nullptr, &g_pool) == VK_SUCCESS;
    }
    for (uint32_t p = 0; p < kPasses && ok; ++p) {
        VkDescriptorSetLayout layouts[kSetRing];
        for (VkDescriptorSetLayout& l : layouts) l = g_dsl[p];
        VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, g_pool, kSetRing, layouts};
        ok = vkAllocateDescriptorSets(dev, &dsai, g_sets[p]) == VK_SUCCESS;
    }
    ok = ok && g_vk->create_buffer(kSetRing * kSlotBytes, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                                   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, g_ubo) &&
         g_ubo.mapped != nullptr;
    if (ok) {
        // Each slot's sets point at that slot's uniform blocks for good; an encode only rewrites the blocks.
        std::vector<VkDescriptorBufferInfo> infos;
        std::vector<VkWriteDescriptorSet> writes;
        infos.reserve(kPasses * kSetRing * 2);
        for (uint32_t slot = 0; slot < kSetRing; ++slot) {
            for (uint32_t p = 0; p < kPasses; ++p) {
                for (const Use& u : g_uses[p]) {
                    if (u.kind != kUniform) continue;
                    const VkDeviceSize block = u.res == kCbMain ? 0 : (u.res == kCbSpd ? 1 : 2);
                    const VkDeviceSize size = u.res == kCbMain ? sizeof(Constants)
                                                               : (u.res == kCbSpd ? sizeof(SpdConstants) : sizeof(RcasConstants));
                    infos.push_back({g_ubo.buffer, slot * kSlotBytes + block * kBlock, size});
                    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                    w.dstSet = g_sets[p][slot];
                    w.dstBinding = u.binding;
                    w.descriptorCount = 1;
                    w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                    w.pBufferInfo = &infos.back();
                    writes.push_back(w);
                }
            }
        }
        vkUpdateDescriptorSets(dev, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
    }
    if (!ok) {
        MLR_LOGE(kTag, "MTLFX FSR 3: Vulkan pipeline / descriptor setup failed; the temporal scaler stays ours");
        return false;
    }
    g_failed = false;
    g_ready = true;
    size_t spv = 0;
    for (size_t b : kSpvBytes) spv += b;
    MLR_LOGI(kTag, "MTLFX FSR 3: %u-pass compute pipeline ready (%zu bytes of SPIR-V, %zu bindings)",
             static_cast<unsigned>(kPasses), spv, std::size(kBindings));
    return true;
}

// Hands every image and view of a state to the deferred release and frees it.
void release_state(State* st) {
    auto give = [](vk::VkAllocatedImage& img, std::initializer_list<VkImageView> extra) {
        if (img.image == VK_NULL_HANDLE) return;
        DeferredRelease d;
        d.ticket = make_retire_ticket();
        d.image = img.image;
        d.owner.memory = img.memory;
        d.owner.alloc_bytes = img.alloc_bytes;
        d.owner.suballoc = img.suballoc;
        if (img.view != VK_NULL_HANDLE) d.owner.views.push_back(img.view);
        for (VkImageView v : extra) {
            if (v != VK_NULL_HANDLE) d.owner.views.push_back(v);
        }
        std::lock_guard lock(g_release_mtx);
        g_releases.push_back(std::move(d));
    };
    for (int i = 0; i < 2; ++i) {
        give(st->accum[i].img, {});
        give(st->luma[i].img, {});
        give(st->luma_hist[i].img, {});
        give(st->upscaled[i].img, {});
    }
    for (Img* m : {&st->intermediate, &st->shading, &st->new_locks, &st->far_mip1, &st->spd_atomic, &st->reactive_masks,
                   &st->dil_depth, &st->dil_mv, &st->recon_depth, &st->no_mask, &st->def_exposure, &st->frame_info}) {
        give(m->img, {});
    }
    give(st->spd.img, {st->spd_mip[0], st->spd_mip[1], st->spd_mip[2], st->spd_mip[3], st->spd_mip[4], st->spd_mip[5]});
    give(st->out.img, {st->out_array});
    delete st;
}

// A replaced state may still be named by a command buffer that is being recorded: it waits four FSR 3 encodes.
void sweep() {
    const uint64_t e = g_epoch.fetch_add(1, std::memory_order_relaxed) + 1;
    std::lock_guard lock(g_rmtx);
    for (size_t i = 0; i < g_retired.size();) {
        if (g_retired[i].epoch + 4 <= e) {
            release_state(g_retired[i].st);
            g_retired[i] = g_retired.back();
            g_retired.pop_back();
        } else {
            ++i;
        }
    }
}

bool make(Img& m, uint32_t w, uint32_t h, VkFormat fmt, const char* what, uint32_t mips = 1) {
    const VkImageUsageFlags u = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (!g_vk->create_image(w, h, mips, 1, fmt, u, VK_IMAGE_ASPECT_COLOR_BIT, m.img)) {
        MLR_LOGE(kTag, "MTLFX FSR 3: %s image %ux%u (VkFormat %d) creation failed", what, w, h, static_cast<int>(fmt));
        m.img = {};
        return false;
    }
    m.img.current_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    return true;
}

// The scaler's state for images of rw x rh (render) and uw x uh (upscale); a new one when the sizes changed.
State* ensure_state(MlrMTLFXScaler* s, uint32_t rw, uint32_t rh, uint32_t uw, uint32_t uh) {
    if (s->fsr3 && s->fsr3->rw == rw && s->fsr3->rh == rh && s->fsr3->uw == uw && s->fsr3->uh == uh) return s->fsr3;
    if (s->fsr3) {
        MLR_LOGI(kTag, "MTLFX FSR 3: image size %ux%u -> %ux%u, output %ux%u -> %ux%u: new images, history restarts",
                 s->fsr3->rw, s->fsr3->rh, rw, rh, s->fsr3->uw, s->fsr3->uh, uw, uh);
        std::lock_guard lock(g_rmtx);
        g_retired.push_back({s->fsr3, g_epoch.load(std::memory_order_relaxed)});
        s->fsr3 = nullptr;
    }
    State* st = new State();
    st->rw = rw;
    st->rh = rh;
    st->uw = uw;
    st->uh = uh;
    const uint32_t hw = rw / 2, hh = rh / 2;
    uint32_t spd_mips = 1;
    while ((std::max(hw, hh) >> spd_mips) != 0) ++spd_mips;  // the full chain, as AMD's mipCount 0
    bool ok = true;
    for (int i = 0; i < 2 && ok; ++i) {
        ok = make(st->accum[i], rw, rh, VK_FORMAT_R8_UNORM, "accumulation") &&
             make(st->luma[i], rw, rh, VK_FORMAT_R16_SFLOAT, "luma") &&
             make(st->luma_hist[i], rw, rh, VK_FORMAT_R16G16B16A16_SFLOAT, "luma history") &&
             make(st->upscaled[i], uw, uh, VK_FORMAT_R16G16B16A16_SFLOAT, "internal upscaled");
    }
    ok = ok && make(st->intermediate, rw, rh, VK_FORMAT_R16_SFLOAT, "farthest depth / luma instability") &&
         make(st->shading, hw, hh, VK_FORMAT_R8_UNORM, "shading change") &&
         make(st->new_locks, uw, uh, VK_FORMAT_R8_UNORM, "new locks") &&
         make(st->spd, hw, hh, VK_FORMAT_R16G16_SFLOAT, "SPD mips", spd_mips) &&
         make(st->far_mip1, hw, hh, VK_FORMAT_R16_SFLOAT, "farthest depth mip 1") &&
         make(st->spd_atomic, 1, 1, VK_FORMAT_R32_UINT, "SPD counter") &&
         make(st->reactive_masks, rw, rh, VK_FORMAT_R8G8B8A8_UNORM, "dilated reactive masks") &&
         make(st->dil_depth, rw, rh, VK_FORMAT_R32_SFLOAT, "dilated depth") &&
         make(st->dil_mv, rw, rh, VK_FORMAT_R16G16_SFLOAT, "dilated motion") &&
         make(st->recon_depth, rw, rh, VK_FORMAT_R32_UINT, "reconstructed previous depth") &&
         make(st->no_mask, 1, 1, VK_FORMAT_R8_UNORM, "default reactivity") &&
         make(st->def_exposure, 1, 1, VK_FORMAT_R32G32_SFLOAT, "default exposure") &&
         make(st->frame_info, 1, 1, VK_FORMAT_R32G32B32A32_SFLOAT, "frame info") &&
         make(st->out, uw, uh, VK_FORMAT_R16G16B16A16_SFLOAT, "output");
    for (uint32_t m = 0; m < 6 && ok; ++m) {
        st->spd_mip[m] = create_2d_array_view(st->spd.img.image, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1,
                                              std::min(m, spd_mips - 1), 0, VK_IMAGE_VIEW_TYPE_2D);
        ok = st->spd_mip[m] != VK_NULL_HANDLE;
    }
    if (ok) {
        st->out_array = create_2d_array_view(st->out.img.image, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1);
        ok = st->out_array != VK_NULL_HANDLE;
    }
    if (!ok) {
        MLR_LOGE(kTag, "MTLFX FSR 3: images for %ux%u -> %ux%u not made; the temporal scaler stays ours", rw, rh, uw, uh);
        std::lock_guard lock(g_rmtx);
        g_retired.push_back({st, g_epoch.load(std::memory_order_relaxed)});
        return nullptr;
    }
    MLR_LOGI(kTag, "MTLFX FSR 3: images for render %ux%u, output %ux%u (SPD %ux%u, %u mips)", rw, rh, uw, uh, hw, hh,
             spd_mips);
    s->fsr3 = st;
    return st;
}

// IEEE half of a float (finite, normal range: the RCAS sharpness), for FsrRcasCon's packed value.
uint16_t to_half(float f) {
    uint32_t x;
    std::memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u;
    const int32_t e = static_cast<int32_t>((x >> 23) & 0xFF) - 127 + 15;
    if (e <= 0) return static_cast<uint16_t>(sign);
    if (e >= 31) return static_cast<uint16_t>(sign | 0x7C00u);
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(e) << 10) | ((x >> 13) & 0x3FFu));
}

// AMD's setupDeviceDepthToViewSpaceDepthParams with the assumed camera (see the head of this section). The shaders always
// see reversed depth (standard depth is flipped as it is loaded); reversed is taken as infinite, flipped standard as
// finite.
void depth_params(Constants& c, bool standard, uint32_t cw, uint32_t ch) {
    const float fmin = standard ? kFar : kNear;  // AMD swaps near / far for inverted depth
    const float fmax = kNear;
    const float q = fmax / (fmin - fmax);
    c.device_to_view[0] = -(standard ? q : std::numeric_limits<float>::epsilon());
    c.device_to_view[1] = standard ? q * fmin : fmax;
    const float aspect = static_cast<float>(cw) / static_cast<float>(ch);
    c.device_to_view[2] = kTanHalfFovX;           // 1 / (cot(fovY / 2) / aspect)
    c.device_to_view[3] = kTanHalfFovX / aspect;  // 1 / cot(fovY / 2)
    c.tan_half_fov = kTanHalfFovX;
}

// Records FSR 3.1 for a temporal scaler with motion vectors and depth. False = nothing recorded (see the log): the caller
// then tries SGSR 2 for this frame. want_nn (FSR 4): the network (nn::record) runs on FSR 3.1's result before it reaches
// the output; *nn_ran says whether it did (FSR 3.1 alone otherwise, the reason is in the log and nn::status()).
bool encode(MlrMTLFXScaler* s, MlrMTLCommandBuffer* cb, MlrMTLTexture* motion, MlrMTLTexture* depth, bool direct_out,
            uint32_t cw, uint32_t ch, uint32_t out_w, uint32_t out_h, bool want_nn = false, bool* nn_ran = nullptr) {
    if (nn_ran) *nn_ran = false;
    if (!depth || depth->array_view == VK_NULL_HANDLE || depth->width == 0 || depth->height == 0) return false;
    // The network works on st->out (RGBA16F, ours) in place, which is then blitted to the output: a storage output
    // texture is written that way as well, if it can be a blit destination.
    const bool out_storage = direct_out;
    if (want_nn && direct_out) {
        if (vk_format_features(s->output->vk_img.format) & VK_FORMAT_FEATURE_BLIT_DST_BIT) {
            direct_out = false;
        } else {
            ::machlator::gfx::nn::note_fallback("the game's output texture is a storage texture that cannot be a blit destination");
            want_nn = false;
        }
    }
    if (!ensure()) return false;
    sweep();
    // AMD's max sizes: the colour texture (the largest frame) and the output, rounded up so that the 8x8 / 16x16 groups
    // stay inside the images; at least 64 so that the SPD image has the six mips the passes write.
    const auto round16 = [](uint64_t v) { return static_cast<uint32_t>(std::max<uint64_t>(64, (v + 15) & ~uint64_t{15})); };
    State* st = ensure_state(s, round16(std::max<uint64_t>(s->color->width, cw)),
                             round16(std::max<uint64_t>(s->color->height, ch)), round16(out_w), round16(out_h));
    if (!st) return false;
    const bool reset = s->reset || !st->history || !st->cleared;
    const bool standard_depth = !s->depth_reversed;
    const bool auto_exposure = s->desc.auto_exposure;

    // --- constants (fsr3upscalerDispatch) ---
    Constants& c = st->c;
    std::memcpy(c.prev_jitter, c.jitter, sizeof(c.jitter));
    std::memcpy(c.prev_render, c.render, sizeof(c.render));
    std::memcpy(c.prev_upscale, c.upscale, sizeof(c.upscale));
    // MetalFX's jitter is the shift of the image, as FSR's: the same sign (see the SGSR 2 pass above).
    c.jitter[0] = s->jitter_x;
    c.jitter[1] = s->jitter_y;
    c.render[0] = static_cast<int32_t>(cw);
    c.render[1] = static_cast<int32_t>(ch);
    c.upscale[0] = static_cast<int32_t>(out_w);
    c.upscale[1] = static_cast<int32_t>(out_h);
    if (reset) {  // AMD starts these at 0; the same values keep the first frame's reprojection inside the images
        std::memcpy(c.prev_jitter, c.jitter, sizeof(c.jitter));
        std::memcpy(c.prev_render, c.render, sizeof(c.render));
        std::memcpy(c.prev_upscale, c.upscale, sizeof(c.upscale));
    }
    c.max_render[0] = static_cast<int32_t>(st->rw);
    c.max_render[1] = static_cast<int32_t>(st->rh);
    c.max_upscale[0] = static_cast<int32_t>(st->uw);
    c.max_upscale[1] = static_cast<int32_t>(st->uh);
    depth_params(c, standard_depth, cw, ch);
    c.meters_factor = 1.0f;
    c.downscale[0] = static_cast<float>(cw) / static_cast<float>(out_w);
    c.downscale[1] = static_cast<float>(ch) / static_cast<float>(out_h);
    const float pre = s->pre_exposure > 0.0f ? s->pre_exposure : 1.0f;
    c.delta_pre_exposure = st->pre_exposure > 0.0f ? pre / st->pre_exposure : 1.0f;
    st->pre_exposure = pre;
    // MetalFX's motionVectorScale takes a vector to input pixels (prev = cur + mv); FSR wants UV units, same direction.
    c.mv_scale[0] = s->mv_scale_x / static_cast<float>(cw);
    c.mv_scale[1] = s->mv_scale_y / static_cast<float>(ch);
    c.mv_jitter_cancel[0] = c.mv_jitter_cancel[1] = 0.0f;
    const float ratio = static_cast<float>(out_w) / static_cast<float>(cw);
    const float phases = static_cast<float>(static_cast<int32_t>(8.0f * ratio * ratio));  // ffxFsr3UpscalerGetJitterPhaseCount
    if (reset || c.jitter_phases == 0.0f) {
        c.jitter_phases = phases;
    } else if (phases > c.jitter_phases) {
        c.jitter_phases += 1.0f;
    } else if (phases < c.jitter_phases) {
        c.jitter_phases -= 1.0f;
    }
    const int64_t now = steady_now_ns();
    c.delta_time = st->last_ns ? std::clamp(static_cast<float>(now - st->last_ns) * 1e-9f, 0.0f, 1.0f) : 1.0f / 60.0f;
    st->last_ns = now;
    c.frame_index = reset ? 0.0f : c.frame_index + 1.0f;
    c.velocity_factor = 1.0f;  // fsr3upscalerCreate's defaults
    c.reactiveness_scale = 1.0f;
    c.shading_change_scale = 1.0f;
    c.accumulation_per_frame = 1.0f / 3.0f;
    c.min_disocclusion = -1.0f / 3.0f;

    // SPD over the render size (ffxSpdSetup with rectInfo 0, 0, w, h).
    SpdConstants spd{};
    const uint32_t spd_gx = (cw - 1) / 64 + 1, spd_gy = (ch - 1) / 64 + 1;
    spd.groups = spd_gx * spd_gy;
    spd.mips = std::min<uint32_t>(12, static_cast<uint32_t>(std::floor(std::log2(static_cast<float>(std::max(cw, ch))))));
    spd.render[0] = cw;
    spd.render[1] = ch;
    RcasConstants rcas{};
    const float sharp = std::exp2(-(2.0f - 2.0f * kSharpness));  // FsrRcasCon(-2 * sharpness + 2)
    std::memcpy(&rcas.con[0], &sharp, 4);
    rcas.con[1] = static_cast<uint32_t>(to_half(sharp)) | (static_cast<uint32_t>(to_half(sharp)) << 16);

    const uint64_t n = s->encodes++;
    g_stat_mtlfx_temporal.fetch_add(1, std::memory_order_relaxed);
    if (n < 4 || (n & 1023) == 0) {
        char cd[64], m[64], d[64], o[64];
        MLR_LOGI(kTag,
                 "MTLFX encode #%llu temporal FSR 3: color=%s depth=%s(rev=%d) motion=%s output=%s content=%ux%u out=%ux%u "
                 "jitter=(%.3f,%.3f) mvscale=(%.3f,%.3f) preExposure(game)=%.3f autoExposure=%d reset=%d write=%s",
                 static_cast<unsigned long long>(n), tex_desc(s->color, cd, sizeof(cd)), tex_desc(depth, d, sizeof(d)),
                 s->depth_reversed ? 1 : 0, tex_desc(motion, m, sizeof(m)), tex_desc(s->output, o, sizeof(o)), cw, ch,
                 out_w, out_h, s->jitter_x, s->jitter_y, s->mv_scale_x, s->mv_scale_y, s->pre_exposure,
                 auto_exposure ? 1 : 0, reset ? 1 : 0, direct_out ? "storage" : "blit");
    }

    // --- uniform blocks and image descriptors of this ring slot ---
    const uint32_t slot = g_set_next.fetch_add(1, std::memory_order_relaxed) % kSetRing;
    uint8_t* blocks = static_cast<uint8_t*>(g_ubo.mapped) + slot * kSlotBytes;
    std::memcpy(blocks, &c, sizeof(c));
    std::memcpy(blocks + kBlock, &spd, sizeof(spd));
    std::memcpy(blocks + 2 * kBlock, &rcas, sizeof(rcas));

    const uint32_t odd = st->frame & 1u;  // AMD: odd frames read the second halves and write the first
    const uint32_t rd = odd, wr = odd ^ 1u;
    const auto general = [](VkImageView v) { return VkDescriptorImageInfo{VK_NULL_HANDLE, v, VK_IMAGE_LAYOUT_GENERAL}; };
    const auto game = [](MlrMTLTexture* t) { return VkDescriptorImageInfo{VK_NULL_HANDLE, t->array_view, tex_home_layout(t)}; };
    VkDescriptorImageInfo res[kResCount]{};
    res[kColor] = game(s->color);
    res[kDepth] = game(depth);
    res[kMotion] = game(motion);
    res[kOutput] = general(direct_out ? s->output->storage_view : st->out_array);
    res[kExposure] = general(auto_exposure ? st->frame_info.img.view : st->def_exposure.img.view);
    res[kNoMask] = general(st->no_mask.img.view);
    res[kDilatedMv] = general(st->dil_mv.img.view);
    res[kDilatedDepth] = general(st->dil_depth.img.view);
    res[kReconDepth] = general(st->recon_depth.img.view);
    res[kIntermediate] = general(st->intermediate.img.view);
    res[kCurLuma] = general(st->luma[odd].img.view);
    res[kPrevLuma] = general(st->luma[odd ^ 1u].img.view);
    res[kSpdAtomic] = general(st->spd_atomic.img.view);
    res[kFrameInfo] = general(st->frame_info.img.view);
    res[kSpdMips] = general(st->spd.img.view);
    for (uint32_t m = 0; m < 6; ++m) res[kSpdMip0 + m] = general(st->spd_mip[m]);
    res[kFarMip1] = general(st->far_mip1.img.view);
    res[kShading] = general(st->shading.img.view);
    res[kAccumRead] = general(st->accum[rd].img.view);
    res[kAccumWrite] = general(st->accum[wr].img.view);
    res[kReactiveMasks] = general(st->reactive_masks.img.view);
    res[kNewLocks] = general(st->new_locks.img.view);
    res[kLumaHistRead] = general(st->luma_hist[rd].img.view);
    res[kLumaHistWrite] = general(st->luma_hist[wr].img.view);
    res[kUpscaledRead] = general(st->upscaled[rd].img.view);
    res[kUpscaledWrite] = general(st->upscaled[wr].img.view);
    VkWriteDescriptorSet writes[kPasses * 16]{};
    uint32_t nw = 0;
    for (uint32_t p = 0; p < kPasses; ++p) {
        for (const Use& u : g_uses[p]) {
            if (u.kind != kSampled && u.kind != kStorage) continue;
            VkWriteDescriptorSet& w = writes[nw++];
            w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w.dstSet = g_sets[p][slot];
            w.dstBinding = u.binding;
            w.descriptorCount = 1;
            w.descriptorType = vk_type(u.kind);
            w.pImageInfo = &res[u.res];
        }
    }
    vkUpdateDescriptorSets(g_vk->device(), nw, writes, 0, nullptr);

    // --- commands ---
    RecGuard rg(cb);
    upload_run_close_locked(cb);
    VkCommandBuffer cmd = cb->cmd;
    ScopedBarrierBatch bb(cmd);  // the transitions and the barrier before the clears: one call
    interp_to_home(cmd, s->color);
    interp_to_home(cmd, motion);
    interp_to_home(cmd, depth);
    if (out_storage) interp_to_home(cmd, s->output);  // also when FSR 4 blits into it (copy_to_output expects home)
    Img* const all[] = {&st->accum[0], &st->accum[1], &st->luma[0], &st->luma[1], &st->luma_hist[0], &st->luma_hist[1],
                        &st->upscaled[0], &st->upscaled[1], &st->intermediate, &st->shading, &st->new_locks, &st->spd,
                        &st->far_mip1, &st->spd_atomic, &st->reactive_masks, &st->dil_depth, &st->dil_mv,
                        &st->recon_depth, &st->no_mask, &st->def_exposure, &st->frame_info, &st->out};
    for (Img* m : all) {
        if (m->img.current_layout == VK_IMAGE_LAYOUT_GENERAL) continue;
        cmd_transition_image(cmd, m->img.image, VK_IMAGE_ASPECT_COLOR_BIT, m->img.mip_levels, 1, VK_IMAGE_LAYOUT_UNDEFINED,
                             VK_IMAGE_LAYOUT_GENERAL);
        m->img.current_layout = VK_IMAGE_LAYOUT_GENERAL;
    }
    // The clears AMD schedules (fsr3upscalerDispatch), after the previous FSR 3 frame's passes are done with them.
    VkMemoryBarrier war{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    war.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    war.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bb.flush(&war, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    const auto clear = [&](Img& m, float r, float g) {
        VkClearColorValue v{};
        v.float32[0] = r;
        v.float32[1] = g;  // uint images: 0.0f is all zero bits as well
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, m.img.mip_levels, 0, 1};
        vkCmdClearColorImage(cmd, m.img.image, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &range);
    };
    if (!st->cleared) {
        // AMD clears accumulation and luma on its first frame; the rest of its images start undefined on Vulkan, which
        // may hold NaN that a zero weight does not cancel, so they are cleared too. The 1x1 defaults are 0 (AMD's
        // init data: no reactivity, exposure 0 = 1).
        for (Img* m : all) clear(*m, 0.0f, 0.0f);
        st->cleared = true;
    }
    if (reset) {
        clear(st->accum[rd], 0.0f, 0.0f);
        clear(st->frame_info, -1.0f, 1.0f);  // AMD: exposure -1, log luma 1 = "no previous exposure"
    }
    clear(st->recon_depth, 0.0f, 0.0f);  // inverted depth: the farthest value, for the atomic max
    clear(st->spd_atomic, 0.0f, 0.0f);
    clear(st->spd, 0.0f, 0.0f);  // AMD clears the SPD mips every frame (never-written texels are read)

    // Earlier command-buffer writes (the game's inputs, the clears) before the first pass.
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT;
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);

    const uint32_t src_x = (cw + 7) / 8, src_y = (ch + 7) / 8;
    const uint32_t dst_x = (out_w + 7) / 8, dst_y = (out_h + 7) / 8;
    const uint32_t groups[kPasses][2] = {
        {src_x, src_y}, {spd_gx, spd_gy}, {spd_gx, spd_gy}, {(cw / 2 + 7) / 8, (ch / 2 + 7) / 8},
        {src_x, src_y}, {src_x, src_y},   {dst_x, dst_y},   {(out_w + 15) / 16, (out_h + 15) / 16},
    };
    for (uint32_t p = 0; p < kPasses; ++p) {
        if (p != 0) {
            VkMemoryBarrier pb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            pb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            pb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &pb,
                                 0, nullptr, 0, nullptr);
        }
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          p == kPrepareInputs && standard_depth ? g_pipe_std_depth : g_pipe[p]);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_layout[p], 0, 1, &g_sets[p][slot], 0, nullptr);
        vkCmdDispatch(cmd, groups[p][0], groups[p][1], 1);
    }

    // FSR 4: the network over FSR 3.1's result (its own barriers; nothing recorded when it cannot run).
    const bool ran = want_nn && ::machlator::gfx::nn::record(*g_vk, cmd, st->out.img.view, out_w, out_h);
    if (nn_ran) *nn_ran = ran;
    cb->compute_desc_bound = false;
    cb->pc_known = 0;
    if (!direct_out) copy_to_output(cmd, st->out.img.image, s->output, out_w, out_h);
    cenc_finish_dispatch(cmd);
    if (bc_wanted(cb)) {
        char d[96];
        std::snprintf(d, sizeof(d), "MetalFX temporal upscale FSR 3 %ux%u->%ux%u", cw, ch, out_w, out_h);
        breadcrumb(cb, cmd, d);
    }
    st->frame = (st->frame + 1) % 16;  // AMD's FSR3UPSCALER_MAX_QUEUED_FRAMES
    st->history = true;
    s->reset = false;
    return true;
}

}  // namespace fsr3

void encode(MlrMTLFXScaler* s, MlrMTLCommandBuffer* cb) {
    static std::atomic<uint32_t> s_err{0};
    auto fail = [&](const char* why) {
        if (s_err.fetch_add(1, std::memory_order_relaxed) < 16) {
            MLR_LOGE(kTag, "MTLFX encodeToCommandBuffer skipped (%s scaler, encode %llu): %s",
                     s->temporal ? "temporal" : "spatial", static_cast<unsigned long long>(s->encodes), why);
        }
    };
    if (!cb || cb->cmd == VK_NULL_HANDLE) return fail("no command buffer");
    if (!s->color || s->color->array_view == VK_NULL_HANDLE) return fail("no color texture (or color has no 2D view)");
    if (!s->output || s->output->vk_img.image == VK_NULL_HANDLE) return fail("no output texture");
    fg_snap::from_scaler(s, cb);  // the game's frame generation: this frame's depth / motion (before the RecGuard)
    if (!ensure_pipeline()) return fail("pipeline unavailable");
    const uint32_t out_w = static_cast<uint32_t>(s->output->width);
    const uint32_t out_h = static_cast<uint32_t>(s->output->height);

    const bool direct_out = s->output->storage && s->output->storage_view != VK_NULL_HANDLE;
    if (!direct_out && !(vk_format_features(s->output->vk_img.format) & VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
        return fail("output is neither a storage image nor a blit destination");
    }
    MlrMTLTexture* motion = s->temporal ? s->motion : nullptr;
    MlrMTLTexture* depth = s->temporal ? s->depth : nullptr;
    MlrMTLTexture* reactive = s->temporal ? s->reactive : nullptr;
    const bool use_motion = motion && motion->array_view != VK_NULL_HANDLE;
    const bool use_depth = use_motion && depth && depth->array_view != VK_NULL_HANDLE;
    const bool use_reactive = reactive && reactive->array_view != VK_NULL_HANDLE;

    const float cw = static_cast<float>(s->content_w ? s->content_w : (s->desc.in_w ? s->desc.in_w : s->color->width));
    const float chh = static_cast<float>(s->content_h ? s->content_h : (s->desc.in_h ? s->desc.in_h : s->color->height));
    if (s->temporal) {
        // The game's FSR 3 frame generation over this upscaler (the runner's hook, 0.1.247): the sizes FSR 3's own
        // upscaler pass would have stored for it.
        if (const MtlfxTemporalHook hook = g_temporal_hook.load(std::memory_order_acquire)) {
            hook(static_cast<uint32_t>(s->desc.in_w ? s->desc.in_w : s->color->width),
                 static_cast<uint32_t>(s->desc.in_h ? s->desc.in_h : s->color->height), static_cast<uint32_t>(cw),
                 static_cast<uint32_t>(chh), out_w, out_h);
        }
    }

    // The player's choice of implementation (set_mtlfx_upscaler). Each keeps its own history, valid only while it
    // runs without the other in between. A choice that cannot run for this scaler: SGSR 2 (it needs the motion vectors
    // alone, at either resolution), then the basic passes below.
    if (s->temporal) {
        const uint32_t impl = g_impl.load(std::memory_order_relaxed);
        if (impl != s->impl) {
            if (s->encodes != 0) {
                MLR_LOGI(kTag, "MTLFX temporal scaler (encode %llu): %s -> %s, history restarts",
                         static_cast<unsigned long long>(s->encodes), kImplNames[s->impl], kImplNames[impl]);
            }
            // FSR 3.1 <-> FSR 4: the same FSR 3.1 history goes on (the network works on its output only).
            const bool keep_fsr3 = is_fsr3_based(impl) && is_fsr3_based(s->impl);
            s->impl = impl;
            s->hist_valid = false;
            s->sg_hist_valid = false;
            if (s->fsr3 && !keep_fsr3) s->fsr3->history = false;
        }
        if (impl == kImplFsr4) {
            static std::atomic<uint64_t> s_nn_asked{0};
            if (s_nn_asked.fetch_add(1, std::memory_order_relaxed) == 0) {
                MLR_LOGI(kTag, "MTLFX FSR 4 chosen: FSR 3.1 upscales, the INT8 network (MLR_FSR4 lines) works on its "
                         "output; FSR 3.1 alone when the network cannot run");
            }
        }
        const auto frame_dim = [](float content, uint64_t tex) {
            return static_cast<uint32_t>(std::clamp<uint64_t>(static_cast<uint64_t>(content), 1, std::max<uint64_t>(tex, 1)));
        };
        const uint32_t icw = frame_dim(cw, s->color->width), ich = frame_dim(chh, s->color->height);
        // FSR 3 also needs depth, and reads the vectors at input resolution only (its LOW_RESOLUTION_MOTION_VECTORS
        // permutation): a motion texture of the output's size (SGSR 2's "full size" case) leaves it to SGSR 2.
        const bool mv_fullres = use_motion && motion->width == out_w && motion->height == out_h &&
                                motion->width != s->color->width;
        // Records the frame with one implementation; nullptr = done, else why it could not (nothing recorded).
        const auto run = [&](uint32_t which) -> const char* {
            const bool fsr = is_fsr3_based(which);
            if (!use_motion) return "the game set no motion texture";
            if (fsr && !use_depth) return "the game set no depth texture";
            if (fsr && mv_fullres) return "motion vectors at output resolution";
            bool nn_ran = false;
            if (!(fsr ? fsr3::encode(s, cb, motion, depth, direct_out, icw, ich, out_w, out_h, which == kImplFsr4, &nn_ran)
                      : sgsr2::encode(s, cb, motion, depth, direct_out, icw, ich, out_w, out_h))) {
                return "pipeline or images unavailable, see above";
            }
            s->hist_valid = false;
            if (fsr) s->sg_hist_valid = false;
            else if (s->fsr3) s->fsr3->history = false;
            // FSR 4 whose network could not run counts as FSR 3.1 (the panel then says FSR 4 is not possible).
            note_temporal(which == kImplFsr4 && !nn_ran ? kImplFsr3 : which, icw, ich, out_w, out_h);
            return nullptr;
        };
        const char* why = run(impl);
        if (!why) return;
        const bool sgsr2_runs = impl != kImplSgsr2 && run(kImplSgsr2) == nullptr;
        if (impl == kImplFsr4) {
            ::machlator::gfx::nn::note_fallback(
                (std::string("FSR 3.1 cannot run: ") + why + (sgsr2_runs ? "; SGSR 2 runs" : "; a basic upscaler runs")).c_str());
        }
        static std::atomic<uint32_t> s_fallback{0};
        if (s_fallback.fetch_add(1, std::memory_order_relaxed) < 8) {
            MLR_LOGW(kTag, "MTLFX %s chosen but not possible for a scaler of %ux%u -> %ux%u (%s): %s instead", kImplNames[impl],
                     icw, ich, out_w, out_h, why, kImplNames[sgsr2_runs ? kImplSgsr2 : kImplBasic]);
        }
        if (sgsr2_runs) return;
        s->sg_hist_valid = false;
        if (s->fsr3) s->fsr3->history = false;
    }
    sgsr2::sweep();  // retired history images of an earlier output size (ensure_history), as SGSR 2 / FSR 3.1 do
    if (!ensure_history(s, out_w, out_h)) return fail("history unavailable");
    const bool use_history = s->temporal && s->hist_valid && !s->reset;

    UpscalePush pc{};
    pc.content[0] = cw;
    pc.content[1] = chh;
    pc.color[0] = static_cast<float>(s->color->width);
    pc.color[1] = static_cast<float>(s->color->height);
    pc.motion[0] = use_motion ? static_cast<float>(motion->width) : 1.0f;
    pc.motion[1] = use_motion ? static_cast<float>(motion->height) : 1.0f;
    pc.depth[0] = use_depth ? static_cast<float>(depth->width) : 1.0f;
    pc.depth[1] = use_depth ? static_cast<float>(depth->height) : 1.0f;
    pc.reactive[0] = use_reactive ? static_cast<float>(reactive->width) : 1.0f;
    pc.reactive[1] = use_reactive ? static_cast<float>(reactive->height) : 1.0f;
    pc.out[0] = static_cast<float>(out_w);
    pc.out[1] = static_cast<float>(out_h);
    // The shader samples at (output position - jitter), so it takes the opposite of the image's shift (see the SGSR 2
    // pass above).
    pc.jitter[0] = -s->jitter_x;
    pc.jitter[1] = -s->jitter_y;
    pc.mscale[0] = s->mv_scale_x;
    pc.mscale[1] = s->mv_scale_y;
    pc.history_weight = use_history ? kHistoryWeight : 0.0f;
    pc.use_motion = use_motion ? 1.0f : 0.0f;
    pc.depth_mode = use_depth ? (s->depth_reversed ? 1.0f : -1.0f) : 0.0f;
    pc.use_reactive = use_reactive ? 1.0f : 0.0f;

    RcasPush rpc{};
    rpc.out[0] = static_cast<int32_t>(out_w);
    rpc.out[1] = static_cast<int32_t>(out_h);
    rpc.sharp = kRcasSharp;
    rpc.pad = 0.0f;

    const uint64_t n = s->encodes++;
    (s->temporal ? g_stat_mtlfx_temporal : g_stat_mtlfx_spatial).fetch_add(1, std::memory_order_relaxed);
    if (n < 4 || (n & 1023) == 0) {
        char c[64], m[64], d[64], r[64], o[64];
        MLR_LOGI(kTag,
                 "MTLFX encode #%llu %s: color=%s depth=%s(rev=%d) motion=%s reactive=%s output=%s "
                 "content=%.0fx%.0f in=%llux%llu out=%ux%u jitter=(%.3f,%.3f) mvscale=(%.3f,%.3f) "
                 "preExposure=%.3f reset=%d history=%d write=%s",
                 static_cast<unsigned long long>(n), s->temporal ? "temporal" : "spatial",
                 tex_desc(s->color, c, sizeof(c)), tex_desc(depth, d, sizeof(d)), s->depth_reversed ? 1 : 0,
                 tex_desc(motion, m, sizeof(m)), tex_desc(reactive, r, sizeof(r)), tex_desc(s->output, o, sizeof(o)),
                 cw, chh, static_cast<unsigned long long>(s->desc.in_w), static_cast<unsigned long long>(s->desc.in_h),
                 out_w, out_h, s->jitter_x, s->jitter_y, s->mv_scale_x, s->mv_scale_y, s->pre_exposure,
                 s->reset ? 1 : 0, use_history ? 1 : 0, direct_out ? "storage" : "blit");
    }

    const uint32_t slot = g_set_next.fetch_add(1, std::memory_order_relaxed) % kSetRing;
    VkDescriptorSet set1 = g_sets[slot];
    VkDescriptorSet set2 = g_rcas_sets[slot];
    const uint32_t rd = s->hist_cur;
    const uint32_t wr = rd ^ 1u;

    const VkDescriptorImageInfo color_ii{g_linear_sampler, s->color->array_view, tex_home_layout(s->color)};
    const VkDescriptorImageInfo color_near_ii{g_nearest_sampler, s->color->array_view, tex_home_layout(s->color)};
    VkDescriptorImageInfo ii1[6]{};
    ii1[0] = color_ii;
    ii1[1] = use_motion ? VkDescriptorImageInfo{g_nearest_sampler, motion->array_view, tex_home_layout(motion)} : color_near_ii;
    ii1[2] = use_depth ? VkDescriptorImageInfo{g_nearest_sampler, depth->array_view, tex_home_layout(depth)} : color_near_ii;
    ii1[3] = use_reactive ? VkDescriptorImageInfo{g_linear_sampler, reactive->array_view, tex_home_layout(reactive)} : color_ii;
    ii1[4] = {g_linear_sampler, s->hist_view[rd], VK_IMAGE_LAYOUT_GENERAL};
    ii1[5] = {VK_NULL_HANDLE, s->hist_view[wr], VK_IMAGE_LAYOUT_GENERAL};

    VkDescriptorImageInfo ii2[2]{};
    ii2[0] = {g_nearest_sampler, s->hist_view[wr], VK_IMAGE_LAYOUT_GENERAL};
    // When !direct_out, Pass 1 has already finished reading hist[rd], so Pass 2 sharpens into hist[rd] for the blit,
    // keeping hist[wr] unsharpened for next frame's temporal history.
    ii2[1] = {VK_NULL_HANDLE, direct_out ? s->output->storage_view : s->hist_view[rd], VK_IMAGE_LAYOUT_GENERAL};

    VkWriteDescriptorSet writes[8]{};
    for (uint32_t i = 0; i < 6; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = set1;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = i < 5 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[i].pImageInfo = &ii1[i];
    }
    for (uint32_t i = 0; i < 2; ++i) {
        writes[6 + i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[6 + i].dstSet = set2;
        writes[6 + i].dstBinding = i;
        writes[6 + i].descriptorCount = 1;
        writes[6 + i].descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[6 + i].pImageInfo = &ii2[i];
    }
    vkUpdateDescriptorSets(g_vk->device(), 8, writes, 0, nullptr);

    RecGuard rg(cb);
    upload_run_close_locked(cb);
    VkCommandBuffer cmd = cb->cmd;
    ScopedBarrierBatch bb(cmd);  // the transitions and the barrier before pass 1: one call
    interp_to_home(cmd, s->color);
    if (use_motion) interp_to_home(cmd, motion);
    if (use_depth) interp_to_home(cmd, depth);
    if (use_reactive) interp_to_home(cmd, reactive);
    if (direct_out) interp_to_home(cmd, s->output);
    for (int i = 0; i < 2; ++i) {
        if (s->hist[i].current_layout != VK_IMAGE_LAYOUT_GENERAL) {
            cmd_transition_image(cmd, s->hist[i].image, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, VK_IMAGE_LAYOUT_UNDEFINED,
                                 VK_IMAGE_LAYOUT_GENERAL);
            s->hist[i].current_layout = VK_IMAGE_LAYOUT_GENERAL;
        }
    }

    // Order earlier command-buffer writes before Pass 1.
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    bb.flush(&mb,
             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_HOST_BIT,
             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

    const uint32_t gx = (out_w + 7) / 8;
    const uint32_t gy = (out_h + 7) / 8;

    // Pass 1: Temporal / spatial upscale -> hist[wr].
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_layout, 0, 1, &set1, 0, nullptr);
    vkCmdPushConstants(cmd, g_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    vkCmdDispatch(cmd, gx, gy, 1);

    // Barrier between Pass 1 (writes hist[wr]) and Pass 2 (samples hist[wr]).
    VkMemoryBarrier mb_rcas{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb_rcas.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb_rcas.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1,
                         &mb_rcas, 0, nullptr, 0, nullptr);

    // Pass 2: HDR-safe RCAS sharpening -> output (or hist[rd] when !direct_out).
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_rcas_pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_rcas_layout, 0, 1, &set2, 0, nullptr);
    vkCmdPushConstants(cmd, g_rcas_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(rpc), &rpc);
    vkCmdDispatch(cmd, gx, gy, 1);

    cb->compute_desc_bound = false;
    cb->pc_known = 0;
    if (!direct_out) copy_to_output(cmd, s->hist[rd].image, s->output, out_w, out_h);
    cenc_finish_dispatch(cmd);
    // Its own unit in the GPU profile ("GPU top"): before, its time went to whatever the game recorded next. The span
    // starts at the game's previous breadcrumb, so with frame generation it includes the depth / motion snapshot.
    if (bc_wanted(cb)) {
        char d[96];
        std::snprintf(d, sizeof(d), "MetalFX %s %ux%u->%ux%u", s->temporal ? "temporal upscale" : "spatial upscale",
                      static_cast<unsigned>(cw), static_cast<unsigned>(chh), out_w, out_h);
        breadcrumb(cb, cmd, d);
    }
    s->hist_cur = wr;
    s->hist_valid = true;
    s->reset = false;
    if (s->temporal) note_temporal(kImplBasic, static_cast<uint32_t>(cw), static_cast<uint32_t>(chh), out_w, out_h);
}

}  // namespace mtlfx

void set_mtlfx_upscaler(uint32_t impl) {
    if (impl < mtlfx::kImplSgsr2 || impl > mtlfx::kImplFsr4) impl = mtlfx::kImplFsr3;
    const uint32_t prev = mtlfx::g_impl.exchange(impl, std::memory_order_relaxed);
    if (prev != impl) {
        MLR_LOGI(kTag, "MetalFX temporal upscaler: %s -> %s (from the next encode)", mtlfx::kImplNames[prev],
                 mtlfx::kImplNames[impl]);
    }
}

void set_mtlfx_temporal_hook(MtlfxTemporalHook hook) {
    mtlfx::g_temporal_hook.store(hook, std::memory_order_release);
}

void get_mtlfx_upscale_state(MtlfxUpscaleState& out) {
    const int64_t last = mtlfx::g_last_temporal_ns.load(std::memory_order_relaxed);
    const uint64_t v = mtlfx::g_last_sizes.load(std::memory_order_relaxed);
    out.chosen = mtlfx::g_impl.load(std::memory_order_relaxed);
    out.active = last != 0 && steady_now_ns() - last < 2'000'000'000LL;
    out.impl = mtlfx::g_last_impl.load(std::memory_order_relaxed);
    out.in_w = static_cast<uint32_t>(v >> 48) & 0xFFFF;
    out.in_h = static_cast<uint32_t>(v >> 32) & 0xFFFF;
    out.out_w = static_cast<uint32_t>(v >> 16) & 0xFFFF;
    out.out_h = static_cast<uint32_t>(v) & 0xFFFF;
}

// --- MetalFX Frame Interpolation (MTLFXFrameInterpolator) ----------------------------------------------------------
// The game's "MetalFX" frame generation (docs/metalfx_frame_interpolation.md). The game's present thread asks for one
// generated frame per rendered frame through ApplyMetalFXFrameInterpolation (0x103a83d84), which sets the textures
// and the per-frame values listed there and calls encodeToCommandBuffer:. Since stage 3 (0.1.159) the generated frame
// is the current frame reprojected to a camera halfway between the previous and the current one (camera_warp +
// shaders/mtlfx_interpolate.comp); a copy of the current frame when there is nothing to reproject (first frame, reset,
// camera cut, missing matrices or views).
struct MlrMTLFXFrameInterpolatorDescriptor : objc::ObjcObject {
    uint64_t color_fmt = 0, depth_fmt = 0, motion_fmt = 0, output_fmt = 0, ui_fmt = 0;
    uint64_t in_w = 0, in_h = 0, out_w = 0, out_h = 0;
    MlrMTLFXScaler* scaler = nullptr;  // setScaler: (temporal scaler); then the sizes come from it
};

struct MlrMTLFXFrameInterpolator : objc::ObjcObject {
    MlrMTLFXFrameInterpolatorDescriptor desc{};
    MlrMTLTexture* color = nullptr;
    MlrMTLTexture* prev_color = nullptr;
    MlrMTLTexture* depth = nullptr;
    MlrMTLTexture* motion = nullptr;
    MlrMTLTexture* output = nullptr;
    MlrMTLTexture* ui = nullptr;
    void* fence = nullptr;
    float delta_time = 0.0f, near_plane = 0.0f, far_plane = 0.0f, fov = 0.0f, aspect = 0.0f;
    float mv_scale_x = 1.0f, mv_scale_y = 1.0f, jitter_x = 0.0f, jitter_y = 0.0f;
    bool reset = false, depth_reversed = false, ui_composited = false;
    bool has_world_to_view = false, has_view_to_clip = false;
    float world_to_view[16]{}, view_to_clip[16]{};
    // The camera of the previous encode (both matrices were set): what the halfway camera is interpolated from.
    bool has_prev = false;
    float prev_world_to_view[16]{}, prev_view_to_clip[16]{};
    uint64_t id = 0;
    uint64_t encodes = 0;
    int64_t last_encode_ns = 0;
};

objc::ObjcClass* g_cls_fx_interp_desc = nullptr;
objc::ObjcClass* g_cls_fx_interp = nullptr;

namespace mtlfx {

// The interpolator's input (motion / depth) and output sizes: its own, or the bound scaler's.
uint64_t interp_in_w(const MlrMTLFXFrameInterpolator* f) {
    return f->desc.in_w ? f->desc.in_w : (f->desc.scaler ? f->desc.scaler->desc.in_w : 0);
}
uint64_t interp_in_h(const MlrMTLFXFrameInterpolator* f) {
    return f->desc.in_h ? f->desc.in_h : (f->desc.scaler ? f->desc.scaler->desc.in_h : 0);
}
uint64_t interp_out_w(const MlrMTLFXFrameInterpolator* f) {
    return f->desc.out_w ? f->desc.out_w : (f->desc.scaler ? f->desc.scaler->desc.out_w : 0);
}
uint64_t interp_out_h(const MlrMTLFXFrameInterpolator* f) {
    return f->desc.out_h ? f->desc.out_h : (f->desc.scaler ? f->desc.scaler->desc.out_h : 0);
}

// --- Stage 3: camera reprojection (shaders/mtlfx_interpolate.comp) -------------------------------------------------
constexpr uint32_t kInterpSpv[] = {
#include "shaders/mtlfx_interpolate.spv.inc"
};

struct InterpPush {
    float cur_to_mid[16];
    float cur_to_prev[16];
    float params[4];  // near plane, near-field distance (m), encode sRGB, reproject
    float sizes[4];   // output width, height
    float extra[4];   // weight of the previous frame's colour where the two agree (0.1.202); y, z, w unused (zw held
                      // the late camera's address until 0.1.235, when extrapolation and fg_late were removed)
};
static_assert(sizeof(InterpPush) == 176, "push constant block must match mtlfx_interpolate.comp");

// Closer than this (metres from the camera) a pixel is taken to move with the camera: the player's arms and weapon,
// a car's cockpit. Reprojecting them as world-fixed would swing them by half the camera's turn every other frame.
constexpr float kNearFieldM = 1.2f;
// Beyond these the two frames are not one continuous camera (a cut, a teleport, a loading screen): copy instead.
constexpr double kCutAngleDeg = 45.0;
constexpr double kCutMoveM = 8.0;

// Column-major 4x4 in double (simd_float4x4 order: m[column * 4 + row]); clip = M * v.
using Mat4d = std::array<double, 16>;

Mat4d mat4d_from(const float* f) {
    Mat4d m{};
    for (int i = 0; i < 16; ++i) m[i] = f[i];
    return m;
}

Mat4d mat4d_mul(const Mat4d& a, const Mat4d& b) {
    Mat4d r{};
    for (int c = 0; c < 4; ++c) {
        for (int i = 0; i < 4; ++i) {
            double s = 0.0;
            for (int k = 0; k < 4; ++k) s += a[k * 4 + i] * b[c * 4 + k];
            r[c * 4 + i] = s;
        }
    }
    return r;
}

// Gauss-Jordan with partial pivoting. False for a singular matrix.
bool mat4d_inverse(const Mat4d& m, Mat4d& out) {
    double a[4][8];
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            a[r][c] = m[c * 4 + r];
            a[r][c + 4] = r == c ? 1.0 : 0.0;
        }
    }
    for (int col = 0; col < 4; ++col) {
        int piv = col;
        for (int r = col + 1; r < 4; ++r) {
            if (std::fabs(a[r][col]) > std::fabs(a[piv][col])) piv = r;
        }
        if (std::fabs(a[piv][col]) < 1e-12) return false;
        if (piv != col) {
            for (int c = 0; c < 8; ++c) std::swap(a[piv][c], a[col][c]);
        }
        const double inv = 1.0 / a[col][col];
        for (int c = 0; c < 8; ++c) a[col][c] *= inv;
        for (int r = 0; r < 4; ++r) {
            if (r == col) continue;
            const double k = a[r][col];
            if (k == 0.0) continue;
            for (int c = 0; c < 8; ++c) a[r][c] -= k * a[col][c];
        }
    }
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) out[c * 4 + r] = a[r][c + 4];
    }
    return true;
}

struct CameraWarp {
    float cur_to_mid[16]{};
    float cur_to_prev[16]{};
    double angle_deg = 0.0;  // camera turn between the two frames
    double move_m = 0.0;     // camera movement between the two frames
    double prev_weight = 0.0;  // interpolation: how much of the previous frame's colour to blend in (= `back`)
    const char* why = nullptr;  // why there is no warp (camera_warp returned false)
};

// The target camera of the generated frame, between the previous and the current camera: rotation along the shortest
// arc (the view matrices are reflections, det -1, so the rotation is taken from R_cur * R_prev^T, which is a proper
// one), position and projection interpolated. `back` is how far back from the current camera towards the previous one
// the target lies (game_fg::interpolation_back: the time the frame is shown at; 0.5 = halfway). Then the two
// transforms the shader needs, from current NDC + depth. (Extrapolation - the current camera moved on - was removed in
// 0.1.235, runtime audit V6.)
bool camera_warp(const MlrMTLFXFrameInterpolator* f, CameraWarp& w, double back) {
    const Mat4d v_cur = mat4d_from(f->world_to_view), v_prev = mat4d_from(f->prev_world_to_view);
    const Mat4d p_cur = mat4d_from(f->view_to_clip), p_prev = mat4d_from(f->prev_view_to_clip);
    auto affine = [](const Mat4d& v) {
        return std::fabs(v[3]) < 1e-6 && std::fabs(v[7]) < 1e-6 && std::fabs(v[11]) < 1e-6 && std::fabs(v[15] - 1.0) < 1e-6;
    };
    if (!affine(v_cur) || !affine(v_prev)) {
        w.why = "view matrix is not affine";
        return false;
    }
    auto R = [](const Mat4d& v, int r, int c) { return v[c * 4 + r]; };
    // Camera positions: c = -R^T t.
    double c_cur[3], c_prev[3];
    for (int j = 0; j < 3; ++j) {
        c_cur[j] = -(R(v_cur, 0, j) * v_cur[12] + R(v_cur, 1, j) * v_cur[13] + R(v_cur, 2, j) * v_cur[14]);
        c_prev[j] = -(R(v_prev, 0, j) * v_prev[12] + R(v_prev, 1, j) * v_prev[13] + R(v_prev, 2, j) * v_prev[14]);
    }
    // D = R_cur * R_prev^T.
    double d[3][3];
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            d[i][j] = R(v_cur, i, 0) * R(v_prev, j, 0) + R(v_cur, i, 1) * R(v_prev, j, 1) + R(v_cur, i, 2) * R(v_prev, j, 2);
        }
    }
    const double det = d[0][0] * (d[1][1] * d[2][2] - d[1][2] * d[2][1]) - d[0][1] * (d[1][0] * d[2][2] - d[1][2] * d[2][0]) +
                       d[0][2] * (d[1][0] * d[2][1] - d[1][1] * d[2][0]);
    if (det < 0.5) {
        w.why = "camera rotation is not a rotation";
        return false;
    }
    const double tr = d[0][0] + d[1][1] + d[2][2];
    w.angle_deg = std::acos(std::clamp((tr - 1.0) * 0.5, -1.0, 1.0)) * 180.0 / 3.14159265358979323846;
    w.move_m = std::sqrt((c_cur[0] - c_prev[0]) * (c_cur[0] - c_prev[0]) + (c_cur[1] - c_prev[1]) * (c_cur[1] - c_prev[1]) +
                         (c_cur[2] - c_prev[2]) * (c_cur[2] - c_prev[2]));
    if (w.angle_deg > kCutAngleDeg || w.move_m > kCutMoveM) {
        w.why = "camera cut (too large a turn or move between the frames)";
        return false;
    }
    // Quaternion of D, then the half rotation H (H * H = D): normalize(identity + q) with q.w >= 0.
    double qw, qx, qy, qz;
    if (tr > 0.0) {
        const double s = std::sqrt(tr + 1.0) * 2.0;
        qw = 0.25 * s;
        qx = (d[2][1] - d[1][2]) / s;
        qy = (d[0][2] - d[2][0]) / s;
        qz = (d[1][0] - d[0][1]) / s;
    } else if (d[0][0] > d[1][1] && d[0][0] > d[2][2]) {
        const double s = std::sqrt(1.0 + d[0][0] - d[1][1] - d[2][2]) * 2.0;
        qw = (d[2][1] - d[1][2]) / s;
        qx = 0.25 * s;
        qy = (d[0][1] + d[1][0]) / s;
        qz = (d[0][2] + d[2][0]) / s;
    } else if (d[1][1] > d[2][2]) {
        const double s = std::sqrt(1.0 + d[1][1] - d[0][0] - d[2][2]) * 2.0;
        qw = (d[0][2] - d[2][0]) / s;
        qx = (d[0][1] + d[1][0]) / s;
        qy = 0.25 * s;
        qz = (d[1][2] + d[2][1]) / s;
    } else {
        const double s = std::sqrt(1.0 + d[2][2] - d[0][0] - d[1][1]) * 2.0;
        qw = (d[1][0] - d[0][1]) / s;
        qx = (d[0][2] + d[2][0]) / s;
        qy = (d[1][2] + d[2][1]) / s;
        qz = 0.25 * s;
    }
    if (qw < 0.0) {
        qw = -qw;
        qx = -qx;
        qy = -qy;
        qz = -qz;
    }
    // H = the rotation D scaled by t about the same axis: the share from the previous camera (1 - back).
    const double from_prev = std::clamp(1.0 - back, 0.0, 1.0);
    const double t = from_prev;
    w.prev_weight = std::clamp(back, 0.0, 1.0);
    {
        const double half = std::acos(std::clamp(qw, -1.0, 1.0));  // half the turn angle
        const double s = std::sin(half);
        if (s < 1e-9) {
            qw = 1.0;
            qx = qy = qz = 0.0;
        } else {
            const double k = std::sin(t * half) / s;
            qw = std::cos(t * half);
            qx *= k;
            qy *= k;
            qz *= k;
        }
    }
    const double h[3][3] = {
        {1.0 - 2.0 * (qy * qy + qz * qz), 2.0 * (qx * qy - qz * qw), 2.0 * (qx * qz + qy * qw)},
        {2.0 * (qx * qy + qz * qw), 1.0 - 2.0 * (qx * qx + qz * qz), 2.0 * (qy * qz - qx * qw)},
        {2.0 * (qx * qz - qy * qw), 2.0 * (qy * qz + qx * qw), 1.0 - 2.0 * (qx * qx + qy * qy)},
    };
    // Target view = [H * R_prev | -(H * R_prev) * c_target].
    Mat4d v_mid{};
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            v_mid[j * 4 + i] = h[i][0] * R(v_prev, 0, j) + h[i][1] * R(v_prev, 1, j) + h[i][2] * R(v_prev, 2, j);
        }
    }
    double c_mid[3];
    for (int j = 0; j < 3; ++j) c_mid[j] = c_prev[j] + from_prev * (c_cur[j] - c_prev[j]);
    for (int i = 0; i < 3; ++i) {
        v_mid[12 + i] = -(v_mid[0 * 4 + i] * c_mid[0] + v_mid[1 * 4 + i] * c_mid[1] + v_mid[2 * 4 + i] * c_mid[2]);
    }
    v_mid[15] = 1.0;
    Mat4d p_mid{};
    for (int i = 0; i < 16; ++i) p_mid[i] = p_prev[i] + from_prev * (p_cur[i] - p_prev[i]);

    Mat4d v_cur_inv{}, p_cur_inv{};
    if (!mat4d_inverse(v_cur, v_cur_inv) || !mat4d_inverse(p_cur, p_cur_inv)) {
        w.why = "camera matrix is not invertible";
        return false;
    }
    const Mat4d cur_to_world = mat4d_mul(v_cur_inv, p_cur_inv);
    const Mat4d to_mid = mat4d_mul(mat4d_mul(p_mid, v_mid), cur_to_world);
    const Mat4d to_prev = mat4d_mul(mat4d_mul(p_prev, v_prev), cur_to_world);
    for (int i = 0; i < 16; ++i) {
        w.cur_to_mid[i] = static_cast<float>(to_mid[i]);
        w.cur_to_prev[i] = static_cast<float>(to_prev[i]);
    }
    return true;
}

// Compute pipeline of the reprojection: 3 sampled images + 1 storage image, descriptor sets reused round-robin with
// UPDATE_AFTER_BIND like the scaler's.
std::mutex g_fi_mtx;
VkDevice g_fi_dev = VK_NULL_HANDLE;
bool g_fi_ready = false, g_fi_failed = false;
VkSampler g_fi_linear = VK_NULL_HANDLE, g_fi_nearest = VK_NULL_HANDLE;
VkDescriptorSetLayout g_fi_dsl = VK_NULL_HANDLE;
VkPipelineLayout g_fi_layout = VK_NULL_HANDLE;
VkPipeline g_fi_pipe = VK_NULL_HANDLE;
VkDescriptorPool g_fi_pool = VK_NULL_HANDLE;
VkDescriptorSet g_fi_sets[kSetRing]{};
std::atomic<uint32_t> g_fi_set_next{0};

bool ensure_interp_pipeline() {
    std::lock_guard lock(g_fi_mtx);
    if (!g_vk || g_vk->device() == VK_NULL_HANDLE) return false;
    VkDevice dev = g_vk->device();
    if (g_fi_dev != dev) {
        g_fi_dev = dev;
        g_fi_ready = g_fi_failed = false;
        g_fi_linear = g_fi_nearest = VK_NULL_HANDLE;
        g_fi_dsl = VK_NULL_HANDLE;
        g_fi_layout = VK_NULL_HANDLE;
        g_fi_pipe = VK_NULL_HANDLE;
        g_fi_pool = VK_NULL_HANDLE;
    }
    if (g_fi_ready) return true;
    if (g_fi_failed) return false;
    g_fi_failed = true;  // until everything below succeeds
    {
        VkPhysicalDeviceProperties pdp{};
        vkGetPhysicalDeviceProperties(g_vk->physical_device(), &pdp);
        if (pdp.limits.maxPushConstantsSize < sizeof(InterpPush)) {
            MLR_LOGE(kTag, "MTLFX frame interpolation: maxPushConstantsSize %u < %zu; generated frames stay copies",
                     pdp.limits.maxPushConstantsSize, sizeof(InterpPush));
            return false;
        }
    }
    auto make_sampler = [&](VkFilter flt, VkSampler& out) {
        VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sci.magFilter = flt;
        sci.minFilter = flt;
        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.maxLod = 0.0f;
        return vkCreateSampler(dev, &sci, nullptr, &out) == VK_SUCCESS;
    };
    bool ok = make_sampler(VK_FILTER_LINEAR, g_fi_linear) && make_sampler(VK_FILTER_NEAREST, g_fi_nearest);
    VkShaderModule sm = VK_NULL_HANDLE;
    if (ok) {
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = sizeof(kInterpSpv);
        smci.pCode = kInterpSpv;
        ok = vkCreateShaderModule(dev, &smci, nullptr, &sm) == VK_SUCCESS;
    }
    if (ok) {
        VkDescriptorSetLayoutBinding b[4]{};
        VkDescriptorBindingFlags bf[4]{};
        for (uint32_t i = 0; i < 4; ++i) {
            b[i] = {i, i < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1,
                    VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
            bf[i] = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
        }
        VkDescriptorSetLayoutBindingFlagsCreateInfo dbf{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
        dbf.bindingCount = 4;
        dbf.pBindingFlags = bf;
        VkDescriptorSetLayoutCreateInfo dlci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        dlci.pNext = &dbf;
        dlci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
        dlci.bindingCount = 4;
        dlci.pBindings = b;
        ok = vkCreateDescriptorSetLayout(dev, &dlci, nullptr, &g_fi_dsl) == VK_SUCCESS;
    }
    if (ok) {
        VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(InterpPush)};
        VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &g_fi_dsl, 1, &pcr};
        ok = vkCreatePipelineLayout(dev, &plci, nullptr, &g_fi_layout) == VK_SUCCESS;
    }
    if (ok) {
        VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm,
                      "main", nullptr};
        cpci.layout = g_fi_layout;
        ok = vkCreateComputePipelines(dev, g_vk->pipeline_cache(), 1, &cpci, nullptr, &g_fi_pipe) == VK_SUCCESS;
    }
    if (sm != VK_NULL_HANDLE) vkDestroyShaderModule(dev, sm, nullptr);
    if (ok) {
        const VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3 * kSetRing},
                                            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kSetRing}};
        VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpci.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
        dpci.maxSets = kSetRing;
        dpci.poolSizeCount = 2;
        dpci.pPoolSizes = ps;
        ok = vkCreateDescriptorPool(dev, &dpci, nullptr, &g_fi_pool) == VK_SUCCESS;
    }
    if (ok) {
        VkDescriptorSetLayout layouts[kSetRing];
        for (auto& l : layouts) l = g_fi_dsl;
        VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, g_fi_pool, kSetRing, layouts};
        ok = vkAllocateDescriptorSets(dev, &dsai, g_fi_sets) == VK_SUCCESS;
    }
    if (!ok) {
        MLR_LOGE(kTag, "MTLFX frame interpolation: Vulkan pipeline setup failed; generated frames stay copies");
        return false;
    }
    g_fi_failed = false;
    g_fi_ready = true;
    MLR_LOGI(kTag, "MTLFX frame interpolation: camera reprojection pipeline ready (near field %.1f m, cut at %.0f deg / "
             "%.0f m)", static_cast<double>(kNearFieldM), kCutAngleDeg, kCutMoveM);
    return true;
}

// --- Game frame generation: snapshots, motion vectors, LSFG (0.1.201; docs/metalfx_frame_interpolation.md, s. 9) --
// Pipelines of the depth / motion snapshot (fg_snap) and of the motion-vector generator (scatter + gather). One
// descriptor set layout for the three: bindings 0-3 sampled images (with a sampler), 4-7 storage images; each shader
// uses some of them, and only those are written. Four vec4 of push constants.
namespace fgen {

constexpr uint32_t kSnapSpv[] = {
#include "shaders/mtlfx_fg_snapshot.spv.inc"
};
constexpr uint32_t kScatterSpv[] = {
#include "shaders/mtlfx_fg_scatter.spv.inc"
};
constexpr uint32_t kGatherSpv[] = {
#include "shaders/mtlfx_fg_gather.spv.inc"
};

struct Push {
    float p[16]{};
};
static_assert(sizeof(Push) == 64, "push constant block must match the mtlfx_fg_*.comp shaders");

enum Pipe : uint32_t { kSnap = 0, kScatter = 1, kGather = 2, kPipes = 3 };

std::mutex g_mtx;
VkDevice g_dev = VK_NULL_HANDLE;
bool g_ready = false, g_failed = false;
VkDescriptorSetLayout g_dsl = VK_NULL_HANDLE;
VkPipelineLayout g_layout = VK_NULL_HANDLE;
VkPipeline g_pipe[kPipes]{};
VkDescriptorPool g_pool = VK_NULL_HANDLE;
VkDescriptorSet g_sets[kPipes][kSetRing]{};
std::atomic<uint32_t> g_set_next[kPipes]{};

bool ensure() {
    if (!ensure_interp_pipeline()) return false;  // its samplers (g_fi_linear / g_fi_nearest)
    std::lock_guard lock(g_mtx);
    VkDevice dev = g_vk->device();
    if (g_dev != dev) {
        g_dev = dev;
        g_ready = g_failed = false;
        g_dsl = VK_NULL_HANDLE;
        g_layout = VK_NULL_HANDLE;
        g_pool = VK_NULL_HANDLE;
        for (VkPipeline& p : g_pipe) p = VK_NULL_HANDLE;
    }
    if (g_ready) return true;
    if (g_failed) return false;
    g_failed = true;  // until everything below succeeds
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    const VkFormatFeatureFlags f32 = vk_format_features(VK_FORMAT_R32_SFLOAT);
    const VkFormatFeatureFlags u32 = vk_format_features(VK_FORMAT_R32_UINT);
    if ((f32 & need) != need || (u32 & need) != need || !(u32 & VK_FORMAT_FEATURE_STORAGE_IMAGE_ATOMIC_BIT)) {
        MLR_LOGE(kTag, "Game frame generation: R32_SFLOAT / R32_UINT lack storage, sampling or atomics (features 0x%x / "
                 "0x%x): no depth / motion snapshots, no motion-vector generator", static_cast<unsigned>(f32),
                 static_cast<unsigned>(u32));
        return false;
    }
    VkDescriptorSetLayoutBinding b[8]{};
    VkDescriptorBindingFlags bf[8]{};
    for (uint32_t i = 0; i < 8; ++i) {
        b[i] = {i, i < 4 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1,
                VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        bf[i] = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
    }
    VkDescriptorSetLayoutBindingFlagsCreateInfo dbf{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
    dbf.bindingCount = 8;
    dbf.pBindingFlags = bf;
    VkDescriptorSetLayoutCreateInfo dlci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dlci.pNext = &dbf;
    dlci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
    dlci.bindingCount = 8;
    dlci.pBindings = b;
    bool ok = vkCreateDescriptorSetLayout(dev, &dlci, nullptr, &g_dsl) == VK_SUCCESS;
    if (ok) {
        VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
        VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &g_dsl, 1, &pcr};
        ok = vkCreatePipelineLayout(dev, &plci, nullptr, &g_layout) == VK_SUCCESS;
    }
    VkShaderModule sm[kPipes]{};
    if (ok) {
        const uint32_t* code[kPipes] = {kSnapSpv, kScatterSpv, kGatherSpv};
        const size_t size[kPipes] = {sizeof(kSnapSpv), sizeof(kScatterSpv), sizeof(kGatherSpv)};
        for (uint32_t i = 0; i < kPipes && ok; ++i) {
            VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            smci.codeSize = size[i];
            smci.pCode = code[i];
            ok = vkCreateShaderModule(dev, &smci, nullptr, &sm[i]) == VK_SUCCESS;
        }
    }
    if (ok) {
        VkComputePipelineCreateInfo cpci[kPipes]{};
        for (uint32_t i = 0; i < kPipes; ++i) {
            cpci[i].sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
            cpci[i].stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT,
                             sm[i], "main", nullptr};
            cpci[i].layout = g_layout;
        }
        ok = vkCreateComputePipelines(dev, g_vk->pipeline_cache(), kPipes, cpci, nullptr, g_pipe) == VK_SUCCESS;
    }
    for (VkShaderModule m : sm) {
        if (m != VK_NULL_HANDLE) vkDestroyShaderModule(dev, m, nullptr);
    }
    if (ok) {
        const VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4 * kPipes * kSetRing},
                                            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 4 * kPipes * kSetRing}};
        VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpci.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
        dpci.maxSets = kPipes * kSetRing;
        dpci.poolSizeCount = 2;
        dpci.pPoolSizes = ps;
        ok = vkCreateDescriptorPool(dev, &dpci, nullptr, &g_pool) == VK_SUCCESS;
    }
    for (uint32_t i = 0; i < kPipes && ok; ++i) {
        VkDescriptorSetLayout layouts[kSetRing];
        for (VkDescriptorSetLayout& l : layouts) l = g_dsl;
        VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, g_pool, kSetRing, layouts};
        ok = vkAllocateDescriptorSets(dev, &dsai, g_sets[i]) == VK_SUCCESS;
    }
    if (!ok) {
        MLR_LOGE(kTag, "Game frame generation: Vulkan pipeline setup of the snapshot / motion-vector passes failed");
        return false;
    }
    g_failed = false;
    g_ready = true;
    MLR_LOGI(kTag, "Game frame generation: depth / motion snapshot and motion-vector (scatter + gather) pipelines ready");
    return true;
}

// The next descriptor set of pipeline `p` with `n` bindings written (the ones its shader uses).
VkDescriptorSet write_set(Pipe p, const uint32_t* binding, const VkDescriptorImageInfo* ii, uint32_t n) {
    VkDescriptorSet set = g_sets[p][g_set_next[p].fetch_add(1, std::memory_order_relaxed) % kSetRing];
    VkWriteDescriptorSet wr[8]{};
    for (uint32_t i = 0; i < n && i < 8; ++i) {
        wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wr[i].dstSet = set;
        wr[i].dstBinding = binding[i];
        wr[i].descriptorCount = 1;
        wr[i].descriptorType = binding[i] < 4 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        wr[i].pImageInfo = &ii[i];
    }
    vkUpdateDescriptorSets(g_vk->device(), std::min(n, 8u), wr, 0, nullptr);
    return set;
}

void dispatch(VkCommandBuffer cmd, Pipe p, VkDescriptorSet set, const Push& pc, uint32_t w, uint32_t h) {
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_pipe[p]);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_layout, 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(cmd, g_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    vkCmdDispatch(cmd, (w + 7) / 8, (h + 7) / 8, 1);
}

// An image of ours goes once the command buffers submitted so far are done (the runtime's deferred release).
void release_image(vk::VkAllocatedImage& img, VkImageView extra_view) {
    if (img.image == VK_NULL_HANDLE) return;
    DeferredRelease d;
    d.ticket = make_retire_ticket();
    d.image = img.image;
    d.owner.memory = img.memory;
    d.owner.alloc_bytes = img.alloc_bytes;
    d.owner.suballoc = img.suballoc;
    if (img.view != VK_NULL_HANDLE) d.owner.views.push_back(img.view);
    if (extra_view != VK_NULL_HANDLE) d.owner.views.push_back(extra_view);
    {
        std::lock_guard lock(g_release_mtx);
        g_releases.push_back(std::move(d));
    }
    img = {};
}

// An image of ours (layout UNDEFINED) and, unless array_view is null, a 2D-array view of it for the shaders.
bool make_image(uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage, vk::VkAllocatedImage& img,
                VkImageView* array_view, const char* what) {
    if (!g_vk->create_image(w, h, 1, 1, fmt, usage, VK_IMAGE_ASPECT_COLOR_BIT, img)) {
        MLR_LOGE(kTag, "Game frame generation: %s image %ux%u (VkFormat %d) creation failed", what, w, h,
                 static_cast<int>(fmt));
        img = {};
        return false;
    }
    img.current_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (array_view) {
        *array_view = create_2d_array_view(img.image, fmt, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1);
        if (*array_view == VK_NULL_HANDLE) {
            MLR_LOGE(kTag, "Game frame generation: %s view creation failed", what);
            release_image(img, VK_NULL_HANDLE);
            return false;
        }
    }
    return true;
}

}  // namespace fgen

// AMD FSR 3.1 frame generation (metal_runtime_mtlfx_fsrfg.inl, included below fg_hist): what the snapshots need of it.
namespace fsrfg {
bool present_on();      // the present path makes its frames with FSR
bool prepare_wanted();  // someone will read the frame's depth / motion as FSR's prepared set
bool prepare_locked(MlrMTLCommandBuffer* cb, uint32_t ring, uint64_t seq, MlrMTLTexture* depth, MlrMTLTexture* motion,
                    uint32_t cw, uint32_t ch, float mx, float my, bool reversed, uint32_t dw, uint32_t dh);
}  // namespace fsrfg

namespace fg_snap {

// Images replaced by larger ones go to the deferred release four frames later (caller holds g_mtx).
void bury_locked(vk::VkAllocatedImage& img, VkImageView& view) {
    if (img.image != VK_NULL_HANDLE) g_retired.push_back({img, view, g_epoch.load(std::memory_order_relaxed)});
    img = {};
    view = VK_NULL_HANDLE;
}

// Without an interpolator running (FSR at present alone) the count of its encodes stands still and nothing of ours is
// being recorded with these images: they go at once (the release itself waits for the GPU).
void sweep_locked() {
    if (g_retired.empty()) return;
    const uint64_t e = g_epoch.load(std::memory_order_relaxed);
    const bool idle = !active();
    for (size_t i = 0; i < g_retired.size();) {
        if (idle || g_retired[i].epoch + 4 <= e) {
            fgen::release_image(g_retired[i].img, g_retired[i].view);
            g_retired[i] = g_retired.back();
            g_retired.pop_back();
        } else {
            ++i;
        }
    }
}

// The ring slot's images, at least w x h (grow only: dynamic resolution changes the content, not the textures).
bool ensure_slot_locked(Slot& s, uint32_t w, uint32_t h) {
    if (s.depth.image != VK_NULL_HANDLE && s.mv.image != VK_NULL_HANDLE && s.w >= w && s.h >= h) return true;
    const uint32_t nw = std::max(w, s.w), nh = std::max(h, s.h);
    bury_locked(s.depth, s.depth_view);
    bury_locked(s.mv, s.mv_view);
    s.w = s.h = 0;
    s.seq = 0;
    const VkImageUsageFlags u = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (!fgen::make_image(nw, nh, VK_FORMAT_R32_SFLOAT, u, s.depth, &s.depth_view, "depth snapshot")) return false;
    if (!fgen::make_image(nw, nh, VK_FORMAT_R32_UINT, u, s.mv, &s.mv_view, "motion snapshot")) {
        bury_locked(s.depth, s.depth_view);
        return false;
    }
    s.w = nw;
    s.h = nh;
    MLR_LOGI(kTag, "Game frame generation: depth / motion snapshot images %ux%u (ring of %d)", nw, nh, kRing);
    return true;
}

// Copies `depth` (and `motion`) into the next ring slot, in `cb` (caller holds g_mtx and no RecGuard).
// mx / my: motion value -> content UV. show_w x show_h: the size the frame is shown at (0: not known), for FSR's
// prepared set of the same slot (fsrfg::prepare_locked), made when FSR frame generation is chosen and the frame has
// vectors. copies: the snapshot images are read by someone (the game's interpolator runs); without them only FSR's
// prepared set is made, which reads the game's textures itself (the copy was 1 wasted pass per frame until 2026-12-10).
bool record_locked(MlrMTLCommandBuffer* cb, MlrMTLTexture* depth, MlrMTLTexture* motion, uint32_t cw, uint32_t ch,
                   float mx, float my, bool reversed, const void* owner, uint64_t index, uint32_t show_w = 0,
                   uint32_t show_h = 0, bool copies = true) {
    static std::atomic<uint32_t> s_err{0};
    auto fail = [&](const char* why) {
        game_fg::g_snap_failed.fetch_add(1, std::memory_order_relaxed);
        if (s_err.fetch_add(1, std::memory_order_relaxed) < 8) {
            MLR_LOGW(kTag, "Game frame generation: no depth / motion snapshot (%s): the live textures are read", why);
        }
        return false;
    };
    if (!cb || cb->cmd == VK_NULL_HANDLE) return fail("no command buffer");
    if (!depth || depth->array_view == VK_NULL_HANDLE || depth->width == 0 || depth->height == 0) {
        return fail("the depth texture has no sampling view");
    }
    const bool has_mv = motion && motion != depth && motion->array_view != VK_NULL_HANDLE && motion->width > 0 &&
                        motion->height > 0;
    sweep_locked();
    const uint32_t dw = static_cast<uint32_t>(depth->width), dh = static_cast<uint32_t>(depth->height);
    cw = std::clamp<uint32_t>(cw, 1, dw);
    ch = std::clamp<uint32_t>(ch, 1, dh);
    Slot& s = g_ring[(g_seq + 1) % kRing];
    if (!copies) {
        if (!has_mv || !fsrfg::prepare_wanted()) return false;
        s.seq = 0;  // the slot holds no snapshot (fg_snap::lookup passes it over)
        ++g_seq;
        return fsrfg::prepare_locked(cb, static_cast<uint32_t>(g_seq % kRing), g_seq, depth, motion, cw, ch, mx, my,
                                     reversed, show_w, show_h);
    }
    if (!fgen::ensure()) return fail("pipelines unavailable");
    if (!ensure_slot_locked(s, cw, ch)) return fail("snapshot images unavailable");

    fgen::Push pc;
    pc.p[0] = static_cast<float>(cw);
    pc.p[1] = static_cast<float>(ch);
    pc.p[2] = has_mv ? static_cast<float>(motion->width) / static_cast<float>(dw) : 1.0f;
    pc.p[3] = has_mv ? static_cast<float>(motion->height) / static_cast<float>(dh) : 1.0f;
    pc.p[4] = mx;
    pc.p[5] = my;
    pc.p[6] = has_mv ? 1.0f : 0.0f;
    MlrMTLTexture* mtex = has_mv ? motion : depth;
    const uint32_t bind[4] = {0, 1, 4, 5};
    const VkDescriptorImageInfo ii[4] = {
        {g_fi_nearest, depth->array_view, tex_home_layout(depth)},
        {g_fi_nearest, mtex->array_view, tex_home_layout(mtex)},
        {VK_NULL_HANDLE, s.depth_view, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, s.mv_view, VK_IMAGE_LAYOUT_GENERAL},
    };
    const VkDescriptorSet set = fgen::write_set(fgen::kSnap, bind, ii, 4);
    {
        RecGuard rg(cb);
        flush_compute_writes_locked(cb);
        VkCommandBuffer cmd = cb->cmd;
        interp_to_home(cmd, depth);
        if (has_mv) interp_to_home(cmd, motion);
        // The slot's old contents go (the interpolator three frames ago read them last); the frame's depth / motion
        // writes before the reads.
        VkImageMemoryBarrier ib[2]{};
        vk::VkAllocatedImage* imgs[2] = {&s.depth, &s.mv};
        for (int i = 0; i < 2; ++i) {
            ib[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            ib[i].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            ib[i].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            ib[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            ib[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
            ib[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            ib[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            ib[i].image = imgs[i]->image;
            ib[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            imgs[i]->current_layout = VK_IMAGE_LAYOUT_GENERAL;
        }
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
                           VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                 VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                 VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 2, ib);
        fgen::dispatch(cmd, fgen::kSnap, set, pc, cw, ch);
        cb->compute_desc_bound = false;
        cb->pc_known = 0;
        cb->compute_finish_pending = true;
    }
    s.cw = cw;
    s.ch = ch;
    s.has_mv = has_mv;
    s.reversed = reversed;
    s.seq = ++g_seq;
    s.epoch = g_epoch.load(std::memory_order_relaxed);
    s.taken_ns = mono_now_ns();
    s.owner = owner;
    s.index = index;
    game_fg::g_snap_taken.fetch_add(1, std::memory_order_relaxed);
    if (has_mv) game_fg::g_snap_taken_mv.fetch_add(1, std::memory_order_relaxed);
    if (has_mv && fsrfg::prepare_wanted()) {
        fsrfg::prepare_locked(cb, static_cast<uint32_t>(s.seq % kRing), s.seq, depth, motion, cw, ch, mx, my, reversed,
                              show_w, show_h);
    }
    return true;
}

void from_scaler(const MlrMTLFXScaler* s, MlrMTLCommandBuffer* cb) {
    // The game's own frame generation, or FSR frame generation at present (which reads only the prepared sets): both
    // need this frame's depth / motion.
    if (!s || !s->temporal || !s->depth) return;
    const bool game_fg_runs = active();
    if (!game_fg_runs && !fsrfg::present_on()) return;
    const uint32_t dw = static_cast<uint32_t>(s->depth->width), dh = static_cast<uint32_t>(s->depth->height);
    const uint32_t cw = static_cast<uint32_t>(s->content_w ? s->content_w : (s->desc.in_w ? s->desc.in_w : dw));
    const uint32_t ch = static_cast<uint32_t>(s->content_h ? s->content_h : (s->desc.in_h ? s->desc.in_h : dh));
    // The upscaler's convention (mtlfx_upscale.comp): previous position = (pixel + motion * motionVectorScale) /
    // content size, so motion * scale / content is the offset in content UV.
    const float mx = cw ? s->mv_scale_x / static_cast<float>(cw) : 0.0f;
    const float my = ch ? s->mv_scale_y / static_cast<float>(ch) : 0.0f;
    std::lock_guard lk(g_mtx);
    // s->encodes: the number this encode gets (counted after the snapshot, metal_runtime_mtlfx.inl encode).
    const uint32_t ow = s->output ? static_cast<uint32_t>(s->output->width) : 0;
    const uint32_t oh = s->output ? static_cast<uint32_t>(s->output->height) : 0;
    if (record_locked(cb, s->depth, s->motion, cw, ch, mx, my, s->depth_reversed, s, s->encodes, ow, oh,
                      game_fg_runs)) {
        g_scaler_ns = mono_now_ns();
    }
}

// An interpolator without a MetalFX temporal upscaler: snapshots this frame's depth and motion vectors right at the
// start of interpolate_encode. The vectors are the interpolator's own motion texture, or, for a game whose profile asked
// for it, the ones captured from its velocity render pass (g_vel_capture).
void from_interpolator(const MlrMTLFXFrameInterpolator* f, MlrMTLCommandBuffer* cb, uint64_t n) {
    if (!f || !f->depth || (f->desc.scaler && f->desc.scaler->temporal)) return;
    MlrMTLTexture* depth = f->depth;
    const uint32_t dw = static_cast<uint32_t>(depth->width), dh = static_cast<uint32_t>(depth->height);
    if (dw == 0 || dh == 0) return;
    std::lock_guard lk(g_mtx);
    MlrMTLTexture* motion =
        (f->motion && f->motion != depth && f->motion->array_view != VK_NULL_HANDLE) ? f->motion : nullptr;
    if (!motion && g_vel_motion && g_vel_motion != depth && g_vel_motion->array_view != VK_NULL_HANDLE &&
        g_vel_motion->width == depth->width && g_vel_motion->height == depth->height) {
        motion = g_vel_motion;
    }
    uint32_t cw = g_vel_cw.load(std::memory_order_relaxed);
    uint32_t ch = g_vel_ch.load(std::memory_order_relaxed);
    if (cw == 0 || cw > dw || ch == 0 || ch > dh) {
        cw = static_cast<uint32_t>(f->desc.in_w && f->desc.in_w <= dw ? f->desc.in_w : dw);
        ch = static_cast<uint32_t>(f->desc.in_h && f->desc.in_h <= dh ? f->desc.in_h : dh);
    }
    // motion * motionVectorScale is the offset in pixels of the interpolator's input, which is the size of its motion
    // texture: over that size it is the offset in UV. (Cyberpunk 2077 stores UV and sets the scale to the texture's size,
    // e.g. 1067 x 600 for 1067 x 600: 1.0. Until 2026-12-10 every game got 1.0 and only the sign of its scale.)
    const float mx = motion ? f->mv_scale_x / static_cast<float>(motion->width) : 0.0f;
    const float my = motion ? f->mv_scale_y / static_cast<float>(motion->height) : 0.0f;
    record_locked(cb, depth, motion, cw, ch, mx, my, f->depth_reversed, f, n, static_cast<uint32_t>(interp_out_w(f)),
                  static_cast<uint32_t>(interp_out_h(f)));
}

// A render pass writes `color` (render thread, no RecGuard held).
void tag_color(MlrMTLCommandBuffer* cb, VkImage color) {
    const int64_t now = mono_now_ns();
    const uint64_t epoch = g_epoch.load(std::memory_order_relaxed);
    std::lock_guard lk(g_mtx);
    Tag* t = nullptr;
    for (Tag& x : g_tags) {
        if (x.color == color) t = &x;
    }
    if (!t) {
        t = &g_tags[0];
        for (Tag& x : g_tags) {
            if (x.color == VK_NULL_HANDLE || x.epoch < t->epoch) t = &x;
        }
        *t = Tag{};
        t->color = color;
    }
    if (g_scaler_ns != 0 && now - g_scaler_ns < 250'000'000) {
        // The upscaler gave this frame's snapshot: the colour belongs to it.
        t->seq = g_seq;
        t->epoch = epoch;
        return;
    }
    // No upscaler: a snapshot of the interpolator's depth, once per frame and colour.
    if (t->seq != 0 && t->epoch == epoch) return;
    if (!g_fi_depth) return;
    if (record_locked(cb, g_fi_depth, nullptr, static_cast<uint32_t>(g_fi_depth->width),
                      static_cast<uint32_t>(g_fi_depth->height), 0.0f, 0.0f, g_fi_reversed, nullptr, 0)) {
        t->seq = g_seq;
        t->epoch = epoch;
    }
}

// The interpolator's encode (present thread), before anything else of the frame generation.
void register_interp(const MlrMTLFXFrameInterpolator* f) {
    g_watch[0].store(f->color ? reinterpret_cast<uint64_t>(f->color->vk_img.image) : 0, std::memory_order_relaxed);
    g_watch[1].store(f->prev_color ? reinterpret_cast<uint64_t>(f->prev_color->vk_img.image) : 0,
                     std::memory_order_relaxed);
    g_on.store(true, std::memory_order_relaxed);
    g_epoch.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard lk(g_mtx);
    hold(g_fi_depth, f->depth && f->depth->array_view != VK_NULL_HANDLE ? f->depth : nullptr);
    g_fi_reversed = f->depth_reversed;
}

struct View {
    VkImageView depth = VK_NULL_HANDLE, mv = VK_NULL_HANDLE;
    uint32_t w = 0, h = 0, cw = 0, ch = 0;
    bool has_mv = false, reversed = true;
    bool tagged = false;  // the snapshot of the interpolator's own frame (else the newest one)
    uint64_t index = 0;   // its scaler encode
    uint64_t seq = 0;     // which snapshot (FSR's prepared set of the frame carries the same number)
};

void fill(const Slot& s, View& v) {
    v.seq = s.seq;
    v.depth = s.depth_view;
    v.mv = s.mv_view;
    v.w = s.w;
    v.h = s.h;
    v.cw = s.cw;
    v.ch = s.ch;
    v.has_mv = s.has_mv;
    v.reversed = s.reversed;
    v.index = s.index;
}

// The snapshot for interpolator encode `n` of `f` with colour `color` (present thread); False when there is none from
// the last 250 ms.
bool lookup(const MlrMTLFXFrameInterpolator* f, uint64_t n, VkImage color, View& v) {
    const int64_t now = mono_now_ns();
    std::lock_guard lk(g_mtx);
    auto fresh = [now](const Slot& s) { return s.seq != 0 && now - s.taken_ns <= 250'000'000; };
    const Slot* found = nullptr;
    bool own = false;
    const MlrMTLFXScaler* sc = f->desc.scaler;
    const void* want_owner = (sc && sc->temporal) ? static_cast<const void*>(sc) : static_cast<const void*>(f);
    // Disassembly of 0x10439dac0..0x103a96fec proves MTLFXTemporalScaler::encodeToCommandBuffer: (or from_interpolator
    // when scaler is none, e.g. FSR 2.1 / XeSS) always runs earlier in the same frame on the same render thread before
    // lookup. Therefore the current frame's snapshot is always the newest unconsumed snapshot from `want_owner`.
    for (const Slot& s : g_ring) {
        if (!fresh(s) || s.owner != want_owner) continue;
        if (s.seq > g_consumed_seq && (!found || s.seq > found->seq)) found = &s;
    }
    if (found) {
        g_consumed_seq = found->seq;
        own = true;
        game_fg::g_pair_offset.store(static_cast<int>(static_cast<int64_t>(found->index) - static_cast<int64_t>(n)),
                                     std::memory_order_relaxed);
    } else {
        for (const Tag& t : g_tags) {
            if (t.color != color || t.seq == 0) continue;
            const Slot& s = g_ring[t.seq % kRing];
            if (s.seq == t.seq && fresh(s)) {
                found = &s;
                own = true;
            }
            break;
        }
    }
    if (!found && g_seq != 0 && g_ring[g_seq % kRing].seq == g_seq) found = &g_ring[g_seq % kRing];
    if (!found || !fresh(*found)) return false;
    fill(*found, v);
    v.tagged = own;
    (own ? game_fg::g_snap_hit : game_fg::g_snap_miss).fetch_add(1, std::memory_order_relaxed);
    return true;
}

}  // namespace fg_snap

// Where the reprojection reads depth: a snapshot (R32F, GENERAL) or the game's live texture.
struct DepthSrc {
    VkImageView view = VK_NULL_HANDLE;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    MlrMTLTexture* live = nullptr;  // the game's texture (brought to its home layout first); null for a snapshot
    float uv_scale[2] = {1.0f, 1.0f};  // content region / texture size (the content sits top-left)
};

DepthSrc depth_source(const MlrMTLFXFrameInterpolator* f, const fg_snap::View* sv) {
    DepthSrc d;
    if (sv && sv->depth != VK_NULL_HANDLE && sv->w && sv->h) {
        d.view = sv->depth;
        d.layout = VK_IMAGE_LAYOUT_GENERAL;
        d.uv_scale[0] = static_cast<float>(sv->cw) / static_cast<float>(sv->w);
        d.uv_scale[1] = static_cast<float>(sv->ch) / static_cast<float>(sv->h);
        return d;
    }
    MlrMTLTexture* t = f->depth;
    if (!t || t->array_view == VK_NULL_HANDLE) return d;
    d.view = t->array_view;
    d.layout = tex_home_layout(t);
    d.live = t;
    // With the MetalFX upscaler the depth is its render-size input: dynamic resolution renders into its top-left.
    const MlrMTLFXScaler* s = f->desc.scaler;
    if (s && s->depth == t && t->width && t->height) {
        const uint64_t cw = s->content_w ? s->content_w : (s->desc.in_w ? s->desc.in_w : t->width);
        const uint64_t ch = s->content_h ? s->content_h : (s->desc.in_h ? s->desc.in_h : t->height);
        d.uv_scale[0] = std::clamp(static_cast<float>(cw) / static_cast<float>(t->width), 0.01f, 1.0f);
        d.uv_scale[1] = std::clamp(static_cast<float>(ch) / static_cast<float>(t->height), 0.01f, 1.0f);
    }
    return d;
}

// --- The previous frame's colour of interpolation (0.1.205) ----------------------------------------------------------
// The game hands the interpolator its previous HUD-free colour texture, one of two it alternates between - the one the
// NEXT frame renders into. On a Mac the game's event waits keep that write behind the interpolator; the runtime runs
// command buffers in commit order and does not hold them back for those waits (EVENT ORDER lines), and the render
// thread is a frame ahead (log 213434), so the texture can already hold the next frame when the interpolator reads it.
// So every encode copies its current colour into one of two images of ours, and the next encode of the same
// interpolator reads that copy as its previous frame. Present thread only.
namespace fg_hist {
vk::VkAllocatedImage g_img[2]{};
VkImageView g_view[2]{VK_NULL_HANDLE, VK_NULL_HANDLE};
uint32_t g_w = 0, g_h = 0;
VkFormat g_fmt = VK_FORMAT_UNDEFINED;
uint64_t g_interp = 0;                              // interpolator id of the copies
uint64_t g_encode[2] = {~0ULL, ~0ULL};              // which of its encodes each copy holds

uint32_t width(const MlrMTLTexture* t) { return std::max(1u, t->vk_img.width >> t->view_base_mip); }
uint32_t height(const MlrMTLTexture* t) { return std::max(1u, t->vk_img.height >> t->view_base_mip); }

// Copies encode n's colour (recorded into cb after the generator; no RecGuard held).
void remember(const MlrMTLFXFrameInterpolator* f, MlrMTLCommandBuffer* cb, uint64_t n) {
    MlrMTLTexture* cur = f->color;
    if (!cur || cur->vk_img.image == VK_NULL_HANDLE || cur->tbuf_vk != VK_NULL_HANDLE) return;
    const uint32_t w = width(cur), h = height(cur);
    const VkFormat fmt = cur->vk_img.format;
    if (g_img[0].image == VK_NULL_HANDLE || g_w != w || g_h != h || g_fmt != fmt) {
        std::lock_guard lk(fg_snap::g_mtx);  // the retired-image list
        for (int i = 0; i < 2; ++i) fg_snap::bury_locked(g_img[i], g_view[i]);
        g_w = g_h = 0;
        g_encode[0] = g_encode[1] = ~0ULL;
        const VkImageUsageFlags u = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        for (int i = 0; i < 2; ++i) {
            if (!fgen::make_image(w, h, fmt, u, g_img[i], &g_view[i], "previous colour")) {
                for (int j = 0; j < 2; ++j) fg_snap::bury_locked(g_img[j], g_view[j]);
                return;
            }
        }
        g_w = w;
        g_h = h;
        g_fmt = fmt;
    }
    const uint32_t i = static_cast<uint32_t>(n & 1);
    RecGuard rg(cb);
    flush_compute_writes_locked(cb);
    VkCommandBuffer cmd = cb->cmd;
    interp_to_home(cmd, cur);
    const VkImageLayout home = layout_now(cur->vk_img);
    cmd_transition_image(cmd, cur->vk_img.image, VK_IMAGE_ASPECT_COLOR_BIT, cur->vk_img.mip_levels,
                         cur->vk_img.array_layers, home, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    // The copy two encodes ago was last read by a generator pass; its contents go.
    VkImageMemoryBarrier ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    ib.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    ib.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    ib.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    ib.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.image = g_img[i].image;
    ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &ib);
    VkImageCopy ic{};
    ic.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, cur->view_base_mip, cur->view_base_layer, 1};
    ic.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    ic.extent = {w, h, 1};
    vkCmdCopyImage(cmd, cur->vk_img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_img[i].image,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
    ib.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    ib.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    ib.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    ib.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &ib);
    cmd_transition_image(cmd, cur->vk_img.image, VK_IMAGE_ASPECT_COLOR_BIT, cur->vk_img.mip_levels,
                         cur->vk_img.array_layers, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, home);
    g_img[i].current_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    g_encode[i] = n;
    g_interp = f->id;
}
}  // namespace fg_hist

// Generator 4 and the present path's built-in engine: AMD FSR 3.1 frame generation.
#include "metal_runtime_mtlfx_fsrfg.inl"

// The previous colour an interpolating generator reads.
struct PrevSrc {
    VkImageView view = VK_NULL_HANDLE;  // null: none
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage image = VK_NULL_HANDLE;
    MlrMTLTexture* tex = nullptr;  // the game's texture (brought to its home layout first); null for our copy
    bool own = false;
};

// Our copy of encode n - 1's colour when there is one of the same size and format, else the game's texture.
PrevSrc prev_source(const MlrMTLFXFrameInterpolator* f, uint64_t n, bool reset) {
    PrevSrc p;
    const MlrMTLTexture* cur = f->color;
    const uint32_t i = static_cast<uint32_t>((n - 1) & 1);
    if (!reset && n > 0 && cur && fg_hist::g_interp == f->id && fg_hist::g_encode[i] == n - 1 &&
        fg_hist::g_w == fg_hist::width(cur) && fg_hist::g_h == fg_hist::height(cur) &&
        fg_hist::g_fmt == cur->vk_img.format && fg_hist::g_view[i] != VK_NULL_HANDLE) {
        p.view = fg_hist::g_view[i];
        p.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        p.image = fg_hist::g_img[i].image;
        p.own = true;
        return p;
    }
    MlrMTLTexture* t = f->prev_color;
    if (!t || t->array_view == VK_NULL_HANDLE || t == cur) return p;
    p.view = t->array_view;
    p.layout = tex_home_layout(t);
    p.image = t->vk_img.image;
    p.tex = t;
    return p;
}

// --- Generator 2: the game's motion vectors (shaders/mtlfx_fg_scatter.comp + mtlfx_fg_gather.comp) -------------------
// The motion field of the generated frame (one R32_UINT image, content size; present thread only). Two until 0.1.235:
// the second held the y words of the extrapolation mode's two-run scatter.
vk::VkAllocatedImage g_mv_field{};
VkImageView g_mv_field_view = VK_NULL_HANDLE;
uint32_t g_mv_field_w = 0, g_mv_field_h = 0;

// t: target = x + t * mv (game_fg::interpolation_back: how far back towards the previous frame, 0.5 = halfway).
// pv: the previous colour (none: the current frame's colour only). Returns nullptr when recorded, else why not
// (nothing recorded).
const char* interpolate_vectors(MlrMTLFXFrameInterpolator* f, MlrMTLCommandBuffer* cb, const fg_snap::View& sv, double t,
                                const PrevSrc& pv) {
    MlrMTLTexture* cur = f->color;
    MlrMTLTexture* out = f->output;
    const bool interp = pv.view != VK_NULL_HANDLE;
    if (!sv.has_mv || sv.mv == VK_NULL_HANDLE) return "no motion vectors in the snapshot";
    if (cur->array_view == VK_NULL_HANDLE) return "color texture has no sampling view";
    if (!out->storage || out->storage_view == VK_NULL_HANDLE) return "output is not a storage texture";
    if (interp && out->vk_img.image == pv.image) return "output is also an input";
    if (!fgen::ensure()) return "pipelines unavailable";
    if (g_mv_field.image == VK_NULL_HANDLE || g_mv_field_w < sv.cw || g_mv_field_h < sv.ch) {
        const uint32_t nw = std::max(sv.cw, g_mv_field_w), nh = std::max(sv.ch, g_mv_field_h);
        std::lock_guard lk(fg_snap::g_mtx);  // the retired-image list
        fg_snap::bury_locked(g_mv_field, g_mv_field_view);
        g_mv_field_w = g_mv_field_h = 0;
        const VkImageUsageFlags u = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (!fgen::make_image(nw, nh, VK_FORMAT_R32_UINT, u, g_mv_field, &g_mv_field_view, "motion field")) {
            fg_snap::bury_locked(g_mv_field, g_mv_field_view);
            return "motion field image unavailable";
        }
        g_mv_field_w = nw;
        g_mv_field_h = nh;
    }
    const uint32_t ow = std::max(1u, out->vk_img.width >> out->view_base_mip);
    const uint32_t oh = std::max(1u, out->vk_img.height >> out->view_base_mip);

    fgen::Push sp;
    sp.p[0] = static_cast<float>(sv.cw);
    sp.p[1] = static_cast<float>(sv.ch);
    sp.p[2] = static_cast<float>(t);
    sp.p[3] = sv.reversed ? 1.0f : 0.0f;
    fgen::Push gp;
    gp.p[0] = static_cast<float>(ow);
    gp.p[1] = static_cast<float>(oh);
    gp.p[2] = static_cast<float>(sv.cw);
    gp.p[3] = static_cast<float>(sv.ch);
    gp.p[4] = static_cast<float>(t);
    gp.p[5] = interp ? 1.0f : 0.0f;
    // Sampling an sRGB view decodes to linear: the store through the UNORM storage view encodes again.
    gp.p[6] = srgb_to_unorm(cur->vk_img.format) != cur->vk_img.format ? 1.0f : 0.0f;
    gp.p[7] = sv.reversed ? 1.0f : 0.0f;
    const uint32_t sbind[3] = {0, 1, 4};
    const VkDescriptorImageInfo sii[3] = {
        {g_fi_nearest, sv.depth, VK_IMAGE_LAYOUT_GENERAL},
        {g_fi_nearest, sv.mv, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, g_mv_field_view, VK_IMAGE_LAYOUT_GENERAL},
    };
    const uint32_t gbind[6] = {0, 1, 2, 3, 4, 6};
    const VkDescriptorImageInfo gii[6] = {
        {g_fi_nearest, sv.depth, VK_IMAGE_LAYOUT_GENERAL},
        {g_fi_nearest, sv.mv, VK_IMAGE_LAYOUT_GENERAL},
        {g_fi_linear, cur->array_view, tex_home_layout(cur)},
        interp ? VkDescriptorImageInfo{g_fi_linear, pv.view, pv.layout}
               : VkDescriptorImageInfo{g_fi_linear, cur->array_view, tex_home_layout(cur)},
        {VK_NULL_HANDLE, g_mv_field_view, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, out->storage_view, VK_IMAGE_LAYOUT_GENERAL},
    };
    const VkDescriptorSet sset = fgen::write_set(fgen::kScatter, sbind, sii, 3);
    const VkDescriptorSet gset = fgen::write_set(fgen::kGather, gbind, gii, 6);

    RecGuard rg(cb);
    flush_compute_writes_locked(cb);
    VkCommandBuffer cmd = cb->cmd;
    ScopedBarrierBatch bb(cmd);  // the transitions and the field's barrier before its clear: one call
    interp_to_home(cmd, cur);
    if (interp && pv.tex) interp_to_home(cmd, pv.tex);
    interp_to_home(cmd, out);
    // The field: what the previous frame's gather read goes; cleared to 0 (= nothing landed).
    VkImageMemoryBarrier fb{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    fb.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    fb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    fb.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    fb.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    fb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    fb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    fb.image = g_mv_field.image;
    fb.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    g_mv_field.current_layout = VK_IMAGE_LAYOUT_GENERAL;
    bb.add(fb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    bb.flush();
    const VkClearColorValue zero{};
    const VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cmd, g_mv_field.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rng);
    // The clears and the frame's earlier writes (colour, the snapshot) before the scatter; earlier reads of the output
    // (the previous generated frame's composite) before the gather writes it.
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT |
                       VK_ACCESS_TRANSFER_READ_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    fgen::dispatch(cmd, fgen::kScatter, sset, sp, sv.cw, sv.ch);
    VkMemoryBarrier mb2{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb2.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb2.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb2, 0,
                         nullptr, 0, nullptr);
    fgen::dispatch(cmd, fgen::kGather, gset, gp, ow, oh);
    cb->compute_desc_bound = false;
    cb->pc_known = 0;
    cenc_finish_dispatch(cmd);
    if (bc_wanted(cb)) {
        char d[96];
        std::snprintf(d, sizeof(d), "MetalFX frame generation, motion vectors %ux%u->%ux%u", sv.cw, sv.ch, ow, oh);
        breadcrumb(cb, cmd, d);  // its own unit in the GPU profile
    }
    return nullptr;
}

// --- Generator 3: LSFG on the game's frame without the interface (graphics/framegen/lsfg_host.hpp) -----------------
// The engine interpolates between the previous and the current HUD-free frame into a target of ours, copied into the
// interpolator's output; the game then draws its interface over it as over any generated frame. Present thread only;
// the present path's own use of the engine pauses while the game's frame generation runs (fg_present::plan).
constexpr uint32_t kLsfgTargetIndex = 4;  // the present path's targets use 0 / 1
vk::VkAllocatedImage g_lsfg_target{};
uint32_t g_lsfg_w = 0, g_lsfg_h = 0;
std::atomic<const char*> g_lsfg_why{nullptr};  // why the last frame did not come from LSFG (status line)
std::atomic<const char*> g_fsr_why{nullptr};   // the same for FSR 3.1 (fsrfg::interpolate)

const char* interpolate_lsfg(MlrMTLFXFrameInterpolator* f, MlrMTLCommandBuffer* cb) {
    if (!framegen::armed()) return "no frame generation engine is loaded in this run";
    // Its target is 8-bit UNORM: an HDR frame (scRGB, values above 1) would come out cut to SDR.
    if (g_vk->hdr_output_active()) return "HDR output is on and the LSFG target is 8-bit";
    MlrMTLTexture* cur = f->color;
    MlrMTLTexture* out = f->output;
    if (layout_now(cur->vk_img) == VK_IMAGE_LAYOUT_UNDEFINED) return "the colour texture was never written";
    const uint32_t w = std::max(1u, cur->vk_img.width >> cur->view_base_mip);
    const uint32_t h = std::max(1u, cur->vk_img.height >> cur->view_base_mip);
    const VkFormat fmt = srgb_to_unorm(cur->vk_img.format);  // fed as stored (display-encoded values)
    uint32_t gen = framegen::begin_frame(g_vk, w, h, fmt, 1, 2);
    if (!framegen::chain_ready()) return "the engine is not ready (MLR_FG lines say why)";
    if (gen > 0 && (g_lsfg_target.image == VK_NULL_HANDLE || g_lsfg_w != w || g_lsfg_h != h)) {
        if (g_lsfg_target.image != VK_NULL_HANDLE) {
            std::lock_guard lk(fg_snap::g_mtx);
            VkImageView none = VK_NULL_HANDLE;
            fg_snap::bury_locked(g_lsfg_target, none);
            framegen::forget_targets();  // the engine's descriptor sets name the old view
        }
        g_lsfg_w = g_lsfg_h = 0;
        // LSFG writes its frame from a compute shader (STORAGE); the copy into the output reads it (TRANSFER_SRC).
        if (fgen::make_image(w, h, VK_FORMAT_R8G8B8A8_UNORM,
                             VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                             g_lsfg_target, nullptr, "LSFG target")) {
            g_lsfg_w = w;
            g_lsfg_h = h;
        }
    }
    if (g_lsfg_target.image == VK_NULL_HANDLE) gen = 0;  // the frame is still fed to the engine below
    const uint32_t ow = std::max(1u, out->vk_img.width >> out->view_base_mip);
    const uint32_t oh = std::max(1u, out->vk_img.height >> out->view_base_mip);
    const VkFormat ofmt = srgb_to_unorm(out->vk_img.format);
    const bool copyable = ow == w && oh == h && (ofmt == VK_FORMAT_R8G8B8A8_UNORM || ofmt == VK_FORMAT_B8G8R8A8_UNORM);
    if (gen > 0 && !copyable && !(vk_format_features(out->vk_img.format) & VK_FORMAT_FEATURE_BLIT_DST_BIT)) gen = 0;

    RecGuard rg(cb);
    flush_compute_writes_locked(cb);
    VkCommandBuffer cmd = cb->cmd;
    const VkImageLayout home = layout_now(cur->vk_img);
    // The engine copies the frame out of the colour texture in GENERAL.
    cmd_transition_image(cmd, cur->vk_img.image, VK_IMAGE_ASPECT_COLOR_BIT, cur->vk_img.mip_levels,
                         cur->vk_img.array_layers, home, VK_IMAGE_LAYOUT_GENERAL);
    framegen::process(cmd, cur->vk_img.image, w, h, gen);
    if (gen > 0) {
        VkImageMemoryBarrier tb{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        tb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        tb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        tb.image = g_lsfg_target.image;
        tb.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        tb.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;  // the last copy out of it read it last
        tb.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        tb.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        tb.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &tb);
        framegen::generate(cmd, 0, kLsfgTargetIndex, g_lsfg_target.image, g_lsfg_target.view, w, h);
        // Into the interpolator's output (bytes as they are: both hold display-encoded values).
        cmd_transition_image(cmd, g_lsfg_target.image, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, VK_IMAGE_LAYOUT_GENERAL,
                             VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        const VkImageLayout out_home = tex_home_layout(out);
        cmd_transition_image(cmd, out->vk_img.image, VK_IMAGE_ASPECT_COLOR_BIT, out->vk_img.mip_levels,
                             out->vk_img.array_layers, layout_now(out->vk_img), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        if (copyable) {
            VkImageCopy ic{};
            ic.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            ic.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, out->view_base_mip, out->view_base_layer, 1};
            ic.extent = {w, h, 1};
            vkCmdCopyImage(cmd, g_lsfg_target.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out->vk_img.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
        } else {
            VkImageBlit ib{};
            ib.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            ib.srcOffsets[1] = {static_cast<int32_t>(w), static_cast<int32_t>(h), 1};
            ib.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, out->view_base_mip, out->view_base_layer, 1};
            ib.dstOffsets[1] = {static_cast<int32_t>(ow), static_cast<int32_t>(oh), 1};
            vkCmdBlitImage(cmd, g_lsfg_target.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out->vk_img.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ib, VK_FILTER_LINEAR);
        }
        cmd_transition_image(cmd, out->vk_img.image, VK_IMAGE_ASPECT_COLOR_BIT, out->vk_img.mip_levels,
                             out->vk_img.array_layers, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, out_home);
        set_layout(out->vk_img, out_home);
        g_lsfg_target.current_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    }
    cmd_transition_image(cmd, cur->vk_img.image, VK_IMAGE_ASPECT_COLOR_BIT, cur->vk_img.mip_levels,
                         cur->vk_img.array_layers, VK_IMAGE_LAYOUT_GENERAL, home);
    // The engine bound its own compute pipelines and descriptor sets.
    cb->graphics_desc_bound = false;
    cb->compute_desc_bound = false;
    cb->pc_known = 0;
    cb->raster_owner = nullptr;
    if (gen == 0) {
        return "the engine is filling its history (the first frames after a start or a pause) or its pacer made no "
               "frame";
    }
    framegen::note_frame(1, 0);
    return nullptr;
}

// Records the reprojection into the output texture. Returns nullptr when done, else why it could not run (nothing
// recorded; the caller then copies the current frame). pv: the previous colour.
const char* interpolate_reproject(MlrMTLFXFrameInterpolator* f, MlrMTLCommandBuffer* cb, const CameraWarp& w,
                                  const DepthSrc& ds, const PrevSrc& pv) {
    MlrMTLTexture* cur = f->color;
    MlrMTLTexture* out = f->output;
    if (cur->array_view == VK_NULL_HANDLE) return "color texture has no sampling view";
    if (pv.view == VK_NULL_HANDLE) return "no previous color texture";
    if (ds.view == VK_NULL_HANDLE) return "no depth texture";
    if (!out->storage || out->storage_view == VK_NULL_HANDLE) return "output is not a storage texture";
    if (out->vk_img.image == pv.image || (ds.live && out->vk_img.image == ds.live->vk_img.image)) {
        return "output is also an input";
    }
    if (!ensure_interp_pipeline()) return "reprojection pipeline unavailable";

    InterpPush pc{};
    std::memcpy(pc.cur_to_mid, w.cur_to_mid, sizeof(pc.cur_to_mid));
    std::memcpy(pc.cur_to_prev, w.cur_to_prev, sizeof(pc.cur_to_prev));
    // Near plane: the projection's own (z_clip = near * w_view, column 3 row 2), the game's value otherwise.
    const float proj_near = f->view_to_clip[14];
    pc.params[0] = proj_near > 0.0f ? proj_near : f->near_plane;
    pc.params[1] = kNearFieldM;
    // Sampling an sRGB view decodes to linear: the store (through the UNORM storage view) encodes again, so the
    // output bytes are in the same encoding as the input's.
    pc.params[2] = srgb_to_unorm(cur->vk_img.format) != cur->vk_img.format ? 1.0f : 0.0f;
    pc.params[3] = 1.0f;  // reproject + blend the previous frame's colour
    const uint32_t ow = std::max(1u, out->vk_img.width >> out->view_base_mip);
    const uint32_t oh = std::max(1u, out->vk_img.height >> out->view_base_mip);
    pc.sizes[0] = static_cast<float>(ow);
    pc.sizes[1] = static_cast<float>(oh);
    pc.sizes[2] = ds.uv_scale[0];
    pc.sizes[3] = ds.uv_scale[1];
    pc.extra[0] = static_cast<float>(w.prev_weight);

    RecGuard rg(cb);
    flush_compute_writes_locked(cb);
    VkCommandBuffer cmd = cb->cmd;
    ScopedBarrierBatch bb(cmd);  // the transitions and the barrier before the dispatch: one call
    interp_to_home(cmd, cur);
    if (pv.tex) interp_to_home(cmd, pv.tex);
    if (ds.live) interp_to_home(cmd, ds.live);
    interp_to_home(cmd, out);

    const uint32_t slot = g_fi_set_next.fetch_add(1, std::memory_order_relaxed) % kSetRing;
    VkDescriptorSet set = g_fi_sets[slot];
    const VkDescriptorImageInfo ii[4] = {
        {g_fi_linear, cur->array_view, tex_home_layout(cur)},
        {g_fi_linear, pv.view, pv.layout},
        {g_fi_nearest, ds.view, ds.layout},
        {VK_NULL_HANDLE, out->storage_view, VK_IMAGE_LAYOUT_GENERAL},
    };
    VkWriteDescriptorSet wr[4]{};
    for (uint32_t i = 0; i < 4; ++i) {
        wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wr[i].dstSet = set;
        wr[i].dstBinding = i;
        wr[i].descriptorCount = 1;
        wr[i].descriptorType = i < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        wr[i].pImageInfo = &ii[i];
    }
    vkUpdateDescriptorSets(g_vk->device(), 4, wr, 0, nullptr);

    // Earlier writes of the frame (colour, depth, compute, copies) before the reads; earlier reads of the output
    // (the previous generated frame's composite) before the writes.
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT |
                       VK_ACCESS_TRANSFER_READ_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    bb.flush(&mb,
             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_fi_pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_fi_layout, 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(cmd, g_fi_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    vkCmdDispatch(cmd, (ow + 7) / 8, (oh + 7) / 8, 1);
    cb->compute_desc_bound = false;
    cb->pc_known = 0;
    cenc_finish_dispatch(cmd);
    if (bc_wanted(cb)) {
        char d[96];
        std::snprintf(d, sizeof(d), "MetalFX frame generation, camera reprojection %ux%u", ow, oh);
        breadcrumb(cb, cmd, d);  // its own unit in the GPU profile
    }
    return nullptr;
}

void interpolate_copy(MlrMTLFXFrameInterpolator* f, MlrMTLCommandBuffer* cb);

void interpolate_encode(MlrMTLFXFrameInterpolator* f, MlrMTLCommandBuffer* cb) {
    const uint64_t n = f->encodes++;
    g_stat_mtlfx_interp.fetch_add(1, std::memory_order_relaxed);
    const int64_t now = mono_now_ns();
    const double since_ms = f->last_encode_ns ? static_cast<double>(now - f->last_encode_ns) / 1e6 : 0.0;
    f->last_encode_ns = now;
    if (n < 6 || (n & 511) == 0) {
        char c[64], p[64], d[64], m[64], o[64], u[64], sc[64], sd[64];
        const MlrMTLFXScaler* s = f->desc.scaler;
        MLR_LOGI(kTag,
                 "MTLFX frame interpolation #%llu (interpolator %llu, %.1f ms since the last): color=%s prev=%s depth=%s "
                 "motion=%s output=%s ui=%s | dt=%.4f near=%.3f far=%.1f fov=%.4f aspect=%.4f mvscale=(%.1f,%.1f) "
                 "jitter=(%.3f,%.3f) reset=%d depthReversed=%d uiComposited=%d matrices=%d/%d | descriptor: in=%llux%llu "
                 "out=%llux%llu fmt color=%llu depth=%llu motion=%llu out=%llu ui=%llu | scaler: %s (motion=%s depth=%s "
                 "mvscale=(%.1f,%.1f) depthReversed=%d)",
                 static_cast<unsigned long long>(n), static_cast<unsigned long long>(f->id), since_ms,
                 tex_desc(f->color, c, sizeof(c)), tex_desc(f->prev_color, p, sizeof(p)), tex_desc(f->depth, d, sizeof(d)),
                 tex_desc(f->motion, m, sizeof(m)), tex_desc(f->output, o, sizeof(o)), tex_desc(f->ui, u, sizeof(u)),
                 f->delta_time, f->near_plane, f->far_plane, f->fov, f->aspect, f->mv_scale_x, f->mv_scale_y,
                 f->jitter_x, f->jitter_y, f->reset ? 1 : 0, f->depth_reversed ? 1 : 0, f->ui_composited ? 1 : 0,
                 f->has_world_to_view ? 1 : 0, f->has_view_to_clip ? 1 : 0,
                 static_cast<unsigned long long>(interp_in_w(f)), static_cast<unsigned long long>(interp_in_h(f)),
                 static_cast<unsigned long long>(interp_out_w(f)), static_cast<unsigned long long>(interp_out_h(f)),
                 static_cast<unsigned long long>(f->desc.color_fmt), static_cast<unsigned long long>(f->desc.depth_fmt),
                 static_cast<unsigned long long>(f->desc.motion_fmt), static_cast<unsigned long long>(f->desc.output_fmt),
                 static_cast<unsigned long long>(f->desc.ui_fmt), s ? (s->temporal ? "temporal" : "spatial") : "none",
                 s ? tex_desc(s->motion, sc, sizeof(sc)) : "-", s ? tex_desc(s->depth, sd, sizeof(sd)) : "-",
                 s ? s->mv_scale_x : 0.0f, s ? s->mv_scale_y : 0.0f, s && s->depth_reversed ? 1 : 0);
    }
    // The camera matrices (simd_float4x4: four columns), for the reprojection of stage 3: a few consecutive frames at
    // the start and every 256 frames, so that both a still and a moving camera are seen.
    if ((n < 6 || (n & 255) < 3) && (f->has_world_to_view || f->has_view_to_clip)) {
        auto cols = [](const float* m, char* buf, size_t len) {
            std::snprintf(buf, len, "[%.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f]",
                          m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], m[12], m[13], m[14],
                          m[15]);
            return buf;
        };
        char wv[256], vc[256];
        MLR_LOGI(kTag, "MTLFX frame interpolation #%llu matrices (columns): worldToView %s viewToClip %s",
                 static_cast<unsigned long long>(n), cols(f->world_to_view, wv, sizeof(wv)),
                 cols(f->view_to_clip, vc, sizeof(vc)));
    }
    // Back from the background (apply_surface_changes): the previous frame is from before it, treated as the game's own
    // history reset.
    const bool reset = f->reset || g_fg_stale_game.exchange(false, std::memory_order_relaxed);
    f->reset = false;
    game_fg::note_encode(now, f->delta_time);
    fg_snap::register_interp(f);  // after note_encode: the snapshots run while the frame generation is active

    static std::atomic<uint32_t> s_err{0};
    auto fail = [&](const char* why) {
        if (s_err.fetch_add(1, std::memory_order_relaxed) < 16) {
            MLR_LOGE(kTag, "MTLFX frame interpolation #%llu skipped: %s", static_cast<unsigned long long>(n), why);
        }
    };
    if (!cb || cb->cmd == VK_NULL_HANDLE) return fail("no command buffer");
    MlrMTLTexture* src = f->color;
    MlrMTLTexture* dst = f->output;
    if (!src || src->vk_img.image == VK_NULL_HANDLE) return fail("no color texture");
    if (!dst || dst->vk_img.image == VK_NULL_HANDLE) return fail("no output texture");
    if (src->vk_img.image == dst->vk_img.image) return fail("color and output are the same image");

    // The generator of this frame (0.1.201, set_game_fg). Every generator interpolates (the MetalFX behaviour; the
    // extrapolation mode was removed in 0.1.235): `back` - how far back from the current frame towards the previous one
    // the generated frame lies, at the time it is shown.
    const uint32_t engine = game_fg::g_engine.load(std::memory_order_relaxed);
    const bool lsfg = engine == game_fg::kEngineLsfg;
    const bool fsr = engine == game_fg::kEngineFsr;
    const double back = game_fg::interpolation_back();

    // The camera of this frame; it becomes the previous one for the next encode whatever happens below.
    const bool has_cam = f->has_world_to_view && f->has_view_to_clip;
    CameraWarp warp;
    const char* cam_why = nullptr;
    if (!has_cam) {
        cam_why = "no camera matrices";
    } else if (reset) {
        cam_why = "history reset by the game";
    } else if (!f->has_prev) {
        cam_why = "first frame of this interpolator";
    } else if (!camera_warp(f, warp, back)) {
        cam_why = warp.why;
    }
    // A cut (or odd matrices) between the frames: no generator has anything to go on.
    const bool cut = has_cam && f->has_prev && !reset && cam_why != nullptr;
    if (has_cam) {
        std::memcpy(f->prev_world_to_view, f->world_to_view, sizeof(f->world_to_view));
        std::memcpy(f->prev_view_to_clip, f->view_to_clip, sizeof(f->view_to_clip));
    }
    f->has_prev = has_cam;
    // Without the MetalFX upscaler: snapshot the interpolator's depth and motion vectors now, so the motion-vector
    // scatter + gather pipeline runs here too.
    fg_snap::from_interpolator(f, cb, n);
    // The depth / motion snapshot of this frame.
    fg_snap::View sv;
    const bool snap = fg_snap::lookup(f, n, src->vk_img.image, sv);
    // The previous colour of interpolation: our copy of the last encode's (0.1.205), else the game's texture.
    const PrevSrc pv = prev_source(f, n, reset);

    uint32_t made = 0;  // game_fg::Engine of what made the frame, 0 = a copy
    const char* why_copy = nullptr;
    auto note_fallback = [&](const char* what, const char* why) {
        static std::atomic<uint64_t> s_n{0};
        const uint64_t c = s_n.fetch_add(1, std::memory_order_relaxed) + 1;
        if (c <= 8 || (c & (c - 1)) == 0) {
            MLR_LOGI(kTag, "MTLFX frame interpolation #%llu: %s not used (%s; x%llu)", static_cast<unsigned long long>(n),
                     what, why, static_cast<unsigned long long>(c));
        }
    };
    if (reset || cut) {
        why_copy = cam_why;
        if (lsfg) framegen::reset_history();
        if (fsr) fsrfg::note_reset();  // its next frame starts without a previous one
    } else {
        if (fsr) {
            // AMD's interpolation has one position, halfway between the frames (`back` is not read).
            const char* why = fsrfg::interpolate(f, cb, snap ? &sv : nullptr, false);
            g_fsr_why.store(why, std::memory_order_relaxed);
            if (!why) {
                made = game_fg::kEngineFsr;
            } else {
                fsrfg::note_reset();  // the frame went by without its passes
                note_fallback("FSR 3.1", why);
            }
        }
        if (lsfg) {
            const char* why = interpolate_lsfg(f, cb);
            g_lsfg_why.store(why, std::memory_order_relaxed);
            if (!why) {
                made = game_fg::kEngineLsfg;
            } else {
                game_fg::g_lsfg_fallbacks.fetch_add(1, std::memory_order_relaxed);
                note_fallback(framegen::engine_name(), why);
            }
        }
        if (!made && engine != game_fg::kEngineCamera && snap && sv.has_mv) {
            const char* why = interpolate_vectors(f, cb, sv, back, pv);
            if (!why) {
                made = game_fg::kEngineVectors;
            } else {
                note_fallback("motion vectors", why);
            }
        } else if (!made && engine == game_fg::kEngineVectors) {
            note_fallback("motion vectors", snap ? "the frame has no motion vectors (MetalFX upscaler off)"
                                                 : "no depth / motion snapshot of the frame");
        }
        if (!made) {
            if (cam_why) {
                why_copy = cam_why;
            } else {
                why_copy = interpolate_reproject(f, cb, warp, depth_source(f, snap ? &sv : nullptr), pv);
                if (!why_copy) made = game_fg::kEngineCamera;
            }
        }
    }
    // Interpolation reads this frame's colour as the previous one at the next encode (fg_hist).
    if (made == game_fg::kEngineVectors || made == game_fg::kEngineCamera) {
        (pv.own ? game_fg::g_prev_own : game_fg::g_prev_game).fetch_add(1, std::memory_order_relaxed);
    }
    auto remember = [&] {
        // LSFG and FSR keep the previous frame themselves; a frame FSR could not make was made by another generator,
        // whose next frame needs the copy.
        if (!lsfg && made != game_fg::kEngineFsr) fg_hist::remember(f, cb, n);
    };
    if (made) {
        game_fg::g_made[made].fetch_add(1, std::memory_order_relaxed);
        game_fg::g_last_made.store(made, std::memory_order_relaxed);
        game_fg::trace_camera(game_fg::current_frame(), cam_why ? 0.0 : warp.move_m, cam_why ? 0.0 : warp.angle_deg,
                              back);
        g_stat_mtlfx_interp_warped.fetch_add(1, std::memory_order_relaxed);
        if (n < 6 || (n & 511) == 0) {
            static const char* const kBy[game_fg::kEngines] = {"copy", "camera reprojection", "motion vectors", "LSFG",
                                                               "FSR 3.1"};
            char sd[96];
            if (!snap) {
                std::snprintf(sd, sizeof(sd), "none (live textures)");
            } else {
                std::snprintf(sd, sizeof(sd), "%s (scaler encode %llu)", sv.tagged ? "of its own frame" : "newest",
                              static_cast<unsigned long long>(sv.index));
            }
            MLR_LOGI(kTag, "MTLFX frame interpolation #%llu: made by %s, between the frames, back from the real one "
                     "(%.2f of the step; turn %.2f deg, move %.3f m between the frames; present step %.1f ms) | "
                     "depth/motion snapshot: %s | previous colour: %s",
                     static_cast<unsigned long long>(n), kBy[made], back, cam_why ? 0.0 : warp.angle_deg,
                     cam_why ? 0.0 : warp.move_m, static_cast<double>(game_fg::present_step_ns()) / 1e6, sd,
                     made == game_fg::kEngineLsfg || made == game_fg::kEngineFsr ? "not read (the engine keeps its own)"
                     : pv.own                     ? "our copy of the last frame"
                                                  : "the game's texture");
        }
        remember();
        return;
    }
    game_fg::g_made[0].fetch_add(1, std::memory_order_relaxed);
    game_fg::g_last_made.store(0, std::memory_order_relaxed);
    {
        // Why a frame is a copy: the first 8 times, then at powers of two.
        static std::atomic<uint64_t> s_copies{0};
        const uint64_t c = s_copies.fetch_add(1, std::memory_order_relaxed) + 1;
        if (c <= 8 || (c & (c - 1)) == 0) {
            MLR_LOGI(kTag, "MTLFX frame interpolation #%llu: copy of the current frame (%s; copies so far %llu)",
                     static_cast<unsigned long long>(n), why_copy, static_cast<unsigned long long>(c));
        }
    }
    interpolate_copy(f, cb);
    remember();
}

// The generated frame = the current frame (no reprojection possible). Caller checked color / output.
void interpolate_copy(MlrMTLFXFrameInterpolator* f, MlrMTLCommandBuffer* cb) {
    MlrMTLTexture* src = f->color;
    MlrMTLTexture* dst = f->output;
    const uint32_t sw = std::max(1u, src->vk_img.width >> src->view_base_mip);
    const uint32_t sh = std::max(1u, src->vk_img.height >> src->view_base_mip);
    const uint32_t dw = std::max(1u, dst->vk_img.width >> dst->view_base_mip);
    const uint32_t dh = std::max(1u, dst->vk_img.height >> dst->view_base_mip);
    const VkImageLayout src_after = tex_home_layout(src);
    const VkImageLayout dst_after = tex_home_layout(dst);
    RecGuard rg(cb);
    flush_compute_writes_locked(cb);
    VkCommandBuffer cmd = cb->cmd;
    {
        ScopedBarrierBatch both(cmd);
        cmd_transition_image(cmd, src->vk_img.image, VK_IMAGE_ASPECT_COLOR_BIT, src->vk_img.mip_levels,
                             src->vk_img.array_layers, layout_now(src->vk_img), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        cmd_transition_image(cmd, dst->vk_img.image, VK_IMAGE_ASPECT_COLOR_BIT, dst->vk_img.mip_levels,
                             dst->vk_img.array_layers, layout_now(dst->vk_img), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    }
    if (src->vk_img.format == dst->vk_img.format && sw == dw && sh == dh) {
        VkImageCopy ic{};
        ic.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, src->view_base_mip, src->view_base_layer, 1};
        ic.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, dst->view_base_mip, dst->view_base_layer, 1};
        ic.extent = {sw, sh, 1};
        vkCmdCopyImage(cmd, src->vk_img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->vk_img.image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
    } else {
        VkImageBlit ib{};
        ib.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, src->view_base_mip, src->view_base_layer, 1};
        ib.srcOffsets[1] = {static_cast<int32_t>(sw), static_cast<int32_t>(sh), 1};
        ib.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, dst->view_base_mip, dst->view_base_layer, 1};
        ib.dstOffsets[1] = {static_cast<int32_t>(dw), static_cast<int32_t>(dh), 1};
        vkCmdBlitImage(cmd, src->vk_img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->vk_img.image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ib, VK_FILTER_LINEAR);
    }
    {
        ScopedBarrierBatch both(cmd);
        cmd_transition_image(cmd, src->vk_img.image, VK_IMAGE_ASPECT_COLOR_BIT, src->vk_img.mip_levels,
                             src->vk_img.array_layers, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, src_after);
        cmd_transition_image(cmd, dst->vk_img.image, VK_IMAGE_ASPECT_COLOR_BIT, dst->vk_img.mip_levels,
                             dst->vk_img.array_layers, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, dst_after);
    }
    set_layout(src->vk_img, src_after);
    set_layout(dst->vk_img, dst_after);
    cb->raster_owner = nullptr;
    g_stat_mtlfx_interp_copied.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace mtlfx

namespace {  // the same unnamed namespace as their declarations in metal_runtime.cpp (cb_render_encoder_impl)
bool fg_snap_on() { return mtlfx::fg_snap::active(); }
bool fg_snap_watched(VkImage img) { return mtlfx::fg_snap::watched(img); }
void fg_snap_tag(MlrMTLCommandBuffer* cb, VkImage color) { mtlfx::fg_snap::tag_color(cb, color); }
bool fg_snap_velocity_capture() { return mtlfx::fg_snap::g_vel_capture.load(std::memory_order_relaxed); }
void fg_snap_note_velocity(MlrMTLTexture* depth, MlrMTLTexture* motion) { mtlfx::fg_snap::note_velocity(depth, motion); }
void fg_snap_note_velocity_viewport(uint32_t cw, uint32_t ch) { mtlfx::fg_snap::note_velocity_viewport(cw, ch); }
// FSR 3.1 frame generation at present (declared in metal_runtime_present.inl, used by fg_present).
bool fsr_present_on() { return mtlfx::fsrfg::present_on(); }
void fsr_present_plan(MlrMTLTexture* src, FsrPresentPlan& plan) {
    mtlfx::fsrfg::present_plan(src, plan.feed, plan.generate, plan.target16);
}
bool fsr_present_record(MlrMTLCommandBuffer* cb, MlrMTLTexture* src, VkImageView target) MLR_REQUIRES(g_vk_cmd_mtx) {
    return mtlfx::fsrfg::present_record(cb, src, target);
}
void fsr_present_reset() { mtlfx::fsrfg::note_reset(); }
bool fsr_fallback_tick(bool lsfg_available) { return mtlfx::fsrfg::fallback_tick(lsfg_available); }
void fsr_fallback_idle() { mtlfx::fsrfg::fallback_idle(); }
void fsr_note_drawable_write(MlrMTLTexture* tex) { mtlfx::fsrfg::note_drawable_write(tex); }
void fsr_note_drawable_backing(MlrMTLTexture* tex) { mtlfx::fsrfg::note_drawable_backing(tex); }
void fsr_forget_drawable_backing(MlrMTLTexture* tex) { mtlfx::fsrfg::forget_drawable_backing(tex); }
void fsr_note_image_write(MlrMTLTexture* tex) { mtlfx::fsrfg::note_image_write(tex); }
bool fsr_hudless_wanted() { return mtlfx::fsrfg::hudless_wanted(); }
void fsr_maybe_capture_hudless(MlrMTLCommandBuffer* cb, MlrMTLTexture* tex) {
    mtlfx::fsrfg::maybe_capture_hudless(cb, tex);
}
void fsr_note_pass_end(MlrMTLTexture* tex, bool was_load, bool was_clear, uint32_t draws) {
    mtlfx::fsrfg::note_pass_end(tex, was_load, was_clear, draws);
}
void fsr_note_copy_write(MlrMTLTexture* dst) { mtlfx::fsrfg::note_copy_write(dst); }
}  // namespace

void set_dispatch_guard(const uint8_t hash[6], DispatchGuardFn fn) {
    std::memcpy(g_dispatch_guard_hash, hash, sizeof(g_dispatch_guard_hash));
    g_dispatch_guard_fn = fn;
}

void set_velocity_pass_capture(bool on) {
    if (mtlfx::fg_snap::g_vel_capture.exchange(on, std::memory_order_relaxed) == on) return;
    MLR_LOGI(kTag, "Game frame generation: motion vectors from the game's velocity pass (RG16Float next to the depth) when "
             "its interpolator gets none: %s", on ? "on (asked for by the game's profile)" : "off");
}

void set_present_fg_engine(uint32_t engine) {
    if (engine != mtlfx::fsrfg::kPresentFsr) engine = mtlfx::fsrfg::kPresentLsfg;
    const uint32_t prev = mtlfx::fsrfg::g_present_engine.exchange(engine, std::memory_order_relaxed);
    if (prev != engine) {
        MLR_LOGI(kTag, "Frame generation at present: engine %s -> %s", prev ? "FSR 3.1" : "LSFG",
                 engine ? "FSR 3.1 (built in; needs the game's MetalFX upscaler for its motion vectors)" : "LSFG");
    }
}

void set_present_fg_fsr_ui(bool hudless, bool shader_guard) {
    mtlfx::fsrfg::set_ui_options(hudless, shader_guard);
}

uint32_t present_fg_engine() { return mtlfx::fsrfg::g_present_engine.load(std::memory_order_relaxed); }

bool present_fg_fsr_chosen() { return present_fg_engine() == mtlfx::fsrfg::kPresentFsr; }

std::string present_fg_fsr_status_text() { return mtlfx::fsrfg::status_text(); }

int present_fg_fsr_hint() { return present_fg_fsr_chosen() ? mtlfx::fsrfg::hint() : 0; }

bool present_fg_lsfg_standing_in() {
    return present_fg_fsr_chosen() && mtlfx::fsrfg::g_lsfg_instead.load(std::memory_order_relaxed);
}

std::string game_fg_status_text() {
    uint64_t made[game_fg::kEngines];
    uint64_t total = 0;
    for (uint32_t i = 0; i < game_fg::kEngines; ++i) {
        made[i] = game_fg::g_made[i].load(std::memory_order_relaxed);
        total += made[i];
    }
    if (total == 0) return "";
    // The fourth generator is LSFG.
    const char* fg_name = framegen::engine_name();
    const char* const kNow[game_fg::kEngines] = {"frame copy (nothing to generate)", "from the camera",
                                                 "from the game's motion vectors", fg_name, "FSR 3.1"};
    const uint32_t last = game_fg::g_last_made.load(std::memory_order_relaxed);
    char buf[400];
    int len = std::snprintf(buf, sizeof(buf),
                            "Now: %s%s. Total: camera %llu, vectors %llu, %s %llu, FSR 3.1 %llu, copies %llu",
                            kNow[last < game_fg::kEngines ? last : 0], last == 0 ? "" : ", in between",
                            static_cast<unsigned long long>(made[1]), static_cast<unsigned long long>(made[2]), fg_name,
                            static_cast<unsigned long long>(made[3]), static_cast<unsigned long long>(made[4]),
                            static_cast<unsigned long long>(made[0]));
    // ". <engine>: <why>" = the chosen engine made no frame (the panel shows the line as a warning).
    const uint32_t chosen = game_fg::g_engine.load(std::memory_order_relaxed);
    const char* why = nullptr;
    const char* who = fg_name;
    if (chosen == game_fg::kEngineLsfg && last != game_fg::kEngineLsfg) {
        why = mtlfx::g_lsfg_why.load(std::memory_order_relaxed);
    } else if (chosen == game_fg::kEngineFsr && last != game_fg::kEngineFsr) {
        why = mtlfx::g_fsr_why.load(std::memory_order_relaxed);
        who = "FSR 3.1";
    }
    if (why && len > 0 && static_cast<size_t>(len) < sizeof(buf)) {
        std::snprintf(buf + len, sizeof(buf) - static_cast<size_t>(len), ". %s: %s", who, why);
    }
    return buf;
}
