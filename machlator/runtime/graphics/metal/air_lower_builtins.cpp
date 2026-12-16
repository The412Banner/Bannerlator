// Built-in functions.
//
// The built-in function table (kBuiltins) and its non-texture entries: math, integer bit operations,
// SIMD-group operations, barriers, atomics, ray queries; the SIMD-group helpers and the discard helper.
// Part of the AIR -> SPIR-V lowering (class air::AirLowering, air_lower.hpp), split out of the former
// lower_air_bitcode_to_spirv function in 0.1.231 (docs/runtime-audit.md, phase 5, S16).

#include "air_lower.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <unordered_map>

#include "../../core/logger.hpp"

namespace machlator::gfx::metal::air {

// The built-in function table, in matching order: lower_call gives a call to the first entry that accepts it.
// Each entry checks the callee name and its other conditions itself; the order is that of the if / else
// chain it replaced (0.1.231) and matters where conditions overlap (fast_ / plain variants, substring
// matches, two entries for the same names with different conditions).
const AirLowering::Builtin AirLowering::kBuiltins[] = {
    {"mlr.rq., mlr.rt.fn_id, air.get_function_pointer_visible_function_table, air.get_size_visible_function_table", &AirLowering::call_ray_query},
    {"air.fast_fabs, air.fabs", &AirLowering::call_fabs},
    {"air.fast_floor", &AirLowering::call_fast_floor},
    {"air.fast_ceil", &AirLowering::call_fast_ceil},
    {"air.fast_rint", &AirLowering::call_fast_rint},
    {"air.fast_clamp", &AirLowering::call_fast_clamp},
    {"air.min.s., llvm.smin", &AirLowering::call_min_s},
    {"air.min.u., llvm.umin", &AirLowering::call_min_u},
    {"air.max.s., llvm.smax", &AirLowering::call_max_s},
    {"air.max.u., llvm.umax", &AirLowering::call_max_u},
    {"air.dfdx", &AirLowering::call_dfdx},
    {"air.dfdy", &AirLowering::call_dfdy},
    {"air.fwidth", &AirLowering::call_fwidth},
    {"air.fast_sqrt", &AirLowering::call_fast_sqrt},
    {"air.fast_rsqrt", &AirLowering::call_fast_rsqrt},
    {"air.fast_sin", &AirLowering::call_fast_sin},
    {"air.fast_cos", &AirLowering::call_fast_cos},
    {"air.fast_exp2", &AirLowering::call_fast_exp2},
    {"air.fast_log2", &AirLowering::call_fast_log2},
    {"air.fast_fract", &AirLowering::call_fast_fract},
    {"air.fast_fmin", &AirLowering::call_fast_fmin},
    {"air.fast_fmax", &AirLowering::call_fast_fmax},
    {"air.fma", &AirLowering::call_fma},
    {"air.fast_saturate", &AirLowering::call_fast_saturate},
    {"air.dot.", &AirLowering::call_dot},
    {"air.convert.f.", &AirLowering::call_convert_f},
    {"air.sample_texture_3d, air.sample_texture_cube, air.read_texture_3d", &AirLowering::call_sample_texture_3d_cube},
    {"air.sample_compare_depth_2d", &AirLowering::call_sample_compare_depth},
    {"air.sample_compare_depth_cube", &AirLowering::call_sample_compare_depth_cube},
    {"air.sample_depth_cube", &AirLowering::call_sample_depth_cube},
    {"air.gather_compare_depth_2d", &AirLowering::call_gather_compare_depth},
    {"air.sample_texture_2d_array, air.sample_texture_2d, air.sample_texture_1d_array, air.sample_texture_1d", &AirLowering::call_sample_texture_2d},
    {"air.read_texture_2d_array, air.read_texture_2d, air.read_texture_2d_ms, air.read_texture_1d", &AirLowering::call_read_texture_2d},
    {"air.is_function_constant_defined, air.get_num_samples_texture_2d_ms", &AirLowering::call_const_query},
    {"air.write_texture_2d, air.write_texture_3d, air.write_texture_1d", &AirLowering::call_write_texture},
    {"air.gather_texture_2d_array.v4f32, air.gather_texture_2d_array.u.v4i32, air.gather_texture_2d_array.s.v4i32, "
     "air.gather_texture_2d.v4f32, air.gather_texture_2d.u.v4i32, air.gather_texture_2d.s.v4i32", &AirLowering::call_gather_texture_2d},
    {"llvm.lifetime., llvm.dbg., llvm.assume, llvm.experimental.noalias, llvm.donothing", &AirLowering::call_ignored_intrinsic},
    {"air.simdgroup.barrier, air.wg.barrier", &AirLowering::call_barrier},
    {"air.fence_texture", &AirLowering::call_fence_texture},
    {"irconverter_discard", &AirLowering::call_irconverter_discard},
    {"air.simd_broadcast_first", &AirLowering::call_simd_broadcast_first},
    {"air.simd_is_helper_thread", &AirLowering::call_simd_is_helper_thread},
    {"air.atomic.global., air.atomic.local.", &AirLowering::call_atomic_memory},
    {"air.fast_atan., air.atan., air.fast_acos., air.acos., air.fast_asin., air.asin.", &AirLowering::call_inverse_trig},
    {"air.atomic.fence", &AirLowering::call_atomic_fence},
    {"air.fast_tan., air.tan.", &AirLowering::call_tan},
    {"air.reverse_bits.", &AirLowering::call_reverse_bits},
    {"air.simd_or., air.simd_and., air.simd_xor., air.simd_max., air.simd_min., air.simd_sum., air.simd_any, air.simd_all", &AirLowering::call_simd_reduce_vertex},
    {"air.simd_or., air.simd_and., air.simd_xor., air.simd_max., air.simd_min., air.simd_sum.", &AirLowering::call_simd_reduce},
    {"air.simd_ballot.", &AirLowering::call_simd_ballot},
    {"air.get_num_mip_levels_texture_2d", &AirLowering::call_texture_levels_2d},
    {"air.get_width_texture_2d, air.get_height_texture_2d, air.get_array_size_texture_2d_array", &AirLowering::call_texture_size_2d},
    {"air.ctz., llvm.cttz.", &AirLowering::call_ctz},
    {"llvm.ctpop.", &AirLowering::call_llvm_ctpop},
    {"air.simd_is_first", &AirLowering::call_simd_is_first},
    {"llvm.abs.", &AirLowering::call_llvm_abs},
    {"air.popcount.", &AirLowering::call_popcount},
    {"llvm.bitreverse.", &AirLowering::call_llvm_bitreverse},
    {"air.clz.", &AirLowering::call_clz},
    {"air.extract_bits.", &AirLowering::call_extract_bits},
    {"air.unpack., air.pack.", &AirLowering::call_pack_unpack},
    {"air.simd_prefix_exclusive_sum.",&AirLowering::call_simd_prefix_exclusive_sum},
    {"<fn>spvFindUMSB, <fn>spvFindSMSB", &AirLowering::call_spv_find_msb},
    {"air.simd_any, air.simd_all", &AirLowering::call_simd_any_all},
    {"llvm.fshl.i32, llvm.fshr.i32", &AirLowering::call_funnel_shift},
    {"air.store.device_coherent.i32", &AirLowering::call_store_coherent},
    {"air.load.device_coherent.i32", &AirLowering::call_load_coherent},
    {"air.get_width_texture_3d, air.get_height_texture_3d, air.get_depth_texture_3d, air.get_width_texture_cube, "
     "air.get_height_texture_cube, air.get_array_size_texture_cube_array", &AirLowering::call_texture_size_3d},
    {"air.get_num_mip_levels_texture_3d, air.get_num_mip_levels_texture_cube", &AirLowering::call_texture_levels_3d},
    {"air.atomic_, _explicit_texture_2d", &AirLowering::call_texture_atomic_2d},
    {"air.read_texture_buffer_1d, air.write_texture_buffer_1d, air.atomic_, _explicit_texture_buffer_1d", &AirLowering::call_texture_buffer},
    {"air.get_width_texture_buffer_1d", &AirLowering::call_texture_buffer_width},
    {"air.simd_shuffle., air.simd_shuffle_xor., air.quad_shuffle_xor., air.simd_shuffle_up., air.simd_shuffle_down.", &AirLowering::call_simd_shuffle},
    // Natively compiled MSL (Lies of P / UE4 4.27) and not the Metal shader converter: precise math functions
    // next to the fast_ ones, llvm.* math intrinsics (llvm.fmuladd), integer conversions, any / all and a plain
    // air.discard_fragment. Last, so the entries above keep the names they already lowered.
    {"air.convert.s., air.convert.u.", &AirLowering::call_convert_int},
    {"air.discard_fragment", &AirLowering::call_discard_fragment},
    {"air.interpolate_", &AirLowering::call_interpolate},
    {"air.any., air.all.", &AirLowering::call_any_all},
    {"llvm.memset.", &AirLowering::call_llvm_memset},
    {"llvm.memcpy.", &AirLowering::call_llvm_memcpy},
    {"<fn>.MTL_CONTROL_POINT_FN", &AirLowering::call_patch_control_point},
    {"air.<math>, air.fast_<math>, llvm.<math>", &AirLowering::call_generic_math},
};

// Appends `void demote_if(bool c) { if (c) demote; }` after the entry function.
void AirLowering::emit_aux_functions() {
    for (uint32_t k = 0; k < 3; ++k) {
        if (tb_fetch_fn[k] != 0) emit_tb_fetch_fn(k);
    }
    if (tb_read_fn != 0) emit_tb_read_fn();
    for (uint32_t w = 1; w <= 4; ++w) {
        if (rbuf_fn[w] != 0) emit_rbuf_fn(w);
    }
    if (rbuf_on) note_rbuf_translation(rbuf_loads);
    if (tb_write_fn != 0) emit_tb_write_fn();
    for (uint32_t k = 0; k < 3; ++k) {
        for (uint32_t st = 0; st < 2; ++st) {
            if (tb_view_read_fn[st][k] != 0) emit_tb_view_read_fn(st != 0, k);
        }
        if (tb_view_write_fn[k] != 0) emit_tb_view_write_fn(k);
    }
    emit_wg_store_fns();
    if (demote_fn == 0) return;
    spv.begin_function(t_void, demote_fn, demote_fn_t);
    const uint32_t cond = spv.alloc_id();
    spv.emit_op(55 /* OpFunctionParameter */, {t_bool, cond});
    const uint32_t l_entry = spv.alloc_id(), l_demote = spv.alloc_id(), l_merge = spv.alloc_id();
    spv.add_label_id(l_entry);
    spv.emit_op(247 /* OpSelectionMerge */, {l_merge, 0});
    spv.emit_op(250 /* OpBranchConditional */, {cond, l_demote, l_merge});
    spv.add_label_id(l_demote);
    spv.emit_op(5380 /* OpDemoteToHelperInvocationEXT */, {});
    spv.emit_op(249 /* OpBranch */, {l_merge});
    spv.add_label_id(l_merge);
    spv.emit_op(253 /* OpReturn */, {});
    spv.end_function();
}

// Emulated clip distances (fragment stage, kClipEmulLocation): demote when any interpolated distance is negative,
// like the clipper would have cut the primitive there. Emitted at the start of main.
void AirLowering::emit_clip_emulation_test() {
    if (fn.stage != ShaderStage::Fragment || in_clip_emul == 0 || demote_fn == 0) return;
    const uint32_t v = spv.alloc_id();
    spv.emit_op(61 /* OpLoad */, {t_v4f32, v, in_clip_emul});
    const uint32_t zero = spv.const_f32(0.0f);
    const uint32_t zeros = spv.alloc_id();
    spv.emit_op(80 /* OpCompositeConstruct */, {t_v4f32, zeros, zero, zero, zero, zero});
    const uint32_t t_v4bool = spv.type_vector(t_bool, 4);
    const uint32_t lt = spv.alloc_id();
    spv.emit_op(184 /* OpFOrdLessThan */, {t_v4bool, lt, v, zeros});
    const uint32_t any = spv.alloc_id();
    spv.emit_op(154 /* OpAny */, {t_bool, any, lt});
    const uint32_t r = spv.alloc_id();
    spv.emit_op(57 /* OpFunctionCall */, {t_void, r, demote_fn, any});
}

// 32-lane SIMD-group model (var_sg_lane): wave lane, lane within the cluster, first wave lane of the cluster.
uint32_t AirLowering::sg_wave_lane() {
    uint32_t id = spv.alloc_id();
    spv.emit_op(61 /* OpLoad */, {t_u32, id, var_sg_lane});
    return id;
}

uint32_t AirLowering::sg_and(uint32_t a, uint32_t mask) {
    uint32_t id = spv.alloc_id();
    spv.emit_op(199 /* OpBitwiseAnd */, {t_u32, id, a, spv.const_u32(mask)});
    return id;
}

// Ballot of `pred` restricted to this lane's 32-lane cluster (bit i = cluster lane i). The wave is 64 lanes (Turnip
// without double threadsize; sg_cluster_read relies on the same), so the word is x or y: a select of two constant
// extracts. OpVectorExtractDynamic (index lane >> 5) became a 4-way select over the whole uvec4 in NIR and kept
// all four ballot words live (cs:9e8b spills since v32).
uint32_t AirLowering::sg_ballot_word(uint32_t pred) {
    spv.add_capability(64 /* GroupNonUniformBallot */);
    const uint32_t t_v4u = spv.type_vector(t_u32, 4);
    uint32_t bal = spv.alloc_id();
    spv.emit_op(339 /* OpGroupNonUniformBallot */, {t_v4u, bal, spv.const_u32(3 /* Subgroup */), pred});
    uint32_t wx = spv.alloc_id(), wy = spv.alloc_id();
    spv.emit_op(81 /* OpCompositeExtract */, {t_u32, wx, bal, 0});
    spv.emit_op(81 /* OpCompositeExtract */, {t_u32, wy, bal, 1});
    uint32_t lo = spv.alloc_id();
    spv.emit_op(176 /* OpULessThan */, {t_bool, lo, sg_wave_lane(), spv.const_u32(32)});
    uint32_t w = spv.alloc_id();
    spv.emit_op(169 /* OpSelect */, {t_u32, w, lo, wx, wy});
    return w;
}

// Wave lane of the first active lane of this cluster.
uint32_t AirLowering::sg_first_lane() {
    uint32_t w = sg_ballot_word(spv.const_bool(true));
    uint32_t lsb = spv.alloc_id();
    spv.emit_op(12 /* OpExtInst */, {t_u32, lsb, glsl_ext, 73 /* FindILsb */, w});
    uint32_t r = spv.alloc_id();
    spv.emit_op(197 /* OpBitwiseOr */, {t_u32, r, sg_and(sg_wave_lane(), ~31u), lsb});
    return r;
}

// Lane-transfer op `op` (OpGroupNonUniformShuffle 345 / Broadcast 337 / ShuffleUp 347 / ShuffleDown 348) of a
// value of AIR type `air_t` (SPIR-V type `rt`) with lane / delta operand `src`. 8/16-bit and half operands are
// widened to 32 bits and 64-bit ones split into two words (no shaderSubgroupExtendedTypes).
// Also OpGroupNonUniformBroadcastFirst (338, `src` ignored: whole-wave first active lane).
uint32_t AirLowering::sg_xfer(uint16_t op, uint32_t val, uint32_t rt, uint32_t air_t, uint32_t src) {
    // ShuffleXor (346) belongs to GroupNonUniformShuffle with Shuffle; Up / Down (347, 348) to ...ShuffleRelative.
    spv.add_capability((op == 337 || op == 338) ? 64u /* GroupNonUniformBallot */
                       : (op == 345 || op == 346) ? 65u /* GroupNonUniformShuffle */ : 66u /* ...ShuffleRelative */);
    uint32_t elem_t = air_t, lanes = 1;
    if (elem_t < mod.types.size() && mod.types[elem_t].kind == AirType::Vector && !mod.types[elem_t].elems.empty()) {
        lanes = mod.types[elem_t].count;
        elem_t = mod.types[elem_t].elems[0];
    }
    const AirType* et = elem_t < mod.types.size() ? &mod.types[elem_t] : nullptr;
    const bool is_half = et && et->kind == AirType::Half;
    const bool narrow_int = et && et->kind == AirType::Int && et->bits > 1 && et->bits < 32;
    const bool wide64 = lanes == 1 && (rt == t_u64 || (et && et->kind == AirType::Int && et->bits == 64));
    uint32_t op_t = rt, op_val = val;
    if (is_half || narrow_int) {
        const uint32_t s32 = is_half ? t_f32 : t_u32;
        op_t = lanes > 1 ? spv.type_vector(s32, lanes) : s32;
        op_val = spv.alloc_id();
        spv.emit_op(is_half ? 115 /* OpFConvert */ : 113 /* OpUConvert */, {op_t, op_val, val});
    } else if (wide64) {
        op_t = spv.type_vector(t_u32, 2);
        op_val = spv.alloc_id();
        if (split_by_bitcast) {
            spv.emit_op(124 /* OpBitcast */, {op_t, op_val, val});
        } else {
            uint32_t lo = 0, hi = 0;
            split_u64(val, lo, hi);
            spv.emit_op(80 /* OpCompositeConstruct */, {op_t, op_val, lo, hi});
        }
    }
    uint32_t res = spv.alloc_id();
    if (op == 338) {
        spv.emit_op(op, {op_t, res, spv.const_u32(3 /* Subgroup */), op_val});
    } else {
        spv.emit_op(op, {op_t, res, spv.const_u32(3 /* Subgroup */), op_val, src});
    }
    if (op_t != rt) {
        uint32_t back = spv.alloc_id();
        spv.emit_op(wide64 ? 124 /* OpBitcast */ : (is_half ? 115 /* OpFConvert */ : 113 /* OpUConvert */),
                    {rt, back, res});
        res = back;
    }
    return res;
}

uint32_t AirLowering::sg_shuffle(uint32_t val, uint32_t rt, uint32_t air_t, uint32_t src) {
    return sg_xfer(345, val, rt, air_t, src);
}

uint32_t AirLowering::sg_ballot_vec(uint32_t pred) {
    spv.add_capability(64 /* GroupNonUniformBallot */);
    uint32_t bal = spv.alloc_id();
    spv.emit_op(339 /* OpGroupNonUniformBallot */, {spv.type_vector(t_u32, 4), bal, spv.const_u32(3), pred});
    return bal;
}

// Read `val` from cluster lane c0 (wave lane c0 & 31) in cluster 0 and from c1 (wave lane 32 | (c1 & 31)) in
// cluster 1, where c0 / c1 are wave-uniform. Turnip's shfl needs a wave-uniform index (ir3_nir_lower_shuffle):
// a per-cluster absolute index such as (lane & ~31) | first differs between the two clusters of a 64-wide wave,
// so the driver wraps it in a read-invocation loop. With that loop simd_broadcast_first cost cs:9e8b
// (waterfall loops over its light lists) 31-40 ms per frame in 0.1.76 instead of ~3 ms. Two broadcasts with
// uniform ids and a select stay loop-free.
uint32_t AirLowering::sg_cluster_read(uint32_t val, uint32_t rt, uint32_t air_t, uint32_t c0, uint32_t c1) {
    uint32_t id1 = spv.alloc_id();
    spv.emit_op(197 /* OpBitwiseOr */, {t_u32, id1, sg_and(c1, 31u), spv.const_u32(32)});
    const uint32_t v0 = sg_xfer(337 /* OpGroupNonUniformBroadcast */, val, rt, air_t, sg_and(c0, 31u));
    const uint32_t v1 = sg_xfer(337 /* OpGroupNonUniformBroadcast */, val, rt, air_t, id1);
    uint32_t in0 = spv.alloc_id();
    spv.emit_op(176 /* OpULessThan */, {t_bool, in0, sg_wave_lane(), spv.const_u32(32)});
    uint32_t r = spv.alloc_id();
    spv.emit_op(169 /* OpSelect */, {rt, r, in0, v0, v1});
    return r;
}

// Value of `val` in the first lane of each cluster whose bit is set in the wave ballot `bal` (uvec4).
uint32_t AirLowering::sg_read_first_of(uint32_t val, uint32_t rt, uint32_t air_t, uint32_t bal) {
    uint32_t w0 = spv.alloc_id(), w1 = spv.alloc_id(), f0 = spv.alloc_id(), f1 = spv.alloc_id();
    spv.emit_op(81 /* OpCompositeExtract */, {t_u32, w0, bal, 0});
    spv.emit_op(81 /* OpCompositeExtract */, {t_u32, w1, bal, 1});
    spv.emit_op(12 /* OpExtInst */, {t_u32, f0, glsl_ext, 73 /* FindILsb */, w0});
    spv.emit_op(12 /* OpExtInst */, {t_u32, f1, glsl_ext, 73 /* FindILsb */, w1});
    if (!subgroup_inactive_source_unsafe()) return sg_cluster_read(val, rt, air_t, f0, f1);
    // A cluster with no bit set gives FindILsb = -1, i.e. lane 31 / 63: a lane that is not running (it left the
    // loop). The value read from it is never used (no lane of that cluster is left to use it), and Turnip is
    // fine with that; Qualcomm's driver never finishes the dispatch (tools/qgl_probe wftest2: no thread reaches
    // the end; cs:cb1171c82ba1 lost the device on its first dispatch). There an empty cluster reads the other
    // cluster's first lane instead, which is running.
    const uint32_t a0 = sg_and(f0, 31u);
    uint32_t a1 = spv.alloc_id();
    spv.emit_op(197 /* OpBitwiseOr */, {t_u32, a1, sg_and(f1, 31u), spv.const_u32(32)});
    uint32_t e0 = spv.alloc_id(), e1 = spv.alloc_id(), id0 = spv.alloc_id(), id1 = spv.alloc_id();
    spv.emit_op(170 /* OpIEqual */, {t_bool, e0, w0, spv.const_u32(0)});
    spv.emit_op(170 /* OpIEqual */, {t_bool, e1, w1, spv.const_u32(0)});
    spv.emit_op(169 /* OpSelect */, {t_u32, id0, e0, a1, a0});
    spv.emit_op(169 /* OpSelect */, {t_u32, id1, e1, a0, a1});
    const uint32_t v0 = sg_xfer(337 /* OpGroupNonUniformBroadcast */, val, rt, air_t, id0);
    const uint32_t v1 = sg_xfer(337 /* OpGroupNonUniformBroadcast */, val, rt, air_t, id1);
    uint32_t in0 = spv.alloc_id(), r = spv.alloc_id();
    spv.emit_op(176 /* OpULessThan */, {t_bool, in0, sg_wave_lane(), spv.const_u32(32)});
    spv.emit_op(169 /* OpSelect */, {rt, r, in0, v0, v1});
    return r;
}

// simd_broadcast_first `bf` heads a waterfall (scalarization) loop:
//   H: r = simd_broadcast_first(v); c = icmp eq r, v; br c, T, L
//   L: phis + one integer icmp + br {H, exit}   (latch)
// where every other use of r is dominated by T, the H -> L edge carries each lane's loop state back to H
// unchanged, and the latch never exits on that edge (its continue condition is the loop's entry guard).
// A lane that does not match then retries with identical state, so for every lane the result is the same
// whichever lane's value is broadcast, as long as the first active lane matches itself. Such a broadcast may
// use the whole 64-wide wave (OpGroupNonUniformBroadcastFirst, wave-uniform result) instead of the 32-lane
// SIMD-group (two broadcasts + select, divergent result): with the divergent r, cs:9e8b's light-list loops
// lost their uniform loads (Turnip: 32 -> 48 registers, 6 -> 4 waves, ~240 spill instructions, 15.8 ms per
// frame in 0.1.78).
bool AirLowering::waterfall_bf(const AirInst& bf) {
    const uint32_t nb = mod.num_bbs;
    if (nb < 3 || bf.args.empty() || bf.val_idx == ~0u || bf.bb_idx >= nb) return false;
    const uint32_t r = bf.val_idx, v = bf.args[0], H = bf.bb_idx;
    std::vector<std::vector<uint32_t>> succ(nb), pred(nb);
    std::vector<int32_t> term(nb, -1);
    for (size_t ii = 0; ii < mod.insts.size(); ++ii) {
        const auto& ins = mod.insts[ii];
        if (ins.bb_idx >= nb) continue;
        auto add = [&](uint64_t t) {
            if (t < nb) {
                succ[ins.bb_idx].push_back(static_cast<uint32_t>(t));
                pred[t].push_back(ins.bb_idx);
            }
        };
        if (ins.rec_code == 11 /* BR */) {
            term[ins.bb_idx] = static_cast<int32_t>(ii);
            if (ins.args.size() == 1) add(ins.args[0]);
            else if (ins.args.size() >= 3) { add(ins.args[0]); add(ins.args[1]); }
        } else if (ins.rec_code == 12 /* SWITCH */) {
            term[ins.bb_idx] = static_cast<int32_t>(ii);
            if (ins.args.size() >= 2) add(ins.args[1]);
            for (const auto& c : ins.switch_cases) add(c.second);
        }
    }
    // Uses of r and of the compare.
    const AirInst* cmp = nullptr;
    std::vector<uint32_t> r_use_bbs;
    auto for_each_use = [&](const AirInst& ins, auto&& fn_use) {
        switch (ins.rec_code) {
            case 11: /* BR */ if (ins.args.size() >= 3) fn_use(static_cast<int64_t>(ins.args[2]), ins.bb_idx); break;
            case 12: /* SWITCH */ if (!ins.args.empty()) fn_use(static_cast<int64_t>(ins.args[0]), ins.bb_idx); break;
            case 16: /* PHI */ for (const auto& inc : ins.phi_incoming) fn_use(inc.first, inc.second); break;
            default: for (uint32_t a : ins.args) fn_use(static_cast<int64_t>(a), ins.bb_idx); break;
        }
    };
    for (const auto& ins : mod.insts) {
        if (&ins == &bf) continue;
        if (!cmp && ins.rec_code == 28 && ins.op_kind == 32 /* ICMP_EQ */ && ins.bb_idx == H &&
            ins.val_idx != ~0u && ins.args.size() >= 2 &&
            ((ins.args[0] == r && ins.args[1] == v) || (ins.args[0] == v && ins.args[1] == r))) {
            cmp = &ins;
            continue;
        }
        for_each_use(ins, [&](int64_t a, uint32_t ub) {
            if (a == static_cast<int64_t>(r)) r_use_bbs.push_back(ub);
        });
    }
    if (!cmp || v == r) return false;
    const uint32_t c = cmp->val_idx;
    const AirInst* hbr = nullptr;
    uint32_t c_uses = 0;
    for (const auto& ins : mod.insts) {
        for_each_use(ins, [&](int64_t a, uint32_t) {
            if (a == static_cast<int64_t>(c)) {
                ++c_uses;
                if (ins.rec_code == 11 && ins.bb_idx == H && ins.args.size() >= 3 && ins.args[2] == c) hbr = &ins;
            }
        });
    }
    if (c_uses != 1 || !hbr || term[H] < 0 || &mod.insts[static_cast<size_t>(term[H])] != hbr) return false;
    const uint32_t T = hbr->args[0], L = hbr->args[1];
    if (T >= nb || L >= nb || T == L || T == H || L == H) return false;
    auto reach = [&](uint32_t start, uint32_t avoid) {
        std::vector<uint8_t> vis(nb, 0);
        std::vector<uint32_t> q;
        if (start != avoid) { vis[start] = 1; q.push_back(start); }
        for (size_t qi = 0; qi < q.size(); ++qi) {
            for (uint32_t s : succ[q[qi]]) {
                if (s != avoid && !vis[s]) { vis[s] = 1; q.push_back(s); }
            }
        }
        return vis;
    };
    // Other uses of r: dominated by T (not reachable from the entry once T is removed).
    const std::vector<uint8_t> no_t = reach(0, T);
    for (uint32_t ub : r_use_bbs) {
        if (ub >= nb || no_t[ub]) return false;
    }
    // No other lane-set dependent operation in T's region (its active lanes differ from the SIMD-group model).
    for (const auto& ins : mod.insts) {
        if (ins.rec_code != 34 /* CALL */ || ins.bb_idx >= nb || no_t[ins.bb_idx]) continue;
        if (ins.callee_val_idx >= mod.values.size()) return false;
        const std::string& nm = mod.values[ins.callee_val_idx].name;
        if (nm.rfind("air.simd_", 0) == 0 || nm.rfind("air.quad_", 0) == 0 || nm.find("barrier") != std::string::npos) {
            return false;
        }
    }
    // Latch: only phis, one compare and the branch.
    for (const auto& ins : mod.insts) {
        if (ins.bb_idx != L) continue;
        if (ins.rec_code != 16 && ins.rec_code != 28 && ins.rec_code != 11) return false;
    }
    if (term[L] < 0) return false;
    const AirInst& lbr = mod.insts[static_cast<size_t>(term[L])];
    if (lbr.rec_code != 11) return false;
    const bool latch_cond = lbr.args.size() >= 3;
    if (latch_cond ? (lbr.args[0] != H && lbr.args[1] != H) || lbr.args[0] == lbr.args[1]
                   : (lbr.args.empty() || lbr.args[0] != H)) {
        return false;
    }
    // Natural loop of the back edge L -> H: H plus the blocks reaching L without passing H. Loop entries are
    // H's predecessors outside it (any other predecessor inside would be a second back edge).
    std::vector<uint8_t> from_h(nb, 0);
    {
        from_h[H] = 1;
        std::vector<uint32_t> q;
        if (!from_h[L]) { from_h[L] = 1; q.push_back(L); }
        for (size_t qi = 0; qi < q.size(); ++qi) {
            for (uint32_t p : pred[q[qi]]) {
                if (!from_h[p]) { from_h[p] = 1; q.push_back(p); }
            }
        }
    }
    std::vector<uint32_t> entries;
    bool has_latch_pred = false;
    for (uint32_t p : pred[H]) {
        if (p == L) { has_latch_pred = true; continue; }
        if (from_h[p]) return false;
        entries.push_back(p);
    }
    if (!has_latch_pred || entries.empty()) return false;
    auto incoming = [&](const AirInst& phi, uint32_t from_bb) -> int64_t {
        int64_t val = -1;
        for (const auto& inc : phi.phi_incoming) {
            if (inc.second != from_bb) continue;
            if (val >= 0 && val != inc.first) return -1;
            val = inc.first;
        }
        return val;
    };
    auto phi_in = [&](int64_t val, uint32_t bb) -> const AirInst* {
        const AirInst* d = val >= 0 ? def_of(static_cast<uint32_t>(val)) : nullptr;
        return d && d->rec_code == 16 && d->bb_idx == bb ? d : nullptr;
    };
    // Loop state is unchanged on H -> L: each H phi's latch value is itself or an L phi taking it back from H.
    for (const auto& ins : mod.insts) {
        if (ins.bb_idx != H || ins.rec_code != 16 || ins.val_idx == ~0u) continue;
        const int64_t q = incoming(ins, L);
        if (q < 0) return false;
        if (q == static_cast<int64_t>(ins.val_idx)) continue;
        const AirInst* lq = phi_in(q, L);
        if (!lq || incoming(*lq, H) != static_cast<int64_t>(ins.val_idx)) return false;
    }
    if (!latch_cond) return true;
    // The latch does not exit on H -> L: its continue condition, evaluated on the state H was entered with,
    // is the condition every entry edge took to reach H.
    const AirInst* lc = lbr.args[2] < mod.values.size() ? def_of(lbr.args[2]) : nullptr;
    if (!lc || lc->rec_code != 28 || lc->bb_idx != L || lc->args.size() < 2 || lc->op_kind < 32 || lc->op_kind > 41) {
        return false;
    }
    auto const_int = [&](uint32_t x, int64_t* out) {
        if (x >= mod.values.size()) return false;
        const AirValue& cv = mod.values[x];
        if (cv.kind != AirValue::Const || cv.is_undef || !cv.elems.empty() || !cv.data_words.empty()) return false;
        *out = cv.is_null ? 0 : cv.i_val;
        return true;
    };
    auto same_val = [&](uint32_t x, uint32_t y) {
        int64_t a = 0, b = 0;
        return x == y || (const_int(x, &a) && const_int(y, &b) && a == b);
    };
    struct Fact { uint32_t pred, a, b; };
    // Canonical form of "icmp pred a, b == taken".
    auto norm = [&](uint32_t p, uint32_t a, uint32_t b, bool taken) {
        static constexpr uint32_t kInv[10] = {33, 32, 37, 36, 35, 34, 41, 40, 39, 38};
        if (!taken) p = kInv[p - 32];
        if (p == 34 || p == 35 || p == 38 || p == 39) {  // UGT/UGE/SGT/SGE -> ULT/ULE/SLT/SLE swapped
            std::swap(a, b);
            p = p + 2;
        }
        int64_t k = 0;
        if (p == 36 /* ULT */ && const_int(a, &k) && k == 0) { p = 33; a = b; b = 0xFFFFFFFFu; }  // 0 < x: x != 0
        else if (p == 37 /* ULE */ && const_int(b, &k) && k == 0) { p = 32; b = 0xFFFFFFFFu; }   // x <= 0: x == 0
        else if (p == 32 || p == 33) {
            if (const_int(a, &k) && k == 0) std::swap(a, b);
            if (const_int(b, &k) && k == 0) b = 0xFFFFFFFFu;  // zero marker
        }
        return Fact{p, a, b};
    };
    auto same_fact = [&](const Fact& x, const Fact& y) {
        auto eq = [&](uint32_t s, uint32_t t) { return s == t || (s != 0xFFFFFFFFu && t != 0xFFFFFFFFu && same_val(s, t)); };
        return x.pred == y.pred && eq(x.a, y.a) && eq(x.b, y.b);
    };
    // Operand of the latch compare on the H -> L edge, then on an entry edge.
    auto on_h_edge = [&](uint32_t x, uint32_t* out) {
        if (const AirInst* lq = phi_in(x, L)) {
            const int64_t hv = incoming(*lq, H);
            if (hv < 0) return false;
            *out = static_cast<uint32_t>(hv);
            return true;
        }
        const AirInst* d = def_of(x);
        if (d && from_h[d->bb_idx] && !(d->rec_code == 16 && d->bb_idx == H)) return false;  // computed in the loop
        *out = x;
        return true;
    };
    uint32_t ha = 0, hb = 0;
    if (!on_h_edge(lc->args[0], &ha) || !on_h_edge(lc->args[1], &hb)) return false;
    const bool cont_true = lbr.args[0] == H;
    for (uint32_t p : entries) {
        auto on_entry = [&](uint32_t x) -> int64_t {
            if (const AirInst* hp = phi_in(x, H)) return incoming(*hp, p);
            return x;
        };
        const int64_t ea = on_entry(ha), eb = on_entry(hb);
        if (ea < 0 || eb < 0 || term[p] < 0) return false;
        const AirInst& pbr = mod.insts[static_cast<size_t>(term[p])];
        if (pbr.rec_code != 11 || pbr.args.size() < 3 || pbr.args[0] == pbr.args[1]) return false;
        const AirInst* g = pbr.args[2] < mod.values.size() ? def_of(pbr.args[2]) : nullptr;
        if (!g || g->rec_code != 28 || g->args.size() < 2 || g->op_kind < 32 || g->op_kind > 41) return false;
        const Fact need = norm(lc->op_kind, static_cast<uint32_t>(ea), static_cast<uint32_t>(eb), cont_true);
        const Fact have = norm(g->op_kind, g->args[0], g->args[1], pbr.args[0] == H);
        if (!same_fact(need, have)) return false;
    }
    return true;
}

// GLSL.std.450 instruction with one operand, typed like the call's result.
uint32_t AirLowering::glsl1(const AirInst& inst, uint32_t ext_op, uint32_t a) {
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t res = spv.alloc_id();
    spv.emit_op(12 /* OpExtInst */, {rt, res, glsl_ext, ext_op, a});
    return res;
}

// mlr.rq., mlr.rt.fn_id, air.get_function_pointer_visible_function_table, air.get_size_visible_function_table
bool AirLowering::call_ray_query(const AirInst& inst, const std::string& cname) {
    if (!(cname.rfind("mlr.rq.", 0) == 0 || cname == "mlr.rt.fn_id" ||
        cname == "air.get_function_pointer_visible_function_table" ||
        cname == "air.get_size_visible_function_table")) {
        return false;
    }
    // Ray tracing (air_rt_link.cpp). A function "pointer" is the function's id as a u64, 0 = none.
    auto set = [&](uint32_t id, uint32_t type) {
        mod.values[inst.val_idx].spv_id = id;
        mod.values[inst.val_idx].spv_type = type;
    };
    auto op = [&](uint16_t opcode, uint32_t type, std::vector<uint32_t> operands) -> uint32_t {
        const uint32_t id = spv.alloc_id();
        operands.insert(operands.begin(), {type, id});
        spv.emit_op(opcode, operands);
        return id;
    };
    auto arg = [&](size_t i) { return get_val(inst.args[i]); };
    // Entry min(index, count) of a function table { u32 count; u32 id[count]; u32 zero; }.
    auto table_entry = [&](uint32_t table_u64, uint32_t index_u32) -> uint32_t {
        const uint32_t count = emit_phys_load(t_u32, 4, table_u64);
        const uint32_t clamped = op(12 /* OpExtInst */, t_u32, {glsl_ext, 38 /* UMin */, index_u32, count});
        const uint32_t word = op(128 /* OpIAdd */, t_u32, {clamped, spv.const_u32(1)});
        const uint32_t off = op(196 /* OpShiftLeftLogical */, t_u32, {word, spv.const_u32(2)});
        const uint32_t off64 = op(113 /* OpUConvert */, t_u64, {off});
        return emit_phys_load(t_u32, 4, op(128 /* OpIAdd */, t_u64, {table_u64, off64}));
    };
    const uint32_t rq = var_rt_query;
    const uint32_t k_candidate = spv.const_u32(0), k_committed = spv.const_u32(1);
    static const std::pair<const char*, uint16_t> kCandidate[] = {
        {"mlr.rq.cand.obj_origin", 6028},   {"mlr.rq.cand.obj_direction", 6027},
        {"mlr.rq.cand.geometry", 6022},     {"mlr.rq.cand.primitive", 6023},
        {"mlr.rq.cand.instance", 6020},     {"mlr.rq.cand.user_instance", 6019},
        {"mlr.rq.cand.table_offset", 6021}, {"mlr.rq.cand.barycentrics", 6024},
        {"mlr.rq.cand.front_facing", 6025}, {"mlr.rq.cand.distance", 6018}};
    uint16_t getter = 0;
    for (const auto& g : kCandidate) {
        if (cname == g.first) getter = g.second;
    }
    if (cname.rfind("mlr.rq.", 0) == 0 && rq == 0) {
        fail_reason = "Ray query call without a query object: " + cname;
    } else if (getter != 0) {  // OpRayQueryGetIntersection*KHR of the candidate
        const uint32_t rt = map_type(inst.explicit_type);
        set(op(getter, rt, {rq, k_candidate}), rt);
    } else if (cname == "air.get_size_visible_function_table") {
        set(emit_phys_load(t_u32, 4, arg(0)), t_u32);
    } else if (cname == "air.get_function_pointer_visible_function_table") {
        set(op(113 /* OpUConvert */, t_u64, {table_entry(arg(0), arg(1))}), t_u64);
    } else if (cname == "mlr.rt.fn_id") {
        set(op(113 /* OpUConvert */, t_u32, {arg(0)}), t_u32);
    } else if (cname == "mlr.rq.init" && inst.args.size() == 9) {
        // (accel, mask, origin, min, direction, max, triangle cull mode, forced opacity, accept any)
        const uint32_t slot = op(199 /* OpBitwiseAnd */, t_u32,
                                 {op(113 /* OpUConvert */, t_u32, {arg(0)}), spv.const_u32(kRtAccelSlots - 1)});
        const uint32_t as_ptr = op(65 /* OpAccessChain */,
                                   spv.type_pointer(kSpvStorageUniformConstant, t_rt_accel), {var_rt_accel, slot});
        const uint32_t as = op(61 /* OpLoad */, t_rt_accel, {as_ptr});
        const uint64_t cull = mod.values[inst.args[6]].u_val, forced = mod.values[inst.args[7]].u_val;
        const uint32_t base = (cull == 2 ? 0x10u /* CullBackFacingTriangles */ : cull == 1 ? 0x20u : 0u) |
                              (forced == 2 ? 0x2u /* NoOpaque */ : forced == 1 ? 0x1u : 0u);
        const AirValue& any = mod.values[inst.args[8]];
        uint32_t flags = 0;
        if (any.kind == AirValue::Const) {
            const bool on = !any.is_null && !any.is_undef && any.u_val != 0;
            flags = spv.const_u32(base | (on ? 0x4u /* TerminateOnFirstHit */ : 0u));
        } else {
            flags = op(169 /* OpSelect */, t_u32, {arg(8), spv.const_u32(base | 0x4u), spv.const_u32(base)});
        }
        const uint32_t mask = op(199 /* OpBitwiseAnd */, t_u32, {arg(1), spv.const_u32(0xFF)});
        spv.emit_op(4473 /* OpRayQueryInitializeKHR */, {rq, as, flags, mask, arg(2), arg(3), arg(4), arg(5)});
    } else if (cname == "mlr.rq.proceed") {
        set(op(4477 /* OpRayQueryProceedKHR */, t_bool, {rq}), t_bool);
    } else if (cname == "mlr.rq.confirm") {
        spv.emit_op(4476 /* OpRayQueryConfirmIntersectionKHR */, {rq});
    } else if (cname == "mlr.rq.terminate") {
        spv.emit_op(4474 /* OpRayQueryTerminateKHR */, {rq});
    } else if (cname == "mlr.rq.hit") {
        const uint32_t type = op(4479 /* OpRayQueryGetIntersectionTypeKHR */, t_u32, {rq, k_committed});
        set(op(171 /* OpINotEqual */, t_bool, {type, spv.const_u32(0)}), t_bool);
    } else if (cname == "mlr.rq.cand_fn") {
        // The candidate's instance names its intersection function by a table offset, carried
        // in the instance's shader binding table record offset.
        const uint32_t off = op(6021, t_u32, {rq, k_candidate});
        set(table_entry(arg(0), off), t_u32);
    } else if (cname == "mlr.rq.result" && inst.explicit_type < mod.types.size()) {
        // %struct.IntersectRet = { type, distance, primitive, geometry, primitive data, instance,
        // user instance id, barycentrics, front facing, 8 x float3 (transforms) }. No kernel reads
        // the primitive data pointer or the transforms: they are zero.
        static const uint16_t kField[9] = {4479, 6018, 6023, 6022, 0, 6020, 6019, 6024, 6025};
        const uint32_t rt = map_type(inst.explicit_type);
        const auto& fields = mod.types[inst.explicit_type].elems;
        std::vector<uint32_t> members;
        for (size_t f = 0; f < fields.size(); ++f) {
            const uint32_t mt = map_type(fields[f]);
            members.push_back(f < 9 && kField[f] != 0 ? op(kField[f], mt, {rq, k_committed})
                                                      : spv.const_null(mt));
        }
        set(op(80 /* OpCompositeConstruct */, rt, members), rt);
    } else {
        fail_reason = "Unsupported call " + cname + " (argc=" + std::to_string(inst.args.size()) + ")";
    }
    return true;
}

// air.fast_fabs, air.fabs
bool AirLowering::call_fabs(const AirInst& inst, const std::string& cname) {
    if (!(cname.rfind("@air.fast_fabs", 0) == 0 || cname.rfind("air.fast_fabs", 0) == 0 || cname.rfind("air.fabs", 0) == 0)) return false;
    if (!inst.args.empty()) {
        mod.values[inst.val_idx].spv_id = glsl1(inst, 4 /* FAbs */, get_val(inst.args[0]));
        mod.values[inst.val_idx].spv_type = map_type(inst.explicit_type);
    }
    return true;
}

// air.fast_floor
bool AirLowering::call_fast_floor(const AirInst& inst, const std::string& cname) {
    if (!(cname.find("air.fast_floor") != std::string::npos)) return false;
    if (!inst.args.empty()) {
        mod.values[inst.val_idx].spv_id = glsl1(inst, 8 /* Floor */, get_val(inst.args[0]));
        mod.values[inst.val_idx].spv_type = map_type(inst.explicit_type);
    }
    return true;
}

// air.fast_ceil
bool AirLowering::call_fast_ceil(const AirInst& inst, const std::string& cname) {
    if (!(cname.find("air.fast_ceil") != std::string::npos)) return false;
    if (!inst.args.empty()) {
        mod.values[inst.val_idx].spv_id = glsl1(inst, 9 /* Ceil */, get_val(inst.args[0]));
        mod.values[inst.val_idx].spv_type = map_type(inst.explicit_type);
    }
    return true;
}

// air.fast_rint
bool AirLowering::call_fast_rint(const AirInst& inst, const std::string& cname) {
    if (!(cname.find("air.fast_rint") != std::string::npos)) return false;
    if (!inst.args.empty()) {
        mod.values[inst.val_idx].spv_id = glsl1(inst, 2 /* RoundEven: rint is round-half-to-even, Round leaves the half to the driver */,
                                               get_val(inst.args[0]));
        mod.values[inst.val_idx].spv_type = map_type(inst.explicit_type);
    }
    return true;
}

// air.fast_clamp
bool AirLowering::call_fast_clamp(const AirInst& inst, const std::string& cname) {
    if (!(cname.find("air.fast_clamp") != std::string::npos && inst.args.size() >= 3)) return false;
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t res = spv.alloc_id();
    spv.emit_op(12, {rt, res, glsl_ext, 43 /* FClamp */, get_val(inst.args[0]), get_val(inst.args[1]), get_val(inst.args[2])});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
    return true;
}

// air.min.s., llvm.smin
bool AirLowering::call_min_s(const AirInst& inst, const std::string& cname) {
    if (!((cname.find("air.min.s.") != std::string::npos || cname.find("llvm.smin") != std::string::npos) && inst.args.size() >= 2)) return false;
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t res = spv.alloc_id();
    spv.emit_op(12, {rt, res, glsl_ext, 39 /* SMin */, get_val(inst.args[0]), get_val(inst.args[1])});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
    return true;
}

// air.min.u., llvm.umin
bool AirLowering::call_min_u(const AirInst& inst, const std::string& cname) {
    if (!((cname.find("air.min.u.") != std::string::npos || cname.find("llvm.umin") != std::string::npos) && inst.args.size() >= 2)) return false;
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t res = spv.alloc_id();
    spv.emit_op(12, {rt, res, glsl_ext, 38 /* UMin */, get_val(inst.args[0]), get_val(inst.args[1])});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
    return true;
}

// air.max.s., llvm.smax
bool AirLowering::call_max_s(const AirInst& inst, const std::string& cname) {
    if (!((cname.find("air.max.s.") != std::string::npos || cname.find("llvm.smax") != std::string::npos) && inst.args.size() >= 2)) return false;
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t res = spv.alloc_id();
    spv.emit_op(12, {rt, res, glsl_ext, 42 /* SMax */, get_val(inst.args[0]), get_val(inst.args[1])});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
    return true;
}

// air.max.u., llvm.umax
bool AirLowering::call_max_u(const AirInst& inst, const std::string& cname) {
    if (!((cname.find("air.max.u.") != std::string::npos || cname.find("llvm.umax") != std::string::npos) && inst.args.size() >= 2)) return false;
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t res = spv.alloc_id();
    spv.emit_op(12, {rt, res, glsl_ext, 41 /* UMax */, get_val(inst.args[0]), get_val(inst.args[1])});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
    return true;
}

// air.dfdx
bool AirLowering::call_dfdx(const AirInst& inst, const std::string& cname) {
    if (!(cname.find("air.dfdx") != std::string::npos && !inst.args.empty())) return false;
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t res = spv.alloc_id();
    spv.emit_op(207 /* OpDPdx */, {rt, res, get_val(inst.args[0])});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
    return true;
}

// air.dfdy
bool AirLowering::call_dfdy(const AirInst& inst, const std::string& cname) {
    if (!(cname.find("air.dfdy") != std::string::npos && !inst.args.empty())) return false;
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t res = spv.alloc_id();
    spv.emit_op(208 /* OpDPdy */, {rt, res, get_val(inst.args[0])});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
    return true;
}

// Queries whose answer the runtime fixes (cache v59):
// - air.is_function_constant_defined(ptr @fc): whether the function was specialised with a value for that function
//   constant (newFunctionWithName:constantValues:, AirModule::fc_defined; 0.1.105). Before, never (Global cs
//   Main_000026bf: SPIRV-Cross's spvLinearTextureAlignmentOverride, whose static initialiser then keeps its default 4).
// - air.get_num_samples_texture_2d_ms: multisampled textures are created single-sampled (Global fs Main_0000035a).
bool AirLowering::call_const_query(const AirInst& inst, const std::string& cname) {
    const bool fc = cname.rfind("air.is_function_constant_defined", 0) == 0;
    const bool ns = cname.rfind("air.get_num_samples_texture_2d_ms", 0) == 0;
    if (!fc && !ns) return false;
    if (inst.val_idx == ~0u || inst.val_idx >= mod.values.size()) return true;
    if (fc) {
        uint32_t g = inst.args.empty() ? ~0u : inst.args[0];
        for (int depth = 0; depth < 4 && g < mod.values.size(); ++depth) {  // typed-pointer AIR: bitcast (@fc)
            const AirValue& cv = mod.values[g];
            if (cv.kind != AirValue::Const || cv.ce_rec_code != 11 /* CE_CAST */ || cv.elems.size() != 1) break;
            g = cv.elems[0];
        }
        const bool defined = mod.fc_defined.count(g) != 0;
        mod.values[inst.val_idx].spv_id = spv.const_bool(defined);
        mod.values[inst.val_idx].spv_type = t_bool;
    } else {
        mod.values[inst.val_idx].spv_id = spv.const_u32(1);
        mod.values[inst.val_idx].spv_type = t_u32;
    }
    return true;
}

// air.fwidth (|dFdx| + |dFdy|): 48 Chunk0 SM5.3 fragment shaders (cache v58)
bool AirLowering::call_fwidth(const AirInst& inst, const std::string& cname) {
    if (!(cname.find("air.fwidth") != std::string::npos && !inst.args.empty())) return false;
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t res = spv.alloc_id();
    spv.emit_op(209 /* OpFwidth */, {rt, res, get_val(inst.args[0])});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
    return true;
}

// air.fast_sqrt
bool AirLowering::call_fast_sqrt(const AirInst& inst, const std::string& cname) {
    if (!(cname.find("air.fast_sqrt") != std::string::npos)) return false;
    if (!inst.args.empty()) {
        mod.values[inst.val_idx].spv_id = glsl1(inst, 31 /* Sqrt */, get_val(inst.args[0]));
        mod.values[inst.val_idx].spv_type = map_type(inst.explicit_type);
    }
    return true;
}

// air.fast_rsqrt
bool AirLowering::call_fast_rsqrt(const AirInst& inst, const std::string& cname) {
    if (!(cname.find("air.fast_rsqrt") != std::string::npos)) return false;
    if (!inst.args.empty()) {
        mod.values[inst.val_idx].spv_id = glsl1(inst, 32 /* InverseSqrt */, get_val(inst.args[0]));
        mod.values[inst.val_idx].spv_type = map_type(inst.explicit_type);
    }
    return true;
}

// air.fast_sin
bool AirLowering::call_fast_sin(const AirInst& inst, const std::string& cname) {
    if (!(cname.find("air.fast_sin") != std::string::npos)) return false;
    if (!inst.args.empty()) {
        mod.values[inst.val_idx].spv_id = glsl1(inst, 13 /* Sin */, get_val(inst.args[0]));
        mod.values[inst.val_idx].spv_type = map_type(inst.explicit_type);
    }
    return true;
}

// air.fast_cos
bool AirLowering::call_fast_cos(const AirInst& inst, const std::string& cname) {
    if (!(cname.find("air.fast_cos") != std::string::npos)) return false;
    if (!inst.args.empty()) {
        mod.values[inst.val_idx].spv_id = glsl1(inst, 14 /* Cos */, get_val(inst.args[0]));
        mod.values[inst.val_idx].spv_type = map_type(inst.explicit_type);
    }
    return true;
}

// air.fast_exp2
bool AirLowering::call_fast_exp2(const AirInst& inst, const std::string& cname) {
    if (!(cname.find("air.fast_exp2") != std::string::npos)) return false;
    if (!inst.args.empty()) {
        mod.values[inst.val_idx].spv_id = glsl1(inst, 29 /* Exp2 */, get_val(inst.args[0]));
        mod.values[inst.val_idx].spv_type = map_type(inst.explicit_type);
    }
    return true;
}

// air.fast_log2
bool AirLowering::call_fast_log2(const AirInst& inst, const std::string& cname) {
    if (!(cname.find("air.fast_log2") != std::string::npos)) return false;
    if (!inst.args.empty()) {
        mod.values[inst.val_idx].spv_id = glsl1(inst, 30 /* Log2 */, get_val(inst.args[0]));
        mod.values[inst.val_idx].spv_type = map_type(inst.explicit_type);
    }
    return true;
}

// air.fast_fract
bool AirLowering::call_fast_fract(const AirInst& inst, const std::string& cname) {
    if (!(cname.find("air.fast_fract") != std::string::npos)) return false;
    if (!inst.args.empty()) {
        mod.values[inst.val_idx].spv_id = glsl1(inst, 10 /* Fract */, get_val(inst.args[0]));
        mod.values[inst.val_idx].spv_type = map_type(inst.explicit_type);
    }
    return true;
}

// air.fast_fmin
bool AirLowering::call_fast_fmin(const AirInst& inst, const std::string& cname) {
    if (!(cname.find("air.fast_fmin") != std::string::npos && inst.args.size() >= 2)) return false;
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t res = spv.alloc_id();
    spv.emit_op(12, {rt, res, glsl_ext, 37 /* FMin */, get_val(inst.args[0]), get_val(inst.args[1])});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
    return true;
}

// air.fast_fmax
bool AirLowering::call_fast_fmax(const AirInst& inst, const std::string& cname) {
    if (!(cname.find("air.fast_fmax") != std::string::npos && inst.args.size() >= 2)) return false;
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t res = spv.alloc_id();
    spv.emit_op(12, {rt, res, glsl_ext, 40 /* FMax */, get_val(inst.args[0]), get_val(inst.args[1])});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
    return true;
}

// air.fma
bool AirLowering::call_fma(const AirInst& inst, const std::string& cname) {
    if (!(cname.find("air.fma") != std::string::npos && inst.args.size() >= 3)) return false;
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t res = spv.alloc_id();
    spv.emit_op(12, {rt, res, glsl_ext, 50 /* Fma */, get_val(inst.args[0]), get_val(inst.args[1]), get_val(inst.args[2])});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
    return true;
}

// air.fast_saturate
bool AirLowering::call_fast_saturate(const AirInst& inst, const std::string& cname) {
    if (!(cname.find("air.fast_saturate") != std::string::npos && !inst.args.empty())) return false;
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t res = spv.alloc_id();
    // Scalar or vector (half/float) 0 and 1 matching the result type.
    uint32_t lo = 0, hi = 0;
    const AirType* st = inst.explicit_type < mod.types.size() ? &mod.types[inst.explicit_type] : nullptr;
    uint32_t scalar_air = (st && st->kind == AirType::Vector && !st->elems.empty()) ? st->elems[0] : inst.explicit_type;
    bool is_half = scalar_air < mod.types.size() && mod.types[scalar_air].kind == AirType::Half;
    uint32_t s0 = is_half ? spv.const_f16_bits(0x0000) : spv.const_f32(0.0f);
    uint32_t s1 = is_half ? spv.const_f16_bits(0x3C00) : spv.const_f32(1.0f);
    if (st && st->kind == AirType::Vector) {
        std::vector<uint32_t> z(std::max(2u, st->count), s0), o(std::max(2u, st->count), s1);
        lo = spv.const_composite(rt, z);
        hi = spv.const_composite(rt, o);
    } else {
        lo = s0;
        hi = s1;
    }
    spv.emit_op(12, {rt, res, glsl_ext, 43 /* FClamp */, get_val(inst.args[0]), lo, hi});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
    return true;
}

// air.dot.
bool AirLowering::call_dot(const AirInst& inst, const std::string& cname) {
    if (!(cname.find("air.dot.") != std::string::npos && inst.args.size() >= 2)) return false;
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t res = spv.alloc_id();
    spv.emit_op(148 /* OpDot */, {rt, res, get_val(inst.args[0]), get_val(inst.args[1])});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
    return true;
}

// air.convert.f.
bool AirLowering::call_convert_f(const AirInst& inst, const std::string& cname) {
    if (!(cname.find("air.convert.f.") != std::string::npos && !inst.args.empty())) return false;
    // air.convert.f.<dst type>.<s|u|f>.<src type>: integer sources need ConvertSToF / ConvertUToF (OpFConvert
    // on an integer operand is invalid SPIR-V).
    const size_t p = cname.find("air.convert.f.") + 14;
    const size_t q = cname.find('.', p);
    const char src = (q != std::string::npos && q + 1 < cname.size()) ? cname[q + 1] : 'f';
    const uint16_t opc = src == 's' ? 111 /* OpConvertSToF */ : src == 'u' ? 112 /* OpConvertUToF */ : 115 /* OpFConvert */;
    uint32_t rt = map_type(inst.explicit_type);
    const uint32_t a = get_val(inst.args[0]);
    const uint32_t at = mod.values[inst.args[0]].spv_type ? mod.values[inst.args[0]].spv_type
                                                          : map_type(mod.values[inst.args[0]].type_id);
    uint32_t res = a;
    if (air_is_bool(mod.values[inst.args[0]].type_id)) {
        // bool (i1) -> float: select 1.0 / 0.0 (a conversion op on an i1 operand fails NIR validation in Turnip
        // and crashed the driver's compiler: "u2f32 ... invalid src bit size: 1", 0.1.27).
        const uint32_t one = float_splat(inst.explicit_type, 1.0f), zero = float_splat(inst.explicit_type, 0.0f);
        if (one == 0 || zero == 0) {
            fail_reason = "Unsupported call " + cname + " (bool to a non-float type)";
            return true;
        }
        res = spv.alloc_id();
        spv.emit_op(169 /* OpSelect */, {rt, res, a, one, zero});
    } else if (!(opc == 115 && at == rt)) {  // f32 -> f32 is the value itself (OpFConvert to the same type is invalid)
        res = spv.alloc_id();
        spv.emit_op(opc, {rt, res, a});
    }
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
    return true;
}

// air.convert.<s|u>.<dst type>.<s|u|f>.<src type>: to an integer type.
bool AirLowering::call_convert_int(const AirInst& inst, const std::string& cname) {
    if (!((cname.rfind("air.convert.s.", 0) == 0 || cname.rfind("air.convert.u.", 0) == 0) && !inst.args.empty() &&
          inst.val_idx != ~0u)) {
        return false;
    }
    const size_t q = cname.find('.', 14);
    const char src = (q != std::string::npos && q + 1 < cname.size()) ? cname[q + 1] : '?';
    const bool dst_signed = cname[12] == 's';
    const uint32_t rt = map_type(inst.explicit_type);
    const uint32_t a = get_val(inst.args[0]);
    const uint32_t at = mod.values[inst.args[0]].spv_type ? mod.values[inst.args[0]].spv_type
                                                          : map_type(mod.values[inst.args[0]].type_id);
    // Element widths of the result and the operand (scalar or vector).
    auto elem_bits = [&](uint32_t air_t) -> uint32_t {
        if (air_t >= mod.types.size()) return 0;
        const AirType* t = &mod.types[air_t];
        if (t->kind == AirType::Vector && !t->elems.empty() && t->elems[0] < mod.types.size()) t = &mod.types[t->elems[0]];
        return t->bits;
    };
    uint32_t res = 0;
    if (air_is_bool(mod.values[inst.args[0]].type_id)) {
        // bool (i1) -> integer: select 1 / 0 (no conversion op takes an i1 operand).
        const uint32_t rt_air = inst.explicit_type;
        const AirType* t = rt_air < mod.types.size() ? &mod.types[rt_air] : nullptr;
        const bool vec = t && t->kind == AirType::Vector;
        const uint32_t s_air = (vec && !t->elems.empty()) ? t->elems[0] : rt_air;
        const uint32_t st = map_type(s_air);
        const uint32_t bits = s_air < mod.types.size() ? mod.types[s_air].bits : 0;
        if (bits != 32) {
            fail_reason = "Unsupported call " + cname + " (bool to a non-32-bit integer)";
            return true;
        }
        uint32_t one = spv.const_u32(1), zero = spv.const_u32(0);
        if (st != t_u32) {  // the integer type map_type gives may be another 32-bit type: bitcast the constants
            const uint32_t o = spv.alloc_id(), z = spv.alloc_id();
            spv.emit_op(124 /* OpBitcast */, {st, o, one});
            spv.emit_op(124 /* OpBitcast */, {st, z, zero});
            one = o;
            zero = z;
        }
        if (vec) {
            const uint32_t ov = spv.alloc_id(), zv = spv.alloc_id();
            std::vector<uint32_t> oo{rt, ov}, zz{rt, zv};
            for (uint32_t i = 0; i < std::max(2u, t->count); ++i) {
                oo.push_back(one);
                zz.push_back(zero);
            }
            spv.emit_op(80 /* OpCompositeConstruct */, oo);
            spv.emit_op(80 /* OpCompositeConstruct */, zz);
            one = ov;
            zero = zv;
        }
        res = spv.alloc_id();
        spv.emit_op(169 /* OpSelect */, {rt, res, a, one, zero});
    } else if (src == 'f') {
        res = spv.alloc_id();
        spv.emit_op(dst_signed ? 110 /* OpConvertFToS */ : 109 /* OpConvertFToU */, {rt, res, a});
    } else if (src == 's' || src == 'u') {
        if (elem_bits(inst.explicit_type) == elem_bits(mod.values[inst.args[0]].type_id)) {
            res = a;
            if (at != rt) {
                res = spv.alloc_id();
                spv.emit_op(124 /* OpBitcast */, {rt, res, a});
            }
        } else {
            res = spv.alloc_id();
            spv.emit_op(src == 's' ? 114 /* OpSConvert */ : 113 /* OpUConvert */, {rt, res, a});
        }
    } else {
        fail_reason = "Unsupported call " + cname + " (argc=" + std::to_string(inst.args.size()) + ")";
        return true;
    }
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
    return true;
}

// air.discard_fragment(): Metal 2.3+ discard keeps the thread as a helper for derivatives = demote.
bool AirLowering::call_discard_fragment(const AirInst& /*inst*/, const std::string& cname) {
    if (cname != "air.discard_fragment") return false;
    if (fn.stage == ShaderStage::Fragment && demote_fn != 0) {
        spv.emit_op(57 /* OpFunctionCall */, {t_void, spv.alloc_id(), demote_fn, spv.const_bool(true)});
    }
    return true;
}

// air.any.<vNi1>, air.all.<vNi1>
bool AirLowering::call_any_all(const AirInst& inst, const std::string& cname) {
    const bool any = cname.rfind("air.any.", 0) == 0;
    if (!((any || cname.rfind("air.all.", 0) == 0) && !inst.args.empty() && inst.val_idx != ~0u)) return false;
    const uint32_t a = get_val(inst.args[0]);
    const uint32_t at_air = mod.values[inst.args[0]].type_id;
    const bool is_vec = at_air < mod.types.size() && mod.types[at_air].kind == AirType::Vector;
    uint32_t res = a;
    if (is_vec) {
        res = spv.alloc_id();
        spv.emit_op(any ? 154 /* OpAny */ : 155 /* OpAll */, {t_bool, res, a});
    }
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = t_bool;
    return true;
}

// llvm.memset.p0i8.i64(ptr, i8 value, i64 length, i1 volatile): zero-initialisation of a whole local (alloca /
// threadgroup) variable, the form UE4's vertex factories emit for local arrays. Other forms (non-zero byte, part
// of a variable, device memory) still fail the translation.
bool AirLowering::call_llvm_memset(const AirInst& inst, const std::string& cname) {
    if (cname.rfind("llvm.memset.", 0) != 0) return false;
    auto fail = [&](const char* why) {
        fail_reason = "Unsupported call " + cname + " (" + why + ")";
        return true;
    };
    if (inst.args.size() < 3) return fail("argc");
    const uint32_t pvi = inst.args[0];
    const AirValue& val = mod.values[inst.args[1]];
    const AirValue& len = mod.values[inst.args[2]];
    if (val.kind != AirValue::Const) return fail("non-constant value");
    if (len.kind != AirValue::Const) return fail("dynamic length");
    // The fill byte (0.2.61, Resident Evil Village's CS_BuildGroundNodeList: memset(local, 0xFF, 32) of a local
    // uint2[4]): every leaf is stored as the constant whose bytes are all `fill`; zero stays OpConstantNull.
    const uint8_t fill = val.is_null ? 0 : static_cast<uint8_t>(val.u_val & 0xFF);
    bool fill_ok = true;
    std::function<uint32_t(uint32_t, int)> fill_const = [&](uint32_t t, int depth) -> uint32_t {
        if (fill == 0) return spv.const_null(map_type(t));
        if (t >= mod.types.size() || depth > 8) { fill_ok = false; return 0; }
        const AirType& at = mod.types[t];
        const uint64_t rep = 0x0101010101010101ull * fill;
        if (at.kind == AirType::Int) {
            if (at.bits == 1) return spv.const_bool(true);
            if (at.bits == 8) return spv.const_u8(fill);
            if (at.bits == 16) return spv.const_u16(static_cast<uint16_t>(rep));
            if (at.bits == 32) return spv.const_u32(static_cast<uint32_t>(rep));
            if (at.bits == 64) return spv.const_u64(rep);
        } else if (at.kind == AirType::Float) {
            const uint64_t bs = air_type_byte_size(mod, t);
            if (bs == 2) return spv.const_f16_bits(static_cast<uint16_t>(rep));
            if (bs == 4) {
                float f;
                const uint32_t w = static_cast<uint32_t>(rep);
                std::memcpy(&f, &w, 4);
                return spv.const_f32(f);
            }
        } else if ((at.kind == AirType::Vector || at.kind == AirType::Array) && !at.elems.empty() && at.count > 0 &&
                   at.count <= 4096) {
            const uint32_t e = fill_const(at.elems[0], depth + 1);
            if (!fill_ok) return 0;
            return spv.const_composite(map_type(t), std::vector<uint32_t>(at.count, e));
        } else if (at.kind == AirType::Struct) {
            std::vector<uint32_t> parts;
            for (uint32_t f : at.elems) {
                parts.push_back(fill_const(f, depth + 1));
                if (!fill_ok) return 0;
            }
            return spv.const_composite(map_type(t), parts);
        }
        fill_ok = false;
        return 0;
    };
    const bool device = cname.rfind("llvm.memset.p1", 0) == 0;
    if (device && !local_ptrs.count(pvi) && fill != 0) return fail("non-zero value into device memory");
    if (device && !local_ptrs.count(pvi)) {
        // Zeroing device memory (0.2.46: Resident Evil Village, 242 shaders): word by word through store_addr, as the
        // device copies below. A length not in whole words still fails the translation.
        if (len.u_val % 4 != 0 || len.u_val == 0 || len.u_val > 4096) return fail("device memory, a length not in words");
        const uint32_t base = get_val(pvi);
        const uint32_t pty = spv.type_pointer(kSpvStoragePhysicalStorageBuffer, t_u32);
        const uint32_t zero = spv.const_u32(0);
        for (uint64_t off = 0; off < len.u_val; off += 4) {
            uint32_t a = base;
            if (off != 0) {
                a = spv.alloc_id();
                spv.emit_op(128 /* OpIAdd */, {t_u64, a, base, spv.const_u64(off)});
            }
            const uint32_t sa = store_addr(a);
            uint32_t p = spv.alloc_id();
            spv.emit_op(120 /* OpConvertUToPtr */, {pty, p, sa});
            spv.emit_op(62 /* OpStore */, {p, zero, 0x2 /* Aligned */, 4});
        }
        return true;
    }
    if (!local_ptrs.count(pvi)) return fail("not a local variable");
    const LocalPtrRef& lp = local_ptrs[pvi];
    if (lp.elem_spv_type == 0 || lp.elem_air_type >= mod.types.size()) return fail("unknown local type");
    const uint64_t size = air_type_byte_size(mod, lp.elem_air_type);
    // The bytes a value of AIR type t really occupies: a 3-element vector is 16 bytes in memory but LLVM's memset of a
    // prefix ends after its 12 (0.2.55, Resident Evil Village: 571 compute shaders memset 44 bytes of threadgroup
    // structs whose third member is a float3, or 236 bytes = 14 float4-sized float3 elements and the 12 of the 15th).
    auto store_size = [&](uint32_t t) -> uint64_t {
        if (t < mod.types.size() && mod.types[t].kind == AirType::Vector && mod.types[t].count == 3 &&
            !mod.types[t].elems.empty()) {
            return 3 * air_type_byte_size(mod, mod.types[t].elems[0]);
        }
        return air_type_byte_size(mod, t);
    };
    if (size == 0 || len.u_val != size) {
        // Whole elements of the array the pointer is an element of, from it onwards (the pointer is element i of a
        // local array: zero elements i .. i + n - 1, the last one possibly up to its store size only).
        if (size != 0 && len.u_val > size) {
            const auto pit = local_paths.find(pvi);
            const uint64_t ss = store_size(lp.elem_air_type);
            uint64_t n = 0;
            if (len.u_val % size == 0) {
                n = len.u_val / size;
            } else if (ss != 0 && ss < size && len.u_val > ss && (len.u_val - ss) % size == 0) {
                n = (len.u_val - ss) / size + 1;
            }
            if (pit != local_paths.end() && n != 0 && pit->second.last_count != 0 && !pit->second.idxs.empty() &&
                pit->second.idx_types.size() == pit->second.idxs.size() && n <= pit->second.last_count) {
                const LocalPtrPath& p = pit->second;
                const uint32_t first = index_u32(p.idxs.back(), p.idx_types.back());
                const uint32_t pty = spv.type_pointer(lp.storage, lp.elem_spv_type);
                const uint32_t zero = fill_const(lp.elem_air_type, 0);
                if (!fill_ok) return fail("non-zero value into a member of an unsupported type");
                for (uint64_t j = 0; j < n; ++j) {
                    uint32_t idx = first;
                    if (j != 0) {
                        const uint32_t sum = spv.alloc_id();
                        spv.emit_op(128 /* OpIAdd */, {t_u32, sum, first, spv.const_u32(static_cast<uint32_t>(j))});
                        idx = spv.alloc_id();  // clamped to the array, as fold_last does for pointer arithmetic
                        spv.emit_op(12 /* OpExtInst */,
                                    {t_u32, idx, glsl_ext, 38 /* UMin */, sum, spv.const_u32(p.last_count - 1)});
                    }
                    std::vector<uint32_t> ops{pty, spv.alloc_id(), p.root};
                    ops.insert(ops.end(), p.idxs.begin(), p.idxs.end() - 1);
                    ops.push_back(idx);
                    const uint32_t ac = ops[1];
                    spv.emit_op(65 /* OpAccessChain */, ops);
                    spv.emit_op(62 /* OpStore */, {ac, zero});
                }
                return true;
            }
        }
        // A prefix of the variable: zero its leading elements when they tile the length exactly.
        const AirType& t = mod.types[lp.elem_air_type];
        if (t.kind == AirType::Array && !t.elems.empty()) {
            const uint64_t es = air_type_byte_size(mod, t.elems[0]);
            if (es != 0 && len.u_val % es == 0 && len.u_val / es <= t.count) {
                const uint32_t et = map_type(t.elems[0]);
                const uint32_t zero = fill_const(t.elems[0], 0);
                if (!fill_ok) return fail("non-zero value into a member of an unsupported type");
                for (uint64_t i = 0; i < len.u_val / es; ++i) {
                    const uint32_t ac = spv.alloc_id();
                    spv.emit_op(65 /* OpAccessChain */,
                                {spv.type_pointer(lp.storage, et), ac, lp.spv_ptr, spv.const_u32(static_cast<uint32_t>(i))});
                    spv.emit_op(62 /* OpStore */, {ac, zero});
                }
                return true;
            }
        }
        // Any other prefix (0.2.45: Resident Evil Village, 694 shaders whose memset covers the first members of a
        // local struct): every leaf (scalar or vector, at its AIR byte offset) that lies wholly inside the length is
        // stored zero through an access chain. A length past the variable, or one that cuts a leaf, still fails.
        if (size != 0 && len.u_val < size) {
            struct Leaf {
                std::vector<uint32_t> path;
                uint32_t air_t;
            };
            std::vector<Leaf> leaves;
            bool ok = true;
            std::vector<uint32_t> path;
            std::function<void(uint32_t, uint64_t, int)> walk = [&](uint32_t t, uint64_t off, int depth) {
                if (!ok || off >= len.u_val) return;
                if (t >= mod.types.size() || depth > 8) { ok = false; return; }
                const AirType& at = mod.types[t];
                const uint64_t ts = air_type_byte_size(mod, t);
                if (at.kind == AirType::Struct) {
                    for (uint32_t f = 0; f < at.elems.size(); ++f) {
                        path.push_back(f);
                        walk(at.elems[f], off + air_struct_field_offset(mod, t, f), depth + 1);
                        path.pop_back();
                    }
                } else if (at.kind == AirType::Array && !at.elems.empty()) {
                    const uint64_t es = air_type_byte_size(mod, at.elems[0]);
                    if (es == 0) { ok = false; return; }
                    for (uint32_t i = 0; i < at.count && off + i * es < len.u_val; ++i) {
                        path.push_back(i);
                        walk(at.elems[0], off + i * es, depth + 1);
                        path.pop_back();
                    }
                } else if (ts != 0 && off + store_size(t) <= len.u_val) {
                    leaves.push_back({path, t});
                } else {
                    ok = false;  // the length ends inside this leaf
                }
            };
            walk(lp.elem_air_type, 0, 0);
            if (ok && !leaves.empty()) {
                for (const Leaf& lf : leaves) {
                    const uint32_t et = map_type(lf.air_t);
                    std::vector<uint32_t> ops{spv.type_pointer(lp.storage, et), spv.alloc_id(), lp.spv_ptr};
                    for (uint32_t ix : lf.path) ops.push_back(spv.const_u32(ix));
                    const uint32_t ac = ops[1];
                    const uint32_t fv = fill_const(lf.air_t, 0);
                    if (!fill_ok) return fail("non-zero value into a member of an unsupported type");
                    spv.emit_op(65 /* OpAccessChain */, ops);
                    spv.emit_op(62 /* OpStore */, {ac, fv});
                }
                return true;
            }
        }
        // A memset that starts at a member and runs on over the members after it (0.2.56, Resident Evil Village's 571
        // UpdateCS / EmitCS: `memset(&_GpuBillboard.field4, 0, 44)` zeroes fields 4..9 of a threadgroup struct). The
        // pointer is a constant GEP (through bitcasts) of a local root: the byte range [start, start + length) of the
        // root is zeroed leaf by leaf, as the prefix case above. A range that cuts a leaf still fails.
        {
            uint32_t v = pvi;
            uint64_t start = 0;
            bool ok = true;
            for (int depth = 0; ok && depth < 8; ++depth) {
                const AirValue& av = mod.values[v];
                if (av.kind == AirValue::Const && av.ce_rec_code == 11 && av.ce_opcode == 11 && !av.elems.empty()) {
                    v = av.elems[0];  // bitcast
                    continue;
                }
                if (av.kind == AirValue::Const && (av.ce_rec_code == 12 || av.ce_rec_code == 20) && av.elems.size() >= 2 &&
                    av.ce_src_elem_ty < mod.types.size()) {
                    uint32_t cur = av.ce_src_elem_ty;
                    for (size_t k = 1; ok && k < av.elems.size(); ++k) {
                        const AirValue& ix = mod.values[av.elems[k]];
                        if (ix.kind != AirValue::Const || ix.ce_rec_code != 0 || ix.is_undef || ix.i_val < 0) {
                            ok = false;
                            break;
                        }
                        const uint64_t i = static_cast<uint64_t>(ix.i_val);
                        if (k == 1) {
                            start += i * air_type_byte_size(mod, cur);
                        } else if (mod.types[cur].kind == AirType::Struct && i < mod.types[cur].elems.size()) {
                            start += air_struct_field_offset(mod, cur, static_cast<uint32_t>(i));
                            cur = mod.types[cur].elems[i];
                        } else if ((mod.types[cur].kind == AirType::Array || mod.types[cur].kind == AirType::Vector) &&
                                   !mod.types[cur].elems.empty()) {
                            cur = mod.types[cur].elems[0];
                            start += i * air_type_byte_size(mod, cur);
                        } else {
                            ok = false;
                        }
                        if (cur >= mod.types.size()) ok = false;
                    }
                    v = av.elems[0];
                    continue;
                }
                break;
            }
            const auto rit = local_ptrs.find(v);
            const auto pth = local_paths.find(v);
            const bool is_root = ok && v != pvi && rit != local_ptrs.end() &&
                                 (pth == local_paths.end() || pth->second.idxs.empty()) &&
                                 mod.values[v].ce_rec_code == 0 && rit->second.elem_air_type < mod.types.size();
            if (is_root) {
                const LocalPtrRef root = rit->second;
                const uint64_t lo = start, hi = start + len.u_val;
                struct Leaf {
                    std::vector<uint32_t> path;
                    uint32_t air_t;
                };
                std::vector<Leaf> leaves;
                std::vector<uint32_t> path;
                bool fits = hi <= air_type_byte_size(mod, root.elem_air_type);
                std::function<void(uint32_t, uint64_t, int)> walk = [&](uint32_t t, uint64_t off, int depth) {
                    if (!fits || t >= mod.types.size() || depth > 8) { fits = false; return; }
                    const uint64_t ts = air_type_byte_size(mod, t);
                    if (off >= hi || off + ts <= lo) return;  // outside the range
                    const AirType& at = mod.types[t];
                    if (at.kind == AirType::Struct) {
                        for (uint32_t f = 0; f < at.elems.size(); ++f) {
                            path.push_back(f);
                            walk(at.elems[f], off + air_struct_field_offset(mod, t, f), depth + 1);
                            path.pop_back();
                        }
                    } else if (at.kind == AirType::Array && !at.elems.empty()) {
                        const uint64_t es = air_type_byte_size(mod, at.elems[0]);
                        if (es == 0) { fits = false; return; }
                        for (uint32_t i = 0; i < at.count; ++i) {
                            path.push_back(i);
                            walk(at.elems[0], off + i * es, depth + 1);
                            path.pop_back();
                        }
                    } else if (off >= lo && off + store_size(t) <= hi) {
                        leaves.push_back({path, t});
                    } else {
                        fits = false;  // the range cuts this leaf
                    }
                };
                walk(root.elem_air_type, 0, 0);
                if (fits && !leaves.empty()) {
                    for (const Leaf& lf : leaves) {
                        const uint32_t et = map_type(lf.air_t);
                        const uint32_t fv = fill_const(lf.air_t, 0);
                        if (!fill_ok) return fail("non-zero value into a member of an unsupported type");
                        if (lf.path.empty()) {
                            spv.emit_op(62 /* OpStore */, {root.spv_ptr, fv});
                            continue;
                        }
                        std::vector<uint32_t> ops{spv.type_pointer(root.storage, et), spv.alloc_id(), root.spv_ptr};
                        for (uint32_t ix : lf.path) ops.push_back(spv.const_u32(ix));
                        const uint32_t ac = ops[1];
                        spv.emit_op(65 /* OpAccessChain */, ops);
                        spv.emit_op(62 /* OpStore */, {ac, fv});
                    }
                    return true;
                }
            }
        }
        // The sizes in the reason (0.2.46): Resident Evil Village's 571 UpdateCS shaders fail here on threadgroup memory.
        fail_reason = "Unsupported call " + cname + " (length is not the variable's size: length " +
                      std::to_string(len.u_val) + ", variable " + std::to_string(size) + " bytes, AIR type kind " +
                      std::to_string(static_cast<int>(mod.types[lp.elem_air_type].kind)) + ")";
        return true;
    }
    if (fill == 0) {
        spv.emit_op(62 /* OpStore */, {lp.spv_ptr, spv.const_null(lp.elem_spv_type)});
        return true;
    }
    const uint32_t fv = fill_const(lp.elem_air_type, 0);
    if (!fill_ok || map_type(lp.elem_air_type) != lp.elem_spv_type) {
        return fail("non-zero value into a variable of an unsupported type");
    }
    spv.emit_op(62 /* OpStore */, {lp.spv_ptr, fv});
    return true;
}

// llvm.memcpy.p0.p0.i64(dst, src, i64 length, i1 volatile) between two local variables (UE4 compute shaders copy
// whole local structs / arrays: 16..400 bytes, 95 calls in the global metallib). Same type and the whole size:
// OpCopyMemory; arrays of the same element type: element by element over the copied prefix. Device-memory copies
// (p1) still fail the translation.
bool AirLowering::call_llvm_memcpy(const AirInst& inst, const std::string& cname) {
    if (cname.rfind("llvm.memcpy.", 0) != 0) return false;
    auto fail = [&](const char* why) {
        fail_reason = "Unsupported call " + cname + " (" + why + ")";
        return true;
    };
    if (inst.args.size() < 3) return fail("argc");
    const AirValue& len = mod.values[inst.args[2]];
    if (len.kind != AirValue::Const) return fail("dynamic length");
    if (cname.rfind("llvm.memcpy.p1", 0) == 0 && !local_ptrs.count(inst.args[0]) && local_ptrs.count(inst.args[1])) {
        // Local variable -> device memory (Lies of P cs Main_00003aa7 / Main_00003800: a local struct written out
        // whole). Every 32-bit scalar of the variable inside the copied length is stored at its byte offset (AIR
        // layout) through store_addr; anything else (16-bit / bool leaves) still fails the translation.
        const LocalPtrRef src = local_ptrs[inst.args[1]];
        if (src.elem_spv_type == 0 || src.elem_air_type >= mod.types.size()) return fail("unknown local type");
        struct Leaf {
            std::vector<uint32_t> path;
            uint32_t air_t;
            uint64_t off;
        };
        std::vector<Leaf> leaves;
        bool ok = true;
        std::vector<uint32_t> path;
        std::function<void(uint32_t, uint64_t, int)> walk = [&](uint32_t t, uint64_t off, int depth) {
            if (!ok || off >= len.u_val) return;
            if (t >= mod.types.size() || depth > 8) { ok = false; return; }
            const AirType& at = mod.types[t];
            if (at.kind == AirType::Struct) {
                for (uint32_t f = 0; f < at.elems.size(); ++f) {
                    path.push_back(f);
                    walk(at.elems[f], off + air_struct_field_offset(mod, t, f), depth + 1);
                    path.pop_back();
                }
            } else if ((at.kind == AirType::Array || at.kind == AirType::Vector) && !at.elems.empty()) {
                const uint64_t es = air_type_byte_size(mod, at.elems[0]);
                if (es == 0) { ok = false; return; }
                for (uint32_t i = 0; i < at.count && off + i * es < len.u_val; ++i) {
                    path.push_back(i);
                    walk(at.elems[0], off + i * es, depth + 1);
                    path.pop_back();
                }
            } else if (at.kind == AirType::Float || (at.kind == AirType::Int && at.bits == 32)) {
                leaves.push_back({path, t, off});
            } else {
                ok = false;
            }
        };
        walk(src.elem_air_type, 0, 0);
        if (!ok) return fail("local -> device copy of a non-32-bit member");
        const uint32_t base = get_val(inst.args[0]);
        const uint32_t pty = spv.type_pointer(kSpvStoragePhysicalStorageBuffer, t_u32);
        for (const Leaf& l : leaves) {
            const uint32_t et = map_type(l.air_t);
            uint32_t sp = src.spv_ptr;
            if (!l.path.empty()) {
                sp = spv.alloc_id();
                std::vector<uint32_t> ops{spv.type_pointer(src.storage, et), sp, src.spv_ptr};
                for (uint32_t i : l.path) ops.push_back(spv.const_u32(i));
                spv.emit_op(65 /* OpAccessChain */, ops);
            }
            uint32_t v = spv.alloc_id();
            spv.emit_op(61 /* OpLoad */, {et, v, sp});
            if (et != t_u32) {
                uint32_t b = spv.alloc_id();
                spv.emit_op(124 /* OpBitcast */, {t_u32, b, v});
                v = b;
            }
            uint32_t a = spv.alloc_id();
            spv.emit_op(128 /* OpIAdd */, {t_u64, a, base, spv.const_u64(l.off)});
            const uint32_t sa = store_addr(a);
            uint32_t p = spv.alloc_id();
            spv.emit_op(120 /* OpConvertUToPtr */, {pty, p, sa});
            spv.emit_op(62 /* OpStore */, {p, v, 0x2 /* Aligned */, 4});
        }
        return true;
    }
    const bool p1p1 = cname.rfind("llvm.memcpy.p1i8.p1i8", 0) == 0 || cname.rfind("llvm.memcpy.p1.p1", 0) == 0;
    if (p1p1 && !local_ptrs.count(inst.args[0]) && !local_ptrs.count(inst.args[1])) {
        // Device memory -> device memory (Global cs Main_00000ac5: a 32-byte FPackedShaderDrawElement copied between
        // structured buffers): word by word, reads through the null guard, writes through store_addr (cache v59).
        if (len.u_val % 4 != 0 || len.u_val > 4096) return fail("device -> device copy of a length not in words");
        const uint32_t dbase = get_val(inst.args[0]);
        const uint32_t sbase = get_val(inst.args[1]);
        const uint32_t pty = spv.type_pointer(kSpvStoragePhysicalStorageBuffer, t_u32);
        for (uint64_t off = 0; off < len.u_val; off += 4) {
            uint32_t sa = sbase, da = dbase;
            if (off != 0) {
                sa = spv.alloc_id();
                spv.emit_op(128 /* OpIAdd */, {t_u64, sa, sbase, spv.const_u64(off)});
                da = spv.alloc_id();
                spv.emit_op(128 /* OpIAdd */, {t_u64, da, dbase, spv.const_u64(off)});
            }
            const uint32_t sg = guard_addr(sa, nullptr);
            uint32_t sp = spv.alloc_id();
            spv.emit_op(120 /* OpConvertUToPtr */, {pty, sp, sg});
            uint32_t v = spv.alloc_id();
            spv.emit_op(61 /* OpLoad */, {t_u32, v, sp, 0x2 /* Aligned */, 4});
            const uint32_t dg = store_addr(da);
            uint32_t dp = spv.alloc_id();
            spv.emit_op(120 /* OpConvertUToPtr */, {pty, dp, dg});
            spv.emit_op(62 /* OpStore */, {dp, v, 0x2 /* Aligned */, 4});
        }
        return true;
    }
    const bool src_mem = cname.find(".p1i8.i") != std::string::npos || cname.find(".p2i8.i") != std::string::npos ||
                         cname.find(".p1.i") != std::string::npos || cname.find(".p2.i") != std::string::npos;
    if (src_mem && local_ptrs.count(inst.args[0]) && !local_ptrs.count(inst.args[1])) {
        // Device / constant memory -> local variable (0.2.61, Resident Evil Village: MergeGlobalMemoryCS and
        // RandomizeScreenSpaceEmitterCS read a struct out of a buffer into a thread variable, CS_BuildICB a constant
        // one). The mirror of the local -> device copy above: every 32-bit scalar (and 64-bit integer / pointer) of
        // the variable inside the copied length is loaded from its byte offset (AIR layout) through the null guard.
        const LocalPtrRef dst = local_ptrs[inst.args[0]];
        if (dst.elem_spv_type == 0 || dst.elem_air_type >= mod.types.size()) return fail("unknown local type");
        if (len.u_val % 4 != 0 || len.u_val == 0 || len.u_val > 4096) return fail("memory -> local copy of a length not in words");
        struct Leaf {
            std::vector<uint32_t> path;
            uint32_t air_t;
            uint64_t off;
            bool wide;
        };
        std::vector<Leaf> leaves;
        bool ok = true;
        std::vector<uint32_t> path;
        std::function<void(uint32_t, uint64_t, int)> walk = [&](uint32_t t, uint64_t off, int depth) {
            if (!ok || off >= len.u_val) return;
            if (t >= mod.types.size() || depth > 8 || leaves.size() > 1024) { ok = false; return; }
            const AirType& at = mod.types[t];
            if (at.kind == AirType::Struct) {
                for (uint32_t f = 0; f < at.elems.size(); ++f) {
                    path.push_back(f);
                    walk(at.elems[f], off + air_struct_field_offset(mod, t, f), depth + 1);
                    path.pop_back();
                }
            } else if ((at.kind == AirType::Array || at.kind == AirType::Vector) && !at.elems.empty()) {
                const uint64_t es = air_type_byte_size(mod, at.elems[0]);
                if (es == 0) { ok = false; return; }
                for (uint32_t i = 0; i < at.count && off + i * es < len.u_val; ++i) {
                    path.push_back(i);
                    walk(at.elems[0], off + i * es, depth + 1);
                    path.pop_back();
                }
            } else if (at.kind == AirType::Float && air_type_byte_size(mod, t) == 4) {
                leaves.push_back({path, t, off, false});
            } else if (at.kind == AirType::Int && at.bits == 32) {
                leaves.push_back({path, t, off, false});
            } else if ((at.kind == AirType::Int && at.bits == 64) ||
                       (at.kind == AirType::Pointer && map_type(t) == t_u64)) {
                if (off + 8 > len.u_val) { ok = false; return; }
                leaves.push_back({path, t, off, true});
            } else {
                ok = false;
            }
        };
        walk(dst.elem_air_type, 0, 0);
        if (!ok || leaves.empty()) return fail("memory -> local copy of a member that is not 32 / 64 bits");
        const uint32_t base = get_val(inst.args[1]);
        const uint32_t pty = spv.type_pointer(kSpvStoragePhysicalStorageBuffer, t_u32);
        auto load_word = [&](uint64_t off) {
            uint32_t a = base;
            if (off != 0) {
                a = spv.alloc_id();
                spv.emit_op(128 /* OpIAdd */, {t_u64, a, base, spv.const_u64(off)});
            }
            const uint32_t g = guard_addr(a, nullptr);
            uint32_t p = spv.alloc_id();
            spv.emit_op(120 /* OpConvertUToPtr */, {pty, p, g});
            uint32_t v = spv.alloc_id();
            spv.emit_op(61 /* OpLoad */, {t_u32, v, p, 0x2 /* Aligned */, 4});
            return v;
        };
        for (const Leaf& l : leaves) {
            const uint32_t et = map_type(l.air_t);
            uint32_t v = 0;
            if (l.wide) {
                const uint32_t lo = load_word(l.off), hi = load_word(l.off + 4);
                const uint32_t v2t = spv.type_vector(t_u32, 2);
                const uint32_t pair = spv.alloc_id();
                spv.emit_op(80 /* OpCompositeConstruct */, {v2t, pair, lo, hi});
                v = spv.alloc_id();
                spv.emit_op(124 /* OpBitcast */, {et, v, pair});
            } else {
                v = load_word(l.off);
                if (et != t_u32) {
                    const uint32_t b = spv.alloc_id();
                    spv.emit_op(124 /* OpBitcast */, {et, b, v});
                    v = b;
                }
            }
            uint32_t dp = dst.spv_ptr;
            if (!l.path.empty()) {
                dp = spv.alloc_id();
                std::vector<uint32_t> ops{spv.type_pointer(dst.storage, et), dp, dst.spv_ptr};
                for (uint32_t i : l.path) ops.push_back(spv.const_u32(i));
                spv.emit_op(65 /* OpAccessChain */, ops);
            }
            spv.emit_op(62 /* OpStore */, {dp, v});
        }
        return true;
    }
    if (!local_ptrs.count(inst.args[0]) || !local_ptrs.count(inst.args[1])) return fail("not between local variables");
    const LocalPtrRef dst = local_ptrs[inst.args[0]];
    const LocalPtrRef src = local_ptrs[inst.args[1]];
    if (dst.elem_spv_type == 0 || src.elem_spv_type == 0 || dst.elem_air_type >= mod.types.size() ||
        src.elem_air_type >= mod.types.size()) {
        return fail("unknown local type");
    }
    const uint64_t dsize = air_type_byte_size(mod, dst.elem_air_type);
    const uint64_t ssize = air_type_byte_size(mod, src.elem_air_type);
    if (dst.elem_spv_type == src.elem_spv_type && len.u_val == dsize && dsize == ssize) {
        spv.emit_op(63 /* OpCopyMemory */, {dst.spv_ptr, src.spv_ptr});
        return true;
    }
    const AirType& dt = mod.types[dst.elem_air_type];
    const AirType& st = mod.types[src.elem_air_type];
    if (dt.kind == AirType::Array && st.kind == AirType::Array && !dt.elems.empty() && !st.elems.empty() &&
        map_type(dt.elems[0]) == map_type(st.elems[0])) {
        const uint64_t es = air_type_byte_size(mod, dt.elems[0]);
        if (es != 0 && len.u_val % es == 0 && len.u_val / es <= std::min(dt.count, st.count)) {
            const uint32_t et = map_type(dt.elems[0]);
            for (uint64_t i = 0; i < len.u_val / es; ++i) {
                const uint32_t idx = spv.const_u32(static_cast<uint32_t>(i));
                const uint32_t sp = spv.alloc_id(), dp = spv.alloc_id(), v = spv.alloc_id();
                spv.emit_op(65 /* OpAccessChain */, {spv.type_pointer(src.storage, et), sp, src.spv_ptr, idx});
                spv.emit_op(61 /* OpLoad */, {et, v, sp});
                spv.emit_op(65 /* OpAccessChain */, {spv.type_pointer(dst.storage, et), dp, dst.spv_ptr, idx});
                spv.emit_op(62 /* OpStore */, {dp, v});
            }
            return true;
        }
    }
    // Locals of different types: scalar by scalar over the copied bytes, each destination scalar from the source
    // scalar at the same byte offset (AIR layout) and of the same type. Lies of P hull kernels copy a whole
    // 128-byte FBasePassVSToDS out of a local array into the first member of a threadgroup FFlatTessellationHSToDS
    // (201 kernels in LiesofP_Chunk0 SM5.3). Destination i8 bytes without a counterpart are padding and skipped;
    // any other mismatch still fails.
    struct Leaf {
        std::vector<uint32_t> path;
        uint32_t air_t;
        uint64_t off;
    };
    auto leaves_of = [&](uint32_t root_t, std::vector<Leaf>& out) {
        bool ok = true;
        std::vector<uint32_t> path;
        std::function<void(uint32_t, uint64_t, int)> walk = [&](uint32_t t, uint64_t off, int depth) {
            if (!ok || off >= len.u_val) return;
            if (t >= mod.types.size() || depth > 8 || out.size() > 4096) { ok = false; return; }
            const AirType& at = mod.types[t];
            if (at.kind == AirType::Struct) {
                for (uint32_t f = 0; f < at.elems.size(); ++f) {
                    path.push_back(f);
                    walk(at.elems[f], off + air_struct_field_offset(mod, t, f), depth + 1);
                    path.pop_back();
                }
            } else if ((at.kind == AirType::Array || at.kind == AirType::Vector) && !at.elems.empty()) {
                const uint64_t es = air_type_byte_size(mod, at.elems[0]);
                if (es == 0) { ok = false; return; }
                for (uint32_t i = 0; i < at.count && off + i * es < len.u_val; ++i) {
                    path.push_back(i);
                    walk(at.elems[0], off + i * es, depth + 1);
                    path.pop_back();
                }
            } else if (at.kind == AirType::Float || at.kind == AirType::Half || at.kind == AirType::Int ||
                       at.kind == AirType::Bool) {
                out.push_back({path, t, off});
            } else {
                ok = false;
            }
        };
        walk(root_t, 0, 0);
        return ok;
    };
    std::vector<Leaf> dl, sl;
    if (!leaves_of(dst.elem_air_type, dl) || !leaves_of(src.elem_air_type, sl)) {
        return fail("locals of different types or a partial copy");
    }
    std::unordered_map<uint64_t, size_t> src_at;
    for (size_t i = 0; i < sl.size(); ++i) src_at.emplace(sl[i].off, i);
    std::vector<std::pair<size_t, size_t>> pairs;
    for (size_t i = 0; i < dl.size(); ++i) {
        auto it = src_at.find(dl[i].off);
        if (it != src_at.end() && map_type(sl[it->second].air_t) == map_type(dl[i].air_t)) {
            pairs.emplace_back(i, it->second);
        } else if (!(mod.types[dl[i].air_t].kind == AirType::Int && mod.types[dl[i].air_t].bits == 8)) {
            return fail("locals of different types or a partial copy");
        }
    }
    auto chain = [&](const LocalPtrRef& lp, const Leaf& l, uint32_t et) {
        if (l.path.empty()) return lp.spv_ptr;
        uint32_t p = spv.alloc_id();
        std::vector<uint32_t> ops{spv.type_pointer(lp.storage, et), p, lp.spv_ptr};
        for (uint32_t i : l.path) ops.push_back(spv.const_u32(i));
        spv.emit_op(65 /* OpAccessChain */, ops);
        return p;
    };
    for (const auto& [di, si] : pairs) {
        const uint32_t et = map_type(dl[di].air_t);
        const uint32_t sp = chain(src, sl[si], et);
        uint32_t v = spv.alloc_id();
        spv.emit_op(61 /* OpLoad */, {et, v, sp});
        spv.emit_op(62 /* OpStore */, {chain(dst, dl[di], et), v});
    }
    return true;
}

// AIR type `air_type` is i1 / bool, or a vector of it.
bool AirLowering::air_is_bool(uint32_t air_type) const {
    if (air_type >= mod.types.size()) return false;
    const AirType* t = &mod.types[air_type];
    if (t->kind == AirType::Vector && !t->elems.empty() && t->elems[0] < mod.types.size()) t = &mod.types[t->elems[0]];
    return t->kind == AirType::Bool || (t->kind == AirType::Int && t->bits == 1);
}

// Float constant `v` shaped like AIR type `air_type` (f32 / f16 scalar or vector); 0 when it is neither.
uint32_t AirLowering::float_splat(uint32_t air_type, float v) {
    if (air_type >= mod.types.size()) return 0;
    const AirType& t = mod.types[air_type];
    const uint32_t scalar_air = (t.kind == AirType::Vector && !t.elems.empty()) ? t.elems[0] : air_type;
    if (scalar_air >= mod.types.size()) return 0;
    const AirType::Kind k = mod.types[scalar_air].kind;
    uint32_t s = 0;
    if (k == AirType::Float) {
        s = spv.const_f32(v);
    } else if (k == AirType::Half) {
        // f32 -> f16 bits for the few constants used here (0, 0.5, 1, log2(10), log10(2), NaN): normal range, round down.
        uint32_t bits = 0;
        std::memcpy(&bits, &v, sizeof(bits));
        const uint32_t sign = (bits >> 16) & 0x8000u;
        const int32_t exp = static_cast<int32_t>((bits >> 23) & 0xFFu) - 127 + 15;
        const uint32_t mant = (bits >> 13) & 0x3FFu;
        const uint16_t h = std::isnan(v)            ? uint16_t{0x7E00}
                           : (v == 0.0f || exp <= 0) ? static_cast<uint16_t>(sign)
                                                   : static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | mant);
        s = spv.const_f16_bits(h);
    } else {
        return 0;
    }
    if (t.kind != AirType::Vector) return s;
    std::vector<uint32_t> parts(std::max(2u, t.count), s);
    return spv.const_composite(map_type(air_type), parts);
}

