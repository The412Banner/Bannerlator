// Decoded AIR of one Metal function (LLVM 15+ bitcode inside a metallib) and the passes that work on the module
// before the lowering to SPIR-V (air_lower.hpp):
//   air_decode.cpp       bitcode -> AirModule (types, values, metadata, the entry function's instructions);
//   air_layout.cpp       memory layout of AIR types (LLVM DataLayout of the AIR target);
//   air_const_hoist.cpp  uniform constant-load chains moved to the top of the entry block;
//   air_rt_link.cpp      ray tracing: linked functions merged and inlined into a ray generation kernel.
// Split out of air_to_spirv.cpp in 0.1.231 (docs/runtime-audit.md, phase 5, S16).

#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "metal_shaders.hpp"

namespace machlator::gfx::metal::air {

// LLVM IR Type model decoded from TYPE_BLOCK_ID (17)
struct AirType {
    enum Kind {
        Void,
        Bool,
        Int,
        Half,
        Float,
        Double,
        Pointer,
        Array,
        Vector,
        Struct,
        Function,
        Metadata,
        Opaque,
    };
    Kind kind = Void;
    uint32_t bits = 0;
    uint32_t count = 0;
    uint32_t pointee = 0;
    uint32_t addrspace = 0;
    bool is_opaque_ptr = false;
    bool packed = false;
    std::string name;
    std::vector<uint32_t> elems;  // struct fields, or function [ret, params...]
};

struct AirValue {
    enum Kind { Const, Global, Param, Inst };
    Kind kind = Const;
    uint32_t type_id = 0;
    bool is_null = false;
    bool is_undef = false;
    int64_t i_val = 0;
    uint64_t u_val = 0;
    double f_val = 0.0;
    std::vector<uint64_t> data_words;
    std::vector<uint32_t> elems;
    std::string name;
    uint64_t strtab_off = 0;
    uint64_t strtab_len = 0;
    uint32_t addrspace = 0;
    uint32_t init_id = 0;   // 1-based into value list for globals
    uint32_t param_idx = 0;
    uint32_t spv_id = 0;
    uint32_t spv_type = 0;  // actual SPIR-V type (e.g. u64 for PhysicalStorageBuffer ptrs)
    uint32_t guarded_spv_id = 0;  // guard_addr()-validated BDA base pointer SSA id (0 = not pre-guarded)
    uint32_t guarded_off = 0;     // accumulated non-negative byte offset from guarded root (<= kMaxGuardedOffset)
    uint32_t guarded_root = 0;    // the guard_addr() result guarded_spv_id derives from (guarded_spv_id = root + guarded_off)
    // Dynamic part of a guarded pointer: u32 word index (already masked by guard_mask), 0 = none. Then
    // guarded_spv_id = guarded_root + 4 * guarded_dyn + guarded_off.
    uint32_t guarded_dyn = 0;
    // guarded_dyn may hold a negative (two's complement) word index: some GEP index was not provably non-negative.
    // Then guarded_dyn_base = guarded_root + sext64(4 * guarded_dyn) (u64 id) and loads use it as their base
    // (Turnip zero-extends the 32-bit offset of a root-relative access).
    bool guarded_dyn_signed = false;
    uint32_t guarded_dyn_base = 0;
    // u32 mask of the root's dynamic word offsets: ~0 when the root is a real address, kDynNullWordMask when it was
    // redirected into the null buffer (keeps root + offset inside its zero region). 0 = unknown (no dynamic path).
    uint32_t guard_mask = 0;
    bool is_physical_ptr = false;
    uint32_t local_alloca_elem_air_type = 0;
    uint32_t ce_rec_code = 0;            // Non-zero for CONSTANTS_BLOCK_ID ConstantExprs (CE_BINOP/CE_CAST/CE_GEP)
    uint32_t ce_opcode = 0;              // CE_BINOP / CE_CAST sub-opcode
    uint32_t ce_src_elem_ty = UINT32_MAX;  // CE_GEP source element type or CE_CAST source type
};

struct AirInst {
    uint32_t bb_idx = 0;
    uint32_t val_idx = 0;  // ~0u if void
    uint32_t rec_code = 0;
    uint32_t op_kind = 0;  // binop/cast/cmp sub-opcode
    uint32_t explicit_type = 0;
    uint32_t callee_val_idx = ~0u;
    uint32_t align = 0;  // LOAD / STORE: alignment in bytes the record states (0 = none given: the type's ABI alignment)
    std::vector<uint32_t> args;
    std::vector<uint32_t> indices;  // extractval/insertval
    std::vector<std::pair<int64_t, uint32_t>> phi_incoming;  // (signed val/rel, bb)
    std::vector<std::pair<uint64_t, uint32_t>> switch_cases;
};

struct AirParamMeta {
    uint32_t arg_idx = 0;
    std::string semantic;     // "air.position", "air.vertex_id", "air.buffer", "air.indirect_buffer", etc.
    std::string unknown;      // first "air.*" attribute when it is not a semantic we materialize (logged)
    uint32_t location_idx = UINT32_MAX;
    bool unused = false;
    std::string type_name;    // air.arg_type_name ("float4", "uint2", "int", ...): signedness of vertex inputs
    // [[stage_in]] fragment inputs: the [[user(name)]] they link by and their interpolation qualifiers.
    std::string user_name;
    bool interp_flat = false;
    bool interp_no_perspective = false;
    bool interp_centroid = false;
    bool interp_sample = false;
    // [[buffer(n)]] argument buffer (air.indirect_buffer): its members as air.struct_type_info lists them, for
    // MTLArgumentEncoder (metal_runtime_arg_encoder.inl). size / align: air.arg_type_size / air.arg_type_align_size.
    struct ArgBufMember {
        uint32_t offset = 0;    // byte offset in the argument buffer
        uint32_t size = 0;      // bytes of one element
        uint32_t id = UINT32_MAX;  // [[id(n)]] (air.location_index of its air.indirect_argument); UINT32_MAX = plain data
        uint32_t count = 1;     // array length: element i has id + i, at offset + i * size
        std::string kind;       // "air.buffer", "air.texture", "air.sampler", ... ("" = plain data)
        std::string name;
    };
    std::vector<ArgBufMember> arg_members;
    uint32_t arg_size = 0;
    uint32_t arg_align = 0;
};

// The layout of the argument buffer a function reads at [[buffer(index)]]: false when the function has no argument
// buffer there (a plain buffer, or nothing) or its bitcode cannot be decoded (`err`).
bool air_argument_buffer_layout(const MetallibFunction& fn, uint32_t buffer_index, AirParamMeta& out, std::string& err);

struct AirOutputMeta {
    uint32_t field_idx = 0;
    std::string semantic;     // "air.position", "air.render_target"
    uint32_t render_target = 0;
    uint32_t rt_index = 0;    // [[color(n), index(i)]]: 1 = second source of dual-source blending
    std::string arg_name;
    std::string type_name;        // air.arg_type_name ("float4", "uint", "int2", ...)
    std::string depth_qualifier;  // air.depth: "air.depth_any" / "air.depth_greater" / "air.depth_less"
    std::string user_name;        // air.vertex_output: the [[user(name)]] the fragment stage links by
    uint32_t clip_array_size = 0; // air.clip_distance: air.clip_distance_array_size
    bool invariant = false;       // [[position, invariant]] (air.invariant)
    std::string unknown;          // first air.* attribute of the output the translator does not handle (logged)
};

struct AirMdNode {
    bool is_str = false;
    bool is_val = false;
    std::string str;
    uint32_t val_type = 0;
    uint32_t val_idx = 0;
    std::vector<uint32_t> elems;  // 1-based indices into md_nodes
};

struct AirModule {
    uint32_t version = 2;
    std::string strtab;
    std::vector<AirType> types;
    std::vector<AirValue> values;
    std::vector<AirMdNode> md_nodes;
    std::unordered_map<std::string, std::vector<uint32_t>> named_md;

