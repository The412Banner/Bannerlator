// Control flow.
//
// Block-order structure (selection / loop merges), the structurizer plan (air_cfg_struct.hpp) and its
// execution, spilled values, the emission sequence, BR / PHI / SWITCH / UNREACHABLE.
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

uint32_t AirLowering::new_entry_var(uint32_t ty) {
    uint32_t id = spv.alloc_id();
    uint32_t pty = spv.type_pointer(kSpvStorageFunction, ty);
    entry_var_words.push_back((4u << 16) | 59u /* OpVariable */);
    entry_var_words.push_back(pty);
    entry_var_words.push_back(id);
    entry_var_words.push_back(kSpvStorageFunction);
    return id;
}

uint32_t AirLowering::struct_brk_var() {
    if (struct_brk == 0) {
        struct_brk = spv.alloc_id();
        entry_var_words.push_back((5u << 16) | 59u /* OpVariable */);
        entry_var_words.push_back(spv.type_pointer(kSpvStorageFunction, t_u32));
        entry_var_words.push_back(struct_brk);
        entry_var_words.push_back(kSpvStorageFunction);
        entry_var_words.push_back(spv.const_u32(0));
    }
    return struct_brk;
}

void AirLowering::struct_br_to(uint32_t target, bool to_loop, bool flag_set) {
    if (!to_loop && sctx.size() >= 2 &&
        (sctx.back().kind == cfg::Op::IfBegin || sctx.back().kind == cfg::Op::SwitchBegin) && sctx.back().sel) {
        const SCtx& S = sctx[sctx.size() - 2];
        if (S.node == target) {
            // The plan only marks blocks whose every branch to y is at this level; a re-dispatched break
            // (flag_set) sits in a selection of its own and could not leave it to y.
            if (flag_set && fail_reason.empty()) fail_reason = "Structured CFG: selection merge reached from a dispatch";
            spv.emit_op(249 /* OpBranch */, {S.merge});
            block_terminated = true;
            return;
        }
    }
    SCtx* L = nullptr;
    for (auto it = sctx.rbegin(); it != sctx.rend(); ++it) {
        if (it->sel) continue;
        if (it->kind == cfg::Op::BlockBegin || it->kind == cfg::Op::LoopBegin) {
            L = &*it;
            break;
        }
    }
    if (L == nullptr) {
        if (fail_reason.empty()) fail_reason = "Structured CFG: branch outside every construct";
        spv.emit_op(255 /* OpUnreachable */, {});
        block_terminated = true;
        return;
    }
    const bool direct = to_loop ? (L->kind == cfg::Op::LoopBegin && L->node == target)
                                : (L->kind == cfg::Op::BlockBegin && L->node == target);
    const bool fall_break = !to_loop && L->kind == cfg::Op::LoopBegin && L->fall == target;
    if (direct || fall_break) {
        if (flag_set) spv.emit_op(62 /* OpStore */, {struct_brk_var(), spv.const_u32(0)});
        spv.emit_op(249 /* OpBranch */, {(direct && to_loop) ? L->cont : L->merge});
    } else {
        const uint32_t id = to_loop ? mod.num_bbs + 1 + target : target + 1;
        if (!flag_set) spv.emit_op(62 /* OpStore */, {struct_brk_var(), spv.const_u32(id)});
        if (std::find(L->pending.begin(), L->pending.end(), id) == L->pending.end()) L->pending.push_back(id);
        spv.emit_op(249 /* OpBranch */, {L->merge});
    }
    block_terminated = true;
}

void AirLowering::struct_close_loop() {
    SCtx c = std::move(sctx.back());
    if (!block_terminated) spv.emit_op(249 /* OpBranch */, {c.merge});
    spv.add_label_id(c.cont);
    spv.emit_op(249 /* OpBranch */, {c.hdr});
    sctx.pop_back();
    spv.add_label_id(c.merge);
    block_terminated = false;
    for (uint32_t id : c.pending) {
        uint32_t cur = spv.alloc_id();
        spv.emit_op(61 /* OpLoad */, {t_u32, cur, struct_brk_var()});
        uint32_t eq = spv.alloc_id();
        spv.emit_op(170 /* OpIEqual */, {t_bool, eq, cur, spv.const_u32(id)});
        uint32_t hit = spv.alloc_id(), next = spv.alloc_id();
        spv.emit_op(247 /* OpSelectionMerge */, {next, 0});
        spv.emit_op(250 /* OpBranchConditional */, {eq, hit, next});
        spv.add_label_id(hit);
        block_terminated = false;
        if (id > mod.num_bbs) struct_br_to(id - mod.num_bbs - 1, true, true);
        else struct_br_to(id - 1, false, true);
        spv.add_label_id(next);
        block_terminated = false;
    }
}

