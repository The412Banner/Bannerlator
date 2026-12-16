// Part of metal_runtime.cpp: present path: shader copy into a pre-rotated swapchain, drawable composite, frame
// generation. Included there, inside namespace machlator::gfx::metal and its anonymous namespace, at the place the code
// used to stand: it is not a translation unit of its own and relies on everything defined above the include.

// --- Shader copy into the swapchain ---------------------------------------------------------------------------
// A pre-rotated swapchain holds the picture turned, which a blit cannot do: the frame is drawn into it with a
// fullscreen-triangle fragment pass (bilinear). Recorded at commit with g_vk_cmd_mtx held.
//
// The same pass runs the present-time spatial upscalers (removed in CyPort 0.1.271, back on 2026-12-10 for games
// without a MetalFX upscaler, chosen in the in-game overlay): the game renders at the chosen render size, the launcher
// gives the Android surface the screen's own size, and the enlargement is AMD FSR 1 (EASU into an output-size
// intermediate + RCAS into the swapchain image) or Qualcomm SGSR 1 (one pass) instead of the bilinear blit. Fragment
// passes: any swapchain format works and the tiler keeps each pass in GMEM. Sources and licenses:
// shaders/fsr1_easu.frag, fsr1_rcas.frag, sgsr1.frag (THIRD_PARTY_NOTICES.md).
namespace present_up {

constexpr uint32_t kVs[] = {
#include "shaders/present_fullscreen.vert.spv.inc"
};
constexpr uint32_t kEasu[] = {
#include "shaders/fsr1_easu.frag.spv.inc"
};
constexpr uint32_t kRcas[] = {
#include "shaders/fsr1_rcas.frag.spv.inc"
};
constexpr uint32_t kSgsr[] = {
#include "shaders/sgsr1.frag.spv.inc"
};
constexpr uint32_t kCopy[] = {
#include "shaders/present_copy.frag.spv.inc"
};
enum Fs : uint32_t { kFsCopy = 0, kFsEasu = 1, kFsRcas = 2, kFsSgsr = 3, kFsCount = 4 };

// set_present_upscaler (any thread; read at every present): 0 = bilinear, 1 = FSR 1, 2 = SGSR 1; sharpness 0..1.
std::atomic<uint32_t> g_mode{0};
std::atomic<float> g_sharp{0.8f};
// What the last present did (picture_state()): width << 32 | height, and the upscaler that ran.
std::atomic<uint64_t> g_shown_frame{0}, g_shown_screen{0};
std::atomic<uint32_t> g_shown_by{0};
constexpr float kRcasMaxStops = 2.0f;      // FSR 1 RCAS: 0 stops = sharpest, 2 = softest; 0.9 = 0.2 stops (AMD default)
constexpr float kSgsrMinEdgeSharp = 1.0f;  // SGSR 1 edge sharpness 1..2; 1.0 = 2.0 (Qualcomm's reference value)

struct Push {
    float con0[4], con1[4], con2[4], con3[4];
    float offset[2];
    float sharp;
    float srgb;
    float rot[4];  // pre-rotation: [0] = 0..3 (none / 90 / 180 / 270 clockwise), [1], [2] = target width, height
};
static_assert(sizeof(Push) == 96, "push constant block must match the present copy shader");

// Swapchain pre-rotation (VkContext::swapchain_rotation): the target rectangle of a picture placed at (x, y) w x h in
// the landscape frame the user sees, inside an image that holds that frame turned `rot` quarter turns clockwise.
// `ext` is the landscape size. Inverse of frag_xy() in the shaders.
VkRect2D rotated_rect(uint32_t rot, VkExtent2D ext, int32_t x, int32_t y, uint32_t w, uint32_t h) {
    const int32_t W = static_cast<int32_t>(ext.width), H = static_cast<int32_t>(ext.height);
    const int32_t iw = static_cast<int32_t>(w), ih = static_cast<int32_t>(h);
    switch (rot) {
        case 1: return {{H - y - ih, x}, {h, w}};
        case 2: return {{W - x - iw, H - y - ih}, {w, h}};
        case 3: return {{y, W - x - iw}, {h, w}};
        default: return {{x, y}, {w, h}};
    }
}
VkExtent2D rotated_extent(uint32_t rot, VkExtent2D ext) {
    return (rot & 1) ? VkExtent2D{ext.height, ext.width} : ext;
}

constexpr uint32_t kSetRing = 32;          // descriptor sets reused round-robin (1 per frame >> frames in flight)

bool g_failed = false;
bool g_ready = false;
VkSampler g_smp = VK_NULL_HANDLE;
VkDescriptorSetLayout g_dsl = VK_NULL_HANDLE;
VkPipelineLayout g_layout = VK_NULL_HANDLE;
VkDescriptorPool g_pool = VK_NULL_HANDLE;
VkDescriptorSet g_sets[kSetRing]{};
uint32_t g_set_next = 0;
VkShaderModule g_vs = VK_NULL_HANDLE;
VkShaderModule g_fs[kFsCount]{};
struct PassObjs {
    VkRenderPass rp = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
};
// (fs, target format, final pass, target cleared first)
std::map<std::tuple<uint32_t, VkFormat, bool, bool>, PassObjs> g_passes;
// FSR 1 intermediate (EASU output, output resolution). A new one only comes with a new output size; the old one is
// destroyed kMidRetireFrames presents later (frames in flight may still read it).
struct Mid {
    vk::VkAllocatedImage img{};
    VkImageView sample_view = VK_NULL_HANDLE;
    VkFramebuffer fb = VK_NULL_HANDLE;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    uint32_t w = 0, h = 0;
};
Mid g_mid;
struct RetiredMid {
    Mid mid;
    uint64_t frame;
};
std::vector<RetiredMid> g_mid_retired;
constexpr uint64_t kMidRetireFrames = 8;

void destroy_mid(Mid& m) {
    VkDevice dev = g_vk->device();
    if (m.fb != VK_NULL_HANDLE) vkDestroyFramebuffer(dev, m.fb, nullptr);
    if (m.sample_view != VK_NULL_HANDLE) vkDestroyImageView(dev, m.sample_view, nullptr);
    if (m.img.image != VK_NULL_HANDLE) g_vk->destroy_image(m.img);
    m = Mid{};
}

bool ensure_base() {
    if (g_ready) return true;
    if (g_failed || !g_vk) return false;
    g_failed = true;  // until everything below succeeds
    VkDevice dev = g_vk->device();
    auto make_module = [&](const uint32_t* code, size_t bytes, VkShaderModule& out) {
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = bytes;
        smci.pCode = code;
        return vkCreateShaderModule(dev, &smci, nullptr, &out) == VK_SUCCESS;
    };
    bool ok = make_module(kVs, sizeof(kVs), g_vs) && make_module(kCopy, sizeof(kCopy), g_fs[kFsCopy]) &&
              make_module(kEasu, sizeof(kEasu), g_fs[kFsEasu]) && make_module(kRcas, sizeof(kRcas), g_fs[kFsRcas]) &&
              make_module(kSgsr, sizeof(kSgsr), g_fs[kFsSgsr]);
    if (ok) {
        VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sci.magFilter = VK_FILTER_LINEAR;
        sci.minFilter = VK_FILTER_LINEAR;
        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.maxLod = 0.0f;
        ok = vkCreateSampler(dev, &sci, nullptr, &g_smp) == VK_SUCCESS;
    }
    if (ok) {
        VkDescriptorSetLayoutBinding b{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT,
                                       nullptr};
        VkDescriptorSetLayoutCreateInfo dlci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        dlci.bindingCount = 1;
        dlci.pBindings = &b;
        ok = vkCreateDescriptorSetLayout(dev, &dlci, nullptr, &g_dsl) == VK_SUCCESS;
    }
    if (ok) {
        VkPushConstantRange pcr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push)};
        VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        plci.setLayoutCount = 1;
        plci.pSetLayouts = &g_dsl;
        plci.pushConstantRangeCount = 1;
        plci.pPushConstantRanges = &pcr;
        ok = vkCreatePipelineLayout(dev, &plci, nullptr, &g_layout) == VK_SUCCESS;
    }
    if (ok) {
        const VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kSetRing};
        VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpci.maxSets = kSetRing;
        dpci.poolSizeCount = 1;
        dpci.pPoolSizes = &ps;
        ok = vkCreateDescriptorPool(dev, &dpci, nullptr, &g_pool) == VK_SUCCESS;
    }
    if (ok) {
        VkDescriptorSetLayout layouts[kSetRing];
        for (auto& l : layouts) l = g_dsl;
        VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dsai.descriptorPool = g_pool;
        dsai.descriptorSetCount = kSetRing;
        dsai.pSetLayouts = layouts;
        ok = vkAllocateDescriptorSets(dev, &dsai, g_sets) == VK_SUCCESS;
    }
    if (!ok) {
        MLR_LOGE(kTag, "Present copy shader: Vulkan setup failed");
        return false;
    }
    g_failed = false;
    g_ready = true;
    return true;
}

