// MSL parser (msl_parser.hpp).

#include "msl_parser.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <utility>

namespace machlator::gfx::metal::msl {

bool is_builtin_type_name(const std::string& n) {
    static const std::set<std::string> kNames = [] {
        std::set<std::string> s{"void",        "sampler",      "texture1d",  "texture2d",     "texture3d",
                                "texturecube", "texture2d_ms", "depth2d",    "depth2d_array", "depthcube",
                                "texture2d_array", "texturecube_array", "depthcube_array", "texture_buffer",
                                "depth2d_ms", "texture2d_ms_array",
                                // atomics in device / threadgroup memory
                                "atomic_uint", "atomic_int",
                                // variable rasterization rate (an identity map here: msl_to_air.cpp)
                                "rasterization_rate_map_decoder", "rasterization_rate_map_data",
                                // tessellation: factor buffer records, post-tessellation control points
                                "MTLTriangleTessellationFactorsHalf", "MTLQuadTessellationFactorsHalf",
                                "patch_control_point"};
        for (const char* b : {"bool", "char", "uchar", "short", "ushort", "int", "uint", "long", "ulong", "half",
                              "float", "double"}) {
            s.insert(b);
            for (const char* n : {"2", "3", "4"}) s.insert(std::string(b) + n);
            for (const char* m : {"2x2", "2x3", "2x4", "3x2", "3x3", "3x4", "4x2", "4x3", "4x4"}) {
                if (std::string(b) == "half" || std::string(b) == "float") s.insert(std::string(b) + m);
            }
        }
        for (const char* p : {"packed_float2", "packed_float3", "packed_float4", "packed_half2", "packed_half3",
                              "packed_half4", "packed_int2", "packed_int3", "packed_int4", "packed_uint2",
                              "packed_uint3", "packed_uint4"}) {
            s.insert(p);
        }
        s.insert("vec");  // metal::vec<T, N>
        return s;
    }();
    return kNames.count(n) != 0;
}

namespace {

struct ParseError {
    SrcLoc loc;
    std::string msg;
};

bool is_qualifier(const std::string& s) {
    return s == "const" || s == "constexpr" || s == "static" || s == "constant" || s == "device" || s == "thread" ||
           s == "threadgroup" || s == "volatile" || s == "inline";
}

class Parser {
public:
    Parser(const std::vector<Token>& t, Program& p) : toks_(t), prog_(p) {}

