// AIR -> SPIR-V lowering of one decoded function (lower_air_bitcode_to_spirv, metal_shaders.hpp).
//
// Until 0.1.231 this was one 6800-line function whose helpers were lambdas sharing its locals. The locals are
// now members of AirLowering and the lambdas its member functions, spread over air_lower*.cpp by topic:
//   air_lower.cpp            run() and its phases, types (map_type), values (get_val), the instruction loop;
//   air_lower_interface.cpp  stage inputs / outputs, kernel parameters, compute built-ins, grid clip, RET;
//   air_lower_memory.cpp     pointer guard, read-only / StageArgs loads, local pointers, GEP / LOAD / STORE;
//   air_lower_cfg.cpp        block-order structure, structurizer plan and its execution, BR / PHI / SWITCH;
//   air_lower_ops.cpp        arithmetic, comparisons, casts, vector / aggregate operations;
//   air_lower_textures.cpp   textures, samplers, storage images and their built-in functions;
//   air_lower_builtins.cpp   the built-in function table (kBuiltins) and the other built-in functions.
// A member keeps the name the local had, and its initialisation stays where the declaration was, so the
// phases run the same statements in the same order (SPIR-V ids are allocated in that order: the output is
// byte-identical to the single function's, checked over both shader caches of the game).

#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "air_cfg_struct.hpp"
#include "air_module.hpp"
#include "metal_shaders.hpp"

