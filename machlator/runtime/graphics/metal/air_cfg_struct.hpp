#pragma once

// Structured control flow for the AIR -> SPIR-V translator.
//
// SPIR-V (Vulkan) only accepts structured control flow: every conditional branch / switch names a merge block
// of its own, loops have one merge and one continue target, and constructs may only be left through their
// merge (or as break / continue of the innermost loop). AIR is LLVM IR with arbitrary (reducible) CFGs: short-
// circuit conditions and early exits make several branches meet in one block, which a block-order analysis
// cannot express. Instead of flattening such functions into a switch-in-a-loop state machine (slow on Adreno,
// and barriers then need workgroup scheduling), build_structured_plan() turns a reducible CFG into a linear plan
// of nested constructs, following N. Ramsey, "Beyond Relooper" (ICFP 2022):
//
//   * blocks are emitted along the dominator tree;
//   * a block with two or more forward predecessors (a "merge node") is reached through a breakable construct
//     wrapped around the code of its immediate dominator: BlockBegin(y) ... BlockEnd(y), then y's own code.
//     The translator lowers it to a single-iteration SPIR-V loop, so branching to y is a loop break;
//   * a loop header gets LoopBegin / LoopEnd around its body; back edges are continues;
//   * a forward edge to a block with a single forward predecessor inlines that block's subtree, except when
//     that would put a block outside a loop into the loop's body (loop exits): those are placed after the
//     outermost loop they leave, as merge nodes, so code after a loop runs once, in convergence.
//
// Branches that must leave several constructs at once are resolved by the translator (break the innermost
// construct with a target id in a variable, dispatch after its merge). Irreducible CFGs are rejected, and the caller
// fails the translation (none in the game's shader caches; the flattened fallback was removed in 0.1.231).

#include <cstdint>
#include <string>
#include <vector>

namespace machlator::gfx::metal::cfg {

constexpr uint32_t kNoBlock = 0xFFFFFFFFu;

enum class TermKind : uint8_t {
    None,    // no terminator / unreachable
    Ret,     // return (emitted as part of the block's code)
    Br,      // succ = {target}
    CondBr,  // succ = {true target, false target}
    Switch,  // succ = {default, case targets in case order}
};

struct BlockTerm {
    TermKind kind = TermKind::None;
    std::vector<uint32_t> succ;
};

enum class Op : uint8_t {
    Code,         // a: block. Its instructions except a Br / CondBr / Switch terminator.
    BlockBegin,   // a: merge node y. Opens the breakable construct that branches to y leave.
    BlockEnd,     // a: y. Closes it; y's code follows.
    LoopBegin,    // a: loop header h; fall: block reached when the loop is left by falling off its body.
    LoopEnd,      // a: h.
    StorePhis,    // a: predecessor block, b: successor block. Writes b's phi variables for this edge.
    Br,           // a: target block; to_loop: continue of loop a (else: leave to merge node a).
    IfBegin,      // a: block whose conditional branch this is.
    ArmBegin,     // a: 0 = true arm, 1 = false arm.
    ArmEnd,       // fall: block reached when the arm falls off its end (kNoBlock: unreachable).
    IfEnd,
    SwitchBegin,  // a: block; targets: distinct successors, targets[0] = default.
    CaseBegin,    // a: index into the SwitchBegin targets.
    CaseEnd,      // fall: as ArmEnd.
    SwitchEnd,
    Unreachable,  // block without terminator.
};

struct PlanItem {
    Op op = Op::Code;
    uint32_t a = 0;
    uint32_t b = 0;
    uint32_t fall = kNoBlock;
    bool to_loop = false;
    // BlockBegin only: the translator may lower the construct without a single-iteration loop. Set when the
    // construct's body is straight-line code followed by
    //   * one IfBegin..IfEnd or SwitchBegin..SwitchEnd whose plain join is y: y becomes that selection's
    //     OpSelectionMerge. Every branch to y is taken from the selection's own arms / cases (not from a nested
    //     if / switch / block, and not a re-dispatched multi-level break); from inside a nested loop only as the
    //     loop's fall-off break;
    //   * or one LoopBegin..LoopEnd left to y (its fall is y): y follows the loop's merge. Every branch to y is
    //     a fall-off break of that loop or of a loop inside it that is also left to y (not from a nested block).
    // Branches inside to other targets resolve against the constructs outside (a break from a selection to an
    // enclosing loop's merge is legal). Since cache v46 (runtime-audit S14) also the Switch and loop forms.
    bool sel = false;
    std::vector<uint32_t> targets;
};

struct PlanStats {
    uint32_t blocks = 0;      // reachable blocks emitted
    uint32_t merges = 0;      // BlockBegin constructs
    uint32_t sel_merges = 0;  // ... of which PlanItem::sel (lowered as selection merges)
    uint32_t loops = 0;      // LoopBegin constructs
    uint32_t relocated = 0;  // blocks moved out of a loop that contains their immediate dominator
};

// terms[b]: terminator of AIR block b (block 0 = entry). Returns false (err set) for irreducible CFGs or
// shapes the plan cannot express.
//
// place_parent (optional): per block, the block whose subtree it is emitted in (kNoBlock: entry or
// unreachable). Equals the immediate dominator except for blocks moved out of a loop (stats.relocated): their
// parent is the outermost loop header they leave. A definition in block d dominates a use in block u in the
// lowered SPIR-V only if d is u or a place_parent ancestor of u; other cross-block values must go through
// variables.
bool build_structured_plan(const std::vector<BlockTerm>& terms, std::vector<PlanItem>& out, PlanStats& stats,
                           std::string& err, std::vector<uint32_t>* place_parent = nullptr);

}  // namespace machlator::gfx::metal::cfg
