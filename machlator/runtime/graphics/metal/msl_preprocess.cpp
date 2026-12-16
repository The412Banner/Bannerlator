// MSL preprocessor (msl_preprocess.hpp).

#include "msl_preprocess.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace machlator::gfx::metal::msl {
namespace {

struct PpTok {
    enum Kind : uint8_t { Ident, Number, Punct, Space, Literal };
    Kind kind = Punct;
    std::string text;
    std::vector<std::string> hide;  // macros that must not expand this token again (the macro's own expansion)
};

struct Macro {
    bool function_like = false;
    std::vector<std::string> params;
    std::vector<PpTok> body;
};

bool is_ident_start(char c) { return std::isalpha(static_cast<unsigned char>(c)) || c == '_'; }
bool is_ident_char(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

// Splits a line (or a run of lines) into preprocessing tokens. Newlines are Space tokens of their own.
std::vector<PpTok> pp_tokenize(const std::string& s) {
    std::vector<PpTok> out;
    size_t i = 0;
    const size_t n = s.size();
    while (i < n) {
        const char c = s[i];
        PpTok t;
        if (c == '\n') {
            t.kind = PpTok::Space;
            t.text = "\n";
            ++i;
        } else if (std::isspace(static_cast<unsigned char>(c))) {
            size_t j = i;
            while (j < n && s[j] != '\n' && std::isspace(static_cast<unsigned char>(s[j]))) ++j;
            t.kind = PpTok::Space;
            t.text = s.substr(i, j - i);
            i = j;
        } else if (is_ident_start(c)) {
            size_t j = i;
            while (j < n && is_ident_char(s[j])) ++j;
            t.kind = PpTok::Ident;
            t.text = s.substr(i, j - i);
            i = j;
        } else if (std::isdigit(static_cast<unsigned char>(c)) ||
                   (c == '.' && i + 1 < n && std::isdigit(static_cast<unsigned char>(s[i + 1])))) {
            // pp-number: digits, letters, dots, and e+ / e- / p+ / p- exponent signs.
            size_t j = i + 1;
            while (j < n) {
                const char d = s[j];
                if (is_ident_char(d) || d == '.') {
                    ++j;
                } else if ((d == '+' || d == '-') && (s[j - 1] == 'e' || s[j - 1] == 'E' || s[j - 1] == 'p' ||
                                                     s[j - 1] == 'P')) {
                    ++j;
                } else {
                    break;
                }
            }
            t.kind = PpTok::Number;
            t.text = s.substr(i, j - i);
            i = j;
        } else if (c == '"' || c == '\'') {
            size_t j = i + 1;
            while (j < n && s[j] != c && s[j] != '\n') {
                if (s[j] == '\\' && j + 1 < n) ++j;
                ++j;
            }
            if (j < n && s[j] == c) ++j;
            t.kind = PpTok::Literal;
            t.text = s.substr(i, j - i);
            i = j;
        } else {
            static const char* const kTwo[] = {"##", "<<", ">>", "<=", ">=", "==", "!=", "&&", "||", "::", "->",
                                               "++", "--", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^="};
            t.kind = PpTok::Punct;
            t.text = std::string(1, c);
            if (i + 1 < n) {
                for (const char* p : kTwo) {
                    if (s[i] == p[0] && s[i + 1] == p[1]) {
                        t.text = p;
                        break;
                    }
                }
            }
            i += t.text.size();
        }
        out.push_back(std::move(t));
    }
    return out;
}

class Preprocessor {
public:
    explicit Preprocessor(std::string& err) : err_(err) {}

    std::map<std::string, Macro> macros;

    bool fail(uint32_t line, uint32_t col, const std::string& msg) {
        if (err_.empty()) err_ = std::to_string(line) + ":" + std::to_string(col) + ": " + msg;
        return false;
    }
    bool failed() const { return !err_.empty(); }

    // Full macro expansion of a token list (rescanning, hide sets against recursion).
    bool expand(const std::vector<PpTok>& in, std::vector<PpTok>& out, uint32_t line) {
        std::deque<PpTok> q(in.begin(), in.end());
        int guard = 0;
        while (!q.empty()) {
            if (++guard > 2000000) return fail(line, 1, "macro expansion does not terminate");
            PpTok t = std::move(q.front());
            q.pop_front();
            if (t.kind != PpTok::Ident) {
                out.push_back(std::move(t));
                continue;
            }
            auto it = macros.find(t.text);
            bool hidden = false;
            for (const auto& h : t.hide) hidden = hidden || h == t.text;
            if (it == macros.end() || hidden) {
                out.push_back(std::move(t));
                continue;
            }
            const Macro& m = it->second;
            std::vector<std::string> hide = t.hide;
            hide.push_back(t.text);
            std::vector<PpTok> repl;
            if (!m.function_like) {
                if (!substitute(m, {}, repl, line)) return false;
            } else {
                // Needs an argument list: '(' after optional whitespace (newlines included).
                size_t k = 0;
                while (k < q.size() && q[k].kind == PpTok::Space) ++k;
                if (k >= q.size() || q[k].text != "(") {
                    out.push_back(std::move(t));
                    continue;
                }
                std::vector<std::vector<PpTok>> args(1);
                int depth = 0;
                size_t j = k + 1;
                bool closed = false;
                uint32_t newlines = 0;
                for (; j < q.size(); ++j) {
                    const PpTok& a = q[j];
                    if (a.text == "\n") ++newlines;
                    if (a.kind == PpTok::Punct && a.text == "(") {
                        ++depth;
                    } else if (a.kind == PpTok::Punct && a.text == ")") {
                        if (depth == 0) {
                            closed = true;
                            break;
                        }
                        --depth;
                    } else if (a.kind == PpTok::Punct && a.text == "," && depth == 0) {
                        args.emplace_back();
                        continue;
                    }
                    args.back().push_back(a);
                }
                if (!closed) return fail(line, 1, "unterminated invocation of macro '" + t.text + "'");
                q.erase(q.begin(), q.begin() + static_cast<std::ptrdiff_t>(j + 1));
                if (m.params.empty() && args.size() == 1) {
                    bool blank = true;
                    for (const auto& a : args[0]) blank = blank && a.kind == PpTok::Space;
                    if (blank) args.clear();
                }
                if (args.size() != m.params.size()) {
                    return fail(line, 1, "macro '" + t.text + "' takes " + std::to_string(m.params.size()) +
                                             " arguments, " + std::to_string(args.size()) + " given");
                }
                if (!substitute(m, args, repl, line)) return false;
                // Newlines inside the arguments are kept after the expansion (line numbers stay aligned).
                for (uint32_t nl = 0; nl < newlines; ++nl) {
                    PpTok s;
                    s.kind = PpTok::Space;
                    s.text = "\n";
                    repl.push_back(s);
                }
            }
            for (auto& r : repl) {
                if (r.kind == PpTok::Ident) r.hide.insert(r.hide.end(), hide.begin(), hide.end());
            }
            q.insert(q.begin(), repl.begin(), repl.end());
        }
        return true;
    }

    bool define(const std::vector<PpTok>& toks, size_t i, uint32_t line) {
        while (i < toks.size() && toks[i].kind == PpTok::Space) ++i;
        if (i >= toks.size() || toks[i].kind != PpTok::Ident) return fail(line, 1, "#define without a macro name");
        const std::string name = toks[i].text;
        ++i;
        Macro m;
        if (i < toks.size() && toks[i].text == "(") {  // function-like: '(' right after the name
            m.function_like = true;
            ++i;
            bool expect_param = true;
            for (;; ++i) {
                if (i >= toks.size()) return fail(line, 1, "unterminated parameter list of macro '" + name + "'");
                const PpTok& p = toks[i];
                if (p.kind == PpTok::Space) continue;
                if (p.text == ")") break;
                if (p.text == ",") {
                    expect_param = true;
                    continue;
                }
                if (p.kind != PpTok::Ident || !expect_param) {
                    return fail(line, 1, "unsupported parameter '" + p.text + "' of macro '" + name + "'");
                }
                m.params.push_back(p.text);
                expect_param = false;
            }
            ++i;
        }
        while (i < toks.size() && toks[i].kind == PpTok::Space) ++i;
        size_t e = toks.size();
        while (e > i && toks[e - 1].kind == PpTok::Space) --e;
        for (size_t k = i; k < e; ++k) {
            PpTok t = toks[k];
            if (t.kind == PpTok::Space) {
                if (!m.body.empty() && m.body.back().kind == PpTok::Space) continue;
                t.text = " ";
            }
            m.body.push_back(std::move(t));
        }
        macros[name] = std::move(m);
        return true;
    }

    // #if / #elif expression value.
    bool eval_condition(const std::vector<PpTok>& toks, size_t i, uint32_t line, int64_t& value) {
        std::vector<PpTok> pre;
        for (; i < toks.size(); ++i) {
            if (toks[i].kind == PpTok::Ident && toks[i].text == "defined") {
                size_t k = i + 1;
                while (k < toks.size() && toks[k].kind == PpTok::Space) ++k;
                bool paren = k < toks.size() && toks[k].text == "(";
                if (paren) {
                    ++k;
                    while (k < toks.size() && toks[k].kind == PpTok::Space) ++k;
                }
                if (k >= toks.size() || toks[k].kind != PpTok::Ident) return fail(line, 1, "defined without a name");
                PpTok r;
                r.kind = PpTok::Number;
                r.text = macros.count(toks[k].text) ? "1" : "0";
                if (paren) {
                    ++k;
                    while (k < toks.size() && toks[k].kind == PpTok::Space) ++k;
                    if (k >= toks.size() || toks[k].text != ")") return fail(line, 1, "defined( without ')'");
                }
                pre.push_back(r);
                i = k;
                continue;
            }
            pre.push_back(toks[i]);
        }
        std::vector<PpTok> ex;
        if (!expand(pre, ex, line)) return false;
        cond_.clear();
        for (auto& t : ex) {
            if (t.kind == PpTok::Space) continue;
            if (t.kind == PpTok::Ident) {  // identifiers left after expansion are 0 (true is 1, as in C++)
                t.kind = PpTok::Number;
                t.text = t.text == "true" ? "1" : "0";
            }
            cond_.push_back(t);
        }
        pos_ = 0;
        line_ = line;
        if (cond_.empty()) return fail(line, 1, "empty #if expression");
        value = ternary();
        if (failed()) return false;
        if (pos_ != cond_.size()) return fail(line, 1, "unexpected '" + cond_[pos_].text + "' in #if expression");
        return true;
    }

private:
    std::string& err_;
    std::vector<PpTok> cond_;
    size_t pos_ = 0;
    uint32_t line_ = 0;

    bool substitute(const Macro& m, const std::vector<std::vector<PpTok>>& args, std::vector<PpTok>& out,
                    uint32_t line) {
        auto param_index = [&](const PpTok& t) -> int {
            if (t.kind != PpTok::Ident) return -1;
            for (size_t p = 0; p < m.params.size(); ++p) {
                if (m.params[p] == t.text) return static_cast<int>(p);
            }
            return -1;
        };
        auto trimmed = [](const std::vector<PpTok>& a) {
            size_t b = 0, e = a.size();
            while (b < e && a[b].kind == PpTok::Space) ++b;
            while (e > b && a[e - 1].kind == PpTok::Space) --e;
            return std::vector<PpTok>(a.begin() + static_cast<std::ptrdiff_t>(b),
                                      a.begin() + static_cast<std::ptrdiff_t>(e));
        };
        const auto& body = m.body;
        auto next_non_space = [&](size_t k) {
            ++k;
            while (k < body.size() && body[k].kind == PpTok::Space) ++k;
            return k;
        };
        for (size_t k = 0; k < body.size(); ++k) {
            const PpTok& t = body[k];
            if (t.kind == PpTok::Punct && t.text == "#" && m.function_like) {  // stringification
                const size_t a = next_non_space(k);
                const int p = a < body.size() ? param_index(body[a]) : -1;
                if (p < 0) return fail(line, 1, "'#' is not followed by a macro parameter");
                std::string s = "\"";
                for (const auto& x : trimmed(args[static_cast<size_t>(p)])) {
                    if (x.kind == PpTok::Space) {
                        s += ' ';
                        continue;
                    }
                    for (char c : x.text) {
                        if (c == '"' || c == '\\') s += '\\';
                        s += c;
                    }
                }
                s += '"';
                PpTok r;
                r.kind = PpTok::Literal;
                r.text = s;
                out.push_back(r);
                k = a;
                continue;
            }
            if (t.kind == PpTok::Punct && t.text == "##") {
                // Paste the previous output token with the next body token (raw argument when it is a parameter).
                while (!out.empty() && out.back().kind == PpTok::Space) out.pop_back();
                const size_t a = next_non_space(k);
                if (out.empty() || a >= body.size()) return fail(line, 1, "'##' at the edge of a macro body");
                std::vector<PpTok> right;
                const int p = param_index(body[a]);
                if (p >= 0) {
                    right = trimmed(args[static_cast<size_t>(p)]);
                } else {
                    right.push_back(body[a]);
                }
                std::string joined = out.back().text;
                out.pop_back();
                if (!right.empty()) {
                    joined += right.front().text;
                    right.erase(right.begin());
                }
                for (auto& r : pp_tokenize(joined)) out.push_back(std::move(r));
                for (auto& r : right) out.push_back(std::move(r));
                k = a;
                continue;
            }
            const int p = param_index(t);
            if (p >= 0) {
                // Raw when the next token is '##', fully expanded otherwise.
                const size_t a = next_non_space(k);
                const std::vector<PpTok> raw = trimmed(args[static_cast<size_t>(p)]);
                if (a < body.size() && body[a].text == "##") {
                    out.insert(out.end(), raw.begin(), raw.end());
                    // An empty argument before '##' is a placemarker (C11 6.10.3.3): the paste joins the right side
                    // with nothing, not with the token before the parameter, and is not "at the edge of the body".
                    // An empty Punct, removed below. Until 2026-12-09: a false error or a wrong paste.
                    if (raw.empty()) out.push_back(PpTok{});
                } else {
                    std::vector<PpTok> ex;
                    if (!expand(raw, ex, line)) return false;
                    out.insert(out.end(), ex.begin(), ex.end());
                }
                continue;
            }
            out.push_back(t);
        }
        out.erase(std::remove_if(out.begin(), out.end(),
                                 [](const PpTok& x) { return x.kind == PpTok::Punct && x.text.empty(); }),
                  out.end());
        return true;
    }

    // #if expression grammar (C precedence), 64-bit signed arithmetic.
    const PpTok* peek() { return pos_ < cond_.size() ? &cond_[pos_] : nullptr; }
    bool accept(const char* p) {
        if (pos_ < cond_.size() && cond_[pos_].kind == PpTok::Punct && cond_[pos_].text == p) {
            ++pos_;
            return true;
        }
        return false;
    }
    int64_t ternary() {
        const int64_t c = logical_or();
        if (accept("?")) {
            const int64_t a = ternary();
            if (!accept(":")) {
                fail(line_, 1, "'?' without ':' in #if expression");
                return 0;
            }
            const int64_t b = ternary();
            return c ? a : b;
        }
        return c;
    }
    int64_t logical_or() {
        int64_t v = logical_and();
        while (accept("||")) {
            const int64_t r = logical_and();
            v = (v || r) ? 1 : 0;
        }
        return v;
    }
    int64_t logical_and() {
        int64_t v = bit_or();
        while (accept("&&")) {
            const int64_t r = bit_or();
            v = (v && r) ? 1 : 0;
        }
        return v;
    }
    int64_t bit_or() {
        int64_t v = bit_xor();
        while (accept("|")) v |= bit_xor();
        return v;
    }
    int64_t bit_xor() {
        int64_t v = bit_and();
        while (accept("^")) v ^= bit_and();
        return v;
    }
    int64_t bit_and() {
        int64_t v = equality();
        while (accept("&")) v &= equality();
        return v;
    }
    int64_t equality() {
        int64_t v = relational();
        for (;;) {
            if (accept("==")) {
                v = v == relational();
            } else if (accept("!=")) {
                v = v != relational();
            } else {
                return v;
            }
        }
    }
    int64_t relational() {
        int64_t v = shift();
        for (;;) {
            if (accept("<=")) {
                v = v <= shift();
            } else if (accept(">=")) {
                v = v >= shift();
            } else if (accept("<")) {
                v = v < shift();
            } else if (accept(">")) {
                v = v > shift();
            } else {
                return v;
            }
        }
    }
    int64_t shift() {
        int64_t v = additive();
        for (;;) {
            if (accept("<<")) {
                v = static_cast<int64_t>(static_cast<uint64_t>(v) << (additive() & 63));
            } else if (accept(">>")) {
                v >>= (additive() & 63);
            } else {
                return v;
            }
        }
    }
    int64_t additive() {
        int64_t v = multiplicative();
        for (;;) {
            if (accept("+")) {
                v += multiplicative();
            } else if (accept("-")) {
                v -= multiplicative();
            } else {
                return v;
            }
        }
    }
    int64_t multiplicative() {
        int64_t v = unary();
        for (;;) {
            const bool mul = accept("*");
            const bool div = !mul && accept("/");
            const bool mod = !mul && !div && accept("%");
            if (!mul && !div && !mod) return v;
            const int64_t r = unary();
            if ((div || mod) && r == 0) {
                fail(line_, 1, "division by zero in #if expression");
                return 0;
            }
            v = mul ? v * r : div ? v / r : v % r;
        }
    }
    int64_t unary() {
        if (accept("!")) return !unary();
        if (accept("~")) return ~unary();
        if (accept("-")) return -unary();
        if (accept("+")) return unary();
        return primary();
    }
    int64_t primary() {
        if (accept("(")) {
            const int64_t v = ternary();
            if (!accept(")")) fail(line_, 1, "missing ')' in #if expression");
            return v;
        }
        const PpTok* t = peek();
        if (t == nullptr || t->kind != PpTok::Number) {
            fail(line_, 1, t ? "unexpected '" + t->text + "' in #if expression" : "truncated #if expression");
            return 0;
        }
        ++pos_;
        std::string s = t->text;
        while (!s.empty() && (s.back() == 'u' || s.back() == 'U' || s.back() == 'l' || s.back() == 'L')) s.pop_back();
        int base = 10;
        size_t b = 0;
        if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
            base = 16;
            b = 2;
        } else if (s.size() > 1 && s[0] == '0') {
            base = 8;
            b = 1;
        }
        uint64_t v = 0;
        for (size_t k = b; k < s.size(); ++k) {
            const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(s[k])));
            int d = -1;
            if (c >= '0' && c <= '9') d = c - '0';
            if (c >= 'a' && c <= 'f') d = 10 + (c - 'a');
            if (d < 0 || d >= base) {
                fail(line_, 1, "invalid integer '" + t->text + "' in #if expression");
                return 0;
            }
            v = v * static_cast<uint64_t>(base) + static_cast<uint64_t>(d);
        }
        return static_cast<int64_t>(v);
    }
};