    void run() {
        while (!at_end()) {
            if (is_ident("using") && !peek_is(2, "=")) {  // using namespace metal;
                next();
                if (!is_ident("namespace")) {
                    // `using metal::insert_bits;` (Civilization VI 1.4.6, inside its namespace): names are found
                    // without the qualifier anyway.
                    while (!at_end() && !is(";")) next();
                    expect(";");
                    continue;
                }
                expect_ident("namespace");
                ident();
                expect(";");
                continue;
            }
            if (accept(";")) continue;
            // `namespace aspyr { ... }` (Civilization VI 1.4.6's MSL wraps its helpers in one): the declarations
            // inside are file-scope ones, and `aspyr::name` in a type or an expression is `name`. Names are not
            // kept apart per namespace: two namespaces declaring the same name are refused as a redefinition later.
            if (is_ident("namespace") && peek(1).kind == Token::Ident && peek_is(2, "{")) {
                next();
                namespaces_.insert(ident());
                expect("{");
                ++namespace_depth_;
                continue;
            }
            if (namespace_depth_ > 0 && accept("}")) {
                --namespace_depth_;
                continue;
            }
            if (is_ident("struct") && peek(1).kind == Token::Ident && (peek_is(2, "{") || peek_is(2, ";"))) {
                parse_struct();
                continue;
            }
            if (is_ident("template") && peek_is(1, "<")) {
                // `template <typename T, ...> T f(...) { ... }`: a function template (helper functions only); the
                // compiler instantiates it per call with the types deduced from the arguments.
                const SrcLoc tl = cur().loc;
                next();
                expect("<");
                std::vector<std::string> tparams, vparams, aparams;
                for (;;) {
                    if (is_ident("typename") || is_ident("class")) {
                        next();
                        tparams.push_back(ident());
                    } else if (is_ident("access") && peek(1).kind == Token::Ident) {
                        next();  // `template<typename T, access a> struct ...`: struct templates only
                        aparams.push_back(ident());
                    } else if (is_ident("int") || is_ident("uint") || is_ident("short") || is_ident("ushort") ||
                               is_ident("uchar") || is_ident("char")) {
                        next();  // `template <int N>`: an integer parameter
                        vparams.push_back(ident());
                    } else {
                        error("only type and integer template parameters are supported");
                    }
                    if (!accept(",")) break;
                }
                expect(">");
                if (is_ident("struct")) {
                    if (!vparams.empty()) error("integer parameters of a struct template are not supported");
                    parse_texture_wrapper(tl, tparams, aparams);
                    continue;
                }
                if (!aparams.empty()) throw ParseError{tl, "access template parameters are supported for structs only"};
                for (const auto& n : tparams) struct_names_.insert(n);
                const size_t nfn = prog_.functions.size();
                parse_global();
                for (const auto& n : tparams) struct_names_.erase(n);
                if (prog_.functions.size() != nfn + 1 || !prog_.functions.back().qualifier.empty()) {
                    throw ParseError{tl, "a template must declare a helper function"};
                }
                prog_.functions.back().tparams = std::move(tparams);
                prog_.functions.back().vparams = std::move(vparams);
                continue;
            }
            if (is_ident("typedef") || is_ident("template") || is_ident("namespace") || is_ident("enum") ||
                is_ident("class") || is_ident("union")) {
                throw ParseError{cur().loc, "'" + cur().text + "' declarations are not supported"};
            }
            parse_global();
        }
    }

private:
    const std::vector<Token>& toks_;
    Program& prog_;
    size_t pos_ = 0;
    std::set<std::string> struct_names_;
    std::set<std::string> namespaces_;  // the source's own namespaces (their prefix is dropped)
    int namespace_depth_ = 0;

    // `ns::` of one of the source's namespaces at the cursor: skipped.
    void skip_own_namespace_prefix() {
        while (cur().kind == Token::Ident && namespaces_.count(cur().text) && peek_is(1, "::")) {
            next();
            next();
        }
    }

    const Token& cur() const { return toks_[pos_]; }
    const Token& peek(size_t k) const { return toks_[std::min(pos_ + k, toks_.size() - 1)]; }
    bool peek_is(size_t k, const char* p) const {
        const Token& t = peek(k);
        return t.kind == Token::Punct && t.text == p;
    }
    bool at_end() const { return cur().kind == Token::End; }
    void next() {
        if (!at_end()) ++pos_;
    }
    bool is(const char* p) const { return cur().kind == Token::Punct && cur().text == p; }
    bool is_ident(const char* s) const { return cur().kind == Token::Ident && cur().text == s; }
    bool accept(const char* p) {
        if (is(p)) {
            next();
            return true;
        }
        return false;
    }
    [[noreturn]] void error(const std::string& m) const { throw ParseError{cur().loc, m}; }
    void expect(const char* p) {
        if (!accept(p)) {
            error(std::string("expected '") + p + "', found '" + (at_end() ? std::string("end of file") : cur().text) +
                  "'");
        }
    }
    void expect_ident(const char* s) {
        if (!is_ident(s)) error(std::string("expected '") + s + "'");
        next();
    }
    std::string ident() {
        if (cur().kind != Token::Ident) error("expected an identifier, found '" + cur().text + "'");
        std::string s = cur().text;
        next();
        return s;
    }

    bool is_type_name(const std::string& n) const { return is_builtin_type_name(n) || struct_names_.count(n) != 0; }

    // A declaration starts here: qualifiers, or a type name followed by a declarator / template / & / *.
    bool is_decl_start() const {
        if (cur().kind != Token::Ident) return false;
        if (is_qualifier(cur().text)) return true;
        size_t k = 0;  // past `ns::` of the source's own namespaces (aspyr::Pair p;)
        while (peek(k).kind == Token::Ident && namespaces_.count(peek(k).text) && peek_is(k + 1, "::")) k += 2;
        if (peek(k).kind != Token::Ident || !is_type_name(peek(k).text)) return false;
        const Token& n = peek(k + 1);
        return n.kind == Token::Ident || (n.kind == Token::Punct && (n.text == "<" || n.text == "&" || n.text == "*"));
    }