// Math functions by name: air.<fn>.<type>, air.fast_<fn>.<type> (where no entry above took the fast_ variant)
// and llvm.<fn>.<type>. GLSL.std.450 where it has the function; Metal's precise and fast variants differ only
// in accuracy, which the Vulkan driver chooses anyway.
bool AirLowering::call_generic_math(const AirInst& inst, const std::string& cname) {
    std::string base;
    bool is_llvm = false, is_fast = false;
    if (cname.rfind("air.", 0) == 0) {
        base = cname.substr(4);
        if (base.rfind("fast_", 0) == 0) {
            base = base.substr(5);
            is_fast = true;
        }
    } else if (cname.rfind("llvm.", 0) == 0) {
        base = cname.substr(5);
        is_llvm = true;
    } else {
        return false;
    }
    const size_t dot = base.find('.');
    const std::string suffix = dot == std::string::npos ? std::string() : base.substr(dot);
    base = base.substr(0, dot);
    if (inst.val_idx == ~0u) return false;
    const bool int_variant = suffix.rfind(".s.", 0) == 0 || suffix.rfind(".u.", 0) == 0;
    const bool is_signed = suffix.rfind(".s.", 0) == 0;

    struct Op { const char* name; uint8_t argc; uint16_t glsl; };
    // fmin / fmax / clamp are NMin / NMax / NClamp (79 / 80 / 81): with one NaN operand Metal returns the other one, and
    // engines lean on it (max(x, 0) to drop a NaN). FMin / FMax leave that case undefined. The fast_ variants promise
    // nothing for NaN and keep FMin / FMax / FClamp (entries above).
    static const Op kAir[] = {
        {"sqrt", 1, 31}, {"rsqrt", 1, 32}, {"sin", 1, 13}, {"cos", 1, 14}, {"tan", 1, 15}, {"asin", 1, 16},
        {"acos", 1, 17}, {"atan", 1, 18}, {"sinh", 1, 19}, {"cosh", 1, 20}, {"tanh", 1, 21}, {"asinh", 1, 22},
        {"acosh", 1, 23}, {"atanh", 1, 24}, {"exp", 1, 27}, {"log", 1, 28}, {"exp2", 1, 29}, {"log2", 1, 30},
        {"floor", 1, 8}, {"ceil", 1, 9}, {"trunc", 1, 3}, {"round", 1, 1}, {"rint", 1, 2}, {"fract", 1, 10},
        {"fabs", 1, 4}, {"sign", 1, 6}, {"pow", 2, 26}, {"powr", 2, 26}, {"fmin", 2, 79}, {"fmax", 2, 80},
        {"atan2", 2, 25}, {"step", 2, 48}, {"mix", 3, 46}, {"clamp", 3, 81}, {"fclamp", 3, 81}, {"fma", 3, 50},
        {"smoothstep", 3, 49},
    };
    static const Op kLlvm[] = {
        {"fmuladd", 3, 50}, {"fma", 3, 50}, {"sqrt", 1, 31}, {"fabs", 1, 4}, {"floor", 1, 8}, {"ceil", 1, 9},
        {"trunc", 1, 3}, {"rint", 1, 2}, {"nearbyint", 1, 2}, {"roundeven", 1, 2}, {"round", 1, 1},
        {"minnum", 2, 79}, {"maxnum", 2, 80}, {"minimum", 2, 37}, {"maximum", 2, 40}, {"pow", 2, 26},
        {"exp", 1, 27}, {"exp2", 1, 29}, {"log", 1, 28}, {"log2", 1, 30}, {"sin", 1, 13}, {"cos", 1, 14},
    };
    const uint32_t rt = map_type(inst.explicit_type);
    auto finish = [&](uint32_t id) {
        mod.values[inst.val_idx].spv_id = id;
        mod.values[inst.val_idx].spv_type = rt;
        return true;
    };
    auto ext = [&](uint32_t op, std::initializer_list<uint32_t> args) {
        std::vector<uint32_t> ops{rt, spv.alloc_id(), glsl_ext, op};
        const uint32_t res = ops[1];
        ops.insert(ops.end(), args.begin(), args.end());
        spv.emit_op(12 /* OpExtInst */, ops);
        return res;
    };

    // Integer variants: air.clamp.s/u, air.abs.s/u.
    if (!is_llvm && int_variant) {
        if (base == "clamp" && inst.args.size() >= 3) {
            return finish(ext(is_signed ? 45 /* SClamp */ : 44 /* UClamp */,
                              {get_val(inst.args[0]), get_val(inst.args[1]), get_val(inst.args[2])}));
        }
        if (base == "abs" && !inst.args.empty()) {
            return finish(is_signed ? ext(5 /* SAbs */, {get_val(inst.args[0])}) : get_val(inst.args[0]));
        }
        return false;
    }
    if (!is_llvm) {
        if (base == "saturate" && !inst.args.empty()) {
            const uint32_t lo = float_splat(inst.explicit_type, 0.0f), hi = float_splat(inst.explicit_type, 1.0f);
            if (lo == 0 || hi == 0) return false;
            return finish(ext(is_fast ? 43 /* FClamp */ : 81 /* NClamp: saturate(NaN) is 0 */, {get_val(inst.args[0]), lo, hi}));
        }
        if ((base == "exp10" || base == "log10") && !inst.args.empty()) {
            const bool exp10 = base == "exp10";
            const uint32_t k = float_splat(inst.explicit_type, exp10 ? 3.32192809489f : 0.30102999566f);
            if (k == 0) return false;
            if (exp10) {
                const uint32_t m = spv.alloc_id();
                spv.emit_op(133 /* OpFMul */, {rt, m, get_val(inst.args[0]), k});
                return finish(ext(29 /* Exp2 */, {m}));
            }
            const uint32_t l = ext(30 /* Log2 */, {get_val(inst.args[0])});
            const uint32_t m = spv.alloc_id();
            spv.emit_op(133 /* OpFMul */, {rt, m, l, k});
            return finish(m);
        }
        if (base == "fmod" && inst.args.size() >= 2) {  // x - y * trunc(x / y): the sign of x, = OpFRem
            const uint32_t r = spv.alloc_id();
            // OpFRem is 140; until this fix 141 (OpFMod: the sign of y) was emitted here, so fmod with operands of
            // different signs was off by y against Metal (fmod(-1.5, 1.0): -0.5 on a Mac, 0.5 here).
            spv.emit_op(140 /* OpFRem */, {rt, r, get_val(inst.args[0]), get_val(inst.args[1])});
            return finish(r);
        }
    }
    if (base == "round" && !inst.args.empty()) {
        // Metal's round() and llvm.round round halfway cases away from zero. GLSL.std.450 Round leaves the direction of
        // a half to the implementation (Mesa rounds to even), so round(x + 0.5) of a pixel centre differed by one from
        // a Mac. Spelled out: t = trunc(x); |x - t| >= 0.5 ? t + sign(x) : t. x - t is exact, so there is no error at
        // large magnitudes or just below a half. Other types fall through to the table (Round).
        const uint32_t half = float_splat(inst.explicit_type, 0.5f);
        if (half != 0) {
            uint32_t lanes = 1;
            if (inst.explicit_type < mod.types.size() && mod.types[inst.explicit_type].kind == AirType::Vector) {
                lanes = std::max(2u, mod.types[inst.explicit_type].count);
            }
            const uint32_t bt = lanes > 1 ? spv.type_vector(t_bool, lanes) : t_bool;
            const uint32_t x = get_val(inst.args[0]);
            const uint32_t t = ext(3 /* Trunc */, {x});
            const uint32_t d = spv.alloc_id();
            spv.emit_op(131 /* OpFSub */, {rt, d, x, t});
            const uint32_t ad = ext(4 /* FAbs */, {d});
            const uint32_t ge = spv.alloc_id();
            spv.emit_op(190 /* OpFOrdGreaterThanEqual */, {bt, ge, ad, half});
            const uint32_t sgn = ext(6 /* FSign */, {x});
            const uint32_t away = spv.alloc_id();
            spv.emit_op(129 /* OpFAdd */, {rt, away, t, sgn});
            const uint32_t r = spv.alloc_id();
            spv.emit_op(169 /* OpSelect */, {rt, r, ge, away, t});
            return finish(r);
        }
    }
    uint32_t bool_t = t_bool;  // i1, or a vector of it with the lanes of the result
    if (inst.explicit_type < mod.types.size() && mod.types[inst.explicit_type].kind == AirType::Vector) {
        bool_t = spv.type_vector(t_bool, std::max(2u, mod.types[inst.explicit_type].count));
    }
    auto op3 = [&](uint16_t op, uint32_t type, std::initializer_list<uint32_t> args) {
        std::vector<uint32_t> ops{type, spv.alloc_id()};
        const uint32_t res = ops[1];
        ops.insert(ops.end(), args.begin(), args.end());
        spv.emit_op(op, ops);
        return res;
    };
    if (is_llvm && (base == "minimum" || base == "maximum") && inst.args.size() >= 2) {
        // IEEE 754-2019 minimum / maximum: a NaN operand makes the result NaN (a + b is one then).
        const uint32_t a = get_val(inst.args[0]), b = get_val(inst.args[1]);
        const uint32_t m = ext(base == "minimum" ? 37 /* FMin */ : 40 /* FMax */, {a, b});
        const uint32_t na = op3(156 /* OpIsNan */, bool_t, {a});
        const uint32_t nb = op3(156 /* OpIsNan */, bool_t, {b});
        const uint32_t any = op3(166 /* OpLogicalOr */, bool_t, {na, nb});
        const uint32_t sum = op3(129 /* OpFAdd */, rt, {a, b});
        return finish(op3(169 /* OpSelect */, rt, {any, sum, m}));
    }
    if (base == "pow" && !is_fast && inst.args.size() >= 2) {
        // Precise pow is defined for a negative base: pow(-2, 3) = -8, pow(-2, 2) = 4, NaN for a non-integer exponent,
        // and pow(x, 0) = 1 for every x. GLSL.std.450 Pow leaves x < 0 and pow(0, 0) undefined (exp2(y * log2(x)): NaN).
        // powr and fast_pow promise nothing there and stay a plain Pow. With a constant y the driver folds the tests.
        const uint32_t zero = float_splat(inst.explicit_type, 0.0f), one = float_splat(inst.explicit_type, 1.0f);
        const uint32_t half = float_splat(inst.explicit_type, 0.5f);
        const uint32_t nan = float_splat(inst.explicit_type, std::numeric_limits<float>::quiet_NaN());
        if (zero != 0 && one != 0 && half != 0 && nan != 0) {
            const uint32_t x = get_val(inst.args[0]), y = get_val(inst.args[1]);
            const uint32_t ax = ext(4 /* FAbs */, {x});
            const uint32_t p = ext(26 /* Pow */, {ax, y});
            const uint32_t yt = ext(3 /* Trunc */, {y});
            const uint32_t y_int = op3(180 /* OpFOrdEqual */, bool_t, {y, yt});
            const uint32_t yh = op3(133 /* OpFMul */, rt, {y, half});
            const uint32_t yht = ext(3 /* Trunc */, {yh});
            const uint32_t y_odd = op3(182 /* OpFOrdNotEqual */, bool_t, {yh, yht});
            const uint32_t np = op3(127 /* OpFNegate */, rt, {p});
            const uint32_t sp = op3(169 /* OpSelect */, rt, {y_odd, np, p});
            const uint32_t neg_r = op3(169 /* OpSelect */, rt, {y_int, sp, nan});
            const uint32_t x_neg = op3(184 /* OpFOrdLessThan */, bool_t, {x, zero});
            const uint32_t r = op3(169 /* OpSelect */, rt, {x_neg, neg_r, p});
            const uint32_t y0 = op3(180 /* OpFOrdEqual */, bool_t, {y, zero});
            return finish(op3(169 /* OpSelect */, rt, {y0, one, r}));
        }
    }
    const Op* table = is_llvm ? kLlvm : kAir;
    const size_t n = is_llvm ? std::size(kLlvm) : std::size(kAir);
    for (size_t i = 0; i < n; ++i) {
        if (base != table[i].name || inst.args.size() < table[i].argc) continue;
        if (table[i].argc == 1) return finish(ext(table[i].glsl, {get_val(inst.args[0])}));
        if (table[i].argc == 2) return finish(ext(table[i].glsl, {get_val(inst.args[0]), get_val(inst.args[1])}));
        return finish(ext(table[i].glsl, {get_val(inst.args[0]), get_val(inst.args[1]), get_val(inst.args[2])}));
    }
    return false;
}

