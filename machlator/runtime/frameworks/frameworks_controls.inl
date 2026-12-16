// Part of frameworks_core.cpp (after frameworks_foundation_more.inl, in namespace machlator::frameworks): AppKit's
// controls (NSControl and its text fields, buttons, pop-up buttons, combo boxes and sliders; progress bars, boxes, scroll and
// text views), fonts, colours, attributed text, layout anchors, views read from nibs in the NIBArchive format, and the
// windows such views make, shown by the launcher as forms the player can use (set_ui_form_sink). Also NSTask's ditto,
// opening another app, and a few names of AVFoundation, ImageIO and libSystem.
//
// Found with two programs that open an AppKit window before their game (the launcher of a native Fallout: New Vegas port
// and the standalone Path of Exile's updater, 0.3.98 logs); nothing here is theirs alone.
//
// What a view is lives in side tables, never in the object: a game's view class lays its own fields out right after
// NSView's, which is kept at the size of a bare object. The views of the game's picture keep the screen as their frame,
// as before; a control, a view read from a nib and a view put into one of them keep the frame they are given.

namespace {

enum class UiKind : uint8_t {
    kView, kLabel, kField, kSecure, kButton, kCheck, kRadio, kPopup, kCombo, kSlider, kProgress, kBox, kTextView, kScroll,
    kClip, kImage,
};

struct UiState {
    UiKind kind = UiKind::kView;
    bool control = false;          // made by a class of ours: its references are dropped with it (ui_dtor)
    NSRect frame{0.0, 0.0, 0.0, 0.0};
    bool has_frame = false;
    bool own_frame = false;        // -frame / -bounds answer `frame`, not the screen
    bool flipped = false;
    bool hidden = false, enabled = true, editable = false, selectable = false, bezeled = false, bordered = false;
    bool draws_bg = false, continuous = false, ticks_only = false, indeterminate = false, animating = false;
    std::string text, placeholder, key_equivalent;
    double font_size = 13.0;
    bool bold = false;
    int64_t alignment = 4;         // NSTextAlignmentNatural
    double value = 0.0, min = 0.0, max = 1.0;
    int64_t ticks = 0, state = 0, tag = 0, box_type = 0, selected = -1, lines = 0;
    void* target = nullptr;        // not retained, as in AppKit
    objc::SEL action = nullptr;
    void* delegate = nullptr;      // not retained
    void* menu = nullptr;          // a pop-up button's NSMenu, retained
    std::vector<std::string> items;  // a combo box's values
    void* font = nullptr;          // retained
    void* color = nullptr;         // retained
    void* background = nullptr;    // retained
    void* image = nullptr;         // retained
    void* storage = nullptr;       // a text view's NSTextStorage, retained
    void* document = nullptr;      // a scroll view's clip view, a clip view's document view (both among its subviews)
    void* next_key = nullptr;
    void* parent = nullptr;
    std::vector<void*> children;   // retained
    int id = 0;                    // in the form, once it was in one
};

struct UiWindow {
    NSRect content_rect{0.0, 0.0, 0.0, 0.0};
    bool has_rect = false;
    void* content = nullptr;       // the content view (the window retains it)
    void* default_view = nullptr;  // the content view made here for a dialog window, retained (see -contentView)
    std::string title;
    void* initial_responder = nullptr;
};

std::mutex g_ui_mtx;
std::unordered_map<const void*, UiState> g_ui;                 // view -> what it is
std::unordered_map<int, const void*> g_ui_ids;                 // id in the form -> view (controls only stay valid)
std::unordered_map<const void*, UiWindow> g_ui_windows;        // window -> its content and title
std::unordered_map<const void*, const void*> g_ui_content_window;  // content view -> its window
std::vector<const void*> g_ui_shown;                           // windows on screen, the last shown last
int g_ui_next_id = 1;
std::atomic<bool> g_ui_has_controls{false};                    // a control was ever made: forms are looked for
std::atomic<UiFormSink> g_ui_form_sink{nullptr};
std::atomic<bool> g_ui_dirty{false};
std::string g_ui_last_form;                                     // main thread: what the sink was given last
std::mutex g_attr_mtx;                                          // the text of NSAttributedString objects
std::unordered_set<const void*> g_ui_watched;                   // objects whose entries go with them (ui_watch)
objc::ObjcClass* g_cls_ui_watch = nullptr;
char g_ui_watch_key = 0;
std::mutex g_open_cfg_mtx;
std::unordered_map<const void*, std::vector<std::string>> g_open_cfg_args;  // NSWorkspaceOpenConfiguration -> arguments

objc::ObjcClass* g_cls_nscontrol = nullptr;
objc::ObjcClass* g_cls_textfield = nullptr;
objc::ObjcClass* g_cls_securefield = nullptr;
objc::ObjcClass* g_cls_combobox = nullptr;
objc::ObjcClass* g_cls_nsbutton = nullptr;
objc::ObjcClass* g_cls_popup = nullptr;
objc::ObjcClass* g_cls_slider = nullptr;
objc::ObjcClass* g_cls_progress = nullptr;
objc::ObjcClass* g_cls_box = nullptr;
objc::ObjcClass* g_cls_scrollview = nullptr;
objc::ObjcClass* g_cls_clipview = nullptr;
objc::ObjcClass* g_cls_textview = nullptr;
objc::ObjcClass* g_cls_imageview = nullptr;
objc::ObjcClass* g_cls_nsfont = nullptr;
objc::ObjcClass* g_cls_nscolor = nullptr;
objc::ObjcClass* g_cls_attr = nullptr;
objc::ObjcClass* g_cls_mattr = nullptr;
objc::ObjcClass* g_cls_textstorage = nullptr;
objc::ObjcClass* g_cls_constraint = nullptr;
objc::ObjcClass* g_cls_running_app = nullptr;

// The methods these wrap, as they were before (frameworks_core.cpp, frameworks_app_extra.inl).
void* g_old_view_init_frame = nullptr;
void* g_old_view_frame = nullptr;
void* g_old_view_bounds = nullptr;
void* g_old_view_set_frame = nullptr;
void* g_old_view_window = nullptr;
void* g_old_win_init = nullptr;
void* g_old_win_init_screen = nullptr;
void* g_old_win_content_view = nullptr;
void* g_old_win_set_content_view = nullptr;
void* g_old_win_make_key_front = nullptr;
void* g_old_win_order_front = nullptr;
void* g_old_win_order_front_regardless = nullptr;
void* g_old_win_set_visible = nullptr;
void* g_old_win_close = nullptr;
void* g_old_win_order_out = nullptr;
void* g_old_vc_load_view = nullptr;
void* g_old_task_launch = nullptr;
void* g_old_task_launch_error = nullptr;

template <typename R = void, typename... A>
R call_imp(void* imp, const void* self, const char* sel, A... args) {
    return reinterpret_cast<R (*)(const void*, objc::SEL, A...)>(imp)(self, objc::register_selector(sel), args...);
}

void ui_dirty();

UiKind kind_of_class(const objc::ObjcClass* c) {
    for (; c; c = c->superclass) {
        if (c == g_cls_securefield) return UiKind::kSecure;
        if (c == g_cls_combobox) return UiKind::kCombo;
        if (c == g_cls_textfield) return UiKind::kField;
        if (c == g_cls_popup) return UiKind::kPopup;
        if (c == g_cls_nsbutton) return UiKind::kButton;
        if (c == g_cls_slider) return UiKind::kSlider;
        if (c == g_cls_progress) return UiKind::kProgress;
        if (c == g_cls_box) return UiKind::kBox;
        if (c == g_cls_textview) return UiKind::kTextView;
        if (c == g_cls_scrollview) return UiKind::kScroll;
        if (c == g_cls_clipview) return UiKind::kClip;
        if (c == g_cls_imageview) return UiKind::kImage;
    }
    return UiKind::kView;
}

struct AttrObj : objc::ObjcObject {
    std::string text;
    const void* owner = nullptr;  // the text view this is the storage of (not retained); under g_ui_mtx
};
std::string attr_text(const void* a) {
    if (!a) return {};
    if (cf_is_string(a)) return cf_string_utf8(a);
    if (!class_is_kind(objc::object_class(a), g_cls_attr)) return cf_string_utf8(fw_msg(a, "string"));
    std::lock_guard lock(g_attr_mtx);
    return static_cast<const AttrObj*>(a)->text;
}

// What is known of `o` (a view or a window) goes with it: called just before its memory is freed.
void ui_forget(const void* o) {
    std::vector<void*> drop;
    bool was_shown = false;
    {
        std::lock_guard lock(g_ui_mtx);
        g_ui_watched.erase(o);
        if (const auto it = g_ui.find(o); it != g_ui.end()) {
            UiState& s = it->second;
            for (void* c : s.children) {
                drop.push_back(c);
                if (const auto ci = g_ui.find(c); ci != g_ui.end() && ci->second.parent == o) ci->second.parent = nullptr;
            }
            if (s.parent) {
                if (const auto pi = g_ui.find(s.parent); pi != g_ui.end()) {
                    auto& list = pi->second.children;
                    list.erase(std::remove(list.begin(), list.end(), o), list.end());
                    if (pi->second.document == o) pi->second.document = nullptr;
                }
            }
            if (s.storage) static_cast<AttrObj*>(s.storage)->owner = nullptr;
            for (void* p : {s.menu, s.font, s.color, s.background, s.image, s.storage}) {
                if (p) drop.push_back(p);
            }
            if (s.id) g_ui_ids.erase(s.id);
            g_ui.erase(it);
        }
        if (const auto w = g_ui_windows.find(o); w != g_ui_windows.end()) {
            if (w->second.content) g_ui_content_window.erase(w->second.content);
            if (w->second.default_view) drop.push_back(w->second.default_view);
            g_ui_windows.erase(w);
        }
        if (const auto c = g_ui_content_window.find(o); c != g_ui_content_window.end()) {
            if (const auto w = g_ui_windows.find(c->second); w != g_ui_windows.end() && w->second.content == o) w->second.content = nullptr;
            g_ui_content_window.erase(c);
        }
        if (const auto at = std::find(g_ui_shown.begin(), g_ui_shown.end(), o); at != g_ui_shown.end()) {
            g_ui_shown.erase(at);
            was_shown = true;
        }
    }
    {
        std::lock_guard lock(g_open_cfg_mtx);
        g_open_cfg_args.erase(o);
    }
    for (void* p : drop) release_any(p);
    if (was_shown) ui_dirty();
}
// Held by an object as its associated object: released, and so destroyed, as that object's memory goes.
struct UiWatchObj : objc::ObjcObject {
    const void* target = nullptr;
    ~UiWatchObj() {
        if (target) ui_forget(target);
    }
};
// The side tables' entries of `o` go with it. A game's view class has its own -dealloc or none, and an object has one
// destructor at most (the one of its C++ part): an associated object is the one way in that changes neither.
void ui_watch(const void* o) {
    if (!o || !g_cls_ui_watch) return;
    {
        std::lock_guard lock(g_ui_mtx);
        if (!g_ui_watched.insert(o).second) return;
    }
    auto* w = objc::make_object<UiWatchObj>(g_cls_ui_watch);
    w->target = o;
    objc::set_associated_object(const_cast<void*>(o), &g_ui_watch_key, w, 1 /* OBJC_ASSOCIATION_RETAIN_NONATOMIC */);
    objc::release_object(w);
}

// A control of ours: its kind's defaults.
void ui_take(objc::ObjcObject* self, UiKind kind) {
    if (!self) return;
    {
        std::lock_guard lock(g_ui_mtx);
        UiState& s = g_ui[self];
        if (s.control) return;
        s.control = true;
        s.kind = kind;
        s.own_frame = true;
        switch (kind) {
            case UiKind::kField:
            case UiKind::kSecure:
            case UiKind::kCombo:
                s.editable = s.selectable = s.bezeled = s.draws_bg = true;
                break;
            case UiKind::kSlider:
                s.continuous = true;
                break;
            case UiKind::kProgress:
                s.max = 100.0;
                s.indeterminate = true;
                break;
            case UiKind::kTextView:
                s.editable = s.selectable = true;
                s.flipped = true;
                break;
            case UiKind::kClip:
                s.flipped = true;
                break;
            default:
                break;
        }
    }
    ui_watch(self);
    g_ui_has_controls.store(true, std::memory_order_relaxed);
}

// Reads (or writes) the state of `v` under the lock; `fallback` when nothing is known of it.
template <typename F, typename R>
R ui_read(const void* v, R fallback, F f) {
    std::lock_guard lock(g_ui_mtx);
    const auto it = g_ui.find(v);
    return it == g_ui.end() ? fallback : f(it->second);
}
template <typename F>
void ui_write(const void* v, F f, bool dirty = true) {
    if (!v) return;
    bool fresh = false;
    {
        std::lock_guard lock(g_ui_mtx);
        const auto [it, made] = g_ui.try_emplace(v);
        fresh = made;
        f(it->second);
    }
    if (fresh) ui_watch(v);
    if (dirty) ui_dirty();
}
bool ui_snapshot(const void* v, UiState* out) {
    std::lock_guard lock(g_ui_mtx);
    const auto it = g_ui.find(v);
    if (it == g_ui.end()) return false;
    *out = it->second;
    return true;
}
int ui_id(const void* v) {
    std::lock_guard lock(g_ui_mtx);
    UiState& s = g_ui[v];
    if (!s.id) {
        s.id = g_ui_next_id++;
        g_ui_ids[s.id] = v;
    }
    return s.id;
}
// Swaps a retained reference kept in the state.
void ui_keep(const void* v, void* UiState::*field, void* obj) {
    retain_any(obj);
    void* old = nullptr;
    bool fresh = false;
    {
        std::lock_guard lock(g_ui_mtx);
        const auto [it, made] = g_ui.try_emplace(v);
        fresh = made;
        old = std::exchange(it->second.*field, obj);
    }
    if (fresh) ui_watch(v);
    release_any(old);
    ui_dirty();
}

std::string number_text(double v) {
    char b[64];
    if (std::fabs(v) < 1e15 && v == std::floor(v)) std::snprintf(b, sizeof(b), "%lld", static_cast<long long>(v));
    else std::snprintf(b, sizeof(b), "%g", v);
    return b;
}
bool is_text_kind(UiKind k) {
    return k == UiKind::kLabel || k == UiKind::kField || k == UiKind::kSecure || k == UiKind::kCombo || k == UiKind::kTextView;
}
bool is_state_kind(UiKind k) { return k == UiKind::kButton || k == UiKind::kCheck || k == UiKind::kRadio; }

// The control's value as a number, as NSControl's -doubleValue gives it.
double ui_number(const UiState& s) {
    if (s.kind == UiKind::kSlider || s.kind == UiKind::kProgress) return s.value;
    if (is_state_kind(s.kind)) return static_cast<double>(s.state);
    if (s.kind == UiKind::kPopup) return static_cast<double>(s.selected);
    return std::strtod(s.text.c_str(), nullptr);
}
void ui_set_number(UiState& s, double v) {
    if (s.kind == UiKind::kSlider) {
        s.value = std::clamp(v, std::min(s.min, s.max), std::max(s.min, s.max));
    } else if (s.kind == UiKind::kProgress) {
        s.value = v;
    } else if (is_state_kind(s.kind)) {
        s.state = v != 0.0 ? (v < 0.0 ? -1 : 1) : 0;
    } else if (s.kind == UiKind::kPopup) {
        s.selected = static_cast<int64_t>(v);
    } else {
        s.text = number_text(v);
    }
}

// =====================================================================================================================
// Text: RTF and HTML to plain text (what a text view shows here)
// =====================================================================================================================
uint32_t cp1252(uint8_t b) {
    static const uint16_t k80[32] = {0x20AC, 0x81, 0x201A, 0x192, 0x201E, 0x2026, 0x2020, 0x2021, 0x2C6, 0x2030, 0x160,
                                     0x2039, 0x152, 0x8D, 0x17D, 0x8F, 0x90, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022,
                                     0x2013, 0x2014, 0x2DC, 0x2122, 0x161, 0x203A, 0x153, 0x9D, 0x17E, 0x178};
    return b >= 0x80 && b < 0xA0 ? k80[b - 0x80] : b;
}
int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
std::string rtf_to_text(const std::string& rtf) {
    std::string out;
    struct Group {
        bool skip;
        int uc;
    };
    std::vector<Group> groups{{false, 1}};
    int fallback = 0;  // characters after \uN that stand in for it
    static const std::unordered_set<std::string> kSkipped = {
        "fonttbl", "colortbl", "expandedcolortbl", "stylesheet", "info", "pict", "header", "footer", "headerl", "headerr",
        "footerl", "footerr", "listtable", "listoverridetable", "generator", "themedata", "datastore", "latentstyles",
        "xmlnstbl", "rsidtbl", "object", "fldinst", "filetbl", "revtbl", "pgdsctbl", "colorschememapping"};
    for (size_t i = 0; i < rtf.size();) {
        const char c = rtf[i];
        const bool skip = groups.back().skip;
        if (c == '{') {
            groups.push_back(groups.back());
            ++i;
            continue;
        }
        if (c == '}') {
            if (groups.size() > 1) groups.pop_back();
            ++i;
            continue;
        }
        if (c == '\r' || c == '\n') {
            ++i;
            continue;
        }
        if (c != '\\') {
            if (fallback > 0) --fallback;
            else if (!skip) append_utf8(out, cp1252(static_cast<uint8_t>(c)));
            ++i;
            continue;
        }
        if (++i >= rtf.size()) break;
        const char n = rtf[i];
        if (n == '\\' || n == '{' || n == '}') {
            if (fallback > 0) --fallback;
            else if (!skip) out += n;
            ++i;
            continue;
        }
        if (n == '*') {
            groups.back().skip = true;
            ++i;
            continue;
        }
        if (n == '\'') {
            const int hi = i + 1 < rtf.size() ? hex_digit(rtf[i + 1]) : -1;
            const int lo = i + 2 < rtf.size() ? hex_digit(rtf[i + 2]) : -1;
            i += 3;
            if (hi < 0 || lo < 0) continue;
            if (fallback > 0) --fallback;
            else if (!skip) append_utf8(out, cp1252(static_cast<uint8_t>(hi * 16 + lo)));
            continue;
        }
        if (n == '\r' || n == '\n') {
            if (!skip) out += '\n';
            ++i;
            continue;
        }
        if (!std::isalpha(static_cast<unsigned char>(n))) {
            if (n == '~' && !skip) out += "\xC2\xA0";
            if (n == '_' && !skip) out += '-';
            ++i;
            continue;
        }
        const size_t at = i;
        while (i < rtf.size() && std::isalpha(static_cast<unsigned char>(rtf[i]))) ++i;
        const std::string word = rtf.substr(at, i - at);
        bool has_number = false, negative = false;
        long number = 0;
        if (i < rtf.size() && rtf[i] == '-') {
            negative = true;
            ++i;
        }
        while (i < rtf.size() && std::isdigit(static_cast<unsigned char>(rtf[i]))) {
            number = number * 10 + (rtf[i] - '0');
            has_number = true;
            ++i;
        }
        if (negative) number = -number;
        if (i < rtf.size() && rtf[i] == ' ') ++i;
        if (kSkipped.count(word)) {
            groups.back().skip = true;
        } else if (word == "uc" && has_number) {
            groups.back().uc = static_cast<int>(number);
        } else if (skip) {
        } else if (word == "par" || word == "line" || word == "sect" || word == "page" || word == "row") {
            out += '\n';
        } else if (word == "tab" || word == "cell") {
            out += '\t';
        } else if (word == "u" && has_number) {
            append_utf8(out, static_cast<uint32_t>(number < 0 ? number + 65536 : number));
            fallback = groups.back().uc;
        } else if (word == "emdash") {
            out += "\xE2\x80\x94";
        } else if (word == "endash") {
            out += "\xE2\x80\x93";
        } else if (word == "bullet") {
            out += "\xE2\x80\xA2";
        } else if (word == "lquote" || word == "rquote") {
            out += word == "lquote" ? "\xE2\x80\x98" : "\xE2\x80\x99";
        } else if (word == "ldblquote" || word == "rdblquote") {
            out += word == "ldblquote" ? "\xE2\x80\x9C" : "\xE2\x80\x9D";
        }
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) out.pop_back();
    return out;
}
std::string html_to_text(const std::string& html) {
    std::string out;
    for (size_t i = 0; i < html.size();) {
        if (html[i] == '<') {
            const size_t end = html.find('>', i);
            if (end == std::string::npos) break;
            std::string tag = html.substr(i + 1, end - i - 1);
            for (char& c : tag) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (tag.rfind("br", 0) == 0 || tag == "/p" || tag == "/div" || tag == "/li" || tag.rfind("/h", 0) == 0) out += '\n';
            if (tag.rfind("li", 0) == 0) out += "\xE2\x80\xA2 ";
            if (tag.rfind("script", 0) == 0 || tag.rfind("style", 0) == 0) {
                const size_t close = html.find("</" + tag.substr(0, tag.find_first_of(" \t")), end);
                i = close == std::string::npos ? html.size() : close;
                continue;
            }
            i = end + 1;
            continue;
        }
        if (html[i] == '&') {
            const size_t end = html.find(';', i);
            if (end != std::string::npos && end - i < 10) {
                const std::string e = html.substr(i + 1, end - i - 1);
                if (e == "amp") out += '&';
                else if (e == "lt") out += '<';
                else if (e == "gt") out += '>';
                else if (e == "quot") out += '"';
                else if (e == "apos" || e == "#39") out += '\'';
                else if (e == "nbsp") out += "\xC2\xA0";
                else if (e.size() > 1 && e[0] == '#') append_utf8(out, static_cast<uint32_t>(e[1] == 'x' ? std::strtoul(e.c_str() + 2, nullptr, 16) : std::strtoul(e.c_str() + 1, nullptr, 10)));
                i = end + 1;
                continue;
            }
        }
        if (html[i] != '\r') out += html[i];
        ++i;
    }
    return out;
}
// The text of an NSData of RTF, HTML or plain text.
std::string document_text(const void* data) {
    std::string bytes;
    if (cf_kind_of(data) == CfKind::kData) {
        const auto* d = static_cast<const CFDataObj*>(data);
        bytes.assign(d->bytes.begin(), d->bytes.end());
    } else if (cf_is_string(data)) {
        bytes = cf_string_utf8(data);
    }
    if (bytes.rfind("{\\rtf", 0) == 0) return rtf_to_text(bytes);
    const size_t lt = bytes.find('<');
    if (lt != std::string::npos && lt < 64) return html_to_text(bytes);
    return bytes;
}

// =====================================================================================================================
// Fonts and colours
// =====================================================================================================================
struct FontObj : objc::ObjcObject {
    double size = 13.0;
    bool bold = false;
    bool fixed = false;
    std::string name;
};
struct ColorObj : objc::ObjcObject {
    double r = 0.0, g = 0.0, b = 0.0, a = 1.0;
    std::string name;  // a named system colour, "" for one made from components
};
void* new_font(objc::ObjcClass* c, double size, bool bold, bool fixed, std::string name) {
    auto* f = objc::make_object<FontObj>(c ? c : g_cls_nsfont);
    f->size = size > 0.0 ? size : 13.0;
    f->bold = bold;
    f->fixed = fixed;
    f->name = name.empty() ? (bold ? std::string(".AppleSystemUIFontBold") : std::string(".AppleSystemUIFont")) : std::move(name);
    return objc::autorelease_object(f);
}
void* new_color(objc::ObjcClass* c, double r, double g, double b, double a, const char* name = "") {
    auto* o = objc::make_object<ColorObj>(c ? c : g_cls_nscolor);
    o->r = std::clamp(r, 0.0, 1.0);
    o->g = std::clamp(g, 0.0, 1.0);
    o->b = std::clamp(b, 0.0, 1.0);
    o->a = std::clamp(a, 0.0, 1.0);
    o->name = name;
    return objc::autorelease_object(o);
}
bool is_font(const void* f) { return f && class_is_kind(objc::object_class(f), g_cls_nsfont); }
bool is_color(const void* c) { return c && class_is_kind(objc::object_class(c), g_cls_nscolor); }

// =====================================================================================================================
// Views: frames, subviews, windows
// =====================================================================================================================
void ui_store_frame(const void* v, NSRect r) {
    ui_write(v, [r](UiState& s) {
        s.frame = r;
        s.has_frame = true;
    }, false);
}
bool ui_own_frame(const void* v, NSRect* out) {
    std::lock_guard lock(g_ui_mtx);
    const auto it = g_ui.find(v);
    if (it == g_ui.end() || !it->second.own_frame || !it->second.has_frame) return false;
    *out = it->second.frame;
    return true;
}
// A subview and all below it keep their own frames from now on.
void ui_mark_own(const void* v) {
    std::vector<const void*> todo{v};
    std::lock_guard lock(g_ui_mtx);
    while (!todo.empty()) {
        const void* x = todo.back();
        todo.pop_back();
        UiState& s = g_ui[x];
        if (s.own_frame && x != v) continue;
        s.own_frame = true;
        for (void* c : s.children) todo.push_back(c);
    }
}
bool is_metal_view(const void* v) {
    return v && (class_is_kind(objc::object_class(v), g_cls_mtkview) || overrides(v, g_cls_nsview, "makeBackingLayer"));
}

void ui_remove_from_parent(void* child) {
    bool removed = false;
    {
        std::lock_guard lock(g_ui_mtx);
        const auto it = g_ui.find(child);
        if (it == g_ui.end() || !it->second.parent) return;
        const auto pit = g_ui.find(it->second.parent);
        if (pit != g_ui.end()) {
            auto& list = pit->second.children;
            const auto at = std::find(list.begin(), list.end(), child);
            if (at != list.end()) {
                list.erase(at);
                removed = true;
            }
            if (pit->second.document == child) pit->second.document = nullptr;
        }
        it->second.parent = nullptr;
    }
    if (removed) release_any(child);
    ui_dirty();
}
// -addSubview:positioned:relativeTo: (NSWindowAbove = 1, NSWindowBelow = -1).
void ui_add_subview(void* parent, void* child, int64_t place, void* relative) {
    if (!parent || !child || parent == child) return;
    retain_any(child);
    ui_remove_from_parent(child);
    bool own = false;
    {
        std::lock_guard lock(g_ui_mtx);
        UiState& p = g_ui[parent];
        auto& list = p.children;
        auto at = list.end();
        if (relative) {
            const auto r = std::find(list.begin(), list.end(), relative);
            if (r != list.end()) at = place < 0 ? r : r + 1;
        } else if (place < 0) {
            at = list.begin();
        }
        list.insert(at, child);
        g_ui[child].parent = parent;
        own = p.own_frame;
    }
    ui_watch(parent);
    ui_watch(child);
    if (own && !is_metal_view(child)) ui_mark_own(child);
    // A Metal view put into the window's content view covers it: the mouse is over the view, not what is under it.
    if (class_is_kind(objc::object_class(child), g_cls_mtkview)) {
        void* expected = parent;
        g_event_view.compare_exchange_strong(expected, child, std::memory_order_acq_rel);
    }
    ui_dirty();
}
// The window a view is in: the one whose content view is it or above it.
void* ui_window_of(const void* v) {
    std::lock_guard lock(g_ui_mtx);
    for (int depth = 0; v && depth < 64; ++depth) {
        if (const auto w = g_ui_content_window.find(v); w != g_ui_content_window.end()) return const_cast<void*>(w->second);
        const auto it = g_ui.find(v);
        if (it == g_ui.end()) return nullptr;
        v = it->second.parent;
    }
    return nullptr;
}

void ui_window_shown(const void* w) {
    if (!w) return;
    ui_watch(w);
    {
        std::lock_guard lock(g_ui_mtx);
        g_ui_shown.erase(std::remove(g_ui_shown.begin(), g_ui_shown.end(), w), g_ui_shown.end());
        g_ui_shown.push_back(w);
    }
    ui_dirty();
}
void ui_window_hidden(const void* w) {
    {
        std::lock_guard lock(g_ui_mtx);
        g_ui_shown.erase(std::remove(g_ui_shown.begin(), g_ui_shown.end(), w), g_ui_shown.end());
    }
    ui_dirty();
}

// =====================================================================================================================
// The form: the window the player sees, as JSON for the launcher
// =====================================================================================================================
// A JSON string that JNI's NewStringUTF takes as it is: characters past U+FFFF are written as \u escapes (that call
// reads modified UTF-8, where they are not four bytes), and bytes that are no UTF-8 become '?'.
void json_text(std::string& out, const std::string& s) {
    out += '"';
    const auto escape = [&out](uint32_t u) {
        char b[8];
        std::snprintf(b, sizeof(b), "\\u%04x", static_cast<unsigned>(u));
        out += b;
    };
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            switch (c) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\n': out += "\\n"; break;
                case '\r': break;
                case '\t': out += "\\t"; break;
                default:
                    if (c < 0x20 || c == 0x7F) escape(c);
                    else out += static_cast<char>(c);
            }
            ++i;
            continue;
        }
        const int len = c >= 0xF0 && c < 0xF5 ? 4 : c >= 0xE0 ? 3 : c >= 0xC2 && c < 0xE0 ? 2 : 0;
        bool good = len > 0 && i + static_cast<size_t>(len) <= s.size();
        uint32_t cp = len == 4 ? c & 0x07u : len == 3 ? c & 0x0Fu : c & 0x1Fu;
        for (int k = 1; good && k < len; ++k) {
            const unsigned char cc = static_cast<unsigned char>(s[i + static_cast<size_t>(k)]);
            good = (cc & 0xC0) == 0x80;
            cp = (cp << 6) | (cc & 0x3Fu);
        }
        if (good && ((len == 3 && (cp < 0x800 || (cp >= 0xD800 && cp < 0xE000))) || (len == 4 && (cp < 0x10000 || cp > 0x10FFFF)))) good = false;
        if (!good) {
            out += '?';
            ++i;
            continue;
        }
        if (cp >= 0x10000) {
            escape(0xD800 + ((cp - 0x10000) >> 10));
            escape(0xDC00 + ((cp - 0x10000) & 0x3FF));
        } else {
            out.append(s, i, static_cast<size_t>(len));
        }
        i += static_cast<size_t>(len);
    }
    out += '"';
}
void json_num(std::string& out, const char* key, double v) {
    char b[64];
    std::snprintf(b, sizeof(b), ",\"%s\":%.3f", key, std::isfinite(v) ? v : 0.0);
    out += b;
}
void json_int(std::string& out, const char* key, int64_t v) {
    char b[64];
    std::snprintf(b, sizeof(b), ",\"%s\":%lld", key, static_cast<long long>(v));
    out += b;
}