    TypeRef parse_type() {
        TypeRef t;
        t.loc = cur().loc;
        for (;;) {
            if (cur().kind != Token::Ident || !is_qualifier(cur().text)) break;
            const std::string q = cur().text;
            next();
            if (q == "const") {
                t.is_const = true;
            } else if (q == "constexpr") {
                t.is_constexpr = true;
                t.is_const = true;
            } else if (q == "static") {
                t.is_static = true;
            } else if (q == "volatile" || q == "inline") {
                // no meaning for the generated code
            } else {
                if (!t.addrspace.empty() && t.addrspace != q) error("two address spaces in one type");
                t.addrspace = q;
            }
        }
        if (is_ident("struct")) next();  // `struct Foo x` (C style)
        if (is_ident("unsigned") || is_ident("signed")) error("'" + cur().text + "' types are not supported");
        if (is_ident("metal") && peek_is(1, "::")) {  // metal::float4
            next();
            next();
        }
        skip_own_namespace_prefix();
        t.loc = cur().loc;
        t.name = ident();
        if (!is_type_name(t.name)) {
            throw ParseError{t.loc, "unknown type '" + t.name + "'"};
        }
        if (is("<")) {
            next();
            int depth = 0;
            std::string arg;
            for (;;) {
                if (at_end()) error("unterminated template argument list");
                if (depth == 0 && (is(",") || is(">") || is(">>"))) {
                    t.targs.push_back(arg);
                    arg.clear();
                    if (accept(",")) continue;
                    if (is(">>")) error("'>>' closing a template argument list is not supported");
                    next();
                    break;
                }
                if (is("<")) ++depth;
                if (is(">")) --depth;
                arg += cur().text;
                next();
            }
        }
        for (;;) {
            if (is_ident("const")) {
                t.is_const = true;
                next();
            } else if (cur().kind == Token::Ident &&
                       (cur().text == "constant" || cur().text == "device" || cur().text == "thread" ||
                        cur().text == "threadgroup")) {
                t.addrspace = cur().text;
                next();
            } else {
                break;
            }
        }
        if (accept("&")) {
            t.is_ref = true;
        } else if (accept("*")) {
            t.is_ptr = true;
            if (is_ident("const")) next();
        }
        return t;
    }

    std::vector<Attr> parse_attrs() {
        std::vector<Attr> out;
        while (is("[") && peek_is(1, "[")) {
            next();
            next();
            for (;;) {
                Attr a;
                a.loc = cur().loc;
                a.name = ident();
                while (accept("::")) a.name += "::" + ident();  // [[clang::optnone]] and the like
                if (accept("(")) {
                    if (!is(")")) {
                        for (;;) {
                            a.args.push_back(assignment());
                            if (!accept(",")) break;
                        }
                    }
                    expect(")");
                }
                out.push_back(std::move(a));
                if (!accept(",")) break;
            }
            expect("]");
            expect("]");
        }
        return out;
    }

    void parse_struct() {
        StructDecl s;
        s.loc = cur().loc;
        next();  // struct
        s.name = ident();
        struct_names_.insert(s.name);
        if (accept(";")) return;  // forward declaration
        expect("{");
        while (!accept("}")) {
            if (at_end()) error("unterminated struct " + s.name);
            TypeRef t = parse_type();
            for (;;) {
                StructMember m;
                m.loc = cur().loc;
                m.type = t;
                m.name = ident();
                // The bound before or after the attribute: `float d [[clip_distance]] [2];` (Civilization VI).
                auto bound = [&] {
                    if (!is("[") || peek_is(1, "[")) return;
                    if (m.is_array) error("multi-dimensional arrays are not supported");
                    next();
                    m.is_array = true;
                    if (!is("]")) m.array_size = ternary();
                    expect("]");
                    if (is("[") && !peek_is(1, "[")) error("multi-dimensional arrays are not supported");
                };
                bound();
                m.attrs = parse_attrs();
                bound();
                s.members.push_back(std::move(m));
                if (!accept(",")) break;
            }
            expect(";");
        }
        expect(";");
        prog_.structs.push_back(std::move(s));
    }