// llvm.lifetime., llvm.dbg., llvm.assume, llvm.experimental.noalias, llvm.donothing
bool AirLowering::call_ignored_intrinsic(const AirInst& /*inst*/, const std::string& cname) {
    if (!(cname.rfind("llvm.lifetime.", 0) == 0 || cname.rfind("llvm.dbg.", 0) == 0 ||
        cname.rfind("llvm.assume", 0) == 0 || cname.rfind("llvm.experimental.noalias", 0) == 0 ||
        cname == "llvm.donothing")) {
        return false;
    }
    // Optimizer hints without runtime semantics.
    return true;
}

// air.simdgroup.barrier, air.wg.barrier
bool AirLowering::call_barrier(const AirInst& inst, const std::string& cname) {
    if (!(cname.rfind("air.simdgroup.barrier", 0) == 0 || cname.rfind("air.wg.barrier", 0) == 0)) return false;
    // (mem_flags, scope): mem_flags bit0 = device, bit1 = threadgroup, bit2 = texture.
    uint32_t flags = 0;
    if (!inst.args.empty() && mod.values[inst.args[0]].kind == AirValue::Const) {
        flags = static_cast<uint32_t>(mod.values[inst.args[0]].u_val);
    }
    uint32_t sem = 0;
    if (flags & 1u) sem |= 0x40;   // UniformMemory (device buffers)
    if (flags & 2u) sem |= 0x100;  // WorkgroupMemory
    if (flags & 4u) sem |= 0x800;  // ImageMemory
    if (sem) sem |= 0x8;           // AcquireRelease
    bool simd = cname.rfind("air.simdgroup.barrier", 0) == 0;
    if (fn.stage == ShaderStage::Compute) {
        uint32_t exec_scope = simd ? 3u /* Subgroup */ : 2u /* Workgroup */;
        uint32_t mem_scope = (flags & 1u) ? 1u /* Device */ : exec_scope;
        if (simd) {
            // simdgroup_barrier: Metal code issues it inside per-thread loops with differing trip
            // counts (e.g. `for (i = tid; i < 216; i += 64)`), which Apple GPUs tolerate but an
            // OpControlBarrier in non-uniform control flow hangs Adreno (DEVICE_LOST). SIMD lanes
            // already execute in lockstep, so only the memory ordering is kept (OpMemoryBarrier is
            // valid anywhere).
            if (sem) spv.emit_op(225 /* OpMemoryBarrier */, {spv.const_u32(mem_scope), spv.const_u32(sem)});
        } else {
            spv.emit_op(224 /* OpControlBarrier */, {spv.const_u32(exec_scope), spv.const_u32(mem_scope), spv.const_u32(sem)});
        }
    } else if (sem) {
        spv.emit_op(225 /* OpMemoryBarrier */, {spv.const_u32(1 /* Device */), spv.const_u32(sem)});
    }
    return true;
}

