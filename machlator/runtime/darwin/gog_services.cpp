// Offline stand-in for CD Projekt's libGameServicesGOG.dylib, for every game that ships it (a game of another store or
// without that library never reaches it). The library is used solely through dlopen + dlsym of 29 C entry points.
// Returning "GOG" from GetPlatformName keeps the game on its GOG content (Cyberpunk 2077 then reads
// r6/publishing/mac/gog/additional-content/addonDescriptions.xml), and CheckAdditionalContentStatus reports the DLCs whose
// goggame-<id>.info lies in the bundle or beside it, without initializing the 27 MiB libGalaxy.dylib or waiting on
// Galaxy desktop IPC, which a phone does not have.

#include "gog_services.hpp"

#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include <unistd.h>

#include "../core/logger.hpp"
#include "darwin_abi.hpp"

namespace machlator::darwin {
namespace {

constexpr const char* kGogTag = "MLR_GOG";

void* g_gog_install_ud = nullptr;
void (*g_gog_install_cb)(void*, const char*, bool) = nullptr;

// Set before the game starts, read-only afterwards.
std::string g_root;    // the game folder
std::string g_bundle;  // its .app
std::vector<std::pair<std::string, std::string>> g_dlc_files;  // add_gog_dlc_file: product id, path in the game folder

bool is_gog_dlc_installed(const char* id, std::string* out_matched) {
    if (!id || id[0] == '\0') return false;
    const std::string& root = g_root;
    const std::string info_name = std::string("goggame-") + id + ".info";
    const std::string candidates[] = {
        root + "/Contents/Resources/" + info_name,
        g_bundle + "/Contents/Resources/" + info_name,
        root + "/" + info_name,
    };
    for (const auto& c : candidates) {
        const std::string mapped = remap_darwin_path(c.c_str());
        if (::access(mapped.c_str(), F_OK) == 0) {
            if (out_matched) *out_matched = mapped;
            return true;
        }
    }
    for (const auto& [dlc, file] : g_dlc_files) {
        if (dlc != id) continue;
        const std::string mapped = remap_darwin_path((root + "/" + file).c_str());
        if (::access(mapped.c_str(), F_OK) == 0) {
            if (out_matched) *out_matched = mapped;
            return true;
        }
    }
    return false;
}

int gog_GetLibraryVersion() { return 1; }
const char* gog_GetPlatformName() { return "GOG"; }

int gog_Initialize(void* /*realloc_fn*/, void* /*free_fn*/) {
    MLR_LOGI(kGogTag, "GameServicesGOG(offline): Initialize() -> ok");
    return 0;
}

int gog_Uninitialize() {
    g_gog_install_ud = nullptr;
    g_gog_install_cb = nullptr;
    return 0;
}

void gog_Update() {}

void gog_SignIn(void (*cb)(int, void*), void* ud) {
    MLR_LOGI(kGogTag, "GameServicesGOG(offline): SignIn() -> offline (0)");
    if (cb) cb(0, ud);
}

void gog_UnlockAchievement(const char* /*id*/, void (*cb)(int, void*), void* ud) {
    if (cb) cb(0, ud);
}

void gog_SyncAchievement(const char*, uint32_t, uint32_t, void*, void*) {}
void gog_SyncAchievementList(const void*, uint32_t, void*) {}

void gog_SetRichPresence(const char* /*status*/, void (*cb)(int, void*), void* ud) {
    if (cb) cb(0, ud);
}

void gog_RequestEncryptedAppTicket(void (*cb)(void*, uint32_t, void*), void* ud) {
    if (cb) cb(nullptr, 0, ud);
}

void gog_RequestPlatformToken(void (*cb)(const char*, uint32_t, const char*, void*), void* ud) {
    if (cb) cb(nullptr, 0, "53652320436400298", ud);
}

int gog_OpenWebBrowser(const char* /*url*/) { return -1; }
void gog_SetOverlayHandler(void (*/*cb*/)(int)) {}
const char* gog_GetLanguageCodeName() { return ""; }
bool gog_VerifyDataIntegrity() { return false; }
void gog_SetLogger(void (*/*fn*/)(const char*)) {}
void gog_SetNetworkState(bool /*online*/, void*, void*) {}

void gog_CheckAdditionalContentStatus(
    void* ud,
    const char** ids,
    uint32_t count,
    void (*on_item)(void*, const char*, bool, int),
    void (*on_complete)(void*)) {
    if (ids && on_item) {
        for (uint32_t i = 0; i < count; ++i) {
            const char* id = ids[i] ? ids[i] : "";
            std::string matched;
            const bool installed = is_gog_dlc_installed(id, &matched);
            MLR_LOGI(kGogTag, "CheckAdditionalContentStatus[%u/%u]: id='%s' -> %s%s%s",
                     i + 1, count, id, installed ? "INSTALLED" : "not installed",
                     matched.empty() ? "" : " (", matched.empty() ? "" : (matched + ")").c_str());
            on_item(ud, id, installed, installed ? 1 : -1);
        }
    }
    if (on_complete) on_complete(ud);
}

bool gog_IsPurchaseThroughAppEnabled() { return false; }
bool gog_IsInstallThroughAppEnabled() { return false; }

void gog_RequestAdditionalContentPurchase(
    void* ud,
    const char* id,
    const char* url,
    const char* /*extra*/,
    void (*cb)(void*, const char*, const char*, bool)) {
    if (cb) cb(ud, id, url, false);
}

void gog_SetAddtionalContentInstallCallback(void* ud, void (*cb)(void*, const char*, bool)) {
    g_gog_install_ud = ud;
    g_gog_install_cb = cb;
}

void gog_RequestAdditionalContentInstall(const char* id) {
    if (g_gog_install_cb) {
        g_gog_install_cb(g_gog_install_ud, id, is_gog_dlc_installed(id, nullptr));
    }
}

void gog_SetCommandLineHandler(void*) {}
bool gog_CloudSaveReady() { return false; }
void gog_SaveDataToCloud(void*, void*, void*, void*, uint32_t, void*, void*) {}
bool gog_FetchCloudSavedGameData(void*, void*, void*, void*) { return false; }
bool gog_DeleteCloudSavedGameData(void*, void*, void*, void*) { return false; }

void* lookup_offline_gog_symbol(const char* sym) {
    struct Entry {
        const char* name;
        void* fn;
    };
    static const Entry kTable[] = {
        {"GetLibraryVersion", reinterpret_cast<void*>(&gog_GetLibraryVersion)},
        {"Initialize", reinterpret_cast<void*>(&gog_Initialize)},
        {"Uninitialize", reinterpret_cast<void*>(&gog_Uninitialize)},
        {"Update", reinterpret_cast<void*>(&gog_Update)},
        {"SignIn", reinterpret_cast<void*>(&gog_SignIn)},
        {"GetPlatformName", reinterpret_cast<void*>(&gog_GetPlatformName)},
        {"UnlockAchievement", reinterpret_cast<void*>(&gog_UnlockAchievement)},
        {"SyncAchievement", reinterpret_cast<void*>(&gog_SyncAchievement)},
        {"SyncAchievementList", reinterpret_cast<void*>(&gog_SyncAchievementList)},
        {"SetRichPresence", reinterpret_cast<void*>(&gog_SetRichPresence)},
        {"RequestEncryptedAppTicket", reinterpret_cast<void*>(&gog_RequestEncryptedAppTicket)},
        {"RequestPlatformToken", reinterpret_cast<void*>(&gog_RequestPlatformToken)},
        {"OpenWebBrowser", reinterpret_cast<void*>(&gog_OpenWebBrowser)},
        {"SetOverlayHandler", reinterpret_cast<void*>(&gog_SetOverlayHandler)},
        {"GetLanguageCodeName", reinterpret_cast<void*>(&gog_GetLanguageCodeName)},
        {"VerifyDataIntegrity", reinterpret_cast<void*>(&gog_VerifyDataIntegrity)},
        {"SetLogger", reinterpret_cast<void*>(&gog_SetLogger)},
        {"SetNetworkState", reinterpret_cast<void*>(&gog_SetNetworkState)},
        {"CheckAdditionalContentStatus", reinterpret_cast<void*>(&gog_CheckAdditionalContentStatus)},
        {"IsPurchaseThroughAppEnabled", reinterpret_cast<void*>(&gog_IsPurchaseThroughAppEnabled)},
        {"IsInstallThroughAppEnabled", reinterpret_cast<void*>(&gog_IsInstallThroughAppEnabled)},
        {"RequestAdditionalContentPurchase", reinterpret_cast<void*>(&gog_RequestAdditionalContentPurchase)},
        {"RequestAdditionalContentInstall", reinterpret_cast<void*>(&gog_RequestAdditionalContentInstall)},
        {"SetAddtionalContentInstallCallback", reinterpret_cast<void*>(&gog_SetAddtionalContentInstallCallback)},
        {"SetCommandLineHandler", reinterpret_cast<void*>(&gog_SetCommandLineHandler)},
        {"CloudSaveReady", reinterpret_cast<void*>(&gog_CloudSaveReady)},
        {"SaveDataToCloud", reinterpret_cast<void*>(&gog_SaveDataToCloud)},
        {"FetchCloudSavedGameData", reinterpret_cast<void*>(&gog_FetchCloudSavedGameData)},
        {"DeleteCloudSavedGameData", reinterpret_cast<void*>(&gog_DeleteCloudSavedGameData)},
    };
    for (const auto& e : kTable) {
        if (std::strcmp(sym, e.name) == 0) return e.fn;
    }
    return nullptr;
}

}  // namespace

void add_gog_dlc_file(const std::string& product_id, const std::string& file) { g_dlc_files.emplace_back(product_id, file); }

void install_offline_gog_services(const std::string& game_root, const std::string& bundle_dir) {
    g_root = game_root;
    g_bundle = bundle_dir;
    set_dlsym_override("libGameServicesGOG.dylib", &lookup_offline_gog_symbol);
}

}  // namespace machlator::darwin
