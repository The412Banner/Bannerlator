#pragma once

// fork() without a second process: the child's part of the calling code runs first, in the same thread, and when it
// ends (exec or _exit, as a child's does) the parent's part runs - the order vfork gives.
//
// Why: a Mac program starts another program with fork() and exec() in the child. Android cannot run a Mach-O file in
// a second process, and a real fork of a game's process (dozens of threads, a GPU context) would leave the child with
// locks nobody will ever release. But the child's part is only there to name the program: it calls exec, which the
// runner takes as "start this program" (darwin_libsystem_ext.cpp), and after that there is no child any more. The Long
// Dark 2.61 (0.3.63 log 20261213_162927) starts its WINTERMUTE build this way: fork() said ENOSYS, nothing was started,
// and the game quit as it does after a start.
//
// How: begin() keeps the registers (setjmp) and a copy of the stack from its own frame up through the frames of a few
// callers - the ones the child's part can write to before it ends - and returns 0. end_child() puts that stack back and
// returns from begin() a second time: with the child's pid when a program was started, with kNothingStarted when the
// child's part ended without one (a parent given a pid would wait for a process that does not exist; a failed fork is
// something it knows how to answer). The child's part must end inside the function that called
// fork (or its callees), which is what code written for fork does; in_child() says no once that function has returned
// or some seconds have gone by, and the child's part is then simply the program going on.
//
// What the child's part did to the process meanwhile is not undone (a real child would have had its own copy): the
// caller keeps the calls that matter away from the process while in_child() holds (chdir, close, dup2, setsid).
// The child's part must not wait for the parent either: the parent's part runs after it. Mono's process_create has the
// child read() a byte the parent writes once it has noted the pid; Valheim's start hung there for good with the first
// version of this (0.3.71 log 20261213_190138). A read that would block is therefore end of file (darwin_crt.cpp).
//
// One fork at a time; no dependencies on the runtime (tests/test_darwin/fork_in_place_test.cpp; first run on a Linux
// PC, x86-64; run_native_helpers_test.py runs it on the phone).

#include <alloca.h>
#include <setjmp.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <vector>

namespace machlator::fork_in_place {

struct State {
    std::atomic<long> tid{0};   // the thread in the child's part; -1 while begin() sets up; 0 none
    jmp_buf back;
    uintptr_t lo = 0;           // the kept part of the stack: [lo, lo + size)
    size_t size = 0;
    std::vector<uint8_t> kept;
    int child_pid = 0;
    int result = 0;             // what begin() returns the second time
    int64_t began_ns = 0;
};

inline State& state() {
    static State s;
    return s;
}

inline int64_t now_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

[[gnu::always_inline]] inline uintptr_t stack_pointer() {
    uintptr_t sp;
#if defined(__aarch64__)
    __asm__ volatile("mov %0, sp" : "=r"(sp));
#elif defined(__x86_64__)
    __asm__ volatile("mov %%rsp, %0" : "=r"(sp));
#else
    sp = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
#endif
    return sp;
}

// How long the child's part may take to reach exec or _exit. Real code gets there in microseconds.
inline constexpr int64_t kChildPartLimitNs = 5'000'000'000;
inline constexpr int kNotPossible = -1;
inline constexpr int kNothingStarted = -2;

// Returns 0 now: the child's part runs. Returns a second time when the child's part has ended (end_child), with
// `child_pid` or kNothingStarted: the stack from here up through `frames` callers is then as it was at the first
// return. kNotPossible: another fork is in its child's part, or the callers' frames cannot be followed.
[[gnu::noinline]] inline int begin(int child_pid, int frames = 6) {
    State& s = state();
    long none = 0;
    if (!s.tid.compare_exchange_strong(none, -1)) return kNotPossible;
    // The frame records (previous record, return address) lead up the stack; a function's frame ends below its
    // caller's record, so the record `frames` callers up bounds everything those callers' callees own.
    auto* fp = static_cast<uintptr_t*>(__builtin_frame_address(0));
    uintptr_t hi = reinterpret_cast<uintptr_t>(fp) + 2 * sizeof(uintptr_t);
    for (int k = 0; k < frames; ++k) {
        const uintptr_t at = reinterpret_cast<uintptr_t>(fp), next = fp[0];
        if (next <= at || (next & (sizeof(uintptr_t) - 1)) != 0 || next - at > (1u << 20)) break;
        fp = reinterpret_cast<uintptr_t*>(next);
        hi = next + 2 * sizeof(uintptr_t);
    }
    const uintptr_t lo = (stack_pointer() - 512) & ~static_cast<uintptr_t>(15);  // this frame, and room below it
    if (hi <= lo || hi - lo > (1u << 20)) {
        s.tid.store(0);
        return kNotPossible;
    }
    s.lo = lo;
    s.size = hi - lo;
    s.kept.resize(s.size);
    s.child_pid = child_pid;
    s.began_ns = now_ns();
    // After the second return nothing of this frame but what the prologue saved is used: the result is the state's.
    if (setjmp(s.back) != 0) return state().result;
    memcpy(s.kept.data(), reinterpret_cast<const void*>(s.lo), s.size);
    s.tid.store(gettid());
    return 0;
}

// Whether the calling thread is in the child's part of a fork: begin() returned 0 in it, the function that called
// fork has not returned since, and the time limit has not passed.
inline bool in_child() {
    State& s = state();
    const long in = s.tid.load(std::memory_order_relaxed);
    if (in <= 0 || in != gettid()) return false;  // the usual answer: one load
    if (stack_pointer() >= s.lo + s.size || now_ns() - s.began_ns > kChildPartLimitNs) {
        s.tid.store(0);  // the child's part went on as the program itself: there is no parent's part to return to
        return false;
    }
    return true;
}

[[gnu::noinline, noreturn]] inline void restore_and_return() {
    State& s = state();
    memcpy(reinterpret_cast<void*>(s.lo), s.kept.data(), s.size);
    s.tid.store(0);
    longjmp(s.back, 1);
}

// Ends the child's part: begin() returns again, with the child's pid if it `started` a program. Only while in_child().
// Does not return, and destroys nothing on the way: the caller holds no object that needs its destructor.
[[gnu::noinline, noreturn]] inline void end_child(bool started) {
    State& s = state();
    s.result = started ? s.child_pid : kNothingStarted;
    // The copy goes back over the frames in use now, this one among them: the work is done from below all of them.
    const uintptr_t sp = stack_pointer();
    const size_t pad = (sp > s.lo ? sp - s.lo : 0) + 16384;
    volatile char* below = static_cast<char*>(alloca(pad));
    below[0] = 0;
    restore_and_return();
}

}  // namespace machlator::fork_in_place