// irconverter_discard
bool AirLowering::call_irconverter_discard(const AirInst& inst, const std::string& cname) {
    if (!(cname == "irconverter_discard")) return false;
    // irconverter_discard(cond): demote to helper when cond holds (see demote_fn).
    if (fn.stage == ShaderStage::Fragment && demote_fn != 0) {
        uint32_t c = spv.const_bool(true);
        if (!inst.args.empty()) {
            uint32_t a = get_val(inst.args[0]);
            uint32_t at = mod.values[inst.args[0]].spv_type ? mod.values[inst.args[0]].spv_type
                                                              : map_type(mod.values[inst.args[0]].type_id);
            if (at == t_bool) {
                c = a;
            } else {
                fail_reason = "irconverter_discard with a non-bool condition";
                return true;
            }
        }
        spv.emit_op(57 /* OpFunctionCall */, {t_void, spv.alloc_id(), demote_fn, c});
    }
    return true;
}

// air.simd_broadcast_first
bool AirLowering::call_simd_broadcast_first(const AirInst& inst, const std::string& cname) {
    if (!(cname.rfind("air.simd_broadcast_first", 0) == 0 && !inst.args.empty() && inst.val_idx != ~0u)) return false;
    // Value of the first active lane. Not an identity: "leader" code computes a value in one lane
    // only (`if (simd_is_first()) base = atomic_add(...)`) and broadcasts it, and waterfall loops
    // compare a lane's value with the broadcast one. Vertex shaders keep the identity (subgroup
    // operations are not supported there on every device).
    const uint32_t val = get_val(inst.args[0]);
    const uint32_t rt = map_type(inst.explicit_type);
    uint32_t elem_t = inst.explicit_type, lanes = 1;
    if (elem_t < mod.types.size() && mod.types[elem_t].kind == AirType::Vector && !mod.types[elem_t].elems.empty()) {
        lanes = mod.types[elem_t].count;
        elem_t = mod.types[elem_t].elems[0];
    }
    const AirType* et = elem_t < mod.types.size() ? &mod.types[elem_t] : nullptr;
    const bool is_bool = et && (et->kind == AirType::Bool || (et->kind == AirType::Int && et->bits == 1));
    const bool is_int = et && et->kind == AirType::Int && !is_bool;
    const bool is_ptr = et && et->kind == AirType::Pointer && rt == t_u64;
    const bool is_half = et && et->kind == AirType::Half;
    const bool is_f32 = et && et->kind == AirType::Float;
    uint32_t res = 0;
    if (fn.stage != ShaderStage::Vertex && var_sg_lane != 0 && (is_bool || is_int || is_ptr || is_half || is_f32)) {
        // First active lane of this lane's 32-lane SIMD-group (see var_sg_lane), loop-free.
        (void)lanes;
        if ((is_int || is_ptr) && waterfall_bf(inst)) {
            // Waterfall loop (see waterfall_bf): whole-wave first lane, wave-uniform result.
            res = sg_xfer(338 /* OpGroupNonUniformBroadcastFirst */, val, rt, inst.explicit_type, 0);
            MLR_LOGD("AIR2SPV", "%s: %s in a waterfall loop: wave-wide broadcast", fn.name.c_str(),
                     cname.c_str());
        } else {
            res = sg_read_first_of(val, rt, inst.explicit_type, sg_ballot_vec(spv.const_bool(true)));
        }
    } else {
        if (fn.stage != ShaderStage::Vertex) {
            MLR_LOGW("AIR2SPV", "%s: %s on an unsupported operand type: lane value kept (identity)",
                     fn.name.c_str(), cname.c_str());
        }
        res = val;
    }
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
    return true;
}

