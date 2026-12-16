// MSL source compiler, step 1: the C preprocessor subset Metal shader sources use.
//
// Unity (HLSLcc) sources need: comments, line continuations, #include (ignored: <metal_stdlib> and friends are built
// into the compiler), object- and function-like #define (with # and ##), #undef, #if / #ifdef / #ifndef / #elif /
// #else / #endif with integer expressions and defined(), #pragma (ignored), #error. UnityPlayer prepends its own
// #define lines (XLT_REMAP_O and the like); the caller passes them as predefined macros.
//
// The output keeps the line structure of the input (a directive or a continued line becomes an empty line), so
// line:column positions of later stages point into the original source.
// Part of the MSL -> AIR compiler (msl_to_air.hpp).

#pragma once

#include <string>
#include <utility>
#include <vector>

namespace machlator::gfx::metal::msl {

// Expands `src`. `predefs`: (name, replacement) object-like macros defined before the first line, e.g.
// {"__METAL_VERSION__", "230"}. False with "line:col: message" in `err` on a malformed directive, an unterminated
// #if, an #error, or an unbalanced macro invocation.
bool preprocess(const std::string& src, const std::vector<std::pair<std::string, std::string>>& predefs,
                std::string& out, std::string& err);

}  // namespace machlator::gfx::metal::msl
