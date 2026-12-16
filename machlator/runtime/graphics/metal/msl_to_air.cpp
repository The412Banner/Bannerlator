// MSL -> AirModule (msl_to_air.hpp).
//
// The module has the shape decode_air_module gives a function compiled by Apple's compiler at -O0, so the lowering
// (air_lower*.cpp) runs unchanged:
//   * values: the entry function (a defined Global of Function type), its parameters (Param, one per scalar /
//     vector / buffer / texture / sampler argument, [[stage_in]] structs flattened into one parameter per member),
//     constants (Const), declarations of the air.* functions called (Global, Function type, prototypes), constexpr
//     samplers (Global "__air_sampler_state.*", addrspace 2), instruction results (Inst);
//   * instructions in basic blocks: every local variable is an ALLOCA in the entry block, reads and writes are LOAD /
//     STORE, buffer accesses GEP + LOAD from the pointer parameter (Metal layout: air_layout.cpp, a float3 takes 16
//     bytes), swizzles are SHUFFLEVEC / EXTRACTELT / INSERTELT, operators BINOP / CMP2 / CAST / VSELECT / UNOP,
//     standard library and texture functions CALLs of the air.* intrinsics with the argument lists the lowering
//     reads (air_lower_builtins.cpp, air_lower_textures.cpp);
//   * parameter / output metadata as air_decode.cpp derives it from !air.vertex / !air.fragment.
// The control flow is structured (if / while / do / for / switch with break / continue / return); code after a
// break / continue / return is compiled into a block nothing branches to, and unreachable blocks are dropped at the end.

#include "msl_to_air.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "../../core/logger.hpp"
#include "constexpr_sampler.hpp"
#include "msl_lexer.hpp"
#include "msl_parser.hpp"
#include "msl_preprocess.hpp"

namespace machlator::gfx::metal::msl {

std::string varying_link_name(const std::string& user_name) {
    size_t d = user_name.size();
    while (d > 0 && user_name[d - 1] >= '0' && user_name[d - 1] <= '9') --d;
    if (d == user_name.size() || user_name.size() - d > 3) return user_name;
    const std::string base = user_name.substr(0, d);
    const uint32_t n = static_cast<uint32_t>(std::stoul(user_name.substr(d)));
    // Locations 0..30 (air_lower.hpp varying_location knows locn0..locn30); both stages are compiled here, so the
    // vertex output and the fragment input of one semantic meet at one Location.
    // Shader graph shaders (URP / HDRP "PackedVaryings") name every varying INTERPn and the instance index
    // CUSTOM_INSTANCE_ID0, HDRP's motion vector pass adds the two unjittered clip positions (two spellings, by
    // version). Names from the 0.2.32 logs of Combat Master, Death Must Die, Dredge and Saleblazers: INTERP0..12 there.
    // INTERPn shares 0..19 with TEXCOORDn / COLORn (a shader has one naming scheme; a clash is caught and logged by
    // the lowering). Any other name (TEXCOORD14 and up, a shader author's own semantic) keeps its name: the lowering
    // derives its Location from the name alone (assign_varying_locations).
    uint32_t loc = UINT32_MAX;
    if (base == "TEXCOORD" && n < 14) loc = n;
    if (base == "INTERP" && n < 20) loc = n;
    if (base == "COLOR" && n < 4) loc = 14 + n;
    if (base == "NORMAL" && n == 0) loc = 18;
    if ((base == "SV_InstanceID" || base == "CUSTOM_INSTANCE_ID") && n == 0) loc = 19;
    if (base == "TANGENT" && n == 0) loc = 20;
    if ((base == "CLIP_POSITION_NO_JITTER" || base == "POSITION_CS_NO_JITTER") && n == 0) loc = 21;
    if ((base == "PREVIOUS_CLIP_POSITION_NO_JITTER" || base == "PREV_POSITION_CS_NO_JITTER") && n == 0) loc = 22;
    return loc == UINT32_MAX ? user_name : "locn" + std::to_string(loc);
}

namespace {

using air::AirInst;
using air::AirModule;
using air::AirOutputMeta;
using air::AirParamMeta;
using air::AirType;
using air::AirValue;

struct CompileError {
    SrcLoc loc;
    std::string msg;
};

[[noreturn]] void fail(SrcLoc l, const std::string& m) { throw CompileError{l, m}; }

std::string loc_str(SrcLoc l) { return std::to_string(l.line) + ":" + std::to_string(l.col); }

// Whether the identifier `name` appears in an expression / statement (a parameter the body never names).
bool expr_names(const Expr& e, const std::string& name) {
    if (e.kind == Expr::Ident && e.name == name) return true;
    for (const auto& k : e.kids) {
        if (k && expr_names(*k, name)) return true;
    }
    return false;
}
bool stmt_names(const Stmt& s, const std::string& name) {
    if (s.cond && expr_names(*s.cond, name)) return true;
    if (s.expr && expr_names(*s.expr, name)) return true;
    if (s.init && stmt_names(*s.init, name)) return true;
    for (const auto& b : s.body) {
        if (b && stmt_names(*b, name)) return true;
    }
    for (const auto& d : s.decls) {
        if (d.init && expr_names(*d.init, name)) return true;
        if (d.array_size && expr_names(*d.array_size, name)) return true;
        for (const auto& a : d.ctor_args) {
            if (a && expr_names(*a, name)) return true;
        }
    }
    return false;
}

// IEEE half from float, round to nearest even.
uint16_t float_to_half_bits(float f) {
    uint32_t x = 0;
    std::memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u;
    const int32_t exp = static_cast<int32_t>((x >> 23) & 0xFF) - 127 + 15;
    uint32_t mant = x & 0x7FFFFFu;
    if (((x >> 23) & 0xFF) == 0xFF) return static_cast<uint16_t>(sign | 0x7C00u | (mant ? 0x200u : 0u));
    if (exp >= 31) return static_cast<uint16_t>(sign | 0x7C00u);
    if (exp <= 0) {
        if (exp < -10) return static_cast<uint16_t>(sign);
        mant |= 0x800000u;
        const uint32_t shift = static_cast<uint32_t>(14 - exp);
        uint32_t h = mant >> shift;
        const uint32_t rem = mant & ((1u << shift) - 1u), half = 1u << (shift - 1);
        if (rem > half || (rem == half && (h & 1u))) ++h;
        return static_cast<uint16_t>(sign | h);
    }
    uint32_t h = (static_cast<uint32_t>(exp) << 10) | (mant >> 13);
    const uint32_t rem = mant & 0x1FFFu;
    if (rem > 0x1000u || (rem == 0x1000u && (h & 1u))) ++h;
    return static_cast<uint16_t>(sign | h);
}

// The numeric constants of metal_stdlib (<metal_math>, <metal_limits>): macros there, names without a declaration here
// (a source's own #define of the same name was expanded before). False for any other name.
enum class StdConst : uint8_t { F32, F16, I32, U32 };
bool std_constant(const std::string& name, StdConst& kind, double& v) {
    struct Entry {
        const char* name;
        double v;
    };
    static constexpr double kInf = std::numeric_limits<double>::infinity();
    static const Entry kMath[] = {  // M_x_F and M_x_H
        {"M_E", 2.71828182845904523536}, {"M_LOG2E", 1.44269504088896340736}, {"M_LOG10E", 0.43429448190325182765},
        {"M_LN2", 0.69314718055994530942}, {"M_LN10", 2.30258509299404568402}, {"M_PI", 3.14159265358979323846},
        {"M_PI_2", 1.57079632679489661923}, {"M_PI_4", 0.78539816339744830962}, {"M_1_PI", 0.31830988618379067154},
        {"M_2_PI", 0.63661977236758134308}, {"M_2_SQRTPI", 1.12837916709551257390},
        {"M_SQRT2", 1.41421356237309504880}, {"M_SQRT1_2", 0.70710678118654752440}};
    static const Entry kFloat[] = {{"INFINITY", kInf}, {"HUGE_VALF", kInf}, {"MAXFLOAT", 3.4028234663852886e38},
                                   {"FLT_MAX", 3.4028234663852886e38}, {"FLT_MIN", 1.1754943508222875e-38},
                                   {"FLT_EPSILON", 1.1920928955078125e-07},
                                   {"NAN", std::numeric_limits<double>::quiet_NaN()}};
    static const Entry kHalf[] = {{"HUGE_VALH", kInf}, {"MAXHALF", 65504.0}, {"HALF_MAX", 65504.0},
                                  {"HALF_MIN", 6.103515625e-05}, {"HALF_EPSILON", 9.765625e-04}};
    static const Entry kInt[] = {{"INT_MAX", 2147483647.0}, {"INT_MIN", -2147483648.0}, {"SHRT_MAX", 32767.0},
                                 {"SHRT_MIN", -32768.0}, {"USHRT_MAX", 65535.0}, {"CHAR_MAX", 127.0},
                                 {"SCHAR_MAX", 127.0}, {"UCHAR_MAX", 255.0}, {"CHAR_BIT", 8.0}};
    const auto find = [&](const auto& table, const std::string& n, StdConst k) {
        for (const Entry& e : table) {
            if (n == e.name) {
                kind = k;
                v = e.v;
                return true;
            }
        }
        return false;
    };
    if (name.size() > 4 && name.compare(0, 2, "M_") == 0 && name[name.size() - 2] == '_') {
        const std::string base = name.substr(0, name.size() - 2);
        if (name.back() == 'F') return find(kMath, base, StdConst::F32);
        if (name.back() == 'H') return find(kMath, base, StdConst::F16);
    }
    if (name == "UINT_MAX") {
        kind = StdConst::U32;
        v = 4294967295.0;
        return true;
    }
    return find(kFloat, name, StdConst::F32) || find(kHalf, name, StdConst::F16) || find(kInt, name, StdConst::I32);
}

// A numeric literal argument of a sampler constructor (max_anisotropy(8), lod_clamp(0.0f, MAXFLOAT)).
double sampler_number(const Expr& e) {
    if (e.kind == Expr::IntLit || e.kind == Expr::BoolLit) return static_cast<double>(e.int_value);
    if (e.kind == Expr::FloatLit) return e.float_value;
    if (e.kind == Expr::Unary && (e.name == "-" || e.name == "+") && !e.kids.empty()) {
        const double v = sampler_number(*e.kids[0]);
        return e.name == "-" ? -v : v;
    }
    if (e.kind == Expr::Ident && (e.name == "MAXFLOAT" || e.name == "FLT_MAX" || e.name == "HUGE_VALF" ||
                                  e.name == "INFINITY")) {
        return 65504.0;
    }
    if (e.kind == Expr::Cast && !e.kids.empty()) return sampler_number(*e.kids[0]);
    fail(e.loc, "constexpr sampler: expected a numeric literal");
}

// `constexpr sampler s(filter::linear, address::repeat, ...)` -> the state (constexpr_sampler.hpp). An argument the
// subset does not know is a compile error, not a default.
ConstexprSampler parse_sampler_args(const Declarator& d) {
    ConstexprSampler s;
    auto pick = [](const std::string& v, std::initializer_list<const char*> names, uint32_t& out) {
        uint32_t i = 0;
        for (const char* n : names) {
            if (v == n) {
                out = i;
                return true;
            }
            ++i;
        }
        return false;
    };
    for (const auto& ap : d.ctor_args) {
        const Expr& a = *ap;
        if (a.kind == Expr::Call && !a.kids.empty() && a.kids[0]->kind == Expr::Ident) {
            const std::string& fn = a.kids[0]->name;
            if (fn == "max_anisotropy" && a.kids.size() == 2) {
                const double n = sampler_number(*a.kids[1]);
                if (n < 1 || n > 16) fail(a.loc, "constexpr sampler: max_anisotropy must be 1..16");
                s.max_anisotropy = static_cast<uint32_t>(n);
                continue;
            }
            if (fn == "lod_clamp" && a.kids.size() == 3) {
                s.lod_min = static_cast<float>(std::min(65504.0, sampler_number(*a.kids[1])));
                s.lod_max = static_cast<float>(std::min(65504.0, sampler_number(*a.kids[2])));
                if (!(s.lod_min >= 0.0f) || s.lod_max < s.lod_min) fail(a.loc, "constexpr sampler: bad lod_clamp range");
                continue;
            }
            fail(a.loc, "constexpr sampler: unknown argument '" + fn + "(...)'");
        }
        if (a.kind != Expr::Scoped) fail(a.loc, "constexpr sampler: unsupported argument");
        const size_t p = a.name.rfind("::");
        const std::string grp = p == std::string::npos ? std::string() : a.name.substr(0, p);
        const std::string val = p == std::string::npos ? a.name : a.name.substr(p + 2);
        const std::string g = grp.rfind("metal::", 0) == 0 ? grp.substr(7) : grp;
        uint32_t x = 0;
        bool ok = false;
        if (g == "address" || g == "s_address" || g == "t_address" || g == "r_address") {
            ok = pick(val, {"clamp_to_zero", "clamp_to_edge", "repeat", "mirrored_repeat", "clamp_to_border"}, x);
            if (ok && (g == "address" || g == "s_address")) s.s_address = x;
            if (ok && (g == "address" || g == "t_address")) s.t_address = x;
            if (ok && (g == "address" || g == "r_address")) s.r_address = x;
        } else if (g == "filter" || g == "mag_filter" || g == "min_filter") {
            ok = pick(val, {"nearest", "linear"}, x);
            if (ok && (g == "filter" || g == "mag_filter")) s.mag_filter = x;
            if (ok && (g == "filter" || g == "min_filter")) s.min_filter = x;
        } else if (g == "mip_filter") {
            ok = pick(val, {"none", "nearest", "linear"}, x);
            if (ok) s.mip_filter = x;
        } else if (g == "coord") {
            ok = pick(val, {"normalized", "pixel"}, x);
            if (ok) s.pixel_coord = x == 1;
        } else if (g == "compare_func") {
            ok = pick(val, {"none", "less", "less_equal", "greater", "greater_equal", "equal", "not_equal", "always",
                            "never"}, x);
            if (ok) s.compare_func = x;
        } else if (g == "border_color") {
            ok = pick(val, {"transparent_black", "opaque_black", "opaque_white"}, x);
            if (ok) s.border_color = x;
        }
        if (!ok) fail(a.loc, "constexpr sampler: unknown argument '" + a.name + "'");
    }
    return s;
}

// Short / UShort: 16-bit integers (AIR i16). In expressions they promote to int like in C++ (common_type).
enum class SK : uint8_t { Bool, Int, UInt, Half, Float, Short, UShort };
enum class TexKind : uint8_t { T1D, T2D, T2DArray, T3D, Cube, CubeArray, Depth2D, Depth2DArray, DepthCube, T2DMS, T2DMSArray };

struct MType {
    // PatchCP: patch_control_point<T> (elem = T, a struct), the control points of a post-tessellation vertex
    // function's [[stage_in]]; only `cp[i]` reads it.
    enum K : uint8_t { Void, Scalar, Vector, Array, Struct, Texture, Sampler, BufRef, BufPtr, PatchCP };
    K k = Void;
    SK s = SK::Float;  // Scalar / Vector element, Texture sample type
    uint32_t n = 1;    // Vector width, Array count
    int elem = -1;     // Array element, BufRef / BufPtr pointee
    int sid = -1;      // Struct
    TexKind tex = TexKind::T2D;
    uint32_t as = 0;   // BufRef / BufPtr: 1 device, 2 constant, 3 threadgroup
};

struct StructInfo {
    std::string name;
    struct Member {
        std::string name;
        int type = -1;
        const StructMember* decl = nullptr;
    };
    std::vector<Member> members;
    uint32_t air = ~0u;
};

struct RVal {
    uint32_t v = ~0u;
    int t = -1;
};

// What an expression denotes: a value, memory (a local, a buffer element), or a resource.
struct LV {
    enum K : uint8_t { RV, Mem, BufPtr, StageIn, Tex, Smp, ConstArr, VrrMap, PatchCP };
    K k = RV;
    int t = -1;           // type of the denoted value (after the swizzle)
    uint32_t v = ~0u;     // RV: value; Mem / BufPtr: pointer; Tex / Smp: handle; PatchCP: the parameter
    uint32_t as = 0;      // Mem: 0 function memory, 1 device, 2 constant, 3 threadgroup
    std::vector<uint8_t> swz;  // Mem: lanes of the vector at `v` (type base_t)
    int base_t = -1;
    int idx = -1;         // StageIn: symbol; ConstArr: global constant
    int view_t = -1;      // BufPtr: a vector type the scalar memory at `v` (type t) is read as (a pointer cast)
    int wrap = -1;        // Tex: the texture-wrapper struct template it was declared as (Program::wrappers)
};

struct Sym {
    // VrrMap: a rasterization_rate_map_decoder (the identity map: no rasterization rate map can exist here).
    enum K : uint8_t { Var, Value, Buffer, BufPtr, StageIn, Tex, Smp, GlobalConst, VrrMap };
    K k = Var;
    int t = -1;
    uint32_t v = ~0u;
    uint32_t as = 0;
    std::vector<uint32_t> members;  // StageIn: one parameter value per struct member
    int global = -1;
    bool ptr_var = false;  // BufPtr: a local pointer variable (rebound by assignments; v ~0u until the first)
    int view_t = -1;       // BufPtr: as LV::view_t
    int decl_t = -1;       // BufPtr local pointer: the declared element type (t / view_t follow the bound memory)
    int wrap = -1;         // Tex: as LV::wrap
};

struct GlobalConst {
    std::string name;
    SrcLoc loc;
    int t = -1;
    uint32_t value = ~0u;      // Const value (scalar / vector / aggregate array)
    uint32_t alloca = ~0u;     // materialized copy (runtime-indexed arrays)
    // `constant T x [[function_constant(i)]]`: value from MslOptions::constants; without one, undefined (value 0).
    bool fc = false;
    bool fc_defined = false;
    int fc_index = -1;
};

struct Block {
    std::vector<AirInst> insts;
    bool term = false;
    int order = -1;
    bool falls_off = false;  // end of a non-void function reached here
    SrcLoc falls_loc;
    std::string falls_name;  // the inlined helper's name; empty for the entry function
};

class Compiler {
public:
    Compiler(const Program& p, AirModule& m, const std::vector<FunctionConstantValue>& fc) : prog_(p), m_(m), fc_(fc) {}

    void compile(const FunctionDecl& f, ShaderStage stage);

private:
    const Program& prog_;
    AirModule& m_;
    const std::vector<FunctionConstantValue>& fc_;  // function constant values (MslOptions::constants)

    // ---- compiler types ----
    std::vector<MType> types_;
    std::map<std::string, int> type_keys_;
    std::vector<StructInfo> structs_;
    std::map<std::string, int> struct_ids_;
    std::deque<StructMember> builtin_members_;  // members of the built-in structs (MTL*TessellationFactorsHalf)
    std::map<std::string, int> type_alias_;  // template type parameters while a template function is inlined
    std::map<std::string, int> value_alias_;  // template integer parameters (`template <int N>`) likewise

    int intern(const MType& t) {
        const std::string key = std::to_string(t.k) + "," + std::to_string(static_cast<int>(t.s)) + "," +
                                std::to_string(t.n) + "," + std::to_string(t.elem) + "," + std::to_string(t.sid) +
                                "," + std::to_string(static_cast<int>(t.tex)) + "," + std::to_string(t.as);
        auto it = type_keys_.find(key);
        if (it != type_keys_.end()) return it->second;
        types_.push_back(t);
        const int id = static_cast<int>(types_.size() - 1);
        type_keys_[key] = id;
        return id;
    }
    int t_void() { return intern(MType{}); }
    int t_scalar(SK s) {
        MType t;
        t.k = MType::Scalar;
        t.s = s;
        return intern(t);
    }
    int t_vec(SK s, uint32_t n) {
        if (n == 1) return t_scalar(s);
        MType t;
        t.k = MType::Vector;
        t.s = s;
        t.n = n;
        return intern(t);
    }
    int t_array(int elem, uint32_t n) {
        MType t;
        t.k = MType::Array;
        t.elem = elem;
        t.n = n;
        return intern(t);
    }
    int t_struct(int sid) {
        MType t;
        t.k = MType::Struct;
        t.sid = sid;
        return intern(t);
    }
    const MType& ty(int t) const { return types_[static_cast<size_t>(t)]; }
    bool is_num(int t) const { return ty(t).k == MType::Scalar || ty(t).k == MType::Vector; }
    uint32_t width(int t) const { return ty(t).k == MType::Vector ? ty(t).n : 1u; }
    SK sk(int t) const { return ty(t).s; }
    bool is_float_sk(SK s) const { return s == SK::Float || s == SK::Half; }
    bool is_int_sk(SK s) const { return s == SK::Int || s == SK::UInt || s == SK::Short || s == SK::UShort; }
    static bool is_short_sk(SK s) { return s == SK::Short || s == SK::UShort; }
    static bool is_signed_sk(SK s) { return s == SK::Int || s == SK::Short; }

    static const char* sk_name(SK s) {
        switch (s) {
            case SK::Bool: return "bool";
            case SK::Int: return "int";
            case SK::UInt: return "uint";
            case SK::Short: return "short";
            case SK::UShort: return "ushort";
            case SK::Half: return "half";
            default: return "float";
        }
    }
    std::string type_str(int t) const {
        const MType& x = ty(t);
        switch (x.k) {
            case MType::Void: return "void";
            case MType::Scalar: return sk_name(x.s);
            case MType::Vector: return std::string(sk_name(x.s)) + std::to_string(x.n);
            case MType::Array: return type_str(x.elem) + "[" + std::to_string(x.n) + "]";
            case MType::Struct: return structs_[static_cast<size_t>(x.sid)].name;
            case MType::Texture: return "texture";
            case MType::Sampler: return "sampler";
            case MType::BufRef: return type_str(x.elem) + "&";
            case MType::BufPtr: return type_str(x.elem) + "*";
            case MType::PatchCP: return "patch_control_point<" + type_str(x.elem) + ">";
        }
        return "?";
    }

    // Scalar / vector type from a name ("float4", "uint", "bool3").
    bool numeric_type_from_name(const std::string& n, int& out) {
        static const std::pair<const char*, SK> kBases[] = {
            {"bool", SK::Bool},   {"int", SK::Int},      {"uint", SK::UInt},     {"half", SK::Half},
            {"float", SK::Float}, {"short", SK::Short},  {"ushort", SK::UShort}};
        for (const auto& [b, s] : kBases) {
            const size_t bl = std::strlen(b);
            if (n.compare(0, bl, b) != 0) continue;
            if (n.size() == bl) {
                out = t_scalar(s);
                return true;
            }
            if (n.size() == bl + 1 && n[bl] >= '2' && n[bl] <= '4') {
                out = t_vec(s, static_cast<uint32_t>(n[bl] - '0'));
                return true;
            }
        }
        return false;
    }

    int resolve_type(const TypeRef& r) {
        int base = -1;
        if (auto ta = type_alias_.find(r.name); ta != type_alias_.end() && r.targs.empty()) {
            base = ta->second;  // template type parameter of the function being inlined
        } else if (r.name == "void") {
            base = t_void();
        } else if (r.name == "vec") {  // vec<T, N>: T a scalar type (or a template type parameter), N 1..4
            if (r.targs.size() != 2) fail(r.loc, "vec<T, N> takes two template arguments");
            int el = -1;
            if (auto ta = type_alias_.find(r.targs[0]); ta != type_alias_.end()) {
                el = ta->second;
            } else if (!numeric_type_from_name(r.targs[0], el)) {
                fail(r.loc, "vec<" + r.targs[0] + ", ...>: not a scalar type");
            }
            if (!is_num(el) || width(el) != 1) fail(r.loc, "vec<" + r.targs[0] + ", ...>: not a scalar type");
            long n = -1;
            if (auto va = value_alias_.find(r.targs[1]); va != value_alias_.end()) {
                n = va->second;
            } else {
                char* end = nullptr;
                n = std::strtol(r.targs[1].c_str(), &end, 10);
                if (end == r.targs[1].c_str() || *end != '\0') n = -1;
            }
            if (n < 1 || n > 4) fail(r.loc, "vec<..., " + r.targs[1] + ">: the lane count must be 1..4");
            base = n == 1 ? el : t_vec(sk(el), static_cast<uint32_t>(n));
        } else if (numeric_type_from_name(r.name, base)) {
        } else if (r.name.rfind("packed_", 0) == 0 && numeric_type_from_name(r.name.substr(7), base) &&
                   (width(base) == 2 || width(base) == 4)) {
            // packed_float4 / packed_half2 / packed_uint4 ...: the same bytes and the same stride as the plain
            // vector (only 3-wide packed vectors are smaller); the lower alignment matters in a struct only, where
            // collect_structs refuses them. Civilization VI 1.4.6: `device packed_float4 *f4dp`.
        } else if (r.name == "atomic_uint" || r.name == "atomic_int") {
            // Same storage as uint / int; Metal allows only the atomic_*_explicit functions on them (call_builtin).
            base = t_scalar(r.name == "atomic_uint" ? SK::UInt : SK::Int);
        } else if (auto it = struct_ids_.find(r.name); it != struct_ids_.end()) {
            base = t_struct(it->second);
        } else if (r.name == "patch_control_point") {
            if (r.targs.size() != 1) fail(r.loc, "patch_control_point<T> takes one template argument");
            auto st = struct_ids_.find(r.targs[0]);
            if (st == struct_ids_.end()) fail(r.loc, "patch_control_point<" + r.targs[0] + ">: not a struct");
            MType t;
            t.k = MType::PatchCP;
            t.elem = t_struct(st->second);
            base = intern(t);
        } else if (r.name == "sampler") {
            MType t;
            t.k = MType::Sampler;
            base = intern(t);
        } else if (r.name.rfind("texture", 0) == 0 || r.name.rfind("depth", 0) == 0) {
            MType t;
            t.k = MType::Texture;
            static const std::pair<const char*, TexKind> kTex[] = {
                {"texture1d", TexKind::T1D},           {"texture2d", TexKind::T2D},
                {"texture2d_array", TexKind::T2DArray}, {"texture3d", TexKind::T3D},
                {"texturecube", TexKind::Cube},        {"texturecube_array", TexKind::CubeArray},
                {"depth2d", TexKind::Depth2D},         {"depth2d_array", TexKind::Depth2DArray},
                {"depthcube", TexKind::DepthCube},     {"texture2d_ms", TexKind::T2DMS},
                {"texture2d_ms_array", TexKind::T2DMSArray}};
            bool found = false;
            for (const auto& [nm, k] : kTex) {
                if (r.name == nm) {
                    t.tex = k;
                    found = true;
                }
            }
            if (!found) fail(r.loc, "texture type '" + r.name + "' is not supported");
            t.s = SK::Float;
            if (!r.targs.empty()) {
                const std::string& a = r.targs[0];
                if (auto al = type_alias_.find(a); al != type_alias_.end() && is_num(al->second) &&
                                                   width(al->second) == 1) {
                    t.s = sk(al->second);  // texture2d<T, a> inside a template, T bound
                } else if (a == "float") {
                    t.s = SK::Float;
                } else if (a == "half") {
                    t.s = SK::Half;
                } else if (a == "int") {
                    t.s = SK::Int;
                } else if (a == "uint") {
                    t.s = SK::UInt;
                } else {
                    fail(r.loc, "texture sample type '" + a + "' is not supported");
                }
            }
            if (r.targs.size() > 1 && r.targs[1] != "access::sample" && r.targs[1] != "access::read" &&
                r.targs[1] != "access::write") {
                fail(r.loc, "texture access '" + r.targs[1] + "' is not supported");
            }
            base = intern(t);
        } else {
            fail(r.loc, "type '" + r.name + "' is not supported");
        }
        if (r.is_ref || r.is_ptr) {
            if (r.addrspace != "constant" && r.addrspace != "device" && r.addrspace != "threadgroup") {
                fail(r.loc, "references / pointers are supported in the constant, device and threadgroup address "
                            "spaces only");
            }
            MType t;
            t.k = r.is_ref ? MType::BufRef : MType::BufPtr;
            t.elem = base;
            t.as = r.addrspace == "constant" ? 2u : r.addrspace == "threadgroup" ? 3u : 1u;
            return intern(t);
        }
        return base;
    }

