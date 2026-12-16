#pragma once

// The pipelines of a game that calls Vulkan itself (mvk_direct.hpp), written down so that a later start can have the
// driver build them before the game asks.
//
// On a Mac such a game relies on the system: MoltenVK and Metal keep its compiled shaders (Path of Exile never makes a
// VkPipelineCache). The runtime's VkPipelineCache does that here, but its file belongs to one driver and one version of it:
// another driver, or an update, and the game was back at two threads compiling for minutes while it is played. For games on
// Metal the PSO library (metal_runtime_pso_library.inl) has the recorded states to start again from; this is the same for
// Vulkan.
//
// The book is one file, independent of driver and runtime version. It holds what a pipeline was made from, as the game gave
// it: SPIR-V, samplers, descriptor set layouts, pipeline layouts, render passes and the pipelines' states, each once, by a
// hash of its content. What is not understood (a structure in a pNext chain, vkCreateRenderPass2) keeps that one pipeline
// out of the book and is said in the log; the game's own calls are never changed or held back.
//
// Only Vulkan's headers: tested on the PC's own GPU (tests/test_mvk_direct).

#include <vulkan/vulkan_core.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace machlator::gfx::mvk::book {

using GetProc = PFN_vkVoidFunction (*)(const char* name);  // device-level functions as the game is to have them
using Log = void (*)(bool warning, const char* text);

// Compression of what goes into the file; null functions: none.
struct Packing {
    size_t (*pack)(const void* from, size_t size, void* to, size_t room) = nullptr;  // bytes written, 0 = it did not fit
    bool (*unpack)(const void* from, size_t size, void* to, size_t result) = nullptr;
};

struct Id {
    uint64_t a = 0, b = 0;
    bool operator==(const Id&) const = default;
    explicit operator bool() const { return (a | b) != 0; }
    std::string text() const;  // 32 hexadecimal digits
};

// Opens the book at `path` (made when it is not there) before the game's first call. `next`: what the calls go on to.
// False: the file cannot be used, function() gives nothing and nothing is written down.
bool open(VkDevice device, const std::string& path, GetProc next, Log log, Packing packing = {});

// What the game is to call in place of the driver's function; null: not one the book has to see.
PFN_vkVoidFunction function(std::string_view core_name);

// A pipeline the game has just made, with what it gave for it. Written down when it is new. The result is the same in every
// run; zero when the pipeline cannot be kept. `ahead`: the game does not wait for it (late_pipelines.hpp), so its asking
// says nothing about when it is needed; drawn() does.
Id made(const VkGraphicsPipelineCreateInfo& ci, bool ahead = false);
Id made(const VkComputePipelineCreateInfo& ci);
void drawn(const Id& pipeline);  // the game draws with it; the first time counts

struct Known {
    static constexpr uint32_t kNever = UINT32_MAX;
    Id id;
    // Of the run it was first needed in, counted from that run's first pipeline; kNever: asked for, never drawn with.
    uint32_t second = 0;
};
std::vector<Known> pipelines();  // in the order they were first made

// What the pipeline draws into.
struct Attachments {
    bool color = false, depth = false, input = false;
    bool known = false;  // false: a render pass the book did not see being made
};
Attachments attachments(const VkGraphicsPipelineCreateInfo& ci);
bool has_depth(VkRenderPass pass);  // in any of its subpasses; false also for one the book did not see being made

// A graphics pipeline that is built after the game's call has returned: what the game gave for it, and the objects of the
// game it is made from. Those stay as long as this does, also when the game destroys them meanwhile; shader modules, the
// large part, are then made again from the file for the build.
class Later {
public:
    Later();
    Later(Later&&) noexcept;
    Later& operator=(Later&&) noexcept;
    ~Later();
    explicit operator bool() const { return impl_ != nullptr; }
    VkResult build(PFN_vkCreateGraphicsPipelines create, VkPipelineCache cache, VkPipeline* out) const;

private:
    friend Later keep(const VkGraphicsPipelineCreateInfo& ci);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
Later keep(const VkGraphicsPipelineCreateInfo& ci);  // after made(ci); empty: this one cannot wait

// Builds pipelines of the book into a VkPipelineCache. The objects they need are made when the first one needs them; the
// shader modules, which are the large part, are given back with the last pipeline that uses them, the others at the end.
class Rebuild {
public:
    Rebuild(const std::vector<Id>& pipelines, PFN_vkCreateGraphicsPipelines graphics, PFN_vkCreateComputePipelines compute,
            VkPipelineCache cache);
    ~Rebuild();  // no thread may be in build() any more
    Rebuild(const Rebuild&) = delete;
    Rebuild& operator=(const Rebuild&) = delete;

    enum class Result { kBuilt, kMissing, kFailed };  // kMissing: the file does not give it back
    // Any thread, once for each of the pipelines: build() or leave().
    Result build(const Id& pipeline);
    void leave(const Id& pipeline);  // it is not wanted any more

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// For the log; empty when there is no book.
std::string summary();

}  // namespace machlator::gfx::mvk::book