// Comments become spaces. C splices lines before it removes comments, so a comment never ends a logical line: a line
// comment ending in a backslash goes on to the next line, and a block comment over several lines is one space in one
// logical line (`#define X a /* .. \n .. */ b` defines X as `a b`). Both keep their physical lines as "\\\n", which
// the line splicing in preprocess() joins (until 2026-12-09 the newlines were kept bare: the directive ended inside
// the comment, and the line after `// ... \` was compiled).
std::string strip_comments(const std::string& s) {
    std::string o;
    o.reserve(s.size());
    size_t i = 0;
    const size_t n = s.size();
    while (i < n) {
        const char c = s[i];
        if (c == '"' || c == '\'') {
            size_t j = i + 1;
            while (j < n && s[j] != c && s[j] != '\n') {
                if (s[j] == '\\' && j + 1 < n) ++j;
                ++j;
            }
            if (j < n && s[j] == c) ++j;
            o.append(s, i, j - i);
            i = j;
        } else if (c == '/' && i + 1 < n && s[i + 1] == '/') {
            o += ' ';
            while (i < n && s[i] != '\n') {
                // A backslash right before the newline (or "\r\n") continues the comment on the next line.
                const bool splice = s[i] == '\\' &&
                                    ((i + 1 < n && s[i + 1] == '\n') || (i + 2 < n && s[i + 1] == '\r' && s[i + 2] == '\n'));
                if (splice) {
                    i += s[i + 1] == '\r' ? 3 : 2;
                    o += "\\\n";
                    continue;
                }
                ++i;
            }
        } else if (c == '/' && i + 1 < n && s[i + 1] == '*') {
            i += 2;
            o += ' ';
            while (i < n && !(s[i] == '*' && i + 1 < n && s[i + 1] == '/')) {
                if (s[i] == '\n') o += "\\\n";
                ++i;
            }
            i = i < n ? i + 2 : n;
        } else {
            o += c;
            ++i;
        }
    }
    return o;
}

}  // namespace