void AirLowering::struct_exec(const cfg::PlanItem& it) {
    using cfg::Op;
    // These read values of block it.a (phi incomings, branch condition / selector) at a point its code
    // dominates; a block of only a terminator emits no instruction that would have set spill_cur_bb.
    if (it.op == Op::StorePhis || it.op == Op::IfBegin || it.op == Op::SwitchBegin) spill_cur_bb = it.a;
    switch (it.op) {
        case Op::Code:
            break;  // expanded into instructions when the emission sequence is built
        case Op::BlockBegin:
            if (it.sel) {
                SCtx c;
                c.kind = Op::BlockBegin;
                c.node = it.a;
                c.fall = it.a;
                c.sel = true;
                c.merge = spv.alloc_id();
                if (block_terminated) {  // the code below needs a block (unreachable here)
                    spv.add_label_id(spv.alloc_id());
                    block_terminated = false;
                }
                sctx.push_back(std::move(c));
                break;
            }
            [[fallthrough]];
        case Op::LoopBegin: {
            SCtx c;
            c.kind = it.op;
            c.node = it.a;
            c.fall = it.op == Op::LoopBegin ? it.fall : it.a;
            c.hdr = spv.alloc_id();
            c.merge = spv.alloc_id();
            c.cont = spv.alloc_id();
            uint32_t body = spv.alloc_id();
            if (!block_terminated) spv.emit_op(249 /* OpBranch */, {c.hdr});
            spv.add_label_id(c.hdr);
            spv.emit_op(246 /* OpLoopMerge */, {c.merge, c.cont, 0});
            spv.emit_op(249 /* OpBranch */, {body});
            spv.add_label_id(body);
            block_terminated = false;
            sctx.push_back(std::move(c));
            break;
        }
        case Op::BlockEnd:
        case Op::LoopEnd:
            if (sctx.empty() || (sctx.back().kind != Op::BlockBegin && sctx.back().kind != Op::LoopBegin)) {
                fail_reason = "Structured CFG: unbalanced construct";
                break;
            }
            if (sctx.back().sel) {
                if (!block_terminated) spv.emit_op(249 /* OpBranch */, {sctx.back().merge});
                spv.add_label_id(sctx.back().merge);
                block_terminated = false;
                sctx.pop_back();
                break;
            }
            struct_close_loop();
            break;
        case Op::StorePhis: {
            if (it.b >= struct_phis_of_bb.size()) break;
            std::vector<std::pair<uint32_t, uint32_t>> stores;  // var, value
            for (uint32_t pi : struct_phis_of_bb[it.b]) {
                const AirInst& phi = mod.insts[pi];
                if (same_ptr_phis.count(phi.val_idx)) continue;  // lowered as its one pointer in its own block
                if (auto lit = struct_local_phis.find(phi.val_idx); lit != struct_local_phis.end()) {
                    // Phi of local pointers: store this edge's candidate index and access-chain indices.
                    StructLocalPhi& sp = lit->second;
                    size_t ii = 0;
                    while (ii < phi.phi_incoming.size() && phi.phi_incoming[ii].second != it.a) ++ii;
                    // A relocated plan reloads spilled values per block, so the access-chain indices of an incoming
                    // pointer are only known valid here when that pointer is a constant expression or is computed
                    // in this edge's own block (Global cs Main_000045d4, CACAO: a pointer into a constant table
                    // selected in a loop; cache v59).
                    bool edge_local = false;
                    if (ii < phi.phi_incoming.size() && phi.phi_incoming[ii].first >= 0) {
                        const uint32_t iv = static_cast<uint32_t>(phi.phi_incoming[ii].first);
                        static_local_root(iv, 0);  // fills lp_inst_of_val
                        const int32_t di = iv < lp_inst_of_val.size() ? lp_inst_of_val[iv] : -1;
                        edge_local = di < 0 || mod.insts[static_cast<size_t>(di)].bb_idx == it.a;
                    }
                    if (sp.roots.empty() || (struct_spill && !edge_local) || ii == phi.phi_incoming.size()) {
                        fail_reason = sp.roots.empty() ? "Phi of local pointers: unsupported incoming (structured CFG)"
                                      : struct_spill   ? "Phi of local pointers: relocated (spilled) structured CFG"
                                                       : "Phi of local pointers: no incoming for this edge";
                        break;
                    }
                    const uint32_t v = static_cast<uint32_t>(phi.phi_incoming[ii].first);
                    auto pit = local_paths.find(v);
                    if (pit == local_paths.end() || !local_ptrs.count(v)) {
                        fail_reason = "Phi of local pointers: incoming not lowered before its edge";
                        break;
                    }
                    const LocalPtrRef& lp = local_ptrs[v];
                    if (!sp.shaped) {
                        sp.shaped = true;
                        sp.shape.storage = lp.storage;
                        sp.shape.elem_spv_type = lp.elem_spv_type;
                        sp.shape.elem_air_type = lp.elem_air_type;
                        sp.shape.root_type = pit->second.root_type;
                        sp.shape.idx_types = pit->second.idx_types;
                        if (sp.roots.size() > 1) sp.sel_var = new_entry_var(t_u32);
                        // Walk the root type along the indices: a struct member index stays this edge's constant
                        // (OpAccessChain into a struct takes only constants; SPIRV-Cross's spvUnsafeArray wraps
                        // every array in a struct), checked equal on the other edges below.
                        uint32_t cur_t = sp.shape.root_type;
                        for (size_t j = 0; j < sp.shape.idx_types.size(); ++j) {
                            const uint32_t t = sp.shape.idx_types[j];
                            if (t == 0) {
                                fail_reason = "Phi of local pointers: index of unknown type";
                                break;
                            }
                            uint32_t op = 0;
                            std::vector<uint32_t> ops;
                            const bool known = cur_t != 0 && spv.find_decl(cur_t, op, ops);
                            if (known && op == 30 /* OpTypeStruct */) {
                                uint32_t cop = 0;
                                std::vector<uint32_t> cv;
                                const uint32_t ci = pit->second.idxs[j];
                                if (!spv.find_decl(ci, cop, cv) || cop != 43 /* OpConstant */ || cv.empty() ||
                                    cv[0] >= ops.size()) {
                                    fail_reason = "Phi of local pointers: struct member index is not a constant";
                                    break;
                                }
                                sp.const_idx.push_back(ci);
                                sp.idx_vars.push_back(0);
                                cur_t = ops[cv[0]];
                                continue;
                            }
                            sp.const_idx.push_back(0);
                            sp.idx_vars.push_back(new_entry_var(t));
                            cur_t = !known ? 0
                                    : (op == 28 || op == 29 || op == 23 || op == 24) && !ops.empty() ? ops[0]
                                                                                                      : 0;
                        }
                        if (!fail_reason.empty()) break;
                    } else if (lp.storage != sp.shape.storage || lp.elem_spv_type != sp.shape.elem_spv_type ||
                               pit->second.root_type != sp.shape.root_type ||
                               pit->second.idx_types != sp.shape.idx_types) {
                        fail_reason = "Phi of local pointers: operands point into differently typed locals";
                        break;
                    }
                    if (sp.sel_var) stores.emplace_back(sp.sel_var, spv.const_u32(sp.cand_of[ii]));
                    for (size_t j = 0; j < sp.idx_vars.size(); ++j) {
                        if (sp.idx_vars[j] == 0) {
                            if (pit->second.idxs[j] != sp.const_idx[j]) {
                                fail_reason = "Phi of local pointers: operands select different struct members";
                                break;
                            }
                            continue;
                        }
                        stores.emplace_back(sp.idx_vars[j], pit->second.idxs[j]);
                    }
                    if (!fail_reason.empty()) break;
                    continue;
                }
                if (phi.val_idx == ~0u || phi.val_idx >= struct_phi_var.size() || struct_phi_var[phi.val_idx] == 0) continue;
                const uint32_t ty = struct_phi_type[phi.val_idx];
                uint32_t val = 0;
                for (const auto& inc : phi.phi_incoming) {
                    if (inc.second != it.a) continue;
                    if (inc.first >= 0 && static_cast<size_t>(inc.first) < mod.values.size()) {
                        val = get_val(static_cast<uint32_t>(inc.first));
                    }
                    break;
                }
                if (val == 0) val = spv.const_undef(ty);
                stores.emplace_back(struct_phi_var[phi.val_idx], val);
            }
            for (const auto& [var, val] : stores) spv.emit_op(62 /* OpStore */, {var, val});
            break;
        }
        case Op::Br:
            struct_br_to(it.a, it.to_loop, false);
            break;
        case Op::IfBegin: {
            const int32_t ti = it.a < struct_term_inst.size() ? struct_term_inst[it.a] : -1;
            if (ti < 0 || mod.insts[ti].args.size() < 3) {
                fail_reason = "Structured CFG: conditional branch missing";
                break;
            }
            const uint32_t cond = get_val(mod.insts[ti].args[2]);
            SCtx c;
            c.kind = Op::IfBegin;
            c.node = it.a;
            if (!sctx.empty() && sctx.back().sel && sctx.back().kind == Op::BlockBegin) {
                c.sel = true;
                c.merge = sctx.back().merge;
            } else {
                c.merge = spv.alloc_id();
            }
            c.lbls = {spv.alloc_id(), spv.alloc_id()};
            spv.emit_op(247 /* OpSelectionMerge */, {c.merge, 0});
            spv.emit_op(250 /* OpBranchConditional */, {cond, c.lbls[0], c.lbls[1]});
            block_terminated = true;
            sctx.push_back(std::move(c));
            break;
        }
        case Op::SwitchBegin: {
            const int32_t ti = it.a < struct_term_inst.size() ? struct_term_inst[it.a] : -1;
            if (ti < 0 || mod.insts[ti].args.size() < 2 || it.targets.empty()) {
                fail_reason = "Structured CFG: switch missing";
                break;
            }
            const AirInst& sw = mod.insts[ti];
            const uint32_t sel = get_val(sw.args[0]);
            const uint32_t sel_air_t = mod.values[sw.args[0]].type_id;
            const uint32_t sel_bits = (sel_air_t < mod.types.size()) ? mod.types[sel_air_t].bits : 32;
            SCtx c;
            c.kind = Op::SwitchBegin;
            c.node = it.a;
            if (!sctx.empty() && sctx.back().sel && sctx.back().kind == Op::BlockBegin) {
                c.sel = true;  // y is the switch's merge (cache v46, runtime-audit S14)
                c.merge = sctx.back().merge;
            } else {
                c.merge = spv.alloc_id();
            }
            for (size_t k = 0; k < it.targets.size(); ++k) c.lbls.push_back(spv.alloc_id());
            auto lbl_of = [&](uint64_t tgt) {
                for (size_t k = 0; k < it.targets.size(); ++k) {
                    if (it.targets[k] == tgt) return c.lbls[k];
                }
                return c.lbls[0];
            };
            std::vector<uint32_t> ops{sel, c.lbls[0]};
            for (const auto& [cv, tgt] : sw.switch_cases) {
                if (sel_bits > 32) {
                    ops.push_back(static_cast<uint32_t>(cv));
                    ops.push_back(static_cast<uint32_t>(cv >> 32));
                } else {
                    const uint64_t mask = sel_bits >= 32 ? 0xFFFFFFFFull : ((1ull << sel_bits) - 1);
                    ops.push_back(static_cast<uint32_t>(cv & mask));
                }
                ops.push_back(lbl_of(tgt));
            }
            spv.emit_op(247 /* OpSelectionMerge */, {c.merge, 0});
            spv.emit_op(251 /* OpSwitch */, ops);
            block_terminated = true;
            sctx.push_back(std::move(c));
            break;
        }
        case Op::ArmBegin:
        case Op::CaseBegin: {
            const Op want = it.op == Op::ArmBegin ? Op::IfBegin : Op::SwitchBegin;
            if (sctx.empty() || sctx.back().kind != want || it.a >= sctx.back().lbls.size()) {
                fail_reason = "Structured CFG: arm outside its construct";
                break;
            }
            spv.add_label_id(sctx.back().lbls[it.a]);
            block_terminated = false;
            break;
        }
        case Op::ArmEnd:
        case Op::CaseEnd:
            if (block_terminated) break;
            if (it.fall == cfg::kNoBlock) {
                spv.emit_op(255 /* OpUnreachable */, {});
                block_terminated = true;
            } else {
                struct_br_to(it.fall, false, false);
            }
            break;
        case Op::IfEnd:
        case Op::SwitchEnd: {
            const Op want = it.op == Op::IfEnd ? Op::IfBegin : Op::SwitchBegin;
            if (sctx.empty() || sctx.back().kind != want) {
                fail_reason = "Structured CFG: unbalanced selection";
                break;
            }
            if (!block_terminated) spv.emit_op(255 /* OpUnreachable */, {});
            if (sctx.back().sel) {  // the merge label is the enclosing block's, placed by its BlockEnd
                block_terminated = true;
                sctx.pop_back();
                break;
            }
            spv.add_label_id(sctx.back().merge);
            spv.emit_op(255 /* OpUnreachable */, {});  // every arm leaves through a break / return
            block_terminated = true;
            sctx.pop_back();
            break;
        }
        case Op::Unreachable:
            if (!block_terminated) {
                spv.emit_op(255 /* OpUnreachable */, {});
                block_terminated = true;
            }
            break;
    }
}

