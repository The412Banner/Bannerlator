#include "air_cfg_struct.hpp"

#include <algorithm>
#include <functional>

namespace machlator::gfx::metal::cfg {

namespace {

enum class CtxKind : uint8_t { Block, Loop, If, Switch };
struct Ctx {
    CtxKind kind;
    uint32_t node;
};

bool is_begin(Op op) {
    return op == Op::BlockBegin || op == Op::LoopBegin || op == Op::IfBegin || op == Op::SwitchBegin;
}
bool is_end(Op op) { return op == Op::BlockEnd || op == Op::LoopEnd || op == Op::IfEnd || op == Op::SwitchEnd; }

// Sets PlanItem::sel on the BlockBegins that are the plain join of an if/else (see the PlanItem comment).
// Every BlockBegin used to become a single-iteration loop; ir3 then keeps loop bookkeeping (and its divergence
// handling) around what is just an if/else diamond.
void mark_selection_merges(const std::vector<BlockTerm>& terms, std::vector<PlanItem>& plan, PlanStats& stats) {
    const size_t n = plan.size();
    std::vector<size_t> match(n, n);
    std::vector<size_t> stk;
    for (size_t i = 0; i < n; ++i) {
        if (is_begin(plan[i].op)) {
            stk.push_back(i);
        } else if (is_end(plan[i].op) && !stk.empty()) {
            match[stk.back()] = i;
            match[i] = stk.back();
            stk.pop_back();
        }
    }
    if (!stk.empty()) return;
    // An ArmEnd / CaseEnd only branches (to its fall block) when its arm's code leaves the block open, which a
    // Br, an unreachable, a return, or a closed selection (merge = OpUnreachable) never does.
    auto arm_end_live = [&](size_t i) {
        if (i == 0) return true;
        const PlanItem& p = plan[i - 1];
        if (p.op == Op::Br || p.op == Op::Unreachable || p.op == Op::IfEnd || p.op == Op::SwitchEnd) return false;
        if (p.op == Op::Code && p.a < terms.size() && terms[p.a].kind == TermKind::Ret) return false;
        return true;
    };
    struct Open {
        Op op;
        uint32_t fall;
    };
    std::vector<Open> inner;
    for (size_t b = 0; b < n; ++b) {
        if (plan[b].op != Op::BlockBegin || match[b] >= n) continue;
        const uint32_t y = plan[b].a;
        const size_t e = match[b];
        size_t k = b + 1;
        while (k < e && (plan[k].op == Op::Code || plan[k].op == Op::StorePhis)) ++k;
        if (k >= e || match[k] + 1 != e) continue;
        // The construct ends in one If or Switch (y becomes its OpSelectionMerge), or in one loop that is left to
        // y (y follows the loop's merge block; the wrapper was a loop around a loop).
        const Op last = plan[k].op;
        if (last != Op::IfBegin && last != Op::SwitchBegin && !(last == Op::LoopBegin && plan[k].fall == y)) continue;
        // If / Switch: a branch to y is lowered as OpBranch y, legal only at the arm / case level (nothing open
        // inside the selection), or as the fall-off break of the innermost enclosing loop (it branches to that
        // loop's merge; the code after the loop reaches y through another branch, checked on its own).
        // Loop: a branch to y is the fall-off break of the loop (or of a loop inside it that is left to y), from
        // any selection depth inside it: a break to the innermost loop's merge.
        auto ref_ok = [&]() {
            for (auto it = inner.rbegin(); it != inner.rend(); ++it) {
                if (it->op == Op::BlockBegin) return false;
                if (it->op == Op::LoopBegin) return it->fall == y;
            }
            return last == Op::LoopBegin || inner.empty();
        };
        bool ok = true;
        inner.clear();
        for (size_t j = k + 1; j + 1 < e && ok; ++j) {
            const PlanItem& it = plan[j];
            if (is_begin(it.op)) {
                inner.push_back({it.op, it.op == Op::LoopBegin ? it.fall : kNoBlock});
            } else if (is_end(it.op)) {
                if (!inner.empty()) inner.pop_back();
            } else if (it.op == Op::Br) {
                if (!it.to_loop && it.a == y) ok = ref_ok();
            } else if (it.op == Op::ArmEnd || it.op == Op::CaseEnd) {
                if (it.fall == y && arm_end_live(j)) ok = ref_ok();
            }
        }
        if (!ok) continue;
        plan[b].sel = true;
        ++stats.sel_merges;
    }
}

}  // namespace

bool build_structured_plan(const std::vector<BlockTerm>& terms, std::vector<PlanItem>& out, PlanStats& stats,
                           std::string& err, std::vector<uint32_t>* place_parent) {
    out.clear();
    stats = {};
    const uint32_t nb = static_cast<uint32_t>(terms.size());
    if (nb == 0) {
        err = "no blocks";
        return false;
    }

    // Successors without duplicates (graph algorithms); terms[] keeps the branch order for emission.
    std::vector<std::vector<uint32_t>> succ(nb);
    for (uint32_t b = 0; b < nb; ++b) {
        for (uint32_t s : terms[b].succ) {
            if (s >= nb) {
                err = "branch target out of range";
                return false;
            }
            if (std::find(succ[b].begin(), succ[b].end(), s) == succ[b].end()) succ[b].push_back(s);
        }
    }

    // Depth-first postorder from the entry -> reverse postorder numbers.
    std::vector<uint8_t> reach(nb, 0);
    std::vector<uint32_t> post;
    post.reserve(nb);
    {
        std::vector<std::pair<uint32_t, size_t>> stk{{0u, 0u}};
        reach[0] = 1;
        while (!stk.empty()) {
            auto& [b, i] = stk.back();
            if (i < succ[b].size()) {
                const uint32_t s = succ[b][i++];
                if (!reach[s]) {
                    reach[s] = 1;
                    stk.push_back({s, 0});
                }
            } else {
                post.push_back(b);
                stk.pop_back();
            }
        }
    }
    const uint32_t nr = static_cast<uint32_t>(post.size());
    std::vector<uint32_t> rpo(nb, kNoBlock), order(nr);
    for (uint32_t i = 0; i < nr; ++i) {
        const uint32_t b = post[nr - 1 - i];
        order[i] = b;
        rpo[b] = i;
    }
    std::vector<std::vector<uint32_t>> pred(nb);
    for (uint32_t b : order) {
        for (uint32_t s : succ[b]) pred[s].push_back(b);
    }

    // Immediate dominators (Cooper, Harvey, Kennedy: "A Simple, Fast Dominance Algorithm").
    std::vector<uint32_t> idom(nb, kNoBlock);
    idom[0] = 0;
    auto intersect = [&](uint32_t a, uint32_t b) {
        while (a != b) {
            while (rpo[a] > rpo[b]) a = idom[a];
            while (rpo[b] > rpo[a]) b = idom[b];
        }
        return a;
    };
    for (bool changed = true; changed;) {
        changed = false;
        for (uint32_t i = 1; i < nr; ++i) {
            const uint32_t b = order[i];
            uint32_t nd = kNoBlock;
            for (uint32_t p : pred[b]) {
                if (idom[p] == kNoBlock) continue;
                nd = (nd == kNoBlock) ? p : intersect(p, nd);
            }
            if (nd != idom[b]) {
                idom[b] = nd;
                changed = true;
            }
        }
    }
    auto dominates = [&](uint32_t a, uint32_t b) {
        for (;;) {
            if (a == b) return true;
            if (b == 0) return false;
            b = idom[b];
        }
    };

    // Back edges (retreating edges in RPO); in a reducible CFG their target dominates their source.
    auto is_back = [&](uint32_t u, uint32_t v) { return rpo[v] <= rpo[u]; };
    std::vector<uint8_t> header(nb, 0);
    std::vector<std::vector<uint32_t>> latches(nb);
    for (uint32_t u : order) {
        for (uint32_t v : succ[u]) {
            if (!is_back(u, v)) continue;
            if (!dominates(v, u)) {
                err = "irreducible control flow";
                return false;
            }
            header[v] = 1;
            latches[v].push_back(u);
        }
    }
    // Natural loop bodies.
    std::vector<std::vector<uint8_t>> body(nb);
    for (uint32_t h = 0; h < nb; ++h) {
        if (!header[h]) continue;
        body[h].assign(nb, 0);
        body[h][h] = 1;
        std::vector<uint32_t> work(latches[h].begin(), latches[h].end());
        while (!work.empty()) {
            const uint32_t x = work.back();
            work.pop_back();
            if (body[h][x]) continue;
            body[h][x] = 1;
            for (uint32_t p : pred[x]) {
                if (!body[h][p]) work.push_back(p);
            }
        }
    }
    // Merge nodes: two or more distinct forward predecessors.
    std::vector<uint8_t> merge(nb, 0);
    for (uint32_t v : order) {
        uint32_t fwd = 0;
        for (uint32_t p : pred[v]) {
            if (!is_back(p, v)) ++fwd;
        }
        merge[v] = fwd >= 2;
    }
    // Placement parents. Normally a block is emitted in the subtree of its immediate dominator. A block
    // outside a loop whose idom is inside it (a loop exit target and whatever it dominates) would then be
    // emitted inside the loop body: code that runs once after the loop in AIR runs inside some iteration in
    // SPIR-V, so invocations reach it in different iterations. Barriers there no longer pair up (Adreno ir3
    // hung 30 s in cs:a5598497d616, whose tail of two barriers + return sat under OpUnreachable loop merges),
    // and derivatives / subgroup ops see the wrong invocation set. Such a block is placed at the header of
    // the outermost loop it leaves instead, as a merge node: it is reached by breaking out of the loop and
    // emitted after it. Values defined inside the loop then reach it through variables (the caller spills
    // every value whose definition block is not a placement ancestor of a use block).
    std::vector<uint32_t> parent(nb, kNoBlock);
    for (uint32_t i = 1; i < nr; ++i) {
        const uint32_t b = order[i];
        parent[b] = idom[b];
        uint32_t outer = kNoBlock;  // outermost loop header with idom[b] inside its body and b outside
        for (uint32_t h = idom[b];; h = idom[h]) {
            if (header[h] && body[h][idom[b]] && !body[h][b]) outer = h;
            if (h == 0) break;
        }
        if (outer != kNoBlock) {
            parent[b] = outer;
            merge[b] = 1;
            ++stats.relocated;
        }
    }
    // Placement-tree children, latest (highest RPO number) first.
    std::vector<std::vector<uint32_t>> children(nb);
    for (uint32_t i = 1; i < nr; ++i) children[parent[order[i]]].push_back(order[i]);
    for (auto& c : children) {
        std::sort(c.begin(), c.end(), [&](uint32_t a, uint32_t b) { return rpo[a] > rpo[b]; });
    }

    std::vector<Ctx> ctx;
    auto in_ctx = [&](CtxKind k, uint32_t node) {
        for (const Ctx& c : ctx) {
            if (c.kind == k && c.node == node) return true;
        }
        return false;
    };
    auto emit = [&](Op op, uint32_t a = 0, uint32_t b = 0, uint32_t fall = kNoBlock, bool to_loop = false) {
        PlanItem it;
        it.op = op;
        it.a = a;
        it.b = b;
        it.fall = fall;
        it.to_loop = to_loop;
        out.push_back(std::move(it));
    };

    std::function<bool(uint32_t, uint32_t)> do_tree;
    auto do_branch = [&](uint32_t x, uint32_t t, uint32_t fall) -> bool {
        if (is_back(x, t)) {
            if (!in_ctx(CtxKind::Loop, t)) {
                err = "continue target not enclosing";
                return false;
            }
            emit(Op::Br, t, 0, kNoBlock, true);
            return true;
        }
        if (merge[t]) {
            if (!in_ctx(CtxKind::Block, t)) {
                err = "merge target not enclosing";
                return false;
            }
            emit(Op::Br, t);
            return true;
        }
        if (idom[t] != x) {
            err = "inlined successor not dominated by its branch";
            return false;
        }
        return do_tree(t, fall);
    };
    auto code_and_term = [&](uint32_t x, uint32_t fall) -> bool {
        emit(Op::Code, x);
        const BlockTerm& t = terms[x];
        switch (t.kind) {
            case TermKind::Ret:
                return true;
            case TermKind::None:
                emit(Op::Unreachable, x);
                return true;
            case TermKind::Br:
                emit(Op::StorePhis, x, t.succ[0]);
                return do_branch(x, t.succ[0], fall);
            case TermKind::CondBr: {
                if (t.succ[0] == t.succ[1]) {
                    emit(Op::StorePhis, x, t.succ[0]);
                    return do_branch(x, t.succ[0], fall);
                }
                emit(Op::IfBegin, x);
                ctx.push_back({CtxKind::If, x});
                for (uint32_t k = 0; k < 2; ++k) {
                    emit(Op::ArmBegin, k);
                    emit(Op::StorePhis, x, t.succ[k]);
                    if (!do_branch(x, t.succ[k], fall)) return false;
                    emit(Op::ArmEnd, 0, 0, fall);
                }
                emit(Op::IfEnd, x);
                ctx.pop_back();
                return true;
            }
            case TermKind::Switch: {
                PlanItem sw;
                sw.op = Op::SwitchBegin;
                sw.a = x;
                for (uint32_t s : t.succ) {
                    if (std::find(sw.targets.begin(), sw.targets.end(), s) == sw.targets.end()) sw.targets.push_back(s);
                }
                const std::vector<uint32_t> targets = sw.targets;
                out.push_back(std::move(sw));
                ctx.push_back({CtxKind::Switch, x});
                for (uint32_t k = 0; k < targets.size(); ++k) {
                    emit(Op::CaseBegin, k);
                    emit(Op::StorePhis, x, targets[k]);
                    if (!do_branch(x, targets[k], fall)) return false;
                    emit(Op::CaseEnd, 0, 0, fall);
                }
                emit(Op::SwitchEnd, x);
                ctx.pop_back();
                return true;
            }
        }
        return true;
    };
    // Wraps `core` in BlockBegin/End for ys[i..] (ys[i] outermost) and emits each y's tree after its block.
    std::function<bool(const std::vector<uint32_t>&, size_t, uint32_t, const std::function<bool(uint32_t)>&)> wrap =
        [&](const std::vector<uint32_t>& ys, size_t i, uint32_t fall, const std::function<bool(uint32_t)>& core) {
            if (i == ys.size()) return core(fall);
            const uint32_t y = ys[i];
            emit(Op::BlockBegin, y);
            ctx.push_back({CtxKind::Block, y});
            ++stats.merges;
            if (!wrap(ys, i + 1, y, core)) return false;
            emit(Op::BlockEnd, y);
            ctx.pop_back();
            return do_tree(y, fall);
        };
    do_tree = [&](uint32_t x, uint32_t fall) -> bool {
        ++stats.blocks;
        if (stats.blocks > nr) {
            err = "block emitted twice";
            return false;
        }
        std::vector<uint32_t> merges;
        for (uint32_t c : children[x]) {
            if (merge[c]) merges.push_back(c);
        }
        if (!header[x]) {
            return wrap(merges, 0, fall, [&](uint32_t f) { return code_and_term(x, f); });
        }
        // Loop: merge children outside the loop wrap the loop (a loop exit to the innermost one is a plain
        // break), the ones inside the loop are wrapped inside its body.
        std::vector<uint32_t> outside, inside;
        for (uint32_t c : merges) (body[x][c] ? inside : outside).push_back(c);
        return wrap(outside, 0, fall, [&](uint32_t f) {
            emit(Op::LoopBegin, x, 0, f);
            ctx.push_back({CtxKind::Loop, x});
            ++stats.loops;
            if (!wrap(inside, 0, f, [&](uint32_t f2) { return code_and_term(x, f2); })) return false;
            emit(Op::LoopEnd, x);
            ctx.pop_back();
            return true;
        });
    };

    if (!do_tree(0, kNoBlock)) return false;
    if (stats.blocks != nr) {
        err = "not every reachable block was emitted";
        return false;
    }
    mark_selection_merges(terms, out, stats);
    if (place_parent) *place_parent = std::move(parent);
    return true;
}

}  // namespace machlator::gfx::metal::cfg