// Render pass + pipeline drawing `fs` into a `fmt` target. Final pass: the swapchain image (PRESENT_SRC afterwards),
// cleared black first only when the picture leaves bars (`clear`): a picture that covers the whole image overwrites
// every pixel, and the clear was one more full-size write of the swapchain image per frame. Otherwise the
// intermediate (contents discarded, sampled afterwards).
const PassObjs* pass_objs(uint32_t fs, VkFormat fmt, bool final_pass, bool clear) {
    clear = clear && final_pass;
    const auto key = std::make_tuple(fs, fmt, final_pass, clear);
    if (auto it = g_passes.find(key); it != g_passes.end()) return &it->second;
    VkDevice dev = g_vk->device();
    PassObjs po;
    VkAttachmentDescription ad{};
    ad.format = fmt;
    ad.samples = VK_SAMPLE_COUNT_1_BIT;
    ad.loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    ad.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ad.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    ad.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    ad.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    ad.finalLayout = final_pass ? VK_IMAGE_LAYOUT_PRESENT_SRC_KHR : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkAttachmentReference cref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &cref;
    VkSubpassDependency deps[2]{};
    // In: the acquire semaphore wait (COLOR_ATTACHMENT_OUTPUT) / the previous frame's read of the intermediate.
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass = 0;
    deps[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    // Out: present (final) or the next pass sampling the intermediate.
    deps[1].srcSubpass = 0;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[1].dstStageMask = final_pass ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    deps[1].dstAccessMask = final_pass ? 0 : VK_ACCESS_SHADER_READ_BIT;
    VkRenderPassCreateInfo rpci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpci.attachmentCount = 1;
    rpci.pAttachments = &ad;
    rpci.subpassCount = 1;
    rpci.pSubpasses = &sub;
    rpci.dependencyCount = 2;
    rpci.pDependencies = deps;
    if (vkCreateRenderPass(dev, &rpci, nullptr, &po.rp) != VK_SUCCESS) return nullptr;

    VkPipelineShaderStageCreateInfo st[2]{};
    st[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, g_vs, "main",
             nullptr};
    st[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, g_fs[fs],
             "main", nullptr};
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cba{};
    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
                         VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;
    const VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo gpci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gpci.stageCount = 2;
    gpci.pStages = st;
    gpci.pVertexInputState = &vi;
    gpci.pInputAssemblyState = &ia;
    gpci.pViewportState = &vp;
    gpci.pRasterizationState = &rs;
    gpci.pMultisampleState = &ms;
    gpci.pColorBlendState = &cb;
    gpci.pDynamicState = &ds;
    gpci.layout = g_layout;
    gpci.renderPass = po.rp;
    if (vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpci, nullptr, &po.pipe) != VK_SUCCESS) {
        vkDestroyRenderPass(dev, po.rp, nullptr);
        return nullptr;
    }
    return &g_passes.emplace(key, po).first->second;
}

// FSR 1 intermediate of w x h in `fmt` for the EASU pass `rp`.
bool ensure_mid(uint32_t w, uint32_t h, VkFormat fmt, VkRenderPass rp) {
    const uint64_t frame = g_present_count.load(std::memory_order_relaxed);
    std::erase_if(g_mid_retired, [&](RetiredMid& r) {
        if (frame < r.frame + kMidRetireFrames) return false;
        destroy_mid(r.mid);
        return true;
    });
    if (g_mid.img.image != VK_NULL_HANDLE && g_mid.w == w && g_mid.h == h && g_mid.fmt == fmt) return true;
    Mid m;
    if (!g_vk->create_image(w, h, 1, 1, fmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                            VK_IMAGE_ASPECT_COLOR_BIT, m.img)) {
        return false;
    }
    m.sample_view = create_2d_array_view(m.img.image, fmt, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1);
    VkFramebufferCreateInfo fbci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fbci.renderPass = rp;
    fbci.attachmentCount = 1;
    fbci.pAttachments = &m.img.view;
    fbci.width = w;
    fbci.height = h;
    fbci.layers = 1;
    if (m.sample_view == VK_NULL_HANDLE || vkCreateFramebuffer(g_vk->device(), &fbci, nullptr, &m.fb) != VK_SUCCESS) {
        destroy_mid(m);
        return false;
    }
    m.fmt = fmt;
    m.w = w;
    m.h = h;
    if (g_mid.img.image != VK_NULL_HANDLE) g_mid_retired.push_back({g_mid, frame});
    g_mid = m;
    MLR_LOGI(kTag, "Present upscaler FSR 1: intermediate %ux%u VkFormat %d", w, h, static_cast<int>(fmt));
    return true;
}

VkFramebuffer swap_fb(VkRenderPass rp, VkImageView view, VkExtent2D ext) {
    std::vector<uint64_t> key{reinterpret_cast<uint64_t>(rp), ext.width, ext.height, reinterpret_cast<uint64_t>(view)};
    std::lock_guard fb_lock(g_rp_fb_mtx);  // render pass begin uses the cache in recording mode
    if (auto it = g_fb_cache.find(key); it != g_fb_cache.end()) return it->second;
    VkFramebufferCreateInfo fbci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fbci.renderPass = rp;
    fbci.attachmentCount = 1;
    fbci.pAttachments = &view;
    fbci.width = ext.width;
    fbci.height = ext.height;
    fbci.layers = 1;
    VkFramebuffer fb = VK_NULL_HANDLE;
    if (vkCreateFramebuffer(g_vk->device(), &fbci, nullptr, &fb) != VK_SUCCESS) return VK_NULL_HANDLE;
    g_stat_fb_created.fetch_add(1, std::memory_order_relaxed);
    g_fb_cache.emplace(std::move(key), fb);  // purged with the swapchain (purge_swapchain_fb_cache_locked)
    return fb;
}