void AirLowering::lower_unreachable(const AirInst& /*inst*/) {
    spv.emit_op(255 /* OpUnreachable */, {});
    block_terminated = true;
}

void AirLowering::lower_br(const AirInst& inst) {
    if (mod.num_bbs <= 1) return;
    auto bb_lbl = [&](uint32_t b) -> uint32_t {
        return (b < bb_labels.size()) ? bb_labels[b] : dummy_exit_lbl;
    };
    if (inst.args.size() == 1 && inst.args[0] < bb_labels.size()) {
        if (loop_hdr_merge_cont[cur_bb].first != UINT32_MAX) {
            uint32_t m_bb = loop_hdr_merge_cont[cur_bb].first;
            uint32_t c_bb = loop_hdr_merge_cont[cur_bb].second;
            spv.emit_op(246 /* OpLoopMerge */, {bb_lbl(m_bb), bb_lbl(c_bb), 0});
        }
        spv.emit_op(249 /* OpBranch */, {bb_labels[inst.args[0]]});
        block_terminated = true;
    } else if (inst.args.size() >= 3 && inst.args[0] < bb_labels.size() && inst.args[1] < bb_labels.size()) {
        if (loop_hdr_merge_cont[cur_bb].first != UINT32_MAX) {
            uint32_t m_bb = loop_hdr_merge_cont[cur_bb].first;
            uint32_t c_bb = loop_hdr_merge_cont[cur_bb].second;
            spv.emit_op(246 /* OpLoopMerge */, {bb_lbl(m_bb), bb_lbl(c_bb), 0});
        } else if (sel_merge_bb[cur_bb] != UINT32_MAX) {
            spv.emit_op(247 /* OpSelectionMerge */, {bb_lbl(sel_merge_bb[cur_bb]), 0});
        }
        uint32_t cond = get_val(inst.args[2]);
        spv.emit_op(250 /* OpBranchConditional */, {cond, bb_labels[inst.args[0]], bb_labels[inst.args[1]]});
        block_terminated = true;
    }
}

