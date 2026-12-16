// metal_runtime.cpp, part: Vertex input and render pipeline descriptors.
// MTLVertexDescriptor -> Vulkan vertex input, MTLRenderPipelineDescriptor / State, blend state helpers.
// Included by metal_runtime.cpp inside its anonymous namespace, at this point of the file: one translation unit,
// so everything above in metal_runtime.cpp and its earlier parts is visible here (docs/runtime-audit.md,
// phase 5: split without changing the compiled code).

// Whether a fragment module can affect anything but its color outputs (MlrMTLFunction::frag_no_effects). Conservative:
// any discard / demote / terminate, any BuiltIn Output variable (FragDepth, SampleMask, FragStencilRefEXT), an image
// write, an atomic, interlock, or a store / memory copy whose pointer is not known to be Function, Private or Output
// memory makes it false. Pointer storage classes are followed through variables, access chains, loads, copies,
// bitcasts, phis, selects, parameters and calls; a pointer of unknown origin counts as memory.
bool spirv_fs_no_effects(const std::vector<uint32_t>& spv) {
    if (spv.size() < 5) return false;
    std::unordered_map<uint32_t, uint32_t> ptr_sc;   // pointer type id -> storage class
    std::unordered_map<uint32_t, uint32_t> id_type;  // value id -> its type id (pointer-producing instructions)
    std::unordered_set<uint32_t> builtin, out_vars;
    std::vector<uint32_t> store_ptrs;
    for (size_t i = 5; i < spv.size();) {
        const uint32_t op = spv[i] & 0xFFFF, wc = spv[i] >> 16;
        if (wc == 0 || i + wc > spv.size()) return false;
        const uint32_t* a = &spv[i + 1];
        switch (op) {
            case 71:  // OpDecorate BuiltIn
                if (wc >= 3 && a[1] == 11) builtin.insert(a[0]);
                break;
            case 32:  // OpTypePointer
                if (wc >= 4) ptr_sc[a[0]] = a[1];
                break;
            case 39:  // OpTypeForwardPointer
                if (wc >= 3) ptr_sc[a[0]] = a[1];
                break;
            case 59:  // OpVariable
                if (wc >= 4) {
                    id_type[a[1]] = a[0];
                    if (a[2] == 3) out_vars.insert(a[1]);
                }
                break;
            case 55: case 57: case 61: case 65: case 66: case 67: case 70: case 83: case 120: case 124: case 169:
            case 245:  // FunctionParameter, FunctionCall, Load, access chains, CopyObject, ConvertUToPtr, Bitcast,
                       // Select, Phi: result type, result id
                if (wc >= 3) id_type[a[1]] = a[0];
                break;
            case 62: case 63: case 64:  // OpStore / OpCopyMemory / OpCopyMemorySized: target pointer first
                if (wc >= 2) store_ptrs.push_back(a[0]);
                break;
            case 99:                                   // OpImageWrite
            case 252: case 4416: case 5380:            // OpKill, OpTerminateInvocation, OpDemoteToHelperInvocation
            case 318: case 319:                        // OpAtomicFlagTestAndSet / Clear
            case 5364: case 5365: case 5366: case 5367:  // fragment shader interlock
            case 5614: case 5615: case 6035:           // OpAtomicFMin / FMax / FAdd (EXT)
                return false;
            default:
                if (op >= 227 && op <= 242) return false;  // OpAtomicLoad .. OpAtomicXor
                break;
        }
        i += wc;
    }
    for (uint32_t v : out_vars) {
        if (builtin.count(v)) return false;
    }
    for (uint32_t p : store_ptrs) {
        const auto t = id_type.find(p);
        if (t == id_type.end()) return false;
        const auto sc = ptr_sc.find(t->second);
        if (sc == ptr_sc.end()) return false;
        if (sc->second != 7 /*Function*/ && sc->second != 6 /*Private*/ && sc->second != 3 /*Output*/) return false;
    }
    return true;
}

