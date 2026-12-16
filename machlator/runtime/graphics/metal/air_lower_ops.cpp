// Arithmetic, comparisons, casts, vector and aggregate operations.
//
// BINOP, UNOP, FREEZE, CAST, CMP2, SELECT, SHUFFLEVEC, EXTRACT / INSERT ELT / VAL.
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

void AirLowering::lower_binop(const AirInst& inst) {
    if (inst.args.size() < 2) return;
    uint32_t a = get_val(inst.args[0]);
    uint32_t b = get_val(inst.args[1]);
    uint32_t a_spv = mod.values[inst.args[0]].spv_type ? mod.values[inst.args[0]].spv_type : map_type(mod.values[inst.args[0]].type_id);
    uint32_t b_spv = mod.values[inst.args[1]].spv_type ? mod.values[inst.args[1]].spv_type : map_type(mod.values[inst.args[1]].type_id);
    auto is_bool_spv = [&](uint32_t sid) {
        return sid == t_bool || sid == spv.type_vector(t_bool, 2) ||
               sid == spv.type_vector(t_bool, 3) || sid == spv.type_vector(t_bool, 4);
    };
    if (is_bool_spv(a_spv) || is_bool_spv(b_spv)) {
        // i1 arithmetic is modulo 2: add / sub / xor = !=, mul / and = &&, or = ||. A nonzero i1 divisor
        // and an in-range i1 shift amount can only be 1 / 0, so udiv / sdiv / shl / lshr / ashr give the
        // first operand and urem / srem give false (anything else is poison in LLVM). Until cache v43
        // every operator except and / or became !=.
        uint32_t bool_rt = is_bool_spv(a_spv) ? a_spv : b_spv;
        uint16_t lop = 0;
        uint32_t res = 0;
        switch (inst.op_kind) {
            case 0: case 1: case 12: lop = 165 /* OpLogicalNotEqual */; break;  // ADD, SUB, XOR
            case 2: case 10: lop = 167 /* OpLogicalAnd */; break;               // MUL, AND
            case 11: lop = 166 /* OpLogicalOr */; break;                        // OR
            case 3: case 4: case 7: case 8: case 9:                             // UDIV SDIV SHL LSHR ASHR
                if (a_spv == bool_rt) res = a;
                break;
            case 5: case 6: res = spv.const_null(bool_rt); break;               // UREM, SREM
            default: break;
        }
        if (lop != 0) {
            res = spv.alloc_id();
            spv.emit_op(lop, {bool_rt, res, a, b});
        }
        if (res == 0) {
            fail_reason = "Unsupported binary operator " + std::to_string(inst.op_kind) + " on i1 operands";
            return;
        }
        mod.values[inst.val_idx].spv_id = res;
        mod.values[inst.val_idx].spv_type = bool_rt;
        return;
    }
    uint32_t rt = map_type(inst.explicit_type);
    bool is_fp = inst.explicit_type < mod.types.size() &&
                 (mod.types[inst.explicit_type].kind == AirType::Float ||
                  mod.types[inst.explicit_type].kind == AirType::Half ||
                  (mod.types[inst.explicit_type].kind == AirType::Vector &&
                   !mod.types[inst.explicit_type].elems.empty() &&
                   (mod.types[mod.types[inst.explicit_type].elems[0]].kind == AirType::Float ||
                    mod.types[mod.types[inst.explicit_type].elems[0]].kind == AirType::Half)));
    if (!is_fp) {
        // Same width, other signedness: a bitcast (OpUConvert between two equal widths is invalid SPIR-V). A narrower
        // operand of a signed operation (SDIV, SREM, ASHR) widens by its sign. Until 2026-12-09 every case was
        // OpUConvert.
        const bool signed_op = inst.op_kind == 4 || inst.op_kind == 6 || inst.op_kind == 9;
        const uint32_t rt_bits = spv.numeric_type_bits(rt);
        auto fit = [&](uint32_t v, uint32_t v_spv) {
            const uint32_t vb = spv.numeric_type_bits(v_spv);
            const uint16_t op = (vb != 0 && vb == rt_bits) ? 124 /* OpBitcast */
                                : signed_op               ? 114 /* OpSConvert */
                                                          : 113 /* OpUConvert */;
            uint32_t conv = spv.alloc_id();
            spv.emit_op(op, {rt, conv, v});
            return conv;
        };
        if (a_spv != rt) a = fit(a, a_spv);
        if (b_spv != rt) b = fit(b, b_spv);
    }
    uint16_t spv_op = 0;
    // LLVM BINOP codes: 0=ADD, 1=SUB, 2=MUL, 3=UDIV, 4=SDIV, 5=UREM, 6=SREM, 7=SHL, 8=LSHR, 9=ASHR, 10=AND, 11=OR, 12=XOR
    switch (inst.op_kind) {
        case 0: spv_op = is_fp ? 129 /* OpFAdd */ : 128 /* OpIAdd */; break;
        case 1: spv_op = is_fp ? 131 /* OpFSub */ : 130 /* OpISub */; break;
        case 2: spv_op = is_fp ? 133 /* OpFMul */ : 132 /* OpIMul */; break;
        case 3: spv_op = is_fp ? 136 /* OpFDiv */ : 134 /* OpUDiv */; break;
        case 4: spv_op = is_fp ? 136 /* OpFDiv */ : 135 /* OpSDiv */; break;
        case 5: spv_op = is_fp ? 140 /* OpFRem */ : 137 /* OpUMod */; break;
        case 6: spv_op = is_fp ? 140 /* OpFRem */ : 138 /* OpSRem */; break;
        case 7: spv_op = 196 /* OpShiftLeftLogical */; break;
        case 8: spv_op = 194 /* OpShiftRightLogical */; break;
        case 9: spv_op = 195 /* OpShiftRightArithmetic */; break;
        case 10: spv_op = 199 /* OpBitwiseAnd */; break;
        case 11: spv_op = 197 /* OpBitwiseOr */; break;
        case 12: spv_op = 198 /* OpBitwiseXor */; break;
        default: fail_reason = "Unsupported BINOP " + std::to_string(inst.op_kind); break;
    }
    if (spv_op) {
        if (inst.op_kind >= 7 && inst.op_kind <= 12 && is_fp) {
            // LLVM can apply bitwise ops (or/and/xor) to float bit patterns; bitcast via matching int type.
            uint32_t int_rt = t_u32;
            if (inst.explicit_type < mod.types.size()) {
                const auto& at = mod.types[inst.explicit_type];
                if (at.kind == AirType::Half) int_rt = spv.type_int(16, 0);
                else if (at.kind == AirType::Vector) {
                    uint32_t eb = (!at.elems.empty() && at.elems[0] < mod.types.size() &&
                                   mod.types[at.elems[0]].kind == AirType::Half) ? 16u : 32u;
                    int_rt = spv.type_vector(spv.type_int(eb, 0), std::max(2u, at.count));
                }
            }
            uint32_t ia = spv.alloc_id(), ib = spv.alloc_id(), ires = spv.alloc_id(), res = spv.alloc_id();
            spv.emit_op(124 /* OpBitcast */, {int_rt, ia, a});
            spv.emit_op(124 /* OpBitcast */, {int_rt, ib, b});
            spv.emit_op(spv_op, {int_rt, ires, ia, ib});
            spv.emit_op(124 /* OpBitcast */, {rt, res, ires});
            mod.values[inst.val_idx].spv_id = res;
            mod.values[inst.val_idx].spv_type = rt;
        } else {
            uint32_t res = spv.alloc_id();
            spv.emit_op(spv_op, {rt, res, a, b});
            mod.values[inst.val_idx].spv_id = res;
            mod.values[inst.val_idx].spv_type = rt;
        }
    }
}

