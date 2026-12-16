// IOKit HID: the virtual gamepad as a USB HID game pad (an Xbox 360 wired controller, the 360Controller driver's
// layout), for games that look for controllers with IOHIDManager instead of GameController.
//
// Evidence (The Long Dark, Unity + Rewired, 0.3.28 log 2026-12-12 16:47): UnityPlayer.dylib imports IOHIDQueue*,
// IOHIDValueGetElement, IOHIDElementGetDevice, IOHIDDeviceRegisterInputReportCallback and CFSetGetCount / GetValues /
// ApplyFunction, and the game's managed input code (Mono P/Invoke through dlopen of IOKit) makes its own HID manager:
// IOHIDManagerCreate, SetDeviceMatchingMultiple, RegisterDeviceMatchingCallback / RemovalCallback,
// ScheduleWithRunLoop(CFRunLoopGetCurrent, kCFRunLoopDefaultMode), Open. Until 0.3.28 that manager never had a device,
// so the game never saw the pad (the GameController controller it never asked for).
//
// The device: VID 0x045E PID 0x028E "Xbox 360 Wired Controller", usage Generic Desktop / Game Pad. Elements in the
// order and with the usages of the 360Controller driver's report descriptor (SDL's mapping for it: a:b0 b:b1 x:b2 y:b3
// LB:b4 RB:b5 LS:b6 RS:b7 start:b8 back:b9 guide:b10 dpad up/down/left/right:b11..b14, sticks X/Y and Rx/Ry signed
// 16-bit with +Y down, triggers Z / Rz 0..255), and a 20-byte input report in the XInput USB layout the descriptor
// describes (what Unity's Input System parses for "Xbox.*Wired Controller" on macOS). Output reports in the XInput
// rumble layout (00 08 00 big small ...) go to the rumble motors (frameworks::haptics_sink).
//
// The pad appears when the player first uses it (a hot-plug, as GCControllerDidConnectNotification is posted then),
// only when the game has a HID manager looking for game pads, and not when the game already reads the pad through
// GameController (UE4, Cyberpunk, Control: they would get every press twice). An engine module can have it shown from the
// start, for a library that reads controllers here and nowhere else (set_hid_game_hooks). Callbacks run on the run loops the game
// scheduled the manager / device / queue on (version-0 run loop sources of darwin_compat_shims), as IOKit does;
// IOHIDDeviceGetValue and the queues work from any thread.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <type_traits>
#include <unordered_set>
#include <vector>

#include "../core/logger.hpp"
#include "../objc/objc_runtime.hpp"
#include "darwin_compat_shims.hpp"
#include "frameworks_core.hpp"

extern "C" uint64_t darwin_mach_absolute_time();