void AirLowering::lower_phi(const AirInst& inst) {
    if (auto sp = same_ptr_phis.find(inst.val_idx); sp != same_ptr_phis.end()) {
        // All incomings are one pointer (plan_local_phis): lower it here as that GEP, or alias that value.
        const uint32_t rep = sp->second;
        if (const AirInst* d = def_of(rep); d != nullptr && d->rec_code == 43 /* GEP */) {
            AirInst g = *d;
            g.val_idx = inst.val_idx;
            g.bb_idx = inst.bb_idx;
            lower_gep(g);
            return;
        }
        if (auto lp = local_ptrs.find(rep); lp != local_ptrs.end()) local_ptrs[inst.val_idx] = lp->second;
        if (auto pp = local_paths.find(rep); pp != local_paths.end()) local_paths[inst.val_idx] = pp->second;
        mod.values[inst.val_idx].spv_id = mod.values[rep].spv_id;
        mod.values[inst.val_idx].spv_type = mod.values[rep].spv_type;
        return;
    }
    bool local_phi = false;
    for (const auto& in : inst.phi_incoming) {
        if (in.first >= 0 && static_cast<size_t>(in.first) < mod.values.size() &&
            (local_ptrs.count(static_cast<uint32_t>(in.first)) ||
             multi_ptrs.count(static_cast<uint32_t>(in.first)))) {
            local_phi = true;
        }
    }
    if (struct_cfg) {
        if (auto lit = struct_local_phis.find(inst.val_idx); lit != struct_local_phis.end()) {
            const StructLocalPhi& sp = lit->second;
            // A relocated plan: the selector / indices loaded here are plain SSA ids, valid only where this block
            // dominates in the emitted order, so every use must be in the phi's own block (cache v59).
            bool uses_local = true;
            if (struct_spill) {
                for (const auto& u : mod.insts) {
                    if (u.bb_idx == inst.bb_idx) continue;
                    bool uses = std::find(u.args.begin(), u.args.end(), inst.val_idx) != u.args.end();
                    for (const auto& in : u.phi_incoming) uses = uses || (in.first == static_cast<int64_t>(inst.val_idx));
                    if (uses) {
                        uses_local = false;
                        break;
                    }
                }
            }
            if (sp.roots.empty() || !sp.shaped || (struct_spill && !uses_local)) {
                fail_reason = "Phi of local pointers: unsupported incoming (structured CFG)";
                return;
            }
            MultiLocalPtr m = sp.shape;
            m.roots = sp.roots;
            if (sp.sel_var) {
                m.sel = spv.alloc_id();
                spv.emit_op(61 /* OpLoad */, {t_u32, m.sel, sp.sel_var});
            }
            for (size_t j = 0; j < sp.idx_vars.size(); ++j) {
                if (sp.idx_vars[j] == 0) {
                    m.idxs.push_back(sp.const_idx[j]);
                    continue;
                }
                const uint32_t ld = spv.alloc_id();
                spv.emit_op(61 /* OpLoad */, {m.idx_types[j], ld, sp.idx_vars[j]});
                m.idxs.push_back(ld);
            }
            mod.values[inst.val_idx].spv_id = m.sel ? m.sel : spv.const_u32(0);
            mod.values[inst.val_idx].spv_type = t_u32;
            multi_ptrs[inst.val_idx] = std::move(m);
            return;
        }
    }
    if (local_phi) {
        // phi of local pointers -> phi of the root index and of each access-chain index.
        if (struct_cfg) {
            fail_reason = "Phi of local pointers in a restructured CFG";
            return;
        }
        std::vector<uint32_t> vals;
        for (const auto& in : inst.phi_incoming) {
            if (in.first < 0 || static_cast<size_t>(in.first) >= mod.values.size()) {
                fail_reason = "Phi of local pointers with an undefined incoming value";
                break;
            }
            vals.push_back(static_cast<uint32_t>(in.first));
        }
        if (!fail_reason.empty()) return;
        MultiLocalPtr m;
        std::vector<uint32_t> cand;
        const std::string why = multi_shape(vals, m, cand);
        if (!why.empty()) {
            fail_reason = "Phi of local pointers: " + why;
            return;
        }
        auto edge_lbl = [&](uint32_t pred_bb) {
            return pred_bb < bb_labels.size() ? bb_labels[pred_bb] : entry_lbl;
        };
        if (m.roots.size() > 1) {
            m.sel = spv.alloc_id();
            std::vector<uint32_t> ops{t_u32, m.sel};
            for (size_t i = 0; i < vals.size(); ++i) {
                ops.push_back(spv.const_u32(cand[i]));
                ops.push_back(edge_lbl(inst.phi_incoming[i].second));
            }
            spv.emit_op(245 /* OpPhi */, ops);
        }
        for (size_t j = 0; j < m.idx_types.size(); ++j) {
            const uint32_t first = local_paths[vals[0]].idxs[j];
            bool same = true;
            for (uint32_t v : vals) same = same && local_paths[v].idxs[j] == first;
            if (same) {
                m.idxs.push_back(first);
                continue;
            }
            const uint32_t ph = spv.alloc_id();
            std::vector<uint32_t> ops{m.idx_types[j], ph};
            for (size_t i = 0; i < vals.size(); ++i) {
                ops.push_back(local_paths[vals[i]].idxs[j]);
                ops.push_back(edge_lbl(inst.phi_incoming[i].second));
            }
            spv.emit_op(245 /* OpPhi */, ops);
            m.idxs.push_back(ph);
        }
        mod.values[inst.val_idx].spv_id = m.sel ? m.sel : spv.const_u32(0);
        mod.values[inst.val_idx].spv_type = t_u32;
        multi_ptrs[inst.val_idx] = std::move(m);
        return;
    }
    if (struct_cfg) {
        const uint32_t ty = struct_phi_type[inst.val_idx];
        const uint32_t res = spv.alloc_id();
        spv.emit_op(61 /* OpLoad */, {ty, res, struct_phi_var[inst.val_idx]});
        mod.values[inst.val_idx].spv_id = res;
        mod.values[inst.val_idx].spv_type = ty;
        return;
    }
    uint32_t rt = map_type(inst.explicit_type);
    uint32_t res = spv.alloc_id();
    size_t start = spv.emit_placeholder_op(245 /* OpPhi */, 2 + inst.phi_incoming.size() * 2);
    spv.patch_function_word(start, rt);
    spv.patch_function_word(start + 1, res);
    PendingPhi pp;
    pp.op_start = start + 2;
    pp.incoming = inst.phi_incoming;
    pending_phis.push_back(std::move(pp));
    mod.values[inst.val_idx].spv_id = res;
    mod.values[inst.val_idx].spv_type = rt;
}

