#include "discord_stub.hpp"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

#include "../core/logger.hpp"

namespace machlator::frameworks {
namespace {

constexpr const char* kTag = "MLR_DISCORD";
constexpr const char* kLib = "libdiscord_partner_sdk.dylib";

// How a function of the C API is answered; tools/gen_discord_stub.py reads it from how the SDK's own C++ wrapper
// (discordpp.h) calls each function.
enum class StubKind : uint8_t {
    kVoid,       // nothing to answer (setters, Drop, Connect, RunCallbacks, Set...Callback: the callback is never called)
    kRetZero,    // an integer, bool, enum or id: 0 / false (Client::Status 0 = Disconnected; an optional: absent)
    kRetFloat,   // a float (volumes, thresholds): 0
    kInit,       // Init / InitWithBases / InitWithOptions / Clone: the object's opaque pointer becomes a dummy object
    kOutObject,  // fills a handle (UserHandle, Call, ...): a dummy object, whose getters answer empty again
    kOutBuf,     // fills a Discord_String / ...Span {ptr, size}: empty, ptr from malloc (the wrapper Discord_Free's it)
    kOutZero,    // fills a Discord_Properties (24 bytes) or an enum: zeroed
    kAlloc,      // Discord_Alloc(size)
    kFree,       // Discord_Free(ptr)
};

struct StubEntry {
    const char* name;
    StubKind kind;
    uint8_t arg;   // out-parameter index (kOutObject / kOutBuf / kOutZero)
    uint8_t size;  // out-parameter size in bytes (kOutZero)
};

constexpr StubEntry kTable[] = {
#include "discord_stub_table.inl"
};
constexpr size_t kCount = sizeof(kTable) / sizeof(kTable[0]);

// What a handle's opaque pointer points at: never read by the game (only passed back to the stub).
alignas(16) uint8_t g_dummy_object[64];
std::atomic<bool> g_called[kCount];

const char* kind_name(StubKind k) {
    switch (k) {
        case StubKind::kVoid: return "no-op";
        case StubKind::kRetZero: return "returns 0";
        case StubKind::kRetFloat: return "returns 0.0";
        case StubKind::kInit: return "dummy object";
        case StubKind::kOutObject: return "dummy handle";
        case StubKind::kOutBuf: return "empty string/list";
        case StubKind::kOutZero: return "zeroed out-value";
        case StubKind::kAlloc: return "malloc";
        case StubKind::kFree: return "free";
    }
    return "?";
}

template <size_t I>
uint64_t answer(const uint64_t (&a)[8]) {
    constexpr StubEntry e = kTable[I];
    if (!g_called[I].exchange(true, std::memory_order_relaxed)) {
        MLR_LOGI(kTag, "Discord stub: %s called (%s)", e.name + 1, kind_name(e.kind));
    }
    void* out = (e.arg < 8) ? reinterpret_cast<void*>(a[e.arg]) : nullptr;
    switch (e.kind) {
        case StubKind::kInit:
            if (a[0]) *reinterpret_cast<void**>(a[0]) = g_dummy_object;
            return 0;
        case StubKind::kOutObject:
            if (out) *static_cast<void**>(out) = g_dummy_object;
            return 0;
        case StubKind::kOutBuf:
            if (out) {
                auto* p = static_cast<uint64_t*>(out);
                p[0] = reinterpret_cast<uint64_t>(std::calloc(1, 16));
                p[1] = 0;
            }
            return 0;
        case StubKind::kOutZero:
            if (out) std::memset(out, 0, e.size);
            return 0;
        case StubKind::kAlloc:
            return reinterpret_cast<uint64_t>(std::malloc(a[0] ? a[0] : 1));
        case StubKind::kFree:
            std::free(reinterpret_cast<void*>(a[0]));
            return 0;
        default:
            return 0;
    }
}

template <size_t I>
uint64_t entry(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7) {
    const uint64_t a[8] = {a0, a1, a2, a3, a4, a5, a6, a7};
    return answer<I>(a);
}

template <size_t I>
float entry_float(uint64_t a0, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    const uint64_t a[8] = {a0, 0, 0, 0, 0, 0, 0, 0};
    answer<I>(a);
    return 0.0f;
}

template <size_t... I>
void register_all(loader::SymbolResolver& resolver, std::index_sequence<I...>) {
    void* const fns[] = {(kTable[I].kind == StubKind::kRetFloat ? reinterpret_cast<void*>(&entry_float<I>)
                                                                 : reinterpret_cast<void*>(&entry<I>))...};
    for (size_t i = 0; i < kCount; ++i) resolver.register_host_library_symbol(kLib, kTable[i].name, fns[i]);
}

}  // namespace

size_t register_discord_stub(loader::SymbolResolver& resolver, loader::DyldRuntime& dyld, bool on) {
    if (!on) {
        MLR_LOGI(kTag, "Discord SDK stub off (game setting): %s is loaded from the game if it uses one", kLib);
        return 0;
    }
    dyld.add_host_provided_dylib(kLib);
    register_all(resolver, std::make_index_sequence<kCount>{});
    MLR_LOGI(kTag, "Discord SDK replaced by stub (%zu symbols) for %s, if the game uses it: offline, no threads, "
             "callbacks never called", kCount, kLib);
    return kCount;
}

size_t report_discord_stub_unknown(const loader::SymbolResolver& resolver) {
    const std::string prefix = std::string(kLib) + ":";
    size_t n = 0;
    for (const auto& s : resolver.unresolved_log()) {
        if (s.rfind(prefix, 0) != 0) continue;
        MLR_LOGW(kTag, "Discord stub: unknown symbol %s (bound to the logging trampoline, answers 0)",
                 s.c_str() + prefix.size());
        ++n;
    }
    return n;
}

}  // namespace machlator::frameworks