namespace machlator::gfx::metal::air {


// SPIR-V constants (SPIR-V 1.5 / Vulkan 1.2)
constexpr uint32_t kSpvCapShader = 1;
constexpr uint32_t kSpvCapFloat16 = 9;
constexpr uint32_t kSpvCapInt64 = 11;
constexpr uint32_t kSpvCapInt16 = 22;
constexpr uint32_t kSpvCapInt8 = 39;
constexpr uint32_t kSpvCapRuntimeDescriptorArray = 5302;
constexpr uint32_t kSpvCapSampledImageArrayNonUniformIndexing = 5307;
constexpr uint32_t kSpvCapPhysicalStorageBufferAddresses = 5347;

constexpr uint32_t kSpvAddrPhysicalStorageBuffer64 = 5348;
constexpr uint32_t kSpvMemGLSL450 = 1;

constexpr uint32_t kSpvStorageUniformConstant = 0;
constexpr uint32_t kSpvStorageInput = 1;
constexpr uint32_t kSpvStorageOutput = 3;
constexpr uint32_t kSpvStoragePrivate = 6;
constexpr uint32_t kSpvStorageFunction = 7;
constexpr uint32_t kSpvStoragePushConstant = 9;
constexpr uint32_t kSpvStoragePhysicalStorageBuffer = 5349;

constexpr uint32_t kSpvDecBlock = 2;
constexpr uint32_t kSpvDecBuiltIn = 11;
constexpr uint32_t kSpvDecLocation = 30;
constexpr uint32_t kSpvDecBinding = 33;
constexpr uint32_t kSpvDecDescriptorSet = 34;
constexpr uint32_t kSpvDecOffset = 35;
constexpr uint32_t kSpvDecNonUniform = 5300;

constexpr uint32_t kSpvBuiltInPosition = 0;
constexpr uint32_t kSpvBuiltInFragCoord = 15;
constexpr uint32_t kSpvBuiltInWorkgroupId = 26;
constexpr uint32_t kSpvBuiltInLocalInvocationId = 27;
constexpr uint32_t kSpvBuiltInGlobalInvocationId = 28;
constexpr uint32_t kSpvBuiltInVertexIndex = 42;
constexpr uint32_t kSpvBuiltInInstanceIndex = 43;

constexpr uint64_t kTexGpuIdBase = 0x10000001ULL;
constexpr uint64_t kSmpGpuIdBase = 0x20000001ULL;
// Must match kMaxBindlessTextures / kMaxBindlessSamplers in metal_runtime.cpp (powers of two).
constexpr uint64_t kBindlessTextureSlots = 65536;
constexpr uint64_t kBindlessSamplerSlots = 1024;
// StageArgs layout shared with metal_runtime.cpp: buffers[32] (u64) @0, textures[64] (u32) @256,
// samplers[16] (u32) @512, grid_size[4] (u32, dispatchThreads clip; 0 = none) @576.
constexpr uint64_t kStageArgsGridOffset = 576;
constexpr uint32_t kSpvStorageWorkgroup = 4;

// A value that is the same pointer as `s` (freeze, pointer bitcast) shares its guard.
inline void copy_guard(AirValue& d, const AirValue& s) {
    d.guarded_spv_id = s.guarded_spv_id;
    d.guarded_off = s.guarded_off;
    d.guarded_root = s.guarded_root;
    d.guarded_dyn = s.guarded_dyn;
    d.guarded_dyn_signed = s.guarded_dyn_signed;
    d.guarded_dyn_base = s.guarded_dyn_base;
    d.guard_mask = s.guard_mask;
}

// Metal links vertex outputs to fragment inputs by their [[user(name)]] string, not by position: a fragment shader
// may read any subset of what the vertex shader writes (fs:e914 reads texcoord0..4 and texcoord6, the static
// library pairs sys_texcoord0 with texcoord1..3). Vulkan links by Location, so both stages derive the Location
// from the name alone. Before that both stages counted positionally, so every fragment shader that skips
// a name (138 in the main cache, 47 in the static one) read its later inputs from the wrong vertex output
// (fixed in shader cache v32).
// Names in the game's shaders (vertex-output / fragment-input survey of both metallib corpora): texcoord0..12,
// sys_texcoord0, sys_texoord0 (sic) and the vertex-only copy sv_clipdistance0. Locations stay at or below 30
// (Adreno 825 / Turnip: maxFragmentInputComponents = 124). Unknown names return UINT32_MAX (the caller logs them).
inline uint32_t varying_location(const std::string& name) {
    struct Prefix {
        const char* prefix;
        uint32_t base, count;
    };
    // Lies of P (UE4 hlslcc): every varying is [[user(locnN)]], N = 0..12 in its metallibs. A shader uses one naming
    // scheme or the other, so locnN shares Locations 0..19 with texcoordN. Up to cache v52 these names were unknown:
    // each stage numbered them from kVaryingFallbackBase in its own order, so a fragment shader reading a subset of
    // the vertex outputs read the wrong ones (Slate UV from the position varying: a uniformly grey screen).
    // locn20..30: the MSL source compiler's names for Unity semantics beyond the first twenty (msl_to_air.cpp
    // varying_link_name); no metallib of the games has a locn above 12.
    static const Prefix kPrefixes[] = {{"texcoord", 0, 20},    {"locn", 0, 31},        {"sys_texcoord", 20, 2},
                                       {"sys_texoord", 22, 2}, {"sv_clipdistance", 24, 2}};
    // Control (Metal shader converter: [[user(<D3D semantic><index>)]]): the Direct3D semantics besides TEXCOORDn.
    // Up to 0.1.95 they were unknown and each stage numbered them from kVaryingFallbackBase in its own order, so a
    // fragment shader whose input list differs from its vertex shader's output list read the wrong varyings (its
    // renderinstance0, the per-instance index, from another output). Seen in the 0.1.94 log (logs095): normal0 634,
    // tangent0/binormal0 555, renderinstance0 456, color0 267, color1 165, ambient_light0 31, vc0 12, instanceid0 8,
    // psize0 4 shaders; no texcoord above 19. They take 20..29: a shader mixes them with texcoordN only, never with
    // Cyberpunk's sys_texcoord / sv_clipdistance names (a clash would still be caught and logged by the caller).
    // A/B: kTranslatorAbLegacyVaryings.
    static const Prefix kD3dPrefixes[] = {{"normal", 20, 1},         {"tangent", 21, 1}, {"binormal", 22, 1},
                                          {"color", 23, 2},          {"renderinstance", 25, 1},
                                          {"ambient_light", 26, 1},  {"vc", 27, 1},      {"instanceid", 28, 1},
                                          {"psize", 29, 1}};
    // Metal shader converter names a varying with an interpolation qualifier <semantic><index>_<qualifier><n> (RoboCop:
    // texcoord10_centroid0, texcoord11_centroid0). It takes the Location of <semantic><index>: one stage cannot have
    // both. Up to 0.4.4 such names were unknown and hashed into kVaryingHashBase..30, where the stage's other unknown
    // names (particle_velocity0, primitive_id0...) pushed them aside, to another Location in each stage (logs 090133 /
    // 090310: 256 / 80 "Location is taken"). A/B: kTranslatorAbLegacyVaryings.
    if (!(translator_ab() & kTranslatorAbLegacyVaryings)) {
        size_t us = 1;
        while (us < name.size() && !(name[us] == '_' && name[us - 1] >= '0' && name[us - 1] <= '9')) ++us;
        if (us < name.size()) {
            size_t q = name.size();
            while (q > us + 1 && name[q - 1] >= '0' && name[q - 1] <= '9') --q;
            const std::string qual = name.substr(us + 1, q - us - 1);
            static const char* const kQualifiers[] = {"centroid", "sample", "noperspective", "centroid_noperspective",
                                                      "sample_noperspective"};
            for (const char* k : kQualifiers) {
                if (qual == k) return varying_location(name.substr(0, us));
            }
        }
    }
    size_t d = name.size();
    while (d > 0 && name[d - 1] >= '0' && name[d - 1] <= '9') --d;
    if (d == name.size() || name.size() - d > 3) return UINT32_MAX;
    const uint32_t n = static_cast<uint32_t>(std::stoul(name.substr(d)));
    for (const auto& p : kPrefixes) {
        if (name.compare(0, d, p.prefix) == 0 && std::strlen(p.prefix) == d && n < p.count) return p.base + n;
    }
    if (!(translator_ab() & kTranslatorAbLegacyVaryings)) {
        for (const auto& p : kD3dPrefixes) {
            if (name.compare(0, d, p.prefix) == 0 && std::strlen(p.prefix) == d && n < p.count) return p.base + n;
        }
    }
    return UINT32_MAX;
}
constexpr uint32_t kVaryingMaxLocation = 30;
// kTranslatorAbLegacyVaryings only: the first Location of the names varying_location() does not know.
constexpr uint32_t kVaryingFallbackBase = 26;
// Names varying_location() does not know take a Location derived from the name: kVaryingHashBase + hash % the rest.
constexpr uint32_t kVaryingHashBase = 20;

// Locations of one stage's [[user(name)]] varyings, in the order of `names` (UINT32_MAX: no Location left). Both
// stages must reach the same Location for a name while their name lists differ (a fragment shader reads a subset),
// so nothing here depends on the order or on the position of a name:
//   1. names varying_location() knows take its Location;
//   2. the others, in name order, take the one their hash picks among kVaryingHashBase..kVaryingMaxLocation.
// Up to 0.2.33 step 2 numbered the unknown names from 26 in declaration order, per stage: Unity's shader graph names
// (INTERP0..12, CUSTOM_INSTANCE_ID0) met at one Location only when both stages listed exactly the same names, and a
// stage with more than five of them lost the rest (Combat Master, Death Must Die, Dredge, Saleblazers: no scene, or
// a scene with wrong UVs).
// `clashed` (optional) marks the names that did not get the Location their name alone gives: a taken one (two names
// of one Location in the stage). Those may differ between the stages; the caller logs them.
inline std::vector<uint32_t> assign_varying_locations(const std::vector<std::string>& names,
                                                      std::vector<bool>* clashed = nullptr) {
    std::vector<uint32_t> locs(names.size(), UINT32_MAX);
    if (clashed) clashed->assign(names.size(), false);
    uint32_t used = 0;
    std::vector<size_t> rest;
    for (size_t i = 0; i < names.size(); ++i) {
        const uint32_t loc = varying_location(names[i]);
        if (loc <= kVaryingMaxLocation && !(used & (1u << loc))) {
            locs[i] = loc;
            used |= 1u << loc;
        } else {
            rest.push_back(i);
            if (clashed && loc <= kVaryingMaxLocation) (*clashed)[i] = true;
        }
    }
    if (translator_ab() & kTranslatorAbLegacyVaryings) {
        // The numbering before the fix: from kVaryingFallbackBase, in declaration order.
        uint32_t next = kVaryingFallbackBase;
        for (size_t i : rest) {
            while (next <= kVaryingMaxLocation && (used & (1u << next))) ++next;
            if (next > kVaryingMaxLocation) break;
            locs[i] = next;
            used |= 1u << next;
            if (clashed) (*clashed)[i] = true;
        }
        return locs;
    }
    std::stable_sort(rest.begin(), rest.end(), [&](size_t a, size_t b) { return names[a] < names[b]; });
    const uint32_t span = kVaryingMaxLocation - kVaryingHashBase + 1;
    for (size_t i : rest) {
        uint32_t h = 2166136261u;  // FNV-1a
        for (unsigned char c : names[i]) h = (h ^ c) * 16777619u;
        uint32_t loc = UINT32_MAX;
        for (uint32_t step = 0; step < span && loc == UINT32_MAX; ++step) {
            const uint32_t s = kVaryingHashBase + (h % span + step) % span;
            if (!(used & (1u << s))) {
                loc = s;
                if (step != 0 && clashed) (*clashed)[i] = true;
            }
        }
        for (uint32_t s = kVaryingHashBase; s-- > 0 && loc == UINT32_MAX;) {
            if (!(used & (1u << s))) {
                loc = s;
                if (clashed) (*clashed)[i] = true;
            }
        }
        if (loc == UINT32_MAX) continue;
        locs[i] = loc;
        used |= 1u << loc;
    }
    return locs;
}
// Drivers without shaderClipDistance (Mali; clip_distance_emulated()): every vertex shader writes its first 4
// [[clip_distance]] values (1.0 = keep where it has none) to a vec4 at this Location, and every fragment shader reads
// it and demotes the fragment when a value is negative. Above kVaryingMaxLocation, so no game varying uses it.
constexpr uint32_t kClipEmulLocation = 31;
constexpr uint32_t kClipEmulMax = 4;

// Integer varyings (air.arg_type_name "uint", "int2", "bool", "ushort4", ...) travel as flat uvec4 in both stages;
// the 32-bit lanes carry the AIR value's bits. "float*" / "half*" travel as vec4.
inline bool varying_is_int(const std::string& type_name) {
    return !type_name.empty() && type_name.rfind("float", 0) != 0 && type_name.rfind("half", 0) != 0;
}

class AirLowering {
public:
    AirLowering(const MetallibFunction& fn, std::vector<uint32_t>& out_spirv, std::string& out_error,
                const std::vector<const MetallibFunction*>* linked, std::vector<uint32_t>* linked_uses)
        : fn(fn), out_spirv(out_spirv), out_error(out_error), linked(linked), linked_uses(linked_uses) {}
    // A module built without bitcode (the MSL source compiler, msl_to_air.hpp): begin() copies it instead of
    // decoding fn.bitcode; fn supplies the name and the stage.
    AirLowering(const MetallibFunction& fn, const AirModule& prebuilt, std::vector<uint32_t>& out_spirv,
                std::string& out_error)
        : fn(fn), out_spirv(out_spirv), out_error(out_error), linked(nullptr), linked_uses(nullptr),
          prebuilt(&prebuilt) {}

    // Lowers the function: true with the module in out_spirv, false with the reason in out_error.
    bool run();

private:
    // One entry of the built-in function table (kBuiltins, air_lower_builtins.cpp): `lower` returns false when
    // the call is not its function (callee name or another condition), otherwise it lowers the call.
    struct Builtin {
        const char* names;
        bool (AirLowering::*lower)(const AirInst& inst, const std::string& cname);
    };
    static const Builtin kBuiltins[];

    // Nested types (function-local types until 0.1.231).

    enum class FragOut : uint8_t { None, Float, UInt, SInt, Depth, SampleMask };

    enum class VsOut : uint8_t { Float, UInt, Clip, Layer, PointSize };  // Layer: BuiltIn Layer / ViewportIndex (scalar int)

    struct FragInputVar {
        uint32_t var = 0;
        bool is_int = false;  // flat uvec4 carrying the AIR value's bits
    };

    struct VertexInputVar {
        uint32_t var = 0;
        uint32_t type = 0;  // v4f32 / v4u32 / v4i32
        bool is_int = false;
        bool is_signed = false;
    };

