// An undefined value that a shader calculates with becomes zero.
//
// Apple's Metal compiler folds calls under fast math and can leave `undef` as the plain operand of one: Unreal
// Engine 5's tonemapper has `fast_clamp(undef, -1, 1)`, what is left of sign() of its film grain noise, and adds the
// result to every pixel's colour. OpUndef gives a driver the right to choose any value. Qualcomm's chooses an ordinary
// number. Mesa (nir_opt_undef, so Turnip and PanVK) chooses NaN for a float operation, because NaN lets it delete
// everything calculated from it: the whole tonemapper became one instruction that writes NaN, which a colour target
// keeps as black. The game ran, its 3D picture and its movies were black, and only the interface drawn afterwards was
// visible (Frostpunk 2 and Oceanhorn 3 on Turnip, 2026-12-14).
//
// Only a value that is undefined as a whole is replaced. A vector constant with some undefined lanes (a third of all
// shaders have one) is how LLVM writes "this lane is not used", and nothing reads those lanes.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace machlator::gfx::metal {

namespace spirv_undef_detail {
// Operations that calculate: what they give depends on the value of every operand. Moving a value around (composites,
// OpStore, OpPhi, OpReturnValue) does not count, an undefined one may stay undefined there, and neither does OpSelect:
// drivers take its other operand, which is what the Metal compiler meant.
constexpr bool calculates(uint32_t op) {
    return (op >= 109 && op <= 124) ||  // conversions, OpBitcast
           (op >= 126 && op <= 152) ||  // arithmetic
           (op >= 154 && op <= 168) ||  // OpAny ... OpLogicalNot
           (op >= 170 && op <= 191) ||  // comparisons
           (op >= 194 && op <= 205) ||  // bit operations
           (op >= 207 && op <= 215);    // derivatives
}
}  // namespace spirv_undef_detail

// Turns the module-level OpUndef constants that such an operation reads into OpConstantNull of the same type, in place
// (both are three words: type, result id). Returns how many; a module that does not parse is left alone.
inline uint32_t zero_undef_operands(std::vector<uint32_t>& words) {
    constexpr uint32_t kOpUndef = 1, kOpExtInst = 12, kOpConstantNull = 46, kOpFunction = 54;
    constexpr uint32_t kOpTypeBool = 20, kOpTypeVector = 23;  // 20 bool, 21 int, 22 float, 23 vector
    if (words.size() < 5 || words[0] != 0x07230203u) return 0;
    struct Undef {
        uint32_t id;
        size_t pos;
        bool used;
    };
    std::vector<uint32_t> value_types;
    std::vector<Undef> undefs;
    uint32_t lo = ~0u, hi = 0, found = 0;
    bool in_function = false;
    for (size_t i = 5; i < words.size();) {
        const uint32_t count = words[i] >> 16, op = words[i] & 0xffffu;
        if (count == 0 || count > words.size() - i) return 0;
        size_t first_operand = 0;
        if (op >= kOpTypeBool && op <= kOpTypeVector && count >= 2) {
            value_types.push_back(words[i + 1]);
        } else if (op == kOpUndef && count == 3 && !in_function) {
            bool value = false;
            for (uint32_t t : value_types) value = value || t == words[i + 1];
            if (value) {
                const uint32_t id = words[i + 2];
                undefs.push_back({id, i, false});
                if (id < lo) lo = id;
                if (id > hi) hi = id;
            }
        } else if (op == kOpFunction) {
            in_function = true;
            if (undefs.empty()) return 0;
        } else if (op == kOpExtInst) {
            first_operand = 5;  // type, result, instruction set, instruction number
        } else if (spirv_undef_detail::calculates(op)) {
            first_operand = 3;  // type, result
        }
        if (first_operand != 0) {
            for (size_t k = first_operand; k < count; ++k) {
                const uint32_t id = words[i + k];
                if (id < lo || id > hi) continue;
                for (Undef& u : undefs) {
                    if (u.id == id && !u.used) {
                        u.used = true;
                        ++found;
                    }
                }
            }
        }
        i += count;
    }
    if (found == 0) return 0;
    for (const Undef& u : undefs) {
        if (u.used) words[u.pos] = (3u << 16) | kOpConstantNull;
    }
    return found;
}

}  // namespace machlator::gfx::metal