// air.simd_is_helper_thread
bool AirLowering::call_simd_is_helper_thread(const AirInst& inst, const std::string& cname) {
    if (!(cname == "air.simd_is_helper_thread" && inst.val_idx != ~0u)) return false;
    // Helper invocation (quad padding or demoted by a discard); compute/vertex have none.
    uint32_t h = spv.const_bool(false);
    if (fs_helper_query) {
        h = spv.alloc_id();
        spv.emit_op(5381 /* OpIsHelperInvocationEXT */, {t_bool, h});
    }
    mod.values[inst.val_idx].spv_id = h;
    mod.values[inst.val_idx].spv_type = t_bool;
    return true;
}

// air.atomic.global., air.atomic.local.
bool AirLowering::call_atomic_memory(const AirInst& inst, const std::string& cname) {
    if (!(cname.rfind("air.atomic.global.", 0) == 0 || cname.rfind("air.atomic.local.", 0) == 0) || inst.args.empty()) {
        return false;
    }
    // air.atomic.<space>.<op>.<s|u>.<type>(ptr, val, order, scope, volatile)
    // air.atomic.<space>.load.<type>(ptr, order, scope, volatile), air.atomic.<space>.store.<type>(ptr, val, order, scope,
    // volatile): atomic_load_explicit / atomic_store_explicit (UE5's Nanite culling, NodeAndClusterCull, stubs up to 0.4.6).
    std::string rest = cname.substr(cname.find('.', 11) + 1);
    std::string opn = rest.substr(0, rest.find('.'));
    if (opn == "load" || opn == "store") return atomic_load_store(inst, cname, opn == "store");
    if (inst.args.size() < 2 || inst.val_idx == ~0u) return false;
    bool is_signed = rest.find(".s.") != std::string::npos;
    uint16_t op = 0;
    if (opn == "add") op = 234;
    else if (opn == "sub") op = 235;
    else if (opn == "and") op = 240;
    else if (opn == "or") op = 241;
    else if (opn == "xor") op = 242;
    else if (opn == "xchg") op = 229;
    else if (opn == "min") op = is_signed ? 236 : 237;
    else if (opn == "max") op = is_signed ? 238 : 239;
    uint32_t pvi = inst.args[0];
    bool wg_ptr = local_ptrs.count(pvi) && local_ptrs[pvi].storage == kSpvStorageWorkgroup;
    // Float atomics (atomic<float>): only the exchange is a plain SPIR-V atomic; add / min / max need
    // VK_EXT_shader_atomic_float. The integer opcodes on a float type are invalid SPIR-V.
    const bool is_float = inst.explicit_type < mod.types.size() &&
                          (mod.types[inst.explicit_type].kind == AirType::Float ||
                           mod.types[inst.explicit_type].kind == AirType::Half);
    if (op == 0 || (local_ptrs.count(pvi) && !wg_ptr) || (is_float && op != 229)) {
        fail_reason = "Unsupported call " + cname + " (argc=" + std::to_string(inst.args.size()) + ")";
    } else {
        uint32_t rt = map_type(inst.explicit_type);
        uint32_t ptr_id = 0;
        uint32_t scope = 1 /* Device */;
        if (wg_ptr) {
            ptr_id = local_ptrs[pvi].spv_ptr;
            scope = 2 /* Workgroup */;
        } else {
            ptr_id = spv.alloc_id();
            spv.emit_op(120 /* OpConvertUToPtr */, {spv.type_pointer(kSpvStoragePhysicalStorageBuffer, rt), ptr_id,
                                                    store_addr_of(pvi)});
        }
        uint32_t val = get_val(inst.args[1]);
        if (wg_ptr) val = wg_atomic_operand(op, rt, val);
        uint32_t res = spv.alloc_id();
        spv.emit_op(op, {rt, res, ptr_id, spv.const_u32(scope), spv.const_u32(0), val});
        mod.values[inst.val_idx].spv_id = res;
        mod.values[inst.val_idx].spv_type = rt;
    }
    return true;
}