    // ---- AIR types ----
    std::map<std::string, uint32_t> air_keys_;
    uint32_t air_intern(const AirType& t, const std::string& key) {
        auto it = air_keys_.find(key);
        if (it != air_keys_.end()) return it->second;
        m_.types.push_back(t);
        const uint32_t id = static_cast<uint32_t>(m_.types.size() - 1);
        air_keys_[key] = id;
        return id;
    }
    uint32_t a_void() {
        AirType t;
        t.kind = AirType::Void;
        return air_intern(t, "void");
    }
    uint32_t a_int(uint32_t bits) {
        AirType t;
        t.kind = AirType::Int;
        t.bits = bits;
        return air_intern(t, "i" + std::to_string(bits));
    }
    uint32_t a_float() {
        AirType t;
        t.kind = AirType::Float;
        t.bits = 32;
        return air_intern(t, "f32");
    }
    uint32_t a_half() {
        AirType t;
        t.kind = AirType::Half;
        t.bits = 16;
        return air_intern(t, "f16");
    }
    uint32_t a_vec(uint32_t elem, uint32_t n) {
        AirType t;
        t.kind = AirType::Vector;
        t.count = n;
        t.elems = {elem};
        return air_intern(t, "v" + std::to_string(n) + ":" + std::to_string(elem));
    }
    uint32_t a_arr(uint32_t elem, uint32_t n) {
        AirType t;
        t.kind = AirType::Array;
        t.count = n;
        t.elems = {elem};
        return air_intern(t, "a" + std::to_string(n) + ":" + std::to_string(elem));
    }
    uint32_t a_ptr(uint32_t as) {
        AirType t;
        t.kind = AirType::Pointer;
        t.addrspace = as;
        t.is_opaque_ptr = true;
        return air_intern(t, "p" + std::to_string(as));
    }
    uint32_t a_fn(uint32_t ret, const std::vector<uint32_t>& params) {
        AirType t;
        t.kind = AirType::Function;
        t.elems.push_back(ret);
        t.elems.insert(t.elems.end(), params.begin(), params.end());
        std::string key = "fn" + std::to_string(ret);
        for (uint32_t p : params) key += "," + std::to_string(p);
        return air_intern(t, key);
    }
    uint32_t a_scalar(SK s) {
        switch (s) {
            case SK::Bool: return a_int(1);
            case SK::Int:
            case SK::UInt: return a_int(32);
            case SK::Short:
            case SK::UShort: return a_int(16);
            case SK::Half: return a_half();
            default: return a_float();
        }
    }
    uint32_t air_t(int t) {
        const MType x = ty(t);
        switch (x.k) {
            case MType::Void: return a_void();
            case MType::Scalar: return a_scalar(x.s);
            case MType::Vector: return a_vec(a_scalar(x.s), x.n);
            case MType::Array: return a_arr(air_t(x.elem), x.n);
            case MType::Struct: {
                StructInfo& si = structs_[static_cast<size_t>(x.sid)];
                if (si.air == ~0u) {
                    AirType st;
                    st.kind = AirType::Struct;
                    st.name = "struct." + si.name;
                    for (const auto& mb : si.members) st.elems.push_back(air_t(mb.type));
                    si.air = air_intern(st, "s:" + si.name);
                }
                return si.air;
            }
            case MType::Texture: return a_ptr(1);
            case MType::Sampler: return a_ptr(2);
            case MType::BufRef:
            case MType::BufPtr: return a_ptr(x.as);
            case MType::PatchCP: return a_ptr(1);  // the opaque patch_control_point_input parameter
        }
        return a_void();
    }
    // air.* name suffix of a scalar / vector type: f32, v4f32, f16, i32, v2i1.
    std::string suffix(int t) {
        const char* s = "f32";
        switch (sk(t)) {
            case SK::Bool: s = "i1"; break;
            case SK::Int:
            case SK::UInt: s = "i32"; break;
            case SK::Short:
            case SK::UShort: s = "i16"; break;
            case SK::Half: s = "f16"; break;
            default: break;
        }
        return width(t) > 1 ? "v" + std::to_string(width(t)) + s : std::string(s);
    }

    // ---- values ----
    std::map<std::string, uint32_t> const_keys_;
    uint32_t add_value(AirValue v) {
        m_.values.push_back(std::move(v));
        return static_cast<uint32_t>(m_.values.size() - 1);
    }
    uint32_t keyed_const(const std::string& key, AirValue v) {
        auto it = const_keys_.find(key);
        if (it != const_keys_.end()) return it->second;
        v.kind = AirValue::Const;
        const uint32_t id = add_value(std::move(v));
        const_keys_[key] = id;
        return id;
    }
    uint32_t c_i32(uint32_t bits) {
        AirValue v;
        v.type_id = a_int(32);
        v.u_val = bits;
        v.i_val = static_cast<int32_t>(bits);
        return keyed_const("i32:" + std::to_string(bits), v);
    }
    uint32_t c_i16(uint32_t bits) {
        bits &= 0xFFFFu;
        AirValue v;
        v.type_id = a_int(16);
        v.u_val = bits;
        v.i_val = static_cast<int16_t>(bits);
        return keyed_const("i16:" + std::to_string(bits), v);
    }
    uint32_t c_bool(bool b) {
        AirValue v;
        v.type_id = a_int(1);
        v.u_val = b ? 1 : 0;
        v.i_val = b ? 1 : 0;
        return keyed_const(b ? "i1:1" : "i1:0", v);
    }
    uint32_t c_f32(double d) {
        const float f = static_cast<float>(d);
        uint32_t bits = 0;
        std::memcpy(&bits, &f, 4);
        AirValue v;
        v.type_id = a_float();
        v.f_val = f;
        return keyed_const("f32:" + std::to_string(bits), v);
    }
    uint32_t c_f16(double d) {
        const uint16_t bits = float_to_half_bits(static_cast<float>(d));
        AirValue v;
        v.type_id = a_half();
        v.u_val = bits;
        v.f_val = static_cast<float>(d);
        return keyed_const("f16:" + std::to_string(bits), v);
    }
    uint32_t c_i64(uint64_t x) {
        AirValue v;
        v.type_id = a_int(64);
        v.u_val = x;
        v.i_val = static_cast<int64_t>(x);
        return keyed_const("i64:" + std::to_string(x), v);
    }
    uint32_t c_undef(uint32_t air) {
        AirValue v;
        v.type_id = air;
        v.is_undef = true;
        return keyed_const("u:" + std::to_string(air), v);
    }
    uint32_t c_null(uint32_t air) {
        AirValue v;
        v.type_id = air;
        v.is_null = true;
        return keyed_const("n:" + std::to_string(air), v);
    }
    uint32_t c_mask(const std::vector<uint32_t>& lanes) {
        AirValue v;
        v.type_id = a_vec(a_int(32), static_cast<uint32_t>(lanes.size()));
        std::string key = "m:";
        for (uint32_t l : lanes) {
            v.data_words.push_back(l);
            key += std::to_string(l) + ",";
        }
        return keyed_const(key, v);
    }

    bool is_const(uint32_t v) const {
        return v < m_.values.size() && m_.values[v].kind == AirValue::Const && !m_.values[v].is_undef &&
               m_.values[v].ce_rec_code == 0;
    }

    struct CNum {
        double f = 0;
        int64_t i = 0;
    };
    // Numeric value of a scalar constant of kind s.
    CNum cnum(uint32_t v, SK s) const {
        const AirValue& x = m_.values[v];
        CNum r;
        if (x.is_null) return r;
        if (is_float_sk(s)) {
            r.f = x.f_val;
            // INFINITY, NaN and values past int64's range have no integer (the cast would be undefined).
            r.i = std::isfinite(r.f) && std::fabs(r.f) < 9.2e18 ? static_cast<int64_t>(r.f) : 0;
        } else if (s == SK::Int) {
            r.i = static_cast<int32_t>(static_cast<uint32_t>(x.u_val));
            r.f = static_cast<double>(r.i);
        } else if (s == SK::UInt) {
            r.i = static_cast<uint32_t>(x.u_val);
            r.f = static_cast<double>(r.i);
        } else if (s == SK::Short) {
            r.i = static_cast<int16_t>(static_cast<uint16_t>(x.u_val));
            r.f = static_cast<double>(r.i);
        } else if (s == SK::UShort) {
            r.i = static_cast<uint16_t>(x.u_val);
            r.f = static_cast<double>(r.i);
        } else {
            r.i = x.u_val != 0;
            r.f = static_cast<double>(r.i);
        }
        return r;
    }
    uint32_t make_scalar_const(SK s, CNum x) {
        switch (s) {
            case SK::Float: return c_f32(x.f);
            case SK::Half: return c_f16(x.f);
            case SK::Bool: return c_bool(x.i != 0);
            case SK::Short:
            case SK::UShort: return c_i16(static_cast<uint32_t>(x.i));
            default: return c_i32(static_cast<uint32_t>(x.i));
        }
    }
    // Scalar constant components of a scalar / vector constant.
    std::vector<uint32_t> const_comps(uint32_t v, int t) {
        const uint32_t n = width(t);
        const AirValue& x = m_.values[v];
        if (n == 1) return {v};
        if (x.is_null) return std::vector<uint32_t>(n, make_scalar_const(sk(t), CNum{}));
        return x.elems;
    }
    uint32_t make_vec_const(int t, const std::vector<uint32_t>& comps) {
        if (width(t) == 1) return comps[0];
        bool zero = true;
        for (uint32_t c : comps) {
            const AirValue& x = m_.values[c];
            zero = zero && (x.is_null || (x.u_val == 0 && x.f_val == 0.0 && !std::signbit(x.f_val)));
        }
        const uint32_t at = air_t(t);
        if (zero) return c_null(at);
        AirValue v;
        v.type_id = at;
        v.elems = comps;
        std::string key = "v:" + std::to_string(at);
        for (uint32_t c : comps) key += "," + std::to_string(c);
        return keyed_const(key, v);
    }

    // ---- function declarations of the air.* intrinsics ----
    std::map<std::string, uint32_t> fn_decls_;
    uint32_t declare_fn(const std::string& name, uint32_t ret, const std::vector<uint32_t>& params) {
        auto it = fn_decls_.find(name);
        if (it != fn_decls_.end()) return it->second;
        AirValue v;
        v.kind = AirValue::Global;
        v.type_id = a_fn(ret, params);
        v.name = name;
        v.init_id = 1;  // a prototype (the entry function is the one definition, init_id 0)
        const uint32_t id = add_value(std::move(v));
        fn_decls_[name] = id;
        return id;
    }

    // ---- blocks and instructions ----
    std::vector<Block> blocks_;
    uint32_t cur_ = 0;
    int next_order_ = 0;
    std::vector<AirInst> prologue_;  // allocas and their initial stores (entry block, before everything else)
    std::vector<uint32_t> prologue_vals_;
    bool const_only_ = false;
    SrcLoc cur_loc_;

    uint32_t new_block() {
        blocks_.emplace_back();
        return static_cast<uint32_t>(blocks_.size() - 1);
    }
    void place(uint32_t b) {
        if (blocks_[b].order < 0) blocks_[b].order = next_order_++;
    }
    void ensure_live_block() {
        if (blocks_[cur_].term) {  // code after break / continue / return: a block nothing branches to
            cur_ = new_block();
            place(cur_);
        }
    }
    uint32_t emit(AirInst in, uint32_t result_air, uint32_t value_air = ~0u) {
        if (const_only_) fail(cur_loc_, "not a constant expression");
        ensure_live_block();
        uint32_t vid = ~0u;
        if (result_air != ~0u) {
            AirValue v;
            v.kind = AirValue::Inst;
            v.type_id = value_air != ~0u ? value_air : result_air;
            vid = add_value(std::move(v));
        }
        in.val_idx = vid;
        blocks_[cur_].insts.push_back(std::move(in));
        return vid;
    }
    void terminate(AirInst in) {
        ensure_live_block();
        in.val_idx = ~0u;
        blocks_[cur_].insts.push_back(std::move(in));
        blocks_[cur_].term = true;
    }
    void br(uint32_t target) {
        AirInst i;
        i.rec_code = 11;
        i.args = {target};
        terminate(std::move(i));
    }
    void cond_br(uint32_t cond, uint32_t t, uint32_t f) {
        AirInst i;
        i.rec_code = 11;
        i.args = {t, f, cond};
        terminate(std::move(i));
    }
    // Continues in block b (falling through from the current one when it is still open).
    void enter(uint32_t b) {
        if (!blocks_[cur_].term) br(b);
        cur_ = b;
        place(b);
    }

    uint32_t alloca_of(int t) {
        AirInst i;
        i.rec_code = 19;
        i.explicit_type = a_ptr(0);
        AirValue v;
        v.kind = AirValue::Inst;
        v.type_id = a_ptr(0);
        v.local_alloca_elem_air_type = air_t(t);
        const uint32_t vid = add_value(std::move(v));
        i.val_idx = vid;
        prologue_.push_back(std::move(i));
        return vid;
    }
    void prologue_store(uint32_t ptr, uint32_t val) {
        AirInst i;
        i.rec_code = 44;
        i.args = {ptr, val};
        i.val_idx = ~0u;
        prologue_.push_back(std::move(i));
    }

    uint32_t i_load(uint32_t ptr, int t) {
        AirInst i;
        i.rec_code = 20;
        i.explicit_type = air_t(t);
        i.args = {ptr};
        return emit(std::move(i), air_t(t));
    }
    void i_store(uint32_t ptr, uint32_t val) {
        AirInst i;
        i.rec_code = 44;
        i.args = {ptr, val};
        emit(std::move(i), ~0u);
    }
    uint32_t i_gep(uint32_t base, uint32_t src_air, const std::vector<uint32_t>& idx) {
        AirInst i;
        i.rec_code = 43;
        i.op_kind = 1;  // inbounds
        i.explicit_type = src_air;
        i.args.push_back(base);
        i.args.insert(i.args.end(), idx.begin(), idx.end());
        return emit(std::move(i), src_air);  // a GEP value carries its source element type (air_decode.cpp)
    }
    uint32_t i_binop(uint32_t op, uint32_t a, uint32_t b, uint32_t air) {
        AirInst i;
        i.rec_code = 2;
        i.op_kind = op;
        i.explicit_type = air;
        i.args = {a, b};
        return emit(std::move(i), air);
    }
    uint32_t i_cast(uint32_t op, uint32_t v, uint32_t to_air) {
        AirInst i;
        i.rec_code = 3;
        i.op_kind = op;
        i.explicit_type = to_air;
        i.args = {v};
        return emit(std::move(i), to_air);
    }
    uint32_t i_cmp(uint32_t pred, uint32_t a, uint32_t b, uint32_t operand_air, uint32_t result_air) {
        AirInst i;
        i.rec_code = 28;
        i.op_kind = pred;
        i.explicit_type = operand_air;
        i.args = {a, b};
        return emit(std::move(i), operand_air, result_air);
    }
    uint32_t i_select(uint32_t c, uint32_t t, uint32_t f, uint32_t air) {
        AirInst i;
        i.rec_code = 29;
        i.explicit_type = air;
        i.args = {t, f, c};
        return emit(std::move(i), air);
    }
    uint32_t i_extract(uint32_t vec, uint32_t idx_val, uint32_t elem_air) {
        AirInst i;
        i.rec_code = 6;
        i.explicit_type = elem_air;
        i.args = {vec, idx_val};
        return emit(std::move(i), elem_air);
    }
    uint32_t i_insert(uint32_t vec, uint32_t elt, uint32_t lane, uint32_t vec_air) {
        AirInst i;
        i.rec_code = 7;
        i.explicit_type = vec_air;
        i.args = {vec, elt, c_i32(lane)};
        return emit(std::move(i), vec_air);
    }
    uint32_t i_shuffle(uint32_t a, uint32_t b, const std::vector<uint32_t>& lanes, uint32_t res_air) {
        AirInst i;
        i.rec_code = 8;
        i.explicit_type = res_air;
        i.args = {a, b, c_mask(lanes)};
        return emit(std::move(i), res_air);
    }
    uint32_t i_extractval(uint32_t agg, uint32_t index, uint32_t elem_air) {
        AirInst i;
        i.rec_code = 26;
        i.explicit_type = elem_air;
        i.args = {agg};
        i.indices = {index};
        return emit(std::move(i), elem_air);
    }
    uint32_t i_insertval(uint32_t agg, uint32_t val, uint32_t index, uint32_t agg_air) {
        AirInst i;
        i.rec_code = 27;
        i.explicit_type = agg_air;
        i.args = {agg, val};
        i.indices = {index};
        return emit(std::move(i), agg_air);
    }
    // A struct / array in device or threadgroup memory is read and written member by member (scalars and vectors),
    // never as one aggregate load / store: the lowering addresses those memories by byte offsets of the Metal layout.
    uint32_t load_agg(uint32_t ptr, int t) {
        const MType mt = ty(t);
        if (mt.k != MType::Struct && mt.k != MType::Array) return i_load(ptr, t);
        const uint32_t at = air_t(t);
        const uint32_t n = mt.k == MType::Struct ? static_cast<uint32_t>(structs_[static_cast<size_t>(mt.sid)].members.size()) : mt.n;
        uint32_t agg = c_null(at);
        for (uint32_t k = 0; k < n; ++k) {
            const int et = mt.k == MType::Struct ? structs_[static_cast<size_t>(mt.sid)].members[k].type : mt.elem;
            const uint32_t p = i_gep(ptr, at, {c_i32(0), c_i32(k)});
            agg = i_insertval(agg, load_agg(p, et), k, at);
        }
        return agg;
    }
    void store_agg(uint32_t ptr, int t, uint32_t val) {
        const MType mt = ty(t);
        if (mt.k != MType::Struct && mt.k != MType::Array) {
            i_store(ptr, val);
            return;
        }
        const uint32_t at = air_t(t);
        const uint32_t n = mt.k == MType::Struct ? static_cast<uint32_t>(structs_[static_cast<size_t>(mt.sid)].members.size()) : mt.n;
        for (uint32_t k = 0; k < n; ++k) {
            const int et = mt.k == MType::Struct ? structs_[static_cast<size_t>(mt.sid)].members[k].type : mt.elem;
            const uint32_t p = i_gep(ptr, at, {c_i32(0), c_i32(k)});
            store_agg(p, et, i_extractval(val, k, air_t(et)));
        }
    }
    uint32_t i_call(const std::string& name, uint32_t ret_air, const std::vector<uint32_t>& args) {
        std::vector<uint32_t> pt;
        for (uint32_t a : args) pt.push_back(m_.values[a].type_id);
        AirInst i;
        i.rec_code = 34;
        i.callee_val_idx = declare_fn(name, ret_air, pt);
        i.explicit_type = ret_air;
        i.args = args;
        const bool is_void = m_.types[ret_air].kind == AirType::Void;
        return emit(std::move(i), is_void ? ~0u : ret_air);
    }

    // ---- symbols ----
    std::vector<std::map<std::string, Sym>> scopes_;
    std::vector<GlobalConst> globals_;
    std::map<std::string, Sym> global_syms_;
    std::set<std::string> fc_undefined_read_;  // undefined function constants already logged as read
    struct LoopTargets {
        uint32_t brk = 0;
        uint32_t cont = ~0u;  // ~0u: a switch (continue goes to the enclosing loop)
    };
    std::vector<LoopTargets> loops_;
    struct InlineFrame {
        uint32_t result = ~0u;  // variable of the helper's return value (~0u: void)
        uint32_t exit = 0;      // block after the inlined body
    };
    std::vector<InlineFrame> inline_;  // helper functions being inlined (innermost last)
    int ret_t_ = -1;
    ShaderStage stage_ = ShaderStage::Unknown;
    bool warned_compare_level_ = false;
    bool logged_vrr_ = false;
    std::string fn_name_;

    const Sym* lookup(const std::string& n) const {
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
            auto f = it->find(n);
            if (f != it->end()) return &f->second;
        }
        auto g = global_syms_.find(n);
        return g != global_syms_.end() ? &g->second : nullptr;
    }
    Sym* lookup_mut(const std::string& n) {
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
            auto f = it->find(n);
            if (f != it->end()) return &f->second;
        }
        return nullptr;
    }
    LV pointer_value(const Expr& x, int want_elem, uint32_t want_as, SrcLoc l);
    // p + n for a pointer LV: n elements of what p points to (of view_t when p views scalar memory as vectors).
    uint32_t ptr_offset(const LV& p, const RVal& n0, bool minus, SrcLoc l) {
        RVal n = convert(n0, t_scalar(SK::Int), l);
        if (p.view_t >= 0) n = arith("*", n, {c_i32(static_cast<int32_t>(width(p.view_t))), t_scalar(SK::Int)}, l);
        if (minus) n = arith("-", {c_i32(0), t_scalar(SK::Int)}, n, l);
        return i_gep(p.v, air_t(p.t), {n.v});
    }
    void declare(SrcLoc l, const std::string& n, Sym s) {
        auto& sc = scopes_.back();
        if (sc.count(n)) fail(l, "redeclaration of '" + n + "'");
        sc[n] = std::move(s);
    }

    // ---- conversions ----
    RVal splat(RVal s, uint32_t n) {
        const int vt = t_vec(sk(s.t), n);
        if (is_const(s.v)) return {make_vec_const(vt, std::vector<uint32_t>(n, s.v)), vt};
        const uint32_t va = air_t(vt);
        const uint32_t ins = i_insert(c_undef(va), s.v, 0, va);
        return {i_shuffle(ins, c_undef(va), std::vector<uint32_t>(n, 0), va), vt};
    }

    RVal convert(RVal x, int to, SrcLoc l) {
        if (x.t == to) return x;
        if (!is_num(x.t) || !is_num(to)) {
            fail(l, "cannot convert " + type_str(x.t) + " to " + type_str(to));
        }
        const uint32_t wf = width(x.t), wt = width(to);
        if (wf == 1 && wt > 1) return splat(convert(x, t_scalar(sk(to)), l), wt);
        if (wf != wt) fail(l, "cannot convert " + type_str(x.t) + " to " + type_str(to));
        const SK a = sk(x.t), b = sk(to);
        if (a == b) return {x.v, to};
        if (is_int_sk(a) && is_int_sk(b) && is_short_sk(a) == is_short_sk(b)) {
            return {x.v, to};  // int <-> uint, short <-> ushort: the same bits
        }
        if (is_const(x.v)) {
            std::vector<uint32_t> out;
            for (uint32_t c : const_comps(x.v, x.t)) {
                CNum n = cnum(c, a);
                if (is_float_sk(a) && is_int_sk(b)) {
                    const double t = std::trunc(n.f);
                    double lo = 0.0, hi = 4294967295.0;
                    if (b == SK::Int) {
                        lo = -2147483648.0, hi = 2147483647.0;
                    } else if (b == SK::Short) {
                        lo = -32768.0, hi = 32767.0;
                    } else if (b == SK::UShort) {
                        hi = 65535.0;
                    }
                    n.i = std::isnan(t) ? 0 : static_cast<int64_t>(std::clamp(t, lo, hi));
                } else if (b == SK::Bool) {
                    n.i = is_float_sk(a) ? (n.f != 0.0) : (n.i != 0);
                } else if (is_float_sk(b)) {
                    n.f = is_float_sk(a) ? n.f : static_cast<double>(n.i);
                }
                out.push_back(make_scalar_const(b, n));
            }
            return {make_vec_const(to, out), to};
        }
        const uint32_t ta = air_t(to);
        if (b == SK::Bool) {
            const RVal zero = {make_vec_const(x.t, std::vector<uint32_t>(wf, make_scalar_const(a, CNum{}))), x.t};
            const uint32_t pred = is_float_sk(a) ? 14u /* UNE */ : 33u /* ICMP_NE */;
            return {i_cmp(pred, x.v, zero.v, air_t(x.t), ta), to};
        }
        uint32_t op = 0;
        if (is_float_sk(a) && is_float_sk(b)) {
            op = b == SK::Float ? 8u /* fpext */ : 7u /* fptrunc */;
        } else if (is_float_sk(a)) {
            op = is_signed_sk(b) ? 4u /* fptosi */ : 3u /* fptoui */;
        } else if (a == SK::Bool) {
            op = is_float_sk(b) ? 5u /* uitofp: true -> 1.0 */ : 1u /* zext */;
        } else if (is_int_sk(b)) {
            // 16 <-> 32 bits: truncate, or extend by the source's signedness.
            op = is_short_sk(b) ? 0u /* trunc */ : is_signed_sk(a) ? 2u /* sext */ : 1u /* zext */;
        } else {
            op = is_signed_sk(a) ? 6u /* sitofp */ : 5u /* uitofp */;
        }
        return {i_cast(op, x.v, ta), to};
    }

    // Usual arithmetic conversions of two numeric operands: the common scalar kind and width.
    int common_type(int a, int b, SrcLoc l, bool keep_bool) {
        if (!is_num(a) || !is_num(b)) fail(l, "operands of type " + type_str(a) + " and " + type_str(b));
        // Integer promotion: short / ushort operands compute in int (C++; Metal's ushort vectors keep 16 bits, the
        // difference shows only where a 16-bit result would wrap, and these values are stored back as 16 bits).
        auto promote = [](SK s) { return is_short_sk(s) ? SK::Int : s; };
        const SK x = promote(sk(a)), y = promote(sk(b));
        SK r;
        if (x == SK::Float || y == SK::Float) {
            r = SK::Float;
        } else if (x == SK::Half || y == SK::Half) {
            r = SK::Half;
        } else if (keep_bool && x == SK::Bool && y == SK::Bool) {
            r = SK::Bool;
        } else if (x == SK::UInt || y == SK::UInt) {
            r = SK::UInt;
        } else {
            r = SK::Int;
        }
        const uint32_t wa = width(a), wb = width(b);
        if (wa != wb && wa != 1 && wb != 1) {
            fail(l, "operands of type " + type_str(a) + " and " + type_str(b) + " have different widths");
        }
        return t_vec(r, std::max(wa, wb));
    }

    RVal to_bool(RVal x, SrcLoc l) {
        if (!is_num(x.t)) fail(l, type_str(x.t) + " used as a condition");
        return convert(x, t_vec(SK::Bool, width(x.t)), l);
    }
    RVal to_scalar_bool(RVal x, SrcLoc l) {
        if (!is_num(x.t) || width(x.t) != 1) fail(l, "condition of type " + type_str(x.t) + " (a scalar is needed)");
        return convert(x, t_scalar(SK::Bool), l);
    }

