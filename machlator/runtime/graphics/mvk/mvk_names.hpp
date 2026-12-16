#pragma once

// Names and code patterns of mvk_direct.cpp. No Vulkan, Android or loader headers: tested on the PC
// (tests/test_mvk_direct).

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace machlator::gfx::mvk {

// "vkCmdPipelineBarrier2KHR" -> "vkCmdPipelineBarrier2": what an extension's function is called once Vulkan took it over.
// A name without such a suffix comes back as it is.
inline std::string_view core_name(std::string_view n) {
    for (std::string_view s : {std::string_view("KHR"), std::string_view("EXT")}) {
        if (n.size() > s.size() && n.ends_with(s)) return n.substr(0, n.size() - s.size());
    }
    return n;
}

// Called with an instance or a physical device: asked from vkGetInstanceProcAddr. (Android's loader writes an error for
// each such name vkGetDeviceProcAddr is asked for.)
inline bool instance_level(std::string_view n) {
    if (n.starts_with("vkGetPhysicalDevice") || n.starts_with("vkEnumerate") || n.starts_with("vkGetDisplay") ||
        n.starts_with("vkCreateDisplay")) {
        return true;
    }
    if (n.starts_with("vkCreate") && n.find("Surface") != std::string_view::npos) return true;
    return n == "vkCreateInstance" || n == "vkDestroyInstance" || n == "vkCreateDevice" || n == "vkGetInstanceProcAddr" ||
           n == "vkDestroySurfaceKHR" || n == "vkReleaseDisplayEXT";
}

// VK_EXT_debug_utils, _debug_report and _debug_marker: names and messages for developers' tools.
inline bool debug_name(std::string_view n) { return n.starts_with("vk") && n.find("Debug") != std::string_view::npos; }

// Functions that hand out Metal objects or MoltenVK's own settings. There is no MoltenVK between the game and the driver.
inline bool moltenvk_private(std::string_view n) {
    if (n == "vkCreateMacOSSurfaceMVK") return false;
    return n.ends_with("MVK") || n.find("MetalHandle") != std::string_view::npos || n == "vkExportMetalObjectsEXT";
}

// Of those, the ones that work on MoltenVK's own global settings and take no handle of ours: left as they are in the
// game's image.
inline bool left_to_moltenvk(std::string_view n) {
    return n == "vkGetMoltenVKConfigurationMVK" || n == "vkSetMoltenVKConfigurationMVK" ||
           n == "vkGetVersionStringsMVK" || n == "vk_icdNegotiateLoaderICDInterfaceVersion";
}

// --- what is written over an entry point ---

constexpr size_t kJumpBytes = 16;
constexpr size_t kNamedStubBytes = 32;

// ldr x16, #8 ; br x16 ; .quad target. x16 is the register a linker's stub may use between a call and its target.
inline void encode_jump(uint32_t out[4], uint64_t target) {
    out[0] = 0x58000050u;
    out[1] = 0xD61F0200u;
    std::memcpy(&out[2], &target, sizeof(target));
}

// ldr x0, name ; ldr x16, fn ; br x16 ; nop ; .quad name ; .quad fn: calls fn(name) in place of the function.
inline void encode_named_stub(uint32_t out[8], uint64_t name, uint64_t fn) {
    out[0] = 0x58000080u;
    out[1] = 0x580000B0u;
    out[2] = 0xD61F0200u;
    out[3] = 0xD503201Fu;
    std::memcpy(&out[4], &name, sizeof(name));
    std::memcpy(&out[6], &fn, sizeof(fn));
}

// One entry point of the image: several exported names may be one function (vkCmdDrawIndirectCount, ...KHR, ...AMD).
struct Entry {
    uint64_t off = 0;                 // from the image's base
    uint64_t room = 0;                // bytes that belong to it; 0: not the start of a function
    std::vector<std::string> names;   // without the leading '_', the shortest (Vulkan's own name) first
};

// `exports`: (symbol, offset) of the image's exports; `starts`: where its functions begin, ascending.
inline std::vector<Entry> plan_entries(const std::vector<std::pair<std::string, uint64_t>>& exports,
                                       const std::vector<uint32_t>& starts) {
    std::vector<std::pair<uint64_t, std::string>> vk;
    for (const auto& [name, off] : exports) {
        if (name.starts_with("_vk")) vk.emplace_back(off, name.substr(1));
    }
    std::sort(vk.begin(), vk.end(), [](const auto& a, const auto& b) {
        if (a.first != b.first) return a.first < b.first;
        if (a.second.size() != b.second.size()) return a.second.size() < b.second.size();
        return a.second < b.second;
    });
    std::vector<Entry> out;
    for (auto& [off, name] : vk) {
        if (out.empty() || out.back().off != off) out.push_back({off, 0, {}});
        out.back().names.push_back(std::move(name));
    }
    for (size_t i = 0; i < out.size(); ++i) {
        const auto it = std::upper_bound(starts.begin(), starts.end(), out[i].off);
        if (it == starts.begin() || *(it - 1) != out[i].off) continue;
        uint64_t end = it != starts.end() ? uint64_t{*it} : out[i].off + kJumpBytes;
        if (i + 1 < out.size()) end = std::min(end, out[i + 1].off);
        out[i].room = end - out[i].off;
    }
    return out;
}

}  // namespace machlator::gfx::mvk