    void parse_global() {
        std::vector<Attr> lead = parse_attrs();
        if (cur().kind == Token::Ident &&
            (cur().text == "vertex" || cur().text == "fragment" || cur().text == "kernel")) {
            FunctionDecl f;
            f.loc = cur().loc;
            f.qualifier = cur().text;
            f.attrs = std::move(lead);
            next();
            f.ret = parse_type();
            parse_function_rest(f);
            return;
        }
        if (!lead.empty()) error("attributes before a declaration that is not a function");
        TypeRef t = parse_type();
        // Function: `T name(` followed by a parameter type or ')'.
        if (cur().kind == Token::Ident && peek_is(1, "(")) {
            const Token& a = peek(2);
            const bool params = (a.kind == Token::Punct && a.text == ")") ||
                                (a.kind == Token::Ident && (is_qualifier(a.text) || is_type_name(a.text)));
            if (params && t.name != "sampler") {
                FunctionDecl f;
                f.loc = t.loc;
                f.ret = t;
                parse_function_rest(f);
                return;
            }
        }
        auto st = std::make_unique<Stmt>();
        st->kind = Stmt::Decl;
        st->loc = t.loc;
        st->type = t;
        parse_declarators(*st);
        expect(";");
        prog_.globals.push_back(std::move(st));
    }

    // `[N]` (one or more) after an array parameter's name: the parameter becomes a pointer.
    void skip_param_array_bounds(Param& p) {
        if (p.type.addrspace.empty() || p.type.is_ptr || p.type.is_ref)
            error("array parameters are supported for device / constant / threadgroup buffers only");
        while (is("[") && !peek_is(1, "[")) {
            next();
            int depth = 1;
            while (depth > 0) {
                if (cur().kind == Token::End) error("unterminated array bound");
                if (is("[")) ++depth;
                else if (is("]")) --depth;
                next();
            }
        }
        p.type.is_ptr = true;
    }

    void parse_texture_wrapper(SrcLoc tl, const std::vector<std::string>& tparams,
                               const std::vector<std::string>& aparams) {
        TextureWrapperDecl w;
        w.loc = tl;
        w.tparams = tparams;
        next();  // struct
        w.name = ident();
        expect("{");
        std::set<std::string> added;
        auto add_name = [&](const std::string& n) {
            if (struct_names_.insert(n).second) added.insert(n);
        };
        for (const auto& n : tparams) add_name(n);
        std::map<std::string, TypeRef> typedefs;
        // A typedef name becomes its type (qualifiers of the use kept); an access parameter becomes access::read.
        auto expand = [&](TypeRef t) {
            if (auto it = typedefs.find(t.name); it != typedefs.end()) {
                const TypeRef& d = it->second;
                t.name = d.name;
                t.targs = d.targs;
            }
            for (auto& a : t.targs) {
                if (std::find(aparams.begin(), aparams.end(), a) != aparams.end()) a = "access::read";
            }
            return t;
        };
        bool have_ctor = false;
        std::string ctor_member;
        SrcLoc ctor_loc;
        while (!accept("}")) {
            if (at_end()) error("unterminated struct " + w.name);
            if (is_ident("typedef")) {
                next();
                TypeRef t = parse_type();
                const std::string n = ident();
                expect(";");
                typedefs[n] = t;
                add_name(n);
                continue;
            }
            if (is_ident(w.name.c_str()) && peek_is(1, "(")) {
                // The constructor: exactly `S(TY t) : member(t) {}`.
                ctor_loc = cur().loc;
                next();
                expect("(");
                parse_type();
                const std::string pn = ident();
                expect(")");
                expect(":");
                ctor_member = ident();
                expect("(");
                if (ident() != pn) throw ParseError{ctor_loc, "the constructor of " + w.name + " must only store its argument"};
                expect(")");
                expect("{");
                expect("}");
                have_ctor = true;
                continue;
            }
            if (is_ident("METAL_FUNC")) next();  // Metal's `inline __attribute__((always_inline))`
            const TypeRef t = parse_type();
            if (cur().kind == Token::Ident && peek_is(1, "(")) {
                FunctionDecl f;
                f.loc = t.loc;
                f.ret = expand(t);
                parse_function_rest(f, /*method=*/true);
                for (auto& p : f.params) p.type = expand(p.type);
                f.tparams = tparams;
                w.methods.push_back(std::move(f));
                continue;
            }
            if (!w.member.empty()) error(w.name + ": a struct template may hold one texture only");
            w.member_type = expand(t);
            w.member = ident();
            expect(";");
        }
        expect(";");
        for (const auto& n : added) struct_names_.erase(n);
        if (w.member.empty() || !have_ctor || ctor_member != w.member) {
            throw ParseError{tl, "struct template " + w.name + " must hold one texture and a constructor that stores it"};
        }
        for (auto& f : w.methods) {
            Param self;
            self.loc = f.loc;
            self.type = w.member_type;
            self.name = w.member;
            f.params.insert(f.params.begin(), std::move(self));
        }
        struct_names_.insert(w.name);
        prog_.wrappers.push_back(std::move(w));
    }

