// How pipelines are built without stopping the game's frame: the queue of builds and the two decisions around it. No
// Vulkan here, so tests/test_metal_logic runs it on a PC; metal_runtime_pso_compile_pool.inl uses it.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <iterator>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace machlator::gfx::metal {

struct CompileJobBase {};

// How much a build is needed. The threads take the highest rank first.
enum class BuildRank : uint8_t {
    kCreated,  // the game made the state, nothing has drawn with it yet
    kWanted,   // a draw was left out of a picture that is drawn again in the next frame
    kNeeded,   // a render pass cannot be finished without it
    kCount
};

// Where one pipeline is read from. All zero = built, with no value, so it can live in a calloc'ed object.
template <typename Result>
struct CompileSlot {
    std::atomic<CompileJobBase*> job;  // not null until `value` is there
    std::atomic<BuildRank> rank;       // what its draws have asked for meanwhile
    Result value;

    bool pending() const { return job.load(std::memory_order_acquire) != nullptr; }
};

// Builds (one per slot) done by a few threads, or by a thread that needs one before they got to it. While a pass waits
// the frame stands still and leaves its cores free, so more of the threads work then (set_limits).
//
// A Build may have two functions more, both called under the pool's lock:
//   uint64_t urgency() const   which of the builds of rank kWanted goes first (the largest; without it the oldest);
//   void begun(BuildRank)      a thread takes it now, at this rank.
template <typename Build, typename Result>
class CompilePool {
public:
    using Slot = CompileSlot<Result>;
    struct Hooks {
        Result (*compile)(Build& build);               // any thread, no lock held
        void (*published)(Build& build, void* owner);  // the slot has its value, the owner is alive; under the pool's lock
        void (*discard)(Result value);                 // the owner went away while it was being built
        void (*start_threads)(CompilePool& pool);      // at the first background build: threads that call work()
    };
    struct Stats {
        std::atomic<uint64_t> submitted{0}, by_pool{0}, by_caller{0}, orphaned{0};
        std::atomic<uint64_t> waits{0}, wait_ns{0};  // threads that waited for a build another thread was doing
        std::atomic<uint64_t> stood_ns{0};  // all the time inside wait() and wait_all(): such waits and builds done there
        std::atomic<uint32_t> queued{0}, wanted{0}, running{0};  // now; wanted = those with a rank above kCreated
        std::atomic<uint32_t> waiting{0};                        // threads inside wait() now
        std::atomic<uint32_t> max_queued{0};
    };
    Stats stats;

    explicit CompilePool(const Hooks& hooks) : hooks_(hooks) {}

    // How many of the threads build at once: `usual`, and `most` while somebody is inside wait(), a kNeeded build is
    // queued, or the game loads (hurry). `ahead`: while nothing has drawn with any of those queued yet.
    void set_limits(uint32_t usual, uint32_t most, uint32_t ahead = UINT32_MAX) {
        std::lock_guard lock(mtx_);
        usual_ = usual;
        most_ = most;
        ahead_ = std::min(ahead, usual);
        work_cv_.notify_all();
    }
    void hurry(bool on) {
        if (hurry_.load(std::memory_order_relaxed) == on || hurry_.exchange(on, std::memory_order_relaxed) == on || !on) return;
        std::lock_guard lock(mtx_);
        work_cv_.notify_all();
    }

    // Builds queued or begun.
    uint32_t unfinished() const {
        return stats.queued.load(std::memory_order_relaxed) + stats.running.load(std::memory_order_relaxed);
    }
    bool busy() const { return unfinished() != 0; }

    // Gives `slot` a build. background = the threads do it; otherwise the caller goes on to wait(), which does it there.
    // `owner` is only handed to published(). False = no thread will do it (not background, or after stop()).
    bool submit(Slot& slot, Build&& build, void* owner, bool background) {
        Job* job = new Job(std::move(build));
        job->slot = &slot;
        job->owner = owner;
        bool start = false;
        {
            std::lock_guard lock(mtx_);
            background = background && !stopped_;
            slot.rank.store(BuildRank::kCreated, std::memory_order_relaxed);
            slot.job.store(job, std::memory_order_release);
            queue(BuildRank::kCreated).push_back(job);
            note_sizes();
            if (background && !started_) started_ = start = true;
        }
        stats.submitted.fetch_add(1, std::memory_order_relaxed);
        if (start) hooks_.start_threads(*this);
        if (background) work_cv_.notify_all();  // a thread that may not work now must not be the only one told
        return background;
    }

