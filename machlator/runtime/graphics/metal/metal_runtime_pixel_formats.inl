// Part of metal_runtime.cpp: MTLPixelFormat -> VkFormat table.
// Included there, inside namespace machlator::gfx::metal and its anonymous namespace, at the place the code
// used to stand: it is not a translation unit of its own and relies on everything defined above the include.

// --- MTLPixelFormat table ----------------------------------------------------------------------
// Single source of truth for the Metal -> Vulkan pixel format mapping and the names used in the format
// audit logs. Packed formats keep Metal's bit layout (Metal RGB10A2 = R in the low bits = Vulkan
// A2B10G10R10). A8Unorm has no core Vulkan twin: it is stored as R8 and sampled views swizzle (0,0,0,R).
struct MtlFormatEntry {
    uint16_t mtl;
    VkFormat vk;
    const char* name;
};
constexpr MtlFormatEntry kMtlFormats[] = {
    {1, VK_FORMAT_R8_UNORM, "A8Unorm"},
    {10, VK_FORMAT_R8_UNORM, "R8Unorm"},
    {11, VK_FORMAT_R8_SRGB, "R8Unorm_sRGB"},
    {12, VK_FORMAT_R8_SNORM, "R8Snorm"},
    {13, VK_FORMAT_R8_UINT, "R8Uint"},
    {14, VK_FORMAT_R8_SINT, "R8Sint"},
    {20, VK_FORMAT_R16_UNORM, "R16Unorm"},
    {22, VK_FORMAT_R16_SNORM, "R16Snorm"},
    {23, VK_FORMAT_R16_UINT, "R16Uint"},
    {24, VK_FORMAT_R16_SINT, "R16Sint"},
    {25, VK_FORMAT_R16_SFLOAT, "R16Float"},
    {30, VK_FORMAT_R8G8_UNORM, "RG8Unorm"},
    {31, VK_FORMAT_R8G8_SRGB, "RG8Unorm_sRGB"},
    {32, VK_FORMAT_R8G8_SNORM, "RG8Snorm"},
    {33, VK_FORMAT_R8G8_UINT, "RG8Uint"},
    {34, VK_FORMAT_R8G8_SINT, "RG8Sint"},
    // The 16-bit packed ones and the mobile block formats below: Apple-silicon Macs have them, Adreno and Mali too.
    {40, VK_FORMAT_R5G6B5_UNORM_PACK16, "B5G6R5Unorm"},
    {41, VK_FORMAT_R5G5B5A1_UNORM_PACK16, "A1BGR5Unorm"},
    {42, VK_FORMAT_R4G4B4A4_UNORM_PACK16, "ABGR4Unorm"},
    {43, VK_FORMAT_A1R5G5B5_UNORM_PACK16, "BGR5A1Unorm"},
    {53, VK_FORMAT_R32_UINT, "R32Uint"},
    {54, VK_FORMAT_R32_SINT, "R32Sint"},
    {55, VK_FORMAT_R32_SFLOAT, "R32Float"},
    {60, VK_FORMAT_R16G16_UNORM, "RG16Unorm"},
    {62, VK_FORMAT_R16G16_SNORM, "RG16Snorm"},
    {63, VK_FORMAT_R16G16_UINT, "RG16Uint"},
    {64, VK_FORMAT_R16G16_SINT, "RG16Sint"},
    {65, VK_FORMAT_R16G16_SFLOAT, "RG16Float"},
    {70, VK_FORMAT_R8G8B8A8_UNORM, "RGBA8Unorm"},
    {71, VK_FORMAT_R8G8B8A8_SRGB, "RGBA8Unorm_sRGB"},
    {72, VK_FORMAT_R8G8B8A8_SNORM, "RGBA8Snorm"},
    {73, VK_FORMAT_R8G8B8A8_UINT, "RGBA8Uint"},
    {74, VK_FORMAT_R8G8B8A8_SINT, "RGBA8Sint"},
    {80, VK_FORMAT_B8G8R8A8_UNORM, "BGRA8Unorm"},
    {81, VK_FORMAT_B8G8R8A8_SRGB, "BGRA8Unorm_sRGB"},
    {90, VK_FORMAT_A2B10G10R10_UNORM_PACK32, "RGB10A2Unorm"},
    {91, VK_FORMAT_A2B10G10R10_UINT_PACK32, "RGB10A2Uint"},
    {92, VK_FORMAT_B10G11R11_UFLOAT_PACK32, "RG11B10Float"},
    {93, VK_FORMAT_E5B9G9R9_UFLOAT_PACK32, "RGB9E5Float"},
    {94, VK_FORMAT_A2R10G10B10_UNORM_PACK32, "BGR10A2Unorm"},
    {103, VK_FORMAT_R32G32_UINT, "RG32Uint"},
    {104, VK_FORMAT_R32G32_SINT, "RG32Sint"},
    {105, VK_FORMAT_R32G32_SFLOAT, "RG32Float"},
    {110, VK_FORMAT_R16G16B16A16_UNORM, "RGBA16Unorm"},
    {112, VK_FORMAT_R16G16B16A16_SNORM, "RGBA16Snorm"},
    {113, VK_FORMAT_R16G16B16A16_UINT, "RGBA16Uint"},
    {114, VK_FORMAT_R16G16B16A16_SINT, "RGBA16Sint"},
    {115, VK_FORMAT_R16G16B16A16_SFLOAT, "RGBA16Float"},
    {123, VK_FORMAT_R32G32B32A32_UINT, "RGBA32Uint"},
    {124, VK_FORMAT_R32G32B32A32_SINT, "RGBA32Sint"},
    {125, VK_FORMAT_R32G32B32A32_SFLOAT, "RGBA32Float"},
    {130, VK_FORMAT_BC1_RGBA_UNORM_BLOCK, "BC1_RGBA"},
    {131, VK_FORMAT_BC1_RGBA_SRGB_BLOCK, "BC1_RGBA_sRGB"},
    {132, VK_FORMAT_BC2_UNORM_BLOCK, "BC2_RGBA"},
    {133, VK_FORMAT_BC2_SRGB_BLOCK, "BC2_RGBA_sRGB"},
    {134, VK_FORMAT_BC3_UNORM_BLOCK, "BC3_RGBA"},
    {135, VK_FORMAT_BC3_SRGB_BLOCK, "BC3_RGBA_sRGB"},
    {140, VK_FORMAT_BC4_UNORM_BLOCK, "BC4_RUnorm"},
    {141, VK_FORMAT_BC4_SNORM_BLOCK, "BC4_RSnorm"},
    {142, VK_FORMAT_BC5_UNORM_BLOCK, "BC5_RGUnorm"},
    {143, VK_FORMAT_BC5_SNORM_BLOCK, "BC5_RGSnorm"},
    {150, VK_FORMAT_BC6H_SFLOAT_BLOCK, "BC6H_RGBFloat"},
    {151, VK_FORMAT_BC6H_UFLOAT_BLOCK, "BC6H_RGBUfloat"},
    {152, VK_FORMAT_BC7_UNORM_BLOCK, "BC7_RGBAUnorm"},
    {153, VK_FORMAT_BC7_SRGB_BLOCK, "BC7_RGBAUnorm_sRGB"},
    {170, VK_FORMAT_EAC_R11_UNORM_BLOCK, "EAC_R11Unorm"},
    {172, VK_FORMAT_EAC_R11_SNORM_BLOCK, "EAC_R11Snorm"},
    {174, VK_FORMAT_EAC_R11G11_UNORM_BLOCK, "EAC_RG11Unorm"},
    {176, VK_FORMAT_EAC_R11G11_SNORM_BLOCK, "EAC_RG11Snorm"},
    {178, VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK, "EAC_RGBA8"},
    {179, VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK, "EAC_RGBA8_sRGB"},
    {180, VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK, "ETC2_RGB8"},
    {181, VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK, "ETC2_RGB8_sRGB"},
    {182, VK_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK, "ETC2_RGB8A1"},
    {183, VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK, "ETC2_RGB8A1_sRGB"},
    // ASTC: the square blocks (vk_format_block_info has one block size); the others are reported as unmapped.
    {186, VK_FORMAT_ASTC_4x4_SRGB_BLOCK, "ASTC_4x4_sRGB"},
    {188, VK_FORMAT_ASTC_5x5_SRGB_BLOCK, "ASTC_5x5_sRGB"},
    {190, VK_FORMAT_ASTC_6x6_SRGB_BLOCK, "ASTC_6x6_sRGB"},
    {194, VK_FORMAT_ASTC_8x8_SRGB_BLOCK, "ASTC_8x8_sRGB"},
    {198, VK_FORMAT_ASTC_10x10_SRGB_BLOCK, "ASTC_10x10_sRGB"},
    {200, VK_FORMAT_ASTC_12x12_SRGB_BLOCK, "ASTC_12x12_sRGB"},
    {204, VK_FORMAT_ASTC_4x4_UNORM_BLOCK, "ASTC_4x4_LDR"},
    {206, VK_FORMAT_ASTC_5x5_UNORM_BLOCK, "ASTC_5x5_LDR"},
    {208, VK_FORMAT_ASTC_6x6_UNORM_BLOCK, "ASTC_6x6_LDR"},
    {212, VK_FORMAT_ASTC_8x8_UNORM_BLOCK, "ASTC_8x8_LDR"},
    {216, VK_FORMAT_ASTC_10x10_UNORM_BLOCK, "ASTC_10x10_LDR"},
    {218, VK_FORMAT_ASTC_12x12_UNORM_BLOCK, "ASTC_12x12_LDR"},
    {250, VK_FORMAT_D16_UNORM, "Depth16Unorm"},
    {252, VK_FORMAT_D32_SFLOAT, "Depth32Float"},
    {253, VK_FORMAT_S8_UINT, "Stencil8"},
    {255, VK_FORMAT_D24_UNORM_S8_UINT, "Depth24Unorm_Stencil8"},
    {260, VK_FORMAT_D32_SFLOAT_S8_UINT, "Depth32Float_Stencil8"},
    {261, VK_FORMAT_D32_SFLOAT_S8_UINT, "X32_Stencil8"},  // stencil-aspect view
    {262, VK_FORMAT_D24_UNORM_S8_UINT, "X24_Stencil8"},   // stencil-aspect view
};

