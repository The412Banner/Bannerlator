// Generated vertex and control stages of a Metal tessellation draw (see metal_tess.hpp).

#include "metal_tess.hpp"

#include <algorithm>

#include "metal_shaders.hpp"

namespace machlator::gfx::metal {

namespace {

// SPIR-V numbers used here.
constexpr uint32_t kInput = 1, kOutput = 3, kPushConstant = 9, kPsb = 5349;
constexpr uint32_t kDecBlock = 2, kDecBuiltIn = 11, kDecPatch = 15, kDecLocation = 30, kDecOffset = 35;
constexpr uint32_t kOpLoad = 61, kOpStore = 62, kOpAccessChain = 65, kOpBranch = 249,
                   kOpBranchConditional = 250, kOpSelectionMerge = 247, kOpReturn = 253, kOpExtInst = 12,
                   kOpIAdd = 128, kOpISub = 130, kOpIMul = 132, kOpUConvert = 113, kOpShiftLeft = 196,
                   kOpBitwiseOr = 197, kOpIEqual = 170, kOpSelect = 169, kOpConvertUToPtr = 120,
                   kOpCompositeExtract = 81, kOpFOrdGreaterThan = 186;

struct Common {
    SpirvBuilder spv;
    uint32_t t_void = 0, t_bool = 0, t_u32 = 0, t_i32 = 0, t_f32 = 0, t_u64 = 0;
    uint32_t t_vec4[3]{};  // float, uint, sint

