#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace machlator::frameworks {

// The keyboard layout a Mac game reads with TISGetInputSourceProperty(kTISPropertyUnicodeKeyLayoutData): a 'uchr'
// resource (Apple's Unicode keyboard layout format, MacTypes / UnicodeUtilities.h) for the U.S. layout on an ANSI
// keyboard -- tables for no modifier, shift, caps lock, option, shift-option and control, and the five dead keys of
// option-e / ` / i / u / n (acute, grave, circumflex, umlaut, tilde) with their state records and terminators.
const std::vector<uint8_t>& us_keyboard_uchr();

// UCKeyTranslate over any 'uchr' data (the one above or another): key-to-character tables chosen by the modifier
// byte, dead-key states, terminators, kUCKeyTranslateNoDeadKeysBit, key actions down / up / auto-key / display.
// Returns noErr (0) or paramErr (-50) for a layout that is not 'uchr' data.
int32_t uc_key_translate(const void* layout, uint16_t key_code, uint16_t key_action, uint32_t modifier_key_state,
                         uint32_t keyboard_type, uint32_t options, uint32_t* dead_key_state, unsigned long max_length,
                         unsigned long* actual_length, uint16_t* chars);

}  // namespace machlator::frameworks
