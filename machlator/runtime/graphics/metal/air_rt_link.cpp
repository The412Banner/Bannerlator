// Ray tracing at the AIR level (air_module.hpp: rt_link).
//
// The game's ray-generation kernels (rgs_*, Metal Shader Converter output) trace with one intrinsic,
// air.intersect.instancing.triangle_data.world_space_data, and reach their miss / closest-hit / any-hit functions
// through function pointers taken from a visible function table. Vulkan on the target phones has ray queries only
// and SPIR-V has no function pointers, so before lowering the kernel is rewritten into one plain function:
//   1. the modules of the pipeline's linked functions are merged into the kernel's (types, module-level values);
//   2. air.intersect becomes a loop of mlr.rq.* pseudo-calls, which the lowering turns into OpRayQuery* one to one;
//      a candidate triangle runs the intersection function its instance names in the intersection function table;
//   3. an indirect call becomes a switch over the function's id with a direct call per candidate of that signature;
//   4. every direct call to a linked function is replaced by a copy of its body.
// The ray's payload is a pointer to a local of the kernel, so an inlined body works on it through the ordinary
// local-pointer lowering. Evidence for every assumption below: docs/raytracing.md, section 5.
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

namespace {

struct RtCallable {
    std::string name;
    bool is_intersection = false;        // !air.intersection: Metal calls it per candidate, not through a pointer
    AirModule mod;                       // as decoded, in its own numbering
    std::vector<uint32_t> type_map;      // its type ids -> the kernel's
    std::vector<uint32_t> value_map;     // its module-level value ids -> the kernel's
    uint32_t first_local = 0;            // its first function-local value: parameter 0
    uint32_t fn_val = 0;                 // the function as a value of the kernel's module
    uint32_t ret_type = 0;               // kernel type ids
    std::vector<uint32_t> param_types;
    std::vector<std::string> param_sem;  // intersection functions: the air.* semantic of each parameter
    // Per parameter: the struct types (kernel ids) the function addresses that pointer as, i.e. the source types of
    // its GEPs on it. For the payload this is { header, the function's own Payload struct }.
    std::vector<std::vector<uint32_t>> param_views;
};

uint32_t rt_merge_type(AirModule& dst, const AirModule& src, uint32_t tid, std::vector<uint32_t>& map) {
    if (tid >= src.types.size()) return 0;
    if (map[tid] != UINT32_MAX) return map[tid];
    AirType t = src.types[tid];
    for (uint32_t& e : t.elems) e = rt_merge_type(dst, src, e, map);
    if (t.kind == AirType::Pointer && !t.is_opaque_ptr) t.pointee = rt_merge_type(dst, src, t.pointee, map);
    // Struct names do not take part: the lowering never looks at them, and the same payload struct carries a
    // different name in the kernel's module and in a hit function's.
    for (uint32_t i = 0; i < dst.types.size(); ++i) {
        const AirType& o = dst.types[i];
        if (o.kind == t.kind && o.bits == t.bits && o.count == t.count && o.addrspace == t.addrspace &&
            o.is_opaque_ptr == t.is_opaque_ptr && o.packed == t.packed && o.elems == t.elems &&
            (t.kind != AirType::Pointer || t.is_opaque_ptr || o.pointee == t.pointee)) {
            return map[tid] = i;
        }
    }
    dst.types.push_back(std::move(t));
    return map[tid] = static_cast<uint32_t>(dst.types.size() - 1);
}

// A non-pointer type of m itself (its element ids are already m's): found or appended.
uint32_t rt_type(AirModule& m, const AirType& want) {
    for (uint32_t i = 0; i < m.types.size(); ++i) {
        const AirType& o = m.types[i];
        if (o.kind == want.kind && o.bits == want.bits && o.count == want.count && o.addrspace == want.addrspace &&
            o.is_opaque_ptr == want.is_opaque_ptr && o.packed == want.packed && o.elems == want.elems) {
            return i;
        }
    }
    m.types.push_back(want);
    return static_cast<uint32_t>(m.types.size() - 1);
}

uint32_t rt_scalar(AirModule& m, AirType::Kind kind, uint32_t bits) {
    AirType t;
    t.kind = kind;
    t.bits = bits;
    return rt_type(m, t);
}

uint32_t rt_fn_type(AirModule& m, uint32_t ret, const std::vector<uint32_t>& params) {
    AirType t;
    t.kind = AirType::Function;
    t.elems.push_back(ret);
    t.elems.insert(t.elems.end(), params.begin(), params.end());
    return rt_type(m, t);
}

// The air.* semantic of each parameter of an intersection function (!air.intersection = !{fn, outputs, inputs, ...},
// an input = !{i32 index, !"air.<semantic>", ...}).
std::vector<std::string> rt_intersection_semantics(const AirModule& m, size_t params) {
    std::vector<std::string> out(params);
    const auto it = m.named_md.find("air.intersection");
    if (it == m.named_md.end() || it->second.empty() || it->second[0] >= m.md_nodes.size()) return out;
    const AirMdNode& root = m.md_nodes[it->second[0]];
    if (root.elems.size() < 3 || root.elems[2] == 0 || root.elems[2] > m.md_nodes.size()) return out;
    for (uint32_t e : m.md_nodes[root.elems[2] - 1].elems) {
        if (e == 0 || e > m.md_nodes.size()) continue;
        const AirMdNode& arg = m.md_nodes[e - 1];
        if (arg.elems.size() < 2 || arg.elems[0] == 0 || arg.elems[0] > m.md_nodes.size() || arg.elems[1] == 0 ||
            arg.elems[1] > m.md_nodes.size()) {
            continue;
        }
        const AirMdNode& idx = m.md_nodes[arg.elems[0] - 1];
        if (!idx.is_val || idx.val_idx >= m.values.size()) continue;
        const uint64_t i = m.values[idx.val_idx].u_val;
        if (i < params) out[i] = m.md_nodes[arg.elems[1] - 1].str;
    }
    return out;
}

// Two types of m with the same layout (struct names aside: a module may hold two such structs under two ids).
bool rt_same_type(const AirModule& m, uint32_t a, uint32_t b, int depth = 0) {
    if (a == b) return true;
    if (a >= m.types.size() || b >= m.types.size() || depth > 16) return false;
    const AirType& x = m.types[a];
    const AirType& y = m.types[b];
    if (x.kind != y.kind || x.bits != y.bits || x.count != y.count || x.addrspace != y.addrspace ||
        x.is_opaque_ptr != y.is_opaque_ptr || x.packed != y.packed || x.elems.size() != y.elems.size()) {
        return false;
    }
    for (size_t i = 0; i < x.elems.size(); ++i) {
        if (!rt_same_type(m, x.elems[i], y.elems[i], depth + 1)) return false;
    }
    return x.kind != AirType::Pointer || x.is_opaque_ptr || rt_same_type(m, x.pointee, y.pointee, depth + 1);
}

bool rt_is_function(const AirModule& m, const AirValue& v) {
    return v.kind == AirValue::Global && v.type_id < m.types.size() && m.types[v.type_id].kind == AirType::Function;
}

// Decodes a linked function and brings its types and module-level values into the kernel's module `k`.
// `decls`: the function declarations of k by name (kept up to date here).
bool rt_import(AirModule& k, const MetallibFunction& fn, RtCallable& c,
               std::unordered_map<std::string, uint32_t>& decls, std::string& err) {
    if (!decode_air_module(fn, c.mod, err)) {
        err = "linked function " + fn.name + ": " + err;
        return false;
    }
    const AirModule& s = c.mod;
    c.name = fn.name;
    c.is_intersection = s.named_md.count("air.intersection") != 0;
    c.first_local = s.first_local_value;
    c.type_map.assign(s.types.size(), UINT32_MAX);
    for (uint32_t t = 0; t < s.types.size(); ++t) rt_merge_type(k, s, t, c.type_map);

    c.value_map.assign(c.first_local, 0);
    std::vector<uint32_t> appended;
    for (uint32_t v = 0; v < c.first_local; ++v) {
        const AirValue& sv = s.values[v];
        // A declaration (an air.* intrinsic) is the kernel's declaration of that name. A defined function is always
        // new: two linked variants may carry the same name.
        const bool is_decl = rt_is_function(s, sv) && sv.init_id != 0;
        if (is_decl) {
            if (const auto it = decls.find(sv.name); it != decls.end()) {
                c.value_map[v] = it->second;
                continue;
            }
            decls[sv.name] = static_cast<uint32_t>(k.values.size());
        }
        AirValue nv = sv;
        nv.type_id = c.type_map[sv.type_id];
        c.value_map[v] = static_cast<uint32_t>(k.values.size());
        appended.push_back(v);
        k.values.push_back(std::move(nv));
    }
    for (uint32_t v : appended) {  // operands of constants and initializers, now that every value has its place
        AirValue& nv = k.values[c.value_map[v]];
        const AirValue& sv = s.values[v];
        for (uint32_t& e : nv.elems) {
            if (e < c.first_local) e = c.value_map[e];
        }
        if (nv.ce_src_elem_ty != UINT32_MAX && nv.ce_src_elem_ty < c.type_map.size()) {
            nv.ce_src_elem_ty = c.type_map[nv.ce_src_elem_ty];
        }
        if (sv.kind == AirValue::Global && !rt_is_function(s, sv) && sv.init_id != 0 && sv.init_id - 1 < c.first_local) {
            nv.init_id = c.value_map[sv.init_id - 1] + 1;
        }
    }
    if (s.entry_fn_val_idx >= c.first_local) {
        err = "linked function " + fn.name + ": no function value";
        return false;
    }
    c.fn_val = c.value_map[s.entry_fn_val_idx];
    const AirType& ft = s.types[s.values[s.entry_fn_val_idx].type_id];
    c.ret_type = c.type_map[ft.elems[0]];
    for (size_t p = 1; p < ft.elems.size(); ++p) c.param_types.push_back(c.type_map[ft.elems[p]]);
    if (c.is_intersection) c.param_sem = rt_intersection_semantics(s, c.param_types.size());
    c.param_views.resize(c.param_types.size());
    std::unordered_map<uint32_t, uint32_t> alias;  // pointer cast -> the parameter it is a cast of
    for (const AirInst& in : s.insts) {
        if (in.args.empty() || (in.rec_code != 3 /* CAST */ && in.rec_code != 43 /* GEP */)) continue;
        uint32_t src = in.args[0];
        if (const auto it = alias.find(src); it != alias.end()) src = it->second;
        if (src < c.first_local || src - c.first_local >= c.param_types.size()) continue;
        const uint32_t p = src - c.first_local;
        if (in.rec_code == 3) {
            if (in.val_idx != ~0u) alias[in.val_idx] = src;
        } else if (in.explicit_type < s.types.size() && s.types[in.explicit_type].kind == AirType::Struct) {
            const uint32_t view = c.type_map[in.explicit_type];
            if (std::find(c.param_views[p].begin(), c.param_views[p].end(), view) == c.param_views[p].end()) {
                c.param_views[p].push_back(view);
            }
        }
    }
    return true;
}

// The kernel's function as editable blocks. While editing, every block reference (branch and switch targets, phi
// predecessors) is a key into `blocks`; commit() lays the blocks out in `order` and renumbers.
struct RtEditor {
    AirModule& m;
    std::vector<std::vector<AirInst>> blocks;
    std::vector<uint32_t> order;

