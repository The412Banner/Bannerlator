// CoreHaptics on the virtual controller, played on the real controller's rumble motors or the phone's vibrator.
//
// GameController gives a controller with rumble motors a GCDeviceHaptics (-[GCController haptics]); the game makes a
// CHHapticEngine per locality with -createEngineWithLocality:, builds CHHapticPattern objects (from events or from a
// pattern dictionary), and plays them through pattern players. Control's input.dylib (GamepadHaptics:
// makeHapticPatternTransient / Sustained / ADSR -> pattern dictionary -> -createPlayerWithPattern:error: ->
// -startAtTime:error:, engines for GCHapticsLocalityLeftHandle and RightHandle) does exactly that.
//
// A mixer thread evaluates every playing player (its events, the intensity control of the pattern and of
// -sendParameters:atTime:error:) every 10 ms and gives the strongest one of each handle to the sink the Android side set
// (frameworks::set_haptics_sink): an engine plays on the left handle, the right one or both, by its locality. Which
// actuator that is (Rumble.kt: the motors of the controller in use, else the phone's vibrator) the runtime does not
// know. Sharpness, the audio event types and the envelope parameters have no equivalent on a motor and are not played.
//
// Registered only with the compat shims (games without a profile): Cyberpunk 2077 keeps the controller without
// haptics it was tested with. Without a sink (nothing that vibrates) -haptics stays nil, as for a controller without motors.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <pthread.h>

#include "../core/logger.hpp"
#include "../objc/objc_runtime.hpp"
#include "frameworks_core.hpp"

extern "C" void* darwin_Block_copy(void* blk);
extern "C" void darwin_Block_release(void* blk);
extern "C" uint8_t darwin_dispatch_main_q[256];
extern "C" void darwin_dispatch_async_f(void* queue, void* context, void (*fn)(void*));