    void parse_function_rest(FunctionDecl& f, bool method = false) {
        f.name = ident();
        expect("(");
        if (!is(")")) {
            if (is_ident("void") && peek_is(1, ")")) {
                next();
            } else {
                for (;;) {
                    Param p;
                    p.loc = cur().loc;
                    p.type = parse_type();
                    p.name = ident();
                    // An array parameter is a pointer to its first element, as in C++: `constant float4 cb[2]`.
                    // Civilization VI 1.4.6's MSL puts the attribute between the name and the bound:
                    // `const constant float4 CB0_cb0 [[ buffer(0) ]] [2]` (C++ allows both places). The bound is
                    // skipped: Metal does not check it either. Only for an address-space type (a buffer argument).
                    const bool array_first = is("[") && !peek_is(1, "[");
                    if (array_first) skip_param_array_bounds(p);
                    p.attrs = parse_attrs();
                    if (!array_first && is("[") && !peek_is(1, "[")) skip_param_array_bounds(p);
                    f.params.push_back(std::move(p));
                    if (!accept(",")) break;
                }
            }
        }
        expect(")");
        if (method) {
            if (is_ident("const")) next();
            if (!is("{")) error("expected the body of " + f.name);
            f.body = block();
            return;
        }
        for (auto& a : parse_attrs()) f.attrs.push_back(std::move(a));
        if (accept(";")) {
            prog_.functions.push_back(std::move(f));
            return;
        }
        if (!is("{")) error("expected a function body");
        f.body = block();
        prog_.functions.push_back(std::move(f));
    }

    void parse_declarators(Stmt& st) {
        for (;;) {
            Declarator d;
            d.loc = cur().loc;
            d.name = ident();
            if (is("[") && !peek_is(1, "[")) {
                next();
                d.is_array = true;
                if (!is("]")) d.array_size = ternary();
                expect("]");
                if (is("[") && !peek_is(1, "[")) error("multi-dimensional arrays are not supported");
            }
            d.attrs = parse_attrs();
            if (accept("=")) {
                d.init = is("{") ? init_list() : assignment();
            } else if (is("(")) {
                next();
                d.has_ctor = true;
                if (!is(")")) {
                    for (;;) {
                        d.ctor_args.push_back(assignment());
                        if (!accept(",")) break;
                    }
                }
                expect(")");
            } else if (is("{")) {
                d.init = init_list();
            }
            st.decls.push_back(std::move(d));
            if (!accept(",")) break;
        }
    }

    ExprP init_list() {
        auto e = std::make_unique<Expr>();
        e->kind = Expr::InitList;
        e->loc = cur().loc;
        expect("{");
        while (!is("}")) {
            std::string designator;
            if (is(".") && peek(1).kind == Token::Ident && peek_is(2, "=")) {  // `.member = value`
                designator = peek(1).text;
                next();
                next();
                next();
            }
            e->kids.push_back(is("{") ? init_list() : assignment());
            e->kids.back()->designator = designator;
            if (!accept(",")) break;
        }
        expect("}");
        return e;
    }

