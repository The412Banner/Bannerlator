// Offline stand-in for PlayFab Party (PlayFabPartyMacOS.bundle). See playfab_party_stub.hpp. The bundle is used solely
// through dlopen + dlsym; the game resolves PartyInitialize (and would resolve more Party* exports once it "succeeds").
// Each is answered by a no-op returning 0 (PartyError c_partyErrorSuccess / false / null), so the plugin appears to
// load, does nothing, and never runs the device probe that null-dereferences. Unity's own plugin hooks are left absent.

#include "playfab_party_stub.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>

#include "../core/logger.hpp"
#include "darwin_abi.hpp"

namespace machlator::darwin {
namespace {

constexpr const char* kTag = "MLR_PLAYFAB";

// Up to eight register arguments are accepted and ignored; the ABI leaves the return value in x0.
uint64_t playfab_noop(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) { return 0; }

uint64_t playfab_party_initialize(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    static std::atomic<bool> s_logged{false};
    if (!s_logged.exchange(true)) {
        MLR_LOGI(kTag, "PlayFab Party: PartyInitialize -> no-op success (stubbed offline; no crossplay, no device probe)");
    }
    return 0;
}

void* lookup_offline_playfab_symbol(const char* sym) {
    if (std::strcmp(sym, "PartyInitialize") == 0) return reinterpret_cast<void*>(&playfab_party_initialize);
    // Any other Party* export the game resolves later -> a safe no-op. Unity's own plugin hooks (UnityPluginLoad ...)
    // are left absent (null), exactly as when the bundle loads for real, so Unity does not treat them as present.
    if (std::strncmp(sym, "Party", 5) == 0) return reinterpret_cast<void*>(&playfab_noop);
    return nullptr;
}

}  // namespace

void install_offline_playfab_party() {
    set_dlsym_override("PlayFabPartyMacOS", &lookup_offline_playfab_symbol);
    MLR_LOGI(kTag, "PlayFab Party stubbed offline (PlayFabPartyMacOS): Party* calls are no-ops if the game loads it");
}

}  // namespace machlator::darwin