// --- Vertex input: MTLVertexDescriptor -> VkPipelineVertexInputStateCreateInfo ---------------------------
// Input Locations a translated vertex shader reads (non-BuiltIn Input variables) and their numeric class; for a
// fragment shader, its varying inputs and their interpolation (frag_input_*).
void scan_spirv_vertex_inputs(const std::vector<uint32_t>& spv, MlrMTLFunction* fn) {
    fn->vertex_input_mask = fn->vertex_input_int_mask = fn->vertex_input_sint_mask = 0;
    fn->frag_input_mask = fn->frag_input_int_mask = fn->frag_input_flat_mask = 0;
    fn->frag_input_noperspective_mask = fn->frag_input_centroid_mask = fn->frag_input_sample_mask = 0;
    fn->vert_output_mask = 0;
    fn->varyings_scanned = false;
    // EXP kExpQcomUboCbuffers: which push-descriptor UBO bindings the module reads (bound at every draw / dispatch).
    fn->ubo_mask = ubo_cbuffers() ? spirv_ubo_binding_mask(spv) : 0u;
    fn->tess_domain = fn->tess_cps = 0;
    const bool fragment = fn->meta.stage == ShaderStage::Fragment;
    // Framebuffer fetch: colour attachments the fragment shader reads as input attachments (set kFetchSet).
    fn->fb_fetch_mask = fragment ? spirv_fetch_attachment_mask(spv) : 0u;
    fn->frag_no_effects = fragment && !fn->is_fallback && !fn->is_passthrough && spirv_fs_no_effects(spv);
    if (spv.size() < 5 || (fn->meta.stage != ShaderStage::Vertex && !fragment)) return;
    // A post-tessellation vertex function is translated to a TessellationEvaluation module (exec model 2): its
    // control-point inputs are arrays (of tess_cps vec4) and stand for the vertex inputs of the pass-through
    // vertex stage (metal_tess.cpp), which the vertex descriptor feeds.
    std::unordered_map<uint32_t, uint32_t> arr_elem, arr_len, u32_const;
    bool tes = false;
    std::unordered_map<uint32_t, uint32_t> loc, ptr_pointee, vec_comp, int_sign;
    std::unordered_map<uint32_t, uint32_t> interp;  // bit 0 Flat, 1 NoPerspective, 2 Centroid, 3 Sample
    std::unordered_set<uint32_t> builtin;
    std::vector<std::pair<uint32_t, uint32_t>> vars;  // (variable id, pointer type id)
    std::vector<uint32_t> out_vars;
    for (size_t i = 5; i < spv.size();) {
        const uint32_t op = spv[i] & 0xFFFF, wc = spv[i] >> 16;
        if (wc == 0 || i + wc > spv.size() || op == 54 /*OpFunction: globals end*/) break;
        const uint32_t* a = &spv[i + 1];
        switch (op) {
            case 71:  // OpDecorate
                if (wc >= 4 && a[1] == 30) loc[a[0]] = a[2];
                else if (wc >= 3 && a[1] == 11) builtin.insert(a[0]);
                else if (wc >= 3 && a[1] == 14) interp[a[0]] |= 1u;
                else if (wc >= 3 && a[1] == 13) interp[a[0]] |= 2u;
                else if (wc >= 3 && a[1] == 16) interp[a[0]] |= 4u;
                else if (wc >= 3 && a[1] == 17) interp[a[0]] |= 8u;
                break;
            case 15: tes = tes || (wc >= 3 && a[0] == 2); break;                    // OpEntryPoint TessEval
            case 16:                                                                // OpExecutionMode
                if (wc >= 3 && (a[1] == 22 || a[1] == 24)) fn->tess_domain = a[1] == 22 ? 1 : 2;
                break;
            case 43: if (wc >= 4) u32_const[a[1]] = a[2]; break;                   // OpConstant
            case 28: if (wc >= 4) { arr_elem[a[0]] = a[1]; arr_len[a[0]] = a[2]; } break;  // OpTypeArray
            case 21: if (wc >= 4) int_sign[a[0]] = a[2]; break;                    // OpTypeInt
            case 23: if (wc >= 4) vec_comp[a[0]] = a[1]; break;                    // OpTypeVector
            case 32: if (wc >= 4 && a[1] == 1) ptr_pointee[a[0]] = a[2]; break;    // OpTypePointer Input
            case 59:                                                                // OpVariable
                if (wc >= 4 && a[2] == 1) vars.emplace_back(a[1], a[0]);            // Input
                else if (wc >= 4 && a[2] == 3) out_vars.push_back(a[1]);            // Output
                break;
            default: break;
        }
        i += wc;
    }
    for (const auto& [var, ptr] : vars) {
        auto li = loc.find(var);
        if (builtin.count(var) || li == loc.end() || li->second >= 32) continue;
        const uint32_t bit = 1u << li->second;
        auto pi = ptr_pointee.find(ptr);
        uint32_t comp = pi != ptr_pointee.end() ? pi->second : 0u;
        if (auto ai = arr_elem.find(comp); tes && ai != arr_elem.end()) {
            if (fn->tess_cps == 0) {
                auto ci = u32_const.find(arr_len[comp]);
                fn->tess_cps = ci != u32_const.end() ? static_cast<uint8_t>(std::min<uint32_t>(ci->second, 32)) : 0;
            }
            comp = ai->second;
        }
        if (auto vi = vec_comp.find(comp); vi != vec_comp.end()) comp = vi->second;
        auto ii = int_sign.find(comp);
        if (fragment) {
            fn->frag_input_mask |= bit;
            if (ii != int_sign.end()) fn->frag_input_int_mask |= bit;
            const auto it = interp.find(var);
            const uint32_t f = it != interp.end() ? it->second : 0u;
            if (f & 1u) fn->frag_input_flat_mask |= bit;
            if (f & 2u) fn->frag_input_noperspective_mask |= bit;
            if (f & 4u) fn->frag_input_centroid_mask |= bit;
            if (f & 8u) fn->frag_input_sample_mask |= bit;
            continue;
        }
        fn->vertex_input_mask |= bit;
        if (pi == ptr_pointee.end()) continue;
        if (ii != int_sign.end()) {
            fn->vertex_input_int_mask |= bit;
            if (ii->second) fn->vertex_input_sint_mask |= bit;
        }
    }
    if (!fragment && !tes) {
        for (uint32_t var : out_vars) {
            const auto li = loc.find(var);
            if (!builtin.count(var) && li != loc.end() && li->second < 32) fn->vert_output_mask |= 1u << li->second;
        }
    }
    fn->varyings_scanned = !tes;
    if (!tes) {
        fn->tess_domain = fn->tess_cps = 0;
    } else {
        if (fn->tess_domain == 0) fn->tess_domain = 1;
        if (fn->tess_cps == 0) fn->tess_cps = fn->tess_domain == 2 ? 4 : 3;  // no control-point inputs at all
    }
}

// The game's skinned vertex shaders (vs_462a017f7dc9 in AIR: four bone indices from a uint4 attribute, three float4 rows
// of each bone matrix read from a device buffer, weights divided by dot(weights, 1)). Signature in our SPIR-V: an Input
// uvec4 variable that is loaded, and an OpDot with the constant vec4(1). Over the shader cache (14672 vertex functions,
// 4272 distinct) it marks 2212 as skinned, among them every vertex shader named as skinning in earlier analyses.
bool spirv_vs_skinned(const std::vector<uint32_t>& spv) {
    if (spv.size() < 5) return false;
    std::unordered_set<uint32_t> u32, f32, v4u, v4f, ptr_in_v4u, bone_vars, ones;
    std::unordered_map<uint32_t, uint32_t> fconst;  // id -> bits
    bool load_bone = false, dot_ones = false;
    for (size_t i = 5; i < spv.size();) {
        const uint32_t op = spv[i] & 0xFFFF, wc = spv[i] >> 16;
        if (wc == 0 || i + wc > spv.size()) break;
        const uint32_t* a = &spv[i + 1];
        switch (op) {
            case 21: if (wc >= 4 && a[1] == 32 && a[2] == 0) u32.insert(a[0]); break;  // OpTypeInt
            case 22: if (wc >= 3 && a[1] == 32) f32.insert(a[0]); break;               // OpTypeFloat
            case 23:                                                                    // OpTypeVector
                if (wc >= 4 && a[2] == 4) {
                    if (u32.count(a[1])) v4u.insert(a[0]);
                    else if (f32.count(a[1])) v4f.insert(a[0]);
                }
                break;
            case 32: if (wc >= 4 && a[1] == 1 && v4u.count(a[2])) ptr_in_v4u.insert(a[0]); break;  // OpTypePointer Input
            case 43: if (wc >= 4 && f32.count(a[0])) fconst[a[1]] = a[2]; break;                  // OpConstant
            case 44:                                                                               // OpConstantComposite
                if (wc == 7 && v4f.count(a[0])) {
                    bool all_one = true;
                    for (int k = 2; k < 6; ++k) {
                        auto it = fconst.find(a[k]);
                        all_one = all_one && it != fconst.end() && it->second == 0x3F800000u;
                    }
                    if (all_one) ones.insert(a[1]);
                }
                break;
            case 59: if (wc >= 4 && a[2] == 1 && ptr_in_v4u.count(a[0])) bone_vars.insert(a[1]); break;  // OpVariable
            case 61: if (wc >= 4 && bone_vars.count(a[2])) load_bone = true; break;                     // OpLoad
            case 148: if (wc >= 5 && (ones.count(a[2]) || ones.count(a[3]))) dot_ones = true; break;    // OpDot
            default: break;
        }
        if (load_bone && dot_ones) return true;
        i += wc;
    }
    return false;
}