    // Is the slot's value still missing? Its build then goes behind the last one of that rank, unless it is ahead already.
    bool missing(Slot& slot, BuildRank rank) {
        if (!slot.pending()) return false;
        if (slot.rank.load(std::memory_order_relaxed) >= rank) return true;
        std::lock_guard lock(mtx_);
        Job* job = job_of(slot);
        if (!job) return false;
        const BuildRank was = slot.rank.load(std::memory_order_relaxed);
        if (was >= rank) return true;
        if (!job->running) {
            std::erase(queue(was), job);
            queue(rank).push_back(job);
            note_sizes();
            if (rank == BuildRank::kNeeded || ahead_ < usual_) work_cv_.notify_all();  // more threads may work now
        }
        slot.rank.store(rank, std::memory_order_relaxed);
        return true;
    }

    // Waits until all of the `n` slots have their values: builds here what no thread has begun, in the order given, then
    // waits for the threads that have the others.
    void wait_all(Slot* const* slots, size_t n) {
        const auto t0 = std::chrono::steady_clock::now();
        auto since = [](auto t) {
            return static_cast<uint64_t>(std::chrono::nanoseconds(std::chrono::steady_clock::now() - t).count());
        };
        std::unique_lock lock(mtx_);
        stats.waiting.store(++waiting_, std::memory_order_relaxed);
        if (any_job()) work_cv_.notify_all();  // more threads may work now
        for (size_t i = 0; i < n; ++i) {
            Job* job = job_of(*slots[i]);
            if (!job || job->running) continue;
            run_here(job, lock);
            lock.lock();
        }
        const auto t1 = std::chrono::steady_clock::now();
        bool waited = false;
        for (size_t i = 0; i < n; ++i) {
            if (!slots[i]->pending()) continue;
            waited = true;
            done_cv_.wait(lock, [slot = slots[i]] { return !slot->pending(); });
        }
        stats.waiting.store(--waiting_, std::memory_order_relaxed);
        stats.stood_ns.fetch_add(since(t0), std::memory_order_relaxed);
        if (waited) {
            stats.waits.fetch_add(1, std::memory_order_relaxed);
            stats.wait_ns.fetch_add(since(t1), std::memory_order_relaxed);
        }
    }

    // The slot's value, waited for in the same way.
    Result wait(Slot& slot) {
        if (slot.pending()) {
            Slot* const s = &slot;
            wait_all(&s, 1);
        }
        return slot.value;
    }

    // Waits for at most `ns` and never builds. True = the value is there.
    bool wait_for(Slot& slot, int64_t ns) {
        if (!slot.pending()) return true;
        std::unique_lock lock(mtx_);
        return done_cv_.wait_for(lock, std::chrono::nanoseconds(ns), [&slot] { return !slot.pending(); });
    }

    // Builds the slot's value here if no thread has begun. True = the value is there (or never will be, after stop()).
    bool take_over(Slot& slot) {
        if (!slot.pending()) return true;
        std::unique_lock lock(mtx_);
        Job* job = job_of(slot);
        if (!job) return true;
        if (job->running) return false;
        run_here(job, lock);
        return true;
    }

    // The slot's owner goes away (nobody else may be using the slot any more). Returns at once: a build that has begun
    // ends by itself and its value is discarded.
    void cancel(Slot& slot) {
        if (!slot.pending()) return;
        Job* dropped = nullptr;
        {
            std::lock_guard lock(mtx_);
            Job* job = job_of(slot);
            if (!job) return;
            slot.job.store(nullptr, std::memory_order_release);
            if (job->running) {
                job->slot = nullptr;
            } else {
                take_out(job);
                dropped = job;
            }
        }
        delete dropped;
    }

    // The pool's thread number `index`: builds until stop(), the ones from `usual` on only while more may work.
    void work(uint32_t index) {
        for (;;) {
            Job* job = nullptr;
            {
                std::unique_lock lock(mtx_);
                work_cv_.wait(lock, [this, index] { return stopped_ || (any_job() && index < limit()); });
                if (stopped_) return;
                job = next_job();
                begin(job);
            }
            stats.by_pool.fetch_add(1, std::memory_order_relaxed);
            run(job);
        }
    }

