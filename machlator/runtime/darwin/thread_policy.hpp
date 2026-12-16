#pragma once

// Thread placement and CPU use of the Darwin layer (runtime audit D4 and D2, docs/runtime-audit.md, phase 2 steps 6
// and 7). The game is GPU-bound in the open world, so these switches are about wasted CPU time and heat and about
// where the frame's threads run, not about raw throughput; each one is an A/B arm for a phone run.
//
// Every setter is meant to be called once at start, before the game's threads exist (launcher -> JNI, like
// set_legacy_sync). The launcher calls come before the log file is open, so the setters' own lines only reach logcat:
// one "Thread policy" line with every value, and one "CPU layout" line, are written to the log file the first time
// a thread starts or asks for a QoS class after the file is open.
//
// Implementation: darwin_threads.cpp (policy, affinity, CPU count, sched_yield); darwin_sysctl_env.cpp answers the
// CPU-count keys through reported_cpu_count(); darwin_crt.cpp binds the game's _sched_yield to darwin_sched_yield.

#include <cstdint>
#include <vector>

namespace machlator::darwin {
namespace placement {
struct CoreClass;  // thread_placement_logic.hpp
enum class CompileCores : uint8_t;
}

// D4a - NEW DEFAULT (true). The runtime's own frame threads (Metal completion, present / frame-generation pacer,
// AudioQueue worker) call apply_runtime_thread_policy() at their start and get the priority of
// the game's QoS USER_INTERACTIVE threads (nice -4; nice 0 when the QoS mapping is off by the marker machlator_no_qos)
// and a 10 us timer slack (Android's default for a foreground app is 50 us, which a deadline sleep of the pacer
// overshoots by up to that much). false = old path: those threads keep the nice value and timer slack they inherited
// from whichever thread created them.
void set_runtime_thread_policy(bool enabled);

// D4c - EXPERIMENT (default 0 = the cores the process may use: its cpuset and the launcher's "CPU cores" mask, which
// jni_bridge applies to every thread before the game starts). The number of CPUs the game is told, everywhere it can
// read it here: sysctl hw.ncpu / hw.activecpu / hw.physicalcpu(_max) / hw.logicalcpu(_max), sysctl {CTL_HW, HW_NCPU}
// and {CTL_HW, HW_AVAILCPU}, sysconf _SC_NPROCESSORS_CONF (57) / _SC_NPROCESSORS_ONLN (58), and NSProcessInfo
// processorCount / activeProcessorCount through darwin_reported_cpu_count(). Values above 256 are clamped.
void set_reported_cpu_count(int count);

// D2 - EXPERIMENT (default false). sched_yield is staged per thread: the first calls of a run of consecutive calls
// from one call site pause ~300 ns in user space (no system call), the next ones call sched_yield, and from the 65th
// call on each one sleeps 50 us. false = every call is a plain sched_yield (counted in both modes; the "Darwin yield"
// log line shows the calls of each stage and the call sites of long runs).
void set_staged_yield(bool enabled);

// The runtime's own frame threads call this as their first statement (after naming themselves). `role` is a short
// word for the log, e.g. "completion", "present", "audio-queue". Cheap; never blocks; logs what it did
// (and any refusal by the kernel with its errno).
void apply_runtime_thread_policy(const char* role);

// A new thread of the runtime that is not frame work of its own (the GCD queue workers, helpers): drops the cores and
// the clock it inherited from a frame thread that created it (thread_placement.hpp).
void reset_inherited_affinity();

// The phone's cores by speed, slowest class first (cores whose speed cannot be read are left out), and as text
// ("0-1 2.02 GHz, 5-6 2.80 GHz, 2-4 3.01 GHz, 7 3.21 GHz"). Read from sysfs once.
const std::vector<placement::CoreClass>& core_classes();
const char* cpu_classes_text();

// A thread that compiles shaders or pipelines calls this at its start, and again when its work becomes more or less
// urgent: it is bound to those cores (placement::compile_cores), as far as the process may use them, and gets `nice`.
// Without such cores it stays on all of them.
void apply_compile_thread_policy(placement::CompileCores cores, const char* role, int nice);
// The cores of a bulk compile (CompileCores::kBulk), at least 1. How many of them work at once is decided by
// gfx::metal::compile_gov (temperature).
int bulk_compile_core_count();

// The CPU count the game is told (the override, or the cores the process may use: device::usable_cpu_count()).
int reported_cpu_count();
// true while the launcher's experiment override decides that count.
bool reported_cpu_count_is_override();

}  // namespace machlator::darwin

// The same as machlator::darwin::reported_cpu_count(), for C-style callers (frameworks_core.cpp's NSProcessInfo).
extern "C" int darwin_reported_cpu_count();

// The game's _sched_yield import (darwin_crt.cpp binds it here).
extern "C" int darwin_sched_yield();