void AirLowering::lower_unop(const AirInst& inst) {
    if (inst.args.empty()) return;
    if (inst.op_kind != 0 /* fneg */) {
        fail_reason = "Unsupported unary opcode " + std::to_string(inst.op_kind);
        return;
    }
    uint32_t a = get_val(inst.args[0]);
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t res = spv.alloc_id();
    spv.emit_op(127 /* OpFNegate */, {rt, res, a});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
}

void AirLowering::lower_freeze(const AirInst& inst) {
    if (inst.args.empty()) return;
    uint32_t fsrc = inst.args[0];
    mod.values[inst.val_idx].spv_id = get_val(fsrc);
    mod.values[inst.val_idx].spv_type = mod.values[fsrc].spv_type
                                            ? mod.values[fsrc].spv_type
                                            : map_type(inst.explicit_type);
    mod.values[inst.val_idx].is_physical_ptr = mod.values[fsrc].is_physical_ptr;
    if (mod.values[fsrc].guarded_spv_id != 0 &&
        !(struct_spill && fsrc < spill_escapes.size() && spill_escapes[fsrc] &&
          spill_def_bb[fsrc] != spill_cur_bb)) {
        copy_guard(mod.values[inst.val_idx], mod.values[fsrc]);
    }
}

void AirLowering::lower_shufflevector(const AirInst& inst) {
    if (inst.args.size() < 3) return;
    const auto& mask = mod.values[inst.args[2]];
    std::vector<uint32_t> comps;
    uint32_t n = (mask.type_id < mod.types.size()) ? mod.types[mask.type_id].count : 0;
    for (uint32_t k = 0; k < n; ++k) {
        uint32_t c = 0xFFFFFFFFu;  // undef lane
        if (mask.is_null) {
            c = 0;
        } else if (!mask.data_words.empty() && k < mask.data_words.size()) {
            c = static_cast<uint32_t>(mask.data_words[k]);
        } else if (!mask.elems.empty() && k < mask.elems.size() && mask.elems[k] < mod.values.size()) {
            const auto& ev = mod.values[mask.elems[k]];
            if (!ev.is_undef) c = static_cast<uint32_t>(ev.u_val);
        }
        comps.push_back(c);
    }
    if (comps.empty() || mask.kind != AirValue::Const) {
        fail_reason = "Unsupported shufflevector mask";
        return;
    }
    // A <1 x T> result is a 2-component vector in SPIR-V (map_type: vectors have at least 2 lanes), so the shuffle needs
    // as many components: the extra one is undefined (0xFFFFFFFF) and never read.
    while (comps.size() < 2) comps.push_back(0xFFFFFFFFu);
    {
        // The same for <1 x T> inputs: LLVM numbers the second input's lanes from 1, SPIR-V from 2.
        const uint32_t in_t = mod.values[inst.args[0]].type_id;
        if (in_t < mod.types.size() && mod.types[in_t].kind == AirType::Vector && mod.types[in_t].count == 1) {
            for (uint32_t& c : comps) {
                if (c != 0xFFFFFFFFu && c >= 1) c += 1;
            }
        }
    }
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t res = spv.alloc_id();
    std::vector<uint32_t> ops_sh{rt, res, get_val(inst.args[0]), get_val(inst.args[1])};
    ops_sh.insert(ops_sh.end(), comps.begin(), comps.end());
    spv.emit_op(79 /* OpVectorShuffle */, ops_sh);
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
}