struct FormScan {
    std::string items;
    int count = 0;
    bool interactive = false;
    bool metal = false;
    int labels = 0;
    std::string brief;  // for the log: each item's kind and what it shows (never what is typed into a field)
};

// One item of FormScan::brief: `what` is its kind and state; `text` (cut short) what it shows.
void form_brief(FormScan& f, const UiState& s, const std::string& what, const std::string& text = {}) {
    if (f.brief.size() > 600) return;
    f.brief += f.brief.empty() ? "" : " | ";
    f.brief += what;
    if (!text.empty()) {
        size_t cut = std::min<size_t>(text.size(), 40);
        while (cut > 0 && cut < text.size() && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut;  // whole letters
        std::string t = text.substr(0, cut);
        for (char& c : t) if (c == '\n' || c == '\r' || c == '\t') c = ' ';
        f.brief += " '" + t + (cut < text.size() ? "...'" : "'");
    }
    if (!s.enabled) f.brief += " (off)";
}

// The titles of a pop-up button's menu (main thread: the menu's own methods).
std::vector<std::string> menu_titles(void* menu) {
    std::vector<std::string> out;
    const int64_t n = menu ? fw_msg<int64_t>(menu, "numberOfItems") : 0;
    for (int64_t i = 0; i < n && i < 512; ++i) {
        void* item = fw_msg(menu, "itemAtIndex:", i);
        out.push_back(item ? cf_string_utf8(fw_msg(item, "title")) : std::string());
    }
    return out;
}

void form_item(FormScan& f, const void* v, const UiState& s, const char* kind, double x, double y, double w, double h) {
    if (!f.items.empty()) f.items += ',';
    f.items += "{\"id\":" + std::to_string(ui_id(v)) + ",\"k\":";
    json_text(f.items, kind);
    json_num(f.items, "x", x);
    json_num(f.items, "y", y);
    json_num(f.items, "w", w);
    json_num(f.items, "h", h);
    json_int(f.items, "en", s.enabled ? 1 : 0);
    if (s.font_size != 13.0) json_num(f.items, "fs", s.font_size);
    if (s.bold) json_int(f.items, "b", 1);
    if (s.alignment == 1 || s.alignment == 2) json_int(f.items, "al", s.alignment);
    ++f.count;
}

// `v` at (x, y) from the form's top left; `size`: its size when it is the form's content view (its frame may be the screen).
void form_walk(FormScan& f, const void* v, double x, double y, int depth, const NSSize* size = nullptr) {
    UiState s;
    if (depth > 32 || !ui_snapshot(v, &s) || s.hidden) return;
    if (is_metal_view(v)) {
        f.metal = true;
        return;
    }
    const double w = size ? size->w : s.has_frame ? s.frame.w : 0.0;
    const double h = size ? size->h : s.has_frame ? s.frame.h : 0.0;
    const auto text_item = [&](const std::string& text, bool editable) {
        form_item(f, v, s, "text", x, y, w, h);
        f.items += ",\"t\":";
        json_text(f.items, text);
        json_int(f.items, "ed", editable ? 1 : 0);
        f.items += '}';
        form_brief(f, s, "text of " + std::to_string(text.size()) + " bytes", editable ? std::string() : text);
    };
    switch (s.kind) {
        case UiKind::kLabel:
        case UiKind::kField:
        case UiKind::kSecure:
            if (s.kind == UiKind::kField && !s.editable) {
                if (s.text.empty()) return;
                form_item(f, v, s, "label", x, y, w, h);
                ++f.labels;
                form_brief(f, s, "label", s.text);
            } else if (s.kind == UiKind::kLabel) {
                if (s.text.empty()) return;
                form_item(f, v, s, "label", x, y, w, h);
                ++f.labels;
                form_brief(f, s, "label", s.text);
            } else {
                form_item(f, v, s, s.kind == UiKind::kSecure ? "secure" : "field", x, y, w, h);
                f.interactive = true;
                form_brief(f, s, std::string(s.kind == UiKind::kSecure ? "password field" : "field") +
                                     (s.text.empty() ? ", empty" : ", filled"));
            }
            if (s.kind != UiKind::kSecure) {  // what is typed into a password field stays on the launcher's side
                f.items += ",\"t\":";
                json_text(f.items, s.text);
            }
            if (!s.placeholder.empty()) {
                f.items += ",\"ph\":";
                json_text(f.items, s.placeholder);
            }
            f.items += '}';
            return;
        case UiKind::kButton:
        case UiKind::kCheck:
        case UiKind::kRadio:
            form_item(f, v, s, s.kind == UiKind::kCheck ? "check" : s.kind == UiKind::kRadio ? "radio" : "button", x, y, w, h);
            f.items += ",\"t\":";
            json_text(f.items, s.text);
            json_int(f.items, "s", s.state);
            if (s.key_equivalent == "\r") json_int(f.items, "def", 1);
            f.items += '}';
            f.interactive = true;
            form_brief(f, s, s.kind == UiKind::kCheck ? (s.state ? "check on" : "check off")
                             : s.kind == UiKind::kRadio ? (s.state ? "radio on" : "radio off") : "button", s.text);
            return;
        case UiKind::kPopup:
        case UiKind::kCombo: {
            const std::vector<std::string> items = s.kind == UiKind::kPopup ? menu_titles(s.menu) : s.items;
            form_item(f, v, s, s.kind == UiKind::kPopup ? "popup" : "combo", x, y, w, h);
            f.items += ",\"items\":[";
            for (size_t i = 0; i < items.size(); ++i) {
                if (i) f.items += ',';
                json_text(f.items, items[i]);
            }
            f.items += ']';
            json_int(f.items, "sel", s.selected);
            if (s.kind == UiKind::kCombo) {
                f.items += ",\"t\":";
                json_text(f.items, s.text);
            }
            f.items += '}';
            f.interactive = true;
            form_brief(f, s, std::string(s.kind == UiKind::kPopup ? "list" : "combo") + " of " + std::to_string(items.size()) +
                                 ", #" + std::to_string(s.selected),
                       s.selected >= 0 && static_cast<size_t>(s.selected) < items.size() ? items[static_cast<size_t>(s.selected)]
                                                                                       : std::string());
            return;
        }
        case UiKind::kSlider:
            form_item(f, v, s, "slider", x, y, w, h);
            json_num(f.items, "v", s.value);
            json_num(f.items, "min", s.min);
            json_num(f.items, "max", s.max);
            json_int(f.items, "ticks", s.ticks);
            json_int(f.items, "tonly", s.ticks_only ? 1 : 0);
            f.items += '}';
            f.interactive = true;
            form_brief(f, s, "slider at " + number_text(s.value));
            return;
        case UiKind::kProgress:
            form_item(f, v, s, "progress", x, y, w, h);
            json_num(f.items, "v", s.value);
            json_num(f.items, "min", s.min);
            json_num(f.items, "max", s.max);
            json_int(f.items, "ind", s.indeterminate ? 1 : 0);
            f.items += '}';
            {
                char b[96];
                if (s.indeterminate) std::snprintf(b, sizeof(b), "bar, running");
                else std::snprintf(b, sizeof(b), "bar %.0f of %.0f..%.0f", s.value, s.min, s.max);
                form_brief(f, s, b);
            }
            return;
        case UiKind::kTextView: {
            std::string text;
            {
                std::lock_guard lock(g_attr_mtx);
                if (s.storage) text = static_cast<const AttrObj*>(s.storage)->text;
            }
            text_item(text, s.editable);
            return;
        }
        case UiKind::kScroll: {
            // A scroll view of a text view is the text; any other, what its document view holds.
            void* doc = s.document;
            UiState d;
            for (size_t i = 0; !doc && i < s.children.size(); ++i) {
                if (ui_snapshot(s.children[i], &d) && (d.kind == UiKind::kClip || d.kind == UiKind::kTextView)) doc = s.children[i];
            }
            if (doc && ui_snapshot(doc, &d) && d.kind == UiKind::kClip && !d.document) {
                for (void* c : d.children) {
                    UiState cs;
                    if (ui_snapshot(c, &cs) && !cs.hidden) {
                        d.document = c;
                        break;
                    }
                }
            }
            if (doc && d.kind == UiKind::kClip) doc = d.document;
            if (doc && ui_snapshot(doc, &d) && d.kind == UiKind::kTextView) {
                std::string text;
                {
                    std::lock_guard lock(g_attr_mtx);
                    if (d.storage) text = static_cast<const AttrObj*>(d.storage)->text;
                }
                text_item(text, d.editable);
                return;
            }
            if (doc) form_walk(f, doc, x, y, depth + 1);
            return;
        }
        case UiKind::kBox:
            if (s.box_type == 2) {  // NSBoxSeparator
                form_item(f, v, s, "sep", x, y, w, h);
                f.items += '}';
                return;
            }
            if (!s.text.empty()) {
                form_item(f, v, s, "label", x, y, w, std::min(h, 18.0));
                f.items += ",\"t\":";
                json_text(f.items, s.text);
                if (!s.bold) json_int(f.items, "b", 1);  // a box's title is bold (form_item wrote it already when set)
                f.items += '}';
                form_brief(f, s, "box", s.text);
            }
            break;
        case UiKind::kImage:
            return;
        default:
            break;
    }
    const bool flipped = fw_msg<bool>(v, "isFlipped");
    for (void* c : s.children) {
        UiState cs;
        if (!ui_snapshot(c, &cs)) continue;
        const NSRect r = cs.has_frame ? cs.frame : NSRect{0.0, 0.0, w, h};
        form_walk(f, c, x + r.x, flipped ? y + r.y : y + (h - r.y - r.h), depth + 1);
    }
}

// The form to show: the content of the window shown last, when it has controls and no picture of the game.
std::string build_form(std::string* summary) {
    const void* window = nullptr;
    const void* content = nullptr;
    UiWindow ws;
    {
        std::lock_guard lock(g_ui_mtx);
        for (auto it = g_ui_shown.rbegin(); it != g_ui_shown.rend(); ++it) {
            const auto w = g_ui_windows.find(*it);
            if (w == g_ui_windows.end() || !w->second.content) continue;
            window = *it;
            content = w->second.content;
            ws = w->second;
            break;
        }
    }
    if (!content) return {};
    NSRect r{0.0, 0.0, view_w(), view_h()};
    if (!ui_own_frame(content, &r) && ws.has_rect) r = ws.content_rect;
    FormScan f;
    const NSSize size{r.w, r.h};
    form_walk(f, content, 0.0, 0.0, 0, &size);  // the content view is the form's (0, 0)
    if (f.metal || !f.interactive) return {};
    std::string out = "{\"title\":";
    json_text(out, ws.title);
    json_num(out, "w", r.w);
    json_num(out, "h", r.h);
    out += ",\"items\":[" + f.items + "]}";
    if (summary) {
        char b[160];
        std::snprintf(b, sizeof(b), "window %p '%s': %.0fx%.0f, %d items (%d labels)", window, ws.title.c_str(), r.w, r.h,
                      f.count, f.labels);
        *summary = std::string(b) + ": " + f.brief;
    }
    return out;
}

void send_form() {
    const UiFormSink sink = g_ui_form_sink.load(std::memory_order_acquire);
    if (!sink) return;
    std::string summary;
    const std::string form = build_form(&summary);
    if (form == g_ui_last_form) return;
    const bool was_shown = !g_ui_last_form.empty();
    g_ui_last_form = form;
    if (form.empty()) {
        if (was_shown) MLR_LOGI(kTag, "Form: none now (the game's picture, or no window with controls)");
    } else {
        static std::atomic<int> s_logs{0};
        if (!was_shown || s_logs.fetch_add(1, std::memory_order_relaxed) < 24) MLR_LOGI(kTag, "Form: %s", summary.c_str());
    }
    sink(form.c_str());
}

void ui_dirty() {
    if (!g_ui_has_controls.load(std::memory_order_relaxed) || !g_ui_form_sink.load(std::memory_order_relaxed)) return;
    if (g_ui_dirty.exchange(true, std::memory_order_acq_rel)) return;
    on_main_queue([] {
        g_ui_dirty.store(false, std::memory_order_release);
        send_form();
    });
}

// =====================================================================================================================
// Actions: what the player does in the form, sent the way AppKit sends it
// =====================================================================================================================
// The object that answers `action` for a control with no target: the views above it and their controllers, the window,
// its delegate and controllers, the application and its delegate.
void* ui_responder(const void* control, objc::SEL action) {
    std::vector<void*> chain;
    const void* v = control;
    for (int depth = 0; v && depth < 64; ++depth) {
        chain.push_back(const_cast<void*>(v));
        if (void* c = controller_of_view(const_cast<void*>(v))) chain.push_back(c);
        UiState s;
        if (!ui_snapshot(v, &s)) break;
        v = s.parent;
    }
    if (void* w = ui_window_of(control)) {
        chain.push_back(w);
        chain.push_back(fw_msg(w, "delegate"));
        chain.push_back(fw_msg(w, "windowController"));
        chain.push_back(fw_msg(w, "contentViewController"));
    }
    chain.push_back(g_shared_app);
    chain.push_back(g_app_delegate);
    for (void* r : chain) {
        if (r && fw_responds(r, action)) return r;
    }
    return nullptr;
}
void send_action(void* control) {
    UiState s;
    if (!ui_snapshot(control, &s) || !s.action) return;
    void* target = s.target ? s.target : ui_responder(control, s.action);
    if (!target || !fw_responds(target, s.action)) {
        MLR_LOGW(kTag, "-[%s sendAction:%s]: nothing answers it", objc_class_name(control), s.action);
        return;
    }
    MLR_LOGI(kTag, "Form: %s -> -[%s %s]", objc_class_name(control), objc_class_name(target), s.action);
    fw_msg<void>(target, s.action, control);
}
void notify_delegate(void* control, const char* sel, const char* name) {
    UiState s;
    if (!ui_snapshot(control, &s) || !s.delegate || !fw_responds(s.delegate, sel)) return;
    auto* n = make_notification(framework_string_constant(name), control, nullptr);
    fw_msg<void>(s.delegate, sel, n);
    objc::release_object(n);
}

constexpr int kUiClick = 1, kUiText = 2, kUiEnter = 3, kUiSelect = 4, kUiSlide = 5, kUiSlideEnd = 6;

void handle_form_event(int id, int kind, const std::string& text, double number) {
    void* v = nullptr;
    {
        std::lock_guard lock(g_ui_mtx);
        const auto it = g_ui_ids.find(id);
        if (it == g_ui_ids.end()) return;
        const auto s = g_ui.find(it->second);
        if (s == g_ui.end() || !s->second.control) return;  // only controls are dropped from these tables when they go
        v = const_cast<void*>(it->second);
        if (!objc::try_retain_object(static_cast<objc::ObjcObject*>(v))) return;
    }
    UiState s;
    ui_snapshot(v, &s);
    if (!s.enabled && kind != kUiText) {
        release_any(v);
        return;
    }
    switch (kind) {
        case kUiClick: {
            if (s.kind == UiKind::kCheck || s.kind == UiKind::kRadio) {
                const int64_t state = s.kind == UiKind::kRadio ? 1 : (number > 0.5 ? 1 : 0);
                ui_write(v, [state](UiState& x) { x.state = state; });
                if (s.kind == UiKind::kRadio && s.parent) {
                    UiState p;
                    if (ui_snapshot(s.parent, &p)) {
                        for (void* other : p.children) {
                            if (other == v) continue;
                            ui_write(other, [&s](UiState& x) {
                                if (x.kind == UiKind::kRadio && x.action == s.action) x.state = 0;
                            });
                        }
                    }
                }
            }
            send_action(v);
            break;
        }
        case kUiText:
            ui_write(v, [&text](UiState& x) { x.text = text; }, s.kind != UiKind::kSecure);
            notify_delegate(v, "controlTextDidChange:", "NSControlTextDidChangeNotification");
            break;
        case kUiEnter:
            ui_write(v, [&text](UiState& x) { x.text = text; }, false);
            notify_delegate(v, "controlTextDidEndEditing:", "NSControlTextDidEndEditingNotification");
            send_action(v);
            break;
        case kUiSelect: {
            const int64_t i = static_cast<int64_t>(number);
            if (s.kind == UiKind::kCombo) {
                ui_write(v, [i](UiState& x) {
                    if (i >= 0 && static_cast<size_t>(i) < x.items.size()) {
                        x.selected = i;
                        x.text = x.items[static_cast<size_t>(i)];
                    }
                });
                notify_delegate(v, "comboBoxSelectionDidChange:", "NSComboBoxSelectionDidChangeNotification");
            } else {
                ui_write(v, [i](UiState& x) { x.selected = i; });
            }
            send_action(v);
            break;
        }
        case kUiSlide:
        case kUiSlideEnd:
            ui_write(v, [number](UiState& x) { ui_set_number(x, number); });
            if (kind == kUiSlideEnd || s.continuous) send_action(v);
            break;
        default:
            break;
    }
    release_any(v);
    ui_dirty();
}

// =====================================================================================================================
// Nibs in the NIBArchive format (Interface Builder's compiled form for macOS 10.13 and later)
// =====================================================================================================================
class NibArchive {
public:
    struct Value {
        uint32_t key = 0;
        uint8_t type = 9;
        int64_t i = 0;
        double d = 0.0;
        std::string data;
    };
    static constexpr uint32_t kNone = UINT32_MAX;

    explicit NibArchive(const std::string& b) : b_(b) { ok_ = parse(); }
    bool ok() const { return ok_; }
    uint32_t count() const { return static_cast<uint32_t>(objects_.size()); }
    const std::string& class_name(uint32_t o) const {
        static const std::string kEmpty;
        return o < objects_.size() && objects_[o].cls < classes_.size() ? classes_[objects_[o].cls] : kEmpty;
    }
    const Value* value(uint32_t o, std::string_view key) const {
        if (o >= objects_.size()) return nullptr;
        const Object& ob = objects_[o];
        for (uint32_t i = ob.first; i < ob.first + ob.count && i < values_.size(); ++i) {
            if (values_[i].key < keys_.size() && keys_[values_[i].key] == key) return &values_[i];
        }
        return nullptr;
    }
    uint32_t ref(uint32_t o, std::string_view key) const {
        const Value* v = value(o, key);
        return v && v->type == 10 ? static_cast<uint32_t>(v->i) : kNone;
    }
    // The objects an NSArray / NSSet holds, in order.
    std::vector<uint32_t> items(uint32_t o) const {
        std::vector<uint32_t> out;
        if (o >= objects_.size()) return out;
        const Object& ob = objects_[o];
        for (uint32_t i = ob.first; i < ob.first + ob.count && i < values_.size(); ++i) {
            const Value& v = values_[i];
            if (v.type == 10 && v.key < keys_.size() && keys_[v.key] == "UINibEncoderEmptyKey") out.push_back(static_cast<uint32_t>(v.i));
        }
        return out;
    }
    std::string text(uint32_t o) const {
        if (const Value* v = value(o, "NS.bytes"); v && v->type == 8) return v->data;
        if (const uint32_t s = ref(o, "NS.string"); s != kNone && s != o) return text(s);
        if (const uint32_t s = ref(o, "NSString"); s != kNone && s != o) return text(s);
        return {};
    }
    std::string string_at(uint32_t o, std::string_view key) const { return text(ref(o, key)); }
    // A nib with controls in it (a text field, a button ...), not only views: the one kind made here.
    bool has_controls() const {
        for (uint32_t i = 0; i < count(); ++i) {
            std::string name = class_name(i);
            if (name == "NSClassSwapper" || name == "NSCustomView") name = string_at(i, "NSClassName");
            const objc::ObjcClass* c = objc::lookup_class(name.c_str());
            if (!c) continue;
            const UiKind k = kind_of_class(c);
            if (k != UiKind::kView && k != UiKind::kClip && k != UiKind::kImage) return true;
        }
        return false;
    }
    bool number(uint32_t o, std::string_view key, double* out) const {
        const Value* v = value(o, key);
        if (!v) return false;
        switch (v->type) {
            case 0: case 1: case 2: case 3: *out = static_cast<double>(v->i); return true;
            case 4: *out = 1.0; return true;
            case 5: *out = 0.0; return true;
            case 6: case 7: *out = v->d; return true;
            case 10: {
                const Value* n = value(static_cast<uint32_t>(v->i), "NS.intval");
                if (!n) n = value(static_cast<uint32_t>(v->i), "NS.dblval");
                if (!n) return false;
                *out = n->type >= 6 && n->type <= 7 ? n->d : static_cast<double>(n->i);
                return true;
            }
            default: return false;
        }
    }
    double number_or(uint32_t o, std::string_view key, double fallback) const {
        double v = fallback;
        return number(o, key, &v) ? v : fallback;
    }

private:
    struct Object {
        uint32_t cls = 0, first = 0, count = 0;
    };
    bool varint(size_t& p, uint64_t* out) const {
        uint64_t r = 0;
        for (int shift = 0; p < b_.size() && shift < 63; shift += 7) {
            const uint8_t c = static_cast<uint8_t>(b_[p++]);
            r |= static_cast<uint64_t>(c & 0x7F) << shift;
            if (c & 0x80) {
                *out = r;
                return true;
            }
        }
        return false;
    }
    template <typename T>
    bool fixed(size_t& p, T* out) const {
        if (p + sizeof(T) > b_.size()) return false;
        std::memcpy(out, b_.data() + p, sizeof(T));
        p += sizeof(T);
        return true;
    }
    bool parse() {
        if (b_.size() < 50 || b_.compare(0, 10, "NIBArchive") != 0) return false;
        uint32_t h[10];
        std::memcpy(h, b_.data() + 10, sizeof(h));
        const uint32_t n_obj = h[2], obj_at = h[3], n_key = h[4], key_at = h[5], n_val = h[6], val_at = h[7], n_cls = h[8], cls_at = h[9];
        if (n_obj > 1000000 || n_key > 1000000 || n_val > 4000000 || n_cls > 100000) return false;
        size_t p = key_at;
        for (uint32_t i = 0; i < n_key; ++i) {
            uint64_t n = 0;
            if (!varint(p, &n) || p + n > b_.size()) return false;
            keys_.push_back(b_.substr(p, n));
            p += n;
        }
        p = val_at;
        for (uint32_t i = 0; i < n_val; ++i) {
            Value v;
            uint64_t k = 0;
            if (!varint(p, &k) || p >= b_.size()) return false;
            v.key = static_cast<uint32_t>(k);
            v.type = static_cast<uint8_t>(b_[p++]);
            bool good = true;
            switch (v.type) {
                case 0: { int8_t x; good = fixed(p, &x); v.i = x; break; }
                case 1: { int16_t x; good = fixed(p, &x); v.i = x; break; }
                case 2: { int32_t x; good = fixed(p, &x); v.i = x; break; }
                case 3: { int64_t x; good = fixed(p, &x); v.i = x; break; }
                case 4: v.i = 1; break;
                case 5: v.i = 0; break;
                case 6: { float x; good = fixed(p, &x); v.d = x; break; }
                case 7: { double x; good = fixed(p, &x); v.d = x; break; }
                case 8: {
                    uint64_t n = 0;
                    good = varint(p, &n) && p + n <= b_.size();
                    if (good) {
                        v.data = b_.substr(p, n);
                        p += n;
                    }
                    break;
                }
                case 9: break;
                case 10: { uint32_t x; good = fixed(p, &x); v.i = x; break; }
                default: good = false;
            }
            if (!good) return false;
            values_.push_back(std::move(v));
        }
        p = cls_at;
        for (uint32_t i = 0; i < n_cls; ++i) {
            uint64_t n = 0, extra = 0;
            if (!varint(p, &n) || !varint(p, &extra)) return false;
            p += 4 * extra;
            if (p + n > b_.size()) return false;
            std::string name = b_.substr(p, n);
            while (!name.empty() && name.back() == '\0') name.pop_back();
            classes_.push_back(std::move(name));
            p += n;
        }
        p = obj_at;
        for (uint32_t i = 0; i < n_obj; ++i) {
            uint64_t c = 0, first = 0, count = 0;
            if (!varint(p, &c) || !varint(p, &first) || !varint(p, &count)) return false;
            objects_.push_back({static_cast<uint32_t>(c), static_cast<uint32_t>(first), static_cast<uint32_t>(count)});
        }
        return true;
    }

    const std::string& b_;
    bool ok_ = false;
    std::vector<std::string> keys_, classes_;
    std::vector<Value> values_;
    std::vector<Object> objects_;
};

// "{{x, y}, {w, h}}" or "{w, h}".
NSRect nib_rect(const std::string& s) {
    double v[4] = {0.0, 0.0, 0.0, 0.0};
    int n = 0;
    for (size_t i = 0; i < s.size() && n < 4;) {
        if (std::isdigit(static_cast<unsigned char>(s[i])) || s[i] == '-' || s[i] == '.') {
            char* end = nullptr;
            v[n++] = std::strtod(s.c_str() + i, &end);
            i = static_cast<size_t>(end - s.c_str());
        } else {
            ++i;
        }
    }
    return n == 4 ? NSRect{v[0], v[1], v[2], v[3]} : NSRect{0.0, 0.0, v[0], v[1]};
}

// The views of a NIBArchive nib, made and connected to `owner` (the view controller that loads it).
class NibBuilder {
public:
    NibBuilder(const NibArchive& nib, void* owner, std::string name) : nib_(nib), owner_(owner), name_(std::move(name)) {}

    // The view the owner's "view" outlet names (+1), with its subviews; nullptr when the nib has none.
    void* build() {
        const uint32_t data = find_object_data();
        if (data == NibArchive::kNone) return nullptr;
        root_ = nib_.ref(data, "NSRoot");
        const std::vector<uint32_t> connections = nib_.items(nib_.ref(data, "NSConnections"));
        uint32_t view_index = NibArchive::kNone;
        for (const uint32_t c : connections) {
            if (nib_.class_name(c) == "NSNibOutletConnector" && nib_.string_at(c, "NSLabel") == "view" &&
                is_owner(nib_.ref(c, "NSSource"))) {
                view_index = nib_.ref(c, "NSDestination");
            }
        }
        if (view_index == NibArchive::kNone) {
            for (uint32_t i = 0; i < nib_.count(); ++i) {
                if (is_view_class(nib_.class_name(i)) && nib_.ref(i, "NSSuperview") == NibArchive::kNone) {
                    view_index = i;
                    break;
                }
            }
        }
        void* root_view = view(view_index, 0);
        int outlets = 0, actions = 0, missed = 0;
        for (const uint32_t c : connections) {
            const std::string& kind = nib_.class_name(c);
            const std::string label = nib_.string_at(c, "NSLabel");
            void* src = object(nib_.ref(c, "NSSource"));
            void* dst = object(nib_.ref(c, "NSDestination"));
            if (label.empty() || !src) continue;
            if (kind == "NSNibOutletConnector") {
                if (label == "view" && src == owner_) continue;  // given back to -loadView
                std::string setter = "set" + label + ":";
                setter[3] = static_cast<char>(std::toupper(static_cast<unsigned char>(setter[3])));
                if (fw_responds(src, setter.c_str())) {
                    fw_msg<void>(src, setter.c_str(), dst);
                    ++outlets;
                } else {
                    ++missed;
                    MLR_LOGW(kTag, "Nib '%s': outlet %s.%s not set (no -%s)", name_.c_str(), objc_class_name(src), label.c_str(), setter.c_str());
                }
            } else if (kind == "NSNibControlConnector") {
                fw_msg<void>(src, "setTarget:", dst);
                fw_msg<void>(src, "setAction:", static_cast<const void*>(objc::register_selector(label.c_str())));
                ++actions;
            }
        }
        for (const auto& [i, o] : made_) {
            if (fw_responds(o, "awakeFromNib")) fw_msg<void>(o, "awakeFromNib");
        }
        MLR_LOGI(kTag, "Nib '%s' (NIBArchive): %zu views made, %d outlets and %d actions connected, %d outlets missed; "
                 "the view is a %s", name_.c_str(), made_.size(), outlets, actions, missed, objc_class_name(root_view));
        retain_any(root_view);
        for (void* o : owned_) release_any(o);
        return root_view;
    }

private:
    uint32_t find_object_data() const {
        if (const uint32_t d = nib_.ref(0, "IB.objectdata"); d != NibArchive::kNone) return d;
        for (uint32_t i = 0; i < nib_.count(); ++i) {
            if (nib_.class_name(i) == "NSIBObjectData") return i;
        }
        return NibArchive::kNone;
    }
    bool is_owner(uint32_t i) const {
        return i != NibArchive::kNone && (i == root_ || nib_.class_name(i) == "NSNibExternalObjectPlaceholder");
    }
    static bool is_view_class(const std::string& name) {
        objc::ObjcClass* c = objc::lookup_class(name.c_str());
        return (c && class_is_kind(c, g_cls_nsview)) || name == "NSCustomView" || name == "NSClassSwapper";
    }
    void* object(uint32_t i) {
        if (i == NibArchive::kNone) return nullptr;
        if (is_owner(i)) return owner_;
        if (const auto it = made_.find(i); it != made_.end()) return it->second;
        const std::string& cls = nib_.class_name(i);
        if (is_view_class(cls)) return view(i, 0);
        if (cls == "NSCustomObject" && nib_.string_at(i, "NSClassName") == "NSApplication") return g_shared_app;
        return nullptr;
    }
    objc::ObjcClass* class_of(uint32_t i) const {
        const std::string& archived = nib_.class_name(i);
        std::string name = archived;
        if (archived == "NSClassSwapper" || archived == "NSCustomView") {
            name = nib_.string_at(i, "NSClassName");
            objc::ObjcClass* c = objc::lookup_class(name.c_str());
            if (c && class_is_kind(c, g_cls_nsview)) return c;
            name = nib_.string_at(i, "NSOriginalClassName");
        }
        objc::ObjcClass* c = objc::lookup_class(name.c_str());
        if (c && class_is_kind(c, g_cls_nsview)) return c;
        MLR_LOGW(kTag, "Nib '%s': a %s is made as a plain NSView", name_.c_str(), name.c_str());
        return g_cls_nsview;
    }

    void* view(uint32_t i, int depth) {
        if (i == NibArchive::kNone || depth > 48) return nullptr;
        if (const auto it = made_.find(i); it != made_.end()) return it->second;
        if (nib_.class_name(i) == "NSScroller") return nullptr;  // drawn by the scroll view, nothing to show here
        objc::ObjcClass* cls = class_of(i);
        std::string frame_text = nib_.string_at(i, "NSFrame");
        if (frame_text.empty()) frame_text = nib_.string_at(i, "NSFrameSize");
        const NSRect frame = nib_rect(frame_text);
        void* v = fw_msg(cls, "alloc");
        if (cls->from_game && overrides(v, g_cls_nsview, "initWithCoder:") && !overrides(v, g_cls_nsview, "initWithFrame:")) {
            v = fw_msg(v, "initWithCoder:", static_cast<void*>(nullptr));
        } else {
            v = fw_msg(v, "initWithFrame:", frame);
        }
        if (!v) return nullptr;
        made_[i] = v;
        owned_.push_back(v);
        ui_store_frame(v, frame);
        if (!is_metal_view(v)) ui_write(v, [](UiState& s) { s.own_frame = true; }, false);  // a Metal view keeps the screen
        apply(i, v, cls);
        for (const uint32_t c : nib_.items(nib_.ref(i, "NSSubviews"))) {
            if (void* child = view(c, depth + 1)) fw_msg<void>(v, "addSubview:", child);
        }
        const UiKind kind = kind_of_class(cls);
        if (kind == UiKind::kScroll || kind == UiKind::kClip) {
            void* doc = object(nib_.ref(i, kind == UiKind::kScroll ? "NSContentView" : "NSDocView"));
            if (doc) ui_write(v, [doc](UiState& s) { s.document = doc; }, false);
        }
        const int64_t flags = static_cast<int64_t>(nib_.number_or(i, "NSvFlags", 0.0));
        if (static_cast<int32_t>(flags) < 0) fw_msg<void>(v, "setHidden:", true);
        return v;
    }

    void apply(uint32_t i, void* v, objc::ObjcClass* cls) {
        const uint32_t cell = nib_.ref(i, "NSCell");
        double enabled = 1.0;
        if (nib_.number(i, "NSEnabled", &enabled) && enabled == 0.0) fw_msg<void>(v, "setEnabled:", false);
        const auto font = [&](uint32_t from) {
            const uint32_t f = nib_.ref(from, "NSSupport");
            if (f == NibArchive::kNone || nib_.class_name(f) != "NSFont") return;
            const std::string name = nib_.string_at(f, "NSName");
            const bool bold = name.find("Bold") != std::string::npos;
            fw_msg<void>(v, "setFont:", new_font(g_cls_nsfont, nib_.number_or(f, "NSSize", 13.0), bold, false, name));
        };
        switch (kind_of_class(cls)) {
            case UiKind::kField:
            case UiKind::kSecure:
            case UiKind::kCombo: {
                const int64_t flags = static_cast<int64_t>(nib_.number_or(cell, "NSCellFlags", 0.0));
                const bool editable = (flags & 0x10000000) != 0;
                if (kind_of_class(cls) == UiKind::kField) {
                    fw_msg<void>(v, "setEditable:", editable);
                    fw_msg<void>(v, "setBezeled:", (flags & 0x00400000) != 0);
                }
                fw_msg<void>(v, "setStringValue:", new_text(nib_.string_at(cell, "NSContents")));
                const std::string ph = nib_.string_at(cell, "NSPlaceholderString");
                if (!ph.empty()) fw_msg<void>(v, "setPlaceholderString:", new_text(ph));
                font(cell);
                break;
            }
            case UiKind::kButton: {
                const int64_t type = static_cast<int64_t>(nib_.number_or(cell, "NSAuxButtonType", 7.0));
                if (type == 3 || type == 4) fw_msg<void>(v, "setButtonType:", type);
                fw_msg<void>(v, "setTitle:", new_text(nib_.string_at(cell, "NSContents")));
                const std::string key = nib_.string_at(cell, "NSKeyEquivalent");
                if (!key.empty()) fw_msg<void>(v, "setKeyEquivalent:", new_text(key));
                double state = 0.0;
                if (nib_.number(cell, "NSState", &state)) fw_msg<void>(v, "setState:", static_cast<int64_t>(state));
                font(cell);
                break;
            }
            case UiKind::kPopup: {
                const uint32_t menu = nib_.ref(cell, "NSMenu");
                for (const uint32_t item : nib_.items(nib_.ref(menu, "NSMenuItems"))) {
                    fw_msg<void>(v, "addItemWithTitle:", new_text(nib_.string_at(item, "NSTitle")));
                    double tag = 0.0;
                    if (nib_.number(item, "NSTag", &tag)) fw_msg<void>(fw_msg(v, "lastItem"), "setTag:", static_cast<int64_t>(tag));
                }
                fw_msg<void>(v, "selectItemAtIndex:", static_cast<int64_t>(nib_.number_or(cell, "NSSelectedIndex", 0.0)));
                font(cell);
                break;
            }
            case UiKind::kSlider:
                fw_msg<void>(v, "setMinValue:", nib_.number_or(cell, "NSMinValue", 0.0));
                fw_msg<void>(v, "setMaxValue:", nib_.number_or(cell, "NSMaxValue", 1.0));
                fw_msg<void>(v, "setDoubleValue:", nib_.number_or(cell, "NSValue", 0.0));
                fw_msg<void>(v, "setNumberOfTickMarks:", static_cast<int64_t>(nib_.number_or(cell, "NSNumberOfTickMarks", 0.0)));
                fw_msg<void>(v, "setAllowsTickMarkValuesOnly:", nib_.number_or(cell, "NSAllowsTickMarkValuesOnly", 0.0) != 0.0);
                break;
            case UiKind::kProgress: {
                fw_msg<void>(v, "setMinValue:", nib_.number_or(i, "NSMinValue", 0.0));
                fw_msg<void>(v, "setMaxValue:", nib_.number_or(i, "NSMaxValue", 100.0));
                fw_msg<void>(v, "setDoubleValue:", nib_.number_or(i, "NSProgressIndicatorDoubleValue", 0.0));
                const int64_t flags = static_cast<int64_t>(nib_.number_or(i, "NSpiFlags", 0.0));
                fw_msg<void>(v, "setIndeterminate:", (flags & 0x2) != 0);
                break;
            }
            case UiKind::kBox:
                fw_msg<void>(v, "setBoxType:", static_cast<int64_t>(nib_.number_or(i, "NSBoxType", 0.0)));
                fw_msg<void>(v, "setTitle:", new_text(nib_.string_at(nib_.ref(i, "NSTitleCell"), "NSContents")));
                break;
            case UiKind::kTextView: {
                const uint32_t storage = nib_.ref(nib_.ref(nib_.ref(i, "NSTextContainer"), "NSLayoutManager"), "NSTextStorage");
                fw_msg<void>(v, "setString:", new_text(nib_.string_at(storage, "NSString")));
                break;
            }
            default:
                break;
        }
    }

    const NibArchive& nib_;
    void* owner_;
    std::string name_;
    uint32_t root_ = NibArchive::kNone;
    std::map<uint32_t, void*> made_;
    std::vector<void*> owned_;
};

// The bytes of a nib in the NIBArchive format ("" for any other): the file, or the one inside a nib folder.
std::string nib_archive_bytes(const std::string& nib) {
    if (nib.empty()) return {};
    std::vector<std::string> files;
    struct stat st{};
    if (stat(nib.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) add_nib_files(nib, files);
    else files.push_back(nib);
    for (const std::string& f : files) {
        std::string bytes = read_file_bytes(f);
        if (bytes.compare(0, 10, "NIBArchive") == 0) return bytes;
    }
    return {};
}

// =====================================================================================================================
// NSTask: the programs of a Mac the runtime does itself (ditto, xattr)
// =====================================================================================================================
struct TaskRun {
    bool started = false, running = false;
    int status = 127;
    int pid = 0;
};
std::mutex g_task_mtx;
std::condition_variable g_task_cv;
std::unordered_map<const void*, TaskRun> g_task_runs;

// "file:///a%20b/" -> "/a b"; a plain path stays as it is.
std::string file_path_of(std::string s) {
    if (s.rfind("file://", 0) == 0) {
        s = s.substr(7);
        if (!s.empty() && s[0] != '/') s = s.substr(std::min(s.find('/'), s.size()));  // file://localhost/...
        std::string out;
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '%' && i + 2 < s.size() && hex_digit(s[i + 1]) >= 0 && hex_digit(s[i + 2]) >= 0) {
                out += static_cast<char>(hex_digit(s[i + 1]) * 16 + hex_digit(s[i + 2]));
                i += 2;
            } else {
                out += s[i];
            }
        }
        s = out;
    }
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    return s;
}
// The path of an NSURL (kept as its text, frameworks_core.cpp) or of a path string.
std::string url_path(const void* url) {
    if (!url) return {};
    if (g_cls_nsurl && class_is_kind(objc::object_class(url), g_cls_nsurl)) return file_path_of(static_cast<const CFStringObj*>(url)->utf8);
    return file_path_of(cf_string_utf8(url));
}