void AirLowering::lower_switch(const AirInst& /*inst*/, uint32_t rc) {
    // A block terminator: the structured plan lowers switches (struct_exec), so none gets here.
    fail_reason = "Unsupported complex opcode rec=" + std::to_string(rc);
}

// Block-order structure, or the structurizer plan when the block order cannot express the CFG; spills of a relocated plan.
bool AirLowering::plan_control_flow() {
    sel_merge_bb = std::vector<uint32_t>(std::max<uint32_t>(1, mod.num_bbs), UINT32_MAX);
    loop_hdr_merge_cont = std::vector<std::pair<uint32_t, uint32_t>>(std::max<uint32_t>(1, mod.num_bbs), {UINT32_MAX, UINT32_MAX});
    if (mod.num_bbs > 1) {
        bb_labels.resize(mod.num_bbs, 0);
        bb_labels[0] = bb0_lbl;
        for (uint32_t b = 1; b < mod.num_bbs; ++b) bb_labels[b] = spv.alloc_id();
        dummy_exit_lbl = spv.alloc_id();

        std::vector<std::vector<uint32_t>> succs(mod.num_bbs);
        for (const auto& ins : mod.insts) {
            if (ins.bb_idx >= mod.num_bbs) continue;
            if (ins.rec_code == 11 /* BR */) {
                if (ins.args.size() == 1 && ins.args[0] < mod.num_bbs) {
                    succs[ins.bb_idx].push_back(ins.args[0]);
                } else if (ins.args.size() >= 3) {
                    if (ins.args[0] < mod.num_bbs) succs[ins.bb_idx].push_back(ins.args[0]);
                    if (ins.args[1] < mod.num_bbs) succs[ins.bb_idx].push_back(ins.args[1]);
                }
            } else if (ins.rec_code == 12 /* SWITCH */) {
                if (!ins.args.empty() && ins.args[1] < mod.num_bbs) succs[ins.bb_idx].push_back(ins.args[1]);
                for (const auto& c : ins.switch_cases) {
                    if (c.second < mod.num_bbs) succs[ins.bb_idx].push_back(c.second);
                }
            }
        }

        auto fwd_reach = [&](uint32_t start) {
            std::vector<uint8_t> vis(mod.num_bbs, 0);
            std::vector<uint32_t> q{start};
            if (start < mod.num_bbs) vis[start] = 1;
            for (size_t qi = 0; qi < q.size(); ++qi) {
                uint32_t u = q[qi];
                for (uint32_t v : succs[u]) {
                    if (v > u && v < mod.num_bbs && !vis[v]) {
                        vis[v] = 1;
                        q.push_back(v);
                    }
                }
            }
            return vis;
        };

        std::vector<uint8_t> merge_claimed(mod.num_bbs + 1, 0);

        // Loops via backedges u -> v (v <= u). A header with backedges from two blocks has no structured form here
        // (a SPIR-V loop has one back-edge block, the continue target): the structurizer takes that function. Until
        // 2026-12-09 the last latch silently became the continue target and the others were invalid backedges.
        for (uint32_t u = 0; u < mod.num_bbs; ++u) {
            for (uint32_t v : succs[u]) {
                if (v <= u) {
                    if (loop_hdr_merge_cont[v].second != UINT32_MAX && loop_hdr_merge_cont[v].second != u) {
                        shared_merge_conflict = true;
                    }
                    if (loop_hdr_merge_cont[v].second == UINT32_MAX || u > loop_hdr_merge_cont[v].second) {
                        loop_hdr_merge_cont[v].second = u;
                    }
                }
            }
        }
        for (uint32_t v = 0; v < mod.num_bbs; ++v) {
            uint32_t cont = loop_hdr_merge_cont[v].second;
            if (cont == UINT32_MAX) continue;
            uint32_t m = UINT32_MAX;
            for (uint32_t b = v; b <= cont && b < mod.num_bbs; ++b) {
                for (uint32_t s : succs[b]) {
                    if (s > cont && s < m) m = s;
                }
            }
            if (m == UINT32_MAX) {
                need_dummy_exit = true;
                m = mod.num_bbs;  // sentinel for dummy_exit_lbl
            }
            if (merge_claimed[m]) shared_merge_conflict = true;
            merge_claimed[m] = 1;
            loop_hdr_merge_cont[v].first = m;
        }

        // Selection merges for forward conditional branches (never on loop latches / backedges)
        for (uint32_t b = 0; b < mod.num_bbs; ++b) {
            if (succs[b].size() < 2 || loop_hdr_merge_cont[b].first != UINT32_MAX) continue;
            bool has_backedge = false;
            for (uint32_t s : succs[b]) {
                if (s <= b) { has_backedge = true; break; }
            }
            if (has_backedge) continue;
            std::vector<uint8_t> common = fwd_reach(succs[b][0]);
            for (size_t k = 1; k < succs[b].size(); ++k) {
                auto rk = fwd_reach(succs[b][k]);
                for (uint32_t i = 0; i < mod.num_bbs; ++i) common[i] = common[i] & rk[i];
            }
            uint32_t m = UINT32_MAX;
            for (uint32_t i = b + 1; i < mod.num_bbs; ++i) {
                if (common[i]) { m = i; break; }
            }
            if (m == UINT32_MAX) {
                need_dummy_exit = true;
                m = mod.num_bbs;
            }
            if (merge_claimed[m]) shared_merge_conflict = true;
            merge_claimed[m] = 1;
            sel_merge_bb[b] = m;
        }

        // Verify strict structured nesting: inner headers inside loop [v..cont] cannot merge at or past loop cont/merge.
        for (uint32_t v = 0; v < mod.num_bbs; ++v) {
            uint32_t m_loop = loop_hdr_merge_cont[v].first;
            uint32_t cont = loop_hdr_merge_cont[v].second;
            if (m_loop == UINT32_MAX) continue;
            if (m_loop <= cont) shared_merge_conflict = true;
            for (uint32_t b = v + 1; b <= cont && b < mod.num_bbs; ++b) {
                uint32_t m_in_loop = loop_hdr_merge_cont[b].first;
                if (m_in_loop != UINT32_MAX && m_in_loop >= cont) shared_merge_conflict = true;
                uint32_t m_in_sel = sel_merge_bb[b];
                if (m_in_sel != UINT32_MAX && (m_in_sel > m_loop || m_in_sel == cont)) shared_merge_conflict = true;
            }
        }
        // Selections nest too: a header inside selection [b..m) whose own merge lies past m leaves b's construct
        // other than through m (short-circuit `a && b`: the inner header branches to the outer merge). spirv-val:
        // "branches to the selection construct, but not to the selection header" (Chunk2, cache v58).
        for (uint32_t b = 0; b < mod.num_bbs && !shared_merge_conflict; ++b) {
            const uint32_t m = sel_merge_bb[b];
            if (m == UINT32_MAX || m >= mod.num_bbs) continue;
            const std::vector<uint8_t> in = fwd_reach(b);
            for (uint32_t h = b + 1; h < m; ++h) {
                if (!in[h]) continue;
                const uint32_t mh = sel_merge_bb[h] != UINT32_MAX ? sel_merge_bb[h] : loop_hdr_merge_cont[h].first;
                if (mh != UINT32_MAX && mh < mod.num_bbs && mh > m) {
                    shared_merge_conflict = true;
                    break;
                }
            }
        }
    }
    for (const auto& ins : mod.insts) {
        if (ins.rec_code == 12 /* SWITCH */) has_switch = true;
    }
    // Forward references: some value is used in a block laid out before its (dominating) definition block, so
    // block-order emission would read it before it exists; the structured plan emits in dominator order.
    needs_structurizer = mod.num_bbs > 1 && (shared_merge_conflict || has_switch || mod.has_fwd_ref);
    if (needs_structurizer) {
        const uint32_t nb = mod.num_bbs;
        std::vector<cfg::BlockTerm> terms(nb);
        struct_block_insts.assign(nb, {});
        struct_term_inst.assign(nb, -1);
        struct_phis_of_bb.assign(nb, {});
        bool ok = true;
        std::string serr;
        for (size_t ii = 0; ii < mod.insts.size() && ok; ++ii) {
            const auto& ins = mod.insts[ii];
            if (ins.bb_idx >= nb) {
                ok = false;
                serr = "instruction outside the block range";
                break;
            }
            cfg::BlockTerm& t = terms[ins.bb_idx];
            const uint32_t idx = static_cast<uint32_t>(ii);
            if (ins.rec_code == 11 /* BR */ || ins.rec_code == 12 /* SWITCH */) {
                if (struct_term_inst[ins.bb_idx] >= 0 || t.kind == cfg::TermKind::Ret) {
                    ok = false;
                    serr = "block with two terminators";
                    break;
                }
                struct_term_inst[ins.bb_idx] = static_cast<int32_t>(ii);
                if (ins.rec_code == 11) {
                    if (ins.args.size() == 1) {
                        t.kind = cfg::TermKind::Br;
                        t.succ = {static_cast<uint32_t>(ins.args[0])};
                    } else if (ins.args.size() >= 3) {
                        t.kind = cfg::TermKind::CondBr;
                        t.succ = {static_cast<uint32_t>(ins.args[0]), static_cast<uint32_t>(ins.args[1])};
                    } else {
                        ok = false;
                        serr = "malformed br";
                    }
                } else {
                    if (ins.args.size() < 2) {
                        ok = false;
                        serr = "malformed switch";
                        break;
                    }
                    t.kind = cfg::TermKind::Switch;
                    t.succ = {static_cast<uint32_t>(ins.args[1])};
                    for (const auto& c : ins.switch_cases) t.succ.push_back(static_cast<uint32_t>(c.second));
                }
                continue;
            }
            if (ins.rec_code == 10 /* RET */) t.kind = cfg::TermKind::Ret;
            if (ins.rec_code == 16 /* PHI */) struct_phis_of_bb[ins.bb_idx].push_back(idx);
            struct_block_insts[ins.bb_idx].push_back(idx);
        }
        cfg::PlanStats sst;
        if (ok) ok = cfg::build_structured_plan(terms, struct_plan, sst, serr, &struct_place_parent);
        if (ok) {
            struct_cfg = true;
            struct_spill = sst.relocated > 0;
            const size_t nv = mod.values.size();
            struct_phi_var.assign(nv, 0);
            struct_phi_type.assign(nv, 0);
            for (const auto& ins : mod.insts) {
                if (ins.rec_code != 16 /* PHI */ || ins.val_idx == ~0u || ins.val_idx >= nv) continue;
                const uint32_t ty = map_type(ins.explicit_type);
                struct_phi_var[ins.val_idx] = new_entry_var(ty);
                struct_phi_type[ins.val_idx] = ty;
            }
            MLR_LOGD("AIR2SPV",
                     "CFG structured: %s blocks=%u reachable=%u merges=%u (selection %u) loops=%u loop_exits_moved=%u "
                     "switch=%d",
                     fn.name.c_str(), nb, sst.blocks, sst.merges, sst.sel_merges, sst.loops, sst.relocated,
                     has_switch ? 1 : 0);
        } else {
            // Irreducible control flow (or a malformed block): there is no structured form. Until 0.1.231 such a
            // function became a flattened "dispatch loop" (workgroup-scheduled when it had barriers); no shader
            // of the game's two caches ever needed it, so that path is gone (docs/runtime-audit.md, S16).
            MLR_LOGD("AIR2SPV", "CFG not structurable: %s blocks=%u switch=%d shared_merge=%d (structurizer: %s)",
                     fn.name.c_str(), mod.num_bbs, has_switch ? 1 : 0, shared_merge_conflict ? 1 : 0, serr.c_str());
            out_error = "Control flow cannot be structured: " + serr;
            return false;
        }
    }
    if (struct_spill) {
        const size_t nv = mod.values.size();
        spill_def_bb.assign(nv, UINT32_MAX);
        spill_escapes.assign(nv, 0);
        spill_defined.assign(nv, 0);
        spill_var.assign(nv, 0);
        spill_var_type.assign(nv, 0);
        spill_inst_of_val.assign(nv, -1);
        for (size_t ii = 0; ii < mod.insts.size(); ++ii) {
            const auto& ins = mod.insts[ii];
            if (ins.val_idx != ~0u && ins.val_idx < nv) {
                spill_def_bb[ins.val_idx] = ins.bb_idx;
                spill_inst_of_val[ins.val_idx] = static_cast<int32_t>(ii);
            }
        }
        // d dominates u in the lowered SPIR-V iff d is u or a placement ancestor of u.
        auto place_dominates = [&](uint32_t d, uint32_t u) {
            for (uint32_t x = u, guard = 0; x < struct_place_parent.size() && guard <= mod.num_bbs; ++guard) {
                if (x == d) return true;
                x = struct_place_parent[x];
            }
            return false;
        };
        uint32_t spilled = 0;
        auto note_use = [&](int64_t v, uint32_t use_bb) {
            if (v < 0 || static_cast<size_t>(v) >= nv || spill_escapes[v]) return;
            const uint32_t d = spill_def_bb[v];
            if (d == UINT32_MAX || d == 0 || d == use_bb || place_dominates(d, use_bb)) return;
            spill_escapes[v] = 1;
            ++spilled;
        };
        for (const auto& ins : mod.insts) {
            switch (ins.rec_code) {
                case 11: /* BR */
                    if (ins.args.size() >= 3) note_use(ins.args[2], ins.bb_idx);
                    break;
                case 12: /* SWITCH */
                    if (!ins.args.empty()) note_use(ins.args[0], ins.bb_idx);
                    break;
                case 16: /* PHI */
                    for (const auto& inc : ins.phi_incoming) note_use(inc.first, inc.second);
                    break;
                default:
                    for (uint32_t a : ins.args) note_use(a, ins.bb_idx);
                    break;
            }
        }
        // Escaping local-pointer GEPs are re-emitted in the using block (logical pointers cannot be stored),
        // so their operands must be readable there as well.
        for (bool changed = true; changed;) {
            changed = false;
            for (const auto& ins : mod.insts) {
                if (ins.rec_code != 43 /* GEP */ || ins.val_idx == ~0u || ins.val_idx >= nv) continue;
                if (!spill_escapes[ins.val_idx]) continue;
                for (uint32_t a : ins.args) {
                    if (a < nv && !spill_escapes[a] && spill_def_bb[a] != UINT32_MAX && spill_def_bb[a] != 0) {
                        spill_escapes[a] = 1;
                        changed = true;
                    }
                }
            }
        }
        MLR_LOGD("AIR2SPV", "CFG structured: %s spills %u value(s) used after a loop they are defined in",
                 fn.name.c_str(), spilled);
    }
    return true;
}

