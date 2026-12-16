#include "spirv_relaxed.hpp"

#include <atomic>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <mutex>
#include <string>
#include <utility>

#include "../../core/logger.hpp"
#include "metal_shaders.hpp"

namespace machlator::gfx::metal {
namespace {

constexpr const char* kTag = "MLR_RELAX";

std::atomic<bool> g_relax_on{false};
std::mutex g_relax_mtx;
bool g_relax_fs = false, g_relax_cs = false;  // whole stages
std::vector<std::string> g_relax_tags;        // tag prefixes
std::atomic<uint64_t> g_relax_modules{0}, g_relax_candidates{0}, g_relax_done{0};

constexpr uint32_t kSpirvMagic = 0x07230203u;

// SPIR-V opcodes the pass reads.
enum : uint16_t {
    kOpExtInstImport = 11, kOpExtInst = 12, kOpTypeFloat = 22, kOpTypeVector = 23, kOpTypePointer = 32,
    kOpConstant = 43, kOpConstantComposite = 44, kOpFunction = 54, kOpFunctionParameter = 55, kOpFunctionEnd = 56,
    kOpFunctionCall = 57, kOpVariable = 59, kOpImageTexelPointer = 60, kOpLoad = 61, kOpStore = 62,
    kOpCopyMemory = 63, kOpCopyMemorySized = 64, kOpAccessChain = 65, kOpInBoundsAccessChain = 66,
    kOpPtrAccessChain = 67, kOpInBoundsPtrAccessChain = 70, kOpDecorate = 71, kOpCopyObject = 83,
    kOpImageWrite = 99, kOpConvertSToF = 111, kOpConvertUToF = 112, kOpSelect = 169, kOpAtomicStore = 228,
    kOpLabel = 248, kOpBranchConditional = 250, kOpSwitch = 251, kOpReturnValue = 254,
};
constexpr uint32_t kDecorationRelaxedPrecision = 0, kDecorationBuiltIn = 11, kBuiltInFragCoord = 15;
constexpr uint32_t kScOutput = 3, kScPrivate = 6, kScFunction = 7;
constexpr uint32_t kGlslFract = 10, kGlslNormalize = 69;

// Forward value-range rule. fp16 holds every integer only up to 2048 (the step is 2 above it, and 256 squared already
// overflows 65504); below 2^-14 it has no normal numbers, and an epsilon like 1e-6 becomes 0 (a division by it, inf).
constexpr float kHalfIntLimit = 2048.0f;
constexpr float kHalfMinNormal = 6.103515625e-05f;  // 2^-14

bool constant_out_of_half(uint32_t bits) {
    const float a = std::fabs(std::bit_cast<float>(bits));
    return !(a <= kHalfIntLimit) || (a != 0.0f && a < kHalfMinNormal);  // NaN / inf count as out of range
}

// Image instructions whose result is a texel or a query, not a value computed from the operands.
bool is_image_result(uint16_t op) { return op >= 86 && op <= 107; }

bool is_pointer_op(uint16_t op) {
    return (op >= kOpAccessChain && op <= kOpPtrAccessChain) || op == kOpInBoundsPtrAccessChain ||
           op == kOpImageTexelPointer || op == kOpVariable;
}

// Instructions inside a function that have <result type> <result id> <operands...>.
bool has_type_and_result(uint16_t op) {
    if (op == 1 || op == kOpExtInst || op == 55 || op == kOpFunctionCall || op == kOpVariable || op == 60 ||
        op == kOpLoad || (op >= kOpAccessChain && op <= 67) || op == kOpInBoundsPtrAccessChain)
        return true;
    if (op >= 77 && op <= 84) return true;                       // dynamic vector access, shuffle, composites, copy
    if (op >= 86 && op <= 107) return op != kOpImageWrite;       // image instructions and queries
    if (op >= 109 && op <= 124) return true;                     // conversions
    if (op >= 126 && op <= 152) return true;                     // arithmetic
    if (op >= 154 && op <= 191) return true;                     // tests, logic, select, comparisons
    if (op >= 194 && op <= 205) return true;                     // shifts, bitwise, bit fields
    if (op >= 207 && op <= 215) return true;                     // derivatives
    if (op >= 227 && op <= 242) return op != kOpAtomicStore;     // atomics
    if (op == 245) return true;                                  // OpPhi
    if (op >= 333 && op <= 366) return true;                     // OpGroupNonUniform*
    if (op == 400 || op == 5381) return true;                    // OpCopyLogical, OpIsHelperInvocationEXT
    return false;
}

// Results whose every operand must stay full precision (precision changes behaviour there, not only colour).
bool operands_are_sinks(uint16_t op) {
    return (op >= 156 && op <= 163) || (op >= 180 && op <= 191) ||        // NaN / Inf tests, float comparisons
           op == 109 || op == 110 || op == 115 || op == 116 || op == 124 ||  // to integer, FConvert, Quantize, bitcast
           (op >= 207 && op <= 215) ||                                       // derivatives
           (op >= 86 && op <= 107) ||                                        // image instructions
           (op >= 227 && op <= 242) ||                                       // atomics
           op == 140 || op == 141 ||                                         // FRem, FMod (see glsl_operands_are_sinks)
           op == kOpFunctionCall || op == 60;                                // calls, OpImageTexelPointer
}

// GLSL.std.450 instructions with pointer, integer or interpolation operands: every operand stays full.
// So does every operand of an instruction that is periodic or has a jump (2026-12-03): rounding, fract, sign, step and
// trigonometry, and FRem / FMod above. There an fp16 operand changes the result by up to its whole range, not by a
// rounding error: fract(x) of x near 100 has 16 possible values, of x above 2048 it is always 0. fs:7249 (deferred
// lighting, in the default list since 0.1.219) ends with the anti-banding dither colour *= 1 + (hash33(pixel) - 0.5)
// * 0.02; its hash was computed in fp16 and came out constant, so the dither was off and the picture 1-2 % darker.
// These instructions are not relaxed themselves either (glsl_relaxable, core_relaxable): the decoration of a result
// makes Mesa convert the operands to 16 bits first (vtn_handle_glsl450_alu, mediump_16bit_alu).
bool glsl_operands_are_sinks(uint32_t inst) {
    return inst == 35 || inst == 36 || inst == 51 || inst == 52 || inst == 53 || (inst >= 76 && inst <= 78) ||
           (inst >= 1 && inst <= 3) || inst == 6 || (inst >= 8 && inst <= 10) || (inst >= 13 && inst <= 15) ||
           inst == 48;
}

// GLSL.std.450 instructions the pass relaxes (no trigonometry: its fp16 error is large).
bool glsl_relaxable(uint32_t inst) {
    switch (inst) {
    case 4: case 11: case 12:                                                          // abs, radians, degrees
    case 26: case 27: case 28: case 29: case 30: case 31: case 32:                     // pow, exp, log, sqrt
    case 37: case 40: case 43: case 46: case 49: case 50:                              // min, max, clamp, mix, fma
    case 66: case 67: case 68: case 69: case 70: case 71: case 72:                     // length ... refract
    case 79: case 80: case 81:                                                         // NMin, NMax, NClamp
        return true;
    default:
        return false;
    }
}

bool core_relaxable(uint16_t op) {
    // FNegate, FAdd, FSub, FMul, FDiv, VectorTimesScalar, Dot
    return op == 127 || op == 129 || op == 131 || op == 133 || op == 136 || op == 142 || op == 148;
}

// Annotation-or-earlier sections: decorations go in front of the first instruction after them.
bool is_preamble(uint16_t op) {
    return (op >= 2 && op <= 7) || op == 10 || op == 11 || (op >= 14 && op <= 17) || (op >= 71 && op <= 75) ||
           op == 330 || op == 331 || op == 332 || op == 5632 || op == 5633;
}

}  // namespace

bool relax_precision_spirv(std::vector<uint32_t>& words, RelaxStats* stats) {
    if (words.size() < 5 || words[0] != kSpirvMagic) return false;
    const uint32_t bound = words[3];
    if (bound == 0 || bound > (1u << 24)) return false;

    struct Inst {
        uint32_t at;
        uint16_t op, wc;
        bool in_fn;
    };
    std::vector<Inst> insts;
    std::vector<int32_t> def(bound, -1);     // result id -> index in insts (function bodies only)
    std::vector<uint8_t> f32(bound, 0);      // 32-bit float scalar / vector types
    std::vector<uint8_t> ptr_f32(bound, 0);  // pointer types whose pointee is in f32
    std::vector<uint32_t> root(bound, 0);    // pointer id -> the OpVariable it points into (0 = unknown)
    std::vector<uint32_t> sc(bound, ~0u);    // OpVariable id -> storage class
    std::vector<uint8_t> builtin(bound, 0);
    std::vector<uint32_t> builtin_kind(bound, ~0u);
    std::vector<uint8_t> wide(bound, 0);     // forward rule: may hold a value fp16 does not (see RelaxStats)
    std::vector<std::pair<uint32_t, std::vector<uint32_t>>> fn_params;  // function id -> its parameters, in order
    uint32_t glsl_set = 0;
    size_t insert_at = 0;
    bool in_fn = false;
    for (size_t i = 5; i < words.size();) {
        const uint16_t op = static_cast<uint16_t>(words[i] & 0xFFFFu);
        const uint16_t wc = static_cast<uint16_t>(words[i] >> 16);
        if (wc == 0 || i + wc > words.size()) return false;
        if (insert_at == 0 && !is_preamble(op)) insert_at = i;
        auto w = [&](uint32_t k) -> uint32_t { return k < wc ? words[i + k] : 0; };
        auto id_ok = [&](uint32_t id) { return id != 0 && id < bound; };
        if (op == kOpFunction) in_fn = true;
        insts.push_back({static_cast<uint32_t>(i), op, wc, in_fn});
        const int32_t idx = static_cast<int32_t>(insts.size() - 1);
        if (op == kOpExtInstImport && wc >= 3) {
            const char* name = reinterpret_cast<const char*>(&words[i + 2]);
            const size_t max_len = (wc - 2) * 4;
            static constexpr char kGlsl[] = "GLSL.std.450";
            bool eq = max_len >= sizeof(kGlsl);
            for (size_t k = 0; eq && k < sizeof(kGlsl); ++k) eq = name[k] == kGlsl[k];
            if (eq && id_ok(w(1))) glsl_set = w(1);
        } else if (op == kOpTypeFloat && wc >= 3 && w(2) == 32 && id_ok(w(1))) {
            f32[w(1)] = 1;
        } else if (op == kOpTypeVector && wc >= 4 && id_ok(w(1)) && id_ok(w(2)) && f32[w(2)]) {
            f32[w(1)] = 1;
        } else if (op == kOpTypePointer && wc >= 4 && id_ok(w(1)) && id_ok(w(3)) && f32[w(3)]) {
            ptr_f32[w(1)] = 1;
        } else if (op == kOpDecorate && wc >= 3 && w(2) == kDecorationBuiltIn && id_ok(w(1))) {
            builtin[w(1)] = 1;
            if (wc >= 4) builtin_kind[w(1)] = w(3);
        } else if (op == kOpVariable && wc >= 4 && id_ok(w(2))) {
            root[w(2)] = w(2);
            sc[w(2)] = w(3);
        } else if (op == kOpConstant && wc == 4 && id_ok(w(1)) && id_ok(w(2)) && f32[w(1)]) {
            if (constant_out_of_half(w(3))) wide[w(2)] = 1;
        } else if (op == kOpConstantComposite && wc >= 4 && id_ok(w(2))) {
            for (uint32_t k = 3; k < wc; ++k) {
                if (id_ok(w(k)) && wide[w(k)]) wide[w(2)] = 1;
            }
        } else if (op == kOpFunction && wc >= 3) {
            fn_params.push_back({w(2), {}});
        } else if (op == kOpFunctionParameter && wc >= 3 && id_ok(w(2)) && !fn_params.empty()) {
            fn_params.back().second.push_back(w(2));
        }
        if (in_fn && has_type_and_result(op) && wc >= 3 && id_ok(w(2))) {
            def[w(2)] = idx;
            if ((op >= kOpAccessChain && op <= kOpPtrAccessChain) || op == kOpInBoundsPtrAccessChain ||
                op == kOpCopyObject) {
                if (wc >= 4 && id_ok(w(3))) root[w(2)] = root[w(3)];
            }
        }
        if (op == kOpFunctionEnd) in_fn = false;
        i += wc;
    }
    if (insert_at == 0) return false;

    // Backward taint: ids that must stay full precision.
    std::vector<uint8_t> full(bound, 0), var_full(bound, 0);
    std::vector<uint32_t> work;
    auto mark = [&](uint32_t id) {
        if (id != 0 && id < bound && !full[id]) {
            full[id] = 1;
            work.push_back(id);
        }
    };
    auto tracked_var = [&](uint32_t r) { return r != 0 && (sc[r] == kScFunction || sc[r] == kScPrivate); };
    std::vector<std::vector<uint32_t>> stored(bound);  // tracked variable -> values stored into it (built lazily)
    auto mark_var = [&](uint32_t r) {
        if (!tracked_var(r) || var_full[r]) return;
        var_full[r] = 1;
        for (uint32_t v : stored[r]) mark(v);
    };
    auto mark_words = [&](const Inst& in, uint32_t from) {
        for (uint32_t k = from; k < in.wc; ++k) mark(words[in.at + k]);
    };
    for (const Inst& in : insts) {
        if (!in.in_fn) continue;
        const uint32_t* iw = &words[in.at];
        switch (in.op) {
        case kOpStore: {
            if (in.wc < 3) break;
            const uint32_t ptr = iw[1], val = iw[2];
            mark(ptr);
            const uint32_t r = ptr < bound ? root[ptr] : 0;
            if (tracked_var(r)) {
                stored[r].push_back(val);
                if (var_full[r]) mark(val);
            } else if (!(r != 0 && sc[r] == kScOutput && !builtin[r])) {
                mark(val);  // built-in outputs, buffers, workgroup memory, unknown pointers
            }
            break;
        }
        case kOpCopyMemory:
        case kOpCopyMemorySized:
            mark_words(in, 1);
            for (uint32_t k = 1; k <= 2 && k < in.wc; ++k) {
                const uint32_t p = iw[k];
                if (p < bound) mark_var(root[p]);
            }
            break;
        case kOpImageWrite:  // image, coordinate, then optional image operands; the texel (3) may be relaxed
            if (in.wc > 1) mark(iw[1]);
            if (in.wc > 2) mark(iw[2]);
            mark_words(in, 4);
            break;
        case kOpBranchConditional:
        case kOpSwitch:
        case kOpReturnValue:
            if (in.wc > 1) mark(iw[1]);
            break;
        case kOpFunction:
        case kOpFunctionEnd:
        case kOpLabel:
        case 246: case 247: case 249: case 252: case 253: case 255:  // merges, branch, kill, return, unreachable
        case 256: case 257: case 8: case 317:                          // lifetime, line
        case 4416: case 5380:                                          // terminate, demote
            break;
        default:
            if (!has_type_and_result(in.op)) {
                mark_words(in, 1);  // unknown instruction: everything it reads stays full
            } else if (operands_are_sinks(in.op)) {
                mark_words(in, 3);
            } else if (in.op == kOpExtInst && in.wc >= 5 && (iw[3] != glsl_set || glsl_operands_are_sinks(iw[4]))) {
                mark_words(in, 5);
            }
            break;
        }
    }
    while (!work.empty()) {
        const uint32_t id = work.back();
        work.pop_back();
        const int32_t d = def[id];
        if (d < 0) continue;  // global (constant, variable, parameter of nothing) or no definition
        const Inst& in = insts[static_cast<size_t>(d)];
        if (in.op == kOpLoad && in.wc >= 4) {
            const uint32_t ptr = words[in.at + 3];
            mark(ptr);
            if (ptr < bound) mark_var(root[ptr]);
            continue;
        }
        mark_words(in, in.op == kOpExtInst ? 5 : 3);
    }

    // Forward rule (RelaxStats): the backward taint above only asks where a value goes. A value can be out of fp16's
    // reach on its way to a colour too: an x * x of a pixel coordinate is inf from x = 256 on (the P3 run of
    // 2026-11-27 with compute shaders relaxed kept only a ~250 x 250 px square of the frame). Sources: integer to
    // float conversions, loads of gl_FragCoord, out-of-range constants; everything computed from a source is one
    // too, through Function / Private variables, function parameters and return values. Not followed: image
    // results (a texel is data, not the coordinate it was read at), the condition of OpSelect, pointers (followed
    // through what is stored in the variable), and fract / normalize, whose results lie in [0, 1] whatever their
    // operand (they themselves stay 32-bit). Repeated until nothing changes: loops load before the store.
    std::vector<uint8_t> var_wide(bound, 0), ret_wide(bound, 0);
    for (bool changed = true; changed;) {
        changed = false;
        auto set = [&](uint32_t id) {
            if (id < bound && !wide[id]) {
                wide[id] = 1;
                changed = true;
            }
        };
        auto set_var = [&](uint32_t r) {
            if (tracked_var(r) && !var_wide[r]) {
                var_wide[r] = 1;
                changed = true;
            }
        };
        auto is_wide = [&](uint32_t id) { return id < bound && wide[id]; };
        auto any_wide = [&](const Inst& in, uint32_t from) {
            for (uint32_t k = from; k < in.wc; ++k) {
                if (is_wide(words[in.at + k])) return true;
            }
            return false;
        };
        auto root_of = [&](uint32_t ptr) { return ptr < bound ? root[ptr] : 0u; };
        uint32_t cur_fn = 0;
        for (const Inst& in : insts) {
            const uint32_t* iw = &words[in.at];
            // A variable initialised with a wide constant holds a wide value before any store: a global Private one
            // too (outside the functions; until 2026-12-09 skipped, and its loads were narrowed to fp16).
            if (in.op == kOpVariable && in.wc >= 5 && is_wide(iw[4])) set_var(iw[2] < bound ? iw[2] : 0u);
            if (!in.in_fn) continue;
            switch (in.op) {
            case kOpFunction:
                cur_fn = in.wc >= 3 ? iw[2] : 0;
                continue;
            case kOpStore:
                if (in.wc >= 3 && is_wide(iw[2])) set_var(root_of(iw[1]));
                continue;
            case kOpCopyMemory:
            case kOpCopyMemorySized:
                if (in.wc >= 3) {
                    const uint32_t src = root_of(iw[2]);
                    if (src != 0 && (var_wide[src] || builtin_kind[src] == kBuiltInFragCoord)) set_var(root_of(iw[1]));
                }
                continue;
            case kOpReturnValue:
                if (in.wc >= 2 && is_wide(iw[1]) && cur_fn != 0 && cur_fn < bound && !ret_wide[cur_fn]) {
                    ret_wide[cur_fn] = 1;
                    changed = true;
                }
                continue;
            default:
                break;
            }
            if (!has_type_and_result(in.op) || in.wc < 3) continue;
            const uint32_t id = iw[2];
            if (id >= bound || wide[id]) continue;
            bool w = false;
            switch (in.op) {
            case kOpConvertSToF:
            case kOpConvertUToF:
                w = true;
                break;
            case kOpLoad:
                if (in.wc >= 4) {
                    const uint32_t r = root_of(iw[3]);
                    w = r != 0 && (var_wide[r] || builtin_kind[r] == kBuiltInFragCoord);
                }
                break;
            case kOpVariable:  // a Function variable's initializer
                if (in.wc >= 5 && is_wide(iw[4])) set_var(id);
                break;
            case kOpFunctionParameter:  // set by the calls below
                break;
            case kOpFunctionCall:
                if (in.wc >= 4) {
                    const uint32_t callee = iw[3];
                    for (const auto& [fn, params] : fn_params) {
                        if (fn != callee) continue;
                        for (uint32_t k = 4; k < in.wc && k - 4 < params.size(); ++k) {
                            if (is_wide(iw[k])) set(params[k - 4]);
                        }
                    }
                    w = any_wide(in, 4) || (callee < bound && ret_wide[callee]);
                }
                break;
            case kOpSelect:
                w = any_wide(in, 4);
                break;
            case kOpExtInst:
                w = in.wc >= 5 && !(iw[3] == glsl_set && (iw[4] == kGlslFract || iw[4] == kGlslNormalize)) &&
                    any_wide(in, 5);
                break;
            default:
                w = !is_image_result(in.op) && !is_pointer_op(in.op) && any_wide(in, 3);
                break;
            }
            if (w) set(id);
        }
    }

    // Decorate what may be relaxed: ALU ops AND tracked Function/Private OpVariables (so Mesa's vtn +
    // nir_lower_mediump_vars lowers cross-block temporary variables to fp16 instead of inserting f16<->f32 conversions
    // on every OpStore/OpLoad).
    std::vector<uint32_t> deco;
    uint32_t candidates = 0, kept_range = 0;
    for (const Inst& in : insts) {
        if (in.wc < 4) continue;
        const uint32_t* iw = &words[in.at];
        const uint32_t type = iw[1], id = iw[2];
        if (type >= bound || id >= bound) continue;
        if (in.op == kOpVariable) {
            if (!ptr_f32[type] || !tracked_var(id) || stored[id].empty()) continue;
            if (var_full[id] || var_wide[id] || full[id] || wide[id]) continue;
            if (in.wc >= 5 && iw[4] < bound && (full[iw[4]] || wide[iw[4]])) continue;
            deco.push_back((3u << 16) | kOpDecorate);
            deco.push_back(id);
            deco.push_back(kDecorationRelaxedPrecision);
            continue;
        }
        if (!in.in_fn || !f32[type]) continue;
        const bool relaxable = core_relaxable(in.op) ||
                               (in.op == kOpExtInst && in.wc >= 5 && iw[3] == glsl_set && glsl_relaxable(iw[4]));
        if (!relaxable) continue;
        ++candidates;
        if (full[id]) continue;
        if (wide[id]) {
            ++kept_range;
            continue;
        }
        // The decoration converts the operands to 16 bits, so one that fp16 does not hold keeps the instruction
        // 32-bit even when its result is in range whatever the operand (normalize; until 2026-12-03 such an
        // instruction was relaxed).
        bool wide_operand = false;
        for (uint32_t k = in.op == kOpExtInst ? 5 : 3; k < in.wc && !wide_operand; ++k) {
            wide_operand = iw[k] < bound && wide[iw[k]];
        }
        if (wide_operand) {
            ++kept_range;
            continue;
        }
        deco.push_back((3u << 16) | kOpDecorate);
        deco.push_back(id);
        deco.push_back(kDecorationRelaxedPrecision);
    }
    if (stats) {
        stats->candidates = candidates;
        stats->relaxed = static_cast<uint32_t>(deco.size() / 3);
        stats->kept_range = kept_range;
    }
    if (deco.empty()) return true;
    words.insert(words.begin() + static_cast<std::ptrdiff_t>(insert_at), deco.begin(), deco.end());
    return true;
}

void set_relaxed_precision(bool on, const char* filter) {
    std::lock_guard lk(g_relax_mtx);
    g_relax_fs = g_relax_cs = false;
    g_relax_tags.clear();
    std::string word;
    auto flush = [&] {
        if (word == "fs") g_relax_fs = true;
        else if (word == "cs") g_relax_cs = true;
        else if (!word.empty()) g_relax_tags.push_back(word);
        word.clear();
    };
    for (const char* p = filter ? filter : ""; *p; ++p) {
        if (std::isspace(static_cast<unsigned char>(*p)) || *p == ',') flush();
        else word.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(*p))));
    }
    flush();
    if (!g_relax_fs && !g_relax_cs && g_relax_tags.empty()) g_relax_fs = g_relax_cs = true;
    g_relax_on.store(on, std::memory_order_release);
    std::string tags;
    for (const std::string& t : g_relax_tags) tags += " " + t;
    MLR_LOGW(kTag, "RelaxedPrecision (P3) %s: %s%s%s%s -- experiment, fp16 math where results never reach coordinates, "
             "addresses, comparisons or depth and are not computed from integers, gl_FragCoord or constants fp16 "
             "does not hold", on ? "on" : "off", g_relax_fs ? "every fragment shader; " : "",
             g_relax_cs ? "every compute shader; " : "", g_relax_tags.empty() ? "" : "shaders",
             tags.c_str());
}