    uint32_t entry_fn_val_idx = ~0u;
    uint32_t first_local_value = 0;  // values below it are module-level; the entry function's parameters start here
    ShaderStage stage = ShaderStage::Unknown;
    std::vector<AirParamMeta> param_meta;
    std::vector<AirOutputMeta> output_meta;
    // [[early_fragment_tests]] on the fragment function (a string after the inputs node of !air.fragment).
    bool early_fragment_tests = false;
    // Post-tessellation vertex function: !{!"air.patch", !"triangle"|"quad", !"air.patch_control_point", i32 N}
    // after the inputs node of !air.vertex (patch_type 1 = triangle, 2 = quad; 0 = a plain vertex function), and
    // the fields of its patch_control_point_input in list order -- the order of the struct MTL_CONTROL_POINT_FN
    // returns (Lies of P: 211 functions in LiesofP_Chunk0 SM5.3).
    uint32_t patch_type = 0;
    uint32_t patch_cps = 0;
    struct PatchCpInput {
        uint32_t location = 0;
        std::string type_name;
    };
    std::vector<PatchCpInput> patch_cp_inputs;

    uint32_t num_bbs = 0;
    std::vector<AirInst> insts;
    // insts[0 .. entry_uniform_prefix) are the uniform constant-load chain members hoist_uniform_constant_loads put at
    // the top of the entry block (pure, read-only, the same value in every invocation).
    uint32_t entry_uniform_prefix = 0;
    // Forward references (an operand defined later in bitcode order; legal when its block dominates the use
    // but is laid out after it): the record carries the operand's type, kept here until the value exists.
    std::unordered_map<uint32_t, uint32_t> fwd_ref_types;
    bool has_fwd_ref = false;  // a non-phi operand references a later value: emit in dominator order