    StmtP block() {
        auto s = std::make_unique<Stmt>();
        s->kind = Stmt::Block;
        s->loc = cur().loc;
        expect("{");
        while (!accept("}")) {
            if (at_end()) throw ParseError{s->loc, "unterminated block"};
            s->body.push_back(statement());
        }
        return s;
    }

    StmtP statement() {
        auto s = std::make_unique<Stmt>();
        s->loc = cur().loc;
        if (is("{")) return block();
        if (accept(";")) {
            s->kind = Stmt::Empty;
            return s;
        }
        if (cur().kind == Token::Ident) {
            const std::string& k = cur().text;
            if (k == "if") {
                next();
                s->kind = Stmt::If;
                expect("(");
                s->cond = expression();
                expect(")");
                s->body.push_back(statement());
                if (is_ident("else")) {
                    next();
                    s->body.push_back(statement());
                }
                return s;
            }
            if (k == "while") {
                next();
                s->kind = Stmt::While;
                expect("(");
                s->cond = expression();
                expect(")");
                s->body.push_back(statement());
                return s;
            }
            if (k == "do") {
                next();
                s->kind = Stmt::DoWhile;
                s->body.push_back(statement());
                expect_ident("while");
                expect("(");
                s->cond = expression();
                expect(")");
                expect(";");
                return s;
            }
            if (k == "for") {
                next();
                s->kind = Stmt::For;
                expect("(");
                if (!accept(";")) {
                    if (is_decl_start()) {
                        auto d = std::make_unique<Stmt>();
                        d->kind = Stmt::Decl;
                        d->loc = cur().loc;
                        d->type = parse_type();
                        parse_declarators(*d);
                        s->init = std::move(d);
                    } else {
                        auto d = std::make_unique<Stmt>();
                        d->kind = Stmt::ExprS;
                        d->loc = cur().loc;
                        d->expr = expression();
                        s->init = std::move(d);
                    }
                    expect(";");
                }
                if (!is(";")) s->cond = expression();
                expect(";");
                if (!is(")")) s->expr = expression();
                expect(")");
                s->body.push_back(statement());
                return s;
            }
            if (k == "switch") {
                next();
                s->kind = Stmt::Switch;
                expect("(");
                s->cond = expression();
                expect(")");
                s->body.push_back(statement());
                return s;
            }
            if (k == "case") {
                next();
                s->kind = Stmt::Case;
                s->expr = ternary();
                expect(":");
                return s;
            }
            if (k == "default" && peek_is(1, ":")) {
                next();
                next();
                s->kind = Stmt::Default;
                return s;
            }
            if (k == "break" || k == "continue") {
                next();
                s->kind = k == "break" ? Stmt::Break : Stmt::Continue;
                expect(";");
                return s;
            }
            if (k == "return") {
                next();
                s->kind = Stmt::Return;
                if (!is(";")) s->expr = expression();
                expect(";");
                return s;
            }
            if (k == "goto" || k == "asm") error("'" + k + "' is not supported");
            if (is_decl_start()) {
                s->kind = Stmt::Decl;
                s->type = parse_type();
                parse_declarators(*s);
                expect(";");
                return s;
            }
        }
        s->kind = Stmt::ExprS;
        s->expr = expression();
        expect(";");
        return s;
    }

    // ---- expressions ----
    ExprP make(Expr::Kind k, SrcLoc loc) {
        auto e = std::make_unique<Expr>();
        e->kind = k;
        e->loc = loc;
        return e;
    }

    ExprP expression() {
        ExprP e = assignment();
        while (is(",")) {  // `for (...; i++, j += 2)`
            auto c = make(Expr::Comma, cur().loc);
            next();
            c->kids.push_back(std::move(e));
            c->kids.push_back(assignment());
            e = std::move(c);
        }
        return e;
    }

    ExprP assignment() {
        ExprP lhs = ternary();
        static const char* const kOps[] = {"=", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "<<=", ">>="};
        for (const char* op : kOps) {
            if (is(op)) {
                auto e = make(Expr::Assign, cur().loc);
                e->name = op;
                next();
                e->kids.push_back(std::move(lhs));
                e->kids.push_back(is("{") ? init_list() : assignment());
                return e;
            }
        }
        return lhs;
    }

