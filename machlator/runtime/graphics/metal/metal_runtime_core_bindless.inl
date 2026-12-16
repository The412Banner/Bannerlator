// metal_runtime.cpp, part: Driver self-test, bindless infrastructure and the args ring.
// The u64 bitcast self-test, the shared bindless descriptor layout, texture buffers, sampler ids, the args
// ring (StageArgs tables) and the null-page buffer.
// Included by metal_runtime.cpp inside its anonymous namespace, at this point of the file: one translation unit,
// so everything above in metal_runtime.cpp and its earlier parts is visible here (docs/runtime-audit.md,
// phase 5: split without changing the compiled code).

// --- Driver self-test ----------------------------------------------------------------------------------------
// One compute dispatch (shaders/driver_selftest.comp) before the first shader is translated: does the driver's
// compiler split a u64 into its two 32-bit words correctly through OpBitcast? The address guard of every translated
// shader does exactly that. Mesa Turnip does; Qualcomm's proprietary compiler returns the low word with its upper
// 16 bits cleared when the value was loaded from a push constant or from memory, and the game lost the GPU device
// in its first frames (0.1.106-0.1.119). A wrong answer switches the translator to convert + shift
// (set_u64_split_by_bitcast_ok). The result is measured, not assumed from the driver's name, so a driver that
// fixes or shares the defect is handled without a new build.
const uint32_t kDriverSelftestSpv[] = {
#include "shaders/driver_selftest.spv.inc"
};

void run_driver_selftest() {
    const VkDevice dev = g_vk->device();
    const uint64_t kValue = 0x0000004012345678ULL, kMemValue = 0x00000040FEDCBA98ULL;
    vk::VkAllocatedBuffer buf{};
    VkShaderModule mod = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    const char* failed = nullptr;
    uint64_t r[8] = {};
    std::unique_lock pool_lock(g_ctx_pool_mtx);  // VkContext's one-time command pool (cmd is allocated from it)
    do {
        if (!g_vk->create_buffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, buf) ||
            !buf.mapped || buf.device_address == 0) {
            failed = "buffer";
            break;
        }
        auto* words = static_cast<uint64_t*>(buf.mapped);
        std::memset(words, 0, 256);
        words[16] = kMemValue;
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = sizeof(kDriverSelftestSpv);
        smci.pCode = kDriverSelftestSpv;
        if (vkCreateShaderModule(dev, &smci, nullptr, &mod) != VK_SUCCESS) {
            failed = "shader module";
            break;
        }
        VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cpci.stage.module = mod;
        cpci.stage.pName = "main";
        cpci.layout = g_shared_pipeline_layout;
        if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, nullptr, &pipe) != VK_SUCCESS) {
            failed = "pipeline";
            break;
        }
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cai.commandPool = g_vk->command_pool();
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(dev, &cai, &cmd) != VK_SUCCESS) {
            failed = "command buffer";
            break;
        }
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cmd, &bi);
        uint64_t pc[sizeof(PushConstantsData) / sizeof(uint64_t)] = {};
        pc[0] = buf.device_address;        // results
        pc[1] = buf.device_address + 128;  // words[16]
        pc[2] = kValue;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        vkCmdPushConstants(cmd, g_shared_pipeline_layout, VK_SHADER_STAGE_ALL, 0, sizeof(pc), pc);
        vkCmdDispatch(cmd, 1, 1, 1);
        vkEndCommandBuffer(cmd);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        VkResult res;
        {
            std::lock_guard qlock(g_vk->queue_mutex());
            res = vkQueueSubmit(g_vk->graphics_queue(), 1, &si, VK_NULL_HANDLE);
            if (res == VK_SUCCESS) res = vkQueueWaitIdle(g_vk->graphics_queue());
        }
        if (res != VK_SUCCESS) {
            failed = "submit";
            break;
        }
        std::memcpy(r, words, sizeof(r));
        if (r[7] != 0x600DC0DEu) failed = "the shader did not write its results";
    } while (false);
    if (cmd != VK_NULL_HANDLE) vkFreeCommandBuffers(dev, g_vk->command_pool(), 1, &cmd);
    pool_lock.unlock();
    if (pipe != VK_NULL_HANDLE) vkDestroyPipeline(dev, pipe, nullptr);
    if (mod != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod, nullptr);
    if (buf.buffer != VK_NULL_HANDLE) g_vk->destroy_buffer(buf);
    if (failed) {
        // Nothing measured: keep the form that is right on the driver the runtime was developed on.
        MLR_LOGW(kTag, "Driver self-test did not run (%s): the translator keeps its default 64-bit split", failed);
        return;
    }
    const bool bitcast_ok = r[0] == (kValue & 0xFFFFFFFFu) && r[1] == (kValue >> 32) &&
                            r[2] == (kMemValue & 0xFFFFFFFFu) && r[3] == (kMemValue >> 32);
    const bool convert_ok = r[4] == (kValue & 0xFFFFFFFFu) && r[5] == (kValue >> 32) && r[6] == kMemValue;
    set_u64_split_by_bitcast_ok(bitcast_ok && !(g_force_shader_quirks.load(std::memory_order_relaxed) & 2u));
    if (bitcast_ok) {
        MLR_LOGI(kTag, "Driver self-test: u64 -> 2 x u32 by OpBitcast is correct");
    } else {
        MLR_LOGW(kTag, "Driver self-test: OpBitcast u64 -> uvec2 is WRONG on this driver (words 0x%llx / 0x%llx of "
                 "0x%llx, 0x%llx / 0x%llx of 0x%llx from memory): the translator splits with convert + shift instead",
                 static_cast<unsigned long long>(r[0]), static_cast<unsigned long long>(r[1]),
                 static_cast<unsigned long long>(kValue), static_cast<unsigned long long>(r[2]),
                 static_cast<unsigned long long>(r[3]), static_cast<unsigned long long>(kMemValue));
        if (!convert_ok) {
            MLR_LOGE(kTag, "Driver self-test: convert + shift is wrong as well (0x%llx / 0x%llx, joined 0x%llx): "
                     "translated shaders cannot guard their addresses on this driver",
                     static_cast<unsigned long long>(r[4]), static_cast<unsigned long long>(r[5]),
                     static_cast<unsigned long long>(r[6]));
        }
    }
}

std::pair<uint32_t, uint32_t> texture_buffer_layout(uint64_t mtl_fmt);
void vk_format_block_info(VkFormat fmt, uint32_t& out_block_bytes, uint32_t& out_block_dim);

// Whether the device takes every texture-buffer format through views: reads (uniform texel buffers) and, with `storage`,
// reads and writes without a format in the shader (storage texel buffers). What is missing goes to the log: one format
// the device cannot do keeps the decode from addresses in every shader, as the shader does not know the format.
bool texel_formats_complete(bool storage) {
    std::string missing;
    for (uint64_t f = 1; f < 160; ++f) {
        if (texture_buffer_layout(f).second == 0) continue;
        const VkFormat vf = mtl_pixel_format_to_vk(f);
        VkFormatProperties3 p3{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};
        VkFormatProperties2 p2{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2};
        p2.pNext = &p3;
        if (vf != VK_FORMAT_UNDEFINED) vkGetPhysicalDeviceFormatProperties2(g_vk->physical_device(), vf, &p2);
        const bool ok = !storage ? (p2.formatProperties.bufferFeatures & VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT) != 0
                                 : (p2.formatProperties.bufferFeatures & VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT) != 0 &&
                                       (p3.bufferFeatures & VK_FORMAT_FEATURE_2_STORAGE_READ_WITHOUT_FORMAT_BIT) != 0 &&
                                       (p3.bufferFeatures & VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT) != 0;
        if (!ok) missing += std::string(missing.empty() ? "" : ", ") + mtl_pixel_format_name(f);
    }
    if (!missing.empty()) {
        MLR_LOGW(kTag, "Texture buffers: the device has no %s texel buffers of %s", storage ? "storage" : "uniform",
                 missing.c_str());
    }
    return missing.empty();
}