    // Function constants. !air.function_constants lists them as {global, !"type", !"name", i32 index, i1}; the global
    // (`<name>.MTL_FC_INIT_<index>_<type>`, addrspace(2), externally_initialized, undef) is what the code loads and
    // what air.is_function_constant_defined(ptr) asks about. fc_values: the values of a specialised function
    // (make_specialized_function, metal_shaders.hpp); fc_defined: the globals that got one.
    std::vector<FunctionConstantValue> fc_values;
    std::unordered_set<uint32_t> fc_globals;
    std::unordered_set<uint32_t> fc_defined;
    // Globals whose initializer is replaced, as bit patterns of their scalar / vector components: the function
    // constants (their value, or 0 when undefined) and the globals the module's static initializer (a function in
    // section "air.static_init", run by Metal when the function is created) stores to, evaluated here.
    std::unordered_map<uint32_t, std::vector<uint64_t>> global_init_words;
};

// Decodes the function's bitcode (fn.air_bitcode) into `mod`; false with the reason in out_error.
bool decode_air_module(const MetallibFunction& fn, AirModule& mod, std::string& out_error);

// Alignment, alloc size (the stride of a GEP index) and struct field offset of an AIR type, in bytes.
uint64_t air_type_align(const AirModule& mod, uint32_t tid, int depth = 0);
uint64_t air_type_byte_size(const AirModule& mod, uint32_t tid, int depth = 0);
uint64_t air_struct_field_offset(const AirModule& mod, uint32_t tid, uint32_t field_idx);

// Moves the entry block's uniform constant-load chains to its top (sets mod.entry_uniform_prefix).
void hoist_uniform_constant_loads(AirModule& mod, const std::string& fn_name);

// Ray generation kernels: merges the linked functions into the kernel's module and inlines them; air.intersect
// becomes mlr.rq.* ray query calls. linked_uses (optional) counts the uses of each linked function.
bool rt_link(AirModule& k, const std::vector<const MetallibFunction*>& linked, std::string& err,
             std::vector<uint32_t>* linked_uses);

// Vertex functions of Metal Shader Converter that read their attributes through a linked stage-in function (a call of
// the declaration "<name>.MTL_VISIBLE_FN_REF"): merges the pipeline's linked functions into the module and puts a copy
// of the body of the one named <name> in place of every such call. A module without such calls is left as it is.
bool stage_in_link(AirModule& k, const std::vector<const MetallibFunction*>& linked, std::string& err,
                   std::vector<uint32_t>* linked_uses);

}  // namespace machlator::gfx::metal::air

namespace machlator::gfx::metal {

// Lowers a module that was built, not decoded (the MSL source compiler, msl_to_air.hpp) to SPIR-V: the same passes as
// lower_air_bitcode_to_spirv (metal_shaders.hpp) after the decode step. fn gives the function's name and stage
// (its bitcode is not read).
bool lower_air_module_to_spirv(const MetallibFunction& fn, const air::AirModule& mod, std::vector<uint32_t>& out_spirv,
                               std::string& out_error);

}  // namespace machlator::gfx::metal