struct MtlVertexFormatInfo {
    VkFormat vk = VK_FORMAT_UNDEFINED;
    uint8_t num = 0;  // 0 float / normalized, 1 uint, 2 sint
    VkFormat wide = VK_FORMAT_UNDEFINED;  // 4-component substitute for 3-component 8/16-bit formats
};
MtlVertexFormatInfo mtl_vertex_format_info(uint64_t f) {
    switch (f) {
        case 1: return {VK_FORMAT_R8G8_UINT, 1};
        case 2: return {VK_FORMAT_R8G8B8_UINT, 1, VK_FORMAT_R8G8B8A8_UINT};
        case 3: return {VK_FORMAT_R8G8B8A8_UINT, 1};
        case 4: return {VK_FORMAT_R8G8_SINT, 2};
        case 5: return {VK_FORMAT_R8G8B8_SINT, 2, VK_FORMAT_R8G8B8A8_SINT};
        case 6: return {VK_FORMAT_R8G8B8A8_SINT, 2};
        case 7: return {VK_FORMAT_R8G8_UNORM, 0};
        case 8: return {VK_FORMAT_R8G8B8_UNORM, 0, VK_FORMAT_R8G8B8A8_UNORM};
        case 9: return {VK_FORMAT_R8G8B8A8_UNORM, 0};
        case 10: return {VK_FORMAT_R8G8_SNORM, 0};
        case 11: return {VK_FORMAT_R8G8B8_SNORM, 0, VK_FORMAT_R8G8B8A8_SNORM};
        case 12: return {VK_FORMAT_R8G8B8A8_SNORM, 0};
        case 13: return {VK_FORMAT_R16G16_UINT, 1};
        case 14: return {VK_FORMAT_R16G16B16_UINT, 1, VK_FORMAT_R16G16B16A16_UINT};
        case 15: return {VK_FORMAT_R16G16B16A16_UINT, 1};
        case 16: return {VK_FORMAT_R16G16_SINT, 2};
        case 17: return {VK_FORMAT_R16G16B16_SINT, 2, VK_FORMAT_R16G16B16A16_SINT};
        case 18: return {VK_FORMAT_R16G16B16A16_SINT, 2};
        case 19: return {VK_FORMAT_R16G16_UNORM, 0};
        case 20: return {VK_FORMAT_R16G16B16_UNORM, 0, VK_FORMAT_R16G16B16A16_UNORM};
        case 21: return {VK_FORMAT_R16G16B16A16_UNORM, 0};
        case 22: return {VK_FORMAT_R16G16_SNORM, 0};
        case 23: return {VK_FORMAT_R16G16B16_SNORM, 0, VK_FORMAT_R16G16B16A16_SNORM};
        case 24: return {VK_FORMAT_R16G16B16A16_SNORM, 0};
        case 25: return {VK_FORMAT_R16G16_SFLOAT, 0};
        case 26: return {VK_FORMAT_R16G16B16_SFLOAT, 0, VK_FORMAT_R16G16B16A16_SFLOAT};
        case 27: return {VK_FORMAT_R16G16B16A16_SFLOAT, 0};
        case 28: return {VK_FORMAT_R32_SFLOAT, 0};
        case 29: return {VK_FORMAT_R32G32_SFLOAT, 0};
        case 30: return {VK_FORMAT_R32G32B32_SFLOAT, 0, VK_FORMAT_R32G32B32A32_SFLOAT};
        case 31: return {VK_FORMAT_R32G32B32A32_SFLOAT, 0};
        case 32: return {VK_FORMAT_R32_SINT, 2};
        case 33: return {VK_FORMAT_R32G32_SINT, 2};
        case 34: return {VK_FORMAT_R32G32B32_SINT, 2, VK_FORMAT_R32G32B32A32_SINT};
        case 35: return {VK_FORMAT_R32G32B32A32_SINT, 2};
        case 36: return {VK_FORMAT_R32_UINT, 1};
        case 37: return {VK_FORMAT_R32G32_UINT, 1};
        case 38: return {VK_FORMAT_R32G32B32_UINT, 1, VK_FORMAT_R32G32B32A32_UINT};
        case 39: return {VK_FORMAT_R32G32B32A32_UINT, 1};
        case 40: return {VK_FORMAT_A2B10G10R10_SNORM_PACK32, 0};
        case 41: return {VK_FORMAT_A2B10G10R10_UNORM_PACK32, 0};
        case 42: return {VK_FORMAT_B8G8R8A8_UNORM, 0};  // UChar4Normalized_BGRA
        case 45: return {VK_FORMAT_R8_UINT, 1};
        case 46: return {VK_FORMAT_R8_SINT, 2};
        case 47: return {VK_FORMAT_R8_UNORM, 0};
        case 48: return {VK_FORMAT_R8_SNORM, 0};
        case 49: return {VK_FORMAT_R16_UINT, 1};
        case 50: return {VK_FORMAT_R16_SINT, 2};
        case 51: return {VK_FORMAT_R16_UNORM, 0};
        case 52: return {VK_FORMAT_R16_SNORM, 0};
        case 53: return {VK_FORMAT_R16_SFLOAT, 0};
        case 54: return {VK_FORMAT_B10G11R11_UFLOAT_PACK32, 0};  // FloatRG11B10
        case 55: return {VK_FORMAT_E5B9G9R9_UFLOAT_PACK32, 0};   // FloatRGB9E5
        default: return {};
    }
}

bool vk_vertex_format_supported(VkFormat f) {
    static std::mutex mtx;
    static std::unordered_map<int, bool> cache;
    std::lock_guard lock(mtx);
    auto it = cache.find(static_cast<int>(f));
    if (it != cache.end()) return it->second;
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(g_vk->physical_device(), f, &fp);
    const bool ok = (fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) != 0;
    cache.emplace(static_cast<int>(f), ok);
    return ok;
}

// Logs `what` once per distinct text (vertex input problems repeat for every PSO of a material).
void log_vertex_input_once(const std::string& what) {
    static std::mutex mtx;
    static std::unordered_set<std::string> seen;
    {
        std::lock_guard lock(mtx);
        if (seen.size() > 256 || !seen.insert(what).second) return;
    }
    MLR_LOGW(kTag, "Vertex input: %s", what.c_str());
}

std::string encode_vertex_input(const VertexInputState& vi) {
    // "V2:" since 0.1.16 (dynamic strides). 0.1.15 wrote "V" without them: those lines count as legacy.
    std::string s = "V2:";
    char buf[64];
    if (vi.dyn_stride_mask) {
        std::snprintf(buf, sizeof(buf), "d%x,", vi.dyn_stride_mask);
        s += buf;
    }
    for (const auto& b : vi.bindings) {
        std::snprintf(buf, sizeof(buf), "b%u.%u.%u,", b.binding, b.stride, static_cast<unsigned>(b.inputRate));
        s += buf;
    }
    for (const auto& a : vi.attrs) {
        std::snprintf(buf, sizeof(buf), "a%u.%u.%d.%u,", a.location, a.binding, static_cast<int>(a.format), a.offset);
        s += buf;
    }
    return s;
}

bool decode_vertex_input(const std::string& tok, VertexInputState& vi) {
    if (tok.rfind("V2:", 0) != 0) return false;
    size_t p = 3;
    while (p < tok.size()) {
        size_t e = tok.find(',', p);
        if (e == std::string::npos) e = tok.size();
        const std::string item = tok.substr(p, e - p);
        unsigned u0 = 0, u1 = 0, u3 = 0;
        int i2 = 0;
        if (item.empty()) return false;
        if (item[0] == 'd' && std::sscanf(item.c_str(), "d%x", &u0) == 1) {
            vi.dyn_stride_mask = g_pfn_bind_vb2 ? u0 : 0;
        } else if (item[0] == 'b' && std::sscanf(item.c_str(), "b%u.%u.%d", &u0, &u1, &i2) == 3) {
            vi.bindings.push_back({u0, u1, static_cast<VkVertexInputRate>(i2)});
        } else if (item[0] == 'a' && std::sscanf(item.c_str(), "a%u.%u.%d.%u", &u0, &u1, &i2, &u3) == 4) {
            vi.attrs.push_back({u0, u1, static_cast<VkFormat>(i2), u3});
        } else {
            return false;
        }
        p = e + 1;
    }
    return true;
}

