// Stage interface.
//
// Vertex / fragment inputs and outputs, kernel parameters and compute built-ins (thread position, SIMD
// group ids), the compute grid clip and RET (writing the stage outputs).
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

// Compute built-ins, all produced as uint3 then adapted to the declared parameter type.
bool AirLowering::is_compute_builtin(const std::string& s) {
    static const char* const kNames[] = {
        "air.thread_position_in_grid", "air.thread_position_in_threadgroup", "air.threadgroup_position_in_grid",
        "air.thread_index_in_threadgroup", "air.threads_per_threadgroup", "air.threadgroups_per_grid",
        "air.threads_per_grid", "air.thread_index_in_simdgroup", "air.simdgroup_index_in_threadgroup",
        "air.thread_index_in_quadgroup", "air.threads_per_simdgroup"};
    for (const char* n : kNames) {
        if (s == n) return true;
    }
    return false;
}

uint32_t AirLowering::load_u32_builtin(uint32_t var) {
    uint32_t id = spv.alloc_id();
    spv.emit_op(61 /* OpLoad */, {t_u32, id, var});
    return id;
}

uint32_t AirLowering::splat_x(uint32_t s) {
    uint32_t id = spv.alloc_id();
    spv.emit_op(80 /* OpCompositeConstruct */, {t_v3u32, id, s, spv.const_u32(0), spv.const_u32(0)});
    return id;
}

uint32_t AirLowering::load_compute_builtin_u3(const std::string& s) {
    uint32_t id = 0;
    if (s == "air.thread_position_in_grid" || s == "air.thread_position_in_threadgroup" ||
        s == "air.threadgroup_position_in_grid" || s == "air.threadgroups_per_grid") {
        uint32_t var = s == "air.thread_position_in_grid" ? in_gid
                     : s == "air.thread_position_in_threadgroup" ? in_lid
                     : s == "air.threadgroup_position_in_grid" ? in_wgid : in_nwg;
        id = spv.alloc_id();
        spv.emit_op(61 /* OpLoad */, {t_v3u32, id, var});
    } else if (s == "air.threads_per_threadgroup") {
        id = wg_size_const;
    } else if (s == "air.threads_per_grid") {
        uint32_t nwg = spv.alloc_id();
        spv.emit_op(61 /* OpLoad */, {t_v3u32, nwg, in_nwg});
        const uint32_t whole = spv.alloc_id();
        spv.emit_op(132 /* OpIMul */, {t_v3u32, whole, nwg, wg_size_const});
        // dispatchThreads: the grid as the game gave it (StageArgs grid_size, x != 0), not rounded up to whole threadgroups.
        const uint32_t gaddr = spv.alloc_id();
        spv.emit_op(128 /* OpIAdd */, {t_u64, gaddr, stage_args_bda, spv.const_u64(kStageArgsGridOffset)});
        const uint32_t grid = emit_stage_args_load(t_v3u32, 4, gaddr);
        const uint32_t gx = spv.alloc_id(), has = spv.alloc_id(), has3 = spv.alloc_id();
        const uint32_t t_v3b = spv.type_vector(t_bool, 3);
        spv.emit_op(81 /* OpCompositeExtract */, {t_u32, gx, grid, 0});
        spv.emit_op(171 /* OpINotEqual */, {t_bool, has, gx, spv.const_u32(0)});
        spv.emit_op(80 /* OpCompositeConstruct */, {t_v3b, has3, has, has, has});
        id = spv.alloc_id();
        spv.emit_op(169 /* OpSelect */, {t_v3u32, id, has3, grid, whole});
    } else if (s == "air.thread_index_in_threadgroup") {
        id = splat_x(load_u32_builtin(in_lidx));
    } else if (s == "air.thread_index_in_simdgroup" && in_sg_lane) {
        // 32-lane SIMD-group model (see var_sg_lane): lane within the 32-lane cluster.
        uint32_t l = spv.alloc_id();
        spv.emit_op(199 /* OpBitwiseAnd */, {t_u32, l, load_u32_builtin(in_sg_lane), spv.const_u32(31)});
        id = splat_x(l);
    } else if (s == "air.simdgroup_index_in_threadgroup" && in_sg_id && in_sg_size && in_sg_lane) {
        // SubgroupId * (SubgroupSize / 32) + lane / 32.
        uint32_t per = spv.alloc_id(), base = spv.alloc_id(), cl = spv.alloc_id(), r = spv.alloc_id();
        spv.emit_op(194 /* OpShiftRightLogical */, {t_u32, per, load_u32_builtin(in_sg_size), spv.const_u32(5)});
        spv.emit_op(132 /* OpIMul */, {t_u32, base, load_u32_builtin(in_sg_id), per});
        spv.emit_op(194 /* OpShiftRightLogical */, {t_u32, cl, load_u32_builtin(in_sg_lane), spv.const_u32(5)});
        spv.emit_op(128 /* OpIAdd */, {t_u32, r, base, cl});
        id = splat_x(r);
    } else if (s == "air.threads_per_simdgroup" && in_sg_size) {
        id = splat_x(spv.const_u32(32));
    } else if (s == "air.thread_index_in_quadgroup" && in_sg_lane) {
        uint32_t q = spv.alloc_id();
        spv.emit_op(199 /* OpBitwiseAnd */, {t_u32, q, load_u32_builtin(in_sg_lane), spv.const_u32(3)});
        id = splat_x(q);
    } else {
        id = spv.const_null(t_v3u32);
    }
    return id;
}

// uint3 -> declared parameter type (uint/ushort scalar, 2- or 3-vectors).
uint32_t AirLowering::adapt_u3_to(uint32_t u3, uint32_t spv_t, uint32_t air_t) {
    if (spv_t == t_v3u32) return u3;
    const AirType* at = air_t < mod.types.size() ? &mod.types[air_t] : nullptr;
    uint32_t n = (at && at->kind == AirType::Vector) ? at->count : 1;
    uint32_t ebits = 32;
    if (at) {
        uint32_t et = (at->kind == AirType::Vector && !at->elems.empty()) ? at->elems[0] : air_t;
        if (et < mod.types.size() && mod.types[et].kind == AirType::Int) ebits = mod.types[et].bits;
    }
    uint32_t v32 = u3;
    if (n == 1) {
        v32 = spv.alloc_id();
        spv.emit_op(81 /* OpCompositeExtract */, {t_u32, v32, u3, 0});
    } else if (n == 2) {
        v32 = spv.alloc_id();
        spv.emit_op(79 /* OpVectorShuffle */, {spv.type_vector(t_u32, 2), v32, u3, u3, 0, 1});
    }
    if (ebits == 32) return v32;
    uint32_t r = spv.alloc_id();
    spv.emit_op(113 /* OpUConvert */, {spv_t, r, v32});
    return r;
}

void AirLowering::emit_grid_clip() {
    if (grid_clip_cond == 0) return;
    const uint32_t ret_lbl = spv.alloc_id();
    spv.emit_op(247 /* OpSelectionMerge */, {grid_clip_body_lbl, 0});
    spv.emit_op(250 /* OpBranchConditional */, {grid_clip_cond, ret_lbl, grid_clip_body_lbl});
    spv.add_label_id(ret_lbl);
    spv.emit_op(253 /* OpReturn */, {});
    spv.add_label_id(grid_clip_body_lbl);
    grid_clip_cond = 0;
}