// air.atomic.<space>.load / .store of a 32-bit integer: OpAtomicLoad / OpAtomicStore, relaxed (Metal has no other order),
// on the device address (store_addr_of: an inactive thread or a bad address goes to the write sink, as for the other
// atomics) or on the threadgroup variable. 64-bit ones stay unsupported: the device is made without the int64 atomics
// features (VK_KHR_shader_atomic_int64).
bool AirLowering::atomic_load_store(const AirInst& inst, const std::string& cname, bool store) {
    if (inst.args.size() < (store ? 2u : 1u) || (!store && inst.val_idx == ~0u)) return false;
    const uint32_t pvi = inst.args[0];
    const bool local = local_ptrs.count(pvi) != 0;
    const bool wg_ptr = local && local_ptrs[pvi].storage == kSpvStorageWorkgroup;
    const uint32_t air_t = store ? (inst.args[1] < mod.values.size() ? mod.values[inst.args[1]].type_id : ~0u)
                                 : inst.explicit_type;
    const bool int_t = air_t < mod.types.size() && mod.types[air_t].kind == AirType::Int && mod.types[air_t].bits == 32;
    if (!int_t || (local && !wg_ptr)) {
        fail_reason = "Unsupported call " + cname + " (argc=" + std::to_string(inst.args.size()) + ")";
        return true;
    }
    const uint32_t rt = map_type(air_t);
    // A thread outside the grid writes no threadgroup memory (v66): the guarded store of lower_store, where it can be
    // made (relaxed order: a plain aligned 32-bit store is enough); else the atomic store below, as lower_store does.
    if (store && wg_ptr && guarded_wg_store(pvi, {}, rt, get_val(inst.args[1]))) return true;
    uint32_t ptr_id = 0;
    uint32_t scope = 1 /* Device */;
    if (wg_ptr) {
        ptr_id = local_ptrs[pvi].spv_ptr;
        scope = 2 /* Workgroup */;
    } else {
        ptr_id = spv.alloc_id();
        spv.emit_op(120 /* OpConvertUToPtr */, {spv.type_pointer(kSpvStoragePhysicalStorageBuffer, rt), ptr_id,
                                                store_addr_of(pvi)});
    }
    if (store) {
        spv.emit_op(228 /* OpAtomicStore */, {ptr_id, spv.const_u32(scope), spv.const_u32(0), get_val(inst.args[1])});
        return true;
    }
    const uint32_t res = spv.alloc_id();
    spv.emit_op(227 /* OpAtomicLoad */, {rt, res, ptr_id, spv.const_u32(scope), spv.const_u32(0)});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
    return true;
}

// air.fast_atan., air.atan., air.fast_acos., air.acos., air.fast_asin., air.asin.
bool AirLowering::call_inverse_trig(const AirInst& inst, const std::string& cname) {
    if (!((cname.rfind("air.fast_atan.", 0) == 0 || cname.rfind("air.atan.", 0) == 0 ||
        cname.rfind("air.fast_acos.", 0) == 0 || cname.rfind("air.acos.", 0) == 0 ||
        cname.rfind("air.fast_asin.", 0) == 0 || cname.rfind("air.asin.", 0) == 0) &&
        !inst.args.empty() && inst.val_idx != ~0u)) {
        return false;
    }
    uint32_t ext = cname.find("atan") != std::string::npos ? 18u : (cname.find("acos") != std::string::npos ? 17u : 16u);
    mod.values[inst.val_idx].spv_id = glsl1(inst, ext, get_val(inst.args[0]));
    mod.values[inst.val_idx].spv_type = map_type(inst.explicit_type);
    return true;
}

// air.atomic.fence
bool AirLowering::call_atomic_fence(const AirInst& /*inst*/, const std::string& cname) {
    if (!(cname == "air.atomic.fence")) return false;
    spv.emit_op(225 /* OpMemoryBarrier */, {spv.const_u32(1 /* Device */), spv.const_u32(0x8 | 0x40 | 0x100 | 0x800)});
    return true;
}

// air.fast_tan., air.tan.
bool AirLowering::call_tan(const AirInst& inst, const std::string& cname) {
    if (!((cname.rfind("air.fast_tan.", 0) == 0 || cname.rfind("air.tan.", 0) == 0) && !inst.args.empty() &&
        inst.val_idx != ~0u)) {
        return false;
    }
    mod.values[inst.val_idx].spv_id = glsl1(inst, 15 /* Tan */, get_val(inst.args[0]));
    mod.values[inst.val_idx].spv_type = map_type(inst.explicit_type);
    return true;
}

// air.reverse_bits.
bool AirLowering::call_reverse_bits(const AirInst& inst, const std::string& cname) {
    if (!(cname.rfind("air.reverse_bits.", 0) == 0 && !inst.args.empty() && inst.val_idx != ~0u)) return false;
    lower_bit_op(inst, cname, true);
    return true;
}

// popcount / reverse_bits. OpBitCount and OpBitReverse take 32-bit operands only in Vulkan (VUID-RuntimeSpirv-Base-04781):
// narrower lanes go through uint, a 64-bit one through its two words.
void AirLowering::lower_bit_op(const AirInst& inst, const std::string& cname, bool reverse) {
    const uint16_t op = reverse ? 204 /* OpBitReverse */ : 205 /* OpBitCount */;
    const uint32_t rt = map_type(inst.explicit_type);
    const uint32_t a = get_val(inst.args[0]);
    uint32_t bits = 0, lanes = 1;
    if (inst.explicit_type < mod.types.size()) {
        const AirType* t = &mod.types[inst.explicit_type];
        if (t->kind == AirType::Vector && !t->elems.empty() && t->elems[0] < mod.types.size()) {
            lanes = std::max(2u, t->count);
            t = &mod.types[t->elems[0]];
        }
        if (t->kind == AirType::Int) bits = t->bits;
    }
    auto un = [&](uint16_t opcode, uint32_t type, uint32_t v) {
        const uint32_t r = spv.alloc_id();
        spv.emit_op(opcode, {type, r, v});
        return r;
    };
    auto bin = [&](uint16_t opcode, uint32_t type, uint32_t x, uint32_t y) {
        const uint32_t r = spv.alloc_id();
        spv.emit_op(opcode, {type, r, x, y});
        return r;
    };
    uint32_t res = 0;
    if (bits == 32) {
        res = un(op, rt, a);
    } else if (bits == 16 || bits == 8) {
        const uint32_t wide_t = lanes > 1 ? spv.type_vector(t_u32, lanes) : t_u32;
        uint32_t v = un(op, wide_t, un(113 /* OpUConvert */, wide_t, a));
        if (reverse) {  // the lane's bits came out at the top of the word
            const uint32_t c = spv.const_u32(32 - bits);
            const uint32_t sh = lanes > 1 ? spv.const_composite(wide_t, std::vector<uint32_t>(lanes, c)) : c;
            v = bin(194 /* OpShiftRightLogical */, wide_t, v, sh);
        }
        res = un(113 /* OpUConvert */, rt, v);
    } else if (bits == 64 && lanes == 1 && rt == t_u64) {
        uint32_t lo = 0, hi = 0;
        split_u64(a, lo, hi);
        const uint32_t rlo = un(op, t_u32, lo), rhi = un(op, t_u32, hi);
        if (reverse) {
            const uint32_t v2 = spv.alloc_id();
            spv.emit_op(80 /* OpCompositeConstruct */, {t_v2u32, v2, rhi, rlo});
            res = un(124 /* OpBitcast */, t_u64, v2);
        } else {
            res = zext_u64(bin(128 /* OpIAdd */, t_u32, rlo, rhi));
        }
    } else {
        fail_reason = "Unsupported operand type: " + cname;
        res = spv.const_null(rt);
    }
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
}