void AirLowering::lower_cast(const AirInst& inst) {
    if (inst.args.empty()) return;
    uint32_t src_vi = inst.args[0];
    uint32_t a = get_val(src_vi);
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t src_spv = mod.values[src_vi].spv_type ? mod.values[src_vi].spv_type : map_type(mod.values[src_vi].type_id);
    uint32_t res = a;
    // Lane count and lane width of an AIR scalar / vector type (bits 0 when unknown).
    auto lanes_bits = [&](uint32_t air_t, uint32_t& lanes, uint32_t& bits) {
        lanes = 1;
        bits = 0;
        if (air_t >= mod.types.size()) return;
        const AirType& t = mod.types[air_t];
        if (t.kind == AirType::Vector && !t.elems.empty() && t.elems[0] < mod.types.size()) {
            lanes = t.count;
            bits = mod.types[t.elems[0]].bits;
        } else {
            bits = t.bits;
        }
    };
    // Integer constant `v` of SPIR-V type `ty` (lanes x bits), splat for vectors.
    auto int_splat = [&](uint32_t ty, uint32_t lanes, uint32_t bits, uint64_t v) -> uint32_t {
        const uint32_t s = bits == 64 ? spv.const_u64(v)
                           : bits == 16 ? spv.const_u16(static_cast<uint16_t>(v))
                           : bits == 8 ? spv.const_u8(static_cast<uint8_t>(v))
                                       : spv.const_u32(static_cast<uint32_t>(v));
        return lanes > 1 ? spv.const_composite(ty, std::vector<uint32_t>(lanes, s)) : s;
    };
    uint32_t dst_lanes = 1, dst_bits = 0;
    lanes_bits(inst.explicit_type, dst_lanes, dst_bits);
    // LLVM CAST codes: 0=TRUNC, 1=ZEXT, 2=SEXT, 3=FPTOUI, 4=FPTOSI, 5=UITOFP, 6=SITOFP, 7=FPTRUNC, 8=FPEXT, 9=PTRTOINT, 10=INTTOPTR, 11=BITCAST
    switch (inst.op_kind) {
        case 0: /* TRUNC */ {
            if (dst_bits == 1) {
                // trunc to i1 / <N x i1> keeps bit 0: (x & 1) != 0. Until cache v43 it was x != 0, and a
                // vector truncation was an (invalid) OpUConvert to bool.
                if (src_spv != rt) {
                    uint32_t src_lanes = 1, src_bits = 0;
                    lanes_bits(mod.values[src_vi].type_id, src_lanes, src_bits);
                    if (src_bits < 2 || src_bits > 64 || src_lanes != dst_lanes) {
                        fail_reason = "Unsupported truncation to i1 (source " + std::to_string(src_lanes) +
                                      " x " + std::to_string(src_bits) + " bits)";
                        break;
                    }
                    const uint32_t low = spv.alloc_id();
                    spv.emit_op(199 /* OpBitwiseAnd */,
                                {src_spv, low, a, int_splat(src_spv, src_lanes, src_bits, 1)});
                    res = spv.alloc_id();
                    spv.emit_op(171 /* OpINotEqual */, {rt, res, low, spv.const_null(src_spv)});
                }
            } else if (src_spv != rt) {
                res = spv.alloc_id();
                spv.emit_op(113 /* OpUConvert */, {rt, res, a});
            }
            break;
        }
        case 1: /* ZEXT */ {
            uint32_t src_t = mod.values[src_vi].type_id;
            bool is_bool_src = (src_spv == t_bool) ||
                               (src_t < mod.types.size() && (mod.types[src_t].kind == AirType::Bool || mod.types[src_t].bits == 1)) || air_is_bool(src_t);
            if (is_bool_src) {
                if (rt != src_spv) {
                    // Lane-wise for <N x i1> (until cache v43 the constants were scalars there).
                    res = spv.alloc_id();
                    uint32_t c1 = int_splat(rt, dst_lanes, dst_bits, 1);
                    uint32_t c0 = spv.const_null(rt);
                    spv.emit_op(169 /* OpSelect */, {rt, res, a, c1, c0});
                }
            } else if (src_spv != rt) {
                res = spv.alloc_id();
                spv.emit_op(113 /* OpUConvert */, {rt, res, a});
            }
            break;
        }
        case 2: /* SEXT */ {
            uint32_t src_t = mod.values[src_vi].type_id;
            bool is_bool_src = (src_spv == t_bool) ||
                               (src_t < mod.types.size() && (mod.types[src_t].kind == AirType::Bool || mod.types[src_t].bits == 1)) || air_is_bool(src_t);
            if (is_bool_src) {
                if (rt != src_spv) {
                    res = spv.alloc_id();
                    uint32_t cm1 = int_splat(rt, dst_lanes, dst_bits, ~0ULL);
                    uint32_t c0 = spv.const_null(rt);
                    spv.emit_op(169 /* OpSelect */, {rt, res, a, cm1, c0});
                }
            } else if (src_spv != rt) {
                res = spv.alloc_id();
                spv.emit_op(114 /* OpSConvert */, {rt, res, a});
            }
            break;
        }
        case 3: res = spv.alloc_id(); spv.emit_op(109 /* OpConvertFToU */, {rt, res, a}); break;
        case 4: res = spv.alloc_id(); spv.emit_op(110 /* OpConvertFToS */, {rt, res, a}); break;
        case 5: /* UITOFP */
        case 6: /* SITOFP */ {
            uint32_t src_t = mod.values[src_vi].type_id;
            bool is_bool_src = (src_spv == t_bool) ||
                               (src_t < mod.types.size() && (mod.types[src_t].kind == AirType::Bool || mod.types[src_t].bits == 1)) || air_is_bool(src_t);
            if (is_bool_src) {
                res = spv.alloc_id();
                uint32_t c_true = (inst.op_kind == 6) ? spv.const_f32(-1.0f) : spv.const_f32(1.0f);
                uint32_t c_false = spv.const_f32(0.0f);
                if (dst_lanes > 1) {
                    // <N x i1> -> <N x float/half>: lane-wise constants (natively compiled MSL, Lies of P).
                    c_true = float_splat(inst.explicit_type, inst.op_kind == 6 ? -1.0f : 1.0f);
                    c_false = float_splat(inst.explicit_type, 0.0f);
                    if (c_true == 0 || c_false == 0) {
                        fail_reason = "Unsupported bool vector to float conversion";
                        break;
                    }
                } else if (rt != t_f32 && inst.explicit_type < mod.types.size() && mod.types[inst.explicit_type].kind == AirType::Half) {
                    uint32_t ht = spv.alloc_id(), hf = spv.alloc_id();
                    spv.emit_op(115 /* OpFConvert */, {rt, ht, c_true});
                    spv.emit_op(115 /* OpFConvert */, {rt, hf, c_false});
                    c_true = ht;
                    c_false = hf;
                }
                spv.emit_op(169 /* OpSelect */, {rt, res, a, c_true, c_false});
            } else {
                res = spv.alloc_id();
                spv.emit_op(inst.op_kind == 5 ? 112 /* OpConvertUToF */ : 111 /* OpConvertSToF */, {rt, res, a});
            }
            break;
        }
        case 7:
        case 8:
            if (src_spv != rt) {
                res = spv.alloc_id();
                spv.emit_op(115 /* OpFConvert */, {rt, res, a});
            }
            break;
        case 9: /* PTRTOINT */
            if (src_spv != rt) {
                res = spv.alloc_id();
                spv.emit_op(113 /* OpUConvert */, {rt, res, a});
            }
            break;
        case 10: /* INTTOPTR */
            mod.values[inst.val_idx].is_physical_ptr = true;
            res = ensure_u64(a, mod.values[src_vi].type_id);
            rt = t_u64;
            break;
        case 11: /* BITCAST */ {
            if (multi_ptrs.count(src_vi)) {
                multi_ptrs[inst.val_idx] = multi_ptrs[src_vi];
                res = a;
                rt = t_u32;
            } else if (local_ptrs.count(src_vi)) {
                local_ptrs[inst.val_idx] = local_ptrs[src_vi];
                if (local_paths.count(src_vi)) local_paths[inst.val_idx] = local_paths[src_vi];
                res = local_ptrs[src_vi].spv_ptr;
            } else if (mod.values[src_vi].is_physical_ptr ||
                       (inst.explicit_type < mod.types.size() && mod.types[inst.explicit_type].kind == AirType::Pointer)) {
                mod.values[inst.val_idx].is_physical_ptr = true;
                if (mod.values[src_vi].guarded_spv_id != 0 &&
                    !(struct_spill && src_vi < spill_escapes.size() && spill_escapes[src_vi] &&
                      spill_def_bb[src_vi] != spill_cur_bb)) {
                    copy_guard(mod.values[inst.val_idx], mod.values[src_vi]);
                }
                res = a;
            } else if (uint32_t sl = 1, sb = 0;
                       rt != src_spv && !split_by_bitcast && src_spv == t_u64 && dst_lanes == 2 && dst_bits == 32 &&
                       (lanes_bits(mod.values[src_vi].type_id, sl, sb), sl == 1 && sb == 64)) {
                // i64 -> <2 x i32> / <2 x float> where the driver self-test found OpBitcast u64 -> uvec2 wrong
                // (Qualcomm: the low word keeps 16 bits): the two words by split_u64's convert + shift.
                uint32_t lo = 0, hi = 0;
                split_u64(a, lo, hi);
                const uint32_t v2 = spv.alloc_id();
                spv.emit_op(80 /* OpCompositeConstruct */, {t_v2u32, v2, lo, hi});
                res = v2;
                if (rt != t_v2u32) {
                    res = spv.alloc_id();
                    spv.emit_op(124 /* OpBitcast */, {rt, res, v2});
                }
            } else if (rt != src_spv) {
                res = spv.alloc_id();
                spv.emit_op(124 /* OpBitcast */, {rt, res, a});
            }
            break;
        }
        default: break;
    }
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
}

