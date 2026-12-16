#pragma once

#include "../loader/dyld_compat.hpp"
#include "../loader/symbol_resolver.hpp"

namespace machlator::frameworks {

// The Discord Social SDK (libdiscord_partner_sdk.dylib, C API cdiscord.h) answered offline: when `on`, the bundled
// library is not mapped (DyldRuntime::add_host_provided_dylib) and every function of its C API binds to a stub that
// behaves as if Discord were absent: the client stays Disconnected, nothing is connected, no thread is started, callbacks
// are never called, getters answer empty strings / lists / handles that answer empty again. Each stub function logs
// its first call. Off: the game maps and runs the real library. Returns the number of functions registered (0 = off).
// First user: Palworld (the SDK's WebSocketClient thread aborted the game, 0.1.60).
size_t register_discord_stub(loader::SymbolResolver& resolver, loader::DyldRuntime& dyld, bool on);

// After the game's images are bound: the imports from the stubbed library the stub does not know (bound to the
// runner's logging trampoline instead), logged as "Discord stub: unknown symbol <name>". Returns their number.
size_t report_discord_stub_unknown(const loader::SymbolResolver& resolver);

}  // namespace machlator::frameworks