// Phis of local pointers in a structured CFG: selector / index variables.
void AirLowering::plan_local_phis() {
    if (struct_cfg) {
        // A phi whose incomings are all one pointer (0.2.61, Resident Evil Village's CS_MiniClusterBoundingBox and
        // CS_BuildGroundNodeList: `phi [gep @normals, 0, %i, 1], [gep @normals, 0, %i, 1], ...` and GEPs of one
        // alloca with the same constant indices, the same GEP repeated in each predecessor): the phi is that GEP,
        // lowered again in the phi's block. Its base and indices are SSA values used in every predecessor, so they
        // dominate the phi's block. Until 0.2.60 such a phi failed a relocated (spilled) structured plan.
        for (const auto& phi : mod.insts) {
            if (phi.rec_code != 16 /* PHI */ || phi.val_idx == ~0u || phi.phi_incoming.empty()) continue;
            const uint32_t pt = mod.values[phi.val_idx].type_id;
            if (pt >= mod.types.size() || mod.types[pt].kind != AirType::Pointer) continue;
            bool same = true;
            uint32_t rep = ~0u;
            const AirInst* rep_gep = nullptr;
            for (const auto& in : phi.phi_incoming) {
                if (in.first < 0 || static_cast<size_t>(in.first) >= mod.values.size() ||
                    static_cast<uint32_t>(in.first) == phi.val_idx) {
                    same = false;
                    break;
                }
                const uint32_t v = static_cast<uint32_t>(in.first);
                if (rep == ~0u) {
                    rep = v;
                    const AirInst* d = def_of(v);
                    rep_gep = (d != nullptr && d->rec_code == 43 /* GEP */) ? d : nullptr;
                    continue;
                }
                if (v == rep) continue;
                const AirInst* d = def_of(v);
                if (rep_gep == nullptr || d == nullptr || d->rec_code != 43 /* GEP */ ||
                    d->explicit_type != rep_gep->explicit_type || d->args != rep_gep->args) {
                    same = false;
                    break;
                }
            }
            // A single value on every edge that is not a GEP (an alloca, a global) is used as it is.
            if (!same || rep == ~0u || (rep_gep == nullptr && def_of(rep) != nullptr)) continue;
            // Local pointers only (threadgroup / thread memory): a device pointer phi stays an ordinary phi.
            const uint32_t r = static_local_root(rep, 0);
            if (r == ~0u || r == ~1u) continue;
            same_ptr_phis[phi.val_idx] = rep;
        }
        if (!same_ptr_phis.empty()) lp_root_memo.clear();  // roots through these phis are recomputed via rep
        for (const auto& phi : mod.insts) {
            if (phi.rec_code != 16 /* PHI */ || phi.val_idx == ~0u) continue;
            if (same_ptr_phis.count(phi.val_idx)) continue;
            StructLocalPhi sp;
            bool any_local = false, bad = false;
            for (const auto& in : phi.phi_incoming) {
                const uint32_t r = (in.first >= 0) ? static_local_root(static_cast<uint32_t>(in.first), 0)
                                                   : ~0u;
                if (r == ~0u) {
                    bad = true;
                    continue;
                }
                any_local = true;
                if (r == ~1u) {
                    bad = true;
                    continue;
                }
                const uint32_t var = root_var_of(r);
                auto it = std::find(sp.roots.begin(), sp.roots.end(), var);
                if (it == sp.roots.end()) {
                    sp.roots.push_back(var);
                    it = sp.roots.end() - 1;
                }
                sp.cand_of.push_back(static_cast<uint32_t>(it - sp.roots.begin()));
            }
            if (!any_local) continue;
            if (bad) sp.roots.clear();  // reported when the phi is lowered
            struct_local_phis[phi.val_idx] = std::move(sp);
        }
    }
}

