// MSL source compiler, step 3: syntax tree of the MSL subset and its parser (tokens from msl_lexer.hpp).
//
// The subset is what shader generators emit for vertex and fragment functions (Unity's HLSLcc first): structs with
// [[attributes]], global constant arrays and constexpr samplers, entry functions with attributed parameters, local
// declarations, expressions with C++ precedence (calls, constructors, swizzles, member / index access, ?:, C-style
// casts), if / else, while, do / while, for, switch / case / default, break / continue / return, blocks. Templates
// appear as texture types (texture2d<float, access::sample>), as `vec<T, N>` and as helper function templates with
// type and integer parameters. Anything else is a parse error at its line:column -- nothing is skipped silently.
// Part of the MSL -> AIR compiler (msl_to_air.hpp).

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "msl_lexer.hpp"

namespace machlator::gfx::metal::msl {

// A type as written: `const constant FGlobals_Type&`, `texture2d<float, access::sample>`, `float4`.
struct TypeRef {
    SrcLoc loc;
    std::string name;
    std::vector<std::string> targs;  // template arguments as text ("float", "access::sample")
    bool is_const = false;
    bool is_constexpr = false;
    bool is_static = false;
    std::string addrspace;           // "constant", "device", "thread", "threadgroup" or ""
    bool is_ref = false;
    bool is_ptr = false;
};

struct Expr;
using ExprP = std::unique_ptr<Expr>;

struct Attr {
    SrcLoc loc;
    std::string name;
    std::vector<ExprP> args;
};

struct Expr {
    enum Kind : uint8_t {
        IntLit,     // int_value, is_unsigned
        FloatLit,   // float_value, float_suffix
        BoolLit,    // int_value 0 / 1
        Ident,      // name
        Scoped,     // name = "a::b" (component::y, filter::linear)
        Member,     // kids[0].name
        Index,      // kids[0][kids[1]]
        Call,       // kids[0] = callee (Ident: function / constructor, Member: method), kids[1..] = arguments
        Unary,      // op kids[0]: "-", "+", "!", "~", "++", "--", "*" (dereference), "&" (address-of) (prefix)
        Postfix,    // kids[0] op: "++", "--"
        Binary,     // kids[0] op kids[1]
        Assign,     // kids[0] op kids[1], op "=", "+=", ...
        Ternary,    // kids[0] ? kids[1] : kids[2]
        InitList,   // { kids... }
        Cast,       // (cast_type) kids[0]
        Comma,      // kids[0], kids[1]: both evaluated, the second is the value
    };
    Kind kind = IntLit;
    SrcLoc loc;
    std::string name;  // identifier / member / operator
    uint64_t int_value = 0;
    bool is_unsigned = false;
    double float_value = 0;
    char float_suffix = 0;
    TypeRef cast_type;
    std::vector<ExprP> kids;
    std::string designator;  // element of an InitList written `.member = value`
};

struct Declarator {
    SrcLoc loc;
    std::string name;
    bool is_array = false;
    ExprP array_size;  // null for `x[]` (size from the initializer)
    ExprP init;        // `= expr` / `= { ... }`
    bool has_ctor = false;
    std::vector<ExprP> ctor_args;  // `sampler s(filter::linear, ...)`
    std::vector<Attr> attrs;
};

struct Stmt;
using StmtP = std::unique_ptr<Stmt>;

struct Stmt {
    enum Kind : uint8_t { Block, Decl, ExprS, If, While, DoWhile, For, Switch, Case, Default, Break, Continue, Return,
                          Empty };
    Kind kind = Empty;
    SrcLoc loc;
    std::vector<StmtP> body;  // Block: statements; If: then [, else]; loops / Switch: [body]
    ExprP cond;               // If / While / DoWhile / For (may be null: for(;;)) / Switch value
    ExprP expr;               // ExprS / Return (may be null) / Case value / For step (may be null)
    StmtP init;               // For
    TypeRef type;             // Decl
    std::vector<Declarator> decls;
};

struct StructMember {
    SrcLoc loc;
    TypeRef type;
    std::string name;
    bool is_array = false;
    ExprP array_size;
    std::vector<Attr> attrs;
};

struct StructDecl {
    SrcLoc loc;
    std::string name;
    std::vector<StructMember> members;
};

struct Param {
    SrcLoc loc;
    TypeRef type;
    std::string name;
    std::vector<Attr> attrs;
};

struct FunctionDecl {
    SrcLoc loc;
    std::string qualifier;  // "vertex", "fragment", "kernel" or "" (a helper function)
    TypeRef ret;
    std::string name;
    std::vector<Param> params;
    std::vector<Attr> attrs;  // [[...]] before the qualifier or after the parameter list
    StmtP body;               // null for a prototype
    std::vector<std::string> tparams;  // `template <typename T, ...>`: type parameters (helper functions only)
    std::vector<std::string> vparams;  // `template <int N>`: integer value parameters, deduced from the lane count
                                       // of a `vec<T, N>` argument (HLSLcc's bitFieldInsert / bitFieldExtract*)
};

// A struct template that wraps one texture (Civilization VI 1.4.6's texture-buffer emulation):
//   template<typename T, access a> struct TBuffer {
//     typedef texture2d<T,a> TY;  TY t2d;  TBuffer(TY t) : t2d(t) {}
//     METAL_FUNC vec<T,4> read(uint coord) const { ... t2d.read(...) ... }
//   };
// A variable `TBuffer<float, access::read> x(tex);` is the texture itself; `x.read(c)` inlines the method as a helper
// whose first parameter (named like the member) is that texture. Typedefs are expanded in the member, the
// constructor and the method signatures; an access parameter stands for any access (access is not part of a
// texture type here).
struct TextureWrapperDecl {
    SrcLoc loc;
    std::string name;
    std::vector<std::string> tparams;  // type parameters (deduced from the texture's sample type)
    TypeRef member_type;               // the texture type, in terms of tparams
    std::string member;
    std::vector<FunctionDecl> methods;  // params[0] is the member; tparams as above
};

struct Program {
    std::vector<StructDecl> structs;
    std::vector<TextureWrapperDecl> wrappers;
    std::vector<StmtP> globals;  // Decl statements at file scope
    std::vector<FunctionDecl> functions;
};

// Parses the token stream; false with "line:col: message" in `err`.
bool parse_program(const std::vector<Token>& toks, Program& out, std::string& err);

// The built-in scalar / vector / texture / sampler type names the parser treats as types.
bool is_builtin_type_name(const std::string& n);

}  // namespace machlator::gfx::metal::msl
