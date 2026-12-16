// Constexpr samplers (MSL `constexpr sampler s(filter::linear, address::clamp_to_edge)`): a sampler whose state is
// part of the shader, not an MTLSamplerState the game binds.
//
// In AIR such a sampler is a module global `__air_sampler_state*` (addrspace 2) holding an i64 that packs the state;
// the MSL compiler (msl_to_air.cpp) emits the same global with the same packing. The translator (air_lower.cpp,
// declare_globals) turns it into a constant sampler handle kSmpGpuIdBase + slot, where `slot` is a slot of the
// bindless sampler table reserved for that state (constexpr_sampler_slot); the runtime fills the reserved slots with
// real VkSamplers (metal_runtime_shader_library.inl, realize_constexpr_samplers).
//
// Packing (64 bits). Fields marked [AIR] are read from Apple's encoding as observed: Stray 1.5's interface shaders
// carry 0x807bff0000080a49 = clamp_to_edge on s / t / r, linear mag and min filter, no mip filter, anisotropy 1, lod
// clamp [0, 65504] (the largest half, Metal's FLT_MAX default); fields marked [MSL] are positions this runtime
// chose for settings no observed AIR sampler uses (the decoder reads them in the same places and logs the result).
//   bits  0- 2 s_address, 3-5 t_address, 6-8 r_address [AIR]: 0 clamp_to_zero, 1 clamp_to_edge, 2 repeat,
//              3 mirrored_repeat, 4 clamp_to_border
//   bits  9-10 mag_filter, 11-12 min_filter [AIR]: 0 nearest, 1 linear
//   bits 13-14 mip_filter [AIR]: 0 none, 1 nearest, 2 linear
//   bit  15    coord [MSL]: 0 normalized, 1 pixel
//   bits 19-23 max_anisotropy [AIR] (1..16)
//   bits 24-39 lod_min_clamp, 40-55 lod_max_clamp [AIR]: IEEE half
//   bits 56-59 compare_func [MSL]: 0 none, 1 less, 2 less_equal, 3 greater, 4 greater_equal, 5 equal, 6 not_equal,
//              7 always, 8 never
//   bits 60-61 border_color [MSL]: 0 transparent_black, 1 opaque_black, 2 opaque_white
//   bit  63    set in every observed AIR sampler [AIR], meaning unknown; the MSL compiler sets it too
// Bits 16-18 and 62 are not known: a sampler with any of them set is still created from the fields above and the
// bits are logged.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace machlator::gfx::metal {

struct ConstexprSampler {
    uint32_t s_address = 1, t_address = 1, r_address = 1;  // MSL enum (see above)
    uint32_t mag_filter = 0, min_filter = 0, mip_filter = 0;
    bool pixel_coord = false;
    uint32_t max_anisotropy = 1;
    float lod_min = 0.0f, lod_max = 65504.0f;
    uint32_t compare_func = 0;
    uint32_t border_color = 0;
};

// Slots 960 .. 1022 of the bindless sampler table hold constexpr samplers; MTLSamplerStates use the slots below.
// Slot 1023 stays the default sampler: the nil handle 0 masks to it ((0 - kSmpGpuIdBase) & 1023).
constexpr uint32_t kConstexprSamplerSlots = 63;
constexpr uint32_t kConstexprSamplerFirstSlot = 1023 - kConstexprSamplerSlots;
constexpr uint64_t kConstexprSamplerBit63 = 1ULL << 63;
constexpr uint64_t kConstexprSamplerUnknownBits = (7ULL << 16) | (1ULL << 62);

uint64_t encode_constexpr_sampler(const ConstexprSampler& s);
// False when a field is out of range (an address mode above 4, ...): `why` says which.
bool decode_constexpr_sampler(uint64_t bits, ConstexprSampler& out, std::string& why);
// "s/t/r=clamp_to_edge/... mag/min/mip=linear/linear/none lod=[0,65504] aniso=1 compare=none coord=normalized ..."
std::string describe_constexpr_sampler(const ConstexprSampler& s);

// Registry of the states translated so far: state bits -> reserved slot, kept in <shader cache dir>/
// constexpr_samplers.txt so that cached SPIR-V modules and the slots they name stay in step across runs.
// `cache_dir` "" = in memory only (tests). Called by init_shader_disk_cache.
void constexpr_sampler_registry_open(const std::string& cache_dir);
// Reserved slot of a state (registers it on first use). When all kConstexprSamplerSlots are taken: 0 (the default
// sampler), logged.
uint32_t constexpr_sampler_slot(uint64_t bits);
// Every registered state is in the file (tries to write it again when not). A translated module names its slot as a
// constant, so it may go to the shader cache only when this holds.
bool constexpr_sampler_registry_saved();
size_t constexpr_sampler_count();
// Entry i (registration order): its state bits and slot. False past the end.
bool constexpr_sampler_at(size_t i, uint64_t& bits, uint32_t& slot);

}  // namespace machlator::gfx::metal