void AirLowering::lower_cmp(const AirInst& inst) {
    if (inst.args.size() < 2) return;
    uint32_t a = get_val(inst.args[0]);
    uint32_t b = get_val(inst.args[1]);
    uint32_t op_t = inst.explicit_type;
    uint32_t rt = t_bool;
    if (op_t < mod.types.size() && mod.types[op_t].kind == AirType::Vector) {
        rt = spv.type_vector(t_bool, std::max(2u, mod.types[op_t].count));
    }
    auto cmp_op = [&](uint16_t opcode, std::initializer_list<uint32_t> operands) {
        const uint32_t r = spv.alloc_id();
        std::vector<uint32_t> w{rt, r};
        w.insert(w.end(), operands.begin(), operands.end());
        spv.emit_op(opcode, w);
        return r;
    };
    const uint32_t a_spv = mod.values[inst.args[0]].spv_type
                               ? mod.values[inst.args[0]].spv_type
                               : map_type(mod.values[inst.args[0]].type_id);
    uint32_t res = 0;
    // LLVM CmpInst::Predicate: 0..15 FCMP, 32..41 ICMP
    const uint32_t pred = inst.op_kind;
    if (a_spv == rt) {
        // icmp on i1 / <N x i1> (SPIR-V bool): OpIEqual / OpINotEqual take integers only. LLVM turns the
        // ordered predicates on i1 into logic, so only eq / ne are expected here.
        if (pred == 32 /* ICMP_EQ */) {
            res = cmp_op(164 /* OpLogicalEqual */, {a, b});
        } else if (pred == 33 /* ICMP_NE */) {
            res = cmp_op(165 /* OpLogicalNotEqual */, {a, b});
        } else {
            fail_reason = "Unsupported compare predicate " + std::to_string(pred) + " on i1 operands";
            return;
        }
    } else {
        uint16_t spv_op = 0;
        switch (pred) {
            case 1: spv_op = 180; break;  // FCMP_OEQ
            case 2: spv_op = 186; break;  // FCMP_OGT
            case 3: spv_op = 190; break;  // FCMP_OGE
            case 4: spv_op = 184; break;  // FCMP_OLT
            case 5: spv_op = 188; break;  // FCMP_OLE
            case 6: spv_op = 182; break;  // FCMP_ONE
            case 9: spv_op = 181; break;  // FCMP_UEQ
            case 10: spv_op = 187; break; // FCMP_UGT
            case 11: spv_op = 191; break; // FCMP_UGE
            case 12: spv_op = 185; break; // FCMP_ULT
            case 13: spv_op = 189; break; // FCMP_ULE
            case 14: spv_op = 183; break; // FCMP_UNE
            case 32: spv_op = 170; break; // ICMP_EQ
            case 33: spv_op = 171; break; // ICMP_NE
            case 34: spv_op = 172; break; // ICMP_UGT
            case 35: spv_op = 174; break; // ICMP_UGE
            case 36: spv_op = 176; break; // ICMP_ULT
            case 37: spv_op = 178; break; // ICMP_ULE
            case 38: spv_op = 173; break; // ICMP_SGT
            case 39: spv_op = 175; break; // ICMP_SGE
            case 40: spv_op = 177; break; // ICMP_SLT
            case 41: spv_op = 179; break; // ICMP_SLE
            default: break;
        }
        if (spv_op != 0) {
            res = cmp_op(spv_op, {a, b});
        } else if (pred == 0 /* FCMP_FALSE */ || pred == 15 /* FCMP_TRUE */) {
            const uint32_t c = spv.const_bool(pred == 15);
            res = rt == t_bool ? c
                               : spv.const_composite(rt, std::vector<uint32_t>(
                                                             std::max(2u, mod.types[op_t].count), c));
        } else if (pred == 7 /* FCMP_ORD */ || pred == 8 /* FCMP_UNO */) {
            // OpOrdered / OpUnordered need the Kernel capability: spelled out with OpIsNan.
            const uint32_t any_nan =
                cmp_op(166 /* OpLogicalOr */, {cmp_op(156 /* OpIsNan */, {a}), cmp_op(156, {b})});
            res = pred == 8 ? any_nan : cmp_op(168 /* OpLogicalNot */, {any_nan});
        } else {
            // Until cache v43 any other predicate became OpIEqual (invalid on floats).
            fail_reason = "Unsupported compare predicate " + std::to_string(pred);
            return;
        }
    }
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
}

