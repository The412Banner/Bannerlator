// Constexpr sampler packing and slot registry (constexpr_sampler.hpp).

#include "constexpr_sampler.hpp"

#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "../../core/logger.hpp"

namespace machlator::gfx::metal {

namespace {

constexpr const char* kTag = "MLR_MTL";
constexpr const char* kRegistryFile = "/constexpr_samplers.txt";

uint16_t half_bits(float f) {
    if (!(f >= 0.0f)) return 0;  // negative / NaN clamp to 0
    if (f >= 65504.0f) return 0x7bff;
    uint32_t x = 0;
    std::memcpy(&x, &f, 4);
    const int32_t exp = static_cast<int32_t>((x >> 23) & 0xFF) - 127 + 15;
    const uint32_t mant = x & 0x7FFFFFu;
    if (exp <= 0) {
        if (exp < -10) return 0;
        return static_cast<uint16_t>((mant | 0x800000u) >> (14 - exp));
    }
    return static_cast<uint16_t>((static_cast<uint32_t>(exp) << 10) | (mant >> 13));
}

float half_value(uint16_t h) {
    const uint32_t exp = (h >> 10) & 0x1F, mant = h & 0x3FF;
    float v = 0.0f;
    if (exp == 0) {
        v = std::ldexp(static_cast<float>(mant), -24);
    } else if (exp == 31) {
        v = mant ? NAN : INFINITY;
    } else {
        v = std::ldexp(static_cast<float>(mant | 0x400), static_cast<int>(exp) - 25);
    }
    return (h & 0x8000) ? -v : v;
}

const char* address_name(uint32_t a) {
    static const char* const kNames[] = {"clamp_to_zero", "clamp_to_edge", "repeat", "mirrored_repeat",
                                         "clamp_to_border"};
    return a < 5 ? kNames[a] : "?";
}
const char* compare_name(uint32_t c) {
    static const char* const kNames[] = {"none", "less", "less_equal", "greater", "greater_equal",
                                         "equal", "not_equal", "always", "never"};
    return c < 9 ? kNames[c] : "?";
}

struct Registry {
    std::mutex mtx;
    std::string file;  // "" = memory only
    std::vector<std::pair<uint64_t, uint32_t>> entries;
    std::unordered_map<uint64_t, uint32_t> slots;
    bool full_logged = false;
    bool saved = true;  // the file holds every entry
};

// Writes the whole registry (63 lines at most) beside the file and renames it over: a write cut short must not leave a
// torn line behind, which would hand the same slot to another state on the next run.
bool save_registry(const Registry& r) {
    if (r.file.empty()) return true;
    const std::string tmp = r.file + ".tmp";
    FILE* f = std::fopen(tmp.c_str(), "w");
    bool ok = f != nullptr;
    if (f) {
        for (const auto& [bits, slot] : r.entries) ok = std::fprintf(f, "%016" PRIx64 " %u\n", bits, slot) > 0 && ok;
        ok = (std::fclose(f) == 0) && ok;
    }
    if (ok) {
        std::error_code ec;
        std::filesystem::rename(tmp, r.file, ec);
        ok = !ec;
    }
    if (!ok) {
        MLR_LOGW(kTag, "Constexpr samplers: cannot write %s; shaders that use one are not cached until it works",
                 r.file.c_str());
    }
    return ok;
}

Registry& registry() {
    static Registry r;
    return r;
}

}  // namespace

uint64_t encode_constexpr_sampler(const ConstexprSampler& s) {
    uint64_t b = 0;
    b |= static_cast<uint64_t>(s.s_address & 7) | (static_cast<uint64_t>(s.t_address & 7) << 3) |
         (static_cast<uint64_t>(s.r_address & 7) << 6);
    b |= (static_cast<uint64_t>(s.mag_filter & 3) << 9) | (static_cast<uint64_t>(s.min_filter & 3) << 11) |
         (static_cast<uint64_t>(s.mip_filter & 3) << 13);
    b |= static_cast<uint64_t>(s.pixel_coord ? 1 : 0) << 15;
    b |= static_cast<uint64_t>(s.max_anisotropy & 0x1F) << 19;
    b |= static_cast<uint64_t>(half_bits(s.lod_min)) << 24;
    b |= static_cast<uint64_t>(half_bits(s.lod_max)) << 40;
    b |= static_cast<uint64_t>(s.compare_func & 0xF) << 56;
    b |= static_cast<uint64_t>(s.border_color & 3) << 60;
    b |= kConstexprSamplerBit63;
    return b;
}

bool decode_constexpr_sampler(uint64_t b, ConstexprSampler& s, std::string& why) {
    s = ConstexprSampler{};
    s.s_address = static_cast<uint32_t>(b & 7);
    s.t_address = static_cast<uint32_t>((b >> 3) & 7);
    s.r_address = static_cast<uint32_t>((b >> 6) & 7);
    s.mag_filter = static_cast<uint32_t>((b >> 9) & 3);
    s.min_filter = static_cast<uint32_t>((b >> 11) & 3);
    s.mip_filter = static_cast<uint32_t>((b >> 13) & 3);
    s.pixel_coord = ((b >> 15) & 1) != 0;
    s.max_anisotropy = static_cast<uint32_t>((b >> 19) & 0x1F);
    s.lod_min = half_value(static_cast<uint16_t>((b >> 24) & 0xFFFF));
    s.lod_max = half_value(static_cast<uint16_t>((b >> 40) & 0xFFFF));
    s.compare_func = static_cast<uint32_t>((b >> 56) & 0xF);
    s.border_color = static_cast<uint32_t>((b >> 60) & 3);
    why.clear();
    if (s.s_address > 4 || s.t_address > 4 || s.r_address > 4) why = "address mode out of range";
    if (s.mag_filter > 1 || s.min_filter > 1) why = "filter out of range";
    if (s.mip_filter > 2) why = "mip filter out of range";
    if (s.compare_func > 8) why = "compare function out of range";
    if (s.border_color > 2) why = "border color out of range";
    if (!(s.lod_min >= 0.0f) || !(s.lod_max >= s.lod_min)) why = "lod clamp range invalid";
    if (s.max_anisotropy == 0) s.max_anisotropy = 1;
    if (s.max_anisotropy > 16) why = "max anisotropy above 16";
    return why.empty();
}

std::string describe_constexpr_sampler(const ConstexprSampler& s) {
    static const char* const kFilter[] = {"nearest", "linear", "?", "?"};
    static const char* const kMip[] = {"none", "nearest", "linear", "?"};
    static const char* const kBorder[] = {"transparent_black", "opaque_black", "opaque_white", "?"};
    char buf[256];
    std::snprintf(buf, sizeof(buf),
                  "s/t/r=%s/%s/%s mag/min/mip=%s/%s/%s lod=[%g,%g] aniso=%u compare=%s coord=%s border=%s",
                  address_name(s.s_address), address_name(s.t_address), address_name(s.r_address),
                  kFilter[s.mag_filter & 3], kFilter[s.min_filter & 3], kMip[s.mip_filter & 3], s.lod_min, s.lod_max,
                  s.max_anisotropy, compare_name(s.compare_func), s.pixel_coord ? "pixel" : "normalized",
                  kBorder[s.border_color & 3]);
    return buf;
}

void constexpr_sampler_registry_open(const std::string& cache_dir) {
    Registry& r = registry();
    std::lock_guard lock(r.mtx);
    r.entries.clear();
    r.slots.clear();
    r.full_logged = false;
    r.saved = true;
    r.file = cache_dir.empty() ? std::string() : cache_dir + kRegistryFile;
    if (r.file.empty()) return;
    if (FILE* f = std::fopen(r.file.c_str(), "r")) {
        char line[128];
        while (std::fgets(line, sizeof(line), f)) {
            unsigned long long bits = 0;
            unsigned slot = 0;
            if (std::sscanf(line, "%llx %u", &bits, &slot) != 2) continue;
            if (slot < kConstexprSamplerFirstSlot || slot >= kConstexprSamplerFirstSlot + kConstexprSamplerSlots ||
                r.slots.count(bits)) {
                continue;
            }
            r.slots[bits] = slot;
            r.entries.emplace_back(bits, slot);
        }
        std::fclose(f);
    }
    MLR_LOGI(kTag, "Constexpr samplers: %zu state(s) known from %s", r.entries.size(), r.file.c_str());
}

uint32_t constexpr_sampler_slot(uint64_t bits) {
    Registry& r = registry();
    std::lock_guard lock(r.mtx);
    auto it = r.slots.find(bits);
    if (it != r.slots.end()) return it->second;
    if (r.entries.size() >= kConstexprSamplerSlots) {
        if (!r.full_logged) {
            r.full_logged = true;
            MLR_LOGW(kTag, "Constexpr samplers: all %u reserved slots taken, state 0x%016" PRIx64
                     " (and later ones) use the default sampler", kConstexprSamplerSlots, bits);
        }
        return 0;
    }
    // The first slot no entry uses (a damaged file can leave a gap, so the count alone is not enough).
    uint32_t slot = kConstexprSamplerFirstSlot;
    for (bool taken = true; taken;) {
        taken = false;
        for (const auto& e : r.entries) taken |= e.second == slot;
        if (taken) ++slot;
    }
    r.entries.emplace_back(bits, slot);
    r.slots[bits] = slot;
    r.saved = save_registry(r);
    return slot;
}

bool constexpr_sampler_registry_saved() {
    Registry& r = registry();
    std::lock_guard lock(r.mtx);
    if (!r.saved) r.saved = save_registry(r);
    return r.saved;
}

size_t constexpr_sampler_count() {
    Registry& r = registry();
    std::lock_guard lock(r.mtx);
    return r.entries.size();
}

bool constexpr_sampler_at(size_t i, uint64_t& bits, uint32_t& slot) {
    Registry& r = registry();
    std::lock_guard lock(r.mtx);
    if (i >= r.entries.size()) return false;
    bits = r.entries[i].first;
    slot = r.entries[i].second;
    return true;
}

}  // namespace machlator::gfx::metal
