#pragma once

namespace machlator::gfx::vk {

// Adreno "GPU Turbo" through the KGSL driver (/dev/kgsl-3d0; any app may open it). Modes (the launcher's and the
// in-game panel's setting, LiveSettings.TURBO_*):
//
//   kGpuTurboOff        nothing asked: the kernel's frequency governor (DCVS) picks the GPU clock.
//   kGpuTurboMaxClock   a KGSL power constraint "PWR_MAX" on a context of our own: while frames are shown, a command
//                       buffer of one CP_NOP is submitted on that context every 40 ms, and with each submission the
//                       kernel holds the GPU at the highest power level that thermal, the battery limiter and PM QoS
//                       still allow (it never goes past them). DCVS keeps running, the memory bus included, and the GPU
//                       may still sleep when idle. The constraint expires ~80 ms after the last submission, so it ends
//                       by itself when the game stops showing frames or its process is killed.
//   kGpuTurboKeepAwake  KGSL_PROP_PWRCTRL = 0 (the only mode up to 0.1.235): the GPU is never powered down, DCVS is
//                       switched off and the GPU sits at its top allowed level. A device property: it outlives the
//                       process (see restore_gpu_power).
//
// set_gpu_turbo returns true when the kernel accepted the request; the result and errno are logged either way. Any
// thread; may be switched while the game runs (in-game settings panel).
constexpr int kGpuTurboOff = 0;
constexpr int kGpuTurboMaxClock = 1;
constexpr int kGpuTurboKeepAwake = 2;
bool set_gpu_turbo(int mode);

// At the start of a run, before set_gpu_turbo: puts KGSL_PROP_PWRCTRL back to 1 (normal power management) unless
// keep_awake is wanted. A game process that ends with SIGKILL (swiped away, killed by the system) cannot undo
// KEEP AWAKE, and the GPU then stays awake at its top clock until something resets it. Quiet when there is no KGSL.
void reset_stale_gpu_power();

// Thermal guard (metal_runtime_present_drawable.inl): while it holds the game to 30 fps, the turbo the player chose is
// suspended (MAX CLOCK: no constraint submissions and the constraint cleared; KEEP AWAKE: PWRCTRL back to 1), and it
// comes back when the guard lets go. Control 0.1.90 / 0.1.92: the guard engaged at headroom 0.90 while MAX CLOCK kept
// the GPU at its top level, and the GPU still reached 100.8 -> 104.0 C (and 104.8 C) at 30 fps. Any thread; logged.
void gpu_turbo_thermal_hold(bool hold);

// Called with every present: MAX CLOCK refreshes its constraint only while frames are being shown (not while the app
// is in the background or the game is loading without presenting). One relaxed atomic store.
void gpu_turbo_note_present();

// KEEP AWAKE is a property of the GPU device, not of the descriptor: the kernel does not undo it when the process
// ends. These put the GPU back under normal power management (PWRCTRL = 1) when that mode is on and stop MAX CLOCK.
// restore_gpu_power: normal exit of the runner (locks, logs). Also registered with atexit by set_gpu_turbo.
void restore_gpu_power();
// Async-signal-safe (one ioctl on the descriptor opened earlier, no lock, no log): crash and SIGTERM handlers. MAX
// CLOCK needs nothing here: its constraint expires with the last submission.
void restore_gpu_power_signal_safe();

}  // namespace machlator::gfx::vk