bool ensure_bindless_infra() {
    if (g_bindless_ready.load(std::memory_order_acquire)) return true;
    if (!g_vk || g_vk->device() == VK_NULL_HANDLE) return false;
    std::lock_guard lock(g_bindless_mtx);
    if (g_bindless_ready.load(std::memory_order_relaxed)) return true;

    VkDevice dev = g_vk->device();
    // Storage images (binding 2) share the sampled-texture slot numbering; clamp to device limits.
    {
        VkPhysicalDeviceDescriptorIndexingProperties dip{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES};
        VkPhysicalDeviceProperties2 pp2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        pp2.pNext = &dip;
        vkGetPhysicalDeviceProperties2(g_vk->physical_device(), &pp2);
        uint32_t lim = std::min(dip.maxPerStageDescriptorUpdateAfterBindStorageImages,
                                dip.maxDescriptorSetUpdateAfterBindStorageImages);
        g_max_bindless_storage = std::min(kMaxBindlessTextures, lim);
        MLR_LOGI(kTag, "Bindless storage images: %u slots (device limit %u)", g_max_bindless_storage, lim);
        // Bindings 0 (2D array), 3 (3D) and 4 (cube array) are all sampled images.
        uint32_t slim = std::min(dip.maxPerStageDescriptorUpdateAfterBindSampledImages,
                                 dip.maxDescriptorSetUpdateAfterBindSampledImages);
        // Binding 6 (depth-compare views) must cover the full slot range: shaders mask slots with
        // kBindlessTextureSlots - 1 and nothing narrower.
        g_max_bindless_depth = slim >= 2 * kMaxBindlessTextures ? kMaxBindlessTextures : 0;
        const uint32_t used = kMaxBindlessTextures + g_max_bindless_depth;
        g_max_bindless_extra = slim > used ? std::min(kMaxBindlessTextures, (slim - used) / 2) : 0;
        MLR_LOGI(kTag, "Bindless 3D/cube textures: %u slots each, depth-compare: %u (sampled-image limit %u)",
                 g_max_bindless_extra, g_max_bindless_depth, slim);
        if (g_max_bindless_depth == 0) {
            MLR_LOGE(kTag, "Sampled-image limit %u < %u: no depth-compare table, sample_compare shaders are invalid",
                     slim, 2 * kMaxBindlessTextures);
        }
    }
    // Binding 8: uniform texel buffers (native texture-buffer reads), same slot numbering. Counted against the sampled-
    // image limits like bindings 0, 3, 4 and 6, so only where the full slot range still fits.
    {
        VkPhysicalDeviceDescriptorIndexingProperties dip{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES};
        VkPhysicalDeviceProperties2 pp2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        pp2.pNext = &dip;
        vkGetPhysicalDeviceProperties2(g_vk->physical_device(), &pp2);
        const uint64_t slim = std::min(dip.maxPerStageDescriptorUpdateAfterBindSampledImages,
                                       dip.maxDescriptorSetUpdateAfterBindSampledImages);
        const uint64_t used = uint64_t{kMaxBindlessTextures} + g_max_bindless_depth + 2ull * g_max_bindless_extra;
        g_texel_views_on = g_vk->texel_buffer_views() && slim >= used + kMaxBindlessTextures &&
                           !(g_force_shader_quirks.load(std::memory_order_relaxed) & 64u);
        if (g_texel_views_on) g_tbuf_views.assign(kMaxBindlessTextures, VK_NULL_HANDLE);
        set_texel_buffer_views(g_texel_views_on);
        // Every format through views, writes through storage views of the same slots (texel_views_complete /
        // texel_buffer_writes, metal_shaders.hpp). Storage texel buffers count against the storage-image limits.
        const uint32_t quirks = g_force_shader_quirks.load(std::memory_order_relaxed);
        const uint64_t stlim = std::min(dip.maxPerStageDescriptorUpdateAfterBindStorageImages,
                                        dip.maxDescriptorSetUpdateAfterBindStorageImages);
        const uint64_t stused = uint64_t{g_max_bindless_storage} + std::min(g_max_bindless_storage, g_max_bindless_extra);
        const bool complete = g_texel_views_on && !(quirks & 512u) && texel_formats_complete(false);
        g_texel_writes_on = complete && !(quirks & 1024u) && g_vk->storage_texel_buffers() &&
                            stlim >= stused + kMaxBindlessTextures && texel_formats_complete(true);
        set_texel_buffer_level(complete, g_texel_writes_on);
        MLR_LOGI(kTag, "Texture buffers: reads %s, writes %s", complete ? "through views alone" : "with the decode from addresses",
                 g_texel_writes_on ? "through storage views" : "through addresses");
        MLR_LOGI(kTag, "Texture buffers: native texel-buffer views %s (binding %u, %u slots; sampled-image limit %llu, "
                 "used %llu)", g_texel_views_on ? "ON" : "off (device-address reads)", kTexelBufferBinding,
                 g_texel_views_on ? kMaxBindlessTextures : 0u, static_cast<unsigned long long>(slim),
                 static_cast<unsigned long long>(used));
        // Binding kRbufBinding (marker machlator_rbuf_views): RGBA32_UINT views of whole MTLBuffers, read-only buffer
        // loads of render shaders through the texture cache. Counted like binding 8.
        if (g_debug_opts.rbuf_views) {
            VkFormatProperties fp{};
            vkGetPhysicalDeviceFormatProperties(g_vk->physical_device(), VK_FORMAT_R32G32B32A32_UINT, &fp);
            const bool fmt_ok = (fp.bufferFeatures & VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT) != 0;
            const bool fits = slim >= used + uint64_t{kMaxBindlessTextures} + kMaxRbufViews;
            g_rbuf_on = g_texel_views_on && fmt_ok && fits;
            if (g_rbuf_on) g_rbuf_views.assign(kMaxRbufViews, VK_NULL_HANDLE);
            MLR_LOGW(kTag, "EXPERIMENT (machlator_rbuf_views): read-only buffers through texel views %s (binding %u, %u "
                     "slots%s%s%s)", g_rbuf_on ? "ON" : "OFF", kRbufBinding, kMaxRbufViews,
                     g_texel_views_on ? "" : "; no texel-buffer views", fmt_ok ? "" : "; RGBA32_UINT not a uniform texel buffer",
                     fits ? "" : "; sampled-image limit too small");
        }
        set_rbuf_views(g_rbuf_on);
        // Binding kR64Binding (64-bit texture atomics): R64_UINT storage views over the whole texture slot range (the
        // shaders mask slots with kBindlessTextureSlots - 1), counted against the storage-image limits.
        const uint64_t st_now = stused + (g_texel_writes_on ? uint64_t{kMaxBindlessTextures} : 0u);
        g_r64_on = g_vk->image_atomic_int64() && !(quirks & 2048u) && stlim >= st_now + kMaxBindlessTextures;
        set_image_atomic64(g_r64_on);
        MLR_LOGI(kTag, "64-bit texture atomics (ulong textures, UE5 Nanite): %s (binding %u, %u slots; storage-image "
                 "limit %llu, used %llu)", g_r64_on ? "ON" : g_vk->image_atomic_int64() ? "off (limit / quirk 2048)"
                                                                                      : "off (the device has none)",
                 kR64Binding, g_r64_on ? kMaxBindlessTextures : 0u, static_cast<unsigned long long>(stlim),
                 static_cast<unsigned long long>(st_now));
    }
    uint32_t binding_count = g_rbuf_on ? 10 : g_texel_views_on ? 9 : 8;
    VkDescriptorSetLayoutBinding bindings[12]{};
    bindings[0].binding = 0;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    bindings[0].descriptorCount = kMaxBindlessTextures;
    bindings[0].stageFlags = VK_SHADER_STAGE_ALL;
    bindings[1].binding = 1;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    bindings[1].descriptorCount = kMaxBindlessSamplers;
    bindings[1].stageFlags = VK_SHADER_STAGE_ALL;
    bindings[2].binding = 2;
    bindings[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    bindings[2].descriptorCount = g_max_bindless_storage;
    bindings[2].stageFlags = VK_SHADER_STAGE_ALL;
    for (uint32_t b = 3; b <= 4; ++b) {
        bindings[b].binding = b;
        bindings[b].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        bindings[b].descriptorCount = g_max_bindless_extra;
        bindings[b].stageFlags = VK_SHADER_STAGE_ALL;
    }
    // Binding 5: 3D storage images (compute-written LUTs / volumes), same slot numbering.
    bindings[5].binding = 5;
    bindings[5].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    bindings[5].descriptorCount = std::min(g_max_bindless_storage, g_max_bindless_extra);
    bindings[5].stageFlags = VK_SHADER_STAGE_ALL;
    // Binding 6: depth-compare 2D-array views; binding 7: compareEnable samplers (same slot numbering).
    bindings[6].binding = 6;
    bindings[6].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    bindings[6].descriptorCount = g_max_bindless_depth;
    bindings[6].stageFlags = VK_SHADER_STAGE_ALL;
    bindings[7].binding = 7;
    bindings[7].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    bindings[7].descriptorCount = kMaxBindlessSamplers;
    bindings[7].stageFlags = VK_SHADER_STAGE_ALL;
    bindings[8].binding = kTexelBufferBinding;
    bindings[8].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
    bindings[8].descriptorCount = kMaxBindlessTextures;
    bindings[8].stageFlags = VK_SHADER_STAGE_ALL;
    bindings[9].binding = kRbufBinding;
    bindings[9].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
    bindings[9].descriptorCount = kMaxRbufViews;
    bindings[9].stageFlags = VK_SHADER_STAGE_ALL;
    if (g_texel_writes_on) {  // after the last binding in use: the array has no gaps, the numbers may
        VkDescriptorSetLayoutBinding& b = bindings[binding_count++];
        b.binding = kStorageTexelBufferBinding;
        b.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
        b.descriptorCount = kMaxBindlessTextures;
        b.stageFlags = VK_SHADER_STAGE_ALL;
    }
    if (g_r64_on) {
        VkDescriptorSetLayoutBinding& b = bindings[binding_count++];
        b.binding = kR64Binding;
        b.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        b.descriptorCount = kMaxBindlessTextures;
        b.stageFlags = VK_SHADER_STAGE_ALL;
    }

    const VkDescriptorBindingFlags kBindlessFlags =
        VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT |
        (g_vk->update_unused_while_pending() ? VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT : 0u);
    VkDescriptorBindingFlags bflags[12];
    std::fill(std::begin(bflags), std::end(bflags), kBindlessFlags);
    VkDescriptorSetLayoutBindingFlagsCreateInfo bfci{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
    bfci.bindingCount = binding_count;
    bfci.pBindingFlags = bflags;

    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslci.pNext = &bfci;
    dslci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
    dslci.bindingCount = binding_count;
    dslci.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(dev, &dslci, nullptr, &g_bindless_set_layout) != VK_SUCCESS) {
        MLR_LOGE(kTag, "vkCreateDescriptorSetLayout (bindless) failed");
        return false;
    }

    VkDescriptorPoolSize pool_sizes[5]{};
    pool_sizes[0] = {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                     kMaxBindlessTextures + 2 * g_max_bindless_extra + g_max_bindless_depth};
    pool_sizes[1] = {VK_DESCRIPTOR_TYPE_SAMPLER, 2 * kMaxBindlessSamplers};
    pool_sizes[2] = {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                     std::max(1u, g_max_bindless_storage + std::min(g_max_bindless_storage, g_max_bindless_extra) +
                                      (g_r64_on ? kMaxBindlessTextures : 0u))};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
    dpci.maxSets = 1;
    pool_sizes[3] = {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, kMaxBindlessTextures + (g_rbuf_on ? kMaxRbufViews : 0u)};
    pool_sizes[4] = {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, kMaxBindlessTextures};
    dpci.poolSizeCount = g_texel_writes_on ? 5 : g_texel_views_on ? 4 : 3;
    dpci.pPoolSizes = pool_sizes;
    if (vkCreateDescriptorPool(dev, &dpci, nullptr, &g_bindless_pool) != VK_SUCCESS) {
        MLR_LOGE(kTag, "vkCreateDescriptorPool (bindless) failed");
        return false;
    }

    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = g_bindless_pool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &g_bindless_set_layout;
    if (vkAllocateDescriptorSets(dev, &dsai, &g_bindless_set) != VK_SUCCESS) {
        MLR_LOGE(kTag, "vkAllocateDescriptorSets (bindless) failed");
        return false;
    }

    VkPushConstantRange pcr{};
    pcr.stageFlags = VK_SHADER_STAGE_ALL;
    pcr.offset = 0;
    pcr.size = sizeof(PushConstantsData);
    {
        VkPhysicalDeviceProperties pdp{};
        vkGetPhysicalDeviceProperties(g_vk->physical_device(), &pdp);
        if (pdp.limits.maxPushConstantsSize < pcr.size) {
            // Translated shaders read buffer(0..7) addresses from push constants past this limit: nothing works.
            MLR_LOGE(kTag, "maxPushConstantsSize %u < %u bytes of PushConstantsData: shaders will read garbage "
                     "buffer addresses (lower kPcInlineBufs)", pdp.limits.maxPushConstantsSize, pcr.size);
        } else {
            MLR_LOGI(kTag, "Push constants: %u of %u bytes (%u inline buffer addresses per stage)", pcr.size,
                     pdp.limits.maxPushConstantsSize, kPcInlineBufs);
        }
    }
    {
        // What the device's subgroups can do decides how Metal's SIMD-group operations are translated. Turnip has
        // every operation the translator uses; Qualcomm's driver has no clustered ones (and its compiler crashes on
        // them), so those are emulated there. Must be known before the first shader is translated.
        VkPhysicalDeviceSubgroupProperties sgp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        p2.pNext = &sgp;
        vkGetPhysicalDeviceProperties2(g_vk->physical_device(), &p2);
        const bool clustered = (sgp.supportedOperations & VK_SUBGROUP_FEATURE_CLUSTERED_BIT) != 0;
        const uint32_t forced = g_force_shader_quirks.load(std::memory_order_relaxed);
        set_subgroup_clustered_supported(clustered && !(forced & 1u));
        set_subgroup_inactive_source_unsafe(!g_vk->is_mesa_turnip() || (forced & 8u) != 0);
        if (forced != 0) {
            MLR_LOGW(kTag, "SHADER QUIRKS forced (machlator_shader_quirks, mask %u): %s%s%s%s%s%s -- shaders are "
                     "translated as for a driver that needs this (own cache variant, the first start translates them "
                     "again); diagnostic, remove the file afterwards", forced,
                     (forced & 1u) ? "no clustered subgroup ops; " : "",
                     (forced & 2u) ? "u64 split by OpUConvert; " : "",
                     (forced & 8u) ? "broadcasts never read a lane that is not running; " : "",
                     (forced & 512u) ? "texture-buffer reads with the decode from addresses; " : "",
                     (forced & 1024u) ? "texture-buffer writes through addresses; " : "",
                     (forced & 2048u) ? "no 64-bit texture atomics" : "");
        }
        constexpr VkSubgroupFeatureFlags kUsed =
            VK_SUBGROUP_FEATURE_BASIC_BIT | VK_SUBGROUP_FEATURE_ARITHMETIC_BIT | VK_SUBGROUP_FEATURE_BALLOT_BIT |
            VK_SUBGROUP_FEATURE_SHUFFLE_BIT | VK_SUBGROUP_FEATURE_SHUFFLE_RELATIVE_BIT;
        constexpr VkShaderStageFlags kStages = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
        MLR_LOGI(kTag, "Subgroups: size %u, stages 0x%x, operations 0x%x; clustered reductions %s",
                 sgp.subgroupSize, sgp.supportedStages, sgp.supportedOperations,
                 clustered ? "native" : "emulated with two whole-wave reductions (the device has none)");
        // The size translated shaders run at: the device's subgroupSize, or 64 where the pipelines pin it (Adreno
        // 6xx / 7xx report 128; vk_context.cpp "Wave size" line).
        const uint32_t wave = g_vk->translated_subgroup_size();
        set_translated_wave_size(wave);  // per-shader "Subgroups@<size>" lines below 64 lanes (diagnostics only)
        if ((sgp.supportedOperations & kUsed) != kUsed || (sgp.supportedStages & kStages) != kStages ||
            wave != vk::VkContext::kTranslatorWave) {
            // The translation models a 64-lane wave as two 32-lane SIMD-groups and uses these operations in
            // fragment and compute shaders; nothing replaces them yet.
            MLR_LOGE(kTag, "Subgroups: the translator needs size 64 (shaders run %u), operations 0x%x and stages "
                     "0x%x; shaders with SIMD-group operations may be miscompiled or rejected on this driver", wave,
                     kUsed, kStages);
        }
    }

    // EXP kExpQcomUboCbuffers (metal_shaders.hpp kUboSet): set 2 = push-descriptor UBOs of [[buffer(0..7)]] (vertex /
    // compute: bindings 0-7, fragment: 8-15); set 1 stays empty (ray tracing layouts use it for structures, and their
    // kernels get no UBOs). Must be known before the first shader is translated (its own cache variant).
    set_ubo_cbuffers(g_vk->ubo_cbuffers());
    set_clip_distance_emulated(g_vk->clip_distance_emulated());  // Mali: no shaderClipDistance
    set_aligned_word_loads(device::gpu_vendor_id() == 0x13B5);  // Mali: vector loads need the alignment stated
    VkDescriptorSetLayout set_layouts[3] = {g_bindless_set_layout, VK_NULL_HANDLE, VK_NULL_HANDLE};
    uint32_t n_set_layouts = 1;
    if (g_vk->ubo_cbuffers()) {
        VkDescriptorSetLayoutCreateInfo empty{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        VkDescriptorSetLayoutBinding ub[2 * kPcInlineBufs]{};
        for (uint32_t i = 0; i < 2 * kPcInlineBufs; ++i) {
            ub[i].binding = i;
            ub[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            ub[i].descriptorCount = 1;
            ub[i].stageFlags = i < kPcInlineBufs ? (VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_COMPUTE_BIT)
                                                 : VK_SHADER_STAGE_FRAGMENT_BIT;
        }
        VkDescriptorSetLayoutCreateInfo pdl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        pdl.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
        pdl.bindingCount = 2 * kPcInlineBufs;
        pdl.pBindings = ub;
        if (vkCreateDescriptorSetLayout(dev, &empty, nullptr, &set_layouts[1]) == VK_SUCCESS &&
            vkCreateDescriptorSetLayout(dev, &pdl, nullptr, &set_layouts[2]) == VK_SUCCESS) {
            n_set_layouts = 3;
            MLR_LOGI(kTag, "Constant buffers as UBOs (EXP): pipeline layout set %u = %u push-descriptor uniform "
                     "buffers; constant [[buffer(0..7)]] loads at constant offsets read them", kUboSet,
                     2 * kPcInlineBufs);
        } else {
            MLR_LOGE(kTag, "Constant buffers as UBOs: descriptor set layouts failed; experiment off");
            set_ubo_cbuffers(false);
        }
    }
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = n_set_layouts;
    plci.pSetLayouts = set_layouts;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    if (vkCreatePipelineLayout(dev, &plci, nullptr, &g_shared_pipeline_layout) != VK_SUCCESS) {
        MLR_LOGE(kTag, "vkCreatePipelineLayout (shared bindless) failed");
        return false;
    }
    {
        // Framebuffer fetch layout: the shared layout's set layouts (sets 1 / 2 empty where it has none) and push
        // constants, so sets 0..2 bound with the shared layout stay bound for fetch pipelines, plus set kFetchSet: one
        // input attachment per color attachment index.
        static_assert(kFetchSet == 3, "the fetch layout appends set 3 to the shared sets 0..2");
        VkDescriptorSetLayout fl[4] = {set_layouts[0], set_layouts[1], set_layouts[2], VK_NULL_HANDLE};
        VkDescriptorSetLayoutCreateInfo empty{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        bool ok = true;
        for (uint32_t s = 1; s < 3 && ok; ++s) {
            if (fl[s] == VK_NULL_HANDLE) ok = vkCreateDescriptorSetLayout(dev, &empty, nullptr, &fl[s]) == VK_SUCCESS;
        }
        VkDescriptorSetLayoutBinding ib[kMaxColorAttachments]{};
        for (uint32_t i = 0; i < kMaxColorAttachments; ++i) {
            ib[i].binding = i;
            ib[i].descriptorType = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
            ib[i].descriptorCount = 1;
            ib[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        }
        VkDescriptorSetLayoutCreateInfo fsl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        fsl.bindingCount = kMaxColorAttachments;
        fsl.pBindings = ib;
        ok = ok && vkCreateDescriptorSetLayout(dev, &fsl, nullptr, &g_fetch_set_layout) == VK_SUCCESS;
        fl[3] = g_fetch_set_layout;
        VkPipelineLayoutCreateInfo fpl = plci;
        fpl.setLayoutCount = 4;
        fpl.pSetLayouts = fl;
        ok = ok && vkCreatePipelineLayout(dev, &fpl, nullptr, &g_fetch_pipeline_layout) == VK_SUCCESS;
        if (!ok) {
            g_fetch_pipeline_layout = VK_NULL_HANDLE;
            MLR_LOGE(kTag, "Framebuffer fetch: pipeline layout failed; fragment functions reading color attachments "
                     "will not get pipelines");
        }
        g_fetch_raster_order = g_vk->raster_order_color_enabled();
    }

    if (!g_vk->create_buffer(
            kArgsRingBytes,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            g_args_ring)) {
        MLR_LOGE(kTag, "create_buffer (args ring) failed");
        return false;
    }
    // With its host mapping: setBytes data is written once at the call, so diagnostics may read it on the CPU.
    register_buffer_range(g_args_ring.device_address, g_args_ring.size, "args-ring", g_args_ring.mapped);
    // The shader pointer guard (air_lower_memory.cpp guard_addr) adds the redirect offset (< 512 KiB) to the LOW 32
    // bits of null_bda only, so null_bda must be kNullBufAlign-aligned: the buffer is over-allocated by one alignment
    // unit and null_bda points at the first aligned address inside it.
    constexpr VkDeviceSize kNullBufAlign = 1024 * 1024;
    if (g_vk->create_buffer(kNullBufBytes + kNullBufAlign, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                                VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                                VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT |
                                                VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, g_null_buf) &&
        g_null_buf.mapped && g_null_buf.device_address) {
        std::memset(g_null_buf.mapped, 0, kNullBufBytes + kNullBufAlign);
        g_null_bda = (g_null_buf.device_address + kNullBufAlign - 1) & ~(kNullBufAlign - 1);
        register_buffer_range(g_null_buf.device_address, kNullBufBytes + kNullBufAlign, "null-guard");
        MLR_LOGI(kTag, "Null-pointer guard buffer at 0x%llx (%llu KiB)", static_cast<unsigned long long>(g_null_bda),
                 static_cast<unsigned long long>(kNullBufBytes / 1024));
    } else {
        MLR_LOGW(kTag, "Null-pointer guard buffer unavailable: nil Metal buffer pointers will fault the GPU");
    }
    if (g_vk->create_buffer(sizeof(TexBufEntry) * kMaxBindlessTextures, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, g_tbuf_table) &&
        g_tbuf_table.mapped && g_tbuf_table.device_address) {
        std::memset(g_tbuf_table.mapped, 0, sizeof(TexBufEntry) * kMaxBindlessTextures);
        g_tbuf_table_bda = g_tbuf_table.device_address;
        register_buffer_range(g_tbuf_table_bda, sizeof(TexBufEntry) * kMaxBindlessTextures, "texture-buffer-table");
    } else {
        // Translated shaders read the table without a guard (0.2.17): never hand them 0. The null buffer's zero region
        // gives empty entries (elems 0: every element reads zero) for the slots it covers.
        g_tbuf_table_bda = g_null_bda;
        MLR_LOGW(kTag, "Texture-buffer table unavailable: texture_buffer shader access reads zero (table -> null buffer)");
    }
    if (!g_vk->create_buffer(kBcSlots * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                             g_breadcrumb_buf) || !g_breadcrumb_buf.mapped) {
        MLR_LOGW(kTag, "GPU breadcrumb buffer unavailable; DEVICE_LOST reports will lack the faulting dispatch");
        g_breadcrumb_buf = {};
    } else {
        std::memset(g_breadcrumb_buf.mapped, 0, kBcSlots * 4);
        // Adreno 830 used to get a forensic run every time (8 Elite shadow-pass DEVICE_LOST hunt). The hang was the
        // Turnip indexed-draw bug (Mesa issue 17166), now split around ("Indexed draw split"); CyPort 0.1.298 on an
        // RMX5010 ran 22 min with it and no DEVICE_LOST. Forensic breadcrumbs (per-draw markers, slower) are again the
        // launcher's Debug switch only.
        if (!g_bc_forensic && device::gpu_model_code() == 0x830) {
            MLR_LOGI(kTag, "GPU breadcrumbs: Adreno 830 runs without forensic breadcrumbs (on Turnip the indexed draw "
                     "split fixes its hang); the launcher's Debug switch turns them on");
        }
        if (g_perf_diag || g_bc_forensic) {
            init_gpu_timestamps(dev);
        } else {
            MLR_LOGI(kTag, "GPU timestamps off (launcher: performance diagnostics disabled): no GPU profile in the log");
        }
        // Per-draw breadcrumbs (metal_runtime_diag_gpu.inl): forensic runs on drivers with VK_AMD_buffer_marker.
        if (g_bc_forensic) {
            if (!g_vk->write_buffer_marker() && device::gpu_vendor_id() == 0x13B5 && g_debug_opts.mali_draw_records) {
                // ARM Mali (metal_runtime_diag_gpu.inl, g_draw_bc_record_only): CPU records only.
                g_draw_bc_info = new std::vector<DrawBcInfo>(kDrawBcSlots);
                g_draw_bc_on = true;
                g_draw_bc_record_only = true;
                MLR_LOGI(kTag, "Per-draw records: on, CPU only (ARM Mali has no VK_AMD_buffer_marker, %u slots): a "
                               "DEVICE_LOST report lists the suspect pass's pipelines and the draws whose buffers held a "
                               "bad pointer (marker machlator_no_mali_draw_records turns this off)", kDrawBcSlots);
            } else if (!g_vk->write_buffer_marker()) {
                MLR_LOGI(kTag, "Per-draw GPU breadcrumbs: unavailable (the driver has no VK_AMD_buffer_marker): a "
                               "DEVICE_LOST report names the render pass, not the draw");
            } else if (!g_vk->create_buffer(kDrawBcSlots * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                            g_draw_bc_buf) || !g_draw_bc_buf.mapped) {
                MLR_LOGW(kTag, "Per-draw GPU breadcrumbs: buffer unavailable");
                g_draw_bc_buf = {};
            } else {
                std::memset(g_draw_bc_buf.mapped, 0, kDrawBcSlots * 4);
                g_draw_bc_info = new std::vector<DrawBcInfo>(kDrawBcSlots);
                g_draw_bc_on = true;
                MLR_LOGI(kTag, "Per-draw GPU breadcrumbs: on (VK_AMD_buffer_marker after every draw, %u slots): a "
                               "DEVICE_LOST report names the first unfinished draw of the suspect render pass and its "
                               "buffers", kDrawBcSlots);
                // Adreno 830 (Odin3 / 8 Elite shadow-pass DEVICE_LOST, docs/workarounds.md): Private buffers get a host
                // mapping for this forensic run, so the report can read the faulting draw's indices (largest index) even if
                // mapping on demand after the loss fails. Only this run; normal runs keep Private buffers unmapped.
                if (device::gpu_model_code() == 0x830 && !g_legacy_private_mapped.load(std::memory_order_relaxed)) {
                    g_legacy_private_mapped.store(true, std::memory_order_relaxed);
                    MLR_LOGI(kTag, "Per-draw GPU breadcrumbs on Adreno 830: Private MTLBuffers are host-mapped in this run "
                                   "(index buffers readable in the DEVICE_LOST report)");
                }
            }
        }
    }

    // Fallback resources: EVERY slot of every bindless binding starts out holding a valid descriptor
    // (zeroed 1x1 images, default sampler). Shaders mask their slot index into the table, so nil or
    // unregistered handles read black instead of touching an unwritten descriptor (GPU fault).
    auto make_fallback = [&](uint32_t depth, uint32_t layers, VkImageCreateFlags flags, VkImageUsageFlags usage,
                             vk::VkAllocatedImage& img) -> bool {
        if (!g_vk->create_image(1, 1, 1, layers, VK_FORMAT_R8G8B8A8_UNORM, usage | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                VK_IMAGE_ASPECT_COLOR_BIT, img, depth, flags)) {
            return false;
        }
        LegacyExclusive legacy(kExFallbackImage);
        std::lock_guard pool_lock(g_ctx_pool_mtx);  // VkContext's one-time command pool
        VkCommandBuffer cmd = g_vk->begin_one_time_commands();
        cmd_transition_image(cmd, img.image, VK_IMAGE_ASPECT_COLOR_BIT, 1, img.array_layers,
                             VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        VkClearColorValue zero{};
        VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, img.array_layers};
        vkCmdClearColorImage(cmd, img.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rng);
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                             1, &mb, 0, nullptr, 0, nullptr);
        g_vk->end_one_time_commands(cmd);
        img.current_layout = VK_IMAGE_LAYOUT_GENERAL;
        return true;
    };
    const VkImageUsageFlags kFbUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
    VkImageView fb_cube_view = VK_NULL_HANDLE;
    if (make_fallback(1, 1, 0, kFbUsage, g_fallback_img)) {
        g_fallback_view = create_2d_array_view(
            g_fallback_img.image, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1);
    }
    if (make_fallback(2, 1, 0, kFbUsage, g_fallback_img3d)) {
        g_fallback_view3d = g_fallback_img3d.view;  // VK_IMAGE_VIEW_TYPE_3D
    }
    if (make_fallback(1, 6, VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT, VK_IMAGE_USAGE_SAMPLED_BIT, g_fallback_imgcube)) {
        fb_cube_view = create_2d_array_view(g_fallback_imgcube.image, VK_FORMAT_R8G8B8A8_UNORM,
                                            VK_IMAGE_ASPECT_COLOR_BIT, 1, 6, 0, 0, VK_IMAGE_VIEW_TYPE_CUBE_ARRAY);
        g_fallback_view_cube = fb_cube_view;
    }
    if (g_r64_on) {
        // Binding kR64Binding: a 1x1 R64_UINT storage image (zeroed where the format takes transfer writes).
        VkFormatProperties r64p{};
        vkGetPhysicalDeviceFormatProperties(g_vk->physical_device(), VK_FORMAT_R64_UINT, &r64p);
        const bool clear_r64 = (r64p.optimalTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_DST_BIT) != 0;
        if (g_vk->create_image(1, 1, 1, 1, VK_FORMAT_R64_UINT,
                               VK_IMAGE_USAGE_STORAGE_BIT | (clear_r64 ? VK_IMAGE_USAGE_TRANSFER_DST_BIT : 0u),
                               VK_IMAGE_ASPECT_COLOR_BIT, g_fallback_img_r64)) {
            {
                LegacyExclusive legacy(kExFallbackImage);
                std::lock_guard pool_lock(g_ctx_pool_mtx);  // VkContext's one-time command pool
                VkCommandBuffer cmd = g_vk->begin_one_time_commands();
                cmd_transition_image(cmd, g_fallback_img_r64.image, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1,
                                     VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
                if (clear_r64) {
                    VkClearColorValue zero{};
                    VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                    vkCmdClearColorImage(cmd, g_fallback_img_r64.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rng);
                    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
                    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                                         1, &mb, 0, nullptr, 0, nullptr);
                }
                g_vk->end_one_time_commands(cmd);
            }
            g_fallback_img_r64.current_layout = VK_IMAGE_LAYOUT_GENERAL;
            g_fallback_view_r64 = create_2d_array_view(g_fallback_img_r64.image, VK_FORMAT_R64_UINT,
                                                       VK_IMAGE_ASPECT_COLOR_BIT, 1, 1);
        }
        if (g_fallback_view_r64 == VK_NULL_HANDLE) {
            // The binding stays in the layout, unused: the shaders are translated without it (stubs, _q2048).
            MLR_LOGE(kTag, "64-bit texture atomics: the R64_UINT fallback image failed; turned off");
            g_r64_on = false;
            set_image_atomic64(false);
        }
    }

    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = 16.0f;
    vkCreateSampler(dev, &sci, nullptr, &g_fallback_sampler);
    VkSamplerCreateInfo cmp_sci = sci;
    cmp_sci.compareEnable = VK_TRUE;
    cmp_sci.compareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
    vkCreateSampler(dev, &cmp_sci, nullptr, &g_fallback_cmp_sampler);

    // Depth-compare fallback: 1x1 single-layer D32 cleared to 1.0 (far plane: unregistered shadow maps
    // compare as unoccluded under LESS_OR_EQUAL) in a format that supports Dref sampling.
    if (g_max_bindless_depth > 0) {
        const VkFormat fb_depth_fmt =
            format_supports_depth_compare(VK_FORMAT_D32_SFLOAT) ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_D16_UNORM;
        if (g_vk->create_image(1, 1, 1, 1, fb_depth_fmt, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                               VK_IMAGE_ASPECT_DEPTH_BIT, g_fallback_img_depth)) {
            {
                LegacyExclusive legacy(kExFallbackImage);
                std::lock_guard pool_lock(g_ctx_pool_mtx);  // VkContext's one-time command pool
                VkCommandBuffer cmd = g_vk->begin_one_time_commands();
                cmd_transition_image(cmd, g_fallback_img_depth.image, VK_IMAGE_ASPECT_DEPTH_BIT, 1, 1,
                                     VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
                VkClearDepthStencilValue far_depth{1.0f, 0};
                VkImageSubresourceRange rng{VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
                vkCmdClearDepthStencilImage(cmd, g_fallback_img_depth.image, VK_IMAGE_LAYOUT_GENERAL, &far_depth, 1, &rng);
                VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                                     1, &mb, 0, nullptr, 0, nullptr);
                g_vk->end_one_time_commands(cmd);
            }
            g_fallback_img_depth.current_layout = VK_IMAGE_LAYOUT_GENERAL;
            g_fallback_view_depth = create_2d_array_view(g_fallback_img_depth.image, fb_depth_fmt,
                                                         VK_IMAGE_ASPECT_DEPTH_BIT, 1, 1);
        } else {
            MLR_LOGE(kTag, "Depth-compare fallback image (VkFormat %u) creation failed", static_cast<unsigned>(fb_depth_fmt));
        }
    }

    {
        struct FillSpec {
            uint32_t binding;
            VkDescriptorType type;
            uint32_t count;
            VkImageView view;
            VkSampler sampler;
        };
        const FillSpec specs[] = {
            {0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, kMaxBindlessTextures, g_fallback_view, VK_NULL_HANDLE},
            {1, VK_DESCRIPTOR_TYPE_SAMPLER, kMaxBindlessSamplers, VK_NULL_HANDLE, g_fallback_sampler},
            {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, g_max_bindless_storage, g_fallback_view, VK_NULL_HANDLE},
            {3, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, g_max_bindless_extra, g_fallback_view3d, VK_NULL_HANDLE},
            {4, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, g_max_bindless_extra, fb_cube_view, VK_NULL_HANDLE},
            {5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, std::min(g_max_bindless_storage, g_max_bindless_extra),
             g_fallback_view3d, VK_NULL_HANDLE},
            {6, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, g_max_bindless_depth, g_fallback_view_depth, VK_NULL_HANDLE},
            {7, VK_DESCRIPTOR_TYPE_SAMPLER, kMaxBindlessSamplers, VK_NULL_HANDLE, g_fallback_cmp_sampler},
        };
        uint32_t filled = 0;
        for (const auto& sp : specs) {
            if (sp.count == 0 || (sp.view == VK_NULL_HANDLE && sp.sampler == VK_NULL_HANDLE)) {
                MLR_LOGW(kTag, "Bindless binding %u: no fallback descriptor (count=%u); unwritten slots stay undefined",
                         sp.binding, sp.count);
                continue;
            }
            VkDescriptorImageInfo info{};
            info.imageView = sp.view;
            info.sampler = sp.sampler;
            info.imageLayout = sp.view ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
            std::vector<VkDescriptorImageInfo> infos(sp.count, info);
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = g_bindless_set;
            w.dstBinding = sp.binding;
            w.dstArrayElement = 0;
            w.descriptorCount = sp.count;
            w.descriptorType = sp.type;
            w.pImageInfo = infos.data();
            vkUpdateDescriptorSets(dev, 1, &w, 0, nullptr);
            filled += sp.count;
        }
        if (g_r64_on) {
            VkDescriptorImageInfo info{VK_NULL_HANDLE, g_fallback_view_r64, VK_IMAGE_LAYOUT_GENERAL};
            std::vector<VkDescriptorImageInfo> infos(kMaxBindlessTextures, info);
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = g_bindless_set;
            w.dstBinding = kR64Binding;
            w.descriptorCount = kMaxBindlessTextures;
            w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            w.pImageInfo = infos.data();
            vkUpdateDescriptorSets(dev, 1, &w, 0, nullptr);
            filled += kMaxBindlessTextures;
        }
        if (g_texel_views_on) {
            // Binding 8: one R32_UINT element of the null buffer in every slot until a texture buffer is published.
            VkBufferViewCreateInfo bv{VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO};
            bv.buffer = g_null_buf.buffer;
            bv.format = VK_FORMAT_R32_UINT;
            bv.offset = 0;
            bv.range = 4;
            if (g_null_buf.buffer == VK_NULL_HANDLE ||
                vkCreateBufferView(dev, &bv, nullptr, &g_tbuf_fallback_view) != VK_SUCCESS) {
                g_tbuf_fallback_view = VK_NULL_HANDLE;
                MLR_LOGW(kTag, "Bindless binding %u: no fallback texel-buffer view; unwritten slots stay undefined "
                         "(shaders read them only with kTexBufViewFlag set)", kTexelBufferBinding);
            } else {
                std::vector<VkBufferView> views(kMaxBindlessTextures, g_tbuf_fallback_view);
                VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                w.dstSet = g_bindless_set;
                w.dstBinding = kTexelBufferBinding;
                w.descriptorCount = kMaxBindlessTextures;
                w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
                w.pTexelBufferView = views.data();
                vkUpdateDescriptorSets(dev, 1, &w, 0, nullptr);
                filled += kMaxBindlessTextures;
                if (g_texel_writes_on) {  // never written through: the table entry of an unused slot has no elements
                    w.dstBinding = kStorageTexelBufferBinding;
                    w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
                    vkUpdateDescriptorSets(dev, 1, &w, 0, nullptr);
                    filled += kMaxBindlessTextures;
                }
            }
        }
        if (g_rbuf_on) {
            // Binding kRbufBinding: one RGBA32_UINT element (16 zero bytes) of the null buffer in every slot. Shaders
            // never fetch slot 0 or a slot without a view word, so this only keeps the table defined.
            VkBufferViewCreateInfo bv{VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO};
            bv.buffer = g_null_buf.buffer;
            bv.format = VK_FORMAT_R32G32B32A32_UINT;
            bv.offset = 0;
            bv.range = 16;
            if (g_null_buf.buffer == VK_NULL_HANDLE ||
                vkCreateBufferView(dev, &bv, nullptr, &g_rbuf_fallback_view) != VK_SUCCESS) {
                g_rbuf_fallback_view = VK_NULL_HANDLE;
                MLR_LOGW(kTag, "Bindless binding %u: no fallback view; unwritten slots stay undefined (never read)",
                         kRbufBinding);
            } else {
                std::vector<VkBufferView> views(kMaxRbufViews, g_rbuf_fallback_view);
                VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                w.dstSet = g_bindless_set;
                w.dstBinding = kRbufBinding;
                w.descriptorCount = kMaxRbufViews;
                w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
                w.pTexelBufferView = views.data();
                vkUpdateDescriptorSets(dev, 1, &w, 0, nullptr);
                filled += kMaxRbufViews;
            }
        }
        if (g_max_bindless_extra < kMaxBindlessTextures || g_max_bindless_storage < kMaxBindlessTextures) {
            MLR_LOGW(kTag, "Bindless 3D/cube/storage tables smaller than %u slots: shader slot masking does not cover them",
                     kMaxBindlessTextures);
        }
        MLR_LOGI(kTag, "Bindless fallback descriptors written: %u", filled);
    }

    run_driver_selftest();  // before the first translation: it decides how shaders split 64-bit addresses
    init_dynamic_topology();
    g_bindless_ready.store(true, std::memory_order_release);
    MLR_LOGI(kTag, "Bindless infra ready: args_ring_bda=0x%llx",
             static_cast<unsigned long long>(g_args_ring.device_address));
    return true;
}

// Framebuffer fetch: the input attachment set (kFetchSet) of a fetch framebuffer, made on its first pass and kept
// with it (release_fetch_set when the framebuffer is destroyed). color_views[i]: the view of color attachment i, or
// null for an unused slot (its binding then names another attachment of the pass: a shader reading a slot the pass
// does not have reads something defined, as on Metal it reads undefined values).
VkDescriptorSet fetch_set_for_fb(VkFramebuffer fb, const VkImageView* color_views, uint32_t n) {
    if (fb == VK_NULL_HANDLE || g_fetch_set_layout == VK_NULL_HANDLE) return VK_NULL_HANDLE;
    std::lock_guard lock(g_fetch_pool_mtx);
    if (auto it = g_fetch_sets.find(fb); it != g_fetch_sets.end()) return it->second.first;
    VkImageView any = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < n && any == VK_NULL_HANDLE; ++i) any = color_views[i];
    if (any == VK_NULL_HANDLE) return VK_NULL_HANDLE;
    VkDevice dev = g_vk->device();
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkDescriptorPool from = VK_NULL_HANDLE;
    for (int attempt = 0; attempt < 2 && set == VK_NULL_HANDLE; ++attempt) {
        if (attempt == 1 || g_fetch_pools.empty()) {
            constexpr uint32_t kSets = 512;
            VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, kSets * kMaxColorAttachments};
            VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            pci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
            pci.maxSets = kSets;
            pci.poolSizeCount = 1;
            pci.pPoolSizes = &ps;
            VkDescriptorPool pool = VK_NULL_HANDLE;
            if (vkCreateDescriptorPool(dev, &pci, nullptr, &pool) != VK_SUCCESS) break;
            g_fetch_pools.push_back(pool);
            MLR_LOGI(kTag, "Framebuffer fetch: input attachment descriptor pool #%zu (%u sets)", g_fetch_pools.size(), kSets);
        }
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = g_fetch_pools.back();
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &g_fetch_set_layout;
        if (vkAllocateDescriptorSets(dev, &ai, &set) == VK_SUCCESS) {
            from = ai.descriptorPool;
        } else {
            set = VK_NULL_HANDLE;
        }
    }
    if (set == VK_NULL_HANDLE) {
        static std::atomic<uint32_t> s_warn{0};
        if (s_warn.fetch_add(1, std::memory_order_relaxed) < 4) {
            MLR_LOGE(kTag, "Framebuffer fetch: no input attachment set for a pass (pool allocation failed): fetch "
                     "draws in it are dropped");
        }
        return VK_NULL_HANDLE;
    }
    VkDescriptorImageInfo ii[kMaxColorAttachments]{};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    for (uint32_t i = 0; i < kMaxColorAttachments; ++i) {
        ii[i].imageView = (i < n && color_views[i] != VK_NULL_HANDLE) ? color_views[i] : any;
        ii[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;  // the subpass's layout of its color / input attachments
    }
    w.dstSet = set;
    w.dstBinding = 0;
    w.descriptorCount = kMaxColorAttachments;
    w.descriptorType = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
    w.pImageInfo = ii;
    vkUpdateDescriptorSets(dev, 1, &w, 0, nullptr);
    g_fetch_sets.emplace(fb, std::make_pair(set, from));
    return set;
}

// The framebuffer is being destroyed (no command buffer that used it is pending): its input attachment set goes too.
void release_fetch_set(VkFramebuffer fb) {
    std::lock_guard lock(g_fetch_pool_mtx);
    auto it = g_fetch_sets.find(fb);
    if (it == g_fetch_sets.end()) return;
    vkFreeDescriptorSets(g_vk->device(), it->second.second, 1, &it->second.first);
    g_fetch_sets.erase(it);
}

// Without rasterization-order access: what earlier draws of the pass wrote to the color attachments becomes visible
// to the input attachment reads of the next fetch draw (the subpass's by-region self-dependency allows the barrier).
// Fragments of one draw that overlap still race, as Vulkan gives no order without the extension.
void fetch_barrier_locked(VkCommandBuffer cmd) {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_INPUT_ATTACHMENT_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         VK_DEPENDENCY_BY_REGION_BIT, 1, &mb, 0, nullptr, 0, nullptr);
}

// The subpass self-dependency of a fetch pass (fetch_barrier_locked and the ordering of attachment writes before
// input attachment reads).
constexpr VkSubpassDependency kFetchSelfDep{0, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                            VK_ACCESS_INPUT_ATTACHMENT_READ_BIT, VK_DEPENDENCY_BY_REGION_BIT};

// Writes the sampled descriptor (binding 0) and, for ShaderWrite textures, the storage descriptor
// (binding 2) at the same slot. `layout` is the texture's home layout (tex_home_layout()).
void register_bindless_texture_id(uint64_t gpu_id, VkImageView array_view,
                                  VkImageLayout layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                  VkImageView storage_view = VK_NULL_HANDLE,
                                  uint32_t sampled_binding = 0) {
    if (!ensure_bindless_infra() || array_view == VK_NULL_HANDLE || gpu_id < 0x10000001ULL) return;
    uint32_t slot = static_cast<uint32_t>(gpu_id - 0x10000001ULL);
    const uint32_t table = sampled_binding == 0 ? kMaxBindlessTextures : g_max_bindless_extra;
    if (slot >= table) {
        static std::atomic<uint64_t> s_full{0};
        const uint64_t n = s_full.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8 || (n & (n - 1)) == 0) {
            MLR_LOGW(kTag, "bindless texture slot %u exceeds binding %u table (%u); texture unbound (x%llu)", slot,
                     sampled_binding, table, static_cast<unsigned long long>(n));
        }
        std::lock_guard lock(g_bindless_mtx);
        if (SlotDiag* d = slot_diag_locked(gpu_id)) d->sampled_binding = 0xFF;
        return;
    }
    std::lock_guard lock(g_bindless_mtx);
    SlotDiag* sdiag = slot_diag_locked(gpu_id);
    if (sdiag) sdiag->sampled_binding = static_cast<uint8_t>(sampled_binding + 1);
    VkDescriptorImageInfo di[2]{};
    di[0].imageView = array_view;
    di[0].imageLayout = layout;
    VkWriteDescriptorSet w[2]{{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
    w[0].dstSet = g_bindless_set;
    w[0].dstBinding = sampled_binding;
    w[0].dstArrayElement = slot;
    w[0].descriptorCount = 1;
    w[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    w[0].pImageInfo = &di[0];
    uint32_t count = 1;
    // 2D/2D-array storage -> binding 2; 3D storage -> binding 5.
    const uint32_t storage_binding = sampled_binding == 3 ? 5u : 2u;
    const uint32_t storage_table = sampled_binding == 3 ? std::min(g_max_bindless_storage, g_max_bindless_extra)
                                                        : g_max_bindless_storage;
    if (storage_view != VK_NULL_HANDLE) {
        if (slot < storage_table) {
            di[1].imageView = storage_view;
            di[1].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            w[1].dstSet = g_bindless_set;
            w[1].dstBinding = storage_binding;
            w[1].dstArrayElement = slot;
            w[1].descriptorCount = 1;
            w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            w[1].pImageInfo = &di[1];
            count = 2;
            if (sdiag) sdiag->storage_binding = static_cast<uint8_t>(storage_binding + 1);
        } else {
            MLR_LOGW(kTag, "storage image slot %u exceeds binding %u table (%u); shader writes dropped",
                     slot, storage_binding, storage_table);
            if (sdiag) sdiag->storage_binding = 0xFF;
        }
    }
    vkUpdateDescriptorSets(g_vk->device(), count, w, 0, nullptr);
}

// The R64_UINT view of an RG32Uint / RG32Sint storage texture at its slot of binding kR64Binding (64-bit texture
// atomics); reset_bindless_slot puts the fallback back.
void register_bindless_r64_view(uint64_t gpu_id, VkImageView view) {
    if (view == VK_NULL_HANDLE || !ensure_bindless_infra() || !g_r64_on || gpu_id < 0x10000001ULL) return;
    const uint32_t slot = static_cast<uint32_t>(gpu_id - 0x10000001ULL);
    if (slot >= kMaxBindlessTextures) return;
    VkDescriptorImageInfo di{VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = g_bindless_set;
    w.dstBinding = kR64Binding;
    w.dstArrayElement = slot;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    w.pImageInfo = &di;
    std::lock_guard lock(g_bindless_mtx);
    vkUpdateDescriptorSets(g_vk->device(), 1, &w, 0, nullptr);
}

// Element layout of a texture-buffer pixel format as understood by the translated shaders
// (air_lower.hpp kTexBufKind*): returns {bytes per element, kind}; kind 0 = unsupported.
std::pair<uint32_t, uint32_t> texture_buffer_layout(uint64_t mtl_fmt) {
    switch (mtl_fmt) {
        case 53: case 54: return {4, 1};   // R32Uint / R32Sint (raw 32-bit)
        case 55: return {4, 2};            // R32Float
        case 10: return {1, 3};            // R8Unorm
        case 13: return {1, 4};            // R8Uint
        case 14: return {1, kTexBufKindR8Sint};
        case 70: return {4, 5};            // RGBA8Unorm
        case 73: return {4, 6};            // RGBA8Uint
        case 74: return {4, kTexBufKindRGBA8Sint};
        case 20: return {2, 7};            // R16Unorm (seen in 0.1.13 logs: had no access path)
        case 23: return {2, 8};            // R16Uint (raw 16-bit)
        case 24: return {2, kTexBufKindR16Sint};
        case 25: return {2, 9};            // R16Float
        // UE4 vertex-factory SRVs (Lies of P 0.1.37 log: tangents RGBA8Snorm, UVs RG32Float, RGBA32Float).
        case 72: return {4, 10};           // RGBA8Snorm
        case 103: case 104: case 105: return {8, 11};    // RG32Uint / RG32Sint / RG32Float (raw 2 words)
        case 123: case 124: case 125: return {16, 12};   // RGBA32Uint / RGBA32Sint / RGBA32Float (raw 4 words)
        case 65: return {4, 13};           // RG16Float
        case 115: return {8, 14};          // RGBA16Float
        case 62: return {4, 15};           // RG16Snorm
        case 112: return {8, 16};          // RGBA16Snorm
        case 60: return {4, 17};           // RG16Unorm
        case 110: return {8, 18};          // RGBA16Unorm
        case 113: return {8, 19};          // RGBA16Uint (0.1.38 log: skin bone indices)
        case 114: return {8, 20};          // RGBA16Sint
        case 63: return {4, 21};           // RG16Uint
        case 64: return {4, 22};           // RG16Sint
        default: break;
    }
    return {0, 0};
}

// Frame probe (defined with cenc_dispatch); true = drop the draw (machlator_skip_passes).
bool probe_log_draw(MlrMTLRenderCommandEncoder* enc, const char* what);

// Bytes per element of a texture-buffer pixel format; the formats the translated decode does not know (RGB10A2, BGRA8,
// RG8, ...) have views where they are complete. 0 = not a texture buffer's format.
uint32_t texture_buffer_bpp(uint64_t mtl_fmt) {
    if (const auto [bpp, kind] = texture_buffer_layout(mtl_fmt); kind != 0) return bpp;
    const VkFormat vf = mtl_pixel_format_to_vk(mtl_fmt);
    if (!texel_views_complete() || vf == VK_FORMAT_UNDEFINED) return 0;
    uint32_t bytes = 0, dim = 0;
    vk_format_block_info(vf, bytes, dim);
    return dim == 1 ? bytes : 0;
}

// Publishes texture buffer `tex` (backed by GPU memory at `addr`, `bytes` long) in the table.
void register_texture_buffer(MlrMTLTexture* tex, uint64_t addr, uint8_t* host, uint64_t bytes) {
    const uint32_t kind = texture_buffer_layout(tex->mtl_pixel_format).second;
    const bool views_only = texel_views_complete();  // no shader reads a texture buffer without its view
    const uint32_t bpp = texture_buffer_bpp(tex->mtl_pixel_format);
    tex->tbuf_addr = addr;
    tex->tbuf_host = host;
    tex->tbuf_bytes = bytes;
    tex->tbuf_bpp = bpp;
    if (kind == 0 && !(views_only && bpp != 0)) {
        MLR_LOGW(kTag, "Texture buffer format %s(%llu) has no shader access path: reads return 0, writes dropped",
                 mtl_pixel_format_name(tex->mtl_pixel_format), static_cast<unsigned long long>(tex->mtl_pixel_format));
    }
    const uint32_t slot = static_cast<uint32_t>(tex->gpu_id - 0x10000001ULL);
    if (!ensure_bindless_infra() || !g_tbuf_table.mapped || tex->gpu_id < 0x10000001ULL || slot >= kMaxBindlessTextures) {
        static std::atomic<uint64_t> s_full{0};
        const uint64_t n = s_full.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8 || (n & (n - 1)) == 0) {
            MLR_LOGW(kTag, "Texture buffer slot %u not published (table full or unavailable) (x%llu)", slot,
                     static_cast<unsigned long long>(n));
        }
        return;
    }
    uint64_t elems = bpp != 0 && (kind != 0 || views_only) ? std::min<uint64_t>(bytes / bpp, tex->width) : 0;
    if (views_only && elems > g_vk->max_texel_buffer_elems()) {
        static std::atomic<uint32_t> s_long{0};
        if (s_long.fetch_add(1, std::memory_order_relaxed) < 8) {
            MLR_LOGW(kTag, "Texture buffer id=0x%llx %s x%llu: longer than maxTexelBufferElements %u, the rest reads 0",
                     static_cast<unsigned long long>(tex->gpu_id), mtl_pixel_format_name(tex->mtl_pixel_format),
                     static_cast<unsigned long long>(elems), g_vk->max_texel_buffer_elems());
        }
        elems = g_vk->max_texel_buffer_elems();
    }
    TexBufEntry e{addr, static_cast<uint32_t>(std::min<uint64_t>(elems, 0xFFFFFFFFu)), bpp | (kind << 8)};
    // Native view (binding 8) where the device reads the format as a uniform texel buffer and the element range sits
    // at an aligned offset: shaders then fetch through the texture cache with hardware format decode.
    if (g_texel_views_on && elems != 0 && tex->tbuf_vk != VK_NULL_HANDLE) {
        const VkFormat vf = mtl_pixel_format_to_vk(tex->mtl_pixel_format);
        const VkDeviceSize align = g_vk->texel_buffer_align(bpp);
        const char* why = nullptr;
        if (vf == VK_FORMAT_UNDEFINED) {
            why = "no Vulkan format";
        } else if (tex->tbuf_vk_off % align != 0) {
            why = "offset not aligned";
        } else if (elems > g_vk->max_texel_buffer_elems()) {
            why = "more elements than maxTexelBufferElements";
        } else {
            VkFormatProperties fp{};
            vkGetPhysicalDeviceFormatProperties(g_vk->physical_device(), vf, &fp);
            if (!(fp.bufferFeatures & VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT)) why = "format not a uniform texel buffer";
            // The view serves both tables. The formats of the decode's list all pass (texel_formats_complete).
            if (g_texel_writes_on && !(fp.bufferFeatures & VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT)) {
                why = "format not a storage texel buffer";
            }
        }
        VkBufferView view = VK_NULL_HANDLE;
        if (!why) {
            VkBufferViewCreateInfo bv{VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO};
            bv.buffer = tex->tbuf_vk;
            bv.format = vf;
            bv.offset = tex->tbuf_vk_off;
            bv.range = elems * bpp;
            if (vkCreateBufferView(g_vk->device(), &bv, nullptr, &view) != VK_SUCCESS) {
                view = VK_NULL_HANDLE;
                why = "vkCreateBufferView failed";
            }
        }
        if (view != VK_NULL_HANDLE) {
            std::lock_guard lock(g_bindless_mtx);
            if (g_tbuf_views[slot] != VK_NULL_HANDLE) {
                // Not expected: a slot is reset (reset_bindless_slot) before it is handed out again.
                MLR_LOGW(kTag, "Texture buffer slot %u still had a texel-buffer view; replaced", slot);
                vkDestroyBufferView(g_vk->device(), g_tbuf_views[slot], nullptr);
            }
            g_tbuf_views[slot] = view;
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = g_bindless_set;
            w.dstBinding = kTexelBufferBinding;
            w.dstArrayElement = slot;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
            w.pTexelBufferView = &view;
            VkWriteDescriptorSet ws[2] = {w, w};
            ws[1].dstBinding = kStorageTexelBufferBinding;
            ws[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
            vkUpdateDescriptorSets(g_vk->device(), g_texel_writes_on ? 2 : 1, ws, 0, nullptr);
            e.meta |= kTexBufViewFlag;
            g_stat_tbuf_views.fetch_add(1, std::memory_order_relaxed);
        } else {
            g_stat_tbuf_no_view.fetch_add(1, std::memory_order_relaxed);
            static std::atomic<uint32_t> s_nv{0};
            if (s_nv.fetch_add(1, std::memory_order_relaxed) < 16) {
                MLR_LOGW(kTag, "Texture buffer id=0x%llx %s x%llu: no texel-buffer view (%s, offset %llu, align %llu); "
                         "shaders %s",
                         static_cast<unsigned long long>(tex->gpu_id), mtl_pixel_format_name(tex->mtl_pixel_format),
                         static_cast<unsigned long long>(elems), why ? why : "?",
                         static_cast<unsigned long long>(tex->tbuf_vk_off), static_cast<unsigned long long>(align),
                         views_only ? "read zeros from it" : "read it through its address");
            }
            if (views_only) e.elems = 0;
        }
    } else if (views_only) {
        e.elems = 0;
    }
    std::memcpy(static_cast<uint8_t*>(g_tbuf_table.mapped) + sizeof(TexBufEntry) * slot, &e, sizeof(e));
    static std::atomic<uint32_t> s_logs{0};
    if (s_logs.fetch_add(1, std::memory_order_relaxed) < 16) {
        MLR_LOGI(kTag, "Texture buffer id=0x%llx slot=%u %s x%llu elems at 0x%llx (%llu bytes, kind %u, %s)",
                 static_cast<unsigned long long>(tex->gpu_id), slot, mtl_pixel_format_name(tex->mtl_pixel_format),
                 static_cast<unsigned long long>(elems), static_cast<unsigned long long>(addr),
                 static_cast<unsigned long long>(bytes), kind,
                 (e.meta & kTexBufViewFlag) ? "native view" : views_only ? "no view" : "address reads");
    }
}

// Read-only buffer views (rbuf_views(), metal_shaders.hpp kRbufBinding): the slot of `b`'s RGBA32_UINT view of its whole
// VkBuffer, made at its first bind to a render stage; 0 = none (feature off, no VkBuffer, too large, table full). The
// slot goes back when the buffer is released (mtl_buffer_dtor, reap_released_resources).
uint32_t rbuf_slot_of(MlrMTLBuffer* b) {
    if (!g_rbuf_on || !b) return 0;
    uint32_t s = b->rview.load(std::memory_order_acquire);
    if (s != 0) return s == kRbufNone ? 0u : s;
    std::lock_guard lock(g_bindless_mtx);
    s = b->rview.load(std::memory_order_relaxed);
    if (s != 0) return s == kRbufNone ? 0u : s;
    const VkDeviceSize range = b->vk_buf.size & ~VkDeviceSize{15};
    const char* why = nullptr;
    if (b->vk_buf.buffer == VK_NULL_HANDLE) {
        why = "no VkBuffer";
    } else if (range == 0) {
        why = "shorter than 16 bytes";
    } else if (range / 16 > g_vk->max_texel_buffer_elems()) {
        why = "more elements than maxTexelBufferElements";
    }
    uint32_t slot = 0;
    if (!why) {
        if (!g_rbuf_free.empty()) {
            slot = g_rbuf_free.back();
            g_rbuf_free.pop_back();
        } else if (g_rbuf_next < kMaxRbufViews) {
            slot = g_rbuf_next++;
        } else {
            why = "view table full";
        }
    }
    VkBufferView view = VK_NULL_HANDLE;
    if (!why) {
        VkBufferViewCreateInfo bv{VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO};
        bv.buffer = b->vk_buf.buffer;
        bv.format = VK_FORMAT_R32G32B32A32_UINT;
        bv.offset = 0;
        bv.range = range;
        if (vkCreateBufferView(g_vk->device(), &bv, nullptr, &view) != VK_SUCCESS) {
            view = VK_NULL_HANDLE;
            why = "vkCreateBufferView failed";
            g_rbuf_free.push_back(slot);
        }
    }
    if (why) {
        b->rview.store(kRbufNone, std::memory_order_release);
        const uint64_t n = g_stat_rbuf_no_view.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 16 || (n & (n - 1)) == 0) {
            MLR_LOGW(kTag, "Read-only buffer view #%llu not made for MTLBuffer len=%llu at 0x%llx (%s): its loads use "
                     "the device address", static_cast<unsigned long long>(n),
                     static_cast<unsigned long long>(b->vk_buf.size),
                     static_cast<unsigned long long>(b->vk_buf.device_address), why);
        }
        return 0;
    }
    g_rbuf_views[slot] = view;
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = g_bindless_set;
    w.dstBinding = kRbufBinding;
    w.dstArrayElement = slot;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
    w.pTexelBufferView = &view;
    vkUpdateDescriptorSets(g_vk->device(), 1, &w, 0, nullptr);
    g_stat_rbuf_views.fetch_add(1, std::memory_order_relaxed);
    b->rview.store(slot, std::memory_order_release);
    return slot;
}

// A released buffer's view slot, once the GPU is done with it (reap_released_resources): back to the fallback view.
void rbuf_release_slot(uint32_t slot) {
    if (slot == 0 || slot >= g_rbuf_views.size()) return;
    std::lock_guard lock(g_bindless_mtx);
    if (g_rbuf_fallback_view != VK_NULL_HANDLE) {
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = g_bindless_set;
        w.dstBinding = kRbufBinding;
        w.dstArrayElement = slot;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
        w.pTexelBufferView = &g_rbuf_fallback_view;
        vkUpdateDescriptorSets(g_vk->device(), 1, &w, 0, nullptr);
    }
    if (g_rbuf_views[slot] != VK_NULL_HANDLE) vkDestroyBufferView(g_vk->device(), g_rbuf_views[slot], nullptr);
    g_rbuf_views[slot] = VK_NULL_HANDLE;
    g_rbuf_free.push_back(slot);
    g_stat_rbuf_freed.fetch_add(1, std::memory_order_relaxed);
}

// View word of a buffer bound at byte offset `off` (metal_shaders.hpp rbuf_views): slot | (off / 16) << 16, 0 = none.
inline uint32_t rbuf_word(uint32_t slot, uint64_t off) {
    if (slot == 0) return 0;
    // Thread-local counters (no shared atomic per bind).
    if ((off & 15u) != 0 || (off >> 4) > 0xFFFFu) {
        hot_add(kHotRbufFar);
        return 0;
    }
    hot_add(kHotRbufBinds);
    return slot | static_cast<uint32_t>(off >> 4) << 16;
}

// Binding 6 (depth-compare table) at the texture's slot. Only depth-aspect 2D-array views of formats with
// SAMPLED_IMAGE_DEPTH_COMPARISON qualify; other slots keep the D32 fallback, so sample_compare on a color
// texture or a stale handle reads "unoccluded" instead of faulting the GPU.
void register_bindless_depth_texture_id(uint64_t gpu_id, VkImageView array_view, VkFormat fmt,
                                        VkImageAspectFlags aspect, VkImageLayout layout) {
    if (array_view == VK_NULL_HANDLE || aspect != VK_IMAGE_ASPECT_DEPTH_BIT || gpu_id < 0x10000001ULL) return;
    if (!ensure_bindless_infra() || !format_supports_depth_compare(fmt)) return;
    const uint32_t slot = static_cast<uint32_t>(gpu_id - 0x10000001ULL);
    if (slot >= g_max_bindless_depth) {
        MLR_LOGW(kTag, "depth-compare slot %u exceeds binding 6 table (%u); shadow sampling reads the fallback",
                 slot, g_max_bindless_depth);
        return;
    }
    std::lock_guard lock(g_bindless_mtx);
    VkDescriptorImageInfo di{};
    di.imageView = array_view;
    di.imageLayout = layout;
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = g_bindless_set;
    w.dstBinding = 6;
    w.dstArrayElement = slot;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    w.pImageInfo = &di;
    vkUpdateDescriptorSets(g_vk->device(), 1, &w, 0, nullptr);
    if (SlotDiag* d = slot_diag_locked(gpu_id)) d->depth_view = 1;
}

void write_bindless_sampler_slot(uint32_t slot, VkSampler smp, VkSampler cmp_smp);

// `smp` -> binding 1, `cmp_smp` (compareEnable variant of the same MTLSamplerState) -> binding 7. The slots from
// kConstexprSamplerFirstSlot up belong to constexpr samplers (realize_constexpr_samplers): an MTLSamplerState id
// reaching them stays unbound (logged once) rather than replacing a shader's built-in sampler.
void register_bindless_sampler_id(uint64_t gpu_id, VkSampler smp, VkSampler cmp_smp) {
    if (!ensure_bindless_infra() || smp == VK_NULL_HANDLE || gpu_id < 0x20000001ULL) return;
    uint32_t slot = static_cast<uint32_t>(gpu_id - 0x20000001ULL);
    if (slot >= kConstexprSamplerFirstSlot) {
        static std::atomic<bool> s_warned{false};
        if (!s_warned.exchange(true)) {
            MLR_LOGW(kTag, "sampler slot %u reaches the constexpr sampler slots (%u..%u) or beyond; sampler unbound "
                     "(this and later ones)", slot, kConstexprSamplerFirstSlot, kMaxBindlessSamplers - 1);
        }
        return;
    }
    write_bindless_sampler_slot(slot, smp, cmp_smp);
}

// Constexpr samplers (constexpr_sampler.hpp): every state the translator registered gets a VkSampler (and a compare
// twin) in its reserved slot. Called after each shader translation and before pipelines are built, so a shader's
// slots are filled before its first draw. States loaded from the cache file are realized on the first call.
void realize_constexpr_samplers() {
    static std::mutex s_mtx;
    static VkDevice s_dev = VK_NULL_HANDLE;
    static size_t s_done = 0;
    if (!g_vk || g_vk->device() == VK_NULL_HANDLE) return;
    std::lock_guard lk(s_mtx);
    if (constexpr_sampler_count() == s_done && s_dev == g_vk->device()) return;
    if (!ensure_bindless_infra()) return;
    const VkDevice dev = g_vk->device();
    if (s_dev != dev) {
        s_dev = dev;
        s_done = 0;
    }
    uint64_t bits = 0;
    uint32_t slot = 0;
    while (constexpr_sampler_at(s_done, bits, slot)) {
        ++s_done;
        ConstexprSampler cs;
        std::string why;
        if (!decode_constexpr_sampler(bits, cs, why)) {
            MLR_LOGW(kTag, "Constexpr sampler 0x%016llx (slot %u): %s: left as the default sampler",
                     static_cast<unsigned long long>(bits), slot, why.c_str());
            continue;
        }
        auto addr = [](uint32_t a) {
            switch (a) {
                case 0: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;  // clamp_to_zero: transparent black border
                case 2: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
                case 3: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
                case 4: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
                default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            }
        };
        VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sci.magFilter = cs.mag_filter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        sci.minFilter = cs.min_filter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        sci.mipmapMode = cs.mip_filter == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sci.addressModeU = addr(cs.s_address);
        sci.addressModeV = addr(cs.t_address);
        sci.addressModeW = addr(cs.r_address);
        const bool border = cs.s_address == 4 || cs.t_address == 4 || cs.r_address == 4;
        sci.borderColor = !border || cs.border_color == 0 ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK
                          : cs.border_color == 1       ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK
                                                       : VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
        const bool aniso = !cs.pixel_coord && cs.max_anisotropy > 1 && g_vk->sampler_anisotropy_enabled();
        sci.anisotropyEnable = aniso ? VK_TRUE : VK_FALSE;
        sci.maxAnisotropy = aniso ? std::min(static_cast<float>(cs.max_anisotropy), g_vk->max_sampler_anisotropy()) : 1.0f;
        // mip_filter::none samples level 0 only (as MTLSamplerMipFilterNotMipmapped).
        sci.minLod = cs.mip_filter == 0 ? 0.0f : cs.lod_min;
        sci.maxLod = cs.mip_filter == 0 ? 0.25f :  // 0 would make every lookup a magnification (VkSamplerCreateInfo)
                                          std::max(cs.lod_min, cs.lod_max);
        if (cs.pixel_coord) {
            // coord::pixel: Vulkan unnormalizedCoordinates constraints (VUID-01072..01077).
            sci.unnormalizedCoordinates = VK_TRUE;
            sci.magFilter = sci.minFilter;
            sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            sci.minLod = sci.maxLod = 0.0f;
            if (sci.addressModeU != VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            if (sci.addressModeV != VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        }
        VkSampler smp = VK_NULL_HANDLE, cmp = VK_NULL_HANDLE;
        if (vkCreateSampler(dev, &sci, nullptr, &smp) != VK_SUCCESS || smp == VK_NULL_HANDLE) {
            MLR_LOGE(kTag, "Constexpr sampler 0x%016llx (slot %u): vkCreateSampler failed: default sampler used",
                     static_cast<unsigned long long>(bits), slot);
            continue;
        }
        if (!sci.unnormalizedCoordinates) {
            // MSL compare_func: none, less, less_equal, greater, greater_equal, equal, not_equal, always, never.
            static const VkCompareOp kCmp[] = {VK_COMPARE_OP_NEVER,         VK_COMPARE_OP_LESS,
                                               VK_COMPARE_OP_LESS_OR_EQUAL, VK_COMPARE_OP_GREATER,
                                               VK_COMPARE_OP_GREATER_OR_EQUAL, VK_COMPARE_OP_EQUAL,
                                               VK_COMPARE_OP_NOT_EQUAL,     VK_COMPARE_OP_ALWAYS,
                                               VK_COMPARE_OP_NEVER};
            VkSamplerCreateInfo c = sci;
            c.compareEnable = VK_TRUE;
            c.compareOp = kCmp[cs.compare_func < 9 ? cs.compare_func : 0];
            if (vkCreateSampler(dev, &c, nullptr, &cmp) != VK_SUCCESS) cmp = VK_NULL_HANDLE;
        }
        write_bindless_sampler_slot(slot, smp, cmp);
        MLR_LOGI(kTag, "Constexpr sampler 0x%016llx -> slot %u: %s", static_cast<unsigned long long>(bits), slot,
                 describe_constexpr_sampler(cs).c_str());
    }
}

void write_bindless_sampler_slot(uint32_t slot, VkSampler smp, VkSampler cmp_smp) {
    if (slot >= kMaxBindlessSamplers || smp == VK_NULL_HANDLE) return;
    std::lock_guard lock(g_bindless_mtx);
    VkDescriptorImageInfo di[2]{};
    di[0].sampler = smp;
    di[1].sampler = cmp_smp;
    VkWriteDescriptorSet w[2]{{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
    for (uint32_t i = 0; i < 2; ++i) {
        w[i].dstSet = g_bindless_set;
        w[i].dstBinding = i == 0 ? 1u : 7u;
        w[i].dstArrayElement = slot;
        w[i].descriptorCount = 1;
        w[i].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        w[i].pImageInfo = &di[i];
    }
    vkUpdateDescriptorSets(g_vk->device(), cmp_smp != VK_NULL_HANDLE ? 2u : 1u, w, 0, nullptr);
}

// The args ring (StageArgs / setBytes data read by recorded draws and dispatches) is a list of chunks.
// It used to wrap onto itself unconditionally, overwriting argument tables of work still queued on the
// GPU (frames stay in flight for 0.2-10 s here): shaders then read garbage buffer addresses. A chunk the
// cursor leaves is reused only once its RetireTicket is ready; otherwise another chunk is allocated.
//
// Blocks (R3, docs/runtime-audit.md, 2026-11-30): with ~4900 StageArgs tables and set*Bytes copies a frame, one
// g_bindless_mtx round per allocation was the busiest lock of the recording threads. A recording target (a command
// buffer, or a parallel sub-encoder's recording state) now takes a block of kArgsBlockMin .. kArgsBlockMax bytes from
// the cursor under the lock and fills it without one (MlrMTLCommandBuffer::args_*). The command buffer holds a
// reference on every chunk its targets took blocks from (ArgsChunk::open) until it has its submission number; a chunk
// with references is neither reused nor freed, and its RetireTicket is only consulted once they are gone, so the
// ticket's submission target covers every command buffer that wrote into it. legacy_record_paths: one allocation per
// lock round as before, without references.
constexpr size_t kArgsMaxChunks = 16;  // 16 x 16 MiB
constexpr size_t kArgsSpareChunks = 2;  // idle chunks kept for the next burst before the surplus is freed
constexpr uint64_t kArgsTrimIdleFrames = 64;  // presents a chunk must have been out of use before it may be freed
constexpr VkDeviceSize kArgsBlockMin = 16ULL * 1024;   // first block of a recording target
constexpr VkDeviceSize kArgsBlockMax = 256ULL * 1024;  // blocks double up to this size
void unregister_buffer_range(uint64_t base, uint64_t released_frame);  // with the resource lifetime code below
struct ArgsChunk {
    vk::VkAllocatedBuffer buf{};
    RetireTicket ticket{};
    bool retired = false;
    uint32_t open = 0;  // command buffers with blocks in this chunk that do not have their submission number yet
    // Self-check (2026-12-05, Adreno 830 DEVICE_LOST hunt): the highest submission number of a command buffer that
    // took a block here, and copies made without a reference since the cursor last came here. Checked at reuse
    // against the GPU's completed submission, independently of the retire ticket (args_ring_check_reuse).
    uint64_t max_seq = 0;
    uint64_t unreferenced = 0;
};
// Args ring self-check counters, for the periodic "Args ring check" line (args_ring_check_stats).
std::atomic<uint64_t> g_args_reuses{0};          // chunk reuses checked
std::atomic<uint64_t> g_args_reuse_races{0};     // reuses while a command buffer that wrote into the chunk was not done
std::atomic<uint64_t> g_args_unref_copies{0};    // copies without a reference (their command buffer is not tracked)
std::atomic<uint64_t> g_args_delay_frames{0};    // machlator_args_ring_delay: extra presents before a chunk is reused
std::vector<ArgsChunk> g_args_chunks MLR_GUARDED_BY(g_bindless_mtx);  // [0] is g_args_ring
size_t g_args_cur MLR_GUARDED_BY(g_bindless_mtx) = 0;

// A chunk the cursor left may be reused (or freed) once no command buffer holds a reference on it and its ticket is
// ready. The reference count is checked first: the ticket fixes its submission target on its first ready check.
bool args_chunk_idle_locked(ArgsChunk& c) MLR_REQUIRES(g_bindless_mtx) {
    if (!(c.retired && c.open == 0 && retire_ticket_ready(c.ticket))) return false;
    // A/B for the Adreno 830 hunt: keep a retired chunk out of use for N more presents (machlator_args_ring_delay).
    const uint64_t delay = g_args_delay_frames.load(std::memory_order_relaxed);
    return delay == 0 || g_present_count.load(std::memory_order_relaxed) >= c.ticket.present + delay;
}

// Caller holds g_bindless_mtx; `c` is about to be written again. Independent of the retire ticket: every command
// buffer that took a block in it must have completed on the GPU. A failure means queued work reads argument tables
// that are being overwritten (garbage buffer addresses in shaders: a GPU fault on some drivers).
void args_ring_check_reuse(ArgsChunk& c, size_t index, bool forced) MLR_REQUIRES(g_bindless_mtx) {
    g_args_reuses.fetch_add(1, std::memory_order_relaxed);
    const uint64_t done = g_completed_seq.load(std::memory_order_acquire);
    if (c.max_seq > done) {
        const uint64_t n = g_args_reuse_races.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 16 || (n & (n - 1)) == 0) {
            MLR_LOGE(kTag, "ARGS RING RACE (x%llu): chunk %zu is reused while command buffer #%llu that wrote into it "
                     "has not completed (GPU completed #%llu, last submitted #%llu, ticket target #%llu, %s)",
                     static_cast<unsigned long long>(n), index, static_cast<unsigned long long>(c.max_seq),
                     static_cast<unsigned long long>(done),
                     static_cast<unsigned long long>(g_last_submitted_seq.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(c.ticket.seq_target),
                     forced ? "forced: every chunk was in flight" : "the ticket said ready");
        }
    }
    c.max_seq = 0;
    c.unreferenced = 0;
}

// Caller holds g_bindless_mtx. Moves the cursor to a chunk the GPU no longer reads. False (cursor unchanged) only when
// every other chunk still has blocks of unnumbered command buffers in it and no chunk can be added.
bool args_ring_next_chunk() MLR_REQUIRES(g_bindless_mtx) {
    if (g_args_chunks.empty()) g_args_chunks.push_back({g_args_ring, {}, false, 0});
    g_args_chunks[g_args_cur].ticket = make_retire_ticket();
    g_args_chunks[g_args_cur].ticket.open_mark = 0;  // ArgsChunk::open counts the command buffers that use it
    g_args_chunks[g_args_cur].retired = true;
    size_t pick = SIZE_MAX;
    bool forced = false;
    for (size_t i = 0; i < g_args_chunks.size(); ++i) {
        if (i != g_args_cur && args_chunk_idle_locked(g_args_chunks[i])) {
            pick = i;
            break;
        }
    }
    if (pick == SIZE_MAX && g_args_chunks.size() < kArgsMaxChunks) {
        ArgsChunk c;
        if (g_vk->create_buffer(kArgsRingBytes,
                                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                                    VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, c.buf) &&
            c.buf.mapped && c.buf.device_address) {
            register_buffer_range(c.buf.device_address, c.buf.size,
                                  "args-ring chunk " + std::to_string(g_args_chunks.size()), c.buf.mapped);
            g_args_chunks.push_back(c);
            pick = g_args_chunks.size() - 1;
            MLR_LOGI(kTag, "Args ring grew to %zu chunks (%llu MiB): earlier chunks are still in flight on the GPU",
                     g_args_chunks.size(), static_cast<unsigned long long>(g_args_chunks.size() * (kArgsRingBytes >> 20)));
        } else {
            g_vk->destroy_buffer(c.buf);
        }
    }
    if (pick == SIZE_MAX) {
        // Out of chunks: reuse the one retired longest ago (its data may still be read by queued work). Never one
        // with blocks of unnumbered command buffers: those are being filled right now, so overlapping them would
        // corrupt tables that are still being recorded, not only ones queued on the GPU.
        uint64_t oldest = UINT64_MAX;
        for (size_t i = 0; i < g_args_chunks.size(); ++i) {
            if (i != g_args_cur && g_args_chunks[i].open == 0 && g_args_chunks[i].ticket.submits < oldest) {
                oldest = g_args_chunks[i].ticket.submits;
                pick = i;
            }
        }
        if (pick == SIZE_MAX && g_args_chunks[g_args_cur].open == 0) pick = g_args_cur;
        static std::atomic<uint32_t> s_warn{0};
        const uint32_t n = s_warn.fetch_add(1, std::memory_order_relaxed);
        if (n < 8 || (n & (n - 1)) == 0) {
            MLR_LOGW(kTag, "Args ring: all %zu chunks in flight (x%u): %s", g_args_chunks.size(), n + 1,
                     pick != SIZE_MAX ? "IN-FLIGHT DATA MAY BE OVERWRITTEN"
                                      : "every chunk is being recorded into, the allocation FAILS (null arguments)");
        }
        if (pick == SIZE_MAX) {
            g_args_chunks[g_args_cur].retired = false;  // still the cursor's chunk (full)
            return false;
        }
        forced = true;
    }
    args_ring_check_reuse(g_args_chunks[pick], pick, forced);  // a new chunk passes (max_seq 0)
    g_args_chunks[pick].retired = false;
    g_args_cur = pick;
    g_args_ring_cursor = 0;

    // Trim. Chunks are added while the GPU is far behind (loading, pipeline compiles: log 222855 reached 11 chunks,
    // 176 MiB, although a frame fills about a quarter of one) and then stayed for the rest of the run. A chunk whose
    // ticket is ready is read by nothing any more: beyond kArgsSpareChunks of them, one is freed per chunk change.
    // Never chunk 0 (g_args_ring, the bindless set-up refers to it) and never the one just picked.
    // A candidate must also have been idle for kArgsTrimIdleFrames presents: alloc_args_ring copies into its chunk
    // after dropping the lock, and a freed chunk (unlike a reused one) would fault a writer that was still on it
    // (blocks are covered by ArgsChunk::open; the delay is for the legacy path's unreferenced copies).
    const uint64_t presents = g_present_count.load(std::memory_order_relaxed);
    size_t ready = 0, victim = SIZE_MAX;
    for (size_t i = 1; i < g_args_chunks.size(); ++i) {
        if (i != g_args_cur && args_chunk_idle_locked(g_args_chunks[i]) &&
            presents >= g_args_chunks[i].ticket.present + kArgsTrimIdleFrames) {
            ++ready;
            victim = i;
        }
    }
    if (ready > kArgsSpareChunks && victim != SIZE_MAX) {
        unregister_buffer_range(g_args_chunks[victim].buf.device_address, g_present_count.load(std::memory_order_relaxed));
        g_vk->destroy_buffer(g_args_chunks[victim].buf);
        g_args_chunks.erase(g_args_chunks.begin() + static_cast<ptrdiff_t>(victim));
        if (g_args_cur > victim) --g_args_cur;
        static std::atomic<uint32_t> s_trims{0};
        const uint32_t n = s_trims.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 4 || (n & (n - 1)) == 0) {
            MLR_LOGI(kTag, "Args ring trimmed to %zu chunks (%llu MiB): the GPU caught up (x%u)", g_args_chunks.size(),
                     static_cast<unsigned long long>(g_args_chunks.size() * (kArgsRingBytes >> 20)), n);
        }
    }
    return true;
}

// Bytes reserved at the cursor (args_ring_reserve_locked). The chunk's fields are copied out: g_args_chunks may
// reallocate once the lock is dropped.
struct ArgsSpan {
    VkBuffer buffer = VK_NULL_HANDLE;
    uint8_t* host = nullptr;
    uint64_t bda = 0;  // device address of the chunk
    VkDeviceSize off = 0;
};
bool args_ring_reserve_locked(VkDeviceSize bytes, ArgsSpan& out) MLR_REQUIRES(g_bindless_mtx) {
    if (g_args_chunks.empty()) g_args_chunks.push_back({g_args_ring, {}, false, 0});
    if (g_args_ring_cursor + bytes > g_args_chunks[g_args_cur].buf.size && !args_ring_next_chunk()) return false;
    const vk::VkAllocatedBuffer& c = g_args_chunks[g_args_cur].buf;
    out.buffer = c.buffer;
    out.host = static_cast<uint8_t*>(c.mapped);
    out.bda = c.device_address;
    out.off = g_args_ring_cursor;
    g_args_ring_cursor += bytes;
    return true;
}

// A new block for recording target `target` of command buffer `owner` (R3). False: no block (the owner's reference
// list is full, or it was committed meanwhile, or the ring is exhausted): the caller allocates directly.
bool args_take_block(MlrMTLCommandBuffer* target, MlrMTLCommandBuffer* owner, VkDeviceSize need)
    MLR_EXCLUDES(g_bindless_mtx) {
    hot_add(kHotArgsLocks);
    const VkDeviceSize want = std::max(target->args_next ? target->args_next : kArgsBlockMin, need);
    std::lock_guard lock(g_bindless_mtx);
    // `committed` is set before args_release_refs takes this lock: a reference added after the release would never be
    // dropped (a command buffer still encoding while it is committed breaks Metal's rules; the copy is then unreferenced,
    // as all were before).
    if (owner->committed || owner->args_ref_n >= MlrMTLCommandBuffer::kArgsRefs) return false;
    ArgsSpan s;
    if (!args_ring_reserve_locked(want, s)) return false;
    bool listed = false;
    for (uint32_t i = 0; i < owner->args_ref_n; ++i) listed = listed || owner->args_refs[i] == s.buffer;
    if (!listed) {
        owner->args_refs[owner->args_ref_n++] = s.buffer;
        ++g_args_chunks[g_args_cur].open;
    }
    hot_add(kHotArgsBlocks);
    target->args_host = s.host;
    target->args_bda = s.bda;
    target->args_buf = s.buffer;
    target->args_off = s.off;
    target->args_end = s.off + want;
    target->args_next = std::min(want * 2, kArgsBlockMax);
    return true;
}

// Drops the references `cb` holds on args ring chunks (R3): after its submission number was assigned (so every
// chunk's retire ticket, fixed only once no reference is left, waits for this command buffer), or when it dies
// uncommitted. The unused tail of its own block goes back to the ring when nothing was reserved after it.
void args_release_refs(MlrMTLCommandBuffer* cb) MLR_EXCLUDES(g_bindless_mtx) {
    // Read without the lock: at commit (or death) nothing records into `cb` or its sub-encoders any more.
    if (!cb || (cb->args_ref_n == 0 && cb->args_buf == VK_NULL_HANDLE)) return;
    hot_add(kHotArgsLocks);
    std::lock_guard lock(g_bindless_mtx);
    for (uint32_t i = 0; i < cb->args_ref_n; ++i) {
        for (ArgsChunk& c : g_args_chunks) {
            if (c.buf.buffer == cb->args_refs[i] && c.open > 0) {
                --c.open;
                c.max_seq = std::max<uint64_t>(c.max_seq, cb->submit_seq);  // 0 when it dies uncommitted
                break;
            }
        }
        cb->args_refs[i] = VK_NULL_HANDLE;
    }
    cb->args_ref_n = 0;
    if (cb->args_buf != VK_NULL_HANDLE && !g_args_chunks.empty() && g_args_chunks[g_args_cur].buf.buffer == cb->args_buf &&
        g_args_ring_cursor == cb->args_end) {
        g_args_ring_cursor = cb->args_off;
    }
    cb->args_host = nullptr;
    cb->args_bda = 0;
    cb->args_buf = VK_NULL_HANDLE;
    cb->args_off = cb->args_end = cb->args_next = 0;
}

// Copies `size` bytes into the args ring; returns their device address (0 = failed). `target` / `owner`: the recording
// target the data is for and its Metal command buffer (nullptr: a direct allocation, as with legacy_record_paths).
uint64_t alloc_args_ring(MlrMTLCommandBuffer* target, MlrMTLCommandBuffer* owner, const void* data, size_t size,
                         VkBuffer* out_buf = nullptr, VkDeviceSize* out_off = nullptr) {
    if (!data || size == 0 || !ensure_bindless_infra() || !g_args_ring.mapped) return 0;
    VkDeviceSize aligned = (static_cast<VkDeviceSize>(size) + 63ULL) & ~63ULL;
    if (aligned > kArgsRingBytes) return 0;
    ArgsSpan s;
    if (target && owner && !legacy_record_paths() &&
        (target->args_off + aligned <= target->args_end || args_take_block(target, owner, aligned))) {
        // The target's block: only the thread recording into the target touches it.
        s.buffer = target->args_buf;
        s.host = target->args_host;
        s.bda = target->args_bda;
        s.off = target->args_off;
        target->args_off += aligned;
    } else {
        // Only the reservation needs the lock: a chunk is reused only after its retire ticket completes, long
        // after this copy.
        hot_add(kHotArgsLocks);
        std::lock_guard lock(g_bindless_mtx);
        if (!args_ring_reserve_locked(aligned, s)) return 0;
        // A copy for a command buffer that holds no reference on the chunk: if that command buffer is numbered after
        // the chunk's ticket target, the chunk can be reused before it runs. Counted for the self-check line.
        ++g_args_chunks[g_args_cur].unreferenced;
        const uint64_t n = g_args_unref_copies.fetch_add(1, std::memory_order_relaxed) + 1;
        if (owner && !legacy_record_paths() && (n <= 4 || (n & (n - 1)) == 0)) {
            MLR_LOGW(kTag, "Args ring: copy of %zu bytes WITHOUT a chunk reference for a command buffer still being "
                     "recorded (x%llu; committed=%d, references %u of %u)", size, static_cast<unsigned long long>(n),
                     owner->committed ? 1 : 0, owner->args_ref_n, MlrMTLCommandBuffer::kArgsRefs);
        }
    }
    std::memcpy(s.host + s.off, data, size);
    if (out_buf) *out_buf = s.buffer;
    if (out_off) *out_off = s.off;
    return s.bda + s.off;
}

// StageArgs tables are read by shaders WITHOUT the null-pointer guard (air_lower_memory.cpp emit_stage_args_load),
// so the push-constant address must never be 0: fall back to the zero-filled null buffer (all bindings
// read as nil / slot 0, the same result the guard produced before).
uint64_t alloc_stage_args(MlrMTLCommandBuffer* target, MlrMTLCommandBuffer* owner, const StageArgs* args) {
    hot_add(kHotStageArgsUploads);
    // The view words at the end only where shaders read them (rbuf_views): 592 bytes otherwise, as before 0.1.58.
    const size_t bytes = g_rbuf_on ? sizeof(StageArgs) : offsetof(StageArgs, buf_views);
    uint64_t bda = alloc_args_ring(target, owner, args, bytes);
    if (bda) return bda;
    static std::atomic<bool> warned{false};
    if (!warned.exchange(true)) {
        MLR_LOGE(kTag, "StageArgs ring allocation failed; binding the null buffer (0x%llx) instead",
                 static_cast<unsigned long long>(g_null_bda));
    }
    return g_null_bda;
}