    explicit RtEditor(AirModule& mod) : m(mod) {
        blocks.resize(m.num_bbs);
        for (AirInst& in : m.insts) {
            if (in.bb_idx >= blocks.size()) blocks.resize(in.bb_idx + 1);
            blocks[in.bb_idx].push_back(std::move(in));
        }
        for (uint32_t b = 0; b < blocks.size(); ++b) order.push_back(b);
        m.insts.clear();
    }
    uint32_t add_block(uint32_t after) {
        blocks.emplace_back();
        const uint32_t key = static_cast<uint32_t>(blocks.size() - 1);
        order.insert(std::find(order.begin(), order.end(), after) + 1, key);
        return key;
    }
    // Moves the instructions from `pos` on into a new block right after `key`. The terminator goes with them, so
    // the successors' phis now come from the new block.
    uint32_t split(uint32_t key, size_t pos) {
        const uint32_t tail = add_block(key);
        auto& src = blocks[key];
        blocks[tail].assign(std::make_move_iterator(src.begin() + static_cast<std::ptrdiff_t>(pos)),
                            std::make_move_iterator(src.end()));
        src.erase(src.begin() + static_cast<std::ptrdiff_t>(pos), src.end());
        for (auto& b : blocks) {
            for (AirInst& in : b) {
                if (in.rec_code != 16 /* PHI */) continue;
                for (auto& inc : in.phi_incoming) {
                    if (inc.second == key) inc.second = tail;
                }
            }
        }
        return tail;
    }
    void commit() {
        std::vector<uint32_t> pos(blocks.size(), 0);
        for (uint32_t i = 0; i < order.size(); ++i) pos[order[i]] = i;
        for (uint32_t key : order) {
            for (AirInst& in : blocks[key]) {
                in.bb_idx = pos[key];
                if (in.rec_code == 11 /* BR: [target] or [if true, if false, condition] */) {
                    if (!in.args.empty()) in.args[0] = pos[in.args[0]];
                    if (in.args.size() >= 3) in.args[1] = pos[in.args[1]];
                } else if (in.rec_code == 12 /* SWITCH */) {
                    if (in.args.size() >= 2) in.args[1] = pos[in.args[1]];
                    for (auto& c : in.switch_cases) c.second = pos[c.second];
                } else if (in.rec_code == 16 /* PHI */) {
                    for (auto& inc : in.phi_incoming) inc.second = pos[inc.second];
                }
                m.insts.push_back(std::move(in));
            }
        }
        m.num_bbs = static_cast<uint32_t>(order.size());
    }
};

struct RtCtx {
    AirModule& m;
    RtEditor& ed;
    const std::vector<RtCallable>& fns;
    std::unordered_map<std::string, uint32_t>& decls;  // function declarations of m by name
    uint32_t t_void, t_i1, t_i32, t_f32;
    // What the rewrite did (logged once per kernel).
    uint32_t n_traces = 0, n_indirect = 0, n_orphan = 0, n_inlined = 0;
    std::vector<uint32_t> use_count;  // per linked function: copies of its body