void AirLowering::lower_select(const AirInst& inst) {
    if (inst.args.size() < 3) return;
    if (local_ptrs.count(inst.args[0]) || local_ptrs.count(inst.args[1])) {
        // select of two local pointers -> selected root + selected indices.
        MultiLocalPtr m;
        std::vector<uint32_t> cand;
        const std::string why = multi_shape({inst.args[0], inst.args[1]}, m, cand);
        const uint32_t cond = get_val(inst.args[2]);
        if (!why.empty() || spv.result_type_of(cond) != t_bool) {
            fail_reason = "Select of local pointers: " + (why.empty() ? std::string("non-scalar condition") : why);
            return;
        }
        if (m.roots.size() > 1) {
            m.sel = spv.alloc_id();
            spv.emit_op(169 /* OpSelect */,
                        {t_u32, m.sel, cond, spv.const_u32(cand[0]), spv.const_u32(cand[1])});
        }
        const auto& pa = local_paths[inst.args[0]].idxs;
        const auto& pb = local_paths[inst.args[1]].idxs;
        for (size_t j = 0; j < m.idx_types.size(); ++j) {
            if (pa[j] == pb[j]) {
                m.idxs.push_back(pa[j]);
                continue;
            }
            const uint32_t s = spv.alloc_id();
            spv.emit_op(169 /* OpSelect */, {m.idx_types[j], s, cond, pa[j], pb[j]});
            m.idxs.push_back(s);
        }
        mod.values[inst.val_idx].spv_id = m.sel ? m.sel : spv.const_u32(0);
        mod.values[inst.val_idx].spv_type = t_u32;
        multi_ptrs[inst.val_idx] = std::move(m);
        return;
    }
    uint32_t tv = get_val(inst.args[0]);
    uint32_t fv = get_val(inst.args[1]);
    uint32_t cond = get_val(inst.args[2]);
    uint32_t rt = map_type(inst.explicit_type);
    // The record has no type of its own: it is the true value's, and a getelementptr's value carries its source
    // element type, not the pointer. `select i1 %c, ptr %gep_a, ptr %gep_b` then asked for a struct result over two
    // u64 addresses, invalid SPIR-V that Turnip's spirv_to_nir rejects and then crashes on (Palworld 0.1.69, global
    // cs Main_00002259_2b38a763, log 184638). Both operands already lowered to one type: that is the result's.
    // A constant has no result type in the builder (it lives outside the function), so its lowered type is taken from
    // the value: `select i1 %in_range, ptr %gep, ptr inttoptr (i64 1024)` (Metal shader converter's bounds-checked
    // address) gave OpSelect %uint over two u64 operands, and Turnip crashed compiling it (MemcpyCS, RoboCop 0.3.99).
    auto lowered_type = [&](uint32_t vid, uint32_t id) {
        uint32_t t = spv.result_type_of(id);
        if (t == 0 && vid < mod.values.size()) t = mod.values[vid].spv_type;
        return t;
    };
    const uint32_t tt = lowered_type(inst.args[0], tv);
    const uint32_t ft = lowered_type(inst.args[1], fv);
    if (tt != 0 && tt == ft) {
        rt = tt;
    } else if (tt != ft && (tt == 0 || ft == 0)) {
        rt = tt != 0 ? tt : ft;  // the other operand's type is unknown: the known one is the best guess
    }
    uint32_t res = spv.alloc_id();
    spv.emit_op(169 /* OpSelect */, {rt, res, cond, tv, fv});
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
}