namespace machlator::frameworks {
namespace {

constexpr const char* kTag = "MLR_HID";
constexpr int32_t kIOReturnSuccess = 0;
constexpr int32_t kIOReturnBadArgument = static_cast<int32_t>(0xE00002C2);
constexpr int32_t kIOReturnUnsupported = static_cast<int32_t>(0xE00002C7);

// IOHIDElementType / IOHIDElementCollectionType / IOHIDReportType / IOHIDValueScaleType.
constexpr uint32_t kTypeMisc = 1, kTypeButton = 2, kTypeCollection = 513;
constexpr uint32_t kCollectionApplication = 1;
constexpr uint32_t kReportInput = 0, kReportOutput = 1;
constexpr uint32_t kScaleCalibrated = 0, kScalePhysical = 1;

constexpr uint32_t kVendorId = 0x045E, kProductId = 0x028E, kVersion = 0x0114;
constexpr const char* kProductName = "Xbox 360 Wired Controller";
constexpr const char* kManufacturer = "Microsoft";
constexpr uint32_t kUsagePageDesktop = 0x01, kUsageGamePad = 0x05, kUsageJoystick = 0x04, kUsageMultiAxis = 0x08;
constexpr uint32_t kUsagePageButton = 0x09;
constexpr size_t kReportSize = 20;
constexpr uint32_t kLocationId = 0x14200000;

void log_once(const char* what, const void* caller) {
    static std::mutex s_mtx;
    static std::unordered_set<std::string> s_seen;
    {
        std::lock_guard lock(s_mtx);
        if (s_seen.size() > 512 || !s_seen.insert(what).second) return;
    }
    char where[48];
    if (const uint64_t vm = objc::game_vm_address(caller)) {
        std::snprintf(where, sizeof(where), "game vm 0x%llx", static_cast<unsigned long long>(vm));
    } else {
        std::snprintf(where, sizeof(where), "%p", caller);
    }
    MLR_LOGI(kTag, "%s (from %s; logged once)", what, where);
}
#define HID_ONCE(what) log_once(what, __builtin_return_address(0))

// --- CoreFoundation of the runtime, taken from the resolver at first use --------------------------------------------
loader::SymbolResolver* g_resolver = nullptr;
template <typename Fn>
Fn cf_fn(const char* name) {
    return g_resolver ? reinterpret_cast<Fn>(g_resolver->resolve("CoreFoundation", name, true)) : nullptr;
}
void* cf_number(int64_t v) {
    static auto create = cf_fn<void* (*)(void*, long, const void*)>("_CFNumberCreate");
    return create ? create(nullptr, 4 /* kCFNumberSInt64Type */, &v) : nullptr;
}
void* cf_data(const uint8_t* bytes, long len) {
    static auto create = cf_fn<void* (*)(void*, const uint8_t*, long)>("_CFDataCreate");
    return create ? create(nullptr, bytes, len) : nullptr;
}
const int g_retain_tag = 1;  // any non-NULL callbacks: the container retains its values
void* cf_array(const std::vector<void*>& items) {
    static auto create = cf_fn<void* (*)(void*, const void**, long, const void*)>("_CFArrayCreate");
    return create ? create(nullptr, const_cast<const void**>(items.data()), static_cast<long>(items.size()), &g_retain_tag)
                  : nullptr;
}
void* cf_dict(const std::vector<void*>& keys, const std::vector<void*>& values) {
    static auto create = cf_fn<void* (*)(void*, const void**, const void**, long, const void*, const void*)>(
        "_CFDictionaryCreate");
    return create ? create(nullptr, const_cast<const void**>(keys.data()), const_cast<const void**>(values.data()),
                           static_cast<long>(keys.size()), &g_retain_tag, &g_retain_tag)
                  : nullptr;
}
const void* dict_get(const void* dict, const char* key) {
    static auto get = cf_fn<const void* (*)(const void*, const void*)>("_CFDictionaryGetValue");
    if (!dict || !get || cf_kind_of(dict) != CfKind::kDictionary) return nullptr;
    void* k = cf_make_string(key);
    const void* v = get(dict, k);
    objc::release_object(static_cast<objc::ObjcObject*>(k));
    return v;
}
long array_count(const void* a) {
    static auto count = cf_fn<long (*)(const void*)>("_CFArrayGetCount");
    return (a && count && cf_kind_of(a) == CfKind::kArray) ? count(a) : 0;
}
const void* array_at(const void* a, long i) {
    static auto at = cf_fn<const void* (*)(const void*, long)>("_CFArrayGetValueAtIndex");
    return at ? at(a, i) : nullptr;
}
bool number_of(const void* obj, int64_t* out) {
    CfNumberValue v;
    if (!obj || !cf_number_value(obj, &v)) return false;
    *out = v.is_float ? static_cast<int64_t>(v.f) : v.i;
    return true;
}
bool number_of(const void* obj, double* out) {
    CfNumberValue v;
    if (!obj || !cf_number_value(obj, &v)) return false;
    *out = v.is_float ? v.f : (v.is_unsigned ? static_cast<double>(static_cast<uint64_t>(v.i)) : static_cast<double>(v.i));
    return true;
}
void release(void* obj) {
    if (obj) objc::release_object(static_cast<objc::ObjcObject*>(obj));
}
void retain(void* obj) {
    if (obj) objc::retain_object(static_cast<objc::ObjcObject*>(obj));
}

// --- Objects -----------------------------------------------------------------------------------------------------
objc::ObjcClass* g_cls_manager = nullptr;
objc::ObjcClass* g_cls_device = nullptr;
objc::ObjcClass* g_cls_element = nullptr;
objc::ObjcClass* g_cls_value = nullptr;
objc::ObjcClass* g_cls_queue = nullptr;
objc::ObjcClass* g_cls_set = nullptr;
constexpr uint64_t kTypeIdSet = 0x111, kTypeIdManager = 0x112, kTypeIdDevice = 0x113, kTypeIdElement = 0x114,
                   kTypeIdValue = 0x115, kTypeIdQueue = 0x116;

struct ElementObj : objc::ObjcObject {
    uint32_t cookie = 0, type = 0, collection_type = 0, page = 0, usage = 0;
    int32_t lmin = 0, lmax = 0;
    uint32_t report_size = 0, bit_offset = 0;
    ElementObj* parent = nullptr;
    void* children = nullptr;               // CFArray (collection), Get rule
    std::map<std::string, void*> props;     // IOHIDElementSetProperty (calibration), retained
    int64_t value = 0;                      // current integer value
    void* value_obj = nullptr;              // IOHIDDeviceGetValue's answer (Get rule), the one before kept alive too
    void* value_obj_old = nullptr;
};

struct ValueObj : objc::ObjcObject {
    ElementObj* element = nullptr;
    int64_t value = 0;
    uint64_t timestamp = 0;
    uint32_t length = 0;
    uint8_t bytes[8] = {};
};

struct SetObj : objc::ObjcObject {
    std::vector<void*> items;  // retained
    ~SetObj() {
        for (void* o : items) release(o);
    }
};

// A run loop source per object, added to every run loop the game scheduled the object on.
struct Scheduled {
    void* source = nullptr;
    std::vector<std::pair<void*, void*>> loops;  // (run loop, mode)
};
void schedule(Scheduled& s, void* owner, void (*perform)(void*), void* rl, void* mode, bool add) {
    if (!rl) return;
    if (!s.source) s.source = rl_source_create_host(owner, perform);
    if (!s.source) return;
    auto it = std::find(s.loops.begin(), s.loops.end(), std::make_pair(rl, mode));
    if (add && it == s.loops.end()) {
        s.loops.emplace_back(rl, mode);
        rl_source_schedule_host(rl, s.source, mode, true);
    } else if (!add && it != s.loops.end()) {
        s.loops.erase(it);
        rl_source_schedule_host(rl, s.source, mode, false);
    }
}
void signal_sched(const Scheduled& s) {
    if (s.source && !s.loops.empty()) rl_source_signal_host(s.source);
}

using DeviceCallback = void (*)(void* ctx, int32_t result, void* sender, void* device);
using ValueCallback = void (*)(void* ctx, int32_t result, void* sender, void* value);
using ReportCallback = void (*)(void* ctx, int32_t result, void* sender, uint32_t type, uint32_t id, uint8_t* report,
                                long len);
using ReportTsCallback = void (*)(void* ctx, int32_t result, void* sender, uint32_t type, uint32_t id, uint8_t* report,
                                  long len, uint64_t ts);
using SimpleCallback = void (*)(void* ctx, int32_t result, void* sender);

constexpr size_t kPendingCap = 512;
using Report = std::array<uint8_t, kReportSize>;

struct ManagerObj : objc::ObjcObject {
    bool match_all = true;
    std::vector<void*> criteria;  // matching dictionaries, retained
    DeviceCallback match_cb = nullptr, removal_cb = nullptr;
    void* match_ctx = nullptr;
    void* removal_ctx = nullptr;
    ValueCallback value_cb = nullptr;
    void* value_ctx = nullptr;
    ReportCallback report_cb = nullptr;
    ReportTsCallback report_ts_cb = nullptr;
    void* report_ctx = nullptr;
    bool open = false;
    bool announced = false;  // the matching callback has been given the device
    Scheduled sched;
    std::deque<ValueObj*> values;  // +1 each
    std::deque<Report> reports;
    Report report_buf{};
    ~ManagerObj();
};

struct QueueObj : objc::ObjcObject {
    long depth = 8;
    bool started = false;
    std::vector<ElementObj*> elements;
    std::deque<ValueObj*> values;  // +1 each
    SimpleCallback cb = nullptr;
    void* cb_ctx = nullptr;
    Scheduled sched;
    ~QueueObj();
};

struct DeviceObj : objc::ObjcObject {
    std::vector<ElementObj*> elements;  // [0] is the application collection
    std::map<std::string, void*> props;  // created once, Get rule
    ValueCallback value_cb = nullptr;
    void* value_ctx = nullptr;
    ReportCallback report_cb = nullptr;
    ReportTsCallback report_ts_cb = nullptr;
    void* report_ctx = nullptr;
    uint8_t* report_user = nullptr;  // the caller's buffer
    long report_user_len = 0;
    Scheduled sched;
    std::deque<ValueObj*> values;
    std::deque<Report> reports;
    Report report{};  // current input report
};

std::mutex g_mtx;  // everything below; never held while a callback of the game runs
std::condition_variable g_queue_cv;
DeviceObj* g_device = nullptr;
bool g_attached = false;
std::vector<ManagerObj*> g_managers;  // alive ones (unretained; removed by their dtor)
std::vector<QueueObj*> g_queues;
std::atomic<bool> g_gc_skip_logged{false};
std::atomic<bool> g_pad_present{false};  // set_gamepad_present
std::atomic<bool (*)(const void*)> g_pad_from_start{nullptr};
std::atomic<void (*)(const void*)> g_values_taken{nullptr};
// For the log: what became of the values since the last line about it. Under g_mtx.
struct ValueCounts {
    uint32_t queued = 0, taken = 0, lost = 0, to_callbacks = 0;
    int64_t line_ns = 0;
} g_counts;
int64_t steady_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// --- The device's description -----------------------------------------------------------------------------------
// Report bit 16 on: the XInput wButtons word, then LT, RT, LX, LY, RX, RY.
struct ButtonDef {
    uint32_t vgp;    // VirtualGamepadButton
    uint32_t usage;  // button usage (1-based, = SDL index + 1)
    uint32_t bit;    // bit of the report
};
constexpr ButtonDef kButtons[] = {
    {kVgpDpadUp, 12, 16},  {kVgpDpadDown, 13, 17},     {kVgpDpadLeft, 14, 18},      {kVgpDpadRight, 15, 19},
    {kVgpMenu, 9, 20},     {kVgpOptions, 10, 21},      {kVgpLeftThumbstickButton, 7, 22},
    {kVgpRightThumbstickButton, 8, 23},                {kVgpLeftShoulder, 5, 24},   {kVgpRightShoulder, 6, 25},
    {kVgpHome, 11, 26},    {kVgpA, 1, 28},             {kVgpB, 2, 29},              {kVgpX, 3, 30},
    {kVgpY, 4, 31},
};
constexpr size_t kButtonCount = sizeof(kButtons) / sizeof(kButtons[0]);
enum AxisIndex { kAxLT = 0, kAxRT, kAxLX, kAxLY, kAxRX, kAxRY, kAxisCount };
struct AxisDef {
    uint32_t usage, bit, size;
    int32_t lmin, lmax;
};
constexpr AxisDef kAxes[kAxisCount] = {
    {0x32, 32, 8, 0, 255},  {0x35, 40, 8, 0, 255},
    {0x30, 48, 16, -32768, 32767}, {0x31, 64, 16, -32768, 32767},
    {0x33, 80, 16, -32768, 32767}, {0x34, 96, 16, -32768, 32767},
};

// The report descriptor of that layout (kIOHIDReportDescriptorKey).
constexpr uint8_t kDescriptor[] = {
    0x05, 0x01, 0x09, 0x05, 0xA1, 0x01,              // Generic Desktop, Game Pad, Collection (Application)
    0x75, 0x08, 0x95, 0x02, 0x81, 0x01,              //   2 bytes constant: report type, length
    0x05, 0x09, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01,  //   Button page, logical 0..1, 1 bit
    0x09, 0x0C, 0x09, 0x0D, 0x09, 0x0E, 0x09, 0x0F,  //   dpad up, down, left, right
    0x09, 0x09, 0x09, 0x0A, 0x09, 0x07, 0x09, 0x08,  //   start, back, left stick, right stick
    0x09, 0x05, 0x09, 0x06, 0x09, 0x0B,              //   LB, RB, guide
    0x95, 0x0B, 0x81, 0x02,                          //   11 x Input (Data, Var, Abs)
    0x95, 0x01, 0x81, 0x01,                          //   1 bit constant
    0x09, 0x01, 0x09, 0x02, 0x09, 0x03, 0x09, 0x04,  //   A, B, X, Y
    0x95, 0x04, 0x81, 0x02,                          //   4 x Input
    0x05, 0x01, 0x15, 0x00, 0x26, 0xFF, 0x00,        //   Generic Desktop, logical 0..255
    0x75, 0x08, 0x95, 0x01, 0x09, 0x32, 0x81, 0x02,  //   Z (left trigger)
    0x09, 0x35, 0x81, 0x02,                          //   Rz (right trigger)
    0x16, 0x00, 0x80, 0x26, 0xFF, 0x7F, 0x75, 0x10,  //   logical -32768..32767, 16 bits
    0x09, 0x30, 0x81, 0x02, 0x09, 0x31, 0x81, 0x02,  //   X, Y (left stick, +Y down)
    0x09, 0x33, 0x81, 0x02, 0x09, 0x34, 0x81, 0x02,  //   Rx, Ry (right stick)
    0x75, 0x08, 0x95, 0x06, 0x81, 0x01,              //   6 bytes constant
    0xC0,                                            // End Collection
};

ElementObj* new_element(uint32_t cookie, uint32_t type, uint32_t page, uint32_t usage, int32_t lmin, int32_t lmax,
                        uint32_t size, uint32_t bit) {
    auto* e = objc::make_object<ElementObj>(g_cls_element);
    e->cookie = cookie;
    e->type = type;
    e->page = page;
    e->usage = usage;
    e->lmin = lmin;
    e->lmax = lmax;
    e->report_size = size;
    e->bit_offset = bit;
    return e;
}

ValueObj* new_value(ElementObj* e, int64_t v, uint64_t ts) {
    auto* val = objc::make_object<ValueObj>(g_cls_value);
    val->element = e;
    val->value = v;
    val->timestamp = ts;
    val->length = e ? (e->report_size + 7) / 8 : 0;
    std::memcpy(val->bytes, &v, std::min<size_t>(sizeof(v), sizeof(val->bytes)));
    return val;
}

// Under g_mtx: the device object (not yet shown to the game: g_attached).
DeviceObj* device_locked() {
    if (g_device) return g_device;
    auto* d = objc::make_object<DeviceObj>(g_cls_device);
    auto* app = new_element(1, kTypeCollection, kUsagePageDesktop, kUsageGamePad, 0, 0, 0, 0);
    app->collection_type = kCollectionApplication;
    d->elements.push_back(app);
    uint32_t cookie = 2;
    for (const ButtonDef& b : kButtons) {
        d->elements.push_back(new_element(cookie++, kTypeButton, kUsagePageButton, b.usage, 0, 1, 1, b.bit));
    }
    for (const AxisDef& a : kAxes) {
        d->elements.push_back(new_element(cookie++, kTypeMisc, kUsagePageDesktop, a.usage, a.lmin, a.lmax, a.size, a.bit));
    }
    std::vector<void*> kids;
    for (size_t i = 1; i < d->elements.size(); ++i) {
        d->elements[i]->parent = app;
        kids.push_back(d->elements[i]);
    }
    app->children = cf_array(kids);
    const uint64_t ts = darwin_mach_absolute_time();
    for (ElementObj* e : d->elements) {
        if (e->type != kTypeCollection) e->value_obj = new_value(e, 0, ts);
    }
    d->report[1] = static_cast<uint8_t>(kReportSize);

    auto num = [](int64_t v) { return cf_number(v); };
    d->props["Transport"] = cf_make_string("USB");
    d->props["VendorID"] = num(kVendorId);
    d->props["VendorIDSource"] = num(0);
    d->props["ProductID"] = num(kProductId);
    d->props["VersionNumber"] = num(kVersion);
    d->props["Manufacturer"] = cf_make_string(kManufacturer);
    d->props["Product"] = cf_make_string(kProductName);
    d->props["SerialNumber"] = cf_make_string("MLR0000001");
    d->props["CountryCode"] = num(0);
    d->props["LocationID"] = num(kLocationId);
    d->props["UniqueID"] = num(0x100000A01);
    d->props["PrimaryUsagePage"] = num(kUsagePageDesktop);
    d->props["PrimaryUsage"] = num(kUsageGamePad);
    // No "DeviceUsagePage" / "DeviceUsage" of the device itself: IOKit publishes that pair only inside
    // DeviceUsagePairs (IOHIDDevice::publishProperties), and IOHIDDeviceGetProperty answers NULL for them. Up to 0.3.55
    // the virtual pad had both, and Unity crashed on the first pad button (Hollow Knight: Silksong, logs of 2026-12-13):
    // its IOHIDDevice_GetUsage reads "DeviceUsage" with CFNumberGetValue(kCFNumberLongType) into a 4-byte variable (seen
    // in UnityPlayer 2020.3.12: `str wzr, [sp, #0xc]` ... `add x2, sp, #0xc; mov w1, #0xa`), and the upper half of the
    // 8 bytes lands on the saved x20 next to it: the caller's "joystick %d button %d" came back as 0x7900000000 and went
    // to sprintf as the format. With no such property the function writes nothing and Unity asks for PrimaryUsage,
    // whose variable is 8 bytes.
    d->props["MaxInputReportSize"] = num(kReportSize);
    d->props["MaxOutputReportSize"] = num(8);
    d->props["MaxFeatureReportSize"] = num(0);
    d->props["ReportInterval"] = num(4000);
    d->props["BuiltIn"] = num(0);
    d->props["ReportDescriptor"] = cf_data(kDescriptor, sizeof(kDescriptor));
    {
        void* k1 = cf_make_string("DeviceUsagePage");
        void* k2 = cf_make_string("DeviceUsage");
        void* v1 = num(kUsagePageDesktop);
        void* v2 = num(kUsageGamePad);
        void* pair = cf_dict({k1, k2}, {v1, v2});
        d->props["DeviceUsagePairs"] = cf_array({pair});
        for (void* o : {k1, k2, v1, v2, pair}) release(o);
    }
    g_device = d;
    return d;
}

// Whether a matching dictionary takes the device (unknown keys are logged and do not count against it).
bool dict_matches(const void* dict) {
    if (!dict) return true;
    auto num_is = [&](const char* key, int64_t want, bool* known) {
        const void* v = dict_get(dict, key);
        if (!v) return true;
        *known = true;
        int64_t n = 0;
        return number_of(v, &n) && n == want;
    };
    bool known = false;
    bool ok = true;
    const void* page = dict_get(dict, "DeviceUsagePage");
    const void* usage = dict_get(dict, "DeviceUsage");
    if (page || usage) {
        known = true;
        int64_t p = kUsagePageDesktop, u = kUsageGamePad;
        if (page && !number_of(page, &p)) ok = false;
        if (usage && !number_of(usage, &u)) ok = false;
        ok = ok && p == kUsagePageDesktop && (!usage || u == kUsageGamePad);
    }
    ok = ok && num_is("PrimaryUsagePage", kUsagePageDesktop, &known);
    ok = ok && num_is("PrimaryUsage", kUsageGamePad, &known);
    ok = ok && num_is("VendorID", kVendorId, &known);
    ok = ok && num_is("ProductID", kProductId, &known);
    if (const void* t = dict_get(dict, "Transport")) {
        known = true;
        ok = ok && cf_string_utf8(t) == "USB";
    }
    if (!known) HID_ONCE("IOHIDManager matching dictionary without a key known here: taken as matching every device");
    return ok;
}
bool manager_matches(const ManagerObj* m) {
    if (m->match_all) return true;
    for (void* d : m->criteria) {
        if (dict_matches(d)) return true;
    }
    return false;
}
// Whether the manager looks for game controllers at all (and not only for keyboards / mice): the pad is shown only then.
bool manager_wants_pads(const ManagerObj* m) {
    if (m->match_all) return true;
    for (void* d : m->criteria) {
        const void* page = dict_get(d, "DeviceUsagePage");
        const void* usage = dict_get(d, "DeviceUsage");
        if (!page) page = dict_get(d, "PrimaryUsagePage");
        if (!usage) usage = dict_get(d, "PrimaryUsage");
        int64_t p = -1, u = -1;
        if (page) number_of(page, &p);
        if (usage) number_of(usage, &u);
        if (p == kUsagePageDesktop && (u == kUsageGamePad || u == kUsageJoystick || u == kUsageMultiAxis)) return true;
        if (dict_matches(d) && (dict_get(d, "VendorID") || dict_get(d, "ProductID"))) return true;
    }
    return false;
}

// --- Delivery on the scheduled run loops -------------------------------------------------------------------------
void manager_perform(void* info) {
    auto* m = static_cast<ManagerObj*>(info);
    retain(m);
    DeviceCallback match = nullptr;
    void* match_ctx = nullptr;
    std::deque<ValueObj*> values;
    std::deque<Report> reports;
    ValueCallback vcb = nullptr;
    ReportCallback rcb = nullptr;
    ReportTsCallback rtcb = nullptr;
    void *vctx = nullptr, *rctx = nullptr;
    DeviceObj* dev = nullptr;
    {
        std::lock_guard lock(g_mtx);
        dev = g_device;
        if (g_attached && !m->announced && manager_matches(m)) {
            m->announced = true;
            match = m->match_cb;
            match_ctx = m->match_ctx;
        }
        values.swap(m->values);
        reports.swap(m->reports);
        vcb = m->value_cb;
        vctx = m->value_ctx;
        rcb = m->report_cb;
        rtcb = m->report_ts_cb;
        rctx = m->report_ctx;
    }
    if (match) {
        MLR_LOGI(kTag, "IOHIDManager %p: device matching callback with the virtual pad %p (%s)", m, dev, kProductName);
        objc::AutoreleasePoolScope pool;
        match(match_ctx, kIOReturnSuccess, m, dev);
    }
    for (ValueObj* v : values) {
        if (vcb) vcb(vctx, kIOReturnSuccess, dev, v);
        release(v);
    }
    for (Report& r : reports) {
        m->report_buf = r;
        if (rcb) rcb(rctx, kIOReturnSuccess, dev, kReportInput, 0, m->report_buf.data(), kReportSize);
        if (rtcb) rtcb(rctx, kIOReturnSuccess, dev, kReportInput, 0, m->report_buf.data(), kReportSize,
                       darwin_mach_absolute_time());
    }
    release(m);
}

void device_perform(void* info) {
    auto* d = static_cast<DeviceObj*>(info);
    std::deque<ValueObj*> values;
    std::deque<Report> reports;
    ValueCallback vcb = nullptr;
    ReportCallback rcb = nullptr;
    ReportTsCallback rtcb = nullptr;
    void *vctx = nullptr, *rctx = nullptr;
    uint8_t* buf = nullptr;
    long buf_len = 0;
    {
        std::lock_guard lock(g_mtx);
        values.swap(d->values);
        reports.swap(d->reports);
        vcb = d->value_cb;
        vctx = d->value_ctx;
        rcb = d->report_cb;
        rtcb = d->report_ts_cb;
        rctx = d->report_ctx;
        buf = d->report_user;
        buf_len = d->report_user_len;
    }
    for (ValueObj* v : values) {
        if (vcb) vcb(vctx, kIOReturnSuccess, d, v);
        release(v);
    }
    if (buf && buf_len > 0) {
        for (Report& r : reports) {
            const long n = std::min<long>(buf_len, static_cast<long>(kReportSize));
            std::memcpy(buf, r.data(), static_cast<size_t>(n));
            if (rcb) rcb(rctx, kIOReturnSuccess, d, kReportInput, 0, buf, n);
            if (rtcb) rtcb(rctx, kIOReturnSuccess, d, kReportInput, 0, buf, n, darwin_mach_absolute_time());
        }
    }
}

void queue_perform(void* info) {
    auto* q = static_cast<QueueObj*>(info);
    SimpleCallback cb = nullptr;
    void* ctx = nullptr;
    {
        std::lock_guard lock(g_mtx);
        if (q->values.empty()) return;
        cb = q->cb;
        ctx = q->cb_ctx;
    }
    if (!cb) return;
    cb(ctx, kIOReturnSuccess, q);
    if (auto* hook = g_values_taken.load(std::memory_order_acquire)) hook(reinterpret_cast<const void*>(cb));
}

template <typename T>
void push_capped(std::deque<T>& dq, T item, size_t cap) {
    if constexpr (std::is_pointer_v<T>) {
        while (dq.size() >= cap) {
            release(dq.front());
            dq.pop_front();
            ++g_counts.lost;
        }
    } else {
        while (dq.size() >= cap) dq.pop_front();
    }
    dq.push_back(item);
}

// --- Input from the Android side ---------------------------------------------------------------------------------
int64_t axis_value(const AxisDef& a, float v) {
    if (!std::isfinite(v)) v = 0.0f;
    const double span = a.lmin < 0 ? 32767.0 : static_cast<double>(a.lmax);
    const double x = std::clamp(static_cast<double>(v), a.lmin < 0 ? -1.0 : 0.0, 1.0);
    return std::clamp<int64_t>(std::lround(x * span), a.lmin, a.lmax);
}

void put_bits(Report& r, uint32_t bit, uint32_t size, int64_t v) {
    for (uint32_t i = 0; i < size; ++i) {
        const uint32_t b = bit + i;
        if ((static_cast<uint64_t>(v) >> i) & 1u) {
            r[b / 8] = static_cast<uint8_t>(r[b / 8] | (1u << (b % 8)));
        } else {
            r[b / 8] = static_cast<uint8_t>(r[b / 8] & ~(1u << (b % 8)));
        }
    }
}

}  // namespace

void hid_gamepad_feed(const VirtualGamepadState& st) {
    if (!g_cls_device) return;  // not registered (Cyberpunk's set)
    // Element values of this state.
    int64_t nv[kButtonCount + kAxisCount];
    for (size_t i = 0; i < kButtonCount; ++i) nv[i] = (st.buttons >> kButtons[i].vgp) & 1u;
    const float axes[kAxisCount] = {st.lt, st.rt, st.lx, -st.ly, st.rx, -st.ry};  // HID: +Y down
    for (int a = 0; a < kAxisCount; ++a) nv[kButtonCount + a] = axis_value(kAxes[a], axes[a]);
    bool any = st.buttons != 0;
    for (int a = 0; a < kAxisCount; ++a) any = any || std::llabs(nv[kButtonCount + a]) > (kAxes[a].lmin < 0 ? 8000 : 30);

    std::vector<const Scheduled*> to_signal;
    {
        std::lock_guard lock(g_mtx);
        DeviceObj* d = device_locked();
        if (!g_attached) {
            if (!any) return;
            bool wanted = false;
            for (ManagerObj* m : g_managers) wanted = wanted || manager_wants_pads(m);
            if (!wanted) return;
            if (gc_gamepad_read_by_game()) {
                if (!g_gc_skip_logged.exchange(true)) {
                    MLR_LOGI(kTag, "Virtual pad not shown as a HID device: the game reads it through GameController");
                }
                return;
            }
            g_attached = true;
            MLR_LOGI(kTag, "Virtual pad attached as a HID game pad: %s (VID 0x%04X PID 0x%04X), %zu manager(s)",
                     kProductName, kVendorId, kProductId, g_managers.size());
            for (ManagerObj* m : g_managers) {
                if (manager_matches(m)) to_signal.push_back(&m->sched);
            }
        }
        const uint64_t ts = darwin_mach_absolute_time();
        bool changed = false;
        for (size_t i = 0; i < kButtonCount + kAxisCount; ++i) {
            ElementObj* e = d->elements[1 + i];
            if (e->value == nv[i]) continue;
            changed = true;
            e->value = nv[i];
            put_bits(d->report, e->bit_offset, e->report_size, nv[i]);
            release(e->value_obj_old);
            e->value_obj_old = e->value_obj;
            e->value_obj = new_value(e, nv[i], ts);
            for (ManagerObj* m : g_managers) {
                if (!m->value_cb || !m->announced || !m->open) continue;
                push_capped(m->values, new_value(e, nv[i], ts), kPendingCap);
                ++g_counts.to_callbacks;
            }
            if (d->value_cb) push_capped(d->values, new_value(e, nv[i], ts), kPendingCap);
            for (QueueObj* q : g_queues) {
                if (!q->started || std::find(q->elements.begin(), q->elements.end(), e) == q->elements.end()) continue;
                push_capped(q->values, new_value(e, nv[i], ts), static_cast<size_t>(std::max<long>(q->depth, 1)));
                ++g_counts.queued;
                to_signal.push_back(&q->sched);
            }
        }
        if (changed) {
            for (ManagerObj* m : g_managers) {
                if ((m->report_cb || m->report_ts_cb) && m->announced && m->open) push_capped(m->reports, d->report, kPendingCap);
                if ((m->value_cb || m->report_cb || m->report_ts_cb) && m->announced && m->open) to_signal.push_back(&m->sched);
            }
            if (d->report_cb || d->report_ts_cb) push_capped(d->reports, d->report, kPendingCap);
            if (d->value_cb || d->report_cb || d->report_ts_cb) to_signal.push_back(&d->sched);
        }
        // Every half minute of use, and first after five seconds of it: does the game take what it is offered?
        if (changed) {
            const int64_t now = steady_ns();
            if (g_counts.line_ns == 0) g_counts.line_ns = now + 5'000'000'000LL;
            if (now >= g_counts.line_ns) {
                MLR_LOGI(kTag, "Virtual pad so far: %u values put into %zu queue(s) of the game, %u of them taken by it, %u "
                         "pushed out by newer ones; %u to value callbacks", g_counts.queued, g_queues.size(), g_counts.taken,
                         g_counts.lost, g_counts.to_callbacks);
                g_counts.line_ns = now + 30'000'000'000LL;
            }
        }
        // Signalled under the lock: the Scheduled entries live in objects the lock keeps in their tables.
        for (const Scheduled* s : to_signal) signal_sched(*s);
    }
    g_queue_cv.notify_all();
}

namespace {

// --- IOHIDManager ------------------------------------------------------------------------------------------------
ManagerObj* as_manager(void* p) {
    return (p && objc::object_class(p) == g_cls_manager) ? static_cast<ManagerObj*>(p) : nullptr;
}
DeviceObj* as_device(void* p) {
    return (p && objc::object_class(p) == g_cls_device) ? static_cast<DeviceObj*>(p) : nullptr;
}
ElementObj* as_element(const void* p) {
    return (p && objc::object_class(p) == g_cls_element) ? static_cast<ElementObj*>(const_cast<void*>(p)) : nullptr;
}
ValueObj* as_value(const void* p) {
    return (p && objc::object_class(p) == g_cls_value) ? static_cast<ValueObj*>(const_cast<void*>(p)) : nullptr;
}
QueueObj* as_queue(void* p) {
    return (p && objc::object_class(p) == g_cls_queue) ? static_cast<QueueObj*>(p) : nullptr;
}

void* manager_create(void*, uint32_t) {
    auto* m = objc::make_object<ManagerObj>(g_cls_manager);
    std::lock_guard lock(g_mtx);
    g_managers.push_back(m);
    MLR_LOGI(kTag, "IOHIDManagerCreate -> %p (the virtual pad is offered once the player uses it)", m);
    return m;
}
// The run loop source goes with its object: off every loop first (its perform gets the object unretained).
void unschedule_all(Scheduled& s) {
    for (auto& [rl, mode] : s.loops) rl_source_schedule_host(rl, s.source, mode, false);
    s.loops.clear();
    release(s.source);
    s.source = nullptr;
}
void kick_manager_locked(ManagerObj* m) {
    if (g_attached && !m->announced && manager_matches(m)) signal_sched(m->sched);
}
void manager_set_matching(void* mp, void* dict) {
    ManagerObj* m = as_manager(mp);
    if (!m) return;
    std::lock_guard lock(g_mtx);
    for (void* c : m->criteria) release(c);
    m->criteria.clear();
    m->match_all = dict == nullptr;
    if (dict) {
        retain(dict);
        m->criteria.push_back(dict);
    }
    kick_manager_locked(m);
}
void manager_set_matching_multiple(void* mp, void* array) {
    ManagerObj* m = as_manager(mp);
    if (!m) return;
    std::lock_guard lock(g_mtx);
    for (void* c : m->criteria) release(c);
    m->criteria.clear();
    m->match_all = array == nullptr;
    const long n = array_count(array);
    for (long i = 0; i < n; ++i) {
        void* d = const_cast<void*>(array_at(array, i));
        retain(d);
        m->criteria.push_back(d);
    }
    MLR_LOGI(kTag, "IOHIDManager %p: %ld matching dictionaries, game pads %s", m, n,
             manager_wants_pads(m) ? "among them" : "not among them");
    kick_manager_locked(m);
}
void manager_register_matching(void* mp, DeviceCallback cb, void* ctx) {
    ManagerObj* m = as_manager(mp);
    if (!m) return;
    std::lock_guard lock(g_mtx);
    m->match_cb = cb;
    m->match_ctx = ctx;
    kick_manager_locked(m);
}
void manager_register_removal(void* mp, DeviceCallback cb, void* ctx) {
    if (ManagerObj* m = as_manager(mp)) {
        std::lock_guard lock(g_mtx);
        m->removal_cb = cb;
        m->removal_ctx = ctx;
    }
}
void manager_register_value(void* mp, ValueCallback cb, void* ctx) {
    if (ManagerObj* m = as_manager(mp)) {
        std::lock_guard lock(g_mtx);
        m->value_cb = cb;
        m->value_ctx = ctx;
    }
}
void manager_register_report(void* mp, ReportCallback cb, void* ctx) {
    if (ManagerObj* m = as_manager(mp)) {
        std::lock_guard lock(g_mtx);
        m->report_cb = cb;
        m->report_ctx = ctx;
    }
}
void manager_register_report_ts(void* mp, ReportTsCallback cb, void* ctx) {
    if (ManagerObj* m = as_manager(mp)) {
        std::lock_guard lock(g_mtx);
        m->report_ts_cb = cb;
        m->report_ctx = ctx;
    }
}
void manager_schedule(void* mp, void* rl, void* mode) {
    ManagerObj* m = as_manager(mp);
    if (!m) return;
    std::lock_guard lock(g_mtx);
    schedule(m->sched, m, &manager_perform, rl, mode, true);
    kick_manager_locked(m);
}
void manager_unschedule(void* mp, void* rl, void* mode) {
    if (ManagerObj* m = as_manager(mp)) {
        std::lock_guard lock(g_mtx);
        schedule(m->sched, m, &manager_perform, rl, mode, false);
    }
}
int32_t manager_open(void* mp, uint32_t) {
    ManagerObj* m = as_manager(mp);
    if (!m) return kIOReturnBadArgument;
    auto* from_start = g_pad_from_start.load(std::memory_order_acquire);
    const bool now = from_start && g_pad_present.load(std::memory_order_acquire) && !gc_gamepad_read_by_game() &&
                     from_start(__builtin_return_address(0));
    std::lock_guard lock(g_mtx);
    m->open = true;
    if (now && !g_attached && manager_wants_pads(m)) {
        device_locked();
        g_attached = true;
        MLR_LOGI(kTag, "Virtual pad attached as a HID game pad from the start: %s (VID 0x%04X PID 0x%04X), %zu manager(s)",
                 kProductName, kVendorId, kProductId, g_managers.size());
        for (ManagerObj* other : g_managers) {
            if (other != m) kick_manager_locked(other);
        }
    }
    kick_manager_locked(m);
    return kIOReturnSuccess;
}
int32_t manager_close(void* mp, uint32_t) {
    if (ManagerObj* m = as_manager(mp)) {
        std::lock_guard lock(g_mtx);
        m->open = false;
    }
    return kIOReturnSuccess;
}
void* manager_copy_devices(void* mp) {
    ManagerObj* m = as_manager(mp);
    if (!m) return nullptr;
    std::lock_guard lock(g_mtx);
    if (!g_attached || !manager_matches(m)) return nullptr;  // IOKit: NULL for "no device"
    auto* s = objc::make_object<SetObj>(g_cls_set);
    retain(g_device);
    s->items.push_back(g_device);
    return s;
}
void* manager_get_property(void*, void*) { return nullptr; }
bool manager_set_property(void*, void*, void*) { return true; }
void manager_ignore_value_matching(void*, void*) {}

// --- IOHIDDevice -------------------------------------------------------------------------------------------------
int32_t device_open(void* dp, uint32_t) { return as_device(dp) ? kIOReturnSuccess : kIOReturnBadArgument; }
bool device_conforms_to(void* dp, uint32_t page, uint32_t usage) {
    return as_device(dp) && page == kUsagePageDesktop && usage == kUsageGamePad;
}
void* device_get_property(void* dp, void* key) {
    DeviceObj* d = as_device(dp);
    if (!d || !key) return nullptr;
    const std::string k = cf_string_utf8(key);
    std::lock_guard lock(g_mtx);
    auto it = d->props.find(k);
    if (it != d->props.end()) return it->second;
    static std::unordered_set<std::string> s_logged;
    if (s_logged.size() < 64 && s_logged.insert(k).second) {
        MLR_LOGI(kTag, "IOHIDDeviceGetProperty('%s'): not a property of the virtual pad (NULL)", k.c_str());
    }
    return nullptr;
}
bool device_set_property(void* dp, void* key, void* value) {
    DeviceObj* d = as_device(dp);
    if (!d || !key) return false;
    const std::string k = cf_string_utf8(key);
    std::lock_guard lock(g_mtx);
    retain(value);
    auto it = d->props.find(k);
    if (it != d->props.end()) {
        release(it->second);
        it->second = value;
    } else {
        d->props[k] = value;
    }
    return true;
}
bool element_matches(const ElementObj* e, const void* dict) {
    if (!dict) return true;
    auto check = [&](const char* key, int64_t have) {
        const void* v = dict_get(dict, key);
        if (!v) return true;
        int64_t n = 0;
        return number_of(v, &n) && n == have;
    };
    auto range = [&](const char* kmin, const char* kmax, int64_t have) {
        int64_t lo = 0, hi = 0;
        const void* a = dict_get(dict, kmin);
        const void* b = dict_get(dict, kmax);
        if (a && (!number_of(a, &lo) || have < lo)) return false;
        if (b && (!number_of(b, &hi) || have > hi)) return false;
        return true;
    };
    return check("UsagePage", e->page) && check("Usage", e->usage) && check("Type", e->type) &&
           check("ElementCookie", e->cookie) && check("CollectionType", e->collection_type) &&
           check("ReportID", 0) && range("UsageMin", "UsageMax", e->usage) &&
           range("CookieMin", "CookieMax", e->cookie);
}
void* device_copy_matching_elements(void* dp, void* dict, uint32_t) {
    DeviceObj* d = as_device(dp);
    if (!d) return nullptr;
    std::vector<void*> out;
    for (ElementObj* e : d->elements) {
        if (element_matches(e, dict)) out.push_back(e);
    }
    static std::atomic<int> s_logs{0};
    if (s_logs.fetch_add(1) < 4) {
        MLR_LOGI(kTag, "IOHIDDeviceCopyMatchingElements(%s): %zu of %zu elements", dict ? "dictionary" : "all", out.size(),
                 d->elements.size());
    }
    return out.empty() ? nullptr : cf_array(out);
}
// A device a scheduled manager handed out is on that manager's run loops too: IOKit schedules every device of a manager
// with the manager's run loop and mode, so a callback the game sets on the device itself (input reports, values) is
// performed there without the game scheduling the device. Up to 0.3.53 only a device scheduled by its own call got its
// callbacks: Unity's player sets IOHIDDeviceRegisterInputReportCallback in the manager's matching callback and never
// schedules the device, so the pad was found and then stayed silent (Valheim, log 2026-12-13 022054: "it did not see
// the game pad at all"). Called with g_mtx held, on a game thread.
void adopt_manager_loops_locked(DeviceObj* d) {
    size_t before = d->sched.loops.size();
    for (ManagerObj* m : g_managers) {
        if (!m->announced) continue;
        for (const auto& [rl, mode] : m->sched.loops) schedule(d->sched, d, &device_perform, rl, mode, true);
    }
    if (d->sched.loops.size() != before) {
        MLR_LOGI(kTag, "IOHIDDevice %p: on the run loop(s) of its manager now (%zu), its own callbacks are performed there",
                 d, d->sched.loops.size());
    }
}

void device_schedule(void* dp, void* rl, void* mode) {
    if (DeviceObj* d = as_device(dp)) {
        std::lock_guard lock(g_mtx);
        schedule(d->sched, d, &device_perform, rl, mode, true);
    }
}
void device_unschedule(void* dp, void* rl, void* mode) {
    if (DeviceObj* d = as_device(dp)) {
        std::lock_guard lock(g_mtx);
        schedule(d->sched, d, &device_perform, rl, mode, false);
    }
}
void device_register_removal(void*, SimpleCallback, void*) {}
void device_register_value(void* dp, ValueCallback cb, void* ctx) {
    if (DeviceObj* d = as_device(dp)) {
        std::lock_guard lock(g_mtx);
        d->value_cb = cb;
        d->value_ctx = ctx;
        if (cb) adopt_manager_loops_locked(d);
        MLR_LOGI(kTag, "IOHIDDeviceRegisterInputValueCallback(%p): %s", d, cb ? "set" : "cleared");
    }
}
void device_register_report(void* dp, uint8_t* report, long len, ReportCallback cb, void* ctx) {
    if (DeviceObj* d = as_device(dp)) {
        std::lock_guard lock(g_mtx);
        d->report_user = report;
        d->report_user_len = len;
        d->report_cb = cb;
        d->report_ctx = ctx;
        if (cb) adopt_manager_loops_locked(d);
        MLR_LOGI(kTag, "IOHIDDeviceRegisterInputReportCallback(%p): buffer of %ld bytes, %s", d, len, cb ? "set" : "cleared");
    }
}
void device_register_report_ts(void* dp, uint8_t* report, long len, ReportTsCallback cb, void* ctx) {
    if (DeviceObj* d = as_device(dp)) {
        std::lock_guard lock(g_mtx);
        d->report_user = report;
        d->report_user_len = len;
        d->report_ts_cb = cb;
        d->report_ctx = ctx;
        if (cb) adopt_manager_loops_locked(d);
    }
}
int32_t device_get_value(void* dp, void* ep, void** out) {
    if (out) *out = nullptr;
    DeviceObj* d = as_device(dp);
    ElementObj* e = as_element(ep);
    if (!d || !e || !out) return kIOReturnBadArgument;
    std::lock_guard lock(g_mtx);
    if (!e->value_obj) return kIOReturnUnsupported;  // the collection has no value
    *out = e->value_obj;
    return kIOReturnSuccess;
}
int32_t device_get_value_options(void* dp, void* ep, void** out, uint32_t) { return device_get_value(dp, ep, out); }
int32_t device_get_value_cb(void* dp, void* ep, void** out, double, void*, void*) { return device_get_value(dp, ep, out); }
int32_t device_set_value(void* dp, void*, void*) { return as_device(dp) ? kIOReturnSuccess : kIOReturnBadArgument; }

// XInput rumble output report: 00 08 00 <big (left) motor> <small (right) motor> 00 00 00.
int32_t device_set_report(void* dp, uint32_t type, long id, const uint8_t* report, long len) {
    if (!as_device(dp)) return kIOReturnBadArgument;
    if (type != kReportOutput || !report || len < 5) {
        HID_ONCE("IOHIDDeviceSetReport: not a rumble report of the pad (accepted, nothing done)");
        return kIOReturnSuccess;
    }
    if (report[0] == 0x00 && report[1] >= 0x08) {
        const int big = report[3], small = report[4];
        static std::atomic<bool> s_logged{false};
        if (!s_logged.exchange(true)) {
            MLR_LOGI(kTag, "IOHIDDeviceSetReport: rumble %d / %d (report id %ld) -> %s", big, small, id,
                     haptics_sink() ? "the rumble motors" : "nothing can vibrate");
        }
        if (HapticsSink sink = haptics_sink()) sink(big, small, (big || small) ? 1500 : 0);
    } else {
        HID_ONCE("IOHIDDeviceSetReport: output report of another layout than XInput rumble (accepted, nothing done)");
    }
    return kIOReturnSuccess;
}
using SetReportCallback = void (*)(void* ctx, int32_t result, void* sender, uint32_t type, uint32_t id, uint8_t* report,
                                   long len);
int32_t device_set_report_cb(void* dp, uint32_t type, long id, uint8_t* report, long len, double, SetReportCallback cb,
                             void* ctx) {
    const int32_t r = device_set_report(dp, type, id, report, len);
    if (cb) cb(ctx, r, dp, type, static_cast<uint32_t>(id), report, len);
    return r;
}
int32_t device_get_report(void* dp, uint32_t type, long, uint8_t* report, long* len) {
    DeviceObj* d = as_device(dp);
    if (!d || !report || !len) return kIOReturnBadArgument;
    if (type != kReportInput) return kIOReturnUnsupported;
    std::lock_guard lock(g_mtx);
    const long n = std::min<long>(*len, static_cast<long>(kReportSize));
    std::memcpy(report, d->report.data(), static_cast<size_t>(n));
    *len = n;
    return kIOReturnSuccess;
}
// The pad's io_service_t: Rewired (The Long Dark, 0.3.37 log 20:30:18) takes it right after the matching callback
// and IOObjectRetain()s it; 0 there made it drop the device. Its IORegistry entry is the compat shims' kHidPadService.
uint32_t device_get_service(void* dp) { return as_device(dp) ? kHidPadService : 0; }
void* device_create(void*, uint32_t service) {
    std::lock_guard lock(g_mtx);
    if (service != kHidPadService || !g_attached || !g_device) {
        HID_ONCE("IOHIDDeviceCreate from an io_service that is not the virtual pad's (NULL)");
        return nullptr;
    }
    retain(g_device);  // Create rule
    return g_device;
}

// --- IOHIDElement ------------------------------------------------------------------------------------------------
uint32_t el_cookie(void* p) { ElementObj* e = as_element(p); return e ? e->cookie : 0; }
uint32_t el_type(void* p) { ElementObj* e = as_element(p); return e ? e->type : 0; }
uint32_t el_collection_type(void* p) { ElementObj* e = as_element(p); return e ? e->collection_type : 0; }
uint32_t el_usage_page(void* p) { ElementObj* e = as_element(p); return e ? e->page : 0; }
uint32_t el_usage(void* p) { ElementObj* e = as_element(p); return e ? e->usage : 0; }
long el_lmin(void* p) { ElementObj* e = as_element(p); return e ? e->lmin : 0; }
long el_lmax(void* p) { ElementObj* e = as_element(p); return e ? e->lmax : 0; }
uint32_t el_report_size(void* p) { ElementObj* e = as_element(p); return e ? e->report_size : 0; }
uint32_t el_report_count(void* p) { ElementObj* e = as_element(p); return (e && e->type != kTypeCollection) ? 1 : 0; }
uint32_t el_zero_u32(void*) { return 0; }
bool el_false(void*) { return false; }
bool el_true(void*) { return true; }
void* el_null(void*) { return nullptr; }
void* el_device(void* p) { return as_element(p) ? g_device : nullptr; }
void* el_parent(void* p) { ElementObj* e = as_element(p); return e ? e->parent : nullptr; }
void* el_children(void* p) { ElementObj* e = as_element(p); return e ? e->children : nullptr; }
void* el_get_property(void* p, void* key) {
    ElementObj* e = as_element(p);
    if (!e || !key) return nullptr;
    std::lock_guard lock(g_mtx);
    auto it = e->props.find(cf_string_utf8(key));
    return it != e->props.end() ? it->second : nullptr;
}
bool el_set_property(void* p, void* key, void* value) {
    ElementObj* e = as_element(p);
    if (!e || !key) return false;
    const std::string k = cf_string_utf8(key);
    std::lock_guard lock(g_mtx);
    retain(value);
    auto it = e->props.find(k);
    if (it != e->props.end()) {
        release(it->second);
        it->second = value;
    } else {
        e->props[k] = value;
    }
    return true;
}

// --- IOHIDValue --------------------------------------------------------------------------------------------------
void* val_element(void* p) { ValueObj* v = as_value(p); return v ? v->element : nullptr; }
uint64_t val_timestamp(void* p) { ValueObj* v = as_value(p); return v ? v->timestamp : 0; }
long val_length(void* p) { ValueObj* v = as_value(p); return v ? v->length : 0; }
const uint8_t* val_bytes(void* p) { ValueObj* v = as_value(p); return v ? v->bytes : nullptr; }
long val_integer(void* p) { ValueObj* v = as_value(p); return v ? static_cast<long>(v->value) : 0; }
double prop_double(ElementObj* e, const char* key, double fallback, bool* found = nullptr) {
    auto it = e->props.find(key);
    double d = fallback;
    if (it != e->props.end() && number_of(it->second, &d)) {
        if (found) *found = true;
        return d;
    }
    return fallback;
}
// IOHIDValueGetScaledValue: physical (= logical here) or calibrated (kIOHIDElementCalibration* properties: range,
// saturation, dead zone, granularity; -1..1 without a calibration range).
double val_scaled(void* p, uint32_t type) {
    ValueObj* v = as_value(p);
    if (!v || !v->element) return 0.0;
    ElementObj* e = v->element;
    const double x = static_cast<double>(v->value);
    double lmin = e->lmin, lmax = e->lmax;
    if (lmax <= lmin) return x;
    if (type == kScalePhysical || type != kScaleCalibrated) return x;
    std::lock_guard lock(g_mtx);
    const double cmin = prop_double(e, "CalibrationMin", -1.0);
    const double cmax = prop_double(e, "CalibrationMax", 1.0);
    lmin = prop_double(e, "CalibrationSaturationMin", lmin);
    lmax = prop_double(e, "CalibrationSaturationMax", lmax);
    bool has_dz = false;
    const double dzmin = prop_double(e, "CalibrationDeadZoneMin", 0.0, &has_dz);
    const double dzmax = prop_double(e, "CalibrationDeadZoneMax", 0.0, &has_dz);
    const double gran = prop_double(e, "CalibrationGranularity", 0.0);
    if (lmax <= lmin) return cmin;
    double out;
    if (has_dz && x >= dzmin && x <= dzmax) {
        out = (cmin + cmax) / 2.0;
    } else {
        const double c = std::clamp(x, lmin, lmax);
        out = (c - lmin) * (cmax - cmin) / (lmax - lmin) + cmin;
    }
    if (gran > 0.0) out = std::round(out / gran) * gran;
    return std::clamp(out, std::min(cmin, cmax), std::max(cmin, cmax));
}
void* val_create_int(void*, void* ep, uint64_t ts, long value) {
    ElementObj* e = as_element(ep);
    return e ? new_value(e, value, ts) : nullptr;
}
void* val_create_bytes(void*, void* ep, uint64_t ts, const uint8_t* bytes, long len) {
    ElementObj* e = as_element(ep);
    if (!e) return nullptr;
    int64_t v = 0;
    if (bytes && len > 0) std::memcpy(&v, bytes, static_cast<size_t>(std::min<long>(len, 8)));
    return new_value(e, v, ts);
}

// --- IOHIDQueue --------------------------------------------------------------------------------------------------
void* queue_create(void*, void* dp, long depth, uint32_t) {
    if (!as_device(dp)) return nullptr;
    auto* q = objc::make_object<QueueObj>(g_cls_queue);
    q->depth = std::max<long>(depth, 1);
    std::lock_guard lock(g_mtx);
    g_queues.push_back(q);
    MLR_LOGI(kTag, "IOHIDQueueCreate(depth %ld) -> %p", depth, q);
    return q;
}
void queue_add(void* qp, void* ep) {
    QueueObj* q = as_queue(qp);
    ElementObj* e = as_element(ep);
    if (!q || !e) return;
    std::lock_guard lock(g_mtx);
    if (std::find(q->elements.begin(), q->elements.end(), e) == q->elements.end()) q->elements.push_back(e);
}
void queue_remove(void* qp, void* ep) {
    QueueObj* q = as_queue(qp);
    ElementObj* e = as_element(ep);
    if (!q || !e) return;
    std::lock_guard lock(g_mtx);
    q->elements.erase(std::remove(q->elements.begin(), q->elements.end(), e), q->elements.end());
}
bool queue_contains(void* qp, void* ep) {
    QueueObj* q = as_queue(qp);
    ElementObj* e = as_element(ep);
    if (!q || !e) return false;
    std::lock_guard lock(g_mtx);
    return std::find(q->elements.begin(), q->elements.end(), e) != q->elements.end();
}
void queue_start(void* qp) {
    if (QueueObj* q = as_queue(qp)) {
        std::lock_guard lock(g_mtx);
        if (!q->started) MLR_LOGI(kTag, "IOHIDQueueStart(%p): %zu elements", q, q->elements.size());
        q->started = true;
    }
}
void queue_stop(void* qp) {
    if (QueueObj* q = as_queue(qp)) {
        std::lock_guard lock(g_mtx);
        q->started = false;
    }
}
void* queue_copy_next_timeout(void* qp, double timeout) {
    QueueObj* q = as_queue(qp);
    if (!q) return nullptr;
    std::unique_lock lock(g_mtx);
    if (q->values.empty() && timeout > 0.0 && std::isfinite(timeout)) {
        g_queue_cv.wait_for(lock, std::chrono::microseconds(static_cast<int64_t>(std::min(timeout, 60.0) * 1e6)),
                            [&] { return !q->values.empty(); });
    }
    if (q->values.empty()) return nullptr;
    ValueObj* v = q->values.front();
    q->values.pop_front();
    if (++g_counts.taken <= 24) {
        MLR_LOGI(kTag, "Taken by the game from queue %p: %s %u = %lld", q, v->element->type == kTypeButton ? "button" : "axis usage",
                 v->element->usage, static_cast<long long>(v->value));
    }
    return v;  // +1 (Copy rule)
}
void* queue_copy_next(void* qp) { return queue_copy_next_timeout(qp, 0.0); }
void queue_register_cb(void* qp, SimpleCallback cb, void* ctx) {
    if (QueueObj* q = as_queue(qp)) {
        std::lock_guard lock(g_mtx);
        q->cb = cb;
        q->cb_ctx = ctx;
    }
}
void queue_schedule(void* qp, void* rl, void* mode) {
    if (QueueObj* q = as_queue(qp)) {
        std::lock_guard lock(g_mtx);
        schedule(q->sched, q, &queue_perform, rl, mode, true);
    }
}
void queue_unschedule(void* qp, void* rl, void* mode) {
    if (QueueObj* q = as_queue(qp)) {
        std::lock_guard lock(g_mtx);
        schedule(q->sched, q, &queue_perform, rl, mode, false);
    }
}
long queue_depth(void* qp) { QueueObj* q = as_queue(qp); return q ? q->depth : 0; }
void queue_set_depth(void* qp, long depth) {
    if (QueueObj* q = as_queue(qp)) {
        std::lock_guard lock(g_mtx);
        q->depth = std::max<long>(depth, 1);
    }
}
void* queue_device(void* qp) { return as_queue(qp) ? g_device : nullptr; }

ManagerObj::~ManagerObj() {
    std::lock_guard lock(g_mtx);
    g_managers.erase(std::remove(g_managers.begin(), g_managers.end(), this), g_managers.end());
    unschedule_all(sched);
    for (void* c : criteria) release(c);
    criteria.clear();
    for (ValueObj* v : values) release(v);
    values.clear();
}
QueueObj::~QueueObj() {
    std::lock_guard lock(g_mtx);
    g_queues.erase(std::remove(g_queues.begin(), g_queues.end(), this), g_queues.end());
    unschedule_all(sched);
    for (ValueObj* v : values) release(v);
    values.clear();
}

// --- CFSet (IOHIDManagerCopyDevices' answer) ---------------------------------------------------------------------
SetObj* as_set(const void* p, const void* caller) {
    if (p && objc::object_class(p) == g_cls_set) return static_cast<SetObj*>(const_cast<void*>(p));
    if (p) cf_log_once_per_class("CFSet function on an object that is not a set of this runtime", p, caller);
    return nullptr;
}
long set_count(const void* s) {
    SetObj* o = as_set(s, __builtin_return_address(0));
    return o ? static_cast<long>(o->items.size()) : 0;
}
void set_get_values(const void* s, const void** out) {
    SetObj* o = as_set(s, __builtin_return_address(0));
    if (!o || !out) return;
    for (size_t i = 0; i < o->items.size(); ++i) out[i] = o->items[i];
}
void set_apply(const void* s, void (*fn)(const void*, void*), void* ctx) {
    SetObj* o = as_set(s, __builtin_return_address(0));
    if (!o || !fn) return;
    const std::vector<void*> items = o->items;
    for (void* it : items) fn(it, ctx);
}
bool set_contains(const void* s, const void* v) {
    SetObj* o = as_set(s, __builtin_return_address(0));
    return o && std::find(o->items.begin(), o->items.end(), v) != o->items.end();
}
const void* set_get_value(const void* s, const void* v) { return set_contains(s, v) ? v : nullptr; }

}  // namespace

void set_gamepad_present(bool present) { g_pad_present.store(present, std::memory_order_release); }
void set_hid_game_hooks(bool (*pad_from_start)(const void*), void (*values_taken)(const void*)) {
    g_pad_from_start.store(pad_from_start, std::memory_order_release);
    g_values_taken.store(values_taken, std::memory_order_release);
}

void* hid_service_properties() {
    std::lock_guard lock(g_mtx);
    if (!g_attached || !g_device) return nullptr;
    std::vector<void*> keys, values;
    for (auto& [k, v] : g_device->props) {
        if (!v) continue;
        keys.push_back(cf_make_string(k));
        values.push_back(v);
    }
    keys.push_back(cf_make_string("IOClass"));
    values.push_back(cf_make_string("IOHIDDevice"));
    void* d = cf_dict(keys, values);
    for (void* k : keys) release(k);
    release(values.back());
    return d;
}

void register_iokit_hid(loader::SymbolResolver& resolver) {
    g_resolver = &resolver;
    objc::ObjcClass* nsobj = objc::lookup_class("NSObject");
    if (!g_cls_manager) {
        g_cls_manager = objc::register_class("__IOHIDManager", nsobj, sizeof(ManagerObj));
        g_cls_device = objc::register_class("__IOHIDDevice", nsobj, sizeof(DeviceObj));
        g_cls_element = objc::register_class("__IOHIDElement", nsobj, sizeof(ElementObj));
        g_cls_value = objc::register_class("__IOHIDValue", nsobj, sizeof(ValueObj));
        g_cls_queue = objc::register_class("__IOHIDQueue", nsobj, sizeof(QueueObj));
        g_cls_set = objc::register_class("__NSCFSet", nsobj, sizeof(SetObj));
        register_cf_type_id(g_cls_manager, kTypeIdManager);
        register_cf_type_id(g_cls_device, kTypeIdDevice);
        register_cf_type_id(g_cls_element, kTypeIdElement);
        register_cf_type_id(g_cls_value, kTypeIdValue);
        register_cf_type_id(g_cls_queue, kTypeIdQueue);
        register_cf_type_id(g_cls_set, kTypeIdSet);
        // -count / -allObjects / -anyObject / -containsObject: for code that treats the set as an NSSet.
        objc::register_method(g_cls_set, "count", reinterpret_cast<objc::IMP>(+[](SetObj* s, objc::SEL) -> uint64_t {
            return s ? s->items.size() : 0;
        }));
        objc::register_method(g_cls_set, "allObjects", reinterpret_cast<objc::IMP>(+[](SetObj* s, objc::SEL) -> void* {
            void* a = cf_array(s ? s->items : std::vector<void*>{});
            return a ? objc::autorelease_object(static_cast<objc::ObjcObject*>(a)) : nullptr;
        }));
        objc::register_method(g_cls_set, "anyObject", reinterpret_cast<objc::IMP>(+[](SetObj* s, objc::SEL) -> void* {
            return (s && !s->items.empty()) ? s->items[0] : nullptr;
        }));
        objc::register_method(g_cls_set, "containsObject:", reinterpret_cast<objc::IMP>(+[](SetObj* s, objc::SEL, void* o) -> bool {
            return s && std::find(s->items.begin(), s->items.end(), o) != s->items.end();
        }));
    }

    auto reg = [&](const char* lib, const char* name, auto fn) {
        resolver.register_host_library_symbol(lib, name, reinterpret_cast<void*>(fn));
    };
    const char* cf = "CoreFoundation";
    reg(cf, "_CFSetGetCount", &set_count);
    reg(cf, "_CFSetGetValues", &set_get_values);
    reg(cf, "_CFSetApplyFunction", &set_apply);
    reg(cf, "_CFSetContainsValue", &set_contains);
    reg(cf, "_CFSetGetValue", &set_get_value);
    reg(cf, "_CFSetGetTypeID", +[]() -> uint64_t { return kTypeIdSet; });

    const char* io = "IOKit";
    reg(io, "_IOHIDManagerGetTypeID", +[]() -> uint64_t { return kTypeIdManager; });
    reg(io, "_IOHIDManagerCreate", &manager_create);
    reg(io, "_IOHIDManagerOpen", &manager_open);
    reg(io, "_IOHIDManagerClose", &manager_close);
    reg(io, "_IOHIDManagerGetProperty", &manager_get_property);
    reg(io, "_IOHIDManagerSetProperty", &manager_set_property);
    reg(io, "_IOHIDManagerScheduleWithRunLoop", &manager_schedule);
    reg(io, "_IOHIDManagerUnscheduleFromRunLoop", &manager_unschedule);
    reg(io, "_IOHIDManagerSetDeviceMatching", &manager_set_matching);
    reg(io, "_IOHIDManagerSetDeviceMatchingMultiple", &manager_set_matching_multiple);
    reg(io, "_IOHIDManagerCopyDevices", &manager_copy_devices);
    reg(io, "_IOHIDManagerRegisterDeviceMatchingCallback", &manager_register_matching);
    reg(io, "_IOHIDManagerRegisterDeviceRemovalCallback", &manager_register_removal);
    reg(io, "_IOHIDManagerRegisterInputValueCallback", &manager_register_value);
    reg(io, "_IOHIDManagerRegisterInputReportCallback", &manager_register_report);
    reg(io, "_IOHIDManagerRegisterInputReportWithTimeStampCallback", &manager_register_report_ts);
    reg(io, "_IOHIDManagerSetInputValueMatching", &manager_ignore_value_matching);
    reg(io, "_IOHIDManagerSetInputValueMatchingMultiple", &manager_ignore_value_matching);

    reg(io, "_IOHIDDeviceGetTypeID", +[]() -> uint64_t { return kTypeIdDevice; });
    reg(io, "_IOHIDDeviceCreate", &device_create);
    reg(io, "_IOHIDDeviceGetService", &device_get_service);
    reg(io, "_IOHIDDeviceOpen", &device_open);
    reg(io, "_IOHIDDeviceClose", &device_open);
    reg(io, "_IOHIDDeviceConformsTo", &device_conforms_to);
    reg(io, "_IOHIDDeviceGetProperty", &device_get_property);
    reg(io, "_IOHIDDeviceSetProperty", &device_set_property);
    reg(io, "_IOHIDDeviceCopyMatchingElements", &device_copy_matching_elements);
    reg(io, "_IOHIDDeviceScheduleWithRunLoop", &device_schedule);
    reg(io, "_IOHIDDeviceUnscheduleFromRunLoop", &device_unschedule);
    reg(io, "_IOHIDDeviceRegisterRemovalCallback", &device_register_removal);
    reg(io, "_IOHIDDeviceRegisterInputValueCallback", &device_register_value);
    reg(io, "_IOHIDDeviceRegisterInputReportCallback", &device_register_report);
    reg(io, "_IOHIDDeviceRegisterInputReportWithTimeStampCallback", &device_register_report_ts);
    reg(io, "_IOHIDDeviceSetInputValueMatching", &manager_ignore_value_matching);
    reg(io, "_IOHIDDeviceSetInputValueMatchingMultiple", &manager_ignore_value_matching);
    reg(io, "_IOHIDDeviceGetValue", &device_get_value);
    reg(io, "_IOHIDDeviceGetValueWithOptions", &device_get_value_options);
    reg(io, "_IOHIDDeviceGetValueWithCallback", &device_get_value_cb);
    reg(io, "_IOHIDDeviceSetValue", &device_set_value);
    reg(io, "_IOHIDDeviceSetReport", &device_set_report);
    reg(io, "_IOHIDDeviceSetReportWithCallback", &device_set_report_cb);
    reg(io, "_IOHIDDeviceGetReport", &device_get_report);

    reg(io, "_IOHIDElementGetTypeID", +[]() -> uint64_t { return kTypeIdElement; });
    reg(io, "_IOHIDElementGetCookie", &el_cookie);
    reg(io, "_IOHIDElementGetType", &el_type);
    reg(io, "_IOHIDElementGetCollectionType", &el_collection_type);
    reg(io, "_IOHIDElementGetUsagePage", &el_usage_page);
    reg(io, "_IOHIDElementGetUsage", &el_usage);
    reg(io, "_IOHIDElementGetLogicalMin", &el_lmin);
    reg(io, "_IOHIDElementGetLogicalMax", &el_lmax);
    reg(io, "_IOHIDElementGetPhysicalMin", &el_lmin);
    reg(io, "_IOHIDElementGetPhysicalMax", &el_lmax);
    reg(io, "_IOHIDElementGetReportID", &el_zero_u32);
    reg(io, "_IOHIDElementGetReportSize", &el_report_size);
    reg(io, "_IOHIDElementGetReportCount", &el_report_count);
    reg(io, "_IOHIDElementGetUnit", &el_zero_u32);
    reg(io, "_IOHIDElementGetUnitExponent", &el_zero_u32);
    reg(io, "_IOHIDElementIsVirtual", &el_false);
    reg(io, "_IOHIDElementIsRelative", &el_false);
    reg(io, "_IOHIDElementIsWrapping", &el_false);
    reg(io, "_IOHIDElementIsArray", &el_false);
    reg(io, "_IOHIDElementIsNonLinear", &el_false);
    reg(io, "_IOHIDElementHasPreferredState", &el_true);
    reg(io, "_IOHIDElementHasNullState", &el_false);
    reg(io, "_IOHIDElementGetName", &el_null);
    reg(io, "_IOHIDElementGetDevice", &el_device);
    reg(io, "_IOHIDElementGetParent", &el_parent);
    reg(io, "_IOHIDElementGetChildren", &el_children);
    reg(io, "_IOHIDElementGetProperty", &el_get_property);
    reg(io, "_IOHIDElementSetProperty", &el_set_property);

    reg(io, "_IOHIDValueGetTypeID", +[]() -> uint64_t { return kTypeIdValue; });
    reg(io, "_IOHIDValueGetElement", &val_element);
    reg(io, "_IOHIDValueGetTimeStamp", &val_timestamp);
    reg(io, "_IOHIDValueGetLength", &val_length);
    reg(io, "_IOHIDValueGetBytePtr", &val_bytes);
    reg(io, "_IOHIDValueGetIntegerValue", &val_integer);
    reg(io, "_IOHIDValueGetScaledValue", &val_scaled);
    reg(io, "_IOHIDValueCreateWithIntegerValue", &val_create_int);
    reg(io, "_IOHIDValueCreateWithBytes", &val_create_bytes);

    reg(io, "_IOHIDQueueGetTypeID", +[]() -> uint64_t { return kTypeIdQueue; });
    reg(io, "_IOHIDQueueCreate", &queue_create);
    reg(io, "_IOHIDQueueAddElement", &queue_add);
    reg(io, "_IOHIDQueueRemoveElement", &queue_remove);
    reg(io, "_IOHIDQueueContainsElement", &queue_contains);
    reg(io, "_IOHIDQueueStart", &queue_start);
    reg(io, "_IOHIDQueueStop", &queue_stop);
    reg(io, "_IOHIDQueueCopyNextValue", &queue_copy_next);
    reg(io, "_IOHIDQueueCopyNextValueWithTimeout", &queue_copy_next_timeout);
    reg(io, "_IOHIDQueueRegisterValueAvailableCallback", &queue_register_cb);
    reg(io, "_IOHIDQueueScheduleWithRunLoop", &queue_schedule);
    reg(io, "_IOHIDQueueUnscheduleFromRunLoop", &queue_unschedule);
    reg(io, "_IOHIDQueueGetDepth", &queue_depth);
    reg(io, "_IOHIDQueueSetDepth", &queue_set_depth);
    reg(io, "_IOHIDQueueGetDevice", &queue_device);

    // ForceFeedback.framework: no driver of this pad offers it (the rumble goes another way, above), which is what a Mac
    // says for a controller without such a driver. Rewired asks of every controller; without the functions each one cost
    // it an exception (The Long Dark, log 2026-12-13).
    constexpr int32_t kFFErrNoInterface = static_cast<int32_t>(0x80000004);
    const char* ff = "ForceFeedback";
    reg(ff, "_FFIsForceFeedback", +[](uint32_t) -> int32_t { return kFFErrNoInterface; });
    reg(ff, "_FFCreateDevice", +[](uint32_t, void** out) -> int32_t {
        if (out) *out = nullptr;
        return kFFErrNoInterface;
    });
    reg(ff, "_FFReleaseDevice", +[](void*) -> int32_t { return kFFErrNoInterface; });
}

}  // namespace machlator::frameworks
