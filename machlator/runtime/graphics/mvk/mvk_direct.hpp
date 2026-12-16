#pragma once

// Games that draw with Vulkan on a Mac carry MoltenVK, a translator from Vulkan to Metal: linked into the executable
// (Path of Exile) or as libMoltenVK.dylib / libvulkan.dylib. Here that would be Vulkan -> Metal -> Vulkan. Such a game
// exports or calls the Vulkan functions by name, so their entry points in its image are led straight to the phone's
// Vulkan driver: its own SPIR-V shaders and its own command buffers reach the driver unchanged. The game shares the
// runtime's instance, device and queue (VkContext::set_game_vulkan); its window and swapchain are the Metal runtime's
// (metal_runtime_vk_direct.inl), so the frame rate limit, the upscalers, frame generation and the statistics work on it
// as on a Metal game.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace machlator::loader {
struct LoadedImage;
}

namespace machlator::gfx::vk {
class VkContext;
}

namespace machlator::gfx::mvk {

// The file of the game that brings Vulkan functions of its own (the executable, another program of the bundle, a
// library in Contents/Frameworks or next to the executable); "" when there is none. Only reads headers and symbol tables.
std::string find_in_bundle(const std::string& exe_path, const std::string& bundle_dir);

// From here on patch_image leads such images to `ctx`'s device, which was created with set_game_vulkan(true).
// `goes_on_without_pipelines`: what the game's profile knows (GameProfile::goes_on_without_pipelines).
void start(vk::VkContext* ctx, bool goes_on_without_pipelines);

namespace book {  // pipeline_book.hpp
struct Id;
class Rebuild;
}  // namespace book

// Before patch_image: the file with the pipelines the game made in earlier runs (pipeline_book.hpp). False: there is none
// and none is written.
bool open_book(const std::string& path);
// Builds those of them into the runtime's VkPipelineCache.
std::shared_ptr<book::Rebuild> rebuild_from_book(const std::vector<book::Id>& pipelines);

// Every image of the game after it was mapped and before any code of it runs. Returns how many entry points were
// changed (0 for an image without Vulkan functions).
size_t patch_image(loader::LoadedImage& img);

// From the present path, with the frame's size: one log line every 10 s about what the game does with Vulkan.
void note_present(uint32_t width, uint32_t height);

}  // namespace machlator::gfx::mvk
