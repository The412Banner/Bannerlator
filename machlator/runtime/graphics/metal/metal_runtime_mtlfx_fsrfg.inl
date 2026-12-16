// Part of metal_runtime_mtlfx.inl (included inside namespace mtlfx, after fgen and before the second part of fg_snap):
// AMD FSR 3.1 frame generation.
//
// AMD FidelityFX Frame Interpolation 1.1.3 and Optical Flow 1.1.2 (SDK 1.1.4, MIT; runtime/third_party/fsr3,
// THIRD_PARTY_NOTICES.md): AMD's own compute passes, compiled by tools/build_fsr3_shaders.py into
// shaders/fsr3fi_*.spv.inc and shaders/fsr3of_*.spv.inc, recorded the way AMD's host code records them
// (ffx_frameinterpolation.cpp: ffxFrameInterpolationPrepare / ffxFrameInterpolationDispatch; ffx_opticalflow.cpp:
// dispatch). The set layouts come from the bindings the script read back from each pass (fsr3fi_bindings.inc,
// fsr3of_bindings.inc); AMD's resource names are mapped to images by kFiNames / kOfNames. The changes to AMD's shaders
// are listed in runtime/third_party/README.md.
//
// One generated frame per game frame, halfway between the previous and the current one (AMD's interpolation has no
// other position). Three steps, as in AMD's library:
//   1. prepare (render thread, at the MetalFX upscaler's encode, from fg_snap::record_locked): this frame's depth and
//      motion vectors -> dilated depth, dilated motion vectors, depth of the previous frame reconstructed from them
//      (g_prep, one set per snapshot of the fg_snap ring);
//   2. optical flow (present thread): block motion between the previous and the current colour, seven pyramid levels,
//      and its scene change detection;
//   3. interpolation (present thread): the game's vectors and the optical flow as two vector fields of the frame in
//      between, disocclusion from the depths, the two colours blended along them, holes filled from a colour pyramid.
// The colour of each frame is copied into one of two images of ours (st->src), so the passes read it as stored
// (display-encoded bytes of an sRGB texture too) and the previous frame is still there one frame later.
//
// Two users, never in one frame (the present path pauses while the game's own frame generation runs):
//   * the game's own frame generation (MTLFXFrameInterpolator, set_game_fg engine 4): colour without the interface,
//     the camera from the game's matrices, the frame copied into the interpolator's output (interpolate());
//   * the present path (set_present_fg_engine 1) for any game that runs the MetalFX temporal upscaler: the final
//     frame with its interface, an assumed camera as for the FSR 3.1 upscaler, the frame written into a target of
//     fg_present and shown through the same pacing as LSFG's (present_plan() / present_record()).
// Without motion vectors (the game does not run the MetalFX upscaler) there is nothing to prepare and no frame is made.
namespace fsrfg {

constexpr uint32_t kFiDilateSpv[] = {
#include "shaders/fsr3fi_reconstruct_and_dilate.spv.inc"
};
constexpr uint32_t kFiSetupSpv[] = {
#include "shaders/fsr3fi_setup.spv.inc"
};
constexpr uint32_t kFiReconDepthSpv[] = {
#include "shaders/fsr3fi_reconstruct_previous_depth.spv.inc"
};
constexpr uint32_t kFiGameFieldSpv[] = {
#include "shaders/fsr3fi_game_motion_vector_field.spv.inc"
};
constexpr uint32_t kFiGamePyramidSpv[] = {
#include "shaders/fsr3fi_game_vector_field_inpainting_pyramid.spv.inc"
};
constexpr uint32_t kFiFlowFieldSpv[] = {
#include "shaders/fsr3fi_optical_flow_vector_field.spv.inc"
};
constexpr uint32_t kFiDisocclusionSpv[] = {
#include "shaders/fsr3fi_disocclusion_mask.spv.inc"
};
constexpr uint32_t kFiInterpSpv[] = {
#include "shaders/fsr3fi_interpolation.spv.inc"
};
constexpr uint32_t kFiColorPyramidSpv[] = {
#include "shaders/fsr3fi_inpainting_pyramid.spv.inc"
};
constexpr uint32_t kFiInpaintSpv[] = {
#include "shaders/fsr3fi_inpainting.spv.inc"
};
constexpr uint32_t kFiInterp16Spv[] = {
#include "shaders/fsr3fi_interpolation_f16.spv.inc"
};
constexpr uint32_t kFiInpaint16Spv[] = {
#include "shaders/fsr3fi_inpainting_f16.spv.inc"
};
constexpr uint32_t kOfLumaSpv[] = {
#include "shaders/fsr3of_prepare_luma.spv.inc"
};
constexpr uint32_t kOfPyramidSpv[] = {
#include "shaders/fsr3of_luminance_pyramid.spv.inc"
};
constexpr uint32_t kOfScdHistSpv[] = {
#include "shaders/fsr3of_scd_histogram.spv.inc"
};
constexpr uint32_t kOfScdDivSpv[] = {
#include "shaders/fsr3of_scd_divergence.spv.inc"
};
constexpr uint32_t kOfSearchSpv[] = {
#include "shaders/fsr3of_search.spv.inc"
};
constexpr uint32_t kOfFilterSpv[] = {
#include "shaders/fsr3of_filter.spv.inc"
};
constexpr uint32_t kOfScaleSpv[] = {
#include "shaders/fsr3of_scale.spv.inc"
};

// The passes: frame interpolation in the order of fsr3fi_bindings.inc (PASSES of tools/build_fsr3_shaders.py), then
// optical flow in the order of fsr3of_bindings.inc.
enum Prog : uint32_t {
    kFiDilate, kFiSetup, kFiReconDepth, kFiGameField, kFiGamePyramid, kFiFlowField, kFiDisocclusion, kFiInterp,
    kFiColorPyramid, kFiInpaint, kFiInterp16, kFiInpaint16,
    kOfLuma, kOfPyramid, kOfScdHist, kOfScdDiv, kOfSearch, kOfFilter, kOfScale,
    kProgs
};
constexpr uint32_t kOfFirst = kOfLuma;
constexpr const uint32_t* kSpv[kProgs] = {
    kFiDilateSpv, kFiSetupSpv,        kFiReconDepthSpv, kFiGameFieldSpv, kFiGamePyramidSpv, kFiFlowFieldSpv,
    kFiDisocclusionSpv, kFiInterpSpv, kFiColorPyramidSpv, kFiInpaintSpv, kFiInterp16Spv,   kFiInpaint16Spv,
    kOfLumaSpv, kOfPyramidSpv,        kOfScdHistSpv,    kOfScdDivSpv,    kOfSearchSpv,      kOfFilterSpv,
    kOfScaleSpv};
constexpr size_t kSpvBytes[kProgs] = {
    sizeof(kFiDilateSpv), sizeof(kFiSetupSpv),        sizeof(kFiReconDepthSpv), sizeof(kFiGameFieldSpv),
    sizeof(kFiGamePyramidSpv), sizeof(kFiFlowFieldSpv), sizeof(kFiDisocclusionSpv), sizeof(kFiInterpSpv),
    sizeof(kFiColorPyramidSpv), sizeof(kFiInpaintSpv), sizeof(kFiInterp16Spv),   sizeof(kFiInpaint16Spv),
    sizeof(kOfLumaSpv), sizeof(kOfPyramidSpv),        sizeof(kOfScdHistSpv),    sizeof(kOfScdDivSpv),
    sizeof(kOfSearchSpv), sizeof(kOfFilterSpv),       sizeof(kOfScaleSpv)};

enum Kind : uint8_t { kSampled, kStorage, kSampler, kUniform, kBuffer, kKinds };
struct Binding {
    uint8_t pass, binding;
    Kind kind;
    const char* name;
};
constexpr Binding kFiBindings[] = {
#include "shaders/fsr3fi_bindings.inc"
};
constexpr Binding kOfBindings[] = {
#include "shaders/fsr3of_bindings.inc"
};

constexpr uint32_t kLevels = 7;    // AMD's OpticalFlowMaxPyramidLevels (its advancedAlgorithmIterations)
constexpr uint32_t kPyrMips = 12;  // rw_inpainting_pyramid0..11 (the passes bind no more)

// What a binding is given. kOfLevel*: per pyramid level (and pass) of the optical flow, see of_level_view().
enum Res : uint8_t {
    kInDepth, kInMotion,                 // the game's textures (prepare only)
    kDilDepth, kDilMv, kReconPrev,       // the prepared set of the frame
    kReconInterp, kGameX, kGameY, kFlowX, kFlowY, kDisocclusion, kPyramid, kPyrMip0, kDistortion = kPyrMip0 + kPyrMips,
    kPrevSrc, kCurSrc, kPresentSrc, kUiMask, kOutput, kFlowVector, kScdOut, kScdHist, kScdPrev, kScdTemp, kCounters,
    kOfIn0, kOfLevelIn = kOfIn0 + kLevels, kOfLevelPrevIn, kOfLevelWrite, kOfLevelPrev, kOfLevelRead, kOfLevelNext,
    kCbFi, kCbPyramid, kCbOf, kLinearSampler, kResCount
};
struct Named {
    const char* name;
    Res res;
};
// AMD's names (ffx_frameinterpolation_callbacks_glsl.h) and the identifiers ffx_frameinterpolation.cpp gives them.
constexpr Named kFiNames[] = {
    {"r_input_depth", kInDepth}, {"r_input_motion_vectors", kInMotion},
    {"r_dilated_depth", kDilDepth}, {"rw_dilated_depth", kDilDepth},
    {"r_dilated_motion_vectors", kDilMv}, {"rw_dilated_motion_vectors", kDilMv},
    {"r_reconstructed_depth_previous_frame", kReconPrev}, {"rw_reconstructed_depth_previous_frame", kReconPrev},
    {"r_reconstructed_depth_interpolated_frame", kReconInterp}, {"rw_reconstructed_depth_interpolated_frame", kReconInterp},
    {"r_game_motion_vector_field_x", kGameX}, {"rw_game_motion_vector_field_x", kGameX},
    {"r_game_motion_vector_field_y", kGameY}, {"rw_game_motion_vector_field_y", kGameY},
    {"r_optical_flow_motion_vector_field_x", kFlowX}, {"rw_optical_flow_motion_vector_field_x", kFlowX},
    {"r_optical_flow_motion_vector_field_y", kFlowY}, {"rw_optical_flow_motion_vector_field_y", kFlowY},
    {"r_disocclusion_mask", kDisocclusion}, {"rw_disocclusion_mask", kDisocclusion},
    {"r_inpainting_pyramid", kPyramid},
    {"rw_inpainting_pyramid0", Res(kPyrMip0)}, {"rw_inpainting_pyramid1", Res(kPyrMip0 + 1)},
    {"rw_inpainting_pyramid2", Res(kPyrMip0 + 2)}, {"rw_inpainting_pyramid3", Res(kPyrMip0 + 3)},
    {"rw_inpainting_pyramid4", Res(kPyrMip0 + 4)}, {"rw_inpainting_pyramid5", Res(kPyrMip0 + 5)},
    {"rw_inpainting_pyramid6", Res(kPyrMip0 + 6)}, {"rw_inpainting_pyramid7", Res(kPyrMip0 + 7)},
    {"rw_inpainting_pyramid8", Res(kPyrMip0 + 8)}, {"rw_inpainting_pyramid9", Res(kPyrMip0 + 9)},
    {"rw_inpainting_pyramid10", Res(kPyrMip0 + 10)}, {"rw_inpainting_pyramid11", Res(kPyrMip0 + 11)},
    {"r_input_distortion_field", kDistortion},
    {"r_previous_interpolation_source", kPrevSrc}, {"r_current_interpolation_source", kCurSrc},
    // Without Auto-HUDLess (HUDLessAttachedFactor 0) bound to kCurSrc; with Auto-HUDLess (HUDLessAttachedFactor 1)
    // bound directly to the final presented drawable (with UI) while kPrevSrc / kCurSrc hold the clean HUD-less scene.
    {"r_present_backbuffer", kPresentSrc},
    {"rw_mlr_ui_mask", kUiMask},
    {"r_output", kOutput}, {"rw_output", kOutput},
    {"r_optical_flow", kFlowVector}, {"r_optical_flow_scd", kScdOut},
    {"r_counters", kCounters}, {"rw_counters", kCounters},
    {"cbFI", kCbFi}, {"cbInpaintingPyramid", kCbPyramid}, {"s_LinearClamp", kLinearSampler},
};
// AMD's names (ffx_opticalflow_callbacks_glsl.h) and the bindings ffx_opticalflow.cpp gives them.
constexpr Named kOfNames[] = {
    {"r_input_color", kCurSrc},
    {"rw_optical_flow_input", Res(kOfIn0)}, {"rw_optical_flow_input_level_1", Res(kOfIn0 + 1)},
    {"rw_optical_flow_input_level_2", Res(kOfIn0 + 2)}, {"rw_optical_flow_input_level_3", Res(kOfIn0 + 3)},
    {"rw_optical_flow_input_level_4", Res(kOfIn0 + 4)}, {"rw_optical_flow_input_level_5", Res(kOfIn0 + 5)},
    {"rw_optical_flow_input_level_6", Res(kOfIn0 + 6)},
    {"r_optical_flow_input", kOfLevelIn}, {"r_optical_flow_previous_input", kOfLevelPrevIn},
    {"rw_optical_flow", kOfLevelWrite}, {"r_optical_flow_previous", kOfLevelPrev}, {"r_optical_flow", kOfLevelRead},
    {"rw_optical_flow_next_level", kOfLevelNext},
    {"rw_optical_flow_scd_histogram", kScdHist}, {"rw_optical_flow_scd_previous_histogram", kScdPrev},
    {"rw_optical_flow_scd_temp", kScdTemp}, {"rw_optical_flow_scd_output", kScdOut},
    {"cbOF", kCbOf},
};

// cbFI (std140) = AMD's FrameInterpolationConstants (ffx_frameinterpolation_private.h).
struct FiConstants {
    int32_t render[2], display[2];
    float display_rcp[2], camera_near, camera_far;
    int32_t upscaler_target[2], mode, reset;
    float device_to_view[4];
    float delta_time;
    int32_t hudless, distortion_size[2];
    float flow_scale[2];
    int32_t flow_block;
    uint32_t dispatch_flags;
    int32_t max_render[2], flow_half_res, instances;
    int32_t rect_base[2], rect_size[2];
    float debug_bar[3];
    uint32_t transfer;
    float min_max_luminance[2], tan_half_fov;
    int32_t output_bgr;  // AMD's _pad1: Machlator's "the output holds its colour in BGRA byte order" (the callbacks)
    float jitter[2], mv_scale[2];
};
static_assert(sizeof(FiConstants) == 176, "must match cbFI in ffx_frameinterpolation_callbacks_glsl.h");
// cbInpaintingPyramid = AMD's InpaintingPyramidConstants.
struct PyramidConstants {
    uint32_t mips, groups, offset[2];
};
// cbOF = AMD's OpticalflowConstants (ffx_opticalflow_private.h).
struct OfConstants {
    int32_t luma_size[2];
    uint32_t level, level_count;
    uint32_t frame_index, transfer;
    float min_max_luminance[2];
};
static_assert(sizeof(OfConstants) == 32, "must match cbOF in ffx_opticalflow_callbacks_glsl.h");

// Uniform blocks of one frame's ring slot, each at a 256-byte offset (minUniformBufferOffsetAlignment); behind the
// frame slots one block per prepare slot (cbFI of the prepare pass, written on the render thread).
constexpr uint32_t kFrames = 16;  // ring slots: a set or a block is written again 16 frames later
constexpr VkDeviceSize kBlock = 256;
enum Block : uint32_t { kBlkFi, kBlkPyrGame, kBlkPyrColor, kBlkOf0, kBlocks = kBlkOf0 + kLevels };
constexpr VkDeviceSize kFrameBytes = kBlocks * kBlock;
constexpr VkDeviceSize frame_block(uint32_t slot, uint32_t blk) { return slot * kFrameBytes + blk * kBlock; }
constexpr VkDeviceSize prep_block(uint32_t slot) { return kFrames * kFrameBytes + slot * kBlock; }

// The camera the depth passes assume when the game gives none (the present path), as for the FSR 3.1 upscaler:
// horizontal field of view 80 degrees, near plane 0.1 m, reversed depth infinite, standard depth far plane 1000 m.
constexpr float kTanHalfFovX = 0.8391f;
constexpr float kNear = 0.1f, kFar = 1000.0f;
struct Camera {
    float near_m = kNear, far_m = kFar;
    bool finite = false;
    float tan_half_fov_x = kTanHalfFovX;
};

// --- settings ---------------------------------------------------------------------------------------------------
constexpr uint32_t kPresentLsfg = 0, kPresentFsr = 1;
constexpr uint32_t kDispatchUiGuardBit = 1u << 16;  // FFX_FRAMEINTERPOLATION_DISPATCH_MLR_UI_GUARD
std::atomic<uint32_t> g_present_engine{kPresentLsfg};  // set_present_fg_engine
std::atomic<bool> g_ui_hudless{false};                 // Auto-HUDLess capture before first UI Load pass (off by default)
std::atomic<bool> g_ui_shader{false};                  // Shader-side UI stabilization (off by default)
std::atomic<bool> g_ui_reset_pending{false};           // UI switch flipped from JNI: restart history on present thread
// The present path asks for FSR frame generation (the engine and a multiplier: FSR makes one frame, x3 counts as x2).
bool present_on() {
    return g_present_engine.load(std::memory_order_relaxed) == kPresentFsr && framegen::multiplier() >= 2;
}
bool hudless_wanted() {
    return g_ui_hudless.load(std::memory_order_relaxed) && present_on();
}
// Someone will read the prepared depth / motion of a frame: fg_snap::record_locked then runs prepare_locked().
bool prepare_wanted() {
    return present_on() || game_fg::g_engine.load(std::memory_order_relaxed) == game_fg::kEngineFsr;
}

// --- pipelines --------------------------------------------------------------------------------------------------
std::mutex g_pmtx;
VkDevice g_dev = VK_NULL_HANDLE;
bool g_ready = false, g_failed = false;
VkSampler g_sampler = VK_NULL_HANDLE;  // AMD's s_LinearClamp
VkDescriptorSetLayout g_dsl[kProgs]{};
VkPipelineLayout g_layout[kProgs]{};
VkPipeline g_pipe[kProgs]{};
VkPipeline g_dilate_std_depth = VK_NULL_HANDLE;  // the prepare pass for standard (not reversed) depth
VkDescriptorPool g_pool = VK_NULL_HANDLE;
VkDescriptorSet g_sets[kProgs][kFrames][kLevels]{};  // [pass][ring slot][pyramid level, 0 for the others]
vk::VkAllocatedBuffer g_ubo{};       // uniform blocks (frame_block / prep_block), host-coherent
vk::VkAllocatedBuffer g_counters{};  // AMD's FI_Counters: two words (SPD counter, frames since the last reset)
struct Use {
    uint32_t binding;
    Kind kind;
    Res res;
};
std::vector<Use> g_uses[kProgs];
size_t g_image_bindings = 0;  // image descriptors of all sets of one frame (the size of write_frame's arrays)
std::atomic<uint32_t> g_frame_next{0}, g_prep_next{0};

constexpr uint32_t instances(uint32_t p) { return p == kOfSearch || p == kOfFilter || p == kOfScale ? kLevels : 1; }

VkDescriptorType vk_type(Kind k) {
    switch (k) {
        case kSampled: return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        case kStorage: return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        case kSampler: return VK_DESCRIPTOR_TYPE_SAMPLER;
        case kBuffer: return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        default: return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    }
}

std::atomic<const char*> g_why{nullptr};  // why the last frame was not made (the status lines)
std::atomic<uint64_t> g_stat_made{0}, g_stat_fed{0};  // frames interpolated / frames the passes saw
std::atomic<uint64_t> g_stat_hudless_used{0}, g_stat_ui_frames{0};  // frames interpolated with HUDLess / since toggle

// Formats AMD's images use (their storage format qualifiers need shaderStorageImageExtendedFormats).
bool device_supports() {
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    vkGetPhysicalDeviceFeatures2(g_vk->physical_device(), &f2);
    if (!f2.features.shaderStorageImageExtendedFormats) {
        MLR_LOGE(kTag, "FSR frame generation: the device lacks shaderStorageImageExtendedFormats; unavailable");
        return false;
    }
    struct Need {
        VkFormat fmt;
        bool filter, atomic;
    };
    const Need fmts[] = {
        {VK_FORMAT_R8_UINT, false, false},   {VK_FORMAT_R16G16_SINT, false, false}, {VK_FORMAT_R32_UINT, false, true},
        {VK_FORMAT_R32_SFLOAT, false, false}, {VK_FORMAT_R8G8_UNORM, true, false},   {VK_FORMAT_R16G16_SFLOAT, false, false},
        {VK_FORMAT_R8G8B8A8_UNORM, true, false}, {VK_FORMAT_R16G16B16A16_SFLOAT, true, false},
    };
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    for (const Need& n : fmts) {
        const VkFormatFeatureFlags have = vk_format_features(n.fmt);
        if ((have & need) != need || (n.filter && !(have & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) ||
            (n.atomic && !(have & VK_FORMAT_FEATURE_STORAGE_IMAGE_ATOMIC_BIT))) {
            MLR_LOGE(kTag, "FSR frame generation: VkFormat %d lacks storage / sampling / filtering / atomics (features "
                     "0x%x); unavailable", static_cast<int>(n.fmt), static_cast<unsigned>(have));
            return false;
        }
    }
    return true;
}

// Pipelines, set layouts (from the bindings tables), the descriptor rings, the uniform and counter buffers. May take a
// second the first time (19 compute pipelines): callers run it outside the recording lock.
bool ensure() {
    std::lock_guard lock(g_pmtx);
    if (!g_vk || g_vk->device() == VK_NULL_HANDLE) return false;
    VkDevice dev = g_vk->device();
    if (g_dev != dev) {
        g_dev = dev;
        g_ready = g_failed = false;
        g_sampler = VK_NULL_HANDLE;
        g_pool = VK_NULL_HANDLE;
        g_dilate_std_depth = VK_NULL_HANDLE;
        g_ubo = {};
        g_counters = {};
        for (uint32_t p = 0; p < kProgs; ++p) {
            g_dsl[p] = VK_NULL_HANDLE;
            g_layout[p] = VK_NULL_HANDLE;
            g_pipe[p] = VK_NULL_HANDLE;
            g_uses[p].clear();
        }
        g_image_bindings = 0;
    }
    if (g_ready) return true;
    if (g_failed) return false;
    g_failed = true;  // until everything below succeeds
    if (!device_supports()) return false;
    const auto t0 = std::chrono::steady_clock::now();

    // Every binding of every pass must be one this file knows (a new AMD version may add some).
    const auto map = [](const Binding& b, const Named* first, const Named* last, uint32_t base, const char* set) {
        const Named* n = std::find_if(first, last, [&](const Named& x) { return std::strcmp(x.name, b.name) == 0; });
        if (n == last) {
            MLR_LOGE(kTag, "FSR frame generation: %s pass %u binding %u '%s' is not mapped to a resource; unavailable",
                     set, b.pass, b.binding, b.name);
            return false;
        }
        g_uses[base + b.pass].push_back({b.binding, b.kind, n->res});
        return true;
    };
    for (const Binding& b : kFiBindings) {
        if (!map(b, std::begin(kFiNames), std::end(kFiNames), 0, "interpolation")) return false;
    }
    for (const Binding& b : kOfBindings) {
        if (!map(b, std::begin(kOfNames), std::end(kOfNames), kOfFirst, "optical flow")) return false;
    }

    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = VK_LOD_CLAMP_NONE;
    bool ok = vkCreateSampler(dev, &sci, nullptr, &g_sampler) == VK_SUCCESS;

    uint32_t counts[kKinds]{};
    uint32_t total_sets = 0;
    for (uint32_t p = 0; p < kProgs && ok; ++p) {
        VkDescriptorSetLayoutBinding lb[24]{};
        VkDescriptorBindingFlags bf[24]{};
        const uint32_t n = static_cast<uint32_t>(g_uses[p].size());
        if (n > 24) return false;
        for (uint32_t i = 0; i < n; ++i) {
            const Use& u = g_uses[p][i];
            lb[i] = {u.binding, vk_type(u.kind), 1, VK_SHADER_STAGE_COMPUTE_BIT, u.kind == kSampler ? &g_sampler : nullptr};
            // Images change every frame in a ring slot that an older command buffer may still use: update-after-bind
            // (as the upscalers). The buffer descriptors are written once and the sampler is immutable.
            const bool image = u.kind == kSampled || u.kind == kStorage;
            bf[i] = image ? VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT : 0;
            counts[u.kind] += instances(p);
            if (image) g_image_bindings += instances(p);
        }
        total_sets += instances(p);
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

    // Specialization constant 0 of the interpolation callbacks: standard depth, flipped on load (one more pipeline of
    // the prepare pass, the only one that reads the game's depth).
    const VkSpecializationMapEntry spec_entry{0, 0, sizeof(VkBool32)};
    const VkBool32 spec_values[2] = {VK_FALSE, VK_TRUE};
    const VkSpecializationInfo spec[2] = {{1, &spec_entry, sizeof(VkBool32), &spec_values[0]},
                                          {1, &spec_entry, sizeof(VkBool32), &spec_values[1]}};
    VkShaderModule sm[kProgs]{};
    for (uint32_t p = 0; p < kProgs && ok; ++p) {
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = kSpvBytes[p];
        smci.pCode = kSpv[p];
        ok = vkCreateShaderModule(dev, &smci, nullptr, &sm[p]) == VK_SUCCESS;
    }
    if (ok) {
        VkComputePipelineCreateInfo cpci[kProgs + 1]{};
        for (uint32_t i = 0; i <= kProgs; ++i) {
            const uint32_t p = i < kProgs ? i : static_cast<uint32_t>(kFiDilate);
            cpci[i].sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
            cpci[i].stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT,
                             sm[p], "main", p < kOfFirst ? &spec[i < kProgs ? 0 : 1] : nullptr};
            cpci[i].layout = g_layout[p];
        }
        VkPipeline pipes[kProgs + 1]{};
        ok = vkCreateComputePipelines(dev, g_vk->pipeline_cache(), kProgs + 1, cpci, nullptr, pipes) == VK_SUCCESS;
        for (uint32_t p = 0; p < kProgs; ++p) g_pipe[p] = pipes[p];
        g_dilate_std_depth = pipes[kProgs];
    }
    for (VkShaderModule m : sm) {
        if (m != VK_NULL_HANDLE) vkDestroyShaderModule(dev, m, nullptr);
    }

    if (ok) {
        VkDescriptorPoolSize ps[kKinds];
        uint32_t nps = 0;
        for (uint32_t k = 0; k < kKinds; ++k) {
            if (counts[k]) ps[nps++] = {vk_type(static_cast<Kind>(k)), counts[k] * kFrames};
        }
        VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpci.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
        dpci.maxSets = total_sets * kFrames;
        dpci.poolSizeCount = nps;
        dpci.pPoolSizes = ps;
        ok = vkCreateDescriptorPool(dev, &dpci, nullptr, &g_pool) == VK_SUCCESS;
    }
    for (uint32_t p = 0; p < kProgs && ok; ++p) {
        for (uint32_t slot = 0; slot < kFrames && ok; ++slot) {
            VkDescriptorSetLayout layouts[kLevels];
            for (VkDescriptorSetLayout& l : layouts) l = g_dsl[p];
            VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, g_pool, instances(p),
                                             layouts};
            ok = vkAllocateDescriptorSets(dev, &dsai, g_sets[p][slot]) == VK_SUCCESS;
        }
    }
    const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    ok = ok && g_vk->create_buffer(kFrames * kFrameBytes + kFrames * kBlock, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, host,
                                   g_ubo) &&
         g_ubo.mapped != nullptr &&
         g_vk->create_buffer(64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, host, g_counters) && g_counters.mapped != nullptr;
    if (ok) {
        std::memset(g_counters.mapped, 0, 64);
        // Each slot's sets point at that slot's uniform blocks (and at the counters) for good; a frame only rewrites
        // the blocks. The prepare pass has its own slots; the two pyramid passes and the optical-flow levels their own
        // blocks.
        std::vector<VkDescriptorBufferInfo> infos;
        std::vector<VkWriteDescriptorSet> writes;
        infos.reserve(kProgs * kFrames * kLevels * 3);
        for (uint32_t p = 0; p < kProgs; ++p) {
            for (uint32_t slot = 0; slot < kFrames; ++slot) {
                for (uint32_t inst = 0; inst < instances(p); ++inst) {
                    for (const Use& u : g_uses[p]) {
                        if (u.kind != kUniform && u.kind != kBuffer) continue;
                        VkDescriptorBufferInfo bi{g_ubo.buffer, 0, 0};
                        if (u.res == kCounters) {
                            bi = {g_counters.buffer, 0, VK_WHOLE_SIZE};
                        } else if (u.res == kCbFi) {
                            bi.offset = p == kFiDilate ? prep_block(slot) : frame_block(slot, kBlkFi);
                            bi.range = sizeof(FiConstants);
                        } else if (u.res == kCbPyramid) {
                            bi.offset = frame_block(slot, p == kFiGamePyramid ? kBlkPyrGame : kBlkPyrColor);
                            bi.range = sizeof(PyramidConstants);
                        } else {
                            bi.offset = frame_block(slot, kBlkOf0 + inst);
                            bi.range = sizeof(OfConstants);
                        }
                        infos.push_back(bi);
                        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                        w.dstSet = g_sets[p][slot][inst];
                        w.dstBinding = u.binding;
                        w.descriptorCount = 1;
                        w.descriptorType = vk_type(u.kind);
                        w.pBufferInfo = &infos.back();
                        writes.push_back(w);
                    }
                }
            }
        }
        vkUpdateDescriptorSets(dev, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
    }
    if (!ok) {
        MLR_LOGE(kTag, "FSR frame generation: Vulkan pipeline / descriptor setup failed; unavailable");
        return false;
    }
    g_failed = false;
    g_ready = true;
    size_t spv = 0;
    for (size_t b : kSpvBytes) spv += b;
    MLR_LOGI(kTag, "FSR frame generation: %u compute pipelines ready in %.0f ms (AMD frame interpolation 1.1.3 + "
             "optical flow 1.1.2; %zu bytes of SPIR-V, %zu bindings, %u descriptor sets per frame)",
             static_cast<unsigned>(kProgs + 1),
             std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(), spv,
             std::size(kFiBindings) + std::size(kOfBindings), total_sets);
    return true;
}

// --- images -----------------------------------------------------------------------------------------------------
bool make(vk::VkAllocatedImage& img, uint32_t w, uint32_t h, VkFormat fmt, const char* what, uint32_t mips = 1,
          VkImageUsageFlags usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                    VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT) {
    if (!g_vk->create_image(std::max(1u, w), std::max(1u, h), mips, 1, fmt, usage, VK_IMAGE_ASPECT_COLOR_BIT, img)) {
        MLR_LOGE(kTag, "FSR frame generation: %s image %ux%u (VkFormat %d) creation failed", what, w, h,
                 static_cast<int>(fmt));
        img = {};
        return false;
    }
    img.current_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    return true;
}

constexpr uint32_t round16(uint32_t v) { return std::max(64u, (v + 15u) & ~15u); }

// The prepared depth / motion of one snapshot of the fg_snap ring (the same index). Guarded by fg_snap::g_mtx.
struct Prep {
    vk::VkAllocatedImage dil_depth{}, dil_mv{}, recon{};  // R32F, RG16F, R32UI; img.view: 2D
    vk::VkAllocatedImage hudless{};  // optional clean tone-mapped frame captured before the first UI Load pass
    VkFormat hudless_fmt = VK_FORMAT_UNDEFINED;
    uint32_t hw = 0, hh = 0;
    uint64_t hudless_seq = 0;  // matches `seq` when `hudless` holds this snapshot's HUD-less frame
    uint32_t w = 0, h = 0;     // image size
    uint32_t cw = 0, ch = 0;   // the frame in them (top-left)
    uint64_t seq = 0;          // the fg_snap snapshot they belong to (0 = none)
    int64_t taken_ns = 0;
};
Prep g_prep[fg_snap::kRing];
// One size for all sets (fg_snap::g_mtx). Until 2026-12-10 each set grew on its own: with dynamic resolution they could
// end up with different sizes, and the state, which is made for the set's size, was then rebuilt at every change.
uint32_t g_prep_w = 0, g_prep_h = 0;
constexpr int64_t kRetryNs = 5'000'000'000LL;  // after images could not be made: the next try
int64_t g_prep_retry_ns = 0;                   // fg_snap::g_mtx
uint64_t g_present_consumed = 0;  // newest snapshot the present path used (fg_snap::g_mtx)
std::atomic<uint64_t> g_newest_prep_seq{0};   // the snapshot prepare_locked prepared last (note_drawable_write)
std::atomic<int64_t> g_newest_prep_ns{0};     // when (mono_now_ns; 0 = never): the game's vectors still arrive
std::atomic<bool> g_drawable_tagged{false};   // the game's drawable writes carry snapshot numbers (note_drawable_write)
std::atomic<bool> g_drawable_load_seen{false};  // UI Load passes target fg_drawable directly (no intermediate RT scan)
std::atomic<uint32_t> g_screen_w{0}, g_screen_h{0};
std::atomic<int32_t> g_screen_fmt{0};
struct PrepView {
    VkImageView dil_depth = VK_NULL_HANDLE, dil_mv = VK_NULL_HANDLE, recon = VK_NULL_HANDLE;
    VkImage hudless_img = VK_NULL_HANDLE;
    VkFormat hudless_fmt = VK_FORMAT_UNDEFINED;
    uint32_t hw = 0, hh = 0;
    bool has_hudless = false;
    uint32_t w = 0, h = 0, cw = 0, ch = 0;
    uint64_t seq = 0;
};

bool source_format(VkFormat fmt, VkFormat& src_fmt, bool& out16);

// Step 1 (render thread; caller holds fg_snap::g_mtx and no RecGuard): AMD's reconstruct-and-dilate pass on the game's
// depth and motion vectors of this frame, into the set of ring slot `ring` (snapshot `seq`). mx / my: motion value ->
// UV of the frame (previous position = current + motion); dw x dh: the size the frame is shown at (AMD's display size:
// vectors shorter than a tenth of a display pixel count as none).
bool prepare_locked(MlrMTLCommandBuffer* cb, uint32_t ring, uint64_t seq, MlrMTLTexture* depth, MlrMTLTexture* motion,
                    uint32_t cw, uint32_t ch, float mx, float my, bool reversed, uint32_t dw, uint32_t dh) {
    if (!cb || cb->cmd == VK_NULL_HANDLE || !depth || !motion || depth->array_view == VK_NULL_HANDLE ||
        motion->array_view == VK_NULL_HANDLE) {
        return false;
    }
    if (!ensure()) return false;
    Prep& pr = g_prep[ring % fg_snap::kRing];
    pr.seq = 0;
    pr.hudless_seq = 0;
    if (cw > g_prep_w || ch > g_prep_h) {
        // The first size is the frame's. One that grows later is dynamic resolution: the most it can need at once (the
        // depth texture, at most the size the frame is shown at), so that the images are made again only once.
        uint32_t nw = cw, nh = ch;
        if (g_prep_w != 0) {
            const uint32_t tw = static_cast<uint32_t>(depth->width), th = static_cast<uint32_t>(depth->height);
            nw = std::max(cw, dw ? std::min(tw, dw) : tw);
            nh = std::max(ch, dh ? std::min(th, dh) : th);
        }
        g_prep_w = std::max(g_prep_w, round16(nw));
        g_prep_h = std::max(g_prep_h, round16(nh));
    }
    if (pr.dil_depth.image == VK_NULL_HANDLE || pr.w != g_prep_w || pr.h != g_prep_h) {
        const int64_t now = mono_now_ns();
        if (now < g_prep_retry_ns) return false;
        const uint32_t nw = g_prep_w, nh = g_prep_h;
        fgen::release_image(pr.dil_depth, VK_NULL_HANDLE);
        fgen::release_image(pr.dil_mv, VK_NULL_HANDLE);
        fgen::release_image(pr.recon, VK_NULL_HANDLE);
        pr.w = pr.h = 0;
        if (!make(pr.dil_depth, nw, nh, VK_FORMAT_R32_SFLOAT, "dilated depth") ||
            !make(pr.dil_mv, nw, nh, VK_FORMAT_R16G16_SFLOAT, "dilated motion") ||
            !make(pr.recon, nw, nh, VK_FORMAT_R32_UINT, "reconstructed previous depth")) {
            fgen::release_image(pr.dil_depth, VK_NULL_HANDLE);
            fgen::release_image(pr.dil_mv, VK_NULL_HANDLE);
            fgen::release_image(pr.recon, VK_NULL_HANDLE);
            g_prep_retry_ns = now + kRetryNs;
            return false;
        }
        pr.w = nw;
        pr.h = nh;
        MLR_LOGI(kTag, "FSR frame generation: prepared depth / motion images %ux%u (ring slot %u)", nw, nh,
                 ring % fg_snap::kRing);
    }

    const uint32_t slot = g_prep_next.fetch_add(1, std::memory_order_relaxed) % kFrames;
    FiConstants c{};
    c.render[0] = static_cast<int32_t>(cw);
    c.render[1] = static_cast<int32_t>(ch);
    c.display[0] = static_cast<int32_t>(dw ? dw : cw);
    c.display[1] = static_cast<int32_t>(dh ? dh : ch);
    c.display_rcp[0] = 1.0f / static_cast<float>(c.display[0]);
    c.display_rcp[1] = 1.0f / static_cast<float>(c.display[1]);
    c.max_render[0] = static_cast<int32_t>(pr.w);
    c.max_render[1] = static_cast<int32_t>(pr.h);
    c.mv_scale[0] = mx;
    c.mv_scale[1] = my;
    std::memcpy(static_cast<uint8_t*>(g_ubo.mapped) + prep_block(slot), &c, sizeof(c));

    VkDescriptorImageInfo ii[5]{};
    VkWriteDescriptorSet wr[5]{};
    uint32_t nw = 0;
    const VkDescriptorSet set = g_sets[kFiDilate][slot][0];
    for (const Use& u : g_uses[kFiDilate]) {
        if (u.kind != kSampled && u.kind != kStorage) continue;
        if (nw == 5) break;
        switch (u.res) {
            case kInDepth: ii[nw] = {VK_NULL_HANDLE, depth->array_view, tex_home_layout(depth)}; break;
            case kInMotion: ii[nw] = {VK_NULL_HANDLE, motion->array_view, tex_home_layout(motion)}; break;
            case kDilDepth: ii[nw] = {VK_NULL_HANDLE, pr.dil_depth.view, VK_IMAGE_LAYOUT_GENERAL}; break;
            case kDilMv: ii[nw] = {VK_NULL_HANDLE, pr.dil_mv.view, VK_IMAGE_LAYOUT_GENERAL}; break;
            default: ii[nw] = {VK_NULL_HANDLE, pr.recon.view, VK_IMAGE_LAYOUT_GENERAL}; break;
        }
        wr[nw].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wr[nw].dstSet = set;
        wr[nw].dstBinding = u.binding;
        wr[nw].descriptorCount = 1;
        wr[nw].descriptorType = vk_type(u.kind);
        wr[nw].pImageInfo = &ii[nw];
        ++nw;
    }
    vkUpdateDescriptorSets(g_vk->device(), nw, wr, 0, nullptr);

    {
        RecGuard rg(cb);
        flush_compute_writes_locked(cb);
        VkCommandBuffer cmd = cb->cmd;
        interp_to_home(cmd, depth);
        interp_to_home(cmd, motion);
        // The set's old contents go (the interpolation of four frames ago read them last).
        VkImageMemoryBarrier ib[3]{};
        vk::VkAllocatedImage* imgs[3] = {&pr.dil_depth, &pr.dil_mv, &pr.recon};
        for (int i = 0; i < 3; ++i) {
            ib[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            ib[i].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            ib[i].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
            ib[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            ib[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
            ib[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            ib[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            ib[i].image = imgs[i]->image;
            ib[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            imgs[i]->current_layout = VK_IMAGE_LAYOUT_GENERAL;
        }
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                             nullptr, 3, ib);
        // Inverted depth: the farthest value, for the pass's atomic max (AMD's clear before the pass).
        const VkClearColorValue zero{};
        const VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cmd, pr.recon.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rng);
        // The frame's depth / motion writes and the clear before the reads.
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                           VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT;
        vkCmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                 VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                 VK_PIPELINE_STAGE_HOST_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, reversed ? g_pipe[kFiDilate] : g_dilate_std_depth);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_layout[kFiDilate], 0, 1, &set, 0, nullptr);
        vkCmdDispatch(cmd, (cw + 7) / 8, (ch + 7) / 8, 1);
        cb->compute_desc_bound = false;
        cb->pc_known = 0;
        cb->compute_finish_pending = true;
    }
    pr.cw = cw;
    pr.ch = ch;
    pr.seq = seq;
    pr.taken_ns = mono_now_ns();
    g_newest_prep_ns.store(pr.taken_ns, std::memory_order_release);
    g_newest_prep_seq.store(seq, std::memory_order_release);
    return true;
}

// The game writes a drawable's texture (a render pass into it, a blit copy into it): the frame in it is the one whose
// upscaler pass came last on this thread, so the texture takes that snapshot's number. The present path reads it
// (tagged_prep) instead of guessing by time. Why: Lies of P (UE4) presents from a scheduled handler, which runs on the
// completion thread, and the composite is committed by the present thread after that; by then the game's RHI thread
// has often encoded the next frame's upscaler. Up to 0.2.33 the present took the newest prepared set at that moment:
// 30-60 % of the frames got the next frame's depth / motion and the frame after them none (logs of 2026-12-08: a
// generated frame on 0.4-0.7 of the game's frames, the history restarted every time, frames on screen 8 ms and then
// 30-40 ms apart).
void note_drawable_write(MlrMTLTexture* tex) {
    if (__atomic_load_n(&tex->fg_hudless_seq, __ATOMIC_ACQUIRE) != 0) return;
    const uint64_t seq = g_newest_prep_seq.load(std::memory_order_acquire);
    if (seq == 0) return;
    __atomic_store_n(&tex->fg_prep_seq, seq, __ATOMIC_RELEASE);
    g_drawable_tagged.store(true, std::memory_order_release);
}

// The images behind the drawables handed out (layer_next_drawable): a game may write its drawable through another
// texture object over the same image (a newTextureView of it, e.g. in another pixel format), which carries no
// fg_drawable flag; the write then tags the drawable's own texture, found by its VkImage. Up to 0.2.52 such writes left
// the drawable untagged, and once any write had tagged a drawable (g_drawable_tagged) every untagged frame was refused
// as "a frame shown twice" (Control, log 2026-12-09 11:40: FSR on for 15 s, not one frame made).
constexpr uint32_t kDrawableSlots = 8;
std::atomic<VkImage> g_drawable_img[kDrawableSlots]{};
std::atomic<MlrMTLTexture*> g_drawable_tex[kDrawableSlots]{};
std::atomic<uint32_t> g_drawable_next{0};
std::atomic<bool> g_view_write_logged{false};

void note_drawable_backing(MlrMTLTexture* tex) {
    if (!tex || tex->vk_img.image == VK_NULL_HANDLE) return;
    const VkImage img = tex->vk_img.image;
    for (uint32_t i = 0; i < kDrawableSlots; ++i) {
        if (g_drawable_img[i].load(std::memory_order_acquire) == img) {
            g_drawable_tex[i].store(tex, std::memory_order_release);
            return;
        }
    }
    const uint32_t i = g_drawable_next.fetch_add(1, std::memory_order_relaxed) % kDrawableSlots;
    g_drawable_img[i].store(VK_NULL_HANDLE, std::memory_order_release);
    g_drawable_tex[i].store(tex, std::memory_order_release);
    g_drawable_img[i].store(img, std::memory_order_release);
}

// A drawable texture that composite_backing_texture gave up (the layer changed size or format): out of the table
// before its last reference goes (that happens frames later: composite_backing_texture keeps it for a while).
void forget_drawable_backing(MlrMTLTexture* tex) {
    if (!tex) return;
    for (uint32_t i = 0; i < kDrawableSlots; ++i) {
        if (g_drawable_tex[i].load(std::memory_order_acquire) != tex) continue;
        g_drawable_img[i].store(VK_NULL_HANDLE, std::memory_order_release);
        MlrMTLTexture* expected = tex;
        g_drawable_tex[i].compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    }
}

// A write into `tex` (a render pass attachment or a blit destination) that is not a drawable's own texture object:
// tags the drawable whose image it is.
void note_image_write(MlrMTLTexture* tex) {
    if (!tex || tex->fg_drawable || tex->vk_img.image == VK_NULL_HANDLE || !present_on()) return;
    const VkImage img = tex->vk_img.image;
    for (uint32_t i = 0; i < kDrawableSlots; ++i) {
        if (g_drawable_img[i].load(std::memory_order_acquire) != img) continue;
        MlrMTLTexture* d = g_drawable_tex[i].load(std::memory_order_acquire);
        if (!d || d == tex || !d->fg_drawable || d->vk_img.image != img) return;
        if (!g_view_write_logged.exchange(true, std::memory_order_relaxed)) {
            MLR_LOGI(kTag, "FSR frame generation: the game writes its drawable through another texture object over the "
                     "same image (id=0x%llx, MTLPixelFormat %llu; the drawable's is 0x%llx): its writes tag the drawable",
                     static_cast<unsigned long long>(tex->gpu_id), static_cast<unsigned long long>(tex->mtl_pixel_format),
                     static_cast<unsigned long long>(d->gpu_id));
        }
        note_drawable_write(d);
        return;
    }
}

bool is_screen_rt(const MlrMTLTexture* tex) {
    if (!tex || tex->is_swapchain_image || tex->tbuf_vk != VK_NULL_HANDLE || tex->vk_img.image == VK_NULL_HANDLE ||
        tex->vk_img.depth > 1) {
        return false;
    }
    const uint32_t sw = g_screen_w.load(std::memory_order_relaxed);
    const uint32_t sh = g_screen_h.load(std::memory_order_relaxed);
    const int32_t sfmt = g_screen_fmt.load(std::memory_order_relaxed);
    if (sw == 0 || sh == 0 || sfmt == 0) return false;
    const uint32_t tw = std::max(1u, tex->vk_img.width >> tex->view_base_mip);
    const uint32_t th = std::max(1u, tex->vk_img.height >> tex->view_base_mip);
    return tw == sw && th == sh && static_cast<int32_t>(srgb_to_unorm(tex->vk_img.format)) == sfmt;
}

// End of a single-colour-attachment render pass without depth/stencil: records non-empty scene overwrites so the next
// Load pass without depth/stencil knows a complete tone-mapped scene is already in `tex` (empty 0-draw clears are ignored).
void note_pass_end(MlrMTLTexture* tex, bool was_load, bool was_clear, uint32_t draws) {
    if (!tex) return;
    if (tex->fg_drawable) {
        if (draws == 0 && was_clear && !was_load) {
            tex->fg_empty_clear = true;
            return;
        }
        if (draws > 0) tex->fg_empty_clear = false;
    }
    if (draws == 0 || was_load) return;
    if (!tex->fg_drawable && (g_drawable_load_seen.load(std::memory_order_relaxed) || !is_screen_rt(tex))) return;
    const uint64_t seq = g_newest_prep_seq.load(std::memory_order_acquire);
    if (seq != 0) __atomic_store_n(&tex->fg_base_seq, seq, __ATOMIC_RELEASE);
}

// Blit copy or MSAA resolve wrote into `dst`: marks it as holding a non-empty base image of the current frame.
void note_copy_write(MlrMTLTexture* dst) {
    if (!dst) return;
    if (dst->fg_drawable) {
        dst->fg_empty_clear = false;
        note_drawable_write(dst);
    } else if (g_drawable_load_seen.load(std::memory_order_relaxed) || !is_screen_rt(dst)) {
        return;
    }
    const uint64_t seq = g_newest_prep_seq.load(std::memory_order_acquire);
    if (seq != 0) __atomic_store_n(&dst->fg_base_seq, seq, __ATOMIC_RELEASE);
}

// Called right before a Render Pass with loadAction == Load and no depth/stencil begins (outside any RecGuard): copies
// the clean tone-mapped scene out of `tex` into the current frame's Prep slot once, before UI draws on top of it.
void maybe_capture_hudless(MlrMTLCommandBuffer* cb, MlrMTLTexture* tex) {
    if (!hudless_wanted() || !cb || cb->cmd == VK_NULL_HANDLE || !tex || tex->tbuf_vk != VK_NULL_HANDLE ||
        tex->vk_img.image == VK_NULL_HANDLE) {
        return;
    }
    const uint64_t newest = g_newest_prep_seq.load(std::memory_order_acquire);
    if (newest == 0) return;
    uint64_t seq = 0;
    if (tex->fg_drawable) {
        g_drawable_load_seen.store(true, std::memory_order_relaxed);
        if (tex->fg_empty_clear) return;
        const uint64_t base = __atomic_load_n(&tex->fg_base_seq, __ATOMIC_ACQUIRE);
        const uint64_t tagged = __atomic_load_n(&tex->fg_prep_seq, __ATOMIC_ACQUIRE);
        seq = base ? base : (tagged ? tagged : newest);
    } else {
        if (g_drawable_load_seen.load(std::memory_order_relaxed) || !is_screen_rt(tex)) return;
        seq = __atomic_load_n(&tex->fg_base_seq, __ATOMIC_ACQUIRE);
        if (seq == 0 || seq != newest) return;
    }
    if (__atomic_load_n(&tex->fg_hudless_seq, __ATOMIC_RELAXED) == seq) return;
    if (srgb_to_unorm(tex->vk_img.format) != tex->vk_img.format) return;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    bool out16 = false;
    if (!source_format(tex->vk_img.format, fmt, out16)) return;
    const uint32_t w = std::max(1u, tex->vk_img.width >> tex->view_base_mip);
    const uint32_t h = std::max(1u, tex->vk_img.height >> tex->view_base_mip);

    std::lock_guard lk(fg_snap::g_mtx);
    Prep& pr = g_prep[seq % fg_snap::kRing];
    if (pr.seq != seq || pr.hudless_seq == seq) return;
    if (pr.hudless.image == VK_NULL_HANDLE || pr.hw != w || pr.hh != h || pr.hudless_fmt != fmt) {
        fgen::release_image(pr.hudless, VK_NULL_HANDLE);
        pr.hw = pr.hh = 0;
        pr.hudless_fmt = VK_FORMAT_UNDEFINED;
        const VkImageUsageFlags copy_u = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                         VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (!make(pr.hudless, w, h, fmt, "HUD-less snapshot", 1, copy_u)) return;
        pr.hw = w;
        pr.hh = h;
        pr.hudless_fmt = fmt;
        MLR_LOGI(kTag, "FSR frame generation: Auto-HUDLess snapshot image %ux%u (VkFormat %d, ring slot %u, %s)", w, h,
                 static_cast<int>(fmt), static_cast<unsigned>(seq % fg_snap::kRing),
                 tex->fg_drawable ? "drawable" : "intermediate RT");
    }
    {
        RecGuard rg(cb);
        flush_compute_writes_locked(cb);
        const VkImageLayout home = layout_now(tex->vk_img);
        if (home == VK_IMAGE_LAYOUT_UNDEFINED) return;
        VkCommandBuffer cmd = cb->cmd;
        {
            ScopedBarrierBatch both(cmd);
            cmd_transition_image(cmd, tex->vk_img.image, VK_IMAGE_ASPECT_COLOR_BIT, tex->vk_img.mip_levels,
                                 tex->vk_img.array_layers, home, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            cmd_transition_image(cmd, pr.hudless.image, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, VK_IMAGE_LAYOUT_UNDEFINED,
                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        }
        VkImageCopy ic{};
        ic.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, tex->view_base_mip, tex->view_base_layer, 1};
        ic.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        ic.extent = {w, h, 1};
        vkCmdCopyImage(cmd, tex->vk_img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, pr.hudless.image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
        ScopedBarrierBatch both(cmd);
        cmd_transition_image(cmd, pr.hudless.image, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        pr.hudless.current_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        cmd_transition_image(cmd, tex->vk_img.image, VK_IMAGE_ASPECT_COLOR_BIT, tex->vk_img.mip_levels,
                             tex->vk_img.array_layers, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, home);
    }
    pr.hudless_seq = seq;
    __atomic_store_n(&tex->fg_hudless_seq, seq, __ATOMIC_RELEASE);
    if (tex->fg_drawable) {
        __atomic_store_n(&tex->fg_prep_seq, seq, __ATOMIC_RELEASE);
        g_drawable_tagged.store(true, std::memory_order_release);
    }
}

void fill(const Prep& pr, PrepView& v) {
    v.dil_depth = pr.dil_depth.view;
    v.dil_mv = pr.dil_mv.view;
    v.recon = pr.recon.view;
    v.has_hudless = (pr.hudless_seq == pr.seq && pr.hudless.image != VK_NULL_HANDLE);
    v.hudless_img = v.has_hudless ? pr.hudless.image : VK_NULL_HANDLE;
    v.hudless_fmt = pr.hudless_fmt;
    v.hw = pr.hw;
    v.hh = pr.hh;
    v.w = pr.w;
    v.h = pr.h;
    v.cw = pr.cw;
    v.ch = pr.ch;
    v.seq = pr.seq;
}

// The prepared set of snapshot `seq` (the game's own frame generation: the snapshot fg_snap::lookup paired with the
// interpolator's encode).
bool find_prep(uint64_t seq, PrepView& v) {
    if (seq == 0) return false;
    std::lock_guard lk(fg_snap::g_mtx);
    const Prep& pr = g_prep[seq % fg_snap::kRing];
    if (pr.seq != seq || pr.dil_depth.image == VK_NULL_HANDLE) return false;
    fill(pr, v);
    return true;
}

// The newest prepared set the present path has not used yet, taken within the last 250 ms: the upscaler's encode of
// the frame being presented (the game encodes the upscaler and presents on one thread, in this order).
bool newest_prep(PrepView& v) {
    const int64_t now = mono_now_ns();
    std::lock_guard lk(fg_snap::g_mtx);
    const Prep* found = nullptr;
    for (const Prep& pr : g_prep) {
        if (pr.seq == 0 || pr.seq <= g_present_consumed || now - pr.taken_ns > 250'000'000) continue;
        if (!found || pr.seq > found->seq) found = &pr;
    }
    if (!found) return false;
    g_present_consumed = found->seq;
    fill(*found, v);
    return true;
}

// The prepared set of the snapshot the presented drawable's texture was tagged with (note_drawable_write). False: the
// drawable carries no new frame of the upscaler (0, or the number the present path used already: a frame shown
// twice), or its set was overwritten since (the present ran more than the ring's length behind).
// miss: why not (kMissUntagged / kMissRepeat / kMissOverwritten); consumed: the snapshot the present path used last.
enum : int { kMissNone = 0, kMissUntagged = 1, kMissRepeat = 2, kMissOverwritten = 3 };
bool tagged_prep(uint64_t seq, PrepView& v, int& miss, uint64_t& consumed) {
    miss = kMissNone;
    std::lock_guard lk(fg_snap::g_mtx);
    consumed = g_present_consumed;
    if (seq == 0) {
        miss = kMissUntagged;
        return false;
    }
    if (seq <= g_present_consumed) {
        miss = kMissRepeat;
        return false;
    }
    const Prep& pr = g_prep[seq % fg_snap::kRing];
    if (pr.seq != seq || pr.dil_depth.image == VK_NULL_HANDLE) {
        miss = kMissOverwritten;
        return false;
    }
    g_present_consumed = seq;
    fill(pr, v);
    return true;
}

// Everything the two present-thread steps keep from frame to frame. One for both users (they never run together);
// `owner` tells them apart, a change restarts the history.
struct State {
    uint32_t dw = 0, dh = 0;  // AMD's display size: the colour's
    uint32_t rw = 0, rh = 0;  // AMD's max render size: the prepared images'
    VkFormat src_fmt = VK_FORMAT_UNDEFINED;
    uint64_t owner = 0;
    vk::VkAllocatedImage src[2]{};  // the frame's colour, ping-pong: [frame & 1] = current, the other = previous
    vk::VkAllocatedImage out{};     // the generated frame when the caller has no target of its own (made when needed)
    bool out16 = false;
    vk::VkAllocatedImage recon_interp{}, game_x{}, game_y{}, flow_x{}, flow_y{}, disocclusion{}, pyramid{}, distortion{},
        ui_mask{};
    VkImageView pyr_mip[kPyrMips]{};
    uint32_t pyr_levels = 1;
    vk::VkAllocatedImage of_in[2][kLevels]{}, of_flow[2][kLevels]{}, of_vector{}, scd_hist{}, scd_prev{}, scd_temp{},
        scd_out{};
    uint32_t of_w[kLevels]{}, of_h[kLevels]{};
    uint32_t frame = 0;           // AMD's resourceFrameIndex: its parity picks the ping-pong halves
    uint32_t of_frame_index = 0;  // AMD's OpticalflowConstants::frameIndex (0 after a reset)
    bool cleared = false;         // the images have been cleared once (their memory starts undefined)
    bool history = false;         // src[previous] and the optical flow's previous input are the previous frame's
    bool was_hudless = false;     // whether src[previous] holds a HUD-less frame (a switch restarts history)
    int64_t last_ns = 0;
    uint64_t last_seq = 0;    // the present path: the snapshot of the frame in src[previous]
    uint64_t seq_step = 1;    // ... and how far apart the snapshots of two shown frames usually are (note_gap)
    uint64_t last_delta = 0;
};
State* g_state = nullptr;  // present thread only
std::atomic<uint64_t> g_stat_gaps{0};  // frames whose history restarted because the game skipped one (note_gap)

// The present path, for the frame of snapshot `seq` about to be recorded: true when the game's upscaler ran for a frame
// that was never shown. The vectors then cover one step and src[previous] lies two back: they do not belong together
// (AMD's host restarts the history on such a jump of the frame number too). A game that runs the upscaler twice per
// shown frame jumps by two every time: the same jump twice in a row is its normal step.
bool note_gap(State* st, uint64_t seq) {
    const uint64_t delta = st->last_seq != 0 && seq > st->last_seq ? seq - st->last_seq : 0;
    bool gap = false;
    if (delta > st->seq_step) {
        if (delta == st->last_delta) {
            st->seq_step = delta;
        } else {
            gap = st->history;
        }
    } else if (delta != 0) {
        st->seq_step = delta;
    }
    st->last_seq = seq;
    st->last_delta = delta;
    if (gap) g_stat_gaps.fetch_add(1, std::memory_order_relaxed);
    return gap;
}

template <typename F>
void for_each_image(State& st, F&& f) {
    for (vk::VkAllocatedImage& m : st.src) f(m);
    f(st.out);
    for (vk::VkAllocatedImage* m : {&st.recon_interp, &st.game_x, &st.game_y, &st.flow_x, &st.flow_y, &st.disocclusion,
                                    &st.pyramid, &st.distortion, &st.ui_mask, &st.of_vector, &st.scd_hist, &st.scd_prev,
                                    &st.scd_temp, &st.scd_out}) {
        f(*m);
    }
    for (int h = 0; h < 2; ++h) {
        for (uint32_t l = 0; l < kLevels; ++l) {
            f(st.of_in[h][l]);
            f(st.of_flow[h][l]);
        }
    }
}

// Hands every image and view of a state to the deferred release (after the command buffers submitted so far) and frees
// it.
void release_state(State* st) {
    if (!st) return;
    for (uint32_t m = 0; m < kPyrMips; ++m) {
        if (st->pyr_mip[m] == VK_NULL_HANDLE || st->pyramid.image == VK_NULL_HANDLE) continue;
        // The views go with their image (fgen::release_image takes one extra view; the rest ride on a second record).
        DeferredRelease d;
        d.ticket = make_retire_ticket();
        d.owner.views.push_back(st->pyr_mip[m]);
        std::lock_guard lock(g_release_mtx);
        g_releases.push_back(std::move(d));
    }
    for_each_image(*st, [](vk::VkAllocatedImage& m) { fgen::release_image(m, VK_NULL_HANDLE); });
    delete st;
}

// The state for a colour of dw x dh in `src_fmt` and prepared images of rw x rh; a new one when any of them changed.
State* ensure_state(uint32_t dw, uint32_t dh, uint32_t rw, uint32_t rh, VkFormat src_fmt, uint64_t owner) {
    State* st = g_state;
    if (st && st->dw == dw && st->dh == dh && st->rw == rw && st->rh == rh && st->src_fmt == src_fmt) {
        if (st->owner != owner) {
            st->owner = owner;
            st->history = false;
        }
        return st;
    }
    // A size that could not be made is not tried again on every frame (present thread only).
    static uint32_t s_fail_dw = 0, s_fail_dh = 0, s_fail_rw = 0, s_fail_rh = 0;
    static int64_t s_retry_ns = 0;
    const int64_t mono = mono_now_ns();
    if (mono < s_retry_ns && s_fail_dw == dw && s_fail_dh == dh && s_fail_rw == rw && s_fail_rh == rh) return nullptr;
    if (st) {
        MLR_LOGI(kTag, "FSR frame generation: frame %ux%u -> %ux%u, depth / motion %ux%u -> %ux%u, VkFormat %d -> %d: "
                 "new images, history restarts", st->dw, st->dh, dw, dh, st->rw, st->rh, rw, rh,
                 static_cast<int>(st->src_fmt), static_cast<int>(src_fmt));
        release_state(st);
        g_state = nullptr;
    }
    st = new State();
    st->dw = dw;
    st->dh = dh;
    st->rw = rw;
    st->rh = rh;
    st->src_fmt = src_fmt;
    st->owner = owner;
    // AMD's optical flow sizes: 8x8 blocks at level 0, each further level half of it (rounded up).
    st->of_w[0] = (dw + 7) / 8;
    st->of_h[0] = (dh + 7) / 8;
    for (uint32_t l = 1; l < kLevels; ++l) {
        st->of_w[l] = (st->of_w[l - 1] + 1) / 2;
        st->of_h[l] = (st->of_h[l - 1] + 1) / 2;
    }
    const uint32_t pw = std::max(1u, dw / 2), ph = std::max(1u, dh / 2);
    while ((std::max(pw, ph) >> st->pyr_levels) != 0) ++st->pyr_levels;  // the full chain, as AMD's mipCount 0
    // The optical-flow vector fields are AMD's "max render size" images but hold one entry per 8x8 block of the frame.
    const uint32_t fw = std::max(rw, round16(st->of_w[0])), fh = std::max(rh, round16(st->of_h[0]));
    const VkImageUsageFlags copy = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                   VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    bool ok = make(st->src[0], dw, dh, src_fmt, "colour copy", 1, copy) &&
              make(st->src[1], dw, dh, src_fmt, "colour copy", 1, copy) &&
              make(st->recon_interp, rw, rh, VK_FORMAT_R32_UINT, "interpolated depth") &&
              make(st->game_x, rw, rh, VK_FORMAT_R32_UINT, "game vector field x") &&
              make(st->game_y, rw, rh, VK_FORMAT_R32_UINT, "game vector field y") &&
              make(st->flow_x, fw, fh, VK_FORMAT_R32_UINT, "optical flow vector field x") &&
              make(st->flow_y, fw, fh, VK_FORMAT_R32_UINT, "optical flow vector field y") &&
              make(st->disocclusion, rw, rh, VK_FORMAT_R8G8_UNORM, "disocclusion mask") &&
              make(st->pyramid, pw, ph, VK_FORMAT_R16G16B16A16_SFLOAT, "inpainting pyramid", st->pyr_levels) &&
              make(st->distortion, 1, 1, VK_FORMAT_R8G8_UNORM, "default distortion field") &&
              make(st->ui_mask, dw, dh, VK_FORMAT_R8_UINT, "UI static mask") &&
              make(st->of_vector, st->of_w[0], st->of_h[0], VK_FORMAT_R16G16_SINT, "optical flow") &&
              make(st->scd_hist, 256 * 9, 1, VK_FORMAT_R32_UINT, "scene change histogram") &&
              make(st->scd_prev, 256 * 9, 1, VK_FORMAT_R32_SFLOAT, "previous scene change histogram") &&
              make(st->scd_temp, 3, 1, VK_FORMAT_R32_UINT, "scene change temporary") &&
              make(st->scd_out, 3, 1, VK_FORMAT_R32_UINT, "scene change output");
    for (int h = 0; h < 2 && ok; ++h) {
        for (uint32_t l = 0; l < kLevels && ok; ++l) {
            ok = make(st->of_in[h][l], dw >> l, dh >> l, VK_FORMAT_R8_UINT, "optical flow input") &&
                 make(st->of_flow[h][l], st->of_w[l], st->of_h[l], VK_FORMAT_R16G16_SINT, "optical flow level");
        }
    }
    for (uint32_t m = 0; m < kPyrMips && ok; ++m) {
        st->pyr_mip[m] = create_2d_array_view(st->pyramid.image, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_ASPECT_COLOR_BIT, 1,
                                              1, std::min(m, st->pyr_levels - 1), 0, VK_IMAGE_VIEW_TYPE_2D);
        ok = st->pyr_mip[m] != VK_NULL_HANDLE;
    }
    if (!ok) {
        MLR_LOGE(kTag, "FSR frame generation: images for a %ux%u frame (depth / motion %ux%u) not made; the next try in "
                 "%.0f s", dw, dh, rw, rh, static_cast<double>(kRetryNs) / 1e9);
        s_fail_dw = dw;
        s_fail_dh = dh;
        s_fail_rw = rw;
        s_fail_rh = rh;
        s_retry_ns = mono + kRetryNs;
        release_state(st);
        return nullptr;
    }
    MLR_LOGI(kTag, "FSR frame generation: images for a %ux%u frame (VkFormat %d), depth / motion %ux%u, optical flow "
             "%ux%u in %u levels, inpainting pyramid %ux%u with %u mips", dw, dh, static_cast<int>(src_fmt), rw, rh,
             st->of_w[0], st->of_h[0], kLevels, pw, ph, st->pyr_levels);
    g_state = st;
    return st;
}

// The state's own target for the generated frame (the game's frame generation: copied into the interpolator's output).
bool ensure_out(State* st, bool out16) {
    if (st->out.image != VK_NULL_HANDLE && st->out16 == out16) return true;
    fgen::release_image(st->out, VK_NULL_HANDLE);
    st->out16 = out16;
    return make(st->out, st->dw, st->dh, out16 ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM,
                "generated frame");
}

// The next frame starts without a previous one (a frame went by that the passes did not see).
void note_reset() {
    if (g_state) g_state->history = false;
}

// --- recording --------------------------------------------------------------------------------------------------
void clear_image(VkCommandBuffer cmd, const vk::VkAllocatedImage& m) {
    const VkClearColorValue zero{};  // integer images: all zero bits as well
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, m.mip_levels, 0, 1};
    vkCmdClearColorImage(cmd, m.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
}

// Everything recorded earlier (the frame's own writes, the passes of the previous frame) before the transfers below.
void barrier_before_transfers(VkCommandBuffer cmd) {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT |
                       VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

// The state's images into GENERAL (they stay there) and, the first time, cleared: their memory starts undefined, and
// AMD's passes read texels they have not written yet (the previous frame's halves, the pyramids' borders).
void begin_images(VkCommandBuffer cmd, State* st) {
    for_each_image(*st, [&](vk::VkAllocatedImage& m) {
        if (m.image == VK_NULL_HANDLE || m.current_layout == VK_IMAGE_LAYOUT_GENERAL) return;
        cmd_transition_image(cmd, m.image, VK_IMAGE_ASPECT_COLOR_BIT, m.mip_levels, 1, VK_IMAGE_LAYOUT_UNDEFINED,
                             VK_IMAGE_LAYOUT_GENERAL);
        m.current_layout = VK_IMAGE_LAYOUT_GENERAL;
    });
    barrier_before_transfers(cmd);
    if (!st->cleared) {
        for_each_image(*st, [&](vk::VkAllocatedImage& m) {
            if (m.image != VK_NULL_HANDLE) clear_image(cmd, m);
        });
        st->cleared = true;
        st->history = false;
    }
}

// The frame's colour (`image`, in TRANSFER_SRC_OPTIMAL) into the current half of st->src, bytes as they are.
void copy_source(VkCommandBuffer cmd, State* st, VkImage image, uint32_t mip, uint32_t layer) {
    VkImageCopy ic{};
    ic.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, mip, layer, 1};
    ic.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    ic.extent = {st->dw, st->dh, 1};
    vkCmdCopyImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, st->src[st->frame & 1u].image, VK_IMAGE_LAYOUT_GENERAL,
                   1, &ic);
}

struct Input {
    PrepView prep;
    Camera cam;
    float dt = 1.0f / 60.0f;
    uint32_t transfer = 0;  // AMD's FfxBackbufferTransferFunction: 0 sRGB-like SDR, 1 PQ, 2 scRGB
    float min_lum = 0.0f, max_lum = 80.0f;
    bool reset = false;
    bool hudless = false;                     // st->src holds HUD-less colour; present_view holds the final frame with UI
    VkImageView present_view = VK_NULL_HANDLE;
    bool ui_shader_guard = false;             // FFX_FRAMEINTERPOLATION_DISPATCH_MLR_UI_GUARD
    // The generated frame: a 2D storage view (GENERAL) of an RGBA8 or RGBA16F image. Null: no frame is made, only the
    // optical flow runs (its history and the colour copies stay in step for the next frame).
    VkImageView target = VK_NULL_HANDLE;
    bool target16 = false;
    bool target_bgr = false;  // the target's bytes are copied into a BGRA texture: red and blue are stored swapped
};

// Steps 2 and 3 for the frame copied into st->src by copy_source(): optical flow, then interpolation into in.target.
// Caller: begin_images() and copy_source() before, the recording lock held.
void record(VkCommandBuffer cmd, State* st, const Input& in) {
    const bool use_hudless = in.hudless && in.present_view != VK_NULL_HANDLE;
    if (st->was_hudless != use_hudless) {
        st->was_hudless = use_hudless;
        st->history = false;
    }
    const bool reset = in.reset || !st->history;
    const uint32_t odd = st->frame & 1u;  // AMD: odd frames use the second halves as current
    const uint32_t cw = in.prep.cw, ch = in.prep.ch, dw = st->dw, dh = st->dh;
    const bool interpolate = in.target != VK_NULL_HANDLE;
    st->of_frame_index = reset ? 0 : st->of_frame_index + 1;

    // --- constants ---
    const uint32_t slot = g_frame_next.fetch_add(1, std::memory_order_relaxed) % kFrames;
    uint8_t* ubo = static_cast<uint8_t*>(g_ubo.mapped);
    FiConstants c{};
    c.render[0] = static_cast<int32_t>(cw);
    c.render[1] = static_cast<int32_t>(ch);
    c.display[0] = static_cast<int32_t>(dw);
    c.display[1] = static_cast<int32_t>(dh);
    c.display_rcp[0] = 1.0f / static_cast<float>(dw);
    c.display_rcp[1] = 1.0f / static_cast<float>(dh);
    c.camera_near = in.cam.near_m;
    c.camera_far = in.cam.far_m;
    c.upscaler_target[0] = static_cast<int32_t>(dw);
    c.upscaler_target[1] = static_cast<int32_t>(dh);
    c.reset = reset ? 1 : 0;
    {
        // AMD's setupDeviceDepthToViewSpaceDepthParams for inverted depth (standard depth was flipped by the prepare
        // pass, which makes it the finite inverted case): view depth = [1] / (depth - [0]).
        const float aspect = static_cast<float>(cw) / static_cast<float>(ch);
        if (in.cam.finite && in.cam.far_m > in.cam.near_m) {
            const float q = in.cam.near_m / (in.cam.far_m - in.cam.near_m);
            c.device_to_view[0] = -q;
            c.device_to_view[1] = q * in.cam.far_m;
        } else {
            c.device_to_view[0] = -std::numeric_limits<float>::epsilon();
            c.device_to_view[1] = in.cam.near_m;
        }
        c.device_to_view[2] = in.cam.tan_half_fov_x;           // 1 / (cot(fovY / 2) / aspect)
        c.device_to_view[3] = in.cam.tan_half_fov_x / aspect;  // 1 / cot(fovY / 2)
        c.tan_half_fov = in.cam.tan_half_fov_x;
    }
    c.delta_time = in.dt;
    c.hudless = use_hudless ? 1 : 0;
    c.distortion_size[0] = c.distortion_size[1] = 1;
    c.flow_scale[0] = 1.0f / static_cast<float>(dw);  // optical flow vectors are in pixels of the frame
    c.flow_scale[1] = 1.0f / static_cast<float>(dh);
    c.flow_block = 8;
    c.dispatch_flags = in.ui_shader_guard ? kDispatchUiGuardBit : 0u;
    c.max_render[0] = static_cast<int32_t>(st->rw);
    c.max_render[1] = static_cast<int32_t>(st->rh);
    c.rect_size[0] = static_cast<int32_t>(dw);  // the whole frame is interpolated (no letterbox known)
    c.rect_size[1] = static_cast<int32_t>(dh);
    c.transfer = in.transfer;
    c.min_max_luminance[0] = in.min_lum;
    c.min_max_luminance[1] = in.max_lum;
    c.output_bgr = in.target_bgr ? 1 : 0;
    std::memcpy(ubo + frame_block(slot, kBlkFi), &c, sizeof(c));
    // SPD over a w x h rectangle at the origin (AMD's ffxSpdSetup).
    const auto spd = [&](uint32_t blk, uint32_t w, uint32_t h, uint32_t groups[2]) {
        groups[0] = (w - 1) / 64 + 1;
        groups[1] = (h - 1) / 64 + 1;
        PyramidConstants pc{};
        pc.mips = static_cast<uint32_t>(std::floor(std::log2(static_cast<float>(std::max(w, h)))));
        pc.groups = groups[0] * groups[1];
        std::memcpy(ubo + frame_block(slot, blk), &pc, sizeof(pc));
    };
    uint32_t game_groups[2], color_groups[2];
    spd(kBlkPyrGame, cw, ch, game_groups);
    spd(kBlkPyrColor, dw, dh, color_groups);
    for (uint32_t l = 0; l < kLevels; ++l) {
        OfConstants oc{};
        oc.luma_size[0] = static_cast<int32_t>(dw);
        oc.luma_size[1] = static_cast<int32_t>(dh);
        oc.level = l;
        oc.level_count = kLevels;
        oc.frame_index = st->of_frame_index;
        oc.transfer = in.transfer;
        oc.min_max_luminance[0] = in.min_lum;
        oc.min_max_luminance[1] = in.max_lum;
        std::memcpy(ubo + frame_block(slot, kBlkOf0 + l), &oc, sizeof(oc));
    }

    // --- image descriptors of this ring slot ---
    // AMD's ping-pong of the optical flow (ffx_opticalflow.cpp dispatch): the inputs by the frame's parity, the two
    // flow sets by the frame's and the level's.
    vk::VkAllocatedImage* const cur_in = st->of_in[odd];
    vk::VkAllocatedImage* const prev_in = st->of_in[odd ^ 1u];
    const auto flow_a = [&](uint32_t l) -> vk::VkAllocatedImage* { return st->of_flow[odd != (l & 1u) ? 1 : 0]; };
    const auto flow_b = [&](uint32_t l) -> vk::VkAllocatedImage* { return st->of_flow[odd != (l & 1u) ? 0 : 1]; };
    const auto view_of = [&](uint32_t p, uint32_t inst, Res r) -> VkImageView {
        if (r >= kPyrMip0 && r < kPyrMip0 + kPyrMips) return st->pyr_mip[r - kPyrMip0];
        if (r >= kOfIn0 && r < kOfIn0 + kLevels) return cur_in[r - kOfIn0].view;
        switch (r) {
            case kDilDepth: return in.prep.dil_depth;
            case kDilMv: return in.prep.dil_mv;
            case kReconPrev: return in.prep.recon;
            case kReconInterp: return st->recon_interp.view;
            case kGameX: return st->game_x.view;
            case kGameY: return st->game_y.view;
            case kFlowX: return st->flow_x.view;
            case kFlowY: return st->flow_y.view;
            case kDisocclusion: return st->disocclusion.view;
            case kPyramid: return st->pyramid.view;
            case kDistortion: return st->distortion.view;
            case kPrevSrc: return st->src[odd ^ 1u].view;
            case kCurSrc: return st->src[odd].view;
            case kPresentSrc: return use_hudless ? in.present_view : st->src[odd].view;
            case kUiMask: return st->ui_mask.view;
            case kOutput: return in.target;
            case kFlowVector: return st->of_vector.view;
            case kScdOut: return st->scd_out.view;
            case kScdHist: return st->scd_hist.view;
            case kScdPrev: return st->scd_prev.view;
            case kScdTemp: return st->scd_temp.view;
            // Per level `inst` (the scene change histogram reads level 0 as instance 0).
            case kOfLevelIn: return cur_in[inst].view;
            case kOfLevelPrevIn: return prev_in[inst].view;
            // search: set A of the level (it also reads the prediction the level above scaled into it);
            // filter: set B, or the result at level 0.
            case kOfLevelWrite:
                return p == kOfSearch ? flow_a(inst)[inst].view
                                      : (inst == 0 ? st->of_vector.view : flow_b(inst)[inst].view);
            case kOfLevelPrev: return flow_a(inst)[inst].view;   // filter reads what search wrote
            case kOfLevelRead: return flow_b(inst)[inst].view;   // scale reads what filter wrote
            case kOfLevelNext: return flow_b(inst)[inst ? inst - 1 : 0].view;  // = set A of the level below
            default: return VK_NULL_HANDLE;
        }
    };
    static thread_local std::vector<VkDescriptorImageInfo> infos;
    static thread_local std::vector<VkWriteDescriptorSet> writes;
    infos.clear();
    writes.clear();
    infos.reserve(g_image_bindings);  // the writes point into it: it must not grow below
    writes.reserve(g_image_bindings);
    for (uint32_t p = kFiSetup; p < kProgs; ++p) {
        const bool fi = p < kOfFirst;
        if (fi && !interpolate) continue;
        // One permutation of the two passes that store the frame, by the target's format.
        if ((p == kFiInterp || p == kFiInpaint) && in.target16) continue;
        if ((p == kFiInterp16 || p == kFiInpaint16) && !in.target16) continue;
        for (uint32_t inst = 0; inst < instances(p); ++inst) {
            if (p == kOfScale && inst == 0) continue;  // level 0 has no level below
            for (const Use& u : g_uses[p]) {
                if (u.kind != kSampled && u.kind != kStorage) continue;
                const VkImageView v = view_of(p, inst, u.res);
                if (v == VK_NULL_HANDLE || infos.size() == infos.capacity()) continue;
                infos.push_back({VK_NULL_HANDLE, v, VK_IMAGE_LAYOUT_GENERAL});
                VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                w.dstSet = g_sets[p][slot][inst];
                w.dstBinding = u.binding;
                w.descriptorCount = 1;
                w.descriptorType = vk_type(u.kind);
                w.pImageInfo = &infos.back();
                writes.push_back(w);
            }
        }
    }
    vkUpdateDescriptorSets(g_vk->device(), static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);

    // --- commands ---
    // AMD's clears: the optical flow's on a reset, the interpolated depth every frame (inverted depth: the farthest
    // value, for the atomic max). Behind begin_images()' barrier, like the colour copy.
    if (reset) {
        clear_image(cmd, st->scd_temp);
        clear_image(cmd, st->scd_out);
        clear_image(cmd, st->scd_hist);
        clear_image(cmd, st->scd_prev);
        clear_image(cmd, st->ui_mask);
        for (uint32_t l = 0; l < kLevels; ++l) {
            clear_image(cmd, cur_in[l]);
            clear_image(cmd, prev_in[l]);
        }
    }
    if (interpolate) clear_image(cmd, st->recon_interp);
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT;
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    bool first = true;
    const auto run = [&](uint32_t p, uint32_t inst, uint32_t gx, uint32_t gy, uint32_t gz = 1) {
        if (!first) {
            VkMemoryBarrier pb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            pb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            pb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &pb,
                                 0, nullptr, 0, nullptr);
        }
        first = false;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_pipe[p]);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_layout[p], 0, 1, &g_sets[p][slot][inst], 0, nullptr);
        vkCmdDispatch(cmd, std::max(1u, gx), std::max(1u, gy), std::max(1u, gz));
    };

    // Step 2: optical flow (ffx_opticalflow.cpp, dispatch): luma of the frame, its pyramid, scene change detection,
    // then from the coarsest level down: block search, median filter, scale to the level below.
    run(kOfLuma, 0, ((dw + 1) / 2 + 15) / 16, ((dh + 1) / 2 + 15) / 16);
    run(kOfPyramid, 0, (dw - 1) / 64 + 1, (dh - 1) / 64 + 1);
    run(kOfScdHist, 0, ((dw / 4) / 3 + 31) / 32, 16, 9);
    run(kOfScdDiv, 0, 9, 3);
    for (int32_t l = static_cast<int32_t>(kLevels) - 1; l >= 0; --l) {
        const uint32_t lw = std::max(1u, dw >> l), lh = std::max(1u, dh >> l);
        run(kOfSearch, static_cast<uint32_t>(l), ((lw + 3) / 4 * 16 + 63) / 64, (lh + 15) / 16);
        run(kOfFilter, static_cast<uint32_t>(l), (st->of_w[l] + 15) / 16, (st->of_h[l] + 3) / 4);
        if (l > 0) run(kOfScale, static_cast<uint32_t>(l), (st->of_w[l - 1] + 3) / 4, (st->of_h[l - 1] + 3) / 4);
    }

    // Step 3: interpolation (ffx_frameinterpolation.cpp, ffxFrameInterpolationDispatch).
    if (interpolate) {
        const uint32_t rgx = (cw + 7) / 8, rgy = (ch + 7) / 8, dgx = (dw + 7) / 8, dgy = (dh + 7) / 8;
        // The setup pass also zeroes the optical-flow vector fields (one entry per 8x8 block of the frame), which may
        // be wider than the render size.
        run(kFiSetup, 0, std::max(rgx, (st->of_w[0] + 7) / 8), std::max(rgy, (st->of_h[0] + 7) / 8));
        if (!reset) {  // AMD: the data preparation passes run only without a reset
            run(kFiReconDepth, 0, rgx, rgy);
            run(kFiGameField, 0, rgx, rgy);
            run(kFiGamePyramid, 0, game_groups[0], game_groups[1]);
            // One thread per optical flow texel (8x8 groups) over the whole level-0 field: of_w = ceil(dw / 8). Until
            // 2026-12-09 floor(dw / 8 + 7) / 8, one group column / row short when dw % 64 is 1..7 (the shader's writes
            // are bounds-checked, so the extra threads are harmless).
            run(kFiFlowField, 0, (st->of_w[0] + 7) / 8, (st->of_h[0] + 7) / 8);
            run(kFiDisocclusion, 0, rgx, rgy);
        }
        run(in.target16 ? kFiInterp16 : kFiInterp, 0, dgx, dgy);
        run(kFiColorPyramid, 0, color_groups[0], color_groups[1]);
        run(in.target16 ? kFiInpaint16 : kFiInpaint, 0, dgx, dgy);
        g_stat_made.fetch_add(1, std::memory_order_relaxed);
    }
    g_stat_fed.fetch_add(1, std::memory_order_relaxed);
    st->frame = (st->frame + 1) % 16;  // AMD's FFX_OPTICALFLOW_MAX_QUEUED_FRAMES
    st->history = true;
}

// A colour format the passes can read and copy: 8-bit and 10-bit UNORM (sRGB as its UNORM twin: the copy takes the
// bytes as they are), RG11B10F and RGBA16F. out16: the generated frame needs the 16-bit float target.
bool source_format(VkFormat fmt, VkFormat& src_fmt, bool& out16) {
    src_fmt = srgb_to_unorm(fmt);
    switch (src_fmt) {
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_UNORM:
            out16 = false;
            break;
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
        case VK_FORMAT_R16G16B16A16_SFLOAT:
            out16 = true;
            break;
        default:
            return false;
    }
    // AMD's passes sample it with a linear filter.
    return (vk_format_features(src_fmt) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
}

// AMD's transfer function of a frame in `src_fmt`: PQ code values (the layer said so), scRGB (RGBA16F while HDR output
// is on: 1.0 = SDR white, values above it up to the panel's peak), else display-encoded SDR.
void transfer_of(VkFormat src_fmt, Input& in) {
    const float white = std::max(1.0f, g_hdr_sdr_white_nits.load(std::memory_order_relaxed));
    const float peak = std::max(white, g_hdr_max_nits.load(std::memory_order_relaxed));
    if (g_layer_pq.load(std::memory_order_acquire)) {
        in.transfer = 1;
        in.max_lum = peak;
    } else if (src_fmt == VK_FORMAT_R16G16B16A16_SFLOAT && g_vk->hdr_output_active()) {
        in.transfer = 2;
        in.max_lum = 80.0f * peak / white;  // AMD's scRGB has 1.0 = 80 nits: the frame's peak value maps to 1
    } else {
        in.transfer = 0;
    }
}

// --- the game's own frame generation (generator 4 of interpolate_encode) -----------------------------------------
// Records FSR's frame between the previous and the current colour into the interpolator's output. Returns nullptr when
// recorded, else why not (nothing recorded; the caller falls back to another generator). sv: the depth / motion
// snapshot of the frame (fg_snap::lookup), null when there is none.
const char* interpolate(MlrMTLFXFrameInterpolator* f, MlrMTLCommandBuffer* cb, const fg_snap::View* sv, bool reset) {
    MlrMTLTexture* cur = f->color;
    MlrMTLTexture* out = f->output;
    if (!sv) return "no depth / motion snapshot of the frame";
    if (!sv->has_mv) return "the frame has no motion vectors (the MetalFX upscaler is off)";
    Input in;
    if (!find_prep(sv->seq, in.prep)) return "the frame's depth / motion were not prepared for FSR (first frames after the switch)";
    if (cur->tbuf_vk != VK_NULL_HANDLE) return "the colour texture is a buffer view";
    if (layout_now(cur->vk_img) == VK_IMAGE_LAYOUT_UNDEFINED) return "the colour texture was never written";
    const uint32_t w = fg_hist::width(cur), h = fg_hist::height(cur);
    const uint32_t ow = std::max(1u, out->vk_img.width >> out->view_base_mip);
    const uint32_t oh = std::max(1u, out->vk_img.height >> out->view_base_mip);
    if (ow != w || oh != h) return "the output's size differs from the colour's";
    VkFormat src_fmt = VK_FORMAT_UNDEFINED;
    bool src16 = false;
    if (!source_format(cur->vk_img.format, src_fmt, src16)) return "the colour texture's format is not one FSR reads";
    // How the frame gets into the output: as raw bytes where the formats allow it (an sRGB output keeps its encoding),
    // else a blit.
    const VkFormat ofmt = srgb_to_unorm(out->vk_img.format);
    const bool out8 = ofmt == VK_FORMAT_R8G8B8A8_UNORM || ofmt == VK_FORMAT_B8G8R8A8_UNORM;
    const bool out16 = !out8;
    const bool raw = out8 || ofmt == VK_FORMAT_R16G16B16A16_SFLOAT;
    if (!raw && (ofmt != out->vk_img.format || !(vk_format_features(out->vk_img.format) & VK_FORMAT_FEATURE_BLIT_DST_BIT))) {
        return "the output's format can be neither copied nor blitted into";
    }
    if (!ensure()) return "pipelines unavailable (see the log)";
    State* st = ensure_state(w, h, in.prep.w, in.prep.h, src_fmt, f->id);
    if (!st || !ensure_out(st, out16)) return "images unavailable (see the log)";

    // The camera: the game's projection (m00 = cot(fovX / 2); z_clip = near * w_view in column 3) and planes.
    if (f->has_view_to_clip && std::fabs(f->view_to_clip[0]) > 1e-4f) {
        in.cam.tan_half_fov_x = 1.0f / std::fabs(f->view_to_clip[0]);
    }
    const float proj_near = f->has_view_to_clip ? f->view_to_clip[14] : 0.0f;
    in.cam.near_m = proj_near > 0.0f ? proj_near : (f->near_plane > 0.0f ? f->near_plane : kNear);
    const bool standard = !f->depth_reversed;
    in.cam.finite = standard || (std::isfinite(f->far_plane) && f->far_plane > in.cam.near_m && f->far_plane < 1e7f &&
                                 f->has_view_to_clip && std::fabs(f->view_to_clip[10]) > 1e-6f);
    in.cam.far_m = std::isfinite(f->far_plane) && f->far_plane > in.cam.near_m ? f->far_plane : kFar;
    const int64_t now = steady_now_ns();
    in.dt = f->delta_time > 0.0f ? std::min(f->delta_time, 1.0f)
                                 : (st->last_ns ? std::clamp(static_cast<float>(now - st->last_ns) * 1e-9f, 0.0f, 1.0f)
                                                : 1.0f / 60.0f);
    st->last_ns = now;
    transfer_of(src_fmt, in);
    in.reset = reset;
    in.target = st->out.view;
    in.target16 = out16;
    in.target_bgr = ofmt == VK_FORMAT_B8G8R8A8_UNORM;
    const bool was_reset = in.reset || !st->history;

    RecGuard rg(cb);
    flush_compute_writes_locked(cb);
    VkCommandBuffer cmd = cb->cmd;
    interp_to_home(cmd, cur);
    interp_to_home(cmd, out);
    begin_images(cmd, st);
    const VkImageLayout home = layout_now(cur->vk_img);
    cmd_transition_image(cmd, cur->vk_img.image, VK_IMAGE_ASPECT_COLOR_BIT, cur->vk_img.mip_levels,
                         cur->vk_img.array_layers, home, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    copy_source(cmd, st, cur->vk_img.image, cur->view_base_mip, cur->view_base_layer);
    cmd_transition_image(cmd, cur->vk_img.image, VK_IMAGE_ASPECT_COLOR_BIT, cur->vk_img.mip_levels,
                         cur->vk_img.array_layers, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, home);
    record(cmd, st, in);

    // The frame into the interpolator's output.
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr,
                         0, nullptr);
    const VkImageLayout out_home = tex_home_layout(out);
    cmd_transition_image(cmd, out->vk_img.image, VK_IMAGE_ASPECT_COLOR_BIT, out->vk_img.mip_levels,
                         out->vk_img.array_layers, layout_now(out->vk_img), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    if (raw) {
        VkImageCopy ic{};
        ic.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        ic.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, out->view_base_mip, out->view_base_layer, 1};
        ic.extent = {w, h, 1};
        vkCmdCopyImage(cmd, st->out.image, VK_IMAGE_LAYOUT_GENERAL, out->vk_img.image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
    } else {
        VkImageBlit ib{};
        ib.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        ib.srcOffsets[1] = {static_cast<int32_t>(w), static_cast<int32_t>(h), 1};
        ib.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, out->view_base_mip, out->view_base_layer, 1};
        ib.dstOffsets[1] = {static_cast<int32_t>(w), static_cast<int32_t>(h), 1};
        vkCmdBlitImage(cmd, st->out.image, VK_IMAGE_LAYOUT_GENERAL, out->vk_img.image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ib, VK_FILTER_NEAREST);
    }
    cmd_transition_image(cmd, out->vk_img.image, VK_IMAGE_ASPECT_COLOR_BIT, out->vk_img.mip_levels,
                         out->vk_img.array_layers, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, out_home);
    set_layout(out->vk_img, out_home);
    cb->compute_desc_bound = false;
    cb->graphics_desc_bound = false;
    cb->pc_known = 0;
    cb->raster_owner = nullptr;
    cenc_finish_dispatch(cmd);
    if (bc_wanted(cb)) {
        char d[96];
        std::snprintf(d, sizeof(d), "MetalFX frame generation, FSR 3.1 %ux%u (vectors %ux%u)", w, h, in.prep.cw,
                      in.prep.ch);
        breadcrumb(cb, cmd, d);  // its own unit in the GPU profile
    }
    static std::atomic<uint64_t> s_n{0};
    const uint64_t n = s_n.fetch_add(1, std::memory_order_relaxed);
    if (n < 4 || (n & 1023) == 0) {
        char c[64], o[64];
        MLR_LOGI(kTag, "FSR frame generation #%llu (game): color=%s output=%s vectors %ux%u in %ux%u, camera near %.3f "
                 "%s tan(fovX/2) %.3f, dt %.1f ms, transfer %u, reset=%d, into the output by %s%s",
                 static_cast<unsigned long long>(n), tex_desc(cur, c, sizeof(c)), tex_desc(out, o, sizeof(o)), in.prep.cw,
                 in.prep.ch, in.prep.w, in.prep.h, in.cam.near_m, in.cam.finite ? "finite" : "infinite",
                 in.cam.tan_half_fov_x, in.dt * 1e3f, in.transfer, was_reset ? 1 : 0, raw ? "copy" : "blit",
                 in.target_bgr ? " (BGRA byte order)" : "");
    }
    return nullptr;
}

// --- the present path (fg_present) -----------------------------------------------------------------------------
// What present_plan() found for the frame being committed, read by present_record() under the recording lock.
// Presenting thread only.
struct Pending {
    State* st = nullptr;
    Input in;
};
Pending g_pending;

// Whether a generated frame fits between two game frames: two presents per game frame must not outrun the display.
// On below a game rate of 0.55 of the display's, off again above 0.62 (two presents then wait for the display and slow
// the game down).
bool room_for_frame(int64_t now) {
    static int64_t s_last_ns = 0;
    static double s_period_ns = 0.0;
    static bool s_room = false;
    if (s_last_ns != 0) {
        const double dt = static_cast<double>(now - s_last_ns);
        if (dt > 250e6) {
            s_period_ns = 0.0;
        } else if (dt > 2e6) {
            s_period_ns = s_period_ns > 0.0 ? s_period_ns + (dt - s_period_ns) * 0.1 : dt;
        }
    }
    s_last_ns = now;
    if (s_period_ns <= 0.0) return s_room = false;
    const double ratio = static_cast<double>(framegen::display_period_ns()) / s_period_ns;  // game rate / display rate
    const bool room = s_room ? ratio < 0.62 : ratio < 0.55;
    if (room != s_room) {
        s_room = room;
        MLR_LOGI(kTag, "FSR frame generation: %s (game frame %.1f ms, display refresh %.1f ms)",
                 room ? "there is room for inserted frames" : "no room for inserted frames: the game is faster than half the display rate",
                 s_period_ns / 1e6, static_cast<double>(framegen::display_period_ns()) / 1e6);
    }
    return room;
}

// How the present path paired frames with their depth / motion (present thread; logged every 10 s while FSR is on).
struct PairStats {
    uint64_t tagged = 0, newest = 0, no_set = 0, repeat = 0, overwritten = 0;
    int64_t since_ns = 0;
};
constexpr uint32_t kUntaggedRun = 8;
// Not a failure: a fast game needs no inserted frames (fallback_tick does not count it against the engine).
constexpr const char kWhyNoRoom[] = "the game is faster than half the display rate";
uint32_t g_untagged_run = 0;   // untagged frames in a row (present thread)
bool g_untagged_mode = false;  // tags proved unreliable for this game: untagged frames take the newest set

// Before the recording lock: finds the frame's prepared depth / motion and gets pipelines and images ready. feed: the
// passes must be recorded for this frame; generate: and a generated frame is wanted; target16: in an RGBA16F target.
void present_plan(MlrMTLTexture* src, bool& feed, bool& generate, bool& target16) {
    feed = generate = target16 = false;
    g_pending.st = nullptr;
    const int64_t mono = mono_now_ns();
    const bool room = room_for_frame(mono);
    const auto skip = [&](const char* why, bool keep_history = false) {
        if (g_why.exchange(why, std::memory_order_relaxed) != why) {
            MLR_LOGI(kTag, "FSR frame generation: no frame is made (%s)", why);
        }
        if (!keep_history) note_reset();
    };
    VkFormat src_fmt = VK_FORMAT_UNDEFINED;
    bool out16 = false;
    if (srgb_to_unorm(src->vk_img.format) != src->vk_img.format) {
        return skip("the game's frame is sRGB-encoded: its generated frame would be shown with another encoding");
    }
    if (!source_format(src->vk_img.format, src_fmt, out16)) return skip("the game's frame has a format FSR does not read");
    g_screen_w.store(src->vk_img.width, std::memory_order_relaxed);
    g_screen_h.store(src->vk_img.height, std::memory_order_relaxed);
    g_screen_fmt.store(static_cast<int32_t>(src_fmt), std::memory_order_relaxed);
    if (g_ui_reset_pending.exchange(false, std::memory_order_relaxed)) note_reset();
    Input in;
    // The snapshot the game's last write of this drawable was tagged with; without tags (a game whose frame reaches the
    // drawable by a path note_drawable_write does not see) the newest set, as up to 0.2.33.
    const uint64_t tag = __atomic_exchange_n(&src->fg_prep_seq, uint64_t{0}, __ATOMIC_ACQ_REL);
    __atomic_store_n(&src->fg_hudless_seq, uint64_t{0}, __ATOMIC_RELEASE);
    __atomic_store_n(&src->fg_base_seq, uint64_t{0}, __ATOMIC_RELEASE);
    // Pairing the frame with its depth / motion. Tagged drawables (Lies of P) pair by tag. A drawable without a tag
    // pairs with the newest set when tags are not reliable for this game: kUntaggedRun untagged frames in a row while
    // sets are being prepared (a game whose frame reaches the drawable by a path that does not tag it: a compute write,
    // a copy by a path note_copy_write does not see). A tagged frame that pairs switches back to tags.
    static PairStats s_pair;
    if (s_pair.since_ns == 0) s_pair.since_ns = mono;
    const uint64_t newest = g_newest_prep_seq.load(std::memory_order_acquire);
    int miss = kMissNone;
    uint64_t consumed = 0;
    const char* why = nullptr;
    if (g_drawable_tagged.load(std::memory_order_acquire) && tagged_prep(tag, in.prep, miss, consumed)) {
        ++s_pair.tagged;
        g_untagged_run = 0;
        if (g_untagged_mode) {
            g_untagged_mode = false;
            MLR_LOGI(kTag, "FSR frame generation: drawable tags work again (snapshot %llu): frames pair by tag",
                     static_cast<unsigned long long>(tag));
        }
    } else if (!g_drawable_tagged.load(std::memory_order_acquire) || miss == kMissUntagged) {
        const bool tagged_game = g_drawable_tagged.load(std::memory_order_acquire);
        if (tagged_game && !g_untagged_mode && newest != 0 && ++g_untagged_run >= kUntaggedRun) {
            g_untagged_mode = true;
            MLR_LOGW(kTag, "FSR frame generation: %u frames in a row reached the screen without a tag (snapshot used "
                     "last %llu, newest prepared %llu): frames pair with the newest prepared set",
                     kUntaggedRun, static_cast<unsigned long long>(consumed), static_cast<unsigned long long>(newest));
        }
        if ((!tagged_game || g_untagged_mode) && newest_prep(in.prep)) {
            ++s_pair.newest;
        } else {
            ++s_pair.no_set;
            why = newest == 0 ? "the game does not run its MetalFX upscaler now: no motion vectors (in its settings: "
                                "upscaling MetalFX / TSR with MetalFX)"
                              : "the frame shown carries no upscaler pass of its own (no new depth / motion since the "
                                "last frame made)";
        }
    } else if (miss == kMissRepeat) {
        ++s_pair.repeat;
        why = "the frame shown was shown before (its upscaler pass was used already)";
    } else {
        ++s_pair.overwritten;
        why = "the frame's depth / motion were overwritten: the screen runs more than 4 game frames behind its upscaler";
    }
    if (mono - s_pair.since_ns >= 10'000'000'000LL) {
        MLR_LOGI(kTag, "FSR frame generation 10s pairing: by tag %llu, newest set %llu | refused: no set %llu, shown "
                 "before %llu, overwritten %llu | history restarted for a frame the game did not show %llu | last tag "
                 "%llu, used last %llu, newest %llu%s",
                 static_cast<unsigned long long>(s_pair.tagged), static_cast<unsigned long long>(s_pair.newest),
                 static_cast<unsigned long long>(s_pair.no_set), static_cast<unsigned long long>(s_pair.repeat),
                 static_cast<unsigned long long>(s_pair.overwritten),
                 static_cast<unsigned long long>(g_stat_gaps.exchange(0, std::memory_order_relaxed)),
                 static_cast<unsigned long long>(tag),
                 static_cast<unsigned long long>(consumed), static_cast<unsigned long long>(newest),
                 g_untagged_mode ? " (untagged mode)" : "");
        s_pair = PairStats{};
        s_pair.since_ns = mono;
    }
    if (why) {
        if (g_why.load(std::memory_order_relaxed) != why) {
            MLR_LOGI(kTag, "FSR frame generation: tag %llu, used last %llu, newest prepared %llu",
                     static_cast<unsigned long long>(tag), static_cast<unsigned long long>(consumed),
                     static_cast<unsigned long long>(newest));
        }
        // A frame shown twice changes nothing for the next new one: the frame before it is still the one in the history.
        return skip(why, miss == kMissRepeat);
    }
    // Not worth the optical flow of every frame while no frame can be shown: the history restarts when there is room.
    if (!room) return skip(kWhyNoRoom);
    if (!ensure()) return skip("pipelines unavailable (see the log)");
    State* st = ensure_state(src->vk_img.width, src->vk_img.height, in.prep.w, in.prep.h, src_fmt, 0);
    if (!st) return skip("images unavailable (see the log)");
    // The camera is not known here: the assumed one with an infinite far plane (in.cam as it is). The passes
    // compare view depths mostly relative to each other, so the near plane's value matters little.
    const int64_t now = steady_now_ns();
    in.dt = st->last_ns ? std::clamp(static_cast<float>(now - st->last_ns) * 1e-9f, 0.0f, 1.0f) : 1.0f / 60.0f;
    st->last_ns = now;
    transfer_of(src_fmt, in);
    in.target16 = out16;
    const bool want_hudless = g_ui_hudless.load(std::memory_order_relaxed);
    in.hudless = want_hudless && in.prep.has_hudless && in.prep.hudless_img != VK_NULL_HANDLE &&
                 in.prep.hw == src->vk_img.width && in.prep.hh == src->vk_img.height &&
                 in.prep.hudless_fmt == src_fmt;
    in.ui_shader_guard = g_ui_shader.load(std::memory_order_relaxed);
    g_pending.st = st;
    g_pending.in = in;
    g_why.store(nullptr, std::memory_order_relaxed);
    feed = generate = true;
    target16 = out16;
}

// Under the recording lock: the frame's colour (`src`, in its home layout) into the state, then the passes. target: the
// generated frame's storage view (GENERAL; RGBA8 or RGBA16F as present_plan said), null when no swapchain image was
// there for it (the optical flow still runs). False: nothing recorded.
bool present_record(MlrMTLCommandBuffer* cb, MlrMTLTexture* src, VkImageView target) MLR_REQUIRES(g_vk_cmd_mtx) {
    State* st = g_pending.st;
    if (!st || st != g_state || cb->cmd == VK_NULL_HANDLE || src->vk_img.width != st->dw ||
        src->vk_img.height != st->dh) {
        return false;
    }
    VkCommandBuffer cmd = cb->cmd;
    Input in = g_pending.in;
    in.target = target;
    in.reset = note_gap(st, in.prep.seq);
    const bool use_hudless = in.hudless && in.prep.hudless_img != VK_NULL_HANDLE && src->vk_img.view != VK_NULL_HANDLE;
    const bool was_reset = in.reset || !st->history || (st->was_hudless != use_hudless);
    begin_images(cmd, st);
    const VkImageLayout home = src->vk_img.current_layout;
    if (use_hudless) {
        in.present_view = src->vk_img.view;
        copy_source(cmd, st, in.prep.hudless_img, 0, 0);
        cmd_transition_image(cmd, src->vk_img.image, VK_IMAGE_ASPECT_COLOR_BIT, src->vk_img.mip_levels,
                             src->vk_img.array_layers, home, VK_IMAGE_LAYOUT_GENERAL);
        record(cmd, st, in);
        cmd_transition_image(cmd, src->vk_img.image, VK_IMAGE_ASPECT_COLOR_BIT, src->vk_img.mip_levels,
                             src->vk_img.array_layers, VK_IMAGE_LAYOUT_GENERAL, home);
    } else {
        in.hudless = false;
        in.present_view = VK_NULL_HANDLE;
        cmd_transition_image(cmd, src->vk_img.image, VK_IMAGE_ASPECT_COLOR_BIT, src->vk_img.mip_levels,
                             src->vk_img.array_layers, home, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        copy_source(cmd, st, src->vk_img.image, 0, 0);
        cmd_transition_image(cmd, src->vk_img.image, VK_IMAGE_ASPECT_COLOR_BIT, src->vk_img.mip_levels,
                             src->vk_img.array_layers, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, home);
        record(cmd, st, in);
    }
    if (target != VK_NULL_HANDLE) {
        g_stat_ui_frames.fetch_add(1, std::memory_order_relaxed);
        if (use_hudless) g_stat_hudless_used.fetch_add(1, std::memory_order_relaxed);
    }
    cb->compute_desc_bound = false;
    cb->pc_known = 0;
    if (bc_wanted(cb)) {
        cenc_finish_dispatch(cmd);  // the passes' writes before the breadcrumb (as after every compute unit)
        char d[96];
        std::snprintf(d, sizeof(d), "FSR 3.1 frame generation %ux%u (vectors %ux%u)%s", st->dw, st->dh, in.prep.cw,
                      in.prep.ch, target == VK_NULL_HANDLE ? ", optical flow only" : "");
        breadcrumb(cb, cmd, d);  // its own unit in the GPU profile
    }
    static std::atomic<uint64_t> s_n{0};
    const uint64_t n = s_n.fetch_add(1, std::memory_order_relaxed);
    if (n < 4 || (n & 1023) == 0) {
        MLR_LOGI(kTag, "FSR frame generation #%llu (present): frame %ux%u VkFormat %d, vectors %ux%u in %ux%u, assumed "
                 "camera (near %.1f m, 80 deg), dt %.1f ms, transfer %u, hudless=%d, ui_guard=%d, reset=%d, target %s",
                 static_cast<unsigned long long>(n), st->dw, st->dh, static_cast<int>(st->src_fmt), in.prep.cw, in.prep.ch,
                 in.prep.w, in.prep.h, kNear, in.dt * 1e3f, in.transfer, use_hudless ? 1 : 0, in.ui_shader_guard ? 1 : 0,
                 was_reset ? 1 : 0,
                 target == VK_NULL_HANDLE ? "none (optical flow only)" : (in.target16 ? "RGBA16F" : "RGBA8"));
    }
    return true;
}

void set_ui_options(bool hudless, bool shader_guard) {
    const bool prev_h = g_ui_hudless.exchange(hudless, std::memory_order_relaxed);
    const bool prev_s = g_ui_shader.exchange(shader_guard, std::memory_order_relaxed);
    if (prev_h != hudless || prev_s != shader_guard) {
        g_stat_hudless_used.store(0, std::memory_order_relaxed);
        g_stat_ui_frames.store(0, std::memory_order_relaxed);
        g_ui_reset_pending.store(true, std::memory_order_relaxed);
        MLR_LOGI(kTag, "FSR frame generation UI switches: Auto-HUDLess %s -> %s, shader UI guard %s -> %s",
                 prev_h ? "on" : "off", hudless ? "on" : "off", prev_s ? "on" : "off", shader_guard ? "on" : "off");
    }
}

// --- what the player is told, and LSFG in FSR's place while the game gives no vectors ----------------------------
// FSR 3.1 at present needs the game's MetalFX upscaler (its depth and motion vectors). A game that has one may run
// without it (the player chose another upscaler in its settings): after kNoVectorsNs without vectors LSFG takes the
// frames (when its Lossless.dll was given), until vectors arrive again. Hint codes for the launcher's notice
// (nativeGetFsrFgHint): kHintNone, kHintNoVectorsLsfg (LSFG runs meanwhile), kHintNoVectors (nothing runs),
// kHintNoFrames (vectors arrive but no frame is made: a fault of ours, the log says why). User, 2026-12-09.
enum : int { kHintNone = 0, kHintNoVectorsLsfg = 1, kHintNoVectors = 2, kHintNoFrames = 3 };
constexpr int64_t kVectorsFreshNs = 300'000'000;
constexpr int64_t kNoVectorsNs = 2'500'000'000LL;
constexpr int64_t kNoFramesNs = 3'000'000'000LL;
constexpr int64_t kTellNeverNs = 30'000'000'000LL;   // no vectors since the start: told after this
constexpr int64_t kTellStoppedNs = 10'000'000'000LL;  // vectors stopped during play: told after this
std::atomic<int> g_hint{kHintNone};
std::atomic<bool> g_lsfg_instead{false};

// Presenting thread, every presented frame while the player has FSR 3.1 chosen and on. True: LSFG makes this frame's
// generated frames instead (lsfg_available: its library is loaded and ready).
bool fallback_tick(bool lsfg_available) {
    static int64_t s_novec_since = 0, s_nomade_since = 0;
    static uint64_t s_made_seen = 0;
    const int64_t now = mono_now_ns();
    const int64_t prep_ns = g_newest_prep_ns.load(std::memory_order_acquire);
    if (prep_ns != 0 && now - prep_ns < kVectorsFreshNs) {
        if (s_novec_since != 0) {
            // Back from a stretch without vectors: the no-vectors notice goes, the no-frames check starts afresh.
            s_novec_since = 0;
            s_nomade_since = 0;
            s_made_seen = g_stat_made.load(std::memory_order_relaxed);
            const int h = g_hint.load(std::memory_order_relaxed);
            if (h == kHintNoVectorsLsfg || h == kHintNoVectors) g_hint.store(kHintNone, std::memory_order_relaxed);
        }
        if (g_lsfg_instead.exchange(false, std::memory_order_relaxed)) {
            MLR_LOGI(kTag, "FSR frame generation: the game's motion vectors are back: FSR 3.1 makes the frames again "
                     "(LSFG stood in)");
        }
        const uint64_t made = g_stat_made.load(std::memory_order_relaxed);
        const char* why = g_why.load(std::memory_order_relaxed);
        if (made != s_made_seen || why == nullptr || why == kWhyNoRoom) {
            s_made_seen = made;
            s_nomade_since = 0;
            g_hint.store(kHintNone, std::memory_order_relaxed);
        } else if (s_nomade_since == 0) {
            s_nomade_since = now;
        } else if (now - s_nomade_since >= kNoFramesNs &&
                   g_hint.exchange(kHintNoFrames, std::memory_order_relaxed) != kHintNoFrames) {
            MLR_LOGW(kTag, "FSR frame generation: the game's motion vectors arrive but no frame was made for %.0f s (%s): "
                     "the player is asked for the log", static_cast<double>(kNoFramesNs) / 1e9, why);
        }
        return false;
    }
    s_nomade_since = 0;
    if (s_novec_since == 0) s_novec_since = now;
    const int64_t without = now - s_novec_since;
    if (without < kNoVectorsNs) return g_lsfg_instead.load(std::memory_order_relaxed) && lsfg_available;
    if (lsfg_available && !g_lsfg_instead.exchange(true, std::memory_order_relaxed)) {
        MLR_LOGI(kTag, "FSR frame generation: no motion vectors from the game for %.1f s: LSFG makes the frames until "
                 "they come back", static_cast<double>(without) / 1e9);
    }
    // The player is told later: menus, loading screens and pauses run without the upscaler too. Longer while the game
    // has never given vectors in this run (its start), shorter once they stopped during play.
    const int64_t tell_after = prep_ns == 0 ? kTellNeverNs : kTellStoppedNs;
    if (without < tell_after) return lsfg_available;
    const int hint = lsfg_available ? kHintNoVectorsLsfg : kHintNoVectors;
    if (g_hint.exchange(hint, std::memory_order_relaxed) != hint) {
        MLR_LOGW(kTag, "FSR frame generation: no motion vectors from the game for %.1f s (its MetalFX upscaler is off "
                 "in its settings, or it never ran): %s", static_cast<double>(now - s_novec_since) / 1e9,
                 lsfg_available ? "LSFG makes the frames until they come back" : "no frames (LSFG has no Lossless.dll)");
    }
    return lsfg_available;
}

// FSR chosen but off (multiplier 0, another engine): the notice goes.
void fallback_idle() {
    g_hint.store(kHintNone, std::memory_order_relaxed);
    g_lsfg_instead.store(false, std::memory_order_relaxed);
}

int hint() { return g_hint.load(std::memory_order_relaxed); }

// One line for the in-game panel; "!" first marks a failure.
std::string status_text() {
    if (g_failed) return "! FSR 3.1: unavailable on this GPU (see the log)";
    if (g_lsfg_instead.load(std::memory_order_relaxed)) {
        return "! FSR 3.1: the game gives no motion vectors (turn on its MetalFX upscaler); LSFG makes the frames "
               "meanwhile";
    }
    if (g_hint.load(std::memory_order_relaxed) == kHintNoVectors) {
        return "! FSR 3.1: the game gives no motion vectors - turn on the MetalFX upscaler in its graphics settings";
    }
    const uint64_t made = g_stat_made.load(std::memory_order_relaxed);
    const uint64_t fed = g_stat_fed.load(std::memory_order_relaxed);
    const uint64_t left = framegen::stats().left_out;  // fg_present counts both engines there (no swapchain image)
    char buf[460];
    if (!present_on()) {
        std::snprintf(buf, sizeof(buf), "FSR 3.1 ready (off)");
        return buf;
    }
    const char* why = g_why.load(std::memory_order_relaxed);
    if (why) {
        std::snprintf(buf, sizeof(buf), "FSR 3.1: no frames now - %s", why);
        return buf;
    }
    int len = std::snprintf(buf, sizeof(buf), "FSR 3.1 x2 running: %llu frames inserted over %llu game frames, %llu left out",
                            static_cast<unsigned long long>(made), static_cast<unsigned long long>(fed),
                            static_cast<unsigned long long>(left));
    const bool want_h = g_ui_hudless.load(std::memory_order_relaxed);
    const bool want_s = g_ui_shader.load(std::memory_order_relaxed);
    if ((want_h || want_s) && len > 0 && static_cast<size_t>(len) < sizeof(buf)) {
        const uint64_t h_used = g_stat_hudless_used.load(std::memory_order_relaxed);
        const uint64_t ui_tot = g_stat_ui_frames.load(std::memory_order_relaxed);
        if (want_h && want_s) {
            std::snprintf(buf + len, sizeof(buf) - static_cast<size_t>(len),
                          " | UI: HUDLess %llu/%llu + shader", static_cast<unsigned long long>(h_used),
                          static_cast<unsigned long long>(ui_tot));
        } else if (want_h) {
            std::snprintf(buf + len, sizeof(buf) - static_cast<size_t>(len),
                          " | UI: HUDLess %llu/%llu", static_cast<unsigned long long>(h_used),
                          static_cast<unsigned long long>(ui_tot));
        } else {
            std::snprintf(buf + len, sizeof(buf) - static_cast<size_t>(len), " | UI: shader guard");
        }
    }
    return buf;
}

}  // namespace fsrfg