void AirLowering::lower_ret(const AirInst& inst) {
    auto coerce_to_v4f32 = [&](uint32_t val_id, uint32_t air_tid, uint32_t spv_ty = 0) -> uint32_t {
        if (spv_ty == t_v4f32) return val_id;
        uint32_t st = spv_ty ? spv_ty : map_type(air_tid);
        if (st == t_v4f32) return val_id;
        if (air_tid >= mod.types.size()) return spv.const_null(t_v4f32);
        const auto& at = mod.types[air_tid];
        uint32_t c0 = spv.const_f32(0.0f);
        uint32_t c1 = spv.const_f32(1.0f);
        auto elem_to_f32 = [&](uint32_t ev, uint32_t etid) -> uint32_t {
            if (etid >= mod.types.size()) return c0;
            const auto& eat = mod.types[etid];
            if (eat.kind == AirType::Float) return ev;
            if (eat.kind == AirType::Half) {
                uint32_t r = spv.alloc_id();
                spv.emit_op(115 /* OpFConvert */, {t_f32, r, ev});
                return r;
            }
            if (eat.kind == AirType::Int && eat.bits == 32) {
                uint32_t r = spv.alloc_id();
                spv.emit_op(124 /* OpBitcast */, {t_f32, r, ev});
                return r;
            }
            if (eat.kind == AirType::Int && eat.bits == 1) {
                // i1 maps to OpTypeBool, which OpConvertUToF does not accept (invalid SPIR-V).
                uint32_t r = spv.alloc_id();
                spv.emit_op(169 /* OpSelect */, {t_f32, r, ev, c1, c0});
                return r;
            }
            if (eat.kind == AirType::Int) {
                uint32_t r = spv.alloc_id();
                spv.emit_op(112 /* OpConvertUToF */, {t_f32, r, ev});
                return r;
            }
            return c0;
        };
        if (at.kind == AirType::Float || at.kind == AirType::Half || at.kind == AirType::Int) {
            uint32_t f = elem_to_f32(val_id, air_tid);
            uint32_t r = spv.alloc_id();
            spv.emit_op(80 /* OpCompositeConstruct */, {t_v4f32, r, f, c0, c0, c1});
            return r;
        }
        if (at.kind == AirType::Vector) {
            uint32_t etid = at.elems.empty() ? 0 : at.elems[0];
            uint32_t et_spv = map_type(etid);
            uint32_t comps[4] = {c0, c0, c0, c1};
            for (uint32_t k = 0; k < std::min<uint32_t>(4, at.count); ++k) {
                uint32_t ex = spv.alloc_id();
                spv.emit_op(81 /* OpCompositeExtract */, {et_spv, ex, val_id, k});
                comps[k] = elem_to_f32(ex, etid);
            }
            uint32_t r = spv.alloc_id();
            spv.emit_op(80 /* OpCompositeConstruct */, {t_v4f32, r, comps[0], comps[1], comps[2], comps[3]});
            return r;
        }
        return spv.const_null(t_v4f32);
    };
    // Integer [[color(n)]]: widen each component to 32 bits of the output's signedness (missing = 0).
    auto coerce_to_v4int = [&](uint32_t val_id, uint32_t air_tid, bool is_signed) -> uint32_t {
        const uint32_t et32 = is_signed ? t_i32 : t_u32;
        const uint32_t vt = spv.type_vector(et32, 4);
        if (air_tid >= mod.types.size()) return spv.const_null(vt);
        const auto& at = mod.types[air_tid];
        auto to32 = [&](uint32_t ev, uint32_t etid) -> uint32_t {
            if (etid >= mod.types.size()) return spv.const_null(et32);
            const auto& eat = mod.types[etid];
            uint32_t r = spv.alloc_id();
            if (eat.kind == AirType::Float) {  // float in an integer varying: carry the bits
                spv.emit_op(124 /* OpBitcast */, {et32, r, ev});
                return r;
            }
            if (eat.kind == AirType::Bool || (eat.kind == AirType::Int && eat.bits == 1)) {
                // i1 is OpTypeBool: S/UConvert do not accept it.
                spv.emit_op(169 /* OpSelect */, {et32, r, ev, is_signed ? spv.const_i32(1) : spv.const_u32(1),
                                                 spv.const_null(et32)});
                return r;
            }
            if (eat.kind != AirType::Int) return spv.const_null(et32);
            const uint32_t bits = eat.bits;
            if (bits == 32) {
                if (!is_signed) return ev;  // AIR i32 maps to u32
                spv.emit_op(124 /* OpBitcast */, {et32, r, ev});
            } else {
                spv.emit_op(is_signed ? 114u : 113u /* OpSConvert / OpUConvert */, {et32, r, ev});
            }
            return r;
        };
        uint32_t comps[4] = {spv.const_null(et32), spv.const_null(et32), spv.const_null(et32), spv.const_null(et32)};
        if (at.kind == AirType::Vector) {
            const uint32_t etid = at.elems.empty() ? ~0u : at.elems[0];
            const uint32_t et_spv = map_type(etid);
            for (uint32_t k = 0; k < std::min<uint32_t>(4, at.count); ++k) {
                uint32_t ex = spv.alloc_id();
                spv.emit_op(81 /* OpCompositeExtract */, {et_spv, ex, val_id, k});
                comps[k] = to32(ex, etid);
            }
        } else {
            comps[0] = to32(val_id, air_tid);
        }
        uint32_t r = spv.alloc_id();
        spv.emit_op(80 /* OpCompositeConstruct */, {vt, r, comps[0], comps[1], comps[2], comps[3]});
        return r;
    };
    auto store_frag_output = [&](uint32_t fi, uint32_t val_id, uint32_t air_tid) {
        if (fi >= out_targets.size() || !out_targets[fi]) return;
        const FragOut kind = fi < frag_out_kind.size() ? frag_out_kind[fi] : FragOut::Float;
        const AirType* at = air_tid < mod.types.size() ? &mod.types[air_tid] : nullptr;
        switch (kind) {
            case FragOut::None: return;
            case FragOut::UInt:
            case FragOut::SInt:
                spv.emit_op(62 /* OpStore */, {out_targets[fi], coerce_to_v4int(val_id, air_tid, kind == FragOut::SInt)});
                return;
            case FragOut::Depth: {
                uint32_t d = val_id;
                if (at && at->kind == AirType::Half) {
                    d = spv.alloc_id();
                    spv.emit_op(115 /* OpFConvert */, {t_f32, d, val_id});
                } else if (!at || at->kind != AirType::Float) {
                    uint32_t v4 = coerce_to_v4f32(val_id, air_tid);
                    d = spv.alloc_id();
                    spv.emit_op(81 /* OpCompositeExtract */, {t_f32, d, v4, 0});
                }
                spv.emit_op(62, {out_targets[fi], d});
                return;
            }
            case FragOut::SampleMask: {
                uint32_t m = val_id;
                if (!at || at->kind != AirType::Int || at->bits != 32) m = spv.const_u32(0xFFFFFFFFu);
                uint32_t ptr = spv.alloc_id();
                spv.emit_op(65 /* OpAccessChain */, {spv.type_pointer(kSpvStorageOutput, t_u32), ptr, out_targets[fi],
                                                     spv.const_u32(0)});
                spv.emit_op(62, {ptr, m});
                return;
            }
            case FragOut::Float:
            default:
                spv.emit_op(62, {out_targets[fi], coerce_to_v4f32(val_id, air_tid)});
                return;
        }
    };
    if (fn.stage == ShaderStage::Vertex && clip_emul && out_clip != 0) {
        // Emulated clip distances: 1.0 (keep) first, the shader's own [[clip_distance]] values overwrite below.
        const uint32_t one = spv.const_f32(1.0f);
        const uint32_t keep = spv.alloc_id();
        spv.emit_op(80 /* OpCompositeConstruct */, {t_v4f32, keep, one, one, one, one});
        spv.emit_op(62 /* OpStore */, {out_clip, keep});
    }
    if (!inst.args.empty()) {
        uint32_t rv = get_val(inst.args[0]);
        uint32_t rt_air = mod.values[inst.args[0]].type_id;
        if (fn.stage == ShaderStage::Vertex) {
            if (rt_air < mod.types.size() && mod.types[rt_air].kind == AirType::Struct) {
                for (uint32_t fi = 0; fi < mod.types[rt_air].elems.size(); ++fi) {
                    uint32_t fair_t = mod.types[rt_air].elems[fi];
                    uint32_t ft = map_type(fair_t);
                    uint32_t fv = spv.alloc_id();
                    spv.emit_op(81 /* OpCompositeExtract */, {ft, fv, rv, fi});
                    bool is_pos = (fi < mod.output_meta.size() && mod.output_meta[fi].semantic == "air.position") ||
                                  (fi == 0 && out_targets.empty());
                    const VsOut kind = fi < vs_out_kind.size() ? vs_out_kind[fi] : VsOut::Float;
                    if (is_pos && out_pos) {
                        spv.emit_op(62 /* OpStore */, {out_pos, coerce_to_v4f32(fv, fair_t)});
                    } else if (fi < out_targets.size() && out_targets[fi] && kind == VsOut::Clip) {
                        // float or [N x float] -> ClipDistance[0..N)
                        const AirType* ct = fair_t < mod.types.size() ? &mod.types[fair_t] : nullptr;
                        const bool agg = ct && (ct->kind == AirType::Array || ct->kind == AirType::Vector) &&
                                         !ct->elems.empty();
                        const uint32_t n = agg ? std::min(ct->count, out_clip_count) : 1u;
                        for (uint32_t k = 0; k < n; ++k) {
                            uint32_t etid = agg ? ct->elems[0] : fair_t;
                            uint32_t e = fv;
                            if (agg) {
                                e = spv.alloc_id();
                                spv.emit_op(81 /* OpCompositeExtract */, {map_type(etid), e, fv, k});
                            }
                            if (etid < mod.types.size() && mod.types[etid].kind == AirType::Half) {
                                uint32_t f = spv.alloc_id();
                                spv.emit_op(115 /* OpFConvert */, {t_f32, f, e});
                                e = f;
                            } else if (etid >= mod.types.size() || mod.types[etid].kind != AirType::Float) {
                                e = spv.const_f32(1.0f);  // not a float: keep the vertex (logged once below)
                                MLR_LOGW("AIR2SPV", "%s: clip_distance field %u is not float: unclipped",
                                         fn.name.c_str(), fi);
                            }
                            uint32_t ptr = spv.alloc_id();
                            spv.emit_op(65 /* OpAccessChain */,
                                        {spv.type_pointer(kSpvStorageOutput, t_f32), ptr, out_clip, spv.const_u32(k)});
                            spv.emit_op(62 /* OpStore */, {ptr, e});
                        }
                    } else if (fi < out_targets.size() && out_targets[fi] && kind == VsOut::Layer) {
                        // ushort / uint / uchar layer index -> u32 (lane 0 of the int view).
                        uint32_t v4 = coerce_to_v4int(fv, fair_t, false);
                        uint32_t s = spv.alloc_id();
                        spv.emit_op(81 /* OpCompositeExtract */, {t_u32, s, v4, 0});
                        spv.emit_op(62 /* OpStore */, {out_targets[fi], s});
                    } else if (fi < out_targets.size() && out_targets[fi] && kind == VsOut::PointSize) {
                        const uint32_t v4 = coerce_to_v4f32(fv, fair_t);
                        const uint32_t s = spv.alloc_id();
                        spv.emit_op(81 /* OpCompositeExtract */, {t_f32, s, v4, 0});
                        spv.emit_op(62 /* OpStore */, {out_targets[fi], s});
                    } else if (fi < out_targets.size() && out_targets[fi] && kind == VsOut::UInt) {
                        spv.emit_op(62 /* OpStore */, {out_targets[fi], coerce_to_v4int(fv, fair_t, false)});
                    } else if (fi < out_targets.size() && out_targets[fi]) {
                        spv.emit_op(62 /* OpStore */, {out_targets[fi], coerce_to_v4f32(fv, fair_t)});
                    }
                }
            } else if (out_pos) {
                spv.emit_op(62 /* OpStore */, {out_pos, coerce_to_v4f32(rv, rt_air)});
            }
        } else if (fn.stage == ShaderStage::Fragment) {
            if (rt_air < mod.types.size() && mod.types[rt_air].kind == AirType::Struct) {
                for (uint32_t fi = 0; fi < mod.types[rt_air].elems.size() && fi < out_targets.size(); ++fi) {
                    uint32_t fair_t = mod.types[rt_air].elems[fi];
                    uint32_t ft = map_type(fair_t);
                    uint32_t fv = spv.alloc_id();
                    spv.emit_op(81, {ft, fv, rv, fi});
                    store_frag_output(fi, fv, fair_t);
                }
            } else {
                store_frag_output(0, rv, rt_air);
            }
        }
    }
    spv.emit_op(253 /* OpReturn */, {});
    block_terminated = true;
}