    // ---- reading and writing what an expression denotes ----
    RVal swizzle_rv(RVal v, const std::vector<uint8_t>& lanes) {
        const uint32_t n = width(v.t);
        const int rt = t_vec(sk(v.t), static_cast<uint32_t>(lanes.size()));
        if (n == 1) {  // scalar.x / scalar.xx
            return lanes.size() == 1 ? RVal{v.v, rt} : splat(v, static_cast<uint32_t>(lanes.size()));
        }
        bool identity = lanes.size() == n;
        for (size_t k = 0; k < lanes.size() && identity; ++k) identity = lanes[k] == k;
        if (identity) return {v.v, rt};
        if (is_const(v.v)) {
            const std::vector<uint32_t> cs = const_comps(v.v, v.t);
            std::vector<uint32_t> out;
            for (uint8_t k : lanes) out.push_back(cs[k]);
            return {make_vec_const(rt, out), rt};
        }
        if (lanes.size() == 1) return {i_extract(v.v, c_i32(lanes[0]), a_scalar(sk(v.t))), rt};
        std::vector<uint32_t> ls(lanes.begin(), lanes.end());
        return {i_shuffle(v.v, v.v, ls, air_t(rt)), rt};
    }

    RVal read(const LV& x, SrcLoc l) {
        switch (x.k) {
            case LV::RV: return {x.v, x.t};
            case LV::Mem: {
                if (x.swz.empty() && x.as != 0) return {load_agg(x.v, x.t), x.t};
                if (x.swz.empty()) return {i_load(x.v, x.t), x.t};
                const RVal base = {i_load(x.v, x.base_t), x.base_t};
                return swizzle_rv(base, x.swz);
            }
            case LV::ConstArr: {
                const GlobalConst& g = globals_[static_cast<size_t>(x.idx)];
                return {g.value, g.t};
            }
            case LV::StageIn: {
                // The whole [[stage_in]] struct as a value (HLSLcc's hull kernel hands it to the vertex function it
                // runs per control point): built from its members.
                const Sym* s = stage_in_sym(x.idx);
                const StructInfo& si = structs_[static_cast<size_t>(ty(x.t).sid)];
                const uint32_t at = air_t(x.t);
                uint32_t agg = c_null(at);
                for (size_t i = 0; i < si.members.size() && s != nullptr; ++i) {
                    if (!is_num(si.members[i].type)) fail(l, "stage_in member '" + si.members[i].name + "' is not a value");
                    agg = i_insertval(agg, s->members[i], static_cast<uint32_t>(i), at);
                }
                return {agg, x.t};
            }
            default: break;
        }
        fail(l, "a " + std::string(x.k == LV::Tex ? "texture" : x.k == LV::Smp ? "sampler" : "buffer / stage_in") +
                    " is not a value here");
    }

    void write(const LV& x, RVal val, SrcLoc l) {
        if (x.k != LV::Mem) fail(l, "expression is not assignable");
        // Device memory is writable in every stage (Unity's compute shaders write their output buffers, some of its
        // fragment shaders append to RWStructuredBuffers: fragmentStoresAndAtomics); the `const device` pointers
        // Metal's front end rejects writes through are not tracked here.
        if (x.as == 2) fail(l, "assignment to constant memory");
        val = convert(val, x.t, l);
        if (x.swz.empty()) {
            i_store(x.v, val.v);
            return;
        }
        std::set<uint8_t> seen;
        for (uint8_t k : x.swz) {
            if (!seen.insert(k).second) fail(l, "swizzle with a repeated component is not assignable");
        }
        const uint32_t n = width(x.base_t);
        bool full = x.swz.size() == n;
        for (size_t k = 0; k < x.swz.size() && full; ++k) full = x.swz[k] == k;
        if (full) {
            i_store(x.v, val.v);
            return;
        }
        uint32_t base = i_load(x.v, x.base_t);
        const uint32_t va = air_t(x.base_t);
        const uint32_t ea = a_scalar(sk(x.base_t));
        for (size_t k = 0; k < x.swz.size(); ++k) {
            uint32_t comp = val.v;
            if (x.swz.size() > 1) {
                comp = is_const(val.v) ? const_comps(val.v, val.t)[k] : i_extract(val.v, c_i32(static_cast<uint32_t>(k)), ea);
            }
            base = i_insert(base, comp, x.swz[k], va);
        }
        i_store(x.v, base);
    }

    // Function-memory copy of a global constant array (indexed at run time).
    uint32_t materialize(int gi) {
        GlobalConst& g = globals_[static_cast<size_t>(gi)];
        if (g.alloca == ~0u) {
            g.alloca = alloca_of(g.t);
            prologue_store(g.alloca, g.value);
        }
        return g.alloca;
    }

    const Sym* stage_in_sym(int idx) const {
        const Sym* s = nullptr;
        for (const auto& sc : scopes_) {
            for (const auto& [n, sym] : sc) {
                if (sym.k == Sym::StageIn && static_cast<int>(sym.v) == idx) s = &sym;
            }
        }
        return s;
    }

    LV member(const LV& b, const std::string& name, SrcLoc l) {
        if (b.k == LV::StageIn) {
            const Sym* s = stage_in_sym(b.idx);
            const StructInfo& si = structs_[static_cast<size_t>(ty(b.t).sid)];
            for (size_t i = 0; i < si.members.size(); ++i) {
                if (si.members[i].name == name && s != nullptr) {
                    LV r;
                    r.k = ty(si.members[i].type).k == MType::PatchCP ? LV::PatchCP : LV::RV;
                    r.t = si.members[i].type;
                    r.v = s->members[i];
                    return r;
                }
            }
            fail(l, "no member '" + name + "' in " + si.name);
        }
        if ((b.k == LV::Mem || b.k == LV::RV) && b.swz.empty() && ty(b.t).k == MType::Struct) {
            const StructInfo& si = structs_[static_cast<size_t>(ty(b.t).sid)];
            for (size_t i = 0; i < si.members.size(); ++i) {
                if (si.members[i].name != name) continue;
                LV r;
                r.t = si.members[i].type;
                if (b.k == LV::Mem) {
                    r.k = LV::Mem;
                    r.as = b.as;
                    r.v = i_gep(b.v, air_t(b.t), {c_i32(0), c_i32(static_cast<uint32_t>(i))});
                } else {
                    r.k = LV::RV;
                    r.v = i_extractval(b.v, static_cast<uint32_t>(i), air_t(r.t));
                }
                return r;
            }
            fail(l, "no member '" + name + "' in " + si.name);
        }
        if ((b.k == LV::Mem || b.k == LV::RV) && is_num(b.t)) {
            std::vector<uint8_t> lanes;
            const uint32_t n = width(b.t);
            for (char c : name) {
                int k = -1;
                switch (c) {
                    case 'x': case 'r': k = 0; break;
                    case 'y': case 'g': k = 1; break;
                    case 'z': case 'b': k = 2; break;
                    case 'w': case 'a': k = 3; break;
                    default: break;
                }
                if (k < 0 || static_cast<uint32_t>(k) >= n) {
                    fail(l, "invalid swizzle '." + name + "' on " + type_str(b.t));
                }
                lanes.push_back(static_cast<uint8_t>(k));
            }
            if (lanes.empty() || lanes.size() > 4) fail(l, "invalid swizzle '." + name + "'");
            const int rt = t_vec(sk(b.t), static_cast<uint32_t>(lanes.size()));
            if (b.k == LV::Mem && n > 1) {
                LV r = b;
                if (b.swz.empty()) {
                    r.base_t = b.t;
                    r.swz = lanes;
                } else {
                    r.swz.clear();
                    for (uint8_t k : lanes) r.swz.push_back(b.swz[k]);
                }
                r.t = rt;
                return r;
            }
            LV r;
            r.k = LV::RV;
            const RVal v = swizzle_rv(read(b, l), lanes);
            r.v = v.v;
            r.t = v.t;
            return r;
        }
        fail(l, "member access '." + name + "' on " + type_str(b.t));
    }

    LV index(const LV& b, RVal i, SrcLoc l) {
        if (!is_num(i.t) || width(i.t) != 1 || !is_int_sk(sk(i.t))) {
            if (is_num(i.t) && width(i.t) == 1 && sk(i.t) == SK::Bool) {
                i = convert(i, t_scalar(SK::Int), l);
            } else {
                fail(l, "array index of type " + type_str(i.t));
            }
        }
        LV r;
        if (b.k == LV::PatchCP) {
            // cp[i]: control point i of the patch, a struct of its fields (MTL_CONTROL_POINT_FN, as Apple's compiler
            // emits it; air_lower_interface.cpp reads each field from its TessellationEvaluation Input array).
            const int st = ty(b.t).elem;
            const RVal i32 = convert(i, t_scalar(SK::UInt), l);
            r.k = LV::RV;
            r.t = st;
            r.v = i_call(fn_name_ + ".MTL_CONTROL_POINT_FN", air_t(st), {i32.v, b.v});
            return r;
        }
        if (b.k == LV::ConstArr) {
            const GlobalConst& g = globals_[static_cast<size_t>(b.idx)];
            const MType& at = ty(g.t);
            if (is_const(i.v)) {
                const int64_t k = cnum(i.v, sk(i.t)).i;
                if (k < 0 || static_cast<uint64_t>(k) >= at.n) fail(l, "index out of the bounds of " + g.name);
                r.k = LV::RV;
                r.t = at.elem;
                const AirValue& agg = m_.values[g.value];
                r.v = agg.is_null ? c_null(air_t(at.elem)) : agg.elems[static_cast<size_t>(k)];
                return r;
            }
            if (const_only_) fail(l, "not a constant expression");
            LV mem;
            mem.k = LV::Mem;
            mem.t = g.t;
            mem.v = materialize(b.idx);
            return index(mem, i, l);
        }
        if (b.k == LV::BufPtr && b.view_t >= 0) {
            // A vector view of scalar memory (pointer_value): load the lanes one by one. Read only.
            const uint32_t w = width(b.view_t);
            const RVal k = convert(i, t_scalar(SK::Int), l);
            const RVal at = arith("*", k, {c_i32(static_cast<int32_t>(w)), t_scalar(SK::Int)}, l);
            std::vector<RVal> lanes;
            for (uint32_t c = 0; c < w; ++c) {
                const RVal off = arith("+", at, {c_i32(static_cast<int32_t>(c)), t_scalar(SK::Int)}, l);
                lanes.push_back({i_load(i_gep(b.v, air_t(b.t), {off.v}), b.t), b.t});
            }
            r.k = LV::RV;
            r.t = b.view_t;
            r.v = construct(b.view_t, lanes, l).v;
            return r;
        }
        if (b.k == LV::BufPtr) {
            r.k = LV::Mem;
            r.t = b.t;
            r.as = b.as;
            r.v = i_gep(b.v, air_t(b.t), {i.v});
            return r;
        }
        if (b.k == LV::Mem && b.swz.empty() && (ty(b.t).k == MType::Array || ty(b.t).k == MType::Vector)) {
            r.k = LV::Mem;
            r.as = b.as;
            r.t = ty(b.t).k == MType::Array ? ty(b.t).elem : t_scalar(sk(b.t));
            r.v = i_gep(b.v, air_t(b.t), {c_i32(0), i.v});
            return r;
        }
        if ((b.k == LV::RV || b.k == LV::Mem) && is_num(b.t) && width(b.t) > 1) {
            const RVal v = read(b, l);
            r.k = LV::RV;
            r.t = t_scalar(sk(v.t));
            if (is_const(v.v) && is_const(i.v)) {
                const int64_t k = cnum(i.v, sk(i.t)).i;
                if (k < 0 || static_cast<uint64_t>(k) >= width(v.t)) fail(l, "vector index out of range");
                r.v = const_comps(v.v, v.t)[static_cast<size_t>(k)];
                return r;
            }
            r.v = i_extract(v.v, i.v, a_scalar(sk(v.t)));
            return r;
        }
        if (b.k == LV::RV && ty(b.t).k == MType::Array && is_const(i.v)) {
            const int64_t k = cnum(i.v, sk(i.t)).i;
            if (k < 0 || static_cast<uint64_t>(k) >= ty(b.t).n) fail(l, "index out of range");
            r.k = LV::RV;
            r.t = ty(b.t).elem;
            r.v = i_extractval(b.v, static_cast<uint32_t>(k), air_t(r.t));
            return r;
        }
        fail(l, "indexing " + type_str(b.t) + " is not supported");
    }

    // ---- expressions ----
    LV eval(const Expr& e);

    RVal rv(const Expr& e) { return read(eval(e), e.loc); }

    LV lv_of(RVal v) {
        LV r;
        r.k = LV::RV;
        r.v = v.v;
        r.t = v.t;
        return r;
    }

    RVal arith(const std::string& op, RVal a, RVal b, SrcLoc l);
    RVal compare(const std::string& op, RVal a, RVal b, SrcLoc l);
    RVal construct(int to, const std::vector<RVal>& args, SrcLoc l);
    RVal call_builtin(const std::string& name, const Expr& call, SrcLoc l, bool& handled);
    RVal texture_call(const LV& tex, const std::string& method, const Expr& call, SrcLoc l);
    // args: the argument values; lvs: what each argument denotes (references, pointers, textures and samplers bind
    // to it; an args entry with v == ~0u is read from it when the parameter is a value).
    RVal inline_call(const FunctionDecl& f, const Expr& call, const std::vector<RVal>& args, const std::vector<LV>& lvs);
    RVal wrapper_call(const LV& self, const std::string& method, const Expr& call);
    const FunctionDecl* pick_helper(const std::string& n, const std::vector<RVal>& args);
    bool deduce_template(const FunctionDecl& f, const std::vector<RVal>& args, std::map<std::string, int>& types,
                         std::map<std::string, int>& values, std::string& why);
    RVal math(const std::string& base, const std::vector<RVal>& args, int t);

    // ---- statements ----
    void stmt(const Stmt& s);
    void decl(const Stmt& s, bool global);
    void init_memory(uint32_t ptr, int t, const Expr& init);

    // ---- entry ----
    void collect_structs();
    void collect_globals();
    int const_int(const Expr& e, const char* what);
    void function_constant_decl(const Stmt& s, const Declarator& d, int base);
    bool function_constant_defined(const Expr& arg);
    bool function_constant_present(const Attr& a, const char* of);
    void finish_blocks(SrcLoc end);
};

int Compiler::const_int(const Expr& e, const char* what) {
    const bool saved = const_only_;
    const_only_ = true;
    const SrcLoc sl = cur_loc_;
    cur_loc_ = e.loc;
    const RVal v = rv(e);
    const_only_ = saved;
    cur_loc_ = sl;
    if (!is_num(v.t) || width(v.t) != 1 || !is_int_sk(sk(v.t)) || !is_const(v.v)) {
        fail(e.loc, std::string(what) + " must be an integer constant");
    }
    return static_cast<int>(cnum(v.v, sk(v.t)).i);
}

void Compiler::collect_structs() {
    // Records of the tessellation factor buffer a hull kernel writes and a post-tessellation vertex function reads
    // (metal_tessellation): MTLTriangleTessellationFactorsHalf { half edgeTessellationFactor[3];
    // half insideTessellationFactor; } (8 bytes) and MTLQuadTessellationFactorsHalf { half edge..[4]; half
    // inside..[2]; } (12 bytes) -- the layout the runtime's control stage reads (metal_tess.hpp).
    for (const auto& [name, edges, inside] : {std::tuple<const char*, uint32_t, uint32_t>{"MTLTriangleTessellationFactorsHalf", 3, 1},
                                              {"MTLQuadTessellationFactorsHalf", 4, 2}}) {
        StructInfo si;
        si.name = name;
        const int h = t_scalar(SK::Half);
        for (int k = 0; k < 2; ++k) {
            StructMember& mb = builtin_members_.emplace_back();
            mb.name = k == 0 ? "edgeTessellationFactor" : "insideTessellationFactor";
            const uint32_t n = k == 0 ? edges : inside;
            si.members.push_back({mb.name, n == 1 ? h : t_array(h, n), &mb});
        }
        structs_.push_back(std::move(si));
        struct_ids_[name] = static_cast<int>(structs_.size() - 1);
    }
    for (const auto& s : prog_.structs) {
        if (struct_ids_.count(s.name)) fail(s.loc, "redefinition of struct " + s.name);
        StructInfo si;
        si.name = s.name;
        structs_.push_back(si);
        const int sid = static_cast<int>(structs_.size() - 1);
        struct_ids_[s.name] = sid;
        for (const auto& mb : s.members) {
            int t = -1;
            if (mb.type.is_ptr && !mb.type.is_ref && (mb.type.addrspace == "constant" || mb.type.addrspace == "device")) {
                // A pointer member (HLSLcc's Mtl_VrrData::vrrData: `constant rasterization_rate_map_decoder*`): its
                // 8 bytes keep the layout of the struct; it reads as a uint2 (the pointer is never dereferenced).
                t = t_vec(SK::UInt, 2);
            } else {
                if (mb.type.name.rfind("packed_", 0) == 0) {
                    // A packed vector's alignment is its scalar's: in a struct, its offset is not a plain vector's.
                    fail(mb.loc, "struct member of type " + mb.type.name + " is not supported");
                }
                t = resolve_type(mb.type);
            }
            const MType& mt = ty(t);
            if (mt.k == MType::Void || mt.k == MType::Texture || mt.k == MType::Sampler || mt.k == MType::BufRef ||
                mt.k == MType::BufPtr) {
                fail(mb.loc, "struct member of type " + type_str(t) + " is not supported");
            }
            if (mb.is_array) {
                if (!mb.array_size) fail(mb.loc, "struct member array without a size");
                const int n = const_int(*mb.array_size, "array size");
                if (n <= 0) fail(mb.loc, "array size must be positive");
                t = t_array(t, static_cast<uint32_t>(n));
            }
            structs_[static_cast<size_t>(sid)].members.push_back({mb.name, t, &mb});
        }
    }
}

void Compiler::collect_globals() {
    scopes_.emplace_back();  // file scope while evaluating initializers
    for (const auto& g : prog_.globals) decl(*g, true);
    scopes_.pop_back();
}

// Declaration statement (file scope: constants and constexpr samplers only).
// A pointer expression for a local pointer variable: another pointer, `(as T *)(p)`, `p + n` / `p - n` (n elements
// of p's type), an array that decays to its first element (`g0 + i` with `threadgroup float g0[320]`) or `&x`.
// want_elem < 0: any element type (the operand of a cast). The address space must be want_as.
// The result's t is the type of the memory it points into; a cast to a pointer to a vector of that scalar
// (`(threadgroup packed_float4 *)(g0 + i)` over a float array) sets view_t: element k of the pointer is then the
// width(view_t) scalars from k * width. AIR lowering keeps the memory's own type, so the scalars are loaded one by one.
LV Compiler::pointer_value(const Expr& x, int want_elem, uint32_t want_as, SrcLoc l) {
    LV r;
    r.k = LV::BufPtr;
    if (x.kind == Expr::Cast && x.cast_type.is_ptr && (x.name.empty() || x.name == "reinterpret_cast")) {
        const int pt = resolve_type(x.cast_type);
        r = pointer_value(*x.kids[0], -1, ty(pt).as, l);
        const int to = ty(pt).elem;
        const int from = r.view_t >= 0 ? r.view_t : r.t;
        const auto word = [&](int t) { return is_num(t) && width(t) == 1 && (sk(t) == SK::Int || sk(t) == SK::UInt); };
        if (to == r.t) {
            r.view_t = -1;
        } else if (r.view_t < 0 && word(to) && word(r.t)) {
            // int <-> uint: the same 32 bits under the other name. HLSLcc keeps every structured buffer as uint
            // words and writes `reinterpret_cast<device atomic_int *>(&buf[i].value[k])` for InterlockedAdd on an int.
            r.t = to;
        } else if (to != from) {
            if (!(is_num(to) && is_num(r.t) && width(r.t) == 1 && width(to) > 1 && sk(to) == sk(r.t))) {
                fail(l, "pointer cast from " + type_str(from) + "* to " + type_str(to) + "* is not supported");
            }
            r.view_t = to;
        }
    } else if (x.kind == Expr::Binary && (x.name == "+" || x.name == "-")) {
        r = pointer_value(*x.kids[0], -1, want_as, l);
        r.v = ptr_offset(r, rv(*x.kids[1]), x.name == "-", l);
    } else if (x.kind == Expr::Unary && x.name == "&") {
        const LV m = eval(*x.kids[0]);
        if (m.k != LV::Mem || !m.swz.empty()) fail(l, "& of something that is not a variable in memory");
        r.t = m.t;
        r.v = m.v;
        r.as = m.as;
    } else {
        const LV p = eval(x);
        if (p.k == LV::BufPtr) {
            r = p;
        } else if (p.k == LV::Mem && p.swz.empty() && ty(p.t).k == MType::Array) {
            r.t = ty(p.t).elem;
            r.v = i_gep(p.v, air_t(p.t), {c_i32(0), c_i32(0)});
            r.as = p.as;
        } else {
            fail(l, "not a pointer: " + type_str(p.t));
        }
    }
    if (r.as != want_as) fail(l, "pointer to another address space");
    const int elem = r.view_t >= 0 ? r.view_t : r.t;
    if (want_elem >= 0 && elem != want_elem) {
        fail(l, "pointer to " + type_str(elem) + " assigned to a pointer to " + type_str(want_elem) + " (cast it)");
    }
    return r;
}

