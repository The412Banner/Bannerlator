#pragma once

// A controller's state as Path of Exile's device manager reads it from its driver: 21 buttons as bits (the 16 of XInput in
// their own order without its two gaps, the others are not used here), the sticks with + = right / up, the triggers.

#include <cstddef>
#include <cstdint>

#include "../../frameworks/frameworks_core.hpp"

namespace machlator::profiles::pathofexile {

constexpr uint32_t kDeviceId = 0;  // XInput's first controller

// std::optional<State>: returned through x8 for its size.
struct PadState {
    uint8_t buttons[3] = {};
    uint8_t unused = 0;
    float left_x = 0, left_y = 0;
    float right_x = 0, right_y = 0;
    float left_trigger = 0, right_trigger = 0;
    bool has = false;

    bool any_button() const { return (buttons[0] | buttons[1] | buttons[2]) != 0; }
};
static_assert(sizeof(PadState) == 0x20 && offsetof(PadState, left_x) == 4 && offsetof(PadState, right_trigger) == 0x18 &&
              offsetof(PadState, has) == 0x1c);

inline PadState pad_state(uint32_t buttons, float lx, float ly, float rx, float ry, float lt, float rt) {
    using namespace frameworks;
    // Place of each of the game's buttons = the runtime's button. 14 and 15 are the triggers pulled.
    constexpr uint32_t kOrder[14] = {kVgpDpadUp, kVgpDpadDown, kVgpDpadLeft, kVgpDpadRight, kVgpMenu, kVgpOptions,
                                     kVgpLeftThumbstickButton, kVgpRightThumbstickButton, kVgpLeftShoulder, kVgpRightShoulder,
                                     kVgpA, kVgpB, kVgpX, kVgpY};
    constexpr float kPulled = 30.0f / 255.0f;  // XINPUT_GAMEPAD_TRIGGER_THRESHOLD
    uint32_t bits = 0;
    for (uint32_t i = 0; i < 14; ++i) bits |= (buttons >> kOrder[i] & 1u) << i;
    if (lt > kPulled) bits |= 1u << 14;
    if (rt > kPulled) bits |= 1u << 15;
    PadState s;
    for (uint32_t i = 0; i < 3; ++i) s.buttons[i] = static_cast<uint8_t>(bits >> (8 * i));
    s.left_x = lx;
    s.left_y = ly;
    s.right_x = rx;
    s.right_y = ry;
    s.left_trigger = lt;
    s.right_trigger = rt;
    s.has = true;
    return s;
}

}  // namespace machlator::profiles::pathofexile
