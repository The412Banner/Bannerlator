#pragma once

// The decisions of thread_placement.cpp, free of Android and of system calls: which cores the game's frame threads and
// its background work get, which thread is which, and when the frame threads' clock is raised.
// tests/test_darwin/thread_placement_test.cpp runs all of it on the PC.

#include <algorithm>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace machlator::darwin::placement {

using CoreMask = uint64_t;  // bit i = core i

inline int core_count(CoreMask m) { return __builtin_popcountll(m); }

// Cores of one speed (the maximum clock, or cpu_capacity where the clock files are closed).
struct CoreClass {
    uint64_t speed = 0;
    CoreMask cores = 0;
    uint64_t capacity = 0;  // what one of them gets done (cpu_capacity, 1024 = the fastest), 0 = not known
};

// ---- Which cores -----------------------------------------------------------------------------------------------------
// 0 = leave the thread on every core the process may use.
struct Masks {
    CoreMask frame = 0;       // the frame threads: the fastest classes
    CoreMask helper = 0;      // the app's own threads (touch, overlay): the other cores, when some of them are not slow
    CoreMask background = 0;  // background work: the other cores
    bool operator==(const Masks&) const = default;
};

// `classes`: slowest first. `frame_threads`: how many threads share the frame cores.
// 8s Gen 4 (0-1 2.02, 5-6 2.80, 2-4 3.01, 7 3.21 GHz): frame 2-4 + 7, the rest 0-1 + 5-6.
inline Masks pick_masks(const std::vector<CoreClass>& classes, CoreMask allowed, int frame_threads) {
    Masks out;
    if (core_count(allowed) < 4) return out;  // the player gave the game few cores: nothing to share out
    std::vector<CoreMask> have;
    for (const CoreClass& c : classes) {
        if (c.cores & allowed) have.push_back(c.cores & allowed);
    }
    if (have.size() < 2) return out;  // all cores alike
    // Two cores at least: the main thread and the render thread work at the same time.
    const int need = std::max(2, frame_threads);
    CoreMask fast = 0;
    for (size_t i = have.size(); i > 0 && core_count(fast) < need;) fast |= have[--i];
    CoreMask rest = allowed & ~fast;
    if (core_count(rest) < 2) {
        // The frame threads need (nearly) every core: they stay free, background work only leaves the fastest class.
        fast = 0;
        rest = allowed & ~have.back();
        if (core_count(rest) < 2) return out;
    }
    out.frame = fast;
    out.background = rest;
    // A phone whose other cores are only the slowest class (a 1 + 4 + 3 design with three small cores): the app's
    // touch handling and overlay stay free there.
    if (core_count(rest & ~have.front()) >= 2) out.helper = rest;
    return out;
}

// ---- Where shaders and pipelines are compiled ------------------------------------------------------------------------
enum class CompileCores : uint8_t {
    kMiddle,  // what the game has asked for, next to its frames: not the slowest class, and not the fastest, which the
              // render thread needs and which costs the most energy (heat) for the same compile
    kFast,    // what a frame stands still for, or the loading game: every class but the slowest
    kBulk,    // many at once before the game starts: every core but a small fastest class, which heats up the most
    kSlow,    // what nobody waits for while the game runs: the slowest class
};

// `classes`: slowest first. 0 = leave the thread on every core the process may use.
// 8s Gen 4 (0-1 2.02, 5-6 2.80, 2-4 3.01, 7 3.21 GHz): 2-6, 2-7, 0-6, 0-1.
inline CoreMask compile_cores(CompileCores which, const std::vector<CoreClass>& classes, CoreMask allowed) {
    if (classes.size() < 2) return 0;  // all cores alike
    const CoreMask slowest = classes.front().cores, fastest = classes.back().cores;
    switch (which) {
        case CompileCores::kMiddle: {
            CoreMask middle = 0;
            for (size_t i = 1; i + 1 < classes.size(); ++i) middle |= classes[i].cores;
            return allowed & middle;
        }
        case CompileCores::kFast: {
            const CoreMask fast = allowed & ~slowest;
            return core_count(fast) >= 4 ? fast : 0;  // two prime cores next to six others: too few for a pool
        }
        case CompileCores::kBulk: {
            int all = 0;
            for (const CoreClass& c : classes) all += core_count(c.cores);
            // Half the phone's cores in the fastest class (4 + 4): without them it would take twice as long.
            return core_count(fastest) * 4 > all ? 0 : allowed & ~fastest;
        }
        case CompileCores::kSlow: return allowed & slowest;
    }
    return 0;
}