    // No more background builds: those not begun are dropped (their slots keep no value), running ones get `limit` to
    // end. Returns how many were dropped.
    size_t stop(std::chrono::milliseconds limit) {
        std::deque<Job*> dropped;
        {
            std::unique_lock lock(mtx_);
            if (stopped_) return 0;
            stopped_ = true;
            for (auto& q : queues_) {
                dropped.insert(dropped.end(), q.begin(), q.end());
                q.clear();
            }
            note_sizes();
            for (Job* job : dropped) job->slot->job.store(nullptr, std::memory_order_release);
            work_cv_.notify_all();
            done_cv_.notify_all();
            done_cv_.wait_for(lock, limit, [this] { return running_ == 0; });
        }
        for (Job* job : dropped) delete job;
        return dropped.size();
    }

private:
    struct Job : CompileJobBase {
        explicit Job(Build&& b) : build(std::move(b)) {}
        Build build;
        Slot* slot = nullptr;  // null = its owner went away
        void* owner = nullptr;
        bool running = false;
    };

    // All of these under mtx_.
    Job* job_of(const Slot& slot) const { return static_cast<Job*>(slot.job.load(std::memory_order_acquire)); }
    std::deque<Job*>& queue(BuildRank rank) { return queues_[static_cast<size_t>(rank)]; }
    bool any_job() const {
        return std::any_of(std::begin(queues_), std::end(queues_), [](const auto& q) { return !q.empty(); });
    }
    Job* next_job() {
        if (auto& needed = queue(BuildRank::kNeeded); !needed.empty()) return needed.front();
        if (auto& wanted = queue(BuildRank::kWanted); !wanted.empty()) {
            if constexpr (requires(const Build& b) { b.urgency(); }) {
                Job* best = nullptr;
                uint64_t most = 0;
                for (Job* job : wanted) {
                    const uint64_t u = job->build.urgency();
                    if (best && u <= most) continue;
                    best = job;
                    most = u;
                }
                return best;
            }
            return wanted.front();
        }
        auto& created = queue(BuildRank::kCreated);
        return created.empty() ? nullptr : created.front();
    }
    uint32_t limit() {
        if (waiting_ || !queue(BuildRank::kNeeded).empty() || hurry_.load(std::memory_order_relaxed)) return most_;
        return queue(BuildRank::kWanted).empty() ? ahead_ : usual_;
    }
    void note_sizes() {
        size_t n = 0;
        for (const auto& q : queues_) n += q.size();
        stats.queued.store(static_cast<uint32_t>(n), std::memory_order_relaxed);
        stats.wanted.store(static_cast<uint32_t>(n - queue(BuildRank::kCreated).size()), std::memory_order_relaxed);
        if (n > stats.max_queued.load(std::memory_order_relaxed)) {
            stats.max_queued.store(static_cast<uint32_t>(n), std::memory_order_relaxed);
        }
    }
    void take_out(Job* job) {
        std::erase(queue(job->slot->rank.load(std::memory_order_relaxed)), job);
        note_sizes();
    }
    void begin(Job* job) {
        if constexpr (requires(Build& b) { b.begun(BuildRank::kCreated); }) {
            job->build.begun(job->slot->rank.load(std::memory_order_relaxed));
        }
        take_out(job);
        job->running = true;
        stats.running.store(++running_, std::memory_order_relaxed);
    }

    void run_here(Job* job, std::unique_lock<std::mutex>& lock) {
        begin(job);
        lock.unlock();
        stats.by_caller.fetch_add(1, std::memory_order_relaxed);
        run(job);
    }

    void run(Job* job) {
        Result value = hooks_.compile(job->build);
        bool orphaned = false;
        {
            std::lock_guard lock(mtx_);
            stats.running.store(--running_, std::memory_order_relaxed);
            orphaned = job->slot == nullptr;
            if (!orphaned) {
                job->slot->value = value;
                hooks_.published(job->build, job->owner);
                job->slot->job.store(nullptr, std::memory_order_release);  // the slot is not touched after this
            }
        }
        done_cv_.notify_all();
        if (orphaned) {
            stats.orphaned.fetch_add(1, std::memory_order_relaxed);
            hooks_.discard(value);
        }
        delete job;  // and what the build holds, under no lock
    }