namespace machlator::frameworks {
namespace {

constexpr const char* kTag = "MLR_HAPTICS";

std::atomic<HapticsSink> g_sink{nullptr};

template <typename R = void*, typename... A>
R msg(const void* obj, const char* sel, A... args) {
    using Fn = R (*)(const void*, objc::SEL, A...);
    return reinterpret_cast<Fn>(&objc::mlr_objc_msgSend)(obj, objc::register_selector(sel), args...);
}

double now_s() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

double number_of(const void* obj, double fallback) {
    CfNumberValue v;
    if (!obj || !cf_number_value(obj, &v)) return fallback;
    if (v.is_float) return v.f;
    return v.is_unsigned ? static_cast<double>(static_cast<uint64_t>(v.i)) : static_cast<double>(v.i);
}

// Names of the CoreHaptics constants: what the game's imported symbols hold (framework_string_constant) and what a
// pattern dictionary uses as keys and values.
bool is(const std::string& s, const char* name) { return s == name; }

// --- Pattern data -------------------------------------------------------------------------------------------------
struct HapticEvent {
    double time = 0.0;
    double duration = 0.0;
    double intensity = 1.0;  // CHHapticEventParameterIDHapticIntensity, default 1
    bool transient = false;
};
struct ControlPoint {
    double time = 0.0;
    double value = 1.0;  // CHHapticDynamicParameterIDHapticIntensityControl
    bool linear = false; // a parameter curve: linear to the next point
};
struct PatternData {
    std::vector<HapticEvent> events;
    std::vector<ControlPoint> control;  // sorted by time
    double duration = 0.0;
};

constexpr double kTransientSeconds = 0.03;  // one tap of the actuator

void finish_pattern(PatternData& p) {
    std::stable_sort(p.control.begin(), p.control.end(),
                     [](const ControlPoint& a, const ControlPoint& b) { return a.time < b.time; });
    p.duration = 0.0;
    for (const HapticEvent& e : p.events) {
        p.duration = std::max(p.duration, e.time + (e.transient ? kTransientSeconds : e.duration));
    }
}

double control_at(const std::vector<ControlPoint>& c, double t) {
    double v = 1.0;
    for (size_t i = 0; i < c.size(); ++i) {
        if (c[i].time > t) break;
        v = c[i].value;
        if (c[i].linear && i + 1 < c.size() && c[i + 1].time > t) {
            const double span = c[i + 1].time - c[i].time;
            if (span > 0.0) v = c[i].value + (c[i + 1].value - c[i].value) * (t - c[i].time) / span;
        }
    }
    return std::clamp(v, 0.0, 1.0);
}

// --- Players and the mixer ------------------------------------------------------------------------------------------
constexpr int kLeftHandle = 1, kRightHandle = 2;
struct EngineState {
    std::atomic<bool> running{false};
    int handles = kLeftHandle | kRightHandle;  // from the locality, set once before the game gets the engine
};
struct PlayerState {
    std::shared_ptr<PatternData> pattern;
    std::shared_ptr<EngineState> engine;
    double start = -1.0;   // steady seconds; < 0: not playing
    double stop_at = -1.0; // >= 0: stops then
    double live_control = -1.0;  // -sendParameters: intensity control, < 0: none
    double live_from = 0.0;
    bool loop = false;
    bool muted = false;
    double paused_at = -1.0;
    void* completion = nullptr;  // advanced player: void (^)(NSError*)
};

std::mutex g_mix_mtx;
std::condition_variable g_mix_cv;
std::vector<std::shared_ptr<PlayerState>> g_playing;
bool g_mixer_started = false;

void call_completion(void* blk) {
    if (!blk) return;
    darwin_dispatch_async_f(darwin_dispatch_main_q, blk, +[](void* b) {
        using Fn = void (*)(void*, void*);
        if (auto fn = *reinterpret_cast<Fn*>(static_cast<uint8_t*>(b) + 0x10)) fn(b, nullptr);
        darwin_Block_release(b);
    });
}

// Intensity of one player at `t` (caller holds g_mix_mtx); -1 when it has ended.
double player_level(PlayerState& p, double t) {
    if (p.start < 0.0 || !p.pattern) return -1.0;
    if (p.stop_at >= 0.0 && t >= p.stop_at) return -1.0;
    if (p.paused_at >= 0.0) return 0.0;
    if (t < p.start) return 0.0;
    double rel = t - p.start;
    const PatternData& pat = *p.pattern;
    if (rel > pat.duration) {
        if (!p.loop || pat.duration <= 0.0) return -1.0;
        rel = std::fmod(rel, pat.duration);
    }
    double level = 0.0;
    for (const HapticEvent& e : pat.events) {
        const double len = e.transient ? kTransientSeconds : e.duration;
        if (rel >= e.time && rel < e.time + len) level = std::max(level, e.intensity);
    }
    const double ctl = (p.live_control >= 0.0 && t >= p.live_from) ? p.live_control : control_at(pat.control, rel);
    return p.muted ? 0.0 : std::clamp(level * ctl, 0.0, 1.0);
}

void mixer_thread() {
    pthread_setname_np(pthread_self(), "mlr-haptics");
    struct Amps {
        int left = 0, right = 0;
        bool operator==(const Amps&) const = default;
    };
    Amps last_amp;
    double last_send = 0.0;
    for (;;) {
        Amps amp;
        std::vector<void*> done;
        {
            std::unique_lock lock(g_mix_mtx);
            if (g_playing.empty() && last_amp == Amps{}) g_mix_cv.wait(lock, [] { return !g_playing.empty(); });
            const double t = now_s();
            double left = 0.0, right = 0.0;
            for (auto it = g_playing.begin(); it != g_playing.end();) {
                PlayerState& p = **it;
                const double l = (p.engine && p.engine->running.load()) ? player_level(p, t) : -1.0;
                if (l < 0.0) {
                    if (p.completion) {
                        done.push_back(p.completion);
                        p.completion = nullptr;
                    }
                    p.start = -1.0;
                    it = g_playing.erase(it);
                    continue;
                }
                if (p.engine->handles & kLeftHandle) left = std::max(left, l);
                if (p.engine->handles & kRightHandle) right = std::max(right, l);
                ++it;
            }
            auto step = [](double level) {  // 32 steps: fewer vibrator calls for smooth ramps
                const int a = static_cast<int>(std::lround(level * 255.0));
                return a < 4 ? 0 : std::min(255, (a + 4) & ~7);
            };
            amp = {step(left), step(right)};
        }
        for (void* b : done) call_completion(b);
        const double t = now_s();
        const bool on = amp != Amps{};
        if (amp != last_amp || (on && t - last_send > 0.08)) {
            if (HapticsSink sink = g_sink.load(std::memory_order_acquire)) sink(amp.left, amp.right, on ? 120 : 0);
            last_amp = amp;
            last_send = t;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

void mixer_add(const std::shared_ptr<PlayerState>& p) {
    std::lock_guard lock(g_mix_mtx);
    if (!g_mixer_started) {
        g_mixer_started = true;
        std::thread(mixer_thread).detach();
    }
    if (std::find(g_playing.begin(), g_playing.end(), p) == g_playing.end()) g_playing.push_back(p);
    g_mix_cv.notify_all();
}

// --- ObjC objects ---------------------------------------------------------------------------------------------------
struct EngineObj : objc::ObjcObject {
    std::shared_ptr<EngineState>* state;
    void* stopped_handler;
    void* reset_handler;
    bool haptics_only;
    bool auto_shutdown;
};
struct PatternObj : objc::ObjcObject {
    std::shared_ptr<PatternData>* data;
};
struct PlayerObj : objc::ObjcObject {
    std::shared_ptr<PlayerState>* state;
};
struct EventObj : objc::ObjcObject {
    HapticEvent ev;
    bool audio;
};
struct ParamObj : objc::ObjcObject {  // CHHapticEventParameter / CHHapticDynamicParameter
    void* id;
    float value;
    double time;
};

objc::ObjcClass* g_cls_engine = nullptr;
objc::ObjcClass* g_cls_pattern = nullptr;
objc::ObjcClass* g_cls_player = nullptr;
objc::ObjcClass* g_cls_adv_player = nullptr;
objc::ObjcObject* g_device_haptics = nullptr;

void* make_error(int64_t code, const char* what) {
    static void* const s_domain = cf_make_string("com.apple.CoreHaptics");
    MLR_LOGW(kTag, "CoreHaptics error %lld: %s", static_cast<long long>(code), what);
    return msg(objc::lookup_class("NSError"), "errorWithDomain:code:userInfo:", s_domain, code, static_cast<void*>(nullptr));
}
void set_error(void** out, void* err) {
    if (out) *out = err;
}
// CoreHaptics error codes the game may compare (CHHapticErrorCode).
constexpr int64_t kErrEngineNotRunning = -4805;
constexpr int64_t kErrInvalidPattern = -4812;

std::shared_ptr<EngineState>& engine_state(EngineObj* e) { return *e->state; }

// The handles a GCHapticsLocality names. The trigger motors are not reachable on Android: the handle on their side.
int handles_of(const std::string& locality) {
    if (is(locality, "GCHapticsLocalityLeftHandle") || is(locality, "GCHapticsLocalityLeftTrigger")) return kLeftHandle;
    if (is(locality, "GCHapticsLocalityRightHandle") || is(locality, "GCHapticsLocalityRightTrigger")) return kRightHandle;
    return kLeftHandle | kRightHandle;  // Default, All, Handles, Triggers
}

objc::ObjcObject* new_engine(int handles) {
    auto* e = static_cast<EngineObj*>(objc::alloc_object(g_cls_engine, sizeof(EngineObj)));
    e->state = new std::shared_ptr<EngineState>(std::make_shared<EngineState>());
    (*e->state)->handles = handles;
    e->auto_shutdown = false;
    objc::set_object_dtor(e, +[](objc::ObjcObject* o) {
        auto* eo = static_cast<EngineObj*>(o);
        if (eo->state) (*eo->state)->running.store(false);
        delete eo->state;
        if (eo->stopped_handler) darwin_Block_release(eo->stopped_handler);
        if (eo->reset_handler) darwin_Block_release(eo->reset_handler);
    });
    return e;
}

void* new_pattern_obj(objc::ObjcObject* self, std::shared_ptr<PatternData> data) {
    auto* p = static_cast<PatternObj*>(self);
    finish_pattern(*data);
    p->data = new std::shared_ptr<PatternData>(std::move(data));
    objc::set_object_dtor(p, +[](objc::ObjcObject* o) { delete static_cast<PatternObj*>(o)->data; });
    return p;
}

// One event parameter or dynamic parameter object into the pattern.
void add_event_param(HapticEvent& ev, void* param) {
    auto* po = static_cast<ParamObj*>(param);
    if (!po) return;
    const std::string id = cf_string_utf8(po->id);
    if (is(id, "CHHapticEventParameterIDHapticIntensity")) ev.intensity = std::clamp<double>(po->value, 0.0, 1.0);
}

// A pattern dictionary (Apple's AHAP layout under the CHHapticPatternKey* constants):
//   {Pattern: [ {Event: {Time, EventType, EventDuration, EventParameters: [{ParameterID, ParameterValue}]}},
//               {Parameter: {ParameterID, Time, ParameterValue}},
//               {ParameterCurve: {ParameterID, Time, ParameterCurveControlPoints: [{Time, ParameterValue}]}} ]}
bool parse_pattern_dict(void* dict, PatternData& out, std::string& why) {
    auto get = [](void* d, const char* key) -> void* {
        if (!d || cf_kind_of(d) != CfKind::kDictionary) return nullptr;
        return msg(d, "objectForKey:", framework_string_constant(key));
    };
    void* list = get(dict, "CHHapticPatternKeyPattern");
    if (!list || cf_kind_of(list) != CfKind::kArray) {
        why = "no CHHapticPatternKeyPattern array";
        return false;
    }
    const uint64_t n = msg<uint64_t>(list, "count");
    for (uint64_t i = 0; i < n; ++i) {
        void* item = msg(list, "objectAtIndex:", i);
        if (void* ev = get(item, "CHHapticPatternKeyEvent")) {
            HapticEvent e;
            e.time = number_of(get(ev, "CHHapticPatternKeyTime"), 0.0);
            const std::string type = cf_string_utf8(get(ev, "CHHapticPatternKeyEventType"));
            if (is(type, "CHHapticEventTypeHapticTransient")) {
                e.transient = true;
            } else if (!is(type, "CHHapticEventTypeHapticContinuous")) {
                continue;  // audio events: nothing for a vibrator
            }
            e.duration = number_of(get(ev, "CHHapticPatternKeyEventDuration"), 0.0);
            if (void* params = get(ev, "CHHapticPatternKeyEventParameters"); params && cf_kind_of(params) == CfKind::kArray) {
                const uint64_t pn = msg<uint64_t>(params, "count");
                for (uint64_t k = 0; k < pn; ++k) {
                    void* pd = msg(params, "objectAtIndex:", k);
                    const std::string id = cf_string_utf8(get(pd, "CHHapticPatternKeyParameterID"));
                    if (is(id, "CHHapticEventParameterIDHapticIntensity")) {
                        e.intensity = std::clamp(number_of(get(pd, "CHHapticPatternKeyParameterValue"), 1.0), 0.0, 1.0);
                    }
                }
            }
            out.events.push_back(e);
        } else if (void* pr = get(item, "CHHapticPatternKeyParameter")) {
            if (is(cf_string_utf8(get(pr, "CHHapticPatternKeyParameterID")), "CHHapticDynamicParameterIDHapticIntensityControl")) {
                out.control.push_back({number_of(get(pr, "CHHapticPatternKeyTime"), 0.0),
                                       number_of(get(pr, "CHHapticPatternKeyParameterValue"), 1.0), false});
            }
        } else if (void* cv = get(item, "CHHapticPatternKeyParameterCurve")) {
            if (!is(cf_string_utf8(get(cv, "CHHapticPatternKeyParameterID")), "CHHapticDynamicParameterIDHapticIntensityControl")) continue;
            const double t0 = number_of(get(cv, "CHHapticPatternKeyTime"), 0.0);
            void* pts = get(cv, "CHHapticPatternKeyParameterCurveControlPoints");
            if (!pts || cf_kind_of(pts) != CfKind::kArray) continue;
            const uint64_t pn = msg<uint64_t>(pts, "count");
            for (uint64_t k = 0; k < pn; ++k) {
                void* pt = msg(pts, "objectAtIndex:", k);
                out.control.push_back({t0 + number_of(get(pt, "CHHapticPatternKeyTime"), 0.0),
                                       number_of(get(pt, "CHHapticPatternKeyParameterValue"), 1.0), k + 1 < pn});
            }
        } else {
            why = "pattern entry " + std::to_string(i) + " is not an Event, Parameter or ParameterCurve";
            return false;
        }
    }
    return true;
}

void* new_player(EngineObj* engine, void* pattern, void** error, bool advanced) {
    auto* pat = static_cast<PatternObj*>(pattern);
    if (!engine || !pat || !pat->data) {
        set_error(error, make_error(kErrInvalidPattern, "createPlayerWithPattern: without a pattern"));
        return nullptr;
    }
    auto* p = static_cast<PlayerObj*>(objc::alloc_object(advanced ? g_cls_adv_player : g_cls_player, sizeof(PlayerObj)));
    auto st = std::make_shared<PlayerState>();
    st->pattern = *pat->data;
    st->engine = engine_state(engine);
    p->state = new std::shared_ptr<PlayerState>(std::move(st));
    objc::set_object_dtor(p, +[](objc::ObjcObject* o) { delete static_cast<PlayerObj*>(o)->state; });
    set_error(error, nullptr);
    return objc::autorelease_object(p);
}

// CHHapticTimeImmediate is 0; engine times are -[CHHapticEngine currentTime] (steady seconds here).
double resolve_time(double t) { return t <= 0.0 ? now_s() : t; }

bool player_start(PlayerObj* p, double t, void** error) {
    if (!p || !p->state) return false;
    PlayerState& s = **p->state;
    if (!s.engine || !s.engine->running.load()) {
        set_error(error, make_error(kErrEngineNotRunning, "player started while its engine is stopped"));
        return false;
    }
    {
        std::lock_guard lock(g_mix_mtx);
        s.start = resolve_time(t);
        s.stop_at = -1.0;
        s.paused_at = -1.0;
    }
    mixer_add(*p->state);
    set_error(error, nullptr);
    return true;
}

}  // namespace

void set_haptics_sink(HapticsSink sink) { g_sink.store(sink, std::memory_order_release); }
HapticsSink haptics_sink() { return g_sink.load(std::memory_order_acquire); }

void register_core_haptics(loader::SymbolResolver& resolver) {
    using objc::IMP;
    using objc::ObjcClass;
    using objc::ObjcObject;
    using objc::SEL;
    ObjcClass* nsobj = objc::lookup_class("NSObject");
    auto cls = [&](const char* name, size_t size) {
        ObjcClass* c = objc::lookup_class(name);
        if (!c) c = objc::register_class(name, nsobj, size);
        c->instance_size = size;  // the core registers some of these names as bare classes
        resolver.register_host_symbol(std::string("_OBJC_CLASS_$_") + name, c);
        resolver.register_host_symbol(std::string("_OBJC_METACLASS_$_") + name, c->isa);
        return c;
    };
#define M(c, sel, ...) objc::register_method(c, sel, reinterpret_cast<IMP>(__VA_ARGS__))
#define CM(c, sel, ...) objc::register_class_method(c, sel, reinterpret_cast<IMP>(__VA_ARGS__))
    g_cls_engine = cls("CHHapticEngine", sizeof(EngineObj));
    g_cls_pattern = cls("CHHapticPattern", sizeof(PatternObj));
    ObjcClass* cls_event = cls("CHHapticEvent", sizeof(EventObj));
    ObjcClass* cls_eparam = cls("CHHapticEventParameter", sizeof(ParamObj));
    ObjcClass* cls_dparam = cls("CHHapticDynamicParameter", sizeof(ParamObj));
    g_cls_player = objc::register_class("_CHHapticPatternPlayer", nsobj, sizeof(PlayerObj));
    g_cls_adv_player = objc::register_class("_CHHapticAdvancedPatternPlayer", g_cls_player, sizeof(PlayerObj));
    // The mixer holds a player's state, never the player: one the game lets go of goes with its pool.
    objc::set_pool_managed(g_cls_player, true);
    objc::set_pool_managed(g_cls_adv_player, true);
    ObjcClass* cls_dev = objc::register_class("GCDeviceHaptics", nsobj, sizeof(ObjcObject));
    g_device_haptics = objc::alloc_object(cls_dev, sizeof(ObjcObject));

    // -[GCController haptics]: the virtual controller has rumble when a real one or the phone can vibrate.
    if (ObjcClass* gc = objc::lookup_class("GCController")) {
        M(gc, "haptics", +[](void*, SEL) -> void* {
            return g_sink.load(std::memory_order_acquire) ? g_device_haptics : nullptr;
        });
    }
    M(cls_dev, "createEngineWithLocality:", +[](void*, SEL, void* locality) -> void* {
        const std::string name = cf_string_utf8(locality);
        const int handles = handles_of(name);
        MLR_LOGI(kTag, "GCDeviceHaptics: engine for locality %s (%s)", name.c_str(),
                 handles == kLeftHandle ? "left motor" : handles == kRightHandle ? "right motor" : "both motors");
        return objc::autorelease_object(new_engine(handles));
    });

    // --- CHHapticEngine ---
    // +capabilitiesForHardware describes the Mac itself, which has no haptic actuator (controller rumble goes through
    // GCDeviceHaptics): supportsHaptics NO, as macOS answers.
    static ObjcClass* s_caps = objc::register_class("_CHHapticDeviceCapability", nsobj, sizeof(ObjcObject));
    M(s_caps, "supportsHaptics", +[](void*, SEL) -> bool { return false; });
    M(s_caps, "supportsAudio", +[](void*, SEL) -> bool { return false; });
    CM(g_cls_engine, "capabilitiesForHardware", +[](ObjcClass*, SEL) -> void* {
        static ObjcObject* s_obj = objc::alloc_object(s_caps, sizeof(ObjcObject));
        return s_obj;
    });
    M(g_cls_engine, "initAndReturnError:", +[](ObjcObject* self, SEL, void** error) -> void* {
        // The Mac's own engine: no actuator. Apple returns an engine whose start fails; nil with an error is what the
        // game gets for hardware without haptics.
        objc::release_object(self);
        set_error(error, make_error(-4809, "CHHapticEngine for the Mac itself: no haptic hardware"));
        return nullptr;
    });
    M(g_cls_engine, "startAndReturnError:", +[](EngineObj* e, SEL, void** error) -> bool {
        if (e && e->state) engine_state(e)->running.store(true);
        set_error(error, nullptr);
        return e != nullptr;
    });
    M(g_cls_engine, "startWithCompletionHandler:", +[](EngineObj* e, SEL, void* blk) {
        if (e && e->state) engine_state(e)->running.store(true);
        if (blk) call_completion(darwin_Block_copy(blk));
    });
    M(g_cls_engine, "stopWithCompletionHandler:", +[](EngineObj* e, SEL, void* blk) {
        if (e && e->state) engine_state(e)->running.store(false);  // the mixer drops its players
        if (blk) call_completion(darwin_Block_copy(blk));
    });
    M(g_cls_engine, "currentTime", +[](EngineObj*, SEL) -> double { return now_s(); });
    auto set_block = +[](void** slot, void* blk) {
        void* copy = blk ? darwin_Block_copy(blk) : nullptr;
        if (*slot) darwin_Block_release(*slot);
        *slot = copy;
    };
    static decltype(set_block) s_set_block = set_block;
    M(g_cls_engine, "setStoppedHandler:", +[](EngineObj* e, SEL, void* blk) { if (e) s_set_block(&e->stopped_handler, blk); });
    M(g_cls_engine, "stoppedHandler", +[](EngineObj* e, SEL) -> void* { return e ? e->stopped_handler : nullptr; });
    M(g_cls_engine, "setResetHandler:", +[](EngineObj* e, SEL, void* blk) { if (e) s_set_block(&e->reset_handler, blk); });
    M(g_cls_engine, "resetHandler", +[](EngineObj* e, SEL) -> void* { return e ? e->reset_handler : nullptr; });
    M(g_cls_engine, "setPlaysHapticsOnly:", +[](EngineObj* e, SEL, bool v) { if (e) e->haptics_only = v; });
    M(g_cls_engine, "playsHapticsOnly", +[](EngineObj* e, SEL) -> bool { return e && e->haptics_only; });
    M(g_cls_engine, "setPlaysAudioOnly:", +[](EngineObj*, SEL, bool) {});
    M(g_cls_engine, "playsAudioOnly", +[](EngineObj*, SEL) -> bool { return false; });
    M(g_cls_engine, "setIsAutoShutdownEnabled:", +[](EngineObj* e, SEL, bool v) { if (e) e->auto_shutdown = v; });
    M(g_cls_engine, "isAutoShutdownEnabled", +[](EngineObj* e, SEL) -> bool { return e && e->auto_shutdown; });
    M(g_cls_engine, "isMutedForHaptics", +[](EngineObj*, SEL) -> bool { return false; });
    M(g_cls_engine, "setIsMutedForHaptics:", +[](EngineObj*, SEL, bool) {});
    M(g_cls_engine, "createPlayerWithPattern:error:", +[](EngineObj* e, SEL, void* pat, void** error) -> void* {
        return new_player(e, pat, error, false);
    });
    M(g_cls_engine, "createAdvancedPlayerWithPattern:error:", +[](EngineObj* e, SEL, void* pat, void** error) -> void* {
        return new_player(e, pat, error, true);
    });
    M(g_cls_engine, "playPatternFromURL:error:", +[](EngineObj*, SEL, void*, void** error) -> bool {
        set_error(error, make_error(kErrInvalidPattern, "AHAP files are not read (playPatternFromURL:)"));
        return false;
    });
    M(g_cls_engine, "playPatternFromData:error:", +[](EngineObj*, SEL, void*, void** error) -> bool {
        set_error(error, make_error(kErrInvalidPattern, "AHAP data is not read (playPatternFromData:)"));
        return false;
    });

    // --- CHHapticEventParameter / CHHapticDynamicParameter ---
    M(cls_eparam, "initWithParameterID:value:", +[](ParamObj* p, SEL, void* id, float v) -> void* {
        if (p) { p->id = id; p->value = v; }
        return p;
    });
    M(cls_dparam, "initWithParameterID:value:relativeTime:", +[](ParamObj* p, SEL, void* id, float v, double t) -> void* {
        if (p) { p->id = id; p->value = v; p->time = t; }
        return p;
    });
    for (ObjcClass* c : {cls_eparam, cls_dparam}) {
        M(c, "parameterID", +[](ParamObj* p, SEL) -> void* { return p ? p->id : nullptr; });
        M(c, "value", +[](ParamObj* p, SEL) -> float { return p ? p->value : 0.0f; });
        M(c, "setValue:", +[](ParamObj* p, SEL, float v) { if (p) p->value = v; });
    }
    M(cls_dparam, "relativeTime", +[](ParamObj* p, SEL) -> double { return p ? p->time : 0.0; });
    M(cls_dparam, "setRelativeTime:", +[](ParamObj* p, SEL, double t) { if (p) p->time = t; });

    // --- CHHapticEvent ---
    static auto event_init = +[](EventObj* e, void* type, void* params, double t, double dur) -> void* {
        if (!e) return nullptr;
        e->ev = HapticEvent{};
        const std::string ty = cf_string_utf8(type);
        e->ev.transient = is(ty, "CHHapticEventTypeHapticTransient");
        e->audio = !e->ev.transient && !is(ty, "CHHapticEventTypeHapticContinuous");
        e->ev.time = t;
        e->ev.duration = dur;
        if (params && cf_kind_of(params) == CfKind::kArray) {
            const uint64_t n = msg<uint64_t>(params, "count");
            for (uint64_t i = 0; i < n; ++i) add_event_param(e->ev, msg(params, "objectAtIndex:", i));
        }
        return e;
    };
    M(cls_event, "initWithEventType:parameters:relativeTime:", +[](EventObj* e, SEL, void* ty, void* ps, double t) -> void* {
        return event_init(e, ty, ps, t, 0.0);
    });
    M(cls_event, "initWithEventType:parameters:relativeTime:duration:", +[](EventObj* e, SEL, void* ty, void* ps, double t, double d) -> void* {
        return event_init(e, ty, ps, t, d);
    });
    M(cls_event, "relativeTime", +[](EventObj* e, SEL) -> double { return e ? e->ev.time : 0.0; });
    M(cls_event, "setRelativeTime:", +[](EventObj* e, SEL, double t) { if (e) e->ev.time = t; });
    M(cls_event, "duration", +[](EventObj* e, SEL) -> double { return e ? e->ev.duration : 0.0; });
    M(cls_event, "setDuration:", +[](EventObj* e, SEL, double d) { if (e) e->ev.duration = d; });

    // --- CHHapticPattern ---
    static auto pattern_from_events = +[](ObjcObject* self, void* events, void* params, void** error) -> void* {
        auto data = std::make_shared<PatternData>();
        if (events && cf_kind_of(events) == CfKind::kArray) {
            const uint64_t n = msg<uint64_t>(events, "count");
            for (uint64_t i = 0; i < n; ++i) {
                auto* e = static_cast<EventObj*>(msg(events, "objectAtIndex:", i));
                if (e && !e->audio) data->events.push_back(e->ev);
            }
        }
        if (params && cf_kind_of(params) == CfKind::kArray) {
            const uint64_t n = msg<uint64_t>(params, "count");
            for (uint64_t i = 0; i < n; ++i) {
                auto* p = static_cast<ParamObj*>(msg(params, "objectAtIndex:", i));
                if (p && is(cf_string_utf8(p->id), "CHHapticDynamicParameterIDHapticIntensityControl")) {
                    data->control.push_back({p->time, p->value, false});
                }
            }
        }
        set_error(error, nullptr);
        return new_pattern_obj(self, std::move(data));
    };
    M(g_cls_pattern, "initWithEvents:parameters:error:", +[](ObjcObject* self, SEL, void* ev, void* ps, void** error) -> void* {
        return pattern_from_events(self, ev, ps, error);
    });
    M(g_cls_pattern, "initWithEvents:parameterCurves:error:", +[](ObjcObject* self, SEL, void* ev, void*, void** error) -> void* {
        return pattern_from_events(self, ev, nullptr, error);  // CHHapticParameterCurve objects: not built by any game here
    });
    M(g_cls_pattern, "initWithDictionary:error:", +[](ObjcObject* self, SEL, void* dict, void** error) -> void* {
        auto data = std::make_shared<PatternData>();
        std::string why;
        const bool good = parse_pattern_dict(dict, *data, why);
        // The pattern is copied out. Control writes one with some two hundred events for every rumble: 13 dictionaries
        // and numbers an event stayed for good (log 2026-12-14: 821 thousand of them after 35 minutes).
        drop_literal_refs(dict);
        if (!good) {
            objc::release_object(self);
            set_error(error, make_error(kErrInvalidPattern, why.c_str()));
            return nullptr;
        }
        set_error(error, nullptr);
        return new_pattern_obj(self, std::move(data));
    });
    M(g_cls_pattern, "duration", +[](PatternObj* p, SEL) -> double { return p && p->data ? (*p->data)->duration : 0.0; });

    // --- Pattern players ---
    M(g_cls_player, "startAtTime:error:", +[](PlayerObj* p, SEL, double t, void** error) -> bool {
        return player_start(p, t, error);
    });
    M(g_cls_player, "stopAtTime:error:", +[](PlayerObj* p, SEL, double t, void** error) -> bool {
        if (p && p->state) {
            std::lock_guard lock(g_mix_mtx);
            (*p->state)->stop_at = resolve_time(t);
        }
        set_error(error, nullptr);
        return p != nullptr;
    });
    M(g_cls_player, "cancelAndReturnError:", +[](PlayerObj* p, SEL, void** error) -> bool {
        if (p && p->state) {
            std::lock_guard lock(g_mix_mtx);
            (*p->state)->stop_at = now_s();
        }
        set_error(error, nullptr);
        return p != nullptr;
    });
    M(g_cls_player, "sendParameters:atTime:error:", +[](PlayerObj* p, SEL, void* params, double t, void** error) -> bool {
        if (p && p->state && params && cf_kind_of(params) == CfKind::kArray) {
            const uint64_t n = msg<uint64_t>(params, "count");
            for (uint64_t i = 0; i < n; ++i) {
                auto* dp = static_cast<ParamObj*>(msg(params, "objectAtIndex:", i));
                if (!dp || !is(cf_string_utf8(dp->id), "CHHapticDynamicParameterIDHapticIntensityControl")) continue;
                std::lock_guard lock(g_mix_mtx);
                (*p->state)->live_control = std::clamp<double>(dp->value, 0.0, 1.0);
                (*p->state)->live_from = resolve_time(t) + dp->time;
            }
        }
        set_error(error, nullptr);
        return p != nullptr;
    });
    M(g_cls_player, "scheduleParameterCurve:atTime:error:", +[](PlayerObj* p, SEL, void*, double, void** error) -> bool {
        set_error(error, nullptr);  // CHHapticParameterCurve objects: accepted, the intensity stays as it is
        return p != nullptr;
    });
    M(g_cls_player, "isMuted", +[](PlayerObj* p, SEL) -> bool { return p && p->state && (*p->state)->muted; });
    M(g_cls_player, "setIsMuted:", +[](PlayerObj* p, SEL, bool v) {
        if (!p || !p->state) return;
        std::lock_guard lock(g_mix_mtx);
        (*p->state)->muted = v;
    });
    M(g_cls_adv_player, "pauseAtTime:error:", +[](PlayerObj* p, SEL, double t, void** error) -> bool {
        if (p && p->state) {
            std::lock_guard lock(g_mix_mtx);
            (*p->state)->paused_at = resolve_time(t);
        }
        set_error(error, nullptr);
        return p != nullptr;
    });
    M(g_cls_adv_player, "resumeAtTime:error:", +[](PlayerObj* p, SEL, double t, void** error) -> bool {
        if (p && p->state) {
            std::lock_guard lock(g_mix_mtx);
            PlayerState& s = **p->state;
            if (s.paused_at >= 0.0 && s.start >= 0.0) s.start += resolve_time(t) - s.paused_at;
            s.paused_at = -1.0;
        }
        set_error(error, nullptr);
        return p != nullptr;
    });
    M(g_cls_adv_player, "seekToOffset:error:", +[](PlayerObj* p, SEL, double off, void** error) -> bool {
        if (p && p->state) {
            std::lock_guard lock(g_mix_mtx);
            if ((*p->state)->start >= 0.0) (*p->state)->start = now_s() - off;
        }
        set_error(error, nullptr);
        return p != nullptr;
    });
    M(g_cls_adv_player, "loopEnabled", +[](PlayerObj* p, SEL) -> bool { return p && p->state && (*p->state)->loop; });
    M(g_cls_adv_player, "setLoopEnabled:", +[](PlayerObj* p, SEL, bool v) {
        if (!p || !p->state) return;
        std::lock_guard lock(g_mix_mtx);
        (*p->state)->loop = v;
    });
    M(g_cls_adv_player, "setCompletionHandler:", +[](PlayerObj* p, SEL, void* blk) {
        if (!p || !p->state) return;
        void* copy = blk ? darwin_Block_copy(blk) : nullptr;
        std::lock_guard lock(g_mix_mtx);
        if ((*p->state)->completion) darwin_Block_release((*p->state)->completion);
        (*p->state)->completion = copy;
    });
#undef M
#undef CM
    MLR_LOGI(kTag, "CoreHaptics: engines on the virtual controller %s", g_sink.load() ? "on" : "off (nothing can vibrate)");
}

}  // namespace machlator::frameworks
