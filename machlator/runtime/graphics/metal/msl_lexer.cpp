// MSL lexer (msl_lexer.hpp).

#include "msl_lexer.hpp"

#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <string>

namespace machlator::gfx::metal::msl {

bool tokenize(const std::string& src, std::vector<Token>& out, std::string& err) {
    out.clear();
    err.clear();
    uint32_t line = 1, col = 1;
    size_t i = 0;
    const size_t n = src.size();
    auto fail = [&](uint32_t l, uint32_t c, const std::string& m) {
        err = std::to_string(l) + ":" + std::to_string(c) + ": " + m;
        return false;
    };
    auto advance = [&](size_t k) {
        for (size_t j = 0; j < k && i < n; ++j, ++i) {
            if (src[i] == '\n') {
                ++line;
                col = 1;
            } else {
                ++col;
            }
        }
    };
    static const char* const kPuncts[] = {
        "<<=", ">>=", "::", "->", "++", "--", "<<", ">>", "<=", ">=", "==", "!=", "&&", "||", "+=", "-=", "*=", "/=",
        "%=", "&=", "|=", "^=", "{", "}", "(", ")", "[", "]", ";", ",", ".", "?", ":", "+", "-", "*", "/", "%", "&",
        "|", "^", "~", "!", "=", "<", ">", "#"};
    while (i < n) {
        const char c = src[i];
        if (std::isspace(static_cast<unsigned char>(c))) {
            advance(1);
            continue;
        }
        Token t;
        t.loc = {line, col};
        if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
            size_t j = i;
            while (j < n && (std::isalnum(static_cast<unsigned char>(src[j])) || src[j] == '_')) ++j;
            t.kind = Token::Ident;
            t.text = src.substr(i, j - i);
            advance(j - i);
            out.push_back(std::move(t));
            continue;
        }
        if (std::isdigit(static_cast<unsigned char>(c)) ||
            (c == '.' && i + 1 < n && std::isdigit(static_cast<unsigned char>(src[i + 1])))) {
            size_t j = i;
            const bool hex = c == '0' && i + 1 < n && (src[i + 1] == 'x' || src[i + 1] == 'X');
            bool is_float = false;
            if (hex) {
                j += 2;
                while (j < n && std::isxdigit(static_cast<unsigned char>(src[j]))) ++j;
                if (j < n && (src[j] == '.' || src[j] == 'p' || src[j] == 'P')) {
                    return fail(line, col, "hexadecimal floating literals are not supported");
                }
            } else {
                while (j < n && std::isdigit(static_cast<unsigned char>(src[j]))) ++j;
                if (j < n && src[j] == '.') {
                    is_float = true;
                    ++j;
                    while (j < n && std::isdigit(static_cast<unsigned char>(src[j]))) ++j;
                }
                if (j < n && (src[j] == 'e' || src[j] == 'E')) {
                    size_t k = j + 1;
                    if (k < n && (src[k] == '+' || src[k] == '-')) ++k;
                    if (k < n && std::isdigit(static_cast<unsigned char>(src[k]))) {
                        is_float = true;
                        j = k;
                        while (j < n && std::isdigit(static_cast<unsigned char>(src[j]))) ++j;
                    }
                }
            }
            const std::string digits = src.substr(i, j - i);
            std::string suffix;
            while (j < n && (std::isalnum(static_cast<unsigned char>(src[j])) || src[j] == '_')) suffix += src[j++];
            t.text = src.substr(i, j - i);
            if (is_float) {
                t.kind = Token::FloatLit;
                t.float_value = std::strtod(digits.c_str(), nullptr);
                if (suffix == "f" || suffix == "F") {
                    t.float_suffix = 'f';
                } else if (suffix == "h" || suffix == "H") {
                    t.float_suffix = 'h';
                } else if (!suffix.empty()) {
                    return fail(t.loc.line, t.loc.col, "unsupported floating literal suffix '" + suffix + "'");
                }
            } else {
                if (!hex && (suffix == "f" || suffix == "F" || suffix == "h" || suffix == "H")) {
                    // `1f` is not C++ but some generators write it; read it as the floating value.
                    t.kind = Token::FloatLit;
                    t.float_value = std::strtod(digits.c_str(), nullptr);
                    t.float_suffix = static_cast<char>(std::tolower(static_cast<unsigned char>(suffix[0])));
                } else {
                    t.kind = Token::IntLit;
                    errno = 0;
                    const bool octal = !hex && digits.size() > 1 && digits[0] == '0';
                    t.int_value = std::strtoull(digits.c_str(), nullptr, hex ? 16 : (octal ? 8 : 10));
                    if (errno == ERANGE || t.int_value > 0xFFFFFFFFull) {
                        return fail(t.loc.line, t.loc.col, "integer literal '" + t.text + "' does not fit 32 bits");
                    }
                    if (suffix == "u" || suffix == "U") {
                        t.is_unsigned = true;
                    } else if (!suffix.empty()) {
                        return fail(t.loc.line, t.loc.col, "unsupported integer literal suffix '" + suffix + "'");
                    } else if (t.int_value > 0x7FFFFFFFull) {
                        if (!hex && !octal) {
                            return fail(t.loc.line, t.loc.col, "integer literal '" + t.text + "' needs a long type");
                        }
                        t.is_unsigned = true;  // C++: a hex / octal literal takes the first type it fits
                    }
                }
            }
            advance(j - i);
            out.push_back(std::move(t));
            continue;
        }
        if (c == '"' || c == '\'') return fail(line, col, "string and character literals are not supported");
        bool matched = false;
        for (const char* p : kPuncts) {
            const size_t len = std::char_traits<char>::length(p);
            if (src.compare(i, len, p) == 0) {
                t.kind = Token::Punct;
                t.text = p;
                advance(len);
                matched = true;
                break;
            }
        }
        if (!matched) return fail(line, col, std::string("unexpected character '") + c + "'");
        out.push_back(std::move(t));
    }
    Token e;
    e.kind = Token::End;
    e.loc = {line, col};
    out.push_back(e);
    return true;
}

}  // namespace machlator::gfx::metal::msl