void AirLowering::lower_extractelement(const AirInst& inst) {
    if (inst.args.size() < 2) return;
    uint32_t vec = get_val(inst.args[0]);
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t res = spv.alloc_id();
    const auto& iv = mod.values[inst.args[1]];
    if (iv.kind == AirValue::Const) {
        spv.emit_op(81 /* OpCompositeExtract */, {rt, res, vec, static_cast<uint32_t>(iv.u_val)});
    } else {
        spv.emit_op(77 /* OpVectorExtractDynamic */, {rt, res, vec, get_val(inst.args[1])});
    }
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
}

void AirLowering::lower_insertelement(const AirInst& inst) {
    if (inst.args.size() < 3) return;
    uint32_t vec = get_val(inst.args[0]);
    uint32_t elt = get_val(inst.args[1]);
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t res = spv.alloc_id();
    const auto& iv = mod.values[inst.args[2]];
    if (iv.kind == AirValue::Const) {
        spv.emit_op(82 /* OpCompositeInsert */, {rt, res, elt, vec, static_cast<uint32_t>(iv.u_val)});
    } else {
        spv.emit_op(78 /* OpVectorInsertDynamic */, {rt, res, vec, elt, get_val(inst.args[2])});
    }
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
}

void AirLowering::lower_extractvalue(const AirInst& inst) {
    if (inst.args.empty()) return;
    uint32_t agg = get_val(inst.args[0]);
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t res = spv.alloc_id();
    std::vector<uint32_t> w{rt, res, agg};
    w.insert(w.end(), inst.indices.begin(), inst.indices.end());
    spv.emit_op(81 /* OpCompositeExtract */, w);
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
}