void draw_pass(VkCommandBuffer cmd, const PassObjs& po, VkFramebuffer fb, VkExtent2D fb_ext, VkImageView src_view,
               VkImageLayout src_layout, int32_t ox, int32_t oy, uint32_t w, uint32_t h, const Push& pc) {
    VkDescriptorSet set = g_sets[g_set_next];
    g_set_next = (g_set_next + 1) % kSetRing;
    VkDescriptorImageInfo ii{g_smp, src_view, src_layout};
    VkWriteDescriptorSet wds{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    wds.dstSet = set;
    wds.descriptorCount = 1;
    wds.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wds.pImageInfo = &ii;
    vkUpdateDescriptorSets(g_vk->device(), 1, &wds, 0, nullptr);
    const VkClearValue clear{};  // black, alpha 0 (the swapchain is opaque)
    VkRenderPassBeginInfo rpbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rpbi.renderPass = po.rp;
    rpbi.framebuffer = fb;
    rpbi.renderArea = {{0, 0}, fb_ext};
    rpbi.clearValueCount = 1;
    rpbi.pClearValues = &clear;
    vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
    const VkViewport vp{static_cast<float>(ox), static_cast<float>(oy), static_cast<float>(w), static_cast<float>(h),
                        0.0f, 1.0f};
    const VkRect2D sc{{ox, oy}, {w, h}};
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &sc);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, po.pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_layout, 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(cmd, g_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(cmd);
}

// The upscaler that runs for a picture of sw x sh shown at dw x dh: 1 = FSR 1, 2 = SGSR 1, 0 = none (the bilinear
// copy / blit). Only an enlargement of an SDR frame: an HDR10 swapchain or a PQ frame needs the copy shader's
// encoding, which the upscaler passes do not have (said once in the log).
uint32_t upscaler_for(uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh) {
    const uint32_t mode = g_mode.load(std::memory_order_relaxed);
    if (mode == 0 || (dw <= sw && dh <= sh)) return 0;
    if (g_vk->hdr_output_active() || g_layer_pq.load(std::memory_order_acquire)) {
        static std::atomic<bool> s_said{false};
        if (!s_said.exchange(true, std::memory_order_relaxed)) {
            MLR_LOGW(kTag, "Present upscaler %s: not used for an HDR frame (the copy shader encodes it; bilinear)",
                     mode == 1 ? "FSR 1" : "SGSR 1");
        }
        return 0;
    }
    return mode;
}

// A blit of `src` into the swapchain would turn its sRGB-encoded values into linear ones that nothing encodes again (the
// swapchain is UNORM): a dark picture. The copy shader writes them as they belong.
bool blit_darkens(const MlrMTLTexture* src) {
    if (src->srgb_image) return true;
    const VkFormat sc = g_vk->swapchain_format();
    return srgb_to_unorm(src->vk_img.format) != src->vk_img.format && srgb_to_unorm(sc) == sc;
}

// Records `src` (sw x sh) into the swapchain image `view` at (ox, oy) dw x dh with a fragment pass: the spatial
// upscaler of upscaler_for(), or the bilinear copy shader (a pre-rotated swapchain, HDR10, a PQ frame). Returns false
// when it cannot run (no rotation: the caller blits; a rotation: the caller leaves the frame black).
// Caller holds g_vk_cmd_mtx. `ext`, (ox, oy), dw x dh are in the landscape frame the user sees; `rot` is the
// swapchain's pre-rotation (the image is rotated_extent(rot, ext)).
bool record(MlrMTLCommandBuffer* cb, MlrMTLTexture* src, VkImageView swap_view, VkExtent2D ext, int32_t ox, int32_t oy,
            uint32_t dw, uint32_t dh, uint32_t rot) MLR_REQUIRES(g_vk_cmd_mtx) {
    // An HDR10 swapchain takes this pass with or without a rotation: only a shader can PQ-encode the frame.
    const bool hdr = g_vk->hdr_output_active();
    const bool pq = g_layer_pq.load(std::memory_order_acquire);  // the frame holds PQ code values already
    const uint32_t sw = std::max(1u, src->vk_img.width), sh = std::max(1u, src->vk_img.height);
    const uint32_t mode = upscaler_for(sw, sh, dw, dh);
    if ((rot == 0 && !hdr && !pq && mode == 0 && !blit_darkens(src)) || src->array_view == VK_NULL_HANDLE ||
        !ensure_base()) {
        return false;
    }
    const VkExtent2D img_ext = rotated_extent(rot, ext);
    const VkRect2D dst = rotated_rect(rot, ext, ox, oy, dw, dh);
    const VkFormat sc_fmt = g_vk->swapchain_format();
    const bool src_srgb = srgb_to_unorm(src->vk_img.format) != src->vk_img.format;
    const bool dst_srgb = srgb_to_unorm(sc_fmt) != sc_fmt;
    const bool fsr = mode == 1;
    // Bars around the picture (aspect differs from the swapchain's) need the black clear; a full cover does not.
    const bool covers = ox == 0 && oy == 0 && dw == ext.width && dh == ext.height;
    const PassObjs* final_po = pass_objs(fsr ? kFsRcas : mode == 2 ? kFsSgsr : kFsCopy, sc_fmt, true, !covers);
    // Linear values (sRGB drawable) keep 16 bits in the intermediate; gamma-encoded ones fit 8.
    const VkFormat mid_fmt = src_srgb ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
    const PassObjs* mid_po = fsr ? pass_objs(kFsEasu, mid_fmt, false, false) : nullptr;
    if (!final_po || (fsr && (!mid_po || !ensure_mid(dw, dh, mid_fmt, mid_po->rp)))) {
        static std::atomic<uint32_t> s_warn{0};
        if (s_warn.fetch_add(1, std::memory_order_relaxed) < 3) {
            MLR_LOGW(kTag, "Present %s: pipeline / intermediate creation failed",
                     fsr ? "upscaler FSR 1" : mode == 2 ? "upscaler SGSR 1" : "copy shader");
        }
        return false;
    }
    VkFramebuffer sfb = swap_fb(final_po->rp, swap_view, img_ext);
    if (sfb == VK_NULL_HANDLE) return false;
    const float amount = g_sharp.load(std::memory_order_relaxed);
    // FSR 1: RCAS "sharpness" in stops (exp2(-stops) goes to the shader); SGSR 1: its EdgeSharpness.
    const float sharp = fsr ? std::exp2(-kRcasMaxStops * (1.0f - amount)) : kSgsrMinEdgeSharp + amount;
    {
        static uint64_t s_last = 0;
        const uint64_t key = (static_cast<uint64_t>(sw) << 48) ^ (static_cast<uint64_t>(sh) << 32) ^
                             (static_cast<uint64_t>(dw) << 16) ^ dh ^ (static_cast<uint64_t>(rot) << 58) ^
                             (static_cast<uint64_t>(mode) << 61);
        if (key != s_last) {
            s_last = key;
            MLR_LOGI(kTag, "Present %s: %ux%u -> %ux%u at (%d,%d) in swapchain %ux%u (src VkFormat "
                     "%d%s, swapchain VkFormat %d), swapchain image %s; pre-rotation %u deg (image %ux%u, target rect "
                     "(%d,%d) %ux%u)",
                     fsr ? "upscaler FSR 1 (EASU + RCAS)" : mode == 2 ? "upscaler SGSR 1" : "bilinear copy (shader)",
                     sw, sh, dw, dh, ox, oy, ext.width, ext.height, static_cast<int>(src->vk_img.format),
                     src_srgb ? " sRGB" : "", static_cast<int>(sc_fmt),
                     covers ? "not cleared (fully covered)" : "cleared for the bars", rot * 90, img_ext.width,
                     img_ext.height, dst.offset.x, dst.offset.y, dst.extent.width, dst.extent.height);
        }
    }
    VkCommandBuffer cmd = cb->cmd;
    const VkImageLayout src_home = src->vk_img.current_layout;
    // Every earlier write of the frame into the drawable -> fragment shader reads.
    VkImageMemoryBarrier ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    ib.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.image = src->vk_img.image;
    ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, std::max(1u, src->vk_img.mip_levels), 0,
                           std::max(1u, src->vk_img.array_layers)};
    ib.oldLayout = src_home;
    ib.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    ib.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    ib.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr,
                         0, nullptr, 1, &ib);
    Push pc{};
    pc.srgb = (src_srgb && !dst_srgb) ? 1.0f : 0.0f;
    if (pq) {
        // PQ frame (BT.2020, ST 2084): into an HDR10 swapchain as it is; into an SDR one decoded, BT.2020 -> BT.709,
        // SDR white = 1.0, soft shoulder, sRGB-encoded unless the swapchain view does it (present_copy.frag srgb = 3).
        pc.srgb = hdr ? 0.0f : 3.0f;
        pc.con2[0] = g_hdr_sdr_white_nits.load(std::memory_order_relaxed);
        pc.con2[2] = dst_srgb ? 0.0f : 1.0f;
        static int s_last_mode = -1;
        if (s_last_mode != (hdr ? 1 : 0)) {
            s_last_mode = hdr ? 1 : 0;
            MLR_LOGI(kTag, "PQ present: drawable VkFormat %d -> %s swapchain VkFormat %d (%s)",
                     static_cast<int>(src->vk_img.format), hdr ? "HDR10" : "SDR", static_cast<int>(sc_fmt),
                     hdr ? "copied as it is" : "decoded, SDR white 203 nits, tone-mapped");
        }
    } else if (hdr) {
        // scRGB -> BT.2020 -> nits (1.0 = SDR white) -> PQ (present_copy.frag encode_pq).
        pc.srgb = 2.0f;
        pc.con2[0] = g_hdr_sdr_white_nits.load(std::memory_order_relaxed);
        pc.con2[1] = g_hdr_max_nits.load(std::memory_order_relaxed);
        static uint64_t s_last_fmt = ~0ULL;
        if (s_last_fmt != static_cast<uint64_t>(src->vk_img.format)) {
            s_last_fmt = static_cast<uint64_t>(src->vk_img.format);
            MLR_LOGI(kTag, "HDR present: drawable VkFormat %d (scRGB expected: 97) -> HDR10 swapchain VkFormat %d, SDR "
                     "white %.0f nits, clipped at %.0f nits", static_cast<int>(src->vk_img.format),
                     static_cast<int>(sc_fmt), static_cast<double>(pc.con2[0]), static_cast<double>(pc.con2[1]));
        }
    }
    pc.rot[0] = static_cast<float>(rot);
    pc.rot[1] = static_cast<float>(img_ext.width);
    pc.rot[2] = static_cast<float>(img_ext.height);
    pc.offset[0] = static_cast<float>(ox);
    pc.offset[1] = static_cast<float>(oy);
    if (fsr) {
        // EASU: FsrEasuCon(viewport = input size = sw x sh, output = dw x dh), into the intermediate (no rotation).
        const float isx = 1.0f / static_cast<float>(sw), isy = 1.0f / static_cast<float>(sh);
        const float scx = static_cast<float>(sw) / static_cast<float>(dw);
        const float scy = static_cast<float>(sh) / static_cast<float>(dh);
        const Push e{{scx, scy, 0.5f * scx - 0.5f, 0.5f * scy - 0.5f}, {isx, isy, isx, -isy},
                     {-isx, 2.0f * isy, isx, 2.0f * isy}, {0.0f, 4.0f * isy, 0.0f, 0.0f}, {0.0f, 0.0f}, 0.0f, 0.0f,
                     {0.0f, 0.0f, 0.0f, 0.0f}};
        draw_pass(cmd, *mid_po, g_mid.fb, {dw, dh}, src->array_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 0, dw,
                  dh, e);
        // RCAS from the intermediate into the swapchain image (encodes sRGB when needed, turns a pre-rotated one).
        pc.sharp = sharp;
        draw_pass(cmd, *final_po, sfb, img_ext, g_mid.sample_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  dst.offset.x, dst.offset.y, dst.extent.width, dst.extent.height, pc);
    } else {
        pc.con0[0] = 1.0f / static_cast<float>(dw);  // all the copy shader reads besides the offset
        pc.con0[1] = 1.0f / static_cast<float>(dh);
        pc.con1[0] = 1.0f / static_cast<float>(sw);
        pc.con1[1] = 1.0f / static_cast<float>(sh);
        pc.con1[2] = static_cast<float>(sw);
        pc.con1[3] = static_cast<float>(sh);
        pc.sharp = mode == 2 ? sharp : 0.0f;
        // SGSR 1 (one pass) and the plain copy.
        draw_pass(cmd, *final_po, sfb, img_ext, src->array_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  dst.offset.x, dst.offset.y, dst.extent.width, dst.extent.height, pc);
    }
    // Drawable back home; the next frame's writes into it wait for these reads.
    ib.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    ib.newLayout = src_home;
    ib.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    ib.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    if (ib.newLayout == VK_IMAGE_LAYOUT_UNDEFINED) ib.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
                         0, nullptr, 1, &ib);
    src->vk_img.current_layout = ib.newLayout;
    // The game's own descriptor set / pipeline / dynamic state must be re-sent by its next draw.
    cb->graphics_desc_bound = false;
    cb->pc_known = 0;
    cb->raster_owner = nullptr;
    return true;
}
}  // namespace present_up

