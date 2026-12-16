#pragma once

// Graphics pipelines of a game that calls Vulkan itself (mvk_direct.hpp), built in the order the picture needs them.
//
// Such a game compiles on a few threads of its own, one call after the other in the order it asked (Path of Exile: two
// threads, about 7 pipelines a second, 2902 in the first 400 s). Objects whose pipeline is not there yet it simply does not
// draw, and nobody outside learns what it lacks: what is on the screen waits behind hundreds of pipelines asked for before.
//
// Here the creating call returns at once, with a handle of the runtime's. The game then draws with it, and its draws say
// what is needed now:
//   * threads of the runtime build the pipelines, those a draw was left out for first, the newest and most drawn of them
//     before the others; what nothing has drawn with yet is built beside it by fewer threads, in the order asked;
//   * a draw whose pipeline is not there is left out, as the game did itself. It waits only in a command buffer that is
//     recorded once and submitted many times, where it would stay missing.
//
// That is only done when it changes nothing for the game:
//   * it was seen to go on drawing while it waits for a pipeline, and to use it as soon as it has it (kEvidence times).
//     A game that stands still for its pipelines gets them as before;
//   * on the threads it was seen to compile on beside its frames;
//   * for passes with a depth buffer: the scene and its shadows. Full-screen effects and the interface are built during the
//     call, and so are compute pipelines;
//   * for pipelines the book (pipeline_book.hpp) understands.
// A pipeline the driver's cache has is returned as it is.
//
// One thing differs: the game believes such a pipeline is there. A pass it draws once and keeps (a picture of something, a
// shadow that stays) would then keep the hole. How many passes lacked a draw and were not drawn again is counted and stands
// in the log (Stats::not_again).
//
// The draws also tell how large the scene is (scene()).
//
// Only Vulkan's headers: tested on the PC (tests/test_mvk_direct).

#include <vulkan/vulkan_core.h>

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

#include "pipeline_book.hpp"

namespace machlator::gfx::mvk::late {

struct Hooks {
    book::GetProc next = nullptr;  // what the game's calls go on to
    book::Log log = nullptr;
    PFN_vkCreateGraphicsPipelines create = nullptr;
    VkPipelineCache cache = VK_NULL_HANDLE;
    bool cache_only = false;  // the driver takes VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT
    bool goes_on = false;     // known of this game, not to be found out: it leaves out a draw without a pipeline itself
    uint32_t usual = 2, most = 2;  // threads: while the game runs, and while it presents nothing
    // Any of these may be null.
    bool (*allowed)() = nullptr;                 // the launcher's switch
    bool (*cached)(const book::Id&) = nullptr;   // the driver's cache was filled with it (asked when cache_only is off)
    int (*heat)() = nullptr;                     // 0 cool .. 4 hot
    // A thread of the runtime starts, or what it builds becomes more or less urgent: 0 nothing has drawn with it yet, 1 a
    // draw was left out for it, 2 a thread of the game waits for it.
    void (*thread)(uint32_t index, int urgency) = nullptr;
    void (*built)(const book::Id&, VkResult, int64_t ns) = nullptr;  // on the thread that built it
};

// After book::open(). False: function() gives nothing and create() never takes a pipeline.
bool start(VkDevice device, const Hooks& hooks);
bool on();

// What the game is to call in place of the driver's function; null: not one of those here.
PFN_vkVoidFunction function(std::string_view core_name);

// A pipeline the game asks for (without a pipeline cache of its own). kNo: the caller builds it as the game gave it and
// then calls made_by_call(). kCached: *out is the driver's. kLate: *out is the runtime's, its build has been queued.
enum class Made { kNo, kCached, kLate };
Made create(const VkGraphicsPipelineCreateInfo& ci, VkPipeline* out);

// frames(): how many were presented. made_by_call(): `pipeline` was built during the game's call, which began at
// `frame_before`.
uint64_t frames();
void made_by_call(const VkGraphicsPipelineCreateInfo& ci, VkPipeline pipeline, uint64_t frame_before);

// A frame of the game is presented, of that size.
void note_frame(uint32_t width = 0, uint32_t height = 0);

// The size the game draws its 3D scene at: games draw it smaller than the frame and enlarge it themselves, by a setting or
// to keep their frame rate. It is the part of the target (the viewport) that has the frame's shape and got most draws of the
// passes with a depth buffer. {0, 0}: no scene on the screen.
struct Size {
    uint32_t width = 0, height = 0;
};
Size scene();
std::string scene_summary();  // of the time since the last call, for the log

// The process ends: nothing is built any more. Waits at most `limit` for what has begun.
void stop(std::chrono::milliseconds limit);

struct Stats {
    uint64_t cached = 0, put_off = 0, built = 0, failed = 0;  // pipelines
    uint64_t draws_left_out = 0, waits = 0, wait_ns = 0;      // waits: of draws that could not be left out
    uint64_t seen_late = 0, seen_late_ns = 0;  // built after a draw was left out for them, and the time from the first of them
    uint64_t not_again = 0;                       // passes that lacked a draw when they were drawn for the last time
    uint32_t queued = 0, wanted = 0, running = 0;  // now; wanted: of the queued, those a draw was left out for
};
Stats stats();
bool busy();
std::string summary();  // of the time since the last call, for the log; empty: nothing to say

}  // namespace machlator::gfx::mvk::late