void Compiler::decl(const Stmt& s, bool global) {
    if (s.type.name == "rasterization_rate_map_decoder" && !global && !s.type.is_ptr && !s.type.is_ref) {
        // HLSLcc's VRR decoder: `rasterization_rate_map_decoder m(*(constant rasterization_rate_map_data*)(&B.vrrData));`
        // where B.vrrData is the `constant rasterization_rate_map_decoder*` member of the bound Mtl_VrrData buffer.
        // Machlator answers NO to supportsRasterizationRateMapWithLayerCount: and has no newRasterizationRateMap:,
        // so no map exists: every pass renders at one rate and the decoder is the identity (VrrMap). The map data the
        // pointer names is never read.
        for (const auto& d : s.decls) {
            const Expr* a = d.has_ctor && d.ctor_args.size() == 1 ? d.ctor_args[0].get() : nullptr;
            const bool shape = a != nullptr && a->kind == Expr::Unary && a->name == "*" && a->kids[0]->kind == Expr::Cast &&
                               a->kids[0]->cast_type.name == "rasterization_rate_map_data" && a->kids[0]->cast_type.is_ptr;
            if (!shape) {
                fail(d.loc, "rasterization_rate_map_decoder '" + d.name +
                                "' must be constructed from *(constant rasterization_rate_map_data*)(pointer)");
            }
            if (!logged_vrr_) {
                logged_vrr_ = true;
                MLR_LOGI("MSL", "%s: rasterization_rate_map_decoder '%s' compiled as the identity map (no rate maps "
                         "exist: supportsRasterizationRateMapWithLayerCount answers NO)", fn_name_.c_str(), d.name.c_str());
            }
            Sym sym;
            sym.k = Sym::VrrMap;
            sym.t = t_void();
            declare(d.loc, d.name, sym);
        }
        return;
    }
    const bool wrapper_decl = std::any_of(prog_.wrappers.begin(), prog_.wrappers.end(),
                                          [&](const TextureWrapperDecl& w) { return w.name == s.type.name; });
    int base = wrapper_decl ? -1 : resolve_type(s.type);
    if (wrapper_decl && global) fail(s.loc, "file-scope variables of type " + s.type.name + " are not supported");
    if (!global && s.type.is_ref && !wrapper_decl) {
        // A local reference (HLSLcc's hull kernel: `threadgroup Mtl_HullIn &input = inputGroup[i];`): a name for
        // the memory its initializer denotes.
        const MType rt = ty(base);
        for (const auto& d : s.decls) {
            cur_loc_ = d.loc;
            if (!d.init || d.is_array || d.has_ctor || d.init->kind == Expr::InitList) {
                fail(d.loc, "reference '" + d.name + "' needs an initializer");
            }
            const LV x = eval(*d.init);
            if (x.k != LV::Mem || !x.swz.empty() || x.t != rt.elem || x.as != rt.as) {
                fail(d.loc, "reference '" + d.name + "' must be bound to a " + type_str(rt.elem) +
                                " in its address space");
            }
            Sym sym;
            sym.k = Sym::Buffer;
            sym.t = x.t;
            sym.v = x.v;
            sym.as = x.as;
            declare(d.loc, d.name, sym);
        }
        return;
    }
    for (size_t wi = 0; wi < prog_.wrappers.size() && !global; ++wi) {
        const TextureWrapperDecl& w = prog_.wrappers[wi];
        if (s.type.name != w.name) continue;
        // `TBuffer<float, access::read> x(tex);`: x is tex, its methods those of the template.
        if (s.type.is_ptr || s.type.is_ref) fail(s.loc, "pointers / references to " + w.name + " are not supported");
        for (const auto& d : s.decls) {
            cur_loc_ = d.loc;
            if (!d.has_ctor || d.ctor_args.size() != 1 || d.is_array) {
                fail(d.loc, w.name + " '" + d.name + "' must be constructed from one texture");
            }
            const LV tex = eval(*d.ctor_args[0]);
            if (tex.k != LV::Tex) fail(d.loc, w.name + " '" + d.name + "' must be constructed from a texture");
            // The written template arguments must give the texture's own type.
            const auto saved = type_alias_;
            for (size_t k = 0; k < w.tparams.size(); ++k) {
                if (k >= s.type.targs.size()) fail(s.loc, w.name + " needs " + std::to_string(w.tparams.size()) + " type argument(s)");
                TypeRef a;
                a.loc = s.loc;
                a.name = s.type.targs[k];
                type_alias_[w.tparams[k]] = resolve_type(a);
            }
            const int want = resolve_type(w.member_type);
            type_alias_ = saved;
            if (want != tex.t) fail(d.loc, "cannot construct " + w.name + " '" + d.name + "' from " + type_str(tex.t));
            Sym sym;
            sym.k = Sym::Tex;
            sym.t = tex.t;
            sym.v = tex.v;
            sym.wrap = static_cast<int>(wi);
            declare(d.loc, d.name, sym);
        }
        return;
    }
    if (!global && s.type.is_ptr) {
        // A local pointer (Civilization VI 1.4.6's generated MSL: `threadgroup packed_float4 *f4p;` then
        // `f4p = (threadgroup packed_float4 *)(g0 + i); r = float4(f4p[0]).x;`): a name bound to a pointer value
        // at each assignment, in program order. The pointer is not kept in memory: an assignment inside a branch
        // or a loop rebinds it for what follows in the source, which is what the generated code relies on (each
        // use comes right after its assignment).
        const MType pt = ty(base);
        if (pt.k != MType::BufPtr) fail(s.loc, "pointer of type " + type_str(base) + " is not supported");
        for (const auto& d : s.decls) {
            cur_loc_ = d.loc;
            if (d.is_array || d.has_ctor || !d.attrs.empty()) fail(d.loc, "pointer '" + d.name + "': only `T *p [= q];`");
            Sym sym;
            sym.k = Sym::BufPtr;
            sym.t = pt.elem;
            sym.decl_t = pt.elem;
            sym.as = pt.as;
            sym.ptr_var = true;
            if (d.init) {
                const LV p = pointer_value(*d.init, pt.elem, pt.as, d.loc);
                sym.v = p.v;
                sym.t = p.t;
                sym.view_t = p.view_t;
            }
            declare(d.loc, d.name, sym);
        }
        return;
    }
    for (const auto& d : s.decls) {
        cur_loc_ = d.loc;
        if (ty(base).k == MType::Sampler) {
            if (!s.type.is_constexpr || !d.has_ctor) fail(d.loc, "a sampler variable must be a constexpr sampler(...)");
            // The state is packed like Apple's AIR (constexpr_sampler.hpp); the arguments also go into the
            // global's name for the log.
            std::string desc;
            for (const auto& a : d.ctor_args) {
                desc += (desc.empty() ? "" : ",") +
                        (a->kind == Expr::Scoped || a->kind == Expr::Ident ? a->name
                         : a->kind == Expr::Call && !a->kids.empty()     ? a->kids[0]->name + "(..)"
                                                                         : std::string("?"));
            }
            AirValue init;
            init.kind = AirValue::Const;
            init.type_id = a_int(64);
            init.u_val = encode_constexpr_sampler(parse_sampler_args(d));
            const uint32_t init_id = add_value(init);
            AirValue gv;
            gv.kind = AirValue::Global;
            gv.type_id = a_int(64);
            gv.addrspace = 2;
            gv.name = "__air_sampler_state." + d.name + "(" + desc + ")";
            gv.init_id = init_id + 1;
            const uint32_t g = add_value(gv);
            Sym sym;
            sym.k = Sym::Smp;
            sym.t = base;
            sym.v = g;
            if (global) {
                global_syms_[d.name] = sym;
            } else {
                declare(d.loc, d.name, sym);
            }
            continue;
        }
        if (d.has_ctor) fail(d.loc, "constructor-style initialization of '" + d.name + "' is not supported");
        if (global && d.attrs.size() == 1 && d.attrs[0].name == "function_constant") {
            function_constant_decl(s, d, base);
            continue;
        }
        if (!d.attrs.empty()) fail(d.attrs[0].loc, "attributes on a variable declaration are not supported");
        if (!is_num(base) && ty(base).k != MType::Struct) {
            fail(d.loc, "variables of type " + type_str(base) + " are not supported");
        }
        int t = base;
        if (d.is_array) {
            uint32_t n = 0;
            if (d.array_size) {
                const int k = const_int(*d.array_size, "array size");
                if (k <= 0) fail(d.loc, "array size must be positive");
                n = static_cast<uint32_t>(k);
            } else if (d.init && d.init->kind == Expr::InitList) {
                n = static_cast<uint32_t>(d.init->kids.size());
            } else {
                fail(d.loc, "array without a size");
            }
            t = t_array(base, n);
        }
        if (global) {
            if (s.type.addrspace != "constant" && !s.type.is_constexpr) {
                fail(d.loc, "file-scope variables must be constant (" + d.name + ")");
            }
            if (!d.init) fail(d.loc, "constant '" + d.name + "' without an initializer");
            if (ty(t).k == MType::Struct) fail(d.loc, "struct constants are not supported");
            GlobalConst gc;
            gc.name = d.name;
            gc.loc = d.loc;
            gc.t = t;
            const bool saved = const_only_;
            const_only_ = true;
            if (ty(t).k == MType::Array) {
                if (d.init->kind != Expr::InitList) fail(d.init->loc, "array constant needs { ... }");
                if (d.init->kids.size() != ty(t).n) {
                    fail(d.init->loc, "initializer has " + std::to_string(d.init->kids.size()) + " elements, " +
                                          std::to_string(ty(t).n) + " declared");
                }
                const int et = ty(t).elem;
                if (!is_num(et)) fail(d.loc, "arrays of " + type_str(et) + " constants are not supported");
                AirValue agg;
                agg.type_id = air_t(t);
                for (const auto& k : d.init->kids) {
                    if (k->kind == Expr::InitList) fail(k->loc, "nested initializer lists are not supported");
                    agg.elems.push_back(convert(rv(*k), et, k->loc).v);
                }
                agg.kind = AirValue::Const;
                gc.value = add_value(agg);
            } else {
                if (d.init->kind == Expr::InitList) fail(d.init->loc, "{ ... } initializer of a non-array");
                gc.value = convert(rv(*d.init), t, d.init->loc).v;
            }
            const_only_ = saved;
            globals_.push_back(gc);
            Sym sym;
            sym.k = Sym::GlobalConst;
            sym.t = t;
            sym.global = static_cast<int>(globals_.size() - 1);
            global_syms_[d.name] = sym;
            continue;
        }
        if (s.type.addrspace == "threadgroup") {
            // Threadgroup memory of a kernel (HLSLcc's hull kernel keeps its patches there): a module-level
            // addrspace(3) global with an undef initializer, as Apple's compiler emits it (Workgroup storage).
            if (stage_ != ShaderStage::Compute) fail(d.loc, "threadgroup variable outside a kernel function");
            if (d.init) fail(d.loc, "a threadgroup variable cannot be initialized");
            AirValue gv;
            gv.kind = AirValue::Global;
            gv.type_id = air_t(t);
            gv.addrspace = 3;
            gv.name = d.name;
            gv.init_id = c_undef(air_t(t)) + 1;
            Sym sym;
            sym.k = Sym::Var;
            sym.t = t;
            sym.v = add_value(gv);
            sym.as = 3;
            declare(d.loc, d.name, sym);
            continue;
        }
        if (s.type.addrspace == "device") fail(d.loc, "device variables are not supported");
        Sym sym;
        sym.k = Sym::Var;
        sym.t = t;
        if (s.type.is_const && is_num(t) && d.init && d.init->kind != Expr::InitList) {
            // A const local with a constant value is that constant (HLSLcc's hull kernel sizes its threadgroup array
            // with `const uint numPatchesInThreadGroup = 10;`).
            const RVal v = convert(rv(*d.init), t, d.init->loc);
            if (is_const(v.v)) {
                sym.k = Sym::Value;
                sym.v = v.v;
                declare(d.loc, d.name, sym);
                continue;
            }
            sym.v = alloca_of(t);
            LV dst;
            dst.k = LV::Mem;
            dst.t = t;
            dst.v = sym.v;
            write(dst, v, d.init->loc);
            declare(d.loc, d.name, sym);
            continue;
        }
        sym.v = alloca_of(t);
        if (d.init) init_memory(sym.v, t, *d.init);
        declare(d.loc, d.name, sym);
    }
}

// `constant T name [[function_constant(index)]];` at file scope (Unity 6's HLSLcc: rp_output_remap_mask,
// has_base_vertex_instance). The value the function was specialised with becomes the constant, so everything derived
// from it (`constant const uint x = (mask >> 0) & 0xF;`, [[color(x)]], branches) folds like a literal; without a value
// the constant is undefined: is_function_constant_defined() is false and its value reads as 0.
void Compiler::function_constant_decl(const Stmt& s, const Declarator& d, int base) {
    const Attr& a = d.attrs[0];
    if (s.type.addrspace != "constant") fail(d.loc, "a function constant must be in the constant address space");
    if (d.init || d.is_array) fail(d.loc, "a function constant has no initializer and is not an array");
    if (!is_num(base)) fail(d.loc, "function constants of type " + type_str(base) + " are not supported");
    if (a.args.size() != 1) fail(a.loc, "function_constant() takes one index");
    const int index = const_int(*a.args[0], "function constant index");
    if (index < 0 || index > 65535) fail(a.loc, "function constant index out of range");
    GlobalConst gc;
    gc.name = d.name;
    gc.loc = d.loc;
    gc.t = base;
    gc.fc = true;
    gc.fc_index = index;
    const SK k = sk(base);
    const uint32_t n = width(base);
    std::vector<uint32_t> comps(n, make_scalar_const(k, CNum{}));
    if (const FunctionConstantValue* v = find_function_constant(fc_, static_cast<uint32_t>(index), d.name)) {
        const uint32_t have = function_constant_components(v->type);
        if (have != n) {
            MLR_LOGW("MSL", "%s: function constant %s (index %d) is %s, the value given has MTLDataType %u (%u "
                     "components): %s", fn_name_.c_str(), d.name.c_str(), index, type_str(base).c_str(), v->type, have,
                     have == 0 ? "ignored" : "the components there are taken");
        }
        for (uint32_t c = 0; c < n; ++c) {
            bool is_f = false;
            double f = 0;
            int64_t i = 0;
            if (!function_constant_component(*v, c, is_f, f, i)) continue;
            CNum x;
            x.f = f;
            x.i = i;
            if (k == SK::Bool) x.i = is_f ? (f != 0.0) : (i != 0);
            comps[c] = make_scalar_const(k, x);
        }
        gc.fc_defined = true;
    }
    gc.value = make_vec_const(base, comps);
    globals_.push_back(gc);
    Sym sym;
    sym.k = Sym::GlobalConst;
    sym.t = base;
    sym.global = static_cast<int>(globals_.size() - 1);
    global_syms_[d.name] = sym;
}

// is_function_constant_defined(name): whether the function was specialised with a value for that function constant.
bool Compiler::function_constant_defined(const Expr& arg) {
    const Sym* s = arg.kind == Expr::Ident ? lookup(arg.name) : nullptr;
    if (!s || s->k != Sym::GlobalConst || !globals_[static_cast<size_t>(s->global)].fc) {
        fail(arg.loc, "is_function_constant_defined() takes the name of a function constant");
    }
    return globals_[static_cast<size_t>(s->global)].fc_defined;
}

// [[function_constant(c)]] on a parameter or an output member (`of`): it exists only when c, a constant bool, is true.
bool Compiler::function_constant_present(const Attr& a, const char* of) {
    if (a.args.size() != 1) fail(a.loc, "function_constant() takes one function constant");
    const bool saved = const_only_;
    const_only_ = true;
    const RVal c = rv(*a.args[0]);
    const_only_ = saved;
    if (!is_num(c.t) || width(c.t) != 1 || !is_const(c.v)) {
        fail(a.loc, std::string("function_constant() of ") + of + " takes a constant bool");
    }
    const CNum x = cnum(c.v, sk(c.t));
    return is_float_sk(sk(c.t)) ? x.f != 0.0 : x.i != 0;
}

void Compiler::init_memory(uint32_t ptr, int t, const Expr& init) {
    if (init.kind != Expr::InitList) {
        LV dst;
        dst.k = LV::Mem;
        dst.t = t;
        dst.v = ptr;
        const RVal v = rv(init);
        if (ty(t).k == MType::Array || ty(t).k == MType::Struct) {
            if (v.t != t) fail(init.loc, "cannot initialize " + type_str(t) + " from " + type_str(v.t));
            i_store(ptr, v.v);
            return;
        }
        write(dst, v, init.loc);
        return;
    }
    const MType& mt = ty(t);
    if (mt.k == MType::Array) {
        if (init.kids.size() > mt.n) fail(init.loc, "too many initializers");
        for (size_t k = 0; k < init.kids.size(); ++k) {
            const uint32_t p = i_gep(ptr, air_t(t), {c_i32(0), c_i32(static_cast<uint32_t>(k))});
            init_memory(p, mt.elem, *init.kids[k]);
        }
        return;
    }
    if (mt.k == MType::Struct) {
        const StructInfo& si = structs_[static_cast<size_t>(mt.sid)];
        size_t m = 0;  // member the next element initializes (`.name =` moves it, as in C)
        for (size_t k = 0; k < init.kids.size(); ++k, ++m) {
            const Expr& kid = *init.kids[k];
            if (!kid.designator.empty()) {
                m = si.members.size();
                for (size_t j = 0; j < si.members.size(); ++j) {
                    if (si.members[j].name == kid.designator) m = j;
                }
                if (m == si.members.size()) fail(kid.loc, "'" + si.name + "' has no member '" + kid.designator + "'");
            }
            if (m >= si.members.size()) fail(kid.loc, "too many initializers");
            const uint32_t p = i_gep(ptr, air_t(t), {c_i32(0), c_i32(static_cast<uint32_t>(m))});
            init_memory(p, si.members[m].type, kid);
        }
        return;
    }
    if (is_num(t)) {
        std::vector<RVal> args;
        for (const auto& k : init.kids) args.push_back(rv(*k));
        LV dst;
        dst.k = LV::Mem;
        dst.t = t;
        dst.v = ptr;
        write(dst, construct(t, args, init.loc), init.loc);
        return;
    }
    fail(init.loc, "{ ... } initializer of " + type_str(t));
}

RVal Compiler::arith(const std::string& op, RVal a, RVal b, SrcLoc l) {
    const bool bitwise = op == "&" || op == "|" || op == "^";
    const bool shift = op == "<<" || op == ">>";
    if (shift) {
        if (!is_num(a.t) || !is_num(b.t) || (!is_int_sk(sk(a.t)) && sk(a.t) != SK::Bool)) {
            fail(l, "operator " + op + " on " + type_str(a.t));
        }
        if (sk(a.t) == SK::Bool || is_short_sk(sk(a.t))) a = convert(a, t_vec(SK::Int, width(a.t)), l);
        const int t = t_vec(sk(a.t), std::max(width(a.t), width(b.t)));
        a = convert(a, t, l);
        b = convert(b, t, l);
        const uint32_t opk = op == "<<" ? 7u : (sk(t) == SK::Int ? 9u /* ashr */ : 8u /* lshr */);
        if (is_const(a.v) && is_const(b.v)) {  // derived function constants: `(mask >> 4) & 0xF`
            const std::vector<uint32_t> ca = const_comps(a.v, t), cb = const_comps(b.v, t);
            std::vector<uint32_t> out;
            for (size_t k = 0; k < ca.size(); ++k) {
                const uint32_t x = static_cast<uint32_t>(cnum(ca[k], sk(t)).i);
                const uint32_t y = static_cast<uint32_t>(cnum(cb[k], sk(t)).i) & 31u;
                const uint32_t r = opk == 7 ? x << y : opk == 9 ? static_cast<uint32_t>(static_cast<int32_t>(x) >> y) : x >> y;
                CNum c;
                c.i = sk(t) == SK::Int ? static_cast<int32_t>(r) : static_cast<int64_t>(r);
                out.push_back(make_scalar_const(sk(t), c));
            }
            return {make_vec_const(t, out), t};
        }
        return {i_binop(opk, a.v, b.v, air_t(t)), t};
    }
    const int t = common_type(a.t, b.t, l, bitwise);
    a = convert(a, t, l);
    b = convert(b, t, l);
    const SK s = sk(t);
    uint32_t opk = 0;
    if (op == "+") {
        opk = 0;
    } else if (op == "-") {
        opk = 1;
    } else if (op == "*") {
        opk = 2;
    } else if (op == "/") {
        opk = s == SK::UInt ? 3u : 4u;  // udiv / sdiv (fdiv for floats)
    } else if (op == "%") {
        opk = s == SK::UInt ? 5u : 6u;  // urem / srem (frem for floats)
    } else if (bitwise) {
        if (is_float_sk(s)) fail(l, "operator " + op + " on " + type_str(t));
        opk = op == "&" ? 10u : op == "|" ? 11u : 12u;
    } else {
        fail(l, "unknown operator " + op);
    }
    if (s == SK::Bool && !bitwise) fail(l, "arithmetic on bool");
    // Constant folding (literals, and constants derived from function constants: `(mask >> 0) & 0xF`): float + - * /,
    // integer and bool arithmetic and bit operations. An integer division by zero is left to the GPU.
    if (is_const(a.v) && is_const(b.v) && (is_float_sk(s) ? opk <= 4 && opk != 3 : true)) {
        const std::vector<uint32_t> ca = const_comps(a.v, t), cb = const_comps(b.v, t);
        std::vector<uint32_t> out;
        bool folded = true;
        for (size_t k = 0; k < ca.size() && folded; ++k) {
            const CNum x = cnum(ca[k], s), y = cnum(cb[k], s);
            CNum r;
            if (is_float_sk(s)) {
                const float xf = static_cast<float>(x.f), yf = static_cast<float>(y.f);
                r.f = opk == 0 ? xf + yf : opk == 1 ? xf - yf : opk == 2 ? xf * yf : xf / yf;
            } else {
                const uint32_t xu = static_cast<uint32_t>(x.i), yu = static_cast<uint32_t>(y.i);
                const int32_t xs = static_cast<int32_t>(xu), ys = static_cast<int32_t>(yu);
                uint32_t ru = 0;
                switch (opk) {
                    case 0: ru = xu + yu; break;
                    case 1: ru = xu - yu; break;
                    case 2: ru = xu * yu; break;
                    case 3: folded = yu != 0; ru = folded ? xu / yu : 0; break;
                    case 4: folded = ys != 0 && !(xs == INT32_MIN && ys == -1); ru = folded ? static_cast<uint32_t>(xs / ys) : 0; break;
                    case 5: folded = yu != 0; ru = folded ? xu % yu : 0; break;
                    case 6: folded = ys != 0 && !(xs == INT32_MIN && ys == -1); ru = folded ? static_cast<uint32_t>(xs % ys) : 0; break;
                    case 10: ru = xu & yu; break;
                    case 11: ru = xu | yu; break;
                    default: ru = xu ^ yu; break;
                }
                r.i = s == SK::Int ? static_cast<int32_t>(ru) : s == SK::Bool ? (ru & 1u) : static_cast<int64_t>(ru);
            }
            out.push_back(make_scalar_const(s, r));
        }
        if (folded) return {make_vec_const(t, out), t};
    }
    return {i_binop(opk, a.v, b.v, air_t(t)), t};
}

RVal Compiler::compare(const std::string& op, RVal a, RVal b, SrcLoc l) {
    const int t = common_type(a.t, b.t, l, true);
    a = convert(a, t, l);
    b = convert(b, t, l);
    const SK s = sk(t);
    uint32_t pred = 0;
    if (is_float_sk(s)) {
        pred = op == "==" ? 1u : op == "!=" ? 14u : op == "<" ? 4u : op == "<=" ? 5u : op == ">" ? 2u : 3u;
    } else if (s == SK::Bool) {
        if (op != "==" && op != "!=") {
            a = convert(a, t_vec(SK::Int, width(t)), l);
            b = convert(b, t_vec(SK::Int, width(t)), l);
            return compare(op, a, b, l);
        }
        pred = op == "==" ? 32u : 33u;
    } else if (s == SK::Int) {
        pred = op == "==" ? 32u : op == "!=" ? 33u : op == "<" ? 40u : op == "<=" ? 41u : op == ">" ? 38u : 39u;
    } else {
        pred = op == "==" ? 32u : op == "!=" ? 33u : op == "<" ? 36u : op == "<=" ? 37u : op == ">" ? 34u : 35u;
    }
    const int rt = t_vec(SK::Bool, width(t));
    if (is_const(a.v) && is_const(b.v)) {  // constants derived from function constants
        const std::vector<uint32_t> ca = const_comps(a.v, t), cb = const_comps(b.v, t);
        std::vector<uint32_t> out;
        for (size_t k = 0; k < ca.size(); ++k) {
            const CNum x = cnum(ca[k], s), y = cnum(cb[k], s);
            bool r = false;
            if (is_float_sk(s)) {
                const bool uno = std::isnan(x.f) || std::isnan(y.f);
                r = pred == 1 ? !uno && x.f == y.f : pred == 14 ? uno || x.f != y.f : pred == 4 ? !uno && x.f < y.f
                  : pred == 5 ? !uno && x.f <= y.f : pred == 2 ? !uno && x.f > y.f : !uno && x.f >= y.f;
            } else {
                const uint32_t xu = static_cast<uint32_t>(x.i), yu = static_cast<uint32_t>(y.i);
                const int32_t xs = static_cast<int32_t>(xu), ys = static_cast<int32_t>(yu);
                switch (pred) {
                    case 32: r = xu == yu; break;
                    case 33: r = xu != yu; break;
                    case 34: r = xu > yu; break;
                    case 35: r = xu >= yu; break;
                    case 36: r = xu < yu; break;
                    case 37: r = xu <= yu; break;
                    case 38: r = xs > ys; break;
                    case 39: r = xs >= ys; break;
                    case 40: r = xs < ys; break;
                    default: r = xs <= ys; break;
                }
            }
            out.push_back(c_bool(r));
        }
        return {make_vec_const(rt, out), rt};
    }
    return {i_cmp(pred, a.v, b.v, air_t(t), air_t(rt)), rt};
}

RVal Compiler::construct(int to, const std::vector<RVal>& args, SrcLoc l) {
    if (!is_num(to)) fail(l, "constructor of " + type_str(to) + " is not supported");
    const uint32_t n = width(to);
    const SK s = sk(to);
    if (args.empty()) return {make_vec_const(to, std::vector<uint32_t>(n, make_scalar_const(s, CNum{}))), to};
    if (args.size() == 1 && is_num(args[0].t) && (width(args[0].t) == 1 || width(args[0].t) == n)) {
        return convert(args[0], to, l);
    }
    if (n == 1) fail(l, "scalar constructor with " + std::to_string(args.size()) + " arguments");
    std::vector<RVal> comps;  // scalar components of the target kind
    for (const RVal& a : args) {
        if (!is_num(a.t)) fail(l, "constructor argument of type " + type_str(a.t));
        const RVal c = convert(a, t_vec(s, width(a.t)), l);
        if (width(c.t) == 1) {
            comps.push_back(c);
            continue;
        }
        for (uint32_t k = 0; k < width(c.t); ++k) {
            comps.push_back(swizzle_rv(c, {static_cast<uint8_t>(k)}));
        }
    }
    if (comps.size() != n) {
        fail(l, type_str(to) + " constructor with " + std::to_string(comps.size()) + " components");
    }
    bool all_const = true;
    for (const RVal& c : comps) all_const = all_const && is_const(c.v);
    if (all_const) {
        std::vector<uint32_t> cs;
        for (const RVal& c : comps) cs.push_back(c.v);
        return {make_vec_const(to, cs), to};
    }
    const uint32_t va = air_t(to);
    uint32_t v = c_undef(va);
    for (uint32_t k = 0; k < n; ++k) v = i_insert(v, comps[k].v, k, va);
    return {v, to};
}

RVal Compiler::math(const std::string& base, const std::vector<RVal>& args, int t) {
    std::vector<uint32_t> vs;
    for (const RVal& a : args) vs.push_back(a.v);
    return {i_call("air." + base + "." + suffix(t), air_t(t), vs), t};
}

