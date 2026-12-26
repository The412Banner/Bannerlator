# SteamLite agent (steam.exe) — corresponding source

GPL-3.0 clean-room Steam agent shipped inside `steamlite.tzst` (release `steamlite-v1`,
package version 7, agent "p6", 2026-09-06; this tree adds agent "p7" — Steam Input, `steam_input.h`, 2026-10-05, not yet in a hosted package). Derived from WinNative's
`wn-steam-launcher` (GPL-3.0) — see NOTICE.md for attribution and the change history.

Build (MinGW-w64, x86_64 PE; runs in-Wine under Proton arm64ec + FEX):

    x86_64-w64-mingw32-g++-posix -std=c++17 -O2 -s -static -static-libgcc -static-libstdc++ \
      -Wl,--subsystem,windows -I. -o steam.exe main.cpp clean_shutdown.cpp -ladvapi32 -lws2_32

Shipped binary: md5 ffb1f9429f5a51df45689175c1fa2a9c (1,198,080 bytes).
Only steam.exe is ours; the Valve client files in the package are not GPL (VALVE_COMPONENTS.txt).


Agent p7 (2026-10-05): `steam_input.h` — Steam Input activation for the launched app (WN_STEAM_INPUT=1 /
WN_STEAM_INPUT_VDF), header-only, inert without the env; see docs/STEAMLITE_STEAM_INPUT.md. CI builds this
tree with `.github/workflows/build-steamlite-agent.yml` (same build line).

Agent p11 (2026-12-12): works with Valve client build 11157027 (steamclient64.dll linked 2026-10-21) as well
as 10.52.09.55. Checked against both binaries by the method ids in the client's IClient*Map proxies: the
IClientEngine, IClientUser, IClientAppManager, IClientApps, IClientUtils and IClientUserStats slots the agent
uses did not move; IClientControllerSerialized moved LoadConfigFromVDFString 38->34, ActivateConfig 40->37 and
EnumerateControllers 102->101, so steam_input.h now picks the slots by the pinned vftable's build; and
IClientUserStats::RequestCurrentStats takes a trailing bool in 11157027, passed as false.

Agent p13 (2026-12-26): Steam's own offline mode. With WN_STEAM_OFFLINE=1 the agent calls IClientUtils::SetOfflineMode
(slot 16), IClientUser::CanLogonOffline (slot 214) and LogOnOffline (slot 215) of client build 11157027 and starts the
game with what the client kept from an earlier online start of that game; no server is used. Another client build is
refused by its link time. Nothing kept: event login_failed "OfflineNotReady", exit code 8. Without the variable the
agent works as p12 and turns a kept offline mode off again.