// Input / output variables of the vertex or fragment stage.
void AirLowering::declare_stage_interface() {
    iface_vars = {var_pc, var_textures, var_samplers};
    declare_ubo_blocks();
    declare_rbuf_views();
    if (fn.stage == ShaderStage::Vertex) {
        tess_eval = mod.patch_type != 0;
        if (!tess_eval) {
            in_vid = spv.add_variable(spv.type_pointer(kSpvStorageInput, t_u32), kSpvStorageInput);
            spv.add_decorate(in_vid, kSpvDecBuiltIn, {kSpvBuiltInVertexIndex});
            in_iid = spv.add_variable(spv.type_pointer(kSpvStorageInput, t_u32), kSpvStorageInput);
            spv.add_decorate(in_iid, kSpvDecBuiltIn, {kSpvBuiltInInstanceIndex});
            iface_vars.push_back(in_vid);
            iface_vars.push_back(in_iid);
        } else {
            // Post-tessellation vertex function -> TessellationEvaluation. The generated pass-through vertex and
            // control stages (metal_tess.cpp) carry each control-point field at its Location as a vec4; here every
            // field is an Input array of patch_cps of them.
            spv.add_capability(3 /* Tessellation */);
            const uint32_t n = std::clamp<uint32_t>(mod.patch_cps, 1, 32);
            for (const auto& ci : mod.patch_cp_inputs) {
                VertexInputVar vin;
                const std::string& tn = ci.type_name;
                vin.is_int = tn.rfind("uint", 0) == 0 || tn.rfind("int", 0) == 0 || tn.rfind("ushort", 0) == 0 ||
                             tn.rfind("short", 0) == 0 || tn.rfind("uchar", 0) == 0 || tn.rfind("char", 0) == 0 ||
                             tn.rfind("bool", 0) == 0;
                vin.is_signed = vin.is_int && tn[0] != 'u' && tn[0] != 'b';
                vin.type = vin.is_int ? spv.type_vector(vin.is_signed ? t_i32 : t_u32, 4) : t_v4f32;
                if (ci.location >= 32) {
                    MLR_LOGW("AIR2SPV", "%s: control-point field at Location %u beyond 31: reads as 0", fn.name.c_str(),
                             ci.location);
                    tess_cp_inputs.push_back(vin);  // var 0: reads as 0
                    continue;
                }
                vin.var = spv.add_variable(
                    spv.type_pointer(kSpvStorageInput, spv.type_array(vin.type, spv.const_u32(n))), kSpvStorageInput);
                spv.add_decorate(vin.var, kSpvDecLocation, {ci.location});
                iface_vars.push_back(vin.var);
                tess_cp_inputs.push_back(vin);
            }
            in_tess_coord = spv.add_variable(spv.type_pointer(kSpvStorageInput, t_v3f32), kSpvStorageInput);
            spv.add_decorate(in_tess_coord, kSpvDecBuiltIn, {13 /* TessCoord */});
            iface_vars.push_back(in_tess_coord);
            in_patch_id = spv.add_variable(spv.type_pointer(kSpvStorageInput, t_u32), kSpvStorageInput);
            spv.add_decorate(in_patch_id, kSpvDecBuiltIn, {7 /* PrimitiveId */});
            iface_vars.push_back(in_patch_id);
            for (const auto& m : mod.param_meta) {
                if (!m.unused && (m.semantic == "air.vertex_id" || m.semantic == "air.instance_id" ||
                                  m.semantic == "air.base_vertex" || m.semantic == "air.base_instance" ||
                                  m.semantic == "air.vertex_input")) {
                    fail_reason = "Post-tessellation vertex function reads " + m.semantic + " (not translated)";
                }
            }
        }
        out_pos = spv.add_variable(spv.type_pointer(kSpvStorageOutput, t_v4f32), kSpvStorageOutput);
        spv.add_decorate(out_pos, kSpvDecBuiltIn, {kSpvBuiltInPosition});
        for (const auto& om : mod.output_meta) {
            // [[position, invariant]]: the same position math in every pipeline that uses it (depth pre-pass).
            if (om.semantic == "air.position" && om.invariant) {
                spv.add_decorate(out_pos, 18 /* Invariant */);
                break;
            }
        }
        iface_vars.push_back(out_pos);
        // [[base_vertex]] / [[base_instance]] (UE4 manual vertex fetch subtracts them from vertex_id / instance_id):
        // BuiltIn BaseVertex / BaseInstance, DrawParameters capability (VkPhysicalDeviceVulkan11Features
        // shaderDrawParameters). Metal and Vulkan agree: vertexOffset (indexed) or firstVertex, and firstInstance.
        in_base_vertex = in_base_instance = 0;
        bool want_bv = false, want_bi = false;
        for (const auto& m : mod.param_meta) {
            if (m.unused) continue;
            want_bv |= m.semantic == "air.base_vertex";
            want_bi |= m.semantic == "air.base_instance";
        }
        if (want_bv || want_bi) {
            spv.add_capability(4427 /* DrawParameters */);
            spv.add_extension("SPV_KHR_shader_draw_parameters");
        }
        if (want_bv) {
            in_base_vertex = spv.add_variable(spv.type_pointer(kSpvStorageInput, t_u32), kSpvStorageInput);
            spv.add_decorate(in_base_vertex, kSpvDecBuiltIn, {4424 /* BaseVertex */});
            iface_vars.push_back(in_base_vertex);
        }
        if (want_bi) {
            in_base_instance = spv.add_variable(spv.type_pointer(kSpvStorageInput, t_u32), kSpvStorageInput);
            spv.add_decorate(in_base_instance, kSpvDecBuiltIn, {4425 /* BaseInstance */});
            iface_vars.push_back(in_base_instance);
        }

        // [[user(name)]] outputs -> Location from the name (see varying_location); integer ones as uvec4 so the
        // fragment side can read them flat and bit-exact. [[clip_distance]] -> BuiltIn ClipDistance: until v32 it
        // was a vec4 at the next Location (written as 0), so the game's clip planes never clipped anything.
        std::vector<std::string> out_names;
        for (const auto& om : mod.output_meta) {
            if (om.semantic == "air.vertex_output") out_names.push_back(om.user_name);
        }
        std::vector<bool> out_clashed;
        const std::vector<uint32_t> out_locs = assign_varying_locations(out_names, &out_clashed);
        size_t out_name_idx = 0;
        clip_emul = clip_distance_emulated();
        if (clip_emul) {
            // Every vertex shader writes the vec4 (1.0 where it has no clip distance): every fragment shader reads it.
            out_clip = spv.add_variable(spv.type_pointer(kSpvStorageOutput, t_v4f32), kSpvStorageOutput);
            spv.add_decorate(out_clip, kSpvDecLocation, {kClipEmulLocation});
            iface_vars.push_back(out_clip);
        }
        for (const auto& om : mod.output_meta) {
            if (om.semantic == "air.position") continue;
            if (out_targets.size() <= om.field_idx) {
                out_targets.resize(om.field_idx + 1, 0);
                vs_out_kind.resize(om.field_idx + 1, VsOut::Float);
            }
            if (om.semantic == "air.clip_distance" && clip_emul) {
                const uint32_t n = std::clamp<uint32_t>(om.clip_array_size, 1, 8);
                if (out_clip_count == 0) {
                    out_clip_count = std::min(n, kClipEmulMax);
                    if (n > kClipEmulMax) {
                        MLR_LOGW("AIR2SPV", "%s: %u clip distances, the emulation keeps the first %u", fn.name.c_str(),
                                 n, kClipEmulMax);
                    }
                }
                out_targets[om.field_idx] = out_clip;
                vs_out_kind[om.field_idx] = VsOut::Clip;
                continue;
            }
            if (om.semantic == "air.clip_distance") {
                const uint32_t n = std::clamp<uint32_t>(om.clip_array_size, 1, 8);
                if (out_clip == 0) {
                    spv.add_capability(32 /* ClipDistance */);
                    out_clip_count = n;
                    uint32_t arr_t = spv.type_array(t_f32, spv.const_u32(n));
                    out_clip = spv.add_variable(spv.type_pointer(kSpvStorageOutput, arr_t), kSpvStorageOutput);
                    spv.add_decorate(out_clip, kSpvDecBuiltIn, {3 /* ClipDistance */});
                    iface_vars.push_back(out_clip);
                }
                out_targets[om.field_idx] = out_clip;
                vs_out_kind[om.field_idx] = VsOut::Clip;
                continue;
            }
            if (om.semantic == "air.render_target_array_index" || om.semantic == "air.viewport_array_index") {
                // Layered rendering: BuiltIn Layer (9) / ViewportIndex (10) from the vertex stage (SPIR-V 1.5
                // ShaderLayer / ShaderViewportIndex, Vulkan 1.2 shaderOutputLayer / shaderOutputViewportIndex).
                const bool layer = om.semantic == "air.render_target_array_index";
                spv.add_capability(layer ? 69u /* ShaderLayer */ : 70u /* ShaderViewportIndex */);
                uint32_t var = spv.add_variable(spv.type_pointer(kSpvStorageOutput, t_u32), kSpvStorageOutput);
                spv.add_decorate(var, kSpvDecBuiltIn, {layer ? 9u : 10u});
                iface_vars.push_back(var);
                out_targets[om.field_idx] = var;
                vs_out_kind[om.field_idx] = VsOut::Layer;
                continue;
            }
            if (om.semantic == "air.point_size") {
                uint32_t var = spv.add_variable(spv.type_pointer(kSpvStorageOutput, t_f32), kSpvStorageOutput);
                spv.add_decorate(var, kSpvDecBuiltIn, {1 /* PointSize */});
                iface_vars.push_back(var);
                out_targets[om.field_idx] = var;
                vs_out_kind[om.field_idx] = VsOut::PointSize;
                continue;
            }
            if (om.semantic != "air.vertex_output") {
                MLR_LOGW("AIR2SPV", "%s: vertex output field %u semantic '%s' not supported: dropped", fn.name.c_str(),
                         om.field_idx, om.semantic.empty() ? "?" : om.semantic.c_str());
                continue;
            }
            const uint32_t loc = out_locs[out_name_idx];
            const bool out_clash = out_clashed[out_name_idx];
            ++out_name_idx;
            if (loc == UINT32_MAX) {
                MLR_LOGW("AIR2SPV", "%s: vertex output user(%s): no Location left, dropped", fn.name.c_str(),
                         om.user_name.c_str());
                continue;
            }
            if (out_clash) {
                MLR_LOGW("AIR2SPV", "%s: vertex output user(%s): its Location is taken, using %u (fragment side may differ)",
                         fn.name.c_str(), om.user_name.c_str(), loc);
            }
            const bool is_int = varying_is_int(om.type_name);
            uint32_t loc_var = spv.add_variable(spv.type_pointer(kSpvStorageOutput, is_int ? t_v4u32 : t_v4f32),
                                                kSpvStorageOutput);
            spv.add_decorate(loc_var, kSpvDecLocation, {loc});
            iface_vars.push_back(loc_var);
            out_targets[om.field_idx] = loc_var;
            vs_out_kind[om.field_idx] = is_int ? VsOut::UInt : VsOut::Float;
        }

        // Stage-in attributes ([[attribute(n)]]) -> Input variables at Location n; the pipeline's vertex input
        // state (from the game's MTLVertexDescriptor) feeds them. Always 4-wide, 32-bit: Vulkan fills missing
        // components with (0,0,0,1) like Metal; the numeric class must match the format (float / uint / sint).
        for (const auto& pm : mod.param_meta) {
            if (pm.semantic != "air.vertex_input" || pm.unused) continue;
            if (pm.location_idx >= 32) {
                MLR_LOGW("AIR2SPV", "%s: vertex input attribute(%u) beyond 31: reads as 0", fn.name.c_str(),
                         pm.location_idx);
                continue;
            }
            uint32_t ty = UINT32_MAX;
            for (const auto& pv : mod.values) {
                if (pv.kind == AirValue::Param && pv.param_idx == pm.arg_idx) {
                    ty = pv.type_id;
                    break;
                }
            }
            uint32_t et = ty;
            if (ty < mod.types.size() && mod.types[ty].kind == AirType::Vector && !mod.types[ty].elems.empty()) {
                et = mod.types[ty].elems[0];
            }
            const bool is_int = et < mod.types.size() && mod.types[et].kind == AirType::Int;
            // "uint4"/"ushort2"/"uchar" are unsigned, "int4"/"short"/"char2" signed.
            const bool is_signed = is_int && !pm.type_name.empty() && pm.type_name[0] != 'u';
            VertexInputVar vin;
            vin.type = is_int ? spv.type_vector(is_signed ? t_i32 : t_u32, 4) : t_v4f32;
            vin.is_int = is_int;
            vin.is_signed = is_signed;
            vin.var = spv.add_variable(spv.type_pointer(kSpvStorageInput, vin.type), kSpvStorageInput);
            spv.add_decorate(vin.var, kSpvDecLocation, {pm.location_idx});
            iface_vars.push_back(vin.var);
            vertex_inputs[pm.arg_idx] = vin;
        }
    } else if (fn.stage == ShaderStage::Fragment) {
        in_frag_coord = spv.add_variable(spv.type_pointer(kSpvStorageInput, t_v4f32), kSpvStorageInput);
        spv.add_decorate(in_frag_coord, kSpvDecBuiltIn, {kSpvBuiltInFragCoord});
        iface_vars.push_back(in_frag_coord);

        // Fragment outputs by semantic: [[color(n)]] -> Location n (typed like the attachment: float / uint / int,
        // Vulkan leaves mismatched numeric types undefined), [[depth(...)]] -> FragDepth, [[sample_mask]] ->
        // SampleMask. Until 0.1.23 every field was a float4 at Location = field index, so MRT outputs after a
        // depth field shifted and integer targets got bit-cast floats.
        uint32_t ret_air_t = ~0u;
        if (mod.entry_fn_val_idx < mod.values.size()) {
            const uint32_t ft = mod.values[mod.entry_fn_val_idx].type_id;
            if (ft < mod.types.size() && mod.types[ft].kind == AirType::Function && !mod.types[ft].elems.empty()) {
                ret_air_t = mod.types[ft].elems[0];
            }
        }
        auto field_air_type = [&](uint32_t fi) -> uint32_t {
            if (ret_air_t >= mod.types.size()) return ~0u;
            const auto& rt = mod.types[ret_air_t];
            if (rt.kind == AirType::Struct) return fi < rt.elems.size() ? rt.elems[fi] : ~0u;
            return fi == 0 ? ret_air_t : ~0u;
        };
        auto scalar_kind = [&](uint32_t air_t) -> AirType::Kind {
            if (air_t >= mod.types.size()) return AirType::Float;
            const auto& t = mod.types[air_t];
            if (t.kind == AirType::Vector && !t.elems.empty() && t.elems[0] < mod.types.size()) return mod.types[t.elems[0]].kind;
            return t.kind;
        };
        std::vector<AirOutputMeta> fouts = mod.output_meta;
        if (fouts.empty()) {
            AirOutputMeta def;
            def.semantic = "air.render_target";
            fouts.push_back(def);
        }
        uint32_t used_rt_locs = 0;
        for (const auto& om : fouts) {
            if (out_targets.size() <= om.field_idx) {
                out_targets.resize(om.field_idx + 1, 0);
                frag_out_kind.resize(om.field_idx + 1, FragOut::None);
            }
            if (om.semantic == "air.depth") {
                uint32_t ov = spv.add_variable(spv.type_pointer(kSpvStorageOutput, t_f32), kSpvStorageOutput);
                spv.add_decorate(ov, kSpvDecBuiltIn, {22 /* FragDepth */});
                iface_vars.push_back(ov);
                out_targets[om.field_idx] = ov;
                frag_out_kind[om.field_idx] = FragOut::Depth;
                frag_depth_mode = om.depth_qualifier == "air.depth_greater" ? 14u /* DepthGreater */
                                  : om.depth_qualifier == "air.depth_less" ? 15u /* DepthLess */ : 0u;
                frag_writes_depth = true;
                continue;
            }
            if (om.semantic == "air.sample_mask") {
                uint32_t arr_t = spv.type_array(t_u32, spv.const_u32(1));
                uint32_t ov = spv.add_variable(spv.type_pointer(kSpvStorageOutput, arr_t), kSpvStorageOutput);
                spv.add_decorate(ov, kSpvDecBuiltIn, {20 /* SampleMask */});
                iface_vars.push_back(ov);
                out_targets[om.field_idx] = ov;
                frag_out_kind[om.field_idx] = FragOut::SampleMask;
                continue;
            }
            if (om.semantic != "air.render_target") {
                // [[stencil]] needs SPV_EXT_shader_stencil_export (not wired up): the value is dropped, loudly.
                MLR_LOGW("AIR2SPV", "Fragment output field %u semantic '%s' not supported: dropped",
                         om.field_idx, om.semantic.empty() ? "?" : om.semantic.c_str());
                continue;
            }
            const AirType::Kind sk = scalar_kind(field_air_type(om.field_idx));
            const bool is_int = sk == AirType::Int;
            const bool is_signed = is_int && (om.type_name.rfind("int", 0) == 0 || om.type_name.rfind("short", 0) == 0 ||
                                              om.type_name.rfind("char", 0) == 0 || om.type_name.rfind("long", 0) == 0);
            const uint32_t vt = !is_int ? t_v4f32 : spv.type_vector(is_signed ? t_i32 : t_u32, 4);
            uint32_t loc = om.render_target;
            const uint32_t rt_index = om.rt_index;
            // Index 1 = dual-source blending's second color (Metal allows it on color(0) only, like Vulkan's
            // maxFragmentDualSrcAttachments = 1). Bits 8..15 of the mask track index-1 locations.
            const uint32_t used_bit = (rt_index == 1 ? 1u << 8 : 1u) << (loc & 7);
            bool dual_src = false;
            if (loc >= 8 || rt_index > 1 || (rt_index == 1 && loc != 0) || (used_rt_locs & used_bit)) {
                MLR_LOGW("AIR2SPV",
                         "Fragment output field %u: render_target %u index %u invalid or duplicate, using field index",
                         om.field_idx, loc, rt_index);
                loc = om.field_idx;
                used_rt_locs |= 1u << (loc & 7);
            } else {
                used_rt_locs |= used_bit;
                dual_src = rt_index == 1;
            }
            uint32_t ov = spv.add_variable(spv.type_pointer(kSpvStorageOutput, vt), kSpvStorageOutput);
            spv.add_decorate(ov, kSpvDecLocation, {loc});
            if (dual_src) spv.add_decorate(ov, 32 /* Index */, {1});
            iface_vars.push_back(ov);
            out_targets[om.field_idx] = ov;
            frag_out_kind[om.field_idx] = !is_int ? FragOut::Float : (is_signed ? FragOut::SInt : FragOut::UInt);
        }
        // [[stage_in]] inputs: Location from the [[user(name)]] (matches the vertex side, see varying_location) and
        // the declared interpolation. Until v32 every input was a perspective-interpolated vec4 at its positional
        // index: inputs after a skipped name read the wrong output, [[flat]] values were interpolated, [[centroid]]
        // ones sampled at the pixel center, and integer inputs (bit-cast to float by the vertex side) came out
        // as interpolated denormals or 0 -- scalar uint/bool inputs were even replaced by a constant 0.
        std::vector<std::string> in_names;
        for (const auto& pm : mod.param_meta) {
            if (pm.semantic == "air.fragment_input") in_names.push_back(pm.user_name);
        }
        std::vector<bool> in_clashed;
        const std::vector<uint32_t> in_locs = assign_varying_locations(in_names, &in_clashed);
        size_t in_name_idx = 0;
        collect_pull_interpolants();
        for (const auto& pm : mod.param_meta) {
            if (pm.semantic == "air.fragment_input") {
                const uint32_t loc = in_locs[in_name_idx];
                const bool in_clash = in_clashed[in_name_idx];
                ++in_name_idx;
                if (loc == UINT32_MAX) {
                    MLR_LOGW("AIR2SPV", "%s: fragment input user(%s): no Location left, reads 0", fn.name.c_str(),
                             pm.user_name.c_str());
                    continue;  // param falls back to 0 below
                }
                if (in_clash) {
                    MLR_LOGW("AIR2SPV", "%s: fragment input user(%s): its Location is taken, using %u (vertex side may differ)",
                             fn.name.c_str(), pm.user_name.c_str(), loc);
                }
                // An interpolant<T, P> parameter is read only through air.interpolate_* calls (call_interpolate):
                // a float input, no-perspective when every call reading it is.
                const auto pull = pull_interp_params.find(pm.arg_idx);
                const bool is_pull = pull != pull_interp_params.end();
                const bool is_int = !is_pull && varying_is_int(pm.type_name);
                uint32_t iv = spv.add_variable(spv.type_pointer(kSpvStorageInput, is_int ? t_v4u32 : t_v4f32),
                                               kSpvStorageInput);
                spv.add_decorate(iv, kSpvDecLocation, {loc});
                if (is_pull) {
                    if (pull->second == 2) spv.add_decorate(iv, 13 /* NoPerspective */);
                } else if (is_int || pm.interp_flat) {
                    spv.add_decorate(iv, 14 /* Flat */);
                } else {
                    if (pm.interp_no_perspective) spv.add_decorate(iv, 13 /* NoPerspective */);
                    if (pm.interp_sample) {
                        spv.add_capability(35 /* SampleRateShading */);
                        spv.add_decorate(iv, 17 /* Sample */);
                    } else if (pm.interp_centroid) {
                        spv.add_decorate(iv, 16 /* Centroid */);
                    }
                }
                iface_vars.push_back(iv);
                frag_in_locs[pm.arg_idx] = FragInputVar{iv, is_int};
            } else if (pm.semantic == "air.render_target" && !pm.unused) {
                // Framebuffer fetch ([[color(n)]] parameter): the pixel's current value of color attachment n, read
                // from the subpass input at InputAttachmentIndex n (the runtime lists every color attachment of the
                // subpass as its input attachment at the same index). The image's sampled type follows the
                // parameter's numeric type, which matches the attachment's format class.
                if (pm.location_idx >= 8) {
                    MLR_LOGW("AIR2SPV", "%s: framebuffer fetch of color(%u): no such attachment, reads as 0",
                             fn.name.c_str(), pm.location_idx);
                    continue;
                }
                const std::string& tn = pm.type_name;
                const bool is_uint = tn.rfind("uint", 0) == 0 || tn.rfind("ushort", 0) == 0 || tn.rfind("uchar", 0) == 0;
                const bool is_sint = !is_uint && (tn.rfind("int", 0) == 0 || tn.rfind("short", 0) == 0 ||
                                                  tn.rfind("char", 0) == 0);
                FetchInputVar fi;
                fi.comp_t = is_uint ? t_u32 : is_sint ? t_i32 : t_f32;
                fi.texel_t = spv.type_vector(fi.comp_t, 4);
                spv.add_capability(40 /* InputAttachment */);
                fi.img_t = spv.type_image(fi.comp_t, 6 /* SubpassData */, 0, 0, 0, 2, 0 /* Unknown */);
                fi.var = spv.add_variable(spv.type_pointer(kSpvStorageUniformConstant, fi.img_t),
                                          kSpvStorageUniformConstant);
                spv.add_decorate(fi.var, kSpvDecDescriptorSet, {kFetchSet});
                spv.add_decorate(fi.var, kSpvDecBinding, {pm.location_idx});
                spv.add_decorate(fi.var, 43 /* InputAttachmentIndex */, {pm.location_idx});
                iface_vars.push_back(fi.var);
                fetch_inputs[pm.arg_idx] = fi;
            } else if (pm.semantic == "air.front_facing" && !pm.unused && in_front_facing == 0) {
                in_front_facing = spv.add_variable(spv.type_pointer(kSpvStorageInput, t_bool), kSpvStorageInput);
                spv.add_decorate(in_front_facing, kSpvDecBuiltIn, {17 /* FrontFacing */});
                iface_vars.push_back(in_front_facing);
            } else if (pm.semantic == "air.sample_mask_in" && !pm.unused && in_sample_mask == 0 &&
                       !(translator_ab() & kTranslatorAbLegacySampleMaskIn)) {
                // [[sample_mask]] input -> BuiltIn SampleMask (uint[1]). Reading it does not make the shader run per
                // sample (SampleId / SamplePosition would). Up to 0.1.95 it read as 0: Metal gives 1 for a covered
                // single-sampled pixel, and a shader that masks its output coverage with it wrote nothing.
                in_sample_mask = spv.add_variable(
                    spv.type_pointer(kSpvStorageInput, spv.type_array(t_u32, spv.const_u32(1))), kSpvStorageInput);
                spv.add_decorate(in_sample_mask, kSpvDecBuiltIn, {20 /* SampleMask */});
                iface_vars.push_back(in_sample_mask);
            } else if (pm.semantic == "air.primitive_id" && !pm.unused) {
                // Fragment [[primitive_id]] -> BuiltIn PrimitiveId. A fragment input needs one of the capabilities Geometry,
                // Tessellation, ...: Tessellation, which the device enables whenever the driver offers it (vk_context.cpp).
                if (in_patch_id == 0) {
                    spv.add_capability(3 /* Tessellation */);
                    in_patch_id = spv.add_variable(spv.type_pointer(kSpvStorageInput, t_u32), kSpvStorageInput);
                    spv.add_decorate(in_patch_id, kSpvDecBuiltIn, {7 /* PrimitiveId */});
                    spv.add_decorate(in_patch_id, 14 /* Flat */);
                    iface_vars.push_back(in_patch_id);
                }
            } else if ((pm.semantic == "air.render_target_array_index" || pm.semantic == "air.viewport_array_index") &&
                       !pm.unused) {
                // Layered passes: the layer / viewport the primitive went to (BuiltIn Layer 9 / ViewportIndex 10).
                const bool layer = pm.semantic == "air.render_target_array_index";
                uint32_t& var = layer ? in_layer : in_viewport_index;
                if (var == 0) {
                    spv.add_capability(layer ? 69u /* ShaderLayer */ : 70u /* ShaderViewportIndex */);
                    var = spv.add_variable(spv.type_pointer(kSpvStorageInput, t_u32), kSpvStorageInput);
                    spv.add_decorate(var, kSpvDecBuiltIn, {layer ? 9u : 10u});
                    spv.add_decorate(var, 14 /* Flat */);
                    iface_vars.push_back(var);
                }
            }
        }
        clip_emul = clip_distance_emulated();
        if (clip_emul) {  // tested at the start of main (emit_clip_emulation_test)
            in_clip_emul = spv.add_variable(spv.type_pointer(kSpvStorageInput, t_v4f32), kSpvStorageInput);
            spv.add_decorate(in_clip_emul, kSpvDecLocation, {kClipEmulLocation});
            iface_vars.push_back(in_clip_emul);
        }
    } else {
        in_gid = spv.add_variable(spv.type_pointer(kSpvStorageInput, t_v3u32), kSpvStorageInput);
        spv.add_decorate(in_gid, kSpvDecBuiltIn, {kSpvBuiltInGlobalInvocationId});
        in_lid = spv.add_variable(spv.type_pointer(kSpvStorageInput, t_v3u32), kSpvStorageInput);
        spv.add_decorate(in_lid, kSpvDecBuiltIn, {kSpvBuiltInLocalInvocationId});
        in_wgid = spv.add_variable(spv.type_pointer(kSpvStorageInput, t_v3u32), kSpvStorageInput);
        spv.add_decorate(in_wgid, kSpvDecBuiltIn, {kSpvBuiltInWorkgroupId});
        iface_vars.push_back(in_gid);
        iface_vars.push_back(in_lid);
        iface_vars.push_back(in_wgid);
        in_lidx = spv.add_variable(spv.type_pointer(kSpvStorageInput, t_u32), kSpvStorageInput);
        spv.add_decorate(in_lidx, kSpvDecBuiltIn, {29 /* LocalInvocationIndex */});
        in_nwg = spv.add_variable(spv.type_pointer(kSpvStorageInput, t_v3u32), kSpvStorageInput);
        spv.add_decorate(in_nwg, kSpvDecBuiltIn, {24 /* NumWorkgroups */});
        iface_vars.push_back(in_lidx);
        iface_vars.push_back(in_nwg);
        bool needs_subgroup = false;
        for (const auto& pm : mod.param_meta) {
            if (pm.unused) continue;  // e.g. the converter's ubiquitous unused tid_in_quad
            if (pm.semantic.find("simdgroup") != std::string::npos || pm.semantic.find("quadgroup") != std::string::npos) {
                needs_subgroup = true;
            }
        }
        if (needs_subgroup) {
            spv.add_capability(61 /* GroupNonUniform */);
            in_sg_lane = spv.add_variable(spv.type_pointer(kSpvStorageInput, t_u32), kSpvStorageInput);
            spv.add_decorate(in_sg_lane, kSpvDecBuiltIn, {41 /* SubgroupLocalInvocationId */});
            in_sg_id = spv.add_variable(spv.type_pointer(kSpvStorageInput, t_u32), kSpvStorageInput);
            spv.add_decorate(in_sg_id, kSpvDecBuiltIn, {40 /* SubgroupId */});
            in_sg_size = spv.add_variable(spv.type_pointer(kSpvStorageInput, t_u32), kSpvStorageInput);
            spv.add_decorate(in_sg_size, kSpvDecBuiltIn, {36 /* SubgroupSize */});
            iface_vars.push_back(in_sg_lane);
            iface_vars.push_back(in_sg_id);
            iface_vars.push_back(in_sg_size);
        }
        // Workgroup size = specialization constants (SpecId 0/1/2), set per dispatch by the runtime
        // from threadsPerThreadgroup (Metal picks the threadgroup size at dispatch time).
        uint32_t sx = spv.spec_const_u32(t_u32, 8, 0);
        uint32_t sy = spv.spec_const_u32(t_u32, 8, 1);
        uint32_t sz = spv.spec_const_u32(t_u32, 1, 2);
        wg_size_const = spv.spec_const_composite(t_v3u32, {sx, sy, sz});
        spv.add_decorate(wg_size_const, kSpvDecBuiltIn, {25 /* WorkgroupSize */});
    }
}