    ExprP ternary() {
        ExprP c = binary(4);
        if (is("?")) {
            auto e = make(Expr::Ternary, cur().loc);
            next();
            e->kids.push_back(std::move(c));
            e->kids.push_back(assignment());
            expect(":");
            e->kids.push_back(assignment());
            return e;
        }
        return c;
    }

    static int precedence(const Token& t) {
        if (t.kind != Token::Punct) return -1;
        const std::string& s = t.text;
        if (s == "*" || s == "/" || s == "%") return 13;
        if (s == "+" || s == "-") return 12;
        if (s == "<<" || s == ">>") return 11;
        if (s == "<" || s == ">" || s == "<=" || s == ">=") return 10;
        if (s == "==" || s == "!=") return 9;
        if (s == "&") return 8;
        if (s == "^") return 7;
        if (s == "|") return 6;
        if (s == "&&") return 5;
        if (s == "||") return 4;
        return -1;
    }

    ExprP binary(int min_prec) {
        ExprP lhs = unary();
        for (;;) {
            const int p = precedence(cur());
            if (p < min_prec) return lhs;
            auto e = make(Expr::Binary, cur().loc);
            e->name = cur().text;
            next();
            ExprP rhs = binary(p + 1);
            e->kids.push_back(std::move(lhs));
            e->kids.push_back(std::move(rhs));
            lhs = std::move(e);
        }
    }

    // `(` type `)` at the cursor: a C-style cast.
    bool is_cast_start() const {
        if (!is("(")) return false;
        size_t k = 1;
        while (peek(k).kind == Token::Ident && is_qualifier(peek(k).text)) ++k;
        const Token& t = peek(k);
        if (t.kind != Token::Ident || !is_type_name(t.text)) return false;
        const Token& a = peek(k + 1);
        return a.kind == Token::Punct && (a.text == ")" || a.text == "<" || a.text == "*" || a.text == "&");
    }

    ExprP unary() {
        // "*" / "&": dereference and address-of (the compiler accepts them where it knows the shape: HLSLcc's VRR
        // decoder `rasterization_rate_map_decoder m(*(constant rasterization_rate_map_data*)(&buf.vrrData))`).
        static const char* const kOps[] = {"-", "+", "!", "~", "++", "--", "*", "&"};
        for (const char* op : kOps) {
            if (is(op)) {
                auto e = make(Expr::Unary, cur().loc);
                e->name = op;
                next();
                e->kids.push_back(unary());
                return e;
            }
        }
        if (is_cast_start()) {
            auto e = make(Expr::Cast, cur().loc);
            next();
            e->cast_type = parse_type();
            expect(")");
            e->kids.push_back(is("{") ? init_list() : unary());  // `(T){ ... }`: compound literal
            return e;
        }
        return postfix();
    }

    ExprP postfix() {
        ExprP e = primary();
        for (;;) {
            if (is("(")) {
                auto c = make(Expr::Call, cur().loc);
                next();
                c->kids.push_back(std::move(e));
                if (!is(")")) {
                    for (;;) {
                        c->kids.push_back(assignment());
                        if (!accept(",")) break;
                    }
                }
                expect(")");
                e = std::move(c);
            } else if (is("[")) {
                if (peek_is(1, "[")) error("unexpected '[['");
                auto c = make(Expr::Index, cur().loc);
                next();
                c->kids.push_back(std::move(e));
                c->kids.push_back(expression());
                expect("]");
                e = std::move(c);
            } else if (is(".")) {
                auto c = make(Expr::Member, cur().loc);
                next();
                c->name = ident();
                c->kids.push_back(std::move(e));
                e = std::move(c);
            } else if (is("->")) {
                error("'->' is not supported");
            } else if (is("++") || is("--")) {
                auto c = make(Expr::Postfix, cur().loc);
                c->name = cur().text;
                next();
                c->kids.push_back(std::move(e));
                e = std::move(c);
            } else {
                return e;
            }
        }
    }