    // Picks the binding-0 view matching the AIR call's element type: {image type, variable, texel type}.
    struct Tex2DView {
        uint32_t img_t, var, texel_t;
        bool is_int;
    };

    // Level-of-detail / offset operands of an air.sample_texture_* call. AIR layouts (every signature in the
    // shadermetal + staticshadermetal corpora, collected with tools/air_call_sigs.py):
    //   2d[_array]:    (tex, smp, float2, [layer,] i1, int2 offset, i1 is_level, float level_or_bias, float min_lod, i32)
    //   3d:            (tex, smp, float3,          i1, int3 offset, i1 is_level, float level_or_bias, float min_lod, i32)
    //   cube_array:    (tex, smp, float3, layer,                    i1 is_level, float level_or_bias, float min_lod, i32)
    //   2d_array_grad: (tex, smp, float2, layer, float2 dPdx, float2 dPdy, float min_lod, i1, int2 offset, i32)
    // is_level = true is level(x) (every vertex/compute call), false is bias(x) (implicit LOD, fragment only:
    // the game's global TAA mip bias). Offsets are compile-time constants (ConstOffset). Returns the opcode
    // (OpImageSampleImplicitLod / ExplicitLod) and the image-operand words (mask first, may be empty).
    struct SampleLod {
        uint32_t opcode = 88;
        std::vector<uint32_t> ops;
        bool min_lod = false;  // a min_lod_clamp the lowering does not translate: the caller fails the translation
    };
    bool min_lod_logged = false;  // a min_lod_clamp of this shader was ignored and logged (sample_lod)

    struct PendingPhi {
        size_t op_start = 0;
        std::vector<std::pair<int64_t, uint32_t>> incoming;
    };

    // Track Private/Function access-chain chains
    struct LocalPtrRef {
        uint32_t spv_ptr = 0;
        uint32_t elem_spv_type = 0;
        uint32_t storage = kSpvStorageFunction;
        uint32_t elem_air_type = UINT32_MAX;  // AIR pointee type (UINT32_MAX = unknown)
    };

    // Root variable and access-chain indices behind every local pointer. A pointer that picks one of
    // several locals at run time (LLVM `phi`/`select` of two allocas' GEPs, e.g. fs:6da953332021) cannot
    // stay a SPIR-V pointer: logical Function/Private pointers may not be phi'd or selected (VariablePointers
    // covers StorageBuffer/Workgroup only). Such a value becomes a MultiLocalPtr: a candidate index plus a
    // shared index list, and every load/store through it expands to one access chain per root.
    struct LocalPtrPath {
        uint32_t root = 0;       // OpVariable id
        uint32_t root_type = 0;  // its pointee spv type
        std::vector<uint32_t> idxs;
        std::vector<uint32_t> idx_types;  // spv type of each index id
        uint32_t last_count = 0;  // elements of the array / vector idxs.back() indexes (0: none, or a struct field)
        // When idxs.back() is a struct field: that struct (AIR type id) and the field. Pointer arithmetic on a field
        // pointer steps to a following field of the same type (emit_local_gep). UINT32_MAX = not a field.
        uint32_t last_struct = UINT32_MAX;
        uint32_t last_field = 0;
    };

    struct MultiLocalPtr {
        uint32_t sel = 0;  // u32 candidate index; 0 when every candidate has the same root
        std::vector<uint32_t> roots;
        uint32_t root_type = 0;
        std::vector<uint32_t> idxs;
        std::vector<uint32_t> idx_types;
        uint32_t storage = kSpvStorageFunction;
        uint32_t elem_spv_type = 0;
        uint32_t elem_air_type = UINT32_MAX;
        uint32_t last_count = 0;  // as LocalPtrPath::last_count
    };

    // Structured CFG: a phi is a Function variable written on each incoming edge (Op::StorePhis), which
    // cannot hold a logical pointer. A phi of local pointers instead gets a candidate-index variable and one
    // variable per access-chain index. Its candidate roots are resolved statically from the AIR (GEP /
    // bitcast chains down to the alloca or global), so a back edge lowered after the phi still agrees on the
    // numbering; the index shape is taken from the first incoming value lowered.
    struct StructLocalPhi {
        std::vector<uint32_t> roots;     // root variable ids, candidate order
        std::vector<uint32_t> cand_of;   // per incoming
        bool shaped = false;
        MultiLocalPtr shape;             // storage / types / root_type (sel, idxs unused)
        uint32_t sel_var = 0;
        std::vector<uint32_t> idx_vars;   // 0 at a struct position (const_idx)
        std::vector<uint32_t> const_idx;  // per index: the struct member constant (OpAccessChain needs one), else 0
    };

    // ---- Structured lowering: plan item execution ---------------------------------------------------
    // Every BlockBegin / LoopBegin becomes a SPIR-V loop (BlockBegin: a single-iteration one, so leaving to
    // its merge node is a break). A branch whose target is not the innermost loop's merge / continue stores
    // a target id in `struct_brk`, breaks the innermost loop, and is re-dispatched after that loop's merge
    // (ids: target block + 1 for forward branches, num_bbs + 1 + header for continues).
    // Exception: a BlockBegin marked `sel` by the plan (the plain join of the if/else that ends it) emits no
    // loop; its merge node becomes that If's OpSelectionMerge, branches to it from the If's arms are plain
    // branches to the merge, and other branches skip it and resolve against the enclosing constructs.
    struct SCtx {
        cfg::Op kind = cfg::Op::BlockBegin;
        uint32_t node = 0;
        uint32_t hdr = 0, merge = 0, cont = 0;
        uint32_t fall = cfg::kNoBlock;
        bool sel = false;  // BlockBegin: selection-merge block; IfBegin: the If whose merge is that block's
        std::vector<uint32_t> pending;
        std::vector<uint32_t> lbls;  // If: {true, false}; Switch: per target
    };

    // --- Inputs.
    const MetallibFunction& fn;
    std::vector<uint32_t>& out_spirv;
    std::string& out_error;
    const std::vector<const MetallibFunction*>* linked;
    std::vector<uint32_t>* linked_uses;
    const AirModule* prebuilt = nullptr;  // see the second constructor


    // --- State set up by begin() (or used from there on).
    AirModule mod{};
    // For multi-BB shaders, check if only simple unconditional/conditional forward branches exist.
    SpirvBuilder spv{kSpvAddrPhysicalStorageBuffer64, 0x00010500u};
    uint32_t glsl_ext{};

    // --- State set up by declare_types() (or used from there on).
    uint32_t t_void{};
    uint32_t t_bool{};
    uint32_t t_i16{};
    uint32_t t_u32{};
    uint32_t t_i32{};
    uint32_t t_u64{};
    uint32_t t_f32{};
    uint32_t t_v3u32{};
    uint32_t t_v3f32{};
    uint32_t t_v4f32{};
    uint32_t t_v4u32{};
    std::vector<uint32_t> pc_members{};
    uint32_t t_pc_struct{};
    uint32_t var_pc{};
    uint32_t t_img2d_arr{};
    uint32_t t_img_rarray{};
    uint32_t var_textures{};
    uint32_t t_sampler{};
    uint32_t t_smp_rarray{};
    uint32_t var_samplers{};
    uint32_t t_sampled_img{};