// EXP kExpQcomUboCbuffers (metal_shaders.hpp kUboSet): one uniform block per used `constant` [[buffer(0..7)]]
// parameter, declared before the entry point so it is in its interface list. Not for ray tracing kernels (their
// pipeline layout has another set 1) and not for stages other than vertex / fragment / compute.
void AirLowering::declare_ubo_blocks() {
    if (!ubo_cbuffers() || linked != nullptr) return;
    if (fn.stage != ShaderStage::Vertex && fn.stage != ShaderStage::Fragment && fn.stage != ShaderStage::Compute) return;
    for (const auto& ins : mod.insts) {
        if (ins.rec_code == 34 /* CALL */ && ins.callee_val_idx < mod.values.size() &&
            mod.values[ins.callee_val_idx].name == "mlr.rq.init") {
            return;  // ray queries: the ray tracing pipeline layout
        }
    }
    for (const auto& v : mod.values) {
        if (v.kind != AirValue::Param) continue;
        const AirParamMeta* pm = nullptr;
        for (const auto& m : mod.param_meta) {
            if (m.arg_idx == v.param_idx) {
                pm = &m;
                break;
            }
        }
        if (!pm || pm->unused || pm->semantic != "air.buffer" || pm->location_idx >= kPcInlineBufs) continue;
        if (v.type_id >= mod.types.size() || mod.types[v.type_id].kind != AirType::Pointer ||
            mod.types[v.type_id].addrspace != 2 /* constant */) {
            continue;
        }
        const uint32_t slot = static_cast<uint32_t>(pm->location_idx);
        if (ubo_slot_var[slot] != 0) continue;
        if (ubo_block_ptr_t == 0) {
            const uint32_t arr = spv.type_array(t_u32, spv.const_u32(kUboWords));
            spv.add_decorate(arr, 6 /* ArrayStride */, {4});
            const uint32_t blk = spv.type_struct_unique({arr});
            spv.add_decorate(blk, kSpvDecBlock);
            spv.add_member_decorate(blk, 0, kSpvDecOffset, {0});
            spv.add_member_decorate(blk, 0, 24 /* NonWritable */);
            ubo_block_ptr_t = spv.type_pointer(2 /* Uniform */, blk);
            t_ptr_ubo_u32 = spv.type_pointer(2 /* Uniform */, t_u32);
        }
        const uint32_t var = spv.add_variable(ubo_block_ptr_t, 2 /* Uniform */);
        spv.add_decorate(var, kSpvDecDescriptorSet, {kUboSet});
        spv.add_decorate(var, kSpvDecBinding,
                         {slot + (fn.stage == ShaderStage::Fragment ? kUboFragmentBindingBase : 0u)});
        ubo_slot_var[slot] = var;
        iface_vars.push_back(var);
    }
}