// Standard library functions. `handled` false: not a built-in name.
RVal Compiler::call_builtin(const std::string& name, const Expr& call, SrcLoc l, bool& handled) {
    handled = true;
    const size_t argc = call.kids.size() - 1;
    auto arg = [&](size_t k) { return rv(*call.kids[k + 1]); };
    auto need = [&](size_t n) {
        if (argc != n) fail(l, name + " takes " + std::to_string(n) + " arguments, " + std::to_string(argc) + " given");
    };
    // Float types of the arguments' common width (ints convert to float).
    auto float_args = [&](size_t n, std::vector<RVal>& out) -> int {
        need(n);
        int t = -1;
        for (size_t k = 0; k < n; ++k) {
            RVal a = arg(k);
            if (!is_num(a.t)) fail(l, name + " argument of type " + type_str(a.t));
            out.push_back(a);
            const int ft = t_vec(sk(a.t) == SK::Half ? SK::Half : SK::Float, width(a.t));
            t = t < 0 ? ft : common_type(t, ft, l, false);
        }
        for (auto& a : out) a = convert(a, t, l);
        return t;
    };
    static const std::set<std::string> kUnaryFloat = {
        "exp2", "log2", "rsqrt", "sqrt", "fract", "floor", "ceil", "sin", "cos", "tan", "trunc", "round", "rint",
        "saturate", "exp", "log", "asin", "acos", "atan", "sinh", "cosh", "tanh", "sign", "exp10", "log10"};
    if (kUnaryFloat.count(name)) {
        std::vector<RVal> a;
        const int t = float_args(1, a);
        return math(name, a, t);
    }
    // sincos(x, thread T& c): returns sin(x), writes cos(x) to c (Civilization VI 1.4.6's generated MSL:
    // `float cosTemp21; r0.x = sincos(r0.x, cosTemp21);`).
    if (name == "sincos") {
        need(2);
        const RVal x = arg(0);
        if (!is_num(x.t)) fail(l, "sincos argument of type " + type_str(x.t));
        const int t = t_vec(sk(x.t) == SK::Half ? SK::Half : SK::Float, width(x.t));
        const RVal xv = convert(x, t, l);
        const LV c = eval(*call.kids[2]);
        write(c, math("cos", {xv}, t), l);
        return math("sin", {xv}, t);
    }
    if (name == "dfdx" || name == "dfdy" || name == "fwidth") {
        if (stage_ != ShaderStage::Fragment) fail(l, name + " outside a fragment function");
        std::vector<RVal> a;
        const int t = float_args(1, a);
        return math(name, a, t);
    }
    if (name == "pow" || name == "powr" || name == "atan2" || name == "step" || name == "fmod" || name == "fmin" ||
        name == "fmax") {
        std::vector<RVal> a;
        const int t = float_args(2, a);
        return math(name == "powr" ? "pow" : name, a, t);
    }
    if (name == "fma" || name == "mix" || name == "smoothstep" || name == "fclamp") {
        std::vector<RVal> a;
        const int t = float_args(3, a);
        return math(name == "fclamp" ? "clamp" : name, a, t);
    }
    if (name == "abs") {
        need(1);
        RVal a = arg(0);
        if (!is_num(a.t)) fail(l, "abs of " + type_str(a.t));
        if (is_float_sk(sk(a.t))) return math("fabs", {a}, a.t);
        if (sk(a.t) == SK::UInt || sk(a.t) == SK::UShort) return a;  // ushort: until 2026-12-09 a signed abs (65535 -> 1)
        if (sk(a.t) == SK::Bool) fail(l, "abs of bool");
        return {i_call("air.abs.s." + suffix(a.t), air_t(a.t), {a.v}), a.t};
    }
    if (name == "min" || name == "max" || name == "clamp") {
        const size_t n = name == "clamp" ? 3 : 2;
        need(n);
        std::vector<RVal> a;
        int t = -1;
        for (size_t k = 0; k < n; ++k) {
            a.push_back(arg(k));
            t = t < 0 ? a.back().t : common_type(t, a.back().t, l, false);
        }
        for (auto& x : a) x = convert(x, t, l);
        if (is_float_sk(sk(t))) return math(name == "clamp" ? "clamp" : (name == "min" ? "fmin" : "fmax"), a, t);
        const std::string sg = sk(t) == SK::UInt ? ".u." : ".s.";
        std::vector<uint32_t> vs;
        for (auto& x : a) vs.push_back(x.v);
        return {i_call("air." + name + sg + suffix(t), air_t(t), vs), t};
    }
    if (name == "dot") {
        std::vector<RVal> a;
        const int t = float_args(2, a);
        if (width(t) < 2) fail(l, "dot of scalars");
        const int rt = t_scalar(sk(t));
        return {i_call("air.dot." + suffix(t), air_t(rt), {a[0].v, a[1].v}), rt};
    }
    if (name == "length" || name == "normalize" || name == "distance") {
        std::vector<RVal> a;
        const int t = float_args(name == "distance" ? 2 : 1, a);
        const RVal v = name == "distance" ? arith("-", a[0], a[1], l) : a[0];
        const int st = t_scalar(sk(t));
        RVal d = width(t) > 1 ? RVal{i_call("air.dot." + suffix(t), air_t(st), {v.v, v.v}), st} : arith("*", v, v, l);
        if (name == "normalize") {
            const RVal r = math("rsqrt", {d}, st);
            return arith("*", v, r, l);
        }
        return math("sqrt", {d}, st);
    }
    if (name == "cross") {
        std::vector<RVal> a;
        const int t = float_args(2, a);
        if (width(t) != 3) fail(l, "cross needs 3-component vectors");
        const RVal ayzx = swizzle_rv(a[0], {1, 2, 0}), azxy = swizzle_rv(a[0], {2, 0, 1});
        const RVal byzx = swizzle_rv(a[1], {1, 2, 0}), bzxy = swizzle_rv(a[1], {2, 0, 1});
        return arith("-", arith("*", ayzx, bzxy, l), arith("*", azxy, byzx, l), l);
    }
    if (name == "reflect") {
        std::vector<RVal> a;
        const int t = float_args(2, a);
        const int st = t_scalar(sk(t));
        const RVal d = width(t) > 1 ? RVal{i_call("air.dot." + suffix(t), air_t(st), {a[1].v, a[0].v}), st}
                                    : arith("*", a[1], a[0], l);
        const RVal two_d = arith("*", d, {make_scalar_const(sk(t), CNum{2.0, 2}), st}, l);
        return arith("-", a[0], arith("*", a[1], two_d, l), l);
    }
    if (name == "select") {
        need(3);
        RVal a = arg(0), b = arg(1), c = arg(2);
        const int t = common_type(a.t, b.t, l, true);
        a = convert(a, t, l);
        b = convert(b, t, l);
        c = to_bool(c, l);
        if (width(c.t) == 1 && width(t) > 1) c = splat(c, width(t));
        if (width(c.t) != width(t)) fail(l, "select condition width does not match its operands");
        return {i_select(c.v, b.v, a.v, air_t(t)), t};
    }
    if (name == "any" || name == "all") {
        need(1);
        const RVal a = to_bool(arg(0), l);
        if (width(a.t) == 1) return a;
        const int rt = t_scalar(SK::Bool);
        return {i_call("air." + name + "." + suffix(a.t), air_t(rt), {a.v}), rt};
    }
    if (name == "discard_fragment") {
        need(0);
        if (stage_ != ShaderStage::Fragment) fail(l, "discard_fragment outside a fragment function");
        i_call("air.discard_fragment", a_void(), {});
        return {~0u, t_void()};
    }
    if (name.rfind("atomic_", 0) == 0 && name.size() > 9 && name.compare(name.size() - 9, 9, "_explicit") == 0) {
        // atomic_fetch_<op>_explicit(device atomic_uint* p, v, order) / atomic_exchange / atomic_load / atomic_store:
        // air.atomic.global.<op>.<u|s>.i32(ptr, value, order, scope, volatile). Loads are an atomic OR of 0, stores an
        // exchange whose result is dropped. Every order is executed as relaxed with device scope (Unity uses relaxed).
        const std::string op = name.substr(7, name.size() - 16);
        std::string air_op;
        if (op == "fetch_add" || op == "fetch_sub" || op == "fetch_and" || op == "fetch_or" || op == "fetch_xor" ||
            op == "fetch_min" || op == "fetch_max") {
            air_op = op.substr(6);
        } else if (op == "exchange" || op == "store") {
            air_op = "xchg";
        } else if (op == "load") {
            air_op = "or";
        } else {
            fail(l, "built-in function '" + name + "' is not supported");
        }
        need(op == "load" ? 2 : 3);
        const LV p = eval(*call.kids[1]);
        if (p.k != LV::BufPtr || (p.as != 1 && p.as != 3)) fail(l, name + " needs a device / threadgroup atomic pointer");
        if (!is_num(p.t) || width(p.t) != 1 || (sk(p.t) != SK::Int && sk(p.t) != SK::UInt)) {
            fail(l, name + " on " + type_str(p.t) + " (atomic_int / atomic_uint only)");
        }
        const int vt = p.t;
        const uint32_t val = op == "load" ? c_i32(0) : convert(arg(1), vt, l).v;
        const std::string fn = std::string("air.atomic.") + (p.as == 3 ? "local." : "global.") + air_op +
                               (sk(vt) == SK::Int ? ".s.i32" : ".u.i32");
        const uint32_t r = i_call(fn, air_t(vt), {p.v, val, c_i32(0 /* relaxed */), c_i32(2 /* device */), c_bool(true)});
        if (op == "store") return {~0u, t_void()};
        return {r, vt};
    }
    if (name == "popcount" || name == "clz" || name == "ctz" || name == "reverse_bits") {
        // Integer bit counts, lane-wise, of the argument's type (air.popcount.i32 / air.clz.v2i32 ...).
        need(1);
        const RVal a = arg(0);
        if (!is_num(a.t) || (sk(a.t) != SK::Int && sk(a.t) != SK::UInt)) fail(l, name + " of " + type_str(a.t));
        return {i_call("air." + name + "." + suffix(a.t), air_t(a.t), {a.v}), a.t};
    }
    if (name == "threadgroup_barrier" || name == "simdgroup_barrier") {
        // threadgroup_barrier(mem_flags::mem_threadgroup [| ...]) -> air.wg.barrier(i32 flags, i32 1) as Apple's compiler
        // emits it (mem_device 1, mem_threadgroup 2, mem_texture 4; air_lower_builtins.cpp call_barrier).
        if (stage_ != ShaderStage::Compute) fail(l, name + " outside a kernel function");
        need(1);
        std::function<uint32_t(const Expr&)> flags = [&](const Expr& e) -> uint32_t {
            if (e.kind == Expr::Binary && e.name == "|") return flags(*e.kids[0]) | flags(*e.kids[1]);
            if (e.kind == Expr::Scoped) {
                static const std::pair<const char*, uint32_t> kFlags[] = {
                    {"mem_flags::mem_none", 0}, {"mem_flags::mem_device", 1}, {"mem_flags::mem_threadgroup", 2},
                    {"mem_flags::mem_texture", 4}};
                for (const auto& [n, v] : kFlags) {
                    if (e.name == n) return v;
                }
            }
            fail(e.loc, name + " takes mem_flags::mem_none / mem_device / mem_threadgroup / mem_texture");
        };
        const uint32_t fl = flags(*call.kids[1]);
        i_call(name == "threadgroup_barrier" ? "air.wg.barrier" : "air.simdgroup.barrier", a_void(),
               {c_i32(fl), c_i32(1)});
        return {~0u, t_void()};
    }
    // extract_bits(x, uint offset, uint bits) / insert_bits(base, insert, uint offset, uint bits) on 32-bit integer
    // scalars / vectors (Civilization VI 1.4.6's BC compression kernels), with shifts and masks: bits 0 extracts 0 and
    // inserts nothing, bits 32 the whole value. A signed extract sign-extends the field.
    if (name == "extract_bits" || name == "insert_bits") {
        const bool ins = name == "insert_bits";
        need(ins ? 4 : 3);
        RVal x = arg(0);
        if (!is_num(x.t) || (sk(x.t) != SK::Int && sk(x.t) != SK::UInt)) fail(l, name + " of " + type_str(x.t));
        const int t = x.t;
        const uint32_t n = width(t);
        const int u1 = t_scalar(SK::UInt), b1 = t_scalar(SK::Bool);
        const RVal off = convert(arg(ins ? 2 : 1), u1, l);
        const RVal cnt = convert(arg(ins ? 3 : 2), u1, l);
        auto uconst = [&](int64_t v) { return RVal{make_scalar_const(SK::UInt, CNum{static_cast<double>(v), v}), u1}; };
        auto vec = [&](RVal s) { return n > 1 ? splat(convert(s, t_scalar(sk(t)), l), n) : convert(s, t, l); };
        const RVal full = compare(">=", cnt, uconst(32), l);  // bits 32: (1 << 32) is not defined
        const RVal low = arith("-", arith("<<", uconst(1), cnt, l), uconst(1), l);
        const RVal mask = {i_select(full.v, uconst(0xFFFFFFFF).v, low.v, air_t(u1)), u1};
        if (ins) {
            const RVal y = convert(arg(1), t, l);
            const RVal field = arith("<<", mask, off, l);
            const RVal keep = arith("^", field, uconst(0xFFFFFFFF), l);
            const RVal shifted = arith("&", arith("<<", y, vec(off), l), vec(field), l);
            return arith("|", arith("&", x, vec(keep), l), shifted, l);
        }
        if (sk(t) == SK::UInt) return arith("&", arith(">>", x, vec(off), l), vec(mask), l);
        // Signed: the field shifted to the top, then arithmetically back down; bits 0 gives 0.
        const RVal up = arith("-", arith("-", uconst(32), off, l), cnt, l);
        const RVal down = arith("-", uconst(32), cnt, l);
        const RVal r = arith(">>", arith("<<", x, vec(up), l), vec(down), l);
        const RVal none = compare("==", cnt, uconst(0), l);
        RVal c = none;
        if (n > 1) c = splat(none, n);
        (void)b1;
        return {i_select(c.v, c_null(air_t(t)), r.v, air_t(t)), t};
    }
    // Functions written with the bits of a 32-bit float (a half goes through float): the classifications, frexp, ldexp
    // and copysign. Denormals count as zero, as the GPU treats them.
    const auto lanes = [&](SK s, uint32_t n) { return t_vec(s, n); };
    const auto uconst_n = [&](uint32_t v, uint32_t n) {
        const RVal c{c_i32(v), t_scalar(SK::UInt)};
        return n > 1 ? splat(c, n) : c;
    };
    const auto fconst_n = [&](double v, int t) {
        const RVal c{make_scalar_const(sk(t), CNum{v, static_cast<int64_t>(v)}), t_scalar(sk(t))};
        return width(t) > 1 ? splat(c, width(t)) : c;
    };
    const auto bits_of = [&](const RVal& f) {  // f: float or floatN
        const int ut = lanes(SK::UInt, width(f.t));
        return RVal{i_cast(11 /* bitcast */, f.v, air_t(ut)), ut};
    };
    const auto float_of = [&](const RVal& u) {
        const int ft = lanes(SK::Float, width(u.t));
        return RVal{i_cast(11 /* bitcast */, u.v, air_t(ft)), ft};
    };
    const auto pick = [&](const RVal& c, const RVal& a, const RVal& b) { return RVal{i_select(c.v, a.v, b.v, air_t(a.t)), a.t}; };
    if (name == "isnan" || name == "isinf" || name == "isfinite") {
        std::vector<RVal> a;
        const int t = float_args(1, a);
        const uint32_t n = width(t);
        const RVal mag = arith("&", bits_of(convert(a[0], lanes(SK::Float, n), l)), uconst_n(0x7FFFFFFFu, n), l);
        return compare(name == "isnan" ? ">" : name == "isinf" ? "==" : "<", mag, uconst_n(0x7F800000u, n), l);
    }
    if (name == "frexp") {  // x = m * 2^e with 0.5 <= |m| < 1; 0, infinity and NaN come back as they are, with e = 0
        need(2);
        const RVal x = arg(0);
        if (!is_num(x.t) || !is_float_sk(sk(x.t))) fail(l, "frexp of " + type_str(x.t));
        const uint32_t n = width(x.t);
        const RVal f = convert(x, lanes(SK::Float, n), l);
        const RVal b = bits_of(f);
        const RVal ex = arith("&", arith(">>", b, uconst_n(23, n), l), uconst_n(0xFF, n), l);
        const RVal normal = compare("<", arith("-", ex, uconst_n(1, n), l), uconst_n(0xFE, n), l);  // 1..254
        const RVal m = float_of(arith("|", arith("&", b, uconst_n(0x807FFFFFu, n), l), uconst_n(0x3F000000u, n), l));
        const RVal e = pick(normal, arith("-", ex, uconst_n(126, n), l), uconst_n(0, n));
        const LV out = eval(*call.kids[2]);
        if (!is_num(out.t) || width(out.t) != n) fail(l, "frexp: the exponent must be an int of the same width");
        write(out, convert(convert(e, lanes(SK::Int, n), l), out.t, l), l);
        return convert(pick(normal, m, f), x.t, l);
    }
    if (name == "ldexp") {  // in two steps, so that a scale past 2^127 does not overflow on the way
        need(2);
        const RVal x = arg(0), k0 = arg(1);
        if (!is_num(x.t) || !is_float_sk(sk(x.t)) || !is_num(k0.t)) fail(l, "ldexp of " + type_str(x.t));
        const uint32_t n = width(x.t);
        const int it = lanes(SK::Int, n);
        const auto ic = [&](int32_t v) { return convert(uconst_n(static_cast<uint32_t>(v), n), it, l); };
        const auto clampi = [&](const RVal& v, int32_t lo, int32_t hi) {
            const RVal low = pick(compare("<", v, ic(lo), l), ic(lo), v);
            return pick(compare(">", low, ic(hi), l), ic(hi), low);
        };
        const auto scale = [&](const RVal& e) {
            return float_of(convert(arith("<<", arith("+", clampi(e, -126, 127), ic(127), l), ic(23), l), lanes(SK::UInt, n), l));
        };
        const RVal k = clampi(convert(k0, it, l), -278, 278);
        const RVal half = arith(">>", k, ic(1), l);
        const RVal r = arith("*", arith("*", convert(x, lanes(SK::Float, n), l), scale(half), l), scale(arith("-", k, half, l)), l);
        return convert(r, x.t, l);
    }
    if (name == "copysign") {
        std::vector<RVal> a;
        const int t = float_args(2, a);
        const uint32_t n = width(t);
        const int ft = lanes(SK::Float, n);
        const RVal mag = arith("&", bits_of(convert(a[0], ft, l)), uconst_n(0x7FFFFFFFu, n), l);
        const RVal sgn = arith("&", bits_of(convert(a[1], ft, l)), uconst_n(0x80000000u, n), l);
        return convert(float_of(arith("|", mag, sgn, l)), t, l);
    }
    if (name == "modf") {
        need(2);
        const RVal x = arg(0);
        if (!is_num(x.t) || !is_float_sk(sk(x.t))) fail(l, "modf of " + type_str(x.t));
        const RVal whole = math("trunc", {x}, x.t);
        write(eval(*call.kids[2]), whole, l);
        return arith("-", x, whole, l);
    }
    if (name == "length_squared" || name == "distance_squared") {
        std::vector<RVal> a;
        const int t = float_args(name == "distance_squared" ? 2 : 1, a);
        const RVal v = a.size() == 2 ? arith("-", a[0], a[1], l) : a[0];
        const int st = t_scalar(sk(t));
        return width(t) > 1 ? RVal{i_call("air.dot." + suffix(t), air_t(st), {v.v, v.v}), st} : arith("*", v, v, l);
    }
    if (name == "faceforward") {  // faceforward(n, i, nref): n, turned to the side i comes from
        std::vector<RVal> a;
        const int t = float_args(3, a);
        const int st = t_scalar(sk(t));
        const RVal d = width(t) > 1 ? RVal{i_call("air.dot." + suffix(t), air_t(st), {a[1].v, a[2].v}), st} : arith("*", a[1], a[2], l);
        RVal c = compare("<", d, fconst_n(0.0, st), l);
        if (width(t) > 1) c = splat(c, width(t));
        return pick(c, a[0], arith("-", fconst_n(0.0, t), a[0], l));
    }
    if (name == "refract") {  // refract(i, n, eta), eta a scalar
        need(3);
        RVal i = arg(0), nn = arg(1), eta = arg(2);
        if (!is_num(i.t) || !is_float_sk(sk(i.t)) || width(i.t) < 2) fail(l, "refract of " + type_str(i.t));
        const int t = i.t, st = t_scalar(sk(t));
        nn = convert(nn, t, l);
        eta = convert(eta, st, l);
        const RVal d{i_call("air.dot." + suffix(t), air_t(st), {nn.v, i.v}), st};
        const RVal one = fconst_n(1.0, st);
        const RVal k = arith("-", one, arith("*", arith("*", eta, eta, l), arith("-", one, arith("*", d, d, l), l), l), l);
        const RVal root = math("sqrt", {math("fmax", {k, fconst_n(0.0, st)}, st)}, st);
        const RVal r = arith("-", arith("*", i, eta, l), arith("*", nn, arith("+", arith("*", eta, d, l), root, l), l), l);
        return pick(splat(compare("<", k, fconst_n(0.0, st), l), width(t)), fconst_n(0.0, t), r);
    }
    if (name == "sinpi" || name == "cospi" || name == "tanpi") {
        std::vector<RVal> a;
        const int t = float_args(1, a);
        return math(name.substr(0, 3), {arith("*", a[0], fconst_n(3.14159265358979323846, t), l)}, t);
    }
    if (name == "asinh" || name == "acosh" || name == "atanh") {
        std::vector<RVal> a;
        const int t = float_args(1, a);
        const RVal x = a[0], one = fconst_n(1.0, t);
        if (name == "atanh") {
            return arith("*", fconst_n(0.5, t), math("log", {arith("/", arith("+", one, x, l), arith("-", one, x, l), l)}, t), l);
        }
        const RVal sq = arith("*", x, x, l);
        if (name == "acosh") {
            return math("log", {arith("+", x, math("sqrt", {arith("-", sq, one, l)}, t), l)}, t);
        }
        const RVal ax = math("fabs", {x}, t);
        return arith("*", math("sign", {x}, t),
                     math("log", {arith("+", ax, math("sqrt", {arith("+", sq, one, l)}, t), l)}, t), l);
    }
    if (name == "fdim") {
        std::vector<RVal> a;
        const int t = float_args(2, a);
        return math("fmax", {arith("-", a[0], a[1], l), fconst_n(0.0, t)}, t);
    }
    if (name == "fmin3" || name == "fmax3" || name == "fmedian3" || name == "min3" || name == "max3" || name == "median3") {
        need(3);
        std::vector<RVal> a;
        int t = -1;
        for (size_t k = 0; k < 3; ++k) {
            a.push_back(arg(k));
            t = t < 0 ? a.back().t : common_type(t, a.back().t, l, false);
        }
        for (auto& x : a) x = convert(x, t, l);
        const auto two = [&](bool mn, const RVal& x, const RVal& y) -> RVal {
            if (is_float_sk(sk(t))) return math(mn ? "fmin" : "fmax", {x, y}, t);
            return pick(compare(mn ? "<" : ">", x, y, l), x, y);
        };
        if (name.find("min3") != std::string::npos) return two(true, two(true, a[0], a[1]), a[2]);
        if (name.find("max3") != std::string::npos) return two(false, two(false, a[0], a[1]), a[2]);
        return two(false, two(true, a[0], a[1]), two(true, two(false, a[0], a[1]), a[2]));
    }
    if (name == "as_type" || name == "mad" || name == "fast" || name == "precise") {
        fail(l, "built-in function '" + name + "' is not supported");
    }
    handled = false;
    return {};
}

