#pragma once

// Does the game read controllers at all? A Mac game without a line of code for them hears nothing of a gamepad, whatever
// the runtime sends; the launcher then makes the controller a mouse and keys (PadMouseLogic.kt). The answer comes from the
// names of Apple's two ways to a controller, GameController.framework and IOKit's HID manager: as imports of the game's
// own files (macho_mapper.cpp) and as classes or functions it looks up by name while it runs. Steam Input does not count:
// nothing of it reaches a game here.
//
// Header only: the PC test (tests/test_darwin) includes it.

#include <atomic>
#include <cstdint>
#include <string_view>

namespace machlator {

// `name` as an import ("_OBJC_CLASS_$_GCController", "_IOHIDManagerCreate") or as a class or function name.
constexpr bool is_controller_api(std::string_view name) {
    if (name.starts_with("_OBJC_CLASS_$_")) name.remove_prefix(14);
    else if (name.starts_with('_')) name.remove_prefix(1);
    // GCKeyboard and GCMouse are in the same framework and say nothing about controllers.
    for (std::string_view api : {"GCController", "GCExtendedGamepad", "GCGamepad", "GCMicroGamepad", "GCDualShock", "GCDualSense",
                                 "GCXboxGamepad", "IOHIDManager", "IOHIDDevice", "IOHIDQueue"}) {
        if (name.starts_with(api)) return true;
    }
    return false;
}

// Files that games bring along and that name those interfaces for themselves: a web browser for the game's news or shop
// page, Steam's own library.
constexpr bool names_controllers_for_itself(std::string_view path) {
    const size_t slash = path.rfind('/');
    const std::string_view file = slash == std::string_view::npos ? path : path.substr(slash + 1);
    return file.starts_with("Chromium Embedded Framework") || file.starts_with("libcef") || file.starts_with("libsteam_api") ||
           file.starts_with("steamclient");
}

namespace detail {
inline std::atomic<bool> g_reads_controllers{false};
}

inline void note_controller_use() {
    if (!detail::g_reads_controllers.load(std::memory_order_relaxed)) {
        detail::g_reads_controllers.store(true, std::memory_order_release);
    }
}
inline void note_controller_api(std::string_view name) {
    if (is_controller_api(name)) note_controller_use();
}

// So far: a library that the game loads later, or a class it asks for later, can still turn the answer to yes.
inline bool game_reads_controllers() { return detail::g_reads_controllers.load(std::memory_order_acquire); }

}  // namespace machlator