AirLowering::UboRoot AirLowering::make_ubo_root(uint32_t slot, uint32_t bda_u64) {
    if (slot >= kPcInlineBufs || ubo_slot_var[slot] == 0) return {};
    // delta = (u32(address) & (kUboAlign - 1)) >> 2: the runtime binds the block at the address rounded down.
    const uint32_t lo = spv.alloc_id();
    spv.emit_op(113 /* OpUConvert */, {t_u32, lo, bda_u64});
    const uint32_t masked = spv.alloc_id();
    spv.emit_op(199 /* OpBitwiseAnd */, {t_u32, masked, lo, spv.const_u32(kUboAlign - 1)});
    const uint32_t delta = spv.alloc_id();
    spv.emit_op(194 /* OpShiftRightLogical */, {t_u32, delta, masked, spv.const_u32(2)});
    return {ubo_slot_var[slot], delta};
}

uint32_t AirLowering::ptr_addrspace(uint32_t vid) {
    for (int depth = 0; depth < 32 && vid < mod.values.size(); ++depth) {
        const AirInst* d = def_of(vid);
        if (d != nullptr && !d->args.empty() && (d->rec_code == 43 /* GEP */ || d->rec_code == 3 /* CAST */)) {
            const uint32_t src = d->args[0];
            const uint32_t st = src < mod.values.size() ? mod.values[src].type_id : ~0u;
            // A GEP's base / a pointer cast's source; an int -> pointer cast ends the chain at its own type.
            if (d->rec_code == 43 || (st < mod.types.size() && mod.types[st].kind == AirType::Pointer)) {
                vid = src;
                continue;
            }
        }
        const uint32_t t = mod.values[vid].type_id;
        if (t < mod.types.size() && mod.types[t].kind == AirType::Pointer) return mod.types[t].addrspace;
        return ~0u;
    }
    return ~0u;
}

// Read-only buffers through texel views (rbuf_views(), metal_shaders.hpp): only for a vertex or fragment shader that
// writes no device memory -- no store through a device pointer, no atomics, no texture-buffer write (texture buffers
// live in MTLBuffer memory), no memcpy / memset into device memory -- so a texture-cache fetch can never miss one of
// the shader's own writes. Declares the RGBA32_UINT texel view table (set 0, binding kRbufBinding).
void AirLowering::declare_rbuf_views() {
    if (!rbuf_views() || linked != nullptr) return;
    if (fn.stage != ShaderStage::Vertex && fn.stage != ShaderStage::Fragment) return;
    bool any_buf = false;
    for (const auto& m : mod.param_meta) {
        if (!m.unused && (m.semantic == "air.buffer" || m.semantic == "air.indirect_buffer") && m.location_idx < 32) {
            any_buf = true;
        }
    }
    if (!any_buf) return;
    for (const auto& ins : mod.insts) {
        const uint32_t rc = ins.rec_code;
        if (rc == 59 /* ATOMICRMW */ || rc == 38 /* ATOMICRMW_OLD */ || rc == 46 /* CMPXCHG */ ||
            rc == 37 /* CMPXCHG_OLD */) {
            return;
        }
        if (rc == 24 || rc == 44 /* STORE */) {
            for (uint32_t a : ins.args) {
                if (ptr_addrspace(a) == 1) return;
            }
        }
        if (rc == 34 /* CALL */ && ins.callee_val_idx < mod.values.size()) {
            const std::string& n = mod.values[ins.callee_val_idx].name;
            if (n.rfind("air.atomic", 0) == 0 || n.rfind("air.write_texture_buffer", 0) == 0 || n == "mlr.rq.init") {
                return;
            }
            if ((n.rfind("llvm.memcpy", 0) == 0 || n.rfind("llvm.memset", 0) == 0 || n.rfind("llvm.memmove", 0) == 0) &&
                !ins.args.empty() && ptr_addrspace(ins.args[0]) == 1) {
                return;
            }
        }
    }
    spv.add_capability(46 /* SampledBuffer */);
    spv.add_capability(5304 /* UniformTexelBufferArrayDynamicIndexing */);
    t_rbuf_img = spv.type_image(t_u32, 5 /* DimBuffer */, 0, 0, 0, 1 /* sampled */, 0 /* Unknown */);
    var_rbuf = spv.add_variable(spv.type_pointer(kSpvStorageUniformConstant, spv.type_runtime_array(t_rbuf_img)),
                                kSpvStorageUniformConstant);
    spv.add_decorate(var_rbuf, kSpvDecDescriptorSet, {0});
    spv.add_decorate(var_rbuf, kSpvDecBinding, {kRbufBinding});
    iface_vars.push_back(var_rbuf);
    rbuf_on = true;
}

// The view word of [[buffer(loc)]]: push constant for buffers 0..7, StageArgs table for the rest.
uint32_t AirLowering::rbuf_view_word(uint32_t loc, bool fragment) {
    const uint32_t out = spv.alloc_id();
    if (loc < kPcInlineBufs) {
        const uint32_t member = kPcFirstInlineView + (fragment ? kPcInlineBufs : 0u) + loc;
        const uint32_t p = spv.alloc_id();
        spv.emit_op(65 /* OpAccessChain */,
                    {spv.type_pointer(kSpvStoragePushConstant, t_u32), p, var_pc, spv.const_u32(member)});
        spv.emit_op(61 /* OpLoad */, {t_u32, out, p});
        return out;
    }
    const uint32_t addr = spv.alloc_id();
    spv.emit_op(128 /* OpIAdd */, {t_u64, addr, stage_args_bda, spv.const_u64(kStageArgsViewOffset + loc * 4ull)});
    return emit_stage_args_load(t_u32, 4, addr);
}

uint32_t AirLowering::shape_stage_input(uint32_t raw, const VertexInputVar& vin, uint32_t air_t) {
    const uint32_t spv_t = map_type(air_t);
    const AirType* at = air_t < mod.types.size() ? &mod.types[air_t] : nullptr;
    const bool is_vec = at && at->kind == AirType::Vector;
    const uint32_t cnt = is_vec ? std::clamp<uint32_t>(at->count, 1, 4) : 1;
    uint32_t et = (is_vec && !at->elems.empty()) ? at->elems[0] : air_t;
    const bool half = et < mod.types.size() && mod.types[et].kind == AirType::Half;
    const uint32_t ebits = (et < mod.types.size() && mod.types[et].kind == AirType::Int) ? mod.types[et].bits : 32;
    // 32-bit view: floats stay float, ints become uint (AIR ints carry no signedness).
    uint32_t c32 = vin.is_int ? t_u32 : t_f32;
    uint32_t v4 = raw;
    if (vin.is_signed) {
        v4 = spv.alloc_id();
        spv.emit_op(124 /* OpBitcast */, {t_v4u32, v4, raw});
    }
    uint32_t shaped = v4;
    if (cnt == 1) {
        shaped = spv.alloc_id();
        spv.emit_op(81 /* OpCompositeExtract */, {c32, shaped, v4, 0});
    } else if (cnt < 4) {
        shaped = spv.alloc_id();
        std::vector<uint32_t> ops{spv.type_vector(c32, cnt), shaped, v4, v4};
        for (uint32_t k = 0; k < cnt; ++k) ops.push_back(k);
        spv.emit_op(79 /* OpVectorShuffle */, ops);
    }
    const uint32_t shaped_t = cnt == 1 ? c32 : spv.type_vector(c32, cnt);
    if (shaped_t == spv_t) return shaped;
    uint32_t r = 0;
    if (!vin.is_int && half) {
        r = spv.alloc_id();
        spv.emit_op(115 /* OpFConvert */, {spv_t, r, shaped});
    } else if (vin.is_int && ebits != 32 && ebits > 1) {
        r = spv.alloc_id();
        spv.emit_op(vin.is_signed ? 114 /* OpSConvert */ : 113 /* OpUConvert */, {spv_t, r, shaped});
    }
    return r;
}

// Pull-model interpolation (MSL interpolant<T, P>; the Metal Shader Converter emits it for HLSL
// EvaluateAttributeAtSample / SV_SampleIndex inputs: Control's materialPS / OpaqueDefault, 0.1.86 log, 176 of 209
// fallbacks "Unsupported call air.interpolate_sample_perspective.v2f32"). The fragment function takes a
// %struct._interpolant_t parameter per such input and reads it with
//   air.interpolate_{center,centroid,sample,offset}_{perspective,no_perspective}.<T>(interpolant[, sample | offset]).
// Each parameter is the fragment input its metadata names (a float vec4 at its Location); a call reads it.

// The entry parameter an interpolant value comes from (through casts), ~0u if it is not one.
uint32_t AirLowering::pull_interpolant_param(uint32_t vid) {
    for (int depth = 0; depth < 8 && vid < mod.values.size(); ++depth) {
        const AirValue& v = mod.values[vid];
        if (v.kind == AirValue::Param) return v.param_idx;
        const AirInst* d = def_of(vid);
        if (!d || d->rec_code != 3 /* CAST */ || d->args.empty()) break;
        vid = d->args[0];
    }
    return ~0u;
}

void AirLowering::collect_pull_interpolants() {
    pull_interp_params.clear();
    // Own value -> instruction map: def_of's cache is built on first use and the lowering must not see it early.
    std::vector<int32_t> inst_of(mod.values.size(), -1);
    for (size_t i = 0; i < mod.insts.size(); ++i) {
        const uint32_t d = mod.insts[i].val_idx;
        if (d != ~0u && d < inst_of.size()) inst_of[d] = static_cast<int32_t>(i);
    }
    for (const AirInst& inst : mod.insts) {
        if (inst.callee_val_idx >= mod.values.size() || inst.args.empty()) continue;
        const std::string& n = mod.values[inst.callee_val_idx].name;
        if (n.rfind("air.interpolate_", 0) != 0) continue;
        uint32_t vid = inst.args[0];
        for (int depth = 0; depth < 8 && vid < mod.values.size(); ++depth) {
            if (mod.values[vid].kind == AirValue::Param) {
                const bool np = n.find("_no_perspective") != std::string::npos;
                pull_interp_params[mod.values[vid].param_idx] |= np ? 2u : 1u;
                break;
            }
            const int32_t di = vid < inst_of.size() ? inst_of[vid] : -1;
            if (di < 0 || mod.insts[di].rec_code != 3 /* CAST */ || mod.insts[di].args.empty()) break;
            vid = mod.insts[di].args[0];
        }
    }
}