const MtlFormatEntry* find_mtl_format(uint64_t mtl_fmt) {
    for (const auto& e : kMtlFormats) {
        if (e.mtl == mtl_fmt) return &e;
    }
    return nullptr;
}

namespace bcn {
VkFormat decoded_format(uint64_t mtl_fmt, VkFormat vk);  // metal_runtime_bcn.inl
}

// `vk`, or the nearest format the device has where it lacks it: D24S8 does not exist on Mali (D32S8 does), and the one-
// and two-channel sRGB formats are optional in Vulkan (read without the sRGB decode then, which is said in the log).
VkFormat format_the_device_has(const MtlFormatEntry& e) {
    static std::atomic<int32_t> s_chosen[std::size(kMtlFormats)]{};  // VkFormat, 0 = not looked up yet
    std::atomic<int32_t>& chosen = s_chosen[&e - kMtlFormats];
    if (const int32_t v = chosen.load(std::memory_order_relaxed)) return static_cast<VkFormat>(v);
    if (!g_vk || g_vk->physical_device() == VK_NULL_HANDLE) return e.vk;
    const bool depth = vk_format_is_depth(e.vk);
    const VkFormatFeatureFlags need = depth ? VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    VkFormat out = e.vk;
    if (!(vk_format_features(e.vk) & need)) {
        VkFormat other = VK_FORMAT_UNDEFINED;
        switch (e.vk) {
            case VK_FORMAT_D24_UNORM_S8_UINT: other = VK_FORMAT_D32_SFLOAT_S8_UINT; break;
            case VK_FORMAT_D32_SFLOAT_S8_UINT: other = VK_FORMAT_D24_UNORM_S8_UINT; break;
            case VK_FORMAT_S8_UINT: other = VK_FORMAT_D32_SFLOAT_S8_UINT; break;
            case VK_FORMAT_R8_SRGB: other = VK_FORMAT_R8_UNORM; break;
            case VK_FORMAT_R8G8_SRGB: other = VK_FORMAT_R8G8_UNORM; break;
            default: break;
        }
        // Stencil8 as D32S8 would change which aspect its views and copies address: only reported.
        if (other != VK_FORMAT_UNDEFINED && e.vk != VK_FORMAT_S8_UINT && (vk_format_features(other) & need)) out = other;
    }
    if (chosen.exchange(static_cast<int32_t>(out), std::memory_order_relaxed) == 0 && out != e.vk) {
        MLR_LOGW(kTag, "%s: the device has no VkFormat %d, VkFormat %d is used instead", e.name, static_cast<int>(e.vk),
                 static_cast<int>(out));
    }
    return out;
}