void AirLowering::lower_insertvalue(const AirInst& inst) {
    if (inst.args.size() < 2) return;
    uint32_t agg_vi = inst.args[0];
    uint32_t val_vi = inst.args[1];
    auto is_comp = [&](uint32_t tid) {
        return tid < mod.types.size() &&
               (mod.types[tid].kind == AirType::Struct ||
                mod.types[tid].kind == AirType::Array ||
                mod.types[tid].kind == AirType::Vector);
    };
    if (!is_comp(mod.values[agg_vi].type_id) && is_comp(mod.values[val_vi].type_id)) {
        std::swap(agg_vi, val_vi);
    }
    if (!is_comp(mod.values[agg_vi].type_id)) {
        fail_reason = "Invalid INSERTVAL aggregate";
        return;
    }
    uint32_t agg = get_val(agg_vi);
    uint32_t val = get_val(val_vi);
    uint32_t rt = map_type(mod.values[agg_vi].type_id);
    uint32_t res = spv.alloc_id();
    std::vector<uint32_t> w{rt, res, val, agg};
    w.insert(w.end(), inst.indices.begin(), inst.indices.end());
    spv.emit_op(82 /* OpCompositeInsert */, w);
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
    mod.values[inst.val_idx].type_id = mod.values[agg_vi].type_id;
}

}  // namespace machlator::gfx::metal::air