bool AirLowering::call_interpolate(const AirInst& inst, const std::string& cname) {
    if (cname.rfind("air.interpolate_", 0) != 0) return false;
    if (fn.stage != ShaderStage::Fragment || inst.args.empty() || inst.val_idx == ~0u) {
        fail_reason = "Unsupported call " + cname + " (argc=" + std::to_string(inst.args.size()) + ")";
        return true;
    }
    const uint32_t param = pull_interpolant_param(inst.args[0]);
    const auto it = param != ~0u ? frag_in_locs.find(param) : frag_in_locs.end();
    if (it == frag_in_locs.end() || it->second.is_int) {
        fail_reason = "Unsupported call " + cname + " (interpolant is not a declared fragment input)";
        return true;
    }
    const uint32_t var = it->second.var;
    uint32_t raw = 0;
    const bool offset = cname.rfind("air.interpolate_offset_", 0) == 0;
    if (offset && inst.args.size() >= 2) {
        // Offset from the pixel center: InterpolateAtOffset with a float2 offset (half2 widened).
        uint32_t off = get_val(inst.args[1]);
        const uint32_t ot = inst.args[1] < mod.values.size() ? mod.values[inst.args[1]].type_id : ~0u;
        const AirType* at = ot < mod.types.size() ? &mod.types[ot] : nullptr;
        const uint32_t et = (at && at->kind == AirType::Vector && !at->elems.empty()) ? at->elems[0] : ~0u;
        if (et < mod.types.size() && mod.types[et].kind == AirType::Half) {
            const uint32_t w = spv.alloc_id();
            spv.emit_op(115 /* OpFConvert */, {spv.type_vector(t_f32, 2), w, off});
            off = w;
        }
        spv.add_capability(52 /* InterpolationFunction */);
        raw = spv.alloc_id();
        spv.emit_op(12 /* OpExtInst */, {t_v4f32, raw, glsl_ext, 78 /* InterpolateAtOffset */, var, off});
    } else {
        // Center, centroid and sample: the runtime renders single-sampled (MSAA textures are created with one
        // sample), where all three are the pixel center.
        raw = spv.alloc_id();
        spv.emit_op(61 /* OpLoad */, {t_v4f32, raw, var});
    }
    VertexInputVar vin;
    vin.var = var;
    vin.type = t_v4f32;
    const uint32_t res_t = mod.values[inst.val_idx].type_id;
    const uint32_t r = shape_stage_input(raw, vin, res_t);
    if (r == 0) {
        fail_reason = "Unsupported call " + cname + " (result type)";
        return true;
    }
    mod.values[inst.val_idx].spv_id = r;
    mod.values[inst.val_idx].spv_type = map_type(res_t);
    return true;
}

// MTL_CONTROL_POINT_FN(i32 i, ptr patch): the struct of control point i's fields (post-tessellation vertex
// function), each from its Input array at [i].
bool AirLowering::call_patch_control_point(const AirInst& inst, const std::string& cname) {
    const std::string kSuffix = ".MTL_CONTROL_POINT_FN";
    if (cname.size() < kSuffix.size() || cname.compare(cname.size() - kSuffix.size(), kSuffix.size(), kSuffix) != 0) {
        return false;
    }
    if (!tess_eval || inst.args.empty() || inst.val_idx == ~0u) {
        fail_reason = "Unsupported call " + cname + " (not in a post-tessellation vertex function)";
        return true;
    }
    const uint32_t rt = mod.values[inst.val_idx].type_id;
    const AirType* st = rt < mod.types.size() ? &mod.types[rt] : nullptr;
    if (!st || st->kind != AirType::Struct || st->elems.size() != tess_cp_inputs.size()) {
        fail_reason = "Unsupported call " + cname + " (return struct does not match the control-point field list)";
        return true;
    }
    const uint32_t idx = get_val(inst.args[0]);
    std::vector<uint32_t> ops{map_type(rt), spv.alloc_id()};
    const uint32_t res = ops[1];
    for (size_t f = 0; f < st->elems.size(); ++f) {
        const VertexInputVar& vin = tess_cp_inputs[f];
        uint32_t fv = 0;
        if (vin.var != 0) {
            uint32_t p = spv.alloc_id();
            spv.emit_op(65 /* OpAccessChain */, {spv.type_pointer(kSpvStorageInput, vin.type), p, vin.var, idx});
            uint32_t raw = spv.alloc_id();
            spv.emit_op(61 /* OpLoad */, {vin.type, raw, p});
            fv = shape_stage_input(raw, vin, st->elems[f]);
        }
        if (fv == 0) {
            if (vin.var != 0) {
                MLR_LOGW("AIR2SPV", "%s: control-point field %zu type '%s' not handled: reads as 0", fn.name.c_str(), f,
                         mod.patch_cp_inputs[f].type_name.c_str());
            }
            fv = spv.const_null(map_type(st->elems[f]));
        }
        ops.push_back(fv);
    }
    spv.emit_op(80 /* OpCompositeConstruct */, ops);
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = ops[0];
    return true;
}

uint32_t AirLowering::fetch_stage_in(uint32_t loc, uint32_t air_t) {
    auto op = [&](uint16_t opc, uint32_t type, std::vector<uint32_t> args) {
        const uint32_t id = spv.alloc_id();
        args.insert(args.begin(), {type, id});
        spv.emit_op(opc, args);
        return id;
    };
    auto u64 = [&](uint32_t v) { return op(113 /* OpUConvert */, t_u64, {v}); };
    auto ieq = [&](uint32_t a, uint32_t c) { return op(170 /* OpIEqual */, t_bool, {a, spv.const_u32(c)}); };
    auto sel = [&](uint32_t type, uint32_t c, uint32_t a, uint32_t b) { return op(169 /* OpSelect */, type, {c, a, b}); };
    auto bits = [&](uint32_t v, uint32_t shift, uint32_t mask) {
        const uint32_t s = shift ? op(194 /* OpShiftRightLogical */, t_u32, {v, spv.const_u32(shift)}) : v;
        return op(199 /* OpBitwiseAnd */, t_u32, {s, spv.const_u32(mask)});
    };
    // Address of buffer index `slot` of the compute stage: push-constant copy for 0..7, the StageArgs table above.
    auto buffer_at = [&](uint32_t slot) {
        const uint32_t clamped = op(12 /* OpExtInst */, t_u32, {glsl_ext, 38 /* UMin */, slot, spv.const_u32(31)});
        const uint32_t a = op(128 /* OpIAdd */, t_u64,
                              {stage_args_bda, op(132 /* OpIMul */, t_u64, {u64(clamped), spv.const_u64(8)})});
        uint32_t r = emit_stage_args_load(t_u64, 8, a);
        for (uint32_t k = 0; k < kPcInlineBufs; ++k) {
            const uint32_t p = op(65 /* OpAccessChain */, spv.type_pointer(kSpvStoragePushConstant, t_u64),
                                  {var_pc, spv.const_u32(kPcFirstInlineBuf + k)});
            r = sel(t_u64, ieq(slot, k), op(61 /* OpLoad */, t_u64, {p}), r);
        }
        return r;
    };
    const uint32_t pty = spv.type_pointer(kSpvStoragePhysicalStorageBuffer, t_u32);
    auto load_word = [&](uint32_t addr) {
        const uint32_t p = op(120 /* OpConvertUToPtr */, pty, {guard_addr(addr, nullptr)});
        const uint32_t v = spv.alloc_id();
        spv.emit_op(61 /* OpLoad */, {t_u32, v, p, 0x2 /* Aligned */, 4});
        return v;
    };
    const uint32_t fmt = spv.spec_const_u32(t_u32, 0, kStageInSpecBase + loc * 4);
    const uint32_t off = spv.spec_const_u32(t_u32, 0, kStageInSpecBase + loc * 4 + 1);
    const uint32_t bsr = spv.spec_const_u32(t_u32, 0, kStageInSpecBase + loc * 4 + 2);
    const uint32_t stride = spv.spec_const_u32(t_u32, 0, kStageInSpecBase + loc * 4 + 3);
    if (stage_in_index_spec == 0) stage_in_index_spec = spv.spec_const_u32(t_u32, 0, kStageInIndexSpec);

    // Element index by the layout's step function (MTLStepFunction): 0 constant, 5 / 6 thread position in grid x / y,
    // 7 / 8 the same through the index buffer; divided by the step rate.
    const uint32_t gid = load_compute_builtin_u3("air.thread_position_in_grid");
    const uint32_t step = bits(bsr, 8, 0xFF);
    const uint32_t use_y = op(166 /* OpLogicalOr */, t_bool, {ieq(step, 6), ieq(step, 8)});
    uint32_t idx = sel(t_u32, use_y, op(81 /* OpCompositeExtract */, t_u32, {gid, 1}),
                       op(81 /* OpCompositeExtract */, t_u32, {gid, 0}));
    {
        const uint32_t ib = stage_in_index_spec;
        const uint32_t itype = bits(ib, 8, 0xFF);  // 1 = UInt16, 2 = UInt32
        const uint32_t esz = sel(t_u32, ieq(itype, 1), spv.const_u32(2), spv.const_u32(4));
        const uint32_t a = op(128 /* OpIAdd */, t_u64,
                              {buffer_at(bits(ib, 0, 0xFF)), u64(op(132 /* OpIMul */, t_u32, {idx, esz}))});
        const uint32_t aligned = op(199 /* OpBitwiseAnd */, t_u64, {a, spv.const_u64(~3ULL)});
        const uint32_t w = load_word(aligned);
        const uint32_t sh = op(132 /* OpIMul */, t_u32,
                               {op(113 /* OpUConvert */, t_u32, {op(199, t_u64, {a, spv.const_u64(2)})}), spv.const_u32(8)});
        const uint32_t v16 = bits(op(194 /* OpShiftRightLogical */, t_u32, {w, sh}), 0, 0xFFFF);
        const uint32_t indexed = op(166 /* OpLogicalOr */, t_bool, {ieq(step, 7), ieq(step, 8)});
        idx = sel(t_u32, indexed, sel(t_u32, ieq(itype, 1), v16, w), idx);
    }
    const uint32_t rate = op(12 /* OpExtInst */, t_u32, {glsl_ext, 41 /* UMax */, bits(bsr, 16, 0xFFFF), spv.const_u32(1)});
    idx = op(134 /* OpUDiv */, t_u32, {idx, rate});
    idx = sel(t_u32, ieq(step, 0), spv.const_u32(0), idx);

    const uint32_t n = bits(fmt, 0, 7);
    uint32_t addr = op(128 /* OpIAdd */, t_u64, {buffer_at(bits(bsr, 0, 0xFF)), u64(off)});
    addr = op(128 /* OpIAdd */, t_u64, {addr, op(132 /* OpIMul */, t_u64, {u64(idx), u64(stride)})});
    addr = sel(t_u64, ieq(n, 0), spv.const_u64(0), addr);  // not described: no read (guard_addr's null buffer)

    const AirType* at = air_t < mod.types.size() ? &mod.types[air_t] : nullptr;
    const uint32_t et = (at && at->kind == AirType::Vector && !at->elems.empty()) ? at->elems[0] : air_t;
    const bool air_float = et < mod.types.size() &&
                           (mod.types[et].kind == AirType::Float || mod.types[et].kind == AirType::Half);
    // The format's encoding (metal_shaders.hpp kStageInSpecBase, bits 4..7): 0..2 32-bit float / uint / sint, 3..6
    // 8-bit unorm / snorm / uint / sint, 7..11 16-bit unorm / snorm / uint / sint / half. The element takes n words,
    // one word, or (n + 1) / 2 words; words past it read word 0 again (never past the element), and components the
    // format does not have are (0, 0, 0, 1). The attribute's address is taken as 4-byte aligned.
    const uint32_t kind = bits(fmt, 4, 0xF);
    auto kin = [&](uint32_t lo, uint32_t hi) {
        return op(167 /* OpLogicalAnd */, t_bool,
                  {op(174 /* OpUGreaterThanEqual */, t_bool, {kind, spv.const_u32(lo)}),
                   op(178 /* OpULessThanEqual */, t_bool, {kind, spv.const_u32(hi)})});
    };
    const uint32_t is8 = kin(3, 6), is16 = kin(7, 11);
    const uint32_t half_n = op(194 /* OpShiftRightLogical */, t_u32,
                               {op(128 /* OpIAdd */, t_u32, {n, spv.const_u32(1)}), spv.const_u32(1)});
    const uint32_t nwords = sel(t_u32, is8, spv.const_u32(1), sel(t_u32, is16, half_n, n));
    uint32_t w[4];
    for (uint32_t k = 0; k < 4; ++k) {
        const uint32_t valid = op(176 /* OpULessThan */, t_bool, {spv.const_u32(k), nwords});
        w[k] = load_word(sel(t_u64, valid, op(128 /* OpIAdd */, t_u64, {addr, spv.const_u64(4ULL * k)}), addr));
    }
    auto field = [&](uint32_t word, uint32_t shift, uint32_t width, bool sign) {  // an 8- / 16-bit lane of a word
        uint32_t v = bits(word, shift, (1u << width) - 1u);
        if (sign) {
            v = op(196 /* OpShiftLeftLogical */, t_u32, {v, spv.const_u32(32 - width)});
            v = op(195 /* OpShiftRightArithmetic */, t_u32, {v, spv.const_u32(32 - width)});
        }
        return v;
    };
    VertexInputVar vin;
    vin.is_int = !air_float;
    vin.type = air_float ? t_v4f32 : t_v4u32;
    std::vector<uint32_t> lanes;
    if (air_float) {
        const uint32_t t_v2f32 = spv.type_vector(t_f32, 2);
        auto ext = [&](uint32_t type, uint32_t inst, uint32_t arg) { return op(12 /* OpExtInst */, type, {glsl_ext, inst, arg}); };
        auto lane = [&](uint32_t vec, uint32_t i) { return op(81 /* OpCompositeExtract */, t_f32, {vec, i}); };
        const uint32_t un8 = ext(t_v4f32, 64 /* UnpackUnorm4x8 */, w[0]);
        const uint32_t sn8 = ext(t_v4f32, 63 /* UnpackSnorm4x8 */, w[0]);
        uint32_t un16[2], sn16[2], hf16[2];
        for (uint32_t h = 0; h < 2; ++h) {
            un16[h] = ext(t_v2f32, 61 /* UnpackUnorm2x16 */, w[h]);
            sn16[h] = ext(t_v2f32, 60 /* UnpackSnorm2x16 */, w[h]);
            hf16[h] = ext(t_v2f32, 62 /* UnpackHalf2x16 */, w[h]);
        }
        for (uint32_t k = 0; k < 4; ++k) {
            // 32-bit formats keep their bits (an integer format read by a float field is not converted, as before).
            uint32_t v = op(124 /* OpBitcast */, t_f32, {w[k]});
            v = sel(t_f32, ieq(kind, 3), lane(un8, k), v);
            v = sel(t_f32, ieq(kind, 4), lane(sn8, k), v);
            v = sel(t_f32, ieq(kind, 5), op(112 /* OpConvertUToF */, t_f32, {field(w[0], 8 * k, 8, false)}), v);
            v = sel(t_f32, ieq(kind, 6), op(111 /* OpConvertSToF */, t_f32, {field(w[0], 8 * k, 8, true)}), v);
            v = sel(t_f32, ieq(kind, 7), lane(un16[k / 2], k % 2), v);
            v = sel(t_f32, ieq(kind, 8), lane(sn16[k / 2], k % 2), v);
            v = sel(t_f32, ieq(kind, 9), op(112 /* OpConvertUToF */, t_f32, {field(w[k / 2], 16 * (k % 2), 16, false)}), v);
            v = sel(t_f32, ieq(kind, 10), op(111 /* OpConvertSToF */, t_f32, {field(w[k / 2], 16 * (k % 2), 16, true)}), v);
            v = sel(t_f32, ieq(kind, 11), lane(hf16[k / 2], k % 2), v);
            const uint32_t present = op(176 /* OpULessThan */, t_bool, {spv.const_u32(k), n});
            lanes.push_back(sel(t_f32, present, v, spv.const_f32(k == 3 ? 1.0f : 0.0f)));
        }
    } else {
        for (uint32_t k = 0; k < 4; ++k) {
            uint32_t v = w[k];
            v = sel(t_u32, is8, field(w[0], 8 * k, 8, false), v);
            v = sel(t_u32, op(166 /* OpLogicalOr */, t_bool, {ieq(kind, 4), ieq(kind, 6)}), field(w[0], 8 * k, 8, true), v);
            v = sel(t_u32, is16, field(w[k / 2], 16 * (k % 2), 16, false), v);
            v = sel(t_u32, op(166 /* OpLogicalOr */, t_bool, {ieq(kind, 8), ieq(kind, 10)}),
                    field(w[k / 2], 16 * (k % 2), 16, true), v);
            const uint32_t present = op(176 /* OpULessThan */, t_bool, {spv.const_u32(k), n});
            lanes.push_back(sel(t_u32, present, v, spv.const_u32(k == 3 ? 1u : 0u)));
        }
    }
    const uint32_t raw = op(80 /* OpCompositeConstruct */, vin.type, lanes);
    return shape_stage_input(raw, vin, air_t);
}