VkFormat mtl_pixel_format_to_vk(uint64_t mtl_fmt) {
    // BC formats on a driver without BC: the uncompressed format the GPU decoder writes (metal_runtime_bcn.inl).
    if (const auto* e = find_mtl_format(mtl_fmt)) return bcn::decoded_format(mtl_fmt, format_the_device_has(*e));
    static std::atomic<uint32_t> warn{0};
    if (warn.fetch_add(1, std::memory_order_relaxed) < 20) {
        MLR_LOGW(kTag, "Unmapped MTLPixelFormat %llu -> RGBA8Unorm (add it to kMtlFormats)",
                 static_cast<unsigned long long>(mtl_fmt));
    }
    return VK_FORMAT_R8G8B8A8_UNORM;
}

const char* mtl_pixel_format_name(uint64_t mtl_fmt) {
    const auto* e = find_mtl_format(mtl_fmt);
    return e ? e->name : "?";
}

std::string describe_host_pointer(const void* p) {
    const auto a = reinterpret_cast<uintptr_t>(p);
    std::lock_guard lock(g_buf_range_mtx);
    for (const auto& [base, r] : g_buf_ranges) {
        const auto m = reinterpret_cast<uintptr_t>(r.mapped);
        if (m && a >= m && a < m + r.size) {
            char o[64];
            std::snprintf(o, sizeof(o), " +0x%llx (gpu 0x%llx)", static_cast<unsigned long long>(a - m),
                          static_cast<unsigned long long>(base + (a - m)));
            return r.label + o;
        }
    }
    return "not in an MTLBuffer";
}