// Texture member functions: sample / sample_compare / gather / gather_compare / read / write and the size queries.
RVal Compiler::texture_call(const LV& tex, const std::string& method, const Expr& call, SrcLoc l) {
    const MType tt = ty(tex.t);
    std::vector<const Expr*> args;
    for (size_t k = 1; k < call.kids.size(); ++k) args.push_back(call.kids[k].get());
    // Options: level(x), bias(x), gradient2d(dx, dy), gradient3d(dx, dy), min_lod_clamp(x); an int2 / int3 offset.
    enum class Lod { Implicit, Level, Bias, Grad } lod = Lod::Implicit;
    RVal lod_v{}, grad_x{}, grad_y{}, offset{};
    bool has_offset = false;
    const Expr* component = nullptr;
    std::vector<const Expr*> plain;
    for (const Expr* e : args) {
        if (e->kind == Expr::Call && e->kids[0]->kind == Expr::Ident) {
            const std::string& on = e->kids[0]->name;
            if (on == "level" || on == "bias" || on == "min_lod_clamp") {
                if (e->kids.size() != 2) fail(e->loc, on + "() takes one argument");
                if (on == "min_lod_clamp") fail(e->loc, "min_lod_clamp is not supported");
                if (lod != Lod::Implicit) fail(e->loc, "two level-of-detail options");
                lod = on == "level" ? Lod::Level : Lod::Bias;
                lod_v = convert(rv(*e->kids[1]), t_scalar(SK::Float), e->loc);
                continue;
            }
            if (on == "gradient2d" || on == "gradient3d" || on == "gradientcube") {
                if (e->kids.size() != 3) fail(e->loc, on + "() takes two arguments");
                if (lod != Lod::Implicit) fail(e->loc, "two level-of-detail options");
                lod = Lod::Grad;
                const int gt = t_vec(SK::Float, on == "gradient2d" ? 2 : 3);
                grad_x = convert(rv(*e->kids[1]), gt, e->loc);
                grad_y = convert(rv(*e->kids[2]), gt, e->loc);
                continue;
            }
        }
        if (e->kind == Expr::Scoped && e->name.rfind("component::", 0) == 0) {
            component = e;
            continue;
        }
        plain.push_back(e);
    }
    const bool depth = tt.tex == TexKind::Depth2D || tt.tex == TexKind::Depth2DArray || tt.tex == TexKind::DepthCube;
    const bool cube = tt.tex == TexKind::Cube || tt.tex == TexKind::CubeArray || tt.tex == TexKind::DepthCube;
    const bool arrayed = tt.tex == TexKind::T2DArray || tt.tex == TexKind::Depth2DArray || tt.tex == TexKind::CubeArray;
    // The 2D forms of a depth texture's sample / gather / read: the same call on the colour view of the texture (every
    // depth texture has one, with the depth in the red channel).
    const bool flat = tt.tex == TexKind::T2D || tt.tex == TexKind::T2DArray || tt.tex == TexKind::Depth2D ||
                      tt.tex == TexKind::Depth2DArray;
    const int f1 = t_scalar(SK::Float), u1 = t_scalar(SK::UInt);
    auto coord_t = [&]() -> int {
        switch (tt.tex) {
            case TexKind::T3D:
            case TexKind::Cube:
            case TexKind::CubeArray:
            case TexKind::DepthCube: return t_vec(SK::Float, 3);
            default: return t_vec(SK::Float, 2);
        }
    };
    const int off_t = t_vec(SK::Int, tt.tex == TexKind::T3D ? 3 : 2);
    // A trailing integer vector of the offset's width is the offset. read() and write() take no offset: their
    // trailing argument is the lod (until 2026-12-09 write(color, coord, lod) took it for an offset and failed).
    if (!plain.empty() && method != "read" && method != "write") {
        const Expr* last = plain.back();
        const size_t first_opt = method == "sample_compare" || method == "gather_compare" ? 3u + (arrayed ? 1u : 0u) : 2u + (arrayed ? 1u : 0u);
        if (plain.size() > first_opt) {
            offset = convert(rv(*last), off_t, last->loc);
            has_offset = true;
            plain.pop_back();
        }
    }
    const std::string elem_sfx = tt.s == SK::Half ? "v4f16" : tt.s == SK::Int ? "s.v4i32" : tt.s == SK::UInt ? "u.v4i32" : "v4f32";
    const int ret4 = t_vec(tt.s, 4);
    const uint32_t zero_off = c_null(air_t(off_t));
    auto sampler_arg = [&](const Expr* e) -> uint32_t {
        const LV s = eval(*e);
        if (s.k != LV::Smp) fail(e->loc, "expected a sampler");
        return s.v;
    };
    if (method == "sample") {
        // sample() of a depth texture returns the depth alone: the red channel of the colour sample.
        auto result = [&](uint32_t v) -> RVal {
            if (!depth) return {v, ret4};
            return {i_extract(v, c_i32(0), a_scalar(tt.s)), t_scalar(tt.s)};
        };
        if (tt.s != SK::Float && tt.s != SK::Half) fail(l, "sample() on an integer texture is not supported");
        const size_t want = arrayed ? 3u : 2u;
        if (plain.size() != want) fail(l, "sample() takes a sampler, the coordinate" + std::string(arrayed ? ", the array index" : "") + " and options");
        const uint32_t smp = sampler_arg(plain[0]);
        const RVal coord = convert(rv(*plain[1]), coord_t(), plain[1]->loc);
        std::vector<uint32_t> av{tex.v, smp, coord.v};
        if (arrayed) av.push_back(convert(rv(*plain[2]), u1, plain[2]->loc).v);
        if (cube && has_offset) fail(l, "an offset on a cube texture");
        const uint32_t off = has_offset ? offset.v : zero_off;
        std::string fn;
        switch (tt.tex) {
            case TexKind::T2D:
            case TexKind::Depth2D: fn = "air.sample_texture_2d"; break;
            case TexKind::T2DArray:
            case TexKind::Depth2DArray: fn = "air.sample_texture_2d_array"; break;
            case TexKind::T3D: fn = "air.sample_texture_3d"; break;
            case TexKind::Cube:
            case TexKind::DepthCube: fn = "air.sample_texture_cube"; break;
            case TexKind::CubeArray: fn = "air.sample_texture_cube_array"; break;
            default: fail(l, "sample() on this texture type is not supported");
        }
        if (lod == Lod::Grad) {
            if (width(grad_x.t) != width(coord.t)) fail(l, "gradient width does not match the coordinate");
            if (cube) {
                // (tex, smp, float3, [layer,] dPdx, dPdy, float min_lod, i32)
                av.insert(av.end(), {grad_x.v, grad_y.v, c_f32(0.0), c_i32(0)});
                return result(i_call(fn + "_grad." + elem_sfx, air_t(ret4), av));
            }
            // (.., dPdx, dPdy, float min_lod, i1, offset, i32)
            av.insert(av.end(), {grad_x.v, grad_y.v, c_f32(0.0), c_bool(has_offset), off, c_i32(0)});
            return result(i_call(fn + "_grad." + elem_sfx, air_t(ret4), av));
        }
        const bool is_level = lod == Lod::Level;
        const uint32_t val = lod == Lod::Implicit ? c_f32(0.0) : lod_v.v;
        if (cube) {
            // (tex, smp, float3, [uint layer,] i1 is_level, float, float min_lod, i32)
            av.insert(av.end(), {c_bool(is_level), val, c_f32(0.0), c_i32(0)});
        } else {
            // (tex, smp, coord, [layer,] i1, offset, i1 is_level, float, float min_lod, i32)
            av.insert(av.end(), {c_bool(has_offset), off, c_bool(is_level), val, c_f32(0.0), c_i32(0)});
        }
        if (stage_ != ShaderStage::Fragment && lod == Lod::Implicit) {
            fail(l, "sample() without level() outside a fragment function");
        }
        return result(i_call(fn + "." + elem_sfx, air_t(ret4), av));
    }
    if (method == "sample_compare") {
        if (!depth) fail(l, "sample_compare() on a non-depth texture");
        const size_t want = arrayed ? 4u : 3u;
        if (plain.size() != want) fail(l, "sample_compare() takes a sampler, the coordinate, the reference and options");
        if (lod == Lod::Bias || lod == Lod::Grad) fail(l, "sample_compare() with bias / gradient is not supported");
        if (has_offset && tt.tex == TexKind::DepthCube) fail(l, "an offset on a cube texture");
        const uint32_t smp = sampler_arg(plain[0]);
        const RVal coord = convert(rv(*plain[1]), coord_t(), plain[1]->loc);
        const uint32_t layer = arrayed ? convert(rv(*plain[2]), u1, plain[2]->loc).v : ~0u;
        const RVal ref = convert(rv(*plain[arrayed ? 3 : 2]), f1, plain[arrayed ? 3 : 2]->loc);
        const uint32_t lvl = lod == Lod::Level ? lod_v.v : c_f32(0.0);
        if (lod == Lod::Implicit && !warned_compare_level_) {
            // The lowering samples depth comparisons at an explicit level (shadow maps have one level).
            warned_compare_level_ = true;
            MLR_LOGI("MSL", "%s: sample_compare without level() compiled as level(0)", fn_name_.c_str());
        }
        const int rt = f1;
        if (tt.tex == TexKind::DepthCube) {
            // (tex, smp, i32 1, float3 dir, float ref, i1 is_level, float level, i32)
            return {i_call("air.sample_compare_depth_cube.f32", air_t(rt),
                           {tex.v, smp, c_i32(1), coord.v, ref.v, c_bool(true), lvl, c_i32(0)}),
                    rt};
        }
        // (tex, smp, float2, [uint layer,] float ref, i1, int2 offset, i1 is_level, float level, float min_lod, i32)
        std::vector<uint32_t> av{tex.v, smp, coord.v};
        if (arrayed) av.push_back(layer);
        av.insert(av.end(), {ref.v, c_bool(has_offset), has_offset ? offset.v : zero_off, c_bool(true), lvl,
                             c_f32(0.0), c_i32(0)});
        return {i_call(std::string(arrayed ? "air.sample_compare_depth_2d_array" : "air.sample_compare_depth_2d") +
                           ".f32",
                       air_t(rt), av),
                rt};
    }
    if (method == "gather") {
        if (!flat) fail(l, "gather() on this texture type is not supported");
        if (depth && component != nullptr) fail(l, "gather() of a depth texture takes no component");
        if (lod != Lod::Implicit) fail(l, "gather() takes no level-of-detail option");
        const size_t want = arrayed ? 3u : 2u;
        if (plain.size() != want) fail(l, "gather() takes a sampler, the coordinate, [an offset, a component]");
        const uint32_t smp = sampler_arg(plain[0]);
        const RVal coord = convert(rv(*plain[1]), coord_t(), plain[1]->loc);
        uint32_t comp = 0;
        if (component != nullptr) {
            const std::string c = component->name.substr(11);
            comp = c == "x" ? 0u : c == "y" ? 1u : c == "z" ? 2u : c == "w" ? 3u : 4u;
            if (comp > 3) fail(component->loc, "unknown component '" + component->name + "'");
        }
        std::vector<uint32_t> av{tex.v, smp, coord.v};
        if (arrayed) av.push_back(convert(rv(*plain[2]), u1, plain[2]->loc).v);
        // (tex, smp, float2, [layer,] i1, int2 offset, i32 component, i32)
        av.insert(av.end(), {c_bool(has_offset), has_offset ? offset.v : zero_off, c_i32(comp), c_i32(0)});
        return {i_call(std::string(arrayed ? "air.gather_texture_2d_array." : "air.gather_texture_2d.") + elem_sfx,
                       air_t(ret4), av),
                ret4};
    }
    // gather_compare(sampler, coord, [layer,] reference, int2 offset = 0): the four texels' comparison results
    // (Civilization VI 1.4.6: HLSL's gather4_c / gather4_po_c, the shadow filter of its model and effect shaders).
    if (method == "gather_compare") {
        if (tt.tex != TexKind::Depth2D && tt.tex != TexKind::Depth2DArray) {
            fail(l, "gather_compare() on this texture type is not supported");
        }
        if (lod != Lod::Implicit || component != nullptr) fail(l, "gather_compare() takes no options but an offset");
        const size_t want = arrayed ? 4u : 3u;
        if (plain.size() != want) fail(l, "gather_compare() takes a sampler, the coordinate, the reference, [an offset]");
        const uint32_t smp = sampler_arg(plain[0]);
        const RVal coord = convert(rv(*plain[1]), coord_t(), plain[1]->loc);
        // (tex, smp, float2, [uint layer,] float ref, i1, int2 offset, i32)
        std::vector<uint32_t> av{tex.v, smp, coord.v};
        if (arrayed) av.push_back(convert(rv(*plain[2]), u1, plain[2]->loc).v);
        av.push_back(convert(rv(*plain[want - 1]), f1, plain[want - 1]->loc).v);
        av.insert(av.end(), {c_bool(has_offset), has_offset ? offset.v : zero_off, c_i32(0)});
        return {i_call(arrayed ? "air.gather_compare_depth_2d_array.f32" : "air.gather_compare_depth_2d.f32", air_t(ret4), av),
                ret4};
    }
    if (method == "read") {
        if (lod != Lod::Implicit || component != nullptr) fail(l, "read() takes no options");
        if (tt.tex == TexKind::T2DMS || tt.tex == TexKind::T2DMSArray) {
            // (tex, uint2, [uint layer,] uint sample, i32 access)
            const bool ms_arr = tt.tex == TexKind::T2DMSArray;
            if (plain.size() != (ms_arr ? 3u : 2u)) fail(l, "read() of a multisampled texture takes the coordinate, [layer,] the sample");
            const RVal coord = convert(rv(*plain[0]), t_vec(SK::UInt, 2), plain[0]->loc);
            std::vector<uint32_t> av{tex.v, coord.v};
            if (ms_arr) av.push_back(convert(rv(*plain[1]), u1, plain[1]->loc).v);
            av.push_back(convert(rv(*plain[ms_arr ? 2 : 1]), u1, plain[ms_arr ? 2 : 1]->loc).v);
            av.push_back(c_i32(0));
            return {i_call(std::string(ms_arr ? "air.read_texture_2d_ms_array." : "air.read_texture_2d_ms.") + elem_sfx,
                           air_t(ret4), av),
                    ret4};
        }
        if (!flat && tt.tex != TexKind::T3D) {
            fail(l, "read() on this texture type is not supported");
        }
        const size_t base_n = arrayed ? 2u : 1u;
        if (plain.size() != base_n && plain.size() != base_n + 1) fail(l, "read() takes the coordinate, [layer,] [lod]");
        const RVal coord = convert(rv(*plain[0]), t_vec(SK::UInt, tt.tex == TexKind::T3D ? 3 : 2), plain[0]->loc);
        std::vector<uint32_t> av{tex.v, coord.v};
        if (arrayed) av.push_back(convert(rv(*plain[1]), u1, plain[1]->loc).v);
        const uint32_t lodv = plain.size() > base_n ? convert(rv(*plain[base_n]), u1, plain[base_n]->loc).v : c_i32(0);
        // (tex, uint2, [layer,] uint lod, i32 access) -- access 0: a sampled texture, not read_write
        av.insert(av.end(), {lodv, c_i32(0)});
        const char* fn = tt.tex == TexKind::T3D ? "air.read_texture_3d." : arrayed ? "air.read_texture_2d_array." : "air.read_texture_2d.";
        const uint32_t texel = i_call(fn + elem_sfx, air_t(ret4), av);
        if (depth) return {i_extract(texel, c_i32(0), a_scalar(tt.s)), t_scalar(tt.s)};
        return {texel, ret4};
    }
    if (method == "write") {
        if (lod != Lod::Implicit || component != nullptr || has_offset) fail(l, "write() takes no options");
        if (tt.tex != TexKind::T2D && tt.tex != TexKind::T2DArray && tt.tex != TexKind::T3D) {
            fail(l, "write() on this texture type is not supported");
        }
        // Fragment / vertex functions may write textures too (Vulkan: fragmentStoresAndAtomics /
        // vertexPipelineStoresAndAtomics, enabled where the device has them).
        const size_t base_n = arrayed ? 3u : 2u;
        if (plain.size() != base_n && plain.size() != base_n + 1) fail(l, "write() takes the value, the coordinate, [layer,] [lod]");
        const RVal color = convert(rv(*plain[0]), ret4, plain[0]->loc);
        const RVal coord = convert(rv(*plain[1]), t_vec(SK::UInt, tt.tex == TexKind::T3D ? 3 : 2), plain[1]->loc);
        std::vector<uint32_t> av{tex.v, coord.v};
        if (arrayed) av.push_back(convert(rv(*plain[2]), u1, plain[2]->loc).v);
        const uint32_t lodv = plain.size() > base_n ? convert(rv(*plain[base_n]), u1, plain[base_n]->loc).v : c_i32(0);
        // (tex, uint2 / uint3, [layer,] color, uint lod, i32 access) -- access 1: write
        av.insert(av.end(), {color.v, lodv, c_i32(1)});
        const char* fn = tt.tex == TexKind::T3D ? "air.write_texture_3d." : arrayed ? "air.write_texture_2d_array." : "air.write_texture_2d.";
        i_call(fn + elem_sfx, a_void(), av);
        return {~0u, t_void()};
    }
    // Size queries (Civilization VI 1.4.6's mip generation: `U0_u0.get_width(0)`, `get_num_mip_levels()`):
    // get_width / get_height [/ get_depth] (uint lod = 0), get_array_size(), get_num_mip_levels() -> uint.
    if (method == "get_width" || method == "get_height" || method == "get_depth" || method == "get_array_size" ||
        method == "get_num_mip_levels") {
        if (lod != Lod::Implicit || component != nullptr || has_offset) fail(l, method + "() takes no options");
        const bool t3d = tt.tex == TexKind::T3D;
        if (!t3d && !flat && !cube) fail(l, method + "() on this texture type is not supported");
        if (method == "get_depth" && !t3d) fail(l, "get_depth() of a texture that is not 3D");
        if (method == "get_array_size" && !arrayed) fail(l, "get_array_size() of a texture that is not an array");
        const bool takes_lod = method == "get_width" || method == "get_height" || method == "get_depth";
        if (plain.size() > (takes_lod ? 1u : 0u)) fail(l, method + "() takes " + (takes_lod ? "at most a lod" : "no arguments"));
        const std::string fn = "air." + method + (t3d ? "_texture_3d" : cube ? "_texture_cube" : "_texture_2d") +
                               (method == "get_array_size" ? "_array" : "");
        std::vector<uint32_t> av{tex.v};
        if (takes_lod) av.push_back(plain.empty() ? c_i32(0) : convert(rv(*plain[0]), u1, plain[0]->loc).v);
        return {i_call(fn, air_t(u1), av), u1};
    }
    fail(l, "texture member function '" + method + "' is not supported");
}

// A call of a helper function (no vertex / fragment / kernel qualifier): its body is inlined. Parameters are copies
// (references and pointers are not supported); template type parameters are deduced from the arguments.
// Template parameters of `f` deduced from the argument types: a parameter written `T` takes the argument's type, one
// written `vec<T, N>` takes the argument's scalar type for T and its lane count for N (a scalar argument: N = 1).
// False (with `why`) when a parameter cannot be deduced or two arguments disagree.
bool Compiler::deduce_template(const FunctionDecl& f, const std::vector<RVal>& args, std::map<std::string, int>& types,
                               std::map<std::string, int>& values, std::string& why) {
    auto is_tp = [&](const std::string& n) { return std::find(f.tparams.begin(), f.tparams.end(), n) != f.tparams.end(); };
    auto is_vp = [&](const std::string& n) { return std::find(f.vparams.begin(), f.vparams.end(), n) != f.vparams.end(); };
    auto bind = [&](std::map<std::string, int>& m, const std::string& n, int v) {
        auto [it, fresh] = m.emplace(n, v);
        if (!fresh && it->second != v) {
            why = "the arguments give template parameter '" + n + "' two different values";
            return false;
        }
        return true;
    };
    for (size_t i = 0; i < f.params.size() && i < args.size(); ++i) {
        const TypeRef& pt = f.params[i].type;
        if (pt.is_ref || pt.is_ptr) continue;
        const int at = args[i].t;
        if (pt.targs.empty() && is_tp(pt.name)) {
            if (!bind(types, pt.name, at)) return false;
        } else if (!pt.targs.empty() && is_tp(pt.targs[0]) && at >= 0 && ty(at).k == MType::Texture) {
            // texture2d<T, a> (a texture-wrapper method's object): T is the texture's sample type.
            if (!bind(types, pt.targs[0], t_scalar(ty(at).s))) return false;
        } else if (pt.name == "vec" && pt.targs.size() == 2 && is_num(at)) {
            if (is_tp(pt.targs[0]) && !bind(types, pt.targs[0], t_scalar(sk(at)))) return false;
            if (is_vp(pt.targs[1]) && !bind(values, pt.targs[1], static_cast<int>(width(at)))) return false;
        }
    }
    for (const std::string& tp : f.tparams) {
        if (!types.count(tp)) {
            why = "cannot deduce template parameter '" + tp + "' of '" + f.name + "'";
            return false;
        }
    }
    for (const std::string& vp : f.vparams) {
        if (!values.count(vp)) {
            why = "cannot deduce template parameter '" + vp + "' of '" + f.name + "'";
            return false;
        }
    }
    return true;
}

// The helper a call names. Several helpers may share the name (HLSLcc writes a scalar function next to a template
// over vec<T, N>): the one whose parameters take the argument types exactly wins, else the first template that
// deduces, else the first with that many parameters (its conversions apply, as before overloads were looked at).
const FunctionDecl* Compiler::pick_helper(const std::string& n, const std::vector<RVal>& args) {
    const FunctionDecl* first = nullptr;
    const FunctionDecl* templ = nullptr;
    for (const auto& f : prog_.functions) {
        if (f.name != n || !f.qualifier.empty() || !f.body || f.params.size() != args.size()) continue;
        if (!first) first = &f;
        if (!f.tparams.empty() || !f.vparams.empty()) {
            std::map<std::string, int> ty, va;
            std::string why;
            if (!templ && deduce_template(f, args, ty, va, why)) templ = &f;
            continue;
        }
        bool exact = true;
        for (size_t i = 0; i < args.size() && exact; ++i) {
            const TypeRef& pt = f.params[i].type;
            if (pt.is_ref || pt.is_ptr) {
                exact = false;
                break;
            }
            exact = resolve_type(pt) == args[i].t;
        }
        if (exact) return &f;
    }
    return templ ? templ : first;
}

RVal Compiler::inline_call(const FunctionDecl& f, const Expr& call, const std::vector<RVal>& args,
                           const std::vector<LV>& lvs) {
    const SrcLoc l = call.loc;
    if (inline_.size() >= 16) fail(l, "helper calls nested too deeply ('" + f.name + "': recursion?)");
    if (args.size() != f.params.size()) {
        fail(l, "'" + f.name + "' takes " + std::to_string(f.params.size()) + " argument(s)");
    }
    const auto saved_alias = type_alias_;
    const auto saved_values = value_alias_;
    if (!f.tparams.empty() || !f.vparams.empty()) {
        std::map<std::string, int> types, values;
        std::string why;
        if (!deduce_template(f, args, types, values, why)) fail(l, why);
        for (const auto& [n, t] : types) type_alias_[n] = t;
        for (const auto& [n, v] : values) value_alias_[n] = v;
    }
    // Arguments of value parameters that were not read yet (a struct in a buffer, a [[stage_in]] struct): read
    // here, while the caller's names are still in scope.
    std::vector<RVal> vals = args;
    for (size_t i = 0; i < f.params.size() && i < vals.size() && i < lvs.size(); ++i) {
        if (vals[i].v != ~0u) continue;
        const MType::K k = ty(resolve_type(f.params[i].type)).k;
        if (k != MType::BufRef && k != MType::BufPtr && k != MType::Texture && k != MType::Sampler) {
            vals[i] = read(lvs[i], call.kids[i + 1]->loc);
        }
    }
    auto saved_scopes = std::move(scopes_);
    auto saved_loops = std::move(loops_);
    scopes_.clear();
    loops_.clear();
    scopes_.emplace_back();
    for (const std::string& vp : f.vparams) {  // N reads as an int constant in the body
        Sym s;
        s.k = Sym::Value;
        s.t = t_scalar(SK::Int);
        s.v = c_i32(static_cast<uint32_t>(value_alias_[vp]));
        declare(f.loc, vp, s);
    }
    const int saved_ret = ret_t_;
    ret_t_ = resolve_type(f.ret);
    if (ty(ret_t_).k != MType::Void && !is_num(ret_t_) && ty(ret_t_).k != MType::Struct) {
        fail(f.ret.loc, "helper functions returning " + type_str(ret_t_) + " are not supported");
    }
    for (size_t i = 0; i < f.params.size(); ++i) {
        const Param& p = f.params[i];
        // Attributes on a helper's parameters (HLSLcc copies the entry point's `[[buffer(0)]]` etc. onto the vertex
        // function its hull kernel calls) bind nothing: the argument is what the parameter names.
        const SrcLoc al = call.kids[i + 1]->loc;
        const int pt = resolve_type(p.type);
        const MType pm = ty(pt);
        if (pm.k == MType::BufRef || pm.k == MType::BufPtr || pm.k == MType::Texture || pm.k == MType::Sampler) {
            // Bound to what the argument denotes: a buffer / threadgroup reference or pointer, a texture, a sampler.
            const LV& a = lvs[i];
            Sym s;
            bool ok = false;
            if (pm.k == MType::BufRef) {
                ok = a.k == LV::Mem && a.swz.empty() && a.t == pm.elem && a.as == pm.as;
                s.k = Sym::Buffer;
            } else if (pm.k == MType::BufPtr) {
                ok = a.k == LV::BufPtr && a.t == pm.elem && a.as == pm.as;
                s.k = Sym::BufPtr;
            } else if (pm.k == MType::Texture) {
                ok = a.k == LV::Tex && a.t == pt;
                s.k = Sym::Tex;
            } else {
                ok = a.k == LV::Smp;
                s.k = Sym::Smp;
            }
            if (!ok) fail(al, "cannot pass this argument as " + type_str(pt) + " ('" + p.name + "' of '" + f.name + "')");
            s.t = a.t;
            s.v = a.v;
            s.as = a.as;
            declare(p.loc, p.name, s);
            continue;
        }
        const RVal av = vals[i];
        if (av.v == ~0u) fail(al, "cannot pass this argument as " + type_str(pt));
        Sym s;
        s.k = Sym::Var;
        s.t = pt;
        s.v = alloca_of(pt);
        if (is_num(pt)) {
            i_store(s.v, convert(av, pt, al).v);
        } else if (ty(pt).k == MType::Struct && av.t == pt) {
            i_store(s.v, av.v);
        } else {
            fail(call.kids[i + 1]->loc, "cannot pass " + type_str(args[i].t) + " as " + type_str(pt));
        }
        declare(p.loc, p.name, s);
    }
    InlineFrame fr;
    fr.exit = new_block();
    if (ty(ret_t_).k != MType::Void) fr.result = alloca_of(ret_t_);
    inline_.push_back(fr);
    stmt(*f.body);
    inline_.pop_back();
    if (!blocks_[cur_].term) {
        if (ty(ret_t_).k != MType::Void) {
            // An error only when control can get here (finish_blocks): after a switch whose every label returns, or
            // an if / else that returns on both sides, the block that follows is one nothing branches to.
            blocks_[cur_].falls_off = true;
            blocks_[cur_].falls_loc = f.body->loc;
            blocks_[cur_].falls_name = f.name;
        }
        br(fr.exit);
    }
    enter(fr.exit);
    RVal r{~0u, t_void()};
    if (fr.result != ~0u) {
        LV res;
        res.k = LV::Mem;
        res.t = ret_t_;
        res.v = fr.result;
        r = read(res, l);
    }
    ret_t_ = saved_ret;
    scopes_ = std::move(saved_scopes);
    loops_ = std::move(saved_loops);
    type_alias_ = saved_alias;
    value_alias_ = saved_values;
    return r;
}

// `x.m(args)` on a variable declared as a texture-wrapper struct template (Program::wrappers): the method inlined
// with the texture as its first parameter.
RVal Compiler::wrapper_call(const LV& self, const std::string& method, const Expr& call) {
    const TextureWrapperDecl& w = prog_.wrappers[static_cast<size_t>(self.wrap)];
    std::vector<RVal> args;
    std::vector<LV> lvs;
    LV tex = self;
    tex.wrap = -1;
    args.push_back({~0u, tex.t});
    lvs.push_back(tex);
    // inline_call reads the location of argument i from call.kids[i + 1]: a stand-in call with the object first.
    Expr shape;
    shape.kind = Expr::Call;
    shape.loc = call.loc;
    for (size_t k = 0; k < 2; ++k) {
        auto p = std::make_unique<Expr>();
        p->kind = Expr::Ident;
        p->loc = call.kids[0]->loc;
        shape.kids.push_back(std::move(p));
    }
    for (size_t k = 1; k < call.kids.size(); ++k) {
        if (call.kids[k]->kind == Expr::InitList) fail(call.kids[k]->loc, "{ ... } as a function argument");
        LV a = eval(*call.kids[k]);
        const bool lazy = a.k == LV::Tex || a.k == LV::Smp || a.k == LV::BufPtr || a.k == LV::StageIn ||
                          (a.k == LV::Mem && a.swz.empty() && !is_num(a.t) && a.as != 0);
        args.push_back(lazy ? RVal{~0u, a.t} : read(a, call.kids[k]->loc));
        lvs.push_back(std::move(a));
        auto p = std::make_unique<Expr>();
        p->kind = Expr::Ident;
        p->loc = call.kids[k]->loc;
        shape.kids.push_back(std::move(p));
    }
    for (const auto& f : w.methods) {
        if (f.name == method && f.params.size() == args.size()) return inline_call(f, shape, args, lvs);
    }
    fail(call.loc, w.name + " has no method '" + method + "' taking " + std::to_string(args.size() - 1) + " argument(s)");
}