std::vector<std::string> strings_of(const void* array) {
    std::vector<std::string> out;
    const int64_t n = array ? fw_msg<int64_t>(array, "count") : 0;
    for (int64_t i = 0; i < n && i < 4096; ++i) out.push_back(cf_string_utf8(fw_msg(array, "objectAtIndex:", static_cast<uint64_t>(i))));
    return out;
}
void task_finished(TaskObj* t, int status) {
    {
        std::lock_guard lock(g_task_mtx);
        TaskRun& r = g_task_runs[t];
        r.running = false;
        r.status = status;
    }
    g_task_cv.notify_all();
    for (void* pipe : {t->out, t->err}) {
        if (fw_responds(pipe, "fileHandleForWriting")) fw_msg<void>(fw_msg(pipe, "fileHandleForWriting"), "closeFile");
    }
    void* handler = t->handler ? darwin_Block_copy(t->handler) : nullptr;
    if (!handler) {
        objc::release_object(t);
        return;
    }
    on_main_queue([t, handler] {
        invoke_block(handler, static_cast<void*>(t));
        darwin_Block_release(handler);
        objc::release_object(t);
    });
}
std::string task_path(const TaskObj* t, const std::string& p) {
    if (p.empty()) return p;
    std::string full = file_path_of(p);
    if (full.empty()) return full;
    if (full[0] != '/') {
        char cwd[4096];
        const std::string base = !t->directory.empty() ? file_path_of(t->directory) : (::getcwd(cwd, sizeof(cwd)) ? std::string(cwd) : std::string("/"));
        full = base + "/" + full;
    }
    return darwin::remap_darwin_path(full.c_str());
}
// ditto -x -k <archive> <folder> (a zip archive unpacked), ditto <from> <to> (a copy). Started: the task runs.
bool task_ditto(TaskObj* t, const std::vector<std::string>& args) {
    bool extract = false, zip = false, create = false;
    std::vector<std::string> paths;
    for (const std::string& a : args) {
        if (a.size() > 1 && a[0] == '-' && a[1] != '-') {
            for (size_t i = 1; i < a.size(); ++i) {
                extract |= a[i] == 'x';
                zip |= a[i] == 'k';
                create |= a[i] == 'c';
            }
        } else if (a.rfind("--", 0) != 0) {
            paths.push_back(a);
        }
    }
    if (create || paths.size() != 2 || (extract && !zip)) {
        MLR_LOGW(kTag, "NSTask: ditto %s: only \"-x -k <archive> <folder>\" and a copy are done here (status 1)",
                 ns_describe(t->arguments).c_str());
        return false;
    }
    const std::string from = task_path(t, paths[0]), to = task_path(t, paths[1]);
    std::thread([t, extract, from, to] {
        int status = 0;
        if (extract) {
            vfs::ensure_file(from);
            const zip::Result r = zip::extract(from, to, nullptr, nullptr);
            status = r.ok ? 0 : 1;
            if (r.ok) MLR_LOGI(kTag, "NSTask: ditto -x -k '%s' '%s': %llu files, %llu bytes", from.c_str(), to.c_str(),
                               static_cast<unsigned long long>(r.files), static_cast<unsigned long long>(r.bytes));
            else MLR_LOGW(kTag, "NSTask: ditto -x -k '%s' '%s' failed: %s", from.c_str(), to.c_str(), r.error.c_str());
        } else {
            make_dirs(parent_of(to), true);
            const bool copied = copy_tree_host(from, to);
            status = copied ? 0 : 1;
            MLR_LOGI(kTag, "NSTask: ditto '%s' '%s': %s", from.c_str(), to.c_str(), copied ? "copied" : "failed");
        }
        task_finished(t, status);
    }).detach();
    return true;
}
// Runs `t` if it is a program done here: true, and the task is running (or done). False: not one of them.
bool task_run_here(TaskObj* t) {
    if (!t) return false;
    std::string name = t->path.substr(t->path.rfind('/') + 1);
    if (name != "ditto" && name != "xattr") return false;
    if (t->launched) return true;
    t->launched = true;
    static std::atomic<int> s_pid{4200};
    {
        std::lock_guard lock(g_task_mtx);
        g_task_runs[t] = TaskRun{true, true, 0, s_pid.fetch_add(1)};
    }
    objc::retain_object(t);  // the running task's reference, given back by task_finished
    const std::vector<std::string> args = strings_of(t->arguments);
    if (name == "xattr") {
        // Extended attributes (quarantine flags) do not exist here: removing them is done at once.
        MLR_LOGI(kTag, "NSTask: xattr %s: nothing to change here (status 0)", ns_describe(t->arguments).c_str());
        task_finished(t, 0);
        return true;
    }
    if (!task_ditto(t, args)) task_finished(t, 1);
    return true;
}
TaskRun task_run_of(const void* t) {
    std::lock_guard lock(g_task_mtx);
    const auto it = g_task_runs.find(t);
    return it == g_task_runs.end() ? TaskRun{} : it->second;
}