// air.simd_or., air.simd_and., air.simd_xor., air.simd_max., air.simd_min., air.simd_sum., air.simd_any, air.simd_all
bool AirLowering::call_simd_reduce_vertex(const AirInst& inst, const std::string& cname) {
    if (!((cname.rfind("air.simd_or.", 0) == 0 || cname.rfind("air.simd_and.", 0) == 0 ||
        cname.rfind("air.simd_xor.", 0) == 0 || cname.rfind("air.simd_max.", 0) == 0 ||
        cname.rfind("air.simd_min.", 0) == 0 || cname.rfind("air.simd_sum.", 0) == 0 ||
        cname == "air.simd_any" || cname == "air.simd_all") &&
        !inst.args.empty() && inst.val_idx != ~0u && fn.stage == ShaderStage::Vertex)) {
        return false;
    }
    // Vertex stage: Adreno exposes no subgroup operations there, so every vertex invocation is
    // treated as a one-lane SIMD-group and the reduction over it is the value itself. The game's
    // vertex uses (vs:087fa3ce9f79 / vs:6b4f3350ece4) are scalarization loops,
    // `m = simd_or(own); while (m) { i = ctz(m); m &= m - 1; if (own & (1 << i)) ... }`, whose
    // result does not depend on the SIMD-group width (docs/workarounds.md section 10).
    mod.values[inst.val_idx].spv_id = get_val(inst.args[0]);
    mod.values[inst.val_idx].spv_type = map_type(inst.explicit_type);
    return true;
}

// air.simd_or., air.simd_and., air.simd_xor., air.simd_max., air.simd_min., air.simd_sum.
bool AirLowering::call_simd_reduce(const AirInst& inst, const std::string& cname) {
    if (!((cname.rfind("air.simd_or.", 0) == 0 || cname.rfind("air.simd_and.", 0) == 0 ||
        cname.rfind("air.simd_xor.", 0) == 0 || cname.rfind("air.simd_max.", 0) == 0 ||
        cname.rfind("air.simd_min.", 0) == 0 || cname.rfind("air.simd_sum.", 0) == 0) &&
        !inst.args.empty() && inst.val_idx != ~0u && fn.stage != ShaderStage::Vertex)) {
        return false;
    }
    // Subgroup reductions (fragment/compute only; Adreno lacks subgroup ops in vertex).
    bool is_f = cname.find(".f") != std::string::npos && cname.find(".u.") == std::string::npos &&
                cname.find(".s.") == std::string::npos;
    bool is_s = cname.find(".s.") != std::string::npos;
    uint16_t op = 0;
    if (cname.rfind("air.simd_or.", 0) == 0) op = 360;
    else if (cname.rfind("air.simd_and.", 0) == 0) op = 359;
    else if (cname.rfind("air.simd_xor.", 0) == 0) op = 361;
    else if (cname.rfind("air.simd_max.", 0) == 0) op = is_f ? 358 : (is_s ? 356 : 357);
    else if (cname.rfind("air.simd_min.", 0) == 0) op = is_f ? 355 : (is_s ? 353 : 354);
    else op = is_f ? 350 : 349;  // sum
    spv.add_capability(61 /* GroupNonUniform */);
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t res = spv.alloc_id();
    const uint32_t val = get_val(inst.args[0]);
    // Identity of the reduction: 32 / 64-bit integers, float and half, scalar or vector (a vector gets its
    // component's identity in every lane); 0 = none. Until 2026-12-09 only u32 and f32 scalars had one, and every other
    // type took the clustered path below even on drivers without clustered operations (Qualcomm's compiler crashes on
    // them).
    uint32_t ident = 0;
    {
        uint32_t etid = inst.explicit_type;
        uint32_t count = 1;
        if (etid < mod.types.size() && mod.types[etid].kind == AirType::Vector && !mod.types[etid].elems.empty()) {
            count = std::max(2u, mod.types[etid].count);
            etid = mod.types[etid].elems[0];
        }
        const AirType::Kind kind = etid < mod.types.size() ? mod.types[etid].kind : AirType::Void;
        const uint32_t bits = etid < mod.types.size() ? mod.types[etid].bits : 0;
        const uint32_t st = map_type(etid);
        uint32_t s = 0;  // the component's identity
        const bool zero_ident = op == 349 || op == 350 || op == 360 || op == 361 || op == 357;  // sum, or, xor, umax
        if (zero_ident && (kind == AirType::Float || kind == AirType::Half || (kind == AirType::Int && bits >= 32))) {
            s = spv.const_null(st);
        } else if (kind == AirType::Float) {
            if (op == 358) s = spv.const_f32(-std::numeric_limits<float>::infinity());
            if (op == 355) s = spv.const_f32(std::numeric_limits<float>::infinity());
        } else if (kind == AirType::Half) {
            if (op == 358) s = spv.const_f16_bits(0xFC00);  // -inf
            if (op == 355) s = spv.const_f16_bits(0x7C00);  // +inf
        } else if (kind == AirType::Int && bits == 32) {
            if (op == 359 || op == 354) s = spv.const_u32(0xFFFFFFFFu);  // and, umin
            if (op == 356) s = spv.const_u32(0x80000000u);               // smax
            if (op == 353) s = spv.const_u32(0x7FFFFFFFu);               // smin
        } else if (kind == AirType::Int && bits == 64) {
            if (op == 359 || op == 354) s = spv.const_u64(~0ULL);
            if (op == 356) s = spv.const_u64(0x8000000000000000ULL);
            if (op == 353) s = spv.const_u64(0x7FFFFFFFFFFFFFFFULL);
        }
        if (s != 0 && st != t_void) {
            ident = count == 1 ? s : spv.const_composite(rt, std::vector<uint32_t>(count, s));
        }
    }
    if (subgroup_clustered_supported() || ident == 0) {
        if (!subgroup_clustered_supported()) {
            // No identity for this type (8 / 16-bit integers): the clustered form is the only one left. Named, since
            // this is what Qualcomm's compiler crashes on.
            static std::atomic<uint32_t> s_warn{0};
            if (s_warn.fetch_add(1, std::memory_order_relaxed) < 4) {
                MLR_LOGW("AIR2SPV", "simd reduction %s: no identity for its type, emitted as a clustered reduction on a "
                         "driver without clustered subgroup operations", cname.c_str());
            }
        }
        // Reduction over the 32-lane SIMD-group (consecutive wave lanes), see var_sg_lane.
        spv.add_capability(67 /* GroupNonUniformClustered */);
        spv.emit_op(op, {rt, res, spv.const_u32(3 /* Subgroup */), 3 /* ClusteredReduce */, val,
                         spv.const_u32(32)});
    } else {
        // No clustered operations on this device (Qualcomm's driver; its compiler crashes on one):
        // the same result from two reductions over the whole 64-lane wave, each seeing the lanes of
        // one 32-lane cluster and the reduction's identity for the others, picked by the lane's own
        // cluster. Same two-cluster model as sg_cluster_read.
        spv.add_capability(63 /* GroupNonUniformArithmetic */);
        const uint32_t in0 = spv.alloc_id();
        spv.emit_op(176 /* OpULessThan */, {t_bool, in0, sg_wave_lane(), spv.const_u32(32)});
        const uint32_t m0 = spv.alloc_id(), m1 = spv.alloc_id();
        spv.emit_op(169 /* OpSelect */, {rt, m0, in0, val, ident});
        spv.emit_op(169 /* OpSelect */, {rt, m1, in0, ident, val});
        const uint32_t r0 = spv.alloc_id(), r1 = spv.alloc_id();
        spv.emit_op(op, {rt, r0, spv.const_u32(3 /* Subgroup */), 0 /* Reduce */, m0});
        spv.emit_op(op, {rt, r1, spv.const_u32(3 /* Subgroup */), 0 /* Reduce */, m1});
        spv.emit_op(169 /* OpSelect */, {rt, res, in0, r0, r1});
    }
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
    return true;
}

// air.simd_ballot.
bool AirLowering::call_simd_ballot(const AirInst& inst, const std::string& cname) {
    if (!(cname.rfind("air.simd_ballot.", 0) == 0 && !inst.args.empty() && inst.val_idx != ~0u &&
        fn.stage != ShaderStage::Vertex)) {
        return false;
    }
    // Bit i = lane i of this lane's 32-lane SIMD-group (see var_sg_lane); a 64-bit simd_vote has
    // the same 32 bits zero-extended.
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t res = sg_ballot_word(get_val(inst.args[0]));
    if (rt == t_u64) {
        uint32_t r64 = spv.alloc_id();
        spv.emit_op(113 /* OpUConvert */, {t_u64, r64, res});
        res = r64;
    } else if (rt != t_u32) {
        fail_reason = "Unsupported simd_ballot result type";
    }
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
    return true;
}

// air.ctz., llvm.cttz.
bool AirLowering::call_ctz(const AirInst& inst, const std::string& cname) {
    if (!((cname.rfind("air.ctz.", 0) == 0 || cname.rfind("llvm.cttz.", 0) == 0) && !inst.args.empty() &&
        inst.val_idx != ~0u)) {
        return false;
    }
    // FindILsb returns -1 for 0, Metal ctz returns the bit width: select it explicitly. FindILsb takes 32-bit
    // components only (Vulkan): 16-bit values go through a 32-bit copy, 64-bit ones through their two halves. Until
    // 2026-12-09 only a scalar u32 got the zero case, and 16 / 64-bit operands produced invalid SPIR-V.
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t a = get_val(inst.args[0]);
    uint32_t etid = inst.explicit_type;
    uint32_t count = 1;
    if (etid < mod.types.size() && mod.types[etid].kind == AirType::Vector && !mod.types[etid].elems.empty()) {
        count = std::max(2u, mod.types[etid].count);
        etid = mod.types[etid].elems[0];
    }
    const uint32_t bits = etid < mod.types.size() ? mod.types[etid].bits : 32;
    auto find_lsb = [&](uint32_t type, uint32_t x) {
        const uint32_t r = spv.alloc_id();
        spv.emit_op(12 /* OpExtInst */, {type, r, glsl_ext, 73 /* FindILsb */, x});
        return r;
    };
    auto equal = [&](uint32_t bool_t, uint32_t x, uint32_t y) {
        const uint32_t r = spv.alloc_id();
        spv.emit_op(170 /* OpIEqual */, {bool_t, r, x, y});
        return r;
    };
    auto select = [&](uint32_t type, uint32_t c, uint32_t x, uint32_t y) {
        const uint32_t r = spv.alloc_id();
        spv.emit_op(169 /* OpSelect */, {type, r, c, x, y});
        return r;
    };
    auto convert = [&](uint32_t type, uint32_t x) {
        const uint32_t r = spv.alloc_id();
        spv.emit_op(113 /* OpUConvert */, {type, r, x});
        return r;
    };
    uint32_t res = 0;
    // Every step is its own statement: argument evaluation order would otherwise decide the ids (the scalar u32 form
    // must stay word for word what it was: shader cache and regression baseline).
    if (rt == t_u32) {
        uint32_t lsb = spv.alloc_id();
        spv.emit_op(12 /* OpExtInst */, {rt, lsb, glsl_ext, 73 /* FindILsb */, a});
        uint32_t is0 = spv.alloc_id();
        spv.emit_op(170 /* OpIEqual */, {t_bool, is0, a, spv.const_u32(0)});
        res = spv.alloc_id();
        spv.emit_op(169 /* OpSelect */, {t_u32, res, is0, spv.const_u32(32), lsb});
    } else if (bits == 32 && count > 1) {
        const uint32_t lsb = find_lsb(rt, a);
        const uint32_t bvec = spv.type_vector(t_bool, count);
        const uint32_t zero = spv.const_null(rt);
        const uint32_t is0 = equal(bvec, a, zero);
        const uint32_t c32 = spv.const_composite(rt, std::vector<uint32_t>(count, spv.const_u32(32)));
        res = select(rt, is0, c32, lsb);
    } else if (bits == 16 && count == 1) {
        const uint32_t a32 = convert(t_u32, a);
        const uint32_t lsb = find_lsb(t_u32, a32);
        const uint32_t zero = spv.const_u32(0);
        const uint32_t is0 = equal(t_bool, a32, zero);
        const uint32_t c16 = spv.const_u32(16);
        res = convert(rt, select(t_u32, is0, c16, lsb));
    } else if (bits == 64 && count == 1) {
        const uint32_t lo = convert(t_u32, a);
        const uint32_t sh = spv.alloc_id();
        const uint32_t c32_64 = spv.const_u64(32);
        spv.emit_op(194 /* OpShiftRightLogical */, {t_u64, sh, a, c32_64});
        const uint32_t hi = convert(t_u32, sh);
        const uint32_t zero = spv.const_u32(0), c32 = spv.const_u32(32);
        const uint32_t lsb_hi = find_lsb(t_u32, hi);
        const uint32_t hi0 = equal(t_bool, hi, zero);
        const uint32_t hi_n = select(t_u32, hi0, c32, lsb_hi);
        const uint32_t hi_r = spv.alloc_id();
        spv.emit_op(128 /* OpIAdd */, {t_u32, hi_r, hi_n, c32});  // 64 when both halves are 0
        const uint32_t lsb_lo = find_lsb(t_u32, lo);
        const uint32_t lo0 = equal(t_bool, lo, zero);
        res = convert(t_u64, select(t_u32, lo0, hi_r, lsb_lo));
    } else {
        fail_reason = "Unsupported ctz operand type: " + cname;
        res = find_lsb(rt, a);
    }
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
    return true;
}

// llvm.ctpop.
bool AirLowering::call_llvm_ctpop(const AirInst& inst, const std::string& cname) {
    if (!(cname.rfind("llvm.ctpop.", 0) == 0 && !inst.args.empty() && inst.val_idx != ~0u)) return false;
    lower_bit_op(inst, cname, false);
    return true;
}

// air.simd_is_first
bool AirLowering::call_simd_is_first(const AirInst& inst, const std::string& cname) {
    if (!(cname == "air.simd_is_first" && inst.val_idx != ~0u && fn.stage != ShaderStage::Vertex &&
        var_sg_lane != 0)) {
        return false;
    }
    // Lowest active lane of the 32-lane SIMD-group.
    uint32_t res = spv.alloc_id();
    spv.emit_op(170 /* OpIEqual */, {t_bool, res, sg_wave_lane(), sg_first_lane()});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = t_bool;
    return true;
}

// llvm.abs.
bool AirLowering::call_llvm_abs(const AirInst& inst, const std::string& cname) {
    if (!(cname.rfind("llvm.abs.", 0) == 0 && !inst.args.empty() && inst.val_idx != ~0u)) return false;
    mod.values[inst.val_idx].spv_id = glsl1(inst, 5 /* SAbs */, get_val(inst.args[0]));
    mod.values[inst.val_idx].spv_type = map_type(inst.explicit_type);
    return true;
}

// air.popcount.
bool AirLowering::call_popcount(const AirInst& inst, const std::string& cname) {
    if (!(cname.rfind("air.popcount.", 0) == 0 && !inst.args.empty() && inst.val_idx != ~0u)) return false;
    lower_bit_op(inst, cname, false);
    return true;
}

// llvm.bitreverse.
bool AirLowering::call_llvm_bitreverse(const AirInst& inst, const std::string& cname) {
    if (!(cname.rfind("llvm.bitreverse.", 0) == 0 && !inst.args.empty() && inst.val_idx != ~0u)) return false;
    lower_bit_op(inst, cname, true);
    return true;
}

// air.clz.
bool AirLowering::call_clz(const AirInst& inst, const std::string& cname) {
    if (!(cname.rfind("air.clz.", 0) == 0 && !inst.args.empty() && inst.val_idx != ~0u)) return false;
    // 32-bit scalars and vectors (air.clz.v2i32 ... in Palworld's global library: 33 compute shaders fell back).
    const uint32_t rt = map_type(inst.explicit_type);
    uint32_t c31 = 0;
    if (rt == t_u32) {
        c31 = spv.const_u32(31);
    } else if (inst.explicit_type < mod.types.size()) {
        const AirType& t = mod.types[inst.explicit_type];
        if (t.kind == AirType::Vector && !t.elems.empty() && map_type(t.elems[0]) == t_u32) {
            c31 = spv.const_composite(rt, std::vector<uint32_t>(std::max(2u, t.count), spv.const_u32(31)));
        }
    }
    if (c31 == 0) return false;
    // clz(x) = 31 - FindUMsb(x); FindUMsb(0) == -1 gives clz(0) == 32 as Metal requires.
    uint32_t msb = spv.alloc_id();
    spv.emit_op(12 /* OpExtInst */, {rt, msb, glsl_ext, 75 /* FindUMsb */, get_val(inst.args[0])});
    uint32_t res = spv.alloc_id();
    spv.emit_op(130 /* OpISub */, {rt, res, c31, msb});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
    return true;
}

// air.extract_bits.u.i32 / air.extract_bits.s.i32 (value, offset, bits): OpBitFieldUExtract / SExtract, whose
// count 0 gives 0 as Metal's extract_bits does. 20 compute shaders of Palworld's global library fell back on it.
bool AirLowering::call_extract_bits(const AirInst& inst, const std::string& cname) {
    if (!(cname.rfind("air.extract_bits.", 0) == 0 && inst.args.size() >= 3 && inst.val_idx != ~0u &&
          map_type(inst.explicit_type) == t_u32)) {
        return false;
    }
    const bool is_signed = cname.rfind("air.extract_bits.s.", 0) == 0;
    uint32_t res = spv.alloc_id();
    spv.emit_op(is_signed ? 202 /* OpBitFieldSExtract */ : 203 /* OpBitFieldUExtract */,
                {t_u32, res, get_val(inst.args[0]), get_val(inst.args[1]), get_val(inst.args[2])});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = t_u32;
    return true;
}

// air.unpack.<format>.v<n>f32 / .v<n>f16 (u32) and air.pack.<format>.v<n>f32 / .v<n>f16 (vector -> u32): Metal's
// unpack_<format>_to_float / _to_half and pack_float_to_<format> / pack_half_to_<format>. unorm4x8, snorm4x8, unorm2x16
// and snorm2x16 are GLSL.std.450's (the same component order, x in the lowest bits; the same scale and clamping:
// c / 255, clamp(c / 127, -1, 1), round(clamp(c, 0, 1) * 255) ...); unorm10a2 (x, y, z 10 bits, w 2 bits) is done
// here. Metal Shader Converter's stage-in functions read normalized vertex formats with them: in 0.4.4, 20 of RoboCop's
// (UE5) vertex shaders stayed stubs on "Unsupported call air.unpack.snorm4x8.v4f32" / "air.unpack.unorm4x8.v4f32".
bool AirLowering::call_pack_unpack(const AirInst& inst, const std::string& cname) {
    const bool unpack = cname.rfind("air.unpack.", 0) == 0;
    if (!(unpack || cname.rfind("air.pack.", 0) == 0) || inst.args.empty() || inst.val_idx == ~0u) return false;
    const std::string rest = cname.substr(unpack ? 11 : 9);  // "<format>.<type>"
    const std::string fmt = rest.substr(0, rest.find('.'));
    int ext_op = -1;  // GLSL.std.450 instruction, -1: unorm10a2
    uint32_t n = 0;
    if (fmt == "unorm4x8") {
        ext_op = unpack ? 64 /* UnpackUnorm4x8 */ : 55 /* PackUnorm4x8 */;
        n = 4;
    } else if (fmt == "snorm4x8") {
        ext_op = unpack ? 63 /* UnpackSnorm4x8 */ : 54 /* PackSnorm4x8 */;
        n = 4;
    } else if (fmt == "unorm2x16") {
        ext_op = unpack ? 61 /* UnpackUnorm2x16 */ : 57 /* PackUnorm2x16 */;
        n = 2;
    } else if (fmt == "snorm2x16") {
        ext_op = unpack ? 60 /* UnpackSnorm2x16 */ : 56 /* PackSnorm2x16 */;
        n = 2;
    } else if (fmt == "unorm10a2") {
        n = 4;
    } else {
        return false;
    }
    // The float / half vector of n components (the result of an unpack, the argument of a pack): 1 float, 2 half.
    auto vec_kind = [&](uint32_t air_t) -> int {
        if (air_t >= mod.types.size()) return 0;
        const AirType& t = mod.types[air_t];
        if (t.kind != AirType::Vector || t.count != n || t.elems.empty() || t.elems[0] >= mod.types.size()) return 0;
        const AirType::Kind k = mod.types[t.elems[0]].kind;
        return k == AirType::Float ? 1 : k == AirType::Half ? 2 : 0;
    };
    const uint32_t vf32 = n == 4 ? t_v4f32 : spv.type_vector(t_f32, 2);
    const uint32_t arg_vi = inst.args[0];
    if (arg_vi >= mod.values.size()) return false;
    const auto& av = mod.values[arg_vi];
    const uint32_t arg_t = av.spv_type ? av.spv_type : map_type(av.type_id);
    auto ext = [&](uint32_t type, uint32_t op, uint32_t a) {
        const uint32_t r = spv.alloc_id();
        spv.emit_op(12 /* OpExtInst */, {type, r, glsl_ext, op, a});
        return r;
    };
    auto op2 = [&](uint32_t opcode, uint32_t type, uint32_t a, uint32_t b) {
        const uint32_t r = spv.alloc_id();
        spv.emit_op(opcode, {type, r, a, b});
        return r;
    };
    uint32_t res = 0;
    uint32_t res_t = 0;
    if (unpack) {
        const int kind = vec_kind(inst.explicit_type);
        if (kind == 0 || (arg_t != t_u32 && arg_t != t_i32)) return false;
        uint32_t w = get_val(arg_vi);
        if (arg_t == t_i32) {
            const uint32_t b = spv.alloc_id();
            spv.emit_op(124 /* OpBitcast */, {t_u32, b, w});
            w = b;
        }
        uint32_t f = 0;
        if (ext_op >= 0) {
            f = ext(vf32, static_cast<uint32_t>(ext_op), w);
        } else {
            uint32_t c[4];
            for (uint32_t i = 0; i < 4; ++i) {
                const uint32_t bits = i < 3 ? 10u : 2u;
                const uint32_t e = spv.alloc_id();
                spv.emit_op(203 /* OpBitFieldUExtract */, {t_u32, e, w, spv.const_u32(i * 10u), spv.const_u32(bits)});
                const uint32_t fl = spv.alloc_id();
                spv.emit_op(112 /* OpConvertUToF */, {t_f32, fl, e});
                c[i] = op2(136 /* OpFDiv */, t_f32, fl, spv.const_f32(static_cast<float>((1u << bits) - 1u)));
            }
            f = spv.alloc_id();
            spv.emit_op(80 /* OpCompositeConstruct */, {t_v4f32, f, c[0], c[1], c[2], c[3]});
        }
        res_t = map_type(inst.explicit_type);
        res = f;
        if (kind == 2) {
            res = spv.alloc_id();
            spv.emit_op(115 /* OpFConvert */, {res_t, res, f});
        }
    } else {
        const int kind = vec_kind(av.type_id);
        if (kind == 0 || map_type(inst.explicit_type) != t_u32) return false;
        uint32_t v = get_val(arg_vi);
        if (kind == 2) {
            const uint32_t c = spv.alloc_id();
            spv.emit_op(115 /* OpFConvert */, {vf32, c, v});
            v = c;
        }
        res_t = t_u32;
        if (ext_op >= 0) {
            res = ext(t_u32, static_cast<uint32_t>(ext_op), v);
        } else {
            for (uint32_t i = 0; i < 4; ++i) {
                const uint32_t bits = i < 3 ? 10u : 2u;
                const uint32_t x = spv.alloc_id();
                spv.emit_op(81 /* OpCompositeExtract */, {t_f32, x, v, i});
                const uint32_t cl = spv.alloc_id();
                spv.emit_op(12 /* OpExtInst */,
                            {t_f32, cl, glsl_ext, 43 /* FClamp */, x, spv.const_f32(0.0f), spv.const_f32(1.0f)});
                const uint32_t s = op2(133 /* OpFMul */, t_f32, cl, spv.const_f32(static_cast<float>((1u << bits) - 1u)));
                const uint32_t r = ext(t_f32, 1 /* Round */, s);
                const uint32_t u = spv.alloc_id();
                spv.emit_op(109 /* OpConvertFToU */, {t_u32, u, r});
                const uint32_t sh = i == 0 ? u : op2(196 /* OpShiftLeftLogical */, t_u32, u, spv.const_u32(i * 10u));
                res = i == 0 ? sh : op2(197 /* OpBitwiseOr */, t_u32, res, sh);
            }
        }
    }
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = res_t;
    return true;
}