    // --- State set up by declare_stage_interface() (or used from there on).
    std::vector<uint32_t> iface_vars{};
    // Built-ins & Stage I/O variables
    uint32_t in_vid{}, in_iid{}, in_frag_coord{}, in_gid{}, in_lid{}, in_wgid{};
    // The 32-bit scalars of a local variable's AIR type at byte offsets 0, 4, .., 4(n-1): {access chain indices, AIR
    // type}, type ~0u where no scalar starts. False when a member in that range is not 32-bit or a hole precedes a
    // present lane; trailing holes (float3 padding) are allowed. For <n x 32-bit> loads / stores at a struct / array start.
    bool local_lanes32(uint32_t air_t, uint32_t n, std::vector<std::pair<std::vector<uint32_t>, uint32_t>>& lanes);
    uint32_t in_base_vertex{}, in_base_instance{};  // vertex stage, only when [[base_vertex]] / [[base_instance]] is read
    uint32_t in_layer{}, in_viewport_index{};       // fragment stage [[render_target_array_index]] / [[viewport_array_index]]
    uint32_t in_lidx{}, in_nwg{}, in_sg_lane{}, in_sg_id{}, in_sg_size{}, wg_size_const{};
    uint32_t out_pos{};
    std::vector<uint32_t> out_targets{};  // indexed by render_target or struct field
    std::vector<FragOut> frag_out_kind{};  // fragment stage: per struct field (parallel to out_targets)
    bool frag_writes_depth{};
    uint32_t frag_depth_mode{};  // DepthGreater / DepthLess execution mode (0 = any)
    std::vector<VsOut> vs_out_kind{};  // vertex stage: per struct field (parallel to out_targets)
    uint32_t out_clip{};  // BuiltIn ClipDistance array, or the kClipEmulLocation vec4 (clip_emul)
    uint32_t out_clip_count{};
    bool clip_emul{};          // clip_distance_emulated() for this vertex / fragment shader
    uint32_t in_clip_emul{};   // fragment stage: the kClipEmulLocation input
    std::unordered_map<uint32_t, FragInputVar> frag_in_locs{};  // arg_idx -> [[stage_in]] fragment input
    // Framebuffer fetch: arg_idx -> input attachment of a [[color(n)]] fragment parameter (set kFetchSet, binding n,
    // InputAttachmentIndex n). texel_t: vec4 of the attachment's numeric type (float / uint / int).
    struct FetchInputVar {
        uint32_t var = 0;
        uint32_t img_t = 0;
        uint32_t texel_t = 0;
        uint32_t comp_t = 0;
    };
    std::unordered_map<uint32_t, FetchInputVar> fetch_inputs{};
    // Pull-model fragment inputs (interpolant<T, P>, Metal Shader Converter: Control's materialPS): arg_idx -> how
    // air.interpolate_* calls read it, bit 0 perspective, bit 1 no_perspective. Filled before the inputs are declared.
    std::unordered_map<uint32_t, uint8_t> pull_interp_params{};
    void collect_pull_interpolants();
    uint32_t pull_interpolant_param(uint32_t vid);  // the fragment input parameter behind an interpolant, ~0u if none
    bool call_interpolate(const AirInst& inst, const std::string& cname);
    std::unordered_map<uint32_t, VertexInputVar> vertex_inputs{};  // arg_idx -> [[attribute(n)]] input
    uint32_t in_front_facing{};
    uint32_t in_sample_mask{};  // BuiltIn SampleMask input (uint[1]) for a [[sample_mask]] parameter
    // Post-tessellation vertex function ([[patch(triangle|quad, N)]], mod.patch_type != 0): lowered as a
    // TessellationEvaluation shader. One Input array per control-point field (Location from the
    // patch_control_point_input list, read by MTL_CONTROL_POINT_FN calls), TessCoord, PrimitiveId.
    bool tess_eval{};
    std::vector<VertexInputVar> tess_cp_inputs{};  // parallel to mod.patch_cp_inputs; var = array of cps vec4
    uint32_t in_tess_coord{}, in_patch_id{};  // in_patch_id: BuiltIn PrimitiveId, also a fragment [[primitive_id]]
    // Lowers a vec4 stage input (float / uint / sint lanes) to the AIR type `air_t` (scalar or <n x T>, n <= 4);
    // 0 when the type is not handled.
    uint32_t shape_stage_input(uint32_t raw, const VertexInputVar& vin, uint32_t air_t);
    // Framebuffer fetch: reads the subpass input and shapes it to the parameter's AIR type.
    uint32_t load_fetch_input(const FetchInputVar& fi, uint32_t air_t, uint32_t spv_t);
    bool call_patch_control_point(const AirInst& inst, const std::string& cname);
    // Compute [[stage_in]] at `loc` (metal_shaders.hpp kStageInSpecBase): fetched from the descriptor's buffer by
    // the thread position, as the AIR type `air_t`; 0 when the type is not handled.
    uint32_t fetch_stage_in(uint32_t loc, uint32_t air_t);
    uint32_t stage_in_index_spec{};

    // --- State set up by declare_globals() (or used from there on).
    // Materialize global constant arrays (like @air_pos_xy.0.hca) as Private SPIR-V variables!
    std::unordered_map<uint32_t, uint32_t> global_priv_vars{};  // Private (or Workgroup, see below)
    std::unordered_set<uint32_t> global_wg_vars{};  // globals placed in Workgroup storage

    // --- State set up by declare_images() (or used from there on).
    // Bindless storage images (set 0, binding 2), aliased as float, uint and sint element types.
    // Declared when the shader writes textures (StorageImageWriteWithoutFormat) or reads a read_write
    // UAV texture (StorageImageReadWithoutFormat: keeps RWTexture2D/SPD/RMW reads in UCHE instead of
    // Adreno's non-coherent TP L1 sampled-image cache).
    uint32_t t_simg_f{}, t_simg_u{}, t_simg_s{}, var_simg_f{}, var_simg_u{}, var_simg_s{};
    // 3D storage images (set 0, binding 5), same slot numbering.
    uint32_t t_simg3d_f{}, t_simg3d_u{}, t_simg3d_s{}, var_simg3d_f{}, var_simg3d_u{}, var_simg3d_s{};
    // R32ui-typed alias of binding 2 for image atomics (Vulkan requires an R32ui/R32i image format on
    // OpImageTexelPointer images; Metal atomic textures are R32Uint/R32Sint).
    uint32_t t_simg_r32u{}, var_simg_r32u{};
    // The same for 3D textures: an R32ui alias of binding 5 (atomic_fetch_*_explicit_texture_3d).
    uint32_t t_simg3d_r32u{}, var_simg3d_r32u{};
    // 64-bit texture atomics (atomic_max / atomic_min ..._explicit_texture_2d[_array].u.v4i64): R64ui images of binding
    // kR64Binding, declared only when image_atomic64() (metal_shaders.hpp); otherwise such calls fail the translation.
    uint32_t t_simg_r64u{}, var_simg_r64u{};
    std::unordered_set<uint32_t> rw_tex_vals{};
    bool has_tex_fence{};
    // Bindless 3D textures (binding 3) and cube-array textures (binding 4) share the slot numbering of
    // binding 0. Declared only when the shader samples/reads such textures.
    uint32_t t_img3d{}, var_tex3d{}, t_sampled_img3d{};
    uint32_t t_imgcube{}, var_texcube{}, t_sampled_imgcube{};
    // Depth-compare sampling (air.sample_compare_depth_2d*): its own tables, same slot numbering.
    // Binding 6 holds only views whose format supports SAMPLED_IMAGE_DEPTH_COMPARISON (other slots: a 1x1
    // D32 fallback), binding 7 holds compareEnable=VK_TRUE variants of every sampler (others: a compare
    // fallback). Dref sampling of a color view (the binding-0 RGBA8 fallback) or through a sampler without
    // compareEnable is undefined and faulted the Adreno TP (SMMU read-invalid, DEVICE_LOST in cs:53f4e96f7f11).
    uint32_t t_img2d_arr_depth{}, var_tex_depth{}, t_sampled_img_depth{}, var_cmp_samplers{};
    // air.sample_compare_depth_cube: Depth=1 cube-array alias of binding 4 (the cube views).
    uint32_t t_imgcube_depth{}, var_texcube_depth{}, t_sampled_imgcube_depth{};
    // Integer views of binding 0 (aliased descriptors, same slot numbering). Reading an R32_UINT / RG16_SINT
    // texture through the float-typed image is undefined in Vulkan (format numeric type must match the
    // OpTypeImage Sampled Type), so .u./.s. reads and gathers use these aliases instead.
    uint32_t t_img2d_arr_u{}, var_tex_u{}, t_img2d_arr_s{}, var_tex_s{};
    // The same for 3D (binding 3) and cube (binding 4) textures: [0] uint, [1] int.
    uint32_t t_img3d_i[2]{}, var_tex3d_i[2]{}, t_imgcube_i[2]{}, var_texcube_i[2]{};

