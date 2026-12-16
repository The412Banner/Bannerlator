#pragma once

#include <cstdint>

namespace machlator::gfx::vk::perf_hint {

// Android ADPF (APerformanceHintManager, API 33+, looked up in libandroid at run time) for the game's frame threads:
// docs/optimization-audit-4.md P1: 0.1.193-0.1.197 opt-in by the marker file machlator_adpf, since 0.1.198 a setting of
// the launcher and the in-game panel (off by default, switchable while the game runs). The world is GPU-bound, so
// the goal is energy and heat, not fps.
//
// Measure (runtime audit V2, docs/runtime-audit.md): the reported actual time is the CPU time the busiest hinted
// thread (named ones, GameThread*, the committing thread) used since the previous present, read from its thread
// CPU clock; the target is the pacing period (the runtime's frame-rate limit when the caller passes one, else the
// measured present period). GPU-bound, the CPU threads finish well inside the period, ADPF sees no lateness and stops
// boosting the CPU. The measure up to 0.1.224 (actual = frame period minus pacing waits, target = 0.9 x GPU time per
// frame: "late" on every GPU-bound frame) stays as an A/B arm, set_legacy_measure(true).
//
// The hinted thread list is rescanned every 10 s (and at once when a hinted thread has ended) on a thread of its own,
// mlr-adpf-scan; the present thread only hands the result to the session. Since 0.2.60 a rescan also adds the busiest
// threads the names miss (at least 10% of a core since the previous scan, 8 at most, not the runtime's mlr-* threads),
// so a game of an engine without a name list (Resident Evil Village: JobThread, ResourceManager) is hinted on its
// real frame threads and not on the committing thread alone.

// The setting (MachlatorJni.nativeSetAdpf); `power_efficient` = also APerformanceHint_setPreferPowerEfficiency (API
// 35). Any thread, before or while the game runs: the next present opens, closes or adjusts the session.
void configure(bool on, bool power_efficient);

// More frame threads for the hint session, by the start of their names as the kernel shows them (15 characters at
// most). The core's own list is the committing thread, GameThread* and redDispatcher* (REDengine); an engine module or a
// profile adds its own (Unreal: RenderThread, RHIThread), without which a game of that
// engine was hinted on one or two of the threads that build its frame. Called at start, before the session exists;
// at most 8 prefixes, further ones are ignored and logged.
void add_frame_thread_prefix(const char* prefix);

// A/B switch of the measure (runtime audit V2). false (default) = thread CPU time vs the pacing period; true = the
// legacy measure. Meant to be set once at start (launcher); a change while the game runs applies from the next present.
// Both measures sample the threads' CPU time, so the "ADPF" log line of either arm shows it.
void set_legacy_measure(bool legacy);

// A wait or sleep of the runtime's frame pacing on the committing thread (in-flight wait, low-latency delay, fps
// limit, drawable acquire), in nanoseconds. Used by the legacy measure and logged by both.
void note_wait(int64_t ns);

// Every present, on the committing thread, serialised by the caller. `now_ns`: steady clock (CLOCK_MONOTONIC);
// `gpu_busy_total_ns`: the runtime's running total of GPU busy time; `paced_period_ns`: the game frame period the
// runtime's own pacing aims at when a frame-rate limit is active (1e9 / fps limit, or the battery saver's period),
// 0 = none (the target is then the measured present period).
void on_present(int64_t now_ns, uint64_t gpu_busy_total_ns, int64_t paced_period_ns = 0);

// AThermal_getThermalHeadroom(10 s forecast), NaN when unavailable. At most once a second (the API's own limit).
float thermal_headroom();

}  // namespace machlator::gfx::vk::perf_hint