uint32_t AirLowering::load_fetch_input(const FetchInputVar& fi, uint32_t air_t, uint32_t spv_t) {
    const uint32_t img = spv.alloc_id();
    spv.emit_op(61 /* OpLoad */, {fi.img_t, img, fi.var});
    const uint32_t t_v2i32 = spv.type_vector(t_i32, 2);
    const uint32_t zero2 = spv.const_composite(t_v2i32, {spv.const_i32(0), spv.const_i32(0)});
    uint32_t texel = spv.alloc_id();
    spv.emit_op(98 /* OpImageRead */, {fi.texel_t, texel, img, zero2});
    const bool tex_int = fi.comp_t != t_f32;
    if (fi.comp_t == t_i32) {  // AIR integers are unsigned SPIR-V types: same bits
        const uint32_t u = spv.alloc_id();
        spv.emit_op(124 /* OpBitcast */, {t_v4u32, u, texel});
        texel = u;
    }
    const uint32_t lane_t = tex_int ? t_u32 : t_f32;
    auto lane = [&](uint32_t k, uint32_t etid) -> uint32_t {
        const uint32_t c = spv.alloc_id();
        spv.emit_op(81 /* OpCompositeExtract */, {lane_t, c, texel, k});
        if (etid >= mod.types.size()) return spv.const_null(lane_t);
        const AirType& et = mod.types[etid];
        const uint32_t et_spv = map_type(etid);
        if (et_spv == lane_t) return c;
        const uint32_t r = spv.alloc_id();
        if (et.kind == AirType::Half && !tex_int) {
            spv.emit_op(115 /* OpFConvert */, {et_spv, r, c});
        } else if (et.kind == AirType::Int && tex_int) {
            spv.emit_op(113 /* OpUConvert */, {et_spv, r, c});
        } else if (et.kind == AirType::Bool && tex_int) {
            spv.emit_op(171 /* OpINotEqual */, {t_bool, r, c, spv.const_u32(0)});
        } else {
            return spv.const_null(et_spv);
        }
        return r;
    };
    const AirType* at = air_t < mod.types.size() ? &mod.types[air_t] : nullptr;
    if (at && at->kind == AirType::Vector && !at->elems.empty()) {
        std::vector<uint32_t> ops{spv_t, spv.alloc_id()};
        for (uint32_t k = 0; k < std::clamp<uint32_t>(at->count, 2, 4); ++k) ops.push_back(lane(k, at->elems[0]));
        spv.emit_op(80 /* OpCompositeConstruct */, ops);
        return ops[1];
    }
    if (at && (at->kind == AirType::Int || at->kind == AirType::Bool || at->kind == AirType::Float ||
               at->kind == AirType::Half)) {
        return lane(0, air_t);
    }
    MLR_LOGW("AIR2SPV", "%s: framebuffer fetch parameter of unexpected type: reads as 0", fn.name.c_str());
    return spv.const_null(spv_t);
}