bool preprocess(const std::string& src, const std::vector<std::pair<std::string, std::string>>& predefs,
                std::string& out, std::string& err) {
    err.clear();
    out.clear();
    Preprocessor pp(err);
    for (const auto& [name, value] : predefs) {
        if (!pp.define(pp_tokenize(name + " " + value), 0, 0)) return false;
    }
    // Logical lines: physical lines joined at a trailing backslash.
    struct Line {
        std::string text;
        uint32_t number = 0;    // 1-based first physical line
        uint32_t physical = 1;  // physical lines it spans
    };
    std::vector<Line> lines;
    {
        const std::string text = strip_comments(src);
        size_t i = 0;
        uint32_t no = 1;
        while (i <= text.size()) {
            size_t e = text.find('\n', i);
            if (e == std::string::npos) e = text.size();
            std::string l = text.substr(i, e - i);
            if (!l.empty() && l.back() == '\r') l.pop_back();
            if (!lines.empty() && !lines.back().text.empty() && lines.back().text.back() == '\\' &&
                lines.back().physical > 0 && lines.back().number + lines.back().physical == no) {
                lines.back().text.pop_back();
                lines.back().text += l;
                ++lines.back().physical;
            } else {
                lines.push_back({l, no, 1});
            }
            ++no;
            if (e == text.size()) break;
            i = e + 1;
        }
    }
    struct Cond {
        bool parent_active = true;
        bool taken = false;  // a branch of this #if was already active
        bool active = true;
        bool else_seen = false;
        uint32_t line = 0;
    };
    std::vector<Cond> conds;
    auto active = [&] { return conds.empty() || conds.back().active; };
    std::string chunk;  // pending text lines, expanded together (a macro call may span lines)
    uint32_t chunk_lines = 0, chunk_first = 0;
    auto flush = [&]() -> bool {
        if (chunk_lines == 0) return true;
        std::vector<PpTok> ex;
        if (!pp.expand(pp_tokenize(chunk), ex, chunk_first)) return false;
        uint32_t nl = 0;
        for (const auto& t : ex) {
            out += t.text;
            if (t.text == "\n") ++nl;
        }
        for (; nl < chunk_lines; ++nl) out += '\n';
        chunk.clear();
        chunk_lines = 0;
        return true;
    };
    for (const Line& l : lines) {
        size_t p = 0;
        while (p < l.text.size() && std::isspace(static_cast<unsigned char>(l.text[p]))) ++p;
        const bool directive = p < l.text.size() && l.text[p] == '#';
        if (!directive) {
            if (active()) {
                if (chunk_lines == 0) chunk_first = l.number;
                chunk += l.text;
                for (uint32_t k = 0; k < l.physical; ++k) chunk += '\n';
                chunk_lines += l.physical;
            } else {
                if (!flush()) return false;
                out.append(l.physical, '\n');
            }
            continue;
        }
        if (!flush()) return false;
        const std::vector<PpTok> toks = pp_tokenize(l.text.substr(p + 1));
        size_t i = 0;
        while (i < toks.size() && toks[i].kind == PpTok::Space) ++i;
        const std::string name = i < toks.size() ? toks[i].text : "";
        ++i;
        const uint32_t ln = l.number;
        const uint32_t col = static_cast<uint32_t>(p + 1);
        auto fail = [&](const std::string& m) {
            if (err.empty()) err = std::to_string(ln) + ":" + std::to_string(col) + ": " + m;
            return false;
        };
        if (name == "if" || name == "ifdef" || name == "ifndef") {
            Cond c;
            c.parent_active = active();
            c.line = ln;
            bool v = false;
            if (c.parent_active) {
                if (name == "if") {
                    int64_t x = 0;
                    if (!pp.eval_condition(toks, i, ln, x)) return false;
                    v = x != 0;
                } else {
                    while (i < toks.size() && toks[i].kind == PpTok::Space) ++i;
                    if (i >= toks.size() || toks[i].kind != PpTok::Ident) return fail("#" + name + " without a name");
                    v = pp.macros.count(toks[i].text) != 0;
                    if (name == "ifndef") v = !v;
                }
            }
            c.active = c.parent_active && v;
            c.taken = c.active;
            conds.push_back(c);
        } else if (name == "elif") {
            if (conds.empty() || conds.back().else_seen) return fail("#elif without #if");
            Cond& c = conds.back();
            if (c.parent_active && !c.taken) {
                int64_t x = 0;
                if (!pp.eval_condition(toks, i, ln, x)) return false;
                c.active = x != 0;
                c.taken = c.active;
            } else {
                c.active = false;
            }
        } else if (name == "else") {
            if (conds.empty() || conds.back().else_seen) return fail("#else without #if");
            Cond& c = conds.back();
            c.else_seen = true;
            c.active = c.parent_active && !c.taken;
            c.taken = true;
        } else if (name == "endif") {
            if (conds.empty()) return fail("#endif without #if");
            conds.pop_back();
        } else if (!active()) {
            // Other directives inside an inactive branch are skipped unread.
        } else if (name == "define") {
            if (!pp.define(toks, i, ln)) return false;
        } else if (name == "undef") {
            while (i < toks.size() && toks[i].kind == PpTok::Space) ++i;
            if (i >= toks.size() || toks[i].kind != PpTok::Ident) return fail("#undef without a name");
            pp.macros.erase(toks[i].text);
        } else if (name == "include" || name == "pragma" || name == "line" || name.empty()) {
            // <metal_stdlib> and friends are built in; pragmas carry no meaning for the compiler.
        } else if (name == "error") {
            return fail("#error" + l.text.substr(std::min(l.text.size(), p + 6)));
        } else if (name == "warning") {
            // Not an error.
        } else {
            return fail("unsupported preprocessor directive #" + name);
        }
        out.append(l.physical, '\n');
    }
    if (!flush()) return false;
    if (!conds.empty()) {
        if (err.empty()) err = std::to_string(conds.back().line) + ":1: unterminated #if";
        return false;
    }
    return err.empty();
}

}  // namespace machlator::gfx::metal::msl
