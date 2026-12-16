#pragma once

// Splitting of large direct indexed draws into several vkCmdDrawIndexed (workaround for Mesa issue 17166, "turnip:
// Cyberpunk 2077 hangs on Adreno 830 (RBBM: GPC error)"). On Adreno 830 with Turnip a direct indexed draw with many
// indices hangs the GPU (KGSL "RBBM: GPC error", then VK_ERROR_DEVICE_LOST); a driver fork fixed it by cutting such
// draws into pieces of 6144 indices with CP_WAIT_FOR_IDLE between them. The runtime does the same cut on its side
// (metal_runtime_rec_draw_dispatch.inl, enc_draw_indexed_impl) until the fix is in the user's Turnip.
//
// Pure functions without Vulkan: the chunk plan for a topology and the start-up decision. Tested on the PC
// (tests/test_draw_split).

#include <cstdint>

namespace machlator::gfx::metal::draw_split {

// Index count of a chunk by default: the value of the driver fork (branch turnip-cyberpunk2077-indexed-draw-split).
constexpr uint32_t kDefaultThreshold = 6144;
// Smallest threshold a marker may set (smaller values are raised to it): a chunk must hold more than a strip overlap.
constexpr uint32_t kMinThreshold = 16;

// First Mesa version (VK_MAKE_API_VERSION(0, major, minor, patch), the driverVersion Turnip reports) that contains the
// fix of issue 17166. Raise it to the Mesa release the fix is merged into: from that version on the workaround stays off
// by itself. Until the fix is merged: all versions (UINT32_MAX = no Turnip version is known to be fixed).
constexpr uint32_t kTurnipFixedVersion = UINT32_MAX;
// Turn the split on by itself for Adreno 830 on the Qualcomm (proprietary) driver too. Off until a test shows the
// hang there; the launcher's Debug switch "Split large indexed draws" = On forces it on any driver meanwhile
// (2026-12-08: a Lenovo TB322FC, 8 Elite on Qualcomm driver 891.14, lost the device 18 s into Cyberpunk's open world
// with the split off; the faulting unit is not known yet).
constexpr bool kAutoOnQualcommA830 = false;

enum class Topology : uint8_t { PointList, LineList, TriangleList, LineStrip, TriangleStrip, Other };

enum class Kind : uint8_t {
    Whole,           // at or below the threshold (or splitting is off): one draw as before
    Split,           // cut into chunks
    KeptRestart,     // above the threshold, but primitive restart is on: not cut (a cut could land inside a primitive)
    KeptTopology,    // above the threshold, topology not handled (patch lists): not cut
};

struct Plan {
    Kind kind = Kind::Whole;
    uint32_t step = 0;     // indices per chunk (the last one may be shorter)
    uint32_t overlap = 0;  // indices a chunk repeats from the previous one (strips: 1 line, 2 triangle)
    uint32_t chunks = 1;
};

// Plan for a draw of `count` indices. `restart`: primitive restart enabled for the draw. Lists are cut at whole
// primitives (triangle list: multiple of 3, line list: 2, point list: any); strips without restart overlap the
// previous chunk (line strip: 1 index, triangle strip: 2) and a triangle strip advances by an even count, so every
// triangle keeps its winding parity. A trailing incomplete primitive of a list stays in the last chunk, as in the
// whole draw.
constexpr Plan plan(Topology topo, bool restart, uint32_t count, uint32_t threshold) {
    Plan p;
    if (threshold == 0 || count <= threshold) return p;
    if (threshold < kMinThreshold) threshold = kMinThreshold;
    if (count <= threshold) return p;
    if (restart) {
        p.kind = Kind::KeptRestart;
        return p;
    }
    switch (topo) {
        case Topology::PointList: p.step = threshold; break;
        case Topology::LineList: p.step = threshold - threshold % 2; break;
        case Topology::TriangleList: p.step = threshold - threshold % 3; break;
        case Topology::LineStrip:
            p.step = threshold;
            p.overlap = 1;
            break;
        case Topology::TriangleStrip:
            p.step = threshold - threshold % 2;  // advance step - 2 is even: odd triangles stay odd
            p.overlap = 2;
            break;
        default: p.kind = Kind::KeptTopology; return p;
    }
    p.kind = Kind::Split;
    const uint32_t advance = p.step - p.overlap;
    // Chunk i covers [i * advance, i * advance + step); the last one ends at count.
    p.chunks = 1 + (count - p.step + advance - 1) / advance;
    return p;
}

// Calls f(first, n) for every chunk of a Split plan (first = index offset added to the draw's firstIndex), in order.
template <class F>
constexpr void for_each_chunk(const Plan& p, uint32_t count, F&& f) {
    if (p.kind != Kind::Split) {
        f(0u, count);
        return;
    }
    const uint32_t advance = p.step - p.overlap;
    for (uint32_t start = 0;; start += advance) {
        const uint32_t end = count - start > p.step ? start + p.step : count;
        f(start, end - start);
        if (end == count) break;
    }
}

// Start-up decision. The launcher's Debug switch: Auto (Absent), Off, or On (forces it on). The "nowait" variant (no
// barrier between chunks) is kept for tests; the launcher does not offer it.
enum class Marker : uint8_t { Absent, Off, On };
enum class Mode : uint8_t { Off, Split, SplitWait };

struct Decision {
    Mode mode = Mode::Off;
    const char* why = "";
};

// `turnip`: driverID MESA_TURNIP. `model`: Adreno number as hex digits (device::gpu_model_code: 0x830, 0x825).
// `driver_version`: VkPhysicalDeviceProperties::driverVersion (Mesa packs its version like VK_MAKE_API_VERSION).
// `nowait`: the marker asks for chunks without the barrier between them.
constexpr Decision decide(Marker marker, bool nowait, bool turnip, uint32_t model, uint32_t driver_version,
                          uint32_t fixed_version = kTurnipFixedVersion) {
    const Mode on = nowait ? Mode::Split : Mode::SplitWait;
    if (marker == Marker::Off) return {Mode::Off, "turned off by the launcher's Debug switch"};
    if (marker == Marker::On) return {on, "forced on by the launcher's Debug switch"};
    if (!turnip) {
        // Adreno 830 on the Qualcomm driver: not shown to hang yet. Set kAutoOnQualcommA830 once a benchmark run with
        // the marker on the system driver proves the same fault there.
        if (kAutoOnQualcommA830 && model == 0x830) return {on, "Qualcomm driver on Adreno 830 (same indexed-draw fault)"};
        if (model == 0x830) {
            return {Mode::Off, "not Turnip (the hang is a Turnip bug; on DEVICE_LOST try the launcher's Debug switch "
                               "\"Split large indexed draws\" = On)"};
        }
        return {Mode::Off, "not Turnip (the hang is a Turnip bug)"};
    }
    if (model != 0x830) return {Mode::Off, "not Adreno 830 (only the 830 hangs)"};
    if (driver_version >= fixed_version) return {Mode::Off, "this Turnip version has the fix"};
    return {on, "Turnip on Adreno 830 without the fix of Mesa issue 17166"};
}

}  // namespace machlator::gfx::metal::draw_split
