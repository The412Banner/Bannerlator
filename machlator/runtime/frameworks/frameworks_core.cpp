#include "frameworks_core.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <cerrno>

#include <cctype>
#include <ctime>
#include <memory>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <string_view>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "../audio/audio_shim.hpp"
#include "../core/device_info.hpp"
#include "../core/logger.hpp"
#include "../core/thread_annotations.hpp"
#include "../darwin/darwin_abi.hpp"
#include "../darwin/darwin_libsystem_ext.hpp"
#include "../darwin/thread_policy.hpp"
#include "../objc/objc_runtime.hpp"
#include "../vfs/net_vfs.hpp"
#include "av_media.hpp"
#include "av_objects.hpp"
#include "host_net.hpp"
#include "host_net_util.hpp"
#include "pad_tap_logic.hpp"
#include "responder_logic.hpp"
#include "vsync_pacer.hpp"
#include "zip_extract.hpp"

extern "C" void* darwin_Block_copy(void* blk);
extern "C" void darwin_Block_release(void* blk);
extern "C" void darwin_dispatch_drain_main_queue();
extern "C" void darwin_dispatch_set_main_queue_waker(void (*waker)());
extern "C" uint8_t darwin_dispatch_main_q[256];
extern "C" void* darwin_dispatch_get_global_queue(long identifier, unsigned long flags);
extern "C" void darwin_dispatch_async_f(void* queue, void* context, void (*fn)(void*));

namespace machlator::frameworks {
namespace {

constexpr const char* kTag = "MLR_FW";
// Keyboard and text input paths (which one a game uses, where a key or text went): each path logged once.
constexpr const char* kInputTag = "MLR_INPUT";

// true the first time `key` is seen (one log line per input path, not per key press).
bool input_path_first(const std::string& key) {
    static std::mutex mtx;
    static std::unordered_set<std::string> seen;
    std::lock_guard lock(mtx);
    return seen.size() < 256 && seen.insert(key).second;
}

const char* objc_class_name(const void* obj) {
    const objc::ObjcClass* cls = obj ? objc::object_class(obj) : nullptr;
    return cls && cls->name ? cls->name : "?";
}

void* event_window(void* fallback);  // below, with the key / main window state

DisplayConfig g_display{};
std::string g_bundle_dir;       // set_app_paths: the game's .app folder
std::string g_bundle_id;        // set_app_identity: what -[NSBundle bundleIdentifier] answers
std::string g_executable_name;  // set_app_identity: the file in Contents/MacOS/
std::string g_docs_dir = "/tmp";

struct NSRect {
    double x, y, w, h;
};
struct NSSize {
    double w, h;
};
struct NSPoint {
    double x, y;
};

// --- Minimal CoreFoundation / Foundation backing objects ---
struct CFStringObj : objc::ObjcObject {
    std::string utf8;
};

struct NSDateObj : objc::ObjcObject {
    double abs_time;  // seconds since 2001-01-01 UTC
};

struct CFDataObj : objc::ObjcObject {
    std::vector<uint8_t> bytes;
};

// owns_values: the container retains what it holds, as Foundation's collections do (released on removal, on
// replacement and when the container goes). Set only for NSMutableArray / NSMutableDictionary objects the game makes
// through ObjC (+new / -init / +array / +dictionary / -mutableCopy ...: make_owning_*); runtime-made and CF-made
// containers keep the old non-owning behaviour. frameworks_ext.cpp's CFMutableArr mirrors CFArrayObj's layout.
struct CFArrayObj : objc::ObjcObject {
    std::vector<void*> items;
    bool owns_values = false;
};

struct CFDictObj : objc::ObjcObject {
    DictStore kv;
    bool owns_values = false;
};

// The C++ members above live in a block from objc::alloc_object, which frees only the block itself: whoever constructs
// one also registers the matching destructor (objc::set_object_dtor), or its heap buffer outlives the object. Until
// 2026-12-09 no plain string / data / array / dictionary did: every NSString longer than the short-string buffer, every
// NSData (1 MiB HTTP chunks too) leaked its contents when released. A zero-filled member (an -init that never ran) is
// a valid empty one in libc++, so destroying it is safe either way. Owning containers replace these with their own.
void cf_string_obj_dtor(objc::ObjcObject* o) { static_cast<CFStringObj*>(o)->utf8.~basic_string(); }
void cf_data_obj_dtor(objc::ObjcObject* o) { static_cast<CFDataObj*>(o)->bytes.~vector(); }
void cf_array_obj_dtor(objc::ObjcObject* o) { static_cast<CFArrayObj*>(o)->items.~vector(); }
void cf_dict_obj_dtor(objc::ObjcObject* o) {
    static_cast<CFDictObj*>(o)->kv.~DictStore();
}

struct CFNumberObj : objc::ObjcObject {
    int64_t i64 = 0;
    double f64 = 0.0;
    bool is_float = false;
};

objc::ObjcClass* g_cls_nsstring = nullptr;
objc::ObjcClass* g_cls_nsmutablestring = nullptr;  // subclass of NSString, same layout (CFStringObj); always host-made
objc::ObjcClass* g_cls_nsdata = nullptr;
objc::ObjcClass* g_cls_nsmutable_data = nullptr;
objc::ObjcClass* g_cls_nsarray = nullptr;
objc::ObjcClass* g_cls_nsmutable_array = nullptr;
objc::ObjcClass* g_cls_nsdict = nullptr;
objc::ObjcClass* g_cls_nsmutable_dict = nullptr;
objc::ObjcClass* g_cls_nsnumber = nullptr;
objc::ObjcClass* g_cls_cfboolean = nullptr;           // __NSCFBoolean (kCFBooleanTrue / False)
objc::ObjcClass* g_cls_const_integer_number = nullptr;  // NSConstantIntegerNumber (the game's @123 literals)
objc::ObjcClass* g_cls_const_double_number = nullptr;   // NSConstantDoubleNumber (@1.5)
objc::ObjcClass* g_cls_const_float_number = nullptr;    // NSConstantFloatNumber (@1.5f)
objc::ObjcClass* g_cls_nsurl = nullptr;
objc::ObjcClass* g_cls_nserror = nullptr;
objc::ObjcClass* g_cls_nsprocessinfo = nullptr;
objc::ObjcClass* g_cls_nsfilemanager = nullptr;
objc::ObjcClass* g_cls_nsnotification_center = nullptr;
objc::ObjcClass* g_cls_nsapp = nullptr;
objc::ObjcClass* g_cls_nsscreen = nullptr;
objc::ObjcClass* g_cls_nswindow = nullptr;
objc::ObjcClass* g_cls_nsview = nullptr;
objc::ObjcClass* g_cls_nscursor = nullptr;
objc::ObjcClass* g_cls_nsworkspace = nullptr;
objc::ObjcClass* g_cls_cametallayer = nullptr;

objc::ObjcObject* g_shared_app = nullptr;
objc::ObjcObject* g_process_info = nullptr;
objc::ObjcObject* g_file_manager = nullptr;
objc::ObjcObject* g_notif_center = nullptr;
objc::ObjcObject* g_app_delegate = nullptr;
objc::ObjcObject* g_main_run_loop = nullptr;
std::atomic<bool> g_should_quit{false};
std::atomic<uint64_t> g_run_loop_max_ms{0};

struct NSTimerObj : objc::ObjcObject {
    double interval_sec = 0.0;
    void* target = nullptr;
    objc::SEL selector = nullptr;
    void* user_info = nullptr;
    bool repeats = false;
    bool valid = true;
    bool frames = false;       // starts the game's frames (is_frame_timer)
    int64_t next_fire_ns = 0;  // steady clock
};

struct NotifEntry {
    void* observer = nullptr;
    objc::SEL sel = nullptr;
    void* block = nullptr;
    void* token = nullptr;
    std::string name;
    void* object = nullptr;
};

std::mutex g_timer_mtx;
std::vector<NSTimerObj*> g_timers;
std::mutex g_notif_mtx;
std::vector<NotifEntry> g_notif_entries;

int64_t now_steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
int64_t now_steady_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// --- The timer that starts the game's frames (hold_frame_timer, vsync::timer_period) ---
std::atomic<bool> g_has_frame_timer{false};
std::atomic<int64_t> g_frame_hold_ns{0};
// Unity's player: -[PlayerAppDelegate TimerTick], -UpdatePlayer in the versions before 6000.
bool is_frame_timer(objc::SEL sel, bool repeats) {
    return repeats && sel && (std::strcmp(sel, "TimerTick") == 0 || std::strcmp(sel, "UpdatePlayer") == 0);
}
int64_t timer_period_ns(const NSTimerObj* t) {
    const float hz = get_display_config().refresh_hz;
    return vsync::timer_period(static_cast<int64_t>(t->interval_sec * 1e9), t->frames,
                               static_cast<int64_t>(1e9 / (hz >= 20.0f ? hz : 60.0f)), panel_refresh_period_ns(),
                               t->frames ? g_frame_hold_ns.load(std::memory_order_relaxed) : 0);
}
// What the timer did, every 10 s (main thread only). "Late" frames began after their moment: the one before was not done.
void note_frame_timer(int64_t due_ns, int64_t now_ns, int64_t period_ns, double asked_s) {
    static int64_t s_start = 0, s_late_ns = 0;
    static uint32_t s_fires = 0, s_late = 0;
    if (s_start == 0) s_start = now_ns;
    ++s_fires;
    if (now_ns - due_ns > 1'000'000) {
        ++s_late;
        s_late_ns += now_ns - due_ns;
    }
    if (now_ns - s_start < 10'000'000'000LL) return;
    MLR_LOGI(kTag, "Frame timer %.1fs: the game began %u frames; one per %.3f ms at most (it asked for %.4f s%s) | %u began "
             "late, %.1f ms on average", static_cast<double>(now_ns - s_start) / 1e9, s_fires,
             static_cast<double>(period_ns) / 1e6, asked_s,
             g_frame_hold_ns.load(std::memory_order_relaxed) > 0 ? ", held by the frame rate limit" : "", s_late,
             s_late ? static_cast<double>(s_late_ns) / 1e6 / s_late : 0.0);
    s_start = now_ns;
    s_fires = s_late = 0;
    s_late_ns = 0;
}

void pump_virtual_gamepad();
void pump_virtual_mouse();
void pump_virtual_keyboard();
void deliver_pending_window_events();

void (*g_main_loop_extra_tick)() = nullptr;  // set_main_run_loop_extra_tick: e.g. CFRunLoop sources of the main thread

// One main run loop iteration: main-queue blocks, controller handlers, due NSTimers. AppKit drains an autorelease
// pool around every run loop iteration; what the callbacks autorelease dies here.
void tick_run_loop_timers() {
    objc::AutoreleasePoolScope pool;
    darwin_dispatch_drain_main_queue();
    if (g_main_loop_extra_tick) g_main_loop_extra_tick();
    pump_virtual_gamepad();
    pump_virtual_mouse();
    pump_virtual_keyboard();
    deliver_pending_window_events();
    // The run loop holds each scheduled timer (the +1 of nstimer_scheduled) and the timer its target and userInfo, as
    // Foundation's do; an invalidated or fired one-shot timer leaves g_timers here and those references go. Until
    // 2026-12-09 nothing was retained or removed: g_timers only grew, and a target the game released while its timer
    // was still scheduled was messaged after it was freed.
    std::vector<NSTimerObj*> due, dead;
    const int64_t now = now_steady_ns();
    {
        std::lock_guard lock(g_timer_mtx);
        for (NSTimerObj* t : g_timers) {
            if (t && t->valid && now >= t->next_fire_ns) {
                objc::retain_object(t);  // alive through its callback, which may invalidate it
                due.push_back(t);
                if (t->repeats) {
                    // On a grid, as Foundation's are: a late one does not move the ones after it (up to one interval).
                    // Until 0.3.75 the steps were whole milliseconds from the late moment: 60 a second was 62.5.
                    const int64_t period = timer_period_ns(t);
                    if (t->frames) note_frame_timer(t->next_fire_ns, now, period, t->interval_sec);
                    t->next_fire_ns = vsync::limit_slot(t->next_fire_ns, period, now, period);
                } else {
                    t->valid = false;
                }
            }
        }
        auto keep_end = std::remove_if(g_timers.begin(), g_timers.end(), [&](NSTimerObj* t) {
            if (t && t->valid) return false;
            if (t) dead.push_back(t);
            return true;
        });
        g_timers.erase(keep_end, g_timers.end());
    }
    for (NSTimerObj* t : due) {
        if (t->target && t->selector) {
            objc::mlr_objc_msgSend(t->target, t->selector, t);
        }
        objc::release_object(t);
    }
    for (NSTimerObj* t : dead) {
        if (t->target) objc::release_object(static_cast<objc::ObjcObject*>(t->target));
        if (t->user_info) objc::release_object(static_cast<objc::ObjcObject*>(t->user_info));
        t->target = t->user_info = nullptr;
        objc::release_object(t);  // the run loop's reference
    }
}

// NSApp run sleeps until something for the main run loop arrives instead of polling every 4 ms (audit 5 Ch6,
// 0.1.192). Every source tick_run_loop_timers handles wakes it: main-queue dispatch_async (darwin_dispatch
// waker), virtual gamepad state, window / focus / resize events, a new NSTimer, quit. Due timers bound the wait;
// kRunLoopMaxWaitMs bounds it too, so a source that forgets to wake is late by at most that much, not lost.
constexpr int64_t kRunLoopMaxWaitMs = 50;
std::mutex g_wake_mtx;
std::condition_variable g_wake_cv;
bool g_wake_flag = false;
std::atomic<uint64_t> g_run_loop_waits{0}, g_run_loop_wakes{0};

void wake_main_run_loop() {
    {
        std::lock_guard lock(g_wake_mtx);
        g_wake_flag = true;
    }
    g_wake_cv.notify_one();
}

// When pump_virtual_gamepad has something to show next: the release of a short press (pad_tap_logic.hpp); 0 = nothing.
std::atomic<int64_t> g_gp_due_ns{0};

// Waits at most cap_ms, less if an NSTimer comes due sooner; returns at once if a wake-up came since the last wait.
void wait_main_run_loop(int64_t cap_ms) {
    int64_t wait_ns = cap_ms * 1'000'000;
    if (const int64_t due = g_gp_due_ns.load(std::memory_order_acquire); due != 0) {
        wait_ns = std::min(wait_ns, std::max<int64_t>(due - now_steady_ns(), 1'000'000));
    }
    {
        const int64_t now = now_steady_ns();
        std::lock_guard lock(g_timer_mtx);
        for (const NSTimerObj* t : g_timers) {
            if (t && t->valid) wait_ns = std::min(wait_ns, t->next_fire_ns - now);
        }
    }
    std::unique_lock lock(g_wake_mtx);
    if (wait_ns > 0 && !g_wake_flag) {
        g_run_loop_waits.fetch_add(1, std::memory_order_relaxed);
        if (g_wake_cv.wait_for(lock, std::chrono::nanoseconds(wait_ns), [] { return g_wake_flag; })) {
            g_run_loop_wakes.fetch_add(1, std::memory_order_relaxed);
        }
    }
    g_wake_flag = false;
}

// CFConstantString layout emitted by Apple Clang
struct AppleCFConstantString {
    void* isa;
    uint64_t flags;
    const char* str;  // 8-bit: chars; UTF-16: const char16_t*
    uint64_t length;  // in chars / UTF-16 units
};
constexpr uint64_t kCFConst8Bit = 0x7c8;
constexpr uint64_t kCFConstUtf16 = 0x7d0;

// Pointer that can be an object at all: not a small integer or tagged value, 8-byte aligned (top byte ignored, as
// objc_msgSend does). Checked before an isa is read from something the game passed in.
bool plausible_object(const void* p) {
    const uintptr_t u = reinterpret_cast<uintptr_t>(p) & 0x00FFFFFFFFFFFFFFULL;
    return u >= 0x10000ULL && (u & 0x7ULL) == 0;
}

// Constant strings share the NSString isa with host CFStringObj: the game's __cfstring literals bind
// ___CFConstantStringClassReference to g_cls_nsstring, and frameworks_ext's make_cf_const (AppKit/CF
// constants such as NSWindowDidBecomeKeyNotification) uses the same class. They are told apart by the
// Apple layout's info word at +8: 0x7c8 (8-bit) / 0x7d0 (UTF-16). That value never starts a valid
// libc++ std::string (short mode would mean size 100 > 22; long mode has the low bit set).
bool is_host_nsstring(const objc::ObjcObject* obj) {
    if (g_cls_nsmutablestring && obj->isa == g_cls_nsmutablestring) return true;
    if (obj->isa != g_cls_nsstring) return false;
    const uint64_t info = reinterpret_cast<const AppleCFConstantString*>(obj)->flags;
    return info != kCFConst8Bit && info != kCFConstUtf16;
}

std::string extract_cfstring(void* cfstr) { return cf_string_utf8(cfstr); }

CFStringObj* make_nsstring(const std::string& s) {
    auto* o = static_cast<CFStringObj*>(objc::alloc_object(g_cls_nsstring, sizeof(CFStringObj)));
    new (&o->utf8) std::string(s);
    objc::set_object_dtor(o, &cf_string_obj_dtor);
    return o;
}

// --- NSNotification / NSNotificationCenter posting ---
struct NSNotificationObj : objc::ObjcObject {
    void* name;
    void* object;
    void* user_info;
};
objc::ObjcClass* g_cls_notification = nullptr;

bool object_responds(void* obj, const char* sel) {
    if (!obj) return false;
    for (auto* c = static_cast<objc::ObjcObject*>(obj)->isa; c; c = c->superclass) {
        if (c->methods.count(sel)) return true;
    }
    return false;
}

NSNotificationObj* make_notification(void* name, void* object, void* user_info) {
    auto* n = static_cast<NSNotificationObj*>(objc::alloc_object(g_cls_notification, sizeof(NSNotificationObj)));
    n->name = name;
    n->object = object;
    n->user_info = user_info;
    return n;
}

// --- AppKit mouse / keyboard events (touch scheme, docs/touch_controls.md) ---
// The game pumps events itself (0x104eb974c): [NSApp nextEventMatchingMask:~0 untilDate:distantPast ...] until nil,
// [NSApp sendEvent:] for each. Its GameView (first responder, content view of the GameWindow) implements the
// handlers and reads only these NSEvent fields (disassembly, 2026-12-03): mouse* / *MouseDragged: locationInWindow,
// deltaX, deltaY; scrollWheel: scrollingDeltaX / Y; keyDown: / keyUp: keyCode, modifierFlags; flagsChanged: type
// (== 12), keyCode, modifierFlags (Shift 1<<17 = keys 56 / 60, Control 1<<18 = 59 / 62, Option 1<<19 = 58 / 61,
// Command 1<<20 = 55, Caps Lock 1<<16 = 57). Coordinates are view points with the origin bottom-left; the view and
// the window cover the screen the game sees (g_display), and screen = window coordinates.
enum NSEventType : uint64_t {
    kEvLeftMouseDown = 1, kEvLeftMouseUp = 2, kEvRightMouseDown = 3, kEvRightMouseUp = 4, kEvMouseMoved = 5,
    kEvLeftMouseDragged = 6, kEvRightMouseDragged = 7, kEvKeyDown = 10, kEvKeyUp = 11, kEvFlagsChanged = 12,
    kEvScrollWheel = 22, kEvOtherMouseDown = 25, kEvOtherMouseUp = 26, kEvOtherMouseDragged = 27,
};

struct NSEventObj : objc::ObjcObject {
    uint64_t type;
    double x, y;      // locationInWindow
    double dx, dy;    // deltaX / deltaY
    double sdx, sdy;  // scrollingDeltaX / Y
    uint64_t flags;   // modifierFlags
    uint16_t key_code;
    int64_t button;   // buttonNumber
    double timestamp;
    void* chars;      // -characters (Shift applied), NSString
    void* chars_raw;  // -charactersIgnoringModifiers
    // NSEventTypeApplicationDefined (+otherEventWithType:...): -subtype, -data1, -data2.
    int16_t subtype;
    int64_t data1, data2;
    int64_t clicks;   // clickCount
    bool repeat;      // isARepeat
};

// Key code of a keyDown / keyUp that carries text from the Android keyboard (no key of a Mac keyboard: kVK 0x34 is
// unassigned): -characters is the text, the engine sees a printable character of an unknown key.
constexpr uint16_t kTextKeyCode = 0x34;

struct PendingInputEvent {
    uint64_t type = 0;
    double x = 0.0, y = 0.0, dx = 0.0, dy = 0.0, sdx = 0.0, sdy = 0.0;
    uint64_t flags = 0;
    uint16_t key_code = 0;
    int64_t button = 0;
    int64_t clicks = 0;
    // What the key types: with kTextKeyCode the character from the Android keyboard, with a real key the character a
    // connected keyboard gives in the phone's layout for it (0: the US layout's, key_char).
    uint32_t text_cp = 0;
    bool repeat = false;
};

objc::ObjcClass* g_cls_nsevent = nullptr;
std::atomic<void*> g_event_view{nullptr};       // -[NSWindow setContentView:]: mouse events go here
std::atomic<void*> g_first_responder{nullptr};  // -[NSWindow makeFirstResponder:]: key events go here
std::atomic<int> g_cursor_mode{kCursorUnknown};

std::mutex g_input_mtx;
std::vector<PendingInputEvent> g_input_queue;  // FIFO, popped from the front (short: coalesced, capped)
size_t g_input_head = 0;
double g_cursor_x = -1.0, g_cursor_y = -1.0;   // < 0: not placed yet (centre)
uint32_t g_mouse_buttons = 0;                  // bit MouseButton
// -clickCount: presses of one button within the double-click time and near one another count up, as AppKit counts them.
// It was always 1 up to 0.3.71: a game that takes a double click from the event never saw one.
constexpr double kDoubleClickSeconds = 0.5;    // +[NSEvent doubleClickInterval], the Mac's default
double g_click_at = -1.0e9, g_click_x = 0.0, g_click_y = 0.0;
int g_click_button = -1;
int64_t g_click_count = 0;
uint64_t g_modifier_flags = 0;
std::atomic<uint64_t> g_keys_down[2]{};             // key codes 0..127 held now (key_held)
constexpr size_t kInputQueueCap = 512;
double g_last_delta_x = 0.0, g_last_delta_y = 0.0;  // CGGetLastMouseDelta: motion since its last call, +y = down
bool g_cursor_warped = false;                       // the game put the free cursor somewhere (take_cursor_warp)
std::atomic<uint64_t> g_input_pushed{0}, g_input_delivered{0}, g_input_dropped{0};

double view_w() { return static_cast<double>(g_display.width); }
double view_h() { return static_cast<double>(g_display.height); }
// Where the pointer can be on a display: x from 0 to just below the width, y (counted from the bottom) from just above 0
// to the height. macOS keeps the pointer in steps of 1/256 point, so the last place on the right is width - 1/256. At
// x = width a game took the pointer for one outside its window, and a strategy game did not scroll its map at that edge;
// a whole point short of it (0.3.72), a test for "past the last point" never came true.
constexpr double kPointerStep = 1.0 / 256.0;
double cursor_clamp_x(double x) { return std::clamp(x, 0.0, std::max(view_w() - kPointerStep, 0.0)); }
double cursor_clamp_y(double y) { return std::clamp(y, std::min(kPointerStep, view_h()), view_h()); }

// Caller holds g_input_mtx.
void cursor_place_default_locked() {
    if (g_cursor_x < 0.0) {
        g_cursor_x = view_w() * 0.5;
        g_cursor_y = view_h() * 0.5;
    }
}

NSPoint current_mouse_location() {
    std::lock_guard lock(g_input_mtx);
    cursor_place_default_locked();
    return {g_cursor_x, g_cursor_y};
}

double event_timestamp() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Caller holds g_input_mtx. Consecutive moves / scrolls of one kind merge (AppKit coalesces mouse moves too).
void input_enqueue_locked(const PendingInputEvent& e, bool coalesce) {
    if (coalesce && g_input_queue.size() > g_input_head) {
        PendingInputEvent& last = g_input_queue.back();
        if (last.type == e.type) {
            last.dx += e.dx;
            last.dy += e.dy;
            last.sdx += e.sdx;
            last.sdy += e.sdy;
            last.x = e.x;
            last.y = e.y;
            last.flags = e.flags;
            return;
        }
    }
    // A game that does not read its events for a while loses moves and presses, never a release: a key whose "up" was
    // dropped stayed down for the rest of the run.
    const bool release = e.type == kEvKeyUp || e.type == kEvLeftMouseUp || e.type == kEvRightMouseUp ||
                         e.type == kEvOtherMouseUp || e.type == kEvFlagsChanged;
    if (!release && g_input_queue.size() - g_input_head >= kInputQueueCap) {
        g_input_dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (g_input_head > 0 && g_input_head == g_input_queue.size()) {
        g_input_queue.clear();
        g_input_head = 0;
    }
    g_input_queue.push_back(e);
    g_input_pushed.fetch_add(1, std::memory_order_relaxed);
}

// Caller holds g_input_mtx; a button went down. A finger taps less exactly than a mouse clicks: 2 % of the height.
int64_t count_click_locked(int button, double now) {
    const double reach = std::max(view_h() * 0.02, 4.0);
    const bool again = button == g_click_button && now - g_click_at <= kDoubleClickSeconds &&
                       std::abs(g_cursor_x - g_click_x) <= reach && std::abs(g_cursor_y - g_click_y) <= reach;
    g_click_count = again ? g_click_count + 1 : 1;
    g_click_button = button;
    g_click_at = now;
    g_click_x = g_cursor_x;
    g_click_y = g_cursor_y;
    return g_click_count;
}

uint64_t move_type_locked() {
    if (g_mouse_buttons & (1u << kMouseLeft)) return kEvLeftMouseDragged;
    if (g_mouse_buttons & (1u << kMouseRight)) return kEvRightMouseDragged;
    if (g_mouse_buttons >> kMouseOther) return kEvOtherMouseDragged;  // the middle button or a side one
    return kEvMouseMoved;
}

void enqueue_move_locked(double dx, double dy) {
    g_last_delta_x += dx;
    g_last_delta_y += dy;
    PendingInputEvent e;
    e.type = move_type_locked();
    e.x = g_cursor_x;
    e.y = g_cursor_y;
    e.dx = dx;
    e.dy = dy;
    e.flags = g_modifier_flags;
    e.button = e.type == kEvMouseMoved ? 0 : std::countr_zero(g_mouse_buttons);  // the button of the type above
    input_enqueue_locked(e, true);
}

// The modifier bit of a modifier key code, 0 for any other key.
uint64_t modifier_bit(uint16_t key) {
    switch (key) {
        case 56: case 60: return 1ull << 17;  // Shift (left / right)
        case 59: case 62: return 1ull << 18;  // Control
        case 58: case 61: return 1ull << 19;  // Option
        case 55: case 54: return 1ull << 20;  // Command
        case 57: return 1ull << 16;           // Caps Lock
        default: return 0;
    }
}

// The bit that says which of the two keys it is (NX_DEVICEL* / NX_DEVICER* of IOLLEvent.h). A Mac sets it beside the bit
// above in every event, and UE reads Shift / Control / Option / Command from these alone (FMacApplication:
// HandleModifierChange with 1 << 1 for the left Shift and so on): without them none of these keys was ever pressed there.
uint64_t modifier_side_bit(uint16_t key) {
    switch (key) {
        case 59: return 0x0001;  // left Control
        case 56: return 0x0002;  // left Shift
        case 60: return 0x0004;  // right Shift
        case 55: return 0x0008;  // left Command
        case 54: return 0x0010;  // right Command
        case 58: return 0x0020;  // left Option
        case 61: return 0x0040;  // right Option
        case 62: return 0x2000;  // right Control
        default: return 0;
    }
}

// The flags once `key` goes down or up: a modifier stays set until both its keys are up.
uint64_t flags_after_key(uint64_t flags, uint16_t key, bool down) {
    const uint64_t bit = modifier_bit(key), side = modifier_side_bit(key);
    if (down) return flags | bit | side;
    flags &= ~side;
    static constexpr uint16_t kOther[][2] = {{56, 60}, {59, 62}, {58, 61}, {55, 54}};
    for (const auto& pair : kOther) {
        const uint16_t other = key == pair[0] ? pair[1] : key == pair[1] ? pair[0] : 0;
        if (other && (flags & modifier_side_bit(other))) return flags;
    }
    return flags & ~bit;
}

const char* event_selector(uint64_t type) {
    switch (type) {
        case kEvLeftMouseDown: return "mouseDown:";
        case kEvLeftMouseUp: return "mouseUp:";
        case kEvRightMouseDown: return "rightMouseDown:";
        case kEvRightMouseUp: return "rightMouseUp:";
        case kEvMouseMoved: return "mouseMoved:";
        case kEvLeftMouseDragged: return "mouseDragged:";
        case kEvRightMouseDragged: return "rightMouseDragged:";
        case kEvKeyDown: return "keyDown:";
        case kEvKeyUp: return "keyUp:";
        case kEvFlagsChanged: return "flagsChanged:";
        case kEvScrollWheel: return "scrollWheel:";
        case kEvOtherMouseDown: return "otherMouseDown:";
        case kEvOtherMouseUp: return "otherMouseUp:";
        case kEvOtherMouseDragged: return "otherMouseDragged:";
        default: return nullptr;
    }
}

// The text of a key on a US ANSI keyboard (Carbon kVK_* code -> UTF-16), 0 = none. UE4 (Lies of P) finds letter,
// digit and punctuation keys by -charactersIgnoringModifiers, not by keyCode (FInputKeyManager: virtual-key map for
// special keys, character map for the rest): with empty -characters A / D / SPACE prompts never reacted.
uint16_t key_char(uint16_t key, bool shift) {
    static constexpr char kAnsi[0x33] = {
        'a', 's', 'd', 'f', 'h', 'g', 'z', 'x', 'c', 'v', 0,   'b', 'q', 'w', 'e', 'r', 'y', 't', '1', '2',
        '3', '4', '6', '5', '=', '9', '7', '-', '8', '0', ']', 'o', 'u', '[', 'i', 'p', '\r', 'l', 'j', '\'',
        'k', ';', '\\', ',', '/', 'n', 'm', '.', '\t', ' ', '`'};
    static constexpr char kShifted[] = "~!@#$%^&*()_+{}|:\"<>?";
    static constexpr char kPlain[] = "`1234567890-=[]\\;',./";
    if (key < sizeof(kAnsi)) {
        char c = kAnsi[key];
        if (!c) return 0;
        if (shift) {
            if (c >= 'a' && c <= 'z') return static_cast<uint16_t>(c - 'a' + 'A');
            for (size_t i = 0; kPlain[i]; ++i) {
                if (kPlain[i] == c) return static_cast<uint8_t>(kShifted[i]);
            }
        }
        return static_cast<uint8_t>(c);
    }
    switch (key) {
        case 0x33: return 0x7F;     // Delete (backspace)
        case 0x35: return 0x1B;     // Escape
        case 0x4C: return 0x03;     // keypad Enter
        case 0x75: return 0xF728;   // NSDeleteFunctionKey (forward delete)
        case 0x7B: return 0xF702;   // NSLeftArrowFunctionKey
        case 0x7C: return 0xF703;   // NSRightArrowFunctionKey
        case 0x7D: return 0xF701;   // NSDownArrowFunctionKey
        case 0x7E: return 0xF700;   // NSUpArrowFunctionKey
        default: return 0;
    }
}

// NSString of one character (empty for 0), made once per character and kept.
void* key_string(uint32_t ch) {
    static std::mutex mtx;
    static std::unordered_map<uint32_t, void*> cache;
    std::lock_guard lock(mtx);
    auto it = cache.find(ch);
    if (it != cache.end()) return it->second;
    char utf8[5] = {};
    if (ch == 0) {
    } else if (ch < 0x80) {
        utf8[0] = static_cast<char>(ch);
    } else if (ch < 0x800) {
        utf8[0] = static_cast<char>(0xC0 | (ch >> 6));
        utf8[1] = static_cast<char>(0x80 | (ch & 0x3F));
    } else if (ch < 0x10000) {
        utf8[0] = static_cast<char>(0xE0 | (ch >> 12));
        utf8[1] = static_cast<char>(0x80 | ((ch >> 6) & 0x3F));
        utf8[2] = static_cast<char>(0x80 | (ch & 0x3F));
    } else {
        utf8[0] = static_cast<char>(0xF0 | (ch >> 18));
        utf8[1] = static_cast<char>(0x80 | ((ch >> 12) & 0x3F));
        utf8[2] = static_cast<char>(0x80 | ((ch >> 6) & 0x3F));
        utf8[3] = static_cast<char>(0x80 | (ch & 0x3F));
    }
    void* s = make_nsstring(utf8);
    cache.emplace(ch, s);
    return s;
}

// Next queued event as an NSEvent, nullptr when none matches `mask`. Objects come from a ring that is never freed:
// the game handles each event inside -sendEvent: (UE4: copies it into its deferred-event queue from the local monitor
// and reads it again on the game thread within a frame), so a slot is free again long before it comes round.
void* input_next_event(uint64_t mask, bool dequeue) {
    if (!g_cls_nsevent) return nullptr;
    PendingInputEvent e;
    {
        std::lock_guard lock(g_input_mtx);
        if (g_input_head >= g_input_queue.size()) return nullptr;
        e = g_input_queue[g_input_head];
        if (e.type < 64 && !(mask & (1ull << e.type))) return nullptr;
        if (dequeue) ++g_input_head;
    }
    constexpr size_t kRing = 512;
    static NSEventObj* s_ring[kRing] = {};
    static size_t s_next = 0;  // main thread only (the event pump)
    NSEventObj*& slot = s_ring[s_next++ % kRing];
    // A slot the game still holds (it retained the event, e.g. into a queue that outlived 512 events) is not
    // overwritten: the ring gives up its reference to it and takes a new object (since 2026-12-09).
    if (slot && objc::retain_count(slot) > 1) {
        objc::release_object(slot);
        slot = nullptr;
    }
    if (!slot) slot = static_cast<NSEventObj*>(objc::alloc_object(g_cls_nsevent, sizeof(NSEventObj)));
    slot->type = e.type;
    slot->x = e.x;
    slot->y = e.y;
    slot->dx = e.dx;
    slot->dy = e.dy;
    slot->sdx = e.sdx;
    slot->sdy = e.sdy;
    if (e.type == kEvScrollWheel) {
        // A wheel event's steps are its -deltaX / -deltaY too: UE takes the wheel from there (it got 0 up to 0.3.90).
        // With Shift held a Mac turns the wheel sideways, and UE then reads -deltaX; the step stays in -deltaY as well
        // for the games that look only there.
        slot->dx = e.sdx != 0.0 || !(e.flags & (1ull << 17)) ? e.sdx : e.sdy;
        slot->dy = e.sdy;
    }
    slot->flags = e.flags;
    slot->key_code = e.key_code;
    slot->button = e.button;
    slot->clicks = e.clicks;
    slot->repeat = e.repeat;
    slot->timestamp = event_timestamp();
    slot->subtype = 0;
    slot->data1 = slot->data2 = 0;
    const bool key = e.type == kEvKeyDown || e.type == kEvKeyUp;
    if (key && e.key_code == kTextKeyCode && e.text_cp) {
        slot->chars_raw = slot->chars = key_string(e.text_cp);
    } else {
        slot->chars_raw = key_string(key ? key_char(e.key_code, false) : 0);
        slot->chars = key_string(!key ? 0 : e.text_cp ? e.text_cp : key_char(e.key_code, (e.flags & (1ull << 17)) != 0));
    }
    if (key && !event_window(nullptr) && input_path_first("no key window")) {
        MLR_LOGW(kInputTag, "Key event while no window is key or main (-makeKeyWindow / -makeMainWindow / "
                 "-makeKeyAndOrderFront: never called): -[NSEvent window] falls back to the last window created; "
                 "an engine that drops keys without a window (UE: FMacApplication::FindEventWindow) gets nothing");
    }
    if (key && e.type == kEvKeyDown) {
        // Text entry checks: what the game is given for its first key presses (key code, characters, modifiers).
        static std::atomic<uint32_t> s_logged{0};
        if (s_logged.fetch_add(1, std::memory_order_relaxed) < 24) {
            MLR_LOGI(kTag, "Key down to the game: key %u chars '%s' flags 0x%llx%s", e.key_code,
                     cf_string_utf8(slot->chars).c_str(), static_cast<unsigned long long>(e.flags),
                     e.key_code == kTextKeyCode ? " (Android keyboard text)" : "");
        }
    }
    return slot;
}

// --- Local event monitors (+[NSEvent addLocalMonitorForEventsMatchingMask:handler:]) ---
// AppKit hands every event it dequeues to the application's local monitors first, in the order they were added; a
// handler returns the event to dispatch (possibly another one) or nil to swallow it. UE4's FMacApplication installs
// one for NSEventMaskAny (HandleNSEvent: copies the event into its deferred queue, swallows key events) and reads
// no other input path: up to 0.1.35 the handler was dropped and touch / keyboard input never reached Lies of P.
struct LocalEventMonitor {
    uint64_t mask;
    void* block;   // Block_copy'd NSEvent* (^)(NSEvent*)
    void* handle;  // the opaque object returned to the caller (for -removeMonitor:)
};
std::mutex g_monitor_mtx;
std::vector<LocalEventMonitor> g_local_monitors;

void* add_local_event_monitor(uint64_t mask, void* handler) {
    if (!handler) return nullptr;
    static objc::ObjcClass* const s_cls = objc::lookup_class("NSObject");
    LocalEventMonitor m{mask, darwin_Block_copy(handler), objc::alloc_object(s_cls, sizeof(objc::ObjcObject))};
    {
        std::lock_guard lock(g_monitor_mtx);
        g_local_monitors.push_back(m);
    }
    MLR_LOGI(kTag, "NSEvent local monitor added: mask 0x%llx handler %p -> %p", static_cast<unsigned long long>(mask),
             handler, m.handle);
    return m.handle;
}

void remove_event_monitor(void* handle) {
    void* blk = nullptr;
    {
        std::lock_guard lock(g_monitor_mtx);
        for (auto it = g_local_monitors.begin(); it != g_local_monitors.end(); ++it) {
            if (it->handle == handle) {
                blk = it->block;
                g_local_monitors.erase(it);
                break;
            }
        }
    }
    if (blk) darwin_Block_release(blk);
    MLR_LOGI(kTag, "NSEvent monitor %p removed%s", handle, blk ? "" : " (not a local monitor)");
}

// Runs the local monitors over `ev`; nullptr when one swallowed it. Main thread (the event pump).
void* apply_local_monitors(void* ev) {
    std::vector<LocalEventMonitor> mons;
    {
        std::lock_guard lock(g_monitor_mtx);
        if (g_local_monitors.empty()) return ev;
        mons = g_local_monitors;
    }
    for (const LocalEventMonitor& m : mons) {
        if (!ev) return nullptr;
        uint64_t type = 0;
        if (static_cast<objc::ObjcObject*>(ev)->isa == g_cls_nsevent) {
            type = static_cast<NSEventObj*>(ev)->type;
            if (type < 64 && !(m.mask & (1ull << type))) continue;
        }
        auto fn = reinterpret_cast<void* (*)(void*, void*)>(
            *reinterpret_cast<void**>(static_cast<uint8_t*>(m.block) + 0x10));
        if (fn) ev = fn(m.block, ev);
        if (!ev && (type == kEvKeyDown || type == kEvKeyUp) &&
            input_path_first(std::string("monitor ") + event_selector(type))) {
            // UE: HandleNSEvent copies the key into its deferred queue (FMacApplication::DeferEvent: IME first, then
            // OnKeyDown / OnKeyChar on the game thread) and swallows it; an unhandled key comes back re-sent.
            MLR_LOGI(kInputTag, "Input path: %s taken by the game's local event monitor (handler %p)",
                     event_selector(type), m.block);
        }
    }
    return ev;
}

// Next responders set with -setNextResponder: (views and windows).
std::mutex g_responder_mtx;
std::unordered_map<void*, void*> g_next_responder;
std::unordered_map<void*, void*> g_content_view_window;  // content view -> its window

void* explicit_next_responder(void* r) {
    std::lock_guard lock(g_responder_mtx);
    auto it = g_next_responder.find(r);
    return it != g_next_responder.end() ? it->second : nullptr;
}

void set_next_responder(objc::ObjcObject* r, objc::SEL, void* next) {
    if (!r) return;
    {
        std::lock_guard lock(g_responder_mtx);
        g_next_responder[r] = next;
    }
    MLR_LOGI(kTag, "setNextResponder: %s %p -> %s %p", objc_class_name(r), static_cast<void*>(r), objc_class_name(next), next);
}

// View controllers and their views (-[NSViewController setView:]), under g_responder_mtx. The controller is a weak variable:
// the chain must not lead to one that is gone. A view is kept by its controller.
std::unordered_map<void*, void*> g_view_controller;  // view -> its controller
std::unordered_map<void*, void*> g_controller_view;  // controller -> its view

void note_view_controller(void* controller, void* old_view, void* view) {
    std::lock_guard lock(g_responder_mtx);
    if (old_view && old_view != view) {
        if (auto it = g_view_controller.find(old_view); it != g_view_controller.end()) objc::weak_store(&it->second, nullptr);
    }
    g_controller_view[controller] = view;
    if (view) objc::weak_store(&g_view_controller[view], controller);
}

void* controller_of_view(void* view) {
    void* c = nullptr;
    {
        std::lock_guard lock(g_responder_mtx);
        auto it = g_view_controller.find(view);
        if (it == g_view_controller.end()) return nullptr;
        c = objc::weak_load_retained(&it->second);
    }
    // Back to the references of its owners (the window, the game); they let go of it on the main thread, as this runs.
    if (c) objc::release_object(static_cast<objc::ObjcObject*>(c));
    return c;
}

struct ResponderLinks {
    void* explicit_next(void* r) const { return explicit_next_responder(r); }
    void* controller_of(void* r) const { return controller_of_view(r); }
    void* view_of(void* r) const {
        void* v = nullptr;
        {
            std::lock_guard lock(g_responder_mtx);
            if (auto it = g_controller_view.find(r); it != g_controller_view.end()) v = it->second;
        }
        return v && controller_of_view(v) == r ? v : nullptr;  // else `r` only took the address of a controller now gone
    }
    void* window_of(void* r) const {
        std::lock_guard lock(g_responder_mtx);
        auto it = g_content_view_window.find(r);
        return it != g_content_view_window.end() ? it->second : nullptr;
    }
};

// The first object along the responder chain from `r` (r, its next responder, ...) that implements `sel`.
void* responder_for(void* r, const char* sel) {
    return responder::find(r, ResponderLinks{}, [sel](void* o) { return object_responds(o, sel); });
}

// -[NSApplication sendEvent:]: what AppKit's window would do with it. Mouse events go to the content view (the
// GameView fills the window), key events and flagsChanged: to the first responder; each then along the responder
// chain to the first object that implements the event's method.
void nsapp_sendEvent(objc::ObjcObject*, objc::SEL, void* ev) {
    if (!ev || !g_cls_nsevent || static_cast<objc::ObjcObject*>(ev)->isa != g_cls_nsevent) return;
    auto* e = static_cast<NSEventObj*>(ev);
    if (e->type == 15) {
        // NSEventTypeApplicationDefined. AppKit hands it to the local monitors like any event: UE's re-sent key events
        // (FMacApplication::ResendEvent, subtype 0xf00, data1 = the original NSEvent) come back from its monitor as
        // the original event, which is then dispatched. Without a monitor answer there is nothing to deliver.
        void* out = apply_local_monitors(ev);
        static std::atomic<uint32_t> s_logs{0};
        if (s_logs.fetch_add(1, std::memory_order_relaxed) < 8) {
            MLR_LOGI(kTag, "AppKit sendEvent: application-defined event subtype 0x%x data1 0x%llx -> %s", e->subtype,
                     static_cast<unsigned long long>(e->data1),
                     !out ? "swallowed by a monitor" : out == ev ? "no handler" : "re-dispatched");
        }
        if (!out || out == ev) return;
        if (static_cast<objc::ObjcObject*>(out)->isa != g_cls_nsevent) return;
        e = static_cast<NSEventObj*>(out);
        ev = out;
    }
    const char* sel = event_selector(e->type);
    const bool key = e->type == kEvKeyDown || e->type == kEvKeyUp || e->type == kEvFlagsChanged;
    void* target = nullptr;
    if (key && sel) target = responder_for(g_first_responder.load(std::memory_order_acquire), sel);
    if (!target && sel) target = responder_for(g_event_view.load(std::memory_order_acquire), sel);
    if (!target) target = g_event_view.load(std::memory_order_acquire);  // for the log below
    if (!sel || !target || !object_responds(target, sel)) {
        static std::atomic<uint32_t> s_logs{0};
        if (s_logs.fetch_add(1, std::memory_order_relaxed) < 16) {
            MLR_LOGW(kTag, "AppKit sendEvent: type %llu (%s) dropped: no view that implements it (view=%p)",
                     static_cast<unsigned long long>(e->type), sel ? sel : "?", target);
        }
        if (key && e->key_code == kTextKeyCode && input_path_first("text dropped")) {
            MLR_LOGW(kInputTag, "Android keyboard text '%s' has nowhere to go: no first responder or content view "
                     "implements %s (first responder %p %s)", cf_string_utf8(e->chars).c_str(), sel ? sel : "?",
                     g_first_responder.load(std::memory_order_acquire),
                     objc_class_name(g_first_responder.load(std::memory_order_acquire)));
        }
        return;
    }
    if (input_path_first(std::string(sel) + " -> " + objc_class_name(target))) {
        MLR_LOGI(kInputTag, "Input path: %s -> %s %s %p (via -[NSApplication sendEvent:])", sel,
                 target == g_first_responder.load(std::memory_order_acquire) ? "first responder"
                 : target == g_event_view.load(std::memory_order_acquire)    ? "content view"
                                                                             : "next responder",
                 objc_class_name(target), target);
    }
    g_input_delivered.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<uint32_t> s_logs{0};
    if (s_logs.fetch_add(1, std::memory_order_relaxed) < 40) {
        MLR_LOGI(kTag, "AppKit event -> %p %s loc=(%.0f,%.0f) d=(%.1f,%.1f) scroll=(%.1f,%.1f) key=%u flags=0x%llx",
                 target, sel, e->x, e->y, e->dx, e->dy, e->sdx, e->sdy, e->key_code,
                 static_cast<unsigned long long>(e->flags));
    }
    objc::mlr_objc_msgSend(target, objc::register_selector(sel), ev);
}

// Deliver a notification to NSNotificationCenter observers whose name/object filter matches
// (empty name / nil object = any). Observers are called on the posting thread, outside the lock.
size_t post_notification(NSNotificationObj* n) {
    if (!n) return 0;
    const std::string name = extract_cfstring(n->name);
    std::vector<NotifEntry> hits;
    {
        std::lock_guard lock(g_notif_mtx);
        for (const NotifEntry& e : g_notif_entries) {
            if (!e.name.empty() && e.name != name) continue;
            if (e.object && e.object != n->object) continue;
            hits.push_back(e);
            // A reference of the delivery's own: an observer removed by another thread (or by an earlier observer
            // of this same post) must not free the block while it runs.
            if (e.block) darwin_Block_copy(e.block);
        }
    }
    for (const NotifEntry& e : hits) {
        if (e.observer && e.sel) {
            objc::mlr_objc_msgSend(e.observer, e.sel, n);
        } else if (e.block) {
            auto fn = *reinterpret_cast<void (**)(void*, void*)>(static_cast<uint8_t*>(e.block) + 0x10);
            if (fn) fn(e.block, n);
            darwin_Block_release(e.block);
        }
    }
    return hits.size();
}

// Posts a notification made here (make_notification, +1) and drops that reference afterwards, as the autorelease pool
// around a Foundation post would; an observer that keeps it retains it. Until 2026-12-09 each one leaked.
size_t post_new_notification(NSNotificationObj* n) {
    const size_t c = post_notification(n);
    if (n) objc::release_object(n);
    return c;
}

// --- Key-window state (AppKit focus) ---
// On macOS a window ordered front with makeKeyAndOrderFront: becomes the key window of the active app and
// AppKit then sends windowDidBecomeKey: to its delegate + posts NSWindowDidBecomeKeyNotification, and reports
// NSWindowOcclusionStateVisible via windowDidChangeOcclusionState:. CP2077 depends on these: GameWindowDelegate
// sets GameWindow.m_isActive, GameWindowController (observer of the notification) calls the engine's focus
// handler (0x103c4b1e4 -> 0x103e9dce4), which drives the Wwise "window focus" RTPC (1.0 focused, 0 when
// background-muted). Without them the game believed it was never focused and Wwise mixed silence.
// Delivered from the main run loop (as AppKit does from its event loop), not inside makeKeyAndOrderFront:.
std::atomic<void*> g_key_window_pending{nullptr};
std::atomic<void*> g_key_window{nullptr};
// The main window ([NSApp mainWindow]): made main by -makeMainWindow (UE5: -[FCocoaWindow orderFrontAndMakeMain:
// andKey:] = orderFront: + makeMainWindow + makeKeyWindow, never makeKeyAndOrderFront:) or -makeKeyAndOrderFront:.
// Until 0.1.79 -makeKeyWindow did nothing and +mainWindow / +keyWindow were always nil: in Palworld and Frostpunk 2
// -[NSEvent window] was nil for every key event, UE's FMacApplication::FindEventWindow found no window for it and
// FMacApplication::ProcessKeyDownEvent dropped all keys (no OnKeyDown / OnKeyChar, no IME), log 0.1.78.
std::atomic<void*> g_main_window{nullptr};
std::atomic<void*> g_main_window_pending{nullptr};  // -makeMainWindow: windowDidBecomeMain: on the next run loop tick
std::atomic<bool> g_window_occluded{false};
// The window the player saw was closed (-[NSWindow close]) at g_window_closed_ms; a window made or shown since clears it.
std::atomic<int64_t> g_window_closed_ms{0};

// The window key events belong to (-[NSEvent window]): the key window, else the one about to become key, else the
// main window, else `fallback` (the last window created).
void* event_window(void* fallback) {
    if (void* w = g_key_window.load(std::memory_order_acquire)) return w;
    if (void* w = g_key_window_pending.load(std::memory_order_acquire)) return w;
    if (void* w = g_main_window.load(std::memory_order_acquire)) return w;
    return fallback;
}
std::atomic<int> g_focus_change_pending{0};  // +1 become key / -1 resign key (Android resume / pause)

void send_window_event(void* w, const char* delegate_sel, const char* note_name) {
    void* delegate = objc::mlr_objc_msgSend(w, objc::register_selector("delegate"));
    NSNotificationObj* n = make_notification(framework_string_constant(note_name), w, nullptr);
    const bool to_delegate = object_responds(delegate, delegate_sel);
    if (to_delegate) objc::mlr_objc_msgSend(delegate, objc::register_selector(delegate_sel), n);
    const size_t observers = post_new_notification(n);
    MLR_LOGI(kTag, "AppKit: %s window=%p delegate=%p (delegate %s, %zu observer(s))", note_name, w, delegate,
             to_delegate ? "notified" : "does not implement it", observers);
}

// Screen size change asked for while the game runs (request_display_resize: the in-game "widescreen" switch):
// (width << 32) | height, 0 = none. Delivered on the main run loop like the focus events: the screen the game sees
// (NSScreen / NSWindow / NSView frame, CGDisplay mode) takes the new size, then the game is told the way AppKit
// tells an app whose display mode or window size changed.
std::atomic<uint64_t> g_display_resize_pending{0};

void deliver_pending_window_events() {
    if (const uint64_t rs = g_display_resize_pending.exchange(0, std::memory_order_acq_rel)) {
        const uint32_t nw = static_cast<uint32_t>(rs >> 32), nh = static_cast<uint32_t>(rs);
        const uint32_t ow = g_display.width, oh = g_display.height;
        g_display.width = nw;
        g_display.height = nh;
        NSNotificationObj* n = make_notification(framework_string_constant("NSApplicationDidChangeScreenParametersNotification"),
                                                 nullptr, nullptr);
        const size_t observers = post_new_notification(n);
        MLR_LOGI(kTag, "Display resized %ux%u -> %ux%u: NSApplicationDidChangeScreenParametersNotification to %zu "
                 "observer(s); the game has to set its drawable size itself", ow, oh, nw, nh, observers);
        if (void* w = g_key_window.load(std::memory_order_acquire)) {
            send_window_event(w, "windowDidResize:", "NSWindowDidResizeNotification");
            send_window_event(w, "windowDidChangeScreen:", "NSWindowDidChangeScreenNotification");
        }
    }
    if (void* w = g_main_window_pending.exchange(nullptr, std::memory_order_acq_rel)) {
        // AppKit tells the window that became main (-makeMainWindow) and posts the notification, as for key below.
        send_window_event(w, "windowDidBecomeMain:", "NSWindowDidBecomeMainNotification");
    }
    if (void* w = g_key_window_pending.exchange(nullptr, std::memory_order_acq_rel)) {
        void* prev = g_key_window.exchange(w, std::memory_order_acq_rel);
        if (prev != w) {
            if (prev) send_window_event(prev, "windowDidResignKey:", "NSWindowDidResignKeyNotification");
            g_window_occluded.store(false, std::memory_order_relaxed);
            send_window_event(w, "windowDidChangeOcclusionState:", "NSWindowDidChangeOcclusionStateNotification");
            send_window_event(w, "windowDidBecomeKey:", "NSWindowDidBecomeKeyNotification");
        }
    }
    const int change = g_focus_change_pending.exchange(0, std::memory_order_acq_rel);
    void* w = g_key_window.load(std::memory_order_acquire);
    if (!change || !w) return;
    const bool active = change > 0;
    g_window_occluded.store(!active, std::memory_order_relaxed);
    if (active) {
        send_window_event(w, "windowDidChangeOcclusionState:", "NSWindowDidChangeOcclusionStateNotification");
        send_window_event(w, "windowDidBecomeKey:", "NSWindowDidBecomeKeyNotification");
    } else {
        send_window_event(w, "windowDidResignKey:", "NSWindowDidResignKeyNotification");
        send_window_event(w, "windowDidChangeOcclusionState:", "NSWindowDidChangeOcclusionStateNotification");
    }
}

// --- CF C API ---
void* cf_string_create_cstr(void*, const char* cstr, uint32_t) {
    return make_nsstring(cstr ? cstr : "");
}
// CFStringCreateWithBytes honours the encoding (until 0.1.78 the bytes were always taken as UTF-8). Unreal's
// FString -> CFString conversion (TCHARToCFString) passes UTF-32LE: a path like "/storage/..." became "/" followed by
// NULs, and Frostpunk 2 chdir'ed to "/" and could not find its .uproject.
void cf_put_utf8(std::string& out, uint32_t cp) {
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp < 0xE000)) cp = 0xFFFD;
    if (cp < 0x80) { out.push_back(char(cp)); }
    else if (cp < 0x800) { out.push_back(char(0xC0 | (cp >> 6))); out.push_back(char(0x80 | (cp & 0x3F))); }
    else if (cp < 0x10000) {
        out.push_back(char(0xE0 | (cp >> 12))); out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(char(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(char(0xF0 | (cp >> 18))); out.push_back(char(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(char(0x80 | ((cp >> 6) & 0x3F))); out.push_back(char(0x80 | (cp & 0x3F)));
    }
}
void* cf_string_create_bytes(void*, const uint8_t* bytes, long num_bytes, uint32_t enc, bool external) {
    if (!bytes || num_bytes <= 0) return make_nsstring("");
    const size_t n = static_cast<size_t>(num_bytes);
    std::string out;
    switch (enc) {
        case 0x08000100: case 0x0600: case 0: case 0x0BFF:  // UTF-8, ASCII, MacRoman (ASCII part), NonLossyASCII
            out.assign(reinterpret_cast<const char*>(bytes), n);
            break;
        case 0x0201: case 0x0500:  // ISOLatin1, WindowsLatin1
            for (size_t i = 0; i < n; ++i) cf_put_utf8(out, bytes[i]);
            break;
        case 0x0100: case 0x10000100: case 0x14000100: {  // UTF-16 (host order / BOM), UTF-16BE, UTF-16LE
            bool be = enc == 0x10000100;
            size_t i = 0;
            if (enc == 0x0100 && n >= 2) {
                if (bytes[0] == 0xFE && bytes[1] == 0xFF) { be = true; i = 2; }
                else if (bytes[0] == 0xFF && bytes[1] == 0xFE) { i = 2; }
            }
            std::u16string u;
            u.reserve(n / 2);
            for (; i + 2 <= n; i += 2)
                u.push_back(be ? char16_t((bytes[i] << 8) | bytes[i + 1]) : char16_t(bytes[i] | (bytes[i + 1] << 8)));
            out = utf16_to_utf8(u.data(), u.size());
            break;
        }
        case 0x0c000100: case 0x18000100: case 0x1c000100: {  // UTF-32 (host order / BOM), UTF-32BE, UTF-32LE
            bool be = enc == 0x18000100;
            size_t i = 0;
            if (enc == 0x0c000100 && n >= 4) {
                if (bytes[0] == 0 && bytes[1] == 0 && bytes[2] == 0xFE && bytes[3] == 0xFF) { be = true; i = 4; }
                else if (bytes[0] == 0xFF && bytes[1] == 0xFE && bytes[2] == 0 && bytes[3] == 0) { i = 4; }
            }
            for (; i + 4 <= n; i += 4) {
                const uint32_t cp = be ? (uint32_t(bytes[i]) << 24 | uint32_t(bytes[i + 1]) << 16 |
                                          uint32_t(bytes[i + 2]) << 8 | bytes[i + 3])
                                       : (uint32_t(bytes[i]) | uint32_t(bytes[i + 1]) << 8 |
                                          uint32_t(bytes[i + 2]) << 16 | uint32_t(bytes[i + 3]) << 24);
                cf_put_utf8(out, cp);
            }
            break;
        }
        default: {
            static std::atomic<int> s_logged{0};
            if (s_logged.fetch_add(1) < 8)
                MLR_LOGW(kTag, "CFStringCreateWithBytes: encoding 0x%x not handled (read as UTF-8), caller %p", enc,
                         __builtin_return_address(0));
            out.assign(reinterpret_cast<const char*>(bytes), n);
            break;
        }
    }
    (void)external;
    return make_nsstring(out);
}
// UTF-8 copies of UTF-16 constant strings for CFStringGetCStringPtr / -UTF8String: made once per constant (constants
// are immortal), never freed.
const char* utf16_constant_as_utf8(const AppleCFConstantString* c) {
    static std::mutex s_mtx;
    static std::unordered_map<const void*, std::string> s_copies;
    std::lock_guard lock(s_mtx);
    auto it = s_copies.find(c);
    if (it == s_copies.end()) it = s_copies.emplace(c, cf_string_utf8(c)).first;
    return it->second.c_str();
}
const char* cf_string_get_cstr_ptr(void* s) {
    if (!s) return "";
    if (!cf_is_string(s)) {
        cf_log_once_per_class("CFStringGetCStringPtr / -UTF8String on a non-string (returns \"\")", s,
                              __builtin_return_address(0));
        return "";
    }
    auto* obj = static_cast<objc::ObjcObject*>(s);
    if (is_host_nsstring(obj)) return static_cast<CFStringObj*>(obj)->utf8.c_str();
    auto* cstr = static_cast<AppleCFConstantString*>(s);
    if (cstr->flags == kCFConstUtf16) return utf16_constant_as_utf8(cstr);
    return cstr->str ? cstr->str : "";
}
// CFString lengths are UTF-16 units (Apple); this was the UTF-8 byte count, so any non-ASCII string looked longer.
long cf_string_get_length(void* s) {
    return static_cast<long>(cf_string_utf16(s).size());
}
bool cf_string_get_cstr(void* s, char* buf, long buf_sz, uint32_t) {
    std::string str = extract_cfstring(s);
    if (!buf || buf_sz <= 0 || static_cast<long>(str.size() + 1) > buf_sz) return false;
    std::memcpy(buf, str.c_str(), str.size() + 1);
    return true;
}

// callbacks: NULL = the array does not own its values; anything else is kCFTypeArrayCallBacks here, and the array
// retains every value until it is released itself. Until 0.1.144 the values were never retained: the game builds
// its array of acceleration structure geometry descriptors this way and drops its own references, so the first
// -objectAtIndex: afterwards returned freed memory (crash in objc_msgSend, logs 165455 / 165642).
void* cf_array_create(void*, const void** vals, long count, void* callbacks) {
    auto* arr = static_cast<CFArrayObj*>(objc::alloc_object(g_cls_nsarray, sizeof(CFArrayObj)));
    new (&arr->items) std::vector<void*>();
    if (vals && count > 0) {
        arr->items.reserve(static_cast<size_t>(count));
        for (long i = 0; i < count; ++i) {
            arr->items.push_back(const_cast<void*>(vals[i]));
            if (callbacks) objc::retain_object(static_cast<objc::ObjcObject*>(const_cast<void*>(vals[i])));
        }
    }
    if (callbacks) {
        objc::set_object_dtor(arr, +[](objc::ObjcObject* o) {
            auto* a = static_cast<CFArrayObj*>(o);
            for (void* v : a->items) objc::release_object(static_cast<objc::ObjcObject*>(v));
            a->items.~vector();
        });
    } else {
        objc::set_object_dtor(arr, &cf_array_obj_dtor);
    }
    return arr;
}
long cf_array_get_count(void* arr_raw) {
    auto* arr = static_cast<CFArrayObj*>(arr_raw);
    return arr ? static_cast<long>(arr->items.size()) : 0;
}
const void* cf_array_get_value(void* arr_raw, long idx) {
    auto* arr = static_cast<CFArrayObj*>(arr_raw);
    if (!arr || idx < 0 || static_cast<size_t>(idx) >= arr->items.size()) return nullptr;
    return arr->items[static_cast<size_t>(idx)];
}
// CFArrayApplyFunction(array, CFRange{location, length}, applier, context): the range arrives in x1 / x2. InControl's
// native plugin (DREDGE) walks a gamepad's elements with it; unresolved, the pad had no buttons and no axes for it.
void cf_array_apply(void* arr_raw, long location, long length, void (*applier)(const void*, void*), void* ctx) {
    if (!arr_raw || !applier || cf_kind_of(arr_raw) != CfKind::kArray) return;
    const auto& items = static_cast<CFArrayObj*>(arr_raw)->items;
    const long n = static_cast<long>(items.size());
    if (location < 0 || length <= 0 || location >= n) return;
    const auto first = items.begin() + location;
    const std::vector<void*> part(first, first + std::min(length, n - location));  // the applier may change the array
    for (void* v : part) applier(v, ctx);
}

// Dictionary keys: cf_dictionary_key (string contents; numbers by value; other objects by identity, logged). Until
// the runtime audit of 2026-11-30 every key went through extract_cfstring, which read any non-string as a constant
// string (its +16 / +24 words as a char pointer and a length).
void* make_owning_dict(void* raw);
// value_callbacks (kCFTypeDictionaryValueCallBacks): the dictionary holds its values, as the mutable one does.
void* cf_dict_create(void*, const void** keys, const void** vals, long count, void*, void* value_callbacks) {
    auto* d = static_cast<CFDictObj*>(objc::alloc_object(g_cls_nsdict, sizeof(CFDictObj)));
    new (&d->kv) DictStore();
    objc::set_object_dtor(d, &cf_dict_obj_dtor);
    for (long i = 0; i < count; ++i) {
        if (keys && keys[i]) {
            d->kv[cf_dictionary_key(keys[i])] = vals ? const_cast<void*>(vals[i]) : nullptr;
        }
    }
    if (value_callbacks) make_owning_dict(d);
    return d;
}
bool cf_dict_get_value_if_present(void* dict_raw, const void* key, const void** out_val) {
    auto* d = static_cast<CFDictObj*>(dict_raw);
    if (!d || !key) return false;
    auto it = d->kv.find(cf_dictionary_key(key));
    if (it == d->kv.end()) return false;
    if (out_val) *out_val = it->second;
    return true;
}

void cf_release(void* obj) {
    objc::release_object(static_cast<objc::ObjcObject*>(obj));
}

// --- NSString / NSData / NSArray / NSProcessInfo / NSApplication / NSScreen / NSWindow ObjC IMPs ---
// The +stringWith... constructors hand their result to the caller's pool: objc::autorelease_owed (released when that
// pool closes if the string was only used where nothing keeps it, e.g. as a Metal label; left alone otherwise).
void* nsstr_stringWithUTF8String(objc::ObjcClass*, objc::SEL, const char* s) {
    return objc::autorelease_owed(make_nsstring(s ? s : ""));
}
void* nsstr_stringWithCStringEncoding(objc::ObjcClass*, objc::SEL, const char* s, uint64_t /*enc*/) {
    return objc::autorelease_owed(make_nsstring(s ? s : ""));
}
void* nsstr_initWithUTF8String(objc::ObjcObject* self, objc::SEL, const char* s) {
    if (!self) return nullptr;
    auto* o = static_cast<CFStringObj*>(self);
    new (&o->utf8) std::string(s ? s : "");
    objc::set_object_dtor(o, &cf_string_obj_dtor);
    return o;
}
void* nsstr_initWithCStringEncoding(objc::ObjcObject* self, objc::SEL, const char* s, uint64_t /*enc*/) {
    return nsstr_initWithUTF8String(self, nullptr, s);
}
const char* nsstr_UTF8String(objc::ObjcObject* self, objc::SEL) {
    return cf_string_get_cstr_ptr(self);
}
bool nsstr_getFileSystemRepresentation(objc::ObjcObject* self, objc::SEL, char* buf, unsigned long max_len) {
    std::string s = extract_cfstring(self);
    if (!buf || max_len == 0 || s.size() + 1 > max_len) return false;
    std::memcpy(buf, s.c_str(), s.size() + 1);
    return true;
}
// In UTF-16 units, as Foundation counts (and -characterAtIndex:, -rangeOfString: here). Until 0.3.8 these were UTF-8
// bytes: a loop over the characters of a Russian string ran past its end.
uint64_t nsstr_length(objc::ObjcObject* self, objc::SEL) {
    uint64_t n = 0;
    for (const char ch : extract_cfstring(self)) {
        const auto b = static_cast<uint8_t>(ch);
        if ((b & 0xC0) != 0x80) n += b >= 0xF0 ? 2 : 1;
    }
    return n;
}
uint64_t nsstr_lengthOfBytesUsingEncoding(objc::ObjcObject* self, objc::SEL, uint64_t /*enc*/) {
    return extract_cfstring(self).size();
}
bool nsstr_isEqualToString(objc::ObjcObject* self, objc::SEL, void* other) {
    if (!other) return false;
    return extract_cfstring(self) == extract_cfstring(other);
}
bool nsstr_hasPrefix(objc::ObjcObject* self, objc::SEL, void* prefix) {
    std::string a = extract_cfstring(self);
    std::string p = extract_cfstring(prefix);
    return a.size() >= p.size() && a.compare(0, p.size(), p) == 0;
}
bool nsstr_hasSuffix(objc::ObjcObject* self, objc::SEL, void* suffix) {
    std::string a = extract_cfstring(self);
    std::string s = extract_cfstring(suffix);
    return a.size() >= s.size() && a.compare(a.size() - s.size(), s.size(), s) == 0;
}
void* nsstr_stringByAppendingString(objc::ObjcObject* self, objc::SEL, void* other) {
    return make_nsstring(extract_cfstring(self) + extract_cfstring(other));
}
void* nsstr_stringByAppendingPathComponent(objc::ObjcObject* self, objc::SEL, void* comp) {
    std::string a = extract_cfstring(self);
    std::string b = extract_cfstring(comp);
    if (!a.empty() && a.back() != '/' && !b.empty() && b.front() != '/') a += '/';
    return make_nsstring(a + b);
}
void* nsstr_stringByDeletingLastPathComponent(objc::ObjcObject* self, objc::SEL) {
    std::string a = extract_cfstring(self);
    while (a.size() > 1 && a.back() == '/') a.pop_back();
    auto pos = a.rfind('/');
    if (pos == std::string::npos) return make_nsstring("");
    if (pos == 0) return make_nsstring("/");
    return make_nsstring(a.substr(0, pos));
}
void* nsstr_lastPathComponent(objc::ObjcObject* self, objc::SEL) {
    std::string a = extract_cfstring(self);
    while (a.size() > 1 && a.back() == '/') a.pop_back();
    auto pos = a.rfind('/');
    if (pos == std::string::npos) return make_nsstring(a);
    return make_nsstring(a.substr(pos + 1));
}
void* nsstr_pathExtension(objc::ObjcObject* self, objc::SEL) {
    std::string a = extract_cfstring(self);
    auto slash = a.rfind('/');
    std::string base = (slash == std::string::npos) ? a : a.substr(slash + 1);
    auto dot = base.rfind('.');
    if (dot == std::string::npos || dot == 0) return make_nsstring("");
    return make_nsstring(base.substr(dot + 1));
}
void* nsstr_stringByDeletingPathExtension(objc::ObjcObject* self, objc::SEL) {
    std::string a = extract_cfstring(self);
    auto slash = a.rfind('/');
    auto dot = a.rfind('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return make_nsstring(a);
    return make_nsstring(a.substr(0, dot));
}

void* nsdata_dataWithBytes(objc::ObjcClass* cls, objc::SEL, const void* bytes, size_t len) {
    auto* d = static_cast<CFDataObj*>(objc::alloc_object(cls ? cls : g_cls_nsdata, sizeof(CFDataObj)));
    new (&d->bytes) std::vector<uint8_t>();
    objc::set_object_dtor(d, &cf_data_obj_dtor);
    if (bytes && len > 0) {
        const auto* p = static_cast<const uint8_t*>(bytes);
        d->bytes.assign(p, p + len);
    }
    return objc::autorelease_object(d);
}
const void* nsdata_bytes(CFDataObj* self, objc::SEL) {
    return self && !self->bytes.empty() ? self->bytes.data() : nullptr;
}
size_t nsdata_length(CFDataObj* self, objc::SEL) {
    return self ? self->bytes.size() : 0;
}

// --- Retaining (Foundation-like) mutable containers ---------------------------------------------------------------
// Until 0.1.101 no NSMutableArray / NSMutableDictionary retained its values. Control's d3d.dylib
// (DeviceUtilRaytracing::endPipelineSetup 0x39064, the Apple9 ray tracing path) does
//   groups = [NSMutableDictionary new]; arr = [NSMutableArray new]; groups[key] = arr; [arr release];
//   ... [groups[key] addObject:fn]   (0x399f8 / 0x39a0c)
// and the array was already freed: objc_msgSend on a garbage receiver (log 0.1.100 022852).
void ns_value_retain(void* v) {
    if (v) objc::retain_object(static_cast<objc::ObjcObject*>(v));
}
void ns_value_release(void* v) {
    if (v) objc::release_object(static_cast<objc::ObjcObject*>(v));
}
void owning_array_dtor(objc::ObjcObject* o) {
    auto* a = static_cast<CFArrayObj*>(o);
    std::vector<void*> items;
    items.swap(a->items);
    a->items.~vector();
    for (void* v : items) ns_value_release(v);
}
void owning_dict_dtor(objc::ObjcObject* o) {
    auto* d = static_cast<CFDictObj*>(o);
    std::vector<void*> vals;
    vals.reserve(d->kv.size());
    for (auto& kv : d->kv) vals.push_back(kv.second);
    d->kv.~DictStore();
    for (void* v : vals) ns_value_release(v);
}
// The container takes a reference to every value it already holds and to each one added later.
void* make_owning_array(void* raw) {
    auto* a = static_cast<CFArrayObj*>(raw);
    if (!a || a->owns_values) return a;
    a->owns_values = true;
    for (void* v : a->items) ns_value_retain(v);
    objc::set_object_dtor(a, &owning_array_dtor);
    return a;
}
void* make_owning_dict(void* raw) {
    auto* d = static_cast<CFDictObj*>(raw);
    if (!d || d->owns_values) return d;
    d->owns_values = true;
    for (auto& kv : d->kv) ns_value_retain(kv.second);
    objc::set_object_dtor(d, &owning_dict_dtor);
    return d;
}
// What a literal's factory method returns: see objc::mark_factory_ref.
template <typename T>
T* literal(T* r) {
    objc::mark_factory_ref(r);
    return r;
}
void drop_literal_refs_in(void* v, int depth) {
    auto* o = static_cast<objc::ObjcObject*>(v);
    if (!o || depth > 16) return;
    // Values first, while the container holds them. One that does not is left alone: nothing else may.
    const CfKind kind = cf_kind_of(o);
    if (kind == CfKind::kArray && (o->isa == g_cls_nsarray || o->isa == g_cls_nsmutable_array)) {
        const auto* a = static_cast<CFArrayObj*>(o);
        if (a->owns_values) for (void* x : a->items) drop_literal_refs_in(x, depth + 1);
    } else if (kind == CfKind::kDictionary && (o->isa == g_cls_nsdict || o->isa == g_cls_nsmutable_dict)) {
        const auto* d = static_cast<CFDictObj*>(o);
        if (d->owns_values) for (const auto& kv : d->kv) drop_literal_refs_in(kv.second, depth + 1);
    } else if (kind != CfKind::kNumber) {
        return;
    }
    objc::drop_factory_ref(o);
}
// A container that does not retain keeps its values by plain pointer: objc::keep_owed, so that a string from a
// +stringWith... constructor that is also used as a Metal label is not released under it.
void arr_insert(CFArrayObj* a, size_t pos, void* v) {
    if (a->owns_values) ns_value_retain(v);
    else objc::keep_owed(v);
    a->items.insert(a->items.begin() + static_cast<ptrdiff_t>(std::min(pos, a->items.size())), v);
}
void arr_replace(CFArrayObj* a, size_t i, void* v) {
    void* old = a->items[i];
    if (old == v) return;
    if (a->owns_values) ns_value_retain(v);
    else objc::keep_owed(v);
    a->items[i] = v;
    if (a->owns_values) ns_value_release(old);
}
// Removes items [from, to); released after they left the array (a value's dealloc may look at the array).
void arr_erase(CFArrayObj* a, size_t from, size_t to) {
    to = std::min(to, a->items.size());
    if (from >= to) return;
    std::vector<void*> gone(a->items.begin() + static_cast<ptrdiff_t>(from), a->items.begin() + static_cast<ptrdiff_t>(to));
    a->items.erase(a->items.begin() + static_cast<ptrdiff_t>(from), a->items.begin() + static_cast<ptrdiff_t>(to));
    if (a->owns_values) for (void* v : gone) ns_value_release(v);
}
template <typename Pred>
void arr_erase_if(CFArrayObj* a, Pred pred) {
    std::vector<void*> gone;
    auto& v = a->items;
    auto it = std::remove_if(v.begin(), v.end(), [&](void* x) {
        if (!pred(x)) return false;
        gone.push_back(x);
        return true;
    });
    v.erase(it, v.end());
    if (a->owns_values) for (void* x : gone) ns_value_release(x);
}
void dict_put(CFDictObj* d, const std::string& k, void* v) {
    auto it = d->kv.find(k);
    if (it != d->kv.end() && it->second == v) return;
    if (d->owns_values) ns_value_retain(v);
    else objc::keep_owed(v);
    if (it == d->kv.end()) {
        d->kv.emplace(k, v);
        return;
    }
    void* old = it->second;
    it->second = v;
    if (d->owns_values) ns_value_release(old);
}
void dict_erase(CFDictObj* d, const std::string& k) {
    auto it = d->kv.find(k);
    if (it == d->kv.end()) return;
    void* old = it->second;
    d->kv.erase(it);
    if (d->owns_values) ns_value_release(old);
}
void dict_clear(CFDictObj* d) {
    std::vector<void*> vals;
    if (d->owns_values) for (auto& kv : d->kv) vals.push_back(kv.second);
    d->kv.clear();
    for (void* v : vals) ns_value_release(v);
}

void* nsarr_count(CFArrayObj* self, objc::SEL) {
    return reinterpret_cast<void*>(self ? self->items.size() : 0);
}
void* nsarr_objectAtIndex(CFArrayObj* self, objc::SEL, size_t idx) {
    return (self && idx < self->items.size()) ? self->items[idx] : nullptr;
}
void* nsarr_cls_array(objc::ObjcClass* cls, objc::SEL) {
    auto* arr = static_cast<CFArrayObj*>(objc::alloc_object(cls ? cls : g_cls_nsarray, sizeof(CFArrayObj)));
    new (&arr->items) std::vector<void*>();
    objc::set_object_dtor(arr, &cf_array_obj_dtor);
    return arr;
}
void* nsarr_init(CFArrayObj* self, objc::SEL) {
    if (self) {
        new (&self->items) std::vector<void*>();
        objc::set_object_dtor(self, &cf_array_obj_dtor);
    }
    return self;
}
void nsarr_addObject(CFArrayObj* self, objc::SEL, void* obj) {
    if (self && obj) arr_insert(self, self->items.size(), obj);
}
void nsarr_removeObject(CFArrayObj* self, objc::SEL, void* obj) {
    if (self) arr_erase_if(self, [obj](void* x) { return x == obj; });
}
void nsarr_removeAll(CFArrayObj* self, objc::SEL) {
    if (self) arr_erase(self, 0, self->items.size());
}
// NSMutableArray / NSMutableDictionary made by the game: -init (also +new), +array, +dictionary ... retain values.
void* nsmarr_init(CFArrayObj* self, objc::SEL s) {
    return make_owning_array(nsarr_init(self, s));
}
void* nsmarr_cls_array(objc::ObjcClass* cls, objc::SEL s) {
    return make_owning_array(nsarr_cls_array(cls, s));
}

void* nsdict_cls_dict(objc::ObjcClass* cls, objc::SEL) {
    auto* d = static_cast<CFDictObj*>(objc::alloc_object(cls ? cls : g_cls_nsdict, sizeof(CFDictObj)));
    new (&d->kv) DictStore();
    objc::set_object_dtor(d, &cf_dict_obj_dtor);
    return d;
}
void* nsdict_init(CFDictObj* self, objc::SEL) {
    if (self) {
        new (&self->kv) DictStore();
        objc::set_object_dtor(self, &cf_dict_obj_dtor);
    }
    return self;
}
void* nsdict_objectForKey(CFDictObj* self, objc::SEL, void* key) {
    if (!self || !key) return nullptr;
    auto it = self->kv.find(cf_dictionary_key(key));
    return (it != self->kv.end()) ? it->second : nullptr;
}
void nsdict_setObjectForKey(CFDictObj* self, objc::SEL, void* val, void* key) {
    if (!self || !key) return;
    std::string k = cf_dictionary_key(key);
    if (val) dict_put(self, k, val);
    else dict_erase(self, k);
}
void* nsmdict_init(CFDictObj* self, objc::SEL s) {
    return make_owning_dict(nsdict_init(self, s));
}
void* nsmdict_cls_dict(objc::ObjcClass* cls, objc::SEL s) {
    return make_owning_dict(nsdict_cls_dict(cls, s));
}

void nsnc_addObserver(objc::ObjcObject*, objc::SEL, void* observer, objc::SEL sel, void* name, void* obj) {
    if (!observer || !sel) return;
    std::lock_guard lock(g_notif_mtx);
    g_notif_entries.push_back({observer, sel, nullptr, nullptr, name ? extract_cfstring(name) : "", obj});
}
// The center keeps its own copy of the block (Foundation copies it): the caller may pass a stack block, which is gone
// once the call returns. Before 0.1.74 the pointer itself was stored, and Control's main loop later jumped through a
// dead stack frame's invoke slot (PC 0x20 in post_notification).
void* nsnc_addObserverForName(objc::ObjcObject*, objc::SEL, void* name, void* obj, void*, void* block) {
    if (!block) return nullptr;
    void* copy = darwin_Block_copy(block);
    auto* tok = objc::alloc_object(objc::lookup_class("NSObject"), sizeof(objc::ObjcObject));
    std::lock_guard lock(g_notif_mtx);
    g_notif_entries.push_back({nullptr, nullptr, copy, tok, name ? extract_cfstring(name) : "", obj});
    return tok;
}
void nsnc_removeObserver(objc::ObjcObject*, objc::SEL, void* obs) {
    if (!obs) return;
    std::vector<void*> blocks;
    {
        std::lock_guard lock(g_notif_mtx);
        auto it = std::remove_if(g_notif_entries.begin(), g_notif_entries.end(),
                                 [obs](const NotifEntry& e) { return e.observer == obs || e.token == obs; });
        for (auto j = it; j != g_notif_entries.end(); ++j)
            if (j->block) blocks.push_back(j->block);
        g_notif_entries.erase(it, g_notif_entries.end());
    }
    for (void* b : blocks) darwin_Block_release(b);
}

void* nstimer_scheduled(objc::ObjcClass* cls, objc::SEL, double ti, void* target, objc::SEL selector, void* user_info, bool repeats) {
    auto* t = static_cast<NSTimerObj*>(objc::alloc_object(cls, sizeof(NSTimerObj)));
    t->interval_sec = ti;
    t->target = target;
    t->selector = selector;
    t->user_info = user_info;
    // Held until the timer leaves the run loop (tick_run_loop_timers); its +1 is the run loop's reference.
    if (target) objc::retain_object(static_cast<objc::ObjcObject*>(target));
    if (user_info) objc::retain_object(static_cast<objc::ObjcObject*>(user_info));
    t->repeats = repeats;
    t->valid = true;
    t->frames = is_frame_timer(selector, repeats);
    if (t->frames) g_has_frame_timer.store(true, std::memory_order_relaxed);
    t->next_fire_ns = now_steady_ns() + std::max<int64_t>(static_cast<int64_t>(ti * 1e9), vsync::kFastestTimerNs);
    {
        std::lock_guard lock(g_timer_mtx);
        g_timers.push_back(t);
    }
    wake_main_run_loop();  // a timer due sooner than the current wait
    MLR_LOGI(kTag, "NSTimer scheduled: ti=%.4f target=%p sel=%s repeats=%d",
             ti, target, selector ? selector : "?", repeats ? 1 : 0);
    return t;
}

void* nspi_processInfo(objc::ObjcClass*, objc::SEL) {
    if (!g_process_info) g_process_info = objc::alloc_object(g_cls_nsprocessinfo, sizeof(objc::ObjcObject));
    return g_process_info;
}
extern "C" uint64_t darwin_reported_memory_override();  // darwin_sysctl_env.cpp: 0 = no override

uint64_t nspi_physicalMemory(objc::ObjcObject*, objc::SEL) {
    // The launcher's "memory the game sees" (same value as sysctl hw.memsize then). Otherwise 10 GiB as it has always
    // been on 12 GB phones, but never more than the device has: a 6 or 8 GB phone was told 10 GiB here while hw.memsize
    // said its real size.
    if (const uint64_t forced = darwin_reported_memory_override()) return forced;
    constexpr uint64_t kCap = 10ULL * 1024 * 1024 * 1024;
    const uint64_t ram = device::info().ram_bytes;
    return ram ? std::min(kCap, ram) : kCap;
}
// The CPU count the game is told everywhere (docs/runtime-audit.md D4c: the system's, or the launcher's experiment).
uint64_t nspi_processorCount(objc::ObjcObject*, objc::SEL) {
    return static_cast<uint64_t>(darwin_reported_cpu_count());
}
struct NSOperatingSystemVersion {
    int64_t majorVersion;
    int64_t minorVersion;
    int64_t patchVersion;
};
NSOperatingSystemVersion nspi_operatingSystemVersion(objc::ObjcObject*, objc::SEL) {
    return {15, 5, 0};
}
void* nspi_operatingSystemVersionString(objc::ObjcObject*, objc::SEL) {
    // The macOS version the game is told, with the phone's real Android release after it.
    static const std::string s_text = "Version 15.5 (Machlator Android " +
                                      (device::info().android_release.empty() ? std::string("?")
                                                                              : device::info().android_release) + ")";
    return make_nsstring(s_text.c_str());
}

void* nsfm_defaultManager(objc::ObjcClass*, objc::SEL) {
    if (!g_file_manager) g_file_manager = objc::alloc_object(g_cls_nsfilemanager, sizeof(objc::ObjcObject));
    return g_file_manager;
}
void* nsnc_defaultCenter(objc::ObjcClass*, objc::SEL) {
    if (!g_notif_center) g_notif_center = objc::alloc_object(g_cls_nsnotification_center, sizeof(objc::ObjcObject));
    return g_notif_center;
}
// The first +sharedApplication makes NSApp an instance of the class it was sent to, as AppKit does: the principal class
// of Info.plist (Unity's PlayerApplication overrides -sendEvent:) gets its own methods. Sent to NSApplication itself
// (or a class that is not one of its subclasses) it is a plain NSApplication.
bool is_nsapp_subclass(objc::ObjcClass* cls) {
    for (int depth = 0; cls && depth < 64; ++depth) {
        if (cls == g_cls_nsapp) return true;
        cls = cls->superclass;
    }
    return false;
}
void* nsapp_sharedApplication(objc::ObjcClass* cls, objc::SEL) {
    if (!g_shared_app) {
        objc::ObjcClass* use = (cls && cls != g_cls_nsapp && is_nsapp_subclass(cls)) ? cls : g_cls_nsapp;
        g_shared_app = objc::alloc_object(use, sizeof(objc::ObjcObject));
        if (use != g_cls_nsapp) {
            MLR_LOGI(kTag, "NSApp is an instance of %s (a subclass of NSApplication)", use->name ? use->name : "?");
        } else if (cls && cls != g_cls_nsapp) {
            MLR_LOGW(kTag, "+sharedApplication sent to %s, which is not seen as a subclass of NSApplication: NSApp is a "
                     "plain NSApplication", cls->name ? cls->name : "?");
        }
    }
    return g_shared_app;
}
void nsapp_setDelegate(objc::ObjcObject*, objc::SEL, objc::ObjcObject* del) {
    // The application keeps its delegate alive. Control's main (ARC) does objc_alloc_init(AppDelegate),
    // [NSApp setDelegate:], [delegate registerForNotifications], objc_release(delegate), [NSApp run]: with a plain
    // pointer here the delegate was freed before -run, its memory reused, and nsapp_finishLaunching messaged the
    // freed object (Control 0.1.71 log 192831: SIGSEGV in mlr_objc_lookup_imp, isa = selector-name bytes).
    if (del == g_app_delegate) return;
    if (del) objc::retain_object(del);
    objc::ObjcObject* old = g_app_delegate;
    g_app_delegate = del;
    if (old) objc::release_object(old);
}
objc::ObjcObject* nsapp_delegate(objc::ObjcObject*, objc::SEL) {
    return g_app_delegate;
}
bool nsapp_setActivationPolicy(objc::ObjcObject*, objc::SEL, int64_t) { return true; }
void nsapp_activateIgnoringOtherApps(objc::ObjcObject*, objc::SEL, bool) {}
void nsapp_finishLaunching(objc::ObjcObject*, objc::SEL) {
    if (g_app_delegate) {
        // NSApplicationDelegate methods are optional: AppKit only sends the ones the delegate implements
        // (GameApplicationDelegate has no applicationWillFinishLaunching:, which logged as unimplemented).
        objc::SEL will_sel = objc::register_selector("applicationWillFinishLaunching:");
        const bool has_will = reinterpret_cast<bool (*)(void*, objc::SEL, objc::SEL)>(objc::mlr_objc_msgSend)(
            g_app_delegate, objc::register_selector("respondsToSelector:"), will_sel);
        if (has_will) objc::mlr_objc_msgSend(g_app_delegate, will_sel, g_shared_app);
        objc::SEL did_sel = objc::register_selector("applicationDidFinishLaunching:");
        MLR_LOGI(kTag, "Invoking [delegate applicationDidFinishLaunching:]");
        objc::mlr_objc_msgSend(g_app_delegate, did_sel, g_shared_app);
        MLR_LOGI(kTag, "Returned from [delegate applicationDidFinishLaunching:]");
    }
}
// --- The player's "quit" (request_app_quit) -----------------------------------------------------------------------
// As Cmd+Q does on a Mac, on the main thread: -applicationShouldTerminate: of the delegate (it may save and answer
// "later"), then -applicationWillTerminate:, then the end of -run. A game that runs its own event loop would be ended
// by exit() at that point: here its main thread stops and the launcher ends the process (app_quit_state).
std::atomic<bool> g_quit_requested{false};
std::atomic<int> g_quit_state{0};  // 0 none, 1 asked, 2 the game is done
bool g_in_nsapp_run = false;       // main thread only

bool delegate_responds(const char* name) {
    return g_app_delegate && reinterpret_cast<bool (*)(void*, objc::SEL, objc::SEL)>(objc::mlr_objc_msgSend)(
        g_app_delegate, objc::register_selector("respondsToSelector:"), objc::register_selector(name));
}
void finish_quit_on_main() {
    if (delegate_responds("applicationWillTerminate:")) {
        objc::mlr_objc_msgSend(g_app_delegate, objc::register_selector("applicationWillTerminate:"), nullptr);
    }
    MLR_LOGI(kTag, "Quit: the game was told it ends (%s)", g_in_nsapp_run ? "-run returns" : "its own event loop stops here");
    g_quit_state.store(2, std::memory_order_release);
    if (g_in_nsapp_run) {
        g_should_quit.store(true, std::memory_order_relaxed);
        return;
    }
    for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));  // exit() does not return either
}
void quit_if_asked_on_main() {
    if (!g_quit_requested.load(std::memory_order_relaxed) || !g_quit_requested.exchange(false)) return;
    int64_t answer = 1;  // NSTerminateNow
    if (delegate_responds("applicationShouldTerminate:")) {
        answer = static_cast<int64_t>(reinterpret_cast<uint64_t (*)(void*, objc::SEL, void*)>(objc::mlr_objc_msgSend)(
            g_app_delegate, objc::register_selector("applicationShouldTerminate:"), g_shared_app));
    }
    MLR_LOGI(kTag, "Quit asked by the player: the game's delegate answers %lld (0 no, 1 now, 2 later)",
             static_cast<long long>(answer));
    if (answer == 1) finish_quit_on_main();
}
// A Mac ends the application after its last window closed when the delegate wants that
// (-applicationShouldTerminateAfterLastWindowClosed:). Path of Exile leaves by closing its window (Esc on its first
// screen): up to 0.3.93 it ran on without one and took no more input. One second, for a game that makes the next window.
void quit_after_last_window() {
    const int64_t closed = g_window_closed_ms.load(std::memory_order_acquire);
    if (closed == 0 || now_steady_ms() - closed < 1000) return;
    g_window_closed_ms.store(0, std::memory_order_release);
    if (event_window(nullptr) || !delegate_responds("applicationShouldTerminateAfterLastWindowClosed:")) return;
    const bool quit = reinterpret_cast<bool (*)(void*, objc::SEL, void*)>(objc::mlr_objc_msgSend)(
        g_app_delegate, objc::register_selector("applicationShouldTerminateAfterLastWindowClosed:"), g_shared_app);
    MLR_LOGI(kTag, "The game closed its last window; its delegate %s", quit ? "wants to end then: quit" : "goes on without one");
    if (quit) g_quit_requested.store(true);
}
void nsapp_replyToShouldTerminate(objc::ObjcObject*, objc::SEL, bool yes) {
    MLR_LOGI(kTag, "replyToApplicationShouldTerminate: %s", yes ? "YES" : "NO");
    if (yes) finish_quit_on_main();
}

void nsapp_run(objc::ObjcObject* self, objc::SEL sel) {
    MLR_LOGI(kTag, "nsapp_run entered");
    g_in_nsapp_run = true;
    nsapp_finishLaunching(self, sel);
    int64_t start_ms = now_steady_ms();
    uint64_t max_ms = g_run_loop_max_ms.load(std::memory_order_relaxed);
    MLR_LOGI(kTag, "nsapp_run loop start (should_quit=%d, max_ms=%llu)",
             g_should_quit.load() ? 1 : 0, static_cast<unsigned long long>(max_ms));
    darwin_dispatch_set_main_queue_waker(&wake_main_run_loop);
    int64_t stats_ms = start_ms;
    uint64_t ticks = 0;
    while (!g_should_quit.load(std::memory_order_relaxed)) {
        quit_after_last_window();
        quit_if_asked_on_main();
        tick_run_loop_timers();
        // -[NSApplication run] dequeues the events itself (UE4 never calls nextEventMatchingMask:): local monitors
        // first, then -sendEvent: for what they let through.
        for (int n = 0; n < 256; ++n) {
            void* ev = input_next_event(~0ull, true);
            if (!ev) break;
            ev = apply_local_monitors(ev);
            if (ev) nsapp_sendEvent(self, nullptr, ev);
        }
        ++ticks;
        const int64_t now = now_steady_ms();
        int64_t cap = kRunLoopMaxWaitMs;
        if (max_ms > 0) {
            const int64_t left = static_cast<int64_t>(max_ms) - (now - start_ms);
            if (left <= 0) break;
            cap = std::min(cap, left);
        }
        if (now - stats_ms >= 60000) {
            const uint64_t waits = g_run_loop_waits.exchange(0, std::memory_order_relaxed);
            const uint64_t wakes = g_run_loop_wakes.exchange(0, std::memory_order_relaxed);
            MLR_LOGI(kTag, "Main run loop %.0fs (Ch6): %llu ticks, %llu waits, %llu ended by a wake-up, rest by a "
                     "timer or the %lld ms cap", (now - stats_ms) / 1000.0, static_cast<unsigned long long>(ticks),
                     static_cast<unsigned long long>(waits), static_cast<unsigned long long>(wakes),
                     static_cast<long long>(kRunLoopMaxWaitMs));
            stats_ms = now;
            ticks = 0;
        }
        wait_main_run_loop(cap);
    }
    darwin_dispatch_set_main_queue_waker(nullptr);
    MLR_LOGI(kTag, "nsapp_run exited (should_quit=%d)", g_should_quit.load() ? 1 : 0);
}
void nsapp_terminate(objc::ObjcObject*, objc::SEL sel, void*) {
    MLR_LOGW(kTag, "nsapp_terminate called via selector %s", sel ? sel : "?");
    g_should_quit.store(true, std::memory_order_relaxed);
    wake_main_run_loop();
}
// --- NSApplicationMain --------------------------------------------------------------------------------------------
// AppKit's NSApplicationMain: [<NSPrincipalClass> sharedApplication], load the NSMainNibFile nib (which makes the
// objects of the nib, the application's delegate among them, and connects them), then [NSApp run]; it never returns.
// Unity's player calls it from PlayerMain (UnityPlayer.dylib +0xd38888, Disco Elysium 0.1.80) and has no other
// reference to its delegate class PlayerAppDelegate: only MainMenu.nib names it. The Witcher 2 (eON) calls it too.
//
// Nibs are not decoded here. The delegate is found from what is certain in the nib: the names of the classes it
// instantiates are plain ASCII in both nib formats (NIBArchive class table, NSKeyedArchiver $classname / NSClassName),
// so every identifier in the nib's files is looked up among the game's ObjC classes, and the ones that implement
// -applicationDidFinishLaunching: or -applicationWillFinishLaunching: themselves are delegate candidates. Exactly one
// becomes NSApp's delegate (alloc / init / setDelegate:); none or several: logged, no delegate. The menu and the other
// objects of the nib are not made.
namespace {
std::string read_file_bytes(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}
// <key>name</key><string>value</string> of an XML Info.plist (a binary one answers "").
std::string info_plist_xml_string(const std::string& text, const char* key) {
    const std::string k = std::string("<key>") + key + "</key>";
    size_t p = text.find(k);
    if (p == std::string::npos) return {};
    p = text.find("<string>", p + k.size());
    const size_t e = p == std::string::npos ? p : text.find("</string>", p);
    if (e == std::string::npos) return {};
    // Only whitespace may lie between the key and its <string>.
    for (size_t i = text.find(k) + k.size(); i < p; ++i) {
        if (!std::isspace(static_cast<unsigned char>(text[i]))) return {};
    }
    return text.substr(p + 8, e - p - 8);
}
bool class_implements_itself(const objc::ObjcClass* cls, const char* sel) {
    return cls && cls->methods.find(std::string_view(sel)) != cls->methods.end();
}
// The files of a compiled nib: <path> itself, or a folder's keyedobjects*.nib.
void add_nib_files(const std::string& path, std::vector<std::string>& files) {
    struct stat st{};
    if (stat(path.c_str(), &st) != 0) return;
    if (!S_ISDIR(st.st_mode)) {
        files.push_back(path);
        return;
    }
    for (const char* f : {"/keyedobjects.nib", "/keyedobjects-101300.nib", "/keyedobjects-110000.nib",
                          "/objects.nib", "/designable.nib"}) {
        if (stat((path + f).c_str(), &st) == 0) files.push_back(path + f);
    }
}
// A resource of the app, looked for in Resources and the usual .lproj folders; "" when it is in none.
std::string find_ui_resource(const std::string& name) {
    struct stat st{};
    for (const char* dir : {"/", "/Base.lproj/", "/English.lproj/", "/en.lproj/"}) {
        std::string path = g_bundle_dir + "/Contents/Resources" + dir + name;
        if (stat(path.c_str(), &st) == 0) return path;
    }
    return {};
}
std::vector<std::string> list_nibs(const std::string& dir) {
    std::vector<std::string> out;
    if (DIR* d = opendir(dir.c_str())) {
        while (const dirent* e = readdir(d)) {
            const std::string_view n = e->d_name;
            if (n.size() > 4 && n.substr(n.size() - 4) == ".nib") out.emplace_back(n);
        }
        closedir(d);
    }
    std::sort(out.begin(), out.end());
    return out;
}
}  // namespace
// Makes and shows the first window of the main storyboard (frameworks_app_extra.inl).
void show_initial_controller(const std::string& storyboard_dir);
// A window is ordered to the front: one of a storyboard tells its content's controller so (there too).
void window_shown(void* window);
bool window_waits_to_show(const void* window);

int ns_application_main(int argc, const char** argv) {
    (void)argv;  // the program arguments are already the runtime's (darwin_set_program_args, _NSGetArgv)
    MLR_LOGI(kTag, "NSApplicationMain(argc=%d) called from %p", argc, __builtin_return_address(0));
    const std::string contents = g_bundle_dir + "/Contents";
    const std::string plist = read_file_bytes(contents + "/Info.plist");
    if (plist.rfind("bplist", 0) == 0) {
        MLR_LOGW(kTag, "NSApplicationMain: Info.plist is a binary plist, not read here: NSPrincipalClass and "
                 "NSMainNibFile unknown");
    }
    const std::string principal = info_plist_xml_string(plist, "NSPrincipalClass");
    const std::string nib = info_plist_xml_string(plist, "NSMainNibFile");
    const std::string storyboard = info_plist_xml_string(plist, "NSMainStoryboardFile");

    objc::ObjcClass* app_cls = principal.empty() ? nullptr : objc::lookup_class(principal.c_str());
    if (!principal.empty() && !app_cls) {
        MLR_LOGW(kTag, "NSApplicationMain: NSPrincipalClass '%s' is not a known class: NSApplication is used",
                 principal.c_str());
    }
    if (!app_cls) app_cls = g_cls_nsapp;
    static const objc::SEL s_shared = objc::register_selector("sharedApplication");
    void* app = objc::mlr_objc_msgSend(app_cls, s_shared);
    MLR_LOGI(kTag, "NSApplicationMain: principal class %s, NSApp %p, main nib '%s', main storyboard '%s'",
             app_cls->name ? app_cls->name : "?", app, nib.c_str(), storyboard.c_str());

    // A storyboard is a folder of nibs: the application scene's (MainMenu.nib, with the delegate in it) and one or two
    // per controller. The delegate is looked for in all of them, like in a nib.
    const std::string storyboard_dir = storyboard.empty() ? std::string() : find_ui_resource(storyboard + ".storyboardc");
    const bool plist_unread = principal.empty() && nib.empty() && storyboard.empty();
    if (!g_app_delegate && (!nib.empty() || !storyboard.empty() || plist_unread)) {
        // <name>.nib is a file, or a folder with keyedobjects*.nib; looked for in Resources and the usual .lproj.
        std::vector<std::string> files;
        if (!nib.empty()) add_nib_files(find_ui_resource(nib + ".nib"), files);
        for (const std::string& n : list_nibs(storyboard_dir)) add_nib_files(storyboard_dir + "/" + n, files);
        std::vector<objc::ObjcClass*> candidates;
        std::unordered_set<std::string> seen;
        std::string classes_found;
        std::string sizes;  // bytes read from each nib file, for the log
        std::string classes_other;  // names that are classes of the runtime, not of the game (not NS*)
        for (const auto& f : files) {
            const std::string bytes = read_file_bytes(f);
            sizes += (sizes.empty() ? "" : ", ") + std::to_string(bytes.size());
            if (bytes.empty()) {
                MLR_LOGW(kTag, "NSApplicationMain: nib file %s read empty (errno %d)", f.c_str(), errno);
            } else {
                char head[3 * 8 + 1] = {};
                for (size_t k = 0; k < 8 && k < bytes.size(); ++k) {
                    std::snprintf(head + k * 3, 4, "%02x ", static_cast<unsigned char>(bytes[k]));
                }
                const size_t zeros = static_cast<size_t>(std::count(bytes.begin(), bytes.end(), '\0'));
                MLR_LOGI(kTag, "NSApplicationMain: nib file %s: %zu bytes, starts %s(%zu zero bytes)", f.c_str(),
                         bytes.size(), head, zeros);
            }
            size_t i = 0;
            while (i < bytes.size()) {
                const auto c = static_cast<unsigned char>(bytes[i]);
                if (!(std::isalpha(c) || c == '_')) {
                    ++i;
                    continue;
                }
                size_t j = i;
                while (j < bytes.size() && (std::isalnum(static_cast<unsigned char>(bytes[j])) || bytes[j] == '_')) ++j;
                if (j - i >= 3 && j - i < 128) {
                    std::string name = bytes.substr(i, j - i);
                    if (seen.insert(name).second) {
                        objc::ObjcClass* cls = objc::lookup_class(name.c_str());
                        if (cls && !cls->from_game && name.rfind("NS", 0) != 0) {
                            classes_other += (classes_other.empty() ? "" : ", ") + name;
                        }
                        if (cls && cls->from_game) {
                            classes_found += (classes_found.empty() ? "" : ", ") + name;
                            if (class_implements_itself(cls, "applicationDidFinishLaunching:") ||
                                class_implements_itself(cls, "applicationWillFinishLaunching:")) {
                                candidates.push_back(cls);
                            }
                        }
                    }
                }
                i = j;
            }
        }
        if (files.empty()) {
            MLR_LOGW(kTag, "NSApplicationMain: main nib '%s' / storyboard '%s' not found under %s/Resources: no delegate from it",
                     nib.c_str(), storyboard.c_str(), contents.c_str());
        } else {
            MLR_LOGI(kTag, "NSApplicationMain: nib '%s' (%zu file(s), %s bytes) names game classes: %s; other classes: %s",
                     nib.empty() ? storyboard.c_str() : nib.c_str(), files.size(), sizes.c_str(),
                     classes_found.empty() ? "none" : classes_found.c_str(),
                     classes_other.empty() ? "none" : classes_other.c_str());
        }
        // Nothing usable from the nib (not found, not read, or no class of it is a delegate): the game's own classes
        // that implement the launch callbacks. Without a delegate a Unity player never starts (Paralives 0.3.33: the
        // run loop waited for ever with no frame).
        if (candidates.empty()) {
            std::vector<objc::ObjcClass*> all = objc::game_classes_implementing("applicationDidFinishLaunching:");
            for (objc::ObjcClass* c : objc::game_classes_implementing("applicationWillFinishLaunching:")) {
                if (std::find(all.begin(), all.end(), c) == all.end()) all.push_back(c);
            }
            std::string names;
            for (const objc::ObjcClass* c : all) names += (names.empty() ? "" : ", ") + std::string(c->name ? c->name : "?");
            MLR_LOGW(kTag, "NSApplicationMain: no delegate from the nib; game classes with a launch callback: %s",
                     names.empty() ? "none" : names.c_str());
            if (all.size() == 1) candidates = all;
        }
        if (candidates.size() == 1) {
            static const objc::SEL s_alloc = objc::register_selector("alloc");
            static const objc::SEL s_init = objc::register_selector("init");
            static const objc::SEL s_set_delegate = objc::register_selector("setDelegate:");
            void* del = objc::mlr_objc_msgSend(objc::mlr_objc_msgSend(candidates[0], s_alloc), s_init);
            objc::mlr_objc_msgSend(app, s_set_delegate, del);
            objc::release_object(static_cast<objc::ObjcObject*>(del));  // NSApp keeps it (nsapp_setDelegate)
            MLR_LOGI(kTag, "NSApplicationMain: delegate from the nib: %s %p", candidates[0]->name, del);
        } else if (!files.empty()) {
            MLR_LOGW(kTag, "NSApplicationMain: %zu delegate candidates in the nib (classes implementing "
                     "applicationDidFinishLaunching: / applicationWillFinishLaunching:): no delegate set",
                     candidates.size());
        }
    }
    if (!storyboard_dir.empty()) show_initial_controller(storyboard_dir);
    static const objc::SEL s_run = objc::register_selector("run");
    objc::mlr_objc_msgSend(app, s_run);
    MLR_LOGI(kTag, "NSApplicationMain: -run returned");
    return 0;
}

// The game calls this in a loop until nil (0x104eb974c) with untilDate = distantPast: never waits. The run loop
// sources are serviced once per pump, on the first call (no event handed out since the last nil).
void* nsapp_nextEventMatchingMask(objc::ObjcObject*, objc::SEL, uint64_t mask, void*, void*, bool dequeue) {
    static bool s_mid_pump = false;  // main thread only
    if (!s_mid_pump) {
        quit_if_asked_on_main();
        tick_run_loop_timers();
    }
    void* ev = input_next_event(mask, dequeue);
    // Local monitors see a dequeued event before the caller does; a swallowed one is skipped.
    while (ev && dequeue) {
        void* kept = apply_local_monitors(ev);
        if (kept) {
            ev = kept;
            break;
        }
        ev = input_next_event(mask, dequeue);
    }
    s_mid_pump = ev != nullptr;
    return ev;
}

// The one screen, its +[NSScreen screens] array and its -deviceDescription are made once and live for ever, as AppKit
// keeps them while the screen set does not change. Until the runtime audit of 2026-11-30 -screens and
// -deviceDescription built new objects on every call that nobody released (+0 results, never autoreleased), and the
// main screen was created without a guard against two threads asking at once. Function-local statics: initialised
// once even when threads race.
void* nsscreen_mainScreen(objc::ObjcClass*, objc::SEL) {
    static objc::ObjcObject* const s_screen = objc::alloc_object(g_cls_nsscreen, sizeof(objc::ObjcObject));
    return s_screen;
}
void* nsscreen_screens(objc::ObjcClass*, objc::SEL) {
    static void* const s_screens = [] {
        const void* arr[1] = {nsscreen_mainScreen(nullptr, nullptr)};
        return cf_array_create(nullptr, arr, 1, nullptr);
    }();
    return s_screens;
}
NSRect nsscreen_frame(objc::ObjcObject*, objc::SEL) {
    // Once: what the game is told about the screen (UE sizes its views and LOD screen sizes from the view, but a
    // window / resolution choice can start here).
    static std::atomic<bool> s_logged{false};
    if (!s_logged.exchange(true, std::memory_order_relaxed)) {
        MLR_LOGI(kTag, "NSScreen/NSWindow/NSView frame reported to the game: %ux%u points, backingScaleFactor %.2f",
                 static_cast<unsigned>(g_display.width), static_cast<unsigned>(g_display.height),
                 static_cast<double>(g_display.scale_factor));
    }
    return {0.0, 0.0, static_cast<double>(g_display.width), static_cast<double>(g_display.height)};
}
double nsscreen_backingScaleFactor(objc::ObjcObject*, objc::SEL) {
    return g_display.scale_factor;
}
// -convertRectToBacking: / -convertRectFromBacking: of NSScreen, NSWindow and NSView: points <-> pixels by the
// screen's backingScaleFactor (1.0 here, so frames in points are already pixels). Unity 6 asks the screen for its
// pixel size with [screen convertRectToBacking:[screen frame]]; while NSScreen had no such method the message
// answered like nil (a zero rect), Unity got a 0x0 display and quit with "Unity could not switch resolutions".
NSRect nsrect_to_backing(objc::ObjcObject*, objc::SEL, NSRect r) {
    const double s = g_display.scale_factor;
    return {r.x * s, r.y * s, r.w * s, r.h * s};
}
NSRect nsrect_from_backing(objc::ObjcObject*, objc::SEL, NSRect r) {
    const double s = g_display.scale_factor > 0.0f ? g_display.scale_factor : 1.0;
    return {r.x / s, r.y / s, r.w / s, r.h / s};
}
int64_t nsscreen_maximumFramesPerSecond(objc::ObjcObject*, objc::SEL) {
    return std::lround(g_display.refresh_hz);
}

void* nsurl_fileURLWithPath(objc::ObjcClass*, objc::SEL, void* path) {
    return make_nsstring(extract_cfstring(path));
}
void* nsurl_path(objc::ObjcObject* self, objc::SEL) {
    return self;
}

void* nsbundle_bundlePath(objc::ObjcObject*, objc::SEL) {
    return make_nsstring(g_bundle_dir);
}

// --- CoreGraphics Display Shims ---
uint32_t cg_main_display_id() {
    return 1;
}
uint32_t cg_get_active_display_list(uint32_t max_displays, uint32_t* displays, uint32_t* count) {
    if (displays && max_displays >= 1) displays[0] = 1;
    if (count) *count = 1;
    return 0;
}
NSRect cg_display_bounds(uint32_t) {
    return {0.0, 0.0, static_cast<double>(g_display.width), static_cast<double>(g_display.height)};
}
size_t cg_display_pixels_wide(uint32_t) { return g_display.width; }
size_t cg_display_pixels_high(uint32_t) { return g_display.height; }
bool cg_display_is_builtin(uint32_t) { return true; }
bool cg_display_is_in_mirror_set(uint32_t) { return false; }
// Built-in display vendor / model: the GPU's Vulkan vendor and model code (device_info.cpp), as these always were for
// the Adreno 825 (0x5143 Qualcomm, 0x825). Vulkan is up before the game starts (pipeline warm-up), so 0 is not seen.
uint32_t cg_display_vendor(uint32_t) { return device::gpu_vendor_id() & 0xFFFFu; }
uint32_t cg_display_model(uint32_t) { return device::gpu_model_code(); }
uint32_t cg_display_serial(uint32_t) { return 1; }
void* cg_display_copy_mode(uint32_t) { return reinterpret_cast<void*>(1); }
void* cg_display_copy_all_modes(uint32_t, void*) {
    const void* modes[1] = {reinterpret_cast<void*>(1)};
    return cf_array_create(nullptr, modes, 1, nullptr);
}
size_t cg_mode_get_width(void*) { return g_display.width; }
size_t cg_mode_get_height(void*) { return g_display.height; }
double cg_mode_get_refresh(void*) { return g_display.refresh_hz; }
void cg_mode_release(void*) {}
// The GameView's ClipCursor / UnLockCursor: (0x10458ebcc) disassociate the mouse in gameplay (the mouse turns the
// camera, the cursor stays put) and associate it in menus. The touch scheme reads this to pick its layout.
int cg_associate_mouse(bool connected) {
    const int mode = connected ? kCursorFree : kCursorLocked;
    if (!connected) {
        // Unity parks the cursor at the centre just before it locks it: the player's pointer keeps its own place.
        std::lock_guard lock(g_input_mtx);
        g_cursor_warped = false;
    }
    if (g_cursor_mode.exchange(mode, std::memory_order_acq_rel) != mode) {
        MLR_LOGI(kTag, "CGAssociateMouseAndMouseCursorPosition(%d): cursor %s", connected ? 1 : 0,
                 connected ? "free (menu)" : "locked (gameplay)");
    }
    return 0;
}
// Quartz global display coordinates: origin top-left. The game warps the cursor to the window centre when it locks it.
int cg_warp_mouse(NSPoint p) {
    std::lock_guard lock(g_input_mtx);
    g_cursor_x = cursor_clamp_x(p.x);
    g_cursor_y = cursor_clamp_y(view_h() - p.y);
    // With the cursor locked this is the game parking it at its window's centre; the player's pointer is not moved by that.
    if (g_cursor_mode.load(std::memory_order_relaxed) != kCursorLocked) g_cursor_warped = true;
    return 0;
}
// CGGetLastMouseDelta: the mouse's motion since the last call, in whole points, +y = down; what is left of a point stays
// for the next call. Unity's Input.GetAxis("Mouse X" / "Mouse Y") is this whenever no GCMouse gave it motion, and older
// Unity players have nothing else: it was 0 up to 0.3.72.
void cg_get_last_mouse_delta(int32_t* dx, int32_t* dy) {
    std::lock_guard lock(g_input_mtx);
    const auto whole = [](double& v) {
        const double w = std::clamp(std::trunc(v), -32768.0, 32767.0);
        v -= w;
        return static_cast<int32_t>(w);
    };
    const int32_t x = whole(g_last_delta_x), y = whole(g_last_delta_y);
    if (dx) *dx = x;
    if (dy) *dy = y;
}

// CGGetDisplaysWithPoint / WithRect (Quartz global coordinates): the one display covers [0, w) x [0, h). RE Village asks
// which display holds its window's corner (0x10831b96c, maxDisplays 8) before sizing the window.
int cg_get_displays_with_point(NSPoint p, uint32_t max_displays, uint32_t* displays, uint32_t* count) {
    const bool in = p.x >= 0.0 && p.y >= 0.0 && p.x < view_w() && p.y < view_h();
    if (displays && in && max_displays >= 1) displays[0] = 1;
    if (count) *count = in ? 1u : 0u;
    return 0;
}
int cg_get_displays_with_rect(NSRect r, uint32_t max_displays, uint32_t* displays, uint32_t* count) {
    const bool in = r.w > 0.0 && r.h > 0.0 && r.x < view_w() && r.y < view_h() && r.x + r.w > 0.0 && r.y + r.h > 0.0;
    if (displays && in && max_displays >= 1) displays[0] = 1;
    if (count) *count = in ? 1u : 0u;
    return 0;
}

// CGEventCreate(source): a snapshot of the input state now, as an NSEvent object (a real, released-by-CFRelease object;
// AppKit's -[NSEvent CGEvent] is the same pairing). RE Village creates one at start (0x10828ae34) and reads where the
// mouse is with CGEventGetLocation; until 0.2.17 the call was unresolved and returned NULL.
void* cg_event_create(void*) {
    if (!g_cls_nsevent) return nullptr;
    auto* e = static_cast<NSEventObj*>(objc::alloc_object(g_cls_nsevent, sizeof(NSEventObj)));
    if (!e) return nullptr;
    std::lock_guard lock(g_input_mtx);
    cursor_place_default_locked();
    e->type = move_type_locked();
    e->x = g_cursor_x;
    e->y = g_cursor_y;
    e->flags = g_modifier_flags;
    e->timestamp = event_timestamp();
    return e;
}
// CGEventCreateMouseEvent(source, CGEventType, location, CGMouseButton): the event types have NSEventType's numbers, and
// +[NSEvent eventWithCGEvent:] gives the same object back. Unity makes a "mouse moved" one at the window's centre when it
// locks the cursor and reads its location as the mouse's new place.
void* cg_event_create_mouse(void*, uint32_t type, NSPoint at, uint32_t button) {
    auto* e = static_cast<NSEventObj*>(cg_event_create(nullptr));
    if (!e) return nullptr;
    e->type = type;
    e->x = at.x;
    e->y = view_h() - at.y;
    e->button = button;
    e->clicks = type == kEvMouseMoved ? 0 : 1;
    return e;
}
// Quartz location: origin top-left (the event keeps AppKit's bottom-left one).
NSPoint cg_event_get_location(void* ev) {
    const auto* e = static_cast<const NSEventObj*>(ev);
    if (!e) return {0.0, 0.0};
    return {e->x, view_h() - e->y};
}
NSPoint cg_event_get_unflipped_location(void* ev) {
    const auto* e = static_cast<const NSEventObj*>(ev);
    if (!e) return {0.0, 0.0};
    return {e->x, e->y};
}
// CGEventSourceButtonState(stateID, CGMouseButton): left 0, right 1, centre 2, then the side buttons, as MouseButton.
bool cg_event_source_button_state(int32_t, uint32_t button) {
    if (button >= kMouseButtonCount) return false;
    std::lock_guard lock(g_input_mtx);
    return (g_mouse_buttons & (1u << button)) != 0;
}
// CGEventFlags share the bits of NSEventModifierFlags (Shift 1<<17, Control 1<<18, Option 1<<19, Command 1<<20).
uint64_t cg_event_source_flags_state(int32_t) {
    std::lock_guard lock(g_input_mtx);
    return g_modifier_flags;
}

// --- IOKit / NSLog / Globals ---
uint32_t g_io_main_port = 0;
void* g_cf_allocator_default = nullptr;
// kCFBooleanTrue / kCFBooleanFalse: real objects of class __NSCFBoolean (an NSNumber subclass, as on Apple: NSNumber
// methods, CFGetTypeID, CFNumberGetValue work on them). Each sits kStaticObjPrefix bytes into zeroed storage, where
// alloc_object's header would be: retain / release / autorelease find no header magic there and leave the object
// alone, so the booleans are immortal like Apple's. Until the runtime audit of 2026-11-30 kCFBooleanTrue pointed to a
// lone byte 1 (its "isa" was whatever followed it in memory) and kCFBooleanFalse was not exported.
constexpr size_t kStaticObjPrefix = 64;  // >= the 32-byte host object header
alignas(16) uint8_t g_cf_boolean_storage[2][kStaticObjPrefix + sizeof(CFNumberObj)] = {};
void* g_cf_boolean_true_ptr = nullptr;   // the values of the _kCFBooleanTrue / _kCFBooleanFalse globals
void* g_cf_boolean_false_ptr = nullptr;
AppleCFConstantString g_ns_default_runloop_mode = {nullptr, 0x7c8, "kCFRunLoopDefaultMode", 21};
AppleCFConstantString g_ns_common_modes = {nullptr, 0x7c8, "kCFRunLoopCommonModes", 21};
AppleCFConstantString g_ns_event_tracking_mode = {nullptr, 0x7c8, "NSEventTrackingRunLoopMode", 26};
AppleCFConstantString g_cocoa_err = {nullptr, 0x7c8, "NSCocoaErrorDomain", 18};
AppleCFConstantString g_posix_err = {nullptr, 0x7c8, "NSPOSIXErrorDomain", 18};
AppleCFConstantString g_osstatus_err = {nullptr, 0x7c8, "NSOSStatusErrorDomain", 21};
AppleCFConstantString g_mach_err = {nullptr, 0x7c8, "NSMachErrorDomain", 17};
AppleCFConstantString g_gc_ctrl_conn = {nullptr, 0x7c8, "GCControllerDidConnectNotification", 34};
AppleCFConstantString g_gc_ctrl_disc = {nullptr, 0x7c8, "GCControllerDidDisconnectNotification", 37};
alignas(16) uint8_t g_empty_nsarray_storage[64] = {};
void* g_empty_nsarray_ptr = g_empty_nsarray_storage;

std::atomic<void (*)(const std::string&)> g_nslog_observer{nullptr};

void darwin_nslog(void* fmt, ...) {
    std::string s = extract_cfstring(fmt);
    MLR_LOGI(kTag, "[NSLog] %s", s.c_str());
    // The format string as written (its arguments are not expanded here).
    if (auto* fn = g_nslog_observer.load(std::memory_order_acquire)) fn(s);
}

void* foundation_temp_dir() { return make_nsstring(g_docs_dir + "/tmp/"); }

// --- GameController.framework: one virtual controller fed by the Android on-screen pad ---
// CP2077 never polls -value. -[GameApplicationDelegate setupController:] (0x100030c5c) installs
// -setValueChangedHandler: blocks on every extendedGamepad element (buttons/dpad/triggers/sticks) and
// forwards (value, pressed) / (x, y) to its InputPatternManager. Controllers come from
// +[GCController controllers] at startup (0x100032114) plus GCControllerDidConnectNotification;
// -productCategory is compared against _GCProductCategoryDualSense/DualShock4/XboxOne for glyphs.
// On macOS the handlers run on the controller's handlerQueue (main queue): here they fire from the
// main run loop pump (tick_run_loop_timers), never from the Android UI thread.
enum GcSlot : int {
    kSlotA, kSlotB, kSlotX, kSlotY, kSlotLB, kSlotRB, kSlotL3, kSlotR3, kSlotMenu, kSlotOptions, kSlotHome,
    kSlotLT, kSlotRT,
    kSlotPadBase,  // 3 pads (dpad, left stick, right stick) x {up, down, left, right, xAxis, yAxis}
    kSlotCount = kSlotPadBase + 3 * 6,
};
enum GcKind : int { kGcButton = 1, kGcAxis, kGcPad };

struct GCElementObj : objc::ObjcObject {
    int kind;
    int slot;                // button/axis: value slot; pad: pad index 0..2
    void* value_handler;     // Block_copy'd, atomically swapped
    void* pressed_handler;
    GCElementObj* parts[6];  // pad only: up, down, left, right, xAxis, yAxis
    const char* name;
    void* gamepad;
};
struct GCGamepadObj : objc::ObjcObject {
    GCElementObj* buttons[kSlotPadBase];  // indexed by GcSlot (A..RT)
    GCElementObj* pads[3];                // dpad, leftThumbstick, rightThumbstick
    void* value_handler;
    void* controller;
    bool is_snap;              // a -capture snapshot: elements read `snap`, not the live values
    float snap[kSlotCount];
};
struct GCControllerObj : objc::ObjcObject {
    GCGamepadObj* gamepad;
    int64_t player_index;
    void* handler_queue;
};

std::mutex g_gp_mtx;
VirtualGamepadState g_gp_pending;
std::atomic<uint32_t> g_gp_seq{0};
uint32_t g_gp_seen_seq = 0;
std::atomic<float> g_gp_values[kSlotCount];  // state last delivered to the game (what -value reports)
GCControllerObj* g_vctrl = nullptr;
std::atomic<bool> g_gc_handlers_set{false};  // the game installed a value / pressed-changed handler
std::atomic<bool> g_gc_pad_read{false};       // the game asked the controller for its profile (gc_gamepad_read_by_game)

constexpr float kAnalogPressedThreshold = 0.25f;

// GCMouse: one virtual mouse fed by the same Android pointer input as the NSEvent mouse (push_mouse_*). Control's
// app.dylib (MouseMacos) takes it from +[GCMouse mice] / GCMouseDidConnectNotification and installs
// -[GCMouseInput setMouseMovedHandler:] for raw deltas; its buttons and wheel are GCControllerButtonInput /
// GCDeviceCursor elements whose slots start at kMouseSlotBase.
enum MouseSlot : int { kMsLeft, kMsRight, kMsMiddle, kMsScrollBase, kMsCount = kMsScrollBase + 6 };
constexpr int kMouseSlotBase = 1000;
struct GCMouseInputObj : objc::ObjcObject {
    GCElementObj* buttons[3];  // left, right, middle
    GCElementObj* scroll;      // GCDeviceCursor: up, down, left, right, xAxis, yAxis
    void* moved_handler;
    void* mouse;
};
struct GCMouseObj : objc::ObjcObject {
    GCMouseInputObj* input;
    void* handler_queue;
};
std::mutex g_ms_mtx;
double g_ms_dx = 0.0, g_ms_dy = 0.0, g_ms_sx = 0.0, g_ms_sy = 0.0;  // GameController axes: +x right, +y up
uint32_t g_ms_buttons = 0;
bool g_ms_dirty = false;
std::atomic<float> g_ms_values[kMsCount];
GCMouseObj* g_vmouse = nullptr;

// GCKeyboard: one virtual keyboard fed by the same key input as the NSEvent keyboard (push_key). Resident Evil
// Village (0x10815d3a0, -[GameControllerListener onKeyboardConnected:]) reads keys only from it: it takes the
// keyboard from GCKeyboardDidConnectNotification and installs -[GCKeyboardInput setKeyChangedHandler:]; the NSEvent
// key events it gets are not its game input. Its keys are GCControllerButtonInput elements, one per HID usage
// (GCKeyCode, keyboard page 0x07), whose slots start at kKeySlotBase.
constexpr int kKeySlotBase = 2000;
constexpr int kKeyCount = 256;
struct GCKeyboardInputObj : objc::ObjcObject {
    GCElementObj* keys[kKeyCount];  // by HID usage; nil where no Mac key has that usage
    void* key_handler;
    void* keyboard;
};
struct GCKeyboardObj : objc::ObjcObject {
    GCKeyboardInputObj* input;
    void* handler_queue;
};
std::mutex g_kb_mtx;
std::vector<std::pair<uint8_t, bool>> g_kb_pending;  // (HID usage, down), in order
std::atomic<float> g_kb_values[kKeyCount];
GCKeyboardObj* g_vkeyboard = nullptr;

bool is_mouse_slot(int slot) { return slot >= kMouseSlotBase && slot < kMouseSlotBase + kMsCount; }
bool is_key_slot(int slot) { return slot >= kKeySlotBase && slot < kKeySlotBase + kKeyCount; }

// How often the game read each button while it was down: in the log with the button's release. A press the game never
// read was lost on our side; one it read and did nothing with was not.
std::atomic<uint32_t> g_gp_reads[kSlotPadBase];

float gp_slot_value(int slot) {
    if (is_key_slot(slot)) return g_kb_values[slot - kKeySlotBase].load(std::memory_order_relaxed);
    if (is_mouse_slot(slot)) return g_ms_values[slot - kMouseSlotBase].load(std::memory_order_relaxed);
    if (slot < 0 || slot >= kSlotCount) return 0.0f;
    const float v = g_gp_values[slot].load(std::memory_order_relaxed);
    if (v != 0.0f && slot < kSlotPadBase) g_gp_reads[slot].fetch_add(1, std::memory_order_relaxed);
    return v;
}

// What an element reports: its snapshot's frozen value, or the live published one.
float elem_value(const GCElementObj* e) {
    if (e && (is_mouse_slot(e->slot) || is_key_slot(e->slot))) return gp_slot_value(e->slot);
    if (!e || e->slot < 0 || e->slot >= kSlotCount) return 0.0f;
    const auto* gp = static_cast<const GCGamepadObj*>(e->gamepad);
    return (gp && gp->is_snap) ? gp->snap[e->slot] : gp_slot_value(e->slot);
}

// -[GCController capture] snapshots (UE4 keeps the previous one to find presses: it compares two captures, so they
// must be distinct objects). A ring, reused round-robin: the caller holds at most the last two.
constexpr size_t kGcSnapshots = 8;
GCControllerObj* g_gc_snapshots[kGcSnapshots] = {};
std::atomic<uint32_t> g_gc_snapshot_next{0};

void gp_compute(const VirtualGamepadState& s, float out[kSlotCount]) {
    auto bit = [&](uint32_t b) { return ((s.buttons >> b) & 1u) ? 1.0f : 0.0f; };
    auto c1 = [](float v) { return v < -1.0f ? -1.0f : (v > 1.0f ? 1.0f : v); };
    auto c01 = [](float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); };
    static constexpr uint32_t kMap[] = {kVgpA, kVgpB, kVgpX, kVgpY, kVgpLeftShoulder, kVgpRightShoulder,
                                        kVgpLeftThumbstickButton, kVgpRightThumbstickButton,
                                        kVgpMenu, kVgpOptions, kVgpHome};
    for (int i = 0; i < 11; ++i) out[i] = bit(kMap[i]);
    out[kSlotLT] = c01(s.lt);
    out[kSlotRT] = c01(s.rt);
    const float px[3] = {bit(kVgpDpadRight) - bit(kVgpDpadLeft), c1(s.lx), c1(s.rx)};
    const float py[3] = {bit(kVgpDpadUp) - bit(kVgpDpadDown), c1(s.ly), c1(s.ry)};
    for (int p = 0; p < 3; ++p) {
        float* o = out + kSlotPadBase + p * 6;
        o[0] = py[p] > 0.0f ? py[p] : 0.0f;
        o[1] = py[p] < 0.0f ? -py[p] : 0.0f;
        o[2] = px[p] < 0.0f ? -px[p] : 0.0f;
        o[3] = px[p] > 0.0f ? px[p] : 0.0f;
        o[4] = px[p];
        o[5] = py[p];
    }
}

void* gc_block_invoke(void* blk) {
    return blk ? *reinterpret_cast<void**>(static_cast<uint8_t*>(blk) + 0x10) : nullptr;
}

// Block signatures (Apple GameController headers):
//   GCControllerButtonValueChangedHandler   void (^)(GCControllerButtonInput*, float value, BOOL pressed)
//   GCControllerAxisValueChangedHandler     void (^)(GCControllerAxisInput*, float value)
//   GCControllerDirectionPadValueChangedHandler void (^)(GCControllerDirectionPad*, float x, float y)
//   GCExtendedGamepadValueChangedHandler    void (^)(GCExtendedGamepad*, GCControllerElement*)
using GcButtonFn = void (*)(void*, void*, float, bool);
using GcAxisFn = void (*)(void*, void*, float);
using GcPadFn = void (*)(void*, void*, float, float);
using GcGamepadFn = void (*)(void*, void*, void*);

void gc_set_handler(void** slot, void* block, const char* what, const char* elem) {
    if (block) g_gc_handlers_set.store(true, std::memory_order_release);
    void* copy = block ? darwin_Block_copy(block) : nullptr;
    void* old = __atomic_exchange_n(slot, copy, __ATOMIC_ACQ_REL);
    if (old) darwin_Block_release(old);
    MLR_LOGI(kTag, "GameController: %s %s on %s", what, block ? "set" : "cleared", elem ? elem : "?");
}

void gc_fire_gamepad(GCElementObj* e) {
    if (!g_vctrl || !g_vctrl->gamepad) return;
    void* blk = __atomic_load_n(&g_vctrl->gamepad->value_handler, __ATOMIC_ACQUIRE);
    if (auto fn = reinterpret_cast<GcGamepadFn>(gc_block_invoke(blk))) fn(blk, g_vctrl->gamepad, e);
}

void gc_fire_button(GCElementObj* e, float ov, float nv) {
    if (!e) return;
    const bool was = ov > kAnalogPressedThreshold, now = nv > kAnalogPressedThreshold;
    void* blk = __atomic_load_n(&e->value_handler, __ATOMIC_ACQUIRE);
    if (auto fn = reinterpret_cast<GcButtonFn>(gc_block_invoke(blk))) fn(blk, e, nv, now);
    if (was != now) {
        void* pblk = __atomic_load_n(&e->pressed_handler, __ATOMIC_ACQUIRE);
        if (auto fn = reinterpret_cast<GcButtonFn>(gc_block_invoke(pblk))) fn(pblk, e, nv, now);
    }
    gc_fire_gamepad(e);
}

// Under g_gp_mtx: the changes the game has not been shown yet (pad_tap_logic.hpp).
PadButtonTaps g_gp_buttons;
PadTriggerTap g_gp_lt, g_gp_rt;

// One line for every button that goes down or up, 40 a minute at most; stick and trigger movement has its own few lines
// at the start. Up to 0.3.97 the first 24 states were logged whatever they were, and a moving stick used them up.
void log_pad_to_game(const VirtualGamepadState& st, uint32_t before, int64_t now_ns) {
    static int64_t s_down_ns[32] = {}, s_minute = 0;
    static int s_lines = 0, s_moves = 0;
    const uint32_t changed = before ^ st.buttons;
    if (changed == 0) {
        if (s_moves >= 12) return;
        ++s_moves;
    } else {
        if (now_ns - s_minute > 60'000'000'000LL) {
            s_minute = now_ns;
            s_lines = 0;
        }
        for (uint32_t d = changed & st.buttons; d != 0; d &= d - 1) s_down_ns[__builtin_ctz(d)] = now_ns;
        if (++s_lines > 40) return;
    }
    static constexpr int kSlotOfBit[][2] = {
        {kVgpA, kSlotA}, {kVgpB, kSlotB}, {kVgpX, kSlotX}, {kVgpY, kSlotY}, {kVgpLeftShoulder, kSlotLB},
        {kVgpRightShoulder, kSlotRB}, {kVgpMenu, kSlotMenu}, {kVgpOptions, kSlotOptions}};
    std::string up;
    for (uint32_t d = changed & before; d != 0; d &= d - 1) {
        const int b = __builtin_ctz(d);
        char buf[64];
        std::snprintf(buf, sizeof(buf), " | 0x%x was down %.0f ms", 1u << b,
                      static_cast<double>(now_ns - s_down_ns[b]) / 1e6);
        up += buf;
        for (const auto& m : kSlotOfBit) {
            if (m[0] != b) continue;
            std::snprintf(buf, sizeof(buf), ", read by the game %u times",
                          g_gp_reads[m[1]].exchange(0, std::memory_order_relaxed));
            up += buf;
        }
    }
    MLR_LOGI(kTag, "Virtual gamepad -> game: buttons=0x%x L=(%.2f,%.2f) R=(%.2f,%.2f) LT=%.2f RT=%.2f%s%s",
             st.buttons, st.lx, st.ly, st.rx, st.ry, st.lt, st.rt, up.c_str(),
             s_lines == 40 && changed ? " | no more button lines this minute" : "");
}

void pump_virtual_gamepad() {
    if (!g_vctrl || !g_vctrl->gamepad) return;
    const uint32_t seq = g_gp_seq.load(std::memory_order_acquire);
    const int64_t now_ns = now_steady_ns();
    const int64_t was_due = g_gp_due_ns.load(std::memory_order_relaxed);
    if (seq == g_gp_seen_seq && (was_due == 0 || now_ns < was_due)) return;
    // GCControllerDidBecomeCurrentNotification: macOS makes a controller +current when the player first uses it and
    // posts this then (Control's input.dylib observes it from a static initializer and switches its prompts to the
    // pad). Once, on the first input from the virtual pad, before that input reaches any handler.
    static bool s_became_current = false;
    if (!s_became_current) {
        s_became_current = true;
        // GCControllerDidConnectNotification: macOS posts it when a controller appears. Resident Evil Village takes
        // its pads only from it (-[GameControllerListener onGamePadConnected:], 0x10815c940: playerIndex, then
        // -setupExtendedGamepad: installs the handlers) and never asks +controllers. Posted once, on the first input,
        // and only to a game that has not installed handlers on the pad already: Cyberpunk takes it from +controllers
        // at startup and must not set it up a second time.
        if (!g_gc_handlers_set.load(std::memory_order_acquire)) {
            const size_t c = post_new_notification(make_notification(&g_gc_ctrl_conn, g_vctrl, nullptr));
            MLR_LOGI(kTag, "GameController: GCControllerDidConnectNotification posted (%zu observer(s)), playerIndex now %lld",
                     c, static_cast<long long>(g_vctrl->player_index));
        }
        const size_t n = post_notification(
            make_notification(framework_string_constant("GCControllerDidBecomeCurrentNotification"), g_vctrl, nullptr));
        MLR_LOGI(kTag, "GameController: GCControllerDidBecomeCurrentNotification posted (%zu observer(s))", n);
    }
    // The game's handlers index its 4 player slots with -playerIndex and abort() on anything else
    // (0x101903a4c: cmp x1,#4; b.hs abort). -assignControllerToPlayers sets it once the input system is up
    // (main-queue block from the 0x100030aa0 waiter). Until then the state stays pending, not dropped.
    const int64_t player = g_vctrl->player_index;
    // Only value-changed handlers need the player index (Cyberpunk). A game that installs none and polls -value
    // (UE4 / Lies of P never sets -playerIndex) gets the state at once.
    if ((player < 0 || player >= 4) && g_gc_handlers_set.load(std::memory_order_acquire)) {
        // Rewired's native plugin (Rewired_MacOS.bundle: Unity games, Mono and IL2CPP) installs the handlers and has a
        // -setPlayerIndex: wrapper it never calls, so the input stayed held for good and the pad did nothing (issue 29,
        // found with Vampire Survivors). macOS delivers input without a player index; here the pad becomes player 0, as
        // the issue's patch of the plugin did. Looked for at most once a second while held.
        static int64_t s_rewired_checked_ns = 0;
        if (now_ns - s_rewired_checked_ns >= 1'000'000'000LL) {
            s_rewired_checked_ns = now_ns;
            if (guest_image_loaded("Rewired_MacOS")) {
                g_vctrl->player_index = 0;
                MLR_LOGI(kTag, "Virtual gamepad: Rewired's plugin is loaded and never sets a player index: the pad is "
                         "player 0, its input goes to the game");
            }
        }
        if (g_vctrl->player_index < 0 || g_vctrl->player_index >= 4) {
            static std::atomic<bool> s_logged{false};
            if (!s_logged.exchange(true)) {
                MLR_LOGW(kTag, "Virtual gamepad: input held, game has not assigned a player index yet (playerIndex=%lld)",
                         static_cast<long long>(player));
            }
            return;
        }
    }
    static thread_local bool s_in_pump = false;  // a handler that pumps the run loop must not recurse
    if (s_in_pump) return;
    s_in_pump = true;
    VirtualGamepadState st;
    {
        std::lock_guard lock(g_gp_mtx);
        st = g_gp_pending;
        // A button pressed and let go between two turns of the run loop, or between two frames of the game, is shown as
        // held long enough for a game that looks once a frame. Up to 0.3.97 its release came with the next turn of the
        // run loop, which is at once when the loop has nothing else to do.
        int64_t due_ns = 0;
        st.buttons = g_gp_buttons.shown(now_ns, due_ns);
        st.lt = g_gp_lt.shown(st.lt, now_ns, due_ns);
        st.rt = g_gp_rt.shown(st.rt, now_ns, due_ns);
        g_gp_due_ns.store(due_ns, std::memory_order_release);
        g_gp_seen_seq = seq;
    }
    float nv[kSlotCount], ov[kSlotCount];
    gp_compute(st, nv);
    // Publish the whole snapshot first: a handler may read -value of other elements.
    for (int i = 0; i < kSlotCount; ++i) ov[i] = g_gp_values[i].exchange(nv[i], std::memory_order_relaxed);
    GCGamepadObj* gp = g_vctrl->gamepad;
    for (int s = 0; s < kSlotPadBase; ++s) {
        if (nv[s] != ov[s]) gc_fire_button(gp->buttons[s], ov[s], nv[s]);
    }
    for (int p = 0; p < 3; ++p) {
        GCElementObj* pad = gp->pads[p];
        const int base = kSlotPadBase + p * 6;
        for (int k = 0; k < 4; ++k) {
            if (nv[base + k] != ov[base + k]) gc_fire_button(pad->parts[k], ov[base + k], nv[base + k]);
        }
        for (int k = 4; k < 6; ++k) {
            if (nv[base + k] == ov[base + k]) continue;
            GCElementObj* ax = pad->parts[k];
            void* blk = __atomic_load_n(&ax->value_handler, __ATOMIC_ACQUIRE);
            if (auto fn = reinterpret_cast<GcAxisFn>(gc_block_invoke(blk))) fn(blk, ax, nv[base + k]);
        }
        if (nv[base + 4] != ov[base + 4] || nv[base + 5] != ov[base + 5]) {
            void* blk = __atomic_load_n(&pad->value_handler, __ATOMIC_ACQUIRE);
            if (auto fn = reinterpret_cast<GcPadFn>(gc_block_invoke(blk))) fn(blk, pad, nv[base + 4], nv[base + 5]);
            gc_fire_gamepad(pad);
        }
    }
    static uint32_t s_shown_buttons = 0;
    log_pad_to_game(st, s_shown_buttons, now_ns);
    s_shown_buttons = st.buttons;
    s_in_pump = false;
}

// Pointer input for GCMouse, from the Android thread (push_mouse_*): deltas and wheel accumulate until the main run
// loop pump hands them to the game. `button` < 0: no button change.
void gc_mouse_feed(double dx, double dy, int button, bool down, double sx, double sy) {
    std::lock_guard lock(g_ms_mtx);
    g_ms_dx += dx;
    g_ms_dy += dy;
    g_ms_sx += sx;
    g_ms_sy += sy;
    if (button >= 0 && button < 3) g_ms_buttons = down ? (g_ms_buttons | (1u << button)) : (g_ms_buttons & ~(1u << button));
    g_ms_dirty = true;
}

void gc_mouse_fire_button(GCElementObj* e, float ov, float nv) {
    if (!e) return;
    const bool now = nv > kAnalogPressedThreshold;
    void* blk = __atomic_load_n(&e->value_handler, __ATOMIC_ACQUIRE);
    if (auto fn = reinterpret_cast<GcButtonFn>(gc_block_invoke(blk))) fn(blk, e, nv, now);
    if ((ov > kAnalogPressedThreshold) != now) {
        void* pblk = __atomic_load_n(&e->pressed_handler, __ATOMIC_ACQUIRE);
        if (auto fn = reinterpret_cast<GcButtonFn>(gc_block_invoke(pblk))) fn(pblk, e, nv, now);
    }
}

// Main run loop: GCMouseDidConnectNotification on the first pointer input (macOS posts it when a mouse appears; the
// game may also have taken it from +mice already, and a second -setMouseMovedHandler: only replaces the block), then
// mouseMovedHandler (deltaX, deltaY), button handlers, and the wheel as a GCDeviceCursor whose value is the last
// notch (back to 0 on the next pump without wheel input, as the wheel's HID report does).
void pump_virtual_mouse() {
    if (!g_vmouse || !g_vmouse->input) return;
    static thread_local bool s_in_pump = false;
    if (s_in_pump) return;
    static bool s_wheel_held = false;
    double dx, dy, sx, sy;
    uint32_t buttons;
    {
        std::lock_guard lock(g_ms_mtx);
        if (!g_ms_dirty && !s_wheel_held) return;
        dx = g_ms_dx; dy = g_ms_dy; sx = g_ms_sx; sy = g_ms_sy;
        buttons = g_ms_buttons;
        g_ms_dx = g_ms_dy = g_ms_sx = g_ms_sy = 0.0;
        g_ms_dirty = false;
    }
    s_in_pump = true;
    static bool s_connected = false;
    if (!s_connected) {
        s_connected = true;
        const size_t n = post_notification(
            make_notification(framework_string_constant("GCMouseDidConnectNotification"), g_vmouse, nullptr));
        MLR_LOGI(kTag, "GameController: GCMouseDidConnectNotification posted (%zu observer(s))", n);
    }
    GCMouseInputObj* in = g_vmouse->input;
    if (dx != 0.0 || dy != 0.0) {
        void* blk = __atomic_load_n(&in->moved_handler, __ATOMIC_ACQUIRE);
        using MovedFn = void (*)(void*, void*, float, float);
        if (auto fn = reinterpret_cast<MovedFn>(gc_block_invoke(blk))) fn(blk, in, static_cast<float>(dx), static_cast<float>(dy));
    }
    for (int b = 0; b < 3; ++b) {
        const float nv = ((buttons >> b) & 1u) ? 1.0f : 0.0f;
        const float ov = g_ms_values[kMsLeft + b].exchange(nv, std::memory_order_relaxed);
        if (ov != nv) gc_mouse_fire_button(in->buttons[b], ov, nv);
    }
    // The wheel: up / down / left / right / xAxis / yAxis of the GCDeviceCursor.
    const float x = static_cast<float>(sx), y = static_cast<float>(sy);
    const float nv[6] = {y > 0 ? y : 0.0f, y < 0 ? -y : 0.0f, x < 0 ? -x : 0.0f, x > 0 ? x : 0.0f, x, y};
    float ov[6];
    for (int k = 0; k < 6; ++k) ov[k] = g_ms_values[kMsScrollBase + k].exchange(nv[k], std::memory_order_relaxed);
    GCElementObj* sc = in->scroll;
    if (sc) {
        for (int k = 0; k < 4; ++k) {
            if (nv[k] != ov[k]) gc_mouse_fire_button(sc->parts[k], ov[k], nv[k]);
        }
        for (int k = 4; k < 6; ++k) {
            if (nv[k] == ov[k]) continue;
            void* blk = __atomic_load_n(&sc->parts[k]->value_handler, __ATOMIC_ACQUIRE);
            if (auto fn = reinterpret_cast<GcAxisFn>(gc_block_invoke(blk))) fn(blk, sc->parts[k], nv[k]);
        }
        if (nv[4] != ov[4] || nv[5] != ov[5]) {
            void* blk = __atomic_load_n(&sc->value_handler, __ATOMIC_ACQUIRE);
            if (auto fn = reinterpret_cast<GcPadFn>(gc_block_invoke(blk))) fn(blk, sc, nv[4], nv[5]);
        }
    }
    s_wheel_held = x != 0.0f || y != 0.0f;
    s_in_pump = false;
}

// macOS virtual key code (kVK_*, Carbon Events.h) -> HID usage of the keyboard page (GCKeyCode), 0 = none.
uint8_t mac_key_to_hid(uint16_t k) {
    static constexpr uint8_t kMap[0x80] = {
        // 0x00 A S D F H G Z X
        0x04, 0x16, 0x07, 0x09, 0x0B, 0x0A, 0x1D, 0x1B,
        // 0x08 C V ISO§ B Q W E R
        0x06, 0x19, 0x64, 0x05, 0x14, 0x1A, 0x08, 0x15,
        // 0x10 Y T 1 2 3 4 6 5
        0x1C, 0x17, 0x1E, 0x1F, 0x20, 0x21, 0x23, 0x22,
        // 0x18 = 9 7 - 8 0 ] O
        0x2E, 0x26, 0x24, 0x2D, 0x25, 0x27, 0x30, 0x12,
        // 0x20 U [ I P Return L J '
        0x18, 0x2F, 0x0C, 0x13, 0x28, 0x0F, 0x0D, 0x34,
        // 0x28 K ; \ , / N M .
        0x0E, 0x33, 0x31, 0x36, 0x38, 0x11, 0x10, 0x37,
        // 0x30 Tab Space ` Delete - Escape RightCommand Command
        0x2B, 0x2C, 0x35, 0x2A, 0x00, 0x29, 0xE7, 0xE3,
        // 0x38 Shift CapsLock Option Control RightShift RightOption RightControl Function
        0xE1, 0x39, 0xE2, 0xE0, 0xE5, 0xE6, 0xE4, 0x00,
        // 0x40 F17 Keypad. - Keypad* - Keypad+ - KeypadClear
        0x6C, 0x63, 0x00, 0x55, 0x00, 0x57, 0x00, 0x53,
        // 0x48 VolumeUp VolumeDown Mute Keypad/ KeypadEnter - Keypad- F18
        0x80, 0x81, 0x7F, 0x54, 0x58, 0x00, 0x56, 0x6D,
        // 0x50 F19 Keypad= Keypad0 Keypad1 Keypad2 Keypad3 Keypad4 Keypad5
        0x6E, 0x67, 0x62, 0x59, 0x5A, 0x5B, 0x5C, 0x5D,
        // 0x58 Keypad6 Keypad7 F20 Keypad8 Keypad9 - - -
        0x5E, 0x5F, 0x6F, 0x60, 0x61, 0x00, 0x00, 0x00,
        // 0x60 F5 F6 F7 F3 F8 F9 - F11
        0x3E, 0x3F, 0x40, 0x3C, 0x41, 0x42, 0x00, 0x44,
        // 0x68 - F13 F16 F14 - F10 - F12
        0x00, 0x68, 0x6B, 0x69, 0x00, 0x43, 0x00, 0x45,
        // 0x70 - F15 Help(Insert) Home PageUp ForwardDelete F4 End
        0x00, 0x6A, 0x49, 0x4A, 0x4B, 0x4C, 0x3D, 0x4D,
        // 0x78 F2 PageDown F1 Left Right Down Up -
        0x3B, 0x4E, 0x3A, 0x50, 0x4F, 0x51, 0x52, 0x00,
    };
    return k < 0x80 ? kMap[k] : 0;
}

// Key input for GCKeyboard, from the Android thread (push_key): kept in order until the main run loop pump.
void gc_keyboard_feed(uint16_t mac_key, bool down) {
    const uint8_t hid = mac_key_to_hid(mac_key);
    if (!hid) return;
    std::lock_guard lock(g_kb_mtx);
    if (g_kb_pending.size() < 512) g_kb_pending.emplace_back(hid, down);
}

// Main run loop: GCKeyboardDidConnectNotification on the first key (macOS posts it for the keyboard it finds), then
// for each key change the key's own value / pressed handlers and the keyboard's keyChangedHandler
// (GCKeyboardInput*, GCControllerButtonInput* key, GCKeyCode keyCode, BOOL pressed).
void pump_virtual_keyboard() {
    if (!g_vkeyboard || !g_vkeyboard->input) return;
    static thread_local bool s_in_pump = false;
    if (s_in_pump) return;
    std::vector<std::pair<uint8_t, bool>> keys;
    {
        std::lock_guard lock(g_kb_mtx);
        if (g_kb_pending.empty()) return;
        keys.swap(g_kb_pending);
    }
    s_in_pump = true;
    static bool s_connected = false;
    if (!s_connected) {
        s_connected = true;
        const size_t n = post_notification(
            make_notification(framework_string_constant("GCKeyboardDidConnectNotification"), g_vkeyboard, nullptr));
        MLR_LOGI(kTag, "GameController: GCKeyboardDidConnectNotification posted (%zu observer(s))", n);
    }
    GCKeyboardInputObj* in = g_vkeyboard->input;
    static std::atomic<uint32_t> s_logs{0};
    for (const auto& [hid, down] : keys) {
        const float nv = down ? 1.0f : 0.0f;
        const float ov = g_kb_values[hid].exchange(nv, std::memory_order_relaxed);
        if (ov == nv) continue;
        GCElementObj* e = in->keys[hid];
        gc_mouse_fire_button(e, ov, nv);
        void* blk = __atomic_load_n(&in->key_handler, __ATOMIC_ACQUIRE);
        using KeyFn = void (*)(void*, void*, void*, int64_t, bool);
        if (auto fn = reinterpret_cast<KeyFn>(gc_block_invoke(blk))) fn(blk, in, e, hid, down);
        if (s_logs.fetch_add(1, std::memory_order_relaxed) < 16) {
            MLR_LOGI(kTag, "GCKeyboard -> game: key 0x%02x %s (keyChangedHandler %s)", hid, down ? "down" : "up",
                     blk ? "set" : "not set");
        }
    }
    s_in_pump = false;
}

void register_virtual_game_controller() {
    objc::ObjcClass* nsobj = objc::lookup_class("NSObject");
    objc::ObjcClass* cls_ctrl = objc::lookup_class("GCController");
    objc::ObjcClass* cls_elem = objc::register_class("GCControllerElement", nsobj, sizeof(GCElementObj));
    objc::ObjcClass* cls_btn = objc::register_class("GCControllerButtonInput", cls_elem, sizeof(GCElementObj));
    objc::ObjcClass* cls_axis = objc::register_class("GCControllerAxisInput", cls_elem, sizeof(GCElementObj));
    objc::ObjcClass* cls_pad = objc::register_class("GCControllerDirectionPad", cls_elem, sizeof(GCElementObj));
    objc::ObjcClass* cls_profile = objc::register_class("GCPhysicalInputProfile", nsobj, sizeof(GCGamepadObj));
    objc::ObjcClass* cls_gp = objc::register_class("GCExtendedGamepad", cls_profile, sizeof(GCGamepadObj));
    // The virtual pad says it is an Xbox One controller (-productCategory), so its profile is a GCXboxGamepad, as
    // GameController gives for one: -isKindOfClass: GCExtendedGamepad stays true (Control imports the class).
    objc::ObjcClass* cls_xbox = objc::register_class("GCXboxGamepad", cls_gp, sizeof(GCGamepadObj));
    if (!cls_ctrl || !cls_btn || !cls_axis || !cls_pad || !cls_gp || !cls_xbox) {
        MLR_LOGE(kTag, "GameController: class registration failed, virtual controller disabled");
        return;
    }
    for (auto& v : g_gp_values) v.store(0.0f, std::memory_order_relaxed);

    auto new_elem = [](objc::ObjcClass* cls, int kind, int slot, const char* name, void* gp) {
        auto* e = static_cast<GCElementObj*>(objc::alloc_object(cls, sizeof(GCElementObj)));
        e->kind = kind;
        e->slot = slot;
        e->name = name;
        e->gamepad = gp;
        return e;
    };
    // One object graph per controller: the live one (g_vctrl) and kGcSnapshots frozen copies for -capture.
    auto build_controller = [&](bool snapshot) -> GCControllerObj* {
    auto* gp = static_cast<GCGamepadObj*>(objc::alloc_object(cls_xbox, sizeof(GCGamepadObj)));
    gp->is_snap = snapshot;
    static const char* kButtonNames[kSlotPadBase] = {
        "buttonA", "buttonB", "buttonX", "buttonY", "leftShoulder", "rightShoulder",
        "leftThumbstickButton", "rightThumbstickButton", "buttonMenu", "buttonOptions", "buttonHome",
        "leftTrigger", "rightTrigger"};
    for (int s = 0; s < kSlotPadBase; ++s) gp->buttons[s] = new_elem(cls_btn, kGcButton, s, kButtonNames[s], gp);
    static const char* kPadNames[3] = {"dpad", "leftThumbstick", "rightThumbstick"};
    static const char* kPartNames[3][6] = {
        {"dpad.up", "dpad.down", "dpad.left", "dpad.right", "dpad.xAxis", "dpad.yAxis"},
        {"leftThumbstick.up", "leftThumbstick.down", "leftThumbstick.left", "leftThumbstick.right",
         "leftThumbstick.xAxis", "leftThumbstick.yAxis"},
        {"rightThumbstick.up", "rightThumbstick.down", "rightThumbstick.left", "rightThumbstick.right",
         "rightThumbstick.xAxis", "rightThumbstick.yAxis"}};
    for (int p = 0; p < 3; ++p) {
        GCElementObj* pad = new_elem(cls_pad, kGcPad, p, kPadNames[p], gp);
        const int base = kSlotPadBase + p * 6;
        for (int k = 0; k < 4; ++k) pad->parts[k] = new_elem(cls_btn, kGcButton, base + k, kPartNames[p][k], gp);
        for (int k = 4; k < 6; ++k) pad->parts[k] = new_elem(cls_axis, kGcAxis, base + k, kPartNames[p][k], gp);
        gp->pads[p] = pad;
    }
    auto* ctrl = static_cast<GCControllerObj*>(objc::alloc_object(cls_ctrl, sizeof(GCControllerObj)));
    ctrl->gamepad = gp;
    ctrl->player_index = -1;  // GCControllerPlayerIndexUnset
    gp->controller = ctrl;
    return ctrl;
    };
    GCControllerObj* ctrl = build_controller(false);
    GCGamepadObj* gp = ctrl->gamepad;
    g_vctrl = ctrl;
    for (auto& s : g_gc_snapshots) s = build_controller(true);

    using objc::IMP;
    // GCControllerElement / ButtonInput / AxisInput
    objc::register_method(cls_elem, "localizedName", reinterpret_cast<IMP>(+[](GCElementObj* e, objc::SEL) -> void* {
        return make_nsstring(e && e->name ? e->name : "");
    }));
    objc::register_method(cls_elem, "unmappedLocalizedName", reinterpret_cast<IMP>(+[](GCElementObj* e, objc::SEL) -> void* {
        return make_nsstring(e && e->name ? e->name : "");
    }));
    objc::register_method(cls_elem, "sfSymbolsName", reinterpret_cast<IMP>(+[](GCElementObj*, objc::SEL) -> void* { return nullptr; }));
    // Asked of buttons, direction pads and axes by Rewired (issue 29): no symbol, as sfSymbolsName.
    objc::register_method(cls_elem, "unmappedSfSymbolsName",
                          reinterpret_cast<IMP>(+[](GCElementObj*, objc::SEL) -> void* { return nullptr; }));
    objc::register_method(cls_elem, "collection", reinterpret_cast<IMP>(+[](GCElementObj*, objc::SEL) -> void* { return nullptr; }));
    objc::register_method(cls_elem, "isBoundToSystemGesture", reinterpret_cast<IMP>(+[](GCElementObj*, objc::SEL) -> bool { return false; }));
    objc::register_method(cls_elem, "isAnalog", reinterpret_cast<IMP>(+[](GCElementObj* e, objc::SEL) -> bool {
        if (!e) return false;
        if (is_key_slot(e->slot)) return false;
        if (is_mouse_slot(e->slot)) return e->slot >= kMouseSlotBase + kMsScrollBase;  // wheel axes; buttons are not
        if (e->kind == kGcButton) return e->slot == kSlotLT || e->slot == kSlotRT || e->slot >= kSlotPadBase + 6;
        return e->kind == kGcAxis ? e->slot >= kSlotPadBase + 6 : e->slot > 0;
    }));
    objc::register_method(cls_btn, "value", reinterpret_cast<IMP>(+[](GCElementObj* e, objc::SEL) -> float {
        return elem_value(e);
    }));
    objc::register_method(cls_btn, "isPressed", reinterpret_cast<IMP>(+[](GCElementObj* e, objc::SEL) -> bool {
        return elem_value(e) > kAnalogPressedThreshold;
    }));
    objc::register_method(cls_btn, "isTouched", reinterpret_cast<IMP>(+[](GCElementObj* e, objc::SEL) -> bool {
        return elem_value(e) > 0.0f;
    }));
    objc::register_method(cls_btn, "setValueChangedHandler:", reinterpret_cast<IMP>(+[](GCElementObj* e, objc::SEL, void* blk) {
        if (e) gc_set_handler(&e->value_handler, blk, "valueChangedHandler", e->name);
    }));
    objc::register_method(cls_btn, "valueChangedHandler", reinterpret_cast<IMP>(+[](GCElementObj* e, objc::SEL) -> void* {
        return e ? __atomic_load_n(&e->value_handler, __ATOMIC_ACQUIRE) : nullptr;
    }));
    objc::register_method(cls_btn, "setPressedChangedHandler:", reinterpret_cast<IMP>(+[](GCElementObj* e, objc::SEL, void* blk) {
        if (e) gc_set_handler(&e->pressed_handler, blk, "pressedChangedHandler", e->name);
    }));
    objc::register_method(cls_btn, "pressedChangedHandler", reinterpret_cast<IMP>(+[](GCElementObj* e, objc::SEL) -> void* {
        return e ? __atomic_load_n(&e->pressed_handler, __ATOMIC_ACQUIRE) : nullptr;
    }));
    objc::register_method(cls_axis, "value", reinterpret_cast<IMP>(+[](GCElementObj* e, objc::SEL) -> float {
        return elem_value(e);
    }));
    objc::register_method(cls_axis, "setValueChangedHandler:", reinterpret_cast<IMP>(+[](GCElementObj* e, objc::SEL, void* blk) {
        if (e) gc_set_handler(&e->value_handler, blk, "valueChangedHandler", e->name);
    }));
    objc::register_method(cls_axis, "valueChangedHandler", reinterpret_cast<IMP>(+[](GCElementObj* e, objc::SEL) -> void* {
        return e ? __atomic_load_n(&e->value_handler, __ATOMIC_ACQUIRE) : nullptr;
    }));
    // GCControllerDirectionPad
    static const char* kPartSels[6] = {"up", "down", "left", "right", "xAxis", "yAxis"};
    static const IMP kPartImps[6] = {
        reinterpret_cast<IMP>(+[](GCElementObj* e, objc::SEL) -> void* { return e ? e->parts[0] : nullptr; }),
        reinterpret_cast<IMP>(+[](GCElementObj* e, objc::SEL) -> void* { return e ? e->parts[1] : nullptr; }),
        reinterpret_cast<IMP>(+[](GCElementObj* e, objc::SEL) -> void* { return e ? e->parts[2] : nullptr; }),
        reinterpret_cast<IMP>(+[](GCElementObj* e, objc::SEL) -> void* { return e ? e->parts[3] : nullptr; }),
        reinterpret_cast<IMP>(+[](GCElementObj* e, objc::SEL) -> void* { return e ? e->parts[4] : nullptr; }),
        reinterpret_cast<IMP>(+[](GCElementObj* e, objc::SEL) -> void* { return e ? e->parts[5] : nullptr; }),
    };
    for (int k = 0; k < 6; ++k) objc::register_method(cls_pad, kPartSels[k], kPartImps[k]);
    objc::register_method(cls_pad, "setValueChangedHandler:", reinterpret_cast<IMP>(+[](GCElementObj* e, objc::SEL, void* blk) {
        if (e) gc_set_handler(&e->value_handler, blk, "valueChangedHandler", e->name);
    }));
    objc::register_method(cls_pad, "valueChangedHandler", reinterpret_cast<IMP>(+[](GCElementObj* e, objc::SEL) -> void* {
        return e ? __atomic_load_n(&e->value_handler, __ATOMIC_ACQUIRE) : nullptr;
    }));

    // GCExtendedGamepad (also returned as -physicalInputProfile; not a GCDualSenseGamepad, so the
    // game skips the adaptive-trigger / touchpad paths).
    static const char* kGpSels[kSlotPadBase] = {
        "buttonA", "buttonB", "buttonX", "buttonY", "leftShoulder", "rightShoulder",
        "leftThumbstickButton", "rightThumbstickButton", "buttonMenu", "buttonOptions", "buttonHome",
        "leftTrigger", "rightTrigger"};
#define MLR_GP_BTN(i) reinterpret_cast<IMP>(+[](GCGamepadObj* g, objc::SEL) -> void* { return g ? g->buttons[i] : nullptr; })
    static const IMP kGpImps[kSlotPadBase] = {
        MLR_GP_BTN(0), MLR_GP_BTN(1), MLR_GP_BTN(2), MLR_GP_BTN(3), MLR_GP_BTN(4), MLR_GP_BTN(5), MLR_GP_BTN(6),
        MLR_GP_BTN(7), MLR_GP_BTN(8), MLR_GP_BTN(9), MLR_GP_BTN(10), MLR_GP_BTN(11), MLR_GP_BTN(12)};
#undef MLR_GP_BTN
    for (int s = 0; s < kSlotPadBase; ++s) objc::register_method(cls_gp, kGpSels[s], kGpImps[s]);
    objc::register_method(cls_gp, "dpad", reinterpret_cast<IMP>(+[](GCGamepadObj* g, objc::SEL) -> void* { return g ? g->pads[0] : nullptr; }));
    objc::register_method(cls_gp, "leftThumbstick", reinterpret_cast<IMP>(+[](GCGamepadObj* g, objc::SEL) -> void* { return g ? g->pads[1] : nullptr; }));
    objc::register_method(cls_gp, "rightThumbstick", reinterpret_cast<IMP>(+[](GCGamepadObj* g, objc::SEL) -> void* { return g ? g->pads[2] : nullptr; }));
    objc::register_method(cls_gp, "controller", reinterpret_cast<IMP>(+[](GCGamepadObj* g, objc::SEL) -> void* { return g ? g->controller : nullptr; }));
    objc::register_method(cls_gp, "device", reinterpret_cast<IMP>(+[](GCGamepadObj* g, objc::SEL) -> void* { return g ? g->controller : nullptr; }));
    objc::register_method(cls_gp, "setValueChangedHandler:", reinterpret_cast<IMP>(+[](GCGamepadObj* g, objc::SEL, void* blk) {
        if (g) gc_set_handler(&g->value_handler, blk, "valueChangedHandler", "extendedGamepad");
    }));
    objc::register_method(cls_gp, "valueChangedHandler", reinterpret_cast<IMP>(+[](GCGamepadObj* g, objc::SEL) -> void* {
        return g ? __atomic_load_n(&g->value_handler, __ATOMIC_ACQUIRE) : nullptr;
    }));
    objc::register_method(cls_gp, "lastEventTimestamp", reinterpret_cast<IMP>(+[](GCGamepadObj*, objc::SEL) -> double {
        return static_cast<double>(now_steady_ms()) / 1000.0;
    }));
    objc::register_method(cls_gp, "hasRemappedElements", reinterpret_cast<IMP>(+[](GCGamepadObj*, objc::SEL) -> bool { return false; }));
    // GCXboxGamepad: the Elite paddles and the Series share button are nil on an Xbox One controller.
    for (const char* nil_sel : {"paddleButton1", "paddleButton2", "paddleButton3", "paddleButton4", "buttonShare"}) {
        objc::register_method(cls_xbox, nil_sel, reinterpret_cast<IMP>(+[](GCGamepadObj*, objc::SEL) -> void* { return nullptr; }));
    }

    // GCMouse / GCMouseInput / GCDeviceCursor (the wheel)
    objc::ObjcClass* cls_mouse = objc::register_class("GCMouse", nsobj, sizeof(GCMouseObj));
    objc::ObjcClass* cls_min = objc::register_class("GCMouseInput", cls_profile, sizeof(GCMouseInputObj));
    objc::ObjcClass* cls_cursor = objc::register_class("GCDeviceCursor", cls_pad, sizeof(GCElementObj));
    if (cls_mouse && cls_min && cls_cursor) {
        for (auto& v : g_ms_values) v.store(0.0f, std::memory_order_relaxed);
        auto* in = static_cast<GCMouseInputObj*>(objc::alloc_object(cls_min, sizeof(GCMouseInputObj)));
        static const char* kMsNames[3] = {"leftButton", "rightButton", "middleButton"};
        for (int b = 0; b < 3; ++b) in->buttons[b] = new_elem(cls_btn, kGcButton, kMouseSlotBase + kMsLeft + b, kMsNames[b], nullptr);
        static const char* kScrollNames[6] = {"scroll.up", "scroll.down", "scroll.left", "scroll.right", "scroll.xAxis", "scroll.yAxis"};
        GCElementObj* sc = new_elem(cls_cursor, kGcPad, kMouseSlotBase + kMsScrollBase, "scroll", nullptr);
        for (int k = 0; k < 4; ++k) sc->parts[k] = new_elem(cls_btn, kGcButton, kMouseSlotBase + kMsScrollBase + k, kScrollNames[k], nullptr);
        for (int k = 4; k < 6; ++k) sc->parts[k] = new_elem(cls_axis, kGcAxis, kMouseSlotBase + kMsScrollBase + k, kScrollNames[k], nullptr);
        in->scroll = sc;
        auto* mouse = static_cast<GCMouseObj*>(objc::alloc_object(cls_mouse, sizeof(GCMouseObj)));
        mouse->input = in;
        in->mouse = mouse;
        g_vmouse = mouse;

        objc::register_method(cls_min, "leftButton", reinterpret_cast<IMP>(+[](GCMouseInputObj* m, objc::SEL) -> void* { return m ? m->buttons[0] : nullptr; }));
        objc::register_method(cls_min, "rightButton", reinterpret_cast<IMP>(+[](GCMouseInputObj* m, objc::SEL) -> void* { return m ? m->buttons[1] : nullptr; }));
        objc::register_method(cls_min, "middleButton", reinterpret_cast<IMP>(+[](GCMouseInputObj* m, objc::SEL) -> void* { return m ? m->buttons[2] : nullptr; }));
        objc::register_method(cls_min, "auxiliaryButtons", reinterpret_cast<IMP>(+[](GCMouseInputObj*, objc::SEL) -> void* { return nullptr; }));
        objc::register_method(cls_min, "scroll", reinterpret_cast<IMP>(+[](GCMouseInputObj* m, objc::SEL) -> void* { return m ? m->scroll : nullptr; }));
        objc::register_method(cls_min, "device", reinterpret_cast<IMP>(+[](GCMouseInputObj* m, objc::SEL) -> void* { return m ? m->mouse : nullptr; }));
        objc::register_method(cls_min, "setMouseMovedHandler:", reinterpret_cast<IMP>(+[](GCMouseInputObj* m, objc::SEL, void* blk) {
            if (m) gc_set_handler(&m->moved_handler, blk, "mouseMovedHandler", "mouseInput");
        }));
        objc::register_method(cls_min, "mouseMovedHandler", reinterpret_cast<IMP>(+[](GCMouseInputObj* m, objc::SEL) -> void* {
            return m ? __atomic_load_n(&m->moved_handler, __ATOMIC_ACQUIRE) : nullptr;
        }));
        objc::register_method(cls_min, "lastEventTimestamp", reinterpret_cast<IMP>(+[](GCMouseInputObj*, objc::SEL) -> double {
            return static_cast<double>(now_steady_ms()) / 1000.0;
        }));
        objc::register_method(cls_min, "hasRemappedElements", reinterpret_cast<IMP>(+[](GCMouseInputObj*, objc::SEL) -> bool { return false; }));
        objc::register_class_method(cls_mouse, "mice", reinterpret_cast<IMP>(+[](objc::ObjcClass*, objc::SEL) -> void* {
            static void* const s_all = cf_array_create(nullptr, const_cast<const void**>(reinterpret_cast<void**>(&g_vmouse)), 1, nullptr);
            return s_all;  // one array for good: see +controllers
        }));
        objc::register_class_method(cls_mouse, "current", reinterpret_cast<IMP>(+[](objc::ObjcClass*, objc::SEL) -> void* { return g_vmouse; }));
        objc::register_method(cls_mouse, "mouseInput", reinterpret_cast<IMP>(+[](GCMouseObj* m, objc::SEL) -> void* { return m ? m->input : nullptr; }));
        objc::register_method(cls_mouse, "physicalInputProfile", reinterpret_cast<IMP>(+[](GCMouseObj* m, objc::SEL) -> void* { return m ? m->input : nullptr; }));
        objc::register_method(cls_mouse, "vendorName", reinterpret_cast<IMP>(+[](GCMouseObj*, objc::SEL) -> void* {
            static void* s_name = make_nsstring("Machlator Virtual Mouse");
            return s_name;
        }));
        objc::register_method(cls_mouse, "productCategory", reinterpret_cast<IMP>(+[](GCMouseObj*, objc::SEL) -> void* {
            static void* s_cat = make_nsstring("Mouse");  // == GCProductCategoryMouse
            return s_cat;
        }));
        objc::register_method(cls_mouse, "handlerQueue", reinterpret_cast<IMP>(+[](GCMouseObj* m, objc::SEL) -> void* { return m ? m->handler_queue : nullptr; }));
        objc::register_method(cls_mouse, "setHandlerQueue:", reinterpret_cast<IMP>(+[](GCMouseObj* m, objc::SEL, void* q) {
            if (m) m->handler_queue = q;
            if (q) MLR_LOGW(kTag, "GameController: GCMouse handlerQueue %p ignored, handlers run on the main run loop", q);
        }));
        objc::register_method(cls_mouse, "isSnapshot", reinterpret_cast<IMP>(+[](GCMouseObj*, objc::SEL) -> bool { return false; }));
        for (const char* nil_sel : {"haptics", "light", "motion", "battery"}) {
            objc::register_method(cls_mouse, nil_sel, reinterpret_cast<IMP>(+[](GCMouseObj*, objc::SEL) -> void* { return nullptr; }));
        }
        MLR_LOGI(kTag, "GameController: virtual mouse %p (mouseInput %p) registered", mouse, in);
    }

    // GCKeyboard / GCKeyboardInput: one GCControllerButtonInput per HID usage a Mac key has.
    objc::ObjcClass* cls_kb = objc::register_class("GCKeyboard", nsobj, sizeof(GCKeyboardObj));
    objc::ObjcClass* cls_kin = objc::register_class("GCKeyboardInput", cls_profile, sizeof(GCKeyboardInputObj));
    if (cls_kb && cls_kin) {
        for (auto& v : g_kb_values) v.store(0.0f, std::memory_order_relaxed);
        auto* in = static_cast<GCKeyboardInputObj*>(objc::alloc_object(cls_kin, sizeof(GCKeyboardInputObj)));
        for (uint16_t k = 0; k < 0x80; ++k) {
            const uint8_t hid = mac_key_to_hid(k);
            if (hid && !in->keys[hid]) in->keys[hid] = new_elem(cls_btn, kGcButton, kKeySlotBase + hid, nullptr, nullptr);
        }
        auto* kb = static_cast<GCKeyboardObj*>(objc::alloc_object(cls_kb, sizeof(GCKeyboardObj)));
        kb->input = in;
        in->keyboard = kb;
        g_vkeyboard = kb;

        objc::register_method(cls_kin, "setKeyChangedHandler:", reinterpret_cast<IMP>(+[](GCKeyboardInputObj* k, objc::SEL, void* blk) {
            if (k) gc_set_handler(&k->key_handler, blk, "keyChangedHandler", "keyboardInput");
        }));
        objc::register_method(cls_kin, "keyChangedHandler", reinterpret_cast<IMP>(+[](GCKeyboardInputObj* k, objc::SEL) -> void* {
            return k ? __atomic_load_n(&k->key_handler, __ATOMIC_ACQUIRE) : nullptr;
        }));
        objc::register_method(cls_kin, "buttonForKeyCode:", reinterpret_cast<IMP>(+[](GCKeyboardInputObj* k, objc::SEL, int64_t code) -> void* {
            return (k && code >= 0 && code < kKeyCount) ? k->keys[code] : nullptr;
        }));
        objc::register_method(cls_kin, "isAnyKeyPressed", reinterpret_cast<IMP>(+[](GCKeyboardInputObj*, objc::SEL) -> bool {
            for (const auto& v : g_kb_values) {
                if (v.load(std::memory_order_relaxed) > 0.0f) return true;
            }
            return false;
        }));
        objc::register_method(cls_kin, "device", reinterpret_cast<IMP>(+[](GCKeyboardInputObj* k, objc::SEL) -> void* { return k ? k->keyboard : nullptr; }));
        objc::register_method(cls_kin, "lastEventTimestamp", reinterpret_cast<IMP>(+[](GCKeyboardInputObj*, objc::SEL) -> double {
            return static_cast<double>(now_steady_ms()) / 1000.0;
        }));
        objc::register_method(cls_kin, "hasRemappedElements", reinterpret_cast<IMP>(+[](GCKeyboardInputObj*, objc::SEL) -> bool { return false; }));
        objc::register_class_method(cls_kb, "coalescedKeyboard", reinterpret_cast<IMP>(+[](objc::ObjcClass*, objc::SEL) -> void* { return g_vkeyboard; }));
        objc::register_method(cls_kb, "keyboardInput", reinterpret_cast<IMP>(+[](GCKeyboardObj* k, objc::SEL) -> void* { return k ? k->input : nullptr; }));
        objc::register_method(cls_kb, "physicalInputProfile", reinterpret_cast<IMP>(+[](GCKeyboardObj* k, objc::SEL) -> void* { return k ? k->input : nullptr; }));
        objc::register_method(cls_kb, "vendorName", reinterpret_cast<IMP>(+[](GCKeyboardObj*, objc::SEL) -> void* {
            static void* s_name = make_nsstring("Machlator Virtual Keyboard");
            return s_name;
        }));
        objc::register_method(cls_kb, "productCategory", reinterpret_cast<IMP>(+[](GCKeyboardObj*, objc::SEL) -> void* {
            static void* s_cat = make_nsstring("Keyboard");  // == GCProductCategoryKeyboard
            return s_cat;
        }));
        objc::register_method(cls_kb, "handlerQueue", reinterpret_cast<IMP>(+[](GCKeyboardObj* k, objc::SEL) -> void* { return k ? k->handler_queue : nullptr; }));
        objc::register_method(cls_kb, "setHandlerQueue:", reinterpret_cast<IMP>(+[](GCKeyboardObj* k, objc::SEL, void* q) {
            if (k) k->handler_queue = q;
            if (q) MLR_LOGW(kTag, "GameController: GCKeyboard handlerQueue %p ignored, handlers run on the main run loop", q);
        }));
        objc::register_method(cls_kb, "isSnapshot", reinterpret_cast<IMP>(+[](GCKeyboardObj*, objc::SEL) -> bool { return false; }));
        for (const char* nil_sel : {"haptics", "light", "motion", "battery"}) {
            objc::register_method(cls_kb, nil_sel, reinterpret_cast<IMP>(+[](GCKeyboardObj*, objc::SEL) -> void* { return nullptr; }));
        }
        MLR_LOGI(kTag, "GameController: virtual keyboard %p (keyboardInput %p) registered", kb, in);
    }

    // GCController
    objc::register_class_method(cls_ctrl, "controllers", reinterpret_cast<IMP>(+[](objc::ObjcClass*, objc::SEL) -> void* {
        // The one pad, in one array for good: a game may ask several times a frame, and each answer used to stay (Control,
        // log 2026-12-14: 14 a frame, 880 thousand arrays after 35 minutes).
        static void* const s_all = cf_array_create(nullptr, const_cast<const void**>(reinterpret_cast<void**>(&g_vctrl)), 1, nullptr);
        return s_all;
    }));
    objc::register_class_method(cls_ctrl, "current", reinterpret_cast<IMP>(+[](objc::ObjcClass*, objc::SEL) -> void* { return g_vctrl; }));
    objc::register_class_method(cls_ctrl, "shouldMonitorBackgroundEvents", reinterpret_cast<IMP>(+[](objc::ObjcClass*, objc::SEL) -> bool { return true; }));
    objc::register_class_method(cls_ctrl, "setShouldMonitorBackgroundEvents:", reinterpret_cast<IMP>(+[](objc::ObjcClass*, objc::SEL, bool) {}));
    // Resident Evil Village's -startWirelessGamePadSearch. Nothing to discover: the one pad is already there; the
    // completion handler runs when discovery ends, i.e. at -stopWirelessControllerDiscovery.
    static void* s_discovery_done = nullptr;
    objc::register_class_method(cls_ctrl, "startWirelessControllerDiscoveryWithCompletionHandler:",
                                reinterpret_cast<IMP>(+[](objc::ObjcClass*, objc::SEL, void* blk) {
        void* old = __atomic_exchange_n(&s_discovery_done, blk ? darwin_Block_copy(blk) : nullptr, __ATOMIC_ACQ_REL);
        if (old) darwin_Block_release(old);
        MLR_LOGI(kTag, "GameController: wireless controller discovery started (the virtual pad is the only one)");
    }));
    objc::register_class_method(cls_ctrl, "stopWirelessControllerDiscovery", reinterpret_cast<IMP>(+[](objc::ObjcClass*, objc::SEL) {
        void* blk = __atomic_exchange_n(&s_discovery_done, nullptr, __ATOMIC_ACQ_REL);
        using DoneFn = void (*)(void*);
        if (auto fn = reinterpret_cast<DoneFn>(gc_block_invoke(blk))) fn(blk);
        if (blk) darwin_Block_release(blk);
    }));
    // Asking for the profile is how a game reads the pad through GameController: the HID pad (iokit_hid.cpp) then
    // stays hidden, or the game would get every press twice.
    objc::register_method(cls_ctrl, "extendedGamepad", reinterpret_cast<IMP>(+[](GCControllerObj* c, objc::SEL) -> void* {
        g_gc_pad_read.store(true, std::memory_order_release);
        return c ? c->gamepad : nullptr;
    }));
    objc::register_method(cls_ctrl, "physicalInputProfile", reinterpret_cast<IMP>(+[](GCControllerObj* c, objc::SEL) -> void* {
        g_gc_pad_read.store(true, std::memory_order_release);
        return c ? c->gamepad : nullptr;
    }));
    objc::register_method(cls_ctrl, "microGamepad", reinterpret_cast<IMP>(+[](GCControllerObj*, objc::SEL) -> void* { return nullptr; }));
    objc::register_method(cls_ctrl, "productCategory", reinterpret_cast<IMP>(+[](GCControllerObj*, objc::SEL) -> void* {
        static void* s_cat = make_nsstring("Xbox One");  // == GCProductCategoryXboxOne
        return s_cat;
    }));
    objc::register_method(cls_ctrl, "vendorName", reinterpret_cast<IMP>(+[](GCControllerObj*, objc::SEL) -> void* {
        static void* s_name = make_nsstring("Machlator Virtual Controller");
        return s_name;
    }));
    objc::register_method(cls_ctrl, "playerIndex", reinterpret_cast<IMP>(+[](GCControllerObj* c, objc::SEL) -> int64_t {
        return c ? c->player_index : -1;
    }));
    objc::register_method(cls_ctrl, "setPlayerIndex:", reinterpret_cast<IMP>(+[](GCControllerObj* c, objc::SEL, int64_t idx) {
        if (c) c->player_index = idx;
        MLR_LOGI(kTag, "GameController: setPlayerIndex:%lld", static_cast<long long>(idx));
    }));
    objc::register_method(cls_ctrl, "isAttachedToDevice", reinterpret_cast<IMP>(+[](GCControllerObj*, objc::SEL) -> bool { return true; }));
    objc::register_method(cls_ctrl, "isSnapshot", reinterpret_cast<IMP>(+[](GCControllerObj* c, objc::SEL) -> bool {
        return c && c->gamepad && c->gamepad->is_snap;
    }));
    // UE4 (Lies of P, FAppleControllerInterface) polls every frame: [[controller capture] extendedGamepad], reads the
    // elements' -value / -isPressed and compares them with the previous capture it kept: a press is a difference
    // between two snapshots. Unimplemented up to 0.1.35 (nil: no input); 0.1.36 returned the live controller, so the
    // previous and the current capture were one object and never differed. Now: a frozen copy from a ring.
    objc::register_method(cls_ctrl, "capture", reinterpret_cast<IMP>(+[](GCControllerObj* c, objc::SEL) -> void* {
        g_gc_pad_read.store(true, std::memory_order_release);
        if (!c || !c->gamepad) return nullptr;
        if (c->gamepad->is_snap) return c;  // a snapshot's capture is itself (frozen anyway)
        GCControllerObj* s = g_gc_snapshots[g_gc_snapshot_next.fetch_add(1, std::memory_order_relaxed) % kGcSnapshots];
        if (!s) return c;
        for (int i = 0; i < kSlotCount; ++i) s->gamepad->snap[i] = gp_slot_value(i);
        s->player_index = c->player_index;
        static std::atomic<uint32_t> s_polls{0};
        const uint32_t n = s_polls.fetch_add(1, std::memory_order_relaxed);
        if (n == 0) MLR_LOGI(kTag, "GameController: -capture polled (snapshot ring of %zu)", kGcSnapshots);
        static std::atomic<uint32_t> s_input_logs{0};
        bool any = false;
        for (int i = 0; i < kSlotCount && !any; ++i) any = s->gamepad->snap[i] != 0.0f;
        // The first two captures with input go to the log; the rest only to verbose logs.
        if (any && s_input_logs.fetch_add(1, std::memory_order_relaxed) < 12) {
            const float* v = s->gamepad->snap;
            log_msg(s_input_logs.load(std::memory_order_relaxed) <= 2 ? LogLevel::Info : LogLevel::Debug, kTag,
                    "GameController: capture #%u with input: A=%.0f B=%.0f X=%.0f Y=%.0f LB=%.0f RB=%.0f LT=%.2f RT=%.2f "
                     "dpad=(%.0f,%.0f) L=(%.2f,%.2f) R=(%.2f,%.2f)", n, v[kSlotA], v[kSlotB], v[kSlotX], v[kSlotY], v[kSlotLB],
                     v[kSlotRB], v[kSlotLT], v[kSlotRT], v[kSlotPadBase + 4], v[kSlotPadBase + 5], v[kSlotPadBase + 10],
                     v[kSlotPadBase + 11], v[kSlotPadBase + 16], v[kSlotPadBase + 17]);
        }
        return s;
    }));
    objc::register_method(cls_ctrl, "handlerQueue", reinterpret_cast<IMP>(+[](GCControllerObj* c, objc::SEL) -> void* { return c ? c->handler_queue : nullptr; }));
    objc::register_method(cls_ctrl, "setHandlerQueue:", reinterpret_cast<IMP>(+[](GCControllerObj* c, objc::SEL, void* q) {
        if (c) c->handler_queue = q;
        if (q) MLR_LOGW(kTag, "GameController: custom handlerQueue %p ignored, handlers run on the main run loop", q);
    }));
    for (const char* nil_sel : {"haptics", "light", "motion", "battery"}) {
        objc::register_method(cls_ctrl, nil_sel, reinterpret_cast<IMP>(+[](GCControllerObj*, objc::SEL) -> void* { return nullptr; }));
    }
    MLR_LOGI(kTag, "GameController: virtual controller %p (extendedGamepad %p) registered", ctrl, gp);
}

// Whether `obj` (already checked by plausible_object) is an instance of `cls` or of a subclass. Superclass links sit
// at +8 in both the host ObjcClass and a guest class_t, so guest subclasses of the host classes are found too.
bool instance_of(const void* obj, const objc::ObjcClass* cls) {
    if (!cls) return false;
    const objc::ObjcClass* c = static_cast<const objc::ObjcObject*>(obj)->isa;
    for (int depth = 0; c && depth < 16; ++depth) {
        if (c == cls) return true;
        if (!plausible_object(c)) return false;
        c = c->superclass;
    }
    return false;
}

void append_utf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

}  // namespace

// --- CoreFoundation object helpers (frameworks_core.hpp) ---------------------------------------------------------
std::u16string utf8_to_utf16(std::string_view s) {
    static constexpr uint32_t kMinOfLength[5] = {0, 0, 0x80, 0x800, 0x10000};  // overlong forms are invalid
    std::u16string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        const auto lead = static_cast<uint8_t>(s[i]);
        uint32_t cp = lead;
        size_t n = 1;
        if (lead >= 0x80) {
            n = (lead & 0xE0) == 0xC0 ? 2 : (lead & 0xF0) == 0xE0 ? 3 : (lead & 0xF8) == 0xF0 ? 4 : 0;
            bool ok = n != 0 && i + n <= s.size();
            if (ok) {
                cp = lead & (0x7F >> n);
                for (size_t k = 1; k < n && ok; ++k) {
                    const auto cont = static_cast<uint8_t>(s[i + k]);
                    ok = (cont & 0xC0) == 0x80;
                    cp = (cp << 6) | (cont & 0x3F);
                }
                ok = ok && cp >= kMinOfLength[n] && cp <= 0x10FFFF && (cp < 0xD800 || cp > 0xDFFF);
            }
            if (!ok) {  // one U+FFFD per bad byte, resynchronising on the next one
                out.push_back(u'�');
                ++i;
                continue;
            }
        }
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
        } else {
            out.push_back(static_cast<char16_t>(cp));
        }
        i += n;
    }
    return out;
}

std::string utf16_to_utf8(const char16_t* u, size_t n) {
    std::string out;
    if (!u) return out;
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        uint32_t cp = u[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < n && u[i + 1] >= 0xDC00 && u[i + 1] <= 0xDFFF) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (u[i + 1] - 0xDC00);
            ++i;
        } else if (cp >= 0xD800 && cp <= 0xDFFF) {
            cp = 0xFFFD;
        }
        append_utf8(out, cp);
    }
    return out;
}

void cf_log_once_per_class(const char* what, const void* obj, const void* caller) {
    struct PairHash {
        size_t operator()(const std::pair<const void*, const void*>& p) const noexcept {
            return std::hash<const void*>{}(p.first) * 31 ^ std::hash<const void*>{}(p.second);
        }
    };
    static std::mutex s_mtx;
    static std::unordered_set<std::pair<const void*, const void*>, PairHash> s_seen;
    const bool is_obj = obj && plausible_object(obj);
    const objc::ObjcClass* cls = is_obj ? objc::object_class(obj) : nullptr;
    // nil and non-object pointers each share one key per message
    const void* key = !obj ? nullptr : is_obj ? static_cast<const void*>(cls) : reinterpret_cast<const void*>(1);
    {
        std::lock_guard lock(s_mtx);
        if (s_seen.size() >= 1024 || !s_seen.insert({what, key}).second) return;
    }
    const char* cls_name = !obj ? "<nil>" : !is_obj ? "<not an object>" : (cls && cls->name) ? cls->name : "<no class>";
    char thread[32] = "?";
    pthread_getname_np(pthread_self(), thread, sizeof(thread));
    if (const uint64_t vm = objc::game_vm_address(caller)) {
        MLR_LOGW(kTag, "%s: object %p of class %s, called from game vm 0x%llx, thread %d '%s' (logged once per class)",
                 what, obj, cls_name, static_cast<unsigned long long>(vm), static_cast<int>(gettid()), thread);
    } else {
        MLR_LOGW(kTag, "%s: object %p of class %s, called from %p, thread %d '%s' (logged once per class)", what, obj,
                 cls_name, caller, static_cast<int>(gettid()), thread);
    }
}

bool cf_is_string(const void* obj) {
    return obj && plausible_object(obj) && instance_of(obj, g_cls_nsstring);
}

std::string cf_string_utf8(const void* s) {
    if (!s) return {};
    if (!cf_is_string(s)) {
        cf_log_once_per_class("CFString / NSString contents of a non-string (read as \"\")", s,
                              __builtin_return_address(0));
        return {};
    }
    const auto* obj = static_cast<const objc::ObjcObject*>(s);
    if (is_host_nsstring(obj)) return static_cast<const CFStringObj*>(obj)->utf8;
    const auto* c = static_cast<const AppleCFConstantString*>(s);
    if (!c->str || c->length >= (1u << 24)) return {};
    if (c->flags == kCFConstUtf16) return utf16_to_utf8(reinterpret_cast<const char16_t*>(c->str), c->length);
    return std::string(c->str, c->length);
}

std::u16string cf_string_utf16(const void* s) {
    if (s && cf_is_string(s) && !is_host_nsstring(static_cast<const objc::ObjcObject*>(s))) {
        const auto* c = static_cast<const AppleCFConstantString*>(s);
        if (c->flags == kCFConstUtf16 && c->str && c->length < (1u << 24)) {
            return std::u16string(reinterpret_cast<const char16_t*>(c->str), c->length);
        }
    }
    return utf8_to_utf16(cf_string_utf8(s));
}

void* cf_make_string(const std::string& utf8) { return make_nsstring(utf8); }

std::string cf_dictionary_key(const void* key) {
    if (cf_is_string(key)) return cf_string_utf8(key);
    // NSNumber keys compare by value in Foundation (-isEqual:): @1 and @1.0 are the same key.
    char buf[40];
    CfNumberValue v;
    if (cf_number_value(key, &v)) {
        if (v.is_unsigned) {
            std::snprintf(buf, sizeof(buf), "\x02%llu", static_cast<unsigned long long>(v.i));
        } else if (!v.is_float) {
            std::snprintf(buf, sizeof(buf), "\x02%lld", static_cast<long long>(v.i));
        } else if (v.f == static_cast<double>(static_cast<long long>(v.f)) && std::abs(v.f) < 9.0e18) {
            std::snprintf(buf, sizeof(buf), "\x02%lld", static_cast<long long>(v.f));
        } else {
            std::snprintf(buf, sizeof(buf), "\x02%.17g", v.f);
        }
        return buf;
    }
    cf_log_once_per_class("Dictionary key that is neither a string nor a number (keyed by identity)", key,
                          __builtin_return_address(0));
    std::snprintf(buf, sizeof(buf), "\x01%p", key);
    return buf;
}

int64_t number_as_int(const void* n) {
    CfNumberValue v{};
    if (!cf_number_value(n, &v)) return 0;
    return v.is_float ? static_cast<int64_t>(v.f) : static_cast<int64_t>(v.i);
}
double number_as_double(const void* n) {
    CfNumberValue v{};
    return cf_number_value(n, &v) ? v.f : 0.0;
}

void drop_literal_refs(void* container) { drop_literal_refs_in(container, 0); }
CfKind cf_kind_of(const void* obj) {
    if (!obj) return CfKind::kNull;
    if (!plausible_object(obj)) return CfKind::kOther;
    if (instance_of(obj, g_cls_nsstring)) return CfKind::kString;
    if (instance_of(obj, g_cls_cfboolean)) return CfKind::kBoolean;  // before NSNumber, its superclass
    if (instance_of(obj, g_cls_nsnumber)) return CfKind::kNumber;  // the constant ones are its subclasses
    if (instance_of(obj, g_cls_nsdata)) return CfKind::kData;
    if (instance_of(obj, g_cls_nsarray)) return CfKind::kArray;
    if (instance_of(obj, g_cls_nsdict)) return CfKind::kDictionary;
    return CfKind::kOther;
}

bool cf_number_value(const void* obj, CfNumberValue* out) {
    if (!obj || !out || !plausible_object(obj)) return false;
    if (instance_of(obj, g_cls_const_integer_number)) {
        // Clang's layout for an @123 literal (objc constant literals): {isa, @encode of the type, long long value}.
        struct ConstantIntegerNumber {
            void* isa;
            const char* encoding;
            long long value;
        };
        const auto* c = static_cast<const ConstantIntegerNumber*>(obj);
        const char e = c->encoding ? c->encoding[0] : 'q';
        const bool is_unsigned = e == 'C' || e == 'S' || e == 'I' || e == 'L' || e == 'Q';
        const double f = is_unsigned ? static_cast<double>(static_cast<uint64_t>(c->value))
                                     : static_cast<double>(c->value);
        *out = CfNumberValue{c->value, f, false, is_unsigned};
        return true;
    }
    if (instance_of(obj, g_cls_const_double_number) || instance_of(obj, g_cls_const_float_number)) {  // {isa, value}
        const auto* words = static_cast<const uint64_t*>(obj);
        double f = 0.0;
        if (instance_of(obj, g_cls_const_float_number)) {
            float v = 0.0f;
            std::memcpy(&v, words + 1, sizeof(v));
            f = static_cast<double>(v);
        } else {
            std::memcpy(&f, words + 1, sizeof(f));
        }
        *out = CfNumberValue{static_cast<int64_t>(f), f, true, false};
        return true;
    }
    if (instance_of(obj, g_cls_nsnumber)) {  // NSNumber and __NSCFBoolean
        const auto* n = static_cast<const CFNumberObj*>(obj);
        *out = CfNumberValue{n->i64, n->f64, n->is_float, false};
        return true;
    }
    return false;
}

void set_app_focused(bool focused) {
    g_focus_change_pending.store(focused ? 1 : -1, std::memory_order_release);
    wake_main_run_loop();
}

void request_display_resize(uint32_t width, uint32_t height) {
    if (width < 160 || height < 90) return;
    g_display_resize_pending.store((static_cast<uint64_t>(width) << 32) | height, std::memory_order_release);
    wake_main_run_loop();
}

void set_virtual_gamepad_state(const VirtualGamepadState& st) {
    {
        std::lock_guard lock(g_gp_mtx);
        g_gp_pending = st;
        g_gp_buttons.feed(st.buttons);
        g_gp_lt.feed(st.lt);
        g_gp_rt.feed(st.rt);
    }
    g_gp_seq.fetch_add(1, std::memory_order_release);
    wake_main_run_loop();
    hid_gamepad_feed(st);  // the same pad as a HID game pad (iokit_hid.cpp), for games that look for it there
}

bool gc_gamepad_read_by_game() { return g_gc_pad_read.load(std::memory_order_acquire); }

VirtualGamepadState current_virtual_gamepad_state() {
    std::lock_guard lock(g_gp_mtx);
    return g_gp_pending;
}

void push_mouse_move_relative(float dx, float dy) {
    // A zero move is allowed: the touch scheme sends one now and then so the game re-checks its cursor lock.
    if (!std::isfinite(dx) || !std::isfinite(dy)) return;
    {
        std::lock_guard lock(g_input_mtx);
        cursor_place_default_locked();
        // Locked (gameplay): the cursor stays where the game warped it, only the deltas count.
        if (g_cursor_mode.load(std::memory_order_relaxed) != kCursorLocked) {
            g_cursor_x = cursor_clamp_x(g_cursor_x + dx);
            g_cursor_y = cursor_clamp_y(g_cursor_y - dy);
        }
        enqueue_move_locked(dx, dy);
    }
    gc_mouse_feed(dx, -dy, -1, false, 0.0, 0.0);  // GCMouse: +deltaY = up
    wake_main_run_loop();
}

void push_mouse_move_absolute(float nx, float ny) {
    if (!std::isfinite(nx) || !std::isfinite(ny)) return;
    {
        std::lock_guard lock(g_input_mtx);
        cursor_place_default_locked();
        const double x = cursor_clamp_x(static_cast<double>(nx) * view_w());
        const double y = cursor_clamp_y((1.0 - static_cast<double>(ny)) * view_h());
        const double dx = x - g_cursor_x, dy = g_cursor_y - y;  // deltaY: + = down
        g_cursor_warped = false;  // a finger on the picture is the newer word
        g_cursor_x = x;
        g_cursor_y = y;
        enqueue_move_locked(dx, dy);
        gc_mouse_feed(dx, -dy, -1, false, 0.0, 0.0);
    }
    wake_main_run_loop();
}

void push_mouse_pointer(float nx, float ny, float dnx, float dny) {
    if (!std::isfinite(nx) || !std::isfinite(ny) || !std::isfinite(dnx) || !std::isfinite(dny)) return;
    const double dx = static_cast<double>(dnx) * view_w(), dy = static_cast<double>(dny) * view_h();
    {
        std::lock_guard lock(g_input_mtx);
        g_cursor_x = cursor_clamp_x(static_cast<double>(nx) * view_w());
        g_cursor_y = cursor_clamp_y((1.0 - static_cast<double>(ny)) * view_h());
        enqueue_move_locked(dx, dy);
    }
    gc_mouse_feed(dx, -dy, -1, false, 0.0, 0.0);
    wake_main_run_loop();
}

bool take_cursor_warp(float& nx, float& ny) {
    std::lock_guard lock(g_input_mtx);
    if (!g_cursor_warped) return false;
    g_cursor_warped = false;
    nx = static_cast<float>(g_cursor_x / std::max(view_w(), 1.0));
    ny = static_cast<float>(1.0 - g_cursor_y / std::max(view_h(), 1.0));
    return true;
}

void push_mouse_button(int button, bool down) {
    if (button < kMouseLeft || button >= kMouseButtonCount) return;
    {
        std::lock_guard lock(g_input_mtx);
        cursor_place_default_locked();
        const uint32_t bit = 1u << button;
        if (((g_mouse_buttons & bit) != 0) == down) return;
        g_mouse_buttons = down ? (g_mouse_buttons | bit) : (g_mouse_buttons & ~bit);
        PendingInputEvent e;
        static constexpr uint64_t kDown[3] = {kEvLeftMouseDown, kEvRightMouseDown, kEvOtherMouseDown};
        static constexpr uint64_t kUp[3] = {kEvLeftMouseUp, kEvRightMouseUp, kEvOtherMouseUp};
        const int kind = std::min<int>(button, kMouseOther);  // the side buttons are "other" ones, told apart by the number
        e.type = down ? kDown[kind] : kUp[kind];
        e.x = g_cursor_x;
        e.y = g_cursor_y;
        e.flags = g_modifier_flags;
        e.button = button;
        e.clicks = down ? count_click_locked(button, event_timestamp()) : button == g_click_button ? g_click_count : 1;
        input_enqueue_locked(e, false);
    }
    // MouseButton order (left, right, other) is GCMouseInput's left / right / middle (no auxiliary buttons there).
    gc_mouse_feed(0.0, 0.0, button - kMouseLeft, down, 0.0, 0.0);
    wake_main_run_loop();
}

void push_mouse_scroll(float dx, float dy) {
    if (!std::isfinite(dx) || !std::isfinite(dy) || (dx == 0.0f && dy == 0.0f)) return;
    {
        std::lock_guard lock(g_input_mtx);
        cursor_place_default_locked();
        PendingInputEvent e;
        e.type = kEvScrollWheel;
        e.x = g_cursor_x;
        e.y = g_cursor_y;
        e.sdx = dx;
        e.sdy = dy;
        e.flags = g_modifier_flags;
        input_enqueue_locked(e, true);
    }
    gc_mouse_feed(0.0, 0.0, -1, false, dx, dy);
    wake_main_run_loop();
}

bool key_held(uint16_t key) {
    return key < 128 && ((g_keys_down[key / 64].load(std::memory_order_relaxed) >> (key % 64)) & 1u) != 0;
}

void push_key(uint16_t key, bool down, uint32_t character, bool repeat) {
    if (key < 128) {
        const uint64_t bit = 1ull << (key % 64);
        if (down) g_keys_down[key / 64].fetch_or(bit, std::memory_order_relaxed);
        else g_keys_down[key / 64].fetch_and(~bit, std::memory_order_relaxed);
    }
    gc_keyboard_feed(key, down);
    {
        std::lock_guard lock(g_input_mtx);
        cursor_place_default_locked();
        PendingInputEvent e;
        e.x = g_cursor_x;
        e.y = g_cursor_y;
        e.key_code = key;
        if (modifier_bit(key)) {
            const uint64_t flags = flags_after_key(g_modifier_flags, key, down);
            if (flags == g_modifier_flags) return;
            g_modifier_flags = flags;
            e.type = kEvFlagsChanged;
        } else {
            e.type = down ? kEvKeyDown : kEvKeyUp;
            e.text_cp = character;
            e.repeat = down && repeat;
        }
        e.flags = g_modifier_flags;
        input_enqueue_locked(e, false);
    }
    wake_main_run_loop();
}

// Text from the Android keyboard: one keyDown / keyUp pair per character (key kTextKeyCode, -characters = the
// character). A game with an active NSTextInputContext gets it through -insertText:replacementRange: (handleEvent:),
// any other through the key event's characters, as from a Mac keyboard.
void push_text(const std::string& utf8) {
    std::vector<uint32_t> cps;
    for (size_t i = 0; i < utf8.size();) {
        const uint8_t c = static_cast<uint8_t>(utf8[i]);
        uint32_t cp = 0;
        size_t n = 1;
        if (c < 0x80) cp = c;
        else if ((c >> 5) == 6) { cp = c & 0x1F; n = 2; }
        else if ((c >> 4) == 14) { cp = c & 0x0F; n = 3; }
        else if ((c >> 3) == 30) { cp = c & 0x07; n = 4; }
        else { ++i; continue; }
        if (i + n > utf8.size()) break;
        for (size_t k = 1; k < n; ++k) cp = (cp << 6) | (static_cast<uint8_t>(utf8[i + k]) & 0x3F);
        i += n;
        if (cp >= 0x20 && cp != 0x7F) cps.push_back(cp);
    }
    if (cps.empty()) return;
    {
        std::lock_guard lock(g_input_mtx);
        cursor_place_default_locked();
        for (uint32_t cp : cps) {
            PendingInputEvent e;
            e.x = g_cursor_x;
            e.y = g_cursor_y;
            e.key_code = kTextKeyCode;
            e.text_cp = cp;
            e.flags = g_modifier_flags & ~(1ull << 20);  // never a Command shortcut
            e.type = kEvKeyDown;
            input_enqueue_locked(e, false);
            e.type = kEvKeyUp;
            input_enqueue_locked(e, false);
        }
    }
    static std::atomic<uint32_t> s_logs{0};
    if (s_logs.fetch_add(1, std::memory_order_relaxed) < 16) {
        MLR_LOGI(kTag, "Android keyboard: %zu character(s) queued", cps.size());
    }
    wake_main_run_loop();
}

int cursor_mode() { return g_cursor_mode.load(std::memory_order_acquire); }

namespace {
std::atomic<int> g_cursor_hides{0};
}
void cursor_hide() { g_cursor_hides.fetch_add(1, std::memory_order_acq_rel); }
void cursor_unhide() {
    int n = g_cursor_hides.load(std::memory_order_acquire);
    while (n > 0 && !g_cursor_hides.compare_exchange_weak(n, n - 1, std::memory_order_acq_rel)) {}
}
bool cursor_hidden() { return g_cursor_hides.load(std::memory_order_acquire) > 0; }

void set_display_config(const DisplayConfig& cfg) { g_display = cfg; }

namespace {
struct DisplayHdr {
    bool known = false;  // the launcher sent Display.getHdrCapabilities
    uint32_t types = 0;
    float max_nits = 0, max_avg_nits = 0, min_nits = 0;
};
DisplayHdr g_display_hdr;  // written before the game starts, read by its threads
// The EDR headroom the game is told (set_screen_edr): 1.0 unless the runner found HDR output possible (panel and
// Vulkan surface take HDR10, no marker machlator_no_hdr). Then it is the panel's peak over SDR white (2000 / 203).
std::atomic<float> g_screen_edr{1.0f};

// NSScreen maximum(Potential)ExtendedDynamicRangeColorComponentValue. Both report the same headroom: the present path
// switches to HDR10 as soon as the game's layer asks for EDR, there is no gradual "current" headroom. Control enables
// its HDR item when potential > 1.0 and takes current x 100 as its peak nits (d3d.dylib getMaxOutputNits).
double nsscreen_edr(objc::ObjcObject*, objc::SEL sel) {
    const float edr = g_screen_edr.load(std::memory_order_relaxed);
    if (log_first_time(sel && std::strstr(sel, "Potential") ? "NSScreen.EDR.potential" : "NSScreen.EDR.current")) {
        const DisplayHdr& h = g_display_hdr;
        MLR_LOGI(kTag, "NSScreen %s -> %.3f (%s). Phone screen HDR: %s%s%s%s%s, desired max %.0f nits, max average %.0f, "
                 "min %.3f", sel ? sel : "?", static_cast<double>(edr),
                 edr > 1.0f ? "HDR output available" : "SDR only", !h.known ? "unknown" : h.types ? "" : "none",
                 (h.types & 1u) ? " DolbyVision" : "", (h.types & 2u) ? " HDR10" : "", (h.types & 4u) ? " HLG" : "",
                 (h.types & 8u) ? " HDR10+" : "", static_cast<double>(h.max_nits), static_cast<double>(h.max_avg_nits),
                 static_cast<double>(h.min_nits));
    }
    return static_cast<double>(edr);
}
}  // namespace

void set_display_hdr(uint32_t hdr_types, float max_nits, float max_avg_nits, float min_nits) {
    g_display_hdr = {true, hdr_types, max_nits, max_avg_nits, min_nits};
}
bool get_display_hdr(uint32_t& hdr_types, float& max_nits, float& max_avg_nits, float& min_nits) {
    const DisplayHdr& h = g_display_hdr;
    hdr_types = h.types;
    max_nits = h.max_nits;
    max_avg_nits = h.max_avg_nits;
    min_nits = h.min_nits;
    return h.known;
}
void set_screen_edr(float edr) {
    if (!(edr >= 1.0f)) edr = 1.0f;
    g_screen_edr.store(edr, std::memory_order_relaxed);
}
DisplayConfig get_display_config() { return g_display; }
void set_screen_rate(float hz) {
    if (hz >= 20.0f && hz <= 480.0f) g_display.refresh_hz = hz;
}
void set_app_paths(const std::string& bundle_dir, const std::string& docs_dir) {
    g_bundle_dir = bundle_dir;
    g_docs_dir = docs_dir;
}
void set_app_identity(const std::string& bundle_id, const std::string& executable_name) {
    g_bundle_id = bundle_id;
    g_executable_name = executable_name;
}
const std::string& app_executable_name() { return g_executable_name; }
const std::string& app_bundle_dir() { return g_bundle_dir; }
void set_run_loop_max_ms(uint64_t max_ms) { g_run_loop_max_ms.store(max_ms, std::memory_order_relaxed); }
void request_app_quit() {
    g_quit_state.store(1, std::memory_order_release);
    g_quit_requested.store(true, std::memory_order_release);
    wake_main_run_loop();
}
int app_quit_state() { return g_quit_state.load(std::memory_order_acquire); }

namespace {
// NSCharacterSet: the ASCII members as a bitmap and whether every character above ASCII belongs (the sets games ask
// for are the URL component sets of RFC 3986, which hold ASCII only, and whitespace). A set made elsewhere (not one of
// these) is not read: char_set_of gives nullptr and the caller keeps its own default.
struct CharSetObj : objc::ObjcObject {
    static constexpr uint32_t kMagic = 0x43534554;  // 'CSET'
    uint32_t magic = 0;
    bool non_ascii = false;
    uint64_t bits[2] = {0, 0};
    bool has(uint32_t c) const { return c < 128 ? ((bits[c >> 6] >> (c & 63)) & 1u) != 0 : non_ascii; }
};
const CharSetObj* char_set_of(const void* p) {
    const auto* s = static_cast<const CharSetObj*>(p);
    return s && s->magic == CharSetObj::kMagic ? s : nullptr;
}
// A set that lives for the whole run: letters and digits when `alnum`, plus the characters of `extra`.
objc::ObjcObject* make_char_set(objc::ObjcClass* cls, bool alnum, const char* extra) {
    auto* s = static_cast<CharSetObj*>(objc::alloc_object(cls, sizeof(CharSetObj)));
    s->magic = CharSetObj::kMagic;
    auto add = [s](unsigned c) { s->bits[c >> 6] |= uint64_t{1} << (c & 63); };
    if (alnum) {
        for (unsigned c = '0'; c <= '9'; ++c) add(c);
        for (unsigned c = 'A'; c <= 'Z'; ++c) add(c);
        for (unsigned c = 'a'; c <= 'z'; ++c) add(c);
    }
    for (const char* p = extra; *p; ++p) add(static_cast<unsigned char>(*p));
    return s;
}
}  // namespace

#include "frameworks_core_extra.inl"
#include "frameworks_net.inl"
#include "frameworks_app_extra.inl"
#include "frameworks_foundation_more.inl"
#include "frameworks_controls.inl"

void register_framework_shims(loader::SymbolResolver& resolver) {
    objc::ObjcClass* nsobj = objc::lookup_class("NSObject");

    // Register core ObjC classes
    g_cls_nsstring = objc::register_class("NSString", nsobj, sizeof(CFStringObj));
    objc::set_owed_on_autorelease(g_cls_nsstring, true);  // a string the game autoreleases: objc::autorelease_owed
    objc::register_class_method(g_cls_nsstring, "stringWithUTF8String:", reinterpret_cast<objc::IMP>(&nsstr_stringWithUTF8String));
    objc::register_class_method(g_cls_nsstring, "stringWithCString:encoding:", reinterpret_cast<objc::IMP>(&nsstr_stringWithCStringEncoding));
    objc::register_method(g_cls_nsstring, "initWithUTF8String:", reinterpret_cast<objc::IMP>(&nsstr_initWithUTF8String));
    objc::register_method(g_cls_nsstring, "initWithCString:encoding:", reinterpret_cast<objc::IMP>(&nsstr_initWithCStringEncoding));
    objc::register_method(g_cls_nsstring, "UTF8String", reinterpret_cast<objc::IMP>(&nsstr_UTF8String));
    objc::register_method(g_cls_nsstring, "fileSystemRepresentation", reinterpret_cast<objc::IMP>(&nsstr_UTF8String));
    objc::register_method(g_cls_nsstring, "cStringUsingEncoding:", reinterpret_cast<objc::IMP>(&nsstr_UTF8String));
    objc::register_method(g_cls_nsstring, "getFileSystemRepresentation:maxLength:", reinterpret_cast<objc::IMP>(&nsstr_getFileSystemRepresentation));
    objc::register_method(g_cls_nsstring, "length", reinterpret_cast<objc::IMP>(&nsstr_length));
    objc::register_method(g_cls_nsstring, "lengthOfBytesUsingEncoding:", reinterpret_cast<objc::IMP>(&nsstr_lengthOfBytesUsingEncoding));
    objc::register_method(g_cls_nsstring, "isEqualToString:", reinterpret_cast<objc::IMP>(&nsstr_isEqualToString));
    objc::register_method(g_cls_nsstring, "hasPrefix:", reinterpret_cast<objc::IMP>(&nsstr_hasPrefix));
    objc::register_method(g_cls_nsstring, "hasSuffix:", reinterpret_cast<objc::IMP>(&nsstr_hasSuffix));
    objc::register_method(g_cls_nsstring, "stringByAppendingString:", reinterpret_cast<objc::IMP>(&nsstr_stringByAppendingString));
    objc::register_method(g_cls_nsstring, "stringByAppendingPathComponent:", reinterpret_cast<objc::IMP>(&nsstr_stringByAppendingPathComponent));
    objc::register_method(g_cls_nsstring, "stringByDeletingLastPathComponent", reinterpret_cast<objc::IMP>(&nsstr_stringByDeletingLastPathComponent));
    objc::register_method(g_cls_nsstring, "lastPathComponent", reinterpret_cast<objc::IMP>(&nsstr_lastPathComponent));
    objc::register_method(g_cls_nsstring, "pathExtension", reinterpret_cast<objc::IMP>(&nsstr_pathExtension));
    objc::register_method(g_cls_nsstring, "stringByDeletingPathExtension", reinterpret_cast<objc::IMP>(&nsstr_stringByDeletingPathExtension));
    objc::register_method(g_cls_nsstring, "substringWithRange:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, uint64_t loc, uint64_t len) -> void* {
        const std::u16string s = cf_string_utf16(self);
        if (loc >= s.size()) return make_nsstring("");
        return make_nsstring(utf16_to_utf8(s.data() + loc, std::min<size_t>(static_cast<size_t>(len), s.size() - loc)));
    }));
    objc::register_method(g_cls_nsstring, "stringByTrimmingCharactersInSet:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, void*) -> void* {
        std::string s = extract_cfstring(self);
        const char* ws = " \t\n\r\f\v";
        auto first = s.find_first_not_of(ws);
        if (first == std::string::npos) return make_nsstring("");
        auto last = s.find_last_not_of(ws);
        return make_nsstring(s.substr(first, last - first + 1));
    }));

    g_cls_nsdata = objc::register_class("NSData", nsobj, sizeof(CFDataObj));
    objc::register_class_method(g_cls_nsdata, "dataWithBytes:length:", reinterpret_cast<objc::IMP>(&nsdata_dataWithBytes));
    // Palworld (0.1.62 log 162337, HTTP request bodies): the bytes are copied. A buffer handed over to be freed is
    // left alone: it may come from the game's own allocator (UE's FMemory), which free() must not see; a leak of a
    // request body at worst.
    objc::register_class_method(g_cls_nsdata, "dataWithBytesNoCopy:length:freeWhenDone:", reinterpret_cast<objc::IMP>(
        +[](objc::ObjcClass* c, objc::SEL s, void* bytes, size_t len, bool) -> void* {
            return nsdata_dataWithBytes(c, s, bytes, len);
        }));
    objc::register_class_method(g_cls_nsdata, "dataWithBytesNoCopy:length:", reinterpret_cast<objc::IMP>(
        +[](objc::ObjcClass* c, objc::SEL s, void* bytes, size_t len) -> void* {
            return nsdata_dataWithBytes(c, s, bytes, len);
        }));
    objc::register_method(g_cls_nsdata, "bytes", reinterpret_cast<objc::IMP>(&nsdata_bytes));
    objc::register_method(g_cls_nsdata, "length", reinterpret_cast<objc::IMP>(&nsdata_length));
    g_cls_nsmutable_data = objc::register_class("NSMutableData", g_cls_nsdata, sizeof(CFDataObj));

    g_cls_nsarray = objc::register_class("NSArray", nsobj, sizeof(CFArrayObj));
    objc::register_class_method(g_cls_nsarray, "array", reinterpret_cast<objc::IMP>(&nsarr_cls_array));
    objc::register_method(g_cls_nsarray, "init", reinterpret_cast<objc::IMP>(&nsarr_init));
    objc::register_method(g_cls_nsarray, "count", reinterpret_cast<objc::IMP>(&nsarr_count));
    objc::register_method(g_cls_nsarray, "objectAtIndex:", reinterpret_cast<objc::IMP>(&nsarr_objectAtIndex));
    objc::register_method(g_cls_nsarray, "objectAtIndexedSubscript:", reinterpret_cast<objc::IMP>(&nsarr_objectAtIndex));
    objc::register_method(g_cls_nsarray, "firstObject", reinterpret_cast<objc::IMP>(+[](CFArrayObj* s, objc::SEL) -> void* {
        return (s && !s->items.empty()) ? s->items.front() : nullptr;
    }));
    objc::register_method(g_cls_nsarray, "lastObject", reinterpret_cast<objc::IMP>(+[](CFArrayObj* s, objc::SEL) -> void* {
        return (s && !s->items.empty()) ? s->items.back() : nullptr;
    }));
    objc::register_method(g_cls_nsarray, "containsObject:", reinterpret_cast<objc::IMP>(+[](CFArrayObj* s, objc::SEL, void* obj) -> bool {
        return s && std::find(s->items.begin(), s->items.end(), obj) != s->items.end();
    }));
    objc::register_method(g_cls_nsarray, "indexOfObject:", reinterpret_cast<objc::IMP>(+[](CFArrayObj* s, objc::SEL, void* obj) -> uint64_t {
        if (!s) return INT64_MAX;  // NSNotFound
        auto it = std::find(s->items.begin(), s->items.end(), obj);
        return it == s->items.end() ? static_cast<uint64_t>(INT64_MAX) : static_cast<uint64_t>(it - s->items.begin());
    }));
    objc::register_method(g_cls_nsarray, "countByEnumeratingWithState:objects:count:",
        reinterpret_cast<objc::IMP>(+[](CFArrayObj* s, objc::SEL, void* state_raw, void**, size_t) -> size_t {
            struct FastEnumState {
                unsigned long state;
                void** itemsPtr;
                unsigned long* mutationsPtr;
                unsigned long extra[5];
            };
            auto* st = static_cast<FastEnumState*>(state_raw);
            if (!s || !st || st->state != 0 || s->items.empty()) return 0;
            static unsigned long s_mut = 1;
            st->state = 1;
            st->itemsPtr = s->items.data();
            st->mutationsPtr = &s_mut;
            return s->items.size();
        }));
    struct CFEnumeratorObj : objc::ObjcObject {
        CFArrayObj* arr = nullptr;
        size_t idx = 0;
    };
    static objc::ObjcClass* cls_nsenum = objc::register_class("NSEnumerator", nsobj, sizeof(CFEnumeratorObj));
    objc::register_method(cls_nsenum, "nextObject", reinterpret_cast<objc::IMP>(+[](CFEnumeratorObj* e, objc::SEL) -> void* {
        if (!e || !e->arr || e->idx >= e->arr->items.size()) return nullptr;
        return e->arr->items[e->idx++];
    }));
    objc::register_method(cls_nsenum, "allObjects", reinterpret_cast<objc::IMP>(+[](CFEnumeratorObj* e, objc::SEL) -> void* {
        auto* out = static_cast<CFArrayObj*>(objc::alloc_object(g_cls_nsarray, sizeof(CFArrayObj)));
        new (&out->items) std::vector<void*>();
        objc::set_object_dtor(out, &cf_array_obj_dtor);
        if (e && e->arr && e->idx < e->arr->items.size()) {
            out->items.assign(e->arr->items.begin() + static_cast<ptrdiff_t>(e->idx), e->arr->items.end());
            e->idx = e->arr->items.size();
        }
        return out;
    }));
    objc::register_method(g_cls_nsarray, "objectEnumerator", reinterpret_cast<objc::IMP>(+[](CFArrayObj* s, objc::SEL) -> void* {
        auto* e = static_cast<CFEnumeratorObj*>(objc::alloc_object(cls_nsenum, sizeof(CFEnumeratorObj)));
        e->arr = s;
        e->idx = 0;
        return e;
    }));
    g_cls_nsmutable_array = objc::register_class("NSMutableArray", g_cls_nsarray, sizeof(CFArrayObj));
    objc::register_class_method(g_cls_nsmutable_array, "array", reinterpret_cast<objc::IMP>(&nsmarr_cls_array));
    objc::register_class_method(g_cls_nsmutable_array, "arrayWithCapacity:", reinterpret_cast<objc::IMP>(&nsmarr_cls_array));
    objc::register_method(g_cls_nsmutable_array, "init", reinterpret_cast<objc::IMP>(&nsmarr_init));
    objc::register_method(g_cls_nsmutable_array, "initWithCapacity:", reinterpret_cast<objc::IMP>(&nsmarr_init));
    objc::register_method(g_cls_nsmutable_array, "addObject:", reinterpret_cast<objc::IMP>(&nsarr_addObject));
    objc::register_method(g_cls_nsmutable_array, "removeObject:", reinterpret_cast<objc::IMP>(&nsarr_removeObject));
    objc::register_method(g_cls_nsmutable_array, "removeAllObjects", reinterpret_cast<objc::IMP>(&nsarr_removeAll));
    // @[...] of constants, laid out by the compiler in the image (-fobjc-constant-literals): {isa, count, objects}.
    // Rewritten in place to what the array methods read of a CFArrayObj, {isa, first, last + 1}; such an array is never
    // changed or freed, so nothing looks at what would follow (the next literal).
    resolver.register_host_symbol("_OBJC_CLASS_$_NSConstantArray",
                                  objc::register_class("NSConstantArray", g_cls_nsarray, sizeof(CFArrayObj)));
    objc::set_constant_array_hook(+[](void* first, size_t count) {
        struct Literal {
            void* isa;
            uint64_t words[2];
        };
        for (auto* a = static_cast<Literal*>(first); count > 0; ++a, --count) {
            const uint64_t n = a->words[0], objects = a->words[1];
            a->words[0] = objects;
            a->words[1] = objects + n * sizeof(void*);
        }
    });

    g_cls_nsdict = objc::register_class("NSDictionary", nsobj, sizeof(CFDictObj));
    objc::register_class_method(g_cls_nsdict, "dictionary", reinterpret_cast<objc::IMP>(&nsdict_cls_dict));
    objc::register_class_method(g_cls_nsdict, "dictionaryWithObjects:forKeys:count:",
        reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* cls, objc::SEL, void* const* vals, void* const* keys, uint64_t count) -> void* {
            auto* d = static_cast<CFDictObj*>(nsdict_cls_dict(cls, nullptr));
            for (uint64_t i = 0; i < count; ++i) {
                if (keys && vals && keys[i] && vals[i]) d->kv[cf_dictionary_key(keys[i])] = vals[i];
            }
            // A literal @{...} retains its values like any NSDictionary. Until 0.3.23 only the mutable class did: Control's
            // GamepadHaptics::makeHapticPatternDict (input.dylib 0x4fe0) puts a new NSMutableArray into @{pattern key: arr}
            // and releases its own reference (0x4ff4), so the array was freed before CoreHaptics read it (-4812).
            return literal(own_if_mutable(d));
        }));
    objc::register_method(g_cls_nsdict, "init", reinterpret_cast<objc::IMP>(&nsdict_init));
    objc::register_method(g_cls_nsdict, "count", reinterpret_cast<objc::IMP>(+[](CFDictObj* self, objc::SEL) -> uint64_t {
        return self ? self->kv.size() : 0;
    }));
    objc::register_method(g_cls_nsdict, "objectForKey:", reinterpret_cast<objc::IMP>(&nsdict_objectForKey));
    objc::register_method(g_cls_nsdict, "objectForKeyedSubscript:", reinterpret_cast<objc::IMP>(&nsdict_objectForKey));
    // @{...} of constants (-fobjc-constant-literals): {isa, options, count, keys, objects}. Rewritten in place to the
    // dictionary every function here reads; like a constant array, it is never changed or freed.
    resolver.register_host_symbol("_OBJC_CLASS_$_NSConstantDictionary",
                                  objc::register_class("NSConstantDictionary", g_cls_nsdict, sizeof(CFDictObj)));
    objc::set_constant_dictionary_hook(+[](void* first, size_t count) {
        struct Literal {
            void* isa;
            uint64_t options, count;
            void* const* keys;
            void* const* objects;
        };
        static_assert(sizeof(CFDictObj) <= sizeof(Literal), "a dictionary fits where the compiler laid out its literal");
        for (auto* l = static_cast<Literal*>(first); count > 0; ++l, --count) {
            DictStore kv;
            for (uint64_t i = 0; i < l->count; ++i) {
                if (l->keys[i] && l->objects[i]) kv[cf_dictionary_key(l->keys[i])] = l->objects[i];
            }
            auto* d = reinterpret_cast<CFDictObj*>(l);
            new (&d->kv) DictStore(std::move(kv));
            d->owns_values = false;
        }
    });
    g_cls_nsmutable_dict = objc::register_class("NSMutableDictionary", g_cls_nsdict, sizeof(CFDictObj));
    objc::register_class_method(g_cls_nsmutable_dict, "dictionary", reinterpret_cast<objc::IMP>(&nsmdict_cls_dict));
    objc::register_class_method(g_cls_nsmutable_dict, "dictionaryWithCapacity:", reinterpret_cast<objc::IMP>(&nsmdict_cls_dict));
    objc::register_method(g_cls_nsmutable_dict, "init", reinterpret_cast<objc::IMP>(&nsmdict_init));
    objc::register_method(g_cls_nsmutable_dict, "initWithCapacity:", reinterpret_cast<objc::IMP>(&nsmdict_init));
    objc::register_method(g_cls_nsmutable_dict, "setObject:forKey:", reinterpret_cast<objc::IMP>(&nsdict_setObjectForKey));
    g_cls_nsnumber = objc::register_class("NSNumber", nsobj, sizeof(CFNumberObj));
    objc::register_class_method(g_cls_nsnumber, "numberWithInt:", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL, int v) -> void* {
        auto* n = static_cast<CFNumberObj*>(objc::alloc_object(c ? c : g_cls_nsnumber, sizeof(CFNumberObj)));
        n->i64 = v; n->f64 = static_cast<double>(v); n->is_float = false; return n;
    }));
    objc::register_class_method(g_cls_nsnumber, "numberWithUnsignedInt:", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL, uint32_t v) -> void* {
        auto* n = static_cast<CFNumberObj*>(objc::alloc_object(c ? c : g_cls_nsnumber, sizeof(CFNumberObj)));
        n->i64 = static_cast<int64_t>(v); n->f64 = static_cast<double>(v); n->is_float = false; return n;
    }));
    objc::register_class_method(g_cls_nsnumber, "numberWithInteger:", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL, int64_t v) -> void* {
        auto* n = static_cast<CFNumberObj*>(objc::alloc_object(c ? c : g_cls_nsnumber, sizeof(CFNumberObj)));
        n->i64 = v; n->f64 = static_cast<double>(v); n->is_float = false; return n;
    }));
    objc::register_method(g_cls_nsnumber, "intValue", reinterpret_cast<objc::IMP>(+[](CFNumberObj* n, objc::SEL) -> int { return n ? static_cast<int>(n->i64) : 0; }));
    objc::register_method(g_cls_nsnumber, "unsignedIntValue", reinterpret_cast<objc::IMP>(+[](CFNumberObj* n, objc::SEL) -> uint32_t { return n ? static_cast<uint32_t>(n->i64) : 0; }));
    objc::register_method(g_cls_nsnumber, "integerValue", reinterpret_cast<objc::IMP>(+[](CFNumberObj* n, objc::SEL) -> int64_t { return n ? n->i64 : 0; }));
    objc::register_method(g_cls_nsnumber, "unsignedIntegerValue", reinterpret_cast<objc::IMP>(+[](CFNumberObj* n, objc::SEL) -> uint64_t { return n ? static_cast<uint64_t>(n->i64) : 0; }));
    objc::register_method(g_cls_nsnumber, "doubleValue", reinterpret_cast<objc::IMP>(+[](CFNumberObj* n, objc::SEL) -> double { return n ? n->f64 : 0.0; }));
    objc::register_method(g_cls_nsnumber, "floatValue", reinterpret_cast<objc::IMP>(+[](CFNumberObj* n, objc::SEL) -> float { return n ? static_cast<float>(n->f64) : 0.0f; }));
    objc::register_method(g_cls_nsnumber, "boolValue", reinterpret_cast<objc::IMP>(+[](CFNumberObj* n, objc::SEL) -> bool {
        return n && (n->is_float ? n->f64 != 0.0 : n->i64 != 0);
    }));
    // @123 and @1.5 laid out by the compiler (-fobjc-constant-literals) hold their value in another layout than the
    // numbers made here: their own accessors, all through cf_number_value. Until 0.4.0 the integer ones answered no
    // accessor at all ([@5 intValue] was 0), and the other two were not known.
    g_cls_const_integer_number = objc::register_class("NSConstantIntegerNumber", g_cls_nsnumber);
    g_cls_const_double_number = objc::register_class("NSConstantDoubleNumber", g_cls_nsnumber);
    g_cls_const_float_number = objc::register_class("NSConstantFloatNumber", g_cls_nsnumber);
    for (objc::ObjcClass* c : {g_cls_const_integer_number, g_cls_const_double_number, g_cls_const_float_number}) {
        auto integer = [c](const char* sel, auto fn) { objc::register_method(c, sel, reinterpret_cast<objc::IMP>(fn)); };
        integer("charValue", +[](void* n, objc::SEL) -> int8_t { return static_cast<int8_t>(number_as_int(n)); });
        integer("unsignedCharValue", +[](void* n, objc::SEL) -> uint8_t { return static_cast<uint8_t>(number_as_int(n)); });
        integer("shortValue", +[](void* n, objc::SEL) -> int16_t { return static_cast<int16_t>(number_as_int(n)); });
        integer("unsignedShortValue", +[](void* n, objc::SEL) -> uint16_t { return static_cast<uint16_t>(number_as_int(n)); });
        integer("intValue", +[](void* n, objc::SEL) -> int32_t { return static_cast<int32_t>(number_as_int(n)); });
        integer("unsignedIntValue", +[](void* n, objc::SEL) -> uint32_t { return static_cast<uint32_t>(number_as_int(n)); });
        for (const char* sel : {"integerValue", "longValue", "longLongValue", "unsignedIntegerValue", "unsignedLongValue",
                                "unsignedLongLongValue"}) {
            integer(sel, +[](void* n, objc::SEL) -> int64_t { return number_as_int(n); });
        }
        integer("doubleValue", +[](void* n, objc::SEL) -> double { return number_as_double(n); });
        integer("floatValue", +[](void* n, objc::SEL) -> float { return static_cast<float>(number_as_double(n)); });
        integer("boolValue", +[](void* n, objc::SEL) -> bool { return number_as_double(n) != 0.0; });
        integer("objCType", +[](void* n, objc::SEL) -> const char* {
            CfNumberValue v{};
            if (!cf_number_value(n, &v)) return "q";
            if (v.is_float) return instance_of(n, g_cls_const_float_number) ? "f" : "d";
            return v.is_unsigned ? "Q" : "q";
        });
    }
    g_cls_cfboolean = objc::register_class("__NSCFBoolean", g_cls_nsnumber, sizeof(CFNumberObj));
    for (int b = 0; b < 2; ++b) {
        auto* obj = new (g_cf_boolean_storage[b] + kStaticObjPrefix) CFNumberObj{};
        obj->isa = g_cls_cfboolean;
        obj->i64 = b;
        obj->f64 = b;
        (b ? g_cf_boolean_true_ptr : g_cf_boolean_false_ptr) = obj;
    }
    g_cls_nsurl = objc::register_class("NSURL", nsobj, sizeof(CFStringObj));
    objc::register_class_method(g_cls_nsurl, "fileURLWithPath:", reinterpret_cast<objc::IMP>(&nsurl_fileURLWithPath));
    objc::register_method(g_cls_nsurl, "path", reinterpret_cast<objc::IMP>(&nsurl_path));

    g_cls_nserror = objc::register_class("NSError", nsobj);
    g_cls_nsprocessinfo = objc::register_class("NSProcessInfo", nsobj);
    objc::register_class_method(g_cls_nsprocessinfo, "processInfo", reinterpret_cast<objc::IMP>(&nspi_processInfo));
    objc::register_method(g_cls_nsprocessinfo, "physicalMemory", reinterpret_cast<objc::IMP>(&nspi_physicalMemory));
    objc::register_method(g_cls_nsprocessinfo, "processorCount", reinterpret_cast<objc::IMP>(&nspi_processorCount));
    objc::register_method(g_cls_nsprocessinfo, "activeProcessorCount", reinterpret_cast<objc::IMP>(&nspi_processorCount));
    objc::register_method(g_cls_nsprocessinfo, "operatingSystemVersion", reinterpret_cast<objc::IMP>(&nspi_operatingSystemVersion));
    objc::register_method(g_cls_nsprocessinfo, "operatingSystemVersionString", reinterpret_cast<objc::IMP>(&nspi_operatingSystemVersionString));

    g_cls_nsfilemanager = objc::register_class("NSFileManager", nsobj);
    objc::register_class_method(g_cls_nsfilemanager, "defaultManager", reinterpret_cast<objc::IMP>(&nsfm_defaultManager));

    g_cls_nsnotification_center = objc::register_class("NSNotificationCenter", nsobj);
    objc::register_class_method(g_cls_nsnotification_center, "defaultCenter", reinterpret_cast<objc::IMP>(&nsnc_defaultCenter));
    objc::register_method(g_cls_nsnotification_center, "addObserver:selector:name:object:", reinterpret_cast<objc::IMP>(&nsnc_addObserver));
    objc::register_method(g_cls_nsnotification_center, "addObserverForName:object:queue:usingBlock:", reinterpret_cast<objc::IMP>(&nsnc_addObserverForName));
    objc::register_method(g_cls_nsnotification_center, "removeObserver:", reinterpret_cast<objc::IMP>(&nsnc_removeObserver));
    objc::register_method(g_cls_nsnotification_center, "removeObserver:name:object:", reinterpret_cast<objc::IMP>(&nsnc_removeObserver));

    g_cls_nsapp = objc::register_class("NSApplication", nsobj);
    objc::register_class_method(g_cls_nsapp, "sharedApplication", reinterpret_cast<objc::IMP>(&nsapp_sharedApplication));
    objc::register_method(g_cls_nsapp, "setDelegate:", reinterpret_cast<objc::IMP>(&nsapp_setDelegate));
    objc::register_method(g_cls_nsapp, "delegate", reinterpret_cast<objc::IMP>(&nsapp_delegate));
    objc::register_method(g_cls_nsapp, "setActivationPolicy:", reinterpret_cast<objc::IMP>(&nsapp_setActivationPolicy));
    objc::register_method(g_cls_nsapp, "activateIgnoringOtherApps:", reinterpret_cast<objc::IMP>(&nsapp_activateIgnoringOtherApps));
    objc::register_method(g_cls_nsapp, "finishLaunching", reinterpret_cast<objc::IMP>(&nsapp_finishLaunching));
    objc::register_method(g_cls_nsapp, "run", reinterpret_cast<objc::IMP>(&nsapp_run));
    objc::register_method(g_cls_nsapp, "terminate:", reinterpret_cast<objc::IMP>(&nsapp_terminate));
    objc::register_method(g_cls_nsapp, "stop:", reinterpret_cast<objc::IMP>(&nsapp_terminate));
    objc::register_method(g_cls_nsapp, "replyToApplicationShouldTerminate:", reinterpret_cast<objc::IMP>(&nsapp_replyToShouldTerminate));
    objc::register_method(g_cls_nsapp, "nextEventMatchingMask:untilDate:inMode:dequeue:", reinterpret_cast<objc::IMP>(&nsapp_nextEventMatchingMask));
    {
        static uint64_t s_pres_opts = 0;
        objc::register_method(g_cls_nsapp, "presentationOptions", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> uint64_t { return s_pres_opts; }));
        objc::register_method(g_cls_nsapp, "setPresentationOptions:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, uint64_t opts) { s_pres_opts = opts; }));
        // UE's FMacApplication::DeferEvent gives a key-down to [[[NSApp mainWindow] openGLView] imkKeyDown:] (its
        // NSTextInputClient) before the engine sees it: nil here meant no IME path at all (0.1.78).
        objc::register_method(g_cls_nsapp, "mainWindow", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> void* {
            return g_main_window.load(std::memory_order_acquire);
        }));
        objc::register_method(g_cls_nsapp, "keyWindow", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> void* {
            if (void* w = g_key_window.load(std::memory_order_acquire)) return w;
            return g_key_window_pending.load(std::memory_order_acquire);
        }));
        // The menu bar does not exist on Android: the menu is kept and handed back, never shown (Palworld, UE5).
        static void* s_main_menu = nullptr;
        static void* s_windows_menu = nullptr;
        objc::register_method(g_cls_nsapp, "setMainMenu:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, void* m) { s_main_menu = m; }));
        objc::register_method(g_cls_nsapp, "mainMenu", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> void* { return s_main_menu; }));
        objc::register_method(g_cls_nsapp, "setWindowsMenu:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, void* m) { s_windows_menu = m; }));
        objc::register_method(g_cls_nsapp, "windowsMenu", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> void* { return s_windows_menu; }));
        // Palworld (UE5, 0.1.58 log 150915): the Window menu entries and the Services menu have no menu bar to live in.
        objc::register_method(g_cls_nsapp, "addWindowsItem:title:filename:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, void*, void*, bool) {}));
        objc::register_method(g_cls_nsapp, "changeWindowsItem:title:filename:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, void*, void*, bool) {}));
        objc::register_method(g_cls_nsapp, "setServicesMenu:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, void*) {}));
        // The game is the only thing on screen: never hidden.
        objc::register_method(g_cls_nsapp, "isHidden", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> bool { return false; }));
        objc::register_method(g_cls_nsapp, "sendEvent:", reinterpret_cast<objc::IMP>(&nsapp_sendEvent));
    }
    g_shared_app = objc::alloc_object(g_cls_nsapp, sizeof(objc::ObjcObject));

    g_cls_nsscreen = objc::register_class("NSScreen", nsobj);
    objc::register_class_method(g_cls_nsscreen, "mainScreen", reinterpret_cast<objc::IMP>(&nsscreen_mainScreen));
    objc::register_class_method(g_cls_nsscreen, "screens", reinterpret_cast<objc::IMP>(&nsscreen_screens));
    objc::register_method(g_cls_nsscreen, "frame", reinterpret_cast<objc::IMP>(&nsscreen_frame));
    objc::register_method(g_cls_nsscreen, "visibleFrame", reinterpret_cast<objc::IMP>(&nsscreen_frame));
    objc::register_method(g_cls_nsscreen, "backingScaleFactor", reinterpret_cast<objc::IMP>(&nsscreen_backingScaleFactor));
    objc::register_method(g_cls_nsscreen, "convertRectToBacking:", reinterpret_cast<objc::IMP>(&nsrect_to_backing));
    objc::register_method(g_cls_nsscreen, "convertRectFromBacking:", reinterpret_cast<objc::IMP>(&nsrect_from_backing));
    objc::register_method(g_cls_nsscreen, "maximumFramesPerSecond", reinterpret_cast<objc::IMP>(&nsscreen_maximumFramesPerSecond));
    objc::register_method(g_cls_nsscreen, "maximumExtendedDynamicRangeColorComponentValue",
        reinterpret_cast<objc::IMP>(&nsscreen_edr));
    objc::register_method(g_cls_nsscreen, "maximumPotentialExtendedDynamicRangeColorComponentValue",
        reinterpret_cast<objc::IMP>(&nsscreen_edr));
    objc::register_method(g_cls_nsscreen, "maximumReferenceExtendedDynamicRangeColorComponentValue",
        reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> double { return 0.0; }));
    objc::register_method(g_cls_nsscreen, "canRepresentDisplayGamut:",
        reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, int64_t) -> bool { return true; }));
    objc::register_method(g_cls_nsscreen, "minimumRefreshInterval",
        reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> double { return 1.0 / g_display.refresh_hz; }));
    objc::register_method(g_cls_nsscreen, "maximumRefreshInterval",
        reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> double { return 1.0 / g_display.refresh_hz; }));
    objc::register_method(g_cls_nsscreen, "deviceDescription",
        reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> void* {
            static void* const s_desc = [] {
                auto* d = static_cast<CFDictObj*>(nsdict_cls_dict(g_cls_nsdict, nullptr));
                auto* num = static_cast<CFNumberObj*>(objc::alloc_object(g_cls_nsnumber, sizeof(CFNumberObj)));
                num->i64 = 1;
                num->f64 = 1.0;
                d->kv["NSScreenNumber"] = num;
                return d;
            }();
            return s_desc;
        }));

    struct AppKitState {
        struct WindowState {
            void* content_view = nullptr;
            void* delegate = nullptr;
            void* first_responder = nullptr;
            uint64_t style_mask = 0;
            uint64_t collection_behavior = 0;
            bool visible = true;
        };
        struct ViewState {
            void* layer = nullptr;
            void* window = nullptr;
            bool wants_layer = true;
            NSRect frame_rect{0.0, 0.0, static_cast<double>(g_display.width), static_cast<double>(g_display.height)};
        };
        static std::mutex& mtx() { static std::mutex m; return m; }
        static std::unordered_map<void*, WindowState>& windows() { static std::unordered_map<void*, WindowState> w; return w; }
        static std::unordered_map<void*, ViewState>& views() { static std::unordered_map<void*, ViewState> v; return v; }
        static std::unordered_map<void*, void*>& controllers() { static std::unordered_map<void*, void*> c; return c; }
        static void*& main_window() { static void* mw = nullptr; return mw; }
    };

    // Keep NSWindow & NSView instance_size == sizeof(ObjcObject) so guest subclasses
    // (GameWindow / GameView) never collide with host fields at +8/+16/+24.
    g_cls_nswindow = objc::register_class("NSWindow", nsobj, sizeof(objc::ObjcObject));
    objc::register_method(g_cls_nswindow, "initWithContentRect:styleMask:backing:defer:",
        reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* w, objc::SEL, NSRect, uint64_t style, uint64_t, bool) -> void* {
            if (w) {
                std::lock_guard lock(AppKitState::mtx());
                AppKitState::windows()[w].style_mask = style;
                AppKitState::main_window() = w;
                g_window_closed_ms.store(0, std::memory_order_release);
            }
            return w;
        }));
    objc::register_method(g_cls_nswindow, "initWithContentRect:styleMask:backing:defer:screen:",
        reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* w, objc::SEL, NSRect, uint64_t style, uint64_t, bool, void*) -> void* {
            if (w) {
                std::lock_guard lock(AppKitState::mtx());
                AppKitState::windows()[w].style_mask = style;
                AppKitState::main_window() = w;
                g_window_closed_ms.store(0, std::memory_order_release);
            }
            return w;
        }));
    objc::register_method(g_cls_nswindow, "setTitle:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, void*) {}));
    objc::register_method(g_cls_nswindow, "setDelegate:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* w, objc::SEL, void* d) {
        if (!w) return;
        std::lock_guard lock(AppKitState::mtx());
        AppKitState::windows()[w].delegate = d;
    }));
    objc::register_method(g_cls_nswindow, "delegate", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* w, objc::SEL) -> void* {
        if (!w) return nullptr;
        std::lock_guard lock(AppKitState::mtx());
        return AppKitState::windows()[w].delegate;
    }));
    objc::register_method(g_cls_nswindow, "setContentView:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* w, objc::SEL, void* v) {
        if (!w) return;
        // The window owns its content view (AppKit retains it). Until 0.1.78 it did not: Control releases its own
        // reference after -setContentView:, the view was freed, and -contentView later returned whatever object took
        // its memory (an NSArray), so the D3D layer never got its CAMetalLayer and crashed on the back buffer.
        if (v) objc::retain_object(static_cast<objc::ObjcObject*>(v));
        void* old = nullptr;
        {
            std::lock_guard lock(AppKitState::mtx());
            old = AppKitState::windows()[w].content_view;
            AppKitState::windows()[w].content_view = v;
            if (v) AppKitState::views()[v].window = w;
            if (v) g_event_view.store(v, std::memory_order_release);
        }
        if (v) {
            std::lock_guard lock(g_responder_mtx);
            g_content_view_window[v] = w;
        }
        if (old && old != v) objc::release_object(static_cast<objc::ObjcObject*>(old));
    }));
    objc::register_method(g_cls_nswindow, "contentView", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* w, objc::SEL) -> void* {
        if (!w) return nullptr;
        std::lock_guard lock(AppKitState::mtx());
        return AppKitState::windows()[w].content_view;
    }));
    objc::register_method(g_cls_nswindow, "frame", reinterpret_cast<objc::IMP>(&nsscreen_frame));
    objc::register_method(g_cls_nswindow, "contentLayoutRect", reinterpret_cast<objc::IMP>(&nsscreen_frame));
    objc::register_method(g_cls_nswindow, "convertRectToBacking:", reinterpret_cast<objc::IMP>(&nsrect_to_backing));
    objc::register_method(g_cls_nswindow, "convertRectFromBacking:", reinterpret_cast<objc::IMP>(&nsrect_from_backing));
    objc::register_method(g_cls_nswindow, "convertPointFromScreen:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, NSPoint pt) -> NSPoint { return pt; }));
    objc::register_method(g_cls_nswindow, "convertPointToScreen:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, NSPoint pt) -> NSPoint { return pt; }));
    objc::register_method(g_cls_nswindow, "backingScaleFactor", reinterpret_cast<objc::IMP>(&nsscreen_backingScaleFactor));
    objc::register_method(g_cls_nswindow, "screen", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> void* { return nsscreen_mainScreen(nullptr, nullptr); }));
    objc::register_method(g_cls_nswindow, "styleMask", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* w, objc::SEL) -> uint64_t {
        if (!w) return 0;
        std::lock_guard lock(AppKitState::mtx());
        return AppKitState::windows()[w].style_mask;
    }));
    objc::register_method(g_cls_nswindow, "setStyleMask:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* w, objc::SEL, uint64_t s) {
        if (!w) return;
        std::lock_guard lock(AppKitState::mtx());
        AppKitState::windows()[w].style_mask = s;
    }));
    objc::register_method(g_cls_nswindow, "isKeyWindow", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* w, objc::SEL) -> bool {
        return w && (w == g_key_window.load(std::memory_order_acquire) || w == g_key_window_pending.load(std::memory_order_acquire)) &&
               !g_window_occluded.load(std::memory_order_relaxed);
    }));
    objc::register_method(g_cls_nswindow, "isMainWindow", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> bool { return true; }));
    objc::register_method(g_cls_nswindow, "windowNumber", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> int64_t { return 1; }));
    // makeKeyAndOrderFront: makes the window key; the didBecomeKey/occlusion callbacks follow from the run loop.
    objc::register_method(g_cls_nswindow, "makeKeyAndOrderFront:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* w, objc::SEL, void*) {
        if (!w) return;
        AppKitState::main_window() = w;
        // AppKit makes it main too (state only: no windowDidBecomeMain:, as before 0.1.79 for the games that use this).
        g_main_window.store(w, std::memory_order_release);
        g_key_window_pending.store(w, std::memory_order_release);
        wake_main_run_loop();
        MLR_LOGI(kTag, "NSWindow makeKeyAndOrderFront: window=%p (becomes key on next run loop tick)", w);
        window_shown(w);
    }));
    // NSWindowOcclusionStateVisible = 1 << 1.
    objc::register_method(g_cls_nswindow, "occlusionState", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> uint64_t {
        return g_window_occluded.load(std::memory_order_relaxed) ? 0 : 2;
    }));
    objc::register_method(g_cls_nswindow, "makeMainWindow", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* w, objc::SEL) {
        if (!w) return;
        AppKitState::main_window() = w;
        if (g_main_window.exchange(w, std::memory_order_acq_rel) == w) return;
        g_main_window_pending.store(w, std::memory_order_release);
        wake_main_run_loop();
        MLR_LOGI(kTag, "NSWindow makeMainWindow: window=%p (becomes main on next run loop tick)", w);
    }));
    // -makeKeyWindow: key events (-[NSEvent window], +[NSApp keyWindow]) belong to it from the next run loop tick,
    // with windowDidBecomeKey: as for -makeKeyAndOrderFront:. Was a no-op until 0.1.79 (UE5 makes its window key only
    // this way).
    objc::register_method(g_cls_nswindow, "makeKeyWindow", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* w, objc::SEL) {
        if (!w || g_key_window.load(std::memory_order_acquire) == w) return;
        g_key_window_pending.store(w, std::memory_order_release);
        wake_main_run_loop();
        MLR_LOGI(kTag, "NSWindow makeKeyWindow: window=%p (becomes key on next run loop tick)", w);
    }));
    objc::register_method(g_cls_nswindow, "orderFront:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* w, objc::SEL, void*) {
        g_window_closed_ms.store(0, std::memory_order_release);
        window_shown(w);
    }));
    objc::register_method(g_cls_nswindow, "orderFrontRegardless", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* w, objc::SEL) {
        g_window_closed_ms.store(0, std::memory_order_release);
        window_shown(w);
    }));
    // A closed window is no longer key or main (a splash window closed and released must not stay the window of the
    // key events).
    objc::register_method(g_cls_nswindow, "close", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* w, objc::SEL) {
        if (!w) return;
        void* expected = w;
        g_key_window_pending.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
        expected = w;
        if (g_key_window.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel)) {
            g_window_closed_ms.store(now_steady_ms(), std::memory_order_release);  // see quit_after_last_window
        }
        expected = w;
        g_main_window_pending.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
        expected = w;
        g_main_window.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
        {
            std::lock_guard lock(AppKitState::mtx());
            if (AppKitState::main_window() == w) AppKitState::main_window() = nullptr;
        }
    }));
    objc::register_method(g_cls_nswindow, "setIsVisible:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* w, objc::SEL, bool v) {
        if (!w) return;
        {
            std::lock_guard lock(AppKitState::mtx());
            AppKitState::windows()[w].visible = v;
        }
        if (v) {
            g_window_closed_ms.store(0, std::memory_order_release);
            window_shown(w);
        }
    }));
    objc::register_method(g_cls_nswindow, "isVisible", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* w, objc::SEL) -> bool {
        if (!w) return true;
        std::lock_guard lock(AppKitState::mtx());
        return AppKitState::windows()[w].visible;
    }));
    objc::register_method(g_cls_nswindow, "makeFirstResponder:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* w, objc::SEL, void* r) -> bool {
        if (w) { std::lock_guard lock(AppKitState::mtx()); AppKitState::windows()[w].first_responder = r; }
        g_first_responder.store(r, std::memory_order_release);
        return true;
    }));
    objc::register_method(g_cls_nswindow, "firstResponder", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* w, objc::SEL) -> void* {
        if (!w) return nullptr;
        std::lock_guard lock(AppKitState::mtx());
        auto& ws = AppKitState::windows()[w];
        return ws.first_responder ? ws.first_responder : ws.content_view;
    }));
    objc::register_method(g_cls_nswindow, "setAcceptsMouseMovedEvents:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, bool) {}));
    objc::register_method(g_cls_nswindow, "setCollectionBehavior:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* w, objc::SEL, uint64_t b) {
        if (!w) return;
        std::lock_guard lock(AppKitState::mtx());
        AppKitState::windows()[w].collection_behavior = b;
    }));
    objc::register_method(g_cls_nswindow, "collectionBehavior", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* w, objc::SEL) -> uint64_t {
        if (!w) return 0;
        std::lock_guard lock(AppKitState::mtx());
        return AppKitState::windows()[w].collection_behavior;
    }));
    // A Mac moves the frame so that the title bar stays below the menu bar. There is neither here.
    objc::register_method(g_cls_nswindow, "constrainFrameRect:toScreen:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, NSRect r, void*) -> NSRect {
        return r;
    }));
    // NSNotification (delegate callbacks receive one; -object is the window).
    g_cls_notification = objc::register_class("NSNotification", nsobj, sizeof(NSNotificationObj));
    objc::register_method(g_cls_notification, "name", reinterpret_cast<objc::IMP>(+[](NSNotificationObj* n, objc::SEL) -> void* { return n ? n->name : nullptr; }));
    objc::register_method(g_cls_notification, "object", reinterpret_cast<objc::IMP>(+[](NSNotificationObj* n, objc::SEL) -> void* { return n ? n->object : nullptr; }));
    objc::register_method(g_cls_notification, "userInfo", reinterpret_cast<objc::IMP>(+[](NSNotificationObj* n, objc::SEL) -> void* { return n ? n->user_info : nullptr; }));
    objc::register_method(g_cls_nsnotification_center, "postNotification:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, NSNotificationObj* n) {
        post_notification(n);
    }));
    objc::register_method(g_cls_nsnotification_center, "postNotificationName:object:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, void* name, void* obj) {
        post_new_notification(make_notification(name, obj, nullptr));
    }));
    objc::register_method(g_cls_nsnotification_center, "postNotificationName:object:userInfo:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, void* name, void* obj, void* info) {
        post_new_notification(make_notification(name, obj, info));
    }));

    // -[NSWindow toggleFullScreen:]. CP2077's -[GameWindow toggleWindowFullscreen:] (0x10458dc50) calls it
    // when m_isFullscreenMode differs from the wanted state, then pumps the run loop for up to 5 s until
    // its delegate's windowDidEnter/ExitFullScreen: handler updates m_isFullscreenMode. A no-op here cost a
    // 5 s stall per switch (the intro ran at 0.2 fps). The Android surface is always fullscreen, so the
    // transition completes at once: flip NSWindowStyleMaskFullScreen and send will/did to the delegate.
    objc::register_method(g_cls_nswindow, "toggleFullScreen:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* w, objc::SEL, void*) {
        if (!w) return;
        constexpr uint64_t kStyleFullScreen = 1ULL << 14;
        void* delegate = nullptr;
        bool entering = false;
        {
            std::lock_guard lock(AppKitState::mtx());
            auto& ws = AppKitState::windows()[w];
            delegate = ws.delegate;
            entering = (ws.style_mask & kStyleFullScreen) == 0;
        }
        auto notify = [&](const char* sel, const char* note_name) {
            if (!object_responds(delegate, sel)) return false;
            auto* n = make_notification(framework_string_constant(note_name), w, nullptr);
            objc::mlr_objc_msgSend(delegate, objc::register_selector(sel), n);
            objc::release_object(n);
            return true;
        };
        const bool will = notify(entering ? "windowWillEnterFullScreen:" : "windowWillExitFullScreen:",
                                 entering ? "NSWindowWillEnterFullScreenNotification" : "NSWindowWillExitFullScreenNotification");
        {
            std::lock_guard lock(AppKitState::mtx());
            auto& ws = AppKitState::windows()[w];
            ws.style_mask = entering ? (ws.style_mask | kStyleFullScreen) : (ws.style_mask & ~kStyleFullScreen);
        }
        const bool did = notify(entering ? "windowDidEnterFullScreen:" : "windowDidExitFullScreen:",
                                entering ? "NSWindowDidEnterFullScreenNotification" : "NSWindowDidExitFullScreenNotification");
        static std::atomic<uint32_t> s_logs{0};
        if (s_logs.fetch_add(1, std::memory_order_relaxed) < 8) {
            MLR_LOGI(kTag, "NSWindow toggleFullScreen: %s fullscreen (delegate=%p will=%d did=%d)",
                     entering ? "entering" : "leaving", delegate, will ? 1 : 0, did ? 1 : 0);
        }
    }));
    objc::register_method(g_cls_nswindow, "setContentAspectRatio:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, NSPoint) {}));
    objc::register_method(g_cls_nswindow, "setMinSize:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, NSPoint) {}));
    objc::register_method(g_cls_nswindow, "setContentSize:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, NSPoint) {}));
    objc::register_method(g_cls_nswindow, "setFrameOrigin:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, NSPoint) {}));
    objc::register_method(g_cls_nswindow, "invalidateCursorRectsForView:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, void*) {}));
    // The Android surface is one fullscreen window: never zoomed or miniaturized, its frame is the screen, there are no
    // title-bar buttons (nil, as for a borderless window). The level is kept for the game to read back.
    {
        static std::atomic<int64_t> s_level{0};
        objc::register_method(g_cls_nswindow, "isZoomed", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> bool { return false; }));
        objc::register_method(g_cls_nswindow, "isMiniaturized", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> bool { return false; }));
        objc::register_method(g_cls_nswindow, "setLevel:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, int64_t l) { s_level.store(l, std::memory_order_relaxed); }));
        objc::register_method(g_cls_nswindow, "level", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> int64_t { return s_level.load(std::memory_order_relaxed); }));
        // The window stays the screen; what the game asks for is logged (Palworld: fullscreen <-> window, 0.1.65).
        objc::register_method(g_cls_nswindow, "setFrame:display:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* w, objc::SEL, NSRect r, bool) {
            static std::atomic<uint32_t> s_logs{0};
            if (s_logs.fetch_add(1, std::memory_order_relaxed) < 16) {
                MLR_LOGI(kTag, "NSWindow setFrame:display: window=%p (%.0f,%.0f) %.0fx%.0f asked; the frame stays the "
                         "screen %ux%u", static_cast<void*>(w), r.x, r.y, r.w, r.h,
                         g_display.width, g_display.height);
            }
        }));
        objc::register_method(g_cls_nswindow, "setFrame:display:animate:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, NSRect, bool, bool) {}));
        objc::register_method(g_cls_nswindow, "standardWindowButton:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, uint64_t) -> void* { return nullptr; }));
        objc::register_method(g_cls_nswindow, "setOpaque:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, bool) {}));
        objc::register_method(g_cls_nswindow, "setBackgroundColor:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, void*) {}));
        objc::register_method(g_cls_nswindow, "setRestorable:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, bool) {}));
        objc::register_method(g_cls_nswindow, "setTitleVisibility:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, int64_t) {}));
        objc::register_method(g_cls_nswindow, "setTitlebarAppearsTransparent:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, bool) {}));
        // Palworld (UE5, 0.1.58 log 150915). The window is always on the visible space: UE5 treats a window that is
        // not on the active space as hidden. A borderless fullscreen window's frame equals its content rect.
        objc::register_method(g_cls_nswindow, "isOnActiveSpace", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> bool { return true; }));
        objc::register_method(g_cls_nswindow, "frameRectForContentRect:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, NSRect r) -> NSRect { return r; }));
        objc::register_method(g_cls_nswindow, "contentRectForFrameRect:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, NSRect r) -> NSRect { return r; }));
        objc::register_method(g_cls_nswindow, "title", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> void* { return make_nsstring(""); }));
        objc::register_method(g_cls_nswindow, "setAlphaValue:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, double) {}));
        objc::register_method(g_cls_nswindow, "disableSnapshotRestoration", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) {}));
        objc::register_method(g_cls_nswindow, "setReleasedWhenClosed:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, bool) {}));
        objc::register_method(g_cls_nswindow, "setMaxSize:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, NSPoint) {}));
        objc::register_method(g_cls_nswindow, "registerForDraggedTypes:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, void*) {}));
    }

    g_cls_nsview = objc::register_class("NSView", nsobj, sizeof(objc::ObjcObject));
    objc::register_method(g_cls_nsview, "initWithFrame:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* v, objc::SEL, NSRect r) -> void* {
        if (v) { std::lock_guard lock(AppKitState::mtx()); AppKitState::views()[v].frame_rect = r; }
        return v;
    }));
    objc::register_method(g_cls_nsview, "frame", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> NSRect { return nsscreen_frame(nullptr, nullptr); }));
    objc::register_method(g_cls_nsview, "bounds", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> NSRect { return nsscreen_frame(nullptr, nullptr); }));
    objc::register_method(g_cls_nsview, "setFrame:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* v, objc::SEL, NSRect r) {
        if (v) { std::lock_guard lock(AppKitState::mtx()); AppKitState::views()[v].frame_rect = r; }
    }));
    objc::register_method(g_cls_nsview, "convertRectToBacking:", reinterpret_cast<objc::IMP>(&nsrect_to_backing));
    objc::register_method(g_cls_nsview, "convertRectFromBacking:", reinterpret_cast<objc::IMP>(&nsrect_from_backing));
    objc::register_method(g_cls_nsview, "setWantsLayer:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* v, objc::SEL, bool b) {
        if (v) { std::lock_guard lock(AppKitState::mtx()); AppKitState::views()[v].wants_layer = b; }
    }));
    objc::register_method(g_cls_nsview, "wantsLayer", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* v, objc::SEL) -> bool {
        if (!v) return true;
        std::lock_guard lock(AppKitState::mtx());
        return AppKitState::views()[v].wants_layer;
    }));
    objc::register_method(g_cls_nsview, "setLayer:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* v, objc::SEL, void* l) {
        if (!v) return;
        // The view owns its layer (AppKit retains it), as the window owns its content view (see setContentView:).
        if (l) objc::retain_object(static_cast<objc::ObjcObject*>(l));
        void* old = nullptr;
        {
            std::lock_guard lock(AppKitState::mtx());
            old = AppKitState::views()[v].layer;
            AppKitState::views()[v].layer = l;
        }
        if (old && old != l) objc::release_object(static_cast<objc::ObjcObject*>(old));
    }));
    objc::register_method(g_cls_nsview, "layer", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* v, objc::SEL) -> void* {
        if (!v) return nullptr;
        void* l = nullptr;
        bool wants = false;
        {
            std::lock_guard lock(AppKitState::mtx());
            const auto& st = AppKitState::views()[v];
            l = st.layer;
            wants = st.wants_layer;
        }
        if (!l && wants) {
            thread_local objc::ObjcObject* t_making_for = nullptr;
            if (t_making_for != v) {
                t_making_for = v;
                void* made = objc::mlr_objc_msgSend(v, objc::register_selector("makeBackingLayer"));
                t_making_for = nullptr;
                std::lock_guard lock(AppKitState::mtx());
                l = AppKitState::views()[v].layer;
                if (!l && made) {
                    objc::retain_object(static_cast<objc::ObjcObject*>(made));
                    AppKitState::views()[v].layer = made;
                    l = made;
                }
            }
        }
        return l;
    }));
    objc::register_method(g_cls_nsview, "makeBackingLayer", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* v, objc::SEL) -> void* {
        if (!v) return nullptr;
        std::lock_guard lock(AppKitState::mtx());
        return AppKitState::views()[v].layer;
    }));
    objc::register_method(g_cls_nsview, "window", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* v, objc::SEL) -> void* {
        if (!v) return AppKitState::main_window();
        std::lock_guard lock(AppKitState::mtx());
        void* w = AppKitState::views()[v].window;
        return w ? w : AppKitState::main_window();
    }));
    objc::register_method(g_cls_nsview, "addTrackingArea:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, void*) {}));
    objc::register_method(g_cls_nsview, "removeTrackingArea:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, void*) {}));
    objc::register_method(g_cls_nsview, "inLiveResize", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> bool { return false; }));
    objc::register_method(g_cls_nsview, "setAutoresizingMask:",reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, uint64_t) {}));
    objc::register_method(g_cls_nsview, "setWantsBestResolutionOpenGLSurface:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, bool) {}));
    // -[NSView resetCursorRects]: AppKit's base implementation does nothing (subclasses add cursor rects).
    objc::register_method(g_cls_nsview, "resetCursorRects", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) {}));
    objc::register_method(g_cls_nsview, "addCursorRect:cursor:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, NSRect, void*) {}));
    // Unity's player (UnityPlayer.dylib 2020.3.12f1; sent, implemented by none of its own classes). One window covers
    // the screen at its origin and every view covers the window, so the conversions between screen, window and view
    // coordinates are the identity; the view's next responder is its window, the view hit is the view itself.
    objc::register_class_method(g_cls_nswindow, "setAllowsAutomaticWindowTabbing:", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass*, objc::SEL, bool) {}));
    objc::register_class_method(g_cls_nswindow, "frameRectForContentRect:styleMask:", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass*, objc::SEL, NSRect r, uint64_t) -> NSRect { return r; }));
    // Path of Exile works its window's size out with this one: the content of a window here is the whole window.
    objc::register_class_method(g_cls_nswindow, "contentRectForFrameRect:styleMask:", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass*, objc::SEL, NSRect r, uint64_t) -> NSRect { return r; }));
    // Key-value observing of a window or a view (MoltenVK watches its view's "layer"): what they are asked to watch does
    // not change here, so no notification ever comes.
    for (objc::ObjcClass* c : {g_cls_nswindow, g_cls_nsview}) {
        objc::register_method(c, "addObserver:forKeyPath:options:context:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, void*, void*, uint64_t, void*) {}));
        objc::register_method(c, "removeObserver:forKeyPath:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, void*, void*) {}));
        objc::register_method(c, "removeObserver:forKeyPath:context:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, void*, void*, void*) {}));
    }
    objc::register_method(g_cls_nswindow, "convertRectToScreen:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, NSRect r) -> NSRect { return r; }));
    objc::register_method(g_cls_nswindow, "convertRectFromScreen:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, NSRect r) -> NSRect { return r; }));
    objc::register_method(g_cls_nswindow, "mouseLocationOutsideOfEventStream", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> NSPoint {
        return current_mouse_location();
    }));
    objc::register_method(g_cls_nswindow, "attachedSheet", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> void* { return nullptr; }));
    objc::register_method(g_cls_nswindow, "setParentWindow:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, void*) {}));
    objc::register_method(g_cls_nswindow, "deepestScreen", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> void* { return nsscreen_mainScreen(nullptr, nullptr); }));
    objc::register_method(g_cls_nsview, "convertPoint:fromView:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, NSPoint p, void*) -> NSPoint { return p; }));
    objc::register_method(g_cls_nsview, "convertPoint:toView:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, NSPoint p, void*) -> NSPoint { return p; }));
    // A view's layer has the view's own coordinates. Control takes the cursor's place from -convertPointToLayer: of every
    // mouse event: until 0.3.97 the method was missing and the cursor of its menus was not where the mouse was.
    for (const char* sel : {"convertPointToLayer:", "convertPointFromLayer:", "convertSizeToLayer:", "convertSizeFromLayer:"}) {
        objc::register_method(g_cls_nsview, sel, reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, NSPoint p) -> NSPoint { return p; }));
    }
    for (const char* sel : {"convertRectToLayer:", "convertRectFromLayer:"}) {
        objc::register_method(g_cls_nsview, sel, reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, NSRect r) -> NSRect { return r; }));
    }
    for (objc::ObjcClass* c : {g_cls_nsview, g_cls_nswindow, g_cls_nsscreen}) {
        for (const char* sel : {"convertPointToBacking:", "convertSizeToBacking:"}) {
            objc::register_method(c, sel, reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, NSPoint p) -> NSPoint {
                const double s = g_display.scale_factor;
                return {p.x * s, p.y * s};
            }));
        }
        for (const char* sel : {"convertPointFromBacking:", "convertSizeFromBacking:"}) {
            objc::register_method(c, sel, reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, NSPoint p) -> NSPoint {
                const double s = g_display.scale_factor > 0.0f ? g_display.scale_factor : 1.0;
                return {p.x / s, p.y / s};
            }));
        }
    }
    objc::register_method(g_cls_nsview, "superview", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> void* { return nullptr; }));
    objc::register_method(g_cls_nsview, "hitTest:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* v, objc::SEL, NSPoint) -> void* { return v; }));
    objc::register_method(g_cls_nsview, "nextResponder", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* v, objc::SEL) -> void* {
        if (!v) return nullptr;
        if (void* n = explicit_next_responder(v)) return n;
        if (void* c = controller_of_view(v)) return c;
        std::lock_guard lock(AppKitState::mtx());
        void* w = AppKitState::views()[v].window;
        return w ? w : AppKitState::main_window();
    }));
    // -setNextResponder: (SDL2's Cocoa_WindowListener puts itself after the content view and the window: its
    // mouseDown: / mouseMoved: / ... are where SDL's mouse input comes from; SDLView implements only a few of them).
    objc::register_method(g_cls_nsview, "setNextResponder:", reinterpret_cast<objc::IMP>(&set_next_responder));
    objc::register_method(g_cls_nswindow, "setNextResponder:", reinterpret_cast<objc::IMP>(&set_next_responder));
    objc::register_method(g_cls_nswindow, "nextResponder", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* w, objc::SEL) -> void* {
        return w ? explicit_next_responder(w) : nullptr;
    }));
    g_cls_nscursor = objc::register_class("NSCursor", nsobj);
    g_cls_nsworkspace = objc::register_class("NSWorkspace", nsobj);
    g_cls_cametallayer = objc::register_class("CAMetalLayer", nsobj);

    // Additional ObjC classes from cyberpunk's 62 imports
    const char* extra_classes[] = {
        "NSAttributedString", "NSCharacterSet", "NSConstantIntegerNumber", "NSConstantDoubleNumber",
        "NSConstantFloatNumber", "NSDate",
        "NSHTTPURLResponse", "NSMutableURLRequest", "NSOperationQueue", "NSRunLoop",
        "NSThread", "NSTimer", "NSURLSession", "NSURLSessionConfiguration",
        "NSUUID", "NSValue", "NSBezierPath", "NSButton", "NSColor", "NSEvent",
        "NSFont", "NSImage", "NSMenu", "NSScrollView", "NSScroller", "NSTextView",
        "NSWindowController", "CAMetalDisplayLink",
        "GCController", "GCDualSenseGamepad", "GCDualShockGamepad",
        "CHHapticDynamicParameter", "CHHapticEngine", "CHHapticEvent",
        "CHHapticEventParameter", "CHHapticPattern",
        "AVAudioChannelLayout", "AVAudioEngine", "AVAudioEnvironmentNode",
        "AVAudioFormat", "AVAudioSourceNode", "MXMetricManager",
    };
    for (const char* cname : extra_classes) {
        objc::register_class(cname, nsobj);
    }
    // What the game asked for, given back; the mouse's events go to the view without it (the pointer never leaves the window).
    struct TrackingArea : objc::ObjcObject {
        NSRect rect;
        uint64_t options;
        void* owner;  // not retained, as on a Mac
        void* user_info;
    };
    objc::ObjcClass* tracking = objc::register_class("NSTrackingArea", nsobj, sizeof(TrackingArea));
    objc::register_method(tracking, "initWithRect:options:owner:userInfo:", reinterpret_cast<objc::IMP>(
        +[](TrackingArea* a, objc::SEL, NSRect r, uint64_t options, void* owner, void* info) -> void* {
            if (a) {
                a->rect = r;
                a->options = options;
                a->owner = owner;
                if (info) objc::retain_object(static_cast<objc::ObjcObject*>(info));
                a->user_info = info;
            }
            return a;
        }));
    objc::register_method(tracking, "rect", reinterpret_cast<objc::IMP>(+[](TrackingArea* a, objc::SEL) -> NSRect { return a ? a->rect : NSRect{}; }));
    objc::register_method(tracking, "options", reinterpret_cast<objc::IMP>(+[](TrackingArea* a, objc::SEL) -> uint64_t { return a ? a->options : 0; }));
    objc::register_method(tracking, "owner", reinterpret_cast<objc::IMP>(+[](TrackingArea* a, objc::SEL) -> void* { return a ? a->owner : nullptr; }));
    objc::register_method(tracking, "userInfo", reinterpret_cast<objc::IMP>(+[](TrackingArea* a, objc::SEL) -> void* { return a ? a->user_info : nullptr; }));
    // +[NSOperationQueue mainQueue] / currentQueue (from the UE4 module since 0.1.68: Control has no engine module and
    // its input.dylib asks for mainQueue in a static initializer, log 174258). Games pass the queue to
    // -addObserverForName:object:queue:usingBlock: and compare it; those blocks run where the notification is posted,
    // which for the window and controller notifications is the main thread. -addOperationWithBlock: runs the block
    // on the main queue (GCD).
    {
        static pthread_t s_main_thread = pthread_self();  // the thread that registers the frameworks runs the game's main()
        objc::ObjcClass* opq = objc::lookup_class("NSOperationQueue");
        objc::register_class_method(opq, "mainQueue", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL) -> void* {
            static objc::ObjcObject* const s_main = objc::alloc_object(c, sizeof(objc::ObjcObject));
            return s_main;
        }));
        objc::register_class_method(opq, "currentQueue", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL) -> void* {
            void* main_q = objc::mlr_objc_msgSend(c, objc::register_selector("mainQueue"));
            return pthread_equal(pthread_self(), s_main_thread) ? main_q : nullptr;
        }));
        // Only +mainQueue runs its operations on the main thread. A queue the game makes itself ([[NSOperationQueue
        // alloc] init]) runs them on threads of its own: Resident Evil Village starts its whole game (-[NativeInterface
        // entryOSX] at 0x10815e4b8, which calls the game's main) as an operation of a private queue (0x10815b18c). Up to
        // 0.2.50 that ran on the main queue, the main thread never came back to the run loop, and every block the game
        // queued on the main queue afterwards (the movie player's "playable" handler 0x10896e794) waited for ever.
        static void (*const run_op)(void*) = +[](void* b) {
            struct Lit { void* isa; int32_t flags; int32_t reserved; void (*invoke)(void*); void* desc; };
            static_cast<Lit*>(b)->invoke(b);
            darwin_Block_release(b);
        };
        // A private queue's operations in order, on at most `limit` threads (-setMaxConcurrentOperationCount:). Until
        // 0.3.8 the limit was ignored and every block got a thread at once: a queue of one, which a game uses to run
        // things one after another, ran them all together.
        static constexpr int64_t kDefaultOps = 64;  // NSOperationQueueDefaultMaxConcurrentOperationCount: GCD's thread limit
        struct OpQueue {
            std::mutex m;
            std::condition_variable idle;
            std::deque<void*> ops;
            int64_t limit = kDefaultOps, asked = -1, threads = 0;
        };
        static std::mutex s_queues_mtx;
        static std::unordered_map<const void*, std::shared_ptr<OpQueue>> s_queues;
        static std::shared_ptr<OpQueue> (*const queue_of)(void*) = +[](void* self) -> std::shared_ptr<OpQueue> {
            std::lock_guard lock(s_queues_mtx);
            auto& q = s_queues[self];
            if (!q) {
                q = std::make_shared<OpQueue>();
                objc::set_object_dtor(static_cast<objc::ObjcObject*>(self), +[](objc::ObjcObject* o) {
                    std::lock_guard l(s_queues_mtx);
                    s_queues.erase(o);  // running threads hold the state and finish what is queued, as on a Mac
                });
            }
            return q;
        };
        static void (*const run_queue)(void*) = +[](void* p) {
            std::unique_ptr<std::shared_ptr<OpQueue>> held(static_cast<std::shared_ptr<OpQueue>*>(p));
            OpQueue& q = **held;
            std::unique_lock lock(q.m);
            while (!q.ops.empty() && q.threads <= q.limit) {
                void* op = q.ops.front();
                q.ops.pop_front();
                lock.unlock();
                {
                    objc::AutoreleasePoolScope pool;
                    run_op(op);
                }
                lock.lock();
            }
            --q.threads;
            if (q.threads == 0 && q.ops.empty()) q.idle.notify_all();
        };
        objc::register_method(opq, "addOperationWithBlock:", reinterpret_cast<objc::IMP>(+[](void* self, objc::SEL, void* blk) {
            if (!blk) return;
            void* copy = darwin_Block_copy(blk);
            void* main_q = objc::mlr_objc_msgSend(objc::lookup_class("NSOperationQueue"), objc::register_selector("mainQueue"));
            if (self == main_q) {
                darwin_dispatch_async_f(darwin_dispatch_main_q, copy, run_op);
                return;
            }
            const std::shared_ptr<OpQueue> q = queue_of(self);
            {
                std::lock_guard lock(q->m);
                q->ops.push_back(copy);
                if (q->threads >= q->limit) return;  // one of the running ones takes it
                ++q->threads;
            }
            pthread_attr_t attr;
            pthread_attr_init(&attr);
            pthread_attr_setstacksize(&attr, 8u << 20);  // macOS gives such threads 512 KiB; a game's main may run here
            pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            pthread_t t;
            auto* arg = new std::shared_ptr<OpQueue>(q);
            const int rc = pthread_create(&t, &attr, +[](void* p) -> void* {
                pthread_setname_np(pthread_self(), "NSOperationQ");
                run_queue(p);
                return nullptr;
            }, arg);
            pthread_attr_destroy(&attr);
            static std::atomic<int> s_logged{0};
            if (s_logged.fetch_add(1, std::memory_order_relaxed) < 4) {
                MLR_LOGI(kTag, "NSOperationQueue %p (not the main queue): -addOperationWithBlock: runs the block on a "
                         "thread of its own (rc=%d), as on macOS", self, rc);
            }
            if (rc != 0) darwin_dispatch_async_f(darwin_dispatch_get_global_queue(0, 0), arg, run_queue);
        }));
        objc::register_method(opq, "setMaxConcurrentOperationCount:", reinterpret_cast<objc::IMP>(+[](void* self, objc::SEL, int64_t n) {
            const std::shared_ptr<OpQueue> q = queue_of(self);
            std::lock_guard lock(q->m);
            q->asked = n;
            q->limit = n < 0 ? kDefaultOps : std::max<int64_t>(n, 1);
        }));
        objc::register_method(opq, "maxConcurrentOperationCount", reinterpret_cast<objc::IMP>(+[](void* self, objc::SEL) -> int64_t {
            const std::shared_ptr<OpQueue> q = queue_of(self);
            std::lock_guard lock(q->m);
            return q->asked;
        }));
        objc::register_method(opq, "waitUntilAllOperationsAreFinished", reinterpret_cast<objc::IMP>(+[](void* self, objc::SEL) {
            const std::shared_ptr<OpQueue> q = queue_of(self);
            std::unique_lock lock(q->m);
            q->idle.wait(lock, [&] { return q->ops.empty() && q->threads == 0; });
        }));
    }
    // AVFoundation movie playback (0.2.49): AVURLAsset reads the file with the NDK's media extractor (frameworks/av_media),
    // AVPlayerItem owns an av::Playback (hardware decoder, clock, sound stream), AVPlayer drives it, and
    // AVPlayerItemVideoOutput hands its pictures out as NV12 CVPixelBuffers. Resident Evil Village's movie player
    // (disassembly 0x10896d4bc..0x108970b30): "playable" loads, the item's "status" observer is told ReadyToPlay, it reads
    // the duration, the presentation size, the video track's -nominalFrameRate and format description, plays, and each
    // frame asks -hasNewPixelBufferForItemTime: / -copyPixelBufferForItemTime:itemTimeForDisplay: while
    // -timeControlStatus is Playing, copies the two planes row by row (CVPixelBufferGetBaseAddressOfPlane /
    // GetBytesPerRowOfPlane, presentationSize bytes a row) and sleeps until -currentTime reaches its next frame; the end
    // comes as AVPlayerItemDidPlayToEndTimeNotification. A file no decoder here takes is still played, as a movie of a
    // tenth of a second with no pictures (logged), so the game goes on.
    // Unity's player (AVFoundationMediaLoader; disassembly of 2020.3's UnityPlayer 0xe70d00..0xe77c00, DREDGE's log of
    // 2026-12-10) asks for more: a clip inside a .resource file comes through -[AVURLAsset resourceLoader]'s delegate,
    // the item plays an AVMutableComposition made of the asset (its time scale is how Unity gets rates above 2), the
    // output is set up only after the player's "currentItem" was observed, the pictures are BGRA and become textures
    // through CVMetalTextureCache, and the sound passes an MTAudioProcessingTap of the item's audio mix.
    {
        struct CMTimeV {
            int64_t value;
            int32_t timescale;
            uint32_t flags;
            int64_t epoch;
        };
        struct CGSizeV {
            double w, h;
        };
        struct CMTimeRangeV {
            CMTimeV start, duration;
        };
        // The first calls of each method are logged: which step of a game's movie player is reached.
#define MLR_AV_TRACE(...)                                                                                         \
    do {                                                                                                          \
        static std::atomic<int> s_av_n{0};                                                                        \
        if (s_av_n.fetch_add(1, std::memory_order_relaxed) < 3) MLR_LOGI(kTag, "AVFoundation " __VA_ARGS__);     \
    } while (0)
        static auto cm_from_us = +[](int64_t us) -> CMTimeV { return CMTimeV{us * 9 / 100, 90000, 1 /* kCMTimeFlags_Valid */, 0}; };
        // CMTime arguments are passed by reference (a 24-byte struct): one pointer each.
        static auto us_from_cm = +[](const void* p) -> int64_t {
            const auto* t = static_cast<const CMTimeV*>(p);
            if (!t || !(t->flags & 1) || t->timescale <= 0) return 0;
            return static_cast<int64_t>(static_cast<__int128>(t->value) * 1000000 / t->timescale);
        };
        static auto run_block_async = +[](void* blk, bool main_queue, bool arg) {
            if (!blk) return;
            struct Call {
                void* blk;
                bool arg;
            };
            auto* c = new Call{darwin_Block_copy(blk), arg};
            darwin_dispatch_async_f(main_queue ? darwin_dispatch_main_q : darwin_dispatch_get_global_queue(0, 0), c, +[](void* p) {
                auto* call = static_cast<Call*>(p);
                struct Lit { void* isa; int32_t flags; int32_t reserved; void (*invoke)(void*, bool); void* desc; };
                static_cast<Lit*>(call->blk)->invoke(call->blk, call->arg);
                darwin_Block_release(call->blk);
                delete call;
            });
        };
        // +alloc gives zeroed memory: the C++ part of these objects is built in -init (or the class factory).
        // What an item can play: an asset or a composition of one.
        struct MediaObj : objc::ObjcObject {
            av::MediaLocation where;
            av::MediaInfo info;
            // Media seconds in one second of this object's time (a composition's -scaleTimeRange:toDuration:).
            std::shared_ptr<std::atomic<double>> scale = std::make_shared<std::atomic<double>>(1.0);
            std::mutex mu;                                     // the members below
            std::vector<std::weak_ptr<av::Playback>> playing;  // items made of it: a later change of the scale reaches them
            objc::ObjcObject* tracks[2] = {};  // AVAssetTrack: video, sound; made once (games compare the pointers)
            ~MediaObj() {
                for (objc::ObjcObject* t : tracks) {
                    if (t) objc::release_object(t);
                }
            }
        };
        struct AssetObj : MediaObj {
            objc::ObjcObject* url = nullptr;
            objc::ObjcObject* loader = nullptr;  // AVAssetResourceLoader
            std::mutex load_mu;                  // one load at a time
            std::atomic<bool> loaded{false};
            const std::shared_ptr<std::atomic<bool>> cancelled = std::make_shared<std::atomic<bool>>(false);
            ~AssetObj() {
                cancelled->store(true);
                if (loader) objc::release_object(loader);
                if (url) objc::release_object(url);
            }
        };
        struct CompositionObj : MediaObj {
            objc::ObjcObject* source = nullptr;  // the asset it was made of (its resource loader is still read from)
            ~CompositionObj() {
                if (source) objc::release_object(source);
            }
        };
        struct ItemObj : objc::ObjcObject {
            objc::ObjcObject* asset = nullptr;
            std::shared_ptr<av::Playback> pb;
            objc::ObjcObject* tracks[2] = {};  // AVPlayerItemTrack: video, sound
            objc::ObjcObject* mix = nullptr;   // AVAudioMix
        };
        struct PlayerObj : objc::ObjcObject {
            objc::ObjcObject* item = nullptr;
            int64_t at_end = 1;  // AVPlayerActionAtItemEndPause
        };
        struct OutputObj : objc::ObjcObject {
            std::shared_ptr<av::Playback> pb;
            uint32_t format = av::kPixelFormatNv12;
        };
        struct TrackObj : objc::ObjcObject {
            av::MediaInfo info;
            bool video = true;
            std::shared_ptr<std::atomic<double>> scale;
            objc::ObjcObject* format = nullptr;  // CMFormatDescription, lives as long as the track
            ~TrackObj() {
                if (format) objc::release_object(format);
            }
        };
        struct ItemTrackObj : objc::ObjcObject {
            objc::ObjcObject* track = nullptr;
            std::weak_ptr<av::Playback> pb;
            bool video = true;
            bool enabled = true;
            ~ItemTrackObj() {
                if (track) objc::release_object(track);
            }
        };
        struct MixParamsObj : objc::ObjcObject {
            objc::ObjcObject* track = nullptr;
            objc::ObjcObject* tap = nullptr;
            float volume = 1.0f;
            ~MixParamsObj() {
                for (objc::ObjcObject* o : {track, tap}) {
                    if (o) objc::release_object(o);
                }
            }
        };
        struct MixObj : objc::ObjcObject {
            objc::ObjcObject* params = nullptr;  // NSArray of AVAudioMixInputParameters
            ~MixObj() {
                if (params) objc::release_object(params);
            }
        };
        // Item time <-> media time.
        static auto to_item = +[](int64_t media_us, double scale) -> int64_t {
            return scale == 1.0 ? media_us : static_cast<int64_t>(std::llround(static_cast<double>(media_us) / scale));
        };
        static auto to_media = +[](int64_t item_us, double scale) -> int64_t {
            return scale == 1.0 ? item_us : static_cast<int64_t>(std::llround(static_cast<double>(item_us) * scale));
        };
        // Items alive (the end of a movie reaches its item on the main queue only while it lives).
        static std::mutex s_items_mu;
        static std::unordered_set<ItemObj*> s_items;
        objc::ObjcClass* asset_cls = objc::register_class("AVURLAsset", nsobj, sizeof(AssetObj));
        objc::register_class("AVAsset", nsobj);
        objc::ObjcClass* track_cls = objc::register_class("AVAssetTrack", nsobj, sizeof(TrackObj));
        objc::ObjcClass* item_cls = objc::register_class("AVPlayerItem", nsobj, sizeof(ItemObj));
        objc::ObjcClass* player_cls = objc::register_class("AVPlayer", nsobj, sizeof(PlayerObj));
        objc::ObjcClass* output_cls = objc::register_class("AVPlayerItemVideoOutput", nsobj, sizeof(OutputObj));
        objc::ObjcClass* comp_cls = objc::register_class("AVMutableComposition", nsobj, sizeof(CompositionObj));
        objc::ObjcClass* item_track_cls = objc::register_class("AVPlayerItemTrack", nsobj, sizeof(ItemTrackObj));
        objc::ObjcClass* mix_cls = objc::register_class("AVMutableAudioMix", nsobj, sizeof(MixObj));
        objc::ObjcClass* mix_params_cls = objc::register_class("AVMutableAudioMixInputParameters", nsobj, sizeof(MixParamsObj));
        av::register_pixel_buffer_class(nsobj);
        av::register_av_object_classes(nsobj);
        static auto media_of = +[](objc::ObjcObject* o) -> MediaObj* {
            const objc::ObjcClass* c = o ? o->isa : nullptr;
            if (!c) return nullptr;
            if (c == objc::lookup_class("AVURLAsset")) return static_cast<AssetObj*>(o);
            if (c == objc::lookup_class("AVMutableComposition")) return static_cast<CompositionObj*>(o);
            return nullptr;
        };

        // Reads what the movie holds (once). An asset read through a delegate gets here from its load thread, or from the
        // first method that needs an answer.
        static auto ensure_loaded = +[](MediaObj* m) {
            if (!m || m->isa != objc::lookup_class("AVURLAsset")) return;
            auto* a = static_cast<AssetObj*>(m);
            if (a->loaded.load(std::memory_order_acquire)) return;
            std::lock_guard<std::mutex> lk(a->load_mu);
            if (a->loaded.load(std::memory_order_acquire)) return;
            a->info = av::probe(a->where, a->cancelled);
            if (a->info.ok) {
                MLR_LOGI(kTag, "AVURLAsset '%s': %dx%d %.2f fps, %.2f s, %s%s", a->where.path.c_str(), a->info.width, a->info.height,
                         a->info.fps, a->info.duration_us / 1e6, a->info.video_mime.c_str(),
                         a->info.has_audio ? (", sound " + a->info.audio_mime).c_str() : ", no sound");
            } else {
                MLR_LOGE(kTag, "AVURLAsset '%s': not playable here (%s): played as a tenth of a second with no pictures",
                         a->where.path.c_str(), a->info.error.c_str());
                a->info.width = a->info.height = 16;
                a->info.fps = 30.0f;
                a->info.duration_us = 100000;
                a->info.video_fourcc = 0;
                a->info.has_audio = false;
            }
            a->loaded.store(true, std::memory_order_release);
        };
        static auto asset_init = +[](objc::ObjcObject* self, void* url) -> void* {
            if (!self) return nullptr;
            objc::ObjcClass* isa = self->isa;
            auto* a = new (self) AssetObj();
            a->isa = isa;
            objc::set_object_dtor(a, +[](objc::ObjcObject* o) { static_cast<AssetObj*>(o)->~AssetObj(); });
            if (url) {
                a->url = static_cast<objc::ObjcObject*>(url);
                objc::retain_object(a->url);
            }
            std::string s = url ? cf_string_utf8(objc::mlr_objc_msgSend(url, objc::register_selector("absoluteString"))) : std::string();
            if (s.rfind("file://", 0) == 0) s = s.substr(7);
            a->loader = av::make_resource_loader(a->url);
            if (s.find("://") != std::string::npos) {
                // Not a file: read through the delegate, which the game sets after -init. Loaded when first asked for.
                a->where.path = s;
                a->where.bytes = av::resource_loader_bytes(a->loader);
                MLR_LOGI(kTag, "AVURLAsset '%s': read through its resource loader", s.c_str());
                return a;
            }
            std::string path;
            for (size_t i = 0; i < s.size(); ++i) {
                if (s[i] == '%' && i + 2 < s.size() && std::isxdigit(uint8_t(s[i + 1])) && std::isxdigit(uint8_t(s[i + 2]))) {
                    path += static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16));
                    i += 2;
                } else {
                    path += s[i];
                }
            }
            a->where.path = darwin::remap_darwin_path(path.c_str());
            ensure_loaded(a);
            return a;
        };
        objc::register_class_method(asset_cls, "URLAssetWithURL:options:", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL, void* url, void*) -> void* {
            return objc::autorelease_object(static_cast<objc::ObjcObject*>(asset_init(objc::alloc_object(c, sizeof(AssetObj)), url)));
        }));
        objc::register_class_method(asset_cls, "assetWithURL:", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL, void* url) -> void* {
            return objc::autorelease_object(static_cast<objc::ObjcObject*>(asset_init(objc::alloc_object(c, sizeof(AssetObj)), url)));
        }));
        objc::register_method(asset_cls, "initWithURL:options:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, void* url, void*) -> void* {
            return asset_init(self, url);
        }));
        objc::register_method(asset_cls, "URL", reinterpret_cast<objc::IMP>(+[](AssetObj* a, objc::SEL) -> void* { return a->url; }));
        objc::register_method(asset_cls, "resourceLoader", reinterpret_cast<objc::IMP>(+[](AssetObj* a, objc::SEL) -> void* { return a->loader; }));
        objc::register_method(asset_cls, "loadValuesAsynchronouslyForKeys:completionHandler:", reinterpret_cast<objc::IMP>(+[](AssetObj* a, objc::SEL, void*, void* blk) {
            MLR_AV_TRACE("-[AVURLAsset loadValuesAsynchronouslyForKeys:completionHandler:] (handler %s)", blk ? "queued" : "none");
            // A global queue (AVFoundation's handler runs on an arbitrary one; the main thread may be the one waiting).
            if (a->loaded.load(std::memory_order_acquire)) return run_block_async(blk, false, false);
            // A thread of its own: the load waits for the delegate, which answers on a queue.
            objc::retain_object(a);
            void* copy = blk ? darwin_Block_copy(blk) : nullptr;
            std::thread([a, copy] {
                pthread_setname_np(pthread_self(), "mlr-movie-load");
                ensure_loaded(a);
                run_block_async(copy, false, false);
                if (copy) darwin_Block_release(copy);
                objc::release_object(a);
            }).detach();
        }));
        objc::register_method(asset_cls, "statusOfValueForKey:error:", reinterpret_cast<objc::IMP>(+[](AssetObj* a, objc::SEL, void* key, void** err) -> int64_t {
            // AVKeyValueStatus: 0 unknown (not loaded yet), 2 loaded, 4 cancelled.
            const int64_t st = !a->loaded.load(std::memory_order_acquire) ? 0 : a->cancelled->load() ? 4 : 2;
            MLR_AV_TRACE("-[AVURLAsset statusOfValueForKey:'%s'] -> %d", key ? cf_string_utf8(key).c_str() : "", static_cast<int>(st));
            if (err) *err = nullptr;
            return st;
        }));
        for (const char* sel : {"isPlayable", "isReadable"}) {
            objc::register_method(asset_cls, sel, reinterpret_cast<objc::IMP>(+[](void*, objc::SEL) -> bool { return true; }));
        }
        for (const char* sel : {"isExportable", "hasProtectedContent", "isComposable"}) {
            objc::register_method(asset_cls, sel, reinterpret_cast<objc::IMP>(+[](void*, objc::SEL) -> bool { return false; }));
        }
        objc::register_method(asset_cls, "cancelLoading", reinterpret_cast<objc::IMP>(+[](AssetObj* a, objc::SEL) {
            if (!a->loaded.load(std::memory_order_acquire)) a->cancelled->store(true);
        }));
        for (objc::ObjcClass* c : {asset_cls, comp_cls}) {
            objc::register_method(c, "duration", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL) -> CMTimeV {
                MLR_AV_TRACE("-[%s duration]", self->isa->name);
                MediaObj* m = media_of(self);
                ensure_loaded(m);
                return cm_from_us(m ? to_item(m->info.duration_us, m->scale->load()) : 0);
            }));
        }
        static auto tracks_of = +[](objc::ObjcObject* self, void* media_type) -> void* {
            objc::ObjcClass* ma = objc::lookup_class("NSMutableArray");
            void* arr = ma ? objc::mlr_objc_msgSend(ma, objc::register_selector("array")) : nullptr;
            const std::string type = media_type ? cf_string_utf8(media_type) : std::string();
            objc::ObjcClass* tc = objc::lookup_class("AVAssetTrack");
            MediaObj* a = media_of(self);
            if (!a || !arr || !tc) return arr;
            ensure_loaded(a);
            if (a->info.duration_us <= 0) return arr;  // a composition nothing was put into yet
            std::lock_guard<std::mutex> lk(a->mu);
            for (bool video : {true, false}) {
                if (!video && !a->info.has_audio) continue;
                if (!type.empty() && type != (video ? "vide" : "soun")) continue;
                objc::ObjcObject*& slot = a->tracks[video ? 0 : 1];
                if (!slot) {
                    auto* t = objc::make_object<TrackObj>(tc);
                    t->info = a->info;
                    t->video = video;
                    t->scale = a->scale;
                    if (!video || a->info.video_fourcc != 0) {
                        t->format = static_cast<objc::ObjcObject*>(av::make_format_description(a->info, video));
                    }
                    slot = t;
                }
                objc::mlr_objc_msgSend(arr, objc::register_selector("addObject:"), slot);
            }
            return arr;
        };
        for (objc::ObjcClass* c : {asset_cls, comp_cls}) {
            objc::register_method(c, "tracksWithMediaType:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* a, objc::SEL, void* type) -> void* {
                MLR_AV_TRACE("-[%s tracksWithMediaType:'%s']", a->isa->name, type ? cf_string_utf8(type).c_str() : "(nil)");
                return tracks_of(a, type);
            }));
            objc::register_method(c, "tracks", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* a, objc::SEL) -> void* { return tracks_of(a, nullptr); }));
        }

        // AVMutableComposition of one whole movie, which may then be stretched or squeezed as a whole.
        static auto comp_init = +[](objc::ObjcObject* self) -> void* {
            if (!self) return nullptr;
            objc::ObjcClass* isa = self->isa;
            auto* c = new (self) CompositionObj();
            c->isa = isa;
            objc::set_object_dtor(c, +[](objc::ObjcObject* o) { static_cast<CompositionObj*>(o)->~CompositionObj(); });
            return c;
        };
        objc::register_method(comp_cls, "init", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL) -> void* { return comp_init(self); }));
        objc::register_class_method(comp_cls, "composition", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL) -> void* {
            return objc::autorelease_object(static_cast<objc::ObjcObject*>(comp_init(objc::alloc_object(c, sizeof(CompositionObj)))));
        }));
        objc::register_method(comp_cls, "insertTimeRange:ofAsset:atTime:error:",
            reinterpret_cast<objc::IMP>(+[](CompositionObj* c, objc::SEL, const CMTimeRangeV* range, objc::ObjcObject* asset, const CMTimeV* at, void** err) -> bool {
                if (err) *err = nullptr;
                MediaObj* m = media_of(asset);
                ensure_loaded(m);
                const int64_t start = range ? us_from_cm(&range->start) : 0, len = range ? us_from_cm(&range->duration) : 0;
                const bool whole = m && start == 0 && len >= m->info.duration_us - 1000;
                if (!whole || c->source || us_from_cm(at) != 0) {
                    MLR_LOGE(kTag, "AVMutableComposition insertTimeRange:%.3f s + %.3f s ofAsset:%s atTime:%.3f s: only one whole movie "
                             "at the beginning is supported: refused", start / 1e6, len / 1e6, asset ? asset->isa->name : "nil", us_from_cm(at) / 1e6);
                    return false;
                }
                objc::retain_object(asset);
                c->source = asset;
                c->where = m->where;
                c->info = m->info;
                c->scale->store(m->scale->load());
                MLR_AV_TRACE("-[AVMutableComposition insertTimeRange:ofAsset:atTime:error:] (%.3f s)", len / 1e6);
                return true;
            }));
        objc::register_method(comp_cls, "scaleTimeRange:toDuration:", reinterpret_cast<objc::IMP>(+[](CompositionObj* c, objc::SEL, const CMTimeRangeV* range, const CMTimeV* to) {
            const int64_t start = range ? us_from_cm(&range->start) : 0, len = range ? us_from_cm(&range->duration) : 0;
            const int64_t now = to_item(c->info.duration_us, c->scale->load()), want = us_from_cm(to);
            if (start != 0 || std::llabs(len - now) > std::max<int64_t>(10000, now / 100) || want <= 0 || now <= 0) {
                MLR_LOGE(kTag, "AVMutableComposition scaleTimeRange:%.3f s + %.3f s toDuration:%.3f s: only the whole movie (%.3f s) "
                         "can be scaled: left as it is", start / 1e6, len / 1e6, want / 1e6, now / 1e6);
                return;
            }
            double scale = static_cast<double>(c->info.duration_us) / static_cast<double>(want);
            if (scale > 0.5 && std::fabs(scale - std::round(scale)) < 1e-4) scale = std::round(scale);  // microseconds were rounded
            c->scale->store(scale);
            MLR_LOGI(kTag, "AVMutableComposition: %.3f s of movie in %.3f s", c->info.duration_us / 1e6, want / 1e6);
            std::lock_guard<std::mutex> lk(c->mu);
            for (const auto& w : c->playing) {
                if (const auto pb = w.lock()) pb->set_time_scale(scale);
            }
        }));
        for (const char* sel : {"isPlayable", "isReadable", "isComposable"}) {
            objc::register_method(comp_cls, sel, reinterpret_cast<objc::IMP>(+[](CompositionObj* c, objc::SEL) -> bool { return c->source != nullptr; }));
        }
        objc::register_method(track_cls, "nominalFrameRate", reinterpret_cast<objc::IMP>(+[](TrackObj* t, objc::SEL) -> float {
            return t && t->video ? t->info.fps : 0.0f;
        }));
        objc::register_method(track_cls, "formatDescriptions", reinterpret_cast<objc::IMP>(+[](TrackObj* t, objc::SEL) -> void* {
            MLR_AV_TRACE("-[AVAssetTrack formatDescriptions]");
            objc::ObjcClass* ma = objc::lookup_class("NSMutableArray");
            void* arr = ma ? objc::mlr_objc_msgSend(ma, objc::register_selector("array")) : nullptr;
            if (arr && t && t->format) objc::mlr_objc_msgSend(arr, objc::register_selector("addObject:"), t->format);
            return arr;
        }));
        objc::register_method(track_cls, "naturalSize", reinterpret_cast<objc::IMP>(+[](TrackObj* t, objc::SEL) -> CGSizeV {
            return t && t->video ? CGSizeV{double(t->info.width), double(t->info.height)} : CGSizeV{0.0, 0.0};
        }));
        objc::register_method(track_cls, "timeRange", reinterpret_cast<objc::IMP>(+[](TrackObj* t, objc::SEL) -> CMTimeRangeV {
            return CMTimeRangeV{cm_from_us(0), cm_from_us(t ? to_item(t->info.duration_us, t->scale->load()) : 0)};
        }));
        // The time scale cm_from_us answers in (the extractor does not tell the file's own).
        objc::register_method(track_cls, "naturalTimeScale", reinterpret_cast<objc::IMP>(+[](void*, objc::SEL) -> int32_t { return 90000; }));
        objc::register_method(track_cls, "estimatedDataRate", reinterpret_cast<objc::IMP>(+[](TrackObj* t, objc::SEL) -> float {
            return t->video ? t->info.video_bit_rate : t->info.audio_bit_rate;
        }));
        objc::register_method(track_cls, "languageCode", reinterpret_cast<objc::IMP>(+[](TrackObj* t, objc::SEL) -> void* {
            return cf_make_string(t->video || t->info.audio_language.empty() ? std::string("und") : t->info.audio_language);
        }));
        objc::register_method(track_cls, "isEnabled", reinterpret_cast<objc::IMP>(+[](void*, objc::SEL) -> bool { return true; }));
        objc::register_method(track_cls, "isPlayable", reinterpret_cast<objc::IMP>(+[](void*, objc::SEL) -> bool { return true; }));
        objc::register_method(track_cls, "mediaType", reinterpret_cast<objc::IMP>(+[](TrackObj* t, objc::SEL) -> void* {
            return cf_make_string(t && !t->video ? "soun" : "vide");
        }));

        // Key-value observing. "status" (items and players): the observer is told once, on the main queue a moment later
        // (after the asset's load handler, which the game queues there from the global queue), that it is ReadyToPlay.
        // "currentItem" (players): told at every change, on the thread that makes it, and at once if the observer asked
        // for the initial value. Observers are not retained, as in Foundation: they remove themselves.
        struct KvoEntry {
            objc::ObjcObject* target;
            objc::ObjcObject* observer;
            std::string key;
            uint64_t options;  // 1 new, 2 old, 4 initial
            void* context;
            uint64_t id;
        };
        static std::mutex s_kvo_mu;
        static std::vector<KvoEntry> s_kvo;
        static uint64_t s_kvo_next = 0;
        static auto kvo_send = +[](const KvoEntry& e, void* value) {
            MLR_AV_TRACE("observeValueForKeyPath:\"%s\" sent (%s)", e.key.c_str(), value ? objc_class_name(value) : "nil");
            void* change = objc::mlr_objc_msgSend(objc::lookup_class("NSMutableDictionary"), objc::register_selector("dictionary"));
            if (change) {
                objc::mlr_objc_msgSend(change, objc::register_selector("setObject:forKey:"), new_number(1, 1.0, false), cf_make_string("kind"));
                if (e.options & 1) {
                    if (!value) value = objc::mlr_objc_msgSend(objc::lookup_class("NSNull"), objc::register_selector("null"));
                    objc::mlr_objc_msgSend(change, objc::register_selector("setObject:forKey:"), value, cf_make_string("new"));
                }
            }
            objc::mlr_objc_msgSend(e.observer, objc::register_selector("observeValueForKeyPath:ofObject:change:context:"),
                                   cf_make_string(e.key), e.target, change, e.context);
        };
        // Sends `key` to the observers of `target` there are now (each retained while it is told).
        static auto kvo_changed = +[](objc::ObjcObject* target, const char* key, void* value) {
            std::vector<KvoEntry> to;
            {
                std::lock_guard<std::mutex> lk(s_kvo_mu);
                for (const KvoEntry& e : s_kvo) {
                    if (e.target != target || e.key != key) continue;
                    objc::retain_object(e.observer);
                    to.push_back(e);
                }
            }
            for (const KvoEntry& e : to) {
                kvo_send(e, value);
                objc::release_object(e.observer);
            }
        };
        static auto kvo_forget = +[](objc::ObjcObject* target) {
            std::lock_guard<std::mutex> lk(s_kvo_mu);
            s_kvo.erase(std::remove_if(s_kvo.begin(), s_kvo.end(), [target](const KvoEntry& e) { return e.target == target; }), s_kvo.end());
        };
        static auto add_observer = +[](objc::ObjcObject* self, objc::SEL, objc::ObjcObject* observer, void* key, uint64_t options, void* ctx) {
            const std::string k = cf_string_utf8(key);
            const bool item_key = k == "currentItem" && self && self->isa == objc::lookup_class("AVPlayer");
            if (!observer || (k != "status" && !item_key)) {
                MLR_LOGW(kTag, "%s addObserver for \"%s\": key not observed here", self && self->isa ? self->isa->name : "?", k.c_str());
                return;
            }
            KvoEntry e{self, observer, k, options, ctx, 0};
            {
                std::lock_guard<std::mutex> lk(s_kvo_mu);
                e.id = ++s_kvo_next;
                s_kvo.push_back(e);
            }
            if (item_key) {
                MLR_LOGI(kTag, "AVPlayer addObserver for \"currentItem\"");
                if (options & 4) kvo_send(e, static_cast<PlayerObj*>(self)->item);
                return;
            }
            MLR_LOGI(kTag, "%s addObserver for \"status\": told once, a moment later, that it is ReadyToPlay",
                     self && self->isa ? self->isa->name : "?");
            objc::retain_object(self);
            auto* note = new KvoEntry(e);
            std::thread([note] {
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
                darwin_dispatch_async_f(darwin_dispatch_main_q, note, +[](void* p) {
                    const std::unique_ptr<KvoEntry> n(static_cast<KvoEntry*>(p));
                    bool there = false;
                    {
                        std::lock_guard<std::mutex> lk(s_kvo_mu);
                        for (const KvoEntry& x : s_kvo) there = there || x.id == n->id;
                        if (there) objc::retain_object(n->observer);
                    }
                    if (there) {  // not removed in the meantime
                        kvo_send(*n, new_number(1, 1.0, false));
                        objc::release_object(n->observer);
                    }
                    objc::release_object(n->target);
                });
            }).detach();
        };
        static auto remove_observer = +[](objc::ObjcObject* self, objc::ObjcObject* observer, void* key) {
            const std::string k = cf_string_utf8(key);
            std::lock_guard<std::mutex> lk(s_kvo_mu);
            for (auto it = s_kvo.begin(); it != s_kvo.end(); ++it) {
                if (it->target != self || it->observer != observer || it->key != k) continue;
                s_kvo.erase(it);
                return;
            }
        };

        static auto item_init = +[](objc::ObjcObject* self, objc::ObjcObject* asset) -> void* {
            if (!self) return nullptr;
            objc::ObjcClass* isa = self->isa;
            auto* it = new (self) ItemObj();
            it->isa = isa;
            objc::set_object_dtor(it, +[](objc::ObjcObject* o) {
                auto* item = static_cast<ItemObj*>(o);
                {
                    std::lock_guard<std::mutex> lk(s_items_mu);
                    s_items.erase(item);
                }
                kvo_forget(item);
                if (item->pb) item->pb->shutdown();
                for (objc::ObjcObject* held : {item->tracks[0], item->tracks[1], item->mix, item->asset}) {
                    if (held) objc::release_object(held);
                }
                item->~ItemObj();
            });
            MediaObj* m = media_of(asset);
            ensure_loaded(m);
            if (asset) {
                objc::retain_object(asset);
                it->asset = asset;
            }
            if (m && m->info.duration_us > 0) {
                it->pb = std::make_shared<av::Playback>(m->where, m->info);
                it->pb->set_time_scale(m->scale->load());
                std::lock_guard<std::mutex> lk(m->mu);
                m->playing.erase(std::remove_if(m->playing.begin(), m->playing.end(), [](const auto& w) { return w.expired(); }), m->playing.end());
                m->playing.push_back(it->pb);
            } else {
                av::MediaInfo none;
                none.width = none.height = 16;
                none.fps = 30.0f;
                none.duration_us = 100000;
                MLR_LOGE(kTag, "AVPlayerItem without a movie (asset %s): a tenth of a second with no pictures", asset ? asset->isa->name : "nil");
                it->pb = std::make_shared<av::Playback>(av::MediaLocation{}, none);
            }
            {
                std::lock_guard<std::mutex> lk(s_items_mu);
                s_items.insert(it);
            }
            it->pb->set_end_callback([it] {
                // On the main queue (where AVFoundation's notification reaches a game that registered on the main thread).
                darwin_dispatch_async_f(darwin_dispatch_main_q, it, +[](void* p) {
                    auto* item = static_cast<ItemObj*>(p);
                    {
                        // Retained under the lock and only while alive: the dtor (last release) removes the item
                        // under this lock before its memory goes. Until 2026-12-09 it was retained after the unlock,
                        // so a release in between freed it under this callback.
                        std::lock_guard<std::mutex> lk(s_items_mu);
                        if (!s_items.count(item) || !objc::try_retain_object(item)) return;
                    }
                    auto* n = make_notification(cf_make_string("AVPlayerItemDidPlayToEndTimeNotification"), item, nullptr);
                    const size_t observers = post_new_notification(n);
                    MLR_LOGI(kTag, "AVPlayerItem: played to the end (AVPlayerItemDidPlayToEndTimeNotification to %zu observer(s))", observers);
                    objc::release_object(item);
                });
            });
            return it;
        };
        static auto player_init = +[](objc::ObjcObject* self, objc::ObjcObject* item) -> void* {
            if (!self) return nullptr;
            auto* p = static_cast<PlayerObj*>(self);
            if (item) objc::retain_object(item);
            p->item = item;
            p->at_end = 1;
            objc::set_object_dtor(p, +[](objc::ObjcObject* o) {
                auto* pl = static_cast<PlayerObj*>(o);
                kvo_forget(pl);
                if (pl->item) objc::release_object(pl->item);
            });
            return p;
        };
        static auto item_pb = +[](objc::ObjcObject* o) -> av::Playback* {
            if (!o) return nullptr;
            if (o->isa == objc::lookup_class("AVPlayer")) o = static_cast<PlayerObj*>(o)->item;
            return o && o->isa == objc::lookup_class("AVPlayerItem") ? static_cast<ItemObj*>(o)->pb.get() : nullptr;
        };
        objc::register_class_method(item_cls, "playerItemWithAsset:", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL, objc::ObjcObject* a) -> void* {
            return objc::autorelease_object(static_cast<objc::ObjcObject*>(item_init(objc::alloc_object(c, sizeof(ItemObj)), a)));
        }));
        objc::register_method(item_cls, "initWithAsset:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, objc::ObjcObject* a) -> void* {
            return item_init(self, a);
        }));
        static auto item_with_url = +[](objc::ObjcObject* self, void* url) -> void* {
            objc::ObjcClass* ac = objc::lookup_class("AVURLAsset");
            auto* a = static_cast<objc::ObjcObject*>(asset_init(objc::alloc_object(ac, sizeof(AssetObj)), url));
            void* it = item_init(self, a);
            objc::release_object(a);
            return it;
        };
        objc::register_class_method(item_cls, "playerItemWithURL:", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL, void* url) -> void* {
            return objc::autorelease_object(static_cast<objc::ObjcObject*>(item_with_url(objc::alloc_object(c, sizeof(ItemObj)), url)));
        }));
        objc::register_method(item_cls, "initWithURL:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, void* url) -> void* {
            return item_with_url(self, url);
        }));
        objc::register_class_method(player_cls, "playerWithPlayerItem:", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL, objc::ObjcObject* item) -> void* {
            return objc::autorelease_object(static_cast<objc::ObjcObject*>(player_init(objc::alloc_object(c, sizeof(PlayerObj)), item)));
        }));
        objc::register_method(player_cls, "initWithPlayerItem:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, objc::ObjcObject* item) -> void* {
            return player_init(self, item);
        }));
        objc::register_method(player_cls, "init", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL) -> void* { return player_init(self, nullptr); }));
        objc::register_method(player_cls, "replaceCurrentItemWithPlayerItem:", reinterpret_cast<objc::IMP>(+[](PlayerObj* p, objc::SEL, objc::ObjcObject* item) {
            if (!p || p->item == item) return;
            if (av::Playback* old = item_pb(p)) old->pause();
            if (item) objc::retain_object(item);
            objc::ObjcObject* const old_item = p->item;
            p->item = item;
            if (av::Playback* pb = item_pb(p)) pb->set_keep_rate_at_end(p->at_end == 2);
            kvo_changed(p, "currentItem", item);
            if (old_item) objc::release_object(old_item);
        }));
        for (objc::ObjcClass* c : {item_cls, player_cls}) {
            objc::register_method(c, "status", reinterpret_cast<objc::IMP>(+[](void*, objc::SEL) -> int64_t { return 1; }));  // ReadyToPlay
            objc::register_method(c, "error", reinterpret_cast<objc::IMP>(+[](void*, objc::SEL) -> void* { return nullptr; }));
            objc::register_method(c, "addObserver:forKeyPath:options:context:", reinterpret_cast<objc::IMP>(add_observer));
            objc::register_method(c, "removeObserver:forKeyPath:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, objc::ObjcObject* o, void* key) {
                remove_observer(self, o, key);
            }));
            objc::register_method(c, "removeObserver:forKeyPath:context:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, objc::ObjcObject* o, void* key, void*) {
                remove_observer(self, o, key);
            }));
            objc::register_method(c, "currentTime", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL) -> CMTimeV {
                av::Playback* pb = item_pb(self);
                return cm_from_us(pb ? to_item(pb->time_us(), pb->time_scale()) : 0);
            }));
            objc::register_method(c, "seekToTime:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, const void* t) {
                if (av::Playback* pb = item_pb(self)) pb->seek(to_media(us_from_cm(t), pb->time_scale()));
            }));
            objc::register_method(c, "seekToTime:completionHandler:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, const void* t, void* blk) {
                if (av::Playback* pb = item_pb(self)) pb->seek(to_media(us_from_cm(t), pb->time_scale()));
                run_block_async(blk, true, true);
            }));
            objc::register_method(c, "seekToTime:toleranceBefore:toleranceAfter:completionHandler:",
                reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, const void* t, const void*, const void*, void* blk) {
                    if (av::Playback* pb = item_pb(self)) pb->seek(to_media(us_from_cm(t), pb->time_scale()));
                    run_block_async(blk, true, true);
                }));
            objc::register_method(c, "seekToTime:toleranceBefore:toleranceAfter:",
                reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, const void* t, const void*, const void*) {
                    if (av::Playback* pb = item_pb(self)) pb->seek(to_media(us_from_cm(t), pb->time_scale()));
                }));
        }
        objc::register_method(item_cls, "asset", reinterpret_cast<objc::IMP>(+[](ItemObj* it, objc::SEL) -> void* { return it ? it->asset : nullptr; }));
        objc::register_method(item_cls, "duration", reinterpret_cast<objc::IMP>(+[](ItemObj* it, objc::SEL) -> CMTimeV {
            return cm_from_us(it && it->pb ? to_item(it->pb->info().duration_us, it->pb->time_scale()) : 0);
        }));
        objc::register_method(item_cls, "tracks", reinterpret_cast<objc::IMP>(+[](ItemObj* it, objc::SEL) -> void* {
            void* arr = objc::mlr_objc_msgSend(objc::lookup_class("NSMutableArray"), objc::register_selector("array"));
            MediaObj* m = media_of(it->asset);
            if (!m || !arr) return arr;
            tracks_of(it->asset, nullptr);  // makes the asset's tracks
            std::lock_guard<std::mutex> lk(m->mu);
            for (int i = 0; i < 2; ++i) {
                if (!m->tracks[i]) continue;
                if (!it->tracks[i]) {
                    auto* t = objc::make_object<ItemTrackObj>(objc::lookup_class("AVPlayerItemTrack"));
                    objc::retain_object(m->tracks[i]);
                    t->track = m->tracks[i];
                    t->pb = it->pb;
                    t->video = i == 0;
                    it->tracks[i] = t;
                }
                objc::mlr_objc_msgSend(arr, objc::register_selector("addObject:"), it->tracks[i]);
            }
            return arr;
        }));
        objc::register_method(item_track_cls, "assetTrack", reinterpret_cast<objc::IMP>(+[](ItemTrackObj* t, objc::SEL) -> void* { return t->track; }));
        objc::register_method(item_track_cls, "isEnabled", reinterpret_cast<objc::IMP>(+[](ItemTrackObj* t, objc::SEL) -> bool { return t->enabled; }));
        objc::register_method(item_track_cls, "setEnabled:", reinterpret_cast<objc::IMP>(+[](ItemTrackObj* t, objc::SEL, bool on) {
            t->enabled = on;
            if (t->video) return;  // pictures nobody asks for cost nothing but their decoding
            if (const auto pb = t->pb.lock()) pb->set_audio_enabled(on);
        }));
        // The sound keeps step with the rate by resampling (AVAudioTimePitchAlgorithmVarispeed), whichever is asked for.
        objc::register_method(item_cls, "setAudioTimePitchAlgorithm:", reinterpret_cast<objc::IMP>(+[](void*, objc::SEL, void*) {}));
        for (const char* sel : {"canStepForward", "canStepBackward"}) {
            objc::register_method(item_cls, sel, reinterpret_cast<objc::IMP>(+[](ItemObj* it, objc::SEL) -> bool { return it->pb && it->pb->info().ok; }));
        }
        objc::register_method(item_cls, "stepByCount:", reinterpret_cast<objc::IMP>(+[](ItemObj* it, objc::SEL, int64_t n) {
            if (it->pb) it->pb->seek(it->pb->time_us() + n * it->pb->frame_us());
        }));

        // The audio mix: what each input's parameters say (a volume, a processing tap) is applied when the mix is set.
        objc::register_class_method(mix_params_cls, "audioMixInputParametersWithTrack:", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL, objc::ObjcObject* track) -> void* {
            auto* p = objc::make_object<MixParamsObj>(c);
            if (track) objc::retain_object(track);
            p->track = track;
            return objc::autorelease_object(p);
        }));
        objc::register_method(mix_params_cls, "setAudioTapProcessor:", reinterpret_cast<objc::IMP>(+[](MixParamsObj* p, objc::SEL, objc::ObjcObject* tap) {
            if (tap) objc::retain_object(tap);
            if (p->tap) objc::release_object(p->tap);
            p->tap = tap;
        }));
        objc::register_method(mix_params_cls, "audioTapProcessor", reinterpret_cast<objc::IMP>(+[](MixParamsObj* p, objc::SEL) -> void* { return p->tap; }));
        objc::register_method(mix_params_cls, "setVolume:atTime:", reinterpret_cast<objc::IMP>(+[](MixParamsObj* p, objc::SEL, float v, const void* t) {
            if (us_from_cm(t) > 0) MLR_LOGW(kTag, "AVMutableAudioMixInputParameters setVolume:%.2f atTime:%.3f s: from the beginning", v, us_from_cm(t) / 1e6);
            p->volume = v;
        }));
        objc::register_class_method(mix_cls, "audioMix", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL) -> void* {
            return objc::autorelease_object(objc::make_object<MixObj>(c));
        }));
        objc::register_method(mix_cls, "setInputParameters:", reinterpret_cast<objc::IMP>(+[](MixObj* m, objc::SEL, void* arr) {
            // The property is a copy: later changes of the game's array do not reach the mix.
            auto* copy = arr ? static_cast<objc::ObjcObject*>(objc::mlr_objc_msgSend(objc::lookup_class("NSMutableArray"), objc::register_selector("array"))) : nullptr;
            if (copy) {
                objc::retain_object(copy);
                const auto n = reinterpret_cast<uint64_t>(objc::mlr_objc_msgSend(arr, objc::register_selector("count")));
                for (uint64_t i = 0; i < n; ++i) {
                    objc::mlr_objc_msgSend(copy, objc::register_selector("addObject:"), objc::mlr_objc_msgSend(arr, objc::register_selector("objectAtIndex:"), i));
                }
            }
            if (m->params) objc::release_object(m->params);
            m->params = copy;
        }));
        objc::register_method(mix_cls, "inputParameters", reinterpret_cast<objc::IMP>(+[](MixObj* m, objc::SEL) -> void* { return m->params; }));
        objc::register_method(item_cls, "audioMix", reinterpret_cast<objc::IMP>(+[](ItemObj* it, objc::SEL) -> void* { return it->mix; }));
        objc::register_method(item_cls, "setAudioMix:", reinterpret_cast<objc::IMP>(+[](ItemObj* it, objc::SEL, objc::ObjcObject* mix) {
            if (mix && mix->isa != objc::lookup_class("AVMutableAudioMix")) mix = nullptr;
            if (mix) objc::retain_object(mix);
            if (it->mix) objc::release_object(it->mix);
            it->mix = mix;
            float volume = 1.0f;
            void* tap = nullptr;
            void* params = mix ? static_cast<MixObj*>(mix)->params : nullptr;
            const uint64_t n = params ? reinterpret_cast<uint64_t>(objc::mlr_objc_msgSend(params, objc::register_selector("count"))) : 0;
            for (uint64_t i = 0; i < n; ++i) {
                auto* o = static_cast<objc::ObjcObject*>(objc::mlr_objc_msgSend(params, objc::register_selector("objectAtIndex:"), i));
                if (!o || o->isa != objc::lookup_class("AVMutableAudioMixInputParameters")) continue;
                volume = static_cast<MixParamsObj*>(o)->volume;  // one sound track is played
                tap = static_cast<MixParamsObj*>(o)->tap;
            }
            MLR_AV_TRACE("-[AVPlayerItem setAudioMix:] (volume %.2f, %s)", volume, tap ? "with a processing tap" : "no tap");
            if (it->pb) it->pb->set_mix(volume, av::audio_tap_for_playback(tap));
        }));
        objc::register_method(item_cls, "presentationSize", reinterpret_cast<objc::IMP>(+[](ItemObj* it, objc::SEL) -> CGSizeV {
            MLR_AV_TRACE("-[AVPlayerItem presentationSize]");
            return it && it->pb ? CGSizeV{double(it->pb->info().width), double(it->pb->info().height)} : CGSizeV{0.0, 0.0};
        }));
        objc::register_method(item_cls, "addOutput:", reinterpret_cast<objc::IMP>(+[](ItemObj* it, objc::SEL, objc::ObjcObject* out) {
            MLR_AV_TRACE("-[AVPlayerItem addOutput:%s]", out && out->isa ? out->isa->name : "nil");
            if (it && out && out->isa == objc::lookup_class("AVPlayerItemVideoOutput")) {
                auto* o = static_cast<OutputObj*>(out);
                o->pb = it->pb;
                if (o->format == av::kPixelFormatBgra && it->pb) it->pb->set_want_bgra();
            }
        }));
        objc::register_method(item_cls, "removeOutput:", reinterpret_cast<objc::IMP>(+[](ItemObj*, objc::SEL, objc::ObjcObject* out) {
            if (out && out->isa == objc::lookup_class("AVPlayerItemVideoOutput")) static_cast<OutputObj*>(out)->pb.reset();
        }));
        objc::register_method(item_cls, "setPreferredForwardBufferDuration:", reinterpret_cast<objc::IMP>(+[](void*, objc::SEL, double) {}));
        objc::register_method(item_cls, "isPlaybackLikelyToKeepUp", reinterpret_cast<objc::IMP>(+[](void*, objc::SEL) -> bool { return true; }));
        objc::register_method(player_cls, "currentItem", reinterpret_cast<objc::IMP>(+[](PlayerObj* p, objc::SEL) -> void* { return p ? p->item : nullptr; }));
        objc::register_method(player_cls, "play", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL) {
            MLR_AV_TRACE("-[AVPlayer play]");
            if (av::Playback* pb = item_pb(self)) pb->play();
        }));
        objc::register_method(player_cls, "playImmediatelyAtRate:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, float r) {
            if (av::Playback* pb = item_pb(self)) pb->set_rate(r);
        }));
        objc::register_method(player_cls, "pause", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL) {
            MLR_AV_TRACE("-[AVPlayer pause]");
            if (av::Playback* pb = item_pb(self)) pb->pause();
        }));
        objc::register_method(player_cls, "setRate:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, float r) {
            MLR_AV_TRACE("-[AVPlayer setRate:%.2f]", r);
            if (av::Playback* pb = item_pb(self)) pb->set_rate(r);
            if (r < 0.0f) MLR_LOGW(kTag, "AVPlayer setRate:%.2f: not played backwards (paused)", r);
        }));
        objc::register_method(player_cls, "rate", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL) -> float {
            av::Playback* pb = item_pb(self);
            return pb ? pb->rate() : 0.0f;
        }));
        objc::register_method(player_cls, "timeControlStatus", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL) -> int64_t {
            av::Playback* pb = item_pb(self);
            const int s = pb ? pb->time_control_status() : 0;
            MLR_AV_TRACE("-[AVPlayer timeControlStatus] -> %d", s);
            return s;
        }));
        objc::register_method(player_cls, "setVolume:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, float v) {
            if (av::Playback* pb = item_pb(self)) pb->set_volume(v);
        }));
        objc::register_method(player_cls, "volume", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL) -> float {
            av::Playback* pb = item_pb(self);
            return pb ? pb->volume() : 1.0f;
        }));
        objc::register_method(player_cls, "setMuted:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, bool m) {
            if (av::Playback* pb = item_pb(self)) pb->set_muted(m);
        }));
        objc::register_method(player_cls, "isMuted", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL) -> bool {
            av::Playback* pb = item_pb(self);
            return pb && pb->muted();
        }));
        objc::register_method(player_cls, "setActionAtItemEnd:", reinterpret_cast<objc::IMP>(+[](PlayerObj* p, objc::SEL, int64_t a) {
            // 1 pause, 2 none: the rate stays, and a seek back goes on playing (how games loop a movie).
            MLR_LOGI(kTag, "AVPlayer setActionAtItemEnd:%lld", static_cast<long long>(a));
            p->at_end = a;
            if (av::Playback* pb = item_pb(p)) pb->set_keep_rate_at_end(a == 2);
        }));
        objc::register_method(player_cls, "actionAtItemEnd", reinterpret_cast<objc::IMP>(+[](PlayerObj* p, objc::SEL) -> int64_t { return p->at_end ? p->at_end : 1; }));
        objc::register_method(output_cls, "initWithPixelBufferAttributes:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, void* attrs) -> void* {
            if (!self) return nullptr;
            auto* o = static_cast<OutputObj*>(self);
            new (&o->pb) std::shared_ptr<av::Playback>();
            // kCVPixelBufferPixelFormatTypeKey: a number, or an array of them in order of preference.
            void* want = attrs ? objc::mlr_objc_msgSend(attrs, objc::register_selector("objectForKey:"), cf_make_string("PixelFormatType")) : nullptr;
            if (want && cf_kind_of(want) == CfKind::kArray) want = objc::mlr_objc_msgSend(want, objc::register_selector("firstObject"));
            const uint32_t fmt = want ? static_cast<uint32_t>(reinterpret_cast<uintptr_t>(objc::mlr_objc_msgSend(want, objc::register_selector("unsignedIntValue")))) : 0u;
            o->format = fmt == av::kPixelFormatBgra ? av::kPixelFormatBgra : av::kPixelFormatNv12;
            MLR_LOGI(kTag, "AVPlayerItemVideoOutput: pixel format 0x%08x asked for, pictures are %s", fmt, o->format == av::kPixelFormatBgra ? "BGRA" : "NV12");
            if (fmt && fmt != av::kPixelFormatBgra && fmt != av::kPixelFormatNv12 && fmt != 0x34323066u /* '420f' */) {
                MLR_LOGE(kTag, "AVPlayerItemVideoOutput: that pixel format is not made here");
            }
            objc::set_object_dtor(o, +[](objc::ObjcObject* x) { static_cast<OutputObj*>(x)->pb.~shared_ptr(); });
            return o;
        }));
        objc::register_method(output_cls, "itemTimeForHostTime:", reinterpret_cast<objc::IMP>(+[](OutputObj* o, objc::SEL, double) -> CMTimeV {
            return cm_from_us(o && o->pb ? to_item(o->pb->time_us(), o->pb->time_scale()) : 0);
        }));
        objc::register_method(output_cls, "itemTimeForMachAbsoluteTime:", reinterpret_cast<objc::IMP>(+[](OutputObj* o, objc::SEL, int64_t) -> CMTimeV {
            return cm_from_us(o && o->pb ? to_item(o->pb->time_us(), o->pb->time_scale()) : 0);
        }));
        objc::register_method(output_cls, "hasNewPixelBufferForItemTime:", reinterpret_cast<objc::IMP>(+[](OutputObj* o, objc::SEL, const void* t) -> bool {
            const bool r = o && o->pb && o->pb->has_new_frame(to_media(us_from_cm(t), o->pb->time_scale()));
            MLR_AV_TRACE("-[AVPlayerItemVideoOutput hasNewPixelBufferForItemTime:%.3f s] -> %s", us_from_cm(t) / 1e6, r ? "YES" : "NO");
            return r;
        }));
        objc::register_method(output_cls, "copyPixelBufferForItemTime:itemTimeForDisplay:",
            reinterpret_cast<objc::IMP>(+[](OutputObj* o, objc::SEL, const void* t, CMTimeV* shown) -> void* {
                if (!o || !o->pb) return nullptr;
                int64_t pts = 0;
                std::shared_ptr<av::VideoFrame> f = o->pb->frame_for(to_media(us_from_cm(t), o->pb->time_scale()), &pts);
                pts = to_item(pts, o->pb->time_scale());
                if (shown) *shown = cm_from_us(pts);
                MLR_AV_TRACE("-[AVPlayerItemVideoOutput copyPixelBufferForItemTime:%.3f s] -> %s (picture %.3f s)",
                             us_from_cm(t) / 1e6, f ? "a picture" : "nil", pts / 1e6);
                return f ? av::make_pixel_buffer(std::move(f), o->format) : nullptr;
            }));
        objc::register_method(output_cls, "setSuppressesPlayerRendering:", reinterpret_cast<objc::IMP>(+[](void*, objc::SEL, bool) {}));
        objc::register_method(output_cls, "requestNotificationOfMediaDataChangeWithAdvanceInterval:", reinterpret_cast<objc::IMP>(+[](void*, objc::SEL, double) {
            MLR_LOGW(kTag, "AVPlayerItemVideoOutput requestNotificationOfMediaDataChangeWithAdvanceInterval: not delivered");
        }));

        // AVAssetReader + AVAssetReaderTrackOutput: the tracks decoded in order, sample buffer by sample buffer, as fast as
        // the game reads them (av::TrackDecoder). Unity 6's movie player (AVFoundationVideoMedia; disassembly of Combat
        // Master's UnityPlayer 0x130c4c8..0x130fff0, Paralives' log 20261212_175047) reads its clips this way instead of
        // with AVPlayer: a reader per asset, -setTimeRange: from the seek position to +infinity, a video output asking for
        // BGRA (or 'y420' planar) pictures that it copies on the CPU (CVPixelBufferLockBaseAddress, the planes row by
        // row), and a sound output asking for 32-bit float interleaved PCM at the track's rate and channel count, read
        // through CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer: at most one sound sample buffer per picture
        // (0x130f910), what the player does not need of it kept in a ring of 8192 frames, hence the size of the blocks
        // av::TrackDecoder hands out. -status 1 while reading, 2 once every output has given its last sample, 3 failed
        // (-error says why), 4 cancelled.
        struct ReaderObj;
        struct ReaderOutputObj : objc::ObjcObject {
            objc::ObjcObject* track = nullptr;     // AVAssetTrack, retained
            objc::ObjcObject* settings = nullptr;  // retained
            bool video = true;
            uint32_t pixel_format = av::kPixelFormatBgra;
            int rate = 0, channels = 0;            // sound asked for (0: the track's)
            bool always_copies = true;
            ReaderObj* reader = nullptr;           // not retained: the reader retains its outputs
            std::shared_ptr<av::TrackDecoder> dec;
            std::atomic<bool> ended{false};
            std::atomic<uint32_t> served{0};
            // Sound, for the log: frames handed out, when the first buffer went out, when the next supply line is due.
            std::atomic<int64_t> sound_frames{0}, sound_first_ms{0}, sound_report_ms{0};
            std::atomic<uint32_t> sound_reports{0};
            ~ReaderOutputObj() {
                for (objc::ObjcObject* o : {track, settings}) {
                    if (o) objc::release_object(o);
                }
            }
        };
        struct ReaderObj : objc::ObjcObject {
            objc::ObjcObject* asset = nullptr;  // retained
            std::mutex mu;                      // outputs, error, the range
            std::vector<ReaderOutputObj*> outputs;
            std::atomic<int64_t> status{0};     // AVAssetReaderStatus
            int64_t start_us = 0, end_us = INT64_MAX;
            objc::ObjcObject* error = nullptr;
            ~ReaderObj() {
                for (ReaderOutputObj* o : outputs) {
                    if (o->dec) o->dec->cancel();
                    o->reader = nullptr;
                    objc::release_object(o);
                }
                if (asset) objc::release_object(asset);
                if (error) objc::release_object(error);
            }
        };
        objc::ObjcClass* reader_cls = objc::register_class("AVAssetReader", nsobj, sizeof(ReaderObj));
        objc::ObjcClass* reader_output_cls = objc::register_class("AVAssetReaderOutput", nsobj);
        objc::ObjcClass* track_output_cls = objc::register_class("AVAssetReaderTrackOutput", reader_output_cls, sizeof(ReaderOutputObj));
        static auto sel = +[](const char* s) { return objc::register_selector(s); };
        static auto retained = +[](objc::ObjcObject* x) -> objc::ObjcObject* {
            if (x) objc::retain_object(x);
            return x;
        };
        // A number in an output settings dictionary (an array of numbers: the first); false if the key is not there.
        static auto setting = +[](void* dict, const char* key, double* out) -> bool {
            if (!dict) return false;
            void* k = cf_make_string(key);
            void* v = objc::mlr_objc_msgSend(dict, sel("objectForKey:"), k);
            if (k) objc::release_object(static_cast<objc::ObjcObject*>(k));
            if (v && cf_kind_of(v) == CfKind::kArray) v = objc::mlr_objc_msgSend(v, sel("firstObject"));
            if (!v) return false;
            *out = reinterpret_cast<double (*)(void*, objc::SEL)>(&objc::mlr_objc_msgSend)(v, sel("doubleValue"));
            return true;
        };
        static auto reader_fail = +[](ReaderObj* r, const std::string& why) {
            void* desc = cf_make_string(why);
            void* key = cf_make_string("NSLocalizedDescription");
            void* info = objc::mlr_objc_msgSend(objc::lookup_class("NSDictionary"), sel("dictionaryWithObject:forKey:"), desc, key);
            void* domain = cf_make_string("AVFoundationErrorDomain");
            void* err = reinterpret_cast<void* (*)(void*, objc::SEL, void*, int64_t, void*)>(&objc::mlr_objc_msgSend)(
                objc::lookup_class("NSError"), sel("errorWithDomain:code:userInfo:"), domain, -11800 /* AVErrorUnknown */, info);
            for (void* o : {desc, key, domain}) {
                if (o) objc::release_object(static_cast<objc::ObjcObject*>(o));
            }
            std::lock_guard<std::mutex> lk(r->mu);
            if (err && !r->error) r->error = retained(static_cast<objc::ObjcObject*>(err));
            r->status.store(3, std::memory_order_release);
        };
        static auto reader_init = +[](objc::ObjcObject* self, objc::ObjcObject* asset, void** err) -> void* {
            if (err) *err = nullptr;
            if (!self) return nullptr;
            objc::ObjcClass* isa = self->isa;
            auto* r = new (self) ReaderObj();
            r->isa = isa;
            objc::set_object_dtor(r, +[](objc::ObjcObject* o) { static_cast<ReaderObj*>(o)->~ReaderObj(); });
            MediaObj* m = media_of(asset);
            if (!m) {
                MLR_LOGE(kTag, "AVAssetReader initWithAsset:%s: not an asset of this runtime: nil", asset ? asset->isa->name : "nil");
                objc::release_object(r);
                return nullptr;
            }
            ensure_loaded(m);
            r->asset = retained(asset);
            MLR_LOGI(kTag, "AVAssetReader for '%s' (%s)", m->where.path.c_str(), m->info.ok ? "readable" : m->info.error.c_str());
            return r;
        };
        objc::register_method(reader_cls, "initWithAsset:error:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, objc::ObjcObject* asset, void** err) -> void* {
            return reader_init(self, asset, err);
        }));
        objc::register_class_method(reader_cls, "assetReaderWithAsset:error:", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL, objc::ObjcObject* asset, void** err) -> void* {
            return objc::autorelease_object(static_cast<objc::ObjcObject*>(reader_init(objc::alloc_object(c, sizeof(ReaderObj)), asset, err)));
        }));
        objc::register_method(reader_cls, "asset", reinterpret_cast<objc::IMP>(+[](ReaderObj* r, objc::SEL) -> void* { return r->asset; }));
        objc::register_method(reader_cls, "status", reinterpret_cast<objc::IMP>(+[](ReaderObj* r, objc::SEL) -> int64_t {
            return r->status.load(std::memory_order_acquire);
        }));
        objc::register_method(reader_cls, "error", reinterpret_cast<objc::IMP>(+[](ReaderObj* r, objc::SEL) -> void* {
            std::lock_guard<std::mutex> lk(r->mu);
            return r->error;
        }));
        objc::register_method(reader_cls, "outputs", reinterpret_cast<objc::IMP>(+[](ReaderObj* r, objc::SEL) -> void* {
            void* arr = objc::mlr_objc_msgSend(objc::lookup_class("NSMutableArray"), sel("array"));
            std::lock_guard<std::mutex> lk(r->mu);
            for (ReaderOutputObj* o : r->outputs) objc::mlr_objc_msgSend(arr, sel("addObject:"), o);
            return arr;
        }));
        objc::register_method(reader_cls, "canAddOutput:", reinterpret_cast<objc::IMP>(+[](ReaderObj* r, objc::SEL, objc::ObjcObject* o) -> bool {
            if (!o || o->isa != objc::lookup_class("AVAssetReaderTrackOutput") || r->status.load() != 0) return false;
            auto* out = static_cast<ReaderOutputObj*>(o);
            return out->reader == nullptr && out->track != nullptr;
        }));
        objc::register_method(reader_cls, "addOutput:", reinterpret_cast<objc::IMP>(+[](ReaderObj* r, objc::SEL, objc::ObjcObject* o) {
            if (!o || o->isa != objc::lookup_class("AVAssetReaderTrackOutput") || r->status.load() != 0) {
                MLR_LOGE(kTag, "AVAssetReader addOutput:%s refused (status %lld)", o ? o->isa->name : "nil", static_cast<long long>(r->status.load()));
                return;
            }
            auto* out = static_cast<ReaderOutputObj*>(o);
            std::lock_guard<std::mutex> lk(r->mu);
            if (out->reader) return;
            out->reader = r;
            r->outputs.push_back(static_cast<ReaderOutputObj*>(retained(out)));
        }));
        objc::register_method(reader_cls, "setTimeRange:", reinterpret_cast<objc::IMP>(+[](ReaderObj* r, objc::SEL, const CMTimeRangeV* range) {
            if (!range) return;
            std::lock_guard<std::mutex> lk(r->mu);
            r->start_us = std::max<int64_t>(0, us_from_cm(&range->start));
            const CMTimeV& d = range->duration;
            const bool to_end = !(d.flags & 1) || (d.flags & 0x4) || d.timescale <= 0;  // invalid or +infinity
            r->end_us = to_end ? INT64_MAX : r->start_us + us_from_cm(&d);
            MLR_LOGI(kTag, "AVAssetReader setTimeRange: %.3f s to %s", r->start_us / 1e6,
                     to_end ? "the end" : std::to_string(r->end_us / 1e6).c_str());
        }));
        objc::register_method(reader_cls, "timeRange", reinterpret_cast<objc::IMP>(+[](ReaderObj* r, objc::SEL) -> CMTimeRangeV {
            std::lock_guard<std::mutex> lk(r->mu);
            MediaObj* m = media_of(r->asset);
            const int64_t end = r->end_us == INT64_MAX ? (m ? m->info.duration_us : 0) : r->end_us;
            return CMTimeRangeV{cm_from_us(r->start_us), cm_from_us(std::max<int64_t>(0, end - r->start_us))};
        }));
        objc::register_method(reader_cls, "startReading", reinterpret_cast<objc::IMP>(+[](ReaderObj* r, objc::SEL) -> bool {
            if (r->status.load() != 0) return false;
            MediaObj* m = media_of(r->asset);
            std::vector<ReaderOutputObj*> outs;
            int64_t start = 0, end = INT64_MAX;
            {
                std::lock_guard<std::mutex> lk(r->mu);
                outs = r->outputs;
                start = r->start_us;
                end = r->end_us;
            }
            if (!m || !m->info.ok) {
                reader_fail(r, std::string("the movie cannot be decoded here: ") + (m ? m->info.error : "no asset"));
                return false;
            }
            for (ReaderOutputObj* o : outs) {
                auto* t = static_cast<TrackObj*>(o->track);
                auto dec = std::make_shared<av::TrackDecoder>(m->where, m->info, t->video, start, end, o->rate, o->channels);
                std::string err;
                if (!dec->open(&err)) {
                    reader_fail(r, (t->video ? "video track: " : "sound track: ") + err);
                    return false;
                }
                o->dec = std::move(dec);
            }
            r->status.store(1, std::memory_order_release);
            MLR_LOGI(kTag, "AVAssetReader startReading: %zu output(s) from %.3f s", outs.size(), start / 1e6);
            return true;
        }));
        objc::register_method(reader_cls, "cancelReading", reinterpret_cast<objc::IMP>(+[](ReaderObj* r, objc::SEL) {
            std::lock_guard<std::mutex> lk(r->mu);
            for (ReaderOutputObj* o : r->outputs) {
                if (o->dec) o->dec->cancel();
            }
            const int64_t st = r->status.load();
            if (st == 0 || st == 1) r->status.store(4, std::memory_order_release);
        }));

        static auto output_init = +[](objc::ObjcObject* self, objc::ObjcObject* track, objc::ObjcObject* settings) -> void* {
            if (!self) return nullptr;
            objc::ObjcClass* isa = self->isa;
            auto* o = new (self) ReaderOutputObj();
            o->isa = isa;
            objc::set_object_dtor(o, +[](objc::ObjcObject* x) { static_cast<ReaderOutputObj*>(x)->~ReaderOutputObj(); });
            if (!track || track->isa != objc::lookup_class("AVAssetTrack")) {
                MLR_LOGE(kTag, "AVAssetReaderTrackOutput initWithTrack:%s: not a track of this runtime: nil", track ? track->isa->name : "nil");
                objc::release_object(o);
                return nullptr;
            }
            o->track = retained(track);
            if (settings) o->settings = retained(settings);
            auto* t = static_cast<TrackObj*>(track);
            o->video = t->video;
            double v = 0.0;
            if (o->video) {
                const uint32_t fmt = setting(settings, "PixelFormatType", &v) ? static_cast<uint32_t>(v) : 0u;
                if (fmt == av::kPixelFormatI420 || fmt == av::kPixelFormatBgra || fmt == av::kPixelFormatNv12 || fmt == av::kPixelFormatNv12Full) {
                    o->pixel_format = fmt == av::kPixelFormatNv12Full ? av::kPixelFormatNv12 : fmt;
                } else {
                    MLR_LOGE(kTag, "AVAssetReaderTrackOutput: pixel format 0x%08x is not made here (%s): BGRA", fmt,
                             settings ? "asked for" : "no output settings, i.e. compressed samples");
                    o->pixel_format = av::kPixelFormatBgra;
                }
                double w = 0.0, h = 0.0;
                setting(settings, "Width", &w);
                setting(settings, "Height", &h);
                if ((w > 0.0 && static_cast<int>(w) != t->info.width) || (h > 0.0 && static_cast<int>(h) != t->info.height)) {
                    MLR_LOGW(kTag, "AVAssetReaderTrackOutput: %dx%d asked for, pictures come at the movie's %dx%d", static_cast<int>(w),
                             static_cast<int>(h), t->info.width, t->info.height);
                }
                MLR_LOGI(kTag, "AVAssetReaderTrackOutput (video): pixel format 0x%08x", o->pixel_format);
            } else {
                double id = 0.0, bits = 32.0, is_float = 1.0, non_interleaved = 0.0, big = 0.0;
                setting(settings, "AVFormatIDKey", &id);
                setting(settings, "AVLinearPCMBitDepthKey", &bits);
                setting(settings, "AVLinearPCMIsFloatKey", &is_float);
                setting(settings, "AVLinearPCMIsNonInterleaved", &non_interleaved);
                setting(settings, "AVLinearPCMIsBigEndianKey", &big);
                if (setting(settings, "AVSampleRateKey", &v)) o->rate = static_cast<int>(std::lround(v));
                if (setting(settings, "AVNumberOfChannelsKey", &v)) o->channels = static_cast<int>(v);
                if (!settings) {
                    MLR_LOGE(kTag, "AVAssetReaderTrackOutput (sound): no output settings (the track's packets as they are stored "
                             "asked for); 32-bit float interleaved PCM at the track's rate and channel count is made here");
                } else if (static_cast<uint32_t>(id) != 0x6c70636du /* 'lpcm' */ || bits != 32.0 || is_float == 0.0 || non_interleaved != 0.0 || big != 0.0) {
                    MLR_LOGE(kTag, "AVAssetReaderTrackOutput (sound): format 0x%08x, %g bits, float %g, non-interleaved %g, big-endian %g "
                             "asked for; only 32-bit float interleaved little-endian PCM is made here",
                             static_cast<uint32_t>(id), bits, is_float, non_interleaved, big);
                }
                if (settings) {
                    MLR_LOGI(kTag, "AVAssetReaderTrackOutput (sound): asked for format 0x%08x, %g bits, float %g, non-interleaved %g, "
                             "big-endian %g, %d Hz, %d channel(s) (0: the track's own)",
                             static_cast<uint32_t>(id), bits, is_float, non_interleaved, big, o->rate, o->channels);
                }
            }
            return o;
        };
        // What a sound output hands out, for the log: the first three sample buffers (their frames and format against
        // what was asked for), then for the first minute one line every 10 s with how much sound went out in how much
        // time. Unity's movie player takes one sample buffer per picture, so a reader that hands out less sound than
        // plays in that time shows here (Valheim's intro, log 20261213_121609: blocks of 1024 frames, one per picture).
        static auto sound_served = +[](ReaderOutputObj* o, const void* sample, uint32_t index) {
            av::SampleView v;
            if (!av::sample_view(sample, &v) || v.rate <= 0) return;
            const int64_t frames = o->sound_frames.fetch_add(v.num_samples, std::memory_order_relaxed) + v.num_samples;
            const int64_t now = now_steady_ms();
            if (index < 3) {
                MLR_LOGI(kTag, "AVAssetReaderTrackOutput (sound): sample buffer %u: %lld frames at %.3f s, %d Hz, %d channel(s), "
                         "32-bit float interleaved (asked for %d Hz, %d channel(s); 0: the track's own)",
                         index + 1, static_cast<long long>(v.num_samples), v.pts_us / 1e6, v.rate, v.channels, o->rate, o->channels);
            }
            if (index == 0) {
                o->sound_first_ms.store(now, std::memory_order_relaxed);
                o->sound_report_ms.store(now + 10000, std::memory_order_relaxed);
            } else if (now >= o->sound_report_ms.load(std::memory_order_relaxed) && o->sound_reports.load(std::memory_order_relaxed) < 6) {
                o->sound_reports.fetch_add(1, std::memory_order_relaxed);
                o->sound_report_ms.store(now + 10000, std::memory_order_relaxed);
                MLR_LOGI(kTag, "AVAssetReaderTrackOutput (sound): %u sample buffers, %.1f s of sound handed out in %.1f s",
                         index + 1, static_cast<double>(frames) / v.rate,
                         (now - o->sound_first_ms.load(std::memory_order_relaxed)) / 1e3);
            }
        };
        objc::register_method(track_output_cls, "initWithTrack:outputSettings:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, objc::ObjcObject* t, objc::ObjcObject* s) -> void* {
            return output_init(self, t, s);
        }));
        objc::register_class_method(track_output_cls, "assetReaderTrackOutputWithTrack:outputSettings:", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL, objc::ObjcObject* t, objc::ObjcObject* s) -> void* {
            return objc::autorelease_object(static_cast<objc::ObjcObject*>(output_init(objc::alloc_object(c, sizeof(ReaderOutputObj)), t, s)));
        }));
        objc::register_method(track_output_cls, "track", reinterpret_cast<objc::IMP>(+[](ReaderOutputObj* o, objc::SEL) -> void* { return o->track; }));
        objc::register_method(track_output_cls, "outputSettings", reinterpret_cast<objc::IMP>(+[](ReaderOutputObj* o, objc::SEL) -> void* { return o->settings; }));
        objc::register_method(track_output_cls, "mediaType", reinterpret_cast<objc::IMP>(+[](ReaderOutputObj* o, objc::SEL) -> void* {
            return objc::autorelease_object(static_cast<objc::ObjcObject*>(cf_make_string(o->video ? "vide" : "soun")));
        }));
        objc::register_method(track_output_cls, "setAlwaysCopiesSampleData:", reinterpret_cast<objc::IMP>(+[](ReaderOutputObj* o, objc::SEL, bool b) { o->always_copies = b; }));
        objc::register_method(track_output_cls, "alwaysCopiesSampleData", reinterpret_cast<objc::IMP>(+[](ReaderOutputObj* o, objc::SEL) -> bool { return o->always_copies; }));
        objc::register_method(track_output_cls, "supportsRandomAccess", reinterpret_cast<objc::IMP>(+[](void*, objc::SEL) -> bool { return false; }));
        objc::register_method(track_output_cls, "setSupportsRandomAccess:", reinterpret_cast<objc::IMP>(+[](void*, objc::SEL, bool b) {
            if (b) MLR_LOGW(kTag, "AVAssetReaderTrackOutput setSupportsRandomAccess:YES: not supported (resetForReadingTimeRanges: is not)");
        }));
        objc::register_method(track_output_cls, "copyNextSampleBuffer", reinterpret_cast<objc::IMP>(+[](ReaderOutputObj* o, objc::SEL) -> void* {
            ReaderObj* r = o->reader;
            if (!r || r->status.load(std::memory_order_acquire) != 1 || !o->dec || o->ended.load()) return nullptr;
            void* sample = nullptr;
            int got = 0;
            if (o->video) {
                std::shared_ptr<av::VideoFrame> f;
                got = o->dec->next_video(&f);
                if (got == 1) {
                    const int64_t pts = f->pts_us;
                    sample = av::make_video_sample(av::make_pixel_buffer(std::move(f), o->pixel_format), pts, o->dec->frame_us());
                }
            } else {
                std::vector<float> pcm;
                int64_t pts = 0;
                got = o->dec->next_audio(&pcm, &pts);
                if (got == 1) sample = av::make_audio_sample(std::move(pcm), o->dec->out_channels(), o->dec->out_rate(), pts);
            }
            if (got == 1 && sample) {
                const uint32_t index = o->served.fetch_add(1, std::memory_order_relaxed);
                if (index == 0) MLR_LOGI(kTag, "AVAssetReaderTrackOutput (%s): first sample buffer", o->video ? "video" : "sound");
                if (!o->video) sound_served(o, sample, index);
                return sample;
            }
            if (got < 0 && r->status.load() == 1) {
                reader_fail(r, std::string(o->video ? "video" : "sound") + " decoding failed: " + o->dec->error());
                return nullptr;
            }
            o->ended.store(true);
            std::lock_guard<std::mutex> lk(r->mu);
            bool all = true;
            for (ReaderOutputObj* x : r->outputs) all = all && x->ended.load();
            int64_t reading = 1;
            if (all) r->status.compare_exchange_strong(reading, 2);
            return nullptr;
        }));
    }
    // +[NSMenu setMenuBarVisible:] (fullscreen setup): there is no menu bar on Android.
    objc::register_class_method(objc::lookup_class("NSMenu"), "setMenuBarVisible:",
                                reinterpret_cast<objc::IMP>(+[](objc::ObjcClass*, objc::SEL, bool) {}));

    // AVFAudio objects. Channel counts come from the AudioChannelLayout the caller supplies: Wwise's
    // AkAVAudioEngineSink builds its main-mix bed format with
    // -initWithCommonFormat:sampleRate:interleaved:channelLayout: (e.g. kAudioChannelLayoutTag_Atmos_7_1_4, 12 ch)
    // and sizes the bed ring by -[AVAudioFormat channelCount].
    struct CoreAudioASBD {
        double mSampleRate;
        uint32_t mFormatID;
        uint32_t mFormatFlags;
        uint32_t mBytesPerPacket;
        uint32_t mFramesPerPacket;
        uint32_t mBytesPerFrame;
        uint32_t mChannelsPerFrame;
        uint32_t mBitsPerChannel;
        uint32_t mReserved;
    };
    struct AVLayoutParams {
        audio::ChannelLayoutDesc desc;
        std::vector<uint8_t> raw;  // AudioChannelLayout returned by -layout
    };
    struct AVFmtParams {
        double sample_rate = 48000.0;
        uint64_t common_format = 1;  // AVAudioPCMFormatFloat32
        bool interleaved = false;
        audio::ChannelLayoutDesc layout;
        void* layout_obj = nullptr;  // retained AVAudioChannelLayout (given at init or created by -channelLayout)
        CoreAudioASBD asbd{};
    };
    static std::mutex s_av_mtx;
    static std::unordered_map<void*, AVFmtParams> s_av_fmts;
    static std::unordered_map<void*, AVLayoutParams> s_av_layouts;

    struct AVHelpers {
        static AVLayoutParams make_layout(const audio::ChannelLayoutDesc& desc, const void* acl) {
            AVLayoutParams lp;
            lp.desc = desc;
            size_t size = 32;  // header + one AudioChannelDescription, like AVAudioChannelLayout's own storage
            if (acl && desc.tag == 0) size = 12 + 20 * std::max<size_t>(1, desc.labels.size());
            lp.raw.assign(size, 0);
            if (acl) {
                std::memcpy(lp.raw.data(), acl, desc.tag == 0 ? size : 12);
            } else {
                std::memcpy(lp.raw.data(), &desc.tag, 4);
            }
            return lp;
        }
        static void* register_layout(objc::ObjcObject* self, AVLayoutParams lp) {
            if (!self) return nullptr;
            {
                std::lock_guard lock(s_av_mtx);
                s_av_layouts[self] = std::move(lp);
            }
            objc::set_object_dtor(self, +[](objc::ObjcObject* o) {
                std::lock_guard lock(s_av_mtx);
                s_av_layouts.erase(o);
            });
            return self;
        }
        // Caller holds s_av_mtx.
        static AVLayoutParams* layout_of(void* obj) {
            auto it = s_av_layouts.find(obj);
            return it != s_av_layouts.end() ? &it->second : nullptr;
        }
        static void* init_format(objc::ObjcObject* self, uint64_t common, double sr, bool inter,
                                 const audio::ChannelLayoutDesc& layout, void* layout_obj) {
            if (!self) return nullptr;
            AVFmtParams p;
            p.sample_rate = sr;
            p.common_format = common;
            p.interleaved = inter;
            p.layout = layout;
            p.layout_obj = layout_obj;
            if (layout_obj) objc::retain_object(static_cast<objc::ObjcObject*>(layout_obj));
            const uint32_t ch = layout.channels;
            const bool is_float = common == 1 || common == 2;
            const uint32_t bytes = common == 2 ? 8 : common == 3 ? 2 : 4;
            const uint32_t flags = (is_float ? 0x1u : 0x4u) | 0x8u /* packed */ | (inter ? 0u : 0x20u);
            const uint32_t bpf = inter ? bytes * ch : bytes;
            p.asbd = {sr, 0x6C70636DU /* 'lpcm' */, flags, bpf, 1, bpf, ch, bytes * 8, 0};
            void* old_layout = nullptr;
            {
                std::lock_guard lock(s_av_mtx);
                auto it = s_av_fmts.find(self);
                if (it != s_av_fmts.end()) old_layout = it->second.layout_obj;
                s_av_fmts[self] = std::move(p);
            }
            if (old_layout) objc::release_object(static_cast<objc::ObjcObject*>(old_layout));
            objc::set_object_dtor(self, +[](objc::ObjcObject* o) {
                void* lo = nullptr;
                {
                    std::lock_guard lock(s_av_mtx);
                    auto it = s_av_fmts.find(o);
                    if (it == s_av_fmts.end()) return;
                    lo = it->second.layout_obj;
                    s_av_fmts.erase(it);
                }
                if (lo) objc::release_object(static_cast<objc::ObjcObject*>(lo));
            });
            return self;
        }
        static void* init_format_with_layout(objc::ObjcObject* self, uint64_t common, double sr, bool inter,
                                             void* layout_obj) {
            audio::ChannelLayoutDesc desc;
            bool found = false;
            {
                std::lock_guard lock(s_av_mtx);
                if (AVLayoutParams* lp = layout_of(layout_obj)) {
                    desc = lp->desc;
                    found = true;
                }
            }
            if (!found || desc.channels == 0) {
                MLR_LOGW(kTag, "AVAudioFormat %p: channel layout %p unknown or empty; using stereo", self, layout_obj);
                desc = audio::default_channel_layout(2);
                layout_obj = nullptr;
            }
            return init_format(self, common, sr, inter, desc, layout_obj);
        }
    };
    static const audio::ChannelLayoutDesc s_stereo_desc = audio::default_channel_layout(2);

    if (auto* cls_av_eng = objc::lookup_class("AVAudioEngine")) {
        static auto engine_dtor = +[](objc::ObjcObject* o) { audio::av_engine_forget(o); };
        // The output node reports the stereo AAudio device (outputFormatForBus: below). Whether the game's Wwise sink
        // then renders stereo or its 36-channel spatial mix does not depend on this node or its class (the sink never
        // checks either); audio::apply_output_mode decides that (runtime audit O2, audio_shim.hpp).
        objc::register_method(cls_av_eng, "outputNode", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> void* {
            static objc::ObjcObject* out_node = objc::alloc_object(objc::lookup_class("AVAudioEnvironmentNode"), sizeof(objc::ObjcObject));
            return out_node;
        }));
        objc::register_method(cls_av_eng, "mainMixerNode", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> void* {
            static objc::ObjcObject* mixer_node = objc::alloc_object(objc::lookup_class("AVAudioEnvironmentNode"), sizeof(objc::ObjcObject));
            return mixer_node;
        }));
        objc::register_method(cls_av_eng, "attachNode:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, void* node) {
            objc::set_object_dtor(self, engine_dtor);
            audio::av_engine_attach(self, node);
        }));
        objc::register_method(cls_av_eng, "detachNode:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, void* node) {
            audio::av_engine_detach(self, node);
        }));
        objc::register_method(cls_av_eng, "connect:to:format:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, void* src, void*, void*) {
            audio::av_engine_set_connected(self, src, true);
        }));
        objc::register_method(cls_av_eng, "disconnectNodeOutput:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, void* node) {
            audio::av_engine_set_connected(self, node, false);
        }));
        objc::register_method(cls_av_eng, "disconnectNodeInput:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, void*) {}));
        objc::register_method(cls_av_eng, "startAndReturnError:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, void** error) -> bool {
            objc::set_object_dtor(self, engine_dtor);
            if (error) *error = nullptr;
            audio::av_engine_start(self);
            return true;
        }));
        objc::register_method(cls_av_eng, "stop", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL) {
            audio::av_engine_stop(self);
        }));
        objc::register_method(cls_av_eng, "isRunning", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL) -> bool {
            return audio::av_engine_is_running(self);
        }));
        objc::register_method(cls_av_eng, "isInManualRenderingMode", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> bool {
            return false;
        }));
        objc::register_method(cls_av_eng, "prepare", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) {}));
        objc::register_method(cls_av_eng, "reset", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) {}));
    }
    if (auto* cls_av_env = objc::lookup_class("AVAudioEnvironmentNode")) {
        auto* cls_dist = objc::register_class("AVAudioEnvironmentDistanceAttenuationParameters", nsobj, sizeof(objc::ObjcObject));
        objc::register_method(cls_dist, "setDistanceAttenuationModel:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, int64_t) {}));
        objc::register_method(cls_dist, "setRolloffFactor:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, float) {}));
        objc::register_method(cls_dist, "setMaximumDistance:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, float) {}));
        objc::register_method(cls_dist, "setReferenceDistance:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, float) {}));

        auto* cls_reverb = objc::register_class("AVAudioEnvironmentReverbParameters", nsobj, sizeof(objc::ObjcObject));
        objc::register_method(cls_reverb, "setEnable:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, bool) {}));
        objc::register_method(cls_reverb, "setLevel:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, float) {}));
        objc::register_method(cls_reverb, "loadFactoryReverbPreset:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, int64_t) {}));

        // The output device is the stereo AAudio stream.
        auto stereo_format = +[](objc::ObjcObject*, objc::SEL, uint64_t) -> void* {
            static objc::ObjcObject* fmt = nullptr;
            static std::once_flag once;
            std::call_once(once, [] {
                fmt = objc::alloc_object(objc::lookup_class("AVAudioFormat"), sizeof(objc::ObjcObject));
                AVHelpers::init_format(fmt, 1, 48000.0, false, s_stereo_desc, nullptr);
            });
            return fmt;
        };
        objc::register_method(cls_av_env, "outputFormatForBus:", reinterpret_cast<objc::IMP>(stereo_format));
        objc::register_method(cls_av_env, "inputFormatForBus:", reinterpret_cast<objc::IMP>(stereo_format));
        objc::register_method(cls_av_env, "setOutputVolume:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, float) {}));
        objc::register_method(cls_av_env, "outputVolume", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> float { return 1.0f; }));
        objc::register_method(cls_av_env, "setOutputType:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, uint64_t) {}));
        objc::register_method(cls_av_env, "setListenerHeadTrackingEnabled:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, bool) {}));
        objc::register_method(cls_av_env, "distanceAttenuationParameters", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> void* {
            static objc::ObjcObject* p = objc::alloc_object(objc::lookup_class("AVAudioEnvironmentDistanceAttenuationParameters"), sizeof(objc::ObjcObject));
            return p;
        }));
        objc::register_method(cls_av_env, "reverbParameters", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> void* {
            static objc::ObjcObject* p = objc::alloc_object(objc::lookup_class("AVAudioEnvironmentReverbParameters"), sizeof(objc::ObjcObject));
            return p;
        }));
    }
    if (auto* cls_av_src = objc::lookup_class("AVAudioSourceNode")) {
        objc::register_method(cls_av_src, "initWithFormat:renderBlock:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, void* fmt, void* block) -> void* {
            AVFmtParams fp{};
            bool found = false;
            {
                std::lock_guard lock(s_av_mtx);
                if (auto it = s_av_fmts.find(fmt); it != s_av_fmts.end()) {
                    fp = it->second;
                    found = true;
                }
            }
            if (!found) {
                MLR_LOGW(kTag, "AVAudioSourceNode %p: format %p unknown; assuming 48 kHz stereo planar float", self, fmt);
                fp.layout = s_stereo_desc;
            }
            if (self && block) {
                audio::av_source_register(self, block, fp.sample_rate, fp.layout, fp.interleaved);
                objc::set_object_dtor(self, +[](objc::ObjcObject* o) { audio::av_source_forget(o); });
            }
            return self;
        }));
        struct AVAudio3DPoint { float x, y, z; };
        objc::register_method(cls_av_src, "setSourceMode:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, uint64_t) {}));
        objc::register_method(cls_av_src, "setRenderingAlgorithm:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, uint64_t) {}));
        objc::register_method(cls_av_src, "setPosition:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, AVAudio3DPoint p) {
            audio::av_source_set_position(self, p.x, p.y, p.z);
        }));
        objc::register_method(cls_av_src, "position", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL) -> AVAudio3DPoint {
            AVAudio3DPoint p{};
            audio::av_source_get_position(self, &p.x, &p.y, &p.z);
            return p;
        }));
        objc::register_method(cls_av_src, "setVolume:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, float v) {
            audio::av_source_set_volume(self, v);
        }));
        objc::register_method(cls_av_src, "volume", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL) -> float {
            return audio::av_source_volume(self);
        }));
    }
    if (auto* cls_av_ch = objc::lookup_class("AVAudioChannelLayout")) {
        objc::register_method(cls_av_ch, "initWithLayoutTag:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, uint32_t tag) -> void* {
            return AVHelpers::register_layout(self, AVHelpers::make_layout(audio::describe_channel_layout_tag(tag), nullptr));
        }));
        objc::register_method(cls_av_ch, "initWithLayout:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, const void* acl) -> void* {
            if (!acl) return self;
            return AVHelpers::register_layout(self, AVHelpers::make_layout(audio::describe_channel_layout(acl), acl));
        }));
        objc::register_class_method(cls_av_ch, "layoutWithLayoutTag:", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL, uint32_t tag) -> void* {
            return AVHelpers::register_layout(objc::alloc_object(c, sizeof(objc::ObjcObject)),
                                              AVHelpers::make_layout(audio::describe_channel_layout_tag(tag), nullptr));
        }));
        objc::register_method(cls_av_ch, "layoutTag", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL) -> uint32_t {
            std::lock_guard lock(s_av_mtx);
            const AVLayoutParams* lp = AVHelpers::layout_of(self);
            return lp ? lp->desc.tag : s_stereo_desc.tag;
        }));
        objc::register_method(cls_av_ch, "layout", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL) -> const void* {
            static const AVLayoutParams s_stereo = AVHelpers::make_layout(s_stereo_desc, nullptr);
            std::lock_guard lock(s_av_mtx);
            const AVLayoutParams* lp = AVHelpers::layout_of(self);
            return lp ? lp->raw.data() : s_stereo.raw.data();
        }));
        objc::register_method(cls_av_ch, "channelCount", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL) -> uint32_t {
            std::lock_guard lock(s_av_mtx);
            const AVLayoutParams* lp = AVHelpers::layout_of(self);
            return lp ? lp->desc.channels : 2;
        }));
        objc::register_method(cls_av_ch, "isEqual:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, void* other) -> bool {
            if (self == other) return true;
            std::lock_guard lock(s_av_mtx);
            const AVLayoutParams* a = AVHelpers::layout_of(self);
            const AVLayoutParams* b = AVHelpers::layout_of(other);
            const audio::ChannelLayoutDesc& da = a ? a->desc : s_stereo_desc;
            const audio::ChannelLayoutDesc& db = b ? b->desc : s_stereo_desc;
            return da.channels == db.channels && da.labels == db.labels;
        }));
    }
    if (auto* cls_av_fmt = objc::lookup_class("AVAudioFormat")) {
        objc::register_method(cls_av_fmt, "initWithCommonFormat:sampleRate:channels:interleaved:",
            reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, uint64_t common, double sr, uint32_t ch, bool inter) -> void* {
                return AVHelpers::init_format(self, common, sr, inter, audio::default_channel_layout(ch), nullptr);
            }));
        objc::register_method(cls_av_fmt, "initWithCommonFormat:sampleRate:interleaved:channelLayout:",
            reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, uint64_t common, double sr, bool inter, void* layout) -> void* {
                return AVHelpers::init_format_with_layout(self, common, sr, inter, layout);
            }));
        objc::register_method(cls_av_fmt, "initStandardFormatWithSampleRate:channels:",
            reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, double sr, uint32_t ch) -> void* {
                return AVHelpers::init_format(self, 1, sr, false, audio::default_channel_layout(ch), nullptr);
            }));
        objc::register_method(cls_av_fmt, "initStandardFormatWithSampleRate:channelLayout:",
            reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, double sr, void* layout) -> void* {
                return AVHelpers::init_format_with_layout(self, 1, sr, false, layout);
            }));
        objc::register_method(cls_av_fmt, "sampleRate", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL) -> double {
            std::lock_guard lock(s_av_mtx);
            auto it = s_av_fmts.find(self);
            return it != s_av_fmts.end() ? it->second.sample_rate : 48000.0;
        }));
        objc::register_method(cls_av_fmt, "channelCount", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL) -> uint32_t {
            std::lock_guard lock(s_av_mtx);
            auto it = s_av_fmts.find(self);
            return it != s_av_fmts.end() ? it->second.layout.channels : 2;
        }));
        objc::register_method(cls_av_fmt, "commonFormat", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL) -> uint64_t {
            std::lock_guard lock(s_av_mtx);
            auto it = s_av_fmts.find(self);
            return it != s_av_fmts.end() ? it->second.common_format : 1ULL;
        }));
        objc::register_method(cls_av_fmt, "isInterleaved", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL) -> bool {
            std::lock_guard lock(s_av_mtx);
            auto it = s_av_fmts.find(self);
            return it != s_av_fmts.end() ? it->second.interleaved : false;
        }));
        objc::register_method(cls_av_fmt, "streamDescription", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL) -> const void* {
            static const CoreAudioASBD s_default{48000.0, 0x6C70636DU, 0x29U /* float|packed|non-interleaved */, 4, 1, 4, 2, 32, 0};
            std::lock_guard lock(s_av_mtx);
            auto it = s_av_fmts.find(self);
            return it != s_av_fmts.end() ? static_cast<const void*>(&it->second.asbd) : &s_default;
        }));
        objc::register_method(cls_av_fmt, "channelLayout", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL) -> void* {
            audio::ChannelLayoutDesc desc = s_stereo_desc;
            {
                std::lock_guard lock(s_av_mtx);
                auto it = s_av_fmts.find(self);
                if (it == s_av_fmts.end()) {
                    static objc::ObjcObject* s_stereo_obj = nullptr;
                    if (!s_stereo_obj) {
                        s_stereo_obj = objc::alloc_object(objc::lookup_class("AVAudioChannelLayout"), sizeof(objc::ObjcObject));
                        s_av_layouts[s_stereo_obj] = AVHelpers::make_layout(s_stereo_desc, nullptr);
                    }
                    return s_stereo_obj;
                }
                if (it->second.layout_obj) return it->second.layout_obj;
                desc = it->second.layout;
            }
            // Formats made from a channel count get a layout object of their own on first request.
            auto* obj = objc::alloc_object(objc::lookup_class("AVAudioChannelLayout"), sizeof(objc::ObjcObject));
            AVHelpers::register_layout(obj, AVHelpers::make_layout(desc, nullptr));
            std::lock_guard lock(s_av_mtx);
            auto it = s_av_fmts.find(self);
            if (it == s_av_fmts.end() || it->second.layout_obj) {
                void* existing = it != s_av_fmts.end() ? it->second.layout_obj : nullptr;
                s_av_layouts.erase(obj);
                objc::set_object_dtor(obj, nullptr);
                objc::release_object(obj);
                return existing;
            }
            it->second.layout_obj = obj;  // owned by the format, released by its dtor
            return obj;
        }));
    }
    if (auto* cls_wc = objc::lookup_class("NSWindowController")) {
        static std::unordered_map<void*, void*> wc_wins;
        objc::register_method(cls_wc, "initWithWindow:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, void* win) -> void* {
            if (self) wc_wins[self] = win;
            return self;
        }));
        objc::register_method(cls_wc, "setWindow:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, void* win) {
            if (self) wc_wins[self] = win;
        }));
        objc::register_method(cls_wc, "window", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL) -> void* {
            return (self && wc_wins.count(self)) ? wc_wins[self] : AppKitState::main_window();
        }));
    }
    if (auto* cls_cs = objc::lookup_class("NSCharacterSet")) {
        objc::register_class_method(cls_cs, "whitespaceAndNewlineCharacterSet", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL) -> void* {
            static objc::ObjcObject* ws = make_char_set(c, false, " \t\n\r\v\f");
            return ws;
        }));
        objc::register_class_method(cls_cs, "whitespaceCharacterSet", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL) -> void* {
            static objc::ObjcObject* ws = make_char_set(c, false, " \t");
            return ws;
        }));
        // The URL component sets (RFC 3986, as Foundation defines them). Unity makes the URL of a movie it reads
        // through its own resource loader with the path set; nil from here left the game without a URL to open.
        objc::register_class_method(cls_cs, "URLPathAllowedCharacterSet", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL) -> void* {
            static objc::ObjcObject* s = make_char_set(c, true, "-._~!$&'()*+,=:@/");
            return s;
        }));
        objc::register_class_method(cls_cs, "URLQueryAllowedCharacterSet", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL) -> void* {
            static objc::ObjcObject* s = make_char_set(c, true, "-._~!$&'()*+,;=:@/?");
            return s;
        }));
        objc::register_class_method(cls_cs, "URLFragmentAllowedCharacterSet", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL) -> void* {
            static objc::ObjcObject* s = make_char_set(c, true, "-._~!$&'()*+,;=:@/?");
            return s;
        }));
        objc::register_class_method(cls_cs, "URLHostAllowedCharacterSet", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL) -> void* {
            static objc::ObjcObject* s = make_char_set(c, true, "-._~!$&'()*+,;=:[]");
            return s;
        }));
        objc::register_class_method(cls_cs, "URLUserAllowedCharacterSet", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL) -> void* {
            static objc::ObjcObject* s = make_char_set(c, true, "-._~!$&'()*+,;=");
            return s;
        }));
        objc::register_class_method(cls_cs, "URLPasswordAllowedCharacterSet", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL) -> void* {
            static objc::ObjcObject* s = make_char_set(c, true, "-._~!$&'()*+,;=");
            return s;
        }));
        objc::register_method(cls_cs, "characterIsMember:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, uint16_t ch) -> bool {
            const CharSetObj* s = char_set_of(self);
            return s && s->has(ch);
        }));
        objc::register_method(cls_cs, "longCharacterIsMember:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, uint32_t ch) -> bool {
            const CharSetObj* s = char_set_of(self);
            return s && s->has(ch);
        }));
    }
    if (auto* cls_img = objc::lookup_class("NSImage")) {
        objc::register_method(cls_img, "initWithSize:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, NSPoint) -> void* { return self; }));
        objc::register_method(cls_img, "lockFocus", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) {}));
        objc::register_method(cls_img, "unlockFocus", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) {}));
        objc::register_method(cls_img, "drawInRect:fromRect:operation:fraction:respectFlipped:hints:",
            reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, NSRect, NSRect, uint64_t, double, bool, void*) {}));
    }
    objc::register_method(g_cls_nscursor, "initWithImage:hotSpot:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject* self, objc::SEL, void*, NSPoint) -> void* { return self; }));
    if (auto* cls_ev = objc::lookup_class("NSEvent")) {
        // Screen coordinates = window coordinates here (the window covers the screen); centre until a touch moves it.
        objc::register_class_method(cls_ev, "mouseLocation", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass*, objc::SEL) -> NSPoint {
            return current_mouse_location();
        }));
        objc::register_class_method(cls_ev, "setMouseCoalescingEnabled:", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass*, objc::SEL, bool) {}));
        // +[NSEvent eventWithCGEvent:]: a CGEvent here is an NSEvent already (cg_event_create*), the caller gets its own
        // reference, as from any autoreleased factory method.
        objc::register_class_method(cls_ev, "eventWithCGEvent:", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass*, objc::SEL, void* ev) -> void* {
            if (!ev) return nullptr;
            auto* e = static_cast<objc::ObjcObject*>(ev);
            objc::retain_object(e);
            return objc::autorelease_object(e);
        }));
        // Events made by input_next_event (touch scheme). The game's handlers read type, locationInWindow, deltaX / Y,
        // scrollingDeltaX / Y, modifierFlags and keyCode; the rest is what AppKit reports for a plain mouse / key.
        g_cls_nsevent = cls_ev;
        objc::register_method(cls_ev, "type", reinterpret_cast<objc::IMP>(+[](NSEventObj* e, objc::SEL) -> uint64_t { return e ? e->type : 0; }));
        objc::register_method(cls_ev, "locationInWindow", reinterpret_cast<objc::IMP>(+[](NSEventObj* e, objc::SEL) -> NSPoint {
            return e ? NSPoint{e->x, e->y} : NSPoint{0.0, 0.0};
        }));
        objc::register_method(cls_ev, "deltaX", reinterpret_cast<objc::IMP>(+[](NSEventObj* e, objc::SEL) -> double { return e ? e->dx : 0.0; }));
        objc::register_method(cls_ev, "deltaY", reinterpret_cast<objc::IMP>(+[](NSEventObj* e, objc::SEL) -> double { return e ? e->dy : 0.0; }));
        objc::register_method(cls_ev, "deltaZ", reinterpret_cast<objc::IMP>(+[](NSEventObj*, objc::SEL) -> double { return 0.0; }));
        objc::register_method(cls_ev, "scrollingDeltaX", reinterpret_cast<objc::IMP>(+[](NSEventObj* e, objc::SEL) -> double { return e ? e->sdx : 0.0; }));
        objc::register_method(cls_ev, "scrollingDeltaY", reinterpret_cast<objc::IMP>(+[](NSEventObj* e, objc::SEL) -> double { return e ? e->sdy : 0.0; }));
        // A wheel mouse (line steps), not a trackpad.
        objc::register_method(cls_ev, "hasPreciseScrollingDeltas", reinterpret_cast<objc::IMP>(+[](NSEventObj*, objc::SEL) -> bool { return false; }));
        objc::register_method(cls_ev, "isDirectionInvertedFromDevice", reinterpret_cast<objc::IMP>(+[](NSEventObj*, objc::SEL) -> bool { return false; }));
        objc::register_method(cls_ev, "phase", reinterpret_cast<objc::IMP>(+[](NSEventObj*, objc::SEL) -> uint64_t { return 0; }));
        objc::register_method(cls_ev, "momentumPhase", reinterpret_cast<objc::IMP>(+[](NSEventObj*, objc::SEL) -> uint64_t { return 0; }));
        objc::register_method(cls_ev, "modifierFlags", reinterpret_cast<objc::IMP>(+[](NSEventObj* e, objc::SEL) -> uint64_t { return e ? e->flags : 0; }));
        // +[NSEvent modifierFlags]: the modifier keys held now, whatever event is being handled. Unity 6's player asks
        // it on every mouse event (Valheim, log 2026-12-13 022054: unimplemented, so Shift / Control / Option read as up
        // there while the events themselves carried them).
        objc::register_class_method(cls_ev, "modifierFlags", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass*, objc::SEL) -> uint64_t {
            return cg_event_source_flags_state(0);
        }));
        objc::register_method(cls_ev, "keyCode", reinterpret_cast<objc::IMP>(+[](NSEventObj* e, objc::SEL) -> uint16_t { return e ? e->key_code : 0; }));
        objc::register_method(cls_ev, "isARepeat", reinterpret_cast<objc::IMP>(+[](NSEventObj* e, objc::SEL) -> bool { return e && e->repeat; }));
        // +[NSEvent pressedMouseButtons]: bit 0 left, bit 1 right, then the others, as MouseButton.
        objc::register_class_method(cls_ev, "pressedMouseButtons", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass*, objc::SEL) -> uint64_t {
            std::lock_guard lock(g_input_mtx);
            return g_mouse_buttons;
        }));
        objc::register_method(cls_ev, "buttonNumber", reinterpret_cast<objc::IMP>(+[](NSEventObj* e, objc::SEL) -> int64_t { return e ? e->button : 0; }));
        objc::register_method(cls_ev, "clickCount", reinterpret_cast<objc::IMP>(+[](NSEventObj* e, objc::SEL) -> int64_t {
            return e ? std::max<int64_t>(e->clicks, 1) : 1;
        }));
        objc::register_class_method(cls_ev, "doubleClickInterval", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass*, objc::SEL) -> double {
            return kDoubleClickSeconds;
        }));
        objc::register_method(cls_ev, "pressure", reinterpret_cast<objc::IMP>(+[](NSEventObj*, objc::SEL) -> float { return 1.0f; }));
        objc::register_method(cls_ev, "subtype", reinterpret_cast<objc::IMP>(+[](NSEventObj* e, objc::SEL) -> int16_t { return e ? e->subtype : 0; }));
        objc::register_method(cls_ev, "data1", reinterpret_cast<objc::IMP>(+[](NSEventObj* e, objc::SEL) -> int64_t { return e ? e->data1 : 0; }));
        objc::register_method(cls_ev, "data2", reinterpret_cast<objc::IMP>(+[](NSEventObj* e, objc::SEL) -> int64_t { return e ? e->data2 : 0; }));
        // +otherEventWithType:location:modifierFlags:timestamp:windowNumber:context:subtype:data1:data2: -- UE re-sends
        // key events it did not handle this way (FMacApplication::ResendEvent). data2 is passed on the stack.
        objc::register_class_method(cls_ev, "otherEventWithType:location:modifierFlags:timestamp:windowNumber:context:subtype:data1:data2:",
            reinterpret_cast<objc::IMP>(+[](objc::ObjcClass*, objc::SEL, uint64_t type, double x, double y, uint64_t flags,
                                            double ts, int64_t, void*, int16_t subtype, int64_t data1, int64_t data2) -> void* {
                auto* e = static_cast<NSEventObj*>(objc::alloc_object(g_cls_nsevent, sizeof(NSEventObj)));
                e->type = type;
                e->x = x;
                e->y = y;
                e->flags = flags;
                e->timestamp = ts;
                e->subtype = subtype;
                e->data1 = data1;
                e->data2 = data2;
                e->chars = e->chars_raw = key_string(0);
                return objc::autorelease_object(e);
            }));
        objc::register_method(cls_ev, "timestamp", reinterpret_cast<objc::IMP>(+[](NSEventObj* e, objc::SEL) -> double { return e ? e->timestamp : 0.0; }));
        objc::register_method(cls_ev, "windowNumber", reinterpret_cast<objc::IMP>(+[](NSEventObj*, objc::SEL) -> int64_t { return 1; }));
        // UE (FMacApplication::FindEventWindow) takes a key event's window only from here: nil = the key is dropped.
        objc::register_method(cls_ev, "window", reinterpret_cast<objc::IMP>(+[](NSEventObj*, objc::SEL) -> void* {
            return event_window(AppKitState::main_window());
        }));
        // Key text from the key code on a US layout (key_char; no IME), empty for other events.
        objc::register_method(cls_ev, "characters", reinterpret_cast<objc::IMP>(+[](NSEventObj* e, objc::SEL) -> void* {
            return e && e->chars ? e->chars : key_string(0);
        }));
        objc::register_method(cls_ev, "charactersIgnoringModifiers", reinterpret_cast<objc::IMP>(+[](NSEventObj* e, objc::SEL) -> void* {
            return e && e->chars_raw ? e->chars_raw : key_string(0);
        }));
    }
    // NSCursor: the game sets its own cursor images (initWithImage:hotSpot: + -set); there is no system cursor on
    // Android, so they are accepted and not drawn. +currentCursor is one constant object.
    objc::register_class_method(g_cls_nscursor, "currentCursor", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL) -> void* {
        static objc::ObjcObject* const s_cursor = objc::alloc_object(c, sizeof(objc::ObjcObject));
        return s_cursor;
    }));
    objc::register_class_method(g_cls_nscursor, "arrowCursor", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL) -> void* {
        static objc::ObjcObject* const s_cursor = objc::alloc_object(c, sizeof(objc::ObjcObject));
        return s_cursor;
    }));
    objc::register_method(g_cls_nscursor, "set", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) {}));
    objc::register_class_method(g_cls_nscursor, "hide", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass*, objc::SEL) { cursor_hide(); }));
    objc::register_class_method(g_cls_nscursor, "unhide", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass*, objc::SEL) { cursor_unhide(); }));
    // -[GameView keyDown:] hands text-input keys to [self inputContext] handleEvent:. No IME here: nil (the
    // message to nil does nothing), keys still reach the engine through keyDown: itself.
    objc::register_method(g_cls_nsview, "inputContext", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> void* { return nullptr; }));
    if (auto* cls_mx = objc::lookup_class("MXMetricManager")) {
        objc::register_class_method(cls_mx, "sharedManager", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL) -> void* {
            static objc::ObjcObject* mgr = objc::alloc_object(c, sizeof(objc::ObjcObject));
            return mgr;
        }));
        objc::register_method(cls_mx, "addSubscriber:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, void*) {}));
        objc::register_method(cls_mx, "removeSubscriber:", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, void*) {}));
    }

    if (auto* cls_nsdate = objc::lookup_class("NSDate")) {
        objc::register_class_method(cls_nsdate, "date",
            reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL) {
                auto* d = static_cast<NSDateObj*>(objc::alloc_object(c, sizeof(NSDateObj)));
                d->abs_time = reference_date_now();
                return static_cast<objc::ObjcObject*>(objc::autorelease_object(d));
            }));
        // +distantPast / +distantFuture are constants: one object each for the whole run, holding the creation
        // reference so a balanced retain / release by the caller never frees it. They used to allocate a new object
        // per call that nothing released ("ObjC objects" in log 225127: NSDate +1.0 per frame, 12 319 live after 8
        // minutes; an event-loop poll passes distantPast every frame).
        objc::register_class_method(cls_nsdate, "distantPast",
            reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL) {
                static objc::ObjcObject* const past = [c] {
                    auto* d = static_cast<NSDateObj*>(objc::alloc_object(c, sizeof(NSDateObj)));
                    d->abs_time = -63114076800.0;
                    return static_cast<objc::ObjcObject*>(d);
                }();
                return past;
            }));
        objc::register_class_method(cls_nsdate, "distantFuture",
            reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL) {
                static objc::ObjcObject* const future = [c] {
                    auto* d = static_cast<NSDateObj*>(objc::alloc_object(c, sizeof(NSDateObj)));
                    d->abs_time = 63114076800.0;
                    return static_cast<objc::ObjcObject*>(d);
                }();
                return future;
            }));
        objc::register_class_method(cls_nsdate, "dateWithTimeIntervalSinceNow:",
            reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL, double sec) {
                auto* d = static_cast<NSDateObj*>(objc::alloc_object(c, sizeof(NSDateObj)));
                d->abs_time = reference_date_now() + sec;
                return static_cast<objc::ObjcObject*>(objc::autorelease_object(d));
            }));
    }

    if (auto* cls_gc = objc::lookup_class("GCController")) {
        (void)cls_gc;
        register_virtual_game_controller();  // with the wireless discovery methods and their completion handler
    }

    if (auto* cls_ev = objc::lookup_class("NSEvent")) {
        objc::register_class_method(cls_ev, "addLocalMonitorForEventsMatchingMask:handler:",
            reinterpret_cast<objc::IMP>(+[](objc::ObjcClass*, objc::SEL, uint64_t mask, void* handler) -> void* {
                return add_local_event_monitor(mask, handler);
            }));
        objc::register_class_method(cls_ev, "removeMonitor:",
            reinterpret_cast<objc::IMP>(+[](objc::ObjcClass*, objc::SEL, void* handle) { remove_event_monitor(handle); }));
    }

    if (auto* cls_timer = objc::lookup_class("NSTimer")) {
        objc::register_class_method(cls_timer, "scheduledTimerWithTimeInterval:target:selector:userInfo:repeats:",
            reinterpret_cast<objc::IMP>(&nstimer_scheduled));
        objc::register_class_method(cls_timer, "timerWithTimeInterval:target:selector:userInfo:repeats:",
            reinterpret_cast<objc::IMP>(&nstimer_scheduled));
        objc::register_method(cls_timer, "invalidate",
            reinterpret_cast<objc::IMP>(+[](NSTimerObj* t, objc::SEL) { if (t) t->valid = false; }));
        objc::register_method(cls_timer, "isValid",
            reinterpret_cast<objc::IMP>(+[](NSTimerObj* t, objc::SEL) -> bool { return t && t->valid; }));
        objc::register_method(cls_timer, "userInfo",
            reinterpret_cast<objc::IMP>(+[](NSTimerObj* t, objc::SEL) -> void* { return t ? t->user_info : nullptr; }));
        objc::register_method(cls_timer, "fire",
            reinterpret_cast<objc::IMP>(+[](NSTimerObj* t, objc::SEL) {
                if (t && t->valid && t->target && t->selector) {
                    objc::mlr_objc_msgSend(t->target, t->selector, t);
                    if (!t->repeats) t->valid = false;
                }
            }));
    }

    if (auto* cls_rl = objc::lookup_class("NSRunLoop")) {
        auto get_rl = +[](objc::ObjcClass* c, objc::SEL) -> void* {
            if (!g_main_run_loop) g_main_run_loop = objc::alloc_object(c, sizeof(objc::ObjcObject));
            return g_main_run_loop;
        };
        objc::register_class_method(cls_rl, "mainRunLoop", reinterpret_cast<objc::IMP>(get_rl));
        objc::register_class_method(cls_rl, "currentRunLoop", reinterpret_cast<objc::IMP>(get_rl));
        objc::register_method(cls_rl, "addTimer:forMode:",
            reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, void*, void*) {}));
        objc::register_method(cls_rl, "runMode:beforeDate:",
            reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, void*, void*) -> bool {
                tick_run_loop_timers();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                return true;
            }));
    }

    g_ns_default_runloop_mode.isa = g_cls_nsstring;
    g_ns_common_modes.isa = g_cls_nsstring;
    g_ns_event_tracking_mode.isa = g_cls_nsstring;
    g_cocoa_err.isa = g_cls_nsstring;
    g_posix_err.isa = g_cls_nsstring;
    g_osstatus_err.isa = g_cls_nsstring;
    g_mach_err.isa = g_cls_nsstring;
    g_gc_ctrl_conn.isa = g_cls_nsstring;
    g_gc_ctrl_disc.isa = g_cls_nsstring;

    // Bind _OBJC_CLASS_$_* and _OBJC_METACLASS_$_* for all registered classes
    auto reg_cls = [&](const char* name) {
        if (auto* c = objc::lookup_class(name)) {
            resolver.register_host_symbol(std::string("_OBJC_CLASS_$_") + name, c);
            resolver.register_host_symbol(std::string("_OBJC_METACLASS_$_") + name, c->isa);
        }
    };
    for (const char* cname : {
             "NSString", "NSData", "NSMutableData", "NSArray", "NSMutableArray",
             "NSDictionary", "NSMutableDictionary", "NSNumber", "NSURL", "NSError",
             "NSProcessInfo", "NSFileManager", "NSNotificationCenter", "NSApplication",
             "NSScreen", "NSWindow", "NSView", "NSCursor", "NSWorkspace", "CAMetalLayer", "NSTrackingArea",
             "NSNotification",
             // register_virtual_game_controller's classes (Control imports GCXboxGamepad and GCMouse)
             "GCControllerElement", "GCControllerButtonInput", "GCControllerAxisInput", "GCControllerDirectionPad",
             "GCPhysicalInputProfile", "GCExtendedGamepad", "GCXboxGamepad", "GCMouse", "GCMouseInput",
             "GCDeviceCursor", "GCKeyboard", "GCKeyboardInput"}) {
        reg_cls(cname);
    }
    for (const char* cname : extra_classes) {
        reg_cls(cname);
    }

    auto reg_cf_str_ptr = [&](const char* lib, const char* sym, AppleCFConstantString* val) {
        auto** slot = new void*(val);
        resolver.register_host_library_symbol(lib, sym, slot);
    };
    auto reg_cf_new_str = [&](const char* lib, const char* sym, const char* text) {
        auto** slot = new void*(make_nsstring(text));
        resolver.register_host_library_symbol(lib, sym, slot);
    };
    auto reg_cf = [&](const char* name, auto ptr) {
        resolver.register_host_library_symbol("CoreFoundation", name, reinterpret_cast<void*>(ptr));
    };
    reg_cf("___CFConstantStringClassReference", g_cls_nsstring);
    reg_cf("_kCFAllocatorDefault", &g_cf_allocator_default);
    reg_cf("_kCFBooleanTrue", &g_cf_boolean_true_ptr);
    reg_cf("_kCFBooleanFalse", &g_cf_boolean_false_ptr);
    // The objects themselves: what a constant @YES / @NO literal (-fobjc-constant-literals) is bound to.
    reg_cf("___kCFBooleanTrue", g_cf_boolean_true_ptr);
    reg_cf("___kCFBooleanFalse", g_cf_boolean_false_ptr);
    reg_cf("_CFAllocatorGetDefault", +[]() -> void* { return &g_cf_allocator_default; });
    reg_cf("_CFStringCreateWithCString", &cf_string_create_cstr);
    reg_cf("_CFStringCreateWithBytes", &cf_string_create_bytes);
    reg_cf("_CFStringGetCStringPtr", &cf_string_get_cstr_ptr);
    reg_cf("_CFStringGetLength", &cf_string_get_length);
    reg_cf("_CFStringGetCString", &cf_string_get_cstr);
    reg_cf("_CFArrayCreate", &cf_array_create);
    reg_cf("_CFArrayGetCount", &cf_array_get_count);
    reg_cf("_CFArrayGetValueAtIndex", &cf_array_get_value);
    reg_cf("_CFArrayApplyFunction", &cf_array_apply);
    reg_cf("_CFDictionaryCreate", &cf_dict_create);
    reg_cf("_CFDictionaryGetValueIfPresent", &cf_dict_get_value_if_present);
    reg_cf("_CFRelease", &cf_release);
    reg_cf_str_ptr("CoreFoundation", "_NSDefaultRunLoopMode", &g_ns_default_runloop_mode);
    reg_cf_str_ptr("CoreFoundation", "_NSRunLoopCommonModes", &g_ns_common_modes);
    static_assert(sizeof(CFArrayObj) <= sizeof(g_empty_nsarray_storage), "CFArrayObj fits in g_empty_nsarray_storage");
    auto* empty_arr = new (g_empty_nsarray_storage) CFArrayObj{};
    empty_arr->isa = g_cls_nsarray;
    g_empty_nsarray_ptr = g_empty_nsarray_storage;
    reg_cf("___NSArray0__", &g_empty_nsarray_ptr);
    reg_cf("___NSArray0__struct", g_empty_nsarray_storage);
    // The empty-dictionary singleton behind @{} (a pointer variable: Unity's player loads it and then the pointer it
    // holds, UnityPlayer.dylib +0xdde974). An ordinary empty dictionary that is never freed.
    static void* s_empty_nsdict_ptr = cf_dict_create(nullptr, nullptr, nullptr, 0, nullptr, nullptr);
    reg_cf("___NSDictionary0__", &s_empty_nsdict_ptr);
    reg_cf("___NSDictionary0__struct", s_empty_nsdict_ptr);  // the object itself

    auto reg_fd = [&](const char* name, auto ptr) {
        resolver.register_host_library_symbol("Foundation", name, reinterpret_cast<void*>(ptr));
    };
    reg_fd("_NSLog", &darwin_nslog);
    reg_fd("_NSTemporaryDirectory", &foundation_temp_dir);
    reg_cf_str_ptr("Foundation", "_NSCocoaErrorDomain", &g_cocoa_err);
    reg_cf_str_ptr("Foundation", "_NSPOSIXErrorDomain", &g_posix_err);
    reg_cf_str_ptr("Foundation", "_NSOSStatusErrorDomain", &g_osstatus_err);
    reg_cf_str_ptr("Foundation", "_NSMachErrorDomain", &g_mach_err);
    reg_cf_new_str("Foundation", "_NSProcessInfoPerformanceProfileDidChangeNotification", "NSProcessInfoPerformanceProfileDidChangeNotification");

    auto reg_ak = [&](const char* name, auto ptr) {
        resolver.register_host_library_symbol("AppKit", name, reinterpret_cast<void*>(ptr));
    };
    reg_ak("_NSApp", &g_shared_app);
    reg_ak("_NSApplicationMain", &ns_application_main);
    reg_cf_str_ptr("AppKit", "_NSEventTrackingRunLoopMode", &g_ns_event_tracking_mode);

    auto reg_cg = [&](const char* name, auto ptr) {
        resolver.register_host_library_symbol("CoreGraphics", name, reinterpret_cast<void*>(ptr));
    };
    reg_cg("_CGMainDisplayID", &cg_main_display_id);
    reg_cg("_CGGetActiveDisplayList", &cg_get_active_display_list);
    reg_cg("_CGDisplayBounds", &cg_display_bounds);
    reg_cg("_CGDisplayPixelsWide", &cg_display_pixels_wide);
    reg_cg("_CGDisplayPixelsHigh", &cg_display_pixels_high);
    reg_cg("_CGDisplayIsBuiltin", &cg_display_is_builtin);
    reg_cg("_CGDisplayIsInMirrorSet", &cg_display_is_in_mirror_set);
    reg_cg("_CGDisplayVendorNumber", &cg_display_vendor);
    reg_cg("_CGDisplayModelNumber", &cg_display_model);
    reg_cg("_CGDisplaySerialNumber", &cg_display_serial);
    reg_cg("_CGDisplayCopyDisplayMode", &cg_display_copy_mode);
    reg_cg("_CGDisplayCopyAllDisplayModes", &cg_display_copy_all_modes);
    reg_cg("_CGDisplayModeGetWidth", &cg_mode_get_width);
    reg_cg("_CGDisplayModeGetPixelWidth", &cg_mode_get_width);
    reg_cg("_CGDisplayModeGetHeight", &cg_mode_get_height);
    reg_cg("_CGDisplayModeGetPixelHeight", &cg_mode_get_height);
    reg_cg("_CGDisplayModeGetRefreshRate", &cg_mode_get_refresh);
    reg_cg("_CGDisplayModeRelease", &cg_mode_release);
    reg_cg("_CGAssociateMouseAndMouseCursorPosition", &cg_associate_mouse);
    reg_cg("_CGWarpMouseCursorPosition", &cg_warp_mouse);
    // CGDisplayMoveCursorToPoint(display, point): the point is relative to the display; there is one display at the
    // origin (CGGetOnlineDisplayList), so it is the global point (SDL2's SDL_WarpMouseInWindow).
    reg_cg("_CGDisplayMoveCursorToPoint", +[](uint32_t, NSPoint p) -> int { return cg_warp_mouse(p); });
    reg_cg("_CGGetDisplaysWithPoint", &cg_get_displays_with_point);
    reg_cg("_CGGetDisplaysWithRect", &cg_get_displays_with_rect);
    reg_cg("_CGEventCreate", &cg_event_create);
    reg_cg("_CGEventCreateMouseEvent", &cg_event_create_mouse);
    reg_cg("_CGGetLastMouseDelta", &cg_get_last_mouse_delta);
    reg_cg("_CGEventGetLocation", &cg_event_get_location);
    reg_cg("_CGEventGetUnflippedLocation", &cg_event_get_unflipped_location);
    reg_cg("_CGEventSourceButtonState", &cg_event_source_button_state);
    reg_cg("_CGEventSourceFlagsState", &cg_event_source_flags_state);

    auto reg_io = [&](const char* name, auto ptr) {
        resolver.register_host_library_symbol("IOKit", name, reinterpret_cast<void*>(ptr));
    };
    reg_io("_kIOMainPortDefault", &g_io_main_port);
    // IOMainPort (macOS 12, the old name IOMasterPort): kern_return_t (mach_port_t bootstrap, mach_port_t* out). There
    // is no IOKit registry here, so the port is MACH_PORT_NULL, which IOKit itself accepts as "the default main port"
    // (kIOMainPortDefault is 0); the matching calls below find nothing on it. Called by UE's FMacCursor constructor
    // under @available(macOS 12) (Palworld 0x103ee9c88) to read the mouse acceleration from IOHIDSystem.
    reg_io("_IOMainPort", +[](uint32_t, uint32_t* out) -> int { if (out) *out = 0; return 0; });
    reg_io("_IOMasterPort", +[](uint32_t, uint32_t* out) -> int { if (out) *out = 0; return 0; });
    reg_io("_IOServiceMatching", +[](const char*) -> void* { return nullptr; });
    reg_io("_IOServiceGetMatchingServices", +[](uint32_t, void*, uint32_t* it) -> int { if (it) *it = 0; return 0; });
    reg_io("_IOIteratorNext", +[](uint32_t) -> uint32_t { return 0; });
    reg_io("_IOObjectRelease", +[](uint32_t) -> int { return 0; });

    reg_cf_str_ptr("GameController", "_GCControllerDidConnectNotification", &g_gc_ctrl_conn);
    reg_cf_str_ptr("GameController", "_GCControllerDidDisconnectNotification", &g_gc_ctrl_disc);
    // Compared with -[GCController productCategory] in -[GameApplicationDelegate assignControllerToPlayers]
    // (0x100031b84..): glyph set selection. Were unresolved (nil) before the virtual controller existed.
    reg_cf_new_str("GameController", "_GCProductCategoryDualSense", "DualSense");
    reg_cf_new_str("GameController", "_GCProductCategoryDualShock4", "DualShock 4");
    reg_cf_new_str("GameController", "_GCProductCategoryXboxOne", "Xbox One");
    reg_cf_new_str("GameController", "_GCMouseDidConnectNotification", "GCMouseDidConnectNotification");
    reg_cf_new_str("GameController", "_GCMouseDidDisconnectNotification", "GCMouseDidDisconnectNotification");
    // NSString constants of GameController and CoreHaptics, one string per name (Control's input.dylib, 0.1.67 log
    // 174258: it observed _GCControllerDidBecomeCurrentNotification while that import was a stub address, read 8 bytes
    // of code as the name and crashed in a static initializer).
    for (const char* sym : {"_GCControllerDidBecomeCurrentNotification", "_GCControllerDidStopBeingCurrentNotification",
                            "_GCHapticsLocalityLeftHandle", "_GCHapticsLocalityRightHandle",
                            "_GCHapticsLocalityDefault", "_GCHapticsLocalityAll", "_GCHapticsLocalityHandles",
                            "_GCHapticsLocalityLeftTrigger", "_GCHapticsLocalityRightTrigger",
                            "_GCHapticsLocalityTriggers"}) {
        resolver.register_host_library_symbol("GameController", sym, new void*(framework_string_constant(sym + 1)));
    }
    for (const char* sym : {"_CHHapticEventParameterIDHapticIntensity", "_CHHapticEventParameterIDHapticSharpness",
                            "_CHHapticEventParameterIDAttackTime", "_CHHapticEventParameterIDDecayTime",
                            "_CHHapticEventParameterIDReleaseTime", "_CHHapticEventParameterIDSustained",
                            "_CHHapticEventTypeHapticContinuous", "_CHHapticEventTypeHapticTransient",
                            "_CHHapticEventTypeAudioContinuous", "_CHHapticEventTypeAudioCustom",
                            "_CHHapticPatternKeyEvent", "_CHHapticPatternKeyEventDuration",
                            "_CHHapticPatternKeyEventParameters", "_CHHapticPatternKeyEventType",
                            "_CHHapticPatternKeyParameterID", "_CHHapticPatternKeyParameterValue",
                            "_CHHapticPatternKeyPattern", "_CHHapticPatternKeyTime", "_CHHapticPatternKeyVersion",
                            "_CHHapticPatternKeyParameterCurve", "_CHHapticPatternKeyParameterCurveControlPoints"}) {
        // The value Apple's CoreHaptics uses is the name without the prefix ("Event", "Time", "HapticIntensity", ...)
        // only for some keys; the names themselves are unique, which is all a dictionary key needs here.
        resolver.register_host_library_symbol("CoreHaptics", sym, new void*(framework_string_constant(sym + 1)));
    }
    reg_cf_new_str("AVFAudio", "_AVAudioEngineConfigurationChangeNotification", "AVAudioEngineConfigurationChangeNotification");
    reg_cf_new_str("Metal", "_MTLCommandBufferEncoderInfoErrorKey", "MTLCommandBufferEncoderInfoErrorKey");
    reg_cf_new_str("Metal", "_MTLCounterErrorDomain", "MTLCounterErrorDomain");
    reg_cf_new_str("Metal", "_MTLIOErrorDomain", "MTLIOErrorDomain");
    reg_cf_new_str("Metal", "_MTLLogStateErrorDomain", "MTLLogStateErrorDomain");
    reg_cf_new_str("Metal", "_MTLDeviceWasAddedNotification", "MTLDeviceWasAddedNotification");
    reg_cf_new_str("Metal", "_MTLDeviceRemovalRequestedNotification", "MTLDeviceRemovalRequestedNotification");
    reg_cf_new_str("Metal", "_MTLDeviceWasRemovedNotification", "MTLDeviceWasRemovedNotification");

    // Also expose NSBundle mainBundle path helper if needed
    objc::ObjcClass* cls_bundle = objc::register_class("NSBundle", nsobj);
    objc::register_class_method(cls_bundle, "mainBundle", reinterpret_cast<objc::IMP>(+[]() -> void* {
        static objc::ObjcObject* b = objc::alloc_object(objc::lookup_class("NSBundle"), sizeof(objc::ObjcObject));
        return b;
    }));
    objc::register_method(cls_bundle, "bundlePath", reinterpret_cast<objc::IMP>(&nsbundle_bundlePath));
    objc::register_method(cls_bundle, "resourcePath", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> void* {
        return make_nsstring(g_bundle_dir + "/Contents/Resources");
    }));
    // Project Zomboid (appbundler's JavaAppLauncher, 0.2.42): the bundled JRE is <bundle>/Contents/PlugIns/<JVMRuntime>;
    // with nil here the launcher dlopen'ed nothing and called strlen on a nil path.
    objc::register_method(cls_bundle, "builtInPlugInsPath", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> void* {
        return make_nsstring(g_bundle_dir + "/Contents/PlugIns");
    }));
    objc::register_method(cls_bundle, "executablePath",reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> void* {
        return make_nsstring(g_bundle_dir + "/Contents/MacOS/" + g_executable_name);
    }));
    objc::register_method(cls_bundle, "bundleIdentifier", reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL) -> void* {
        return make_nsstring(g_bundle_id);
    }));
    reg_cls("NSBundle");
}

// --- Main run loop access for other shims (engine modules: CFRunLoop sources, NSRunLoop of the main thread) ---
double reference_date_now() {
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) / 1e9 - kReferenceDateUnix;
}
void set_main_run_loop_extra_tick(void (*fn)()) { g_main_loop_extra_tick = fn; }
void set_nslog_observer(void (*fn)(const std::string&)) { g_nslog_observer.store(fn, std::memory_order_release); }
void set_open_url_sink(OpenUrlSink sink) { g_open_url_sink.store(sink, std::memory_order_release); }
void wake_main_run_loop_now() { wake_main_run_loop(); }
bool hold_frame_timer(int64_t period_ns) {
    if (!g_has_frame_timer.load(std::memory_order_relaxed)) return false;
    g_frame_hold_ns.store(period_ns, std::memory_order_relaxed);
    return true;
}
void main_run_loop_tick() {
    quit_if_asked_on_main();
    tick_run_loop_timers();
}
void main_run_loop_wait(int64_t wait_ms) {
    if (wait_ms > 0) wait_main_run_loop(wait_ms);
}

}  // namespace machlator::frameworks
