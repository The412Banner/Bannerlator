// Textures and samplers.
//
// Bindless slots, storage images and typed views, sampling operands, texture results, and the texture
// entries of the built-in function table (sample / read / write / gather / query / atomics / buffers).
// Part of the AIR -> SPIR-V lowering (class air::AirLowering, air_lower.hpp), split out of the former
// lower_air_bitcode_to_spirv function in 0.1.231 (docs/runtime-audit.md, phase 5, S16).

#include "air_lower.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>

#include "../../core/logger.hpp"

namespace machlator::gfx::metal::air {

// Bindless slot = (handle - base) & (table size - 1). The mask keeps nil (0) or stale handles inside
// the descriptor arrays (every slot holds at least a fallback descriptor), instead of indexing far
// out of bounds, which faults the GPU (VK_ERROR_DEVICE_LOST) on Adreno.
void AirLowering::emit_slot64(uint32_t dst, uint32_t handle, uint64_t base) {
    uint32_t diff = spv.alloc_id();
    spv.emit_op(130 /* OpISub */, {t_u64, diff, handle, spv.const_u64(base)});
    const uint64_t mask = base == kSmpGpuIdBase ? kBindlessSamplerSlots - 1 : kBindlessTextureSlots - 1;
    spv.emit_op(199 /* OpBitwiseAnd */, {t_u64, dst, diff, spv.const_u64(mask)});
}

// Same slot in 32-bit arithmetic: the table sizes are far below 2^32, so only the low word of the handle
// matters ((h - base) mod 2^32 has the same low bits). Adreno has no native 64-bit integer ALU; this
// turns a 64-bit sub/and/convert chain (в‰€5 ALU ops) into convert + 2 ops on every texture/sampler access.
uint32_t AirLowering::emit_slot32(uint32_t handle, uint64_t base) {
    uint32_t lo = spv.alloc_id();
    spv.emit_op(113 /* OpUConvert */, {t_u32, lo, handle});
    uint32_t diff = spv.alloc_id();
    spv.emit_op(130 /* OpISub */, {t_u32, diff, lo, spv.const_u32(static_cast<uint32_t>(base))});
    const uint64_t mask = base == kSmpGpuIdBase ? kBindlessSamplerSlots - 1 : kBindlessTextureSlots - 1;
    uint32_t dst = spv.alloc_id();
    spv.emit_op(199 /* OpBitwiseAnd */, {t_u32, dst, diff, spv.const_u32(static_cast<uint32_t>(mask))});
    return dst;  // callers add NonUniform where the index feeds a descriptor access chain
}

bool AirLowering::is_rw_tex_read_2d(const AirInst& ins, const std::string& n) {
    // 1D textures are 2D images of height 1 with the same argument layout (tex, coord, [layer,] lod, access): a
    // read_write one is read through its storage image too (until 2026-12-09 it went through OpImageFetch of the
    // sampled view, not coherent with the shader's own writes).
    if ((n.find("air.read_texture_2d") == std::string::npos && n.rfind("air.read_texture_1d", 0) != 0) ||
        ins.args.size() < 2) {
        return false;
    }
    const bool is_arr = n.find("array") != std::string::npos;
    const uint32_t lod_arg = is_arr ? 3u : 2u;
    const uint32_t acc_arg = is_arr ? 4u : 3u;
    if (ins.args.size() > lod_arg && !is_const_zero(ins.args[lod_arg])) return false;
    return (ins.args.size() > acc_arg && is_const_u32(ins.args[acc_arg], 3 /* access::read_write */)) ||
           rw_tex_vals.count(ins.args[0]) != 0;
}

bool AirLowering::is_rw_tex_read_3d(const AirInst& ins, const std::string& n) {
    if (n.rfind("air.read_texture_3d", 0) != 0 || ins.args.size() < 2) return false;
    if (ins.args.size() > 2u && !is_const_zero(ins.args[2u])) return false;
    return (ins.args.size() > 3u && is_const_u32(ins.args[3u], 3 /* access::read_write */)) ||
           rw_tex_vals.count(ins.args[0]) != 0;
}

// air.read_texture_buffer_1d(tex, coord, access): 1 = access::read, 3 = access::read_write.
bool AirLowering::is_rw_texbuf_read(const AirInst& ins) {
    if (ins.args.empty()) return false;
    if (tb_written.count(ins.args[0]) != 0) return true;
    return ins.args.size() > 2 ? !is_const_u32(ins.args[2], 1 /* access::read */) : !tb_written.empty();
}

AirLowering::Tex2DView AirLowering::tex2d_view_for(const std::string& callee) {
    if (var_tex_u && callee.find(".u.") != std::string::npos) {
        return {t_img2d_arr_u, var_tex_u, spv.type_vector(t_u32, 4), true};
    }
    if (var_tex_s && callee.find(".s.") != std::string::npos) {
        return {t_img2d_arr_s, var_tex_s, spv.type_vector(t_i32, 4), true};
    }
    return {t_img2d_arr, var_textures, 0, false};
}

// level_flag_arg / value_arg: is_level flag and level-or-bias value; grad_arg: dPdx (dPdy follows);
// offset_arg: constant offset vector; min_lod_arg: min_lod_clamp. ~0u = absent.
AirLowering::SampleLod AirLowering::sample_lod(const AirInst& in, const std::string& callee, uint32_t level_flag_arg, uint32_t value_arg, uint32_t grad_arg, uint32_t offset_arg, uint32_t min_lod_arg) {
    SampleLod r;
    auto has = [&](uint32_t a) { return a != ~0u && a < in.args.size(); };
    uint32_t mask = 0;
    std::vector<uint32_t> words;
    if (has(grad_arg) && has(grad_arg + 1)) {
        mask |= 0x4;  // Grad
        words.push_back(get_val(in.args[grad_arg]));
        words.push_back(get_val(in.args[grad_arg + 1]));
    } else {
        const int is_level = has(level_flag_arg) ? const_flag(in.args[level_flag_arg]) : 1;
        if (is_level < 0) {
            MLR_LOGW("AIR2SPV", "%s: %s with a non-constant level/bias selector: sampled at its value as a level",
                     fn.name.c_str(), callee.c_str());
        }
        const bool bias = is_level == 0;
        const bool zero = !has(value_arg) || const_is_zero(in.args[value_arg]);
        if (bias && fn.stage == ShaderStage::Fragment) {
            r.opcode = 87;  // OpImageSampleImplicitLod: hardware LOD from the quad's derivatives
            if (!zero) {
                mask |= 0x1;  // Bias
                words.push_back(as_f32(in.args[value_arg]));
            }
        } else {
            // Explicit level; bias(x) outside a fragment shader has no derivatives (Metal: LOD 0 + bias).
            mask |= 0x2;  // Lod
            words.push_back(zero ? spv.const_f32(0.0f) : as_f32(in.args[value_arg]));
        }
    }
    if (has(offset_arg) && !const_is_zero(in.args[offset_arg])) {
        if (mod.values[in.args[offset_arg]].kind == AirValue::Const) {
            mask |= 0x8;  // ConstOffset
            words.push_back(get_val(in.args[offset_arg]));
        } else {
            spv.add_capability(25 /* ImageGatherExtended */);
            mask |= 0x10;  // Offset
            words.push_back(get_val(in.args[offset_arg]));
        }
    }
    if (has(min_lod_arg) && !const_is_zero(in.args[min_lod_arg])) {
        // MinLod needs the MinLod capability (shaderResourceMinLod, not enabled on the device). Lies of P (UE4 4.27)
        // passes one in its texture-streaming samples (sample_texture_2d_grad, 148 fragment shaders): failing the
        // translation stubbed those whole materials out, while ignoring the clamp only samples a finer mip than the
        // streamer asked for (every mip level is resident here). Ignored, logged once per shader (v51).
        if (!min_lod_logged) {
            min_lod_logged = true;
            MLR_LOGI("AIR2SPV", "%s: %s min_lod_clamp ignored (no MinLod capability): a finer mip may be sampled",
                     fn.name.c_str(), callee.c_str());
        }
    }
    if (mask) {
        r.ops.push_back(mask);
        r.ops.insert(r.ops.end(), words.begin(), words.end());
    }
    return r;
}

// Stores a texture-style result (float4 carrier holding the texel bits) into the AIR call result:
// the bare vector, or a struct whose member 0 is the vector (half / int vectors converted / bitcast).
void AirLowering::pack_v4_result(const AirInst& inst, uint32_t c_v4f) {
    uint32_t ret_st = map_type(inst.explicit_type);
    if (inst.explicit_type < mod.types.size() && mod.types[inst.explicit_type].kind == AirType::Struct &&
        !mod.types[inst.explicit_type].elems.empty()) {
        const auto& st = mod.types[inst.explicit_type];
        std::vector<uint32_t> fields{ret_st, spv.alloc_id()};
        fields.push_back(0);
        for (size_t mi = 0; mi < st.elems.size(); ++mi) {
            uint32_t m_spv = map_type(st.elems[mi]);
            uint32_t mv = 0;
            if (mi == 0) {
                mv = c_v4f;
                const auto& m0t = mod.types[st.elems[0]];
                if (m_spv != t_v4f32 && m0t.kind == AirType::Vector && !m0t.elems.empty() &&
                    m0t.elems[0] < mod.types.size()) {
                    mv = spv.alloc_id();
                    spv.emit_op(mod.types[m0t.elems[0]].kind == AirType::Half ? 115 /* OpFConvert */ : 124 /* OpBitcast */,
                                {m_spv, mv, c_v4f});
                } else if (m_spv != t_v4f32) {
                    mv = spv.const_null(m_spv);
                }
                fields[2] = mv;
            } else {
                fields.push_back(spv.const_null(m_spv));
            }
        }
        spv.emit_op(80 /* OpCompositeConstruct */, fields);
        mod.values[inst.val_idx].spv_id = fields[1];
        mod.values[inst.val_idx].spv_type = ret_st;
        return;
    }
    uint32_t out = c_v4f;
    if (ret_st != t_v4f32 && inst.explicit_type < mod.types.size()) {
        const auto& t = mod.types[inst.explicit_type];
        out = spv.alloc_id();
        const bool half = t.kind == AirType::Vector && !t.elems.empty() && t.elems[0] < mod.types.size() &&
                          mod.types[t.elems[0]].kind == AirType::Half;
        spv.emit_op(half ? 115 /* OpFConvert */ : 124 /* OpBitcast */, {ret_st, out, c_v4f});
    }
    mod.values[inst.val_idx].spv_id = out;
    mod.values[inst.val_idx].spv_type = ret_st;
}

// air.sample_texture_3d, air.sample_texture_cube, air.read_texture_3d
bool AirLowering::call_sample_texture_3d_cube(const AirInst& inst, const std::string& cname) {
    if (!(((cname.rfind("air.sample_texture_3d", 0) == 0 && var_tex3d && inst.args.size() >= 3) ||
        (cname.rfind("air.sample_texture_cube", 0) == 0 && var_texcube && inst.args.size() >= 3) ||
        (cname.rfind("air.read_texture_3d", 0) == 0 &&
        (var_tex3d || var_simg3d_f || var_simg3d_u || var_simg3d_s) && inst.args.size() >= 2)))) {
        return false;
    }
    // sample_texture_3d:         (tex, smp, float3 coord, ...)            -> binding 3, Lod 0
    // sample_texture_cube[_array]: (tex, smp, float3 dir, [uint layer,] ...) -> binding 4, Lod 0
    // read_texture_3d:           (tex, uint3 coord, uint lod, ...)         -> binding 3 (or 5 for RW)
    const bool is_read = cname.rfind("air.read_texture_3d", 0) == 0;
    const bool is_rw_3d = is_read && is_rw_tex_read_3d(inst, cname);
    const bool is_cube = cname.rfind("air.sample_texture_cube", 0) == 0;
    const bool is_cube_arr = cname.rfind("air.sample_texture_cube_array", 0) == 0;
    auto slot_of = [&](uint32_t handle, uint64_t base) {
        uint32_t id32 = emit_slot32(handle, base);
        spv.add_decorate(id32, kSpvDecNonUniform);
        return id32;
    };
    auto to_f32 = [&](uint32_t air_val) -> uint32_t {
        uint32_t vt = mod.values[air_val].type_id;
        uint32_t v = get_val(air_val);
        if (vt >= mod.types.size()) return spv.const_f32(0.0f);
        if (mod.types[vt].kind == AirType::Float) return v;
        uint32_t r = spv.alloc_id();
        if (mod.types[vt].kind == AirType::Half) {
            spv.emit_op(115 /* OpFConvert */, {t_f32, r, v});
        } else if (mod.types[vt].kind == AirType::Int) {
            spv.emit_op(112 /* OpConvertUToF */, {t_f32, r, v});
        } else {
            return spv.const_f32(0.0f);
        }
        return r;
    };
    const bool is_sint3 = cname.find(".s.") != std::string::npos;
    const bool is_uint3 = cname.find(".u.") != std::string::npos;
    // Integer textures go through a view of their binding with the integer texel type (a float one is undefined for
    // them), as the 2D reads do; the texel is bitcast into the float carrier.
    const uint32_t int_k = is_sint3 ? 1u : 0u;
    const bool int_view = !is_rw_3d && (is_sint3 || is_uint3) && (is_cube ? var_texcube_i[int_k] : var_tex3d_i[int_k]) != 0;
    const uint32_t img_t = is_rw_3d ? (is_sint3 ? t_simg3d_s : (is_uint3 ? t_simg3d_u : t_simg3d_f))
                           : int_view ? (is_cube ? t_imgcube_i[int_k] : t_img3d_i[int_k])
                                      : (is_cube ? t_imgcube : t_img3d);
    const uint32_t img_var = is_rw_3d ? (is_sint3 ? var_simg3d_s : (is_uint3 ? var_simg3d_u : var_simg3d_f))
                             : int_view ? (is_cube ? var_texcube_i[int_k] : var_tex3d_i[int_k])
                                        : (is_cube ? var_texcube : var_tex3d);
    const uint32_t texel_t = int_view ? spv.type_vector(is_sint3 ? t_i32 : t_u32, 4) : t_v4f32;
    uint32_t tid32 = slot_of(get_val(inst.args[0]), kTexGpuIdBase);
    uint32_t tex_ptr = spv.alloc_id();
    spv.emit_op(65, {spv.type_pointer(kSpvStorageUniformConstant, img_t), tex_ptr, img_var, tid32});
    spv.add_decorate(tex_ptr, kSpvDecNonUniform);
    uint32_t tex_obj = spv.alloc_id();
    spv.emit_op(61, {img_t, tex_obj, tex_ptr});
    spv.add_decorate(tex_obj, kSpvDecNonUniform);
    uint32_t col = spv.alloc_id();
    if (is_rw_3d) {
        uint32_t xyz = get_val(inst.args[1]);
        if (is_sint3 || is_uint3) {
            uint32_t icol = spv.alloc_id();
            uint32_t iv_t = spv.type_vector(is_sint3 ? t_i32 : t_u32, 4);
            spv.emit_op(98 /* OpImageRead */, {iv_t, icol, tex_obj, xyz});
            spv.emit_op(124 /* OpBitcast */, {t_v4f32, col, icol});
        } else {
            spv.emit_op(98 /* OpImageRead */, {t_v4f32, col, tex_obj, xyz});
        }
    } else if (is_read) {
        uint32_t xyz = get_val(inst.args[1]);
        uint32_t lod = spv.const_u32(0);
        if (inst.args.size() > 2) {
            uint32_t lt = mod.values[inst.args[2]].type_id;
            if (lt < mod.types.size() && mod.types[lt].kind == AirType::Int) {
                lod = get_val(inst.args[2]);
            }
        }
        const uint32_t raw = int_view ? spv.alloc_id() : col;
        spv.emit_op(95 /* OpImageFetch */, {texel_t, raw, tex_obj, xyz, 0x2 /* Lod */, lod});
        if (int_view) spv.emit_op(124 /* OpBitcast */, {t_v4f32, col, raw});
    } else {
        uint32_t sid32 = slot_of(get_val(inst.args[1]), kSmpGpuIdBase);
        uint32_t smp_ptr = spv.alloc_id();
        spv.emit_op(65, {spv.type_pointer(kSpvStorageUniformConstant, t_sampler), smp_ptr, var_samplers, sid32});
        spv.add_decorate(smp_ptr, kSpvDecNonUniform);
        uint32_t smp_obj = spv.alloc_id();
        spv.emit_op(61, {t_sampler, smp_obj, smp_ptr});
        spv.add_decorate(smp_obj, kSpvDecNonUniform);
        uint32_t si = spv.alloc_id();
        spv.emit_op(86 /* OpSampledImage */, {int_view ? spv.type_sampled_image(img_t) : is_cube ? t_sampled_imgcube : t_sampled_img3d, si,
                                                    tex_obj, smp_obj});
        spv.add_decorate(si, kSpvDecNonUniform);
        uint32_t coord = get_val(inst.args[2]);
        uint32_t c[3];
        for (uint32_t k = 0; k < 3; ++k) {
            c[k] = spv.alloc_id();
            spv.emit_op(81 /* OpCompositeExtract */, {t_f32, c[k], coord, k});
        }
        uint32_t coord_v = spv.alloc_id();
        if (is_cube) {
            uint32_t layer = (is_cube_arr && inst.args.size() > 3) ? to_f32(inst.args[3]) : spv.const_f32(0.0f);
            spv.emit_op(80 /* OpCompositeConstruct */, {t_v4f32, coord_v, c[0], c[1], c[2], layer});
        } else {
            spv.emit_op(80 /* OpCompositeConstruct */, {t_v3f32, coord_v, c[0], c[1], c[2]});
        }
        // 3d: (.., float3, i1, int3 offset, i1 is_level, float, float min_lod, i32);
        // cube_array: (.., float3, layer, i1 is_level, float, float min_lod, i32); cube: no layer.
        // cube_grad / cube_array_grad: (.., float3, [layer,] float3 dPdx, float3 dPdy, float min_lod, i32).
        // 3d_grad: (.., float3, float3 dPdx, float3 dPdy, float min_lod, i1, int3 offset, i32), like 2d_grad; the
        // form without min_lod (.., dPdy, i1, int3 offset, i32) is kept for an i1 right after dPdy. Until v0.1.71 the
        // min_lod form was read as the short one, so the i1 became a ConstOffset (invalid SPIR-V, Palworld global fs
        // Main_00000b28_4c795b4d).
        const bool is_grad_3d = !is_cube && cname.rfind("air.sample_texture_3d_grad", 0) == 0;
        bool grad3d_min_lod = false;
        if (is_grad_3d && inst.args.size() > 5) {
            const uint32_t a5 = inst.args[5];
            const uint32_t t5 = a5 < mod.values.size() ? mod.values[a5].type_id : ~0u;
            grad3d_min_lod = t5 < mod.types.size() && mod.types[t5].kind == AirType::Float;
        }
        const uint32_t lf = is_cube ? (is_cube_arr ? 4u : 3u) : 5u;
        const bool is_grad_cube = is_cube && cname.rfind(is_cube_arr ? "air.sample_texture_cube_array_grad"
                                                                     : "air.sample_texture_cube_grad", 0) == 0;
        SampleLod sl = is_grad_cube ? sample_lod(inst, cname, ~0u, ~0u, lf, ~0u, lf + 2)
                     : is_grad_3d ? (grad3d_min_lod ? sample_lod(inst, cname, ~0u, ~0u, 3u, 7u, 5u)
                                                    : sample_lod(inst, cname, ~0u, ~0u, 3u, 6u, ~0u))
                                  : sample_lod(inst, cname, lf, lf + 1, ~0u, is_cube ? ~0u : 4u, lf + 2);
        if (sl.min_lod) {
            fail_reason = "min_lod_clamp is not translated: " + cname;
            return true;
        }
        const uint32_t raw = int_view ? spv.alloc_id() : col;
        std::vector<uint32_t> sop{texel_t, raw, si, coord_v};
        sop.insert(sop.end(), sl.ops.begin(), sl.ops.end());
        spv.emit_op(sl.opcode, sop);
        if (int_view) spv.emit_op(124 /* OpBitcast */, {t_v4f32, col, raw});
    }
    uint32_t ret_st = map_type(inst.explicit_type);
    if (inst.explicit_type < mod.types.size() && mod.types[inst.explicit_type].kind == AirType::Struct) {
        const auto& st = mod.types[inst.explicit_type];
        std::vector<uint32_t> fields{ret_st, spv.alloc_id()};
        for (size_t mi = 0; mi < st.elems.size(); ++mi) {
            uint32_t m_air = st.elems[mi];
            uint32_t m_spv = map_type(m_air);
            uint32_t m_val = spv.const_null(m_spv);
            if (mi == 0) {
                m_val = col;
                if (m_spv != t_v4f32 && m_air < mod.types.size()) {
                    const auto& mt = mod.types[m_air];
                    if (mt.kind == AirType::Vector && !mt.elems.empty() && mt.elems[0] < mod.types.size() &&
                        mod.types[mt.elems[0]].kind == AirType::Half) {
                        m_val = spv.alloc_id();
                        spv.emit_op(115 /* OpFConvert */, {m_spv, m_val, col});
                    } else if (mt.kind == AirType::Vector && !mt.elems.empty() && mt.elems[0] < mod.types.size() &&
                               mod.types[mt.elems[0]].kind == AirType::Int) {
                        m_val = spv.alloc_id();
                        spv.emit_op(124 /* OpBitcast */, {m_spv, m_val, col});
                    } else {
                        m_val = spv.const_null(m_spv);
                    }
                }
            }
            fields.push_back(m_val);
        }
        uint32_t pack = fields[1];
        spv.emit_op(80 /* OpCompositeConstruct */, fields);
        mod.values[inst.val_idx].spv_id = pack;
        mod.values[inst.val_idx].spv_type = ret_st;
    } else {
        set_tex_vector_result(inst, col);
    }
    return true;
}

// air.sample_compare_depth_2d
bool AirLowering::call_sample_compare_depth(const AirInst& inst, const std::string& cname) {
    if (!(cname.rfind("air.sample_compare_depth_2d", 0) == 0 && inst.args.size() >= 5 &&
        var_tex_depth != 0)) {
        return false;
    }
    // (depth tex, smp, [i32 0,] float2 coord, [uint layer,] float ref, ...) -> float.
    // Depth=1 image from binding 6 + compare sampler from binding 7, sampled with an explicit Lod 0. The game's calls
    // all pass explicit level 0, offset 0. Until cache v45 this was Grad (0,0),(0,0) (what glslc emits for
    // textureGrad(sampler2DArrayShadow): GLSL has no textureLod for that sampler type, SPIR-V and Vulkan do); on ir3 a
    // gradient sample is a separate, slower instruction, and the shadow PCF loops repeat it per tap
    // (docs/runtime-audit.md, S11). Same texel: a zero gradient gives lambda -inf, Lod 0 gives 0, both clamp to the
    // sampler's minLod and both pick the magnification filter; the compare twins have mipLodBias 0
    // (metal_runtime_setup_register.inl), which a zero gradient ignored and an explicit Lod would not.
    const bool is_arr = cname.rfind("air.sample_compare_depth_2d_array", 0) == 0;
    auto kind_of = [&](uint32_t air_val) -> int {
        uint32_t vt = mod.values[air_val].type_id;
        return vt < mod.types.size() ? static_cast<int>(mod.types[vt].kind) : -1;
    };
    size_t ci = 2;
    while (ci < inst.args.size() && kind_of(inst.args[ci]) != static_cast<int>(AirType::Vector)) ++ci;
    size_t li = ci + 1;
    size_t ri = is_arr ? ci + 2 : ci + 1;
    // After the reference: (i1, int2 offset, i1 is_level, float level_or_bias, float min_lod, i32).
    // Up to 0.2.43 only level 0 without an offset was translated and anything else failed the translation (the shader
    // became a stub): Resident Evil Village's PS_Forward / PS_PrimitiveMesh, 1603 fragment shaders whose shadow taps
    // carry a constant offset. Now through sample_lod, like the colour samples: an offset (ConstOffset, or Offset when
    // not constant), an explicit level, a bias (fragment shaders: DrefImplicitLod + Bias; elsewhere the level), and a
    // min_lod clamp ignored as there. Level 0 without an offset gives the same words as before (Lod 0.0).
    SampleLod dref_lod;
    dref_lod.opcode = 88;
    dref_lod.ops = {0x2 /* Lod */, spv.const_f32(0.0f)};
    if (ri + 5 < inst.args.size()) {
        dref_lod = sample_lod(inst, cname, static_cast<uint32_t>(ri + 3), static_cast<uint32_t>(ri + 4), ~0u,
                              static_cast<uint32_t>(ri + 2), static_cast<uint32_t>(ri + 5));
    }
    // sample_lod's opcodes are the colour ones: 87 ImplicitLod -> 89 DrefImplicitLod, 88 ExplicitLod -> 90.
    const uint32_t dref_op = dref_lod.opcode == 87 ? 89u : 90u;
    if (ri < inst.args.size() && kind_of(inst.args[ri]) == static_cast<int>(AirType::Float)) {
        uint32_t tex_h = get_val(inst.args[0]);
        uint32_t smp_h = get_val(inst.args[1]);
        uint32_t tid32 = emit_slot32(tex_h, kTexGpuIdBase);
        spv.add_decorate(tid32, kSpvDecNonUniform);
        uint32_t sid32 = emit_slot32(smp_h, kSmpGpuIdBase);
        spv.add_decorate(sid32, kSpvDecNonUniform);
        uint32_t tex_ptr = spv.alloc_id();
        spv.emit_op(65, {spv.type_pointer(kSpvStorageUniformConstant, t_img2d_arr_depth), tex_ptr,
                         var_tex_depth, tid32});
        spv.add_decorate(tex_ptr, kSpvDecNonUniform);
        uint32_t tex_obj = spv.alloc_id();
        spv.emit_op(61, {t_img2d_arr_depth, tex_obj, tex_ptr});
        spv.add_decorate(tex_obj, kSpvDecNonUniform);
        uint32_t smp_ptr = spv.alloc_id();
        spv.emit_op(65, {spv.type_pointer(kSpvStorageUniformConstant, t_sampler), smp_ptr, var_cmp_samplers,
                         sid32});
        spv.add_decorate(smp_ptr, kSpvDecNonUniform);
        uint32_t smp_obj = spv.alloc_id();
        spv.emit_op(61, {t_sampler, smp_obj, smp_ptr});
        spv.add_decorate(smp_obj, kSpvDecNonUniform);
        uint32_t si = spv.alloc_id();
        spv.emit_op(86 /* OpSampledImage */, {t_sampled_img_depth, si, tex_obj, smp_obj});
        spv.add_decorate(si, kSpvDecNonUniform);
        uint32_t uv = get_val(inst.args[ci]);
        uint32_t u0 = spv.alloc_id(), v0 = spv.alloc_id();
        spv.emit_op(81, {t_f32, u0, uv, 0});
        spv.emit_op(81, {t_f32, v0, uv, 1});
        uint32_t w0 = spv.const_f32(0.0f);
        if (is_arr && kind_of(inst.args[li]) == static_cast<int>(AirType::Int)) {
            w0 = spv.alloc_id();
            spv.emit_op(112 /* OpConvertUToF */, {t_f32, w0, get_val(inst.args[li])});
        }
        uint32_t uvw = spv.alloc_id();
        spv.emit_op(80 /* OpCompositeConstruct */, {t_v3f32, uvw, u0, v0, w0});
        uint32_t res = spv.alloc_id();
        std::vector<uint32_t> dop{t_f32, res, si, uvw, get_val(inst.args[ri])};
        dop.insert(dop.end(), dref_lod.ops.begin(), dref_lod.ops.end());
        spv.emit_op(dref_op /* OpImageSampleDref{Implicit,Explicit}Lod */, dop);
        if (inst.explicit_type < mod.types.size() && mod.types[inst.explicit_type].kind == AirType::Struct) {
            // { float value, <residency/extra fields> }
            const auto& st = mod.types[inst.explicit_type];
            uint32_t ret_st = map_type(inst.explicit_type);
            std::vector<uint32_t> fields{ret_st, spv.alloc_id()};
            for (size_t mi = 0; mi < st.elems.size(); ++mi) {
                uint32_t m_spv = map_type(st.elems[mi]);
                uint32_t m_val = spv.const_null(m_spv);
                if (mi == 0) {
                    if (m_spv == t_f32) {
                        m_val = res;
                    } else if (st.elems[0] < mod.types.size() && mod.types[st.elems[0]].kind == AirType::Half) {
                        m_val = spv.alloc_id();
                        spv.emit_op(115 /* OpFConvert */, {m_spv, m_val, res});
                    }
                }
                fields.push_back(m_val);
            }
            spv.emit_op(80 /* OpCompositeConstruct */, fields);
            mod.values[inst.val_idx].spv_id = fields[1];
            mod.values[inst.val_idx].spv_type = ret_st;
        } else {
            mod.values[inst.val_idx].spv_id = res;
            mod.values[inst.val_idx].spv_type = t_f32;
        }
    } else {
        fail_reason = "Unsupported sample_compare_depth argument layout: " + cname;
        return true;
    }
    return true;
}

// air.gather_compare_depth_2d.f32, air.gather_compare_depth_2d_array.f32 (Civilization VI's MSL, HLSL gather4_c):
// (depth tex, smp, [i32,] float2 coord, [uint layer,] float ref, i1, int2 offset, i32) -> float4, the comparison
// results of the four texels in the gather order (the same in Metal and Vulkan). Depth=1 view of binding 6 and
// compare sampler of binding 7, like the compare sample above.
bool AirLowering::call_gather_compare_depth(const AirInst& inst, const std::string& cname) {
    if (!(cname.rfind("air.gather_compare_depth_2d", 0) == 0 && var_tex_depth != 0 && inst.val_idx != ~0u)) return false;
    const bool is_arr = cname.rfind("air.gather_compare_depth_2d_array", 0) == 0;
    auto kind_of = [&](size_t a) -> int {
        const uint32_t vt = a < inst.args.size() ? mod.values[inst.args[a]].type_id : ~0u;
        return vt < mod.types.size() ? static_cast<int>(mod.types[vt].kind) : -1;
    };
    size_t ci = 2;
    while (ci < inst.args.size() && kind_of(ci) != static_cast<int>(AirType::Vector)) ++ci;
    const size_t ri = ci + (is_arr ? 2 : 1), oi = ri + 2;
    if (kind_of(ri) != static_cast<int>(AirType::Float) || kind_of(oi) != static_cast<int>(AirType::Vector) ||
        (is_arr && kind_of(ci + 1) != static_cast<int>(AirType::Int))) {
        fail_reason = "Unsupported gather_compare_depth argument layout: " + cname;
        return true;
    }
    const uint32_t tid32 = emit_slot32(get_val(inst.args[0]), kTexGpuIdBase);
    spv.add_decorate(tid32, kSpvDecNonUniform);
    const uint32_t sid32 = emit_slot32(get_val(inst.args[1]), kSmpGpuIdBase);
    spv.add_decorate(sid32, kSpvDecNonUniform);
    const uint32_t tex_ptr = spv.alloc_id();
    spv.emit_op(65, {spv.type_pointer(kSpvStorageUniformConstant, t_img2d_arr_depth), tex_ptr, var_tex_depth, tid32});
    spv.add_decorate(tex_ptr, kSpvDecNonUniform);
    const uint32_t tex_obj = spv.alloc_id();
    spv.emit_op(61, {t_img2d_arr_depth, tex_obj, tex_ptr});
    spv.add_decorate(tex_obj, kSpvDecNonUniform);
    const uint32_t smp_ptr = spv.alloc_id();
    spv.emit_op(65, {spv.type_pointer(kSpvStorageUniformConstant, t_sampler), smp_ptr, var_cmp_samplers, sid32});
    spv.add_decorate(smp_ptr, kSpvDecNonUniform);
    const uint32_t smp_obj = spv.alloc_id();
    spv.emit_op(61, {t_sampler, smp_obj, smp_ptr});
    spv.add_decorate(smp_obj, kSpvDecNonUniform);
    const uint32_t si = spv.alloc_id();
    spv.emit_op(86 /* OpSampledImage */, {t_sampled_img_depth, si, tex_obj, smp_obj});
    spv.add_decorate(si, kSpvDecNonUniform);
    const uint32_t uv = get_val(inst.args[ci]);
    const uint32_t u0 = spv.alloc_id(), v0 = spv.alloc_id();
    spv.emit_op(81 /* OpCompositeExtract */, {t_f32, u0, uv, 0});
    spv.emit_op(81, {t_f32, v0, uv, 1});
    uint32_t w0 = spv.const_f32(0.0f);
    if (is_arr) {
        w0 = spv.alloc_id();
        spv.emit_op(112 /* OpConvertUToF */, {t_f32, w0, get_val(inst.args[ci + 1])});
    }
    const uint32_t uvw = spv.alloc_id();
    spv.emit_op(80 /* OpCompositeConstruct */, {t_v3f32, uvw, u0, v0, w0});
    const uint32_t col = spv.alloc_id();
    std::vector<uint32_t> op{t_v4f32, col, si, uvw, get_val(inst.args[ri])};
    if (!const_is_zero(inst.args[oi])) {
        const bool const_off = mod.values[inst.args[oi]].kind == AirValue::Const;
        if (!const_off) spv.add_capability(25 /* ImageGatherExtended */);
        op.push_back(const_off ? 0x8u /* ConstOffset */ : 0x10u /* Offset */);
        op.push_back(get_val(inst.args[oi]));
    }
    spv.emit_op(97 /* OpImageDrefGather */, op);
    pack_v4_result(inst, col);
    return true;
}

// air.sample_depth_cube.f32 (25 calls in the global metallib, one form): (depthcube tex, smp, i32 1, float3 dir,
// i1 is_level = true, float level, i32 0) -> float. The cube-array view of binding 4 read as a colour image, red
// channel (the depth), at the given level.
bool AirLowering::call_sample_depth_cube(const AirInst& inst, const std::string& cname) {
    if (!(cname.rfind("air.sample_depth_cube.", 0) == 0 && var_texcube != 0 && inst.val_idx != ~0u)) return false;
    size_t di = 2;
    while (di < inst.args.size()) {
        const uint32_t vt = mod.values[inst.args[di]].type_id;
        if (vt < mod.types.size() && mod.types[vt].kind == AirType::Vector) break;
        ++di;
    }
    if (di + 2 >= inst.args.size() || const_flag(inst.args[di + 1]) != 1) {
        fail_reason = "Unsupported sample_depth_cube form (bias or argument layout): " + cname;
        return true;
    }
    uint32_t tid32 = emit_slot32(get_val(inst.args[0]), kTexGpuIdBase);
    spv.add_decorate(tid32, kSpvDecNonUniform);
    uint32_t sid32 = emit_slot32(get_val(inst.args[1]), kSmpGpuIdBase);
    spv.add_decorate(sid32, kSpvDecNonUniform);
    uint32_t tex_ptr = spv.alloc_id();
    spv.emit_op(65, {spv.type_pointer(kSpvStorageUniformConstant, t_imgcube), tex_ptr, var_texcube, tid32});
    spv.add_decorate(tex_ptr, kSpvDecNonUniform);
    uint32_t tex_obj = spv.alloc_id();
    spv.emit_op(61, {t_imgcube, tex_obj, tex_ptr});
    spv.add_decorate(tex_obj, kSpvDecNonUniform);
    uint32_t smp_ptr = spv.alloc_id();
    spv.emit_op(65, {spv.type_pointer(kSpvStorageUniformConstant, t_sampler), smp_ptr, var_samplers, sid32});
    spv.add_decorate(smp_ptr, kSpvDecNonUniform);
    uint32_t smp_obj = spv.alloc_id();
    spv.emit_op(61, {t_sampler, smp_obj, smp_ptr});
    spv.add_decorate(smp_obj, kSpvDecNonUniform);
    uint32_t si = spv.alloc_id();
    spv.emit_op(86 /* OpSampledImage */, {t_sampled_imgcube, si, tex_obj, smp_obj});
    spv.add_decorate(si, kSpvDecNonUniform);
    const uint32_t dir = get_val(inst.args[di]);
    uint32_t c[3];
    for (uint32_t k = 0; k < 3; ++k) {
        c[k] = spv.alloc_id();
        spv.emit_op(81 /* OpCompositeExtract */, {t_f32, c[k], dir, k});
    }
    uint32_t coord = spv.alloc_id();
    spv.emit_op(80 /* OpCompositeConstruct */, {t_v4f32, coord, c[0], c[1], c[2], spv.const_f32(0.0f)});
    uint32_t col = spv.alloc_id();
    spv.emit_op(88 /* OpImageSampleExplicitLod */, {t_v4f32, col, si, coord, 0x2 /* Lod */, get_val(inst.args[di + 2])});
    set_tex_vector_result(inst, col);
    return true;
}

// air.sample_compare_depth_cube.f32 (Lies of P / UE4 shadow cube maps, 152 calls in the global metallib, all
// one form): (depthcube tex, smp, i32 1, float3 dir, float ref, i1 is_level = true, float level = 0, i32 0).
// Cube-array view of binding 4 as a Depth=1 image, compare sampler of binding 7, layer 0, explicit Lod 0 (as the
// 2D compare above). Any other level / bias form fails the translation.
// air.sample_compare_depth_cube_array.f32 (UE5 point / rect light shadows: MainOnePassPointLightPS, InjectMainPS; 131
// RoboCop shaders were stubs up to 0.4.7): the same with a uint layer after the direction,
// (tex, smp, i32 1, float3 dir, uint layer, float ref, i1 is_level, float level, [float min_lod,] i32), the layer
// going into the fourth coordinate of the cube-array view.
bool AirLowering::call_sample_compare_depth_cube(const AirInst& inst, const std::string& cname) {
    const bool is_arr = cname.rfind("air.sample_compare_depth_cube_array.", 0) == 0;
    if (!((is_arr || cname.rfind("air.sample_compare_depth_cube.", 0) == 0) && var_texcube_depth != 0)) return false;
    auto kind_of = [&](uint32_t air_val) -> int {
        uint32_t vt = mod.values[air_val].type_id;
        return vt < mod.types.size() ? static_cast<int>(mod.types[vt].kind) : -1;
    };
    size_t di = 2;
    while (di < inst.args.size() && kind_of(inst.args[di]) != static_cast<int>(AirType::Vector)) ++di;
    const size_t li = di + 1;
    const size_t ri = is_arr ? di + 2 : di + 1;
    if (ri >= inst.args.size() || kind_of(inst.args[ri]) != static_cast<int>(AirType::Float) ||
        (is_arr && kind_of(inst.args[li]) != static_cast<int>(AirType::Int))) {
        fail_reason = "Unsupported sample_compare_depth_cube argument layout: " + cname;
        return true;
    }
    if (ri + 2 < inst.args.size() && !(const_flag(inst.args[ri + 1]) == 1 && const_is_zero(inst.args[ri + 2]))) {
        fail_reason = "sample_compare_depth_cube with a bias or a level above 0: " + cname;
        return true;
    }
    uint32_t tid32 = emit_slot32(get_val(inst.args[0]), kTexGpuIdBase);
    spv.add_decorate(tid32, kSpvDecNonUniform);
    uint32_t sid32 = emit_slot32(get_val(inst.args[1]), kSmpGpuIdBase);
    spv.add_decorate(sid32, kSpvDecNonUniform);
    uint32_t tex_ptr = spv.alloc_id();
    spv.emit_op(65, {spv.type_pointer(kSpvStorageUniformConstant, t_imgcube_depth), tex_ptr, var_texcube_depth, tid32});
    spv.add_decorate(tex_ptr, kSpvDecNonUniform);
    uint32_t tex_obj = spv.alloc_id();
    spv.emit_op(61, {t_imgcube_depth, tex_obj, tex_ptr});
    spv.add_decorate(tex_obj, kSpvDecNonUniform);
    uint32_t smp_ptr = spv.alloc_id();
    spv.emit_op(65, {spv.type_pointer(kSpvStorageUniformConstant, t_sampler), smp_ptr, var_cmp_samplers, sid32});
    spv.add_decorate(smp_ptr, kSpvDecNonUniform);
    uint32_t smp_obj = spv.alloc_id();
    spv.emit_op(61, {t_sampler, smp_obj, smp_ptr});
    spv.add_decorate(smp_obj, kSpvDecNonUniform);
    uint32_t si = spv.alloc_id();
    spv.emit_op(86 /* OpSampledImage */, {t_sampled_imgcube_depth, si, tex_obj, smp_obj});
    spv.add_decorate(si, kSpvDecNonUniform);
    const uint32_t dir = get_val(inst.args[di]);
    uint32_t c[3];
    for (uint32_t k = 0; k < 3; ++k) {
        c[k] = spv.alloc_id();
        spv.emit_op(81 /* OpCompositeExtract */, {t_f32, c[k], dir, k});
    }
    uint32_t layer_f = spv.const_f32(0.0f);
    if (is_arr) {
        uint32_t lu = get_val(inst.args[li]);
        const uint32_t lt = mod.values[inst.args[li]].spv_type;
        if (lt != 0 && lt != t_u32) {
            uint32_t l32 = spv.alloc_id();
            spv.emit_op(113 /* OpUConvert */, {t_u32, l32, lu});
            lu = l32;
        }
        layer_f = spv.alloc_id();
        spv.emit_op(112 /* OpConvertUToF */, {t_f32, layer_f, lu});
    }
    uint32_t coord = spv.alloc_id();
    spv.emit_op(80 /* OpCompositeConstruct */, {t_v4f32, coord, c[0], c[1], c[2], layer_f});
    uint32_t res = spv.alloc_id();
    spv.emit_op(90 /* OpImageSampleDrefExplicitLod */,
                {t_f32, res, si, coord, get_val(inst.args[ri]), 0x2 /* Lod */, spv.const_f32(0.0f)});
    if (inst.explicit_type < mod.types.size() && mod.types[inst.explicit_type].kind == AirType::Struct) {
        const auto& st = mod.types[inst.explicit_type];
        uint32_t ret_st = map_type(inst.explicit_type);
        std::vector<uint32_t> fields{ret_st, spv.alloc_id()};
        for (size_t mi = 0; mi < st.elems.size(); ++mi) {
            uint32_t m_spv = map_type(st.elems[mi]);
            uint32_t m_val = spv.const_null(m_spv);
            if (mi == 0 && m_spv == t_f32) {
                m_val = res;
            } else if (mi == 0 && st.elems[0] < mod.types.size() && mod.types[st.elems[0]].kind == AirType::Half) {
                m_val = spv.alloc_id();
                spv.emit_op(115 /* OpFConvert */, {m_spv, m_val, res});
            }
            fields.push_back(m_val);
        }
        spv.emit_op(80 /* OpCompositeConstruct */, fields);
        mod.values[inst.val_idx].spv_id = fields[1];
        mod.values[inst.val_idx].spv_type = ret_st;
    } else {
        mod.values[inst.val_idx].spv_id = res;
        mod.values[inst.val_idx].spv_type = t_f32;
    }
    return true;
}

// air.sample_texture_2d_array, air.sample_texture_2d
bool AirLowering::call_sample_texture_2d(const AirInst& inst, const std::string& cname) {
    // air.sample_texture_1d / _1d_array (0.2.45): 1D textures are 2D images of height 1 (as for air.read_texture_1d),
    // so the scalar coordinate u samples the row's centre (u, 0.5), on the layer of a 1D array. Resident Evil Village
    // reads its IES light profiles this way: 784 fragment shaders (DeferredPS, PS_Forward, VfxPixelShader, light
    // shafts) were stubs up to 0.2.44. Same argument layout as the 2D forms after the coordinate; an offset (a scalar)
    // is not translated.
    const bool is_1d = cname.rfind("air.sample_texture_1d", 0) == 0;
    if (!((cname.find("air.sample_texture_2d_array") != std::string::npos ||
        cname.find("air.sample_texture_2d") != std::string::npos || is_1d) && inst.args.size() >= 3)) {
        return false;
    }
    // args[0]=tex handle (u64), args[1]=smp handle (u64), args[2]=vec2 coord (1d: float), args[3]=array idx
    if (is_1d) {
        const uint32_t a0_1d = (cname.find("array") != std::string::npos) ? 4u : 3u;
        if (a0_1d + 1 < inst.args.size() && !const_is_zero(inst.args[a0_1d + 1])) {
            fail_reason = "sample_texture_1d with an offset: " + cname;
            return true;
        }
    }
    uint32_t tex_h = get_val(inst.args[0]);
    uint32_t smp_h = get_val(inst.args[1]);
    uint32_t uv = get_val(inst.args[2]);
    uint32_t tid32 = emit_slot32(tex_h, kTexGpuIdBase);
    spv.add_decorate(tid32, kSpvDecNonUniform);
    uint32_t sid32 = emit_slot32(smp_h, kSmpGpuIdBase);
    spv.add_decorate(sid32, kSpvDecNonUniform);

    const Tex2DView view = tex2d_view_for(cname);  // an integer texture: the integer view of binding 0
    uint32_t tex_ptr = spv.alloc_id();
    spv.emit_op(65, {spv.type_pointer(kSpvStorageUniformConstant, view.img_t), tex_ptr, view.var, tid32});
    spv.add_decorate(tex_ptr, kSpvDecNonUniform);
    uint32_t tex_obj = spv.alloc_id();
    spv.emit_op(61, {view.img_t, tex_obj, tex_ptr});
    spv.add_decorate(tex_obj, kSpvDecNonUniform);
    uint32_t smp_ptr = spv.alloc_id();
    spv.emit_op(65, {spv.type_pointer(kSpvStorageUniformConstant, t_sampler), smp_ptr, var_samplers, sid32});
    spv.add_decorate(smp_ptr, kSpvDecNonUniform);
    uint32_t smp_obj = spv.alloc_id();
    spv.emit_op(61, {t_sampler, smp_obj, smp_ptr});
    spv.add_decorate(smp_obj, kSpvDecNonUniform);

    uint32_t si = spv.alloc_id();
    spv.emit_op(86 /* OpSampledImage */, {view.is_int ? spv.type_sampled_image(view.img_t) : t_sampled_img, si, tex_obj, smp_obj});
    spv.add_decorate(si, kSpvDecNonUniform);
    // Append slice 0 (or args[3]) to make vec3 UVW for arrayed 2D image
    uint32_t u0 = 0, v0 = 0;
    if (is_1d) {
        u0 = as_f32(inst.args[2]);  // a half coordinate widened
        v0 = spv.const_f32(0.5f);
    } else {
        u0 = spv.alloc_id();
        v0 = spv.alloc_id();
        spv.emit_op(81, {t_f32, u0, uv, 0});
        spv.emit_op(81, {t_f32, v0, uv, 1});
    }
    uint32_t w0 = spv.const_f32(0.0f);
    if (cname.find("array") != std::string::npos && inst.args.size() > 3) {
        uint32_t sl_t = mod.values[inst.args[3]].type_id;
        uint32_t sl_v = get_val(inst.args[3]);
        if (sl_t < mod.types.size()) {
            if (mod.types[sl_t].kind == AirType::Float) {
                w0 = sl_v;
            } else if (mod.types[sl_t].kind == AirType::Half) {
                uint32_t wf = spv.alloc_id();
                spv.emit_op(115 /* OpFConvert */, {t_f32, wf, sl_v});
                w0 = wf;
            } else if (mod.types[sl_t].kind == AirType::Int) {
                uint32_t wf = spv.alloc_id();
                spv.emit_op(112 /* OpConvertUToF */, {t_f32, wf, sl_v});
                w0 = wf;
            }
        }
    }
    uint32_t uvw = spv.alloc_id();
    spv.emit_op(80 /* OpCompositeConstruct */, {t_v3f32, uvw, u0, v0, w0});
    uint32_t col = spv.alloc_id();
    // Mip selection (was a fixed level 0 before cache v31: no mipmapping or anisotropy anywhere,
    // i.e. shimmering detail and full-resolution texture traffic). See sample_lod for the layouts.
    const bool is_grad = cname.find("_grad") != std::string::npos;
    if (is_1d && is_grad) {  // scalar gradients: the 2D image would need vec2 ones
        fail_reason = "sample_texture_1d with gradients: " + cname;
        return true;
    }
    const uint32_t a0 = (cname.find("array") != std::string::npos) ? 4u : 3u;  // first arg after coord/layer
    SampleLod sl = is_grad ? sample_lod(inst, cname, ~0u, ~0u, a0, a0 + 4, a0 + 2)
                           : sample_lod(inst, cname, a0 + 2, a0 + 3, ~0u, is_1d ? ~0u : a0 + 1, a0 + 4);
    if (sl.min_lod) {
        fail_reason = "min_lod_clamp is not translated: " + cname;
        return true;
    }
    const uint32_t raw = view.is_int ? spv.alloc_id() : col;
    std::vector<uint32_t> sop{view.is_int ? view.texel_t : t_v4f32, raw, si, uvw};
    sop.insert(sop.end(), sl.ops.begin(), sl.ops.end());
    spv.emit_op(sl.opcode, sop);
    if (view.is_int) spv.emit_op(124 /* OpBitcast */, {t_v4f32, col, raw});
    auto pack_tex_ret = [&](uint32_t c_v4f) {
        uint32_t ret_st = map_type(inst.explicit_type);
        if (inst.explicit_type < mod.types.size() && mod.types[inst.explicit_type].kind == AirType::Struct) {
            const auto& st = mod.types[inst.explicit_type];
            std::vector<uint32_t> fields{ret_st, spv.alloc_id()};
            if (!st.elems.empty()) {
                uint32_t m0_air = st.elems[0];
                uint32_t m0_spv = map_type(m0_air);
                uint32_t m0_val = c_v4f;
                if (m0_spv != t_v4f32 && m0_air < mod.types.size()) {
                    const auto& m0t = mod.types[m0_air];
                    if (m0t.kind == AirType::Vector && !m0t.elems.empty() && m0t.elems[0] < mod.types.size()) {
                        if (mod.types[m0t.elems[0]].kind == AirType::Half) {
                            m0_val = spv.alloc_id();
                            spv.emit_op(115 /* OpFConvert */, {m0_spv, m0_val, c_v4f});
                        } else if (mod.types[m0t.elems[0]].kind == AirType::Int) {
                            m0_val = spv.alloc_id();
                            spv.emit_op(124 /* OpBitcast */, {m0_spv, m0_val, c_v4f});
                        }
                    } else {
                        m0_val = spv.const_null(m0_spv);
                    }
                }
                fields.push_back(m0_val);
                for (size_t mi = 1; mi < st.elems.size(); ++mi) {
                    fields.push_back(spv.const_null(map_type(st.elems[mi])));
                }
            }
            uint32_t pack = fields[1];
            spv.emit_op(80 /* OpCompositeConstruct */, fields);
            mod.values[inst.val_idx].spv_id = pack;
            mod.values[inst.val_idx].spv_type = ret_st;
        } else {
            set_tex_vector_result(inst, c_v4f);
        }
    };
    pack_tex_ret(col);
    return true;
}

// air.read_texture_2d_array, air.read_texture_2d
// A texture call whose AIR result is a plain vector, not the { texel, residency } struct of the Metal shader
// converter (natively compiled MSL, Lies of P): the lowering carries the texel as a vec4 of floats (integer texels
// bitcast into it), so give it the AIR type here. Kept as a float vec4 before 0.1.29, and the int uses after it then
// read a float (OpConvertUToF on a float, OpCompositeExtract of uint from vec4: invalid SPIR-V, Turnip crashed).
void AirLowering::set_tex_vector_result(const AirInst& inst, uint32_t c_v4f) {
    uint32_t id = c_v4f, type = t_v4f32;
    const uint32_t rt_air = inst.explicit_type;
    if (rt_air < mod.types.size() && mod.types[rt_air].kind == AirType::Vector && !mod.types[rt_air].elems.empty() &&
        mod.types[rt_air].elems[0] < mod.types.size()) {
        const AirType& et = mod.types[mod.types[rt_air].elems[0]];
        const uint32_t n = mod.types[rt_air].count;
        uint32_t v4 = c_v4f, v4_t = t_v4f32;
        if (et.kind == AirType::Int && et.bits == 32) {
            v4_t = spv.type_vector(map_type(mod.types[rt_air].elems[0]), 4);
            v4 = spv.alloc_id();
            spv.emit_op(124 /* OpBitcast */, {v4_t, v4, c_v4f});
        } else if (et.kind == AirType::Half) {
            v4_t = spv.type_vector(map_type(mod.types[rt_air].elems[0]), 4);
            v4 = spv.alloc_id();
            spv.emit_op(115 /* OpFConvert */, {v4_t, v4, c_v4f});
        }
        if (n >= 2 && n < 4) {
            type = map_type(rt_air);
            id = spv.alloc_id();
            std::vector<uint32_t> ops{type, id, v4, v4};
            for (uint32_t i = 0; i < n; ++i) ops.push_back(i);
            spv.emit_op(79 /* OpVectorShuffle */, ops);
        } else {
            id = v4;
            type = v4_t;
        }
    } else if (rt_air < mod.types.size() && (mod.types[rt_air].kind == AirType::Float ||
                                              mod.types[rt_air].kind == AirType::Half ||
                                              mod.types[rt_air].kind == AirType::Int)) {
        // A scalar result (depth / single channel read): the first component.
        const AirType& st = mod.types[rt_air];
        type = map_type(rt_air);
        uint32_t x = spv.alloc_id();
        spv.emit_op(81 /* OpCompositeExtract */, {t_f32, x, c_v4f, 0});
        if (st.kind == AirType::Int && st.bits == 32) {
            id = spv.alloc_id();
            spv.emit_op(124 /* OpBitcast */, {type, id, x});
        } else if (st.kind == AirType::Half) {
            id = spv.alloc_id();
            spv.emit_op(115 /* OpFConvert */, {type, id, x});
        } else if (st.kind == AirType::Float) {
            id = x;
        } else {
            id = c_v4f;
            type = t_v4f32;
        }
    }
    mod.values[inst.val_idx].spv_id = id;
    mod.values[inst.val_idx].spv_type = type;
}

bool AirLowering::call_read_texture_2d(const AirInst& inst, const std::string& cname) {
    if (!((cname.find("air.read_texture_2d_array") != std::string::npos ||
        cname.find("air.read_texture_2d") != std::string::npos || cname.rfind("air.read_texture_1d.", 0) == 0 ||
          cname.rfind("air.read_texture_1d_array.", 0) == 0) &&
          inst.args.size() >= 2)) {
        return false;
    }
    uint32_t tex_h = get_val(inst.args[0]);
    uint32_t xy = get_val(inst.args[1]);
    uint32_t tid32 = emit_slot32(tex_h, kTexGpuIdBase);
    spv.add_decorate(tid32, kSpvDecNonUniform);
    // air.read_texture_1d (Global cs Main_000045d4, CACAO's texture1d<uint> g_LoadCounter): a scalar coordinate; 1D
    // textures are 2D images of height 1. air.read_texture_2d_ms: multisampled textures are created single-sampled
    // (MSAA is not implemented; the game creates none), so every sample reads the texel itself (cache v59).
    const bool is_1d = cname.rfind("air.read_texture_1d", 0) == 0;
    const bool is_ms = cname.find("_ms") != std::string::npos;
    uint32_t x0 = 0, y0 = 0;
    if (is_1d) {
        x0 = xy;
        y0 = spv.const_u32(0);
    } else {
        x0 = spv.alloc_id();
        y0 = spv.alloc_id();
        spv.emit_op(81, {t_u32, x0, xy, 0});
        spv.emit_op(81, {t_u32, y0, xy, 1});
    }
    uint32_t z0 = spv.const_u32(0);
    if (cname.find("array") != std::string::npos && inst.args.size() > 2) {
        uint32_t zt = mod.values[inst.args[2]].type_id;
        if (zt < mod.types.size() && mod.types[zt].kind == AirType::Int) {
            z0 = get_val(inst.args[2]);
        }
    }
    uint32_t xyz = spv.alloc_id();
    spv.emit_op(80, {t_v3u32, xyz, x0, y0, z0});
    uint32_t col = spv.alloc_id();
    if (is_rw_tex_read_2d(inst, cname)) {
        const bool is_sint = cname.find(".s.") != std::string::npos;
        const bool is_uint = cname.find(".u.") != std::string::npos;
        const uint32_t simg_t = is_sint ? t_simg_s : (is_uint ? t_simg_u : t_simg_f);
        const uint32_t simg_var = is_sint ? var_simg_s : (is_uint ? var_simg_u : var_simg_f);
        uint32_t img_ptr = spv.alloc_id();
        spv.emit_op(65, {spv.type_pointer(kSpvStorageUniformConstant, simg_t), img_ptr, simg_var, tid32});
        spv.add_decorate(img_ptr, kSpvDecNonUniform);
        uint32_t img_obj = spv.alloc_id();
        spv.emit_op(61, {simg_t, img_obj, img_ptr});
        spv.add_decorate(img_obj, kSpvDecNonUniform);
        if (is_sint || is_uint) {
            uint32_t icol = spv.alloc_id();
            uint32_t iv_t = spv.type_vector(is_sint ? t_i32 : t_u32, 4);
            spv.emit_op(98 /* OpImageRead */, {iv_t, icol, img_obj, xyz});
            spv.emit_op(124 /* OpBitcast */, {t_v4f32, col, icol});
        } else {
            spv.emit_op(98 /* OpImageRead */, {t_v4f32, col, img_obj, xyz});
        }
    } else {
        const Tex2DView view = tex2d_view_for(cname);
        uint32_t tex_ptr = spv.alloc_id();
        spv.emit_op(65, {spv.type_pointer(kSpvStorageUniformConstant, view.img_t), tex_ptr, view.var, tid32});
        spv.add_decorate(tex_ptr, kSpvDecNonUniform);
        uint32_t tex_obj = spv.alloc_id();
        spv.emit_op(61, {view.img_t, tex_obj, tex_ptr});
        spv.add_decorate(tex_obj, kSpvDecNonUniform);
        uint32_t lod_arg = (cname.find("array") != std::string::npos) ? 3u : 2u;
        uint32_t lod = spv.const_u32(0);
        if (inst.args.size() > lod_arg && !is_ms) {
            uint32_t lt = mod.values[inst.args[lod_arg]].type_id;
            if (lt < mod.types.size() && mod.types[lt].kind == AirType::Int) {
                lod = get_val(inst.args[lod_arg]);
            }
        }
        if (view.is_int) {
            // Fetch with the integer texel type, then reuse the float-carrier packing below
            // (it bitcasts back to the AIR integer vector).
            uint32_t icol = spv.alloc_id();
            spv.emit_op(95 /* OpImageFetch */, {view.texel_t, icol, tex_obj, xyz, 0x2 /* Lod */, lod});
            spv.emit_op(124 /* OpBitcast */, {t_v4f32, col, icol});
        } else {
            spv.emit_op(95 /* OpImageFetch */, {t_v4f32, col, tex_obj, xyz, 0x2 /* Lod */, lod});
        }
    }
    auto pack_tex_ret = [&](uint32_t c_v4f) {
        uint32_t ret_st = map_type(inst.explicit_type);
        if (inst.explicit_type < mod.types.size() && mod.types[inst.explicit_type].kind == AirType::Struct) {
            const auto& st = mod.types[inst.explicit_type];
            std::vector<uint32_t> fields{ret_st, spv.alloc_id()};
            if (!st.elems.empty()) {
                uint32_t m0_air = st.elems[0];
                uint32_t m0_spv = map_type(m0_air);
                uint32_t m0_val = c_v4f;
                if (m0_spv != t_v4f32 && m0_air < mod.types.size()) {
                    const auto& m0t = mod.types[m0_air];
                    if (m0t.kind == AirType::Vector && !m0t.elems.empty() && m0t.elems[0] < mod.types.size()) {
                        if (mod.types[m0t.elems[0]].kind == AirType::Half) {
                            m0_val = spv.alloc_id();
                            spv.emit_op(115 /* OpFConvert */, {m0_spv, m0_val, c_v4f});
                        } else if (mod.types[m0t.elems[0]].kind == AirType::Int) {
                            m0_val = spv.alloc_id();
                            spv.emit_op(124 /* OpBitcast */, {m0_spv, m0_val, c_v4f});
                        }
                    } else {
                        m0_val = spv.const_null(m0_spv);
                    }
                }
                fields.push_back(m0_val);
                for (size_t mi = 1; mi < st.elems.size(); ++mi) {
                    fields.push_back(spv.const_null(map_type(st.elems[mi])));
                }
            }
            uint32_t pack = fields[1];
            spv.emit_op(80 /* OpCompositeConstruct */, fields);
            mod.values[inst.val_idx].spv_id = pack;
            mod.values[inst.val_idx].spv_type = ret_st;
        } else {
            set_tex_vector_result(inst, c_v4f);
        }
    };
    pack_tex_ret(col);
    return true;
}

// air.write_texture_2d, air.write_texture_3d, air.write_texture_1d
bool AirLowering::call_write_texture(const AirInst& inst, const std::string& cname) {
    const bool is_1d = cname.rfind("air.write_texture_1d", 0) == 0;
    if (!(((cname.rfind("air.write_texture_2d", 0) == 0 || is_1d) && (var_simg_f != 0 || var_simg_u != 0 || var_simg_s != 0)) ||
        (cname.rfind("air.write_texture_3d", 0) == 0 && (var_simg3d_f != 0 || var_simg3d_u != 0 || var_simg3d_s != 0)))) {
        return false;
    }
    // 2D: (tex, uint2 coord, [uint layer,] color, uint lod, access)
    // 1D: (tex, uint coord, [uint layer,] color, uint lod, access): 1D textures are 2D images of height 1 (as for
    //     air.read_texture_1d / air.sample_texture_1d), so the write goes to row 0 of the layer. Resident Evil
    //     Village fills its IES light profiles (texture1d_array) this way in UpdateIESCS, a stub up to 0.2.60.
    // 3D: (tex, uint3 coord, color, uint lod, access) -> binding 5
    const bool is_3d = cname.rfind("air.write_texture_3d", 0) == 0;
    bool is_arr = cname.rfind("air.write_texture_2d_array", 0) == 0 || cname.rfind("air.write_texture_1d_array", 0) == 0;
    // A signed texture is written through the signed view: the sampled type must match the format's signedness.
    const bool is_signed = cname.find(".s.") != std::string::npos;
    bool is_int = is_signed || cname.find(".u.") != std::string::npos;
    size_t color_arg = is_arr ? 3 : 2;
    uint32_t img_t = is_3d ? (is_signed ? t_simg3d_s : is_int ? t_simg3d_u : t_simg3d_f)
                           : (is_signed ? t_simg_s : is_int ? t_simg_u : t_simg_f);
    uint32_t img_var = is_3d ? (is_signed ? var_simg3d_s : is_int ? var_simg3d_u : var_simg3d_f)
                             : (is_signed ? var_simg_s : is_int ? var_simg_u : var_simg_f);
    if (inst.args.size() <= color_arg || img_var == 0) {
        fail_reason = "Unsupported call " + cname + " (argc=" + std::to_string(inst.args.size()) + ")";
        return true;
    }
    // The storage image view is the texture's level 0; a write to another level would land there
    // (until cache v43 the lod argument was ignored).
    if (inst.args.size() > color_arg + 1 && !const_is_zero(inst.args[color_arg + 1])) {
        fail_reason = "Texture write to a mip level other than 0: " + cname;
        return true;
    }
    uint32_t tex_h = get_val(inst.args[0]);
    uint32_t tid32 = emit_slot32(tex_h, kTexGpuIdBase);
    spv.add_decorate(tid32, kSpvDecNonUniform);
    uint32_t img_ptr = spv.alloc_id();
    spv.emit_op(65 /* OpAccessChain */, {spv.type_pointer(kSpvStorageUniformConstant, img_t), img_ptr, img_var, tid32});
    spv.add_decorate(img_ptr, kSpvDecNonUniform);
    uint32_t img = spv.alloc_id();
    spv.emit_op(61 /* OpLoad */, {img_t, img, img_ptr});
    spv.add_decorate(img, kSpvDecNonUniform);
    uint32_t xyz = 0;
    if (is_3d) {
        xyz = get_val(inst.args[1]);
    } else {
        uint32_t x = 0, y = 0;
        if (is_1d) {
            x = get_val(inst.args[1]);
            y = spv.const_u32(0);
        } else {
            uint32_t xy = get_val(inst.args[1]);
            x = spv.alloc_id();
            y = spv.alloc_id();
            spv.emit_op(81 /* OpCompositeExtract */, {t_u32, x, xy, 0});
            spv.emit_op(81 /* OpCompositeExtract */, {t_u32, y, xy, 1});
        }
        uint32_t layer = is_arr ? get_val(inst.args[2]) : spv.const_u32(0);
        xyz = spv.alloc_id();
        spv.emit_op(80 /* OpCompositeConstruct */, {t_v3u32, xyz, x, y, layer});
    }
    uint32_t color = get_val(inst.args[color_arg]);
    uint32_t want_t = is_int ? spv.type_vector(is_signed ? t_i32 : t_u32, 4) : t_v4f32;
    uint32_t have_t = mod.values[inst.args[color_arg]].spv_type
                          ? mod.values[inst.args[color_arg]].spv_type
                          : map_type(mod.values[inst.args[color_arg]].type_id);
    if (have_t != want_t) {
        // Same width (e.g. a signed v4i32 into the unsigned v4u32 the image takes): a bitcast - OpUConvert between two
        // 32-bit types is invalid SPIR-V. Narrower integers widen by the texture's signedness (a short -1 written to
        // an Sint image stays -1).
        const uint32_t have_bits = spv.numeric_type_bits(have_t);
        const bool same_width = have_bits != 0 && have_bits == spv.numeric_type_bits(want_t);
        const bool is_sint = cname.find(".s.") != std::string::npos;
        const uint32_t op = same_width ? 124u /* OpBitcast */
                            : !is_int  ? 115u /* OpFConvert */
                            : is_sint  ? 114u /* OpSConvert */
                                       : 113u /* OpUConvert */;
        uint32_t cv = spv.alloc_id();
        spv.emit_op(op, {want_t, cv, color});
        color = cv;
    }
    if (!is_3d || (mod.values[inst.args[1]].spv_type ? mod.values[inst.args[1]].spv_type
                                                      : map_type(mod.values[inst.args[1]].type_id)) == t_v3u32) {
        xyz = write_coord(xyz);
    }
    spv.emit_op(99 /* OpImageWrite */, {img, xyz, color});
    return true;
}

// air.gather_texture_2d_array.v4f32, air.gather_texture_2d_array.u.v4i32, air.gather_texture_2d_array.s.v4i32
bool AirLowering::call_gather_texture_2d(const AirInst& inst, const std::string& cname) {
    const bool is_arr = cname.rfind("air.gather_texture_2d_array.", 0) == 0;
    if (!((cname.rfind("air.gather_texture_2d_array.v4f32", 0) == 0 ||
        cname.rfind("air.gather_texture_2d_array.u.v4i32", 0) == 0 ||
        cname.rfind("air.gather_texture_2d_array.s.v4i32", 0) == 0 ||
        cname.rfind("air.gather_texture_2d.v4f32", 0) == 0 || cname.rfind("air.gather_texture_2d.u.v4i32", 0) == 0 ||
        cname.rfind("air.gather_texture_2d.s.v4i32", 0) == 0) && inst.args.size() >= (is_arr ? 7u : 6u) &&
        inst.val_idx != ~0u)) {
        return false;
    }
    // 2d_array: (tex, smp, float2 coord, uint layer, bool, int2 offset, int component, ...)
    // 2d:       (tex, smp, float2 coord, bool, int2 offset, int component, ...) -- layer 0 of the 2D-array view
    // (Lies of P / UE4: 1621 calls in the global metallib, every one with a constant component).
    // Integer variants gather through the uint/int binding-0 alias and bitcast to the float carrier.
    const size_t off_i = is_arr ? 5 : 4;
    const auto& comp_v = mod.values[inst.args[off_i + 1]];
    const auto& off_v = mod.values[inst.args[off_i]];
    bool off_zero = off_v.kind == AirValue::Const &&
                    (off_v.is_null || (off_v.elems.empty() && off_v.data_words.empty() && off_v.u_val == 0));
    if (comp_v.kind != AirValue::Const) {
        fail_reason = "Unsupported gather (non-constant component)";
        return true;
    }
    uint32_t tex_h = get_val(inst.args[0]);
    uint32_t smp_h = get_val(inst.args[1]);
    uint32_t tid32 = emit_slot32(tex_h, kTexGpuIdBase);
    spv.add_decorate(tid32, kSpvDecNonUniform);
    uint32_t sid32 = emit_slot32(smp_h, kSmpGpuIdBase);
    spv.add_decorate(sid32, kSpvDecNonUniform);
    const Tex2DView view = tex2d_view_for(cname);
    uint32_t tex_ptr = spv.alloc_id();
    spv.emit_op(65, {spv.type_pointer(kSpvStorageUniformConstant, view.img_t), tex_ptr, view.var, tid32});
    spv.add_decorate(tex_ptr, kSpvDecNonUniform);
    uint32_t tex_obj = spv.alloc_id();
    spv.emit_op(61, {view.img_t, tex_obj, tex_ptr});
    spv.add_decorate(tex_obj, kSpvDecNonUniform);
    uint32_t smp_ptr = spv.alloc_id();
    spv.emit_op(65, {spv.type_pointer(kSpvStorageUniformConstant, t_sampler), smp_ptr, var_samplers, sid32});
    spv.add_decorate(smp_ptr, kSpvDecNonUniform);
    uint32_t smp_obj = spv.alloc_id();
    spv.emit_op(61, {t_sampler, smp_obj, smp_ptr});
    spv.add_decorate(smp_obj, kSpvDecNonUniform);
    uint32_t si = spv.alloc_id();
    spv.emit_op(86 /* OpSampledImage */,
                {view.is_int ? spv.type_sampled_image(view.img_t) : t_sampled_img, si, tex_obj, smp_obj});
    spv.add_decorate(si, kSpvDecNonUniform);
    uint32_t uv = get_val(inst.args[2]);
    uint32_t u0 = spv.alloc_id(), v0 = spv.alloc_id();
    spv.emit_op(81, {t_f32, u0, uv, 0});
    spv.emit_op(81, {t_f32, v0, uv, 1});
    uint32_t lf = spv.const_f32(0.0f);
    if (is_arr) {
        lf = spv.alloc_id();
        spv.emit_op(112 /* OpConvertUToF */, {t_f32, lf, get_val(inst.args[3])});
    }
    uint32_t uvw = spv.alloc_id();
    spv.emit_op(80 /* OpCompositeConstruct */, {t_v3f32, uvw, u0, v0, lf});
    uint32_t col = spv.alloc_id();
    const uint32_t gather_t = view.is_int ? view.texel_t : t_v4f32;
    const uint32_t gather_res = view.is_int ? spv.alloc_id() : col;
    if (off_zero) {
        spv.emit_op(96 /* OpImageGather */, {gather_t, gather_res, si, uvw, spv.const_u32(static_cast<uint32_t>(comp_v.u_val & 3))});
    } else {
        // ConstOffset (0x8) for a constant offset: core Vulkan, no ImageGatherExtended needed.
        const bool const_off = off_v.kind == AirValue::Const;
        if (!const_off) spv.add_capability(25 /* ImageGatherExtended */);
        spv.emit_op(96 /* OpImageGather */, {gather_t, gather_res, si, uvw, spv.const_u32(static_cast<uint32_t>(comp_v.u_val & 3)),
                                             const_off ? 0x8u /* ConstOffset */ : 0x10u /* Offset */, get_val(inst.args[off_i])});
    }
    if (view.is_int) spv.emit_op(124 /* OpBitcast */, {t_v4f32, col, gather_res});
    const bool int_gather = cname.find(".v4i32") != std::string::npos;
    uint32_t ret_st = map_type(inst.explicit_type);
    if (inst.explicit_type < mod.types.size() && mod.types[inst.explicit_type].kind == AirType::Struct &&
        !mod.types[inst.explicit_type].elems.empty()) {
        const auto& st = mod.types[inst.explicit_type];
        std::vector<uint32_t> fields{ret_st, spv.alloc_id()};
        uint32_t m0 = map_type(st.elems[0]);
        uint32_t c0 = col;
        if (m0 != t_v4f32) {
            c0 = spv.alloc_id();
            spv.emit_op(int_gather ? 124 /* OpBitcast */ : 115 /* OpFConvert */, {m0, c0, col});
        }
        fields.push_back(c0);
        for (size_t mi = 1; mi < st.elems.size(); ++mi) fields.push_back(spv.const_null(map_type(st.elems[mi])));
        spv.emit_op(80 /* OpCompositeConstruct */, fields);
        mod.values[inst.val_idx].spv_id = fields[1];
        mod.values[inst.val_idx].spv_type = ret_st;
    } else {
        set_tex_vector_result(inst, col);
    }
    return true;
}

// air.fence_texture
bool AirLowering::call_fence_texture(const AirInst& /*inst*/, const std::string& cname) {
    if (!(cname.rfind("air.fence_texture", 0) == 0)) return false;
    // Read-write texture fence: order UAV image writes/atomics and reads in UCHE across device scope.
    spv.emit_op(225 /* OpMemoryBarrier */, {spv.const_u32(1 /* Device */), spv.const_u32(0x800 | 0x8)});
    return true;
}

// air.get_num_mip_levels_texture_2d
bool AirLowering::call_texture_levels_2d(const AirInst& inst, const std::string& cname) {
    if (!(cname.rfind("air.get_num_mip_levels_texture_2d", 0) == 0 && !inst.args.empty() &&
        inst.val_idx != ~0u)) {
        return false;
    }
    spv.add_capability(50 /* ImageQuery */);
    uint32_t tex_h = get_val(inst.args[0]);
    uint32_t tid32 = emit_slot32(tex_h, kTexGpuIdBase);
    spv.add_decorate(tid32, kSpvDecNonUniform);
    uint32_t tex_ptr = spv.alloc_id();
    spv.emit_op(65, {spv.type_pointer(kSpvStorageUniformConstant, t_img2d_arr), tex_ptr, var_textures, tid32});
    spv.add_decorate(tex_ptr, kSpvDecNonUniform);
    uint32_t tex_obj = spv.alloc_id();
    spv.emit_op(61, {t_img2d_arr, tex_obj, tex_ptr});
    spv.add_decorate(tex_obj, kSpvDecNonUniform);
    uint32_t res = spv.alloc_id();
    spv.emit_op(106 /* OpImageQueryLevels */, {t_u32, res, tex_obj});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = t_u32;
    return true;
}

// air.get_width_texture_2d, air.get_height_texture_2d, air.get_array_size_texture_2d_array
bool AirLowering::call_texture_size_2d(const AirInst& inst, const std::string& cname) {
    if (!((cname.rfind("air.get_width_texture_2d", 0) == 0 || cname.rfind("air.get_height_texture_2d", 0) == 0 ||
        cname.rfind("air.get_array_size_texture_2d_array", 0) == 0) &&
        !inst.args.empty() && inst.val_idx != ~0u)) {
        return false;
    }
    spv.add_capability(50 /* ImageQuery */);
    uint32_t tex_h = get_val(inst.args[0]);
    uint32_t tid32 = emit_slot32(tex_h, kTexGpuIdBase);
    spv.add_decorate(tid32, kSpvDecNonUniform);
    uint32_t tex_ptr = spv.alloc_id();
    spv.emit_op(65, {spv.type_pointer(kSpvStorageUniformConstant, t_img2d_arr), tex_ptr, var_textures, tid32});
    spv.add_decorate(tex_ptr, kSpvDecNonUniform);
    uint32_t tex_obj = spv.alloc_id();
    spv.emit_op(61, {t_img2d_arr, tex_obj, tex_ptr});
    spv.add_decorate(tex_obj, kSpvDecNonUniform);
    uint32_t lod = spv.const_u32(0);
    if (inst.args.size() > 1) {
        uint32_t lt = mod.values[inst.args[1]].type_id;
        if (lt < mod.types.size() && mod.types[lt].kind == AirType::Int && mod.types[lt].bits == 32) {
            lod = get_val(inst.args[1]);
        }
    }
    uint32_t sz = spv.alloc_id();
    spv.emit_op(103 /* OpImageQuerySizeLod */, {t_v3u32, sz, tex_obj, lod});
    uint32_t comp = cname.find("get_width") != std::string::npos ? 0u : (cname.find("get_height") != std::string::npos ? 1u : 2u);
    uint32_t res = spv.alloc_id();
    spv.emit_op(81 /* OpCompositeExtract */, {t_u32, res, sz, comp});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = t_u32;
    return true;
}

// air.get_width_texture_3d, air.get_height_texture_3d, air.get_depth_texture_3d, and the cube forms
// air.get_width_texture_cube, air.get_height_texture_cube, air.get_array_size_texture_cube_array (the cube-array view
// of binding 4: width, height, number of cubes)
bool AirLowering::call_texture_size_3d(const AirInst& inst, const std::string& cname) {
    const bool is_cube = cname.find("_texture_cube") != std::string::npos;
    const uint32_t img_t = is_cube ? t_imgcube : t_img3d, img_var = is_cube ? var_texcube : var_tex3d;
    if (!((cname.rfind("air.get_width_texture_3d", 0) == 0 || cname.rfind("air.get_height_texture_3d", 0) == 0 ||
        cname.rfind("air.get_depth_texture_3d", 0) == 0 || cname.rfind("air.get_width_texture_cube", 0) == 0 ||
        cname.rfind("air.get_height_texture_cube", 0) == 0 ||
        cname.rfind("air.get_array_size_texture_cube_array", 0) == 0) &&
        !inst.args.empty() && inst.val_idx != ~0u && img_var != 0)) {
        return false;
    }
    spv.add_capability(50 /* ImageQuery */);
    uint32_t tid32 = emit_slot32(get_val(inst.args[0]), kTexGpuIdBase);
    spv.add_decorate(tid32, kSpvDecNonUniform);
    uint32_t tex_ptr = spv.alloc_id();
    spv.emit_op(65, {spv.type_pointer(kSpvStorageUniformConstant, img_t), tex_ptr, img_var, tid32});
    spv.add_decorate(tex_ptr, kSpvDecNonUniform);
    uint32_t tex_obj = spv.alloc_id();
    spv.emit_op(61, {img_t, tex_obj, tex_ptr});
    spv.add_decorate(tex_obj, kSpvDecNonUniform);
    uint32_t lod = spv.const_u32(0);
    if (inst.args.size() > 1) {
        uint32_t lt = mod.values[inst.args[1]].type_id;
        if (lt < mod.types.size() && mod.types[lt].kind == AirType::Int && mod.types[lt].bits == 32) {
            lod = get_val(inst.args[1]);
        }
    }
    uint32_t sz = spv.alloc_id();
    spv.emit_op(103 /* OpImageQuerySizeLod */, {t_v3u32, sz, tex_obj, lod});
    uint32_t comp = cname.find("get_width") != std::string::npos ? 0u : (cname.find("get_height") != std::string::npos ? 1u : 2u);
    uint32_t res = spv.alloc_id();
    spv.emit_op(81 /* OpCompositeExtract */, {t_u32, res, sz, comp});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = t_u32;
    return true;
}

// air.get_num_mip_levels_texture_3d, air.get_num_mip_levels_texture_cube
bool AirLowering::call_texture_levels_3d(const AirInst& inst, const std::string& cname) {
    const bool is_cube = cname.rfind("air.get_num_mip_levels_texture_cube", 0) == 0;
    const uint32_t img_t = is_cube ? t_imgcube : t_img3d, img_var = is_cube ? var_texcube : var_tex3d;
    if (!((is_cube || cname.rfind("air.get_num_mip_levels_texture_3d", 0) == 0) && !inst.args.empty() &&
        inst.val_idx != ~0u && img_var != 0)) {
        return false;
    }
    spv.add_capability(50 /* ImageQuery */);
    uint32_t tid32 = emit_slot32(get_val(inst.args[0]), kTexGpuIdBase);
    spv.add_decorate(tid32, kSpvDecNonUniform);
    uint32_t tex_ptr = spv.alloc_id();
    spv.emit_op(65, {spv.type_pointer(kSpvStorageUniformConstant, img_t), tex_ptr, img_var, tid32});
    spv.add_decorate(tex_ptr, kSpvDecNonUniform);
    uint32_t tex_obj = spv.alloc_id();
    spv.emit_op(61, {img_t, tex_obj, tex_ptr});
    spv.add_decorate(tex_obj, kSpvDecNonUniform);
    uint32_t res = spv.alloc_id();
    spv.emit_op(106 /* OpImageQueryLevels */, {t_u32, res, tex_obj});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = t_u32;
    return true;
}

// air.atomic_, _explicit_texture_2d, _explicit_texture_3d
bool AirLowering::call_texture_atomic_2d(const AirInst& inst, const std::string& cname) {
    const bool is_3d = cname.find("_explicit_texture_3d") != std::string::npos;
    const bool is64 = !is_3d && cname.find("i64") != std::string::npos;
    if (is64) return call_texture_atomic64_2d(inst, cname);
    if (!(cname.rfind("air.atomic_", 0) == 0 && (is_3d || cname.find("_explicit_texture_2d") != std::string::npos) &&
        (is_3d ? var_simg3d_r32u : var_simg_r32u) != 0 && inst.args.size() >= 4)) {
        return false;
    }
    // air.atomic_fetch_<op>_explicit_texture_2d[_array].u.v4i32(tex, uint2 coord, [uint layer,] value, order, scope)
    // air.atomic_fetch_<op>_explicit_texture_3d.u.v4i32(tex, uint3 coord, value, order, scope): the R32ui alias of
    // binding 5 (until 0.4.6 a stub: UE5's CompositeObjectsIntoPagesCS, virtual shadow maps).
    const bool is_arr = cname.find("texture_2d_array") != std::string::npos;
    const std::string opn = cname.substr(11, cname.find("_explicit") - 11);  // "fetch_add", "exchange", ...
    const bool sgn = cname.find(".s.") != std::string::npos;
    uint16_t op = 0;
    if (opn == "fetch_add") op = 234;
    else if (opn == "fetch_sub") op = 235;
    else if (opn == "fetch_and") op = 240;
    else if (opn == "fetch_or") op = 241;
    else if (opn == "fetch_xor") op = 242;
    else if (opn == "fetch_min") op = sgn ? 236 : 237;
    else if (opn == "fetch_max") op = sgn ? 238 : 239;
    else if (opn == "exchange") op = 229;
    const size_t val_arg = is_arr ? 3 : 2;
    if (op == 0 || inst.args.size() <= val_arg) {
        fail_reason = "Unsupported call " + cname + " (argc=" + std::to_string(inst.args.size()) + ")";
        return true;
    }
    uint32_t tid32 = emit_slot32(get_val(inst.args[0]), kTexGpuIdBase);
    spv.add_decorate(tid32, kSpvDecNonUniform);
    uint32_t img_ptr = spv.alloc_id();
    spv.emit_op(65 /* OpAccessChain */, {spv.type_pointer(kSpvStorageUniformConstant, is_3d ? t_simg3d_r32u : t_simg_r32u),
                                         img_ptr, is_3d ? var_simg3d_r32u : var_simg_r32u, tid32});
    spv.add_decorate(img_ptr, kSpvDecNonUniform);
    uint32_t xyz = 0;
    if (is_3d) {
        xyz = get_val(inst.args[1]);
    } else {
        uint32_t xy = get_val(inst.args[1]);
        uint32_t x = spv.alloc_id(), y = spv.alloc_id();
        spv.emit_op(81 /* OpCompositeExtract */, {t_u32, x, xy, 0});
        spv.emit_op(81 /* OpCompositeExtract */, {t_u32, y, xy, 1});
        uint32_t layer = is_arr ? get_val(inst.args[2]) : spv.const_u32(0);
        xyz = spv.alloc_id();
        spv.emit_op(80 /* OpCompositeConstruct */, {t_v3u32, xyz, x, y, layer});
    }
    uint32_t texel = spv.alloc_id();
    xyz = write_coord(xyz);
    spv.emit_op(60 /* OpImageTexelPointer */, {spv.type_pointer(11 /* Image */, t_u32), texel, img_ptr, xyz,
                                               spv.const_u32(0)});
    spv.add_decorate(texel, kSpvDecNonUniform);
    uint32_t v = get_val(inst.args[val_arg]);
    const AirValue& vv = mod.values[inst.args[val_arg]];
    if (vv.type_id < mod.types.size() && mod.types[vv.type_id].kind == AirType::Vector) {
        uint32_t v0 = spv.alloc_id();
        spv.emit_op(81 /* OpCompositeExtract */, {t_u32, v0, v, 0});
        v = v0;
    }
    uint32_t old = spv.alloc_id();
    spv.emit_op(op, {t_u32, old, texel, spv.const_u32(1 /* Device */), spv.const_u32(0), v});
    if (inst.val_idx != ~0u) {
        uint32_t v4 = spv.alloc_id();
        spv.emit_op(80 /* OpCompositeConstruct */, {t_v4u32, v4, old, spv.const_u32(0), spv.const_u32(0), spv.const_u32(0)});
        uint32_t carrier = spv.alloc_id();
        spv.emit_op(124 /* OpBitcast */, {t_v4f32, carrier, v4});
        pack_v4_result(inst, carrier);
    }
    return true;
}

// air.atomic_[fetch_]max / min_explicit_texture_2d[_array].{u,s}.v4i64(tex, uint2 coord, [uint layer,] ulong value,
// order, scope): Metal's 64-bit texture atomics on an RG32Uint texture read as ulong (UE5 Nanite: MicropolyRasterize
// and HWRasterizePS write depth << 32 | id into the visibility buffer with atomic_max). The R64_UINT view of the same
// texture in binding kR64Binding (image_atomic64(), metal_shaders.hpp): OpAtomicUMax / UMin (SMax / SMin for .s.) on
// an R64ui texel pointer. Without the device support the variable is not declared and the call fails as before.
bool AirLowering::call_texture_atomic64_2d(const AirInst& inst, const std::string& cname) {
    if (!(cname.rfind("air.atomic_", 0) == 0 && cname.find("_explicit_texture_2d") != std::string::npos &&
          var_simg_r64u != 0 && inst.args.size() >= 3)) {
        return false;
    }
    const bool is_arr = cname.find("texture_2d_array") != std::string::npos;
    const std::string opn = cname.substr(11, cname.find("_explicit") - 11);  // "max", "fetch_min", ...
    const bool sgn = cname.find(".s.") != std::string::npos;
    uint16_t op = 0;
    if (opn == "max" || opn == "fetch_max") op = sgn ? 238 /* OpAtomicSMax */ : 239 /* OpAtomicUMax */;
    else if (opn == "min" || opn == "fetch_min") op = sgn ? 236 /* OpAtomicSMin */ : 237 /* OpAtomicUMin */;
    const size_t val_arg = is_arr ? 3 : 2;
    if (op == 0 || inst.args.size() <= val_arg) {
        fail_reason = "Unsupported call " + cname + " (argc=" + std::to_string(inst.args.size()) + ")";
        return true;
    }
    uint32_t tid32 = emit_slot32(get_val(inst.args[0]), kTexGpuIdBase);
    spv.add_decorate(tid32, kSpvDecNonUniform);
    uint32_t img_ptr = spv.alloc_id();
    spv.emit_op(65 /* OpAccessChain */, {spv.type_pointer(kSpvStorageUniformConstant, t_simg_r64u), img_ptr,
                                         var_simg_r64u, tid32});
    spv.add_decorate(img_ptr, kSpvDecNonUniform);
    uint32_t xy = get_val(inst.args[1]);
    uint32_t x = spv.alloc_id(), y = spv.alloc_id();
    spv.emit_op(81 /* OpCompositeExtract */, {t_u32, x, xy, 0});
    spv.emit_op(81 /* OpCompositeExtract */, {t_u32, y, xy, 1});
    uint32_t layer = is_arr ? get_val(inst.args[2]) : spv.const_u32(0);
    uint32_t xyz = spv.alloc_id();
    spv.emit_op(80 /* OpCompositeConstruct */, {t_v3u32, xyz, x, y, layer});
    xyz = write_coord(xyz);
    uint32_t texel = spv.alloc_id();
    spv.emit_op(60 /* OpImageTexelPointer */, {spv.type_pointer(11 /* Image */, t_u64), texel, img_ptr, xyz,
                                               spv.const_u32(0)});
    spv.add_decorate(texel, kSpvDecNonUniform);
    // The value: an i64, or the texel vector <4 x i64> whose first element is the value.
    uint32_t v = get_val(inst.args[val_arg]);
    const AirValue& vv = mod.values[inst.args[val_arg]];
    if (vv.type_id < mod.types.size() && mod.types[vv.type_id].kind == AirType::Vector) {
        uint32_t v0 = spv.alloc_id();
        spv.emit_op(81 /* OpCompositeExtract */, {t_u64, v0, v, 0});
        v = v0;
    }
    if (vv.spv_type != 0 && vv.spv_type != t_u64 && !(vv.type_id < mod.types.size() &&
                                                       mod.types[vv.type_id].kind == AirType::Vector)) {
        uint32_t vb = spv.alloc_id();
        spv.emit_op(124 /* OpBitcast */, {t_u64, vb, v});
        v = vb;
    }
    uint32_t old = spv.alloc_id();
    spv.emit_op(op, {t_u64, old, texel, spv.const_u32(1 /* Device */), spv.const_u32(0), v});
    if (inst.val_idx != ~0u) {
        // atomic_fetch_*: the old value, as the call's type (ulong, or a <4 x i64> texel with it first).
        const uint32_t rt = map_type(mod.values[inst.val_idx].type_id);
        const uint32_t rk = mod.values[inst.val_idx].type_id;
        uint32_t res = old;
        if (rk < mod.types.size() && mod.types[rk].kind == AirType::Vector) {
            const uint32_t z = spv.const_u64(0);
            res = spv.alloc_id();
            std::vector<uint32_t> ops{rt, res, old};
            for (size_t k = 1; k < mod.types[rk].count; ++k) ops.push_back(z);
            spv.emit_op(80 /* OpCompositeConstruct */, ops);
        } else if (rt != t_u64) {
            fail_reason = "64-bit texture atomic with an unexpected result type: " + cname;
            return true;
        }
        mod.values[inst.val_idx].spv_id = res;
        mod.values[inst.val_idx].spv_type = rt;
    }
    return true;
}

// air.get_width_texture_buffer_1d: the element count of the slot's texture-buffer table entry (metal_runtime
// TexBufEntry.elems, what reads and writes are bounded by: the texture's width, cut to what its buffer holds and to
// maxTexelBufferElements; 0 for a slot that holds no texture buffer). Metal shader converter's buffer kernels
// (ClearUAV, BuildIndirectDispatchArgs, radix sort ...) ask it before every access: 73 of RoboCop's shaders fell
// back to stubs without it (0.3.99).
bool AirLowering::call_texture_buffer_width(const AirInst& inst, const std::string& cname) {
    if (!(cname.rfind("air.get_width_texture_buffer_1d", 0) == 0 && !inst.args.empty() && inst.val_idx != ~0u)) {
        return false;
    }
    uint32_t slot = spv.alloc_id();
    emit_slot64(slot, get_val(inst.args[0]), kTexGpuIdBase);
    uint32_t pcp = spv.alloc_id();
    spv.emit_op(65 /* OpAccessChain */, {spv.type_pointer(kSpvStoragePushConstant, t_u64), pcp, var_pc, spv.const_u32(4)});
    uint32_t tbl = spv.alloc_id();
    spv.emit_op(61 /* OpLoad */, {t_u64, tbl, pcp});
    uint32_t off = spv.alloc_id();
    spv.emit_op(132 /* OpIMul */, {t_u64, off, slot, spv.const_u64(16)});
    uint32_t ent = spv.alloc_id();
    spv.emit_op(128 /* OpIAdd */, {t_u64, ent, tbl, off});
    uint32_t at = spv.alloc_id();
    spv.emit_op(128 /* OpIAdd */, {t_u64, at, ent, spv.const_u64(8)});
    // The table always has 65536 entries and the slot is masked to 16 bits: no wild-address guard (as for the reads).
    const uint32_t elems = emit_stage_args_load(t_u32, 4, at);
    uint32_t res = elems;
    const uint32_t rt = map_type(mod.values[inst.val_idx].type_id);
    if (rt != 0 && rt != t_u32) {
        res = spv.alloc_id();
        spv.emit_op(113 /* OpUConvert */, {rt, res, elems});
    }
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt != 0 ? rt : t_u32;
    return true;
}

// air.read_texture_buffer_1d, air.write_texture_buffer_1d, air.atomic_, _explicit_texture_buffer_1d
bool AirLowering::call_texture_buffer(const AirInst& inst, const std::string& cname) {
    if (!((cname.rfind("air.read_texture_buffer_1d", 0) == 0 || cname.rfind("air.write_texture_buffer_1d", 0) == 0 ||
        (cname.rfind("air.atomic_", 0) == 0 && cname.find("_explicit_texture_buffer_1d") != std::string::npos)) &&
        inst.args.size() >= 2)) {
        return false;
    }
    // Texture buffers live in buffer memory: table[slot] = {u64 addr, u32 elems, u32 bpp | kind << 8}
    // (metal_runtime TexBufEntry). Out-of-range elements read 0 (null page) and write to a sink.
    const bool is_read = cname.rfind("air.read_", 0) == 0;
    const bool is_write = cname.rfind("air.write_", 0) == 0;
    const bool is_atomic = !is_read && !is_write;
    const bool float_res = cname.find(".v4f") != std::string::npos;
    auto is_vec = [&](uint32_t vi) {
        const uint32_t ti = mod.values[vi].type_id;
        return ti < mod.types.size() && mod.types[ti].kind == AirType::Vector;
    };
    uint32_t coord_vi = inst.args[1];
    uint32_t data_vi = inst.args.size() > 2 ? inst.args[2] : 0;
    if (is_write && inst.args.size() > 2 && is_vec(inst.args[1]) && !is_vec(inst.args[2])) {
        std::swap(coord_vi, data_vi);  // (tex, color, coord, ...) ordering
    }
    if ((is_write || is_atomic) && inst.args.size() < 3) {
        fail_reason = "Unsupported call " + cname + " (argc=" + std::to_string(inst.args.size()) + ")";
        return true;
    }
    uint16_t aop = 0;
    if (is_atomic) {
        const std::string opn = cname.substr(11, cname.find("_explicit") - 11);
        const bool sgn = cname.find(".s.") != std::string::npos;
        if (opn == "fetch_add") aop = 234;
        else if (opn == "fetch_sub") aop = 235;
        else if (opn == "fetch_and") aop = 240;
        else if (opn == "fetch_or") aop = 241;
        else if (opn == "fetch_xor") aop = 242;
        else if (opn == "fetch_min") aop = sgn ? 236 : 237;
        else if (opn == "fetch_max") aop = sgn ? 238 : 239;
        else if (opn == "exchange") aop = 229;
        if (aop == 0) {
            fail_reason = "Unsupported call " + cname + " (argc=" + std::to_string(inst.args.size()) + ")";
            return true;
        }
    }
    auto u32c = [&](uint32_t c) { return spv.const_u32(c); };
    auto op2 = [&](uint16_t opc, uint32_t ty, uint32_t a, uint32_t b) {
        uint32_t r = spv.alloc_id();
        spv.emit_op(opc, {ty, r, a, b});
        return r;
    };
    const uint32_t tk = cname.find(".u.") != std::string::npos ? 1u : cname.find(".s.") != std::string::npos ? 2u : 0u;
    // A shader that writes no texture buffer may read a read_write one like the others (no storage table then).
    const bool via_storage =
        is_write || (is_read && is_rw_texbuf_read(inst) && (var_sbuf[tk] != 0 || !tb_written.empty()));
    const bool through_view = !is_atomic && texel_views_complete() && (via_storage ? var_sbuf[tk] : var_tbuf[tk]) != 0;
    // Table entry.
    uint32_t slot = spv.alloc_id();
    emit_slot64(slot, get_val(inst.args[0]), kTexGpuIdBase);
    uint32_t pcp = spv.alloc_id();
    spv.emit_op(65 /* OpAccessChain */, {spv.type_pointer(kSpvStoragePushConstant, t_u64), pcp, var_pc, u32c(4)});
    uint32_t tbl = spv.alloc_id();
    spv.emit_op(61 /* OpLoad */, {t_u64, tbl, pcp});
    uint32_t ent = op2(128 /* OpIAdd */, t_u64, tbl, op2(132 /* OpIMul */, t_u64, slot, spv.const_u64(16)));
    uint32_t base = 0, elems = 0, meta = 0;
    if (through_view) {
        // Only the element count: the view has the address and the format.
        elems = emit_stage_args_load(t_u32, 4, op2(128 /* OpIAdd */, t_u64, ent, spv.const_u64(8)));
    } else if (translator_ab() & kTranslatorAbLegacyTexBufEntry) {
        base = emit_phys_load(t_u64, 8, ent);
        elems = emit_phys_load(t_u32, 4, op2(128, t_u64, ent, spv.const_u64(8)));
        meta = emit_phys_load(t_u32, 4, op2(128, t_u64, ent, spv.const_u64(12)));
    } else {
        // The table always has kMaxBindlessTextures (65536) entries of 16 bytes and the slot is masked to 16 bits, so
        // the entry is inside it: one read-only 16-byte load, no wild-address guard. The runtime never passes 0 for
        // the table (it falls back to the null buffer, as for the StageArgs table). Up to 0.2.16 each of the three
        // fields was a guarded load of its own (~30 instructions per texture-buffer read, vs:afc062497681).
        const uint32_t ev = emit_stage_args_load(t_v4u32, 16, ent);
        const uint32_t lo2 = spv.alloc_id();
        spv.emit_op(79 /* OpVectorShuffle */, {spv.type_vector(t_u32, 2), lo2, ev, ev, 0, 1});
        base = spv.alloc_id();
        spv.emit_op(124 /* OpBitcast */, {t_u64, base, lo2});
        elems = spv.alloc_id();
        spv.emit_op(81 /* OpCompositeExtract */, {t_u32, elems, ev, 2});
        meta = spv.alloc_id();
        spv.emit_op(81 /* OpCompositeExtract */, {t_u32, meta, ev, 3});
    }
    uint32_t bpp = 0, kind = 0;
    if (!through_view) {
        bpp = op2(199 /* OpBitwiseAnd */, t_u32, meta, u32c(0xFF));
        kind = op2(199, t_u32, op2(194 /* OpShiftRightLogical */, t_u32, meta, u32c(8)), u32c(0xFF));
    }
    // Element address (word aligned) and byte shift.
    uint32_t coord = get_val(coord_vi);
    {
        uint32_t ct = mod.values[coord_vi].spv_type ? mod.values[coord_vi].spv_type
                                                    : map_type(mod.values[coord_vi].type_id);
        if (ct != t_u32) {
            uint32_t cv = spv.alloc_id();
            spv.emit_op(113 /* OpUConvert */, {t_u32, cv, coord});
            coord = cv;
        }
    }
    uint32_t inb = op2(176 /* OpULessThan */, t_bool, coord, elems);
    if (through_view) {
        uint32_t slot32 = spv.alloc_id();
        spv.emit_op(113 /* OpUConvert */, {t_u32, slot32, slot});
        if (is_read) {
            uint32_t& f = tb_view_read_fn[via_storage ? 1 : 0][tk];
            if (f == 0) f = spv.alloc_id();
            if (tb_view_read_fn_t == 0) tb_view_read_fn_t = spv.type_function(t_v4u32, {t_u32, t_u32, t_bool});
            uint32_t res = spv.alloc_id();
            spv.emit_op(57 /* OpFunctionCall */, {t_v4u32, res, f, slot32, coord, inb});
            uint32_t carrier = spv.alloc_id();
            spv.emit_op(124 /* OpBitcast */, {t_v4f32, carrier, res});
            if (inst.val_idx != ~0u) pack_v4_result(inst, carrier);
            return true;
        }
        // The colour as 32-bit components of the write's own type, handed over as bits.
        uint32_t bits = get_val(data_vi);
        const uint32_t dt = mod.values[data_vi].spv_type ? mod.values[data_vi].spv_type
                                                         : map_type(mod.values[data_vi].type_id);
        if (dt != t_v4u32) {
            if (dt != t_v4f32) {
                const uint32_t wide = spv.alloc_id();
                spv.emit_op(tk == 0 ? 115 /* OpFConvert */ : tk == 1 ? 113 /* OpUConvert */ : 114 /* OpSConvert */,
                            {tk == 0 ? t_v4f32 : t_v4u32, wide, bits});
                bits = wide;
            }
            if (tk == 0) {
                const uint32_t b = spv.alloc_id();
                spv.emit_op(124 /* OpBitcast */, {t_v4u32, b, bits});
                bits = b;
            }
        }
        uint32_t ok = inb;
        if (thread_inactive != 0) {
            const uint32_t active = spv.alloc_id();
            spv.emit_op(168 /* OpLogicalNot */, {t_bool, active, thread_inactive});
            ok = op2(167 /* OpLogicalAnd */, t_bool, inb, active);
        }
        if (tb_view_write_fn[tk] == 0) tb_view_write_fn[tk] = spv.alloc_id();
        if (tb_view_write_fn_t == 0) tb_view_write_fn_t = spv.type_function(t_void, {t_u32, t_u32, t_bool, t_v4u32});
        spv.emit_op(57 /* OpFunctionCall */, {t_void, spv.alloc_id(), tb_view_write_fn[tk], slot32, coord, ok, bits});
        return true;
    }
    if (is_read && !via_storage && var_tbuf[tk] != 0) {
        // Native view when the entry has one (tb_fetch_fn), the device-address decode otherwise. The element address
        // is computed inside tb_fetch_fn's fallback branch: computed here, the driver kept the 64-bit multiply-add in
        // the native path too (~14 instructions per fetch in the hot G-buffer vertex shaders, v62).
        if (tb_read_fn == 0) {
            tb_read_fn = spv.alloc_id();
            tb_read_fn_t = spv.type_function(t_v4u32, {t_u64, t_bool, t_u32, t_u32, t_u32, t_u64, t_u32});
        }
        if (tb_fetch_fn[tk] == 0) {
            tb_fetch_fn[tk] = spv.alloc_id();
            if (tb_fetch_fn_t == 0) {
                tb_fetch_fn_t =
                    spv.type_function(t_v4u32, {t_u32, t_u32, t_u32, t_u64, t_bool, t_u32, t_u32, t_u64, t_u32});
            }
        }
        uint32_t slot32 = spv.alloc_id();
        spv.emit_op(113 /* OpUConvert */, {t_u32, slot32, slot});
        uint32_t res = spv.alloc_id();
        spv.emit_op(57 /* OpFunctionCall */, {t_v4u32, res, tb_fetch_fn[tk], slot32, coord, meta, base, inb, kind, bpp,
                                              null_bda, u32c(float_res ? 0x3f800000u : 1u)});
        uint32_t ret_carrier = spv.alloc_id();
        spv.emit_op(124 /* OpBitcast */, {t_v4f32, ret_carrier, res});
        if (inst.val_idx != ~0u) pack_v4_result(inst, ret_carrier);
        return true;
    }
    uint32_t waddr = 0, boff32 = 0;
    if (zext_by_join) {
        // 32-bit byte offset (coord < elems, so it is inside the buffer), widened by join (zext_by_join).
        boff32 = op2(132 /* OpIMul */, t_u32, coord, bpp);
        waddr = op2(128 /* OpIAdd */, t_u64, base, zext_u64(op2(199, t_u32, boff32, u32c(~3u))));
    } else {
        uint32_t coord64 = spv.alloc_id();
        spv.emit_op(113 /* OpUConvert */, {t_u64, coord64, coord});
        uint32_t bpp64 = spv.alloc_id();
        spv.emit_op(113 /* OpUConvert */, {t_u64, bpp64, bpp});
        uint32_t boff = op2(132 /* OpIMul */, t_u64, coord64, bpp64);
        waddr = op2(128 /* OpIAdd */, t_u64, base, op2(199, t_u64, boff, spv.const_u64(~3ull)));
        boff32 = spv.alloc_id();
        spv.emit_op(113 /* OpUConvert */, {t_u32, boff32, boff});
    }
    uint32_t sh = op2(132 /* OpIMul */, t_u32, op2(199, t_u32, boff32, u32c(3)), u32c(8));
    uint32_t ret_carrier = 0;
    if (is_read) {
        // Decoded by tb_read_fn: the raw 32-bit kinds take one load, the switch over the other formats sits behind
        // a branch (see tb_read_fn in air_lower.hpp).
        if (tb_read_fn == 0) {
            tb_read_fn = spv.alloc_id();
            tb_read_fn_t = spv.type_function(t_v4u32, {t_u64, t_bool, t_u32, t_u32, t_u32, t_u64, t_u32});
        }
        uint32_t res = spv.alloc_id();
        spv.emit_op(57 /* OpFunctionCall */, {t_v4u32, res, tb_read_fn, waddr, inb, sh, kind, bpp, null_bda,
                                              u32c(float_res ? 0x3f800000u : 1u)});
        ret_carrier = spv.alloc_id();
        spv.emit_op(124 /* OpBitcast */, {t_v4f32, ret_carrier, res});
    } else {
        // Sink for out-of-range writes: the null buffer's write sink, above everything a redirected
        // read (base & (kNullGuardLimit - 1), plus guarded offsets) can reach.
        uint32_t sink = op2(128 /* OpIAdd */, t_u64, null_bda, spv.const_u64(kWriteSinkOffset));
        uint32_t addr = spv.alloc_id();
        spv.emit_op(169 /* OpSelect */, {t_u64, addr, inb, waddr, sink});
        if (thread_inactive != 0) {
            uint32_t a2 = spv.alloc_id();
            spv.emit_op(169 /* OpSelect */, {t_u64, a2, thread_inactive, write_sink, addr});
            addr = a2;
        }
        uint32_t dv = get_val(data_vi);
        uint32_t dt = mod.values[data_vi].spv_type ? mod.values[data_vi].spv_type
                                                  : map_type(mod.values[data_vi].type_id);
        if (is_atomic) {
            uint32_t ptr = spv.alloc_id();
            spv.emit_op(120 /* OpConvertUToPtr */, {spv.type_pointer(kSpvStoragePhysicalStorageBuffer, t_u32), ptr, addr});
            uint32_t v = dv;
            if (is_vec(data_vi)) {
                v = spv.alloc_id();
                spv.emit_op(81 /* OpCompositeExtract */, {t_u32, v, dv, 0});
            }
            uint32_t old = spv.alloc_id();
            spv.emit_op(aop, {t_u32, old, ptr, u32c(1 /* Device */), u32c(0), v});
            uint32_t v4 = spv.alloc_id();
            spv.emit_op(80 /* OpCompositeConstruct */, {t_v4u32, v4, old, u32c(0), u32c(0), u32c(0)});
            ret_carrier = spv.alloc_id();
            spv.emit_op(124 /* OpBitcast */, {t_v4f32, ret_carrier, v4});
        } else {
            // Float and uint views of the color; tb_write_fn encodes the texel for the buffer's kind.
            uint32_t cf = 0, cu = 0;
            bool data_is_float = dt == t_v4f32;
            {
                const uint32_t ti = mod.values[data_vi].type_id;
                if (ti < mod.types.size() && mod.types[ti].kind == AirType::Vector && !mod.types[ti].elems.empty() &&
                    mod.types[ti].elems[0] < mod.types.size()) {
                    const auto k = mod.types[mod.types[ti].elems[0]].kind;
                    data_is_float = k == AirType::Float || k == AirType::Half;
                }
            }
            if (data_is_float) {
                cf = dv;
                if (dt != t_v4f32) {
                    cf = spv.alloc_id();
                    spv.emit_op(115 /* OpFConvert */, {t_v4f32, cf, dv});
                }
                cu = spv.alloc_id();
                spv.emit_op(124 /* OpBitcast */, {t_v4u32, cu, cf});
            } else {
                cu = dv;
                if (dt != t_v4u32) {
                    cu = spv.alloc_id();
                    spv.emit_op(113 /* OpUConvert */, {t_v4u32, cu, dv});
                }
                cf = spv.alloc_id();
                spv.emit_op(112 /* OpConvertUToF */, {t_v4f32, cf, cu});
            }
            if (tb_write_fn == 0) {
                tb_write_fn = spv.alloc_id();
                tb_write_fn_t = spv.type_function(
                    t_void, {t_u64, t_u64, t_bool, t_u32, t_u32, t_u32, t_u64, t_bool, t_v4u32, t_v4f32});
            }
            const uint32_t inact = thread_inactive != 0 ? thread_inactive : spv.const_bool(false);
            spv.emit_op(57 /* OpFunctionCall */, {t_void, spv.alloc_id(), tb_write_fn, addr, waddr, inb, sh, kind, bpp,
                                                  sink, inact, cu, cf});
        }
    }
    if (ret_carrier != 0 && inst.val_idx != ~0u) pack_v4_result(inst, ret_carrier);
    return true;
}

// uvec4 tb_view_read(u32 slot, u32 coord, bool inb): element `coord` of the texture buffer in `slot` through its view,
// as bits: the uniform table (OpImageFetch, the texture cache) or the storage one (OpImageRead). Missing components
// read 0, alpha 1, as in Metal; out of range reads zeros and never fetches past the view.
void AirLowering::emit_tb_view_read_fn(bool storage, uint32_t k) {
    spv.begin_function(t_v4u32, tb_view_read_fn[storage ? 1 : 0][k], tb_view_read_fn_t);
    const uint32_t slot = spv.alloc_id(), coord = spv.alloc_id(), inb = spv.alloc_id();
    spv.emit_op(55 /* OpFunctionParameter */, {t_u32, slot});
    spv.emit_op(55, {t_u32, coord});
    spv.emit_op(55, {t_bool, inb});
    spv.add_label_id(spv.alloc_id());
    const uint32_t t_img = storage ? t_sbuf[k] : t_tbuf[k];
    const uint32_t ptr = spv.alloc_id(), img = spv.alloc_id();
    spv.emit_op(65 /* OpAccessChain */, {spv.type_pointer(kSpvStorageUniformConstant, t_img), ptr,
                                         storage ? var_sbuf[k] : var_tbuf[k], slot});
    spv.add_decorate(ptr, kSpvDecNonUniform);
    spv.emit_op(61 /* OpLoad */, {t_img, img, ptr});
    spv.add_decorate(img, kSpvDecNonUniform);
    const uint32_t c = spv.alloc_id();
    spv.emit_op(169 /* OpSelect */, {t_u32, c, inb, coord, spv.const_u32(0)});
    const uint32_t texel_t = k == 0 ? t_v4f32 : k == 1 ? t_v4u32 : spv.type_vector(t_i32, 4);
    const uint32_t texel = spv.alloc_id();
    spv.emit_op(storage ? 98 /* OpImageRead */ : 95 /* OpImageFetch */, {texel_t, texel, img, c});
    uint32_t bits = texel;
    if (texel_t != t_v4u32) {
        bits = spv.alloc_id();
        spv.emit_op(124 /* OpBitcast */, {t_v4u32, bits, texel});
    }
    const uint32_t inb4 = spv.alloc_id(), out = spv.alloc_id();
    spv.emit_op(80 /* OpCompositeConstruct */, {spv.type_vector(t_bool, 4), inb4, inb, inb, inb, inb});
    spv.emit_op(169 /* OpSelect */, {t_v4u32, out, inb4, bits, spv.const_null(t_v4u32)});
    spv.emit_op(254 /* OpReturnValue */, {out});
    spv.end_function();
}

// void tb_view_write(u32 slot, u32 coord, bool ok, uvec4 bits): stores the texel (its bits, of element type k) through
// the storage view of the texture buffer in `slot`; !ok (out of range, thread outside the grid) stores nothing.
void AirLowering::emit_tb_view_write_fn(uint32_t k) {
    spv.begin_function(t_void, tb_view_write_fn[k], tb_view_write_fn_t);
    const uint32_t slot = spv.alloc_id(), coord = spv.alloc_id(), ok = spv.alloc_id(), bits = spv.alloc_id();
    spv.emit_op(55 /* OpFunctionParameter */, {t_u32, slot});
    spv.emit_op(55, {t_u32, coord});
    spv.emit_op(55, {t_bool, ok});
    spv.emit_op(55, {t_v4u32, bits});
    spv.add_label_id(spv.alloc_id());
    const uint32_t l_do = spv.alloc_id(), l_merge = spv.alloc_id();
    spv.emit_op(247 /* OpSelectionMerge */, {l_merge, 0});
    spv.emit_op(250 /* OpBranchConditional */, {ok, l_do, l_merge});
    spv.add_label_id(l_do);
    const uint32_t ptr = spv.alloc_id(), img = spv.alloc_id();
    spv.emit_op(65 /* OpAccessChain */, {spv.type_pointer(kSpvStorageUniformConstant, t_sbuf[k]), ptr, var_sbuf[k], slot});
    spv.add_decorate(ptr, kSpvDecNonUniform);
    spv.emit_op(61 /* OpLoad */, {t_sbuf[k], img, ptr});
    spv.add_decorate(img, kSpvDecNonUniform);
    uint32_t texel = bits;
    if (k != 1) {
        texel = spv.alloc_id();
        spv.emit_op(124 /* OpBitcast */, {k == 0 ? t_v4f32 : spv.type_vector(t_i32, 4), texel, bits});
    }
    spv.emit_op(99 /* OpImageWrite */, {img, coord, texel});
    spv.emit_op(249 /* OpBranch */, {l_merge});
    spv.add_label_id(l_merge);
    spv.emit_op(253 /* OpReturn */, {});
    spv.end_function();
}

// uvec4 tb_fetch_k(u32 slot, u32 coord, u32 meta, u64 base, bool inb, u32 kind, u32 bpp, u64 null_bda,
// u32 one_bits): the texel bits of element `coord` of the texture buffer in `slot`. With kTexBufViewFlag in `meta` the
// slot has a native uniform texel buffer view (binding kTexelBufferBinding, element type k: float / uint / sint):
// OpImageFetch, i.e. the texture cache and the hardware format decode (missing components read 0, alpha 1, as in
// Metal). Out of range (!inb) returns zeros without fetching past the view. Otherwise tb_read_fn decodes the element
// from its device address (base + coord * bpp, computed only in that branch).
void AirLowering::emit_tb_fetch_fn(uint32_t k) {
    spv.begin_function(t_v4u32, tb_fetch_fn[k], tb_fetch_fn_t);
    const uint32_t slot = spv.alloc_id(), coord = spv.alloc_id(), meta = spv.alloc_id(), base = spv.alloc_id(),
                   inb = spv.alloc_id(), kind = spv.alloc_id(), bpp = spv.alloc_id(), nullp = spv.alloc_id(),
                   one_bits = spv.alloc_id();
    spv.emit_op(55 /* OpFunctionParameter */, {t_u32, slot});
    spv.emit_op(55, {t_u32, coord});
    spv.emit_op(55, {t_u32, meta});
    spv.emit_op(55, {t_u64, base});
    spv.emit_op(55, {t_bool, inb});
    spv.emit_op(55, {t_u32, kind});
    spv.emit_op(55, {t_u32, bpp});
    spv.emit_op(55, {t_u64, nullp});
    spv.emit_op(55, {t_u32, one_bits});
    spv.add_label_id(spv.alloc_id());
    auto op2 = [&](uint16_t opc, uint32_t ty, uint32_t a, uint32_t b) {
        uint32_t r = spv.alloc_id();
        spv.emit_op(opc, {ty, r, a, b});
        return r;
    };
    const uint32_t has_view = op2(171 /* OpINotEqual */, t_bool,
                                  op2(199 /* OpBitwiseAnd */, t_u32, meta, spv.const_u32(kTexBufViewFlag)),
                                  spv.const_u32(0));
    const uint32_t l_nat = spv.alloc_id(), l_emu = spv.alloc_id(), l_merge = spv.alloc_id();
    spv.emit_op(247 /* OpSelectionMerge */, {l_merge, 0});
    spv.emit_op(250 /* OpBranchConditional */, {has_view, l_nat, l_emu});
    // Native view.
    spv.add_label_id(l_nat);
    uint32_t ptr = spv.alloc_id();
    spv.emit_op(65 /* OpAccessChain */, {spv.type_pointer(kSpvStorageUniformConstant, t_tbuf[k]), ptr, var_tbuf[k], slot});
    spv.add_decorate(ptr, kSpvDecNonUniform);
    uint32_t img = spv.alloc_id();
    spv.emit_op(61 /* OpLoad */, {t_tbuf[k], img, ptr});
    spv.add_decorate(img, kSpvDecNonUniform);
    uint32_t c = spv.alloc_id();
    spv.emit_op(169 /* OpSelect */, {t_u32, c, inb, coord, spv.const_u32(0)});
    const uint32_t fetch_t = k == 0 ? t_v4f32 : k == 1 ? t_v4u32 : spv.type_vector(t_i32, 4);
    uint32_t texel = spv.alloc_id();
    spv.emit_op(95 /* OpImageFetch */, {fetch_t, texel, img, c});
    uint32_t bits = texel;
    if (fetch_t != t_v4u32) {
        bits = spv.alloc_id();
        spv.emit_op(124 /* OpBitcast */, {t_v4u32, bits, texel});
    }
    const uint32_t t_bv4 = spv.type_vector(t_bool, 4);
    uint32_t inb4 = spv.alloc_id();
    spv.emit_op(80 /* OpCompositeConstruct */, {t_bv4, inb4, inb, inb, inb, inb});
    uint32_t v_nat = spv.alloc_id();
    spv.emit_op(169 /* OpSelect */, {t_v4u32, v_nat, inb4, bits, spv.const_null(t_v4u32)});
    spv.emit_op(249 /* OpBranch */, {l_merge});
    // Device-address decode.
    spv.add_label_id(l_emu);
    uint32_t waddr = 0, boff32 = 0;
    if (zext_by_join) {  // as in call_texture_buffer
        boff32 = op2(132 /* OpIMul */, t_u32, coord, bpp);
        waddr = op2(128 /* OpIAdd */, t_u64, base, zext_u64(op2(199, t_u32, boff32, spv.const_u32(~3u))));
    } else {
        uint32_t coord64 = spv.alloc_id();
        spv.emit_op(113 /* OpUConvert */, {t_u64, coord64, coord});
        uint32_t bpp64 = spv.alloc_id();
        spv.emit_op(113 /* OpUConvert */, {t_u64, bpp64, bpp});
        const uint32_t boff = op2(132 /* OpIMul */, t_u64, coord64, bpp64);
        waddr = op2(128 /* OpIAdd */, t_u64, base, op2(199, t_u64, boff, spv.const_u64(~3ull)));
        boff32 = spv.alloc_id();
        spv.emit_op(113 /* OpUConvert */, {t_u32, boff32, boff});
    }
    const uint32_t sh = op2(132 /* OpIMul */, t_u32, op2(199, t_u32, boff32, spv.const_u32(3)), spv.const_u32(8));
    uint32_t v_emu = spv.alloc_id();
    spv.emit_op(57 /* OpFunctionCall */, {t_v4u32, v_emu, tb_read_fn, waddr, inb, sh, kind, bpp, nullp, one_bits});
    spv.emit_op(249 /* OpBranch */, {l_merge});
    spv.add_label_id(l_merge);
    const uint32_t out = spv.alloc_id();
    spv.emit_op(245 /* OpPhi */, {t_v4u32, out, v_nat, l_nat, v_emu, l_emu});
    spv.emit_op(254 /* OpReturnValue */, {out});
    spv.end_function();
}

// uvec4 tb_read(u64 waddr, bool inb, u32 sh, u32 kind, u32 bpp, u64 null_bda, u32 one_bits): the texel bits of
// the element whose word is at `waddr` (byte shift `sh`), for texture-buffer kind `kind` (kTexBufKind*, metal_runtime
// texture_buffer_layout). Out of range (!inb) reads the null buffer (zeros). one_bits: the alpha a 1-3 component
// integer / raw read returns (1, or 1.0f bits for a float read).
void AirLowering::emit_tb_read_fn() {
    spv.begin_function(t_v4u32, tb_read_fn, tb_read_fn_t);
    const uint32_t waddr = spv.alloc_id(), inb = spv.alloc_id(), sh = spv.alloc_id(), kind = spv.alloc_id(),
                   bpp = spv.alloc_id(), nullp = spv.alloc_id(), one_bits = spv.alloc_id();
    spv.emit_op(55 /* OpFunctionParameter */, {t_u64, waddr});
    spv.emit_op(55, {t_bool, inb});
    spv.emit_op(55, {t_u32, sh});
    spv.emit_op(55, {t_u32, kind});
    spv.emit_op(55, {t_u32, bpp});
    spv.emit_op(55, {t_u64, nullp});
    spv.emit_op(55, {t_u32, one_bits});
    spv.add_label_id(spv.alloc_id());
    auto u32c = [&](uint32_t c) { return spv.const_u32(c); };
    auto op2 = [&](uint16_t opc, uint32_t ty, uint32_t a, uint32_t b) {
        uint32_t r = spv.alloc_id();
        spv.emit_op(opc, {ty, r, a, b});
        return r;
    };
    const uint32_t t_ptr_u32 = spv.type_pointer(kSpvStoragePhysicalStorageBuffer, t_u32);
    auto load_u32 = [&](uint32_t a) {
        uint32_t p = spv.alloc_id();
        spv.emit_op(120 /* OpConvertUToPtr */, {t_ptr_u32, p, a});
        uint32_t v = spv.alloc_id();
        spv.emit_op(61 /* OpLoad */, {t_u32, v, p, 0x2 /* Aligned */, 4});
        return v;
    };
    auto vec4 = [&](uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
        uint32_t r = spv.alloc_id();
        spv.emit_op(80 /* OpCompositeConstruct */, {t_v4u32, r, a, b, c, d});
        return r;
    };
    uint32_t raddr = spv.alloc_id();
    spv.emit_op(169 /* OpSelect */, {t_u64, raddr, inb, waddr, nullp});
    const uint32_t word = load_u32(raddr);
    const uint32_t z = u32c(0);
    const uint32_t fast = op2(166 /* OpLogicalOr */, t_bool, op2(170 /* OpIEqual */, t_bool, kind, u32c(1)),
                              op2(170, t_bool, kind, u32c(2)));
    const uint32_t l_fast = spv.alloc_id(), l_slow = spv.alloc_id(), l_merge = spv.alloc_id();
    spv.emit_op(247 /* OpSelectionMerge */, {l_merge, 0});
    spv.emit_op(250 /* OpBranchConditional */, {fast, l_fast, l_slow});
    // Raw 32-bit kinds (R32Uint / R32Sint / R32Float).
    spv.add_label_id(l_fast);
    const uint32_t v_fast = vec4(word, z, z, one_bits);
    spv.emit_op(249 /* OpBranch */, {l_merge});
    // Every other kind: decode the element for each kind and select by `kind`.
    spv.add_label_id(l_slow);
    uint32_t res = 0;
    {
        uint32_t b0 = op2(199, t_u32, op2(194, t_u32, word, sh), u32c(0xFF));
        auto byte_k = [&](uint32_t k) { return op2(199, t_u32, op2(194, t_u32, word, u32c(8 * k)), u32c(0xFF)); };
        auto unorm = [&](uint32_t bv) {
            uint32_t f = spv.alloc_id();
            spv.emit_op(112 /* OpConvertUToF */, {t_f32, f, bv});
            uint32_t fs = op2(133 /* OpFMul */, t_f32, f, spv.const_f32(1.0f / 255.0f));
            uint32_t bits = spv.alloc_id();
            spv.emit_op(124 /* OpBitcast */, {t_u32, bits, fs});
            return bits;
        };
        uint32_t v_raw = vec4(word, z, z, one_bits);
        uint32_t v_r8n = vec4(unorm(b0), z, z, u32c(0x3f800000u));
        uint32_t v_r8u = vec4(b0, z, z, one_bits);
        uint32_t v_rgba8n = vec4(unorm(byte_k(0)), unorm(byte_k(1)), unorm(byte_k(2)), unorm(byte_k(3)));
        uint32_t v_rgba8u = vec4(byte_k(0), byte_k(1), byte_k(2), byte_k(3));
        // 16-bit kinds: element = half-word at the (2-byte aligned) shift.
        uint32_t h0 = op2(199, t_u32, op2(194, t_u32, word, sh), u32c(0xFFFF));
        uint32_t h0f = spv.alloc_id();
        spv.emit_op(112 /* OpConvertUToF */, {t_f32, h0f, h0});
        uint32_t r16n = spv.alloc_id();
        spv.emit_op(124 /* OpBitcast */, {t_u32, r16n, op2(133 /* OpFMul */, t_f32, h0f, spv.const_f32(1.0f / 65535.0f))});
        uint32_t h2 = spv.alloc_id();
        spv.emit_op(12 /* OpExtInst */, {spv.type_vector(t_f32, 2), h2, glsl_ext, 62 /* UnpackHalf2x16 */, h0});
        uint32_t hx = spv.alloc_id();
        spv.emit_op(81 /* OpCompositeExtract */, {t_f32, hx, h2, 0});
        uint32_t r16f = spv.alloc_id();
        spv.emit_op(124 /* OpBitcast */, {t_u32, r16f, hx});
        uint32_t v_r16n = vec4(r16n, z, z, u32c(0x3f800000u));
        uint32_t v_r16u = vec4(h0, z, z, one_bits);
        uint32_t v_r16f = vec4(r16f, z, z, u32c(0x3f800000u));
        // Multi-word kinds (bpp 8 / 16, element-aligned so the shift is 0): word k is read only when
        // 4k < bpp and the element is in range, so 4-byte formats never touch memory past their element.
        auto word_k = [&](uint32_t k) {
            uint32_t ok = op2(167 /* OpLogicalAnd */, t_bool, inb, op2(176 /* OpULessThan */, t_bool, u32c(4 * k), bpp));
            uint32_t a = spv.alloc_id();
            spv.emit_op(169 /* OpSelect */, {t_u64, a, ok, op2(128, t_u64, waddr, spv.const_u64(4 * k)), nullp});
            return load_u32(a);
        };
        uint32_t w1 = word_k(1), w2 = word_k(2), w3 = word_k(3);
        const uint32_t t_v2f = spv.type_vector(t_f32, 2);
        const uint32_t t_v2u = spv.type_vector(t_u32, 2);
        // GLSL.std.450 2x16 unpack of `w` -> {x bits, y bits}.
        auto unpack2 = [&](uint32_t ext_op, uint32_t w) {
            uint32_t f2 = spv.alloc_id();
            spv.emit_op(12 /* OpExtInst */, {t_v2f, f2, glsl_ext, ext_op, w});
            uint32_t u2 = spv.alloc_id();
            spv.emit_op(124 /* OpBitcast */, {t_v2u, u2, f2});
            uint32_t x = spv.alloc_id(), y = spv.alloc_id();
            spv.emit_op(81 /* OpCompositeExtract */, {t_u32, x, u2, 0});
            spv.emit_op(81 /* OpCompositeExtract */, {t_u32, y, u2, 1});
            return std::pair<uint32_t, uint32_t>{x, y};
        };
        uint32_t v_rgba8s = 0;
        {
            uint32_t f4 = spv.alloc_id();
            spv.emit_op(12 /* OpExtInst */, {t_v4f32, f4, glsl_ext, 63 /* UnpackSnorm4x8 */, word});
            v_rgba8s = spv.alloc_id();
            spv.emit_op(124 /* OpBitcast */, {t_v4u32, v_rgba8s, f4});
        }
        uint32_t v_rg32 = vec4(word, w1, z, one_bits);
        uint32_t v_rgba32 = vec4(word, w1, w2, w3);
        uint32_t one_f = u32c(0x3f800000u);
        auto two_word = [&](uint32_t ext_op, bool four) {
            auto [x, y] = unpack2(ext_op, word);
            if (!four) return vec4(x, y, z, one_f);
            auto [zz, ww] = unpack2(ext_op, w1);
            return vec4(x, y, zz, ww);
        };
        uint32_t v_rg16f = two_word(62 /* UnpackHalf2x16 */, false);
        uint32_t v_rgba16f = two_word(62, true);
        uint32_t v_rg16s = two_word(60 /* UnpackSnorm2x16 */, false);
        uint32_t v_rgba16s = two_word(60, true);
        uint32_t v_rg16n = two_word(61 /* UnpackUnorm2x16 */, false);
        uint32_t v_rgba16n = two_word(61, true);
        // 16-bit integer pairs: zero- (Uint) or sign-extended (Sint) halves of each word.
        auto lo16 = [&](uint32_t w, bool sgn) {
            if (!sgn) return op2(199, t_u32, w, u32c(0xFFFF));
            return op2(195 /* OpShiftRightArithmetic */, t_u32, op2(196 /* OpShiftLeftLogical */, t_u32, w, u32c(16)), u32c(16));
        };
        auto hi16 = [&](uint32_t w, bool sgn) { return op2(sgn ? 195 : 194, t_u32, w, u32c(16)); };
        uint32_t v_rgba16u = vec4(lo16(word, false), hi16(word, false), lo16(w1, false), hi16(w1, false));
        uint32_t v_rgba16i = vec4(lo16(word, true), hi16(word, true), lo16(w1, true), hi16(w1, true));
        uint32_t v_rg16u = vec4(lo16(word, false), hi16(word, false), z, one_bits);
        uint32_t v_rg16i = vec4(lo16(word, true), hi16(word, true), z, one_bits);
        // 8- and 16-bit signed integers: the sign goes into the upper bits (until 0.3.8 they were read as unsigned).
        auto sext8 = [&](uint32_t bv) {
            return op2(195 /* OpShiftRightArithmetic */, t_u32, op2(196 /* OpShiftLeftLogical */, t_u32, bv, u32c(24)), u32c(24));
        };
        uint32_t v_r8i = vec4(sext8(b0), z, z, one_bits);
        uint32_t v_rgba8i = vec4(sext8(byte_k(0)), sext8(byte_k(1)), sext8(byte_k(2)), sext8(byte_k(3)));
        uint32_t v_r16i = vec4(lo16(h0, true), z, z, one_bits);
        res = v_raw;
        auto pick = [&](uint32_t k, uint32_t v) {
            uint32_t is_k = op2(170 /* OpIEqual */, t_bool, kind, u32c(k));
            uint32_t r = spv.alloc_id();
            spv.emit_op(169 /* OpSelect */, {t_v4u32, r, is_k, v, res});
            res = r;
        };
        pick(3, v_r8n);
        pick(4, v_r8u);
        pick(5, v_rgba8n);
        pick(6, v_rgba8u);
        pick(7, v_r16n);
        pick(8, v_r16u);
        pick(9, v_r16f);
        pick(10, v_rgba8s);
        pick(11, v_rg32);
        pick(12, v_rgba32);
        pick(13, v_rg16f);
        pick(14, v_rgba16f);
        pick(15, v_rg16s);
        pick(16, v_rgba16s);
        pick(17, v_rg16n);
        pick(18, v_rgba16n);
        pick(19, v_rgba16u);
        pick(20, v_rgba16i);
        pick(21, v_rg16u);
        pick(22, v_rg16i);
        pick(kTexBufKindR8Sint, v_r8i);
        pick(kTexBufKindRGBA8Sint, v_rgba8i);
        pick(kTexBufKindR16Sint, v_r16i);
    }
    spv.emit_op(249 /* OpBranch */, {l_merge});
    spv.add_label_id(l_merge);
    const uint32_t out = spv.alloc_id();
    spv.emit_op(245 /* OpPhi */, {t_v4u32, out, v_fast, l_fast, res, l_slow});
    spv.emit_op(254 /* OpReturnValue */, {out});
    spv.end_function();
}

// void tb_write(u64 addr, u64 waddr, bool inb, u32 sh, u32 kind, u32 bpp, u64 sink, bool inactive, uvec4 cu,
// vec4 cf): stores the texel (uint view cu, float view cf) as an element of kind `kind`. addr: the element's word,
// already redirected to `sink` when out of range or the thread is inactive; words 1..3 of multi-word kinds go to
// `sink` likewise.
void AirLowering::emit_tb_write_fn() {
    spv.begin_function(t_void, tb_write_fn, tb_write_fn_t);
    const uint32_t addr = spv.alloc_id(), waddr = spv.alloc_id(), inb = spv.alloc_id(), sh = spv.alloc_id(),
                   kind = spv.alloc_id(), bpp = spv.alloc_id(), sink = spv.alloc_id(), inact = spv.alloc_id(),
                   cu = spv.alloc_id(), cf = spv.alloc_id();
    spv.emit_op(55 /* OpFunctionParameter */, {t_u64, addr});
    spv.emit_op(55, {t_u64, waddr});
    spv.emit_op(55, {t_bool, inb});
    spv.emit_op(55, {t_u32, sh});
    spv.emit_op(55, {t_u32, kind});
    spv.emit_op(55, {t_u32, bpp});
    spv.emit_op(55, {t_u64, sink});
    spv.emit_op(55, {t_bool, inact});
    spv.emit_op(55, {t_v4u32, cu});
    spv.emit_op(55, {t_v4f32, cf});
    spv.add_label_id(spv.alloc_id());
    auto u32c = [&](uint32_t c) { return spv.const_u32(c); };
    auto op2 = [&](uint16_t opc, uint32_t ty, uint32_t a, uint32_t b) {
        uint32_t r = spv.alloc_id();
        spv.emit_op(opc, {ty, r, a, b});
        return r;
    };
    auto comp = [&](uint32_t v, uint32_t ty, uint32_t k) {
        uint32_t r = spv.alloc_id();
        spv.emit_op(81 /* OpCompositeExtract */, {ty, r, v, k});
        return r;
    };
    const uint32_t t_ptr_u32 = spv.type_pointer(kSpvStoragePhysicalStorageBuffer, t_u32);
    const uint32_t ptr = spv.alloc_id();
    spv.emit_op(120 /* OpConvertUToPtr */, {t_ptr_u32, ptr, addr});
    const uint32_t fast = op2(166 /* OpLogicalOr */, t_bool, op2(170 /* OpIEqual */, t_bool, kind, u32c(1)),
                              op2(170, t_bool, kind, u32c(2)));
    const uint32_t l_fast = spv.alloc_id(), l_slow = spv.alloc_id(), l_merge = spv.alloc_id();
    spv.emit_op(247 /* OpSelectionMerge */, {l_merge, 0});
    spv.emit_op(250 /* OpBranchConditional */, {fast, l_fast, l_slow});
    // Raw 32-bit kinds: the element is the whole word.
    spv.add_label_id(l_fast);
    spv.emit_op(62 /* OpStore */, {ptr, comp(cu, t_u32, 0), 0x2 /* Aligned */, 4});
    spv.emit_op(249 /* OpBranch */, {l_merge});
    // Every other kind: encode the texel for each kind, then merge it into its word: full-word kinds replace the
    // word (AND 0, OR value), byte / half-word kinds clear and set their part (atomically: neighbours share it).
    spv.add_label_id(l_slow);
    {
        uint32_t w_raw = comp(cu, t_u32, 0);
        uint32_t packn = spv.alloc_id();
        spv.emit_op(12 /* OpExtInst */, {t_u32, packn, glsl_ext, 55 /* PackUnorm4x8 */, cf});
        auto ubyte = [&](uint32_t k) {
            return op2(196 /* OpShiftLeftLogical */, t_u32, op2(199, t_u32, comp(cu, t_u32, k), u32c(0xFF)),
                       u32c(8 * k));
        };
        uint32_t w_rgba8u = op2(197, t_u32, op2(197, t_u32, ubyte(0), ubyte(1)), op2(197, t_u32, ubyte(2), ubyte(3)));
        uint32_t b_n = op2(199, t_u32, packn, u32c(0xFF));          // R8Unorm byte
        uint32_t b_u = op2(199, t_u32, w_raw, u32c(0xFF));          // R8Uint byte
        auto is_k = [&](uint32_t k) { return op2(170 /* OpIEqual */, t_bool, kind, u32c(k)); };
        auto sel = [&](uint32_t c, uint32_t a, uint32_t b) {
            uint32_t r = spv.alloc_id();
            spv.emit_op(169 /* OpSelect */, {t_u32, r, c, a, b});
            return r;
        };
        uint32_t byte_v = sel(is_k(3), b_n, b_u);
        // 16-bit kinds (7 R16Unorm, 8 R16Uint/Sint, 9 R16Float): half-word value.
        const uint32_t t_v2f32 = spv.type_vector(t_f32, 2);
        uint32_t c2 = spv.alloc_id();
        spv.emit_op(79 /* OpVectorShuffle */, {t_v2f32, c2, cf, cf, 0, 0xFFFFFFFFu});
        uint32_t c2z = spv.alloc_id();
        spv.emit_op(82 /* OpCompositeInsert */, {t_v2f32, c2z, spv.const_f32(0.0f), c2, 1});
        uint32_t pack16n = spv.alloc_id();
        spv.emit_op(12 /* OpExtInst */, {t_u32, pack16n, glsl_ext, 57 /* PackUnorm2x16 */, c2z});
        uint32_t pack16f = spv.alloc_id();
        spv.emit_op(12 /* OpExtInst */, {t_u32, pack16f, glsl_ext, 58 /* PackHalf2x16 */, c2z});
        uint32_t half_v = op2(199, t_u32, sel(is_k(7), pack16n, sel(is_k(9), pack16f, w_raw)), u32c(0xFFFF));
        uint32_t is_half = op2(166 /* OpLogicalOr */, t_bool, op2(166, t_bool, is_k(7), is_k(kTexBufKindR16Sint)),
                               op2(166, t_bool, is_k(8), is_k(9)));
        // Multi-component kinds 10..18: first word packed from xy (or all four for RGBA8Snorm).
        uint32_t xy = spv.alloc_id(), zw = spv.alloc_id();
        spv.emit_op(79 /* OpVectorShuffle */, {t_v2f32, xy, cf, cf, 0, 1});
        spv.emit_op(79 /* OpVectorShuffle */, {t_v2f32, zw, cf, cf, 2, 3});
        auto pack2 = [&](uint32_t ext_op, uint32_t v2) {
            uint32_t r = spv.alloc_id();
            spv.emit_op(12 /* OpExtInst */, {t_u32, r, glsl_ext, ext_op, v2});
            return r;
        };
        uint32_t packs4 = spv.alloc_id();
        spv.emit_op(12 /* OpExtInst */, {t_u32, packs4, glsl_ext, 54 /* PackSnorm4x8 */, cf});
        auto either = [&](uint32_t a, uint32_t b) { return op2(166 /* OpLogicalOr */, t_bool, is_k(a), is_k(b)); };
        // 16-bit integer pairs (kinds 19..22): (a & 0xFFFF) | (b << 16).
        auto pair16 = [&](uint32_t a, uint32_t b) {
            return op2(197 /* OpBitwiseOr */, t_u32, op2(199, t_u32, comp(cu, t_u32, a), u32c(0xFFFF)),
                       op2(196 /* OpShiftLeftLogical */, t_u32, comp(cu, t_u32, b), u32c(16)));
        };
        uint32_t is_i16 = op2(166, t_bool, either(19, 20), either(21, 22));
        uint32_t word_v = sel(is_k(5), packn, sel(either(6, kTexBufKindRGBA8Sint), w_rgba8u, sel(is_i16, pair16(0, 1),
                          sel(is_k(10), packs4,
                          sel(either(13, 14), pack2(58 /* PackHalf2x16 */, xy),
                          sel(either(15, 16), pack2(56 /* PackSnorm2x16 */, xy),
                          sel(either(17, 18), pack2(57 /* PackUnorm2x16 */, xy), w_raw)))))));
        // Words 1..3 (only for bpp > 4k; otherwise, out of range or inactive -> sink).
        {
            uint32_t word1 = sel(is_k(14), pack2(58, zw), sel(is_k(16), pack2(56, zw),
                             sel(is_k(18), pack2(57, zw), sel(either(19, 20), pair16(2, 3), comp(cu, t_u32, 1)))));
            const uint32_t words[3] = {word1, comp(cu, t_u32, 2), comp(cu, t_u32, 3)};
            for (uint32_t k = 1; k <= 3; ++k) {
                uint32_t ok = op2(167 /* OpLogicalAnd */, t_bool, inb, op2(176 /* OpULessThan */, t_bool, u32c(4 * k), bpp));
                uint32_t ak = spv.alloc_id();
                spv.emit_op(169 /* OpSelect */, {t_u64, ak, ok, op2(128, t_u64, waddr, spv.const_u64(4 * k)), sink});
                uint32_t a2 = spv.alloc_id();
                spv.emit_op(169 /* OpSelect */, {t_u64, a2, inact, sink, ak});
                uint32_t pk = spv.alloc_id();
                spv.emit_op(120 /* OpConvertUToPtr */, {t_ptr_u32, pk, a2});
                spv.emit_op(62 /* OpStore */, {pk, words[k - 1], 0x2 /* Aligned */, 4});
            }
        }
        uint32_t is_byte = op2(166 /* OpLogicalOr */, t_bool, is_k(3), either(4, kTexBufKindR8Sint));
        uint32_t bmask = op2(196, t_u32, sel(is_half, u32c(0xFFFF), u32c(0xFF)), sh);
        uint32_t nmask = spv.alloc_id();
        spv.emit_op(200 /* OpNot */, {t_u32, nmask, bmask});
        uint32_t is_sub = op2(166, t_bool, is_byte, is_half);
        uint32_t and_m = sel(is_sub, nmask, u32c(0));
        uint32_t or_v = sel(is_sub, op2(196, t_u32, sel(is_half, half_v, byte_v), sh), word_v);
        uint32_t r1 = spv.alloc_id(), r2 = spv.alloc_id();
        spv.emit_op(240 /* OpAtomicAnd */, {t_u32, r1, ptr, u32c(1 /* Device */), u32c(0), and_m});
        spv.emit_op(241 /* OpAtomicOr */, {t_u32, r2, ptr, u32c(1 /* Device */), u32c(0), or_v});
    }
    spv.emit_op(249 /* OpBranch */, {l_merge});
    spv.add_label_id(l_merge);
    spv.emit_op(253 /* OpReturn */, {});
    spv.end_function();
}

// The bindless tables of texture buffers the shader needs: uniform texel buffers for its reads, storage ones for its
// writes and for reads of a texture it writes too.
void AirLowering::declare_texture_buffers() {
    if (!texel_buffer_views()) return;
    bool atomics = false;
    auto name_of = [&](const AirInst& ins) -> const std::string* {
        if (ins.rec_code != 34 /* CALL */ || ins.callee_val_idx >= mod.values.size() || ins.args.empty()) return nullptr;
        return &mod.values[ins.callee_val_idx].name;
    };
    for (const auto& ins : mod.insts) {
        const std::string* n = name_of(ins);
        if (!n) continue;
        const bool atomic = n->rfind("air.atomic_", 0) == 0 && n->find("_explicit_texture_buffer_1d") != std::string::npos;
        if (atomic || n->rfind("air.write_texture_buffer_1d", 0) == 0) tb_written.insert(ins.args[0]);
        atomics |= atomic;
    }
    // Atomics stay on device addresses, so every other access of a texture the shader writes stays with them: the two
    // ways are not ordered against each other within a dispatch.
    const bool storage = texel_buffer_writes() && !atomics;
    bool want[3] = {false, false, false}, want_s[3] = {false, false, false}, rw_reads = false;
    for (const auto& ins : mod.insts) {
        const std::string* n = name_of(ins);
        if (!n) continue;
        const uint32_t k = n->find(".u.") != std::string::npos ? 1 : n->find(".s.") != std::string::npos ? 2 : 0;
        if (n->rfind("air.read_texture_buffer_1d", 0) == 0) {
            const bool rw = is_rw_texbuf_read(ins);
            rw_reads |= rw;
            (rw ? want_s : want)[k] = true;
        } else if (n->rfind("air.write_texture_buffer_1d", 0) == 0) {
            want_s[k] = true;
        }
    }
    // With the decode next to the fetch (tb_fetch_fn) only a shader that writes no texture buffer fetches: the others
    // use device addresses throughout, as they always did without complete views.
    if (!texel_views_complete() && !tb_written.empty()) return;
    const bool coherent = has_tex_fence || rw_reads;
    if (!storage && tb_written.empty()) {
        for (uint32_t k = 0; k < 3; ++k) want[k] |= want_s[k];
    }
    // access::read textures (want): Metal does not let the shader's own writes reach them, so the texture cache is
    // right for them in a shader that writes others, too. Niagara's kernels read that way 60 times for each read of
    // a buffer they write.
    const uint32_t elem_t[3] = {t_f32, t_u32, t_i32};
    auto declare = [&](bool st, uint32_t k) {
        uint32_t& t = st ? t_sbuf[k] : t_tbuf[k];
        uint32_t& v = st ? var_sbuf[k] : var_tbuf[k];
        t = spv.type_image(elem_t[k], 5 /* DimBuffer */, 0, 0, 0, st ? 2 /* storage */ : 1 /* sampled */, 0 /* Unknown */);
        v = spv.add_variable(spv.type_pointer(kSpvStorageUniformConstant, spv.type_runtime_array(t)),
                             kSpvStorageUniformConstant);
        spv.add_decorate(v, kSpvDecDescriptorSet, {0});
        spv.add_decorate(v, kSpvDecBinding, {st ? kStorageTexelBufferBinding : kTexelBufferBinding});
        if (st && coherent) spv.add_decorate(v, 23 /* Coherent */);
        iface_vars.push_back(v);
    };
    if (want[0] || want[1] || want[2]) {
        spv.add_capability(46 /* SampledBuffer */);
        spv.add_capability(5304 /* UniformTexelBufferArrayDynamicIndexing */);
        spv.add_capability(5311 /* UniformTexelBufferArrayNonUniformIndexing */);
        for (uint32_t k = 0; k < 3; ++k) {
            if (want[k]) declare(false, k);
        }
    }
    if (storage && (want_s[0] || want_s[1] || want_s[2])) {
        spv.add_capability(47 /* ImageBuffer */);
        spv.add_capability(55 /* StorageImageReadWithoutFormat */);
        spv.add_capability(56 /* StorageImageWriteWithoutFormat */);
        spv.add_capability(5305 /* StorageTexelBufferArrayDynamicIndexing */);
        spv.add_capability(5312 /* StorageTexelBufferArrayNonUniformIndexing */);
        for (uint32_t k = 0; k < 3; ++k) {
            if (want_s[k]) declare(true, k);
        }
    }
}

// Storage images, 3D / cube / depth-compare textures and integer views, declared for the texture functions the shader calls.
void AirLowering::declare_images() {
    for (const auto& ins : mod.insts) {
        if (ins.rec_code != 34 /* CALL */ || ins.callee_val_idx >= mod.values.size() || ins.args.empty()) continue;
        const std::string& n = mod.values[ins.callee_val_idx].name;
        if (n.rfind("air.fence_texture", 0) == 0) {
            has_tex_fence = true;
            rw_tex_vals.insert(ins.args[0]);
        } else if (n.rfind("air.write_texture_2d", 0) == 0 || n.rfind("air.write_texture_3d", 0) == 0 ||
                   n.rfind("air.write_texture_1d", 0) == 0 ||
                   (n.rfind("air.atomic_", 0) == 0 && (n.find("_explicit_texture_2d") != std::string::npos ||
                                                       n.find("_explicit_texture_3d") != std::string::npos))) {
            rw_tex_vals.insert(ins.args[0]);
        }
    }
    {
        bool want_f = false, want_u = false, want_s = false;
        bool want3_f = false, want3_u = false, want3_s = false;
        bool want_w = false, want_r = false, want_atom = false, want_atom3 = false, want_atom64 = false;
        for (const auto& ins : mod.insts) {
            if (ins.rec_code != 34 /* CALL */ || ins.callee_val_idx >= mod.values.size()) continue;
            const std::string& n = mod.values[ins.callee_val_idx].name;
            const bool is_uint = n.find(".u.") != std::string::npos;
            const bool is_sint = n.find(".s.") != std::string::npos;
            if (n.rfind("air.atomic_", 0) == 0 && n.find("_explicit_texture_2d") != std::string::npos) {
                (n.find("i64") != std::string::npos ? want_atom64 : want_atom) = true;
                continue;
            }
            if (n.rfind("air.atomic_", 0) == 0 && n.find("_explicit_texture_3d") != std::string::npos) {
                want_atom3 = true;
                continue;
            }
            if (n.rfind("air.write_texture_3d", 0) == 0) {
                want_w = true;
                (is_sint ? want3_s : (is_uint ? want3_u : want3_f)) = true;
                continue;
            }
            if (n.rfind("air.write_texture_2d", 0) == 0 || n.rfind("air.write_texture_1d", 0) == 0) {
                want_w = true;
                (is_sint ? want_s : (is_uint ? want_u : want_f)) = true;
                continue;
            }
            if (is_rw_tex_read_3d(ins, n)) {
                want_r = true;
                (is_sint ? want3_s : (is_uint ? want3_u : want3_f)) = true;
                continue;
            }
            if (is_rw_tex_read_2d(ins, n)) {
                want_r = true;
                (is_sint ? want_s : (is_uint ? want_u : want_f)) = true;
            }
        }
        const bool want_coherent = has_tex_fence || (want_r && (want_w || want_atom || want_atom3 || want_atom64));
        auto declare_storage = [&](uint32_t sampled_t, uint32_t dim, uint32_t arrayed, uint32_t binding,
                                   uint32_t& out_t, uint32_t& out_var) {
            out_t = spv.type_image(sampled_t, dim, 0, arrayed, 0, 2 /* storage */, 0 /* Unknown */);
            out_var = spv.add_variable(spv.type_pointer(kSpvStorageUniformConstant, spv.type_runtime_array(out_t)),
                                       kSpvStorageUniformConstant);
            spv.add_decorate(out_var, kSpvDecDescriptorSet, {0});
            spv.add_decorate(out_var, kSpvDecBinding, {binding});
            if (want_coherent) spv.add_decorate(out_var, 23 /* Coherent */);
            iface_vars.push_back(out_var);
        };
        if (want3_f) declare_storage(t_f32, 2 /* Dim3D */, 0, 5, t_simg3d_f, var_simg3d_f);
        if (want3_u) declare_storage(t_u32, 2 /* Dim3D */, 0, 5, t_simg3d_u, var_simg3d_u);
        if (want3_s) declare_storage(t_i32, 2 /* Dim3D */, 0, 5, t_simg3d_s, var_simg3d_s);
        if (want_w) spv.add_capability(56 /* StorageImageWriteWithoutFormat */);
        if (want_r) spv.add_capability(55 /* StorageImageReadWithoutFormat */);
        if (want_w || want_r || want_atom || want_atom3 || (want_atom64 && image_atomic64())) {
            spv.add_capability(5309 /* StorageImageArrayNonUniformIndexing */);
        }
        if (want_atom64 && image_atomic64()) {
            // ulong texture atomics (UE5 Nanite's visibility buffer): R64ui images of binding kR64Binding, the R64_UINT
            // views of RG32Uint / RG32Sint storage textures (VK_EXT_shader_image_atomic_int64).
            spv.add_extension("SPV_EXT_shader_image_int64");
            spv.add_capability(11 /* Int64 */);
            spv.add_capability(12 /* Int64Atomics */);
            spv.add_capability(5016 /* Int64ImageEXT */);
            t_simg_r64u = spv.type_image(t_u64, 1 /* 2D */, 0, 1 /* arrayed */, 0, 2 /* storage */, 40 /* R64ui */);
            var_simg_r64u = spv.add_variable(spv.type_pointer(kSpvStorageUniformConstant, spv.type_runtime_array(t_simg_r64u)),
                                             kSpvStorageUniformConstant);
            spv.add_decorate(var_simg_r64u, kSpvDecDescriptorSet, {0});
            spv.add_decorate(var_simg_r64u, kSpvDecBinding, {kR64Binding});
            if (want_coherent) spv.add_decorate(var_simg_r64u, 23 /* Coherent */);
            iface_vars.push_back(var_simg_r64u);
        }
        if (want_atom) {
            t_simg_r32u = spv.type_image(t_u32, 1 /* 2D */, 0, 1 /* arrayed */, 0, 2 /* storage */, 33 /* R32ui */);
            var_simg_r32u = spv.add_variable(spv.type_pointer(kSpvStorageUniformConstant, spv.type_runtime_array(t_simg_r32u)),
                                             kSpvStorageUniformConstant);
            spv.add_decorate(var_simg_r32u, kSpvDecDescriptorSet, {0});
            spv.add_decorate(var_simg_r32u, kSpvDecBinding, {2});
            if (want_coherent) spv.add_decorate(var_simg_r32u, 23 /* Coherent */);
            iface_vars.push_back(var_simg_r32u);
        }
        if (want_atom3) {  // 3D atomic textures (UE5 virtual shadow maps: CompositeObjectsIntoPagesCS)
            t_simg3d_r32u = spv.type_image(t_u32, 2 /* 3D */, 0, 0, 0, 2 /* storage */, 33 /* R32ui */);
            var_simg3d_r32u = spv.add_variable(
                spv.type_pointer(kSpvStorageUniformConstant, spv.type_runtime_array(t_simg3d_r32u)), kSpvStorageUniformConstant);
            spv.add_decorate(var_simg3d_r32u, kSpvDecDescriptorSet, {0});
            spv.add_decorate(var_simg3d_r32u, kSpvDecBinding, {5});
            if (want_coherent) spv.add_decorate(var_simg3d_r32u, 23 /* Coherent */);
            iface_vars.push_back(var_simg3d_r32u);
        }
        if (want_f) declare_storage(t_f32, 1 /* 2D */, 1 /* arrayed */, 2, t_simg_f, var_simg_f);
        if (want_u) declare_storage(t_u32, 1 /* 2D */, 1 /* arrayed */, 2, t_simg_u, var_simg_u);
        if (want_s) declare_storage(t_i32, 1 /* 2D */, 1 /* arrayed */, 2, t_simg_s, var_simg_s);
    }
    declare_texture_buffers();
    {
        bool want_3d = false, want_cube = false;
        for (const auto& ins : mod.insts) {
            if (ins.rec_code != 34 /* CALL */ || ins.callee_val_idx >= mod.values.size()) continue;
            const std::string& n = mod.values[ins.callee_val_idx].name;
            if (n.rfind("air.sample_texture_3d", 0) == 0 ||
                (n.rfind("air.read_texture_3d", 0) == 0 && !is_rw_tex_read_3d(ins, n)) ||
                n.rfind("air.get_num_mip_levels_texture_3d", 0) == 0 || n.rfind("air.get_width_texture_3d", 0) == 0 ||
                n.rfind("air.get_height_texture_3d", 0) == 0 || n.rfind("air.get_depth_texture_3d", 0) == 0) {
                want_3d = true;
            }
            if (n.rfind("air.sample_texture_cube", 0) == 0 || n.rfind("air.sample_depth_cube", 0) == 0 ||
                n.rfind("air.get_width_texture_cube", 0) == 0 || n.rfind("air.get_height_texture_cube", 0) == 0 ||
                n.rfind("air.get_array_size_texture_cube_array", 0) == 0 ||
                n.rfind("air.get_num_mip_levels_texture_cube", 0) == 0) {
                want_cube = true;
            }
        }
        if (want_3d) {
            t_img3d = spv.type_image(t_f32, 2 /* Dim3D */, 0, 0, 0, 1 /* sampled */, 0 /* Unknown */);
            var_tex3d = spv.add_variable(spv.type_pointer(kSpvStorageUniformConstant, spv.type_runtime_array(t_img3d)),
                                         kSpvStorageUniformConstant);
            spv.add_decorate(var_tex3d, kSpvDecDescriptorSet, {0});
            spv.add_decorate(var_tex3d, kSpvDecBinding, {3});
            t_sampled_img3d = spv.type_sampled_image(t_img3d);
            iface_vars.push_back(var_tex3d);
        }
        if (want_cube) {
            spv.add_capability(45 /* SampledCubeArray */);
            t_imgcube = spv.type_image(t_f32, 3 /* DimCube */, 0, 1 /* arrayed */, 0, 1 /* sampled */, 0 /* Unknown */);
            var_texcube = spv.add_variable(spv.type_pointer(kSpvStorageUniformConstant, spv.type_runtime_array(t_imgcube)),
                                           kSpvStorageUniformConstant);
            spv.add_decorate(var_texcube, kSpvDecDescriptorSet, {0});
            spv.add_decorate(var_texcube, kSpvDecBinding, {4});
            t_sampled_imgcube = spv.type_sampled_image(t_imgcube);
            iface_vars.push_back(var_texcube);
        }
    }
    {
        bool want_cmp = false, want_cmp_cube = false;
        for (const auto& ins : mod.insts) {
            if (ins.rec_code != 34 /* CALL */ || ins.callee_val_idx >= mod.values.size()) continue;
            const std::string& n = mod.values[ins.callee_val_idx].name;
            if (n.rfind("air.sample_compare_depth_2d", 0) == 0 || n.rfind("air.gather_compare_depth_2d", 0) == 0) {
                want_cmp = true;
            }
            if (n.rfind("air.sample_compare_depth_cube", 0) == 0) want_cmp_cube = true;
        }
        if (want_cmp) {
            t_img2d_arr_depth = spv.type_image(t_f32, 1 /* Dim2D */, 1 /* depth */, 1 /* arrayed */, 0, 1 /* sampled */,
                                               0 /* Unknown */);
            var_tex_depth = spv.add_variable(
                spv.type_pointer(kSpvStorageUniformConstant, spv.type_runtime_array(t_img2d_arr_depth)),
                kSpvStorageUniformConstant);
            spv.add_decorate(var_tex_depth, kSpvDecDescriptorSet, {0});
            spv.add_decorate(var_tex_depth, kSpvDecBinding, {6});
            t_sampled_img_depth = spv.type_sampled_image(t_img2d_arr_depth);
            iface_vars.push_back(var_tex_depth);
        }
        if (want_cmp_cube) {
            // Shadow cube maps (UE4 point / spot light shadows): the cube-array views of binding 4, as Depth=1 images.
            spv.add_capability(45 /* SampledCubeArray */);
            t_imgcube_depth = spv.type_image(t_f32, 3 /* DimCube */, 1 /* depth */, 1 /* arrayed */, 0, 1 /* sampled */,
                                             0 /* Unknown */);
            var_texcube_depth = spv.add_variable(
                spv.type_pointer(kSpvStorageUniformConstant, spv.type_runtime_array(t_imgcube_depth)),
                kSpvStorageUniformConstant);
            spv.add_decorate(var_texcube_depth, kSpvDecDescriptorSet, {0});
            spv.add_decorate(var_texcube_depth, kSpvDecBinding, {4});
            t_sampled_imgcube_depth = spv.type_sampled_image(t_imgcube_depth);
            iface_vars.push_back(var_texcube_depth);
        }
        if (want_cmp || want_cmp_cube) {
            var_cmp_samplers = spv.add_variable(spv.type_pointer(kSpvStorageUniformConstant, t_smp_rarray),
                                                kSpvStorageUniformConstant);
            spv.add_decorate(var_cmp_samplers, kSpvDecDescriptorSet, {0});
            spv.add_decorate(var_cmp_samplers, kSpvDecBinding, {7});
            iface_vars.push_back(var_cmp_samplers);
        }
    }
    {
        bool want_u = false, want_s = false;
        bool want3_i[2] = {false, false}, want_cube_i[2] = {false, false};  // [0] uint, [1] int
        for (const auto& ins : mod.insts) {
            if (ins.rec_code != 34 /* CALL */ || ins.callee_val_idx >= mod.values.size()) continue;
            const std::string& n = mod.values[ins.callee_val_idx].name;
            const bool is_u = n.find(".u.") != std::string::npos, is_s = n.find(".s.") != std::string::npos;
            if (!is_u && !is_s) continue;
            if (n.rfind("air.sample_texture_cube", 0) == 0) {
                want_cube_i[is_s ? 1 : 0] = true;
                continue;
            }
            if (n.rfind("air.sample_texture_3d", 0) == 0 ||
                (n.rfind("air.read_texture_3d", 0) == 0 && !is_rw_tex_read_3d(ins, n))) {
                want3_i[is_s ? 1 : 0] = true;
                continue;
            }
            if (n.rfind("air.read_texture_2d", 0) != 0 && n.rfind("air.gather_texture_2d", 0) != 0 &&
                n.rfind("air.read_texture_1d", 0) != 0 && n.rfind("air.sample_texture_2d", 0) != 0 &&
                n.rfind("air.sample_texture_1d", 0) != 0) {
                continue;
            }
            if (is_rw_tex_read_2d(ins, n)) continue;
            (is_s ? want_s : want_u) = true;
        }
        auto declare_int_view = [&](uint32_t elem_t, uint32_t& out_t, uint32_t& out_var, uint32_t dim = 1 /* Dim2D */,
                                    uint32_t arrayed = 1, uint32_t binding = 0) {
            out_t = spv.type_image(elem_t, dim, 0, arrayed, 0, 1 /* sampled */, 0 /* Unknown */);
            out_var = spv.add_variable(spv.type_pointer(kSpvStorageUniformConstant, spv.type_runtime_array(out_t)),
                                       kSpvStorageUniformConstant);
            spv.add_decorate(out_var, kSpvDecDescriptorSet, {0});
            spv.add_decorate(out_var, kSpvDecBinding, {binding});
            iface_vars.push_back(out_var);
        };
        for (uint32_t k = 0; k < 2; ++k) {
            if (want3_i[k]) declare_int_view(k ? t_i32 : t_u32, t_img3d_i[k], var_tex3d_i[k], 2 /* Dim3D */, 0, 3);
            if (want_cube_i[k]) declare_int_view(k ? t_i32 : t_u32, t_imgcube_i[k], var_texcube_i[k], 3 /* DimCube */, 1, 4);
        }
        if (want_u) declare_int_view(t_u32, t_img2d_arr_u, var_tex_u);
        if (want_s) declare_int_view(t_i32, t_img2d_arr_s, var_tex_s);
    }
}

}  // namespace machlator::gfx::metal::air