// PSOs share VertexInputState objects (the same layout is used by many materials); they live forever.
const VertexInputState* intern_vertex_input(VertexInputState&& vi) {
    static std::mutex mtx;
    static std::unordered_map<std::string, std::unique_ptr<VertexInputState>> table;
    vi.key = encode_vertex_input(vi);
    std::lock_guard lock(mtx);
    auto& slot = table[vi.key];
    if (!slot) slot = std::make_unique<VertexInputState>(std::move(vi));
    return slot.get();
}

// Vertex input state for `vs` reading [[attribute(n)]] through descriptor `vd`. nullptr when the shader reads
// no stage-in attributes. Locations the descriptor leaves out read zeros from kZeroVertexBinding (logged).
const VertexInputState* build_vertex_input(const MlrMTLVertexDescriptor* vd, const MlrMTLFunction* vs) {
    if (!vs || !vs->vertex_input_mask) return nullptr;
    if (vd && (vd->isa != g_cls_vtx_desc || !vd->attrs || !vd->layouts)) vd = nullptr;
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(g_vk->physical_device(), &props);
    const VkPhysicalDeviceLimits& lim = props.limits;
    const char* vs_name = vs->meta.name.c_str();
    char msg[256];
    VertexInputState vi;
    uint32_t used_bufs = 0;
    bool need_zero = false;
    for (uint32_t loc = 0; loc < 32; ++loc) {
        const uint32_t bit = 1u << loc;
        if (!(vs->vertex_input_mask & bit)) continue;
        const bool is_int = (vs->vertex_input_int_mask & bit) != 0;
        const bool is_sint = (vs->vertex_input_sint_mask & bit) != 0;
        const MlrMTLVertexAttributeDesc* a = (vd && loc < kMtlMaxVertexSlots) ? vd->attrs->items[loc] : nullptr;
        VkFormat vf = VK_FORMAT_UNDEFINED;
        uint32_t binding = kZeroVertexBinding;
        uint32_t off = 0;
        if (!a || a->format == 0) {
            std::snprintf(msg, sizeof(msg), "%s reads attribute(%u) but the MTLVertexDescriptor %s; it reads zeros",
                          vs_name, loc, vd ? "does not describe it" : "is missing");
            log_vertex_input_once(msg);
        } else {
            const MtlVertexFormatInfo fi = mtl_vertex_format_info(a->format);
            if (fi.vk == VK_FORMAT_UNDEFINED) {
                std::snprintf(msg, sizeof(msg), "unknown MTLVertexFormat %llu (attribute %u of %s); it reads zeros",
                              static_cast<unsigned long long>(a->format), loc, vs_name);
                log_vertex_input_once(msg);
            } else if (vk_vertex_format_supported(fi.vk)) {
                vf = fi.vk;
            } else if (fi.wide != VK_FORMAT_UNDEFINED && vk_vertex_format_supported(fi.wide)) {
                // 3-component 8/16-bit vertex formats are optional in Vulkan: fetch 4 components, the shader
                // ignores the 4th (it extracts only the AIR component count).
                vf = fi.wide;
                std::snprintf(msg, sizeof(msg), "MTLVertexFormat %llu (VkFormat %d) has no vertex-buffer support, "
                              "fetched as VkFormat %d", static_cast<unsigned long long>(a->format),
                              static_cast<int>(fi.vk), static_cast<int>(fi.wide));
                log_vertex_input_once(msg);
            } else {
                std::snprintf(msg, sizeof(msg), "MTLVertexFormat %llu (VkFormat %d) is not a supported vertex format "
                              "(attribute %u of %s); it reads zeros", static_cast<unsigned long long>(a->format),
                              static_cast<int>(fi.vk), loc, vs_name);
                log_vertex_input_once(msg);
            }
            if (vf != VK_FORMAT_UNDEFINED && ((fi.num != 0) != is_int || (is_int && (fi.num == 2) != is_sint))) {
                std::snprintf(msg, sizeof(msg), "attribute %u of %s: MTLVertexFormat %llu numeric type differs from "
                              "the shader input (%s)", loc, vs_name, static_cast<unsigned long long>(a->format),
                              is_int ? (is_sint ? "int" : "uint") : "float");
                log_vertex_input_once(msg);
            }
            if (vf != VK_FORMAT_UNDEFINED && a->buffer_index >= kMtlMaxVertexSlots) {
                std::snprintf(msg, sizeof(msg), "attribute %u of %s: bufferIndex %llu out of range; it reads zeros",
                              loc, vs_name, static_cast<unsigned long long>(a->buffer_index));
                log_vertex_input_once(msg);
                vf = VK_FORMAT_UNDEFINED;
            }
            if (vf != VK_FORMAT_UNDEFINED && a->offset > lim.maxVertexInputAttributeOffset) {
                std::snprintf(msg, sizeof(msg), "attribute %u of %s: offset %llu > device limit %u; it reads zeros",
                              loc, vs_name, static_cast<unsigned long long>(a->offset),
                              lim.maxVertexInputAttributeOffset);
                log_vertex_input_once(msg);
                vf = VK_FORMAT_UNDEFINED;
            }
            if (vf != VK_FORMAT_UNDEFINED) {
                binding = static_cast<uint32_t>(a->buffer_index);
                off = static_cast<uint32_t>(a->offset);
            }
        }
        if (binding == kZeroVertexBinding) {
            vf = is_int ? (is_sint ? VK_FORMAT_R32G32B32A32_SINT : VK_FORMAT_R32G32B32A32_UINT)
                        : VK_FORMAT_R32G32B32A32_SFLOAT;
            off = 0;
            need_zero = true;
        } else {
            used_bufs |= 1u << binding;
        }
        vi.attrs.push_back({loc, binding, vf, off});
    }
    for (uint32_t b = 0; b < kMtlMaxVertexSlots; ++b) {
        if (!(used_bufs & (1u << b))) continue;
        const MlrMTLVertexBufferLayoutDesc* l = vd->layouts->items[b];
        uint64_t stride = l ? l->stride : 0;
        const uint64_t step = l ? l->step_function : 1;
        const uint64_t rate = l ? l->step_rate : 1;
        if (stride == UINT64_MAX) {
            // MTLBufferLayoutStrideDynamic: the stride comes with every setVertexBuffer:...attributeStride:.
            stride = 0;
            if (step != 0 && g_pfn_bind_vb2) {
                vi.dyn_stride_mask |= 1u << b;
            } else if (step != 0) {
                std::snprintf(msg, sizeof(msg), "buffer %u of %s uses MTLBufferLayoutStrideDynamic without "
                              "vkCmdBindVertexBuffers2: stride 0", b, vs_name);
                log_vertex_input_once(msg);
            }
        } else if (stride > lim.maxVertexInputBindingStride) {
            std::snprintf(msg, sizeof(msg), "buffer %u of %s: stride %llu > device limit %u", b, vs_name,
                          static_cast<unsigned long long>(stride), lim.maxVertexInputBindingStride);
            log_vertex_input_once(msg);
            stride = lim.maxVertexInputBindingStride;
        }
        VkVertexInputRate vrate = VK_VERTEX_INPUT_RATE_VERTEX;
        if (step == 0) {
            stride = 0;  // MTLVertexStepFunctionConstant: every vertex reads the first element
        } else if (step == 2) {
            vrate = VK_VERTEX_INPUT_RATE_INSTANCE;
            if (rate != 1) {
                std::snprintf(msg, sizeof(msg), "buffer %u of %s: per-instance stepRate %llu unsupported (used 1)", b,
                              vs_name, static_cast<unsigned long long>(rate));
                log_vertex_input_once(msg);
            }
        } else if (step == 4 && vs->tess_domain != 0) {
            // PerPatchControlPoint: control point (patch * N + i) is vertex (patch * N + i) of the patch-list draw
            // (metal_tess.hpp), i.e. per vertex.
        } else if (step != 1) {
            std::snprintf(msg, sizeof(msg), "buffer %u of %s: MTLVertexStepFunction %llu unsupported (per-vertex used)",
                          b, vs_name, static_cast<unsigned long long>(step));
            log_vertex_input_once(msg);
        }
        vi.bindings.push_back({b, static_cast<uint32_t>(stride), vrate});
    }
    if (need_zero) vi.bindings.push_back({kZeroVertexBinding, 0, VK_VERTEX_INPUT_RATE_VERTEX});
    return intern_vertex_input(std::move(vi));
}

