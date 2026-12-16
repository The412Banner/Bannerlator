// MSL source compiler, step 2: tokens of the preprocessed source (msl_preprocess.hpp).
//
// Identifiers / keywords, integer literals (decimal, hex, octal; u suffix), floating literals (f / h suffix; an
// unsuffixed one is a float, Metal has no double), punctuators. Every token keeps the line:column it starts at.
// `]]` is never one token: `a[b[c]]` is two closing brackets, the parser recognises `[[ attr ]]` from two `[`.
// Part of the MSL -> AIR compiler (msl_to_air.hpp).

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace machlator::gfx::metal::msl {

struct SrcLoc {
    uint32_t line = 0;
    uint32_t col = 0;
};

struct Token {
    enum Kind : uint8_t { Ident, IntLit, FloatLit, Punct, End };
    Kind kind = End;
    std::string text;
    SrcLoc loc;
    uint64_t int_value = 0;   // IntLit
    bool is_unsigned = false; // IntLit: u suffix, or a hex / octal value that only fits an unsigned int
    double float_value = 0;   // FloatLit
    char float_suffix = 0;    // FloatLit: 'f', 'h' or 0
};

// Tokenizes `src`; false with "line:col: message" in `err` on a character or literal the lexer does not know.
bool tokenize(const std::string& src, std::vector<Token>& out, std::string& err);

}  // namespace machlator::gfx::metal::msl
