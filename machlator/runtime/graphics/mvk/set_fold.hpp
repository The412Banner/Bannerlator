#pragma once

// More descriptor sets than the driver takes, for games that call Vulkan themselves (mvk_direct.hpp).
//
// MoltenVK has no real limit on the number of descriptor sets in a pipeline layout: it spreads them over Metal's
// argument tables. A phone's driver has one per set in hardware (Adreno: 4 to 8) and does not check: Turnip writes the
// ninth set over the number of sets and reads past the list (Path of Exile, ten sets, 0.3.91: SIGSEGV in
// vkCreatePipelineLayout).
//
// So a pipeline layout with more sets than the driver's maximum, N, reaches it with N. Sets 0 .. N-2 stay what they are.
// Sets N-1 and up become one: binding b of set s is binding b * 16 + (s - (N-1)) of it, in the shaders and in the layout.
// The game goes on making, writing and binding its own sets; before a draw or a dispatch that uses some of the upper ones, a
// set with a copy of their descriptors is bound (kept, and used again while the game's sets stay the same). Layouts that fit
// are not touched.
//
// Only Vulkan's headers: tested on the PC's own GPU (tests/test_mvk_direct).

#include <vulkan/vulkan_core.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace machlator::gfx::mvk::fold {

using GetProc = PFN_vkVoidFunction (*)(const char* name);  // the driver's device-level functions
using Log = void (*)(bool warning, const char* text);

constexpr uint32_t kMaxFolded = 16;  // of the game's sets in the driver's last one: a game has at most N + 15

// Before any other call. `max_sets`: maxBoundDescriptorSets of the driver. false: a function is missing, function() then
// gives nothing and the game's sets reach the driver as they are.
bool start(VkDevice device, uint32_t max_sets, GetProc get, Log log);

// What the game is to call in place of the driver's function; null: the driver's own.
PFN_vkVoidFunction function(std::string_view core_name);

// maxBoundDescriptorSets the game may be told.
uint32_t sets_offered(uint32_t driver_max);

// For the log: how many sets the game uses, and what was done about it. Empty before its first pipeline layout.
std::string summary();

// Binding and set numbers of a SPIR-V module whose sets from `first` on are folded. `out` is left empty when nothing had to
// change. The return value is the highest set number in the module, -1 without one; -2: a set that does not fit
// (first + kMaxFolded or above), the module is not to be used.
int fold_shader(const uint32_t* code, size_t words, uint32_t first, std::vector<uint32_t>& out);

}  // namespace machlator::gfx::mvk::fold