    Common() {
        t_void = spv.type_void();
        t_bool = spv.type_bool();
        t_u32 = spv.type_int(32, 0);
        t_i32 = spv.type_int(32, 1);
        t_f32 = spv.type_float(32);
        t_vec4[0] = spv.type_vector(t_f32, 4);
        t_vec4[1] = spv.type_vector(t_u32, 4);
        t_vec4[2] = spv.type_vector(t_i32, 4);
    }
    uint32_t kind(const TessPipelineConfig& cfg, uint32_t loc) const {
        const uint32_t bit = 1u << loc;
        return (cfg.int_mask & bit) ? ((cfg.sint_mask & bit) ? 2u : 1u) : 0u;
    }
    uint32_t var(uint32_t storage, uint32_t type, uint32_t loc_or_builtin, bool builtin) {
        const uint32_t v = spv.add_variable(spv.type_pointer(storage, type), storage);
        spv.add_decorate(v, builtin ? kDecBuiltIn : kDecLocation, {loc_or_builtin});
        return v;
    }
    uint32_t op(uint16_t opcode, uint32_t type, std::vector<uint32_t> args) {
        const uint32_t id = spv.alloc_id();
        args.insert(args.begin(), {type, id});
        spv.emit_op(opcode, args);
        return id;
    }
};

}  // namespace

uint32_t tess_instance_location(const TessPipelineConfig& cfg) {
    for (uint32_t l = 31; l > 0; --l) {
        if (!(cfg.input_mask & (1u << l))) return l;
    }
    return 0;
}

std::vector<uint32_t> build_tess_vertex_spirv(const TessPipelineConfig& cfg) {
    Common c;
    SpirvBuilder& spv = c.spv;
    spv.add_capability(1 /* Shader */);
    spv.add_capability(4427 /* DrawParameters */);
    spv.add_extension("SPV_KHR_shader_draw_parameters");
    spv.set_memory_model(0 /* Logical */, 1 /* GLSL450 */);
    std::vector<uint32_t> iface;
    std::vector<std::pair<uint32_t, uint32_t>> copies;  // (in, out)
    std::vector<uint32_t> types;
    for (uint32_t l = 0; l < 32; ++l) {
        if (!(cfg.input_mask & (1u << l))) continue;
        const uint32_t t = c.t_vec4[c.kind(cfg, l)];
        const uint32_t in = c.var(kInput, t, l, false), out = c.var(kOutput, t, l, false);
        iface.push_back(in);
        iface.push_back(out);
        copies.emplace_back(in, out);
        types.push_back(t);
    }
    const uint32_t in_inst = c.var(kInput, c.t_u32, 43 /* InstanceIndex */, true);
    const uint32_t in_base = c.var(kInput, c.t_u32, 4425 /* BaseInstance */, true);
    const uint32_t out_inst = c.var(kOutput, c.t_u32, tess_instance_location(cfg), false);
    iface.insert(iface.end(), {in_inst, in_base, out_inst});
    const uint32_t main_id = spv.alloc_id();
    spv.add_entry_point(0 /* Vertex */, main_id, "main", iface);
    spv.begin_function(c.t_void, main_id, spv.type_function(c.t_void, {}));
    spv.add_label();
    for (size_t i = 0; i < copies.size(); ++i) {
        spv.emit_op(kOpStore, {copies[i].second, c.op(kOpLoad, types[i], {copies[i].first})});
    }
    // Metal's instance_id counts from baseInstance; the factor buffer's instance stride applies to it.
    const uint32_t inst = c.op(kOpISub, c.t_u32, {c.op(kOpLoad, c.t_u32, {in_inst}), c.op(kOpLoad, c.t_u32, {in_base})});
    spv.emit_op(kOpStore, {out_inst, inst});
    spv.emit_op(kOpReturn, {});
    spv.end_function();
    return spv.finalize();
}

std::vector<uint32_t> build_tess_control_spirv(const TessPipelineConfig& cfg) {
    Common c;
    SpirvBuilder& spv = c.spv;
    const bool quad = cfg.domain == 2;
    const uint32_t n = std::clamp<uint32_t>(cfg.cps, 1, 32);
    spv.add_capability(1 /* Shader */);
    spv.add_capability(3 /* Tessellation */);
    spv.add_capability(11 /* Int64 */);
    spv.add_capability(5347 /* PhysicalStorageBufferAddresses */);
    spv.add_extension("SPV_KHR_physical_storage_buffer");
    const uint32_t glsl = spv.import_ext_inst("GLSL.std.450");
    spv.set_memory_model(5348 /* PhysicalStorageBuffer64 */, 1 /* GLSL450 */);
    c.t_u64 = spv.type_int(64, 0);
    const uint32_t c_n = spv.const_u32(n);

    std::vector<uint32_t> iface;
    struct Field {
        uint32_t in, out, type;
    };
    std::vector<Field> fields;
    for (uint32_t l = 0; l < 32; ++l) {
        if (!(cfg.input_mask & (1u << l))) continue;
        const uint32_t t = c.t_vec4[c.kind(cfg, l)];
        const uint32_t at = spv.type_array(t, c_n);
        Field f{c.var(kInput, at, l, false), c.var(kOutput, at, l, false), t};
        iface.push_back(f.in);
        iface.push_back(f.out);
        fields.push_back(f);
    }
    const uint32_t in_inst = c.var(kInput, spv.type_array(c.t_u32, c_n), tess_instance_location(cfg), false);
    const uint32_t in_id = c.var(kInput, c.t_u32, 8 /* InvocationId */, true);
    const uint32_t in_prim = c.var(kInput, c.t_u32, 7 /* PrimitiveId */, true);
    const uint32_t t_outer = spv.type_array(c.t_f32, spv.const_u32(4));
    const uint32_t t_inner = spv.type_array(c.t_f32, spv.const_u32(2));
    const uint32_t out_outer = c.var(kOutput, t_outer, 11 /* TessLevelOuter */, true);
    const uint32_t out_inner = c.var(kOutput, t_inner, 12 /* TessLevelInner */, true);
    spv.add_decorate(out_outer, kDecPatch);
    spv.add_decorate(out_inner, kDecPatch);
    // Push constants: vs_args_bda (offset 0) and null_bda (offset 24) of PushConstantsData.
    const uint32_t t_pc = spv.type_struct_unique({c.t_u64, c.t_u64, c.t_u64, c.t_u64});
    spv.add_decorate(t_pc, kDecBlock);
    for (uint32_t m = 0; m < 4; ++m) spv.add_member_decorate(t_pc, m, kDecOffset, {m * 8});
    const uint32_t var_pc = spv.add_variable(spv.type_pointer(kPushConstant, t_pc), kPushConstant);
    iface.insert(iface.end(), {in_inst, in_id, in_prim, out_outer, out_inner});

    const uint32_t main_id = spv.alloc_id();
    spv.add_entry_point(1 /* TessellationControl */, main_id, "main", iface);
    spv.add_execution_mode(main_id, 26 /* OutputVertices */, {n});
    spv.add_execution_mode(main_id, quad ? 24u /* Quads */ : 22u /* Triangles */);
    // Pow2 is Equal spacing with the factors rounded up to a power of two below; Integer is Equal spacing.
    spv.add_execution_mode(main_id, cfg.partition == 2 ? 3u /* SpacingFractionalOdd */
                                    : cfg.partition == 3 ? 2u /* SpacingFractionalEven */ : 1u /* SpacingEqual */);
    spv.add_execution_mode(main_id, cfg.winding == 1 ? 5u /* VertexOrderCcw */ : 4u /* VertexOrderCw */);

    spv.begin_function(c.t_void, main_id, spv.type_function(c.t_void, {}));
    spv.add_label();
    const uint32_t id = c.op(kOpLoad, c.t_u32, {in_id});
    for (const Field& f : fields) {
        const uint32_t src = c.op(kOpAccessChain, spv.type_pointer(kInput, f.type), {f.in, id});
        const uint32_t dst = c.op(kOpAccessChain, spv.type_pointer(kOutput, f.type), {f.out, id});
        spv.emit_op(kOpStore, {dst, c.op(kOpLoad, f.type, {src})});
    }
    const uint32_t lbl_then = spv.alloc_id(), lbl_merge = spv.alloc_id();
    const uint32_t first = c.op(kOpIEqual, c.t_bool, {id, spv.const_u32(0)});
    spv.emit_op(kOpSelectionMerge, {lbl_merge, 0});
    spv.emit_op(kOpBranchConditional, {first, lbl_then, lbl_merge});
    spv.add_label_id(lbl_then);
    {
        const uint32_t p_u64 = spv.type_pointer(kPushConstant, c.t_u64);
        const uint32_t args = c.op(kOpLoad, c.t_u64, {c.op(kOpAccessChain, p_u64, {var_pc, spv.const_u32(0)})});
        const uint32_t null_bda = c.op(kOpLoad, c.t_u64, {c.op(kOpAccessChain, p_u64, {var_pc, spv.const_u32(3)})});
        const uint32_t p_psb = spv.type_pointer(kPsb, c.t_u32);
        auto load_u32 = [&](uint32_t addr, uint32_t off) {
            const uint32_t a = off ? c.op(kOpIAdd, c.t_u64, {addr, spv.const_u64(off)}) : addr;
            const uint32_t p = c.op(kOpConvertUToPtr, p_psb, {a});
            const uint32_t v = spv.alloc_id();
            spv.emit_op(kOpLoad, {c.t_u32, v, p, 0x2 /* Aligned */, 4});
            return v;
        };
        auto u64 = [&](uint32_t v) { return c.op(kOpUConvert, c.t_u64, {v}); };
        const uint32_t lo = load_u32(args, kTessParamsOffset), hi = load_u32(args, kTessParamsOffset + 4);
        const uint32_t patch_start = load_u32(args, kTessParamsOffset + 8);
        const uint32_t inst_stride = load_u32(args, kTessParamsOffset + 12);
        const uint32_t base =
            c.op(kOpBitwiseOr, c.t_u64, {u64(lo), c.op(kOpShiftLeft, c.t_u64, {u64(hi), spv.const_u64(32)})});
        uint32_t addr = base;
        if (cfg.factor_step & 1u) {
            const uint32_t patch = c.op(kOpIAdd, c.t_u32, {patch_start, c.op(kOpLoad, c.t_u32, {in_prim})});
            const uint32_t off = c.op(kOpIMul, c.t_u64, {u64(patch), spv.const_u64(quad ? 12 : 8)});
            addr = c.op(kOpIAdd, c.t_u64, {addr, off});
        }
        if (cfg.factor_step & 2u) {
            const uint32_t pi = c.op(kOpAccessChain, spv.type_pointer(kInput, c.t_u32), {in_inst, spv.const_u32(0)});
            const uint32_t off =
                c.op(kOpIMul, c.t_u64, {u64(c.op(kOpLoad, c.t_u32, {pi})), u64(inst_stride)});
            addr = c.op(kOpIAdd, c.t_u64, {addr, off});
        }
        // No factor buffer bound: the null buffer reads zeros, and a zero edge factor culls the patch (as in Metal).
        const uint32_t unbound = c.op(kOpIEqual, c.t_bool, {base, spv.const_u64(0)});
        addr = c.op(kOpSelect, c.t_u64, {unbound, null_bda, addr});
        const uint32_t t_v2 = spv.type_vector(c.t_f32, 2);
        std::vector<uint32_t> f;  // the factors in buffer order
        for (uint32_t w = 0; w < (quad ? 3u : 2u); ++w) {
            const uint32_t h = c.op(kOpExtInst, t_v2, {glsl, 62 /* UnpackHalf2x16 */, load_u32(addr, w * 4)});
            f.push_back(c.op(kOpCompositeExtract, c.t_f32, {h, 0}));
            f.push_back(c.op(kOpCompositeExtract, c.t_f32, {h, 1}));
        }
        const uint32_t c_max = spv.const_f32(static_cast<float>(std::clamp<uint32_t>(cfg.max_factor, 1, 64)));
        const uint32_t c_one = spv.const_f32(1.0f), c_zero = spv.const_f32(0.0f);
        auto shape = [&](uint32_t v) {
            uint32_t r = c.op(kOpExtInst, c.t_f32, {glsl, 37 /* FMin */, v, c_max});
            if (cfg.partition == 0) {  // pow2: round up to a power of two (factors <= 0 / NaN stay: patch culled)
                const uint32_t ge1 = c.op(kOpExtInst, c.t_f32, {glsl, 40 /* FMax */, r, c_one});
                const uint32_t lg = c.op(kOpExtInst, c.t_f32, {glsl, 30 /* Log2 */, ge1});
                const uint32_t p2 = c.op(kOpExtInst, c.t_f32,
                                         {glsl, 29 /* Exp2 */, c.op(kOpExtInst, c.t_f32, {glsl, 9 /* Ceil */, lg})});
                const uint32_t pos = c.op(kOpFOrdGreaterThan, c.t_bool, {r, c_zero});
                r = c.op(kOpSelect, c.t_f32, {pos, p2, r});
            }
            return r;
        };
        const uint32_t p_out = spv.type_pointer(kOutput, c.t_f32);
        const uint32_t n_edges = quad ? 4u : 3u;
        for (uint32_t e = 0; e < n_edges; ++e) {
            spv.emit_op(kOpStore, {c.op(kOpAccessChain, p_out, {out_outer, spv.const_u32(e)}), shape(f[e])});
        }
        for (uint32_t i = 0; i < (quad ? 2u : 1u); ++i) {
            spv.emit_op(kOpStore,
                        {c.op(kOpAccessChain, p_out, {out_inner, spv.const_u32(i)}), shape(f[n_edges + i])});
        }
    }
    spv.emit_op(kOpBranch, {lbl_merge});
    spv.add_label_id(lbl_merge);
    spv.emit_op(kOpReturn, {});
    spv.end_function();
    return spv.finalize();
}

}  // namespace machlator::gfx::metal