LV Compiler::eval(const Expr& e) {
    cur_loc_ = e.loc;
    LV r;
    switch (e.kind) {
        case Expr::IntLit: {
            const SK s = e.is_unsigned ? SK::UInt : SK::Int;
            r.t = t_scalar(s);
            r.v = c_i32(static_cast<uint32_t>(e.int_value));
            return r;
        }
        case Expr::FloatLit: {
            const SK s = e.float_suffix == 'h' ? SK::Half : SK::Float;
            r.t = t_scalar(s);
            r.v = s == SK::Half ? c_f16(e.float_value) : c_f32(e.float_value);
            return r;
        }
        case Expr::BoolLit:
            r.t = t_scalar(SK::Bool);
            r.v = c_bool(e.int_value != 0);
            return r;
        case Expr::Ident: {
            const Sym* s = lookup(e.name);
            if (s == nullptr) {
                StdConst kind{};
                double v = 0;
                if (!std_constant(e.name, kind, v)) fail(e.loc, "unknown identifier '" + e.name + "'");
                const SK k = kind == StdConst::F32 ? SK::Float : kind == StdConst::F16 ? SK::Half
                             : kind == StdConst::U32 ? SK::UInt : SK::Int;
                r.t = t_scalar(k);
                r.v = k == SK::Float  ? c_f32(v)
                      : k == SK::Half ? c_f16(v)
                                      : c_i32(static_cast<uint32_t>(static_cast<int64_t>(v)));
                return r;
            }
            switch (s->k) {
                case Sym::Var:
                    if (const_only_) fail(e.loc, "not a constant expression");
                    r.k = LV::Mem;
                    r.t = s->t;
                    r.v = s->v;
                    r.as = s->as;  // 0, or 3 for a threadgroup variable
                    return r;
                case Sym::Value:
                    r.t = s->t;
                    r.v = s->v;
                    return r;
                case Sym::Buffer:
                    r.k = LV::Mem;
                    r.t = s->t;
                    r.v = s->v;
                    r.as = s->as;
                    return r;
                case Sym::BufPtr:
                    if (s->v == ~0u) fail(e.loc, "pointer '" + e.name + "' is used before it is assigned");
                    r.view_t = s->view_t;
                    r.k = LV::BufPtr;
                    r.t = s->t;
                    r.v = s->v;
                    r.as = s->as;
                    return r;
                case Sym::StageIn:
                    r.k = LV::StageIn;
                    r.t = s->t;
                    r.idx = static_cast<int>(s->v);
                    return r;
                case Sym::VrrMap:
                    r.k = LV::VrrMap;
                    r.t = t_void();
                    return r;
                case Sym::Tex:
                    r.k = LV::Tex;
                    r.t = s->t;
                    r.v = s->v;
                    r.wrap = s->wrap;
                    return r;
                case Sym::Smp:
                    r.k = LV::Smp;
                    r.t = s->t;
                    r.v = s->v;
                    return r;
                case Sym::GlobalConst: {
                    const GlobalConst& g = globals_[static_cast<size_t>(s->global)];
                    if (g.fc && !g.fc_defined && fc_undefined_read_.insert(g.name).second) {
                        // Metal rejects a function whose undefined constant is read; here it reads as 0.
                        static std::atomic<uint32_t> s_logged{0};
                        if (s_logged.fetch_add(1, std::memory_order_relaxed) < 32) {
                            MLR_LOGW("MSL", "%s: function constant %s (index %d) has no value and is read at %u:%u: "
                                     "0 is used", fn_name_.c_str(), g.name.c_str(), g.fc_index, e.loc.line, e.loc.col);
                        }
                    }
                    if (ty(g.t).k == MType::Array) {
                        r.k = LV::ConstArr;
                        r.t = g.t;
                        r.idx = s->global;
                        return r;
                    }
                    r.t = g.t;
                    r.v = g.value;
                    return r;
                }
            }
            break;
        }
        case Expr::Scoped:
            fail(e.loc, "'" + e.name + "' is not a value here");
        case Expr::Member: {
            const LV b = eval(*e.kids[0]);
            return member(b, e.name, e.loc);
        }
        case Expr::Index: {
            const LV b = eval(*e.kids[0]);
            const RVal i = rv(*e.kids[1]);
            return index(b, i, e.loc);
        }
        case Expr::Call: {
            const Expr& callee = *e.kids[0];
            if (callee.kind == Expr::Member) {
                const LV b = eval(*callee.kids[0]);
                if (b.k == LV::Tex && b.wrap >= 0) return lv_of(wrapper_call(b, callee.name, e));
                if (b.k == LV::Tex) return lv_of(texture_call(b, callee.name, e, e.loc));
                if (b.k == LV::VrrMap) {
                    // map_screen_to_physical_coordinates(float2 p, uint layer) and its inverse. Machlator answers NO
                    // to supportsRasterizationRateMapWithLayerCount: and creates no rasterization rate maps, so every
                    // pass renders at one rate and both directions are the identity: exactly p.
                    if (callee.name != "map_screen_to_physical_coordinates" &&
                        callee.name != "map_physical_to_screen_coordinates") {
                        fail(e.loc, "rasterization_rate_map_decoder::" + callee.name + " is not supported");
                    }
                    if (e.kids.size() != 2 && e.kids.size() != 3) fail(e.loc, callee.name + " takes a point and a layer");
                    if (e.kids.size() == 3) (void)rv(*e.kids[2]);  // the layer: evaluated, unused
                    return lv_of(convert(rv(*e.kids[1]), t_vec(SK::Float, 2), e.loc));
                }
                fail(e.loc, "member function '" + callee.name + "' on " + type_str(b.t) + " is not supported");
            }
            if (callee.kind != Expr::Ident) fail(e.loc, "call of an expression that is not a function name");
            const std::string& n = callee.name;
            int ct = -1;
            if (auto ta = type_alias_.find(n); ta != type_alias_.end() && is_num(ta->second)) ct = ta->second;
            if (n == "vec" && !callee.cast_type.name.empty()) ct = resolve_type(callee.cast_type);  // vec<T, N>(...)
            if (ct < 0 && n.rfind("packed_", 0) == 0 && numeric_type_from_name(n.substr(7), ct) &&
                width(ct) != 2 && width(ct) != 4) {
                ct = -1;  // packed_float3(...): not the plain vector (resolve_type)
            }
            if (ct >= 0 || numeric_type_from_name(n, ct)) {
                std::vector<RVal> args;
                for (size_t k = 1; k < e.kids.size(); ++k) {
                    if (e.kids[k]->kind == Expr::InitList) fail(e.kids[k]->loc, "{ ... } as a constructor argument");
                    args.push_back(rv(*e.kids[k]));
                }
                return lv_of(construct(ct, args, e.loc));
            }
            if (is_builtin_type_name(n) || struct_ids_.count(n)) fail(e.loc, "constructor of '" + n + "' is not supported");
            if (n == "level" || n == "bias" || n == "gradient2d" || n == "gradient3d" || n == "min_lod_clamp") {
                fail(e.loc, n + "() outside a texture function call");
            }
            if (n == "is_function_constant_defined") {
                if (e.kids.size() != 2) fail(e.loc, "is_function_constant_defined() takes one function constant");
                return lv_of(RVal{c_bool(function_constant_defined(*e.kids[1])), t_scalar(SK::Bool)});
            }
            bool handled = false;
            const RVal v = call_builtin(n, e, e.loc, handled);
            if (handled) return lv_of(v);
            bool helper = false;
            for (const auto& f : prog_.functions) helper = helper || (f.name == n && f.qualifier.empty() && f.body);
            if (helper) {
                // Each argument is evaluated once: what it denotes (lvs), and its value unless it is a resource, a
                // pointer, or an aggregate in a buffer / the [[stage_in]] struct (v = ~0u: inline_call binds a
                // reference to it or reads it for a value parameter).
                std::vector<RVal> args;
                std::vector<LV> lvs;
                for (size_t k = 1; k < e.kids.size(); ++k) {
                    if (e.kids[k]->kind == Expr::InitList) fail(e.kids[k]->loc, "{ ... } as a function argument");
                    LV a = eval(*e.kids[k]);
                    const bool lazy = a.k == LV::Tex || a.k == LV::Smp || a.k == LV::BufPtr || a.k == LV::StageIn ||
                                      a.k == LV::PatchCP || a.k == LV::VrrMap ||
                                      (a.k == LV::Mem && a.swz.empty() && !is_num(a.t) && a.as != 0);
                    args.push_back(lazy ? RVal{~0u, a.t} : read(a, e.kids[k]->loc));
                    lvs.push_back(std::move(a));
                }
                const FunctionDecl* f = pick_helper(n, args);
                if (!f) {
                    fail(e.loc, "no helper '" + n + "' takes " + std::to_string(args.size()) + " argument(s)");
                }
                return lv_of(inline_call(*f, e, args, lvs));
            }
            for (const auto& f : prog_.functions) {
                if (f.name == n) fail(e.loc, "call of '" + n + "', which is not a helper function with a body");
            }
            fail(e.loc, "unknown function '" + n + "'");
        }
        case Expr::Unary: {
            const std::string& op = e.name;
            if (op == "++" || op == "--") {
                const LV x = eval(*e.kids[0]);
                const RVal old = read(x, e.loc);
                const RVal one = {c_i32(1), t_scalar(SK::Int)};
                const RVal nv = convert(arith(op == "++" ? "+" : "-", old, one, e.loc), old.t, e.loc);
                write(x, nv, e.loc);
                return lv_of(nv);
            }
            if (op == "&") {
                // The address of a variable in device or threadgroup memory, as a pointer value: the argument of an
                // atomic_*_explicit call (`&buf[i].value[k]`, by itself or under a pointer cast).
                const LV m = eval(*e.kids[0]);
                if (m.k != LV::Mem || !m.swz.empty() || (m.as != 1 && m.as != 3)) {
                    fail(e.loc, "& of something that is not a variable in device or threadgroup memory");
                }
                LV r;
                r.k = LV::BufPtr;
                r.t = m.t;
                r.v = m.v;
                r.as = m.as;
                return r;
            }
            RVal a = rv(*e.kids[0]);
            if (!is_num(a.t)) fail(e.loc, "operator " + op + " on " + type_str(a.t));
            if (is_short_sk(sk(a.t)) && (op == "-" || op == "~" || op == "+")) {
                a = convert(a, t_vec(SK::Int, width(a.t)), e.loc);  // integer promotion
            }
            if (op == "+") return lv_of(a);
            if (op == "-") {
                const SK s = sk(a.t);
                if (s == SK::Bool) a = convert(a, t_vec(SK::Int, width(a.t)), e.loc);
                if (is_const(a.v)) {
                    std::vector<uint32_t> out;
                    for (uint32_t c : const_comps(a.v, a.t)) {
                        CNum n = cnum(c, sk(a.t));
                        n.f = -n.f;
                        n.i = static_cast<int64_t>(0 - static_cast<uint64_t>(n.i));  // wraps as the GPU's does
                        out.push_back(make_scalar_const(sk(a.t), n));
                    }
                    return lv_of({make_vec_const(a.t, out), a.t});
                }
                if (is_float_sk(sk(a.t))) {
                    AirInst i;
                    i.rec_code = 56;
                    i.op_kind = 0;  // fneg
                    i.explicit_type = air_t(a.t);
                    i.args = {a.v};
                    return lv_of({emit(std::move(i), air_t(a.t)), a.t});
                }
                const RVal zero = {make_vec_const(a.t, std::vector<uint32_t>(width(a.t), c_i32(0))), a.t};
                return lv_of({i_binop(1, zero.v, a.v, air_t(a.t)), a.t});
            }
            if (op == "!") {
                const RVal b = to_bool(a, e.loc);
                if (is_const(b.v)) {
                    std::vector<uint32_t> out;
                    for (uint32_t c : const_comps(b.v, b.t)) out.push_back(c_bool(cnum(c, SK::Bool).i == 0));
                    return lv_of({make_vec_const(b.t, out), b.t});
                }
                const RVal t = {make_vec_const(b.t, std::vector<uint32_t>(width(b.t), c_bool(true))), b.t};
                return lv_of({i_binop(12, b.v, t.v, air_t(b.t)), b.t});
            }
            if (op == "~") {
                if (sk(a.t) == SK::Bool) a = convert(a, t_vec(SK::Int, width(a.t)), e.loc);
                if (!is_int_sk(sk(a.t))) fail(e.loc, "operator ~ on " + type_str(a.t));
                const RVal ones = {make_vec_const(a.t, std::vector<uint32_t>(width(a.t), c_i32(0xFFFFFFFFu))), a.t};
                if (is_const(a.v)) {
                    std::vector<uint32_t> out;
                    for (uint32_t c : const_comps(a.v, a.t)) out.push_back(c_i32(~static_cast<uint32_t>(m_.values[c].u_val)));
                    return lv_of({make_vec_const(a.t, out), a.t});
                }
                return lv_of({i_binop(12, a.v, ones.v, air_t(a.t)), a.t});
            }
            fail(e.loc, "unknown unary operator " + op);
        }
        case Expr::Postfix: {
            const LV x = eval(*e.kids[0]);
            const RVal old = read(x, e.loc);
            const RVal one = {c_i32(1), t_scalar(SK::Int)};
            const RVal nv = convert(arith(e.name == "++" ? "+" : "-", old, one, e.loc), old.t, e.loc);
            write(x, nv, e.loc);
            return lv_of(old);
        }
        case Expr::Binary: {
            const std::string& op = e.name;
            const RVal a = rv(*e.kids[0]);
            const RVal b = rv(*e.kids[1]);
            if (op == "&&" || op == "||") {
                // Both sides are evaluated: the subset has no side effects in operands (no assignments in
                // conditions, texture reads and loads are pure).
                RVal x = to_bool(a, e.loc), y = to_bool(b, e.loc);
                const int t = t_vec(SK::Bool, std::max(width(x.t), width(y.t)));
                x = convert(x, t, e.loc);
                y = convert(y, t, e.loc);
                if (is_const(x.v) && is_const(y.v)) {
                    const std::vector<uint32_t> cx = const_comps(x.v, t), cy = const_comps(y.v, t);
                    std::vector<uint32_t> out;
                    for (size_t k = 0; k < cx.size(); ++k) {
                        const bool p = cnum(cx[k], SK::Bool).i != 0, q = cnum(cy[k], SK::Bool).i != 0;
                        out.push_back(c_bool(op == "&&" ? p && q : p || q));
                    }
                    return lv_of({make_vec_const(t, out), t});
                }
                return lv_of({i_binop(op == "&&" ? 10u : 11u, x.v, y.v, air_t(t)), t});
            }
            if (op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=") {
                return lv_of(compare(op, a, b, e.loc));
            }
            return lv_of(arith(op, a, b, e.loc));
        }
        case Expr::Assign: {
            if (e.kids[0]->kind == Expr::Ident) {
                if (Sym* ps = lookup_mut(e.kids[0]->name); ps && ps->k == Sym::BufPtr && ps->ptr_var) {
                    if (e.name != "=" && e.name != "+=" && e.name != "-=") fail(e.loc, "operator " + e.name + " on a pointer");
                    LV r;
                    if (e.name == "=") {
                        r = pointer_value(*e.kids[1], ps->decl_t, ps->as, e.loc);
                    } else {  // p += n / p -= n
                        if (ps->v == ~0u) fail(e.loc, "pointer '" + e.kids[0]->name + "' is used before it is assigned");
                        r.k = LV::BufPtr;
                        r.t = ps->t;
                        r.v = ps->v;
                        r.as = ps->as;
                        r.view_t = ps->view_t;
                        r.v = ptr_offset(r, rv(*e.kids[1]), e.name == "-=", e.loc);
                    }
                    ps->v = r.v;
                    ps->t = r.t;
                    ps->view_t = r.view_t;
                    return r;
                }
            }
            const LV x = eval(*e.kids[0]);
            if (e.kids[1]->kind == Expr::InitList) fail(e.kids[1]->loc, "{ ... } in an assignment");
            RVal v = rv(*e.kids[1]);
            if (e.name != "=") {
                const RVal old = read(x, e.loc);
                const std::string op = e.name.substr(0, e.name.size() - 1);
                v = arith(op, old, v, e.loc);
            }
            if (x.k == LV::Mem && !x.swz.empty()) {
                write(x, v, e.loc);
                return lv_of(convert(v, x.t, e.loc));
            }
            if (x.k == LV::Mem && (ty(x.t).k == MType::Struct || ty(x.t).k == MType::Array)) {
                if (v.t != x.t) fail(e.loc, "cannot assign " + type_str(v.t) + " to " + type_str(x.t));
                if (x.as == 2) fail(e.loc, "assignment to constant memory");
                if (x.as != 0) {
                    // Device / threadgroup memory (a hull kernel's control-point and factor buffers, its patch in
                    // threadgroup memory): member by member.
                    store_agg(x.v, x.t, v.v);
                } else {
                    i_store(x.v, v.v);
                }
                return lv_of(v);
            }
            write(x, v, e.loc);
            return lv_of(convert(v, x.t, e.loc));
        }
        case Expr::Comma:
            (void)eval(*e.kids[0]);
            return eval(*e.kids[1]);
        case Expr::Ternary: {
            const RVal c0 = rv(*e.kids[0]);
            RVal a = rv(*e.kids[1]);
            RVal b = rv(*e.kids[2]);
            int t = a.t;
            if (a.t != b.t) t = common_type(a.t, b.t, e.loc, true);
            if (is_num(t)) {
                a = convert(a, t, e.loc);
                b = convert(b, t, e.loc);
            }
            RVal c = to_bool(c0, e.loc);
            if (is_num(t) && width(c.t) == 1 && width(t) > 1) c = splat(c, width(t));
            if (is_num(t) && width(c.t) != width(t)) fail(e.loc, "?: condition width does not match its operands");
            if (!is_num(t) && width(c.t) != 1) fail(e.loc, "?: with a vector condition on " + type_str(t));
            if (is_const(c.v) && width(c.t) == 1) return lv_of(cnum(c.v, SK::Bool).i ? a : b);
            return lv_of({i_select(c.v, a.v, b.v, air_t(t)), t});
        }
        case Expr::InitList:
            fail(e.loc, "{ ... } is only allowed in an initializer");
        case Expr::Cast: {
            const int t = resolve_type(e.cast_type);
            if (e.kids[0]->kind == Expr::InitList) {
                // Compound literal `(T){ ... }`: a temporary initialized like `T tmp = { ... };`.
                if (!is_num(t) && ty(t).k != MType::Struct && ty(t).k != MType::Array) {
                    fail(e.loc, "compound literal of type " + type_str(t) + " is not supported");
                }
                LV tmp;
                tmp.k = LV::Mem;
                tmp.t = t;
                tmp.v = alloca_of(t);
                init_memory(tmp.v, t, *e.kids[0]);
                return tmp;
            }
            if (e.cast_type.is_ptr && (e.name.empty() || e.name == "reinterpret_cast")) {
                // A pointer cast used as a value (the pointer argument of atomic_*_explicit): pointer_value.
                return pointer_value(e, -1, ty(t).as, e.loc);
            }
            if (e.name == "reinterpret_cast") {
                fail(e.loc, "reinterpret_cast to " + type_str(t) + " is not supported (pointer types only)");
            }
            if (ty(t).k == MType::Void) {  // `(void)x;` says "not used"
                (void)eval(*e.kids[0]);
                return lv_of({~0u, t_void()});
            }
            const RVal v = rv(*e.kids[0]);
            if (!is_num(t)) fail(e.loc, "cast to " + type_str(t) + " is not supported");
            if (e.name == "as_type") {
                // Bit reinterpretation between types of the same lane count and lane size (no half <-> 32 bit).
                auto lane_bits = [&](int x) {
                    return sk(x) == SK::Half || is_short_sk(sk(x)) ? 16u : sk(x) == SK::Bool ? 1u : 32u;
                };
                if (!is_num(v.t) || width(v.t) != width(t) || lane_bits(v.t) != lane_bits(t) || sk(t) == SK::Bool) {
                    fail(e.loc, "as_type<" + type_str(t) + "> of " + type_str(v.t) + " is not supported");
                }
                if (sk(v.t) == sk(t) || (is_int_sk(sk(v.t)) && is_int_sk(sk(t)) && lane_bits(v.t) == lane_bits(t))) {
                    return lv_of({v.v, t});
                }
                return lv_of({i_cast(11 /* bitcast */, v.v, air_t(t)), t});
            }
            return lv_of(construct(t, {v}, e.loc));
        }
    }
    fail(e.loc, "unsupported expression");
}

void Compiler::stmt(const Stmt& s) {
    cur_loc_ = s.loc;
    switch (s.kind) {
        case Stmt::Empty: return;
        case Stmt::Block:
            scopes_.emplace_back();
            for (const auto& k : s.body) stmt(*k);
            scopes_.pop_back();
            return;
        case Stmt::Decl: decl(s, false); return;
        case Stmt::ExprS: (void)eval(*s.expr); return;
        case Stmt::If: {
            const RVal c = to_scalar_bool(rv(*s.cond), s.cond->loc);
            const uint32_t then_b = new_block();
            const uint32_t else_b = s.body.size() > 1 ? new_block() : ~0u;
            const uint32_t merge = new_block();
            cond_br(c.v, then_b, else_b != ~0u ? else_b : merge);
            enter(then_b);
            scopes_.emplace_back();
            stmt(*s.body[0]);
            scopes_.pop_back();
            if (else_b != ~0u) {
                if (!blocks_[cur_].term) br(merge);
                cur_ = else_b;
                place(else_b);
                scopes_.emplace_back();
                stmt(*s.body[1]);
                scopes_.pop_back();
            }
            enter(merge);
            return;
        }
        case Stmt::While: {
            const uint32_t header = new_block();
            const uint32_t exit = new_block();
            enter(header);
            const bool always = s.cond->kind == Expr::BoolLit && s.cond->int_value != 0;
            if (!always) {
                const RVal c = to_scalar_bool(rv(*s.cond), s.cond->loc);
                const uint32_t body = new_block();
                cond_br(c.v, body, exit);
                cur_ = body;
                place(body);
            }
            loops_.push_back({exit, header});
            scopes_.emplace_back();
            stmt(*s.body[0]);
            scopes_.pop_back();
            loops_.pop_back();
            if (!blocks_[cur_].term) br(header);
            cur_ = exit;
            place(exit);
            return;
        }
        case Stmt::DoWhile: {
            const uint32_t body = new_block();
            const uint32_t latch = new_block();
            const uint32_t exit = new_block();
            enter(body);
            loops_.push_back({exit, latch});
            scopes_.emplace_back();
            stmt(*s.body[0]);
            scopes_.pop_back();
            loops_.pop_back();
            enter(latch);
            const RVal c = to_scalar_bool(rv(*s.cond), s.cond->loc);
            cond_br(c.v, body, exit);
            cur_ = exit;
            place(exit);
            return;
        }
        case Stmt::For: {
            scopes_.emplace_back();
            if (s.init) stmt(*s.init);
            const uint32_t header = new_block();
            const uint32_t step = new_block();
            const uint32_t exit = new_block();
            enter(header);
            if (s.cond) {
                const RVal c = to_scalar_bool(rv(*s.cond), s.cond->loc);
                const uint32_t body = new_block();
                cond_br(c.v, body, exit);
                cur_ = body;
                place(body);
            }
            loops_.push_back({exit, step});
            scopes_.emplace_back();
            stmt(*s.body[0]);
            scopes_.pop_back();
            loops_.pop_back();
            enter(step);
            if (s.expr) (void)eval(*s.expr);
            br(header);
            cur_ = exit;
            place(exit);
            scopes_.pop_back();
            return;
        }
        case Stmt::Switch: {
            RVal c = rv(*s.cond);
            if (!is_num(c.t) || width(c.t) != 1 || is_float_sk(sk(c.t))) fail(s.cond->loc, "switch on " + type_str(c.t));
            // The switch is emitted on a 32-bit selector: bool, short and ushort are promoted (C's integer promotion;
            // until 2026-12-09 a 16-bit selector went in as it was, a type mismatch).
            if (sk(c.t) == SK::Bool || sk(c.t) == SK::Short || sk(c.t) == SK::UShort) {
                c = convert(c, t_scalar(sk(c.t) == SK::UShort ? SK::UInt : SK::Int), s.cond->loc);
            }
            const Stmt& body = *s.body[0];
            if (body.kind != Stmt::Block) fail(body.loc, "switch body must be a block");
            const uint32_t exit = new_block();
            std::vector<uint32_t> label_block(body.body.size(), ~0u);
            AirInst sw;
            sw.rec_code = 12;
            sw.explicit_type = a_int(32);
            uint32_t default_b = exit;
            std::set<uint64_t> seen;
            for (size_t k = 0; k < body.body.size(); ++k) {
                const Stmt& st = *body.body[k];
                if (st.kind == Stmt::Case) {
                    const int v = const_int(*st.expr, "case label");
                    const uint64_t key = static_cast<uint32_t>(v);
                    if (!seen.insert(key).second) fail(st.loc, "duplicate case value");
                    label_block[k] = new_block();
                    sw.switch_cases.emplace_back(key, label_block[k]);
                } else if (st.kind == Stmt::Default) {
                    if (default_b != exit) fail(st.loc, "two default labels");
                    label_block[k] = new_block();
                    default_b = label_block[k];
                }
            }
            sw.args = {c.v, default_b};
            terminate(std::move(sw));
            loops_.push_back({exit, ~0u});
            scopes_.emplace_back();
            for (size_t k = 0; k < body.body.size(); ++k) {
                const Stmt& st = *body.body[k];
                if (label_block[k] != ~0u) {
                    enter(label_block[k]);
                    continue;
                }
                stmt(st);
            }
            scopes_.pop_back();
            loops_.pop_back();
            enter(exit);
            return;
        }
        case Stmt::Case:
        case Stmt::Default: fail(s.loc, "case label outside the top level of a switch block");
        case Stmt::Break:
            if (loops_.empty()) fail(s.loc, "break outside a loop or switch");
            br(loops_.back().brk);
            return;
        case Stmt::Continue: {
            for (auto it = loops_.rbegin(); it != loops_.rend(); ++it) {
                if (it->cont != ~0u) {
                    br(it->cont);
                    return;
                }
            }
            fail(s.loc, "continue outside a loop");
        }
        case Stmt::Return: {
            if (!inline_.empty()) {
                // Return from an inlined helper: the value goes to its result variable, control to its exit.
                // A copy: the value may itself be a call, and inlining that call moves the frames in memory.
                const InlineFrame fr = inline_.back();
                if (ty(ret_t_).k == MType::Void) {
                    if (s.expr) fail(s.loc, "return with a value in a void function");
                } else {
                    if (!s.expr) fail(s.loc, "return without a value");
                    LV dst;
                    dst.k = LV::Mem;
                    dst.t = ret_t_;
                    dst.v = fr.result;
                    const RVal v = rv(*s.expr);
                    if (is_num(ret_t_)) {
                        write(dst, convert(v, ret_t_, s.loc), s.loc);
                    } else {
                        if (v.t != ret_t_) fail(s.loc, "return of " + type_str(v.t) + " from a function returning " + type_str(ret_t_));
                        i_store(fr.result, v.v);
                    }
                }
                br(fr.exit);
                return;
            }
            AirInst i;
            i.rec_code = 10;
            if (ty(ret_t_).k == MType::Void) {
                if (s.expr) fail(s.loc, "return with a value in a void function");
            } else {
                if (!s.expr) fail(s.loc, "return without a value");
                const RVal v = rv(*s.expr);
                if (is_num(ret_t_)) {
                    i.args = {convert(v, ret_t_, s.loc).v};
                } else {
                    if (v.t != ret_t_) fail(s.loc, "return of " + type_str(v.t) + " from a function returning " + type_str(ret_t_));
                    i.args = {v.v};
                }
            }
            terminate(std::move(i));
            return;
        }
    }
    fail(s.loc, "unsupported statement");
}

// Drops unreachable blocks, numbers the rest in placement order, puts the allocas first.
void Compiler::finish_blocks(SrcLoc end) {
    (void)end;
    const size_t nb = blocks_.size();
    auto succs = [&](const Block& b) {
        std::vector<uint32_t> s;
        if (b.insts.empty()) return s;
        const AirInst& t = b.insts.back();
        if (t.rec_code == 11) {
            s.push_back(t.args[0]);
            if (t.args.size() >= 3) s.push_back(t.args[1]);
        } else if (t.rec_code == 12) {
            s.push_back(t.args[1]);
            for (const auto& c : t.switch_cases) s.push_back(c.second);
        }
        return s;
    };
    std::vector<uint8_t> reach(nb, 0);
    std::vector<uint32_t> q{0};
    reach[0] = 1;
    for (size_t k = 0; k < q.size(); ++k) {
        for (uint32_t s : succs(blocks_[q[k]])) {
            if (!reach[s]) {
                reach[s] = 1;
                q.push_back(s);
            }
        }
    }
    std::vector<uint32_t> live;
    for (uint32_t b = 0; b < nb; ++b) {
        if (!reach[b]) continue;
        if (blocks_[b].falls_off) {
            fail(blocks_[b].falls_loc, blocks_[b].falls_name.empty()
                                           ? std::string("control reaches the end of a non-void function")
                                           : "'" + blocks_[b].falls_name + "' can end without returning a value");
        }
        if (!blocks_[b].term) fail(end, "internal: open block");
        live.push_back(b);
    }
    std::sort(live.begin(), live.end(), [&](uint32_t a, uint32_t b) { return blocks_[a].order < blocks_[b].order; });
    if (live.empty() || live[0] != 0) fail(end, "internal: entry block is not first");
    std::vector<uint32_t> renum(nb, ~0u);
    for (size_t k = 0; k < live.size(); ++k) renum[live[k]] = static_cast<uint32_t>(k);
    m_.insts.clear();
    for (AirInst& p : prologue_) {
        p.bb_idx = 0;
        m_.insts.push_back(p);
    }
    for (uint32_t b : live) {
        for (AirInst in : blocks_[b].insts) {
            in.bb_idx = renum[b];
            if (in.rec_code == 11) {
                in.args[0] = renum[in.args[0]];
                if (in.args.size() >= 3) in.args[1] = renum[in.args[1]];
            } else if (in.rec_code == 12) {
                in.args[1] = renum[in.args[1]];
                for (auto& c : in.switch_cases) c.second = renum[c.second];
            }
            m_.insts.push_back(std::move(in));
        }
    }
    m_.num_bbs = static_cast<uint32_t>(live.size());
}

