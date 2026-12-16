#pragma once

// Offline stand-in for Microsoft's PlayFab Party (PlayFabPartyMacOS.bundle), which a game bundles only for crossplay.
// The game's Unity plugin dlopen's the bundle and dlsym's PartyInitialize; the real code spawns the Party worker
// threads and gathers device info, then crashes under the runtime (it reads a plist through an ObjC selector the
// runtime does not implement). Crossplay is unreachable offline anyway, so every Party* export is answered by a no-op
// (set_dlsym_override, like gog_services.cpp). Call before the game starts; harmless for a game without PlayFab Party.
namespace machlator::darwin {
void install_offline_playfab_party();
}  // namespace machlator::darwin