// OpDecorate <id> BuiltIn Layer: the stage picks the layer / 3D slice of a layered pass (checked there).
bool spirv_writes_layer(const std::vector<uint32_t>& spirv) {
    for (size_t i = 5; i + 3 < spirv.size();) {
        const uint32_t w = spirv[i];
        const uint32_t len = w >> 16;
        if ((w & 0xffff) == 71 /* OpDecorate */ && len >= 4 && spirv[i + 2] == 11 /* BuiltIn */ &&
            spirv[i + 3] == 9 /* Layer */) {
            return true;
        }
        if ((w & 0xffff) == 72 /* OpMemberDecorate */ && len >= 5 && i + 4 < spirv.size() && spirv[i + 3] == 11 &&
            spirv[i + 4] == 9) {
            return true;
        }
        if (len == 0) break;
        i += len;
    }
    return false;
}

// A Metal Shader Converter vertex function that reads its attributes through a linked stage-in function: it calls a
// declaration named "<name>.MTL_VISIBLE_FN_REF" (the name is in the module's string table).
bool bitcode_links_stage_in(const std::vector<uint8_t>& bc) {
    static const char kRef[] = ".MTL_VISIBLE_FN_REF";
    return std::search(bc.begin(), bc.end(), kRef, kRef + sizeof(kRef) - 1) != bc.end();
}

// MTLFunction object for `f`: AIR -> SPIR-V (disk cache first) + VkShaderModule. nullptr when translation fails.
MlrMTLFunction* make_function_object(const MetallibFunction& f) {
    auto* fn_obj = objc::make_object<MlrMTLFunction>(g_cls_function);
    fn_obj->meta = f;
    if (f.stage != ShaderStage::Vertex && f.stage != ShaderStage::Fragment && f.stage != ShaderStage::Compute) {
        // A visible or intersection function of a ray tracing pipeline: there is nothing to translate on its own.
        fn_obj->rt_callable = true;
        fn_obj->air_bytes = static_cast<uint32_t>(fn_obj->meta.bitcode.size());
        set_fn_trace_tag(fn_obj);
        return fn_obj;
    }
    fn_obj->rt_kernel = f.stage == ShaderStage::Compute && rt::bitcode_traces_rays(f.bitcode);
    fn_obj->links_stage_in = f.stage == ShaderStage::Vertex && bitcode_links_stage_in(f.bitcode);
    std::string err;
    ShaderTranslateInfo tinfo;
    const auto t_tr = std::chrono::steady_clock::now();
    const bool tr_ok = translate_air_to_spirv(fn_obj->meta, fn_obj->spirv, err, &tinfo);
    g_shader_translate_ns.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now() - t_tr).count()),
                                    std::memory_order_relaxed);
    if (!tr_ok) {
        MLR_LOGE(kTag, "AIR->SPIR-V failed for '%s': %s", f.name.c_str(), err.c_str());
        objc::release_object(fn_obj);
        return nullptr;
    }
    realize_constexpr_samplers();  // slots the translation (or the cache file) named get their VkSamplers
    fn_obj->is_fallback = tinfo.fallback;
    fn_obj->is_passthrough = tinfo.passthrough;
    fn_obj->spv_cache_path = tinfo.cache_path;
    fn_obj->spv_cache_exact = !tinfo.cache_path.empty() && !tinfo.post_processed;
    fn_obj->spirv_words = static_cast<uint32_t>(fn_obj->spirv.size());
    fn_obj->air_bytes = static_cast<uint32_t>(fn_obj->meta.bitcode.size());
    set_fn_trace_tag(fn_obj);
    scan_spirv_vertex_inputs(fn_obj->spirv, fn_obj);
    fn_obj->skinned = f.stage == ShaderStage::Vertex && spirv_vs_skinned(fn_obj->spirv);
    particles::recognise(fn_obj, f);
    fn_obj->writes_layer = fn_obj->writes_layer || spirv_writes_layer(fn_obj->spirv);
    if (g_vk && g_vk->device() != VK_NULL_HANDLE) {
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = fn_obj->spirv.size() * sizeof(uint32_t);
        smci.pCode = fn_obj->spirv.data();
        if (vkCreateShaderModule(g_vk->device(), &smci, nullptr, &fn_obj->module) != VK_SUCCESS) {
            MLR_LOGE(kTag, "vkCreateShaderModule failed for '%s'", f.name.c_str());
        }
    }
    if (!fn_obj->rt_kernel) drop_fn_sources(fn_obj);
    return fn_obj;
}

void* lib_new_function_with_name(MlrMTLLibrary* lib, objc::SEL, void* nsstr_name) {
    if (!lib || !nsstr_name) return nullptr;
    // Extract UTF8String via objc_msgSend
    const char* name_c = reinterpret_cast<const char* (*)(void*, objc::SEL)>(objc::mlr_objc_msgSend)(
        nsstr_name, objc::register_selector("UTF8String"));
    if (!name_c) return nullptr;
    std::string target(name_c);

    // A one-function library answers any name, as it always has (the games are tested with it); since 2026-12-09 a
    // name that is not its function's is logged, since Metal would return nil there.
    const bool only_one = lib->parsed.functions.size() == 1;
    if (only_one && lib->parsed.functions[0].name != target) {
        static std::atomic<uint32_t> s_other{0};
        if (s_other.fetch_add(1, std::memory_order_relaxed) < 16) {
            MLR_LOGW(kTag, "Function '%s' asked of a one-function MTLLibrary whose function is '%s': that one returned "
                     "(Metal: nil)", target.c_str(), lib->parsed.functions[0].name.c_str());
        }
    }
    for (const auto& f : lib->parsed.functions) {
        if (f.name == target || only_one) {
            auto* fn_obj = make_function_object(f);
            if (!fn_obj) return nullptr;
            if (fn_obj->is_fallback && g_debug_opts.dump_all_fallback_air) {
                std::lock_guard lock(g_dump_mtx);
                dump_function_locked(fn_obj, "fallback");
            }
            return fn_obj;
        }
    }
    if (lib->parsed.functions.empty()) {
        // An empty library (MSL source this runtime does not compile): counted like those sources.
        static std::atomic<uint64_t> s_empty{0};
        const uint64_t n = s_empty.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 16 || (n & (n - 1)) == 0) {
            MLR_LOGW(kTag, "Function '%s' asked of an empty MTLLibrary (#%llu): nil", target.c_str(),
                     static_cast<unsigned long long>(n));
        }
        return nullptr;
    }
    MLR_LOGW(kTag, "Function '%s' not found in MTLLibrary", target.c_str());
    return nullptr;
}

