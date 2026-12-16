// Rewired, the input library many Unity games bring along (an IL2CPP game's copy of it, inside GameAssembly.dylib). It
// finds controllers with IOKit's HID manager; the virtual one is in frameworks/iokit_hid.cpp. Two things are done here,
// for any game with the library; no game is named in the code.
//
// 1. A controller that is there before the game starts is there for the library from its first look, as one plugged into
//    a Mac is. Otherwise the runtime shows it with the player's first press: a controller plugged in while the game runs,
//    which a game may not ask about again.
// 2. After the player has pressed something, the log says what the library makes of the controller: whether it is
//    listed, whether it is known (its hardware type), which player has it, with how many button maps, and what Unity
//    itself lists. The Long Dark (logs of 2026-12-13, report of 2026-12-14) opens the virtual pad, takes its values
//    and does nothing with them, and the runtime's side of it looks right to the end.
//
// The library is asked through IL2CPP's own functions, by the names of its public interface, on the thread and at the
// moment it has just taken the controller's values itself.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>

#include "../../core/logger.hpp"
#include "../../frameworks/frameworks_core.hpp"
#include "../../game/engine_module.hpp"
#include "../../loader/dyld_compat.hpp"

namespace machlator::engines::unity {
namespace {

constexpr const char* kTag = "MLR_UNITY";

// il2cpp-api.h; objects, classes, methods and types are opaque here.
struct Api {
    void* (*domain_get)() = nullptr;
    const void** (*domain_get_assemblies)(const void* domain, size_t* size) = nullptr;
    const void* (*assembly_get_image)(const void* assembly) = nullptr;
    const char* (*image_get_name)(const void* image) = nullptr;
    void* (*class_from_name)(const void* image, const char* ns, const char* name) = nullptr;
    const void* (*class_get_methods)(void* klass, void** iter) = nullptr;
    void* (*class_get_parent)(void* klass) = nullptr;
    const char* (*method_get_name)(const void* method) = nullptr;
    uint32_t (*method_get_param_count)(const void* method) = nullptr;
    const void* (*method_get_param)(const void* method, uint32_t index) = nullptr;
    int (*type_get_type)(const void* type) = nullptr;
    void* (*runtime_invoke)(const void* method, void* obj, void** params, void** exc) = nullptr;
    void* (*object_get_class)(void* obj) = nullptr;
    void* (*object_unbox)(void* obj) = nullptr;
    const uint16_t* (*string_chars)(void* str) = nullptr;
    int (*string_length)(void* str) = nullptr;
    uint32_t (*array_length)(void* array) = nullptr;
    uint32_t (*array_object_header_size)() = nullptr;
};
Api g_api;
uintptr_t g_lo = 0, g_hi = 0;  // GameAssembly.dylib: written before any of its code runs
bool in_game_code(const void* p) {
    const auto a = reinterpret_cast<uintptr_t>(p);
    return a >= g_lo && a < g_hi;
}

// Il2CppTypeEnum
constexpr int kTypeI4 = 0x08, kTypeValue = 0x11, kTypeAny = -1;

// A method by name and parameters, looked for from `klass` up. Overloads are told apart by the parameters' kinds: a
// number handed to a method that takes a string would be taken for an object.
const void* find_method(void* klass, const char* name, std::initializer_list<int> params) {
    for (void* k = klass; k; k = g_api.class_get_parent(k)) {
        void* iter = nullptr;
        while (const void* m = g_api.class_get_methods(k, &iter)) {
            const char* n = g_api.method_get_name(m);
            if (!n || std::string_view(n) != name || g_api.method_get_param_count(m) != params.size()) continue;
            bool same = true;
            uint32_t i = 0;
            for (int want : params) {
                const void* t = g_api.method_get_param(m, i++);
                same = same && t && (want == kTypeAny || g_api.type_get_type(t) == want);
            }
            if (same) return m;
        }
    }
    return nullptr;
}

// What a call answered: nothing (no such method in this build, or it threw), or an object (a number is in a box).
struct Answer {
    bool ok = false;
    void* obj = nullptr;
    std::string text() const;
    int64_t number(int64_t none = -1) const {
        return ok && obj ? *static_cast<const int32_t*>(g_api.object_unbox(obj)) : none;
    }
    const char* yes_no() const {
        return !ok || !obj ? "?" : *static_cast<const uint8_t*>(g_api.object_unbox(obj)) ? "yes" : "no";
    }
};
Answer invoke(const void* method, void* obj, void** params) {
    if (!method) return {};
    void* exc = nullptr;
    void* r = g_api.runtime_invoke(method, obj, params, &exc);
    if (exc) return {};
    return {true, r};
}
Answer ask(void* obj, const char* name) {
    if (!obj) return {};
    return invoke(find_method(g_api.object_get_class(obj), name, {}), obj, nullptr);
}
std::string string_of(void* str) {
    if (!str) return "(none)";
    const uint16_t* c = g_api.string_chars(str);
    const int n = g_api.string_length(str);
    std::string out;
    for (int i = 0; c && i < n && i < 96; ++i) {
        const uint16_t u = c[i];
        if (u < 0x80) {
            out += u < 0x20 ? ' ' : static_cast<char>(u);
        } else if (u < 0x800) {
            out += static_cast<char>(0xC0 | (u >> 6));
            out += static_cast<char>(0x80 | (u & 0x3F));
        } else if (u >= 0xD800 && u < 0xE000) {
            out += '?';
        } else {
            out += static_cast<char>(0xE0 | (u >> 12));
            out += static_cast<char>(0x80 | ((u >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (u & 0x3F));
        }
    }
    return out;
}
std::string Answer::text() const { return ok ? "'" + string_of(obj) + "'" : "?"; }

void* class_in(const char* image_name, const char* ns, const char* name) {
    void* domain = g_api.domain_get();
    size_t n = 0;
    const void** all = domain ? g_api.domain_get_assemblies(domain, &n) : nullptr;
    for (size_t i = 0; all && i < n; ++i) {
        const void* image = g_api.assembly_get_image(all[i]);
        const char* in = image ? g_api.image_get_name(image) : nullptr;
        if (!in || std::string_view(in).substr(0, std::string_view(image_name).size()) != image_name) continue;
        if (void* k = g_api.class_from_name(image, ns, name)) return k;
    }
    return nullptr;
}
// Only from managed code's thread: the first look is at the library's own call of IOHIDManagerOpen.
void* rewired() {
    static std::atomic<void*> s_class{nullptr};
    static std::atomic<bool> s_looked{false};
    if (!s_looked.load(std::memory_order_acquire)) {
        s_class.store(class_in("Rewired_Core", "Rewired", "ReInput"), std::memory_order_relaxed);
        s_looked.store(true, std::memory_order_release);
    }
    return s_class.load(std::memory_order_relaxed);
}

void report(int seconds) {
    void* re = rewired();
    if (!re) return;
    const Answer ready = invoke(find_method(re, "get_isReady", {}), nullptr, nullptr);
    void* controllers = invoke(find_method(re, "get_controllers", {}), nullptr, nullptr).obj;
    MLR_LOGI(kTag, "Rewired, %d s after the first press: ready %s, %lld controller(s), the last one used is of type %lld "
             "(0 keyboard, 1 mouse, 2 controller)", seconds, ready.yes_no(),
             static_cast<long long>(ask(controllers, "get_joystickCount").number()),
             static_cast<long long>(ask(controllers, "GetLastActiveControllerType").number()));
    const Answer list = ask(controllers, "GetJoysticks");
    if (list.ok && list.obj) {
        const uint32_t n = g_api.array_length(list.obj);
        auto** items = reinterpret_cast<void**>(static_cast<uint8_t*>(list.obj) + g_api.array_object_header_size());
        for (uint32_t i = 0; i < n && i < 4; ++i) {
            void* j = items[i];
            if (!j) continue;
            char guid[40] = "?";
            if (const Answer g = ask(j, "get_hardwareTypeGuid"); g.ok && g.obj) {
                const auto* b = static_cast<const uint8_t*>(g_api.object_unbox(g.obj));
                bool any = false;
                for (int k = 0; k < 16; ++k) any = any || b[k];
                std::snprintf(guid, sizeof(guid), any ? "%02x%02x%02x%02x-%02x%02x-%02x%02x" : "not known to it",
                              b[3], b[2], b[1], b[0], b[5], b[4], b[7], b[6]);
            }
            MLR_LOGI(kTag, "Rewired controller %u: name %s, hardware %s, type %s, on %s, %lld buttons, %lld axes, a button is down: %s",
                     i, ask(j, "get_name").text().c_str(), ask(j, "get_hardwareName").text().c_str(), guid,
                     ask(j, "get_enabled").yes_no(), static_cast<long long>(ask(j, "get_buttonCount").number()),
                     static_cast<long long>(ask(j, "get_axisCount").number()), ask(j, "GetAnyButton").yes_no());
        }
    }
    void* players = invoke(find_method(re, "get_players", {}), nullptr, nullptr).obj;
    const int64_t count = ask(players, "get_playerCount").number(0);
    for (int32_t i = 0; players && i < count && i < 2; ++i) {
        void* arg[] = {&i};
        void* p = invoke(find_method(g_api.object_get_class(players), "GetPlayer", {kTypeI4}), players, arg).obj;
        void* has = ask(p, "get_controllers").obj;
        if (!has) continue;
        std::string maps = "?";
        if (void* helper = ask(has, "get_maps").obj) {
            int32_t type = 2, id = 0;  // ControllerType.Joystick, the first one
            void* args[] = {&type, &id};
            void* all = invoke(find_method(g_api.object_get_class(helper), "GetMaps", {kTypeValue, kTypeI4}), helper, args).obj;
            const int64_t m = ask(all, "get_Count").number(all ? -1 : 0);
            maps = std::to_string(m) + " map(s)";
            const void* item = all ? find_method(g_api.object_get_class(all), "get_Item", {kTypeI4}) : nullptr;
            for (int32_t k = 0; k < m && k < 8; ++k) {
                void* at[] = {&k};
                void* map = invoke(item, all, at).obj;
                if (!map) break;
                char one[96];
                std::snprintf(one, sizeof(one), "%s category %lld, layout %lld, on %s, %lld buttons", k ? ";" : ":",
                              static_cast<long long>(ask(map, "get_categoryId").number()),
                              static_cast<long long>(ask(map, "get_layoutId").number()), ask(map, "get_enabled").yes_no(),
                              static_cast<long long>(ask(map, "get_buttonMapCount").number()));
                maps += one;
            }
        }
        MLR_LOGI(kTag, "Rewired player %d %s: playing %s, %lld controller(s), one of its buttons is down: %s, %s", i,
                 ask(p, "get_name").text().c_str(), ask(p, "get_isPlaying").yes_no(),
                 static_cast<long long>(ask(has, "get_joystickCount").number()), ask(p, "GetAnyButton").yes_no(), maps.c_str());
    }
    if (void* input = class_in("UnityEngine", "UnityEngine", "Input")) {
        const Answer names = invoke(find_method(input, "GetJoystickNames", {}), nullptr, nullptr);
        std::string line;
        const uint32_t n = names.ok && names.obj ? g_api.array_length(names.obj) : 0;
        auto** items = n ? reinterpret_cast<void**>(static_cast<uint8_t*>(names.obj) + g_api.array_object_header_size()) : nullptr;
        for (uint32_t i = 0; i < n && i < 8; ++i) line += (i ? ", '" : "'") + string_of(items[i]) + "'";
        MLR_LOGI(kTag, "Unity's own list of controllers: %s", names.ok ? (n ? line.c_str() : "empty") : "not in this build");
    }
}

// iokit_hid.cpp: `caller` opens a HID manager that looks for controllers.
bool pad_from_start(const void* caller) { return in_game_code(caller) && rewired(); }

// iokit_hid.cpp: the game's callback `cb` has just taken a controller's values from its queue, on this thread.
void values_taken(const void* cb) {
    if (!in_game_code(cb)) return;
    using Clock = std::chrono::steady_clock;
    static const Clock::time_point s_first = Clock::now();
    static std::atomic<int> s_done{0};
    static constexpr int kAt[] = {2, 15, 60};
    const int i = s_done.load(std::memory_order_relaxed);
    if (i >= 3) return;
    const int sec = static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - s_first).count());
    if (sec < kAt[i]) return;
    int expected = i;
    if (s_done.compare_exchange_strong(expected, i + 1)) report(sec);
}

void on_game_code_mapped(loader::LoadedImage& img, const game::RunnerConfig&) {
    const std::string& path = img.parsed.path;
    const size_t slash = path.rfind('/');
    if (path.compare(slash == std::string::npos ? 0 : slash + 1, std::string::npos, "GameAssembly.dylib") != 0 || g_lo) return;
    bool all = true;
    auto get = [&](const char* name, auto& fn) {
        uint64_t off = 0;
        bool weak = false;
        if (img.parsed.find_export(std::string("_il2cpp_") + name, off, weak)) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(img.base + off);
        } else {
            all = false;
        }
    };
    get("domain_get", g_api.domain_get);
    get("domain_get_assemblies", g_api.domain_get_assemblies);
    get("assembly_get_image", g_api.assembly_get_image);
    get("image_get_name", g_api.image_get_name);
    get("class_from_name", g_api.class_from_name);
    get("class_get_methods", g_api.class_get_methods);
    get("class_get_parent", g_api.class_get_parent);
    get("method_get_name", g_api.method_get_name);
    get("method_get_param_count", g_api.method_get_param_count);
    get("method_get_param", g_api.method_get_param);
    get("type_get_type", g_api.type_get_type);
    get("runtime_invoke", g_api.runtime_invoke);
    get("object_get_class", g_api.object_get_class);
    get("object_unbox", g_api.object_unbox);
    get("string_chars", g_api.string_chars);
    get("string_length", g_api.string_length);
    get("array_length", g_api.array_length);
    get("array_object_header_size", g_api.array_object_header_size);
    if (!all) {
        MLR_LOGW(kTag, "GameAssembly.dylib exports only a part of IL2CPP's interface: Rewired is not asked about controllers");
        return;
    }
    g_hi = img.span_start + img.span_size;
    g_lo = img.span_start;
    frameworks::set_hid_game_hooks(&pad_from_start, &values_taken);
}

game::ImageHookRegistration g_registration(&on_game_code_mapped);

}  // namespace
}  // namespace machlator::engines::unity