    ExprP primary() {
        const Token& t = cur();
        if (t.kind == Token::IntLit) {
            auto e = make(Expr::IntLit, t.loc);
            e->int_value = t.int_value;
            e->is_unsigned = t.is_unsigned;
            next();
            return e;
        }
        if (t.kind == Token::FloatLit) {
            auto e = make(Expr::FloatLit, t.loc);
            e->float_value = t.float_value;
            e->float_suffix = t.float_suffix;
            next();
            return e;
        }
        if (accept("(")) {
            ExprP e = expression();
            expect(")");
            return e;
        }
        if (is("{")) return init_list();
        if (t.kind == Token::Ident) {
            if (t.text == "true" || t.text == "false") {
                auto e = make(Expr::BoolLit, t.loc);
                e->int_value = t.text == "true" ? 1 : 0;
                next();
                return e;
            }
            if ((t.text == "as_type" || t.text == "static_cast" || t.text == "reinterpret_cast") && peek_is(1, "<")) {
                // as_type<T>(x): bit reinterpretation; static_cast<T>(x): a conversion like T(x);
                // reinterpret_cast<T *>(p): another view of a pointer (the compiler takes pointer types only: HLSLcc
                // writes `reinterpret_cast<device atomic_uint *>(&buf[i].value[k])` for an Interlocked* call).
                auto e = make(Expr::Cast, t.loc);
                e->name = t.text;
                next();
                expect("<");
                e->cast_type = parse_type();
                expect(">");
                expect("(");
                e->kids.push_back(expression());
                expect(")");
                return e;
            }
            if (t.text == "vec" && peek_is(1, "<")) {
                // vec<uint, N>(x): a constructor of a vector type spelt as a template; the callee keeps the type.
                auto e = make(Expr::Ident, t.loc);
                e->name = "vec";
                e->cast_type = parse_type();
                return e;
            }
            if (t.text == "sizeof" || t.text == "this" || t.text == "new" || t.text == "delete") {
                error("'" + t.text + "' is not supported");
            }
            if (namespaces_.count(t.text) && peek_is(1, "::")) {  // aspyr::helper(...) -> helper(...)
                skip_own_namespace_prefix();
                return primary();
            }
            auto e = make(Expr::Ident, t.loc);
            e->name = t.text;
            next();
            if (e->name == "metal" && is("::")) {  // metal::fma -> fma
                next();
                e->name = ident();
            }
            if (is("::")) {
                e->kind = Expr::Scoped;
                while (accept("::")) e->name += "::" + ident();
            }
            return e;
        }
        error("unexpected '" + (t.kind == Token::End ? std::string("end of file") : t.text) + "'");
    }
};

}  // namespace

bool parse_program(const std::vector<Token>& toks, Program& out, std::string& err) {
    err.clear();
    out = Program{};
    if (toks.empty()) {
        err = "1:1: empty token stream";
        return false;
    }
    // metal_stdlib's fixed-width typedefs (Unity 6: `constant uint32_t rp_output_remap_mask [[function_constant(1)]]`)
    // are spelt as the types they name, wherever they appear (declarations, casts, constructors).
    static const std::pair<const char*, const char*> kTypedefs[] = {
        {"uint8_t", "uchar"},  {"int8_t", "char"},  {"uint16_t", "ushort"}, {"int16_t", "short"},
        {"uint32_t", "uint"},  {"int32_t", "int"},  {"uint64_t", "ulong"},  {"int64_t", "long"},
        {"size_t", "ulong"},   {"ptrdiff_t", "long"}};
    std::vector<Token> canon;
    const std::vector<Token>* use = &toks;
    for (size_t i = 0; i < toks.size(); ++i) {
        if (toks[i].kind != Token::Ident) continue;
        for (const auto& [from, to] : kTypedefs) {
            if (toks[i].text != from) continue;
            if (use == &toks) {
                canon = toks;
                use = &canon;
            }
            canon[i].text = to;
        }
    }
    try {
        Parser p(*use, out);
        p.run();
    } catch (const ParseError& e) {
        err = std::to_string(e.loc.line) + ":" + std::to_string(e.loc.col) + ": " + e.msg;
        return false;
    }
    return true;
}

}  // namespace machlator::gfx::metal::msl
