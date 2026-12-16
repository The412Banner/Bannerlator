// Command buffers that may still reference an object the game has released: the ones it recorded into and has not
// committed yet. A released object (RetireTicket in metal_runtime_core_state.inl) waits for those that were open at that
// moment, however many frames later they are committed.
//
// Only a command buffer that can need it is counted (0.3.75):
//   * one that keeps its resources (-commandBuffer). With -commandBufferWithUnretainedReferences the game itself keeps
//     what it recorded until the command buffer completed, so nothing it releases can be needed by an open one;
//   * one something was recorded into. A spare command buffer holds no object;
//   * one that is still in use: nothing recorded into it for kIdlePresents presents = the game forgot it.
// 0.3.8 - 0.3.74 counted every command buffer from its creation. Oceanhorn 3 (Unreal Engine 5.4) kept one uncommitted
// after loading a level, so no released buffer, texture slot or args ring chunk came back for 1800 frames: 5 GB of
// graphics memory and 79 692 of 65 536 texture slots 40 seconds later, and the system ended the game.
#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>

namespace machlator::gfx::metal {

class OpenCmdBufs {
public:
    // In the command buffer object, zero-initialised. `tracked` is set when it is created; a recording target that is
    // not a command buffer of its own (a parallel sub-encoder's) stays untracked.
    struct Entry {
        bool tracked;
        std::atomic<uint64_t> serial;        // 0 = not counted as open
        std::atomic<uint64_t> last_present;  // present count of the last recording
    };

    static constexpr uint64_t kIdlePresents = 240;

    // Something is being recorded into the command buffer (its recording thread, once per recorded command).
    void touch(Entry& e, uint64_t presents) {
        if (!e.tracked) return;
        if (e.last_present.load(std::memory_order_relaxed) != presents) {
            e.last_present.store(presents, std::memory_order_relaxed);
        }
        if (e.serial.load(std::memory_order_relaxed) != 0) return;
        std::lock_guard lock(mtx_);
        if (e.serial.load(std::memory_order_relaxed) != 0) return;
        const uint64_t s = next_.fetch_add(1, std::memory_order_acq_rel);
        e.serial.store(s, std::memory_order_relaxed);
        open_[s] = &e;
        publish_locked();
    }

    // Committed (its submission number is out), or gone without a commit.
    void close(Entry& e) {
        if (!e.tracked) return;
        std::lock_guard lock(mtx_);
        const uint64_t s = e.serial.exchange(0, std::memory_order_relaxed);
        if (s == 0) return;
        open_.erase(s);
        publish_locked();
    }

    // Taken when an object is released: command buffers that start recording later cannot reference it.
    uint64_t mark() const { return next_.load(std::memory_order_acquire); }

    // Is a command buffer that was open at `mark` still open? Forgotten ones are dropped on the way, `*dropped` counts
    // them (a command buffer dropped here counts again as soon as the game records into it).
    bool waits_for(uint64_t mark, uint64_t presents, uint32_t* dropped = nullptr) {
        if (oldest_.load(std::memory_order_acquire) >= mark) return false;
        // Asked many times a frame while something waits; what can change the answer here is a present.
        if (checked_present_.exchange(presents, std::memory_order_relaxed) == presents) return true;
        std::lock_guard lock(mtx_);
        for (auto it = open_.begin(); it != open_.end() && it->first < mark;) {
            Entry& e = *it->second;
            if (presents < e.last_present.load(std::memory_order_relaxed) + kIdlePresents) {
                ++it;
                continue;
            }
            e.serial.store(0, std::memory_order_relaxed);
            it = open_.erase(it);
            if (dropped) ++*dropped;
        }
        publish_locked();
        return oldest_.load(std::memory_order_relaxed) < mark;
    }

    size_t count() {
        std::lock_guard lock(mtx_);
        return open_.size();
    }

private:
    void publish_locked() {
        oldest_.store(open_.empty() ? UINT64_MAX : open_.begin()->first, std::memory_order_release);
    }

    std::mutex mtx_;
    std::map<uint64_t, Entry*> open_;  // guarded by mtx_; an entry leaves before its command buffer dies (close)
    std::atomic<uint64_t> next_{1};    // written under mtx_
    std::atomic<uint64_t> oldest_{UINT64_MAX};
    std::atomic<uint64_t> checked_present_{UINT64_MAX};
};

}  // namespace machlator::gfx::metal