// Emission order (plan order for a structured CFG) and the grid clip position.
void AirLowering::build_emit_sequence() {
    if (struct_cfg) {
        for (size_t k = 0; k < struct_plan.size(); ++k) {
            const auto& it = struct_plan[k];
            if (it.op == cfg::Op::Code) {
                if (it.a < struct_block_insts.size()) {
                    for (uint32_t ii : struct_block_insts[it.a]) emit_seq.push_back(ii);
                }
            } else {
                emit_seq.push_back(-static_cast<int64_t>(k) - 1);
            }
        }
    } else {
        emit_seq.resize(mod.insts.size());
        for (size_t ii = 0; ii < mod.insts.size(); ++ii) emit_seq[ii] = static_cast<int64_t>(ii);
    }
    if (grid_clip_cond != 0) {
        size_t lead = 0;  // leading BlockBegin plan items
        while (lead < emit_seq.size() && emit_seq[lead] < 0 &&
               struct_plan[static_cast<size_t>(-(emit_seq[lead] + 1))].op == cfg::Op::BlockBegin) {
            ++lead;
        }
        size_t k = lead;
        for (; k < emit_seq.size(); ++k) {
            const int64_t e = emit_seq[k];
            if (e < 0) break;
            if (static_cast<uint64_t>(e) >= mod.entry_uniform_prefix || mod.insts[static_cast<size_t>(e)].bb_idx != 0) break;
        }
        if (k > lead && k < emit_seq.size()) {
            // [lead plan items][chain run][rest] -> [chain run][lead plan items][rest], clip right after the run.
            std::rotate(emit_seq.begin(), emit_seq.begin() + static_cast<std::ptrdiff_t>(lead),
                        emit_seq.begin() + static_cast<std::ptrdiff_t>(k));
            clip_seq_pos = k - lead;
        }
        // How many chain members run before the clip (0 = clip at the top, as before v41).
        size_t before = 0;
        for (size_t j = 0; j < clip_seq_pos; ++j) before += emit_seq[j] >= 0 ? 1 : 0;
        // What stopped the walk: a plan item (its op) or an instruction (index, block).
        long stop_op = -1, stop_inst = -1, stop_bb = -1;
        if (k < emit_seq.size()) {
            if (emit_seq[k] < 0) {
                stop_op = static_cast<long>(struct_plan[static_cast<size_t>(-(emit_seq[k] + 1))].op);
            } else {
                stop_inst = static_cast<long>(emit_seq[k]);
                stop_bb = static_cast<long>(mod.insts[static_cast<size_t>(emit_seq[k])].bb_idx);
            }
        }
        size_t lead_loop = 0;  // non-selection BlockBegins among them (v41 kept the clip on top for these)
        for (size_t j = 0; clip_seq_pos > 0 && j < lead; ++j) {
            lead_loop += struct_plan[static_cast<size_t>(-(emit_seq[clip_seq_pos + j] + 1))].sel ? 0 : 1;
        }
        MLR_LOGD("AIR2SPV",
                 "%s: grid clip after %zu of %u uniform chain members, moved past %zu leading plan items (%zu loop-once) "
                 "(stop: plan op %ld, inst %ld bb %ld)",
                 fn.name.c_str(), before, mod.entry_uniform_prefix, clip_seq_pos > 0 ? lead : size_t{0}, lead_loop,
                 stop_op, stop_inst, stop_bb);
    }
}

}  // namespace machlator::gfx::metal::air
