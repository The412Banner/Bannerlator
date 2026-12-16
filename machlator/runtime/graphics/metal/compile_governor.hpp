#pragma once

// Compile governor (2026-12-08): how many of the runtime's background shader / pipeline compiles run at once, by the
// phone's temperature. A cold-cache PSO warm-up used to start up to 6 threads that compiled flat out until the end, and
// the CPU reached 105 C. Now the compile threads take a slot for each job: all of them work while the CPU is cool, and
// as it warms up fewer slots are handed out, with a rest after each job; when hot, one job at a time with a long rest,
// so the work goes on slowly instead of stopping.
//
// Inputs: the CPU temperature the launcher reads every 2 s (set_cpu_temp; the hottest plausible CPU sensor,
// GameActivity.findTempZones) and the system's 10 s thermal headroom forecast (AThermal, perf_hint::thermal_headroom).
// The hotter of the two decides. Without either the compiles run as the mode allows at a cool phone.
//
// Only background work takes slots: the PSO warm-up and the optional background compiles. A compile a draw or the game
// waits for never waits for a slot.

#include <cstdint>

namespace machlator::gfx::metal::compile_gov {

// Launcher setting "Shader compiling": 0 fast (heats until ~90 C), 1 balanced (default), 2 quiet (two threads at
// most, cools down early).
enum Mode : int { kFast = 0, kBalanced = 1, kQuiet = 2 };
void set_mode(int mode);
int mode();

// The hottest CPU sensor in degrees C (launcher, every 2 s); NaN or out of range = unknown.
void set_cpu_temp(float celsius);

// The current heat level, 0 (cool) .. 4 (hot): for the launcher's start-up note. Only as new as the last slot taken;
// look() reads the temperature again first.
int level();
int look();

// Threads worth starting for a bulk compile pool: the cores it may use (darwin::bulk_compile_core_count), capped by
// the mode. The slots decide how many of them work at a time.
uint32_t pool_threads();

// One background compile job. The constructor waits for a slot (re-checking the temperature at most every 250 ms);
// the destructor rests as long as the current heat level asks (once 10 ms of work have come together, so not after
// every job that a cache answered at once) and then frees the slot.
class Slot {
public:
    Slot();
    ~Slot();
    Slot(const Slot&) = delete;
    Slot& operator=(const Slot&) = delete;

private:
    int64_t t0_ = 0;
};

// "level 2 (CPU 84 C, headroom 0.71): 2 of 7 slots, rest 40 ms, waited 12.3 s in all" for the log.
void log_summary(const char* what);

}  // namespace machlator::gfx::metal::compile_gov