// MTLFunctionConstantValues: the values the game sets, in order (a later value for the same index / name replaces the
// earlier one). Read by newFunctionWithName:constantValues:error: and newFunctionWithDescriptor:error:.
struct FnConstValues : objc::ObjcObject {
    std::vector<FunctionConstantValue>* vals;  // created at the first set (alloc_object zero-fills: nullptr)
};
objc::ObjcClass* g_cls_fn_consts = nullptr;

const std::vector<FunctionConstantValue>* fn_const_values_of(void* o) {
    if (!o || !g_cls_fn_consts || static_cast<objc::ObjcObject*>(o)->isa != g_cls_fn_consts) return nullptr;
    static const std::vector<FunctionConstantValue> kNone;
    const auto* v = static_cast<FnConstValues*>(o)->vals;
    return v ? v : &kNone;
}

std::string fn_const_values_text(const std::vector<FunctionConstantValue>& vals) {
    std::string s;
    for (const auto& v : vals) {
        if (!s.empty()) s += ", ";
        s += v.index != UINT32_MAX ? "#" + std::to_string(v.index) : v.name;
        s += "=";
        bool is_f = false;
        double f = 0;
        int64_t i = 0;
        const uint32_t n = function_constant_components(v.type);
        if (n == 0) s += "(type " + std::to_string(v.type) + ")";
        for (uint32_t c = 0; c < n; ++c) {
            if (c) s += "/";
            char b[32];
            if (!function_constant_component(v, c, is_f, f, i)) {
                s += "?";
            } else {
                if (is_f) std::snprintf(b, sizeof(b), "%g", f);
                else std::snprintf(b, sizeof(b), "%lld", static_cast<long long>(i));
                s += b;
            }
        }
    }
    return s.empty() ? std::string("none") : s;
}

// newFunctionWithName:constantValues:error: (and the descriptor form): the library's function specialised with the
// values (make_specialized_function): its MSL is compiled / its AIR decoded with them, as its own variant in the
// shader cache. Until 0.1.105 the values were dropped: Unity 6's shaders with [[function_constant]] did not compile
// (Songs of Conquest: 128 errors), and an AIR function saw every constant undefined. Marker
// machlator_no_function_constants: the values are dropped again (A/B).
void* lib_new_function_with_constants(MlrMTLLibrary* lib, objc::SEL sel, void* nsstr_name, void* const_values) {
    const std::vector<FunctionConstantValue>* vals = fn_const_values_of(const_values);
    if (!lib || !nsstr_name || !g_debug_opts.function_constants || (!vals && !const_values)) {
        return lib_new_function_with_name(lib, sel, nsstr_name);
    }
    if (!vals) {
        MLR_LOGW(kTag, "%s: constantValues %p is not an MTLFunctionConstantValues: the function is created without "
                 "them", sel ? sel : "?", const_values);
        return lib_new_function_with_name(lib, sel, nsstr_name);
    }
    const char* name_c = reinterpret_cast<const char* (*)(void*, objc::SEL)>(objc::mlr_objc_msgSend)(
        nsstr_name, objc::register_selector("UTF8String"));
    if (!name_c) return nullptr;
    const std::string target(name_c);
    for (const auto& f : lib->parsed.functions) {
        if (f.name != target && lib->parsed.functions.size() != 1) continue;
        MetallibFunction spec;
        make_specialized_function(f, *vals, spec);
        static std::atomic<uint64_t> s_logged{0};
        const uint64_t n = s_logged.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 64 || (n & (n - 1)) == 0) {
            MLR_LOGI(kTag, "Function '%s' specialised (#%llu, %s:%s from %s): %s", target.c_str(),
                     static_cast<unsigned long long>(n), shader_stage_tag(spec.stage), shader_hash_hex(spec, 6).c_str(),
                     shader_hash_hex(f, 6).c_str(), fn_const_values_text(*vals).c_str());
        }
        auto* fn_obj = make_function_object(spec);
        if (fn_obj && fn_obj->is_fallback && g_debug_opts.dump_all_fallback_air) {
            std::lock_guard lock(g_dump_mtx);
            dump_function_locked(fn_obj, "fallback");
        }
        return fn_obj;
    }
    return lib_new_function_with_name(lib, sel, nsstr_name);  // logs the missing function
}

// --- RenderPipelineDescriptor & RenderPipelineState ---
// The descriptor owns its attachment array and the ten attachment objects created in -init. Until 0.1.95 they were
// never released: a game that builds a descriptor per pass left eleven objects behind each time.
// An attachment holds its textures, as in Metal. Until 0.3.8 they were raw pointers: a game that released a texture between
// filling the descriptor and making the encoder handed the pass a freed object.
void rpatt_dtor(objc::ObjcObject* o) {
    auto* a = static_cast<MlrMTLRenderPassColorAttachment*>(o);
    if (a->texture) objc::release_object(a->texture);
    if (a->resolve_texture) objc::release_object(a->resolve_texture);
    a->texture = nullptr;
    a->resolve_texture = nullptr;
}
void rpatt_hold(MlrMTLRenderPassColorAttachment* a, MlrMTLTexture*& slot, MlrMTLTexture* t) {
    if (slot == t) return;
    if (t) {
        objc::retain_object(t);
        objc::set_object_dtor(a, &rpatt_dtor);
    }
    if (slot) objc::release_object(slot);
    slot = t;
}

void rpdesc_dtor(objc::ObjcObject* o) {
    auto* d = static_cast<MlrMTLRenderPassDescriptor*>(o);
    if (d->visibility_buffer) objc::release_object(static_cast<objc::ObjcObject*>(d->visibility_buffer));
    d->visibility_buffer = nullptr;
    if (d->color_attachments) {
        for (auto* a : d->color_attachments->atts) objc::release_object(a);
        objc::release_object(d->color_attachments);
    }
    objc::release_object(d->depth_attachment);
    objc::release_object(d->stencil_attachment);
}