    const Hooks hooks_;
    std::mutex mtx_;
    std::condition_variable work_cv_, done_cv_;
    static constexpr size_t kRanks = static_cast<size_t>(BuildRank::kCount);
    std::deque<Job*> queues_[kRanks];  // not begun, by rank
    uint32_t running_ = 0;
    uint32_t waiting_ = 0;  // threads inside wait()
    uint32_t usual_ = UINT32_MAX, most_ = UINT32_MAX, ahead_ = UINT32_MAX;
    std::atomic<bool> hurry_{false};
    bool started_ = false, stopped_ = false;
};

// How long the call that creates a pipeline state stays in it while its pipeline is built in the background.
//
// A game that creates pipelines ahead of their use does it on loading threads and takes a returned state for a finished
// one, so the call waits as Metal's does, as long as frames keep coming. It returns early when a frame is waiting:
//   * the calling thread draws the game's frames itself (the state was met at its first draw);
//   * no frame was presented for longer than usual: the thread that draws waits for this call (Oceanhorn 3, Unreal
//     Engine 5.4: one vertex shader took 3.1 s on a background thread, and the game stood still for 3.5 s).
// While the game is loading (nothing presented yet, or not for seconds) the call returns at once when a thread of ours is
// free to do the build: a game that creates its pipelines one after the other then has several of them built at the same
// time (Oceanhorn 3 stood for 10.2 s in 42 such calls before its first picture), and no more are left when the first frame
// comes than there are threads. With all of them busy it waits, and builds the pipeline itself if none has begun: a game
// loads on more threads than we have.
struct PsoCreateWait {
    static constexpr int64_t kMs = 1'000'000;
    static constexpr int64_t kLoadingGap = 1500 * kMs;
    static constexpr int64_t kSlice = 20 * kMs;    // at most this long between two looks at the presents
    static constexpr int64_t kGrace = 3 * kMs;     // a pipeline the driver has in its cache takes about this long

    bool draws = false;       // the calling thread records the game's render passes
    bool not_cached = false;  // the driver's cache was asked: this is a real compile
    int64_t start = 0;

    bool loading(int64_t last_present) const {
        return !draws && (last_present == 0 || start - last_present > kLoadingGap);
    }

    // Nanoseconds to wait before asking again; 0 = return from the call now. `free_thread`: one of ours has the build, or
    // gets to it at once.
    int64_t more(int64_t now, int64_t last_present, int64_t frame, bool free_thread) const {
        if (draws) return not_cached ? 0 : std::max<int64_t>(0, kGrace - (now - start));
        if (loading(last_present)) return free_thread ? 0 : kSlice;
        const int64_t usual = std::clamp<int64_t>(frame + frame / 2, 25 * kMs, 150 * kMs);
        return std::clamp<int64_t>(usual - (now - last_present), 0, kSlice);
    }
};

// Does a pass of this size draw the player's view? Its sides are in the proportion of the picture the game presents, at
// any render scale down to a quarter. Shadow maps, captures and atlases are square or 2:1.
inline bool view_shaped(uint32_t w, uint32_t h, uint32_t screen_w, uint32_t screen_h) {
    if (!w || !h || !screen_w || !screen_h) return false;
    if (uint64_t{w} * 4 < screen_w || uint64_t{h} * 4 < screen_h) return false;
    const int64_t a = static_cast<int64_t>(uint64_t{w} * screen_h), b = static_cast<int64_t>(uint64_t{h} * screen_w);
    return (a > b ? a - b : b - a) * 25 <= b;  // 4 %: render scales are rounded to whole blocks of pixels
}

// What a draw does to the stencil buffer, for one face (Metal's and Vulkan's numbers).
struct StencilUse {
    uint32_t cmp = 7;  // always
    uint32_t fail = 0, depth_fail = 0, pass = 0;  // keep
    uint32_t write_mask = 0;
};

