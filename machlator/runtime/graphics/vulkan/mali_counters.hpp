#pragma once

#include <cstdint>

namespace machlator::gfx::vk::mali {

// GPU load and clock of an Arm Mali of the CSF generation (Mali-G310 / G510 / G610 / G615 / G710 / G715 / G720 / G925
// and newer) from the GPU's own hardware counters, through the kbase driver's device /dev/mali0.
//
// Why: on MediaTek phones every sysfs file with the GPU load or clock is closed to apps (the log's "GPU clock n/a"),
// so a Mali tester's log could not tell a GPU-bound scene from a CPU-bound one. /dev/mali0 is open to every app (its
// Vulkan driver uses it), and the kbase hardware-counter reader needs no privilege. Load = the front-end counter
// "GPU active cycles" over the cycles the current clock gives in the same time; the clock comes from the GPU cycle
// counter read twice 2 ms apart (it runs only while the GPU is powered, so a reading taken while the GPU was idle is
// out of range and not used; the top clock is used for the load then).
//
// Only on a CSF kbase driver (version check ioctl 52, which a job-manager driver refuses): on old MediaTek Bifrost
// kernels the counter reader or the time-info ioctl rebooted the phone (WinlatorMali tester report,
// Helio G95), so job-manager Malis are left alone. Approach and ioctl layout as in WinlatorMali's mali_counters.cpp
// (MIT, GunaCharanTeja), following the kbase r44p1 uapi headers; this implementation is written for this runtime.
//
// Once a minute the sampler also logs the raw sums of every counter block ("Mali counters 60 s, block N: index:value"),
// to be read offline against the GPU's counter list: which unit (load/store, arithmetic, texture, memory) is the limit.
//
// start(): once, after the Vulkan device exists, on an ARM GPU (vendor 0x13B5). Opens the device and starts a sampler
// thread (one counter dump and one clock reading a second). Returns false, logged once, when the counters cannot be
// read; nothing else changes then.
bool start();

// Cumulative totals since start(): the counters' active cycles and the cycles the measured clock gave over the same
// windows (busy = delta active / delta available). False until the first two samples.
struct Totals {
    uint64_t active_cycles = 0;
    uint64_t available_cycles = 0;
    uint32_t clock_mhz = 0;  // the last trustworthy clock reading, 0 = none yet
    uint32_t max_mhz = 0;    // the GPU's top clock (kbase GPU property)
    uint64_t samples = 0;
};
bool totals(Totals& out);

}  // namespace machlator::gfx::vk::mali