// Presenting a composited drawable: copy the game's frame into the acquired swapchain image, scaled to fit
// (aspect kept) and centered, black elsewhere. Recorded at commit (g_vk_cmd_mtx held), so it follows every
// encoder of this command buffer; cb waits on the acquire semaphore at COLOR_ATTACHMENT_OUTPUT, which the
// first barrier chains to.
//
// `src` is the drawable's offscreen texture, or (frame generation) a generated frame of the same size on its way
// into a swapchain image of its own.
void record_composite_into(MlrMTLCommandBuffer* cb, MlrMTLTexture* src, uint32_t image_index, VkImage swap_image,
                           VkExtent2D ext, uint64_t drawable_id) MLR_REQUIRES(g_vk_cmd_mtx) {
    if (!cb || cb->cmd == VK_NULL_HANDLE || !src || src->vk_img.image == VK_NULL_HANDLE ||
        swap_image == VK_NULL_HANDLE) {
        return;
    }
    {
        // Swapchain rebuilt since the acquire (surface restored): its old images are gone.
        const auto& imgs = g_vk->swapchain_images();
        if (image_index >= imgs.size() || imgs[image_index] != swap_image) {
            MLR_LOGW(kTag, "Present composite skipped: swapchain was recreated after drawable %llu was acquired",
                     static_cast<unsigned long long>(drawable_id));
            return;
        }
    }
    const uint32_t sw = std::max(1u, src->vk_img.width), sh = std::max(1u, src->vk_img.height);
    uint32_t dw = ext.width, dh = ext.height;
    if (static_cast<uint64_t>(sw) * ext.height <= static_cast<uint64_t>(sh) * ext.width) {
        dw = std::max(1u, static_cast<uint32_t>(static_cast<uint64_t>(sw) * ext.height / sh));
    } else {
        dh = std::max(1u, static_cast<uint32_t>(static_cast<uint64_t>(sh) * ext.width / sw));
    }
    // 854x480 is not exactly 16:9: the fit into 1920x1080 came out as 1920x1079 with a black row (log 204307). A
    // difference of up to two pixels is rounding, not letterboxing: fill the target.
    if (ext.width - dw <= 2) dw = ext.width;
    if (ext.height - dh <= 2) dh = ext.height;
    const int32_t ox = static_cast<int32_t>((ext.width - dw) / 2);
    const int32_t oy = static_cast<int32_t>((ext.height - dh) / 2);

    {
        static uint64_t s_last = 0;
        const uint64_t key = (static_cast<uint64_t>(sw) << 48) ^ (static_cast<uint64_t>(sh) << 32) ^
                             (static_cast<uint64_t>(ext.width) << 16) ^ ext.height;
        if (key != s_last) {
            s_last = key;
            MLR_LOGI(kTag, "Present composite: drawable %ux%u -> %ux%u at (%d,%d) in swapchain %ux%u", sw, sh, dw, dh,
                     ox, oy, ext.width, ext.height);
        }
    }
    present_up::g_shown_frame.store(static_cast<uint64_t>(sw) << 32 | sh, std::memory_order_relaxed);
    present_up::g_shown_screen.store(static_cast<uint64_t>(dw) << 32 | dh, std::memory_order_relaxed);
    const uint32_t rot = g_vk->swapchain_rotation();
    const bool hdr = g_vk->hdr_output_active();
    const bool pq = g_layer_pq.load(std::memory_order_acquire);
    if (rot != 0 || hdr || pq || present_up::blit_darkens(src) || present_up::upscaler_for(sw, sh, dw, dh) != 0) {
        // A pre-rotated swapchain takes the shader copy: a blit cannot turn the picture. Nor PQ-encode it (HDR10), nor
        // tone-map a PQ frame to SDR, nor keep the brightness of an sRGB frame on a UNORM swapchain. An enlargement with
        // FSR 1 / SGSR 1 chosen runs the upscaler instead of the blit (and falls back to the blit when it cannot).
        const auto& views = g_vk->swapchain_views();
        if (image_index < views.size() &&
            present_up::record(cb, src, views[image_index], ext, ox, oy, dw, dh, rot)) {
            present_up::g_shown_by.store(present_up::upscaler_for(sw, sh, dw, dh), std::memory_order_relaxed);
            return;
        }
        present_up::g_shown_by.store(0, std::memory_order_relaxed);
        if (rot != 0 || hdr) {
            // Nothing can put the picture into the turned image: leave it black (the next frame tries again).
            static std::atomic<uint32_t> s_warn{0};
            if (s_warn.fetch_add(1, std::memory_order_relaxed) < 3) {
                MLR_LOGE(kTag, "Present composite: the %s swapchain needs the shader path, which failed "
                         "(drawable %ux%u, sampled view %s): frame left black",
                         hdr ? "HDR10" : "pre-rotated", sw, sh,
                         src->array_view != VK_NULL_HANDLE ? "present" : "missing");
            }
            VkImageMemoryBarrier sb{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            sb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            sb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            sb.image = swap_image;
            sb.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            sb.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            sb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            sb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            vkCmdPipelineBarrier(cb->cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &sb);
            const VkClearColorValue black{{0.0f, 0.0f, 0.0f, 1.0f}};
            vkCmdClearColorImage(cb->cmd, swap_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1,
                                 &sb.subresourceRange);
            sb.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            sb.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            sb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            sb.dstAccessMask = 0;
            vkCmdPipelineBarrier(cb->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0,
                                 nullptr, 0, nullptr, 1, &sb);
            return;
        }
    }
    const VkImageLayout src_home = src->vk_img.current_layout;
    cmd_transition_image(cb->cmd, src->vk_img.image, VK_IMAGE_ASPECT_COLOR_BIT, src->vk_img.mip_levels,
                         src->vk_img.array_layers, src_home, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

    VkImageMemoryBarrier bar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.image = swap_image;
    bar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    bar.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;  // previous contents are discarded
    bar.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    bar.srcAccessMask = 0;
    bar.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cb->cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                         0, nullptr, 0, nullptr, 1, &bar);
    if (dw != ext.width || dh != ext.height) {
        const VkClearColorValue black{{0.0f, 0.0f, 0.0f, 1.0f}};
        vkCmdClearColorImage(cb->cmd, swap_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1,
                             &bar.subresourceRange);
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cb->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0,
                             nullptr, 0, nullptr);
    }
    const VkFormat sc_fmt = g_vk->swapchain_format();
    if (src->vk_img.format == sc_fmt && dw == sw && dh == sh) {
        VkImageCopy ic{};
        ic.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        ic.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        ic.dstOffset = {ox, oy, 0};
        ic.extent = {sw, sh, 1};
        vkCmdCopyImage(cb->cmd, src->vk_img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, swap_image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
    } else {
        VkImageBlit ib{};
        ib.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        ib.srcOffsets[1] = {static_cast<int32_t>(sw), static_cast<int32_t>(sh), 1};
        ib.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        ib.dstOffsets[0] = {ox, oy, 0};
        ib.dstOffsets[1] = {ox + static_cast<int32_t>(dw), oy + static_cast<int32_t>(dh), 1};
        vkCmdBlitImage(cb->cmd, src->vk_img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, swap_image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ib,
                       (dw == sw && dh == sh) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    }
    // Swapchain image -> present (the render-done semaphore signal waits for all of this submission).
    bar.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    bar.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    bar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bar.dstAccessMask = 0;
    VkImageMemoryBarrier back{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    back.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    back.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    back.image = src->vk_img.image;
    back.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, std::max(1u, src->vk_img.mip_levels), 0,
                             std::max(1u, src->vk_img.array_layers)};
    back.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    back.newLayout = src_home;
    back.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    back.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                         VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    VkImageMemoryBarrier both[2]{bar, back};
    // dst ALL_COMMANDS: the next frame's writes into the offscreen texture wait for this copy.
    vkCmdPipelineBarrier(cb->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0,
                         nullptr, 2, both);
    src->vk_img.current_layout = src_home;
}

void record_drawable_composite(MlrMTLCommandBuffer* cb, MlrCAMetalDrawable* d) MLR_REQUIRES(g_vk_cmd_mtx) {
    record_composite_into(cb, d->texture, d->image_index, d->swap_image, d->swap_extent, d->drawable_id);
}

// --- Frame generation (LSFG) at present ------------------------------------------------------------------------
// With frame generation on (graphics/framegen/lsfg_host.hpp) a presented composited drawable gives two or three
// swapchain images instead of one: the engine takes the game's frame N, builds the frames that lie between N-1 and
// N into storage images of ours, and each of them goes through the same composite path into a swapchain
// image of its own, all in the presenting command buffer. present_after_commit then shows the generated frames
// first and frame N itself a fraction of the frame period later (fg_pacer): interpolation costs one output interval
// of latency by construction.
//
// The drawable's swapchain image, under g_swapchain_op_mtx (defined with the surface state in metal_runtime.cpp: it
// also covers swapchain changes), in short attempts: a present waiting for the lock (which is what frees an image)
// runs between them.
//
// The Android swapchain does not wait out a finite acquire timeout: on the test phone (Android 16, Turnip) every
// attempt comes back VK_TIMEOUT / VK_NOT_READY after ~2 us, so up to 0.1.57 this loop spun ~1000 times per frame on
// one core for as long as the game waited for an image (log 120254: "AcquireNextImageKHR 1023.6/frame, avg 2 us"),
// heat that the GPU shares. An attempt that returned well before its slice sleeps out the rest (acquire_retry_pause):
// ~2 attempts per millisecond of waiting, at most half a millisecond later than the image came free.
constexpr int64_t kAcquireRetrySliceNs = 500'000;
inline void acquire_retry_pause(int64_t attempt_t0) {
    const int64_t spent = mono_now_ns() - attempt_t0;
    if (spent < kAcquireRetrySliceNs) {
        std::this_thread::sleep_for(std::chrono::nanoseconds(kAcquireRetrySliceNs - spent));
    } else {
        std::this_thread::yield();
    }
}

// The swapchain an image was acquired from, read under the same lock: another thread may replace it right after.
struct AcquiredFrom {
    uint64_t gen = 0;
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkExtent2D extent{};
    VkFormat format = VK_FORMAT_UNDEFINED;
};
void note_acquired_from(uint32_t idx, AcquiredFrom& from) MLR_REQUIRES(g_swapchain_op_mtx) {
    from = {g_swapchain_gen.load(std::memory_order_relaxed), g_vk->swapchain_images()[idx], g_vk->swapchain_views()[idx],
            g_vk->swapchain_extent(), g_vk->swapchain_format()};
}

// Swapchain images of drawables the game let go of without presenting them (Metal puts such a drawable back into the
// layer's pool). Vulkan has no call that returns an acquired image, so the next -nextDrawable takes it from here; until
// 0.3.8 each one was lost for good, and after a few of them the acquire waited for ever. `sem`: the acquire semaphore
// nothing has waited on yet, or null.
struct ReturnedImage {
    uint32_t index = 0;
    VkSemaphore sem = VK_NULL_HANDLE;
    uint64_t gen = 0;
};
std::mutex g_returned_mtx;
std::vector<ReturnedImage> g_returned_images;
bool take_returned_image(ReturnedImage& out) MLR_REQUIRES(g_swapchain_op_mtx) {
    std::lock_guard lock(g_returned_mtx);
    const uint64_t gen = g_swapchain_gen.load(std::memory_order_relaxed);
    while (!g_returned_images.empty()) {
        out = g_returned_images.back();
        g_returned_images.pop_back();
        if (out.gen == gen) return true;
        if (out.sem != VK_NULL_HANDLE) vkDestroySemaphore(g_vk->device(), out.sem, nullptr);  // its swapchain is gone
    }
    return false;
}

// Metal's nextDrawable gives up after one second and returns nil. Here a frame can take that long on the GPU while
// nothing is wrong, so the limit is longer; without one, a game holding every drawable stopped here for ever.
constexpr int64_t kAcquireGiveUpNs = 3'000'000'000;

// `sem` may come back changed (a returned image brings its own, or none).
bool acquire_drawable_image(uint32_t& idx, VkSemaphore& sem, VkResult& res, AcquiredFrom& from) {
    const int64_t give_up = mono_now_ns() + kAcquireGiveUpNs;
    for (;;) {
        const int64_t t0 = mono_now_ns();
        {
            std::lock_guard slock(g_swapchain_op_mtx);
            if (ReturnedImage r; take_returned_image(r)) {
                if (sem != VK_NULL_HANDLE) {
                    std::vector<VkSemaphore> unused{sem};
                    recycle_semaphores(g_vk->device(), unused);
                }
                idx = r.index;
                sem = r.sem;
                res = VK_SUCCESS;
                note_acquired_from(idx, from);
                return true;
            }
            if (g_vk->acquire_next_image(idx, sem, &res, 2'000'000)) {
                note_acquired_from(idx, from);
                return true;
            }
        }
        if (res != VK_TIMEOUT && res != VK_NOT_READY) return false;
        if (g_surface_lost.load(std::memory_order_acquire)) return false;
        if (t0 > give_up) return false;
        acquire_retry_pause(t0);
    }
}

// The runtime's built-in engine for the same path: AMD FSR 3.1 frame generation (metal_runtime_mtlfx_fsrfg.inl; the
// functions are defined at the end of metal_runtime_mtlfx.inl). One generated frame per game frame, from the game's
// motion vectors and depth (seen at its MetalFX upscaler's encode) plus optical flow on the final frame.
struct FsrPresentPlan {
    bool feed = false;      // the engine takes this frame: fsr_present_record() must run for it
    bool generate = false;  // and a generated frame is wanted for it
    bool target16 = false;  // in an RGBA16F target (a 10-bit or float frame), else RGBA8
};
bool fsr_present_on();  // the player chose it and frame generation is on (set_present_fg_engine, framegen::set_live)
// Before the recording lock (it may build pipelines and images): what the engine does with the frame in `src`.
void fsr_present_plan(MlrMTLTexture* src, FsrPresentPlan& plan);
// Under the recording lock: the engine's passes for the frame in `src` (in its home layout); the generated frame goes
// into `target` (a 2D storage view in GENERAL of the planned format), null when there is no swapchain image for it.
// False: nothing was recorded (the target was not written).
bool fsr_present_record(MlrMTLCommandBuffer* cb, MlrMTLTexture* src, VkImageView target) MLR_REQUIRES(g_vk_cmd_mtx);
void fsr_present_reset();  // the next frame has no previous one
// Every composited frame while FSR is chosen and on: true when LSFG makes this frame's generated frames instead (no
// motion vectors from the game for a while; lsfg_available: LSFG can run). fsr_fallback_idle: FSR not on.
bool fsr_fallback_tick(bool lsfg_available);
void fsr_fallback_idle();
// The game writes into `tex`, a drawable's texture (fg_drawable): it now holds the frame of the upscaler pass encoded
// last. Any recording thread.
void fsr_note_drawable_write(MlrMTLTexture* tex);
// A drawable's own texture was handed out (layer_next_drawable): writes through other texture objects over its image
// (fsr_note_image_write: render pass attachments and blit destinations that are not fg_drawable) tag it.
void fsr_note_drawable_backing(MlrMTLTexture* tex);
void fsr_forget_drawable_backing(MlrMTLTexture* tex);  // composite_backing_texture gave the texture up
void fsr_note_image_write(MlrMTLTexture* tex);
bool fsr_hudless_wanted();
void fsr_maybe_capture_hudless(MlrMTLCommandBuffer* cb, MlrMTLTexture* tex);
void fsr_note_pass_end(MlrMTLTexture* tex, bool was_load, bool was_clear, uint32_t draws);
void fsr_note_copy_write(MlrMTLTexture* dst);

namespace fg_present {

constexpr uint32_t kMaxGen = 2;  // x3: two generated frames per game frame
// One attempt at a swapchain image for a generated frame. The swapchain is FIFO: an image comes free when the
// display takes a queued one, i.e. once per refresh, so the whole wait is one refresh interval plus a margin
// (plan()). It is cut into short attempts because the lock that serialises acquire and present is held during each,
// and the pacer's present of the previous real frame must get in between them. (0.1.100 waited 4 ms in total, under
// the recording lock: on the phone 1334 of 3274 generated frames were left out for lack of an image.)
constexpr uint64_t kAcquireSliceNs = 2'000'000;

struct Target {
    vk::VkAllocatedImage img{};
    MlrMTLTexture* tex = nullptr;  // what the composite path samples / blits from
};
Target g_targets[kMaxGen];
uint32_t g_target_w = 0, g_target_h = 0;
VkFormat g_target_fmt = VK_FORMAT_UNDEFINED;

// Generated frames of the command buffer being committed: filled by plan() before the recording lock is taken,
// recorded by record() under it.
struct Frame {
    bool engine_fed = false;  // the engine has a chain for this frame: record() must run its passes
    bool lsfg_convert = false;  // LSFG reads the RGBA8 copy of a 10-bit frame (g_lsfg_conv), not the drawable
    FsrPresentPlan fsr;       // the built-in FSR engine's part (then engine_fed is false: LSFG is not used)
    uint32_t planned = 0;     // frames the engine wanted to generate
    uint32_t count = 0;       // swapchain images acquired for them (each one must be drawn and presented)
    uint32_t image_index[kMaxGen]{};
    VkImage swap_image[kMaxGen]{};  // the image acquired, as named at acquire time (the swapchain may change before record)
    VkSemaphore acquire_sem[kMaxGen]{};
    VkSemaphore done_sem[kMaxGen]{};
};

// Storage images the engine generates into (R8G8B8A8_UNORM: the format LSFG's capability check probed; FSR also takes
// R16G16B16A16_SFLOAT for a 10-bit or float frame). A new render size or format replaces them once the GPU is idle.
bool ensure_targets(uint32_t w, uint32_t h, VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM) {
    if (g_targets[0].img.image != VK_NULL_HANDLE && g_target_w == w && g_target_h == h && g_target_fmt == fmt) return true;
    // Images that could not be made are not tried again on every frame (presenting thread only).
    static int64_t s_retry_ns = 0;
    static uint32_t s_fail_w = 0, s_fail_h = 0;
    const int64_t mono = mono_now_ns();
    if (mono < s_retry_ns && s_fail_w == w && s_fail_h == h) return false;
    s_fail_w = w;
    s_fail_h = h;
    s_retry_ns = mono + 5'000'000'000LL;  // taken back below when they are made
    VkDevice dev = g_vk->device();
    if (g_targets[0].img.image != VK_NULL_HANDLE) {
        std::lock_guard qlock(g_vk->queue_mutex());
        vkDeviceWaitIdle(dev);
    }
    framegen::forget_targets();  // the engine's descriptor sets name the old views
    for (Target& t : g_targets) {
        if (t.tex && t.tex->array_view != VK_NULL_HANDLE) {
            vkDestroyImageView(dev, t.tex->array_view, nullptr);
            t.tex->array_view = VK_NULL_HANDLE;
        }
        if (t.img.image != VK_NULL_HANDLE) g_vk->destroy_image(t.img);
        t.img = {};
    }
    g_target_w = g_target_h = 0;
    g_target_fmt = VK_FORMAT_UNDEFINED;
    for (Target& t : g_targets) {
        if (!g_vk->create_image(w, h, 1, 1, fmt,
                                VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                VK_IMAGE_ASPECT_COLOR_BIT, t.img)) {
            MLR_LOGE(kTag, "Frame generation: %ux%u target image (VkFormat %d) creation failed; frames go out without "
                     "generation", w, h, static_cast<int>(fmt));
            return false;
        }
        if (!t.tex) t.tex = alloc_with_defaults<MlrMTLTexture>(g_cls_texture);
        t.tex->vk_img = t.img;
        t.tex->array_view = create_2d_array_view(t.img.image, fmt, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1);
        t.tex->mtl_pixel_format = fmt == VK_FORMAT_R16G16B16A16_SFLOAT ? 115 : 70;  // RGBA16Float / RGBA8Unorm
        t.tex->width = w;
        t.tex->height = h;
        if (t.tex->array_view == VK_NULL_HANDLE) return false;
    }
    s_retry_ns = 0;
    g_target_w = w;
    g_target_h = h;
    g_target_fmt = fmt;
    MLR_LOGI(kTag, "Frame generation: %u target images of %ux%u (VkFormat %d)", kMaxGen, w, h, static_cast<int>(fmt));
    return true;
}

// LSFG takes 8-bit RGBA / BGRA UNORM frames only (its shaders and its capability check). A 10-bit UNORM drawable
// (Control: BGR10A2Unorm = VkFormat 58; log 2026-12-09 11:38: "presented without generation" for the whole run) is
// blitted into an RGBA8 copy first and LSFG reads the copy; the real frame is still composited from the 10-bit
// drawable. The swapchain is 8-bit (SDR; LSFG stays out while HDR output is on), so the generated frames lose nothing
// the screen would show. A PQ frame stays out: 8 bits of PQ code values band.
vk::VkAllocatedImage g_lsfg_conv{};
uint32_t g_lsfg_conv_w = 0, g_lsfg_conv_h = 0;

bool lsfg_needs_conversion(VkFormat fmt) {
    return fmt == VK_FORMAT_A2R10G10B10_UNORM_PACK32 || fmt == VK_FORMAT_A2B10G10R10_UNORM_PACK32;
}

// The RGBA8 copy of a 10-bit frame of w x h; false (logged once per reason) when the frame cannot be converted.
bool ensure_lsfg_conversion(uint32_t w, uint32_t h, VkFormat src_fmt) {
    static VkFormat s_refused = VK_FORMAT_UNDEFINED;
    if (g_layer_pq.load(std::memory_order_acquire)) {
        if (s_refused != src_fmt) {
            s_refused = src_fmt;
            MLR_LOGW(kTag, "Frame generation (LSFG): the game's 10-bit frame (VkFormat %d) holds PQ code values: an 8-bit "
                     "copy would band, presented without generation", static_cast<int>(src_fmt));
        }
        return false;
    }
    if (!(vk_format_features(src_fmt) & VK_FORMAT_FEATURE_BLIT_SRC_BIT) ||
        !(vk_format_features(VK_FORMAT_R8G8B8A8_UNORM) & VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
        if (s_refused != src_fmt) {
            s_refused = src_fmt;
            MLR_LOGW(kTag, "Frame generation (LSFG): the driver cannot blit VkFormat %d into R8G8B8A8_UNORM: the game's "
                     "10-bit frame is presented without generation", static_cast<int>(src_fmt));
        }
        return false;
    }
    if (g_lsfg_conv.image != VK_NULL_HANDLE && g_lsfg_conv_w == w && g_lsfg_conv_h == h) return true;
    if (g_lsfg_conv.image != VK_NULL_HANDLE) {
        {
            std::lock_guard qlock(g_vk->queue_mutex());
            vkDeviceWaitIdle(g_vk->device());
        }
        g_vk->destroy_image(g_lsfg_conv);
        g_lsfg_conv = {};
    }
    g_lsfg_conv_w = g_lsfg_conv_h = 0;
    if (!g_vk->create_image(w, h, 1, 1, VK_FORMAT_R8G8B8A8_UNORM,
                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                VK_IMAGE_USAGE_SAMPLED_BIT,
                            VK_IMAGE_ASPECT_COLOR_BIT, g_lsfg_conv)) {
        g_lsfg_conv = {};
        MLR_LOGE(kTag, "Frame generation (LSFG): %ux%u RGBA8 copy of the 10-bit frame not created; presented without "
                 "generation", w, h);
        return false;
    }
    g_lsfg_conv_w = w;
    g_lsfg_conv_h = h;
    MLR_LOGI(kTag, "Frame generation (LSFG): the game's frame is 10-bit (VkFormat %d): LSFG reads an RGBA8 copy of it "
             "(%ux%u, one blit per frame)", static_cast<int>(src_fmt), w, h);
    return true;
}

// Under the recording lock: the frame in `src` (in `home`) into the RGBA8 copy, left in GENERAL (where LSFG's own copy
// expects its source).
void record_lsfg_conversion(VkCommandBuffer cmd, MlrMTLTexture* src, VkImageLayout home, uint32_t w, uint32_t h) {
    cmd_transition_image(cmd, src->vk_img.image, VK_IMAGE_ASPECT_COLOR_BIT, src->vk_img.mip_levels,
                         src->vk_img.array_layers, home, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    // The copy's old contents go: LSFG copied them out (transfer read) in the previous frame.
    VkImageMemoryBarrier cb_in{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    cb_in.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    cb_in.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    cb_in.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    cb_in.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    cb_in.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    cb_in.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    cb_in.image = g_lsfg_conv.image;
    cb_in.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    // LSFG's own barriers around its copy name the colour-attachment and compute stages: they are in both scopes so
    // the dependencies chain through them.
    constexpr VkPipelineStageFlags kLsfgStages = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    vkCmdPipelineBarrier(cmd, kLsfgStages, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &cb_in);
    VkImageBlit ib{};
    ib.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    ib.srcOffsets[1] = {static_cast<int32_t>(w), static_cast<int32_t>(h), 1};
    ib.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    ib.dstOffsets[1] = {static_cast<int32_t>(w), static_cast<int32_t>(h), 1};
    vkCmdBlitImage(cmd, src->vk_img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_lsfg_conv.image,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ib, VK_FILTER_NEAREST);
    VkImageMemoryBarrier cb_out = cb_in;
    cb_out.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    cb_out.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    cb_out.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    cb_out.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, kLsfgStages, 0, 0, nullptr, 0, nullptr, 1, &cb_out);
    g_lsfg_conv.current_layout = VK_IMAGE_LAYOUT_GENERAL;
    cmd_transition_image(cmd, src->vk_img.image, VK_IMAGE_ASPECT_COLOR_BIT, src->vk_img.mip_levels,
                         src->vk_img.array_layers, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, home);
}

// Before the recording lock (cb_commit, the presenting thread): asks the engine how many frames it will generate
// for the composited drawable this command buffer presents, and acquires a swapchain image for each. The wait for
// an image may take a display refresh, which is why it must not happen under the recording lock (it would stop
// every thread that records). The engine's own state is only ever touched from the presenting thread.
void plan(MlrMTLCommandBuffer* cb, Frame& out) {
    MlrCAMetalDrawable* d = cb->pending_present;
    // The engine of this frame: the built-in FSR 3.1 when the player chose it, else LSFG when its library is loaded.
    // FSR without the game's motion vectors for a while (its MetalFX upscaler off): LSFG stands in when it can.
    bool fsr = fsr_present_on();
    if (d && d->composite) {
        if (fsr) {
            if (fsr_fallback_tick(framegen::wanted())) fsr = false;
        } else {
            fsr_fallback_idle();
        }
    }
    if (!d || !d->composite || (!fsr && !framegen::armed())) return;
    const char* const engine = fsr ? "FSR 3.1" : framegen::engine_name();
    const auto reset_engines = [] {
        framegen::reset_history();
        fsr_present_reset();
    };
    {
        // The player switched engines: the one that comes back starts from a fresh history.
        static bool s_was_fsr = false;
        if (s_was_fsr != fsr) {
            s_was_fsr = fsr;
            reset_engines();
        }
    }
    // Back from the background: the engine's last frame is from before it (apply_surface_changes).
    if (g_fg_stale_present.exchange(false, std::memory_order_relaxed)) reset_engines();
    if (!fsr) {
        // HDR output: LSFG generates into 8-bit UNORM targets (fg_targets) and would cut the scRGB frame to
        // 0..1 and 8 bits. It stays out while the swapchain is HDR10 and starts from a fresh history afterwards.
        // (FSR takes the frame as it is: an RGBA16F target and AMD's scRGB / PQ transfer functions.)
        static bool s_hdr_held = false;
        if (g_vk->hdr_output_active()) {
            if (!s_hdr_held) {
                s_hdr_held = true;
                MLR_LOGW(kTag, "Frame generation (%s): off while HDR output is on (its targets are 8-bit "
                         "R8G8B8A8_UNORM and cannot carry the scRGB frame)",
                         framegen::engine_name());
            }
            return;
        }
        if (s_hdr_held) {
            s_hdr_held = false;
            framegen::reset_history();
            MLR_LOGI(kTag, "Frame generation (%s): resumed (HDR output is off)", framegen::engine_name());
        }
    }
    {
        // The game's own frame generation is running: its presents already alternate generated and real frames, and
        // generating more from them would make frames out of generated frames. LSFG stays out until it stops, then
        // starts from a fresh history (its last frame is from before the pause).
        static bool s_held = false;
        if (game_fg::active(mono_now_ns())) {
            if (!s_held) {
                s_held = true;
                MLR_LOGI(kTag, "Frame generation (%s): paused while the game's own frame generation runs", engine);
            }
            return;
        }
        if (s_held) {
            s_held = false;
            reset_engines();
            MLR_LOGI(kTag, "Frame generation (%s): resumed (the game's frame generation stopped)", engine);
        }
    }
    MlrMTLTexture* src = d->texture;
    if (!src || src->vk_img.image == VK_NULL_HANDLE || cb->cmd == VK_NULL_HANDLE) return;
    if (d->swap_gen != g_swapchain_gen.load(std::memory_order_relaxed)) return;  // its swapchain is gone
    const uint32_t w = src->vk_img.width, h = src->vk_img.height;
    uint32_t planned = 0;
    if (fsr) {
        fsr_present_plan(src, out.fsr);
        if (!out.fsr.feed) return;
        planned = out.fsr.generate ? 1 : 0;
        if (planned > 0 &&
            !ensure_targets(w, h, out.fsr.target16 ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM)) {
            planned = 0;
        }
    } else {
        // An sRGB drawable is fed as it is stored (encoded values): the engine works on display-referred colour.
        VkFormat fmt = srgb_to_unorm(src->vk_img.format);
        // A 10-bit frame goes to LSFG as an RGBA8 copy (record_lsfg_conversion).
        out.lsfg_convert = lsfg_needs_conversion(fmt) && framegen::multiplier() >= 2 &&
                           ensure_lsfg_conversion(w, h, fmt);
        if (out.lsfg_convert) fmt = VK_FORMAT_R8G8B8A8_UNORM;
        planned = framegen::begin_frame(g_vk, w, h, fmt, kMaxGen);
        out.engine_fed = framegen::chain_ready();
        if (!out.engine_fed) return;
        // LSFG's targets are 8-bit; FSR may have left RGBA16F ones behind.
        if (planned > 0 && !ensure_targets(w, h)) planned = 0;
    }
    out.planned = planned;

    VkDevice dev = g_vk->device();
    const int64_t budget_ns = framegen::display_period_ns() + 1'000'000;
    for (uint32_t got = 0; got < planned; ++got) {
        const VkSemaphore sem = acquire_semaphore(dev);  // reused or new (R6)
        if (sem == VK_NULL_HANDLE) break;
        uint32_t idx = 0;
        VkResult res = VK_SUCCESS;
        bool acquired = false;
        bool stale = false;  // the drawable's swapchain was replaced since it was acquired
        VkImage acquired_image = VK_NULL_HANDLE;
        const int64_t deadline = mono_now_ns() + budget_ns;
        for (;;) {
            const int64_t t0 = mono_now_ns();
            {
                // Swapchain changes hold this lock too: the generation check and the acquire see the same swapchain.
                std::lock_guard slock(g_swapchain_op_mtx);
                if (d->swap_gen != g_swapchain_gen.load(std::memory_order_relaxed)) {
                    stale = true;
                } else {
                    acquired = g_vk->acquire_next_image(idx, sem, &res, kAcquireSliceNs);
                    if (acquired) {
                        const auto& imgs = g_vk->swapchain_images();
                        acquired_image = idx < imgs.size() ? imgs[idx] : VkImage{VK_NULL_HANDLE};
                    }
                }
            }
            if (stale) break;
            if (acquired || (res != VK_TIMEOUT && res != VK_NOT_READY) || mono_now_ns() >= deadline) break;
            acquire_retry_pause(t0);  // the slice is not waited out either (see acquire_drawable_image)
        }
        if (!acquired) {
            vkDestroySemaphore(dev, sem, nullptr);
            if (stale) break;  // the frame itself is not presented either (present_image_now)
            static std::atomic<uint64_t> s_miss{0};
            const uint64_t n = s_miss.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 3 || (n & (n - 1)) == 0) {
                MLR_LOGW(kTag, "Frame generation: no swapchain image for a generated frame within %.1f ms (VkResult %d, "
                         "x%llu): the frame is left out", static_cast<double>(budget_ns) / 1e6, static_cast<int>(res),
                         static_cast<unsigned long long>(n));
            }
            break;
        }
        out.image_index[got] = idx;
        out.swap_image[got] = acquired_image;
        out.acquire_sem[got] = sem;
        out.count = got + 1;
    }
}

// Under the recording lock (cb_commit_locked): the engine's passes for drawable `d` (about to be composited by the
// caller) and, for every swapchain image plan() acquired, the generated frame composited into it.
void record(MlrMTLCommandBuffer* cb, MlrCAMetalDrawable* d, Frame& out) MLR_REQUIRES(g_vk_cmd_mtx) {
    if (!out.engine_fed && !out.fsr.feed) return;
    MlrMTLTexture* src = d->texture;
    const uint32_t got = out.count;
    // The image as acquired in plan() (no recording lock there): after a swapchain change in between, the current
    // swapchain's image at that index was never acquired, and record_composite_into leaves a stale one alone.
    auto swap_image = [&](uint32_t g) { return out.swap_image[g]; };
    const VkImageLayout home = src->vk_img.current_layout;
    if (home == VK_IMAGE_LAYOUT_UNDEFINED) {
        // Nothing was ever rendered into the drawable: nothing to interpolate. The images plan() acquired still
        // have to be drawn and presented, so they show what the frame itself will show.
        for (uint32_t g = 0; g < got; ++g) {
            record_composite_into(cb, src, out.image_index[g], swap_image(g), d->swap_extent, d->drawable_id);
        }
        framegen::reset_history();
        fsr_present_reset();
        framegen::note_frame(0, out.planned);
        return;
    }
    const uint32_t w = src->vk_img.width, h = src->vk_img.height;

    if (out.fsr.feed) {
        // FSR 3.1: at most one generated frame, written by its passes into the first target (they copy the frame's
        // colour out of `src` themselves and leave it in its home layout). Without a swapchain image for the frame the
        // passes still run their optical flow, so the next frame has its history.
        Target& t = g_targets[0];
        const bool make = got > 0 && t.img.image != VK_NULL_HANDLE;
        if (make) {
            // The target: its old contents go; the previous frame's composite (sampling or blit) read it last.
            VkImageMemoryBarrier tb{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            tb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            tb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            tb.image = t.img.image;
            tb.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            tb.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            tb.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            tb.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
            tb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            vkCmdPipelineBarrier(cb->cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &tb);
        }
        const bool made = fsr_present_record(cb, src, make ? t.img.view : VkImageView{VK_NULL_HANDLE}) && make;
        for (uint32_t g = 0; g < got; ++g) {
            if (made) {
                t.tex->vk_img.current_layout = VK_IMAGE_LAYOUT_GENERAL;
                record_composite_into(cb, t.tex, out.image_index[g], swap_image(g), d->swap_extent, d->drawable_id);
            } else {  // an acquired image must still be drawn and presented
                record_composite_into(cb, src, out.image_index[g], swap_image(g), d->swap_extent, d->drawable_id);
            }
        }
        framegen::note_frame(got, out.planned - got);
        cb->graphics_desc_bound = false;
        cb->pc_known = 0;
        cb->raster_owner = nullptr;
        return;
    }

    // The engine copies the frame out of its source in GENERAL (and leaves it there): the drawable itself, or the
    // RGBA8 copy of a 10-bit drawable (the drawable then stays in its home layout).
    const bool convert = out.lsfg_convert && g_lsfg_conv.image != VK_NULL_HANDLE && g_lsfg_conv_w == w &&
                         g_lsfg_conv_h == h;
    if (convert) {
        record_lsfg_conversion(cb->cmd, src, home, w, h);
    } else {
        cmd_transition_image(cb->cmd, src->vk_img.image, VK_IMAGE_ASPECT_COLOR_BIT, src->vk_img.mip_levels,
                             src->vk_img.array_layers, home, VK_IMAGE_LAYOUT_GENERAL);
    }
    framegen::process(cb->cmd, convert ? g_lsfg_conv.image : src->vk_img.image, w, h, got);
    for (uint32_t g = 0; g < got; ++g) {
        Target& t = g_targets[g];
        // The target: its old contents go; the previous frame's composite (sampling or blit) read it last.
        VkImageMemoryBarrier tb{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        tb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        tb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        tb.image = t.img.image;
        tb.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        tb.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        tb.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        tb.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
        // LSFG writes the target from a compute shader.
        tb.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cb->cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &tb);
        framegen::generate(cb->cmd, g, g, t.img.image, t.img.view, w, h);
        t.tex->vk_img.current_layout = VK_IMAGE_LAYOUT_GENERAL;
        // Its writes are waited for by the composite's own first barrier (GENERAL -> read, all stages, shader and
        // transfer writes).
        record_composite_into(cb, t.tex, out.image_index[g], swap_image(g), d->swap_extent, d->drawable_id);
    }
    if (!convert) {
        cmd_transition_image(cb->cmd, src->vk_img.image, VK_IMAGE_ASPECT_COLOR_BIT, src->vk_img.mip_levels,
                             src->vk_img.array_layers, VK_IMAGE_LAYOUT_GENERAL, home);
    }
    framegen::note_frame(got, out.planned - got);
    // The engine bound its own compute pipelines and descriptor sets.
    cb->graphics_desc_bound = false;
    cb->pc_known = 0;
    cb->raster_owner = nullptr;
}

}  // namespace fg_present
