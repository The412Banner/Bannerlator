#pragma once

// The window the runtime presents to. On Android it is the platform's ANativeWindow (a Surface). On the Linux host
// (linux/host) the same name stands for the X11 window the host created, so the rest of the runtime passes one opaque
// pointer either way.
#ifndef __ANDROID__
#include <cstdint>

struct ANativeWindow {
    void* xcb_connection = nullptr;  // xcb_connection_t*
    uint32_t xcb_window = 0;         // xcb_window_t
};
#endif