void* rpdesc_init(MlrMTLRenderPassDescriptor* self, objc::SEL) {
    if (!construct_defaults(self)) return nullptr;
    objc::set_object_dtor(self, &rpdesc_dtor);
    self->color_attachments = alloc_with_defaults<MlrMTLRenderPassColorAttachmentArray>(g_cls_rp_color_arr);
    for (auto*& slot : self->color_attachments->atts) {
        slot = alloc_with_defaults<MlrMTLRenderPassColorAttachment>(g_cls_rp_color);
        slot->load_action = 2;
        slot->store_action = 1;
        slot->clear_color = {0.0, 0.0, 0.0, 1.0};
    }
    for (auto** ds : {&self->depth_attachment, &self->stencil_attachment}) {
        *ds = alloc_with_defaults<MlrMTLRenderPassColorAttachment>(g_cls_rp_color);
        (*ds)->load_action = 2;  // same convention as the color slots (unset = Clear)
        (*ds)->store_action = 1;
        (*ds)->clear_depth = 1.0;
        (*ds)->clear_stencil = 0;
    }
    return self;
}
void* rpdesc_color_atts(MlrMTLRenderPassDescriptor* self, objc::SEL) {
    if (self && !self->color_attachments) {
        static std::atomic<int> s_logged{0};
        if (s_logged.fetch_add(1, std::memory_order_relaxed) < 4) {
            MLR_LOGW(kTag, "-[MTLRenderPassDescriptor colorAttachments] on %p (class %s): no attachment array (the "
                     "descriptor never ran -init), called from %p", static_cast<void*>(self),
                     self->isa ? self->isa->name : "?", __builtin_return_address(0));
        }
    }
    return self ? self->color_attachments : nullptr;
}
void* rpcolor_arr_at(MlrMTLRenderPassColorAttachmentArray* self, objc::SEL, uint64_t idx) {
    if (!self || idx >= 8) {
        static std::atomic<int> s_logged{0};
        if (s_logged.fetch_add(1, std::memory_order_relaxed) < 4) {
            MLR_LOGW(kTag, "MTLRenderPassColorAttachmentDescriptorArray[%llu] on %p: nil (8 slots), called from %p",
                     static_cast<unsigned long long>(idx), static_cast<void*>(self), __builtin_return_address(0));
        }
        return nullptr;
    }
    return self->atts[idx];
}
void rpcolor_set_tex(MlrMTLRenderPassColorAttachment* self, objc::SEL, MlrMTLTexture* t) { if (self) rpatt_hold(self, self->texture, t); }
void rpcolor_set_load(MlrMTLRenderPassColorAttachment* self, objc::SEL, uint64_t la) { if (self) self->load_action = la; }
void rpcolor_set_store(MlrMTLRenderPassColorAttachment* self, objc::SEL, uint64_t sa) { if (self) self->store_action = sa; }
void rpcolor_set_clear(MlrMTLRenderPassColorAttachment* self, objc::SEL, MTLClearColor cc) { if (self) self->clear_color = cc; }
void rpatt_copy_values(MlrMTLRenderPassColorAttachment* dst, const MlrMTLRenderPassColorAttachment* src) {
    rpatt_hold(dst, dst->texture, src->texture);
    rpatt_hold(dst, dst->resolve_texture, src->resolve_texture);
    dst->load_action = src->load_action;
    dst->store_action = src->store_action;
    dst->level = src->level;
    dst->slice = src->slice;
    dst->depth_plane = src->depth_plane;
    dst->resolve_level = src->resolve_level;
    dst->resolve_slice = src->resolve_slice;
    dst->clear_color = src->clear_color;
    dst->clear_depth = src->clear_depth;
    dst->clear_stencil = src->clear_stencil;
}

void psodesc_dtor(objc::ObjcObject* o);
void* psodesc_init(MlrMTLRenderPipelineDescriptor* self, objc::SEL) {
    // Metal defaults: rasterizationEnabled=YES, sampleCount=1, writeMask=All, blend One/Zero.
    if (!construct_defaults(self)) return nullptr;
    self->color_attachments = alloc_with_defaults<MlrMTLRenderPipelineColorAttachmentArray>(g_cls_pso_color_arr);
    for (auto*& slot : self->color_attachments->atts) {
        // Metal default: MTLPixelFormatInvalid (slot unused). Until 0.1.23 every slot defaulted to BGRA8Unorm,
        // which turned depth-only PSOs into BGRA8 color PSOs.
        slot = alloc_with_defaults<MlrMTLRenderPipelineColorAttachment>(g_cls_pso_color);
        slot->pixel_format = 0;
    }
    objc::set_object_dtor(self, &psodesc_dtor);
    return self;
}
// MTLFunction lifetime: descriptors and pipeline states hold strong references, as in Metal. The engine releases
// its MTLFunctions right after building pipeline states; until 0.1.36 a compute PSO kept a raw pointer and built
// its per-threadgroup-size pipelines later from freed memory (module VK_NULL_HANDLE): every dispatch of the
// engine's ClearBufferCompute / CopyBufferCompute was dropped, so the light-list counters were never reset.
void hold_function(MlrMTLFunction*& slot, MlrMTLFunction* fn) {
    if (fn) objc::retain_object(fn);
    if (slot) objc::release_object(slot);
    slot = fn;
}
void render_pso_dtor(objc::ObjcObject* o);  // defined with the pass-format variant cache
// The descriptor owns its eight colour attachment descriptors, their array and its vertex descriptor. Until 0.1.101
// only the functions were released: every pipeline descriptor the game dropped left 9 objects plus a vertex
// descriptor's 65 behind (log 221611: 215698 MTLVertexAttributeDescriptor and as many layouts alive after two minutes,
// "ObjC objects" line).
void psodesc_dtor(objc::ObjcObject* o) {
    auto* d = static_cast<MlrMTLRenderPipelineDescriptor*>(o);
    hold_function(d->vertex_fn, nullptr);
    hold_function(d->fragment_fn, nullptr);
    for (objc::ObjcObject** slot : {&d->vertex_linked, &d->fragment_linked}) {
        if (*slot) objc::release_object(*slot);
        *slot = nullptr;
    }
    if (d->color_attachments) {
        for (auto* a : d->color_attachments->atts) {
            if (a) objc::release_object(a);
        }
        objc::release_object(d->color_attachments);
        d->color_attachments = nullptr;
    }
    if (d->vertex_desc) {
        objc::release_object(d->vertex_desc);  // vtxdesc_dtor frees its attributes and layouts
        d->vertex_desc = nullptr;
    }
}
void psodesc_set_vs(MlrMTLRenderPipelineDescriptor* d, objc::SEL, MlrMTLFunction* fn) {
    if (!d) return;
    hold_function(d->vertex_fn, (fn && fn->isa == g_cls_function) ? fn : nullptr);
    objc::set_object_dtor(d, &psodesc_dtor);
}
void psodesc_set_fs(MlrMTLRenderPipelineDescriptor* d, objc::SEL, MlrMTLFunction* fn) {
    if (!d) return;
    hold_function(d->fragment_fn, (fn && fn->isa == g_cls_function) ? fn : nullptr);
    objc::set_object_dtor(d, &psodesc_dtor);
}
void* psodesc_color_atts(MlrMTLRenderPipelineDescriptor* d, objc::SEL) { return d ? d->color_attachments : nullptr; }
void* psocolor_arr_at(MlrMTLRenderPipelineColorAttachmentArray* a, objc::SEL, uint64_t idx) {
    return (a && idx < 8) ? a->atts[idx] : nullptr;
}
void psocolor_set_fmt(MlrMTLRenderPipelineColorAttachment* c, objc::SEL, uint64_t fmt) { if (c) c->pixel_format = fmt; }