    uint32_t new_value(uint32_t type) {
        AirValue v;
        v.kind = AirValue::Inst;
        v.type_id = type;
        m.values.push_back(std::move(v));
        return static_cast<uint32_t>(m.values.size() - 1);
    }
    uint32_t constant(uint32_t type, uint64_t value, bool null = false) {
        AirValue v;
        v.kind = AirValue::Const;
        v.type_id = type;
        v.u_val = value;
        v.i_val = static_cast<int64_t>(value);
        v.is_null = null;
        m.values.push_back(std::move(v));
        return static_cast<uint32_t>(m.values.size() - 1);
    }
    // The declaration of a pseudo-function the lowering knows by name.
    uint32_t pseudo(const char* name, uint32_t ret, const std::vector<uint32_t>& params) {
        if (const auto it = decls.find(name); it != decls.end()) return it->second;
        decls[name] = static_cast<uint32_t>(m.values.size());
        AirValue v;
        v.kind = AirValue::Global;
        v.name = name;
        v.type_id = rt_fn_type(m, ret, params);
        v.init_id = 1;  // a declaration
        m.values.push_back(std::move(v));
        return static_cast<uint32_t>(m.values.size() - 1);
    }
    AirInst call(uint32_t fn, std::vector<uint32_t> args, uint32_t ret) {
        AirInst in;
        in.rec_code = 34;
        in.callee_val_idx = fn;
        in.args = std::move(args);
        in.explicit_type = ret;
        in.val_idx = ret == t_void ? ~0u : new_value(ret);
        return in;
    }
    AirInst call(const char* name, std::vector<uint32_t> args, uint32_t ret) {
        std::vector<uint32_t> pt;
        for (uint32_t a : args) pt.push_back(m.values[a].type_id);
        return call(pseudo(name, ret, pt), std::move(args), ret);
    }
    static AirInst br(uint32_t target) {
        AirInst in;
        in.rec_code = 11;
        in.val_idx = ~0u;
        in.args = {target};
        return in;
    }
    static AirInst br(uint32_t cond, uint32_t if_true, uint32_t if_false) {
        AirInst in;
        in.rec_code = 11;
        in.val_idx = ~0u;
        in.args = {if_true, if_false, cond};
        return in;
    }
    AirInst phi(uint32_t type, std::vector<std::pair<int64_t, uint32_t>> incoming, uint32_t val_idx) {
        AirInst in;
        in.rec_code = 16;
        in.explicit_type = type;
        in.phi_incoming = std::move(incoming);
        in.val_idx = val_idx;
        return in;
    }
    AirInst extract(uint32_t agg, uint32_t index, uint32_t type) {
        AirInst in;
        in.rec_code = 26;
        in.args = {agg};
        in.indices = {index};
        in.explicit_type = type;
        in.val_idx = new_value(type);
        return in;
    }
    bool same_or_pointers(uint32_t a, uint32_t b) const {
        return a == b || (m.types[a].kind == AirType::Pointer && m.types[b].kind == AirType::Pointer);
    }
    // Can `value` be the argument of a parameter of type `param`? A pointer parameter takes anything: the type an
    // AirValue carries says nothing for pointers (an alloca's is the type of its size operand, a GEP's is its
    // source element type). The game's function kinds differ in their parameter counts anyway (2, 19, 20, 21).
    bool fits_param(uint32_t param, uint32_t value) const {
        return m.types[param].kind == AirType::Pointer || param == m.values[value].type_id;
    }
    // Pointer casts seen so far (value -> its operand), to find the alloca behind a pointer argument.
    std::unordered_map<uint32_t, uint32_t> cast_of;
    void note(const AirInst& in) {
        if (in.rec_code == 3 /* CAST */ && in.val_idx != ~0u && !in.args.empty()) cast_of[in.val_idx] = in.args[0];
    }
    // Does the function address its pointer parameters the way the arguments are laid out? Every function has its
    // own payload struct ({ float } for a shadow ray, { float3, float, int } for a diffuse one, ...), and a miss
    // function of another payload has the very same signature (ptr, i32): what tells them apart is the struct the
    // function's GEPs name against the struct the kernel allocated. Both are { header, payload }; they agree when
    // the payload structs are the same type, or the function's is empty (an intersection wrapper: header only).
    bool payload_fits(const RtCallable& c, const std::vector<uint32_t>& args) const {
        for (size_t p = 0; p < args.size() && p < c.param_views.size(); ++p) {
            uint32_t v = args[p];
            for (int hops = 0; hops < 8; ++hops) {
                const auto it = cast_of.find(v);
                if (it == cast_of.end()) break;
                v = it->second;
            }
            const uint32_t local = m.values[v].local_alloca_elem_air_type;
            if (local == 0 || local >= m.types.size()) continue;  // not a local of the kernel: nothing to compare
            const AirType& have = m.types[local];
            if (have.kind != AirType::Struct || have.elems.size() != 2) continue;
            for (uint32_t view : c.param_views[p]) {
                const AirType& want = m.types[view];
                if (want.elems.size() != 2) continue;
                const AirType& wp = m.types[want.elems[1]];
                if (want.elems[1] != have.elems[1] && !(wp.kind == AirType::Struct && wp.elems.empty())) return false;
            }
        }
        return true;
    }
};

// Replaces the direct call at blocks[key][pos] by a copy of the callee's body.
bool rt_inline(RtCtx& x, uint32_t key, size_t pos, const RtCallable& c, std::string& err) {
    AirInst call = std::move(x.ed.blocks[key][pos]);
    x.ed.blocks[key].erase(x.ed.blocks[key].begin() + static_cast<std::ptrdiff_t>(pos));
    const uint32_t cont = x.ed.split(key, pos);
    const AirModule& s = c.mod;
    if (call.args.size() != c.param_types.size()) {
        err = "call of linked function " + c.name + " with " + std::to_string(call.args.size()) + " arguments";
        return false;
    }
    const uint32_t local0 = c.first_local + static_cast<uint32_t>(c.param_types.size());
    const uint32_t base = static_cast<uint32_t>(x.m.values.size());
    auto xv = [&](uint32_t id) -> uint32_t {
        if (id < c.first_local) return c.value_map[id];
        if (id < local0) return call.args[id - c.first_local];
        return base + (id - local0);
    };
    auto xt = [&](uint32_t t) -> uint32_t { return t < c.type_map.size() ? c.type_map[t] : t; };
    for (uint32_t id = local0; id < s.values.size(); ++id) {  // the callee's own constants and instruction values
        AirValue v = s.values[id];
        v.type_id = xt(v.type_id);
        if (v.local_alloca_elem_air_type != 0) v.local_alloca_elem_air_type = xt(v.local_alloca_elem_air_type);
        for (uint32_t& e : v.elems) e = xv(e);
        if (v.ce_src_elem_ty != UINT32_MAX) v.ce_src_elem_ty = xt(v.ce_src_elem_ty);
        x.m.values.push_back(std::move(v));
    }
    if (s.has_fwd_ref) {
        x.m.has_fwd_ref = true;
        for (const auto& [id, ty] : s.fwd_ref_types) x.m.fwd_ref_types[xv(id)] = xt(ty);
    }

    std::vector<uint32_t> bk(std::max<uint32_t>(s.num_bbs, 1));
    uint32_t anchor = key;
    for (uint32_t& b : bk) anchor = b = x.ed.add_block(anchor);
    std::vector<std::pair<int64_t, uint32_t>> rets;
    for (const AirInst& si : s.insts) {
        AirInst in = si;
        const uint32_t b = bk[si.bb_idx];
        in.explicit_type = xt(si.explicit_type);
        if (si.rec_code == 19 /* ALLOCA */ && si.op_kind != 0) in.op_kind = xt(si.op_kind);
        if (si.val_idx != ~0u) in.val_idx = xv(si.val_idx);
        if (si.callee_val_idx != ~0u) in.callee_val_idx = xv(si.callee_val_idx);
        switch (si.rec_code) {
            case 10: /* RET */
                rets.emplace_back(si.args.empty() ? -1 : static_cast<int64_t>(xv(si.args[0])), b);
                in = RtCtx::br(cont);
                break;
            case 11: /* BR */
                if (in.args.size() == 1) {
                    in.args[0] = bk[si.args[0]];
                } else if (in.args.size() >= 3) {
                    in.args = {bk[si.args[0]], bk[si.args[1]], xv(si.args[2])};
                }
                break;
            case 12: /* SWITCH */
                if (in.args.size() >= 2) in.args = {xv(si.args[0]), bk[si.args[1]]};
                for (auto& sc : in.switch_cases) sc.second = bk[sc.second];
                break;
            case 16: /* PHI */
                for (auto& inc : in.phi_incoming) {
                    if (inc.first >= 0) inc.first = xv(static_cast<uint32_t>(inc.first));
                    inc.second = bk[inc.second];
                }
                break;
            default:
                for (uint32_t& a : in.args) a = xv(a);
                break;
        }
        x.note(in);
        x.ed.blocks[b].push_back(std::move(in));
    }
    x.ed.blocks[key].push_back(RtCtx::br(bk[0]));
    if (call.val_idx != ~0u) {
        if (rets.empty()) {
            err = "linked function " + c.name + " never returns";
            return false;
        }
        auto& cb = x.ed.blocks[cont];
        cb.insert(cb.begin(), x.phi(call.explicit_type, std::move(rets), call.val_idx));
    }
    return true;
}

// `call %pointer(args)`: a switch over the function's id with a direct call of every linked visible function whose
// signature fits. The pointer is what air.get_function_pointer_visible_function_table returned.
void rt_expand_indirect(RtCtx& x, uint32_t key, size_t pos) {
    AirInst call = std::move(x.ed.blocks[key][pos]);
    x.ed.blocks[key].erase(x.ed.blocks[key].begin() + static_cast<std::ptrdiff_t>(pos));
    const uint32_t cont = x.ed.split(key, pos);
    AirInst sel = x.call("mlr.rt.fn_id", {call.callee_val_idx}, x.t_i32);
    AirInst sw;
    sw.rec_code = 12;
    sw.val_idx = ~0u;
    sw.explicit_type = x.t_i32;
    sw.args = {sel.val_idx, cont};
    std::vector<std::pair<int64_t, uint32_t>> results;
    uint32_t anchor = key;
    for (size_t i = 0; i < x.fns.size(); ++i) {
        const RtCallable& c = x.fns[i];
        bool fits = !c.is_intersection && c.param_types.size() == call.args.size() &&
                    x.same_or_pointers(c.ret_type, call.explicit_type);
        for (size_t p = 0; fits && p < call.args.size(); ++p) fits = x.fits_param(c.param_types[p], call.args[p]);
        if (!fits || !x.payload_fits(c, call.args)) continue;
        const uint32_t blk = anchor = x.ed.add_block(anchor);
        AirInst direct = x.call(c.fn_val, call.args, call.explicit_type);
        if (direct.val_idx != ~0u) results.emplace_back(direct.val_idx, blk);
        x.ed.blocks[blk].push_back(std::move(direct));
        x.ed.blocks[blk].push_back(RtCtx::br(cont));
        sw.switch_cases.emplace_back(i + 1, blk);
    }
    ++x.n_indirect;
    if (sw.switch_cases.empty()) {
        ++x.n_orphan;
        // Why nothing fits, for the linked functions of the same arity (the likely intended targets).
        bool same_arity = false;
        for (const RtCallable& c : x.fns) same_arity = same_arity || (!c.is_intersection && c.param_types.size() == call.args.size());
        if (!same_arity) {
            MLR_LOGD("AIR2SPV", "indirect call with %zu arguments (returns type kind %d): no linked function takes "
                     "that many", call.args.size(), static_cast<int>(x.m.types[call.explicit_type].kind));
        }
        for (const RtCallable& c : x.fns) {
            if (c.is_intersection || c.param_types.size() != call.args.size()) continue;
            int bad = x.same_or_pointers(c.ret_type, call.explicit_type) ? -2 : -1;
            for (size_t p = 0; bad == -2 && p < call.args.size(); ++p) {
                if (!x.fits_param(c.param_types[p], call.args[p])) bad = static_cast<int>(p);
            }
            MLR_LOGD("AIR2SPV", "indirect call with %zu arguments: %s does not fit at %d (-1 = return type): "
                     "parameter type %u (kind %d), argument type %u (kind %d)", call.args.size(), c.name.c_str(), bad,
                     bad >= 0 ? c.param_types[bad] : c.ret_type,
                     static_cast<int>(x.m.types[bad >= 0 ? c.param_types[bad] : c.ret_type].kind),
                     bad >= 0 ? x.m.values[call.args[bad]].type_id : call.explicit_type,
                     static_cast<int>(x.m.types[bad >= 0 ? x.m.values[call.args[bad]].type_id : call.explicit_type].kind));
        }
    }
    x.ed.blocks[key].push_back(std::move(sel));
    x.ed.blocks[key].push_back(std::move(sw));
    if (call.val_idx != ~0u) {
        results.emplace_back(x.constant(call.explicit_type, 0, true), key);  // no function of that id
        auto& cb = x.ed.blocks[cont];
        cb.insert(cb.begin(), x.phi(call.explicit_type, std::move(results), call.val_idx));
    }
}

// The air.intersect call at blocks[key][pos] becomes
//     init ; loop { if (!proceed) break; <candidate triangle: intersection function or accept> } ; result
bool rt_expand_intersect(RtCtx& x, uint32_t key, size_t pos, std::string& err) {
    AirInst call = std::move(x.ed.blocks[key][pos]);
    x.ed.blocks[key].erase(x.ed.blocks[key].begin() + static_cast<std::ptrdiff_t>(pos));
    // (origin, direction, min, max, accel, mask, intersection function table, payload, i64 payload size,
    //  i32 x9 options, i1 x2 options). Of the options the game varies three; the rest must be what all 338 calls
    // in the static cache pass, since their meaning was not established.
    if (call.args.size() != 20) {
        err = "air.intersect with " + std::to_string(call.args.size()) + " arguments";
        return false;
    }
    const auto& a = call.args;
    auto is_const = [&](uint32_t v, uint64_t want) {
        const AirValue& cv = x.m.values[v];
        return cv.kind == AirValue::Const && !cv.is_undef && (cv.is_null ? 0 : cv.u_val) == want;
    };
    static const struct {
        uint32_t arg;
        uint64_t value;
    } kFixed[] = {{9, 0}, {11, 2}, {12, 0}, {14, 3}, {15, 0}, {16, 0}, {17, 0}, {18, 0}};
    for (const auto& f : kFixed) {
        if (!is_const(a[f.arg], f.value)) {
            err = "air.intersect option " + std::to_string(f.arg) + " is not " + std::to_string(f.value);
            return false;
        }
    }
    for (uint32_t opt : {10u, 13u}) {  // triangle cull mode, forced opacity: constants 0..2
        if (!is_const(a[opt], 0) && !is_const(a[opt], 1) && !is_const(a[opt], 2)) {
            err = "air.intersect option " + std::to_string(opt) + " is not a constant 0..2";
            return false;
        }
    }

    const uint32_t done = x.ed.split(key, pos);
    const uint32_t loop = x.ed.add_block(key);
    const uint32_t cand = x.ed.add_block(loop);
    uint32_t anchor = cand;
    auto next_block = [&]() { return anchor = x.ed.add_block(anchor); };
    auto push = [&](uint32_t blk, AirInst in) -> uint32_t {
        const uint32_t v = in.val_idx;
        x.ed.blocks[blk].push_back(std::move(in));
        return v;
    };

    push(key, x.call("mlr.rq.init", {a[4], a[5], a[0], a[2], a[1], a[3], a[10], a[13], a[19]}, x.t_void));
    push(key, RtCtx::br(loop));

    std::vector<size_t> wrappers;
    for (size_t i = 0; i < x.fns.size(); ++i) {
        if (x.fns[i].is_intersection) wrappers.push_back(i);
    }
    uint32_t latch = 0;
    if (wrappers.empty()) {  // nothing linked to ask: a candidate is a hit
        push(cand, x.call("mlr.rq.confirm", {}, x.t_void));
        latch = next_block();
        push(cand, RtCtx::br(latch));
    } else {
        const uint32_t fn_id = push(cand, x.call("mlr.rq.cand_fn", {a[6]}, x.t_i32));
        AirInst sw;
        sw.rec_code = 12;
        sw.val_idx = ~0u;
        sw.explicit_type = x.t_i32;
        std::vector<std::pair<int64_t, uint32_t>> verdicts;
        const uint32_t t_verdict = x.fns[wrappers[0]].ret_type;  // { accept_intersection, continue_search }
        std::vector<uint32_t> wblocks;
        for (size_t wi : wrappers) {
            const RtCallable& c = x.fns[wi];
            if (c.ret_type != t_verdict || x.m.types[t_verdict].elems.size() != 2) {
                err = "intersection function " + c.name + " does not return { bool, bool }";
                return false;
            }
            const uint32_t blk = next_block();
            std::vector<uint32_t> args;
            for (size_t p = 0; p < c.param_types.size(); ++p) {
                const std::string& sem = c.param_sem[p];
                const uint32_t pt = c.param_types[p];
                static const std::pair<const char*, const char*> kGetters[] = {
                    {"air.origin", "mlr.rq.cand.obj_origin"},       {"air.direction", "mlr.rq.cand.obj_direction"},
                    {"air.geometry_id", "mlr.rq.cand.geometry"},    {"air.primitive_id", "mlr.rq.cand.primitive"},
                    {"air.instance_id", "mlr.rq.cand.instance"},    {"air.user_instance_id", "mlr.rq.cand.user_instance"},
                    {"air.instance_intersection_function_table_offset", "mlr.rq.cand.table_offset"},
                    {"air.barycentric_coord", "mlr.rq.cand.barycentrics"},
                    {"air.front_facing", "mlr.rq.cand.front_facing"}, {"air.distance", "mlr.rq.cand.distance"}};
                const char* getter = nullptr;
                for (const auto& g : kGetters) {
                    if (sem == g.first) getter = g.second;
                }
                if (getter) {
                    args.push_back(push(blk, x.call(getter, {}, pt)));
                } else if (sem == "air.min_distance") {
                    args.push_back(a[2]);
                } else if (sem == "air.max_distance") {
                    args.push_back(a[3]);
                } else if (sem == "air.world_space_origin") {
                    args.push_back(a[0]);
                } else if (sem == "air.world_space_direction") {
                    args.push_back(a[1]);
                } else if (sem == "air.payload") {
                    args.push_back(a[7]);
                } else if (sem == "air.geometry_intersection_function_table_offset") {
                    args.push_back(x.constant(pt, 0));  // the game never sets a per-geometry offset
                } else if (sem == "air.world_to_object_transform" || sem == "air.object_to_world_transform") {
                    // A pointer to a float4x3. No any-hit function of the game reads it (the wrappers only pass it
                    // on); one that does fails in the lowering as a load through a non-local pointer.
                    args.push_back(x.constant(pt, 0, true));
                } else {
                    err = "intersection function " + c.name + ": parameter " + std::to_string(p) + " is '" + sem + "'";
                    return false;
                }
            }
            verdicts.emplace_back(push(blk, x.call(c.fn_val, std::move(args), t_verdict)), blk);
            wblocks.push_back(blk);
            sw.switch_cases.emplace_back(wi + 1, blk);
        }
        const uint32_t accept = next_block(), join = next_block(), confirm = next_block();
        const uint32_t check = next_block(), terminate = next_block();
        latch = next_block();
        sw.args = {fn_id, accept};
        push(cand, std::move(sw));
        for (uint32_t blk : wblocks) push(blk, RtCtx::br(join));
        push(accept, x.call("mlr.rq.confirm", {}, x.t_void));  // the table names no function: the triangle is opaque
        push(accept, RtCtx::br(latch));
        const uint32_t verdict = push(join, x.phi(t_verdict, std::move(verdicts), x.new_value(t_verdict)));
        const uint32_t t_flag = x.m.types[t_verdict].elems[0];
        const uint32_t accepted = push(join, x.extract(verdict, 0, t_flag));
        const uint32_t go_on = push(join, x.extract(verdict, 1, t_flag));
        push(join, RtCtx::br(accepted, confirm, check));
        push(confirm, x.call("mlr.rq.confirm", {}, x.t_void));
        push(confirm, RtCtx::br(check));
        push(check, RtCtx::br(go_on, latch, terminate));
        push(terminate, x.call("mlr.rq.terminate", {}, x.t_void));
        push(terminate, RtCtx::br(latch));
    }
    push(latch, RtCtx::br(loop));
    const uint32_t exit = x.ed.add_block(latch);
    const uint32_t hit = x.ed.add_block(exit);
    const uint32_t more = push(loop, x.call("mlr.rq.proceed", {}, x.t_i1));
    push(loop, RtCtx::br(more, cand, exit));
    // Reading a committed intersection that does not exist is undefined: the result is read only after a hit.
    const uint32_t did_hit = push(exit, x.call("mlr.rq.hit", {}, x.t_i1));
    push(exit, RtCtx::br(did_hit, hit, done));
    const uint32_t result = push(hit, x.call("mlr.rq.result", {}, call.explicit_type));
    push(hit, RtCtx::br(done));
    auto& db = x.ed.blocks[done];
    db.insert(db.begin(), x.phi(call.explicit_type,
                                {{result, hit}, {x.constant(call.explicit_type, 0, true), exit}}, call.val_idx));
    return true;
}

}  // namespace