// =====================================================================================================================
// Opening another app: started by the launcher once this one has ended
// =====================================================================================================================
struct RunningAppObj : objc::ObjcObject {
    std::string path;
    int pid = 0;
};

}  // namespace

void set_ui_form_sink(UiFormSink sink) {
    g_ui_form_sink.store(sink, std::memory_order_release);
    if (sink) ui_dirty();
}

void ui_form_event(int id, int kind, const char* text, double number) {
    std::string t = text ? text : "";
    on_main_queue([id, kind, t, number] { handle_form_event(id, kind, t, number); });
}

namespace {

// backtrace_symbols_fd: the addresses, one a line (no names are known for the game's code here).
void mlr_backtrace_symbols_fd(void* const* buffer, int size, int fd) {
    for (int i = 0; buffer && i < size; ++i) {
        char line[64];
        const int n = std::snprintf(line, sizeof(line), "%d   %p\n", i, buffer[i]);
        if (n > 0) (void)!::write(fd, line, static_cast<size_t>(n));
    }
}

void register_controls(loader::SymbolResolver& resolver) {
    using objc::IMP;
    using objc::ObjcClass;
    using objc::ObjcObject;
    using objc::SEL;
    ObjcClass* nsobj = objc::lookup_class("NSObject");
    auto cls_or_new = [&](const char* name, ObjcClass* super, size_t size = 0) {
        ObjcClass* c = objc::lookup_class(name);
        if (!c) c = size ? objc::register_class(name, super, size) : objc::register_class(name, super);
        resolver.register_host_symbol(std::string("_OBJC_CLASS_$_") + name, c);
        resolver.register_host_symbol(std::string("_OBJC_METACLASS_$_") + name, c->isa);
        return c;
    };
    // A class registered earlier as a bare placeholder gets its place in AppKit's tree.
    auto reparent = [](ObjcClass* c, ObjcClass* super) {
        if (!c || !super || c == super || c->superclass == super) return;
        c->superclass = super;
        if (c->isa && super->isa) c->isa->superclass = super->isa;
    };
#define M(cls, sel, ...) objc::register_method(cls, sel, reinterpret_cast<IMP>(__VA_ARGS__))
#define CM(cls, sel, ...) objc::register_class_method(cls, sel, reinterpret_cast<IMP>(__VA_ARGS__))
#define AM(cls, sel, ...) add_method(cls, sel, reinterpret_cast<IMP>(__VA_ARGS__))
#define ACM(cls, sel, ...) add_class_method(cls, sel, reinterpret_cast<IMP>(__VA_ARGS__))

    ObjcClass* view = g_cls_nsview;
    ObjcClass* win = g_cls_nswindow;
    if (!view || !win || !nsobj) return;
    cls_or_new("NSView", nsobj);  // the metaclass symbols too: a game's view class names NSView's as its own's superclass
    cls_or_new("NSWindow", nsobj);
    cls_or_new("NSViewController", nsobj);
    g_cls_ui_watch = objc::register_class("MLRUiWatch", nsobj, sizeof(UiWatchObj));

    // --- Classes ------------------------------------------------------------------------------------------------------
    g_cls_nscontrol = cls_or_new("NSControl", view);
    g_cls_textfield = cls_or_new("NSTextField", g_cls_nscontrol);
    reparent(g_cls_textfield, g_cls_nscontrol);
    g_cls_securefield = cls_or_new("NSSecureTextField", g_cls_textfield);
    reparent(g_cls_securefield, g_cls_textfield);
    g_cls_combobox = cls_or_new("NSComboBox", g_cls_textfield);
    g_cls_nsbutton = cls_or_new("NSButton", g_cls_nscontrol);
    reparent(g_cls_nsbutton, g_cls_nscontrol);
    g_cls_popup = cls_or_new("NSPopUpButton", g_cls_nsbutton);
    g_cls_slider = cls_or_new("NSSlider", g_cls_nscontrol);
    g_cls_imageview = cls_or_new("NSImageView", g_cls_nscontrol);
    g_cls_progress = cls_or_new("NSProgressIndicator", view);
    g_cls_box = cls_or_new("NSBox", view);
    g_cls_scrollview = cls_or_new("NSScrollView", view);
    reparent(g_cls_scrollview, view);
    g_cls_clipview = cls_or_new("NSClipView", view);
    g_cls_textview = cls_or_new("NSTextView", view);
    reparent(g_cls_textview, view);
    reparent(cls_or_new("NSScroller", g_cls_nscontrol), g_cls_nscontrol);
    cls_or_new("NSStackView", view);
    cls_or_new("NSVisualEffectView", view);
    for (ObjcClass* c : {g_cls_nscontrol, g_cls_textfield, g_cls_securefield, g_cls_combobox, g_cls_nsbutton, g_cls_popup,
                         g_cls_slider, g_cls_imageview, g_cls_progress, g_cls_box, g_cls_scrollview, g_cls_clipview, g_cls_textview}) {
        c->instance_size = view->instance_size;  // a game's subclass puts its fields right after NSView's
    }
    g_cls_nsfont = cls_or_new("NSFont", nsobj);
    g_cls_nscolor = cls_or_new("NSColor", nsobj);
    g_cls_attr = cls_or_new("NSAttributedString", nsobj);
    g_cls_mattr = cls_or_new("NSMutableAttributedString", g_cls_attr);
    g_cls_textstorage = cls_or_new("NSTextStorage", g_cls_mattr);

    // --- NSView: frames of their own, subviews, the window, flags --------------------------------------------------
    g_old_view_init_frame = find_imp(view, objc::register_selector("initWithFrame:"));
    g_old_view_frame = find_imp(view, objc::register_selector("frame"));
    g_old_view_bounds = find_imp(view, objc::register_selector("bounds"));
    g_old_view_set_frame = find_imp(view, objc::register_selector("setFrame:"));
    g_old_view_window = find_imp(view, objc::register_selector("window"));
    M(view, "initWithFrame:", +[](ObjcObject* self, SEL, NSRect r) -> void* {
        if (g_old_view_init_frame) self = static_cast<ObjcObject*>(call_imp<void*>(g_old_view_init_frame, self, "initWithFrame:", r));
        ui_store_frame(self, r);  // and watched: what is known of it goes with it
        return self;
    });
    M(view, "frame", +[](ObjcObject* self, SEL) -> NSRect {
        NSRect r;
        if (ui_own_frame(self, &r)) return r;
        return call_imp<NSRect>(g_old_view_frame, self, "frame");
    });
    M(view, "bounds", +[](ObjcObject* self, SEL) -> NSRect {
        NSRect r;
        if (ui_own_frame(self, &r)) return NSRect{0.0, 0.0, r.w, r.h};
        return call_imp<NSRect>(g_old_view_bounds, self, "bounds");
    });
    M(view, "setFrame:", +[](ObjcObject* self, SEL, NSRect r) {
        if (!self) return;
        NSRect before{0.0, 0.0, 0.0, 0.0};
        const bool had = ui_read(self, false, [&before](const UiState& s) {
            before = s.frame;
            return s.has_frame;
        });
        ui_store_frame(self, r);
        if (g_old_view_set_frame) call_imp(g_old_view_set_frame, self, "setFrame:", r);
        // AppKit sets a new size through -setFrameSize:, which a view class may override to follow its size.
        thread_local int t_depth = 0;
        if (had && (before.w != r.w || before.h != r.h) && t_depth < 2 && overrides(self, g_cls_nsview, "setFrameSize:")) {
            ++t_depth;
            fw_msg<void>(self, "setFrameSize:", NSSize{r.w, r.h});
            --t_depth;
        }
        ui_dirty();
    });
    M(view, "setFrameSize:", +[](ObjcObject* self, SEL, NSSize s) {
        ui_write(self, [s](UiState& x) {
            x.frame.w = s.w;
            x.frame.h = s.h;
            x.has_frame = true;
        });
    });
    M(view, "setFrameOrigin:", +[](ObjcObject* self, SEL, NSPoint p) {
        ui_write(self, [p](UiState& x) {
            x.frame.x = p.x;
            x.frame.y = p.y;
            x.has_frame = true;
        });
    });
    M(view, "addSubview:", +[](ObjcObject* self, SEL, void* v) { ui_add_subview(self, v, 1, nullptr); });
    M(view, "addSubview:positioned:relativeTo:", +[](ObjcObject* self, SEL, void* v, int64_t place, void* rel) {
        ui_add_subview(self, v, place, rel);
    });
    M(view, "removeFromSuperview", +[](ObjcObject* self, SEL) { ui_remove_from_parent(self); });
    M(view, "subviews", +[](ObjcObject* self, SEL) -> void* {
        auto* a = new_owning_array();
        {
            std::lock_guard lock(g_ui_mtx);
            if (const auto it = g_ui.find(self); it != g_ui.end()) {
                for (void* v : it->second.children) a->items.push_back(retain_any(v));
            }
        }
        return objc::autorelease_object(a);
    });
    M(view, "setSubviews:", +[](ObjcObject* self, SEL, void* list) {
        std::vector<void*> old;
        {
            std::lock_guard lock(g_ui_mtx);
            if (const auto it = g_ui.find(self); it != g_ui.end()) old = it->second.children;
        }
        for (void* v : old) ui_remove_from_parent(v);
        const int64_t n = list ? fw_msg<int64_t>(list, "count") : 0;
        for (int64_t i = 0; i < n; ++i) ui_add_subview(self, fw_msg(list, "objectAtIndex:", static_cast<uint64_t>(i)), 1, nullptr);
    });
    M(view, "superview", +[](ObjcObject* self, SEL) -> void* {
        return ui_read(self, static_cast<void*>(nullptr), [](const UiState& s) { return s.parent; });
    });
    M(view, "isDescendantOf:", +[](ObjcObject* self, SEL, void* other) -> bool {
        const void* v = self;
        for (int depth = 0; v && depth < 64; ++depth) {
            if (v == other) return true;
            v = ui_read(v, static_cast<void*>(nullptr), [](const UiState& s) { return s.parent; });
        }
        return false;
    });
    M(view, "window", +[](ObjcObject* self, SEL) -> void* {
        if (void* w = ui_window_of(self)) return w;
        return call_imp<void*>(g_old_view_window, self, "window");
    });
    M(view, "setHidden:", +[](ObjcObject* self, SEL, bool h) { ui_write(self, [h](UiState& s) { s.hidden = h; }); });
    M(view, "isHidden", +[](ObjcObject* self, SEL) -> bool { return ui_read(self, false, [](const UiState& s) { return s.hidden; }); });
    M(view, "isHiddenOrHasHiddenAncestor", +[](ObjcObject* self, SEL) -> bool {
        const void* v = self;
        for (int depth = 0; v && depth < 64; ++depth) {
            UiState s;
            if (!ui_snapshot(v, &s)) return false;
            if (s.hidden) return true;
            v = s.parent;
        }
        return false;
    });
    M(view, "isFlipped", +[](ObjcObject* self, SEL) -> bool { return ui_read(self, false, [](const UiState& s) { return s.flipped; }); });
    M(view, "nextKeyView", +[](ObjcObject* self, SEL) -> void* {
        return ui_read(self, static_cast<void*>(nullptr), [](const UiState& s) { return s.next_key; });
    });
    M(view, "setNextKeyView:", +[](ObjcObject* self, SEL, void* next) { ui_write(self, [next](UiState& s) { s.next_key = next; }, false); });
    for (const char* sel : {"layout", "layoutSubtreeIfNeeded", "viewDidChangeBackingProperties", "viewDidMoveToWindow",
                            "viewDidMoveToSuperview", "updateConstraints", "updateLayer", "setNeedsDisplay", "display",
                            "displayIfNeeded", "removeAllToolTips", "invalidateIntrinsicContentSize", "viewWillDraw",
                            "updateTrackingAreas", "removeConstraints"}) {
        AM(view, sel, +[](ObjcObject*, SEL) {});
    }
    for (const char* sel : {"viewWillMoveToWindow:", "viewWillMoveToSuperview:", "setToolTip:", "addConstraint:", "addConstraints:",
                            "removeConstraint:", "removeConstraints:", "setAppearance:", "setShadow:", "setAccessibilityLabel:",
                            "setAccessibilityIdentifier:", "setIdentifier:", "setFocusRingType:", "setCanDrawConcurrently:",
                            "setNeedsUpdateConstraints:", "setPostsFrameChangedNotifications:", "setPostsBoundsChangedNotifications:",
                            "setLayerContentsRedrawPolicy:", "setLayerContentsPlacement:", "setAutoresizesSubviews:",
                            "setTranslatesAutoresizingMaskIntoConstraints:", "setClipsToBounds:", "setUserInterfaceLayoutDirection:",
                            "scrollPoint:", "setBoundsOrigin:", "setBoundsSize:", "setAlphaValue:", "setFrameRotation:"}) {
        AM(view, sel, +[](ObjcObject*, SEL, void*) {});
    }
    AM(view, "needsLayout", +[](ObjcObject*, SEL) -> bool { return false; });
    AM(view, "needsDisplay", +[](ObjcObject*, SEL) -> bool { return false; });
    AM(view, "alphaValue", +[](ObjcObject*, SEL) -> double { return 1.0; });
    AM(view, "constraints", +[](ObjcObject*, SEL) -> void* { return objc::autorelease_object(new_array()); });
    AM(view, "translatesAutoresizingMaskIntoConstraints", +[](ObjcObject*, SEL) -> bool { return true; });
    AM(view, "acceptsFirstResponder", +[](ObjcObject*, SEL) -> bool { return false; });
    AM(view, "intrinsicContentSize", +[](ObjcObject*, SEL) -> NSSize { return {-1.0, -1.0}; });  // NSViewNoIntrinsicMetric
    AM(view, "fittingSize", +[](ObjcObject* self, SEL) -> NSSize {
        const NSRect r = fw_msg<NSRect>(self, "frame");
        return {r.w, r.h};
    });
    AM(view, "setContentHuggingPriority:forOrientation:", +[](ObjcObject*, SEL, float, int64_t) {});
    AM(view, "setContentCompressionResistancePriority:forOrientation:", +[](ObjcObject*, SEL, float, int64_t) {});
    AM(view, "visibleRect", +[](ObjcObject* self, SEL) -> NSRect { return fw_msg<NSRect>(self, "bounds"); });
    AM(view, "tag", +[](ObjcObject* self, SEL) -> int64_t { return ui_read(self, int64_t{-1}, [](const UiState& s) { return s.tag; }); });

    // Layout anchors and constraints: there is no layout engine here, so they are kept and change nothing.
    {
        ObjcClass* anchor = cls_or_new("NSLayoutAnchor", nsobj);
        ObjcClass* xa = cls_or_new("NSLayoutXAxisAnchor", anchor);
        ObjcClass* ya = cls_or_new("NSLayoutYAxisAnchor", anchor);
        ObjcClass* dim = cls_or_new("NSLayoutDimension", anchor);
        g_cls_constraint = cls_or_new("NSLayoutConstraint", nsobj);
        static ObjcObject* const s_x = objc::alloc_object(xa, sizeof(ObjcObject));
        static ObjcObject* const s_y = objc::alloc_object(ya, sizeof(ObjcObject));
        static ObjcObject* const s_dim = objc::alloc_object(dim, sizeof(ObjcObject));
        for (const char* sel : {"leadingAnchor", "trailingAnchor", "leftAnchor", "rightAnchor", "centerXAnchor"}) {
            AM(view, sel, +[](ObjcObject*, SEL) -> void* { return s_x; });
        }
        for (const char* sel : {"topAnchor", "bottomAnchor", "centerYAnchor", "firstBaselineAnchor", "lastBaselineAnchor"}) {
            AM(view, sel, +[](ObjcObject*, SEL) -> void* { return s_y; });
        }
        for (const char* sel : {"widthAnchor", "heightAnchor"}) AM(view, sel, +[](ObjcObject*, SEL) -> void* { return s_dim; });
        static void* (*const s_new)() = +[]() -> void* {
            return objc::autorelease_object(objc::alloc_object(g_cls_constraint, sizeof(ObjcObject)));
        };
        for (const char* sel : {"constraintEqualToAnchor:", "constraintGreaterThanOrEqualToAnchor:", "constraintLessThanOrEqualToAnchor:",
                                "constraintEqualToConstant:", "constraintGreaterThanOrEqualToConstant:", "constraintLessThanOrEqualToConstant:",
                                "anchorWithOffsetToAnchor:"}) {
            M(anchor, sel, +[](ObjcObject*, SEL, void*) -> void* { return s_new(); });
        }
        for (const char* sel : {"constraintEqualToAnchor:constant:", "constraintGreaterThanOrEqualToAnchor:constant:",
                                "constraintLessThanOrEqualToAnchor:constant:", "constraintEqualToAnchor:multiplier:"}) {
            M(anchor, sel, +[](ObjcObject*, SEL, void*, double) -> void* { return s_new(); });
        }
        for (const char* sel : {"constraintEqualToConstant:", "constraintGreaterThanOrEqualToConstant:", "constraintLessThanOrEqualToConstant:"}) {
            M(dim, sel, +[](ObjcObject*, SEL, double) -> void* { return s_new(); });
        }
        M(dim, "constraintEqualToAnchor:multiplier:constant:", +[](ObjcObject*, SEL, void*, double, double) -> void* { return s_new(); });
        CM(g_cls_constraint, "constraintWithItem:attribute:relatedBy:toItem:attribute:multiplier:constant:",
           +[](ObjcClass*, SEL, void*, int64_t, int64_t, void*, int64_t, double, double) -> void* { return s_new(); });
        CM(g_cls_constraint, "constraintsWithVisualFormat:options:metrics:views:",
           +[](ObjcClass*, SEL, void*, uint64_t, void*, void*) -> void* { return objc::autorelease_object(new_array()); });
        for (const char* sel : {"activateConstraints:", "deactivateConstraints:"}) CM(g_cls_constraint, sel, +[](ObjcClass*, SEL, void*) {});
        M(g_cls_constraint, "setActive:", +[](ObjcObject*, SEL, bool) {});
        M(g_cls_constraint, "isActive", +[](ObjcObject*, SEL) -> bool { return true; });
        M(g_cls_constraint, "setConstant:", +[](ObjcObject*, SEL, double) {});
        M(g_cls_constraint, "constant", +[](ObjcObject*, SEL) -> double { return 0.0; });
        M(g_cls_constraint, "setPriority:", +[](ObjcObject*, SEL, float) {});
        M(g_cls_constraint, "priority", +[](ObjcObject*, SEL) -> float { return 1000.0f; });
        M(g_cls_constraint, "setIdentifier:", +[](ObjcObject*, SEL, void*) {});
        M(g_cls_constraint, "multiplier", +[](ObjcObject*, SEL) -> double { return 1.0; });
    }

    // --- NSWindow: its content view, its title, on screen or not --------------------------------------------------
    g_old_win_init = find_imp(win, objc::register_selector("initWithContentRect:styleMask:backing:defer:"));
    g_old_win_init_screen = find_imp(win, objc::register_selector("initWithContentRect:styleMask:backing:defer:screen:"));
    g_old_win_content_view = find_imp(win, objc::register_selector("contentView"));
    g_old_win_set_content_view = find_imp(win, objc::register_selector("setContentView:"));
    g_old_win_make_key_front = find_imp(win, objc::register_selector("makeKeyAndOrderFront:"));
    g_old_win_order_front = find_imp(win, objc::register_selector("orderFront:"));
    g_old_win_order_front_regardless = find_imp(win, objc::register_selector("orderFrontRegardless"));
    g_old_win_set_visible = find_imp(win, objc::register_selector("setIsVisible:"));
    g_old_win_close = find_imp(win, objc::register_selector("close"));
    g_old_win_order_out = find_imp(win, objc::register_selector("orderOut:"));
    static void (*const s_note_rect)(void*, NSRect) = +[](void* w, NSRect r) {
        if (!w) return;
        {
            std::lock_guard lock(g_ui_mtx);
            UiWindow& ws = g_ui_windows[w];
            ws.content_rect = NSRect{0.0, 0.0, r.w, r.h};
            ws.has_rect = true;
        }
        ui_watch(w);
    };
    M(win, "initWithContentRect:styleMask:backing:defer:", +[](ObjcObject* w, SEL, NSRect r, uint64_t style, uint64_t backing, bool defer) -> void* {
        void* out = g_old_win_init ? call_imp<void*>(g_old_win_init, w, "initWithContentRect:styleMask:backing:defer:", r, style, backing, defer) : w;
        s_note_rect(out, r);
        return out;
    });
    M(win, "initWithContentRect:styleMask:backing:defer:screen:", +[](ObjcObject* w, SEL, NSRect r, uint64_t style, uint64_t backing, bool defer, void* screen) -> void* {
        void* out = g_old_win_init_screen ? call_imp<void*>(g_old_win_init_screen, w, "initWithContentRect:styleMask:backing:defer:screen:", r, style, backing, defer, screen) : w;
        s_note_rect(out, r);
        return out;
    });
    M(win, "setContentView:", +[](ObjcObject* w, SEL, void* v) {
        if (!w) return;
        if (g_old_win_set_content_view) call_imp(g_old_win_set_content_view, w, "setContentView:", v);
        void* dropped = nullptr;
        {
            std::lock_guard lock(g_ui_mtx);
            UiWindow& ws = g_ui_windows[w];
            if (ws.content && ws.content != v) g_ui_content_window.erase(ws.content);
            if (ws.default_view && ws.default_view != v) dropped = std::exchange(ws.default_view, nullptr);
            ws.content = v;
            if (v) g_ui_content_window[v] = w;
        }
        ui_watch(w);
        if (v) ui_write(v, [](UiState&) {}, false);
        release_any(dropped);
        ui_dirty();
    });
    // A window made smaller than the screen is a dialog: its content view is there from the start, as on a Mac. That view
    // is known here only: the old -setContentView: would make it the view of the mouse events. A window of the screen's
    // size keeps the old answer, nil until the game gives it one.
    M(win, "contentView", +[](ObjcObject* w, SEL) -> void* {
        void* v = g_old_win_content_view ? call_imp<void*>(g_old_win_content_view, w, "contentView") : nullptr;
        if (v || !w) return v;
        UiWindow ws;
        {
            std::lock_guard lock(g_ui_mtx);
            const auto it = g_ui_windows.find(w);
            if (it == g_ui_windows.end()) return nullptr;
            ws = it->second;
        }
        if (ws.content) return ws.content;
        if (!ws.has_rect || ws.content_rect.w <= 0.0 || ws.content_rect.h <= 0.0 ||
            (ws.content_rect.w >= view_w() && ws.content_rect.h >= view_h())) {
            return nullptr;
        }
        void* nv = fw_msg(fw_msg(g_cls_nsview, "alloc"), "initWithFrame:", NSRect{0.0, 0.0, ws.content_rect.w, ws.content_rect.h});
        if (!nv) return nullptr;
        ui_write(nv, [](UiState& s) { s.own_frame = true; }, false);
        void* other = nullptr;
        {
            std::lock_guard lock(g_ui_mtx);
            UiWindow& x = g_ui_windows[w];
            if (x.content) {
                other = x.content;
            } else {
                x.content = nv;
                x.default_view = nv;  // the +1 of its -initWithFrame:
                g_ui_content_window[nv] = w;
            }
        }
        if (other) {
            release_any(nv);
            return other;
        }
        ui_watch(w);
        MLR_LOGI(kTag, "-[NSWindow contentView]: a content view of %.0fx%.0f for window %p (a dialog)", ws.content_rect.w,
                 ws.content_rect.h, static_cast<void*>(w));
        ui_dirty();
        return nv;
    });
    static void (*const s_shown)(void*) = +[](void* w) { ui_window_shown(w); };
    M(win, "makeKeyAndOrderFront:", +[](ObjcObject* w, SEL, void* sender) {
        if (g_old_win_make_key_front) call_imp(g_old_win_make_key_front, w, "makeKeyAndOrderFront:", sender);
        s_shown(w);
    });
    M(win, "orderFront:", +[](ObjcObject* w, SEL, void* sender) {
        if (g_old_win_order_front) call_imp(g_old_win_order_front, w, "orderFront:", sender);
        s_shown(w);
    });
    M(win, "orderFrontRegardless", +[](ObjcObject* w, SEL) {
        if (g_old_win_order_front_regardless) call_imp(g_old_win_order_front_regardless, w, "orderFrontRegardless");
        s_shown(w);
    });
    M(win, "setIsVisible:", +[](ObjcObject* w, SEL, bool visible) {
        if (g_old_win_set_visible) call_imp(g_old_win_set_visible, w, "setIsVisible:", visible);
        if (visible) ui_window_shown(w);
        else ui_window_hidden(w);
    });
    M(win, "close", +[](ObjcObject* w, SEL) {
        if (!w) return;
        if (g_old_win_close) call_imp(g_old_win_close, w, "close");
        ui_window_hidden(w);
    });
    M(win, "orderOut:", +[](ObjcObject* w, SEL, void* sender) {
        if (g_old_win_order_out) call_imp(g_old_win_order_out, w, "orderOut:", sender);
        ui_window_hidden(w);
    });
    M(win, "performClose:", +[](ObjcObject* w, SEL, void*) {
        void* delegate = fw_msg(w, "delegate");
        if (fw_responds(delegate, "windowShouldClose:") && !fw_msg<bool>(delegate, "windowShouldClose:", static_cast<void*>(w))) return;
        fw_msg<void>(w, "close");
    });
    M(win, "setTitle:", +[](ObjcObject* w, SEL, void* t) {
        if (!w) return;
        {
            std::lock_guard lock(g_ui_mtx);
            g_ui_windows[w].title = cf_string_utf8(t);
        }
        ui_dirty();
    });
    M(win, "title", +[](ObjcObject* w, SEL) -> void* {
        std::string t;
        {
            std::lock_guard lock(g_ui_mtx);
            if (const auto it = g_ui_windows.find(w); it != g_ui_windows.end()) t = it->second.title;
        }
        return new_text(t);
    });
    M(win, "initialFirstResponder", +[](ObjcObject* w, SEL) -> void* {
        std::lock_guard lock(g_ui_mtx);
        const auto it = g_ui_windows.find(w);
        return it == g_ui_windows.end() ? nullptr : it->second.initial_responder;
    });
    M(win, "setInitialFirstResponder:", +[](ObjcObject* w, SEL, void* r) {
        std::lock_guard lock(g_ui_mtx);
        g_ui_windows[w].initial_responder = r;
    });
    for (const char* sel : {"performMiniaturize:", "performZoom:", "miniaturize:", "deminiaturize:", "zoom:", "setDefaultButtonCell:",
                            "setFrameAutosaveName:", "setMovableByWindowBackground:", "setMovable:", "setShowsResizeIndicator:",
                            "setPreventsApplicationTerminationWhenModal:", "setHidesOnDeactivate:", "setDocumentEdited:",
                            "setRepresentedURL:", "setToolbar:", "setTabbingMode:", "setAnimationBehavior:", "setAppearance:",
                            "setSharingType:", "setContentMinSize:", "setContentMaxSize:", "selectNextKeyView:", "display"}) {
        AM(win, sel, +[](ObjcObject*, SEL, void*) {});
    }
    AM(win, "setFrameUsingName:", +[](ObjcObject*, SEL, void*) -> bool { return false; });
    AM(win, "isReleasedWhenClosed", +[](ObjcObject*, SEL) -> bool { return false; });
    AM(win, "cascadeTopLeftFromPoint:", +[](ObjcObject*, SEL, NSPoint p) -> NSPoint { return p; });

    // --- NSControl -----------------------------------------------------------------------------------------------------
    ObjcClass* control = g_cls_nscontrol;
    static void* (*const s_init_control)(ObjcObject*, NSRect) = +[](ObjcObject* self, NSRect r) -> void* {
        if (!self) return nullptr;
        if (g_old_view_init_frame) self = static_cast<ObjcObject*>(call_imp<void*>(g_old_view_init_frame, self, "initWithFrame:", r));
        if (!self) return nullptr;
        ui_take(self, kind_of_class(objc::object_class(self)));
        ui_store_frame(self, r);
        return self;
    };
    for (ObjcClass* c : {control, g_cls_progress, g_cls_box, g_cls_scrollview, g_cls_clipview, g_cls_textview}) {
        M(c, "initWithFrame:", +[](ObjcObject* self, SEL, NSRect r) -> void* { return s_init_control(self, r); });
        M(c, "init", +[](ObjcObject* self, SEL) -> void* { return fw_msg(self, "initWithFrame:", NSRect{0.0, 0.0, 0.0, 0.0}); });
        M(c, "initWithCoder:", +[](ObjcObject* self, SEL, void*) -> void* { return s_init_control(self, NSRect{0.0, 0.0, 0.0, 0.0}); });
    }
    // Text, number and target-action of every control (NSTextField repeats them: it had its own before).
    for (ObjcClass* c : {control, g_cls_textfield}) {
        M(c, "stringValue", +[](ObjcObject* self, SEL) -> void* {
            UiState s;
            if (!ui_snapshot(self, &s)) return new_text("");
            if (is_text_kind(s.kind)) return new_text(s.text);
            if (s.kind == UiKind::kPopup) return fw_msg(self, "titleOfSelectedItem");
            return new_text(number_text(ui_number(s)));
        });
        M(c, "setStringValue:", +[](ObjcObject* self, SEL, void* t) {
            const std::string text = cf_string_utf8(t);
            ui_write(self, [&text](UiState& s) {
                if (is_text_kind(s.kind) || s.kind == UiKind::kView) s.text = text;
                else ui_set_number(s, std::strtod(text.c_str(), nullptr));
            });
        });
        M(c, "attributedStringValue", +[](ObjcObject* self, SEL) -> void* {
            void* a = fw_msg(fw_msg(g_cls_attr, "alloc"), "initWithString:", fw_msg(self, "stringValue"));
            return objc::autorelease_object(static_cast<ObjcObject*>(a));
        });
        M(c, "setAttributedStringValue:", +[](ObjcObject* self, SEL, void* a) { fw_msg<void>(self, "setStringValue:", new_text(attr_text(a))); });
        M(c, "objectValue", +[](ObjcObject* self, SEL) -> void* {
            UiState s;
            if (!ui_snapshot(self, &s)) return nullptr;
            if (is_text_kind(s.kind)) return new_text(s.text);
            const double v = ui_number(s);
            return objc::autorelease_object(new_number(static_cast<int64_t>(v), v, s.kind == UiKind::kSlider || s.kind == UiKind::kProgress));
        });
        M(c, "setObjectValue:", +[](ObjcObject* self, SEL, void* o) {
            if (!o || cf_is_string(o)) fw_msg<void>(self, "setStringValue:", o ? o : new_text(""));
            else fw_msg<void>(self, "setDoubleValue:", number_as_double(o));
        });
        M(c, "doubleValue", +[](ObjcObject* self, SEL) -> double { return ui_read(self, 0.0, [](const UiState& s) { return ui_number(s); }); });
        M(c, "floatValue", +[](ObjcObject* self, SEL) -> float { return static_cast<float>(ui_read(self, 0.0, [](const UiState& s) { return ui_number(s); })); });
        M(c, "intValue", +[](ObjcObject* self, SEL) -> int { return static_cast<int>(ui_read(self, 0.0, [](const UiState& s) { return ui_number(s); })); });
        M(c, "integerValue", +[](ObjcObject* self, SEL) -> int64_t { return static_cast<int64_t>(ui_read(self, 0.0, [](const UiState& s) { return ui_number(s); })); });
        M(c, "boolValue", +[](ObjcObject* self, SEL) -> bool { return ui_read(self, 0.0, [](const UiState& s) { return ui_number(s); }) != 0.0; });
        M(c, "setDoubleValue:", +[](ObjcObject* self, SEL, double v) { ui_write(self, [v](UiState& s) { ui_set_number(s, v); }); });
        M(c, "setFloatValue:", +[](ObjcObject* self, SEL, float v) { ui_write(self, [v](UiState& s) { ui_set_number(s, v); }); });
        M(c, "setIntValue:", +[](ObjcObject* self, SEL, int v) { ui_write(self, [v](UiState& s) { ui_set_number(s, v); }); });
        M(c, "setIntegerValue:", +[](ObjcObject* self, SEL, int64_t v) { ui_write(self, [v](UiState& s) { ui_set_number(s, static_cast<double>(v)); }); });
        M(c, "font", +[](ObjcObject* self, SEL) -> void* { return ui_read(self, static_cast<void*>(nullptr), [](const UiState& s) { return s.font; }); });
        M(c, "setFont:", +[](ObjcObject* self, SEL, void* f) {
            ui_keep(self, &UiState::font, f);
            if (is_font(f)) {
                const auto* fo = static_cast<const FontObj*>(f);
                const double size = fo->size;
                const bool bold = fo->bold;
                ui_write(self, [size, bold](UiState& s) {
                    s.font_size = size;
                    s.bold = bold;
                });
            }
        });
        M(c, "alignment", +[](ObjcObject* self, SEL) -> int64_t { return ui_read(self, int64_t{4}, [](const UiState& s) { return s.alignment; }); });
        M(c, "setAlignment:", +[](ObjcObject* self, SEL, int64_t a) { ui_write(self, [a](UiState& s) { s.alignment = a; }); });
        M(c, "sizeToFit", +[](ObjcObject* self, SEL) {
            // About the size the text needs; nothing is measured here.
            ui_write(self, [](UiState& s) {
                const double chars = static_cast<double>(std::max<size_t>(s.text.size(), 4));
                if (s.frame.w <= 0.0) s.frame.w = chars * s.font_size * 0.6 + 8.0;
                if (s.frame.h <= 0.0) s.frame.h = s.font_size + 8.0;
                s.has_frame = true;
            });
        });
    }
    M(control, "target", +[](ObjcObject* self, SEL) -> void* { return ui_read(self, static_cast<void*>(nullptr), [](const UiState& s) { return s.target; }); });
    M(control, "setTarget:", +[](ObjcObject* self, SEL, void* t) { ui_write(self, [t](UiState& s) { s.target = t; }, false); });
    M(control, "action", +[](ObjcObject* self, SEL) -> SEL { return ui_read(self, static_cast<SEL>(nullptr), [](const UiState& s) { return s.action; }); });
    M(control, "setAction:", +[](ObjcObject* self, SEL, SEL a) { ui_write(self, [a](UiState& s) { s.action = a; }, false); });
    M(control, "isEnabled", +[](ObjcObject* self, SEL) -> bool { return ui_read(self, true, [](const UiState& s) { return s.enabled; }); });
    M(control, "setEnabled:", +[](ObjcObject* self, SEL, bool e) { ui_write(self, [e](UiState& s) { s.enabled = e; }); });
    M(control, "tag", +[](ObjcObject* self, SEL) -> int64_t { return ui_read(self, int64_t{0}, [](const UiState& s) { return s.tag; }); });
    M(control, "setTag:", +[](ObjcObject* self, SEL, int64_t t) { ui_write(self, [t](UiState& s) { s.tag = t; }, false); });
    M(control, "isContinuous", +[](ObjcObject* self, SEL) -> bool { return ui_read(self, false, [](const UiState& s) { return s.continuous; }); });
    M(control, "setContinuous:", +[](ObjcObject* self, SEL, bool c) { ui_write(self, [c](UiState& s) { s.continuous = c; }, false); });
    M(control, "sendAction:to:", +[](ObjcObject* self, SEL, SEL action, void* to) -> bool {
        void* target = to ? to : ui_responder(self, action);
        if (!target || !action || !fw_responds(target, action)) return false;
        fw_msg<void>(target, action, static_cast<void*>(self));
        return true;
    });
    M(control, "performClick:", +[](ObjcObject* self, SEL, void*) {
        UiState s;
        if (!ui_snapshot(self, &s) || !s.enabled) return;
        if (s.kind == UiKind::kCheck) ui_write(self, [](UiState& x) { x.state = x.state ? 0 : 1; });
        if (s.kind == UiKind::kRadio) ui_write(self, [](UiState& x) { x.state = 1; });
        send_action(self);
    });
    M(control, "cell", +[](ObjcObject*, SEL) -> void* { return nullptr; });
    M(control, "currentEditor", +[](ObjcObject*, SEL) -> void* { return nullptr; });
    for (const char* sel : {"setControlSize:", "setLineBreakMode:", "setUsesSingleLineMode:", "setRefusesFirstResponder:",
                            "setHighlighted:", "setAllowsExpansionToolTips:", "setBaseWritingDirection:", "setFormatter:",
                            "setTruncatesLastVisibleLine:", "setIgnoresMultiClick:", "setAllowsDefaultTighteningForTruncation:"}) {
        M(control, sel, +[](ObjcObject*, SEL, int64_t) {});
    }
    M(control, "controlSize", +[](ObjcObject*, SEL) -> int64_t { return 0; });
    M(control, "lineBreakMode", +[](ObjcObject*, SEL) -> int64_t { return 0; });
    M(control, "formatter", +[](ObjcObject*, SEL) -> void* { return nullptr; });
    M(control, "acceptsFirstResponder", +[](ObjcObject*, SEL) -> bool { return true; });

    // --- NSTextField, NSSecureTextField -------------------------------------------------------------------------------
    ObjcClass* tf = g_cls_textfield;
    static void* (*const s_field)(ObjcClass*, void*, bool, bool) = +[](ObjcClass* c, void* text, bool label, bool wraps) -> void* {
        void* f = fw_msg(fw_msg(c, "alloc"), "initWithFrame:", NSRect{0.0, 0.0, 0.0, 0.0});
        if (!f) return nullptr;
        const std::string t = attr_text(text);
        ui_write(f, [&t, label, wraps](UiState& s) {
            s.text = t;
            if (label) {
                s.kind = UiKind::kLabel;
                s.editable = s.selectable = s.bezeled = s.draws_bg = false;
                s.lines = wraps ? 0 : 1;
            }
        });
        fw_msg<void>(f, "sizeToFit");
        return objc::autorelease_object(static_cast<ObjcObject*>(f));
    };
    CM(tf, "textFieldWithString:", +[](ObjcClass* c, SEL, void* s) -> void* { return s_field(c, s, false, false); });
    CM(tf, "labelWithString:", +[](ObjcClass* c, SEL, void* s) -> void* { return s_field(c, s, true, false); });
    CM(tf, "wrappingLabelWithString:", +[](ObjcClass* c, SEL, void* s) -> void* { return s_field(c, s, true, true); });
    CM(tf, "labelWithAttributedString:", +[](ObjcClass* c, SEL, void* s) -> void* { return s_field(c, s, true, true); });
    M(tf, "placeholderString", +[](ObjcObject* self, SEL) -> void* {
        UiState s;
        return ui_snapshot(self, &s) && !s.placeholder.empty() ? new_text(s.placeholder) : nullptr;
    });
    M(tf, "setPlaceholderString:", +[](ObjcObject* self, SEL, void* t) {
        const std::string text = cf_string_utf8(t);
        ui_write(self, [&text](UiState& s) { s.placeholder = text; });
    });
    M(tf, "setPlaceholderAttributedString:", +[](ObjcObject* self, SEL, void* a) {
        const std::string text = attr_text(a);
        ui_write(self, [&text](UiState& s) { s.placeholder = text; });
    });
#define MLR_UI_BOOL(cls, getter, setter, field, fallback)                                                         \
    M(cls, getter, +[](ObjcObject* self, SEL) -> bool { return ui_read(self, fallback, [](const UiState& s) { return s.field; }); }); \
    M(cls, setter, +[](ObjcObject* self, SEL, bool v) {                                                            \
        ui_write(self, [v](UiState& s) {                                                                           \
            s.field = v;                                                                                           \
            if (s.kind == UiKind::kLabel && s.editable) s.kind = UiKind::kField;                                   \
        });                                                                                                        \
    });
    MLR_UI_BOOL(tf, "isEditable", "setEditable:", editable, true)
    MLR_UI_BOOL(tf, "isSelectable", "setSelectable:", selectable, true)
    MLR_UI_BOOL(tf, "isBezeled", "setBezeled:", bezeled, true)
    MLR_UI_BOOL(tf, "isBordered", "setBordered:", bordered, false)
    MLR_UI_BOOL(tf, "drawsBackground", "setDrawsBackground:", draws_bg, true)
#undef MLR_UI_BOOL
    M(tf, "textColor", +[](ObjcObject* self, SEL) -> void* { return ui_read(self, static_cast<void*>(nullptr), [](const UiState& s) { return s.color; }); });
    M(tf, "setTextColor:", +[](ObjcObject* self, SEL, void* c) { ui_keep(self, &UiState::color, c); });
    M(tf, "backgroundColor", +[](ObjcObject* self, SEL) -> void* { return ui_read(self, static_cast<void*>(nullptr), [](const UiState& s) { return s.background; }); });
    M(tf, "setBackgroundColor:", +[](ObjcObject* self, SEL, void* c) { ui_keep(self, &UiState::background, c); });
    M(tf, "delegate", +[](ObjcObject* self, SEL) -> void* { return ui_read(self, static_cast<void*>(nullptr), [](const UiState& s) { return s.delegate; }); });
    M(tf, "setDelegate:", +[](ObjcObject* self, SEL, void* d) { ui_write(self, [d](UiState& s) { s.delegate = d; }, false); });
    M(tf, "maximumNumberOfLines", +[](ObjcObject* self, SEL) -> int64_t { return ui_read(self, int64_t{0}, [](const UiState& s) { return s.lines; }); });
    M(tf, "setMaximumNumberOfLines:", +[](ObjcObject* self, SEL, int64_t n) { ui_write(self, [n](UiState& s) { s.lines = n; }, false); });
    for (const char* sel : {"selectText:", "setBezelStyle:", "setPreferredMaxLayoutWidth:", "setAllowsEditingTextAttributes:",
                            "setImportsGraphics:", "setAutomaticTextCompletionEnabled:", "setPlaceholderAttributedString:"}) {
        AM(tf, sel, +[](ObjcObject*, SEL, void*) {});
    }

    // --- NSComboBox ---------------------------------------------------------------------------------------------------
    ObjcClass* combo = g_cls_combobox;
    M(combo, "addItemWithObjectValue:", +[](ObjcObject* self, SEL, void* o) {
        const std::string t = cf_is_string(o) ? cf_string_utf8(o) : ns_describe(o);
        ui_write(self, [&t](UiState& s) { s.items.push_back(t); });
    });
    M(combo, "addItemsWithObjectValues:", +[](ObjcObject* self, SEL, void* list) {
        for (const std::string& t : strings_of(list)) ui_write(self, [&t](UiState& s) { s.items.push_back(t); });
    });
    M(combo, "insertItemWithObjectValue:atIndex:", +[](ObjcObject* self, SEL, void* o, int64_t i) {
        const std::string t = cf_string_utf8(o);
        ui_write(self, [&t, i](UiState& s) {
            const size_t at = std::min<size_t>(static_cast<size_t>(std::max<int64_t>(i, 0)), s.items.size());
            s.items.insert(s.items.begin() + static_cast<ptrdiff_t>(at), t);
            if (s.selected >= static_cast<int64_t>(at)) ++s.selected;
        });
    });
    M(combo, "removeAllItems", +[](ObjcObject* self, SEL) {
        ui_write(self, [](UiState& s) {
            s.items.clear();
            s.selected = -1;
        });
    });
    M(combo, "removeItemAtIndex:", +[](ObjcObject* self, SEL, int64_t i) {
        ui_write(self, [i](UiState& s) {
            if (i < 0 || static_cast<size_t>(i) >= s.items.size()) return;
            s.items.erase(s.items.begin() + i);
            if (s.selected == i) s.selected = -1;
            else if (s.selected > i) --s.selected;
        });
    });
    M(combo, "removeItemWithObjectValue:", +[](ObjcObject* self, SEL, void* o) {
        const std::string t = cf_string_utf8(o);
        const int64_t i = ui_read(self, int64_t{-1}, [&t](const UiState& s) {
            const auto at = std::find(s.items.begin(), s.items.end(), t);
            return at == s.items.end() ? int64_t{-1} : static_cast<int64_t>(at - s.items.begin());
        });
        if (i >= 0) fw_msg<void>(self, "removeItemAtIndex:", i);
    });
    M(combo, "numberOfItems", +[](ObjcObject* self, SEL) -> int64_t {
        return ui_read(self, int64_t{0}, [](const UiState& s) { return static_cast<int64_t>(s.items.size()); });
    });
    M(combo, "itemObjectValueAtIndex:", +[](ObjcObject* self, SEL, int64_t i) -> void* {
        UiState s;
        if (!ui_snapshot(self, &s) || i < 0 || static_cast<size_t>(i) >= s.items.size()) return nullptr;
        return new_text(s.items[static_cast<size_t>(i)]);
    });
    M(combo, "objectValues", +[](ObjcObject* self, SEL) -> void* {
        UiState s;
        ui_snapshot(self, &s);
        auto* a = new_owning_array();
        for (const std::string& t : s.items) a->items.push_back(make_nsstring(t));
        return objc::autorelease_object(a);
    });
    M(combo, "indexOfSelectedItem", +[](ObjcObject* self, SEL) -> int64_t { return ui_read(self, int64_t{-1}, [](const UiState& s) { return s.selected; }); });
    M(combo, "objectValueOfSelectedItem", +[](ObjcObject* self, SEL) -> void* {
        UiState s;
        if (!ui_snapshot(self, &s) || s.selected < 0 || static_cast<size_t>(s.selected) >= s.items.size()) return nullptr;
        return new_text(s.items[static_cast<size_t>(s.selected)]);
    });
    M(combo, "selectItemAtIndex:", +[](ObjcObject* self, SEL, int64_t i) {
        ui_write(self, [i](UiState& s) {
            if (i >= 0 && static_cast<size_t>(i) < s.items.size()) {
                s.selected = i;
                s.text = s.items[static_cast<size_t>(i)];
            } else {
                s.selected = -1;
            }
        });
    });
    M(combo, "deselectItemAtIndex:", +[](ObjcObject* self, SEL, int64_t i) {
        ui_write(self, [i](UiState& s) {
            if (s.selected == i) s.selected = -1;
        });
    });
    M(combo, "selectItemWithObjectValue:", +[](ObjcObject* self, SEL, void* o) {
        const std::string t = cf_string_utf8(o);
        ui_write(self, [&t](UiState& s) {
            const auto at = std::find(s.items.begin(), s.items.end(), t);
            s.selected = at == s.items.end() ? -1 : static_cast<int64_t>(at - s.items.begin());
            if (at != s.items.end()) s.text = t;
        });
    });
    M(combo, "indexOfItemWithObjectValue:", +[](ObjcObject* self, SEL, void* o) -> int64_t {
        const std::string t = cf_string_utf8(o);
        return ui_read(self, static_cast<int64_t>(kNsNotFound), [&t](const UiState& s) {
            const auto at = std::find(s.items.begin(), s.items.end(), t);
            return at == s.items.end() ? static_cast<int64_t>(kNsNotFound) : static_cast<int64_t>(at - s.items.begin());
        });
    });
    for (const char* sel : {"setNumberOfVisibleItems:", "setHasVerticalScroller:", "setUsesDataSource:", "setDataSource:",
                            "setCompletes:", "setButtonBordered:", "setItemHeight:", "setIntercellSpacing:", "scrollItemAtIndexToTop:",
                            "scrollItemAtIndexToVisible:"}) {
        AM(combo, sel, +[](ObjcObject*, SEL, void*) {});
    }
    for (const char* sel : {"noteNumberOfItemsChanged", "reloadData"}) AM(combo, sel, +[](ObjcObject* self, SEL) { (void)self; ui_dirty(); });

    // --- NSButton -----------------------------------------------------------------------------------------------------
    ObjcClass* button = g_cls_nsbutton;
    static void* (*const s_button)(ObjcClass*, void*, void*, SEL, UiKind) = +[](ObjcClass* c, void* title, void* target, SEL action, UiKind kind) -> void* {
        void* b = fw_msg(fw_msg(c, "alloc"), "initWithFrame:", NSRect{0.0, 0.0, 0.0, 0.0});
        if (!b) return nullptr;
        const std::string t = attr_text(title);
        ui_write(b, [&t, target, action, kind](UiState& s) {
            s.text = t;
            s.target = target;
            s.action = action;
            if (kind != UiKind::kButton) s.kind = kind;
        });
        fw_msg<void>(b, "sizeToFit");
        return objc::autorelease_object(static_cast<ObjcObject*>(b));
    };
    CM(button, "buttonWithTitle:target:action:", +[](ObjcClass* c, SEL, void* t, void* target, SEL a) -> void* { return s_button(c, t, target, a, UiKind::kButton); });
    CM(button, "checkboxWithTitle:target:action:", +[](ObjcClass* c, SEL, void* t, void* target, SEL a) -> void* { return s_button(c, t, target, a, UiKind::kCheck); });
    CM(button, "radioButtonWithTitle:target:action:", +[](ObjcClass* c, SEL, void* t, void* target, SEL a) -> void* { return s_button(c, t, target, a, UiKind::kRadio); });
    CM(button, "buttonWithImage:target:action:", +[](ObjcClass* c, SEL, void*, void* target, SEL a) -> void* { return s_button(c, nullptr, target, a, UiKind::kButton); });
    CM(button, "buttonWithTitle:image:target:action:", +[](ObjcClass* c, SEL, void* t, void*, void* target, SEL a) -> void* { return s_button(c, t, target, a, UiKind::kButton); });
    M(button, "title", +[](ObjcObject* self, SEL) -> void* {
        UiState s;
        ui_snapshot(self, &s);
        return new_text(s.text);
    });
    M(button, "setTitle:", +[](ObjcObject* self, SEL, void* t) {
        const std::string text = cf_string_utf8(t);
        ui_write(self, [&text](UiState& s) { s.text = text; });
    });
    M(button, "attributedTitle", +[](ObjcObject* self, SEL) -> void* {
        return objc::autorelease_object(static_cast<ObjcObject*>(fw_msg(fw_msg(g_cls_attr, "alloc"), "initWithString:", fw_msg(self, "title"))));
    });
    M(button, "setAttributedTitle:", +[](ObjcObject* self, SEL, void* a) {
        const std::string text = attr_text(a);
        ui_write(self, [&text](UiState& s) { s.text = text; });
    });
    M(button, "state", +[](ObjcObject* self, SEL) -> int64_t { return ui_read(self, int64_t{0}, [](const UiState& s) { return s.state; }); });
    M(button, "setState:", +[](ObjcObject* self, SEL, int64_t v) { ui_write(self, [v](UiState& s) { s.state = v; }); });
    M(button, "setButtonType:", +[](ObjcObject* self, SEL, int64_t type) {
        ui_write(self, [type](UiState& s) {
            if (s.kind == UiKind::kPopup) return;
            s.kind = type == 3 ? UiKind::kCheck : type == 4 ? UiKind::kRadio : UiKind::kButton;
        });
    });
    M(button, "keyEquivalent", +[](ObjcObject* self, SEL) -> void* {
        UiState s;
        ui_snapshot(self, &s);
        return new_text(s.key_equivalent);
    });
    M(button, "setKeyEquivalent:", +[](ObjcObject* self, SEL, void* k) {
        const std::string key = cf_string_utf8(k);
        ui_write(self, [&key](UiState& s) { s.key_equivalent = key; });
    });
    M(button, "image", +[](ObjcObject* self, SEL) -> void* { return ui_read(self, static_cast<void*>(nullptr), [](const UiState& s) { return s.image; }); });
    M(button, "setImage:", +[](ObjcObject* self, SEL, void* i) { ui_keep(self, &UiState::image, i); });
    for (const char* sel : {"setBezelStyle:", "setKeyEquivalentModifierMask:", "setImagePosition:", "setAllowsMixedState:",
                            "setBordered:", "setTransparent:", "setShowsBorderOnlyWhileMouseInside:", "setContentTintColor:",
                            "setAlternateTitle:", "setAlternateImage:", "setImageScaling:", "setHasDestructiveAction:",
                            "setSound:", "setBezelColor:", "setPeriodicDelay:interval:"}) {
        AM(button, sel, +[](ObjcObject*, SEL, void*) {});
    }
    AM(button, "bezelStyle", +[](ObjcObject*, SEL) -> int64_t { return 1; });
    AM(button, "allowsMixedState", +[](ObjcObject*, SEL) -> bool { return false; });
    AM(button, "isBordered", +[](ObjcObject*, SEL) -> bool { return true; });
    AM(button, "highlight:", +[](ObjcObject*, SEL, bool) {});

    // --- NSPopUpButton: its items are an NSMenu (frameworks_core_extra.inl) -------------------------------------------
    ObjcClass* popup = g_cls_popup;
    static void* (*const s_menu_of)(ObjcObject*) = +[](ObjcObject* self) -> void* {
        void* m = ui_read(self, static_cast<void*>(nullptr), [](const UiState& s) { return s.menu; });
        if (m) return m;
        m = fw_msg(fw_msg(objc::lookup_class("NSMenu"), "alloc"), "initWithTitle:", new_text(""));
        ui_keep(self, &UiState::menu, m);
        release_any(m);
        return m;
    };
    static int64_t (*const s_count)(ObjcObject*) = +[](ObjcObject* self) -> int64_t { return fw_msg<int64_t>(s_menu_of(self), "numberOfItems"); };
    M(popup, "initWithFrame:pullsDown:", +[](ObjcObject* self, SEL, NSRect r, bool) -> void* { return fw_msg(self, "initWithFrame:", r); });
    M(popup, "menu", +[](ObjcObject* self, SEL) -> void* { return s_menu_of(self); });
    M(popup, "setMenu:", +[](ObjcObject* self, SEL, void* m) {
        ui_keep(self, &UiState::menu, m);
        ui_write(self, [](UiState& s) { s.selected = -1; });
        if (s_count(self) > 0) fw_msg<void>(self, "selectItemAtIndex:", int64_t{0});
    });
    M(popup, "addItemWithTitle:", +[](ObjcObject* self, SEL, void* title) {
        fw_msg<void>(s_menu_of(self), "addItemWithTitle:action:keyEquivalent:", title, static_cast<const void*>(nullptr), new_text(""));
        ui_write(self, [](UiState& s) {
            if (s.selected < 0) s.selected = 0;  // the first item is the selected one, as in AppKit
        });
    });
    M(popup, "addItemsWithTitles:", +[](ObjcObject* self, SEL, void* titles) {
        for (const std::string& t : strings_of(titles)) fw_msg<void>(self, "addItemWithTitle:", new_text(t));
    });
    M(popup, "insertItemWithTitle:atIndex:", +[](ObjcObject* self, SEL, void* title, int64_t i) {
        void* item = fw_msg(fw_msg(objc::lookup_class("NSMenuItem"), "alloc"), "initWithTitle:action:keyEquivalent:", title,
                            static_cast<const void*>(nullptr), new_text(""));
        fw_msg<void>(s_menu_of(self), "insertItem:atIndex:", item, i);
        release_any(item);
        ui_write(self, [i](UiState& s) {
            if (s.selected < 0) s.selected = 0;
            else if (s.selected >= i) ++s.selected;
        });
    });
    M(popup, "removeAllItems", +[](ObjcObject* self, SEL) {
        fw_msg<void>(s_menu_of(self), "removeAllItems");
        ui_write(self, [](UiState& s) { s.selected = -1; });
    });
    M(popup, "removeItemAtIndex:", +[](ObjcObject* self, SEL, int64_t i) {
        fw_msg<void>(s_menu_of(self), "removeItemAtIndex:", i);
        const int64_t n = s_count(self);
        ui_write(self, [i, n](UiState& s) {
            if (s.selected > i || s.selected >= n) --s.selected;
            if (s.selected < 0 && n > 0) s.selected = 0;
        });
    });
    M(popup, "removeItemWithTitle:", +[](ObjcObject* self, SEL, void* title) {
        const int64_t i = fw_msg<int64_t>(self, "indexOfItemWithTitle:", title);
        if (i >= 0) fw_msg<void>(self, "removeItemAtIndex:", i);
    });
    M(popup, "numberOfItems", +[](ObjcObject* self, SEL) -> int64_t { return s_count(self); });
    M(popup, "itemArray", +[](ObjcObject* self, SEL) -> void* { return fw_msg(s_menu_of(self), "itemArray"); });
    M(popup, "itemTitles", +[](ObjcObject* self, SEL) -> void* {
        auto* a = new_owning_array();
        for (const std::string& t : menu_titles(s_menu_of(self))) a->items.push_back(make_nsstring(t));
        return objc::autorelease_object(a);
    });
    M(popup, "itemAtIndex:", +[](ObjcObject* self, SEL, int64_t i) -> void* { return fw_msg(s_menu_of(self), "itemAtIndex:", i); });
    M(popup, "itemTitleAtIndex:", +[](ObjcObject* self, SEL, int64_t i) -> void* {
        void* item = fw_msg(s_menu_of(self), "itemAtIndex:", i);
        return item ? fw_msg(item, "title") : new_text("");
    });
    M(popup, "itemWithTitle:", +[](ObjcObject* self, SEL, void* title) -> void* {
        const int64_t i = fw_msg<int64_t>(self, "indexOfItemWithTitle:", title);
        return i >= 0 ? fw_msg(s_menu_of(self), "itemAtIndex:", i) : nullptr;
    });
    M(popup, "lastItem", +[](ObjcObject* self, SEL) -> void* {
        const int64_t n = s_count(self);
        return n > 0 ? fw_msg(s_menu_of(self), "itemAtIndex:", n - 1) : nullptr;
    });
    M(popup, "indexOfItemWithTitle:", +[](ObjcObject* self, SEL, void* title) -> int64_t {
        const std::string t = cf_string_utf8(title);
        const std::vector<std::string> titles = menu_titles(s_menu_of(self));
        const auto at = std::find(titles.begin(), titles.end(), t);
        return at == titles.end() ? -1 : static_cast<int64_t>(at - titles.begin());
    });
    M(popup, "indexOfItemWithTag:", +[](ObjcObject* self, SEL, int64_t tag) -> int64_t {
        void* item = fw_msg(s_menu_of(self), "itemWithTag:", tag);
        return item ? fw_msg<int64_t>(s_menu_of(self), "indexOfItem:", item) : -1;
    });
    M(popup, "indexOfItem:", +[](ObjcObject* self, SEL, void* item) -> int64_t { return fw_msg<int64_t>(s_menu_of(self), "indexOfItem:", item); });
    M(popup, "indexOfItemWithRepresentedObject:", +[](ObjcObject* self, SEL, void* o) -> int64_t {
        const int64_t n = s_count(self);
        for (int64_t i = 0; i < n; ++i) {
            void* item = fw_msg(s_menu_of(self), "itemAtIndex:", i);
            void* r = item ? fw_msg(item, "representedObject") : nullptr;
            if (r == o || (r && o && objects_equal(r, o))) return i;
        }
        return -1;
    });
    M(popup, "selectItemAtIndex:", +[](ObjcObject* self, SEL, int64_t i) {
        const int64_t n = s_count(self);
        ui_write(self, [i, n](UiState& s) { s.selected = i >= 0 && i < n ? i : -1; });
    });
    M(popup, "selectItem:", +[](ObjcObject* self, SEL, void* item) {
        fw_msg<void>(self, "selectItemAtIndex:", item ? fw_msg<int64_t>(s_menu_of(self), "indexOfItem:", item) : int64_t{-1});
    });
    M(popup, "selectItemWithTitle:", +[](ObjcObject* self, SEL, void* title) {
        fw_msg<void>(self, "selectItemAtIndex:", fw_msg<int64_t>(self, "indexOfItemWithTitle:", title));
    });
    M(popup, "selectItemWithTag:", +[](ObjcObject* self, SEL, int64_t tag) -> bool {
        const int64_t i = fw_msg<int64_t>(self, "indexOfItemWithTag:", tag);
        if (i < 0) return false;
        fw_msg<void>(self, "selectItemAtIndex:", i);
        return true;
    });
    M(popup, "indexOfSelectedItem", +[](ObjcObject* self, SEL) -> int64_t { return ui_read(self, int64_t{-1}, [](const UiState& s) { return s.selected; }); });
    M(popup, "selectedItem", +[](ObjcObject* self, SEL) -> void* {
        const int64_t i = ui_read(self, int64_t{-1}, [](const UiState& s) { return s.selected; });
        return i >= 0 ? fw_msg(s_menu_of(self), "itemAtIndex:", i) : nullptr;
    });
    M(popup, "selectedTag", +[](ObjcObject* self, SEL) -> int64_t {
        void* item = fw_msg(self, "selectedItem");
        return item ? fw_msg<int64_t>(item, "tag") : -1;
    });
    M(popup, "titleOfSelectedItem", +[](ObjcObject* self, SEL) -> void* {
        void* item = fw_msg(self, "selectedItem");
        return item ? fw_msg(item, "title") : nullptr;
    });
    M(popup, "title", +[](ObjcObject* self, SEL) -> void* {
        void* t = fw_msg(self, "titleOfSelectedItem");
        return t ? t : new_text("");
    });
    M(popup, "setTitle:", +[](ObjcObject* self, SEL, void* title) {
        if (fw_msg<int64_t>(self, "indexOfItemWithTitle:", title) < 0) fw_msg<void>(self, "addItemWithTitle:", title);
        fw_msg<void>(self, "selectItemWithTitle:", title);
    });
    for (const char* sel : {"setPullsDown:", "setAutoenablesItems:", "setPreferredEdge:", "synchronizeTitleAndSelectedItem"}) {
        AM(popup, sel, +[](ObjcObject*, SEL, void*) {});
    }
    AM(popup, "pullsDown", +[](ObjcObject*, SEL) -> bool { return false; });

    // --- NSSlider -----------------------------------------------------------------------------------------------------
    ObjcClass* slider = g_cls_slider;
    CM(slider, "sliderWithValue:minValue:maxValue:target:action:", +[](ObjcClass* c, SEL, double v, double lo, double hi, void* target, SEL a) -> void* {
        void* s = fw_msg(fw_msg(c, "alloc"), "initWithFrame:", NSRect{0.0, 0.0, 160.0, 24.0});
        if (!s) return nullptr;
        ui_write(s, [=](UiState& x) {
            x.min = lo;
            x.max = hi;
            x.value = std::clamp(v, std::min(lo, hi), std::max(lo, hi));
            x.target = target;
            x.action = a;
        });
        return objc::autorelease_object(static_cast<ObjcObject*>(s));
    });
    CM(slider, "sliderWithTarget:action:", +[](ObjcClass* c, SEL, void* target, SEL a) -> void* {
        return fw_msg(c, "sliderWithValue:minValue:maxValue:target:action:", 0.0, 0.0, 1.0, target, static_cast<const void*>(a));
    });
    for (ObjcClass* c : {slider, g_cls_progress}) {
        M(c, "minValue", +[](ObjcObject* self, SEL) -> double { return ui_read(self, 0.0, [](const UiState& s) { return s.min; }); });
        M(c, "maxValue", +[](ObjcObject* self, SEL) -> double { return ui_read(self, 1.0, [](const UiState& s) { return s.max; }); });
        M(c, "setMinValue:", +[](ObjcObject* self, SEL, double v) { ui_write(self, [v](UiState& s) { s.min = v; }); });
        M(c, "setMaxValue:", +[](ObjcObject* self, SEL, double v) { ui_write(self, [v](UiState& s) { s.max = v; }); });
    }
    M(slider, "numberOfTickMarks", +[](ObjcObject* self, SEL) -> int64_t { return ui_read(self, int64_t{0}, [](const UiState& s) { return s.ticks; }); });
    M(slider, "setNumberOfTickMarks:", +[](ObjcObject* self, SEL, int64_t n) { ui_write(self, [n](UiState& s) { s.ticks = std::max<int64_t>(n, 0); }); });
    M(slider, "allowsTickMarkValuesOnly", +[](ObjcObject* self, SEL) -> bool { return ui_read(self, false, [](const UiState& s) { return s.ticks_only; }); });
    M(slider, "setAllowsTickMarkValuesOnly:", +[](ObjcObject* self, SEL, bool b) { ui_write(self, [b](UiState& s) { s.ticks_only = b; }); });
    M(slider, "tickMarkValueAtIndex:", +[](ObjcObject* self, SEL, int64_t i) -> double {
        return ui_read(self, 0.0, [i](const UiState& s) {
            return s.ticks > 1 ? s.min + (s.max - s.min) * static_cast<double>(i) / static_cast<double>(s.ticks - 1) : s.min;
        });
    });
    M(slider, "closestTickMarkValueToValue:", +[](ObjcObject* self, SEL, double v) -> double {
        return ui_read(self, v, [v](const UiState& s) {
            if (s.ticks < 2 || s.max == s.min) return v;
            const double step = (s.max - s.min) / static_cast<double>(s.ticks - 1);
            return s.min + std::round((v - s.min) / step) * step;
        });
    });
    for (const char* sel : {"setTickMarkPosition:", "setSliderType:", "setVertical:", "setAltIncrementValue:", "setTrackFillColor:",
                            "setKnobThickness:"}) {
        AM(slider, sel, +[](ObjcObject*, SEL, void*) {});
    }

    // --- NSProgressIndicator ------------------------------------------------------------------------------------------
    ObjcClass* progress = g_cls_progress;
    M(progress, "doubleValue", +[](ObjcObject* self, SEL) -> double { return ui_read(self, 0.0, [](const UiState& s) { return s.value; }); });
    M(progress, "setDoubleValue:", +[](ObjcObject* self, SEL, double v) { ui_write(self, [v](UiState& s) { s.value = v; }); });
    M(progress, "incrementBy:", +[](ObjcObject* self, SEL, double d) { ui_write(self, [d](UiState& s) { s.value += d; }); });
    M(progress, "isIndeterminate", +[](ObjcObject* self, SEL) -> bool { return ui_read(self, true, [](const UiState& s) { return s.indeterminate; }); });
    M(progress, "setIndeterminate:", +[](ObjcObject* self, SEL, bool b) { ui_write(self, [b](UiState& s) { s.indeterminate = b; }); });
    M(progress, "startAnimation:", +[](ObjcObject* self, SEL, void*) { ui_write(self, [](UiState& s) { s.animating = true; }); });
    M(progress, "stopAnimation:", +[](ObjcObject* self, SEL, void*) { ui_write(self, [](UiState& s) { s.animating = false; }); });
    for (const char* sel : {"setStyle:", "setUsesThreadedAnimation:", "setDisplayedWhenStopped:", "setControlSize:", "setBezeled:",
                            "setControlTint:"}) {
        AM(progress, sel, +[](ObjcObject*, SEL, void*) {});
    }
    AM(progress, "style", +[](ObjcObject*, SEL) -> int64_t { return 0; });

    // --- NSBox --------------------------------------------------------------------------------------------------------
    ObjcClass* box = g_cls_box;
    M(box, "boxType", +[](ObjcObject* self, SEL) -> int64_t { return ui_read(self, int64_t{0}, [](const UiState& s) { return s.box_type; }); });
    M(box, "setBoxType:", +[](ObjcObject* self, SEL, int64_t t) { ui_write(self, [t](UiState& s) { s.box_type = t; }); });
    M(box, "title", +[](ObjcObject* self, SEL) -> void* {
        UiState s;
        ui_snapshot(self, &s);
        return new_text(s.text);
    });
    M(box, "setTitle:", +[](ObjcObject* self, SEL, void* t) {
        const std::string text = cf_string_utf8(t);
        ui_write(self, [&text](UiState& s) { s.text = text; });
    });
    M(box, "contentView", +[](ObjcObject* self, SEL) -> void* {
        void* v = ui_read(self, static_cast<void*>(nullptr), [](const UiState& s) { return s.document; });
        if (v) return v;
        UiState s;
        ui_snapshot(self, &s);
        v = fw_msg(fw_msg(g_cls_nsview, "alloc"), "initWithFrame:", NSRect{0.0, 0.0, s.frame.w, s.frame.h});
        ui_add_subview(self, v, 1, nullptr);
        release_any(v);
        ui_write(self, [v](UiState& x) { x.document = v; }, false);
        return v;
    });
    M(box, "setContentView:", +[](ObjcObject* self, SEL, void* v) {
        void* old = ui_read(self, static_cast<void*>(nullptr), [](const UiState& s) { return s.document; });
        if (old && old != v) ui_remove_from_parent(old);
        if (v) ui_add_subview(self, v, 1, nullptr);
        ui_write(self, [v](UiState& s) { s.document = v; });
    });
    for (const char* sel : {"setTitlePosition:", "setBorderType:", "setBorderColor:", "setFillColor:", "setTransparent:",
                            "setBorderWidth:", "setCornerRadius:", "setTitleFont:"}) {
        AM(box, sel, +[](ObjcObject*, SEL, void*) {});
    }
    AM(box, "setContentViewMargins:", +[](ObjcObject*, SEL, NSSize) {});

    // --- NSScrollView, NSClipView -------------------------------------------------------------------------------------
    ObjcClass* scroll = g_cls_scrollview;
    ObjcClass* clip = g_cls_clipview;
    static void* (*const s_clip_of)(ObjcObject*) = +[](ObjcObject* self) -> void* {
        void* c = ui_read(self, static_cast<void*>(nullptr), [](const UiState& s) { return s.document; });
        if (c) return c;
        UiState s;
        ui_snapshot(self, &s);
        c = fw_msg(fw_msg(g_cls_clipview, "alloc"), "initWithFrame:", NSRect{0.0, 0.0, s.frame.w, s.frame.h});
        ui_add_subview(self, c, 1, nullptr);
        release_any(c);
        ui_write(self, [c](UiState& x) { x.document = c; }, false);
        return c;
    };
    M(scroll, "contentView", +[](ObjcObject* self, SEL) -> void* { return s_clip_of(self); });
    M(scroll, "setContentView:", +[](ObjcObject* self, SEL, void* c) {
        void* old = ui_read(self, static_cast<void*>(nullptr), [](const UiState& s) { return s.document; });
        if (old && old != c) ui_remove_from_parent(old);
        if (c) ui_add_subview(self, c, 1, nullptr);
        ui_write(self, [c](UiState& s) { s.document = c; });
    });
    M(scroll, "documentView", +[](ObjcObject* self, SEL) -> void* { return fw_msg(s_clip_of(self), "documentView"); });
    M(scroll, "setDocumentView:", +[](ObjcObject* self, SEL, void* d) { fw_msg<void>(s_clip_of(self), "setDocumentView:", d); });
    M(scroll, "contentSize", +[](ObjcObject* self, SEL) -> NSSize {
        const NSRect r = fw_msg<NSRect>(self, "frame");
        return {r.w, r.h};
    });
    M(clip, "documentView", +[](ObjcObject* self, SEL) -> void* { return ui_read(self, static_cast<void*>(nullptr), [](const UiState& s) { return s.document; }); });
    M(clip, "setDocumentView:", +[](ObjcObject* self, SEL, void* d) {
        void* old = ui_read(self, static_cast<void*>(nullptr), [](const UiState& s) { return s.document; });
        if (old && old != d) ui_remove_from_parent(old);
        if (d) ui_add_subview(self, d, 1, nullptr);
        ui_write(self, [d](UiState& s) { s.document = d; });
    });
    for (const char* sel : {"setHasVerticalScroller:", "setHasHorizontalScroller:", "setBorderType:", "setDrawsBackground:",
                            "setAutohidesScrollers:", "setScrollerStyle:", "setBackgroundColor:", "setVerticalScrollElasticity:",
                            "setHorizontalScrollElasticity:", "setAutomaticallyAdjustsContentInsets:", "setScrollerKnobStyle:",
                            "setAllowsMagnification:", "reflectScrolledClipView:", "setLineScroll:", "setVerticalScroller:",
                            "setHorizontalScroller:", "flashScrollers"}) {
        AM(scroll, sel, +[](ObjcObject*, SEL, void*) {});
    }
    for (const char* sel : {"verticalScroller", "horizontalScroller"}) AM(scroll, sel, +[](ObjcObject*, SEL) -> void* { return nullptr; });
    for (const char* sel : {"scrollToPoint:"}) AM(clip, sel, +[](ObjcObject*, SEL, NSPoint) {});
    for (const char* sel : {"setDrawsBackground:", "setBackgroundColor:", "setCopiesOnScroll:"}) AM(clip, sel, +[](ObjcObject*, SEL, void*) {});

    // --- NSTextView ---------------------------------------------------------------------------------------------------
    ObjcClass* tv = g_cls_textview;
    static void* (*const s_storage_of)(ObjcObject*) = +[](ObjcObject* self) -> void* {
        void* st = ui_read(self, static_cast<void*>(nullptr), [](const UiState& s) { return s.storage; });
        if (st) return st;
        st = fw_msg(fw_msg(g_cls_textstorage, "alloc"), "init");
        if (!st) return nullptr;
        {
            std::lock_guard lock(g_ui_mtx);
            UiState& s = g_ui[self];
            if (s.storage) {
                release_any(st);
                return s.storage;
            }
            s.storage = st;
            static_cast<AttrObj*>(st)->owner = self;
        }
        return st;
    };
    M(tv, "textStorage", +[](ObjcObject* self, SEL) -> void* { return s_storage_of(self); });
    M(tv, "string", +[](ObjcObject* self, SEL) -> void* { return new_text(attr_text(s_storage_of(self))); });
    M(tv, "setString:", +[](ObjcObject* self, SEL, void* t) {
        void* st = s_storage_of(self);
        if (!st) return;
        {
            std::lock_guard lock(g_attr_mtx);
            static_cast<AttrObj*>(st)->text = cf_string_utf8(t);
        }
        ui_dirty();
    });
    M(tv, "insertText:", +[](ObjcObject* self, SEL, void* t) {
        void* st = s_storage_of(self);
        if (!st) return;
        {
            std::lock_guard lock(g_attr_mtx);
            static_cast<AttrObj*>(st)->text += attr_text(t);
        }
        ui_dirty();
    });
    M(tv, "isEditable", +[](ObjcObject* self, SEL) -> bool { return ui_read(self, true, [](const UiState& s) { return s.editable; }); });
    M(tv, "setEditable:", +[](ObjcObject* self, SEL, bool b) { ui_write(self, [b](UiState& s) { s.editable = b; }); });
    M(tv, "isSelectable", +[](ObjcObject* self, SEL) -> bool { return ui_read(self, true, [](const UiState& s) { return s.selectable; }); });
    M(tv, "setSelectable:", +[](ObjcObject* self, SEL, bool b) { ui_write(self, [b](UiState& s) { s.selectable = b; }, false); });
    M(tv, "font", +[](ObjcObject* self, SEL) -> void* { return ui_read(self, static_cast<void*>(nullptr), [](const UiState& s) { return s.font; }); });
    M(tv, "setFont:", +[](ObjcObject* self, SEL, void* f) { ui_keep(self, &UiState::font, f); });
    M(tv, "textColor", +[](ObjcObject* self, SEL) -> void* { return ui_read(self, static_cast<void*>(nullptr), [](const UiState& s) { return s.color; }); });
    M(tv, "setTextColor:", +[](ObjcObject* self, SEL, void* c) { ui_keep(self, &UiState::color, c); });
    M(tv, "delegate", +[](ObjcObject* self, SEL) -> void* { return ui_read(self, static_cast<void*>(nullptr), [](const UiState& s) { return s.delegate; }); });
    M(tv, "setDelegate:", +[](ObjcObject* self, SEL, void* d) { ui_write(self, [d](UiState& s) { s.delegate = d; }, false); });
    for (const char* sel : {"textContainer", "layoutManager", "enclosingScrollView"}) {
        M(tv, sel, +[](ObjcObject*, SEL) -> void* { return nullptr; });
    }
    M(tv, "enclosingScrollView", +[](ObjcObject* self, SEL) -> void* {
        const void* v = self;
        for (int depth = 0; v && depth < 8; ++depth) {
            v = ui_read(v, static_cast<void*>(nullptr), [](const UiState& s) { return s.parent; });
            if (v && class_is_kind(objc::object_class(v), g_cls_scrollview)) return const_cast<void*>(v);
        }
        return nullptr;
    });
    M(tv, "didChangeText", +[](ObjcObject*, SEL) { ui_dirty(); });
    M(tv, "scrollRangeToVisible:", +[](ObjcObject*, SEL, NsRange) {});
    M(tv, "setSelectedRange:", +[](ObjcObject*, SEL, NsRange) {});
    M(tv, "selectedRange", +[](ObjcObject*, SEL) -> NsRange { return {0, 0}; });
    for (const char* sel : {"scrollToEndOfDocument:", "scrollToBeginningOfDocument:", "setRichText:", "setDrawsBackground:",
                            "setBackgroundColor:", "setVerticallyResizable:", "setHorizontallyResizable:", "setUsesFontPanel:",
                            "setAutomaticQuoteSubstitutionEnabled:", "setAutomaticDashSubstitutionEnabled:",
                            "setAutomaticSpellingCorrectionEnabled:", "setContinuousSpellCheckingEnabled:", "setAllowsUndo:",
                            "setAutomaticLinkDetectionEnabled:", "setDisplaysLinkToolTips:", "setLinkTextAttributes:",
                            "setTypingAttributes:", "setInsertionPointColor:", "setUsesFindBar:", "setGrammarCheckingEnabled:",
                            "setAutomaticTextReplacementEnabled:", "setDefaultParagraphStyle:", "setAlignment:",
                            "setImportsGraphics:", "setSmartInsertDeleteEnabled:"}) {
        AM(tv, sel, +[](ObjcObject*, SEL, void*) {});
    }
    AM(tv, "setTextContainerInset:", +[](ObjcObject*, SEL, NSSize) {});
    AM(tv, "setMaxSize:", +[](ObjcObject*, SEL, NSSize) {});
    AM(tv, "setMinSize:", +[](ObjcObject*, SEL, NSSize) {});

    // --- NSImageView --------------------------------------------------------------------------------------------------
    ObjcClass* iv = g_cls_imageview;
    CM(iv, "imageViewWithImage:", +[](ObjcClass* c, SEL, void* img) -> void* {
        void* v = fw_msg(fw_msg(c, "alloc"), "initWithFrame:", NSRect{0.0, 0.0, 0.0, 0.0});
        if (v) ui_keep(v, &UiState::image, img);
        return v ? objc::autorelease_object(static_cast<ObjcObject*>(v)) : nullptr;
    });
    M(iv, "image", +[](ObjcObject* self, SEL) -> void* { return ui_read(self, static_cast<void*>(nullptr), [](const UiState& s) { return s.image; }); });
    M(iv, "setImage:", +[](ObjcObject* self, SEL, void* i) { ui_keep(self, &UiState::image, i); });
    for (const char* sel : {"setImageScaling:", "setImageAlignment:", "setImageFrameStyle:", "setEditable:", "setAnimates:"}) {
        AM(iv, sel, +[](ObjcObject*, SEL, void*) {});
    }

    // --- NSFont -------------------------------------------------------------------------------------------------------
    ObjcClass* font = g_cls_nsfont;
    for (const char* sel : {"alloc", "allocWithZone:"}) CM(font, sel, +[](ObjcClass* c, SEL) -> void* { return objc::make_object<FontObj>(c); });
    for (const char* sel : {"systemFontOfSize:", "labelFontOfSize:", "messageFontOfSize:", "userFontOfSize:", "menuFontOfSize:",
                            "toolTipsFontOfSize:", "titleBarFontOfSize:", "paletteFontOfSize:", "menuBarFontOfSize:", "controlContentFontOfSize:"}) {
        CM(font, sel, +[](ObjcClass* c, SEL, double size) -> void* { return new_font(c, size, false, false, ""); });
    }
    CM(font, "boldSystemFontOfSize:", +[](ObjcClass* c, SEL, double size) -> void* { return new_font(c, size, true, false, ""); });
    CM(font, "userFixedPitchFontOfSize:", +[](ObjcClass* c, SEL, double size) -> void* { return new_font(c, size, false, true, "Menlo"); });
    for (const char* sel : {"systemFontOfSize:weight:", "monospacedDigitSystemFontOfSize:weight:", "monospacedSystemFontOfSize:weight:"}) {
        CM(font, sel, +[](ObjcClass* c, SEL s, double size, double weight) -> void* {
            const bool mono = std::strstr(s, "monospacedSystem") != nullptr;
            return new_font(c, size, weight >= 0.3, mono, mono ? "Menlo" : "");
        });
    }
    CM(font, "fontWithName:size:", +[](ObjcClass* c, SEL, void* name, double size) -> void* {
        const std::string n = cf_string_utf8(name);
        std::string lower = n;
        for (char& ch : lower) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return new_font(c, size, lower.find("bold") != std::string::npos || lower.find("heavy") != std::string::npos,
                        lower.find("mono") != std::string::npos || lower.find("menlo") != std::string::npos ||
                            lower.find("courier") != std::string::npos,
                        n);
    });
    CM(font, "systemFontSize", +[](ObjcClass*, SEL) -> double { return 13.0; });
    CM(font, "smallSystemFontSize", +[](ObjcClass*, SEL) -> double { return 11.0; });
    CM(font, "labelFontSize", +[](ObjcClass*, SEL) -> double { return 10.0; });
    CM(font, "systemFontSizeForControlSize:", +[](ObjcClass*, SEL, int64_t size) -> double { return size == 1 ? 11.0 : size == 2 ? 9.0 : 13.0; });
    M(font, "pointSize", +[](FontObj* f, SEL) -> double { return f ? f->size : 13.0; });
    for (const char* sel : {"fontName", "familyName", "displayName"}) M(font, sel, +[](FontObj* f, SEL) -> void* { return new_text(f ? f->name : ""); });
    M(font, "isFixedPitch", +[](FontObj* f, SEL) -> bool { return f && f->fixed; });
    M(font, "ascender", +[](FontObj* f, SEL) -> double { return f ? f->size * 0.95 : 12.0; });
    M(font, "descender", +[](FontObj* f, SEL) -> double { return f ? -f->size * 0.24 : -3.0; });
    M(font, "capHeight", +[](FontObj* f, SEL) -> double { return f ? f->size * 0.7 : 9.0; });
    M(font, "xHeight", +[](FontObj* f, SEL) -> double { return f ? f->size * 0.52 : 7.0; });
    M(font, "leading", +[](FontObj*, SEL) -> double { return 0.0; });
    M(font, "fontDescriptor", +[](FontObj*, SEL) -> void* { return nullptr; });
    M(font, "boundingRectForFont", +[](FontObj* f, SEL) -> NSRect {
        const double s = f ? f->size : 13.0;
        return {0.0, -s * 0.24, s, s * 1.2};
    });
    M(font, "copy", +[](ObjcObject* self, SEL) -> void* { return retain_any(self); });
    M(font, "copyWithZone:", +[](ObjcObject* self, SEL, void*) -> void* { return retain_any(self); });
    for (const auto& [sym, value] : std::initializer_list<std::pair<const char*, double>>{
             {"_NSFontWeightUltraLight", -0.8}, {"_NSFontWeightThin", -0.6}, {"_NSFontWeightLight", -0.4},
             {"_NSFontWeightRegular", 0.0}, {"_NSFontWeightMedium", 0.23}, {"_NSFontWeightSemibold", 0.3},
             {"_NSFontWeightBold", 0.4}, {"_NSFontWeightHeavy", 0.56}, {"_NSFontWeightBlack", 0.62}}) {
        resolver.register_host_library_symbol("AppKit", sym, new double(value));
    }

    // --- NSColor ------------------------------------------------------------------------------------------------------
    ObjcClass* color = g_cls_nscolor;
    for (const char* sel : {"alloc", "allocWithZone:"}) CM(color, sel, +[](ObjcClass* c, SEL) -> void* { return objc::make_object<ColorObj>(c); });
    for (const char* sel : {"colorWithCalibratedRed:green:blue:alpha:", "colorWithDeviceRed:green:blue:alpha:", "colorWithSRGBRed:green:blue:alpha:",
                            "colorWithRed:green:blue:alpha:", "colorWithDisplayP3Red:green:blue:alpha:"}) {
        CM(color, sel, +[](ObjcClass* c, SEL, double r, double g, double b, double a) -> void* { return new_color(c, r, g, b, a); });
    }
    for (const char* sel : {"colorWithCalibratedWhite:alpha:", "colorWithWhite:alpha:", "colorWithDeviceWhite:alpha:",
                            "colorWithGenericGamma22White:alpha:"}) {
        CM(color, sel, +[](ObjcClass* c, SEL, double w, double a) -> void* { return new_color(c, w, w, w, a); });
    }
    for (const char* sel : {"colorWithCalibratedHue:saturation:brightness:alpha:", "colorWithHue:saturation:brightness:alpha:",
                            "colorWithDeviceHue:saturation:brightness:alpha:"}) {
        CM(color, sel, +[](ObjcClass* c, SEL, double h, double s, double v, double a) -> void* {
            const double hh = (h - std::floor(h)) * 6.0;
            const int i = static_cast<int>(hh);
            const double f = hh - i, p = v * (1 - s), q = v * (1 - s * f), t = v * (1 - s * (1 - f));
            const double rgb[6][3] = {{v, t, p}, {q, v, p}, {p, v, t}, {p, q, v}, {t, p, v}, {v, p, q}};
            return new_color(c, rgb[i % 6][0], rgb[i % 6][1], rgb[i % 6][2], a);
        });
    }
    CM(color, "colorWithCGColor:", +[](ObjcClass* c, SEL, void*) -> void* { return new_color(c, 0.0, 0.0, 0.0, 1.0); });
    CM(color, "colorNamed:", +[](ObjcClass* c, SEL, void*) -> void* { return new_color(c, 0.5, 0.5, 0.5, 1.0); });
    // Named colours: a dark appearance's values, as the launcher shows its forms dark.
    struct NamedColor {
        const char* sel;
        double r, g, b, a;
    };
    static const NamedColor kNamed[] = {
        {"blackColor", 0, 0, 0, 1}, {"whiteColor", 1, 1, 1, 1}, {"clearColor", 0, 0, 0, 0}, {"redColor", 1, 0, 0, 1},
        {"greenColor", 0, 1, 0, 1}, {"blueColor", 0, 0, 1, 1}, {"grayColor", 0.5, 0.5, 0.5, 1}, {"darkGrayColor", 1.0 / 3, 1.0 / 3, 1.0 / 3, 1},
        {"lightGrayColor", 2.0 / 3, 2.0 / 3, 2.0 / 3, 1}, {"yellowColor", 1, 1, 0, 1}, {"orangeColor", 1, 0.5, 0, 1},
        {"purpleColor", 0.5, 0, 0.5, 1}, {"brownColor", 0.6, 0.4, 0.2, 1}, {"cyanColor", 0, 1, 1, 1}, {"magentaColor", 1, 0, 1, 1},
        {"labelColor", 1, 1, 1, 0.85}, {"secondaryLabelColor", 1, 1, 1, 0.55}, {"tertiaryLabelColor", 1, 1, 1, 0.25},
        {"quaternaryLabelColor", 1, 1, 1, 0.1}, {"textColor", 1, 1, 1, 1}, {"textBackgroundColor", 0.12, 0.12, 0.12, 1},
        {"controlColor", 1, 1, 1, 0.25}, {"controlTextColor", 1, 1, 1, 0.85}, {"controlBackgroundColor", 0.12, 0.12, 0.12, 1},
        {"windowBackgroundColor", 0.19, 0.19, 0.19, 1}, {"selectedTextColor", 1, 1, 1, 1},
        {"selectedTextBackgroundColor", 0.25, 0.4, 0.6, 1}, {"linkColor", 0.2, 0.55, 1, 1}, {"separatorColor", 1, 1, 1, 0.1},
        {"gridColor", 0.1, 0.1, 0.1, 1}, {"headerTextColor", 1, 1, 1, 0.85}, {"placeholderTextColor", 1, 1, 1, 0.25},
        {"disabledControlTextColor", 1, 1, 1, 0.25}, {"underPageBackgroundColor", 0.16, 0.16, 0.16, 1},
        {"keyboardFocusIndicatorColor", 0.1, 0.5, 1, 0.5}, {"controlAccentColor", 0, 0.48, 1, 1},
        {"systemRedColor", 1, 0.27, 0.23, 1}, {"systemGreenColor", 0.2, 0.84, 0.29, 1}, {"systemBlueColor", 0.04, 0.52, 1, 1},
        {"systemOrangeColor", 1, 0.62, 0.04, 1}, {"systemYellowColor", 1, 0.84, 0.04, 1}, {"systemGrayColor", 0.6, 0.6, 0.62, 1},
        {"systemPinkColor", 1, 0.22, 0.37, 1}, {"systemPurpleColor", 0.75, 0.35, 0.95, 1}, {"systemTealColor", 0.35, 0.78, 0.98, 1},
        {"systemIndigoColor", 0.37, 0.36, 0.9, 1}, {"systemBrownColor", 0.67, 0.56, 0.41, 1},
        {"unemphasizedSelectedContentBackgroundColor", 0.27, 0.27, 0.27, 1}, {"alternateSelectedControlTextColor", 1, 1, 1, 1},
        {"selectedControlColor", 0.25, 0.4, 0.6, 1}, {"selectedMenuItemTextColor", 1, 1, 1, 1}, {"shadowColor", 0, 0, 0, 1},
        {"highlightColor", 0.7, 0.7, 0.7, 1}, {"scrollBarColor", 0.5, 0.5, 0.5, 1}, {"knobColor", 0.6, 0.6, 0.6, 1},
        {"windowFrameColor", 0.4, 0.4, 0.4, 1}, {"windowFrameTextColor", 1, 1, 1, 0.85}, {"controlHighlightColor", 0.3, 0.3, 0.3, 1},
        {"controlLightHighlightColor", 0.4, 0.4, 0.4, 1}, {"controlShadowColor", 0, 0, 0, 1}, {"controlDarkShadowColor", 0, 0, 0, 1},
        {"selectedContentBackgroundColor", 0, 0.35, 0.82, 1}, {"findHighlightColor", 1, 1, 0, 1}};
    for (const NamedColor& n : kNamed) {
        // Each its one object for the whole run, as AppKit's own.
        CM(color, n.sel, +[](ObjcClass* c, SEL sel) -> void* {
            static std::mutex s_mtx;
            static std::unordered_map<std::string, ObjcObject*> s_made;
            std::lock_guard lock(s_mtx);
            ObjcObject*& slot = s_made[sel];
            if (!slot) {
                for (const NamedColor& x : kNamed) {
                    if (std::strcmp(x.sel, sel) != 0) continue;
                    auto* o = objc::make_object<ColorObj>(c);
                    o->r = x.r;
                    o->g = x.g;
                    o->b = x.b;
                    o->a = x.a;
                    o->name = x.sel;
                    slot = o;
                }
            }
            return slot;
        });
    }
    M(color, "redComponent", +[](ColorObj* c, SEL) -> double { return c ? c->r : 0.0; });
    M(color, "greenComponent", +[](ColorObj* c, SEL) -> double { return c ? c->g : 0.0; });
    M(color, "blueComponent", +[](ColorObj* c, SEL) -> double { return c ? c->b : 0.0; });
    M(color, "alphaComponent", +[](ColorObj* c, SEL) -> double { return c ? c->a : 1.0; });
    M(color, "whiteComponent", +[](ColorObj* c, SEL) -> double { return c ? (c->r + c->g + c->b) / 3.0 : 0.0; });
    M(color, "numberOfComponents", +[](ColorObj*, SEL) -> int64_t { return 4; });
    M(color, "getRed:green:blue:alpha:", +[](ColorObj* c, SEL, double* r, double* g, double* b, double* a) {
        if (r) *r = c ? c->r : 0.0;
        if (g) *g = c ? c->g : 0.0;
        if (b) *b = c ? c->b : 0.0;
        if (a) *a = c ? c->a : 1.0;
    });
    M(color, "getWhite:alpha:", +[](ColorObj* c, SEL, double* w, double* a) {
        if (w) *w = c ? (c->r + c->g + c->b) / 3.0 : 0.0;
        if (a) *a = c ? c->a : 1.0;
    });
    M(color, "colorWithAlphaComponent:", +[](ColorObj* c, SEL, double a) -> void* {
        return c ? new_color(objc::lookup_class("NSColor"), c->r, c->g, c->b, a) : nullptr;
    });
    M(color, "blendedColorWithFraction:ofColor:", +[](ColorObj* c, SEL, double f, void* other) -> void* {
        if (!c) return nullptr;
        if (!is_color(other)) return c;
        const auto* o = static_cast<const ColorObj*>(other);
        return new_color(objc::lookup_class("NSColor"), c->r + (o->r - c->r) * f, c->g + (o->g - c->g) * f, c->b + (o->b - c->b) * f,
                         c->a + (o->a - c->a) * f);
    });
    for (const char* sel : {"colorUsingColorSpace:", "colorUsingColorSpaceName:", "colorUsingType:"}) {
        M(color, sel, +[](ObjcObject* self, SEL, void*) -> void* { return self; });
    }
    M(color, "colorSpaceName", +[](ColorObj*, SEL) -> void* { return new_text("NSCalibratedRGBColorSpace"); });
    M(color, "CGColor", +[](ColorObj*, SEL) -> void* { return nullptr; });
    for (const char* sel : {"set", "setFill", "setStroke"}) M(color, sel, +[](ColorObj*, SEL) {});
    M(color, "copy", +[](ObjcObject* self, SEL) -> void* { return retain_any(self); });
    M(color, "copyWithZone:", +[](ObjcObject* self, SEL, void*) -> void* { return retain_any(self); });

    // --- NSAttributedString, NSMutableAttributedString, NSTextStorage: their text; attributes are not kept ------------
    ObjcClass* attr = g_cls_attr;
    ObjcClass* mattr = g_cls_mattr;
    for (ObjcClass* c : {attr, mattr, g_cls_textstorage}) {
        for (const char* sel : {"alloc", "allocWithZone:"}) CM(c, sel, +[](ObjcClass* k, SEL) -> void* { return objc::make_object<AttrObj>(k); });
    }
    static void (*const s_attr_set)(void*, std::string) = +[](void* self, std::string text) {
        if (!self) return;
        const void* owner = nullptr;
        {
            std::lock_guard lock(g_attr_mtx);
            static_cast<AttrObj*>(self)->text = std::move(text);
        }
        {
            std::lock_guard lock(g_ui_mtx);
            owner = static_cast<AttrObj*>(self)->owner;
        }
        if (owner) ui_dirty();
    };
    M(attr, "init", +[](ObjcObject* self, SEL) -> void* { return self; });
    M(attr, "initWithString:", +[](ObjcObject* self, SEL, void* s) -> void* {
        s_attr_set(self, cf_string_utf8(s));
        return self;
    });
    M(attr, "initWithString:attributes:", +[](ObjcObject* self, SEL, void* s, void*) -> void* {
        s_attr_set(self, cf_string_utf8(s));
        return self;
    });
    M(attr, "initWithAttributedString:", +[](ObjcObject* self, SEL, void* a) -> void* {
        s_attr_set(self, attr_text(a));
        return self;
    });
    M(attr, "initWithRTF:documentAttributes:", +[](ObjcObject* self, SEL, void* data, void** doc) -> void* {
        if (doc) *doc = nullptr;
        s_attr_set(self, document_text(data));
        return self;
    });
    M(attr, "initWithHTML:documentAttributes:", +[](ObjcObject* self, SEL, void* data, void** doc) -> void* {
        if (doc) *doc = nullptr;
        s_attr_set(self, document_text(data));
        return self;
    });
    M(attr, "initWithData:options:documentAttributes:error:", +[](ObjcObject* self, SEL, void* data, void*, void** doc, void** error) -> void* {
        if (doc) *doc = nullptr;
        if (error) *error = nullptr;
        s_attr_set(self, document_text(data));
        return self;
    });
    M(attr, "string", +[](ObjcObject* self, SEL) -> void* { return new_text(attr_text(self)); });
    M(attr, "length", +[](ObjcObject* self, SEL) -> uint64_t { return utf8_to_utf16(attr_text(self)).size(); });
    M(attr, "attributedSubstringFromRange:", +[](ObjcObject* self, SEL, NsRange r) -> void* {
        const std::u16string u = utf8_to_utf16(attr_text(self));
        const NsRange c = clamp_range(r, u.size());
        auto* a = objc::make_object<AttrObj>(g_cls_attr);
        a->text = utf16_to_utf8(u.data() + c.location, c.length);
        return objc::autorelease_object(a);
    });
    for (const char* sel : {"copy", "mutableCopy"}) {
        M(attr, sel, +[](ObjcObject* self, SEL s) -> void* {
            auto* a = objc::make_object<AttrObj>(std::strcmp(s, "copy") == 0 ? g_cls_attr : g_cls_mattr);
            a->text = attr_text(self);
            return a;
        });
    }
    M(attr, "isEqualToAttributedString:", +[](ObjcObject* self, SEL, void* other) -> bool { return other && attr_text(self) == attr_text(other); });
    M(attr, "attribute:atIndex:effectiveRange:", +[](ObjcObject* self, SEL, void*, uint64_t, NsRange* r) -> void* {
        if (r) *r = {0, utf8_to_utf16(attr_text(self)).size()};
        return nullptr;
    });
    M(attr, "attributesAtIndex:effectiveRange:", +[](ObjcObject* self, SEL, uint64_t, NsRange* r) -> void* {
        if (r) *r = {0, utf8_to_utf16(attr_text(self)).size()};
        return objc::autorelease_object(new_dict());
    });
    // The block sees one run with no attributes, the whole range.
    M(attr, "enumerateAttributesInRange:options:usingBlock:", +[](ObjcObject* self, SEL, NsRange r, uint64_t, void* blk) {
        if (!blk) return;
        const NsRange c = clamp_range(r, utf8_to_utf16(attr_text(self)).size());
        if (!c.length) return;
        bool stop = false;
        invoke_block(blk, static_cast<void*>(objc::autorelease_object(new_dict())), c.location, c.length, &stop);
    });
    M(attr, "enumerateAttribute:inRange:options:usingBlock:", +[](ObjcObject* self, SEL, void*, NsRange r, uint64_t, void* blk) {
        if (!blk) return;
        const NsRange c = clamp_range(r, utf8_to_utf16(attr_text(self)).size());
        if (!c.length) return;
        bool stop = false;
        invoke_block(blk, static_cast<void*>(nullptr), c.location, c.length, &stop);
    });
    M(attr, "description", +[](ObjcObject* self, SEL) -> void* { return new_text(attr_text(self)); });
    // Changes.
    static void (*const s_replace)(void*, NsRange, const std::string&) = +[](void* self, NsRange r, const std::string& with) {
        std::u16string u = utf8_to_utf16(attr_text(self));
        const NsRange c = clamp_range(r, u.size());
        u.replace(c.location, c.length, utf8_to_utf16(with));
        s_attr_set(self, utf16_to_utf8(u.data(), u.size()));
    };
    M(mattr, "replaceCharactersInRange:withString:", +[](ObjcObject* self, SEL, NsRange r, void* s) { s_replace(self, r, cf_string_utf8(s)); });
    M(mattr, "replaceCharactersInRange:withAttributedString:", +[](ObjcObject* self, SEL, NsRange r, void* a) { s_replace(self, r, attr_text(a)); });
    M(mattr, "deleteCharactersInRange:", +[](ObjcObject* self, SEL, NsRange r) { s_replace(self, r, std::string()); });
    M(mattr, "insertAttributedString:atIndex:", +[](ObjcObject* self, SEL, void* a, uint64_t at) { s_replace(self, NsRange{at, 0}, attr_text(a)); });
    M(mattr, "appendAttributedString:", +[](ObjcObject* self, SEL, void* a) { s_attr_set(self, attr_text(self) + attr_text(a)); });
    M(mattr, "setAttributedString:", +[](ObjcObject* self, SEL, void* a) { s_attr_set(self, attr_text(a)); });
    M(mattr, "mutableString", +[](ObjcObject* self, SEL) -> void* {
        // A copy: what is changed in it does not come back here.
        return objc::autorelease_object(static_cast<ObjcObject*>(fw_msg(fw_msg(g_cls_nsmutablestring, "alloc"), "initWithString:", new_text(attr_text(self)))));
    });
    for (const char* sel : {"addAttribute:value:range:"}) {
        M(mattr, sel, +[](ObjcObject*, SEL, void*, void*, NsRange) {});
    }
    for (const char* sel : {"addAttributes:range:", "setAttributes:range:", "removeAttribute:range:"}) {
        M(mattr, sel, +[](ObjcObject*, SEL, void*, NsRange) {});
    }
    M(mattr, "beginEditing", +[](ObjcObject*, SEL) {});
    M(mattr, "endEditing", +[](ObjcObject* self, SEL) {
        bool owned = false;
        {
            std::lock_guard lock(g_ui_mtx);
            owned = static_cast<AttrObj*>(static_cast<void*>(self))->owner != nullptr;
        }
        if (owned) ui_dirty();
    });
    M(mattr, "fixAttributesInRange:", +[](ObjcObject*, SEL, NsRange) {});
    M(g_cls_textstorage, "setDelegate:", +[](ObjcObject*, SEL, void*) {});
    M(g_cls_textstorage, "layoutManagers", +[](ObjcObject*, SEL) -> void* { return objc::autorelease_object(new_array()); });

    // --- NSViewController: views of nibs in the NIBArchive format ------------------------------------------------------
    ObjcClass* vc = objc::lookup_class("NSViewController");
    g_old_vc_load_view = find_imp(vc, objc::register_selector("loadView"));
    M(vc, "loadView", +[](ObjcObject* self, SEL) {
        std::string nib;
        {
            std::lock_guard lock(g_vc_nib_mtx);
            if (const auto it = g_vc_nibs.find(self); it != g_vc_nibs.end()) nib = it->second;
        }
        if (nib.empty()) nib = nib_path(objc_class_name(self));
        // Only a nib with controls: a game's view (an MTKView in a NIBArchive nib) is made as before.
        const std::string bytes = nib_archive_bytes(nib);
        const NibArchive archive(bytes);
        if (!bytes.empty() && (!archive.ok() || archive.has_controls())) {
            const std::string name = nib.substr(nib.rfind('/') + 1);
            if (archive.ok()) {
                if (void* v = NibBuilder(archive, self, name).build()) {
                    fw_msg<void>(self, "setView:", v);
                    release_any(v);
                    return;
                }
            }
            MLR_LOGW(kTag, "Nib '%s': a NIBArchive that could not be read (%zu bytes)", name.c_str(), bytes.size());
        }
        if (g_old_vc_load_view) call_imp(g_old_vc_load_view, self, "loadView");
    });

    // --- NSTask: ditto and xattr run here -----------------------------------------------------------------------------
    ObjcClass* task = objc::lookup_class("NSTask");
    if (task) {
        g_old_task_launch = find_imp(task, objc::register_selector("launch"));
        g_old_task_launch_error = find_imp(task, objc::register_selector("launchAndReturnError:"));
        CM(task, "alloc", +[](ObjcClass* c, SEL) -> void* {
            auto* t = objc::make_object<TaskObj>(c);
            std::lock_guard lock(g_task_mtx);
            g_task_runs.erase(t);  // of an earlier task at the same address
            return t;
        });
        M(task, "launch", +[](TaskObj* t, SEL) {
            if (task_run_here(t)) return;
            if (g_old_task_launch) call_imp(g_old_task_launch, t, "launch");
        });
        M(task, "launchAndReturnError:", +[](TaskObj* t, SEL, void** error) -> bool {
            if (task_run_here(t)) {
                if (error) *error = nullptr;
                return true;
            }
            return g_old_task_launch_error ? call_imp<bool>(g_old_task_launch_error, t, "launchAndReturnError:", error) : false;
        });
        M(task, "isRunning", +[](TaskObj* t, SEL) -> bool { return task_run_of(t).running; });
        M(task, "terminationStatus", +[](TaskObj* t, SEL) -> int {
            const TaskRun r = task_run_of(t);
            return r.started ? r.status : 127;
        });
        M(task, "processIdentifier", +[](TaskObj* t, SEL) -> int { return task_run_of(t).pid; });
        M(task, "waitUntilExit", +[](TaskObj* t, SEL) {
            std::unique_lock lock(g_task_mtx);
            g_task_cv.wait(lock, [t] {
                const auto it = g_task_runs.find(t);
                return it == g_task_runs.end() || !it->second.running;
            });
        });
        CM(task, "launchedTaskWithLaunchPath:arguments:", +[](ObjcClass* c, SEL, void* path, void* args) -> void* {
            auto* t = static_cast<TaskObj*>(fw_msg(c, "alloc"));
            t->path = cf_string_utf8(path);
            t->arguments = retain_any(args);
            fw_msg<void>(t, "launch");
            return objc::autorelease_object(t);
        });
        CM(task, "launchedTaskWithExecutableURL:arguments:error:terminationHandler:", +[](ObjcClass* c, SEL, void* url, void* args, void** error, void* handler) -> void* {
            auto* t = static_cast<TaskObj*>(fw_msg(c, "alloc"));
            t->path = url_path(url);
            t->arguments = retain_any(args);
            t->handler = handler ? darwin_Block_copy(handler) : nullptr;
            if (!fw_msg<bool>(t, "launchAndReturnError:", error)) {
                objc::release_object(t);
                return nullptr;
            }
            return objc::autorelease_object(t);
        });
    }

    // --- NSWorkspace: another app, started by the launcher once this one has ended ------------------------------------
    g_cls_running_app = cls_or_new("NSRunningApplication", nsobj, sizeof(RunningAppObj));
    CM(g_cls_running_app, "currentApplication", +[](ObjcClass* c, SEL) -> void* {
        static RunningAppObj* const s_self = [c] {
            auto* r = objc::make_object<RunningAppObj>(c);
            r->path = cf_string_utf8(fw_msg(fw_msg(objc::lookup_class("NSBundle"), "mainBundle"), "bundlePath"));
            r->pid = static_cast<int>(::getpid());
            return r;
        }();
        return s_self;
    });
    M(g_cls_running_app, "processIdentifier", +[](RunningAppObj* r, SEL) -> int { return r ? r->pid : -1; });
    M(g_cls_running_app, "bundleURL", +[](RunningAppObj* r, SEL) -> void* {
        return r ? fw_msg(g_cls_nsurl, "fileURLWithPath:", new_text(r->path)) : nullptr;
    });
    M(g_cls_running_app, "executableURL", +[](RunningAppObj* r, SEL) -> void* {
        return r ? fw_msg(g_cls_nsurl, "fileURLWithPath:", new_text(r->path)) : nullptr;
    });
    M(g_cls_running_app, "bundleIdentifier", +[](RunningAppObj*, SEL) -> void* { return nullptr; });
    M(g_cls_running_app, "localizedName", +[](RunningAppObj* r, SEL) -> void* {
        std::string n = r ? r->path.substr(r->path.rfind('/') + 1) : std::string();
        if (n.size() > 4 && n.compare(n.size() - 4, 4, ".app") == 0) n.resize(n.size() - 4);
        return new_text(n);
    });
    for (const char* sel : {"isFinishedLaunching", "isActive"}) M(g_cls_running_app, sel, +[](RunningAppObj*, SEL) -> bool { return true; });
    M(g_cls_running_app, "isTerminated", +[](RunningAppObj*, SEL) -> bool { return false; });
    for (const char* sel : {"terminate", "forceTerminate", "hide", "unhide"}) M(g_cls_running_app, sel, +[](RunningAppObj*, SEL) -> bool { return false; });
    M(g_cls_running_app, "activateWithOptions:", +[](RunningAppObj*, SEL, uint64_t) -> bool { return true; });

    if (ObjcClass* cfg = objc::lookup_class("NSWorkspaceOpenConfiguration")) {
        M(cfg, "setArguments:", +[](ObjcObject* self, SEL, void* args) {
            std::vector<std::string> list = strings_of(args);
            std::lock_guard lock(g_open_cfg_mtx);
            g_open_cfg_args[self] = std::move(list);
        });
        M(cfg, "arguments", +[](ObjcObject* self, SEL) -> void* {
            auto* a = new_owning_array();
            std::lock_guard lock(g_open_cfg_mtx);
            if (const auto it = g_open_cfg_args.find(self); it != g_open_cfg_args.end()) {
                for (const std::string& s : it->second) a->items.push_back(make_nsstring(s));
            }
            return objc::autorelease_object(a);
        });
    }
    M(g_cls_nsworkspace, "openApplicationAtURL:configuration:completionHandler:", +[](ObjcObject*, SEL, void* url, void* config, void* blk) {
        const std::string path = url_path(url);
        std::vector<std::string> args;
        {
            std::lock_guard lock(g_open_cfg_mtx);
            if (const auto it = g_open_cfg_args.find(config); it != g_open_cfg_args.end()) args = it->second;
        }
        std::vector<std::string> argv_text{path};
        argv_text.insert(argv_text.end(), args.begin(), args.end());
        std::vector<char*> argv;
        for (std::string& s : argv_text) argv.push_back(s.data());
        argv.push_back(nullptr);
        pid_t pid = 0;
        const int err = darwin::spawn_program(&pid, path.c_str(), argv.data(), false, __builtin_return_address(0));
        MLR_LOGI(kTag, "-[NSWorkspace openApplicationAtURL:'%s'] with %zu arguments: %s", path.c_str(), args.size(),
                 err == 0 ? "started by the launcher once this app has ended" : "not started");
        if (!blk) return;
        void* copy = darwin_Block_copy(blk);
        void* app = nullptr;
        if (err == 0) {
            auto* r = objc::make_object<RunningAppObj>(g_cls_running_app);
            r->path = path;
            r->pid = pid;
            app = r;
        }
        on_main_queue([copy, app, path, err] {
            void* error = nullptr;
            if (!app) set_cocoa_error(&error, 256 /* NSFileReadUnknownError */, "The application \xE2\x80\x9C" + path + "\xE2\x80\x9D can\xE2\x80\x99t be opened (" + std::to_string(err) + ").");
            invoke_block(copy, app, error);
            darwin_Block_release(copy);
            release_any(app);
            release_any(error);
        });
    });

    // --- AVFoundation, ImageIO, CoreVideo, UniformTypeIdentifiers, libSystem -----------------------------------------
    // Recording a movie and saving pictures: what is asked fails the way it can fail on a Mac, so the program goes on
    // without it.
    for (const auto& [sym, text] : std::initializer_list<std::pair<const char*, const char*>>{
             {"_AVFileTypeQuickTimeMovie", "com.apple.quicktime-movie"}, {"_AVFileTypeMPEG4", "public.mpeg-4"},
             {"_AVVideoCodecKey", "AVVideoCodecKey"}, {"_AVVideoCodecTypeH264", "avc1"}, {"_AVVideoCodecTypeHEVC", "hvc1"},
             {"_AVVideoWidthKey", "AVVideoWidthKey"}, {"_AVVideoHeightKey", "AVVideoHeightKey"},
             {"_AVVideoCompressionPropertiesKey", "AVVideoCompressionPropertiesKey"},
             {"_AVVideoAverageBitRateKey", "AverageBitRate"}, {"_AVVideoExpectedSourceFrameRateKey", "ExpectedFrameRate"},
             {"_AVVideoMaxKeyFrameIntervalKey", "MaxKeyFrameInterval"}, {"_AVMediaTypeVideo", "vide"}, {"_AVMediaTypeAudio", "soun"}}) {
        resolver.register_host_library_symbol("AVFoundation", sym, new void*(framework_string_constant(text)));
    }
    {
        ObjcClass* writer = cls_or_new("AVAssetWriter", nsobj);
        cls_or_new("AVAssetWriterInput", nsobj);
        cls_or_new("AVAssetWriterInputPixelBufferAdaptor", nsobj);
        CM(writer, "assetWriterWithURL:fileType:error:", +[](ObjcClass*, SEL, void* url, void*, void** error) -> void* {
            MLR_LOGW(kTag, "+[AVAssetWriter assetWriterWithURL:'%s']: movies are not written here", url_path(url).c_str());
            set_cocoa_error(error, -11800 /* AVErrorUnknown */, "The operation could not be completed.");
            return nullptr;
        });
        M(writer, "initWithURL:fileType:error:", +[](ObjcObject* self, SEL, void*, void*, void** error) -> void* {
            set_cocoa_error(error, -11800, "The operation could not be completed.");
            release_any(self);
            return nullptr;
        });
        ObjcClass* player = cls_or_new("AVAudioPlayer", nsobj);
        static void* (*const s_no_player)(ObjcObject*, void**, const std::string&) = +[](ObjcObject* self, void** error, const std::string& what) -> void* {
            static std::atomic<int> s_logs{0};
            if (s_logs.fetch_add(1, std::memory_order_relaxed) < 4) MLR_LOGW(kTag, "AVAudioPlayer '%s': not played here (nil)", what.c_str());
            set_cocoa_error(error, 1954115647 /* kAudioFileUnsupportedFileTypeError */, "The operation couldn\xE2\x80\x99t be completed.");
            release_any(self);
            return nullptr;
        };
        M(player, "initWithContentsOfURL:error:", +[](ObjcObject* self, SEL, void* url, void** error) -> void* { return s_no_player(self, error, url_path(url)); });
        M(player, "initWithData:error:", +[](ObjcObject* self, SEL, void*, void** error) -> void* { return s_no_player(self, error, "data"); });
        M(player, "initWithContentsOfURL:fileTypeHint:error:", +[](ObjcObject* self, SEL, void* url, void*, void** error) -> void* { return s_no_player(self, error, url_path(url)); });
    }
    resolver.register_host_library_symbol("CoreGraphics", "_CGBitmapContextCreateImage", reinterpret_cast<void*>(+[](void*) -> void* { return nullptr; }));
    resolver.register_host_library_symbol("CoreGraphics", "_CGImageRelease", reinterpret_cast<void*>(+[](void*) {}));
    resolver.register_host_library_symbol("ImageIO", "_CGImageDestinationCreateWithURL", reinterpret_cast<void*>(+[](void*, void*, size_t, void*) -> void* { return nullptr; }));
    resolver.register_host_library_symbol("ImageIO", "_CGImageDestinationAddImage", reinterpret_cast<void*>(+[](void*, void*, void*) {}));
    resolver.register_host_library_symbol("ImageIO", "_CGImageDestinationFinalize", reinterpret_cast<void*>(+[](void*) -> bool { return false; }));
    resolver.register_host_library_symbol("CoreVideo", "_CVPixelBufferPoolCreatePixelBuffer", reinterpret_cast<void*>(+[](void*, void*, void** out) -> int32_t {
        if (out) *out = nullptr;
        return -6660;  // kCVReturnError
    }));
    {
        ObjcClass* ut = cls_or_new("UTType", nsobj);
        struct TypeObj : ObjcObject {
            std::string id, ext;
        };
        for (const auto& [sym, id, ext] : std::initializer_list<std::tuple<const char*, const char*, const char*>>{
                 {"_UTTypePNG", "public.png", "png"}, {"_UTTypeJPEG", "public.jpeg", "jpeg"}, {"_UTTypeTIFF", "public.tiff", "tiff"},
                 {"_UTTypeData", "public.data", ""}, {"_UTTypeText", "public.text", "txt"}, {"_UTTypePlainText", "public.plain-text", "txt"},
                 {"_UTTypeJSON", "public.json", "json"}, {"_UTTypeFolder", "public.folder", ""}, {"_UTTypeImage", "public.image", ""}}) {
            auto* t = objc::make_object<TypeObj>(ut);
            t->id = id;
            t->ext = ext;
            resolver.register_host_library_symbol("UniformTypeIdentifiers", sym, new void*(t));
        }
        M(ut, "identifier", +[](TypeObj* t, SEL) -> void* { return new_text(t ? t->id : ""); });
        M(ut, "preferredFilenameExtension", +[](TypeObj* t, SEL) -> void* { return t && !t->ext.empty() ? new_text(t->ext) : nullptr; });
        CM(ut, "typeWithIdentifier:", +[](ObjcClass* c, SEL, void* id) -> void* {
            auto* t = objc::make_object<TypeObj>(c);
            t->id = cf_string_utf8(id);
            return objc::autorelease_object(t);
        });
        CM(ut, "typeWithFilenameExtension:", +[](ObjcClass* c, SEL, void* ext) -> void* {
            auto* t = objc::make_object<TypeObj>(c);
            t->ext = cf_string_utf8(ext);
            t->id = "public." + t->ext;
            return objc::autorelease_object(t);
        });
    }
    resolver.register_host_library_symbol("libSystem.B.dylib", "_strcasestr", reinterpret_cast<void*>(+[](const char* hay, const char* needle) -> char* {
        return const_cast<char*>(::strcasestr(hay, needle));
    }));
    resolver.register_host_library_symbol("libSystem.B.dylib", "_backtrace_symbols_fd", reinterpret_cast<void*>(&mlr_backtrace_symbols_fd));

#undef M
#undef CM
#undef AM
#undef ACM
    MLR_LOGI(kTag, "AppKit controls registered (NSControl family, NSFont, NSColor, attributed text, NIBArchive nibs, forms; "
             "NSTask ditto / xattr; openApplicationAtURL)");
}

}  // namespace