// --- MTLVertexDescriptor ---

// Fills a (calloc'd or reused) MTLVertexDescriptor with Metal defaults: every attribute Invalid/0/0, every
// layout stride 0 / PerVertex / rate 1. Sub-objects are kept when present so pointers handed out stay valid.
// A vertex descriptor owns its two arrays and their 31 + 31 items (they are handed out by -attributes / -layouts
// and live as long as the descriptor, as in Metal).
void vtxdesc_dtor(objc::ObjcObject* o) {
    auto* d = static_cast<MlrMTLVertexDescriptor*>(o);
    if (d->attrs) {
        for (auto* a : d->attrs->items) {
            if (a) objc::release_object(a);
        }
        objc::release_object(d->attrs);
        d->attrs = nullptr;
    }
    if (d->layouts) {
        for (auto* l : d->layouts->items) {
            if (l) objc::release_object(l);
        }
        objc::release_object(d->layouts);
        d->layouts = nullptr;
    }
}
MlrMTLVertexDescriptor* vtxdesc_reset(MlrMTLVertexDescriptor* d) {
    if (!d) return nullptr;
    objc::set_object_dtor(d, &vtxdesc_dtor);
    if (!d->attrs) d->attrs = alloc_with_defaults<MlrMTLVertexAttributeArray>(g_cls_vtx_attr_arr);
    if (!d->layouts) d->layouts = alloc_with_defaults<MlrMTLVertexLayoutArray>(g_cls_vtx_layout_arr);
    for (auto*& a : d->attrs->items) {
        if (!a) a = alloc_with_defaults<MlrMTLVertexAttributeDesc>(g_cls_vtx_attr);
        else construct_defaults(a);
    }
    for (auto*& l : d->layouts->items) {
        if (!l) l = alloc_with_defaults<MlrMTLVertexBufferLayoutDesc>(g_cls_vtx_layout);
        else construct_defaults(l);
    }
    return d;
}
// Objects made by a plain +alloc without -init (calloc'd) get their sub-objects on first access.
MlrMTLVertexDescriptor* vtxdesc_reset_if_empty(MlrMTLVertexDescriptor* d) {
    return (d && (!d->attrs || !d->layouts)) ? vtxdesc_reset(d) : d;
}
void* vtxdesc_init(MlrMTLVertexDescriptor* self, objc::SEL) {
    if (!self) return nullptr;
    self->attrs = nullptr;
    self->layouts = nullptr;
    return vtxdesc_reset(self);
}
void vtxdesc_copy_values(MlrMTLVertexDescriptor* dst, const MlrMTLVertexDescriptor* src) {
    vtxdesc_reset(dst);
    if (!src || src->isa != g_cls_vtx_desc) return;
    for (uint32_t i = 0; i < kMtlMaxVertexSlots; ++i) {
        if (src->attrs && src->attrs->items[i]) {
            dst->attrs->items[i]->format = src->attrs->items[i]->format;
            dst->attrs->items[i]->offset = src->attrs->items[i]->offset;
            dst->attrs->items[i]->buffer_index = src->attrs->items[i]->buffer_index;
        }
        if (src->layouts && src->layouts->items[i]) {
            dst->layouts->items[i]->stride = src->layouts->items[i]->stride;
            dst->layouts->items[i]->step_function = src->layouts->items[i]->step_function;
            dst->layouts->items[i]->step_rate = src->layouts->items[i]->step_rate;
        }
    }
}
MlrMTLVertexDescriptor* vtxdesc_new() {
    return vtxdesc_reset(static_cast<MlrMTLVertexDescriptor*>(objc::alloc_object(g_cls_vtx_desc, sizeof(MlrMTLVertexDescriptor))));
}
// MTLRenderPipelineDescriptor.vertexDescriptor: Metal returns a descriptor owned by the PSO descriptor (never nil),
// and setVertexDescriptor: copies the values (nil resets it).
void* psodesc_vertex_desc(MlrMTLRenderPipelineDescriptor* d, objc::SEL) {
    if (!d) return nullptr;
    if (!d->vertex_desc) d->vertex_desc = vtxdesc_new();
    return d->vertex_desc;
}
void psodesc_set_vertex_desc(MlrMTLRenderPipelineDescriptor* d, objc::SEL, MlrMTLVertexDescriptor* v) {
    if (!d) return;
    if (v && v->isa != g_cls_vtx_desc) {
        MLR_LOGW(kTag, "setVertexDescriptor: with a non-MTLVertexDescriptor object %p ignored", static_cast<void*>(v));
        return;
    }
    if (!d->vertex_desc) d->vertex_desc = vtxdesc_new();
    if (d->vertex_desc == v) return;
    vtxdesc_copy_values(d->vertex_desc, v);  // nil -> defaults (no attributes)
}

VkBlendFactor mtl_blend_factor_to_vk(uint64_t f) {
    switch (f) {
        case 0: return VK_BLEND_FACTOR_ZERO;
        case 1: return VK_BLEND_FACTOR_ONE;
        case 2: return VK_BLEND_FACTOR_SRC_COLOR;
        case 3: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case 4: return VK_BLEND_FACTOR_SRC_ALPHA;
        case 5: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case 6: return VK_BLEND_FACTOR_DST_COLOR;
        case 7: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case 8: return VK_BLEND_FACTOR_DST_ALPHA;
        case 9: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case 10: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        case 11: return VK_BLEND_FACTOR_CONSTANT_COLOR;
        case 12: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        case 13: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
        case 14: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
        // Dual-source blending: the fragment function's [[color(0), index(1)]] output (SPIR-V Location 0 Index 1).
        case 15:
        case 16:
        case 17:
        case 18:
            if (g_vk && g_vk->dual_src_blend_enabled()) {
                return f == 15   ? VK_BLEND_FACTOR_SRC1_COLOR
                       : f == 16 ? VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR
                       : f == 17 ? VK_BLEND_FACTOR_SRC1_ALPHA
                                 : VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
            }
            [[fallthrough]];
        default: {
            static std::atomic<uint32_t> s_warn{0};
            if (s_warn.fetch_add(1, std::memory_order_relaxed) < 8) {
                MLR_LOGW(kTag, "MTLBlendFactor %llu has no Vulkan equivalent here (dualSrcBlend=%d): blending with ONE",
                         static_cast<unsigned long long>(f), g_vk && g_vk->dual_src_blend_enabled() ? 1 : 0);
            }
            return VK_BLEND_FACTOR_ONE;
        }
    }
}

VkBlendOp mtl_blend_op_to_vk(uint64_t op) {
    switch (op) {
        case 0: return VK_BLEND_OP_ADD;
        case 1: return VK_BLEND_OP_SUBTRACT;
        case 2: return VK_BLEND_OP_REVERSE_SUBTRACT;
        case 3: return VK_BLEND_OP_MIN;
        case 4: return VK_BLEND_OP_MAX;
        default: return VK_BLEND_OP_ADD;
    }
}
