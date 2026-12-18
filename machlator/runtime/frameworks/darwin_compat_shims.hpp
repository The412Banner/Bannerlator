#pragma once

#include <string>

#include "../loader/dyld_compat.hpp"
#include "../loader/symbol_resolver.hpp"

namespace machlator::frameworks {

// Host implementations of what macOS arm64 games import beyond the core's first set. Carried over from the Lies of P
// port (UE4 4.27, LiesofP 1.5.0), where they ran that game: libSystem calls Cyberpunk 2077 never makes (Mach ports and
// exception ports of PLCrashReporter, malloc zones, posix_spawn, a few BSD socket calls, vm_page_size and friends), dyld
// image queries, CoreVideo (CVDisplayLink), IOKit HID and power sources, Carbon keyboard layout, Security code signing,
// and the Steam API: libsteam_api.dylib is registered as host-provided and never mapped, so the game runs offline
// without a Steam client.
//
// Core code since 0.1.68 (it was the UE4 module's ue4_shims.cpp; nothing in it is Unreal's): the UE module registers it
// for its games, and the runner registers it for a game that has neither an engine module nor a profile (Control,
// 0.1.67 log 174258), after every other core shim. Cyberpunk 2077 (a profile, no module) keeps the set it was tested
// with: these registrations replace some of the core's own per library.
void register_darwin_compat_shims(loader::SymbolResolver& resolver, loader::DyldRuntime& dyld);

// The hardware address of the Mac's built-in network interface en0 (RunnerConfig::mac_address, the launcher's game
// setting "Mac's network address"): six bytes as "aa:bb:cc:dd:ee:ff" ('-' or no separators also read). A Mac App Store
// game checks its receipt (Contents/_MASReceipt/receipt) against SHA-1(en0's address + the receipt's opaque value +
// the bundle id), Apple's receipt validation scheme, and quits with exit(173) when it does not match. IOKit then shows
// one interface en0 (IOBSDNameMatching, IOBuiltin, IOMACAddress) with this address; with none set (or text that is not
// an address, which is logged) there is no en0, as before. Returns false for text that is not an address. Before the
// game starts.
bool set_mac_address(const std::string& text);

// Game setting "Steam DRM-free": the offline Steam API shim pretends SteamAPI_Init succeeded (returns true / OK),
// so a game that refuses to start without Steam can run offline. Before the game starts.
void set_steam_drm_free(bool on);

// Bannerlator: with Steam DRM-free on, a flat Steam API function the offline shim does not have (SteamAPI_* /
// SteamInternal_*) answers 0 / false / none instead of being missing: Steamworks.NET games call such functions every
// frame (The Long Dark: SteamAPI_ISteamInput_RunFrame from Rewired), and an EntryPointNotFoundException there broke
// their input. Null when DRM-free is off or the name is not a Steam API function.
void* steam_offline_stub(const char* symbol);

// Launcher Debug switch "Free-running frame timer": CVDisplayLink ticks from a timer of its own again, as before
// 0.3.69, instead of on the panel's refreshes (vsync_pacer.hpp). Before the game starts.
void set_free_display_link(bool on);

// Version-0 run loop sources of this runtime's CFRunLoop, for host code (iokit_hid.cpp): `perform(info)` runs on the
// thread of every run loop the source is scheduled on (`mode`: a CFString, nullptr = default mode) after a signal.
// The source is returned +1 and holds `info` unretained.
void* rl_source_create_host(void* info, void (*perform)(void*));
void rl_source_schedule_host(void* run_loop, void* source, void* mode, bool add);
void rl_source_signal_host(void* source);

// The text of an os_log message (_os_log_impl's format string and its packed argument buffer, libtrace's layout), as
// the shims write it to the run's log. For tests.
std::string format_os_log_message(const char* fmt, const uint8_t* buf, uint32_t size);

}  // namespace machlator::frameworks