void Compiler::compile(const FunctionDecl& f, ShaderStage stage) {
    stage_ = stage;
    fn_name_ = f.name;
    collect_structs();
    collect_globals();
    for (const auto& a : f.attrs) {
        if (a.name == "early_fragment_tests" && stage == ShaderStage::Fragment) {
            m_.early_fragment_tests = true;
        } else if (a.name == "patch" && stage == ShaderStage::Vertex) {
            // [[patch(triangle|quad, N)]]: a post-tessellation vertex function (lowered as TessellationEvaluation).
            const std::string kind = a.args.size() == 2 && a.args[0]->kind == Expr::Ident ? a.args[0]->name : "";
            if (kind != "triangle" && kind != "quad") fail(a.loc, "patch() takes triangle or quad and a control-point count");
            const int n = const_int(*a.args[1], "control-point count");
            if (n < 1 || n > 32) fail(a.loc, "control-point count out of range");
            m_.patch_type = kind == "triangle" ? 1u : 2u;
            m_.patch_cps = static_cast<uint32_t>(n);
        } else {
            fail(a.loc, "function attribute [[" + a.name + "]] is not supported");
        }
    }
    ret_t_ = resolve_type(f.ret);
    m_.stage = stage;

    // Return type -> output metadata.
    if (stage == ShaderStage::Compute && ty(ret_t_).k != MType::Void) fail(f.ret.loc, "a kernel function must return void");
    if (ty(ret_t_).k == MType::Struct) {
        const StructInfo& si = structs_[static_cast<size_t>(ty(ret_t_).sid)];
        for (size_t i = 0; i < si.members.size(); ++i) {
            const StructMember& mb = *si.members[i].decl;
            AirOutputMeta om;
            om.field_idx = static_cast<uint32_t>(i);
            om.type_name = type_str(si.members[i].type);
            om.arg_name = mb.name;
            bool present = true;
            for (const Attr& a : mb.attrs) {
                if (a.name == "function_constant") {
                    // UnityPlayer's clear shader: `float4 col1 [[color(1), function_constant(clearTarget1)]];`. Without
                    // the constant the member is an ordinary variable and the shader has no such output.
                    present = function_constant_present(a, "an output member");
                } else if (a.name == "position" && stage == ShaderStage::Vertex) {
                    om.semantic = "air.position";
                } else if (a.name == "invariant") {
                    om.invariant = true;
                } else if (a.name == "user" && stage == ShaderStage::Vertex) {
                    if (a.args.size() != 1 || a.args[0]->kind != Expr::Ident) fail(a.loc, "user() takes one name");
                    om.semantic = "air.vertex_output";
                    om.user_name = varying_link_name(a.args[0]->name);
                } else if ((a.name == "flat" || a.name == "center_perspective" || a.name == "center_no_perspective" ||
                            a.name == "centroid_perspective" || a.name == "sample_perspective") &&
                           stage == ShaderStage::Vertex) {
                    // Interpolation is the fragment input's (the lowering reads it there).
                } else if (a.name == "point_size" && stage == ShaderStage::Vertex) {
                    om.semantic = "air.point_size";
                } else if (a.name == "clip_distance" && stage == ShaderStage::Vertex) {
                    om.semantic = "air.clip_distance";
                    om.clip_array_size = ty(si.members[i].type).k == MType::Array ? ty(si.members[i].type).n : 1;
                } else if (a.name == "color" && stage == ShaderStage::Fragment) {
                    if (a.args.empty() || a.args.size() > 1) fail(a.loc, "color() takes one index");
                    const int n = const_int(*a.args[0], "color index");
                    if (n < 0 || n > 7) fail(a.loc, "color index out of range");
                    om.semantic = "air.render_target";
                    om.render_target = static_cast<uint32_t>(n);
                } else if (a.name == "index" && stage == ShaderStage::Fragment) {
                    if (a.args.size() != 1) fail(a.loc, "index() takes one value");
                    om.rt_index = static_cast<uint32_t>(const_int(*a.args[0], "index"));
                } else if (a.name == "depth" && stage == ShaderStage::Fragment) {
                    om.semantic = "air.depth";
                    std::string q = a.args.size() == 1 && a.args[0]->kind == Expr::Ident ? a.args[0]->name : "";
                    if (q != "any" && q != "greater" && q != "less") fail(a.loc, "depth() takes any / greater / less");
                    om.depth_qualifier = "air.depth_" + q;
                } else if (a.name == "sample_mask" && stage == ShaderStage::Fragment) {
                    om.semantic = "air.sample_mask";
                } else {
                    fail(a.loc, "output attribute [[" + a.name + "]] is not supported here");
                }
            }
            if (om.semantic.empty() && stage == ShaderStage::Vertex && is_num(si.members[i].type)) {
                // A vertex output without an attribute is a varying named by the member (Metal matches it to the
                // fragment input member of the same name; UnityPlayer's built-in blit shader).
                om.semantic = "air.vertex_output";
                om.user_name = varying_link_name(mb.name);
            }
            if (om.semantic.empty()) fail(mb.loc, "output member '" + mb.name + "' has no [[position]] / [[user]] / [[color]] attribute");
            if (present) m_.output_meta.push_back(om);
        }
        if (m_.output_meta.empty() && stage == ShaderStage::Fragment && !si.members.empty()) {
            // Every output is switched off: named, because an empty list means "one color output" to the lowering.
            AirOutputMeta none;
            none.semantic = "air.no_output";
            m_.output_meta.push_back(none);
        }
    } else if (stage == ShaderStage::Fragment && is_num(ret_t_)) {
        // `fragment half4 f(...)`: the value is color(0).
        AirOutputMeta om;
        om.field_idx = 0;
        om.type_name = type_str(ret_t_);
        om.semantic = "air.render_target";
        om.render_target = 0;
        m_.output_meta.push_back(om);
    } else if (ty(ret_t_).k != MType::Void) {
        fail(f.ret.loc, "the return type of an entry function must be a struct or void (or a color for a fragment)");
    }

    // Parameters.
    struct PendingParam {
        uint32_t air = 0;
        AirParamMeta meta;
    };
    std::vector<PendingParam> pp;
    struct ParamSym {
        std::string name;
        Sym sym;
        SrcLoc loc;
        std::vector<size_t> param_idx;  // into pp
        bool spill = false;             // a plain value: copied into a variable (it may be assigned)
        bool absent = false;            // [[function_constant(c)]] with c false: a variable holding 0, no parameter
    };
    std::vector<ParamSym> psyms;
    std::set<std::string> used_slots;
    for (const Param& p : f.params) {
        const int t = resolve_type(p.type);
        const MType mt = ty(t);
        ParamSym ps;
        ps.name = p.name;
        ps.loc = p.loc;
        std::string role;
        int slot = -1;
        const Attr* role_attr = nullptr;
        const Attr* fc_attr = nullptr;
        for (const Attr& a : p.attrs) {
            if (a.name == "function_constant") {
                // Conditional parameter (Unity 6: `uint mtl_BaseVertex [[base_vertex, function_constant(
                // has_base_vertex_instance)]]`): it exists only when the bool function constant is true.
                fc_attr = &a;
                continue;
            }
            if (a.name == "buffer" || a.name == "texture" || a.name == "sampler" || a.name == "attribute") {
                if (a.args.size() != 1) fail(a.loc, a.name + "() takes one index");
                slot = const_int(*a.args[0], "binding index");
                role = a.name;
            } else if (a.name == "color") {
                // Framebuffer fetch: the pixel's current value of color attachment n (Unity 6 HLSLcc:
                // `float4 hlslcc_fbinput_0 [[color(rp_input_remap_0), function_constant(has_framebuffer_fetch)]]`).
                if (a.args.size() != 1) fail(a.loc, "color() takes one index");
                if (stage != ShaderStage::Fragment) fail(a.loc, "[[color]] parameter outside a fragment function");
                slot = const_int(*a.args[0], "color index");
                role = a.name;
            } else if (a.name == "stage_in" || a.name == "position" || a.name == "instance_id" ||
                       a.name == "vertex_id" || a.name == "base_instance" || a.name == "base_vertex" ||
                       a.name == "front_facing" || a.name == "sample_id" || a.name == "render_target_array_index" ||
                       a.name == "viewport_array_index" || a.name == "primitive_id" ||
                       a.name == "thread_position_in_grid" || a.name == "thread_position_in_threadgroup" ||
                       a.name == "threadgroup_position_in_grid" || a.name == "thread_index_in_threadgroup" ||
                       a.name == "threads_per_threadgroup" || a.name == "threadgroups_per_grid" ||
                       a.name == "threads_per_grid" || a.name == "patch_id" || a.name == "position_in_patch") {
                role = a.name;
            } else {
                fail(a.loc, "parameter attribute [[" + a.name + "]] is not supported");
            }
            role_attr = &a;
        }
        if (role.empty()) fail(p.loc, "parameter '" + p.name + "' has no binding attribute");
        bool fc_present = !fc_attr || function_constant_present(*fc_attr, "a parameter");
        if (fc_present &&
            !used_slots.insert(role + ":" + std::to_string(slot) + (slot < 0 ? p.name : "")).second && slot >= 0) {
            fail(role_attr->loc, "two parameters bound to " + role + "(" + std::to_string(slot) + ")");
        }
        PendingParam q;
        q.meta.type_name = type_str(t);
        if (role == "buffer") {
            if (mt.k != MType::BufRef && mt.k != MType::BufPtr) fail(p.loc, "[[buffer]] parameter must be a reference or pointer");
            if (slot < 0 || slot > 30) fail(p.loc, "buffer index out of range");
            q.air = a_ptr(mt.as);
            q.meta.semantic = "air.buffer";
            q.meta.location_idx = static_cast<uint32_t>(slot);
            q.meta.type_name = type_str(mt.elem);
            ps.sym.k = mt.k == MType::BufRef ? Sym::Buffer : Sym::BufPtr;
            ps.sym.t = mt.elem;
            ps.sym.as = mt.as;
        } else if (role == "texture") {
            if (mt.k != MType::Texture) fail(p.loc, "[[texture]] parameter must be a texture");
            q.air = a_ptr(1);
            q.meta.semantic = "air.texture";
            q.meta.location_idx = static_cast<uint32_t>(slot);
            ps.sym.k = Sym::Tex;
            ps.sym.t = t;
        } else if (role == "sampler") {
            if (mt.k != MType::Sampler) fail(p.loc, "[[sampler]] parameter must be a sampler");
            q.air = a_ptr(2);
            q.meta.semantic = "air.sampler";
            q.meta.location_idx = static_cast<uint32_t>(slot);
            ps.sym.k = Sym::Smp;
            ps.sym.t = t;
        } else if (role == "stage_in") {
            if (mt.k != MType::Struct) fail(p.loc, "[[stage_in]] parameter must be a struct");
            const StructInfo& si = structs_[static_cast<size_t>(mt.sid)];
            ps.sym.k = Sym::StageIn;
            ps.sym.t = t;
            for (size_t i = 0; i < si.members.size(); ++i) {
                const StructMember& mb = *si.members[i].decl;
                const int mtid = si.members[i].type;
                if (m_.patch_type != 0) {
                    // Post-tessellation vertex function: the stage_in holds the patch's control points,
                    // `patch_control_point<T> cp;` -- one opaque parameter; T's [[attribute(n)]] members are the
                    // control-point fields, read per control point at Location n (air_lower_interface.cpp).
                    if (ty(mtid).k != MType::PatchCP) {
                        fail(mb.loc, "stage_in member '" + mb.name + "' of a post-tessellation vertex function: only "
                                     "patch_control_point<T> is supported (no per-patch attributes)");
                    }
                    if (!m_.patch_cp_inputs.empty()) fail(mb.loc, "two patch_control_point members");
                    const int cpt = ty(mtid).elem;
                    const StructInfo& cs = structs_[static_cast<size_t>(ty(cpt).sid)];
                    for (const auto& cm : cs.members) {
                        const StructMember& cd = *cm.decl;
                        int loc = -1;
                        for (const Attr& a : cd.attrs) {
                            if (a.name == "attribute" && a.args.size() == 1) loc = const_int(*a.args[0], "attribute index");
                        }
                        if (loc < 0 || !is_num(cm.type)) {
                            fail(cd.loc, "control-point field '" + cd.name + "' needs [[attribute(n)]] and a scalar / vector type");
                        }
                        AirModule::PatchCpInput ci;
                        ci.location = static_cast<uint32_t>(loc);
                        ci.type_name = type_str(cm.type);
                        m_.patch_cp_inputs.push_back(ci);
                    }
                    PendingParam mq;
                    mq.air = air_t(mtid);
                    mq.meta.semantic = "air.patch_control_point_input";
                    mq.meta.type_name = type_str(mtid);
                    ps.param_idx.push_back(pp.size());
                    pp.push_back(mq);
                    continue;
                }
                if (!is_num(mtid)) fail(mb.loc, "stage_in member of type " + type_str(mtid) + " is not supported");
                PendingParam mq;
                mq.air = air_t(mtid);
                mq.meta.type_name = type_str(mtid);
                for (const Attr& a : mb.attrs) {
                    if (a.name == "attribute" && stage == ShaderStage::Compute) {
                        // Kernel [[stage_in]] (a hull kernel fetching its vertices through the
                        // MTLStageInputOutputDescriptor): fetched by the thread position (fetch_stage_in).
                        if (a.args.size() != 1) fail(a.loc, "attribute() takes one index");
                        mq.meta.semantic = "air.stage_in";
                        mq.meta.location_idx = static_cast<uint32_t>(const_int(*a.args[0], "attribute index"));
                    } else if (a.name == "attribute" && stage == ShaderStage::Vertex) {
                        if (a.args.size() != 1) fail(a.loc, "attribute() takes one index");
                        mq.meta.semantic = "air.vertex_input";
                        mq.meta.location_idx = static_cast<uint32_t>(const_int(*a.args[0], "attribute index"));
                    } else if (a.name == "user" && stage == ShaderStage::Fragment) {
                        if (a.args.size() != 1 || a.args[0]->kind != Expr::Ident) fail(a.loc, "user() takes one name");
                        mq.meta.semantic = "air.fragment_input";
                        mq.meta.user_name = varying_link_name(a.args[0]->name);
                    } else if (a.name == "position" && stage == ShaderStage::Fragment) {
                        mq.meta.semantic = "air.position";
                    } else if (stage == ShaderStage::Fragment &&
                               (a.name == "front_facing" || a.name == "sample_id" || a.name == "primitive_id" ||
                                a.name == "render_target_array_index" || a.name == "viewport_array_index")) {
                        // The same built-ins as parameters of their own (`bool face [[front_facing]]` in the struct).
                        mq.meta.semantic = "air." + a.name;
                    } else if (a.name == "flat") {
                        mq.meta.interp_flat = true;
                    } else if (a.name == "center_no_perspective") {
                        mq.meta.interp_no_perspective = true;
                    } else if (a.name == "centroid_perspective") {
                        mq.meta.interp_centroid = true;
                    } else if (a.name == "centroid_no_perspective") {
                        mq.meta.interp_centroid = true;
                        mq.meta.interp_no_perspective = true;
                    } else if (a.name == "sample_perspective") {
                        mq.meta.interp_sample = true;
                    } else if (a.name == "sample_no_perspective") {
                        mq.meta.interp_sample = true;
                        mq.meta.interp_no_perspective = true;
                    } else if (a.name == "center_perspective") {
                    } else {
                        fail(a.loc, "stage_in attribute [[" + a.name + "]] is not supported here");
                    }
                }
                if (mq.meta.semantic.empty() && stage == ShaderStage::Fragment) {
                    // Unattributed fragment input: the varying of the vertex output member of the same name.
                    mq.meta.semantic = "air.fragment_input";
                    mq.meta.user_name = varying_link_name(mb.name);
                }
                if (mq.meta.semantic.empty()) fail(mb.loc, "stage_in member '" + mb.name + "' has no [[attribute]] / [[user]]");
                ps.param_idx.push_back(pp.size());
                pp.push_back(mq);
            }
            psyms.push_back(std::move(ps));
            continue;
        } else {
            if (!is_num(t) || width(t) > 4) fail(p.loc, "[[" + role + "]] parameter of type " + type_str(t));
            q.air = air_t(t);
            static const std::pair<const char*, const char*> kSem[] = {
                {"position", "air.position"},           {"instance_id", "air.instance_id"},
                {"vertex_id", "air.vertex_id"},         {"base_instance", "air.base_instance"},
                {"base_vertex", "air.base_vertex"},     {"front_facing", "air.front_facing"},
                {"sample_id", "air.sample_id"},         {"primitive_id", "air.primitive_id"},
                {"render_target_array_index", "air.render_target_array_index"},
                {"viewport_array_index", "air.viewport_array_index"}};
            for (const auto& [a, s] : kSem) {
                if (role == a) q.meta.semantic = s;
            }
            if (role == "color") {
                if (fc_present && (slot < 0 || slot > 7)) fail(p.loc, "color index out of range");
                q.meta.semantic = "air.render_target";
                q.meta.location_idx = static_cast<uint32_t>(slot);
            }
            const bool cs_only = role.find("thread") != std::string::npos;
            if (cs_only) {
                // Kernel thread ids: uint / uint2 / uint3 (thread_index_in_threadgroup: uint).
                q.meta.semantic = "air." + role;
                if (stage != ShaderStage::Compute) fail(p.loc, "[[" + role + "]] outside a kernel function");
                if (!is_int_sk(sk(t))) fail(p.loc, "[[" + role + "]] must be an unsigned integer");
                if (role == "thread_index_in_threadgroup" && width(t) != 1) fail(p.loc, "[[" + role + "]] must be a uint");
            }
            const bool tes_only = role == "patch_id" || role == "position_in_patch";
            if (tes_only) {
                if (stage != ShaderStage::Vertex || m_.patch_type == 0) {
                    fail(p.loc, "[[" + role + "]] outside a post-tessellation vertex function");
                }
                q.meta.semantic = "air." + role;
                if (role == "patch_id" && (width(t) != 1 || !is_int_sk(sk(t)))) fail(p.loc, "[[patch_id]] must be a uint");
                if (role == "position_in_patch" &&
                    (sk(t) != SK::Float || width(t) != (m_.patch_type == 1 ? 3u : 2u))) {
                    fail(p.loc, std::string("[[position_in_patch]] must be a ") + (m_.patch_type == 1 ? "float3" : "float2"));
                }
            }
            const bool vs_only = role == "instance_id" || role == "vertex_id" || role == "base_instance" || role == "base_vertex";
            if (vs_only && stage != ShaderStage::Vertex) fail(p.loc, "[[" + role + "]] outside a vertex function");
            if (!vs_only && !cs_only && !tes_only && stage != ShaderStage::Fragment) {
                fail(p.loc, "[[" + role + "]] outside a fragment function");
            }
            if (vs_only && m_.patch_type != 0 && fc_present) {
                // A post-tessellation vertex function has no vertex / instance index (TessellationEvaluation has no
                // such built-ins; the instance reaches the control stage only). HLSLcc declares [[instance_id]] and
                // [[base_instance]] there without using them: such a parameter is left out (a variable holding 0).
                if (f.body && stmt_names(*f.body, p.name)) {
                    fail(p.loc, "[[" + role + "]] read in a post-tessellation vertex function is not supported");
                }
                fc_present = false;
            }
            ps.sym.k = Sym::Var;
            ps.sym.t = t;
            ps.spill = true;
            if (!fc_present) {
                ps.absent = true;
                psyms.push_back(std::move(ps));
                continue;
            }
        }
        // A resource parameter whose function constant is false stays bound (an unused slot): the code that would
        // use it is behind the same constant.
        ps.param_idx.push_back(pp.size());
        pp.push_back(q);
        psyms.push_back(std::move(ps));
    }

    // Entry function value, then its parameters (air_decode order).
    std::vector<uint32_t> pt;
    for (const auto& q : pp) pt.push_back(q.air);
    AirValue fv;
    fv.kind = AirValue::Global;
    fv.type_id = a_fn(air_t(ret_t_), pt);
    fv.name = f.name;
    fv.init_id = 0;  // a definition
    m_.entry_fn_val_idx = add_value(fv);
    m_.first_local_value = static_cast<uint32_t>(m_.values.size());
    std::vector<uint32_t> param_vals;
    for (size_t k = 0; k < pp.size(); ++k) {
        AirValue v;
        v.kind = AirValue::Param;
        v.type_id = pp[k].air;
        v.param_idx = static_cast<uint32_t>(k);
        param_vals.push_back(add_value(v));
        AirParamMeta meta = pp[k].meta;
        meta.arg_idx = static_cast<uint32_t>(k);
        m_.param_meta.push_back(meta);
    }

    // Body.
    cur_ = new_block();
    place(cur_);
    scopes_.emplace_back();
    for (auto& ps : psyms) {
        Sym s = ps.sym;
        if (s.k == Sym::StageIn) {
            for (size_t i : ps.param_idx) s.members.push_back(param_vals[i]);
            s.v = static_cast<uint32_t>(&ps - psyms.data());  // StageIn id
        } else if (ps.absent) {
            s.v = alloca_of(s.t);
            prologue_store(s.v, make_vec_const(s.t, std::vector<uint32_t>(width(s.t), make_scalar_const(sk(s.t), CNum{}))));
        } else if (ps.spill) {
            s.v = alloca_of(s.t);
            prologue_store(s.v, param_vals[ps.param_idx[0]]);
        } else {
            s.v = param_vals[ps.param_idx[0]];
        }
        declare(ps.loc, ps.name, s);
    }
    if (!f.body) fail(f.loc, "entry function without a body");
    stmt(*f.body);
    if (!blocks_[cur_].term) {
        if (ty(ret_t_).k == MType::Void) {
            AirInst r;
            r.rec_code = 10;
            terminate(std::move(r));
        } else {
            blocks_[cur_].term = true;
            blocks_[cur_].falls_off = true;
            blocks_[cur_].falls_loc = f.body->loc;
        }
    }
    scopes_.pop_back();
    finish_blocks(f.loc);
}

bool front_end(const std::string& source, const MslOptions& opts, Program& prog, std::string& err) {
    std::vector<std::pair<std::string, std::string>> defs = {
        {"__METAL_VERSION__", "230"}, {"__HAVE_FMA__", "1"}, {"__METAL_MACOS__", "1"}};
    defs.insert(defs.end(), opts.defines.begin(), opts.defines.end());
    std::string pre;
    if (!preprocess(source, defs, pre, err)) return false;
    std::vector<Token> toks;
    if (!tokenize(pre, toks, err)) return false;
    return parse_program(toks, prog, err);
}

ShaderStage stage_of(const std::string& q) {
    if (q == "vertex") return ShaderStage::Vertex;
    if (q == "fragment") return ShaderStage::Fragment;
    if (q == "kernel") return ShaderStage::Compute;
    return ShaderStage::Unknown;
}

}  // namespace

bool list_msl_entry_points(const std::string& source, const MslOptions& opts, std::vector<MslEntryPoint>& out,
                           std::string& err) {
    out.clear();
    Program prog;
    if (!front_end(source, opts, prog, err)) return false;
    for (const auto& f : prog.functions) {
        if (!f.qualifier.empty() && f.body) out.push_back({f.name, stage_of(f.qualifier)});
    }
    return true;
}

bool compile_msl_to_air(const std::string& source, const std::string& entry, const MslOptions& opts,
                        air::AirModule& out, MetallibFunction& out_fn, std::string& err) {
    err.clear();
    out = air::AirModule{};
    Program prog;
    if (!front_end(source, opts, prog, err)) return false;
    const FunctionDecl* fn = nullptr;
    for (const auto& f : prog.functions) {
        if (f.qualifier.empty() || !f.body) continue;
        if (entry.empty() ? fn != nullptr : f.name != entry) {
            if (entry.empty()) {
                err = loc_str(f.loc) + ": more than one entry point: name the one to compile";
                return false;
            }
            continue;
        }
        fn = &f;
    }
    if (fn == nullptr) {
        err = "1:1: entry point '" + entry + "' not found";
        return false;
    }
    const ShaderStage stage = stage_of(fn->qualifier);
    try {
        Compiler c(prog, out, opts.constants);
        c.compile(*fn, stage);
    } catch (const CompileError& e) {
        err = loc_str(e.loc) + ": " + e.msg;
        out = air::AirModule{};
        return false;
    }
    out_fn = MetallibFunction{};
    out_fn.name = fn->name;
    out_fn.stage = stage;
    return true;
}

bool compile_msl_to_spirv(const std::string& source, const std::string& entry, const MslOptions& opts,
                          std::vector<uint32_t>& out_spirv, MetallibFunction& out_fn, std::string& err) {
    air::AirModule mod;
    if (!compile_msl_to_air(source, entry, opts, mod, out_fn, err)) return false;
    if (!lower_air_module_to_spirv(out_fn, mod, out_spirv, err)) {
        err = "AIR lowering: " + err;
        return false;
    }
    return true;
}

// Packed MSL function: kMslMagic, then u32-length-prefixed strings: entry, define count (u32) and name / value pairs,
// source.
namespace {

constexpr char kMslMagic[8] = {'M', 'L', 'R', 'M', 'S', 'L', '0', '1'};

void put_u32(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i)));
}
void put_str(std::vector<uint8_t>& b, const std::string& s) {
    put_u32(b, static_cast<uint32_t>(s.size()));
    b.insert(b.end(), s.begin(), s.end());
}
bool get_u32(const std::vector<uint8_t>& b, size_t& p, uint32_t& v) {
    if (b.size() - p < 4) return false;
    v = static_cast<uint32_t>(b[p]) | (static_cast<uint32_t>(b[p + 1]) << 8) | (static_cast<uint32_t>(b[p + 2]) << 16) |
        (static_cast<uint32_t>(b[p + 3]) << 24);
    p += 4;
    return true;
}
bool get_str(const std::vector<uint8_t>& b, size_t& p, std::string& s) {
    uint32_t n = 0;
    if (!get_u32(b, p, n) || b.size() - p < n) return false;
    s.assign(reinterpret_cast<const char*>(b.data() + p), n);
    p += n;
    return true;
}

}  // namespace

bool is_msl_function(const MetallibFunction& fn) {
    return fn.bitcode.size() >= sizeof(kMslMagic) && std::memcmp(fn.bitcode.data(), kMslMagic, sizeof(kMslMagic)) == 0;
}

void make_msl_function(const std::string& source, const MslOptions& opts, const MslEntryPoint& entry,
                       MetallibFunction& out) {
    out = MetallibFunction{};
    out.name = entry.name;
    out.stage = entry.stage;
    out.bitcode.assign(kMslMagic, kMslMagic + sizeof(kMslMagic));
    put_str(out.bitcode, entry.name);
    put_u32(out.bitcode, static_cast<uint32_t>(opts.defines.size()));
    for (const auto& d : opts.defines) {
        put_str(out.bitcode, d.first);
        put_str(out.bitcode, d.second);
    }
    put_str(out.bitcode, source);
    // 32-byte id for the logs and dumps: four FNV-1a 64 lanes over the packed bytes, each with its own seed.
    for (int lane = 0; lane < 4; ++lane) {
        uint64_t h = 0xcbf29ce484222325ULL ^ (0x9e3779b97f4a7c15ULL * static_cast<uint64_t>(lane + 1));
        for (uint8_t c : out.bitcode) {
            h ^= c;
            h *= 0x100000001b3ULL;
        }
        for (int i = 0; i < 8; ++i) out.hash[static_cast<size_t>(lane * 8 + i)] = static_cast<uint8_t>(h >> (8 * i));
    }
}

bool unpack_msl_function(const MetallibFunction& fn, std::string& source, std::string& entry, MslOptions& opts) {
    if (!is_msl_function(fn)) return false;
    size_t p = sizeof(kMslMagic);
    uint32_t n = 0;
    if (!get_str(fn.bitcode, p, entry) || !get_u32(fn.bitcode, p, n)) return false;
    opts.defines.clear();
    for (uint32_t i = 0; i < n; ++i) {
        std::pair<std::string, std::string> d;
        if (!get_str(fn.bitcode, p, d.first) || !get_str(fn.bitcode, p, d.second)) return false;
        opts.defines.push_back(std::move(d));
    }
    return get_str(fn.bitcode, p, source) && p == fn.bitcode.size();
}

bool compile_msl_function_to_spirv(const MetallibFunction& fn, std::vector<uint32_t>& out_spirv, std::string& err) {
    std::string source, entry;
    MslOptions opts;
    MetallibFunction inner;
    std::vector<FunctionConstantValue> constants;
    const bool specialized = split_specialized_function(fn, &constants, &inner);
    if (!unpack_msl_function(specialized ? inner : fn, source, entry, opts)) {
        err = "packed MSL function is damaged";
        return false;
    }
    opts.constants = std::move(constants);
    air::AirModule mod;
    MetallibFunction compiled;
    if (!compile_msl_to_air(source, entry, opts, mod, compiled, err)) return false;
    compiled.hash = fn.hash;
    if (!lower_air_module_to_spirv(compiled, mod, out_spirv, err)) {
        err = "AIR lowering: " + err;
        return false;
    }
    return true;
}

}  // namespace machlator::gfx::metal::msl