    // --- State set up by declare_subgroup_and_demote() (or used from there on).
    uint32_t var_sg_lane{};
    bool fs_helper_query{};  // air.simd_is_helper_thread -> OpIsHelperInvocationEXT
    // Fragment discard (irconverter_discard(cond) -> air.discard_fragment) = demote to helper invocation
    // (SPV_EXT_demote_to_helper_invocation, Vulkan 1.3 core): the fragment's outputs and its later buffer/texture
    // writes and atomics are dropped, while it keeps running as a helper so the quad's derivatives stay valid, as on
    // Apple GPUs. Until v32 the discard was a flag turned into OpKill at return, so writes made after the discard
    // point (722 UAV flag writes, light/tile atomics) still happened for discarded fragments. The conditional demote
    // lives in its own function: a call does not split the AIR block (OpPhi predecessors are block start labels).
    uint32_t demote_fn{}, demote_fn_t{};
    // Texture-buffer element decode / encode (call_texture_buffer), in functions of their own for the same reason:
    // a branch takes the raw 32-bit kinds (R32Uint / R32Sint / R32Float: one load or store) past the switch over all
    // formats. Until v59 every access decoded (and a write encoded and merged with two atomics) every format and
    // selected the result: Niagara's cs:8422 (~110 accesses) grew to 177k words, ~20k instructions with spills,
    // 10 ms per dispatch on Adreno 825. 0 = not used.
    uint32_t tb_read_fn{}, tb_read_fn_t{}, tb_write_fn{}, tb_write_fn_t{};
    void emit_tb_read_fn();
    void emit_tb_write_fn();
    // Native texture-buffer reads (v61, texel_buffer_views()): bindless uniform texel buffers (set 0, binding
    // kTexelBufferBinding) aliased as float / uint / sint element types (index 0 / 1 / 2: .v4f / .u. / .s. reads),
    // declared by declare_images when the shader reads texture buffers of that type. tb_fetch_fn[k] fetches through
    // the view when the table entry has kTexBufViewFlag and calls tb_read_fn otherwise (in a function: see above).
    uint32_t t_tbuf[3]{}, var_tbuf[3]{}, tb_fetch_fn[3]{}, tb_fetch_fn_t{};
    void emit_tb_fetch_fn(uint32_t k);
    // Texture buffers through their views alone (texel_views_complete / texel_buffer_writes, metal_shaders.hpp): reads
    // of access::read textures fetch from the uniform table in every shader; writes and reads of access::read_write
    // ones go to the storage table (t_sbuf / var_sbuf, the same three element types), which the shader's own writes
    // are visible through. tb_view_read_fn[storage][k], tb_view_write_fn[k]: the access with its range check.
    uint32_t t_sbuf[3]{}, var_sbuf[3]{}, tb_view_read_fn[2][3]{}, tb_view_read_fn_t{}, tb_view_write_fn[3]{},
        tb_view_write_fn_t{};
    std::unordered_set<uint32_t> tb_written{};  // texture values the shader writes or updates as texture buffers
    bool is_rw_texbuf_read(const AirInst& ins);
    void declare_texture_buffers();
    void emit_tb_view_read_fn(bool storage, uint32_t k);
    void emit_tb_view_write_fn(uint32_t k);

    // --- State set up by begin_entry_function() (or used from there on).
    // Compute shaders with threadgroup barriers need barrier-safe control flow: the grid clip keeps the threads
    // outside the grid running instead of returning early (see thread_inactive).
    bool cs_has_barrier{};
    // Ray queries (rt_link turned air.intersect into mlr.rq.* calls): the top-level structures are an array of
    // descriptors, and one query object serves every trace of the function (they never overlap).
    uint32_t var_rt_accel{}, t_rt_accel{}, t_rt_query{};
    uint32_t main_id{};
    uint32_t exec_model{};
    uint32_t t_fn{};
    uint32_t entry_lbl{};
    // Emit local alloca variables upfront in the entry block (SPIR-V rule!)
    std::unordered_map<uint32_t, uint32_t> alloca_vars{};
    uint32_t var_rt_query{};

    // --- State set up by setup_memory_guard() (or used from there on).
    size_t entry_var_pos{};
    uint32_t pc_member{};
    uint32_t pc_ptr{};
    uint32_t stage_args_bda{};
    // Null-page guard: Metal code dereferences nil buffers / argument-buffer pointers (address 0 +
    // offset), which faults the GPU on Vulkan (VK_EXT_device_fault reported reads at 0x0). Addresses
    // below kNullGuardLimit are redirected into the runtime's zero-filled scratch buffer, whose address
    // arrives in push-constant member 3 (metal_runtime kNullBufBytes must be >= 2 * kNullGuardLimit).
    static constexpr uint64_t kNullGuardLimit = 0x80000;
    uint32_t null_pc_ptr{};
    uint32_t null_bda{};
    // Compute shaders with threadgroup barriers and a dispatchThreads grid clip: Metal does not launch the
    // threads outside the grid (edge threadgroups are smaller), Vulkan does. Those threads may not return
    // early (a barrier that not every invocation of the workgroup reaches hangs Adreno -> DEVICE_LOST), so
    // they run the whole body with thread_inactive = true and their memory writes are neutralised:
    // buffer stores/atomics go to a sink inside the null buffer (offset kWriteSinkOffset, above everything
    // the null guard can read), image writes/atomics get an out-of-range coordinate (robustImageAccess
    // discards them). Threadgroup memory is still shared with them.
    static constexpr uint64_t kWriteSinkOffset = 0xC0000;  // < metal_runtime kNullBufBytes (1 MiB) - 64
    uint32_t thread_inactive{};  // bool id, 0 = every launched thread is real
    uint32_t write_sink{};  // u64 id: null_bda + kWriteSinkOffset
    // Wild pointers: game data read as a pointer (e.g. 0x492492490000 from fs:7249 / cs:704) faults just like
    // nil. Valid addresses are [kNullGuardLimit, kWildAddrLimit) (one unsigned compare after the subtract);
    // anything else reads the null buffer at (addr & (kNullGuardLimit - 1)). The runtime warns if Vulkan
    // ever hands out a buffer address at or above kWildAddrLimit (metal_runtime kMaxGuardedBda).
    static constexpr uint64_t kWildAddrLimit = 1ULL << 40;
    uint32_t t_v2u32{};
    bool split_by_bitcast{};
    // Unguarded address arithmetic (texture-buffer elements, generic consumers of a guarded root + dynamic offset)
    // widens its 32-bit offset by joining {offset, 0} instead of OpUConvert u32 -> u64 and a 64-bit multiply (zext_u64).
    // On drivers where the driver self-test found the u64 -> uvec2 split broken (Qualcomm), unless the A/B bit
    // kTranslatorAbLegacyAddr64 restores the old form. Frostpunk 2 0.1.104 (log 133630): cs:43fa85d13d67 faulted on 40
    // texture-buffer addresses whose low word is a real buffer address plus offset and whose high word is garbage
    // (0xb6a..0x1d84a instead of 0x40 / 0x41) -- the high half of the widened offset, which the address guard never sees.
    bool zext_by_join{};
    uint32_t zext_u64(uint32_t v32);
    uint32_t null_lo{}, null_hi{};
    // Dynamic offsets from a guarded root (GEP with a runtime index) are added as a 32-bit word index masked by the
    // root's guard_mask instead of a second full guard on the 64-bit sum: a redirected root keeps at most
    // 4 * kDynNullWordMask bytes of dynamic offset, so root + dyn + const stays below kWriteSinkOffset.
    static constexpr uint32_t kDynNullWordMask = 0x3FFFu;  // 64 KiB - 4
    // Any guarded base pointer + non-negative constant offset <= kMaxGuardedOffset (256 KiB - 16 B) stays
    // strictly inside the read-only zero region [0, kWriteSinkOffset) of the 1 MiB null buffer when the base
    // was redirected to null_bda + (raw & 0x7FFFF), allowing contiguous scalar loads from the same guarded
    // base to omit per-load OpSelect guards and vectorize in Mesa Turnip (nir_opt_load_store_vectorize).
    static constexpr uint32_t kMaxGuardedOffset = 0x3FFF0u;
    // With a dynamic part (<= 4 * kDynNullWordMask = 0xFFFC bytes when redirected) the constant part gets 64 KiB less.
    static constexpr uint32_t kMaxGuardedOffsetDyn = kMaxGuardedOffset - 0x10000u;
    // Loads from Metal `constant` memory (addrspace 2) are read-only for the whole draw / dispatch (the language has
    // no stores to it, and the guarded nil root reads the null buffer's zero region, which nothing writes). They go
    // through a PhysicalStorageBuffer pointer to a Block { NonWritable member }: spirv_to_nir then gives the load
    // ACCESS_NON_WRITEABLE, nir_opt_access adds ACCESS_CAN_REORDER, and nir_opt_preamble may move it into the
    // preamble. Without it, CAN_REORDER is only inferred for global loads of shaders that write no buffer or image,
    // so in a writing compute shader the constant loads hoisted by hoist_uniform_constant_loads stayed in per-fiber
    // registers from the top of the shader: cs:9e8b (light list, writes a 3D texture) went from 32 registers / 6
    // waves / no spills (0.1.74) to 48 / 4 / ~230 spill instructions in 0.1.75 (v30 hoist), 36 ms per 1080p frame.
    std::unordered_map<uint32_t, uint32_t> t_ro_block_ptr{};  // value type -> PSB pointer to Block { NonWritable T }
    // Load of `air_t` at guarded root + `off` addressed as OpPtrAccessChain(root as uint*, off / 4), one 32-bit word
    // per component. Turnip lowers a deref chain off one cast to load_global_offset(base = root, offset = constant),
    // so every load from the same guarded base shares its 64-bit base: nir_opt_load_store_vectorize merges the
    // words back into vec2/3/4 ldg and nir_opt_offsets folds the offset into the instruction. The former
    // OpIAdd(u64) + OpConvertUToPtr per load gave each load its own 64-bit base (a 64-bit add with carry and a
    // live register pair per load, no vectorization): 48 registers and ~220 spill loads per vertex in the
    // skinning G-buffer VS (driver stats, log 110449). Returns 0 when the type / offset does not fit
    // (non-32-bit components, unaligned offset); the caller then uses emit_phys_load.
    uint32_t t_ptr_psb_u32_s4{};
    uint32_t t_rarr_u32_s4{};  // uint[] with ArrayStride 4, member of the read-only Block
    // EXP kExpQcomUboCbuffers (metal_shaders.hpp kUboSet): guarded root of a `constant` [[buffer(0..7)]] parameter ->
    // its uniform block variable and the u32 word delta ((address & (kUboAlign - 1)) / 4). emit_root_load reads loads
    // at constant offsets off such a root from the block. Empty when the experiment is off.
    struct UboRoot {
        uint32_t var = 0;
        uint32_t delta = 0;
    };
    std::unordered_map<uint32_t, UboRoot> ubo_roots;
    uint32_t ubo_slot_var[kPcInlineBufs]{};  // declared in declare_stage_interface (interface list), 0 = none
    void declare_ubo_blocks();
    uint32_t t_ptr_ubo_u32{};  // Uniform uint* (scalar layout, ArrayStride 4)
    uint32_t ubo_block_ptr_t{};
    uint32_t ubo_loads = 0;  // loads that went through a block (statistics)
    // The block of `slot` and the word delta of the parameter's address `bda_u64` ({} = the slot has no block).
    UboRoot make_ubo_root(uint32_t slot, uint32_t bda_u64);
    // Read-only buffers through texel views (rbuf_views(), metal_shaders.hpp kRbufBinding): set by declare_rbuf_views
    // for a vertex / fragment shader that writes no device memory. rbuf_roots: guarded root of a [[buffer(n)]]
    // parameter -> u32 id of its view word (push constant or StageArgs). emit_root_load reads a dynamically indexed
    // load off such a root through rbuf_fn[words] (the view when the word has one and the words sit in one 16-byte
    // element, the device address otherwise; a function so the AIR block is not split).
    bool rbuf_on = false;
    uint32_t t_rbuf_img{}, var_rbuf{};
    std::unordered_map<uint32_t, uint32_t> rbuf_roots;
    uint32_t rbuf_fn[5]{}, rbuf_fn_t[5]{};
    uint32_t rbuf_loads = 0;
    void declare_rbuf_views();
    uint32_t rbuf_view_word(uint32_t loc, bool fragment);
    void emit_rbuf_fn(uint32_t words);
    uint32_t ptr_addrspace(uint32_t vid);  // address space of a pointer value through GEP / cast chains, ~0u = none