// Rewrites a kernel that traces rays or calls through function pointers (see the top of this file).
// Returns false with `err` set when something it meets is outside what the game's shaders were seen to do.
// `uses` (optional): per linked function, how many copies of its body the kernel got (0 = no call reaches it).
bool rt_link(AirModule& k, const std::vector<const MetallibFunction*>& linked, std::string& err,
             std::vector<uint32_t>* uses) {
    if (uses) uses->assign(linked.size(), 0);
    auto kind_of = [&](const AirInst& in) -> int {  // 1 intersect, 2 indirect call, 0 neither
        if (in.rec_code != 34 /* CALL */ || in.callee_val_idx >= k.values.size()) return 0;
        const AirValue& cv = k.values[in.callee_val_idx];
        if (cv.kind == AirValue::Inst) return 2;  // the callee is a computed value: a function pointer
        return cv.kind == AirValue::Global && cv.name.rfind("air.intersect.", 0) == 0 ? 1 : 0;
    };
    bool needed = false;
    for (const AirInst& in : k.insts) needed = needed || kind_of(in) != 0;
    if (!needed) return true;

    std::unordered_map<std::string, uint32_t> decls;
    for (uint32_t i = 0; i < k.values.size(); ++i) {
        if (rt_is_function(k, k.values[i]) && k.values[i].init_id != 0) decls.emplace(k.values[i].name, i);
    }
    std::vector<RtCallable> fns(linked.size());
    for (size_t i = 0; i < linked.size(); ++i) {
        if (!rt_import(k, *linked[i], fns[i], decls, err)) return false;
    }
    RtEditor ed(k);
    RtCtx x{k, ed, fns, decls, rt_scalar(k, AirType::Void, 0), rt_scalar(k, AirType::Int, 1),
            rt_scalar(k, AirType::Int, 32), rt_scalar(k, AirType::Float, 32)};
    x.use_count.assign(fns.size(), 0);
    for (const auto& b : ed.blocks) {
        for (const AirInst& in : b) x.note(in);
    }

    // One rewrite per pass, then look again: a rewrite moves instructions between blocks, and an inlined body
    // brings calls of its own (an intersection function calls the any-hit function through a pointer).
    for (int pass = 0; pass < 100000; ++pass) {
        bool changed = false;
        for (size_t oi = 0; oi < ed.order.size() && !changed; ++oi) {
            const uint32_t key = ed.order[oi];
            for (size_t pos = 0; pos < ed.blocks[key].size() && !changed; ++pos) {
                const AirInst& in = ed.blocks[key][pos];
                const int kind = kind_of(in);
                if (kind == 1) {
                    if (!rt_expand_intersect(x, key, pos, err)) return false;
                    ++x.n_traces;
                    changed = true;
                } else if (kind == 2) {
                    rt_expand_indirect(x, key, pos);
                    changed = true;
                } else if (in.rec_code == 34) {
                    for (size_t i = 0; i < fns.size(); ++i) {
                        if (fns[i].fn_val != in.callee_val_idx) continue;
                        if (!rt_inline(x, key, pos, fns[i], err)) return false;
                        ++x.n_inlined;
                        ++x.use_count[i];
                        changed = true;
                        break;
                    }
                }
            }
        }
        if (!changed) {
            ed.commit();
            if (uses) *uses = x.use_count;
            uint32_t unused = 0;
            for (uint32_t n : x.use_count) unused += n == 0;
            // An indirect call that no linked function fits does nothing, and a linked function no call reaches
            // is dead weight: neither is an error by itself, both are worth seeing.
            MLR_LOGI("AIR2SPV", "ray tracing rewrite: %u traces, %u indirect calls (%u with no linked function of "
                     "that signature), %u bodies inlined, %zu functions linked (%u never called), %zu instructions",
                     x.n_traces, x.n_indirect, x.n_orphan, x.n_inlined, fns.size(), unused, k.insts.size());
            return true;
        }
    }
    err = "ray tracing rewrite does not terminate (a linked function calls itself?)";
    return false;
}