// ---- A game that compiles on threads of its own ----------------------------------------------------------------------
// A game that calls Vulkan itself has the driver compile its pipelines on its own threads. Path of Exile (log
// 20261214_201641) keeps two of them at 98 % of a core for minutes: at 2.9 GHz next to the frame threads, also under a
// limit of 30 fps, and the heat took the GPU's clock away.

// Whether a thread is one of them, by the share of each second it spent in the driver's compiler.
struct CompileJudge {
    static constexpr double kEnter = 0.30, kStay = 0.05;
    static constexpr int kEnterTicks = 2, kLeaveTicks = 5;
    bool compiler = false;
    int odd = 0;

    bool tick(double share) {
        odd = (compiler ? share < kStay : share >= kEnter) ? odd + 1 : 0;
        if (odd >= (compiler ? kLeaveTicks : kEnterTicks)) {
            compiler = !compiler;
            odd = 0;
        }
        return compiler;
    }
};

// Whether background compiling is to make as little heat as possible: only while a frame limit holds, that is when the
// player or the thermal guard wants the phone to do less. Without one the shaders come first, however warm the phone is:
// 0.3.95 spared a warm phone as well, and Path of Exile's pipelines came at 4 a second (log 20261214_211328: the slowest
// cores at 1.0 GHz, a third of the time in pauses, and always more to do). `heat`: the 10 s forecast, 1.0 = throttling.
struct HeatJudge {
    bool sparing = false;  // on the cores that need the least energy
    bool resting = false;  // and with a pause after each pipeline

    void tick(bool limited, float heat) {  // NaN compares false: an unknown heat changes nothing
        sparing = limited;
        if (!limited || !(heat >= 0.80f)) resting = false;
        else if (heat >= 0.90f) resting = true;
    }
};

// `frame`: the frame threads' cores (Masks). 0 = any core.
// 8s Gen 4: 0-1 + 5-6 beside the frame threads, 0-1 to spare the phone (A720 cores as the others, at 2.0 GHz). Small
// cores (a third of the speed or less) would take minutes longer: there the compiler keeps off the fastest class only.
inline CoreMask game_compile_cores(const std::vector<CoreClass>& classes, CoreMask allowed, CoreMask frame, bool sparing) {
    if (classes.size() < 2) return 0;
    const CoreClass &slowest = classes.front(), &fastest = classes.back();
    const bool small = slowest.capacity * 5 < fastest.capacity * 2 || slowest.capacity == 0;
    const CoreMask slow = allowed & slowest.cores;
    if (sparing && !small && core_count(slow) >= 2) return slow;
    const CoreMask beside = allowed & ~frame & (small ? ~slow : ~CoreMask{0});
    if (core_count(beside) >= 2) return beside;
    const CoreMask most = allowed & ~fastest.cores;
    return core_count(most) >= 2 ? most : 0;
}

// ---- Which thread ----------------------------------------------------------------------------------------------------
enum class Role : uint8_t { kFree, kFrame, kHelper, kBackground };

struct ThreadInfo {
    int tid = 0;
    std::string name;
    double share = 0.0;        // of one core, since the previous look
    bool main = false;         // the game's main thread
    bool presents = false;     // the thread that hands frames to the screen
    bool commits = false;      // commits Metal command buffers
    bool frame_name = false;   // GameThread*, or a name an engine module gave
    bool app = false;          // existed before the game started: Android's and the launcher's threads
    bool low_class = false;    // asked for QoS utility / background
    bool compiles = false;     // spends its time in the driver's compiler (CompileJudge)
    Role before = Role::kFree;
};

inline constexpr size_t kMaxFrameThreads = 4;
inline constexpr double kFrameShare = 0.05;      // a frame thread uses at least this much of a core ...
inline constexpr double kFrameStayShare = 0.02;  // ... and stays one down to this, so it does not come and go

// Engine names of work that no frame waits for: Unity "Background Job.Worker N" and its asset collector, Unreal
// "Background Worker" / "BackgroundThreadPool"; and the runtime's own helpers.
inline bool background_name(std::string_view n) {
    static constexpr std::string_view kNames[] = {"Background", "AssetGarbageCol", "BatchDeleteObj", "mlr-sched-smp",
                                                  "mlr-adpf-scan", "mlr-unity-log", "mlr-aud-stats", "mlr-gpu-clock",
                                                  "mlr-mali-hwcnt", "mlr-defaults"};
    for (std::string_view p : kNames) {
        if (n.substr(0, p.size()) == p) return true;
    }
    return false;
}