// Kernel / stage parameters: built-ins, inputs, buffers, textures.
void AirLowering::bind_parameters() {
    // Materialize Entry Function Parameters
    for (uint32_t vi = 0; vi < mod.values.size(); ++vi) {
        auto& v = mod.values[vi];
        if (v.kind != AirValue::Param) continue;
        AirParamMeta pm;
        for (const auto& m : mod.param_meta) {
            if (m.arg_idx == v.param_idx) { pm = m; break; }
        }
        uint32_t spv_t = map_type(v.type_id);
        v.spv_type = spv_t;
        // A uint built-in in a `ushort` parameter ([[vertex_id]], [[instance_id]], ... may be 16-bit in Metal).
        auto load_id = [&](uint32_t var) {
            uint32_t id = spv.alloc_id();
            spv.emit_op(61 /* OpLoad */, {t_u32, id, var});
            if (spv_t != t_u32 && spv_t != 0) {
                const uint32_t c = spv.alloc_id();
                spv.emit_op(spv_t == t_i32 ? 124 /* OpBitcast */ : 113 /* OpUConvert */, {spv_t, c, id});
                id = c;
            }
            return id;
        };
        if (pm.semantic == "air.vertex_id") {
            v.spv_id = load_id(in_vid);
        } else if (pm.semantic == "air.instance_id") {
            v.spv_id = load_id(in_iid);
        } else if ((pm.semantic == "air.base_vertex" && in_base_vertex != 0) ||
                   (pm.semantic == "air.base_instance" && in_base_instance != 0) ||
                   (pm.semantic == "air.render_target_array_index" && in_layer != 0) ||
                   (pm.semantic == "air.viewport_array_index" && in_viewport_index != 0)) {
            const uint32_t src = pm.semantic == "air.base_vertex"                   ? in_base_vertex
                                 : pm.semantic == "air.base_instance"               ? in_base_instance
                                 : pm.semantic == "air.render_target_array_index"   ? in_layer
                                                                                    : in_viewport_index;
            uint32_t id = spv.alloc_id();
            spv.emit_op(61 /* OpLoad */, {t_u32, id, src});
            v.spv_id = id;
            if (spv_t != t_u32 && spv_t != 0) {  // AIR i32 maps to uint; anything narrower is converted
                uint32_t c = spv.alloc_id();
                spv.emit_op(113 /* OpUConvert */, {spv_t, c, id});
                v.spv_id = c;
            }
        } else if (pm.semantic == "air.render_target" && fetch_inputs.count(v.param_idx)) {
            v.spv_id = load_fetch_input(fetch_inputs[v.param_idx], v.type_id, spv_t);
        } else if (pm.semantic == "air.position") {
            uint32_t id = spv.alloc_id();
            spv.emit_op(61 /* OpLoad */, {t_v4f32, id, in_frag_coord});
            v.spv_id = id;
        } else if (pm.semantic == "air.fragment_input" && frag_in_locs.count(v.param_idx) &&
                   frag_in_locs[v.param_idx].is_int) {
            // Flat uvec4 lanes -> the AIR value (i1: != 0, narrower ints: truncate, float lanes: bit-cast).
            uint32_t raw = spv.alloc_id();
            spv.emit_op(61 /* OpLoad */, {t_v4u32, raw, frag_in_locs[v.param_idx].var});
            auto lane_to_air = [&](uint32_t k, uint32_t etid) -> uint32_t {
                uint32_t c = spv.alloc_id();
                spv.emit_op(81 /* OpCompositeExtract */, {t_u32, c, raw, k});
                if (etid >= mod.types.size()) return spv.const_null(t_u32);
                const auto& et = mod.types[etid];
                const uint32_t et_spv = map_type(etid);
                uint32_t r = spv.alloc_id();
                if (et.kind == AirType::Int || et.kind == AirType::Bool) {
                    if (et_spv == t_u32) return c;
                    if (et_spv == t_bool) {
                        spv.emit_op(171 /* OpINotEqual */, {t_bool, r, c, spv.const_u32(0)});
                    } else {
                        spv.emit_op(113 /* OpUConvert */, {et_spv, r, c});
                    }
                    return r;
                }
                spv.emit_op(124 /* OpBitcast */, {t_f32, r, c});
                if (et.kind == AirType::Half) {
                    uint32_t h = spv.alloc_id();
                    spv.emit_op(115 /* OpFConvert */, {et_spv, h, r});
                    return h;
                }
                return et.kind == AirType::Float ? r : spv.const_null(et_spv);
            };
            const AirType* at = v.type_id < mod.types.size() ? &mod.types[v.type_id] : nullptr;
            if (at && at->kind == AirType::Vector && !at->elems.empty()) {
                std::vector<uint32_t> op{spv_t, spv.alloc_id()};
                for (uint32_t k = 0; k < std::clamp<uint32_t>(at->count, 2, 4); ++k) op.push_back(lane_to_air(k, at->elems[0]));
                spv.emit_op(80 /* OpCompositeConstruct */, op);
                v.spv_id = op[1];
            } else if (at && (at->kind == AirType::Int || at->kind == AirType::Bool || at->kind == AirType::Float ||
                              at->kind == AirType::Half)) {
                v.spv_id = lane_to_air(0, v.type_id);
            } else {
                v.spv_id = spv.const_null(spv_t);
            }
        } else if (pm.semantic == "air.fragment_input" && frag_in_locs.count(v.param_idx)) {
            uint32_t raw = spv.alloc_id();
            spv.emit_op(61 /* OpLoad */, {t_v4f32, raw, frag_in_locs[v.param_idx].var});
            if (spv_t == t_v4f32) {
                v.spv_id = raw;
            } else if (v.type_id < mod.types.size()) {
                const auto& at = mod.types[v.type_id];
                auto extract_f = [&](uint32_t comp) -> uint32_t {
                    uint32_t c = spv.alloc_id();
                    spv.emit_op(81 /* OpCompositeExtract */, {t_f32, c, raw, comp});
                    return c;
                };
                if (at.kind == AirType::Float) {
                    v.spv_id = extract_f(0);
                } else if (at.kind == AirType::Half) {
                    uint32_t f = extract_f(0);
                    uint32_t h = spv.alloc_id();
                    spv.emit_op(115 /* OpFConvert */, {spv_t, h, f});
                    v.spv_id = h;
                } else if (at.kind == AirType::Vector) {
                    uint32_t cnt = std::clamp<uint32_t>(at.count, 2, 4);
                    uint32_t et_id = at.elems.empty() ? 0 : at.elems[0];
                    bool is_half = et_id < mod.types.size() && mod.types[et_id].kind == AirType::Half;
                    bool is_int = et_id < mod.types.size() && mod.types[et_id].kind == AirType::Int;
                    std::vector<uint32_t> cs;
                    for (uint32_t k = 0; k < cnt; ++k) cs.push_back(extract_f(k));
                    uint32_t fv = (cnt == 4) ? raw : spv.alloc_id();
                    if (cnt < 4) {
                        uint32_t fvt = spv.type_vector(t_f32, cnt);
                        std::vector<uint32_t> op{fvt, fv};
                        op.insert(op.end(), cs.begin(), cs.end());
                        spv.emit_op(80 /* OpCompositeConstruct */, op);
                    }
                    if (is_half) {
                        uint32_t hv = spv.alloc_id();
                        spv.emit_op(115 /* OpFConvert */, {spv_t, hv, fv});
                        v.spv_id = hv;
                    } else if (is_int) {
                        uint32_t iv = spv.alloc_id();
                        spv.emit_op(109 /* OpConvertFToU */, {spv_t, iv, fv});
                        v.spv_id = iv;
                    } else {
                        v.spv_id = fv;
                    }
                } else {
                    v.spv_id = spv.const_null(spv_t);
                }
            } else {
                v.spv_id = spv.const_null(spv_t);
            }
        } else if (pm.semantic == "air.vertex_input" && vertex_inputs.count(v.param_idx)) {
            const VertexInputVar& vin = vertex_inputs[v.param_idx];
            uint32_t raw = spv.alloc_id();
            spv.emit_op(61 /* OpLoad */, {vin.type, raw, vin.var});
            v.spv_id = shape_stage_input(raw, vin, v.type_id);
            if (v.spv_id == 0) {
                MLR_LOGW("AIR2SPV", "%s: vertex input attribute(%u) type '%s' not handled: reads as 0", fn.name.c_str(),
                         pm.location_idx, pm.type_name.c_str());
                v.spv_id = spv.const_null(spv_t);
            }
        } else if (pm.semantic == "air.position_in_patch" && in_tess_coord != 0) {
            // float3 (triangle: barycentric) or float2 (quad) [[position_in_patch]] -> TessCoord.
            uint32_t tc = spv.alloc_id();
            spv.emit_op(61 /* OpLoad */, {t_v3f32, tc, in_tess_coord});
            v.spv_id = tc;
            if (spv_t != t_v3f32) {
                const AirType* at = v.type_id < mod.types.size() ? &mod.types[v.type_id] : nullptr;
                if (at && at->kind == AirType::Vector && at->count == 2 && spv_t == spv.type_vector(t_f32, 2)) {
                    v.spv_id = spv.alloc_id();
                    spv.emit_op(79 /* OpVectorShuffle */, {spv_t, v.spv_id, tc, tc, 0, 1});
                } else {
                    MLR_LOGW("AIR2SPV", "%s: position_in_patch of unexpected type: reads as 0", fn.name.c_str());
                    v.spv_id = spv.const_null(spv_t);
                }
            }
        } else if (pm.semantic == "air.sample_mask_in" && in_sample_mask != 0) {
            uint32_t p = spv.alloc_id();
            spv.emit_op(65 /* OpAccessChain */, {spv.type_pointer(kSpvStorageInput, t_u32), p, in_sample_mask,
                                                 spv.const_u32(0)});
            uint32_t m = spv.alloc_id();
            spv.emit_op(61 /* OpLoad */, {t_u32, m, p});
            if (spv_t == t_u32) {
                v.spv_id = m;
            } else {
                MLR_LOGW("AIR2SPV", "%s: sample_mask input of unexpected type: reads as 0", fn.name.c_str());
                v.spv_id = spv.const_null(spv_t);
            }
        } else if ((pm.semantic == "air.patch_id" || pm.semantic == "air.primitive_id") && in_patch_id != 0) {
            v.spv_id = load_id(in_patch_id);
        } else if (pm.semantic == "air.patch_control_point_input" && tess_eval) {
            // Opaque: only MTL_CONTROL_POINT_FN reads it (call_patch_control_point).
            v.spv_id = spv.const_null(spv_t);
        } else if (pm.semantic == "air.front_facing" && in_front_facing != 0) {
            uint32_t b = spv.alloc_id();
            spv.emit_op(61 /* OpLoad */, {t_bool, b, in_front_facing});
            if (spv_t == t_bool) {
                v.spv_id = b;
            } else if (spv_t == t_u32) {
                v.spv_id = spv.alloc_id();
                spv.emit_op(169 /* OpSelect */, {spv_t, v.spv_id, b, spv.const_u32(1), spv.const_u32(0)});
            } else {
                MLR_LOGW("AIR2SPV", "%s: front_facing parameter of unexpected type: reads as 0", fn.name.c_str());
                v.spv_id = spv.const_null(spv_t);
            }
        } else if (pm.semantic == "air.stage_in" && fn.stage == ShaderStage::Compute && !pm.unused &&
                   pm.location_idx < kStageInLocations) {
            v.spv_id = fetch_stage_in(pm.location_idx, v.type_id);
            if (v.spv_id == 0) {
                MLR_LOGW("AIR2SPV", "%s: stage_in attribute(%u) type '%s' not handled: reads as 0", fn.name.c_str(),
                         pm.location_idx, pm.type_name.c_str());
                v.spv_id = spv.const_null(spv_t);
            }
        } else if (fn.stage == ShaderStage::Compute && is_compute_builtin(pm.semantic)) {
            v.spv_id = adapt_u3_to(load_compute_builtin_u3(pm.semantic), spv_t, v.type_id);
        } else if ((pm.semantic == "air.buffer" || pm.semantic == "air.indirect_buffer") && pm.location_idx < 32) {
            if (pm.location_idx < kPcInlineBufs) {
                // Push-constant copy of the table slot (see the Push Constants struct).
                const uint32_t member = kPcFirstInlineBuf + (fn.stage == ShaderStage::Fragment ? kPcInlineBufs : 0u) +
                                        static_cast<uint32_t>(pm.location_idx);
                uint32_t bp = spv.alloc_id();
                spv.emit_op(65 /* OpAccessChain */,
                            {spv.type_pointer(kSpvStoragePushConstant, t_u64), bp, var_pc, spv.const_u32(member)});
                v.spv_id = spv.alloc_id();
                spv.emit_op(61 /* OpLoad */, {t_u64, v.spv_id, bp});
            } else {
                uint32_t off_id = spv.const_u64(static_cast<uint64_t>(pm.location_idx) * 8ULL);
                uint32_t slot_addr = spv.alloc_id();
                spv.emit_op(128 /* OpIAdd */, {t_u64, slot_addr, stage_args_bda, off_id});
                v.spv_id = emit_stage_args_load(t_u64, 8, slot_addr);
            }
            v.guarded_spv_id = guard_addr(v.spv_id, &v.guard_mask);
            v.guarded_off = 0;
            v.guarded_root = v.guarded_spv_id;
            v.is_physical_ptr = true;
            if (pm.location_idx < kPcInlineBufs && ubo_slot_var[pm.location_idx] != 0) {
                const UboRoot ur = make_ubo_root(static_cast<uint32_t>(pm.location_idx), v.spv_id);
                if (ur.var != 0) ubo_roots[v.guarded_root] = ur;
            }
            if (rbuf_on) {
                rbuf_roots[v.guarded_root] =
                    rbuf_view_word(static_cast<uint32_t>(pm.location_idx), fn.stage == ShaderStage::Fragment);
            }
        } else if (pm.semantic == "air.texture" && pm.location_idx < 64) {
            uint32_t off_id = spv.const_u64(256ULL + static_cast<uint64_t>(pm.location_idx) * 4ULL);
            uint32_t slot_addr = spv.alloc_id();
            spv.emit_op(128 /* OpIAdd */, {t_u64, slot_addr, stage_args_bda, off_id});
            uint32_t idx32 = emit_stage_args_load(t_u32, 4, slot_addr);
            uint32_t idx64 = spv.alloc_id();
            spv.emit_op(113 /* OpUConvert */, {t_u64, idx64, idx32});
            uint32_t handle = spv.alloc_id();
            spv.emit_op(128 /* OpIAdd */, {t_u64, handle, idx64, spv.const_u64(kTexGpuIdBase)});
            v.spv_id = handle;
        } else if (pm.semantic == "air.sampler" && pm.location_idx < 16) {
            uint32_t off_id = spv.const_u64(512ULL + static_cast<uint64_t>(pm.location_idx) * 4ULL);
            uint32_t slot_addr = spv.alloc_id();
            spv.emit_op(128 /* OpIAdd */, {t_u64, slot_addr, stage_args_bda, off_id});
            uint32_t idx32 = emit_stage_args_load(t_u32, 4, slot_addr);
            uint32_t idx64 = spv.alloc_id();
            spv.emit_op(113 /* OpUConvert */, {t_u64, idx64, idx32});
            uint32_t handle = spv.alloc_id();
            spv.emit_op(128 /* OpIAdd */, {t_u64, handle, idx64, spv.const_u64(kSmpGpuIdBase)});
            v.spv_id = handle;
        } else {
            if (!pm.unused && (!pm.unknown.empty() || !pm.semantic.empty())) {
                MLR_LOGW("AIR2SPV", "%s: parameter %u semantic '%s' is not materialized for this stage: reads as 0",
                         fn.name.c_str(), v.param_idx, (pm.unknown.empty() ? pm.semantic : pm.unknown).c_str());
            }
            v.spv_id = spv.const_null(spv_t);
        }
    }
}

// Compute grid clip (threads outside a dispatchThreads grid).
void AirLowering::setup_grid_clip() {
    // dispatchThreads: Metal never launches threads outside the grid, Vulkan launches whole
    // workgroups. The runtime stores the grid size at StageArgs+kStageArgsGridOffset (0 = no clip).
    //
    // The branch that returns for those threads is placed after the uniform constant-load chains at the top of the
    // entry block (mod.entry_uniform_prefix; emit_grid_clip in the emission loop), not before them. The return makes
    // the rest of the shader non-uniform control flow for nir_opt_preamble, which moves a load out of it only when
    // the load is ACCESS_CAN_SPECULATE (never set for PhysicalStorageBuffer loads): with the branch first, every
    // argument-buffer pointer chase of a compute shader, and the null / wild guard of each loaded pointer, ran in
    // every wave. IR3 of the hot pipelines (logs 091648, 155511, 162803): 14-16 guards per VS / FS, all in the
    // preamble; 3-19 per CS, all in the main body, with 11-66 ldg (cs:28ef893fab44: 57 ldg, ~200 of its 1221
    // instructions). Those chain members only read constant memory at uniform addresses, so threads outside the
    // grid may run them.
    bb0_lbl = entry_lbl;
    if (fn.stage == ShaderStage::Compute) {
        uint32_t gaddr = spv.alloc_id();
        spv.emit_op(128 /* OpIAdd */, {t_u64, gaddr, stage_args_bda, spv.const_u64(kStageArgsGridOffset)});
        uint32_t grid = emit_stage_args_load(t_v3u32, 4, gaddr);
        uint32_t gx = spv.alloc_id();
        spv.emit_op(81 /* OpCompositeExtract */, {t_u32, gx, grid, 0});
        uint32_t has_grid = spv.alloc_id();
        spv.emit_op(171 /* OpINotEqual */, {t_bool, has_grid, gx, spv.const_u32(0)});
        uint32_t gid = spv.alloc_id();
        spv.emit_op(61 /* OpLoad */, {t_v3u32, gid, in_gid});
        uint32_t t_v3b = spv.type_vector(t_bool, 3);
        uint32_t ge = spv.alloc_id();
        spv.emit_op(174 /* OpUGreaterThanEqual */, {t_v3b, ge, gid, grid});
        uint32_t any_ge = spv.alloc_id();
        spv.emit_op(154 /* OpAny */, {t_bool, any_ge, ge});
        uint32_t outside_grid = spv.alloc_id();
        spv.emit_op(167 /* OpLogicalAnd */, {t_bool, outside_grid, has_grid, any_ge});
        // Dispatch-range guard: Adreno 8xx was observed to launch an extra row of workgroups for
        // some odd group counts (reported on Adreno 825/830 by the d2r-mobile port, issues #256/#261:
        // flickering light lists). Those workgroups would write past the game's tile buffers, so any
        // workgroup outside NumWorkgroups returns immediately.
        uint32_t wgid = spv.alloc_id();
        spv.emit_op(61 /* OpLoad */, {t_v3u32, wgid, in_wgid});
        uint32_t nwg = spv.alloc_id();
        spv.emit_op(61 /* OpLoad */, {t_v3u32, nwg, in_nwg});
        uint32_t wg_ge = spv.alloc_id();
        spv.emit_op(174 /* OpUGreaterThanEqual */, {t_v3b, wg_ge, wgid, nwg});
        uint32_t wg_out = spv.alloc_id();
        spv.emit_op(154 /* OpAny */, {t_bool, wg_out, wg_ge});
        uint32_t outside = wg_out;  // whole extra workgroups are uniform: returning is always safe
        if (cs_has_barrier) {
            thread_inactive = outside_grid;
            write_sink = spv.alloc_id();
            spv.emit_op(128 /* OpIAdd */, {t_u64, write_sink, null_bda, spv.const_u64(kWriteSinkOffset)});
        } else {
            outside = spv.alloc_id();
            spv.emit_op(166 /* OpLogicalOr */, {t_bool, outside, outside_grid, wg_out});
        }
        grid_clip_cond = outside;
        grid_clip_body_lbl = spv.alloc_id();
        bb0_lbl = grid_clip_body_lbl;
    }
}

}  // namespace machlator::gfx::metal::air
