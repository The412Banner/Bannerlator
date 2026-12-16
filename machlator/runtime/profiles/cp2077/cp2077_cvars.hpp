#pragma once

#include <cstddef>
#include <cstdint>

// The game's config variables ("cvars": Developer/FeatureToggles/VolumetricFog, Rendering/Shadows/CascadeRange0, ...)
// read and changed while it runs. The engine reads most of them every frame, so a write takes effect at once.
//
// Every variable is a static object of the game image (tools/cvar_scan.py lists all 1585 of them):
//   +0x00 vtable (the type)   +0x08 name   +0x10 group   +0x28 flags
//   bool:        value u8 at +0x29
//   int / float: value at +0x2C, min +0x30, max +0x34, default +0x38, "has a range" u8 at +0x3C
// and is registered in a hash map keyed by FNV-1a(group + name). This module looks a variable up in that map,
// checks that the object it found carries the same name and group, and then reads / writes the value field.
namespace machlator::game::cvars {

enum class Type : int { Unknown = 0, Bool = 1, Int = 2, Float = 3 };

enum class Mode : int {
    Absolute = 0,  // the value itself
    Scale = 1,     // the game's own value multiplied by the argument (cascade ranges, distances)
};

struct Value {
    bool found = false;
    Type type = Type::Unknown;
    float current = 0.0f;   // what the variable holds now
    float game = 0.0f;      // what the game set (the value an override replaced; == current without one)
    bool overridden = false;
};

// Called by the runner once the main image is mapped. Verifies the game build; on a mismatch every call below
// reports "not found" and one warning says so. `command_file` (may be null) is a text file of set / scale / reset /
// get commands that is applied when the game is ready and again whenever it changes (see cp2077_cvars.cpp).
void attach(uintptr_t image_base, size_t image_span, const char* command_file);

// True once the game has created its config system (shortly after the static initializers start).
bool ready();

// `hint` is used only for a variable whose vtable is not one of the three known types.
Value get(const char* group, const char* name, Type hint);

// Overrides the variable and keeps the override: if the game writes another value later (its own settings being
// applied), that value becomes the new "game value" and the override is computed from it and written again.
bool set(const char* group, const char* name, Type hint, Mode mode, float arg);

// Ends the override: the game value comes back.
bool reset(const char* group, const char* name);

}  // namespace machlator::game::cvars
