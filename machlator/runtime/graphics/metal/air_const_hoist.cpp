// Split out of air_to_spirv.cpp in 0.1.231 (docs/runtime-audit.md, phase 5, S16).

#include "air_module.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../../core/logger.hpp"

namespace machlator::gfx::metal::air {

// Uniform constant-buffer loads hoisted into the entry block.
//
// A `constant` (addrspace 2) load at a constant offset from a uniform root (a buffer parameter, or a pointer
// loaded from constant memory at a uniform address, e.g. a cbuffer pointer out of the top-level argument buffer)
// reads the same value in every invocation. ir3 keeps such values in the constant file only when nir_opt_preamble
// can move them into the preamble, and it moves a load out of non-uniform control flow (or out of any loop) only
// when the load is ACCESS_CAN_SPECULATE, which spirv_to_nir never sets for PhysicalStorageBuffer loads. So the
// cbuffer reads inside per-pixel branches stayed in the main shader: a 64-bit root copied into a register pair, a
// round trip to memory, and the result in full per-fiber registers (fs:7249, the 1080p lighting pass: 128 such
// scalar loads in 24 blocks, 48 registers / 4 waves, log 125910).
//
// Executing them unconditionally is safe: constant memory is read-only for the whole draw / dispatch, the root is
// guarded (nil / wild roots read the null buffer's zero region, whose size covers every offset allowed here), and
// the offsets stay inside 64 KiB, the cbuffer size limit of the D3D-style code these shaders come from. Moving them
// to the end of the entry block (it dominates every block) puts them in uniform control flow, where Turnip's
// preamble pass picks them up. kHoistBudgetWords bounds the constant-file space they can claim; a load the
// preamble does not take would stay live from the top of the shader.
//
// Since v37 the pass also orders every uniform constant-load chain of the entry block (hoisted or not, also in
// single-block shaders) by load level at the top of the entry block; see the comment above kLevelBudgetWords.
void hoist_uniform_constant_loads(AirModule& mod, const std::string& fn_name) {
    if (translator_env_switches() & 1u) return;  // MLR_NO_CONST_HOIST (a disk cache variant of its own)
    // 64 vec4 of constant file. The a7xx FS / CS constant file holds ~448-512 vec4; fs:7249 used 16 vec4 of push
    // constants + preamble and ~31 vec4 of immediates (log 125910), so the preamble takes all of them.
    constexpr uint32_t kHoistBudgetWords = 256;
    constexpr int64_t kMaxCbufferBytes = 0x10000;
    const size_t nv = mod.values.size();
    const size_t ni = mod.insts.size();
    std::vector<int32_t> def(nv, -1);
    for (size_t i = 0; i < ni; ++i) {
        const uint32_t vi = mod.insts[i].val_idx;
        if (vi < nv) def[vi] = static_cast<int32_t>(i);
    }
    auto inst_of = [&](uint32_t vid) -> const AirInst* {
        return (vid < nv && def[vid] >= 0) ? &mod.insts[static_cast<size_t>(def[vid])] : nullptr;
    };
    auto is_plain_const = [&](uint32_t vid) {
        if (vid >= nv) return false;
        const AirValue& v = mod.values[vid];
        return v.kind == AirValue::Const && v.ce_rec_code == 0 && !v.is_undef && v.elems.empty() &&
               v.data_words.empty();
    };
    auto type_kind = [&](uint32_t tid) { return tid < mod.types.size() ? mod.types[tid].kind : AirType::Void; };
    // Address space of a pointer value (GEP values carry their source element type, so look through to the base).
    auto ptr_as = [&](auto& self, uint32_t vid, int depth) -> int {
        if (vid >= nv || depth > 16) return -1;
        if (const AirInst* d = inst_of(vid); d != nullptr && d->rec_code == 43 /* GEP */ && !d->args.empty()) {
            return self(self, d->args[0], depth + 1);
        }
        const uint32_t t = mod.values[vid].type_id;
        return type_kind(t) == AirType::Pointer ? static_cast<int>(mod.types[t].addrspace) : -1;
    };
    // Byte offset of a constant-index GEP from its base (false when an index is not a constant).
    auto gep_const_offset = [&](const AirInst& g, int64_t& off) -> bool {
        uint32_t cur = g.explicit_type;
        for (size_t k = 1; k < g.args.size(); ++k) {
            if (!is_plain_const(g.args[k])) return false;
            const AirValue& iv = mod.values[g.args[k]];
            if (k == 1) {
                off += iv.i_val * static_cast<int64_t>(air_type_byte_size(mod, cur));
                continue;
            }
            if (cur >= mod.types.size()) return false;
            const AirType& ct = mod.types[cur];
            if (ct.kind == AirType::Struct) {
                const uint32_t f = static_cast<uint32_t>(iv.u_val);
                if (f >= ct.elems.size()) return false;
                off += static_cast<int64_t>(air_struct_field_offset(mod, cur, f));
                cur = ct.elems[f];
            } else if ((ct.kind == AirType::Array || ct.kind == AirType::Vector) && !ct.elems.empty()) {
                off += iv.i_val * static_cast<int64_t>(air_type_byte_size(mod, ct.elems[0]));
                cur = ct.elems[0];
            } else {
                return false;
            }
        }
        return true;
    };
    // Uniform constant-memory address: (root, byte offset from root). Roots are buffer parameters and pointers
    // loaded from constant memory at a uniform address.
    std::vector<uint8_t> memo(nv, 0);  // 0 unknown, 1 uniform, 2 not
    std::vector<int64_t> memo_off(nv, 0);
    auto uniform_addr = [&](auto& self, uint32_t vid, int depth) -> bool {
        if (vid >= nv || depth > 32) return false;
        if (memo[vid] != 0) return memo[vid] == 1;
        bool ok = false;
        int64_t off = 0;
        const AirValue& v = mod.values[vid];
        if (v.kind == AirValue::Param) {
            ok = type_kind(v.type_id) == AirType::Pointer && mod.types[v.type_id].addrspace == 2;
        } else if (const AirInst* d = inst_of(vid); d != nullptr && !d->args.empty()) {
            if (d->rec_code == 43 /* GEP */) {
                ok = self(self, d->args[0], depth + 1) && gep_const_offset(*d, off);
                if (ok) off += memo_off[d->args[0]];
            } else if (d->rec_code == 3 /* CAST */ && d->op_kind == 11 /* BITCAST */ &&
                       type_kind(d->explicit_type) == AirType::Pointer) {
                ok = self(self, d->args[0], depth + 1);
                if (ok) off = memo_off[d->args[0]];
            } else if (d->rec_code == 20 /* LOAD */ && type_kind(d->explicit_type) == AirType::Pointer &&
                       ptr_as(ptr_as, d->args[0], 0) == 2) {
                // A pointer read from constant memory at a uniform address is a new root.
                ok = self(self, d->args[0], depth + 1) && memo_off[d->args[0]] >= 0 &&
                     memo_off[d->args[0]] + 8 <= kMaxCbufferBytes;
            }
        }
        memo[vid] = ok ? 1 : 2;
        memo_off[vid] = off;
        return ok;
    };
    // Words of a hoistable load result (0: not a scalar / small vector / pointer).
    auto load_words = [&](uint32_t tid) -> uint32_t {
        if (tid >= mod.types.size()) return 0;
        const AirType& t = mod.types[tid];
        switch (t.kind) {
            case AirType::Int:
            case AirType::Float:
            case AirType::Half:
            case AirType::Double:
                return t.bits > 32 || t.kind == AirType::Double ? 2u : 1u;
            case AirType::Pointer:
                return 2;
            case AirType::Vector: {
                const uint64_t bytes = air_type_byte_size(mod, tid);
                if (t.elems.empty() || bytes > 16) return 0;
                const AirType::Kind ek = type_kind(t.elems[0]);
                if (ek != AirType::Int && ek != AirType::Float && ek != AirType::Half) return 0;
                return static_cast<uint32_t>((bytes + 3) / 4);
            }
            default:
                return 0;
        }
    };

    // A load of `w` words from constant memory at a uniform address within the cbuffer limit (scalar, small vector or
    // pointer result).
    auto uniform_const_load = [&](const AirInst& in) -> bool {
        if (in.rec_code != 20 /* LOAD */ || in.args.empty() || in.val_idx >= nv) return false;
        const uint32_t w = load_words(in.explicit_type);
        if (w == 0 || ptr_as(ptr_as, in.args[0], 0) != 2 || !uniform_addr(uniform_addr, in.args[0], 0)) return false;
        const int64_t off = memo_off[in.args[0]];
        return off >= 0 && off + 4 * static_cast<int64_t>(w) <= kMaxCbufferBytes;
    };

    std::vector<uint8_t> hoist(ni, 0);
    uint32_t budget = kHoistBudgetWords, n_loads = 0, n_words = 0;
    // Marks the not-yet-hoisted address chain of `vid` (outside the entry block); returns the load words it adds.
    auto chain_words = [&](auto& self, uint32_t vid, std::vector<int32_t>& out, int depth) -> uint32_t {
        if (depth > 32) return 0;
        const AirInst* d = inst_of(vid);
        if (d == nullptr || d->bb_idx == 0) return 0;
        const int32_t ii = def[vid];
        if (hoist[static_cast<size_t>(ii)] || std::find(out.begin(), out.end(), ii) != out.end()) return 0;
        uint32_t w = d->rec_code == 20 /* LOAD */ ? load_words(d->explicit_type) : 0;
        if (!d->args.empty()) w += self(self, d->args[0], out, depth + 1);
        out.push_back(ii);
        return w;
    };
    if (mod.num_bbs > 1) {
        for (size_t i = 0; i < ni; ++i) {
            const AirInst& in = mod.insts[i];
            if (in.bb_idx == 0 || hoist[i] || !uniform_const_load(in)) continue;
            std::vector<int32_t> chain;
            const uint32_t cw = chain_words(chain_words, in.val_idx, chain, 0);
            if (cw > budget) continue;
            budget -= cw;
            n_words += cw;
            for (int32_t c : chain) {
                hoist[static_cast<size_t>(c)] = 1;
                if (mod.insts[static_cast<size_t>(c)].rec_code == 20 /* LOAD */) ++n_loads;
            }
        }
    }

    // Entry-block terminator (the entry block is the leading run of bb_idx 0 instructions).
    int32_t term = -1;
    for (size_t i = 0; i < ni && mod.insts[i].bb_idx == 0; ++i) {
        const uint32_t rc = mod.insts[i].rec_code;
        if (rc == 10 /* RET */ || rc == 11 /* BR */ || rc == 12 /* SWITCH */ || rc == 15 /* UNREACHABLE */) {
            term = static_cast<int32_t>(i);
        }
    }
    if (term < 0) return;

    // Level ordering of the uniform constant-load chains (0.1.92). Argument-buffer code chases pointers
    // (buffer -> argument buffer -> nested argument buffer -> cbuffer), and the AIR interleaves the levels: load a
    // pointer from A, dereference it, load the next field of A, dereference that, ... Turnip moves these uniform loads
    // into the preamble, which one fiber runs per draw before any wave of the draw, and ir3 issues them in that
    // program order with a (sy) wait before each dependent use. Fields of A that were ready after the first round
    // were requested in rounds 3, 4 and 5 (fs:ebb0b26502a1: A+0, A+88, A+64), so the preamble waited 9-14 memory
    // round trips per FS and 6-11 per VS (IR3 dumps of 15 pipelines). That chain is the fixed per-draw cost of the
    // G-buffer: 5.7 us per draw on top of 1.4 ns per vertex (log 185457; shadow draws without FS: 2 us). Placing
    // every chain member right after the chain members it depends on, level by level (all loads whose address
    // needs k loaded pointers before those needing k + 1), makes each preamble round issue every load that is
    // already addressable, so the number of rounds becomes the real pointer depth.
    //
    // Chain members: entry-block instructions whose value is a uniform constant address (GEP / pointer bitcast /
    // pointer loaded from constant memory) or a uniform constant load, plus the hoisted instructions. They depend
    // only on parameters, constants and each other, and constant memory is read-only for the draw, so moving them to
    // the top of the entry block keeps the semantics. Their values become live from the top of the shader; the
    // preamble normally takes them, and kLevelBudgetWords bounds the data loads moved (pointer loads are always
    // moved: they set the depth).
    constexpr uint32_t kLevelBudgetWords = 256;
    std::vector<uint8_t> in_c(ni, 0);
    auto is_ptr_value_inst = [&](const AirInst& in) {
        if (in.val_idx >= nv) return false;
        // GEP values carry their source element type, not a pointer type: uniform_addr checks the base and the
        // constant offsets (GEP) or the pointer result type (bitcast).
        if (in.rec_code == 43 /* GEP */ || (in.rec_code == 3 /* CAST */ && in.op_kind == 11 /* BITCAST */)) {
            return uniform_addr(uniform_addr, in.val_idx, 0);
        }
        return false;
    };
    uint32_t leaf_words = 0;
    for (int32_t i = 0; i < term; ++i) {
        const AirInst& in = mod.insts[static_cast<size_t>(i)];
        if (uniform_const_load(in)) {
            in_c[static_cast<size_t>(i)] = 1;
            if (type_kind(in.explicit_type) != AirType::Pointer) leaf_words += load_words(in.explicit_type);
        } else if (is_ptr_value_inst(in)) {
            in_c[static_cast<size_t>(i)] = 1;
        }
    }
    if (leaf_words + n_words > kLevelBudgetWords) {
        // Too much data to keep live from the top: move only the pointer skeleton (pointer loads and addresses).
        for (int32_t i = 0; i < term; ++i) {
            const AirInst& in = mod.insts[static_cast<size_t>(i)];
            if (in_c[static_cast<size_t>(i)] && in.rec_code == 20 /* LOAD */ && type_kind(in.explicit_type) != AirType::Pointer) {
                in_c[static_cast<size_t>(i)] = 0;
            }
        }
    }
    for (size_t i = 0; i < ni; ++i) {
        if (hoist[i]) in_c[i] = 1;
    }
    // Closure: a member whose operand is an instruction outside the set stays where it is (fixpoint).
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t i = 0; i < ni; ++i) {
            if (!in_c[i]) continue;
            for (uint32_t a : mod.insts[i].args) {
                if (a < nv && def[a] >= 0 && !in_c[static_cast<size_t>(def[a])]) {
                    in_c[i] = 0;
                    hoist[i] = 0;
                    changed = true;
                    break;
                }
            }
        }
    }
    // Level = number of loads on the longest operand path (a load is one level above its address).
    std::vector<int32_t> level(ni, -1);
    auto level_of = [&](auto& self, size_t ii, int depth) -> int32_t {
        if (level[ii] >= 0 || depth > 64) return std::max<int32_t>(level[ii], 0);
        int32_t lv = 0;
        for (uint32_t a : mod.insts[ii].args) {
            if (a < nv && def[a] >= 0 && in_c[static_cast<size_t>(def[a])]) {
                lv = std::max(lv, self(self, static_cast<size_t>(def[a]), depth + 1));
            }
        }
        if (mod.insts[ii].rec_code == 20 /* LOAD */) ++lv;
        level[ii] = lv;
        return lv;
    };
    int32_t max_level = 0;
    size_t n_c = 0;
    for (size_t i = 0; i < ni; ++i) {
        if (!in_c[i]) continue;
        max_level = std::max(max_level, level_of(level_of, i, 0));
        ++n_c;
    }
    if (n_c == 0) return;

    // New order: chain members by level (operands first, original order within a level), the rest of the entry
    // block, the entry terminator, the other blocks without the hoisted instructions.
    std::vector<uint32_t> order;
    order.reserve(ni);
    std::vector<uint8_t> placed(ni, 0);
    auto place = [&](auto& self, uint32_t ii) -> void {
        if (placed[ii]) return;
        placed[ii] = 1;
        for (uint32_t a : mod.insts[ii].args) {
            if (a < nv && def[a] >= 0 && in_c[static_cast<size_t>(def[a])]) self(self, static_cast<uint32_t>(def[a]));
        }
        order.push_back(ii);
    };
    for (int32_t lv = 0; lv <= max_level; ++lv) {
        for (size_t i = 0; i < ni; ++i) {
            if (in_c[i] && level[i] == lv) place(place, static_cast<uint32_t>(i));
        }
    }
    for (int32_t i = 0; i < term; ++i) {
        if (!in_c[static_cast<size_t>(i)]) order.push_back(static_cast<uint32_t>(i));
    }
    order.push_back(static_cast<uint32_t>(term));
    for (size_t i = static_cast<size_t>(term) + 1; i < ni; ++i) {
        if (!in_c[i]) order.push_back(static_cast<uint32_t>(i));
    }
    if (order.size() != ni) return;  // defensive: never drop or duplicate an instruction
    std::vector<AirInst> insts;
    insts.reserve(ni);
    for (uint32_t ii : order) {
        insts.push_back(std::move(mod.insts[ii]));
        if (in_c[ii]) insts.back().bb_idx = 0;
    }
    mod.insts = std::move(insts);
    mod.entry_uniform_prefix = static_cast<uint32_t>(n_c);  // `order` starts with exactly the n_c chain members
    MLR_LOGD("AIR2SPV", "%s: hoisted %u uniform constant loads (%u words) into the entry block; %zu chain members in %d "
             "load levels moved to its top", fn_name.c_str(), n_loads, n_words, n_c, max_level);
}

}  // namespace machlator::gfx::metal::air