void maybe_relax_precision(const MetallibFunction& fn, std::vector<uint32_t>& spirv) {
    if (!g_relax_on.load(std::memory_order_acquire)) return;
    if (fn.stage != ShaderStage::Fragment && fn.stage != ShaderStage::Compute) return;
    const std::string tag = std::string(shader_stage_tag(fn.stage)) + ":" + shader_hash_hex(fn, 6);
    bool listed = false;
    {
        std::lock_guard lk(g_relax_mtx);
        for (const std::string& t : g_relax_tags) listed = listed || tag.compare(0, t.size(), t) == 0;
        if (!listed && !(fn.stage == ShaderStage::Fragment ? g_relax_fs : g_relax_cs)) return;
    }
    RelaxStats st;
    if (!relax_precision_spirv(spirv, &st)) {
        MLR_LOGW(kTag, "RelaxedPrecision %s (%s): the SPIR-V did not parse, left as it is", tag.c_str(),
                 fn.name.c_str());
        return;
    }
    const uint64_t n = g_relax_modules.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint64_t cand = g_relax_candidates.fetch_add(st.candidates, std::memory_order_relaxed) + st.candidates;
    const uint64_t done = g_relax_done.fetch_add(st.relaxed, std::memory_order_relaxed) + st.relaxed;
    if (listed || n <= 64 || n % 256 == 0) {
        MLR_LOGI(kTag, "RelaxedPrecision %s (%s): %u of %u float operations fp16 (%u kept 32-bit by value range) | "
                 "totals: %llu shaders, %llu of %llu",
                 tag.c_str(), fn.name.c_str(), st.relaxed, st.candidates, st.kept_range,
                 static_cast<unsigned long long>(n),
                 static_cast<unsigned long long>(done), static_cast<unsigned long long>(cand));
    }
}

}  // namespace machlator::gfx::metal