// spvFindUMSB / spvFindSMSB<T>(x): helpers that SPIRV-Cross puts into the MSL it generates (UE's shader pipeline),
// left as calls by the Metal compiler: "select(clz(T(0)) - (clz(x) + T(1)), T(-1), x == T(0))" and the signed
// variant, i.e. GLSL FindUMsb / FindSMsb. 32 compute shaders of Palworld's global library fell back on them.
bool AirLowering::call_spv_find_msb(const AirInst& inst, const std::string& cname) {
    const bool u = cname.find("spvFindUMSB") != std::string::npos;
    const bool s = !u && cname.find("spvFindSMSB") != std::string::npos;
    if (!((u || s) && cname.rfind("_Z", 0) == 0 && inst.args.size() == 1 && inst.val_idx != ~0u)) return false;
    const uint32_t rt = map_type(inst.explicit_type);
    // 32-bit integers and their vectors.
    if (inst.explicit_type >= mod.types.size()) return false;
    const AirType* et = &mod.types[inst.explicit_type];
    if (et->kind == AirType::Vector && !et->elems.empty() && et->elems[0] < mod.types.size()) {
        et = &mod.types[et->elems[0]];
    }
    if (et->kind != AirType::Int || et->bits != 32) return false;
    uint32_t res = spv.alloc_id();
    spv.emit_op(12 /* OpExtInst */, {rt, res, glsl_ext, u ? 75u /* FindUMsb */ : 74u /* FindSMsb */,
                                     get_val(inst.args[0])});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
    return true;
}

// air.simd_prefix_exclusive_sum.{u,s}.i32 / .f32: sum over the lower active lanes of this lane's 32-lane SIMD-group.
// The wave is 64 lanes (two SIMD-groups, see var_sg_lane): each half scans its own values with the other half's lanes
// as 0, and a lane takes the scan of its own half. 10 compute shaders of Palworld's global library fell back on it.
bool AirLowering::call_simd_prefix_exclusive_sum(const AirInst& inst, const std::string& cname) {
    if (!(cname.rfind("air.simd_prefix_exclusive_sum.", 0) == 0 && !inst.args.empty() && inst.val_idx != ~0u &&
          fn.stage != ShaderStage::Vertex)) {
        return false;
    }
    const uint32_t rt = map_type(inst.explicit_type);
    if (rt != t_u32 && rt != t_f32) return false;
    const uint16_t op = rt == t_f32 ? 350 /* OpGroupNonUniformFAdd */ : 349 /* OpGroupNonUniformIAdd */;
    spv.add_capability(61 /* GroupNonUniform */);
    spv.add_capability(63 /* GroupNonUniformArithmetic */);
    const uint32_t val = get_val(inst.args[0]);
    const uint32_t zero = spv.const_null(rt);
    const uint32_t in0 = spv.alloc_id();
    spv.emit_op(176 /* OpULessThan */, {t_bool, in0, sg_wave_lane(), spv.const_u32(32)});
    const uint32_t m0 = spv.alloc_id(), m1 = spv.alloc_id();
    spv.emit_op(169 /* OpSelect */, {rt, m0, in0, val, zero});
    spv.emit_op(169 /* OpSelect */, {rt, m1, in0, zero, val});
    const uint32_t s0 = spv.alloc_id(), s1 = spv.alloc_id(), res = spv.alloc_id();
    spv.emit_op(op, {rt, s0, spv.const_u32(3 /* Subgroup */), 2 /* ExclusiveScan */, m0});
    spv.emit_op(op, {rt, s1, spv.const_u32(3 /* Subgroup */), 2 /* ExclusiveScan */, m1});
    spv.emit_op(169 /* OpSelect */, {rt, res, in0, s0, s1});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
    return true;
}

// air.simd_any, air.simd_all
bool AirLowering::call_simd_any_all(const AirInst& inst, const std::string& cname) {
    if (!((cname == "air.simd_any" || cname == "air.simd_all") && !inst.args.empty() &&
        inst.val_idx != ~0u && fn.stage != ShaderStage::Vertex && var_sg_lane != 0)) {
        return false;
    }
    // Over the 32-lane SIMD-group: any = some active lane set, all = no active lane clear.
    const bool any = cname == "air.simd_any";
    uint32_t p = get_val(inst.args[0]);
    if (!any) {
        uint32_t np = spv.alloc_id();
        spv.emit_op(168 /* OpLogicalNot */, {t_bool, np, p});
        p = np;
    }
    uint32_t w = sg_ballot_word(p);
    uint32_t res = spv.alloc_id();
    spv.emit_op(any ? 171 /* OpINotEqual */ : 170 /* OpIEqual */, {t_bool, res, w, spv.const_u32(0)});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = t_bool;
    return true;
}

// llvm.fshl.i32, llvm.fshr.i32
bool AirLowering::call_funnel_shift(const AirInst& inst, const std::string& cname) {
    if (!((cname.rfind("llvm.fshl.i32", 0) == 0 || cname.rfind("llvm.fshr.i32", 0) == 0) &&
        inst.args.size() >= 3 && inst.val_idx != ~0u)) {
        return false;
    }
    // Funnel shifts: fshl(a, b, s) = (a << s) | (b >> (32 - s)), s mod 32; s == 0 -> a.
    // (b >> 1) >> (31 - s) avoids the undefined shift by 32.
    const bool left = cname.rfind("llvm.fshl", 0) == 0;
    uint32_t a = get_val(inst.args[0]);
    uint32_t b = get_val(inst.args[1]);
    uint32_t s = spv.alloc_id();
    spv.emit_op(199 /* OpBitwiseAnd */, {t_u32, s, get_val(inst.args[2]), spv.const_u32(31)});
    uint32_t inv = spv.alloc_id();
    spv.emit_op(130 /* OpISub */, {t_u32, inv, spv.const_u32(31), s});
    uint32_t hi = spv.alloc_id(), lo = spv.alloc_id(), t1 = spv.alloc_id(), res = spv.alloc_id();
    if (left) {
        spv.emit_op(196 /* OpShiftLeftLogical */, {t_u32, hi, a, s});
        spv.emit_op(194 /* OpShiftRightLogical */, {t_u32, t1, b, spv.const_u32(1)});
        spv.emit_op(194 /* OpShiftRightLogical */, {t_u32, lo, t1, inv});
    } else {
        // fshr(a, b, s) = (b >> s) | (a << (32 - s)); s == 0 -> b.
        spv.emit_op(194 /* OpShiftRightLogical */, {t_u32, lo, b, s});
        spv.emit_op(196 /* OpShiftLeftLogical */, {t_u32, t1, a, spv.const_u32(1)});
        spv.emit_op(196 /* OpShiftLeftLogical */, {t_u32, hi, t1, inv});
    }
    spv.emit_op(197 /* OpBitwiseOr */, {t_u32, res, hi, lo});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = t_u32;
    return true;
}

// air.store.device_coherent.i32
bool AirLowering::call_store_coherent(const AirInst& inst, const std::string& cname) {
    if (!(cname.rfind("air.store.device_coherent.i32", 0) == 0 && inst.args.size() >= 2)) return false;
    // Coherent device store: a relaxed device-scope atomic store is visible to other workgroups.
    uint32_t pvi = inst.args[0], vvi = inst.args[1];
    if (!mod.values[pvi].is_physical_ptr && mod.values[vvi].is_physical_ptr) std::swap(pvi, vvi);
    uint32_t ptr_id = spv.alloc_id();
    spv.emit_op(120 /* OpConvertUToPtr */, {spv.type_pointer(kSpvStoragePhysicalStorageBuffer, t_u32), ptr_id,
                                            store_addr_of(pvi)});
    spv.emit_op(228 /* OpAtomicStore */, {ptr_id, spv.const_u32(1 /* Device */), spv.const_u32(0), get_val(vvi)});
    return true;
}

// air.load.device_coherent.i32
bool AirLowering::call_load_coherent(const AirInst& inst, const std::string& cname) {
    if (!(cname.rfind("air.load.device_coherent.i32", 0) == 0 && !inst.args.empty() && inst.val_idx != ~0u)) return false;
    uint32_t ptr_id = spv.alloc_id();
    spv.emit_op(120 /* OpConvertUToPtr */, {spv.type_pointer(kSpvStoragePhysicalStorageBuffer, t_u32), ptr_id,
                                            guard_addr(get_val(inst.args[0]))});
    uint32_t res = spv.alloc_id();
    spv.emit_op(227 /* OpAtomicLoad */, {t_u32, res, ptr_id, spv.const_u32(1 /* Device */), spv.const_u32(0)});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = t_u32;
    return true;
}

// air.simd_shuffle., air.simd_shuffle_xor., air.quad_shuffle_xor., air.simd_shuffle_up., air.simd_shuffle_down.
bool AirLowering::call_simd_shuffle(const AirInst& inst, const std::string& cname) {
    if (!((cname.rfind("air.simd_shuffle.", 0) == 0 || cname.rfind("air.simd_shuffle_xor.", 0) == 0 ||
        cname.rfind("air.quad_shuffle_xor.", 0) == 0 ||
        cname.rfind("air.simd_shuffle_up.", 0) == 0 || cname.rfind("air.simd_shuffle_down.", 0) == 0) &&
        inst.args.size() >= 2 && inst.val_idx != ~0u && fn.stage != ShaderStage::Vertex)) {
        return false;
    }
    // quad_shuffle_xor: a quad is 4 consecutive SIMD lanes, so lane ^ mask (mask < 4) is the
    // same subgroup-wide xor shuffle.
    uint16_t op = 345;  // OpGroupNonUniformShuffle
    if (cname.rfind("air.simd_shuffle_xor.", 0) == 0 || cname.rfind("air.quad_shuffle_xor.", 0) == 0) op = 346;
    else if (cname.rfind("air.simd_shuffle_up.", 0) == 0) op = 347;
    else if (cname.rfind("air.simd_shuffle_down.", 0) == 0) op = 348;
    spv.add_capability(61 /* GroupNonUniform */);
    spv.add_capability(op <= 346 ? 65 /* GroupNonUniformShuffle */ : 66 /* GroupNonUniformShuffleRelative */);
    // Lane/delta operand must be a 32-bit unsigned scalar (Metal passes ushort).
    uint32_t lane = get_val(inst.args[1]);
    uint32_t lane_t = mod.values[inst.args[1]].spv_type ? mod.values[inst.args[1]].spv_type
                                                       : map_type(mod.values[inst.args[1]].type_id);
    if (lane_t != t_u32) {
        uint32_t cv = spv.alloc_id();
        spv.emit_op(113 /* OpUConvert */, {t_u32, cv, lane});
        lane = cv;
    }
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t res = 0;
    if (var_sg_lane != 0 && op != 346) {
        // 32-lane SIMD-group (see var_sg_lane): source lane inside this lane's cluster. Metal leaves
        // a source outside the group undefined; up/down keep the own value there.
        // Turnip's shfl needs a wave-uniform lane / delta (see sg_cluster_read): forms whose source
        // is uniform per cluster avoid absolute shuffles with a per-cluster index.
        const uint32_t wl = sg_wave_lane();
        const uint32_t x = get_val(inst.args[0]);
        // simd_shuffle(x, ctz(simd_ballot(p))) (irconverter's read-first-lane) -> ballot predicate.
        auto ballot_ctz_pred = [&](uint32_t vid) -> uint32_t {
            if (lp_inst_of_val.empty()) {
                lp_inst_of_val.assign(mod.values.size(), -1);
                for (size_t ii = 0; ii < mod.insts.size(); ++ii) {
                    const uint32_t d = mod.insts[ii].val_idx;
                    if (d != ~0u && d < lp_inst_of_val.size()) lp_inst_of_val[d] = static_cast<int32_t>(ii);
                }
            }
            auto def = [&](uint32_t v) -> const AirInst* {
                return v < lp_inst_of_val.size() && lp_inst_of_val[v] >= 0
                           ? &mod.insts[static_cast<size_t>(lp_inst_of_val[v])] : nullptr;
            };
            auto callee = [&](const AirInst* di) -> std::string {
                return di && di->rec_code == 34 && di->callee_val_idx < mod.values.size()
                           ? mod.values[di->callee_val_idx].name : std::string();
            };
            const AirInst* di = def(vid);
            while (di && di->rec_code == 3 /* CAST */ && !di->args.empty()) di = def(di->args[0]);
            const std::string cz = callee(di);
            if (cz.rfind("air.ctz.", 0) != 0 && cz.rfind("llvm.cttz.", 0) != 0) return 0;
            if (di->args.empty()) return 0;
            const AirInst* bi = def(di->args[0]);
            if (callee(bi).rfind("air.simd_ballot.", 0) != 0 || bi->args.empty()) return 0;
            // The predicate is balloted again here: only the same set of active lanes gives the same mask, i.e. the
            // ballot must sit in this block (one under another branch saw other lanes). Else: the general shuffle.
            if (bi->bb_idx != inst.bb_idx) return 0;
            return get_val(bi->args[0]);
        };
        const auto& lv = mod.values[inst.args[1]];
        uint32_t pred = 0;
        if (op == 345 && lv.kind == AirValue::Const) {
            // Constant cluster lane: the same uniform lane in both clusters.
            const uint32_t c = spv.const_u32(static_cast<uint32_t>(lv.u_val) & 31u);
            res = sg_cluster_read(x, rt, inst.explicit_type, c, c);
        } else if (op == 345 && (pred = ballot_ctz_pred(inst.args[1])) != 0) {
            res = sg_read_first_of(x, rt, inst.explicit_type, sg_ballot_vec(pred));
        } else if (op == 345) {  // simd_shuffle(x, lane), lane divergent: absolute shuffle
            uint32_t src = spv.alloc_id();
            spv.emit_op(197 /* OpBitwiseOr */, {t_u32, src, sg_and(wl, ~31u), sg_and(lane, 31u)});
            res = sg_shuffle(x, rt, inst.explicit_type, src);
        } else {
            // Relative shuffle by the (normally uniform) delta, then keep the own value where the
            // source lies outside this lane's cluster (Metal: undefined; up/down keep own value).
            const uint32_t cl = sg_and(wl, 31u);
            const uint32_t moved = sg_xfer(op, x, rt, inst.explicit_type, lane);
            uint32_t inside = spv.alloc_id();
            if (op == 347) {  // up: lane - delta
                spv.emit_op(174 /* OpUGreaterThanEqual */, {t_bool, inside, cl, lane});
            } else {  // down: lane + delta
                uint32_t cd = spv.alloc_id();
                spv.emit_op(128 /* OpIAdd */, {t_u32, cd, cl, lane});
                spv.emit_op(176 /* OpULessThan */, {t_bool, inside, cd, spv.const_u32(32)});
            }
            res = spv.alloc_id();
            spv.emit_op(169 /* OpSelect */, {rt, res, inside, moved, x});
        }
    } else {
        // xor with a mask < 32 stays inside the 32-lane cluster (quad masks are 1..3). Through sg_xfer like the other
        // forms: half and 8 / 16-bit values are widened and 64-bit ones split (no shaderSubgroupExtendedTypes);
        // until 2026-12-09 this path shuffled them as they were (invalid SPIR-V for f16 / i16 / i64).
        uint32_t m = (op == 346) ? sg_and(lane, 31u) : lane;
        res = sg_xfer(op, get_val(inst.args[0]), rt, inst.explicit_type, m);
    }
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
    return true;
}

// CALL: the callee is a built-in function (the game's shaders call nothing else; ray tracing functions are
// inlined by rt_link). The first entry of kBuiltins that accepts the call lowers it.
void AirLowering::lower_call(const AirInst& inst) {
    if (inst.callee_val_idx >= mod.values.size()) return;
    const std::string& cname = mod.values[inst.callee_val_idx].name;
    for (const Builtin& b : kBuiltins) {
        if ((this->*b.lower)(inst, cname)) return;
    }
    {
        std::string sig;
        for (uint32_t a : inst.args) {
            const auto& av = mod.values[a];
            const AirType* at = av.type_id < mod.types.size() ? &mod.types[av.type_id] : nullptr;
            sig += " [k" + std::to_string(at ? static_cast<int>(at->kind) : -1) + " b" +
                   std::to_string(at ? at->bits : 0) + " n" + std::to_string(at ? at->count : 0);
            if (at && at->kind == AirType::Vector && !at->elems.empty() && at->elems[0] < mod.types.size()) {
                sig += " e" + std::to_string(static_cast<int>(mod.types[at->elems[0]].kind));
            }
            if (av.kind == AirValue::Const) sig += " c=" + std::to_string(av.u_val);
            sig += "]";
        }
        MLR_LOGD("AIR2SPV", "SIG %s ->%s", cname.c_str(), sig.c_str());
    }
    fail_reason = "Unsupported call " + cname + " (argc=" + std::to_string(inst.args.size()) + ")";
}

// SIMD-group lane variables and the discard (demote) helper.
void AirLowering::declare_subgroup_and_demote() {
    // Metal SIMD-groups are 32 lanes wide; Adreno waves are 64 or 128. Every air.simd_* / air.quad_* operation of a
    // fragment or compute shader runs on a 32-lane cluster of the wave (cluster = SubgroupLocalInvocationId >> 5,
    // lane = SubgroupLocalInvocationId & 31), and the simdgroup built-ins report that model. Without it a 32-bit
    // simd_ballot only covered lanes 0-31: the converter's read-first-lane pattern
    // `simd_shuffle(x, ctz(simd_ballot(!simd_is_helper_thread())))` (all 4273 ballots of the game) then read lane 32
    // of a wave whose first half was empty, i.e. an inactive lane (garbage per pixel on small/edge geometry).
    var_sg_lane = in_sg_lane;
    if (fn.stage != ShaderStage::Vertex) {
        bool uses_simd = false, uses_helper = false;
        for (const auto& ins : mod.insts) {
            if (ins.rec_code != 34 /* CALL */ || ins.callee_val_idx >= mod.values.size()) continue;
            const std::string& n = mod.values[ins.callee_val_idx].name;
            if (n.rfind("air.simd_", 0) == 0 || n.rfind("air.quad_", 0) == 0) uses_simd = true;
            if (n == "air.simd_is_helper_thread") uses_helper = true;
        }
        if (uses_simd && var_sg_lane == 0) {
            spv.add_capability(61 /* GroupNonUniform */);
            var_sg_lane = spv.add_variable(spv.type_pointer(kSpvStorageInput, t_u32), kSpvStorageInput);
            spv.add_decorate(var_sg_lane, kSpvDecBuiltIn, {41 /* SubgroupLocalInvocationId */});
            if (fn.stage == ShaderStage::Fragment) spv.add_decorate(var_sg_lane, 14 /* Flat */);
            iface_vars.push_back(var_sg_lane);
        }
        fs_helper_query = uses_helper && fn.stage == ShaderStage::Fragment;
    }
    if (fn.stage == ShaderStage::Fragment) {
        for (const auto& ins : mod.insts) {
            if (ins.rec_code == 34 /* CALL */ && ins.callee_val_idx < mod.values.size() &&
                (mod.values[ins.callee_val_idx].name == "irconverter_discard" ||
                 mod.values[ins.callee_val_idx].name == "air.discard_fragment")) {
                demote_fn = spv.alloc_id();
                demote_fn_t = spv.type_function(t_void, {t_bool});
                break;
            }
        }
        if (demote_fn == 0 && in_clip_emul != 0) {  // emulated clip distances demote too
            demote_fn = spv.alloc_id();
            demote_fn_t = spv.type_function(t_void, {t_bool});
        }
    }
    if (demote_fn != 0 || fs_helper_query) {
        spv.add_extension("SPV_EXT_demote_to_helper_invocation");
        spv.add_capability(5379 /* DemoteToHelperInvocationEXT */);
    }
}

}  // namespace machlator::gfx::metal::air
