// MSL source compiler: Metal Shading Language text -> AirModule (air_module.hpp) -> SPIR-V through the existing
// AIR lowering (lower_air_module_to_spirv). For games that hand the driver MSL source (newLibraryWithSource:) instead
// of a metallib -- Unity's HLSLcc output first (Disco Elysium, Unity 2020.3).
//
// Stages:
//   msl_preprocess.cpp  #define / #if / #include (built in) -- line structure kept for diagnostics;
//   msl_lexer.cpp       tokens with line:column;
//   msl_parser.cpp      syntax tree of the subset (msl_parser.hpp);
//   msl_to_air.cpp      types, implicit conversions, Metal buffer layout, and the AirModule the AIR decoder
//                       would produce for the same function compiled by Apple's compiler: values, instructions in
//                       basic blocks (locals as allocas, loads / stores, GEPs into buffers, swizzles as shuffles,
//                       air.* calls for the standard library and textures), parameter and output metadata.
//
// Own implementation (no clang / LLVM). The subset is what generators emit for vertex and fragment functions;
// a construct outside it fails the compilation with "line:col: message" -- never a silent stub.

#pragma once

#include <string>
#include <utility>
#include <vector>

#include "air_module.hpp"
#include "metal_shaders.hpp"

namespace machlator::gfx::metal::msl {

struct MslOptions {
    // Extra object-like macros (MTLCompileOptions.preprocessorMacros, or what the engine prepends), after the
    // built-in __METAL_VERSION__ / __HAVE_FMA__ / __METAL_MACOS__.
    std::vector<std::pair<std::string, std::string>> defines;
    // Function constant values (newFunctionWithName:constantValues:): `constant T x [[function_constant(i)]]` takes
    // the value given for index i (or name x); without one it is undefined: is_function_constant_defined(x) is
    // false, a parameter with [[function_constant(x)]] does not exist, and reading x gives 0 (logged).
    std::vector<FunctionConstantValue> constants;
};

struct MslEntryPoint {
    std::string name;
    ShaderStage stage = ShaderStage::Unknown;
};

// Entry points (vertex / fragment / kernel functions) of a source, in source order.
bool list_msl_entry_points(const std::string& source, const MslOptions& opts, std::vector<MslEntryPoint>& out,
                           std::string& err);

// Compiles the entry point `entry` (empty: the source's only one) into `out` and fills out_fn's name and stage
// (no bitcode) for lower_air_module_to_spirv. False with "line:col: message" in `err`.
bool compile_msl_to_air(const std::string& source, const std::string& entry, const MslOptions& opts,
                        air::AirModule& out, MetallibFunction& out_fn, std::string& err);

// The whole pipeline: compile_msl_to_air + lower_air_module_to_spirv.
bool compile_msl_to_spirv(const std::string& source, const std::string& entry, const MslOptions& opts,
                          std::vector<uint32_t>& out_spirv, MetallibFunction& out_fn, std::string& err);

// A library made from source (newLibraryWithSource:) holds one MetallibFunction per entry point whose `bitcode` packs
// the source, the defines and the entry name behind the magic "MLRMSL01" (and `hash` is derived from those bytes): the
// shader disk cache then keys it by text + options + entry like any metallib function, and translate_air_to_spirv
// compiles it with compile_msl_function_to_spirv (which also takes such a function specialised with function constant
// values, make_specialized_function in metal_shaders.hpp).
bool is_msl_function(const MetallibFunction& fn);
void make_msl_function(const std::string& source, const MslOptions& opts, const MslEntryPoint& entry,
                       MetallibFunction& out);
bool unpack_msl_function(const MetallibFunction& fn, std::string& source, std::string& entry, MslOptions& opts);
bool compile_msl_function_to_spirv(const MetallibFunction& fn, std::vector<uint32_t>& out_spirv, std::string& err);

// [[user(name)]] of a varying -> the name the lowering assigns a Location by (air_lower.hpp varying_location):
// Unity's semantics (TEXCOORD0-13, INTERP0-19, COLOR0-3, NORMAL0, SV_InstanceID0, ...) become locn0..locn22; other
// names stay.
std::string varying_link_name(const std::string& user_name);

}  // namespace machlator::gfx::metal::msl
