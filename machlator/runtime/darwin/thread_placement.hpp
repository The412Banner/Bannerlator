#pragma once

// Where the game's threads run, and how fast (0.3.72). Linux spreads a game's threads over every core by its own
// guesses: in Death Must Die (Unity, 2026-12-13) the main thread spent up to a third of its time on the 2.8 GHz cores,
// never reached the fastest one and ran at 1.5-2.0 GHz, while the touch overlay and seven nearly idle job workers took
// turns with it. macOS has no such gap: its scheduler keeps the main and the render thread on the performance cores at
// full speed and sends background classes to the efficiency cores. This does the same from outside the game:
//   * the frame threads (the main thread, those that commit Metal work or present, an engine's named ones) are bound
//     to the fastest cores, the app's own threads and background work to the others; job workers stay free, because
//     their work has to spread;
//   * while the game misses its frames and neither the GPU nor the heat is the reason, the frame threads ask the
//     kernel for a higher clock (uclamp) and ADPF is told that the frames are late (perf_hint.cpp). It is a trial: kept
//     only when the frames got shorter.
//   * threads of the game that do nothing but compile pipelines (a game that calls Vulkan itself) keep off the frame
//     threads' cores, and go to the ones that need the least energy while a frame limit holds.
// The decisions are in thread_placement_logic.hpp. A thread of its own (mlr-place) looks once a second; the frame path
// only bumps a few atomics. Off with the launcher's Debug switch "Old thread scheduling".

#include <cstdint>

#include "thread_placement_logic.hpp"

namespace machlator::darwin::placement {

// Before start(). Off: no thread is bound, no clock is asked for, every call below does nothing.
void set_enabled(bool on);
// On the thread that becomes the game's main thread, before the game's code runs and the GPU driver is loaded:
// remembers the process's threads so far (Android's and the launcher's) and this one, and starts mlr-place.
void start();

// The phone's 10 s thermal forecast, 1.0 = throttling starts (perf_hint::thermal_headroom); NaN when unknown.
void set_thermal_source(float (*headroom)());
// Threads whose names begin with `prefix` are frame threads (an engine module's RenderThread, RHIThread).
void add_frame_prefix(const char* prefix);
// The time between two frames the game was told: the display's period at start, then the display link's ticks.
// A tick shorter than about 60 a second counts as two or more: the clock is raised for 60 fps, not for 120.
void set_frame_tick_ns(int64_t ns);

// From the thread that commits a command buffer / hands a frame to the screen. `gpu_busy_total_ns`: GPU time since
// the start; `paced_period_ns`: the runtime's own frame limit, 0 without one.
void note_commit() noexcept;
void note_present(int64_t now_ns, uint64_t gpu_busy_total_ns, int64_t paced_period_ns) noexcept;

// After each pipeline the driver compiled on a thread of the game itself, with the time it took. Notes which threads
// do that all the time; on such a thread it may sleep for a while when a frame limit holds and the phone is hot.
void compiled(int64_t ns) noexcept;
bool is_compile_thread(int tid) noexcept;

// The launcher's "CPU cores" mask was just applied to every thread of the process: look again at once.
void cores_changed() noexcept;

// The clock is raised at present; how far (0 .. BoostController::kFull); the frame time it is raised for.
bool boosting() noexcept;
int boost_level() noexcept;
int64_t target_ns() noexcept;

// The app's own threads (they existed before the game started).
bool is_app_thread(int tid) noexcept;
// A thread bound to the frame cores: what it creates inherits its cores and clock, which reset_new_thread() undoes
// (called first thing on the new thread; does nothing on a thread that carries no binding of ours).
bool is_frame_thread(int tid) noexcept;
void reset_new_thread() noexcept;

}  // namespace machlator::darwin::placement