// "Job.Worker 3" -> "Job.Worker ": threads of a pool differ in the number only.
inline std::string_view name_stem(std::string_view n) {
    while (!n.empty() && n.back() >= '0' && n.back() <= '9') n.remove_suffix(1);
    return n;
}

// The role of each thread, in the order given. The frame threads are the main thread, the threads that commit Metal
// work and those with an engine's frame-thread name, the busiest kMaxFrameThreads of them; the presenting thread is
// always one. Pools (three threads or more of one name: job workers, parallel encoders) are left to the system: their
// work has to spread over every core.
inline std::vector<Role> assign_roles(const std::vector<ThreadInfo>& threads) {
    std::map<std::string_view, int> stems;
    for (const ThreadInfo& t : threads) ++stems[name_stem(t.name)];
    std::vector<Role> out(threads.size(), Role::kFree);
    std::vector<size_t> frame;
    for (size_t i = 0; i < threads.size(); ++i) {
        const ThreadInfo& t = threads[i];
        if (!t.app && (t.main || t.presents || t.commits || t.frame_name)) {
            const bool pool = !t.main && !t.presents && stems[name_stem(t.name)] >= 3;
            const double least = t.before == Role::kFrame ? kFrameStayShare : kFrameShare;
            if (!pool && (t.presents || t.share >= least)) {
                frame.push_back(i);
                continue;
            }
            if (t.main || t.presents || t.commits) continue;  // idle now, but never background
        }
        if (t.app) {
            out[i] = Role::kHelper;
        } else if (t.low_class || t.compiles || background_name(t.name)) {
            out[i] = Role::kBackground;
        }
    }
    std::sort(frame.begin(), frame.end(), [&](size_t a, size_t b) {
        if (threads[a].presents != threads[b].presents) return threads[a].presents;
        return threads[a].share > threads[b].share;
    });
    if (frame.size() > kMaxFrameThreads) frame.resize(kMaxFrameThreads);
    for (size_t i : frame) out[i] = Role::kFrame;
    return out;
}

// ---- When the clock is raised ----------------------------------------------------------------------------------------
// The governor sets a core's clock by how busy it is. A game whose main thread waits for its workers, the render
// thread and the GPU in turn is never busy for long, so its core stays at half its clock while the frame misses the
// screen's tick (Death Must Die, 2026-12-13: 45 % of a core at 1.5-2.0 GHz of 3.0, 33-48 fps; on one core alone at
// 3.05 GHz 50-55 fps). Raising the clock costs heat, so it is tried, not assumed: kept only when the frames got
// shorter, given up for a while when not (a game that caps itself at 30, one the GPU holds back), lowered step by step
// once the game keeps its rate.
struct BoostInput {
    double period_ms = 0.0;  // average time between two frames since the previous tick
    double target_ms = 0.0;  // the frame limit, or the screen's tick the game was told
    double gpu_ms = 0.0;     // GPU time of a frame
    double cpu_ms = 0.0;     // CPU time a frame takes on the busiest frame thread
    bool hot = false;        // the phone is about to throttle
};

class BoostController {
public:
    enum class Event : uint8_t { kNone, kTrial, kKept, kNoGain, kLowered, kRaised, kOff, kHot, kNewTarget };
    static constexpr int kFull = 1024;
    static constexpr int kMissTicks = 3;      // ticks (seconds) of missed frames before a trial
    static constexpr int kTrialTicks = 5;     // the first one is the change itself and is not counted
    static constexpr double kGain = 0.95;     // the frames must get at least 5 % shorter
    static constexpr double kMiss = 1.06;     // of the target
    static constexpr double kGpuBound = 0.85; // of the frame period
    static constexpr double kCpuShare = 0.35; // of the target: below it a faster CPU has nothing to shorten
    static constexpr int kMaxWait = 240;

    int level() const { return kLevels[step_]; }  // 0 .. kFull
    bool active() const { return step_ != 0; }
    double before_ms() const { return before_; }  // frame period before the trial / the last change
    double after_ms() const { return after_; }
    int wait_ticks() const { return wait_; }