    // --- State set up by setup_grid_clip() (or used from there on).
    uint32_t bb0_lbl{};
    uint32_t grid_clip_cond{};  // bool id: return before the body (0 = no clip pending)
    uint32_t grid_clip_body_lbl{};  // label of the body after the clip (= bb_labels[0], OpPhi predecessor of bb0)

    // --- State set up by values() (or used from there on).
    // ---- Spilled values of a structured CFG -----------------------------------------------------------
    // Structured CFG with blocks moved out of loops (cfg::PlanStats::relocated): values whose definition
    // block is not a placement ancestor of a use block no longer dominate that use in SPIR-V. They are
    // stored to a Function variable after the definition and loaded at the use (spill_cur_bb tracks the AIR
    // block being emitted). No per-block reload cache: plan items interleave blocks, so a cached load could
    // sit in a sibling arm.
    uint32_t spill_cur_bb{};
    std::string order_err{};  // first "value read before its definition" error
    std::vector<uint32_t> spill_def_bb{};  // def block of instruction values (UINT32_MAX = n/a)
    std::vector<uint8_t> spill_escapes{};  // used in a block its definition does not dominate
    std::vector<uint8_t> spill_defined{};  // def already emitted
    std::vector<uint32_t> spill_var{};  // Function variable holding the value (0 = none)
    std::vector<uint32_t> spill_var_type{};  // SPIR-V type stored in spill_var
    std::vector<uint32_t> entry_var_words{};  // late OpVariable declarations for the entry block
    bool struct_spill{};

    // --- State set up by plan_control_flow() (or used from there on).
    // Multi-BB pre-allocated labels + CFG merge/loop analysis + PendingPhi patching
    std::vector<uint32_t> bb_labels{};
    uint32_t dummy_exit_lbl{};
    bool need_dummy_exit{};
    std::vector<uint32_t> sel_merge_bb{};
    std::vector<std::pair<uint32_t, uint32_t>> loop_hdr_merge_cont{};
    bool shared_merge_conflict{};
    bool has_switch{};
    bool needs_structurizer{};
    // ---- Structured lowering (air_cfg_struct.hpp) ---------------------------------------------------
    // CFGs the block-order analysis above cannot map (shared merges, switches, forward references) are given
    // to the structurizer; an irreducible one fails the translation. Blocks are then emitted in plan order
    // (dominator tree), SSA values stay SSA, phis become Function variables written on the incoming edge.
    bool struct_cfg{};
    std::vector<cfg::PlanItem> struct_plan{};
    std::vector<std::vector<uint32_t>> struct_block_insts{};  // per block: inst indices except BR / SWITCH
    std::vector<int32_t> struct_term_inst{};  // per block: BR / SWITCH inst index (-1: none)
    std::vector<std::vector<uint32_t>> struct_phis_of_bb{};  // per block: PHI inst indices
    std::vector<uint32_t> struct_phi_var{};  // value idx -> Function variable (0: none)
    std::vector<uint32_t> struct_phi_type{};
    std::vector<uint32_t> struct_place_parent{};  // per block: cfg place_parent
    std::vector<int32_t> spill_inst_of_val{};  // value idx -> inst idx (struct_spill)

    // --- State set up by setup_local_pointers() (or used from there on).
    std::vector<PendingPhi> pending_phis{};
    std::unordered_map<uint32_t, LocalPtrRef> local_ptrs{};
    std::unordered_map<uint32_t, LocalPtrPath> local_paths{};
    std::unordered_map<uint32_t, MultiLocalPtr> multi_ptrs{};
    // Phis of pointers whose incomings are all the same pointer (one value, or GEPs with the same type, base and
    // indices): phi value idx -> the incoming it stands for (structured CFG; plan_local_phis).
    std::unordered_map<uint32_t, uint32_t> same_ptr_phis{};
    std::unordered_map<uint32_t, StructLocalPhi> struct_local_phis{};  // phi value idx ->
    std::vector<int32_t> lp_inst_of_val{};  // value idx -> defining inst (built on first use)
    std::vector<uint32_t> lp_root_memo{};  // static_local_root results (~2u: not computed)
    // Integer values known to be non-negative as signed numbers (LLVM sign-extends GEP indices, so only these may
    // become an unsigned 32-bit word offset). Optimistic fixed point over the whole function (loop counters are
    // phis of themselves): every instruction result starts "non-negative" and drops to "unknown" until stable.
    // Sources: non-negative constants, zext, id built-ins (thread/vertex/instance ids, texture sizes), unsigned
    // shifts/divisions/remainders. add/mul/shl/or/xor of non-negative values count as non-negative: an overflow
    // into the sign bit would be a >= 2 GiB offset, outside any buffer. Anything loaded, sub, float->int: unknown.
    std::vector<uint8_t> nonneg_val{};  // built on first use