// Metal Shader Converter vertex functions with a stage-in function (RoboCop: Rogue City, UE5): the vertex function
// does not read [[stage_in]] attributes itself; it calls
//   %struct.stageInResultStruct @<name>.MTL_VISIBLE_FN_REF(ptr addrspace(2) vertex buffer table, i32 vertex id,
//                                                          i32 instance id - base instance, i32 base instance)
// a declaration in section "air.externally_defined" that !air.visible_function_references names <name>. The game makes
// that function at run time from its vertex layout (IRMetalLibSynthesizeStageInFunction) and gives it to the pipeline
// with -[MTLRenderPipelineDescriptor setVertexLinkedFunctions:]. Each call gets a copy of its body, as rt_link does for
// the ray tracing functions; the body reads the attributes from the buffers the table names.
bool stage_in_link(AirModule& k, const std::vector<const MetallibFunction*>& linked, std::string& err,
                   std::vector<uint32_t>* uses) {
    if (uses) uses->assign(linked.size(), 0);
    static constexpr char kRef[] = ".MTL_VISIBLE_FN_REF";
    constexpr size_t kRefLen = sizeof(kRef) - 1;
    // The <name> a call reaches through an external visible function reference; "" = not such a call.
    auto ref_of = [&](const AirInst& in) -> std::string {
        if (in.rec_code != 34 /* CALL */ || in.callee_val_idx >= k.values.size()) return {};
        const AirValue& cv = k.values[in.callee_val_idx];
        if (!rt_is_function(k, cv) || cv.name.size() <= kRefLen ||
            cv.name.compare(cv.name.size() - kRefLen, kRefLen, kRef) != 0) {
            return {};
        }
        return cv.name.substr(0, cv.name.size() - kRefLen);
    };
    bool needed = false;
    for (const AirInst& in : k.insts) {
        if (!ref_of(in).empty()) {
            needed = true;
            break;
        }
    }
    if (!needed || linked.empty()) return true;  // nothing to link, or nothing linked: the call stays (unsupported)

    std::unordered_map<std::string, uint32_t> decls;
    for (uint32_t i = 0; i < k.values.size(); ++i) {
        if (rt_is_function(k, k.values[i]) && k.values[i].init_id != 0) decls.emplace(k.values[i].name, i);
    }
    std::vector<RtCallable> fns(linked.size());
    for (size_t i = 0; i < linked.size(); ++i) {
        if (!rt_import(k, *linked[i], fns[i], decls, err)) return false;
    }
    // The function a reference names: by the library's function name, else by the name of the function in its own
    // module, else the only linked function (Metal itself matches by name; the converter's libraries hold one function).
    auto pick = [&](const std::string& want) -> size_t {
        for (size_t i = 0; i < fns.size(); ++i) {
            if (fns[i].name == want) return i;
        }
        for (size_t i = 0; i < fns.size(); ++i) {
            const AirModule& s = fns[i].mod;
            if (s.entry_fn_val_idx < s.values.size() && s.values[s.entry_fn_val_idx].name == want) return i;
        }
        return fns.size() == 1 ? 0 : fns.size();
    };
    RtEditor ed(k);
    RtCtx x{k, ed, fns, decls, rt_scalar(k, AirType::Void, 0), rt_scalar(k, AirType::Int, 1),
            rt_scalar(k, AirType::Int, 32), rt_scalar(k, AirType::Float, 32)};
    x.use_count.assign(fns.size(), 0);
    std::string names;  // "<reference> -> <linked function>" of each name met, for the log
    for (int pass = 0; pass < 10000; ++pass) {
        bool changed = false;
        for (size_t oi = 0; oi < ed.order.size() && !changed; ++oi) {
            const uint32_t key = ed.order[oi];
            for (size_t pos = 0; pos < ed.blocks[key].size() && !changed; ++pos) {
                const AirInst& in = ed.blocks[key][pos];
                const std::string want = ref_of(in);
                if (want.empty()) continue;
                const size_t i = pick(want);
                if (i == fns.size()) {
                    err = "stage-in: the vertex function calls " + want + ", none of the " +
                          std::to_string(fns.size()) + " linked functions has that name";
                    return false;
                }
                const RtCallable& c = fns[i];
                if (in.val_idx != ~0u && !rt_same_type(k, in.explicit_type, c.ret_type)) {
                    err = "stage-in: " + c.name + " returns type " + std::to_string(c.ret_type) +
                          ", the vertex function's call of " + want + " expects type " +
                          std::to_string(in.explicit_type);
                    return false;
                }
                for (size_t p = 0; p < in.args.size() && p < c.param_types.size(); ++p) {
                    if (in.args[p] >= k.values.size() || !x.fits_param(c.param_types[p], in.args[p])) {
                        err = "stage-in: argument " + std::to_string(p) + " of the call of " + want +
                              " does not fit parameter " + std::to_string(p) + " of " + c.name;
                        return false;
                    }
                }
                if (x.use_count[i] == 0) names += (names.empty() ? "" : ", ") + want + " -> " + c.name;
                if (!rt_inline(x, key, pos, c, err)) return false;
                ++x.n_inlined;
                ++x.use_count[i];
                changed = true;
            }
        }
        if (!changed) {
            ed.commit();
            if (uses) *uses = x.use_count;
            MLR_LOGI("AIR2SPV", "stage-in link: %u calls replaced by the body of %s (%zu functions linked), %zu "
                     "instructions", x.n_inlined, names.c_str(), fns.size(), k.insts.size());
            return true;
        }
    }
    err = "stage-in link does not terminate (the stage-in function calls itself?)";
    return false;
}

}  // namespace machlator::gfx::metal::air
