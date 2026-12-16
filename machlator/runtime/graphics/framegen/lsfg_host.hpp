#pragma once

#include <cstdint>
#include <string>

#include "../vulkan/vk_context.hpp"

// Frame generation host: the runtime's side of the LSFG engine, libmlr_lsfg.so (runtime/third_party/lsfg/
// lsfg_bridge.h): Lossless Scaling's shader chain, translated from the player's own Lossless.dll. GPL-3.0 / zlib,
// several tens of thousands of lines. Nothing here links against the library: it is opened with dlopen, and a missing
// or broken one means "frame generation is unavailable" with the reason in the log, never a game that does not start.
//
// The present path (metal_runtime.cpp) drives it: begin_frame() -> process() -> generate() for every generated frame.
namespace machlator::gfx::framegen {

struct Config {
    std::string dll_path;       // the player's Lossless.dll; empty = frame generation is unavailable in this run
    float display_hz = 60.0f;   // refresh rate of the display (the engine's pacer never plans more frames than it shows)
};
// Before the first frame (the runner). With a DLL, opens the library and starts LSFG's shader translation (a thread of
// the library's own; the cache file sits next to the DLL).
void configure(const Config& cfg);

// The launcher's values at start, the in-game panel's afterwards (any thread). multiplier: 0 = off, 2 = x2, 3 = x3;
// flow_percent: LSFG's motion-field resolution, 25..100; performance: LSFG's performance chain (false = quality).
void set_live(uint32_t multiplier, uint32_t flow_percent, bool performance);
// The multiplier set_live() was last given (0 = frame generation off). Also read by the runtime's built-in FSR 3.1
// frame generation (metal_runtime_mtlfx_fsrfg.inl), which shares the on / off switch and needs no library.
uint32_t multiplier();

// The engine can run in this run (the library is loaded; it may still be translating shaders or fail later).
bool armed();
// Frame generation is asked for and still possible (the library is loaded, multiplier >= 2, the engine has not
// failed): the present path then hands out composited drawables, whose offscreen texture is the engine's input.
bool wanted();
// The engine's name for the interface and the log: "LSFG".
const char* engine_name();
// One line for the in-game panel; "!" first marks a failure.
std::string status_text();

// --- present path: all of it on the presenting thread --------------------------------------------------------------
// begin_frame() runs before the Metal runtime's recording lock is taken (it may build pipelines or wait for the
// device), process() / generate() record into the presenting command buffer under that lock.

// Brings the engine up as its parts become ready and prepares its chain for a w x h frame of `fmt` (8-bit RGBA / BGRA
// UNORM). Returns how many frames to generate for this game frame, at most `capacity` (0 = present as usual). Takes
// the queue mutex for vkDeviceWaitIdle when the chain has to be rebuilt (new size or setting).
// force_multiplier: 0 = the live setting (set_live); 2 or 3 = this multiplier whatever the setting says - the game's
// own frame generation (metal_runtime_mtlfx.inl) feeds the engine its frame without the interface and needs exactly one
// generated frame per game frame (0.1.201). Both callers run on the game's presenting thread and never in one frame:
// the present path pauses while the game's frame generation runs.
uint32_t begin_frame(vk::VkContext* vk, uint32_t w, uint32_t h, VkFormat fmt, uint32_t capacity,
                     uint32_t force_multiplier = 0);
// The game frame in (src in GENERAL, left in GENERAL) and the chain's shared passes. Call for every frame
// begin_frame() was called for with the engine ready, generations or not.
void process(VkCommandBuffer cmd, VkImage src, uint32_t w, uint32_t h, uint32_t generations);
// Generated frame g (0-based) into a storage image the caller owns (R8G8B8A8_UNORM, GENERAL before and after; usage
// STORAGE: LSFG writes it from a compute shader). target_index: one index per distinct target image (< 7).
void generate(VkCommandBuffer cmd, uint32_t g, uint32_t target_index, VkImage target, VkImageView target_view,
              uint32_t w, uint32_t h);
// The engine has a chain and a frame was fed to it in begin_frame()'s configuration (process() is due).
bool chain_ready();
// One refresh interval of the display, in nanoseconds: Config::display_hz until the activity reports another rate.
int64_t display_period_ns();
float display_hz();
// The display switched its refresh rate while the game runs (any thread; the activity watches Display.refreshRate,
// Android changes it on its own). Logged when it differs; returns true then. Values outside 24..480 Hz are ignored.
bool set_display_hz(float hz);
// The frame history is stale (swapchain replaced, a frame went out without generation).
void reset_history();
// The caller's targets were recreated: the engine forgets the views it bound.
void forget_targets();

// Counters for the log and the panel (since the engine came up).
void note_frame(uint32_t generated, uint32_t left_out);
struct Stats {
    uint64_t game_frames = 0;  // frames presented while frame generation was running
    uint64_t generated = 0;
    uint64_t left_out = 0;     // planned frames that were not made (no swapchain image in time)
};
Stats stats();

}  // namespace machlator::gfx::framegen
