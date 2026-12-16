// Driver, types and values.
//
// run() and its phases in order, AIR type -> SPIR-V type (map_type), constants and SSA values (get_val),
// the instruction loop (emit_instructions) and the end of the function (finish).
// Part of the AIR -> SPIR-V lowering (class air::AirLowering, air_lower.hpp), split out of the former
// lower_air_bitcode_to_spirv function in 0.1.231 (docs/runtime-audit.md, phase 5, S16).

#include "air_lower.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>

#include "../../core/logger.hpp"
#include "constexpr_sampler.hpp"
#include "spirv_undef.hpp"

namespace machlator::gfx::metal::air {

bool AirLowering::run() {
    if (!begin()) return false;
    declare_types();
    declare_stage_interface();
    declare_globals();
    declare_images();
    declare_subgroup_and_demote();
    begin_entry_function();
    setup_memory_guard();          // marks where late entry-block variables go (entry_var_pos)
    emit_clip_emulation_test();
    bind_parameters();
    setup_grid_clip();
    if (!plan_control_flow()) return false;
    setup_local_pointers();
    plan_local_phis();
    resolve_constant_exprs();
    build_emit_sequence();
    emit_instructions();
    return finish();
}

// Map AIR type ID -> SPIR-V type ID (pointers map to u64 for PhysicalStorageBuffer unless alloca)
uint32_t AirLowering::map_type(uint32_t tid) {
    if (tid >= mod.types.size()) return t_u32;
    const auto& t = mod.types[tid];
    switch (t.kind) {
        case AirType::Void: return t_void;
        case AirType::Bool: return t_bool;
        case AirType::Int:
            if (t.bits == 1) return t_bool;
            if (t.bits <= 8) return spv.type_int(8, 0);
            if (t.bits <= 16) return t_i16;
            if (t.bits <= 32) return t_u32;
            return t_u64;
        case AirType::Half:
            spv.add_capability(kSpvCapFloat16);
            return spv.type_float(16);
        case AirType::Float: return t_f32;
        case AirType::Pointer: return t_u64;
        case AirType::Vector: {
            uint32_t et = t.elems.empty() ? t_f32 : map_type(t.elems[0]);
            return spv.type_vector(et, std::max(2u, t.count));
        }
        case AirType::Array: {
            uint32_t et = t.elems.empty() ? t_f32 : map_type(t.elems[0]);
            return spv.type_array(et, spv.const_u32(std::max(1u, t.count)));
        }
        case AirType::Struct: {
            if (t.elems.empty()) return t_u32;
            std::vector<uint32_t> ms;
            for (uint32_t f : t.elems) ms.push_back(map_type(f));
            return spv.type_struct(ms);
        }
        default: return t_u32;
    }
}

// CST_CODE_DATA (ConstantDataVector / ConstantDataArray: `<4 x i32> <i32 0, i32 1, i32 1, i32 0>`,
// `<4 x float> <...>`, `[N x float] [...]`) and CST_CODE_(C)STRING constants carry their elements as raw words
// (integers zero-extended, FP as bit patterns). Returns the composite constant, 0 when the element type is not
// a plain scalar (or the type is not a vector/array).
uint32_t AirLowering::const_from_data_words(uint32_t type_id, const std::vector<uint64_t>& words) {
    if (type_id >= mod.types.size() || words.empty()) return 0;
    const AirType& ct = mod.types[type_id];
    if ((ct.kind != AirType::Vector && ct.kind != AirType::Array) || ct.elems.empty() ||
        ct.elems[0] >= mod.types.size()) {
        return 0;
    }
    const AirType& et = mod.types[ct.elems[0]];
    std::vector<uint32_t> cs;
    cs.reserve(words.size());
    for (uint64_t w : words) {
        if (et.kind == AirType::Float) {
            float f = 0.0f;
            const uint32_t bits = static_cast<uint32_t>(w);
            std::memcpy(&f, &bits, 4);
            cs.push_back(spv.const_f32(f));
        } else if (et.kind == AirType::Half) {
            cs.push_back(spv.const_f16_bits(static_cast<uint16_t>(w)));
        } else if (et.kind == AirType::Int && et.bits > 1) {
            if (et.bits <= 8) cs.push_back(spv.const_u8(static_cast<uint8_t>(w)));
            else if (et.bits <= 16) cs.push_back(spv.const_u16(static_cast<uint16_t>(w)));
            else if (et.bits <= 32) cs.push_back(spv.const_u32(static_cast<uint32_t>(w)));
            else cs.push_back(spv.const_u64(w));
        } else {
            return 0;  // i1 / double / pointer elements: not produced by CST_CODE_DATA in the corpus
        }
    }
    return spv.const_composite(map_type(type_id), cs);
}

// A scalar or vector constant from the bit patterns of its components (AirModule::global_init_words). 0 for other
// types.
uint32_t AirLowering::const_from_scalar_words(uint32_t type_id, const std::vector<uint64_t>& words) {
    if (type_id >= mod.types.size() || words.empty()) return 0;
    const AirType& t = mod.types[type_id];
    auto scalar = [&](const AirType& st, uint64_t w) -> uint32_t {
        if (st.kind == AirType::Bool || (st.kind == AirType::Int && st.bits == 1)) return spv.const_bool(w != 0);
        if (st.kind == AirType::Int) {
            if (st.bits <= 8) return spv.const_u8(static_cast<uint8_t>(w));
            if (st.bits <= 16) return spv.const_u16(static_cast<uint16_t>(w));
            if (st.bits <= 32) return spv.const_u32(static_cast<uint32_t>(w));
            return spv.const_u64(w);
        }
        if (st.kind == AirType::Half) return spv.const_f16_bits(static_cast<uint16_t>(w));
        if (st.kind == AirType::Float) {
            float f = 0.0f;
            const uint32_t b = static_cast<uint32_t>(w);
            std::memcpy(&f, &b, 4);
            return spv.const_f32(f);
        }
        return 0;
    };
    if (t.kind == AirType::Vector && !t.elems.empty() && t.elems[0] < mod.types.size() && words.size() == t.count) {
        std::vector<uint32_t> cs;
        for (uint64_t w : words) {
            const uint32_t c = scalar(mod.types[t.elems[0]], w);
            if (c == 0) return 0;
            cs.push_back(c);
        }
        return spv.const_composite(map_type(type_id), cs);
    }
    return words.size() == 1 ? scalar(t, words[0]) : 0;
}

bool AirLowering::is_const_zero(uint32_t v_idx) {
    if (v_idx >= mod.values.size()) return false;
    const auto& v = mod.values[v_idx];
    return v.kind == AirValue::Const && (v.is_null || (v.elems.empty() && v.data_words.empty() && v.u_val == 0));
}

bool AirLowering::is_const_u32(uint32_t v_idx, uint64_t want) {
    if (v_idx >= mod.values.size()) return false;
    const auto& v = mod.values[v_idx];
    return v.kind == AirValue::Const && !v.is_null && v.elems.empty() && v.data_words.empty() && v.u_val == want;
}

// A constant whose whole element tree is plain constants (no constant expression, global address or
// instruction), so it can be an OpConstantComposite operand.
bool AirLowering::plain_const_tree(uint32_t vid, int depth) {
    if (vid >= mod.values.size() || depth > 16) return false;
    const AirValue& v = mod.values[vid];
    if (v.kind != AirValue::Const || v.ce_rec_code != 0) return false;
    for (uint32_t e : v.elems) {
        if (!plain_const_tree(e, depth + 1)) return false;
    }
    return true;
}

// Helper: materialize any AirValue (const or SSA inst/param) to a SPIR-V ID
uint32_t AirLowering::get_val(uint32_t vid) {
    if (vid >= mod.values.size()) return spv.const_u32(0);
    auto& v = mod.values[vid];
    if (struct_spill && vid < spill_escapes.size() && spill_escapes[vid] && spill_def_bb[vid] != spill_cur_bb) {
        if (!spill_defined[vid]) {
            if (order_err.empty()) order_err = "Spilled value used before its definition is emitted";
        } else if (spill_var[vid] != 0) {
            uint32_t id = spv.alloc_id();
            spv.emit_op(61 /* OpLoad */, {spill_var_type[vid], id, spill_var[vid]});
            return id;
        }
    }
    if (v.spv_id != 0) return v.spv_id;
    uint32_t st = map_type(v.type_id);
    v.spv_type = st;
    if (v.kind == AirValue::Const) {
        if (v.is_undef) {
            v.spv_id = spv.const_undef(st);
        } else if (v.is_null) {
            v.spv_id = spv.const_null(st);
        } else if (v.type_id < mod.types.size()) {
            const auto& at = mod.types[v.type_id];
            if (at.kind == AirType::Bool || (at.kind == AirType::Int && at.bits == 1)) {
                v.spv_id = spv.const_bool(v.u_val != 0);
            } else if (at.kind == AirType::Int) {
                if (at.bits <= 8) v.spv_id = spv.const_u8(static_cast<uint8_t>(v.u_val));
                else if (at.bits <= 16) v.spv_id = spv.const_u16(static_cast<uint16_t>(v.u_val));
                else if (at.bits <= 32) v.spv_id = spv.const_u32(static_cast<uint32_t>(v.u_val));
                else v.spv_id = spv.const_u64(v.u_val);
            } else if (at.kind == AirType::Half) {
                v.spv_id = spv.const_f16_bits(static_cast<uint16_t>(v.u_val));
            } else if (at.kind == AirType::Float) {
                v.spv_id = spv.const_f32(static_cast<float>(v.f_val));
            } else if (at.kind == AirType::Vector && !v.elems.empty()) {
                std::vector<uint32_t> cs;
                for (uint32_t e : v.elems) cs.push_back(get_val(e));
                v.spv_id = spv.const_composite(st, cs);
            } else if (!v.data_words.empty() && (v.spv_id = const_from_data_words(v.type_id, v.data_words)) != 0) {
                // ConstantDataVector / ConstantDataArray (until 0.1.28 these all read as zero).
            } else if ((at.kind == AirType::Struct || at.kind == AirType::Array) && !v.elems.empty() &&
                       v.elems.size() == (at.kind == AirType::Struct ? at.elems.size() : at.count) &&
                       plain_const_tree(vid, 0)) {
                // CST_CODE_AGGREGATE of a struct or array, e.g. the default verdict { i1 true, i1 true } the
                // ray tracing intersection wrappers return: until 0.1.199 these read as zero (the wrapper then
                // rejected every candidate and ended the search; 1335 constants in the static cache's rgs_*).
                std::vector<uint32_t> cs;
                cs.reserve(v.elems.size());
                for (uint32_t e : v.elems) cs.push_back(get_val(e));
                v.spv_id = spv.const_composite(st, cs);
            } else {
                if (!v.data_words.empty() || (!v.elems.empty() && at.kind != AirType::Vector)) {
                    MLR_LOGW("AIR2SPV", "%s: constant %u (type kind %d, %zu data words, %zu elems) not materialized: "
                             "reads as zero", fn.name.c_str(), vid, static_cast<int>(at.kind), v.data_words.size(),
                             v.elems.size());
                }
                v.spv_id = spv.const_null(st);
            }
        } else {
            v.spv_id = spv.const_null(st);
        }
        return v.spv_id;
    }
    if (v.kind == AirValue::Inst) {
        // Instruction result not emitted yet: a definition after its use in emission order. Silently
        // substituting zero would hide a mistranslation, so the function fails instead.
        MLR_LOGD("AIR2SPV", "value %u read before its definition is emitted (%s)", vid, fn.name.c_str());
        if (order_err.empty()) order_err = "Value used before its definition is emitted";
        return spv.const_null(st);
    }
    v.spv_id = spv.const_null(st);
    return v.spv_id;
}

bool AirLowering::const_is_zero(uint32_t vid) {
    if (vid >= mod.values.size()) return true;
    const auto& v = mod.values[vid];
    if (v.kind != AirValue::Const) return false;
    if (v.is_null || v.is_undef) return true;
    if (!v.elems.empty()) {
        for (uint32_t e : v.elems) {
            if (e == vid) return false;
            const auto& ev = mod.values[e];
            if (ev.kind != AirValue::Const || !(ev.is_null || (ev.u_val == 0 && ev.i_val == 0 && ev.f_val == 0.0))) {
                return false;
            }
        }
        return true;
    }
    for (uint64_t w : v.data_words) {
        if (w != 0) return false;
    }
    return v.u_val == 0 && v.i_val == 0 && v.f_val == 0.0;
}

// 1 / 0 for a constant i1, -1 when not a constant.
int AirLowering::const_flag(uint32_t vid) {
    if (vid >= mod.values.size() || mod.values[vid].kind != AirValue::Const) return -1;
    const auto& v = mod.values[vid];
    if (v.is_null || v.is_undef) return 0;
    return (v.u_val != 0 || v.i_val != 0) ? 1 : 0;
}

uint32_t AirLowering::as_f32(uint32_t vid) {
    uint32_t v = get_val(vid);
    uint32_t vt = vid < mod.values.size() ? mod.values[vid].type_id : ~0u;
    if (vt < mod.types.size() && mod.types[vt].kind == AirType::Half) {
        uint32_t r = spv.alloc_id();
        spv.emit_op(115 /* OpFConvert */, {t_f32, r, v});
        return r;
    }
    return v;
}

// Decodes the module, links ray tracing functions, hoists uniform constant loads and starts the SPIR-V module (capabilities, extensions, memory model).
bool AirLowering::begin() {
    if (fn.stage != ShaderStage::Vertex && fn.stage != ShaderStage::Fragment && fn.stage != ShaderStage::Compute) {
        out_error = "Unsupported shader stage";
        return false;
    }
    if (prebuilt != nullptr) {
        mod = *prebuilt;  // compiled from MSL source (msl_to_air.hpp): no bitcode to decode
    } else if (!decode_air_module(fn, mod, out_error)) {
        return false;
    }
    if (fn.stage == ShaderStage::Compute) {
        static const std::vector<const MetallibFunction*> kNoLinked;
        if (!rt_link(mod, linked ? *linked : kNoLinked, out_error, linked_uses)) return false;
    } else if (fn.stage == ShaderStage::Vertex && linked != nullptr) {
        // A Metal Shader Converter vertex function and the stage-in function its pipeline links (air_rt_link.cpp).
        if (!stage_in_link(mod, *linked, out_error, linked_uses)) return false;
    }
    hoist_uniform_constant_loads(mod, fn.name);
    spv.add_capability(kSpvCapShader);
    spv.add_capability(kSpvCapInt64);
    spv.add_capability(kSpvCapInt16);
    spv.add_capability(kSpvCapInt8);
    spv.add_capability(kSpvCapPhysicalStorageBufferAddresses);
    spv.add_capability(kSpvCapRuntimeDescriptorArray);
    spv.add_capability(kSpvCapSampledImageArrayNonUniformIndexing);
    spv.add_extension("SPV_KHR_physical_storage_buffer");
    spv.add_extension("SPV_EXT_descriptor_indexing");
    glsl_ext = spv.import_ext_inst("GLSL.std.450");
    spv.set_memory_model(kSpvAddrPhysicalStorageBuffer64, kSpvMemGLSL450);
    return true;
}

// Common types, push constants and the bindless texture / sampler arrays.
void AirLowering::declare_types() {
    t_void = spv.type_void();
    t_bool = spv.type_bool();
    t_i16 = spv.type_int(16, 0);
    t_u32 = spv.type_int(32, 0);
    t_i32 = spv.type_int(32, 1);
    t_u64 = spv.type_int(64, 0);
    t_f32 = spv.type_float(32);
    t_v3u32 = spv.type_vector(t_u32, 3);
    t_v3f32 = spv.type_vector(t_f32, 3);
    t_v4f32 = spv.type_vector(t_f32, 4);
    t_v4u32 = spv.type_vector(t_u32, 4);
    // Push Constants (metal_runtime PushConstantsData): { u64 vs_args_bda; u64 fs_args_bda; u64 cs_args_bda;
    // u64 null_bda; u64 tbuf_table_bda; u64 bufs_a[kPcInlineBufs]; u64 bufs_b[kPcInlineBufs]; } as 5 + 16 u64
    // members. bufs_a = [[buffer(0..7)]] of the vertex / compute stage, bufs_b = those of the fragment stage: the
    // preamble reads them from the constant file instead of loading them from the StageArgs table, one memory round
    // less per draw on the argument-buffer pointer chain.
    // rbuf_views(): then u32 views_a[kPcInlineBufs], views_b[kPcInlineBufs] as 16 u32 members (kPcFirstInlineView..).
    pc_members = std::vector<uint32_t>(kPcFirstInlineBuf + 2 * kPcInlineBufs, t_u64);
    if (rbuf_views()) pc_members.resize(kPcFirstInlineView + 2 * kPcInlineBufs, t_u32);
    t_pc_struct = spv.type_struct(pc_members);
    spv.add_decorate(t_pc_struct, kSpvDecBlock);
    for (uint32_t m = 0; m < pc_members.size(); ++m) {
        const uint32_t off = m < kPcFirstInlineView ? m * 8 : kPcInlineViewOffset + (m - kPcFirstInlineView) * 4;
        spv.add_member_decorate(t_pc_struct, m, kSpvDecOffset, {off});
    }
    var_pc = spv.add_variable(spv.type_pointer(kSpvStoragePushConstant, t_pc_struct), kSpvStoragePushConstant);
    // Bindless Texture2DArray & Sampler descriptor arrays (set = 0)
    t_img2d_arr = spv.type_image(t_f32, 1 /* Dim2D */, 0, 1 /* arrayed */, 0, 1 /* sampled */, 0 /* Unknown */);
    t_img_rarray = spv.type_runtime_array(t_img2d_arr);
    var_textures = spv.add_variable(spv.type_pointer(kSpvStorageUniformConstant, t_img_rarray), kSpvStorageUniformConstant);
    spv.add_decorate(var_textures, kSpvDecDescriptorSet, {0});
    spv.add_decorate(var_textures, kSpvDecBinding, {0});
    t_sampler = spv.type_sampler();
    t_smp_rarray = spv.type_runtime_array(t_sampler);
    var_samplers = spv.add_variable(spv.type_pointer(kSpvStorageUniformConstant, t_smp_rarray), kSpvStorageUniformConstant);
    spv.add_decorate(var_samplers, kSpvDecDescriptorSet, {0});
    spv.add_decorate(var_samplers, kSpvDecBinding, {1});
    t_sampled_img = spv.type_sampled_image(t_img2d_arr);
}

// Module-level variables: Private globals and threadgroup (Workgroup) memory.
void AirLowering::declare_globals() {
    for (uint32_t gidx = 0; gidx < mod.values.size(); ++gidx) {
        const auto& gv = mod.values[gidx];
        if (gv.kind != AirValue::Global) continue;
        if (gv.type_id >= mod.types.size() || mod.types[gv.type_id].kind == AirType::Function) continue;
        if (gv.init_id == 0 || gv.init_id - 1 >= mod.values.size()) continue;
        if (gv.addrspace == 2 && gv.name.rfind("__air_sampler_state", 0) == 0) {
            // A constexpr sampler (MSL `constexpr sampler s(...)`): a constant i64 that packs the sampler's settings,
            // handed to air.sample_* as the sampler argument (listed in !air.sampler_states). First seen: Stray 1.5,
            // its pshader_draw_pixel_* (the interface library's shaders). The use reads as the constant handle of a
            // bindless slot reserved for that state (constexpr_sampler.hpp); the runtime puts a VkSampler of the
            // state there. Declared as a Private i64 variable it reached the slot arithmetic as a pointer: invalid
            // SPIR-V, and Adreno's compiler crashed on it (Stray, 0.1.17).
            const uint64_t bits = mod.values[gv.init_id - 1].u_val;
            ConstexprSampler cs;
            std::string why;
            uint32_t slot = 0;
            if (decode_constexpr_sampler(bits, cs, why)) {
                slot = constexpr_sampler_slot(bits);
            } else {
                MLR_LOGW("AIR2SPV", "%s: constexpr sampler %s (state bits 0x%llx): %s: the default sampler is used",
                         fn.name.c_str(), gv.name.c_str(), static_cast<unsigned long long>(bits), why.c_str());
            }
            if (bits & kConstexprSamplerUnknownBits) {
                MLR_LOGW("AIR2SPV", "%s: constexpr sampler %s (state bits 0x%llx) has bits of unknown meaning set "
                         "(0x%llx): created from the known fields", fn.name.c_str(), gv.name.c_str(),
                         static_cast<unsigned long long>(bits),
                         static_cast<unsigned long long>(bits & kConstexprSamplerUnknownBits));
            }
            mod.values[gidx].spv_type = t_u64;
            mod.values[gidx].spv_id = spv.const_u64(slot ? kSmpGpuIdBase + slot : 0);
            continue;
        }
        const auto& init_v = mod.values[gv.init_id - 1];
        uint32_t spv_elem_ty = map_type(gv.type_id);
        uint32_t spv_init = 0;
        if (auto ow = mod.global_init_words.find(gidx); ow != mod.global_init_words.end()) {
            // A function constant (its specialised value, or 0) or a global the static initializer sets
            // (air_decode.cpp: apply_function_constants / run_static_init).
            spv_init = const_from_scalar_words(gv.type_id, ow->second);
            if (spv_init == 0) {
                MLR_LOGW("AIR2SPV", "%s: global %s: replaced initializer of type kind %d not materialized",
                         fn.name.c_str(), gv.name.c_str(), static_cast<int>(mod.types[gv.type_id].kind));
            }
        } else if (!init_v.data_words.empty()) {
            spv_init = const_from_data_words(gv.type_id, init_v.data_words);
            if (spv_init == 0) {
                MLR_LOGW("AIR2SPV", "%s: global %u initializer (data, type kind %d) not materialized: left uninitialized",
                         fn.name.c_str(), gidx, gv.type_id < mod.types.size() ? static_cast<int>(mod.types[gv.type_id].kind) : -1);
            }
        } else if (init_v.is_null) {
            spv_init = spv.const_null(spv_elem_ty);
        } else if (!init_v.elems.empty() && !init_v.is_undef) {
            // CST_CODE_AGGREGATE initializer: SPIRV-Cross wraps MSL constant arrays in a struct (spvUnsafeArray<T, N>),
            // so a `constant spvUnsafeArray<float, 5> _w = {...}` table is a global { [5 x float] } whose initializer
            // is an aggregate around a data array. Until 0.1.95 only data and null initializers were taken: such a
            // table was declared without an initializer and read as zero or garbage, silently. Palworld 0.1.95
            // (frame probes f866 / f935): fs 8e29bf860e32 (a 5-tap blur with a vignette and a fade) read its weights
            // and offsets from two such tables and wrote 0 over the whole 1280x720 target (pass#105), from a
            // tonemapped input with mean 0.14 (pass#104): the black world.
            const uint32_t init_vid = gv.init_id - 1;
            if (init_v.type_id == gv.type_id && init_v.ce_rec_code == 0 && plain_const_tree(init_vid, 0)) {
                spv_init = get_val(init_vid);
            }
            if (spv_init == 0) {
                MLR_LOGW("AIR2SPV", "%s: global %u initializer (aggregate of %zu, type kind %d) not materialized: left "
                         "uninitialized", fn.name.c_str(), gidx, init_v.elems.size(),
                         gv.type_id < mod.types.size() ? static_cast<int>(mod.types[gv.type_id].kind) : -1);
            }
        }
        if (gv.addrspace == 3 /* threadgroup */ && fn.stage == ShaderStage::Compute) {
            // Threadgroup memory is shared by the workgroup: Workgroup storage, no initializer.
            uint32_t wvar = spv.add_variable(spv.type_pointer(kSpvStorageWorkgroup, spv_elem_ty), kSpvStorageWorkgroup);
            global_priv_vars[gidx] = wvar;
            global_wg_vars.insert(gidx);
            iface_vars.push_back(wvar);
            continue;
        }
        uint32_t pvar = spv.add_variable(
            spv.type_pointer(kSpvStoragePrivate, spv_elem_ty),
            kSpvStoragePrivate, spv_init);
        global_priv_vars[gidx] = pvar;
        iface_vars.push_back(pvar);
    }
}

// Ray query objects, the entry point and its execution modes, the start of main and its alloca variables.
void AirLowering::begin_entry_function() {
    if (fn.stage == ShaderStage::Compute) {
        for (const auto& ins : mod.insts) {
            if (ins.rec_code != 34 /* CALL */ || ins.callee_val_idx >= mod.values.size()) continue;
            const std::string& n = mod.values[ins.callee_val_idx].name;
            if (n.rfind("air.wg.barrier", 0) == 0) {  // simdgroup barriers lower to memory barriers
                cs_has_barrier = true;
                break;
            }
        }
    }
    for (const auto& ins : mod.insts) {
        if (ins.rec_code == 34 /* CALL */ && ins.callee_val_idx < mod.values.size() &&
            mod.values[ins.callee_val_idx].name == "mlr.rq.init") {
            spv.add_capability(4472 /* RayQueryKHR */);
            spv.add_extension("SPV_KHR_ray_query");
            t_rt_accel = spv.type_plain(5341 /* OpTypeAccelerationStructureKHR */);
            t_rt_query = spv.type_plain(4472 /* OpTypeRayQueryKHR */);
            var_rt_accel = spv.add_variable(
                spv.type_pointer(kSpvStorageUniformConstant, spv.type_runtime_array(t_rt_accel)),
                kSpvStorageUniformConstant);
            spv.add_decorate(var_rt_accel, kSpvDecDescriptorSet, {kRtAccelSet});
            spv.add_decorate(var_rt_accel, kSpvDecBinding, {kRtAccelBinding});
            iface_vars.push_back(var_rt_accel);
            break;
        }
    }
    main_id = spv.alloc_id();
    exec_model = (fn.stage == ShaderStage::Vertex) ? (tess_eval ? 2u /* TessellationEvaluation */ : 0u)
                                                   : (fn.stage == ShaderStage::Fragment ? 4u : 5u);
    spv.add_entry_point(exec_model, main_id, "main", iface_vars);
    // The domain is the function's; spacing and winding are pipeline state (MTLRenderPipelineDescriptor) and go
    // into the generated control stage (metal_tess.cpp).
    if (tess_eval) spv.add_execution_mode(main_id, mod.patch_type == 2 ? 24u /* Quads */ : 22u /* Triangles */);
    if (fn.stage == ShaderStage::Fragment) spv.add_execution_mode(main_id, 7 /* OriginUpperLeft */);
    if (fn.stage == ShaderStage::Fragment && frag_writes_depth) {
        spv.add_execution_mode(main_id, 12 /* DepthReplacing */);
        if (frag_depth_mode) spv.add_execution_mode(main_id, frag_depth_mode);
    }
    if (fn.stage == ShaderStage::Fragment && mod.early_fragment_tests) {
        if (!frag_writes_depth) {
            spv.add_execution_mode(main_id, 9 /* EarlyFragmentTests */);
        } else {
            // Metal rejects a depth output on an early_fragment_tests function; Vulkan would silently drop the
            // written depth. Not seen in the game's shaders: keep the late tests and say so.
            MLR_LOGW("AIR2SPV", "%s: [[early_fragment_tests]] on a function that writes depth: tests stay late",
                     fn.name.c_str());
        }
    }
    if (fn.stage == ShaderStage::Compute) spv.add_execution_mode(main_id, 17 /* LocalSize */, {8, 8, 1});
    t_fn = spv.type_function(t_void, {});
    spv.begin_function(t_void, main_id, t_fn);
    entry_lbl = spv.add_label();
    (void)entry_lbl;
    for (const auto& inst : mod.insts) {
        if (inst.rec_code == 19 /* ALLOCA */ && inst.val_idx != ~0u) {
            uint32_t air_et = mod.values[inst.val_idx].local_alloca_elem_air_type;
            uint32_t spv_et = map_type(air_et);
            uint32_t var_id = spv.alloc_id();
            spv.emit_op(59 /* OpVariable */, {spv.type_pointer(kSpvStorageFunction, spv_et), var_id, kSpvStorageFunction});
            alloca_vars[inst.val_idx] = var_id;
            mod.values[inst.val_idx].spv_id = var_id;
            mod.values[inst.val_idx].spv_type = spv.type_pointer(kSpvStorageFunction, spv_et);
        }
    }
    if (t_rt_query != 0) {
        var_rt_query = spv.alloc_id();
        spv.emit_op(59 /* OpVariable */,
                    {spv.type_pointer(kSpvStorageFunction, t_rt_query), var_rt_query, kSpvStorageFunction});
    }
}

// The instruction loop.
void AirLowering::emit_instructions() {
    for (size_t seq_i = 0; seq_i < emit_seq.size(); ++seq_i) {
        const int64_t seq_entry = emit_seq[seq_i];
        if (seq_i == clip_seq_pos) emit_grid_clip();
        if (seq_entry < 0) {
            if (!fail_reason.empty()) break;
            struct_exec(struct_plan[static_cast<size_t>(-(seq_entry + 1))]);
            continue;
        }
        const auto& inst = mod.insts[static_cast<size_t>(seq_entry)];
        if (struct_cfg) {
            cur_bb = inst.bb_idx;
            spill_cur_bb = cur_bb;  // spill reads (struct_spill) compare against the block being emitted
        } else if (inst.bb_idx != cur_bb) {
            if (inst.bb_idx < bb_labels.size()) {
                if (!block_terminated) {
                    spv.emit_op(249 /* OpBranch */, {bb_labels[inst.bb_idx]});
                }
                spv.add_label_id(bb_labels[inst.bb_idx]);
                cur_bb = inst.bb_idx;
                block_terminated = false;
            }
        }
        if (!fail_reason.empty()) break;
        if (!order_err.empty()) {
            fail_reason = order_err;
            break;
        }
        if (struct_spill && inst.rec_code != 16 /* PHI */ && inst.rec_code != 11 /* BR */ &&
            inst.rec_code != 12 /* SWITCH */) {
            for (uint32_t a : inst.args) {
                if (a < mod.values.size()) refresh_local_ptr(a, 0);
            }
        }

        uint32_t rc = inst.rec_code;
        if (inst.val_idx != ~0u && inst.val_idx >= mod.values.size()) {
            fail_reason = "Out-of-range inst val_idx";
            break;
        }
        bool args_ok = true;
        if (rc == 11 /* BR */) {
            if (inst.args.size() >= 3 && inst.args[2] >= mod.values.size()) args_ok = false;
        } else if (rc == 12 /* SWITCH */) {
            if (!inst.args.empty() && inst.args[0] >= mod.values.size()) args_ok = false;
        } else {
            for (uint32_t av : inst.args) {
                if (av >= mod.values.size()) { args_ok = false; break; }
            }
            if (rc == 34 /* CALL */ && inst.callee_val_idx >= mod.values.size()) args_ok = false;
        }
        if (!args_ok) {
            fail_reason = "Forward or out-of-range value reference (rc=" + std::to_string(rc) + ")";
            break;
        }
        if (!multi_ptrs.empty()) {
            // Pointers that select between locals are understood by GEP, LOAD, STORE and pointer BITCAST only.
            const bool multi_ok = rc == 43 /* GEP */ || rc == 20 /* LOAD */ || rc == 24 || rc == 44 /* STORE */ ||
                                  rc == 16 /* PHI */ || (rc == 3 /* CAST */ && inst.op_kind == 11 /* BITCAST */);
            for (size_t ai = 0; ai < inst.args.size() && !multi_ok; ++ai) {
                // STORE: only the pointer operand may be one (storing the pointer itself is unsupported).
                if (multi_ptrs.count(inst.args[ai])) {
                    fail_reason = "Unsupported use of a phi/select of local pointers (rc=" + std::to_string(rc) + ")";
                    break;
                }
            }
            if ((rc == 24 || rc == 44) && inst.args.size() >= 2 && multi_ptrs.count(inst.args[0]) &&
                multi_ptrs.count(inst.args[1])) {
                fail_reason = "Store of a phi/select of local pointers";
            }
            if (!fail_reason.empty()) break;
        }
        switch (rc) {
            case 19: /* ALLOCA */
                break;

            case 43: /* GEP */
                lower_gep(inst);
                break;

            case 20: /* LOAD */
                lower_load(inst);
                break;

            case 24:
            case 44: /* STORE */
                lower_store(inst);
                break;

            case 2: /* BINOP */
                lower_binop(inst);
                break;

            case 56: /* UNOP */
                lower_unop(inst);
                break;

            case 58: /* FREEZE */
                lower_freeze(inst);
                break;

            case 59: /* ATOMICRMW */
                lower_atomicrmw(inst);
                break;

            case 15: /* UNREACHABLE */
                lower_unreachable(inst);
                break;

            case 8: /* SHUFFLEVEC */
                lower_shufflevector(inst);
                break;

            case 3: /* CAST */
                lower_cast(inst);
                break;

            case 28: /* CMP2 */
                lower_cmp(inst);
                break;

            case 5:
            case 29: /* SELECT / VSELECT */
                lower_select(inst);
                break;

            case 6: /* EXTRACTELT */
                lower_extractelement(inst);
                break;

            case 7: /* INSERTELT */
                lower_insertelement(inst);
                break;

            case 26: /* EXTRACTVAL */
                lower_extractvalue(inst);
                break;

            case 27: /* INSERTVAL */
                lower_insertvalue(inst);
                break;

            case 34: /* CALL */
                lower_call(inst);
                break;

            case 10: /* RET */
                lower_ret(inst);
                break;

            case 11: /* BR */
                lower_br(inst);
                break;

            case 16: /* PHI */
                lower_phi(inst);
                break;

            case 12: /* SWITCH */
                lower_switch(inst, rc);
                break;

            default:
                break;
        }

        // Structured CFG with relocated blocks (struct_spill): store values that are read after a loop they are
        // defined in right after their definition; phis there are SSA loads of their edge variable, so they are
        // spilled like any other value.
        if (struct_spill && fail_reason.empty() && inst.val_idx != ~0u && inst.val_idx < spill_escapes.size()) {
            spill_defined[inst.val_idx] = 1;
            if (spill_escapes[inst.val_idx] && multi_ptrs.count(inst.val_idx)) {
                // Its root/index ids cannot be re-materialized in another block like a plain local GEP.
                fail_reason = "Phi/select of local pointers used across spilled blocks";
            } else if (spill_escapes[inst.val_idx] && rc != 19 /* ALLOCA */ && !local_ptrs.count(inst.val_idx)) {
                uint32_t id = mod.values[inst.val_idx].spv_id;
                uint32_t ty = id ? spv.result_type_of(id) : 0;
                if (ty != 0) {
                    uint32_t var = new_entry_var(ty);
                    spill_var[inst.val_idx] = var;
                    spill_var_type[inst.val_idx] = ty;
                    spv.emit_op(62 /* OpStore */, {var, id});
                }
                // ty == 0: the value is a module-level id (constant / global / entry-block variable)
                // that dominates every block, so it is used directly.
            }
        }
    }
}

// Patches phis, closes the function and writes the module.
bool AirLowering::finish() {
    if (fail_reason.empty() && !order_err.empty()) fail_reason = order_err;
    if (!fail_reason.empty()) {
        out_error = fail_reason;
        return false;
    }
    if (struct_cfg) {
        if (!sctx.empty()) {
            out_error = "Structured CFG: constructs left open";
            return false;
        }
        if (!block_terminated) spv.emit_op(255 /* OpUnreachable */, {});
        spv.end_function();
        emit_aux_functions();
        spv.insert_function_words(entry_var_pos, entry_var_words);
        out_spirv = spv.finalize();
        zero_undef_operands(out_spirv);
        return true;
    }
    // Patch all OpPhi incoming value IDs and predecessor block labels now that all blocks are lowered.
    for (const auto& pp : pending_phis) {
        for (size_t i = 0; i < pp.incoming.size(); ++i) {
            int64_t val_idx = pp.incoming[i].first;
            uint32_t pred_bb = pp.incoming[i].second;
            uint32_t val_spv = (val_idx >= 0 && static_cast<size_t>(val_idx) < mod.values.size())
                                   ? get_val(static_cast<uint32_t>(val_idx))
                                   : spv.const_u32(0);
            uint32_t lbl_spv = (pred_bb < bb_labels.size()) ? bb_labels[pred_bb] : entry_lbl;
            spv.patch_function_word(pp.op_start + i * 2, val_spv);
            spv.patch_function_word(pp.op_start + i * 2 + 1, lbl_spv);
        }
    }
    if (!block_terminated) spv.emit_op(253 /* OpReturn */, {});
    if (need_dummy_exit) {
        spv.add_label_id(dummy_exit_lbl);
        spv.emit_op(253 /* OpReturn */, {});
    }
    spv.end_function();
    emit_aux_functions();
    out_spirv = spv.finalize();
    zero_undef_operands(out_spirv);
    return true;
}

}  // namespace machlator::gfx::metal::air

namespace machlator::gfx::metal {

bool lower_air_bitcode_to_spirv(const MetallibFunction& fn, std::vector<uint32_t>& out_spirv,
                                std::string& out_error, const std::vector<const MetallibFunction*>* linked,
                                std::vector<uint32_t>* linked_uses) {
    return air::AirLowering(fn, out_spirv, out_error, linked, linked_uses).run();
}

bool lower_air_module_to_spirv(const MetallibFunction& fn, const air::AirModule& mod, std::vector<uint32_t>& out_spirv,
                               std::string& out_error) {
    return air::AirLowering(fn, mod, out_spirv, out_error).run();
}

}  // namespace machlator::gfx::metal