    // No frames (loading, in the background): off, and the next frames are judged afresh.
    void pause() {
        step_ = 0;
        state_ = state_ == State::kWait ? State::kWait : State::kWatch;
        misses_ = ticks_ = good_ = odd_ = 0;
        sum_ = 0.0;
    }

    Event tick(const BoostInput& in) {
        if (in.period_ms <= 0.0 || in.target_ms <= 0.0) return Event::kNone;
        // Another frame limit: a clock raised for the old one is not needed for the new one. Until 0.3.94 it stayed
        // (Silksong, log 20261213_202420: raised for 60 fps, and at full level for half a minute of a 30 fps limit).
        const double was_target = target_;
        target_ = in.target_ms;
        if (was_target > 0.0 && (target_ > was_target * 1.1 || target_ < was_target * 0.9)) {
            const bool was = active();
            pause();
            state_ = State::kWatch;
            wait_ = 0;
            next_wait_ = kFirstWait;
            patience_ = kFirstPatience;
            return was ? Event::kNewTarget : Event::kNone;
        }
        const bool missing = in.period_ms > in.target_ms * kMiss;
        const bool useful = in.gpu_ms < in.period_ms * kGpuBound && in.cpu_ms > in.target_ms * kCpuShare;
        if (in.hot && state_ != State::kWait) {
            const bool was = active();
            rest(30);
            return was ? Event::kHot : Event::kNone;
        }
        switch (state_) {
            case State::kWatch:
                if (!missing || !useful) {
                    misses_ = 0;
                    sum_ = 0.0;
                    return Event::kNone;
                }
                sum_ += in.period_ms;
                if (++misses_ < kMissTicks) return Event::kNone;
                before_ = sum_ / misses_;
                state_ = State::kTrial;
                step_ = kTop;
                ticks_ = 0;
                sum_ = 0.0;
                return Event::kTrial;
            case State::kTrial:
                if (++ticks_ == 1) return Event::kNone;
                sum_ += in.period_ms;
                if (missing && ticks_ < kTrialTicks) return Event::kNone;
                after_ = sum_ / (ticks_ - 1);
                if (!missing || after_ <= before_ * kGain) {
                    state_ = State::kOn;
                    good_ = odd_ = 0;
                    next_wait_ = kFirstWait;
                    return Event::kKept;
                }
                rest(next_wait_);
                next_wait_ = std::min(next_wait_ * 2, kMaxWait);
                return Event::kNoGain;
            case State::kOn:
                // The scene changed: the GPU holds the frames back now, or the CPU has little left to do.
                odd_ = useful ? 0 : odd_ + 1;
                if (odd_ >= 4) {
                    pause();
                    return Event::kOff;
                }
                if (!missing) {
                    if (++good_ < patience_) return Event::kNone;
                    good_ = 0;
                    --step_;
                    if (step_ == 0) {
                        state_ = State::kWatch;
                        misses_ = 0;
                        sum_ = 0.0;
                        return Event::kOff;
                    }
                    return Event::kLowered;
                }
                good_ = 0;
                if (step_ == kTop) return Event::kNone;
                step_ = kTop;  // lowered too far: back up, and a longer look before the next step down
                patience_ = std::min(patience_ * 2, kMaxWait);
                return Event::kRaised;
            case State::kWait:
                if (--wait_ <= 0) {
                    wait_ = 0;
                    state_ = State::kWatch;
                    misses_ = 0;
                    sum_ = 0.0;
                }
                return Event::kNone;
        }
        return Event::kNone;
    }

private:
    enum class State : uint8_t { kWatch, kTrial, kOn, kWait };
    static constexpr int kLevels[] = {0, 512, 768, kFull};
    static constexpr int kTop = 3;
    static constexpr int kFirstWait = 30;
    static constexpr int kFirstPatience = 10;

    void rest(int ticks) {
        step_ = 0;
        state_ = State::kWait;
        wait_ = ticks;
        misses_ = ticks_ = good_ = odd_ = 0;
        sum_ = 0.0;
    }

    State state_ = State::kWatch;
    int step_ = 0;
    int misses_ = 0, ticks_ = 0, good_ = 0, odd_ = 0, wait_ = 0;
    int next_wait_ = kFirstWait;
    int patience_ = kFirstPatience;  // seconds at the target before the level goes one step down
    double target_ = 0.0;            // of the tick before
    double sum_ = 0.0, before_ = 0.0, after_ = 0.0;
};

}  // namespace machlator::darwin::placement