namespace {

// Compact feature string for logs: S sampled, F linear filter, C color attachment, B blend,
// D depth/stencil attachment, W storage, A storage atomics, T blit (transfer) src+dst.
std::string format_feature_string(VkFormatFeatureFlags f) {
    std::string s;
    s += (f & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) ? 'S' : '-';
    s += (f & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ? 'F' : '-';
    s += (f & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) ? 'C' : '-';
    s += (f & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) ? 'B' : '-';
    s += (f & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) ? 'D' : '-';
    s += (f & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) ? 'W' : '-';
    s += (f & VK_FORMAT_FEATURE_STORAGE_IMAGE_ATOMIC_BIT) ? 'A' : '-';
    s += ((f & VK_FORMAT_FEATURE_TRANSFER_SRC_BIT) && (f & VK_FORMAT_FEATURE_TRANSFER_DST_BIT)) ? 'T' : '-';
    return s;
}

}  // namespace

void log_format_capabilities() {
    if (!g_vk || g_vk->physical_device() == VK_NULL_HANDLE) return;
    MLR_LOGI(kTag, "Format audit: %zu MTLPixelFormats mapped (S=sampled F=linear filter C=color att B=blend "
             "D=depth att W=storage A=atomic T=transfer)", std::size(kMtlFormats));
    for (const auto& e : kMtlFormats) {
        const VkFormatFeatureFlags f = vk_format_features(e.vk);
        MLR_LOGI(kTag, "  fmt %3u %-22s -> VkFormat %4d  %s", e.mtl, e.name, static_cast<int>(e.vk),
                 format_feature_string(f).c_str());
    }
}

// Records how the game uses a pixel format and warns once per (format, use) the device cannot serve.
// use: bit0 sampled read, bit1 shader write, bit2 render target, bit3 view format, bit4 PSO attachment.
void audit_format_use(uint64_t mtl_fmt, uint32_t use, const char* where) {
    static std::mutex mtx;
    static std::unordered_map<uint64_t, uint32_t> seen;  // mtl format -> use bits already reported
    {
        std::lock_guard lock(mtx);
        uint32_t& s = seen[mtl_fmt];
        if ((s | use) == s) return;
        use &= ~s;
        s |= use;
    }
    const VkFormat vk = mtl_pixel_format_to_vk(mtl_fmt);
    const VkFormatFeatureFlags f = vk_format_features(vk);
    const bool depth = vk_format_is_depth(vk);
    std::string missing;
    if ((use & 1u) && !(f & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) missing += " no-SAMPLED";
    // Integer formats are never filterable (on Metal either), so only float/norm formats are reported.
    const char* nm = mtl_pixel_format_name(mtl_fmt);
    const bool is_int = std::strstr(nm, "Uint") != nullptr || std::strstr(nm, "Sint") != nullptr;
    if ((use & 1u) && (f & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) && !depth && !is_int &&
        !(f & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) {
        missing += " no-LINEAR-FILTER(linear samplers on it are undefined)";
    }
    if ((use & 2u) && !depth && !(f & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) &&
        !(srgb_to_unorm(vk) != vk && (vk_format_features(srgb_to_unorm(vk)) & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))) {
        missing += " no-STORAGE";
    }
    if (use & (4u | 16u)) {
        if (depth && !(f & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) missing += " no-DEPTH-ATTACHMENT";
        if (!depth && !(f & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) missing += " no-COLOR-ATTACHMENT";
        if (!depth && !is_int && (use & 16u) && !(f & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT)) missing += " (no blend)";
    }
    const bool unmapped = find_mtl_format(mtl_fmt) == nullptr;
    if (unmapped || !missing.empty()) {
        MLR_LOGW(kTag, "Format use: %s(%llu) -> VkFormat %d [%s] as %s%s%s%s%s via %s:%s%s", mtl_pixel_format_name(mtl_fmt),
                 static_cast<unsigned long long>(mtl_fmt), static_cast<int>(vk), format_feature_string(f).c_str(),
                 (use & 1u) ? "read " : "", (use & 2u) ? "write " : "", (use & 4u) ? "rt " : "", (use & 8u) ? "view " : "",
                 (use & 16u) ? "pso " : "", where, missing.c_str(), unmapped ? " UNMAPPED" : "");
    } else {
        MLR_LOGI(kTag, "Format use: %s(%llu) -> VkFormat %d [%s] as %s%s%s%s%s via %s", mtl_pixel_format_name(mtl_fmt),
                 static_cast<unsigned long long>(mtl_fmt), static_cast<int>(vk), format_feature_string(f).c_str(),
                 (use & 1u) ? "read " : "", (use & 2u) ? "write " : "", (use & 4u) ? "rt " : "", (use & 8u) ? "view " : "",
                 (use & 16u) ? "pso " : "", where);
    }
}

// Startup self-test of compute storage writes per format: a formatless 2D-array storage image (the image type the
// AIR->SPIR-V translator emits for write_texture) with the usage flags newTexture gives a ShaderWrite render
// target, so the driver picks the same layout/compression as for the game's images. Every texel is written with
// (0.5, 0.25, 0.125, 1) and four of them are read back. A format whose read-back differs cannot take the game's
// compute writes on this driver (the upscaled HDR targets are RG11B10Float).
