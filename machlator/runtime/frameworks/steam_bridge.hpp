#pragma once

#include <cstdint>

#include "../loader/dyld_compat.hpp"
#include "../loader/symbol_resolver.hpp"

namespace machlator::frameworks {

// Steam for a game's own Valve libsteam_api.dylib (the launcher's "Steam" mode; "Offline" keeps the runtime's offline
// libsteam_api shim). On when the launcher set MACHLATOR_STEAM_LIBDIR: the folder of Valve's Android Steam client the
// player downloaded (libsteamclient.so and its siblings), with SteamAppId, Steam3Master and SteamClientService set.
//
// What the Mac libsteam_api.dylib does in SteamAPI_Init, and what answers it here:
//   1. asks the running Steam client for its path over Mach IPC ("com.valvesoftware.steam.ipctool": a version query,
//      then "the path of steamclient.dylib" with the client's pid): answered by bootstrap_look_up / mach_msg below;
//   2. dlopen()s that steamclient.dylib and looks up CreateInterface, Steam_BGetCallback, Steam_FreeLastCallback,
//      Steam_GetAPICallResult, Steam_ReleaseThreadLocalMemory and the Breakpad_* calls: "steamclient.dylib" is a
//      host-provided library whose exports are Valve's Android libsteamclient.so's (the C calls have the same
//      arguments on both; the interfaces are C++ objects whose vtables both sides call the same way on arm64);
//   3. CreateSteamPipe / ConnectToGlobalUser on ISteamClient: Valve's code, which reaches the Steam host process
//      (SteamHostService) on 127.0.0.1. Ownership is Steam's own answer: nothing here claims an app is owned.
// Crash reports (Breakpad) stay off: the runtime's own signal handlers are kept.
bool steam_bridge_enabled();

// Registers the above (only when steam_bridge_enabled()). Returns whether it did: then the offline libsteam_api shim
// must not be registered, so the game's own libsteam_api.dylib is mapped.
bool register_steam_bridge(loader::SymbolResolver& resolver, loader::DyldRuntime& dyld);

// mach_msg on the ipctool port: true when handled (*rc is the result), false for any other port.
bool steam_bridge_mach_msg(void* msg, int option, uint32_t send_size, uint32_t rcv_size, uint32_t rcv_name, int* rc);

}  // namespace machlator::frameworks
