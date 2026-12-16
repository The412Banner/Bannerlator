#pragma once

// Memory of released buffers that had an allocation of their own (too large for GpuAllocator's pools), kept for a moment
// so that the next buffer of about that size takes it instead of asking the kernel.
//
// A game that makes its working buffers anew every frame (Unity's tessellation: about 20 buffers of 2-3.5 MiB a frame from
// its MTLHeaps) had a vkAllocateMemory and a vkFreeMemory for each of them: 21 GiB in 10 s, 8 ms a frame on the thread that
// records the frame and 3.5 ms a frame on the freeing one (Valheim, log 202103). On a Mac the heap's memory is simply used
// again.
//
// The bookkeeping only, no Vulkan calls and no lock of its own (GpuAllocator holds one): tests/test_darwin/
// kept_memory_test.cpp runs it on the PC.

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <map>
#include <utility>
#include <vector>

namespace machlator::gfx::vk {

class KeptMemory {
public:
    struct Piece {
        uint64_t mem = 0;       // VkDeviceMemory
        uint64_t bytes = 0;     // its whole size
        uint32_t type = 0;      // memory type index
        int64_t since_ns = 0;   // when it was released
    };

    // `cap`: the most bytes kept, a quarter of it being the largest piece. `most`: how far the cap may grow (0 = not at
    // all). It grows when a request finds nothing although a piece was given away for the cap just before, so a game
    // whose frames come back from the GPU two or three at a time gets the room it needs and no other game pays for it.
    void set_cap(uint64_t cap, uint64_t most = 0) {
        base_ = cap_ = cap;
        most_ = std::max(cap, most);
    }
    uint64_t cap() const { return cap_; }
    uint64_t bytes() const { return bytes_; }
    size_t count() const { return pieces_.size(); }

    // The smallest piece of `type` that holds `need` bytes and is no larger than `most`. Of equal ones the last released,
    // so that spare ones grow old.
    bool take(uint32_t type, uint64_t need, uint64_t most, Piece& out) {
        auto it = pieces_.lower_bound({type, need});
        if (it == pieces_.end() || it->first.first != type || it->first.second > most) {
            if (regret_ >= need) {
                regret_ -= need;
                cap_ = std::min(most_, cap_ + need);
            }
            return false;
        }
        it = std::prev(pieces_.upper_bound(it->first));
        out = it->second;
        bytes_ -= out.bytes;
        pieces_.erase(it);
        return true;
    }

    // Keeps `p`. What has to go for it (or `p` itself, when it is too large) is added to `gone`, the oldest first.
    void keep(const Piece& p, std::vector<Piece>& gone) {
        if (p.bytes > base_ / 4) {
            gone.push_back(p);
            return;
        }
        while (!pieces_.empty() && bytes_ + p.bytes > cap_) {
            auto oldest = std::min_element(pieces_.begin(), pieces_.end(), [](const auto& a, const auto& b) {
                return a.second.since_ns < b.second.since_ns;
            });
            regret_ += oldest->second.bytes;
            regret_ns_ = p.since_ns;
            drop(oldest, gone);
        }
        pieces_.emplace(std::make_pair(p.type, p.bytes), p);
        bytes_ += p.bytes;
    }

    // Moves the pieces released before `before_ns` to `gone`; what was given away for the cap before then no longer counts
    // as missed. (0.3.75 forgot all of it at every call, and giving a piece away wakes the thread that calls this: the
    // cap never grew.)
    void expire(int64_t before_ns, std::vector<Piece>& gone) {
        for (auto it = pieces_.begin(); it != pieces_.end();) {
            it = it->second.since_ns < before_ns ? drop(it, gone) : std::next(it);
        }
        if (regret_ns_ < before_ns) regret_ = 0;
    }
    // Everything, and the cap back to what it was set to (the phone is short of memory).
    void clear(std::vector<Piece>& gone) {
        cap_ = base_;
        regret_ = 0;
        for (auto it = pieces_.begin(); it != pieces_.end();) it = drop(it, gone);
    }

private:
    using Map = std::multimap<std::pair<uint32_t, uint64_t>, Piece>;  // (type, size)
    Map::iterator drop(Map::iterator it, std::vector<Piece>& gone) {
        gone.push_back(it->second);
        bytes_ -= it->second.bytes;
        return pieces_.erase(it);
    }
    Map pieces_;
    uint64_t cap_ = 0, base_ = 0, most_ = 0, bytes_ = 0;
    uint64_t regret_ = 0;    // bytes given away for the cap lately
    int64_t regret_ns_ = 0;  // the last time
};

}  // namespace machlator::gfx::vk