    // --- State set up by local_pointer_lowering() (or used from there on).
    uint32_t cur_bb{};
    bool block_terminated{};
    std::string fail_reason{};
    // Local (Function/Private) pointer GEP lowering. Kept as a helper so a spilled structured CFG can
    // re-materialize access chains in blocks other than their definition block (logical pointers
    // cannot be spilled to variables).
    std::unordered_map<uint32_t, uint32_t> local_ptr_bb{};  // GEP value -> block its chain was emitted in

    // --- State set up by resolve_constant_exprs() (or used from there on).
    std::vector<uint8_t> ce_state{};  // 0=unvisited, 1=visiting, 2=done

    // --- State set up by structured_lowering() (or used from there on).
    std::vector<SCtx> sctx{};
    uint32_t struct_brk{};

    // --- State set up by build_emit_sequence() (or used from there on).
    // Emission sequence: >= 0 instruction index, < 0 plan item -(k + 1).
    std::vector<int64_t> emit_seq{};
    // Grid clip position: after the leading uniform chain members of the entry block. The structured plan may open
    // constructs before the entry block's code: BlockBegin of a selection join (emits nothing) or of a breakable
    // construct (a loop-once wrapper: OpBranch to a header with OpLoopMerge, 145 of 825 corpus compute shaders in
    // v41, among them the hot ones of log 194215). The chain members are moved in front of those BlockBegins: they
    // are pure loads / address math of the entry block that read only kernel arguments, so their ids dominate the
    // whole function either way, and a clip inside the loop-once body would leave the chain inside a loop for NIR.
    // The clip stays in the entry block's code; struct_cfg passes phi values through variables (StorePhis), and the
    // flat path has no plan items, so OpPhi predecessors are unchanged.
    size_t clip_seq_pos{};


    // --- air_lower.cpp: Driver, types and values.
    uint32_t map_type(uint32_t tid);
    uint32_t const_from_data_words(uint32_t type_id, const std::vector<uint64_t>& words);
    uint32_t const_from_scalar_words(uint32_t type_id, const std::vector<uint64_t>& words);
    bool is_const_zero(uint32_t v_idx);
    bool is_const_u32(uint32_t v_idx, uint64_t want);
    bool plain_const_tree(uint32_t vid, int depth);
    uint32_t get_val(uint32_t vid);
    bool const_is_zero(uint32_t vid);
    int const_flag(uint32_t vid);
    uint32_t as_f32(uint32_t vid);
    bool begin();
    void declare_types();
    void declare_globals();
    void begin_entry_function();
    void emit_instructions();
    bool finish();

    // --- air_lower_interface.cpp: Stage interface.
    bool is_compute_builtin(const std::string& s);
    uint32_t load_u32_builtin(uint32_t var);
    uint32_t splat_x(uint32_t s);
    uint32_t load_compute_builtin_u3(const std::string& s);
    uint32_t adapt_u3_to(uint32_t u3, uint32_t spv_t, uint32_t air_t);
    void emit_grid_clip();
    void lower_ret(const AirInst& inst);
    void declare_stage_interface();
    void bind_parameters();
    void setup_grid_clip();

    // --- air_lower_memory.cpp: Memory: pointer guard and pointers.
    void split_u64(uint32_t v64, uint32_t& lo, uint32_t& hi);
    uint32_t guard_addr(uint32_t addr_u64, uint32_t* mask_out = nullptr);
    uint32_t store_addr(uint32_t addr_u64);
    uint32_t store_addr_of(uint32_t pvi);
    uint32_t write_coord(uint32_t xyz_v3u32);
    uint32_t ro_block_ptr_type(uint32_t member_t);
    uint32_t ro_member_ptr(uint32_t member_t, uint32_t addr_u64);
    uint32_t emit_phys_load(uint32_t spv_val_type, uint64_t align, uint32_t addr_u64, bool already_guarded = false, bool read_only = false);
    uint32_t emit_stage_args_load(uint32_t spv_val_type, uint64_t align, uint32_t addr_u64);
    uint32_t emit_root_load(uint32_t air_t, uint32_t res_t, uint32_t root, uint32_t off, uint32_t dyn = 0, bool read_only = false,
                            uint64_t align = 4);
    std::pair<uint32_t, uint32_t> first_leaf_ptr(const LocalPtrRef& lp, uint32_t want_bits = 0, uint32_t* steps = nullptr);
    uint32_t multi_elem(const MultiLocalPtr& m);
    std::vector<uint32_t> multi_chains(const MultiLocalPtr& m);
    uint32_t multi_is(const MultiLocalPtr& m, size_t c);
    std::string multi_shape(const std::vector<uint32_t>& vals, MultiLocalPtr& m, std::vector<uint32_t>& cand_of);
    uint32_t static_local_root(uint32_t vid, int depth);
    uint32_t root_var_of(uint32_t root_vid);
    bool is_nonneg(uint32_t vid);
    const AirInst* def_of(uint32_t vid);
    bool is_constant_ptr(uint32_t vid);
    uint32_t index_u32(uint32_t id, uint32_t t);
    uint32_t clamped_index(uint32_t arg_vi, uint32_t cnt);
    void emit_local_gep(const AirInst& gi);
    void refresh_local_ptr(uint32_t vid, int depth);
    uint32_t ensure_u64(uint32_t spv_id, uint32_t air_tid);
    uint32_t gep_index_u64(uint32_t idx_vid);
    // Threadgroup memory of threads outside a dispatchThreads grid (thread_inactive): Metal never launches them, so they
    // must not write it. Their stores run in wg_store functions (`if (!inactive) root[path] = value;`, one per variable,
    // path shape and value type: a call does not split the AIR block), their atomics add / and / min ... a neutral value.
    struct WgStoreFn {
        uint32_t id = 0, fn_t = 0;
        uint32_t root = 0, elem_t = 0;
        std::vector<uint32_t> path;  // constant id, or 0 = the next u32 / index parameter
        std::vector<uint32_t> param_types;
    };
    std::map<std::string, WgStoreFn> wg_store_fns{};
    bool guarded_wg_store(uint32_t pvi, const std::vector<uint32_t>& sub_path, uint32_t elem_t, uint32_t val);
    void emit_wg_store_fns();
    uint32_t wg_atomic_operand(uint16_t spv_op, uint32_t rt, uint32_t val);
    void resolve_ce(uint32_t vid);
    void lower_gep(const AirInst& inst);
    void lower_load(const AirInst& inst);
    void lower_store(const AirInst& inst);
    void lower_atomicrmw(const AirInst& inst);
    void setup_memory_guard();
    void setup_local_pointers();
    void resolve_constant_exprs();

    // --- air_lower_cfg.cpp: Control flow.
    uint32_t new_entry_var(uint32_t ty);
    uint32_t struct_brk_var();
    void struct_br_to(uint32_t target, bool to_loop, bool flag_set);
    void struct_close_loop();
    void struct_exec(const cfg::PlanItem& it);
    void lower_unreachable(const AirInst& inst);
    void lower_br(const AirInst& inst);
    void lower_phi(const AirInst& inst);
    void lower_switch(const AirInst& inst, uint32_t rc);
    bool plan_control_flow();
    void plan_local_phis();
    void build_emit_sequence();

    // --- air_lower_ops.cpp: Arithmetic, comparisons, casts, vector and aggregate operations.
    void lower_binop(const AirInst& inst);
    void lower_unop(const AirInst& inst);
    void lower_freeze(const AirInst& inst);
    void lower_shufflevector(const AirInst& inst);
    void lower_cast(const AirInst& inst);
    void lower_cmp(const AirInst& inst);
    void lower_select(const AirInst& inst);
    void lower_extractelement(const AirInst& inst);
    void lower_insertelement(const AirInst& inst);
    void lower_extractvalue(const AirInst& inst);
    void lower_insertvalue(const AirInst& inst);