// Draws of the same class leave the same picture in whatever order they are recorded; 0 = the order of this one counts.
// That is so where the depth test alone decides which surface stays: it writes the depth and keeps the nearest, or it
// takes only the surface whose depth is there already. What else the draws write (colours, stencil) must be the same parts,
// and replaced, not mixed with what was there: the caller gives 0 for blended draws. Two surfaces at the very same depth
// are the exception: the later one wins, and which one that is may change.
// `colours`: the write masks, four bits per attachment.
inline uint64_t draw_order_class(uint32_t depth_cmp, bool depth_write, const StencilUse (&stencil)[2], uint32_t colours) {
    uint64_t depth = 0;
    if (depth_write && (depth_cmp == 1 || depth_cmp == 3)) depth = 1;  // less, less or equal
    if (depth_write && (depth_cmp == 4 || depth_cmp == 6)) depth = 2;  // greater, greater or equal
    if (!depth_write && depth_cmp == 2) depth = 3;                     // equal
    if (!depth) return 0;
    auto writes = [](const StencilUse& s) {
        return (s.write_mask & 0xFF) != 0 && (s.pass || s.depth_fail || (s.fail && s.cmp != 7));
    };
    uint64_t marks = 0;  // the stencil bits that take the value of the surface that stays
    if (writes(stencil[0]) || writes(stencil[1])) {
        for (const StencilUse& s : stencil) {
            if (s.cmp != 7 || s.pass != 2 || s.depth_fail != 0) return 0;  // always, replace, keep
        }
        marks = stencil[0].write_mask & 0xFF;
        if (marks != (stencil[1].write_mask & 0xFF)) return 0;
    }
    return depth | marks << 2 | uint64_t{colours} << 10;
}

// Which render passes can do without a draw for a moment: those that draw the same scene again in the next frame.
// Such a pass was begun with the same attachments in at least three different frames, each at most three after the one
// before (one seen for the first time may be rendered once and kept: a lookup table, a cached shadow map, a capture),
// and it has a depth buffer that was started anew in this frame or the last one (one that is kept for longer would keep
// the hole as well). Full-screen passes have no depth buffer and are never among them.
//
// New attachments do not make the player's view a new pass: a game makes its render targets again when a level loads or
// the resolution changes, and that is when most new pipelines come (Oceanhorn 3, Unreal Engine 5.4, 2026-12-14: 59 draws
// of one frame waited 6 s in turn). Nor does a pass that has not been there before: the view's first moving object brings
// one of its own, with formats no pass had until then (the same game: 0.9 s at the first velocity pass, which starts the
// depth buffer itself). So a pass with the view's proportions (view_shaped) counts from its first frame, once any such pass
// has been redrawn in this run. The price: a picture of the view that is taken once (a saved game's, a photo) lacks the
// objects whose pipelines were not there at that moment.
class PassHistory {
public:
    // A pass begins. `attachments`, `depth`: what they are told apart by; `depth_starts`: cleared by this pass, or its
    // old contents are not wanted. `view`: it has the view's proportions.
    bool redrawn(uint64_t frame, uint64_t attachments, uint64_t depth, bool depth_starts, bool view = false) {
        std::lock_guard lock(mtx_);
        if (passes_.size() > 8192) passes_.clear();  // attachments of passes long gone
        if (depths_.size() > 8192) depths_.clear();
        uint64_t& started = depths_[depth];
        if (depth_starts) started = frame + 1;
        Seen& s = passes_[attachments];
        if (s.frames == 0 || frame - s.last > 3) {  // new, or back after a pause: counted anew
            s = {frame, 1};
        } else if (frame != s.last) {
            s.last = frame;
            if (s.frames < 3) ++s.frames;
        }
        if (started == 0 || frame + 1 - started > 1) return false;
        if (s.frames >= 3 && view) view_seen_ = true;
        return s.frames >= 3 || (view && view_seen_);
    }

private:
    struct Seen {
        uint64_t last = 0;
        uint32_t frames = 0;
    };
    std::mutex mtx_;
    std::unordered_map<uint64_t, Seen> passes_;
    std::unordered_map<uint64_t, uint64_t> depths_;  // the frame + 1 a depth buffer was started anew in
    bool view_seen_ = false;                         // a pass with the view's proportions was drawn in frame after frame
};

}  // namespace machlator::gfx::metal