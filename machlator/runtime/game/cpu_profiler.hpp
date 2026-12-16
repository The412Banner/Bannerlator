#pragma once

// Which functions the CPU time goes to, per thread (launcher Debug "CPU function profiler", RunnerConfig::kExpCpuProfile,
// off by default).
//
// Every thread gets a timer on its own CPU clock (timer_create with the thread's clock, SIGEV_THREAD_ID), so a thread is
// interrupted once per kSampleNs of work it does and never while it sleeps. The signal handler writes down where the
// thread is and who called it; a thread of ours turns the addresses into functions and logs, every 10 s, for the busiest
// threads: the functions with the most time of their own (and who mostly calls them) and the functions with the most time
// including what they call.
//
// Names: an image of the game by the function's start (LC_FUNCTION_STARTS) and its symbol if the file has one, else
// "<image>+0x<offset of the function>"; a library of the phone or of ours the same way through .eh_frame_hdr and its
// exported symbols (libmachlator.so's offsets: llvm-addr2line with work/symbols/<version>); code made at run time (Mono,
// ART) as one entry.

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace machlator::game::cpu_profiler {

// A mapped image of the game. `starts`: offsets of its functions from `base`, in order; `names`: (offset, symbol) for
// those that have one, in order.
struct Image {
    std::string name;
    uintptr_t base = 0;
    size_t span = 0;
    std::vector<uint32_t> starts;
    std::vector<std::pair<uint32_t, std::string>> names;
};

// Before or after start(), from any thread.
void add_image(Image img);

// Starts sampling. `va_mask`: the bits of a code address (pointer authentication leaves others in a return address).
// `signal`: a real-time signal nobody else uses. False (logged) when the system refuses.
bool start(int signal, uintptr_t va_mask);

// The report of what was sampled since the last one, one line per string. start()'s thread logs it every 10 s; tests
// call it themselves (then nothing is logged: set before start()).
void set_manual_reports(bool on);
std::vector<std::string> report(double seconds);

}  // namespace machlator::game::cpu_profiler