    // --- air_lower_textures.cpp: Textures and samplers.
    void emit_slot64(uint32_t dst, uint32_t handle, uint64_t base);
    uint32_t emit_slot32(uint32_t handle, uint64_t base);
    bool is_rw_tex_read_2d(const AirInst& ins, const std::string& n);
    bool is_rw_tex_read_3d(const AirInst& ins, const std::string& n);
    Tex2DView tex2d_view_for(const std::string& callee);
    SampleLod sample_lod(const AirInst& in, const std::string& callee, uint32_t level_flag_arg, uint32_t value_arg, uint32_t grad_arg, uint32_t offset_arg, uint32_t min_lod_arg);
    void pack_v4_result(const AirInst& inst, uint32_t c_v4f);
    bool call_sample_texture_3d_cube(const AirInst& inst, const std::string& cname);
    bool call_sample_compare_depth(const AirInst& inst, const std::string& cname);
    bool call_sample_compare_depth_cube(const AirInst& inst, const std::string& cname);
    bool call_sample_depth_cube(const AirInst& inst, const std::string& cname);
    bool call_gather_compare_depth(const AirInst& inst, const std::string& cname);
    bool call_llvm_memcpy(const AirInst& inst, const std::string& cname);
    bool call_sample_texture_2d(const AirInst& inst, const std::string& cname);
    bool call_read_texture_2d(const AirInst& inst, const std::string& cname);
    bool call_write_texture(const AirInst& inst, const std::string& cname);
    bool call_gather_texture_2d(const AirInst& inst, const std::string& cname);
    bool call_fence_texture(const AirInst& inst, const std::string& cname);
    bool call_texture_levels_2d(const AirInst& inst, const std::string& cname);
    bool call_texture_size_2d(const AirInst& inst, const std::string& cname);
    bool call_texture_size_3d(const AirInst& inst, const std::string& cname);
    bool call_texture_levels_3d(const AirInst& inst, const std::string& cname);
    bool call_texture_atomic_2d(const AirInst& inst, const std::string& cname);
    bool call_texture_atomic64_2d(const AirInst& inst, const std::string& cname);
    bool call_texture_buffer(const AirInst& inst, const std::string& cname);
    bool call_texture_buffer_width(const AirInst& inst, const std::string& cname);
    void declare_images();

    // --- air_lower_builtins.cpp: Built-in functions.
    void emit_aux_functions();
    uint32_t sg_wave_lane();
    uint32_t sg_and(uint32_t a, uint32_t mask);
    uint32_t sg_ballot_word(uint32_t pred);
    uint32_t sg_first_lane();
    uint32_t sg_xfer(uint16_t op, uint32_t val, uint32_t rt, uint32_t air_t, uint32_t src);
    uint32_t sg_shuffle(uint32_t val, uint32_t rt, uint32_t air_t, uint32_t src);
    uint32_t sg_ballot_vec(uint32_t pred);
    uint32_t sg_cluster_read(uint32_t val, uint32_t rt, uint32_t air_t, uint32_t c0, uint32_t c1);
    uint32_t sg_read_first_of(uint32_t val, uint32_t rt, uint32_t air_t, uint32_t bal);
    bool waterfall_bf(const AirInst& bf);
    uint32_t glsl1(const AirInst& inst, uint32_t ext_op, uint32_t a);
    bool call_ray_query(const AirInst& inst, const std::string& cname);
    bool call_fabs(const AirInst& inst, const std::string& cname);
    bool call_fast_floor(const AirInst& inst, const std::string& cname);
    bool call_fast_ceil(const AirInst& inst, const std::string& cname);
    bool call_fast_rint(const AirInst& inst, const std::string& cname);
    bool call_fast_clamp(const AirInst& inst, const std::string& cname);
    bool call_min_s(const AirInst& inst, const std::string& cname);
    bool call_min_u(const AirInst& inst, const std::string& cname);
    bool call_max_s(const AirInst& inst, const std::string& cname);
    bool call_max_u(const AirInst& inst, const std::string& cname);
    bool call_dfdx(const AirInst& inst, const std::string& cname);
    bool call_dfdy(const AirInst& inst, const std::string& cname);
    bool call_fwidth(const AirInst& inst, const std::string& cname);
    bool call_const_query(const AirInst& inst, const std::string& cname);
    bool call_fast_sqrt(const AirInst& inst, const std::string& cname);
    bool call_fast_rsqrt(const AirInst& inst, const std::string& cname);
    bool call_fast_sin(const AirInst& inst, const std::string& cname);
    bool call_fast_cos(const AirInst& inst, const std::string& cname);
    bool call_fast_exp2(const AirInst& inst, const std::string& cname);
    bool call_fast_log2(const AirInst& inst, const std::string& cname);
    bool call_fast_fract(const AirInst& inst, const std::string& cname);
    bool call_fast_fmin(const AirInst& inst, const std::string& cname);
    bool call_fast_fmax(const AirInst& inst, const std::string& cname);
    bool call_fma(const AirInst& inst, const std::string& cname);
    bool call_fast_saturate(const AirInst& inst, const std::string& cname);
    bool call_dot(const AirInst& inst, const std::string& cname);
    bool call_convert_f(const AirInst& inst, const std::string& cname);
    bool call_convert_int(const AirInst& inst, const std::string& cname);
    bool call_discard_fragment(const AirInst& inst, const std::string& cname);
    bool call_any_all(const AirInst& inst, const std::string& cname);
    bool call_generic_math(const AirInst& inst, const std::string& cname);
    bool call_llvm_memset(const AirInst& inst, const std::string& cname);
    uint32_t float_splat(uint32_t air_type, float v);
    bool air_is_bool(uint32_t air_type) const;
    void set_tex_vector_result(const AirInst& inst, uint32_t c_v4f);
    bool call_ignored_intrinsic(const AirInst& inst, const std::string& cname);
    bool call_barrier(const AirInst& inst, const std::string& cname);
    bool call_irconverter_discard(const AirInst& inst, const std::string& cname);
    bool call_simd_broadcast_first(const AirInst& inst, const std::string& cname);
    bool call_simd_is_helper_thread(const AirInst& inst, const std::string& cname);
    bool call_atomic_memory(const AirInst& inst, const std::string& cname);
    bool atomic_load_store(const AirInst& inst, const std::string& cname, bool store);
    bool call_inverse_trig(const AirInst& inst, const std::string& cname);
    bool call_atomic_fence(const AirInst& inst, const std::string& cname);
    bool call_tan(const AirInst& inst, const std::string& cname);
    bool call_reverse_bits(const AirInst& inst, const std::string& cname);
    bool call_simd_reduce_vertex(const AirInst& inst, const std::string& cname);
    bool call_simd_reduce(const AirInst& inst, const std::string& cname);
    bool call_simd_ballot(const AirInst& inst, const std::string& cname);
    bool call_ctz(const AirInst& inst, const std::string& cname);
    bool call_llvm_ctpop(const AirInst& inst, const std::string& cname);
    bool call_simd_is_first(const AirInst& inst, const std::string& cname);
    bool call_llvm_abs(const AirInst& inst, const std::string& cname);
    bool call_popcount(const AirInst& inst, const std::string& cname);
    void lower_bit_op(const AirInst& inst, const std::string& cname, bool reverse);
    bool call_llvm_bitreverse(const AirInst& inst, const std::string& cname);
    bool call_clz(const AirInst& inst, const std::string& cname);
    bool call_extract_bits(const AirInst& inst, const std::string& cname);
    bool call_pack_unpack(const AirInst& inst, const std::string& cname);
    bool call_simd_prefix_exclusive_sum(const AirInst& inst, const std::string& cname);
    bool call_spv_find_msb(const AirInst& inst, const std::string& cname);
    bool call_simd_any_all(const AirInst& inst, const std::string& cname);
    bool call_funnel_shift(const AirInst& inst, const std::string& cname);
    bool call_store_coherent(const AirInst& inst, const std::string& cname);
    bool call_load_coherent(const AirInst& inst, const std::string& cname);
    bool call_simd_shuffle(const AirInst& inst, const std::string& cname);
    void lower_call(const AirInst& inst);
    void declare_subgroup_and_demote();
    void emit_clip_emulation_test();
};

}  // namespace machlator::gfx::metal::air
