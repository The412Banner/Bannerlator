#pragma once

// The order of AppKit's responder chain and the choice of the method that takes typed text. No Objective-C here: tested on
// the PC (tests/test_frameworks/responder_logic_test.cpp).

namespace machlator::frameworks::responder {

// Where an event goes on from `r`, which does not take it. `links` answers (nullptr: none):
//   explicit_next(r)    what the game set with -setNextResponder:
//   controller_of(r)    the view controller whose view `r` is
//   view_of(r)          the view of the view controller `r`
//   window_of(r)        the window whose content view `r` is
// On a Mac a view hands what it does not take to its view controller, and the controller to what the view would have gone
// on to without it. Path of Exile takes its mouse in the controller alone (0.3.93: "no view that implements it").
template <class Links>
void* next(void* r, const Links& links) {
    if (!r) return nullptr;
    if (void* n = links.explicit_next(r)) return n;
    if (void* c = links.controller_of(r); c && c != r) return c;
    if (void* v = links.view_of(r); v && v != r) return links.window_of(v);
    return links.window_of(r);
}

// The first object from `r` on that takes the event, nullptr when none does.
template <class Links, class Takes>
void* find(void* r, const Links& links, const Takes& takes) {
    for (int depth = 0; r && depth < 8; ++depth) {
        if (takes(r)) return r;
        r = next(r, links);
    }
    return nullptr;
}

// The method that gets typed text. A view that is a text input client gets it with a range. Any other responder has no input
// context: -interpretKeyEvents: sends it the older -insertText:, and the one with the range only when that is all there is
// (Path of Exile's controller has both, the one with the range empty).
inline const char* text_method(bool is_view, bool has_with_range, bool has_plain) {
    if (has_with_range && (is_view || !has_plain)) return "insertText:replacementRange:";
    return has_plain ? "insertText:" : nullptr;
}

}  // namespace machlator::frameworks::responder
