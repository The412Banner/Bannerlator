// Short presses of the virtual gamepad, as the game sees them (frameworks_core.cpp, pump_virtual_gamepad).
//
// A game that asks "is the button down?" once a frame sees a press only if it lasts over one of its frames: at 30 fps a
// tap of 20 ms falls between two of them two times out of five. So what the game is shown keeps every press, and every
// gap between two presses, for kPadMinShownNs at least. Only a press that follows another one closer than that waits.
//
// Plain C++ with no clock of its own: tests/test_pad_tap drives it with made-up times.
#pragma once

#include <algorithm>
#include <cstdint>

namespace machlator::frameworks {

constexpr int64_t kPadMinShownNs = 50'000'000;  // one frame at 20 fps

// The buttons (one bit each). feed() on every new state from the input side, shown() on every turn of the run loop.
class PadButtonTaps {
public:
    void feed(uint32_t buttons) {
        for (uint32_t d = buttons ^ raw_; d != 0; d &= d - 1) {
            uint8_t& n = waiting_[__builtin_ctz(d)];
            // More presses than can be shown one after another: drop a whole one (down and up), never half of it.
            n = n >= kMaxWaiting ? static_cast<uint8_t>(n - 1) : static_cast<uint8_t>(n + 1);
        }
        raw_ = buttons;
    }
    // The buttons to show at `now_ns`. `due_ns` becomes the earlier of itself and the time of the next change that is
    // waiting for its turn (0 = none).
    uint32_t shown(int64_t now_ns, int64_t& due_ns) {
        for (int b = 0; b < 32; ++b) {
            if (waiting_[b] == 0) continue;
            if (!changed_[b] || now_ns - since_[b] >= kPadMinShownNs) {
                shown_ ^= 1u << b;
                since_[b] = now_ns;
                changed_[b] = true;
                --waiting_[b];
            }
            if (waiting_[b] != 0) {
                const int64_t due = since_[b] + kPadMinShownNs;
                due_ns = due_ns == 0 ? due : std::min(due_ns, due);
            }
        }
        return shown_;
    }

private:
    static constexpr uint8_t kMaxWaiting = 4;
    uint32_t raw_ = 0, shown_ = 0;
    uint8_t waiting_[32] = {};  // changes of the button not shown yet
    int64_t since_[32] = {};    // its last shown change
    bool changed_[32] = {};
};

// A trigger: the pull that came and went between two turns is shown at its peak for the same time.
class PadTriggerTap {
public:
    void feed(float v) { peak_ = std::max(peak_, v); }
    float shown(float v, int64_t now_ns, int64_t& due_ns) {
        if (peak_ > 0.5f && v < 0.1f) {
            held_ = peak_;
            until_ns_ = now_ns + kPadMinShownNs;
        }
        peak_ = 0.0f;
        if (now_ns >= until_ns_) return v;
        due_ns = due_ns == 0 ? until_ns_ : std::min(due_ns, until_ns_);
        return std::max(v, held_);
    }

private:
    float peak_ = 0.0f, held_ = 0.0f;
    int64_t until_ns_ = 0;
};

}  // namespace machlator::frameworks
