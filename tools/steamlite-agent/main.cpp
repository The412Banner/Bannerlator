
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "clean_shutdown.h"
#include "agent_channel.h"   // optional BL_AGENT_PORT event channel (no-op when unset)
#include "agent_friends.h"   // friends/chat relay over that channel (BL_AGENT_FRIENDS=1, agent p3)
#include "steam_input.h"     // Steam Input activation for the launched app (WN_STEAM_INPUT=1, agent p7)

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <ctype.h>
#include <tlhelp32.h>
#include <filesystem>
#include <string>
#include <vector>

#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800
#endif
#ifndef LOAD_LIBRARY_SEARCH_DEFAULT_DIRS
#define LOAD_LIBRARY_SEARCH_DEFAULT_DIRS 0x00001000
#endif
#ifndef LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR
#define LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR 0x00000100
#endif
#ifndef LOAD_IGNORE_CODE_AUTHZ_LEVEL
#define LOAD_IGNORE_CODE_AUTHZ_LEVEL 0x00000010
#endif

#ifdef __i386__
#define WN_THISCALL __thiscall
#else
#define WN_THISCALL
#endif

static const int kVtEngine_GetIClientUser   = 0x40;  // IClientEngine slot 8
static const int kVtUser_LogOn              = 0x08;  // slot  1: EResult LogOn(uint64 steamID)
static const int kVtUser_BLoggedOn          = 0x20;  // slot  4: bool BLoggedOn()
static const int kVtUser_GetSteamID         = 0x50;  // slot 10: CSteamID& GetSteamID(CSteamID& out)
static const int kVtUser_BHasCachedCreds    = 0x188; // slot 49: bool BHasCachedCredentials(const char*)
static const int kVtUser_SetLoginToken      = 0x1C0; // slot 56: EResult SetLoginToken(const char* token, const char* account)

// Steam's own offline mode (agent p13). Client build 11157027; the slots are the ones its IClientUser and
// IClientUtils maps call for the methods of these names.
static const DWORD kOfflineClientStamp      = 0x6ad92aa7u;
static const int kVtUser_CanLogonOffline    = 0x6B0; // slot 214: EResult CanLogonOffline()
static const int kVtUser_LogOnOffline       = 0x6B8; // slot 215: EResult LogOnOffline(bool)
static const int kVtUtils_SetOfflineMode    = 0x80;  // slot 16: void SetOfflineMode(bool)
static const int kVtUtils_GetOfflineMode    = 0x88;  // slot 17: bool GetOfflineMode()

static const int kVtEngine_GetIClientAppManager = 0x158; // IClientEngine slot 43
static const int kVtAppMgr_LaunchApp            = 0x10;  // IClientAppManager slot 2
static const int kVtAppMgr_RefreshAppInfo       = 0x298; // void RefreshAppInfo()
static const int kVtAppMgr_GetAppInstallState   = 0x20;  // int  GetAppInstallState(AppId_t)

static const int kVtEngine_GetIClientApps       = 0x88;  // slot 17: IClientApps*(hUser, hPipe)
static const int kVtApps_RequestAppInfoUpdate   = 0x38;  // slot 7:  bool(AppId_t* ids, int n)

// --- Ownership / license sync (IClientUser) ---------------------------------------
// Derived by RE of the genuine steamclient64.dll (sha 27eab06c…). The IClientUser
// returned by GetIClientUser is CUser's *secondary* vtable (this-adjusting thunks).
// BIsSubscribedApp(appId) -> bool is the ownership-readiness gate we run BEFORE
// RequestAppInfoUpdate: until the account's licenses/ownership are established the CM
// DENIES the PICS app-access tokens ("Requested N app access tokens, 0 received, N
// DENIED" in appinfo_log.txt), so RequestAppInfoUpdate never completes and strict
// version-check games (Brawlhalla 291550) see build 0 -> "INCORRECT VERSION".
// slot 181 = 0x5A8: impl at 0x1389b4330 is (this, AppId_t)->bool calling
// CUser::CheckAppOwnership — high confidence. VERIFY on-device via the log.
static const int kVtUser_BIsSubscribedApp       = 0x5A8; // bool BIsSubscribedApp(AppId_t)
// BUpdateAppOwnershipTicket could NOT be pinned statically (it dispatches the
// CClientJobUpdateAppOwnershipTickets job through the async EMsg/job registry with no
// distinctive in-body string). If you identify its IClientUser vtable byte-offset,
// set env WN_STEAM_OWNERSHIP_SLOT=<hex> and the agent will call it as
// bool(this, AppId_t) to force an app-ownership-ticket refresh (GameHub parity).
// For reference, GetAppOwnershipTicketData ≈ slot 105 (0x348, impl 0x1389bf810).

// --- IClientUserStats (sentinel-triggered achievement fire) -----------------------
// GetIClientUserStats is IClientEngine slot 21 = 0xA8 (found via the public
// CAdapterSteamUserStats setup: `mov r9,[engine_vt+0xA8]; call r9`). It takes
// (this, hUser, hPipe) like GetIClientApps and returns an IClientUserStats* whose
// vtable is CUserStats primary (0x139338f10). Method byte-offsets below were derived
// from the CUserStats:: assert strings cross-checked against the ISteamUserStats
// adapter's forwarding calls. All client methods take CGameID (== appId for a base
// app) as the first real arg.
static const int kVtEngine_GetIClientUserStats  = 0xA8;  // IClientUserStats*(hUser,hPipe)
static const int kVtStats_GetNumAchievements    = 0x18;  // uint32(CGameID)              [high]
static const int kVtStats_GetAchievementName    = 0x20;  // const char*(CGameID, uint32) [high]
static const int kVtStats_RequestCurrentStats   = 0x28;  // bool(CGameID[, bool])        [high]
static const int kVtStats_GetAchievement        = 0x60;  // bool(CGameID,const char*,bool*) [med]
static const int kVtStats_SetAchievement        = 0x68;  // bool(CGameID, const char*)   [high]
static const int kVtStats_StoreStats            = 0x80;  // bool(CGameID)                [med]
static const int kCbUserStatsReceived           = 1101;  // UserStatsReceived_t
static const int kCbUserStatsStored             = 1102;  // UserStatsStored_t
static const int kCbUserAchievementStored       = 1103;  // UserAchievementStored_t

static const int kVtEngine_GetIClientUtils       = 0x70;  // slot 14: IClientUtils*(HSteamPipe)
static const int kVtUtils_IsAPICallCompleted     = 0xB0;  // slot 22: bool(apiCall, *pbFailed)
static const int kVtUtils_GetAPICallFailureReason = 0xB8; // slot 23: int(apiCall)  ESteamAPICallFailure
static const int kVtUtils_GetAPICallResult       = 0xC0;  // slot 24: bool(apiCall, pCb, cubCb, iCbExpected, *pbFailed)

static const int kLaunchAppResultCallbackId    = 0x13610B;
static const int kLaunchAppResultSize          = 0x20C;
static const int kLaunchResultErrorOffset      = 0x8;     // int32 EAppUpdateError

typedef void* (*CreateInterfaceFn)(const char* version, int* returnCode);
typedef int   (*Steam_CreateGlobalUser_fn)(int* pipe_out);
typedef bool  (*Steam_BLoggedOn_fn)(int pipe, int user);
typedef bool  (*Steam_BGetCallback_fn)(int pipe, void* cb);
typedef void  (*Steam_FreeLastCallback_fn)(int pipe);
typedef void  (*Breakpad_SteamSetAppID_fn)(unsigned app_id);

static FILE* g_logFile = NULL;

static void open_log(void) {
    if (g_logFile) return;
    g_logFile = fopen("C:\\wn-launcher.log", "w");
    if (g_logFile) setvbuf(g_logFile, NULL, _IONBF, 0);
}

static void log_line(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
    va_end(ap);
    if (n < 0) n = 0;
    if (n > (int)sizeof(buf) - 2) n = (int)sizeof(buf) - 2;
    buf[n] = '\n';
    buf[n + 1] = '\0';
    fputs(buf, stderr);
    OutputDebugStringA(buf);
    if (g_logFile) {
        fputs(buf, g_logFile);
    } else {
        FILE* lf = fopen("C:\\wn-launcher.log", "a");
        if (lf) { fputs(buf, lf); fclose(lf); }
    }
}

// Route clean_shutdown.cpp's [wn-launcher] markers through our single log handle;
// a separate fopen() there gets clobbered by our next write, dropping the markers
// the Android close path keys off.
static void clean_shutdown_log_sink(const char* line) {
    if (line) log_line("%s", line);
}

static uint64_t env_u64(const char* name) {
    const char* v = getenv(name);
    if (!v || !*v) return 0;
    return (uint64_t) _strtoui64(v, NULL, 10);
}

static int b64url_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '-') return 62;
    if (c == '_') return 63;
    return -1;
}

static void log_token_claims(const char* token) {
    if (!token || !*token) { log_line("[wn-launcher] token: (empty)"); return; }
    const char* dot1 = strchr(token, '.');
    if (!dot1) { log_line("[wn-launcher] token: not a JWT (no '.')"); return; }
    const char* dot2 = strchr(dot1 + 1, '.');
    if (!dot2) { log_line("[wn-launcher] token: not a JWT (one '.')"); return; }
    size_t seglen = (size_t)(dot2 - (dot1 + 1));
    if (seglen == 0 || seglen > 2000) {
        log_line("[wn-launcher] token: payload segment size unusable (%zu)", seglen);
        return;
    }
    char out[1536];
    size_t op = 0;
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 0; i < seglen && op < sizeof(out) - 1; ++i) {
        unsigned char c = (unsigned char) (dot1 + 1)[i];
        int v = b64url_val(c);
        if (v < 0) continue;
        acc = (acc << 6) | (uint32_t) v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[op++] = (char)((acc >> bits) & 0xFF);
        }
    }
    out[op] = '\0';
    log_line("[wn-launcher] token JWT payload: %s", out);
}

// Steam's own browser for games (ISteamHTMLSurface; Halo Infinite shows its Microsoft sign-in in it). A game looks up
// ActiveProcess\\pid and talks to the steamwebhelper that was started for that process, so all it takes is Valve's bin/cef
// beside the client and the helper started with our pid. Only when asked for with WN_STEAM_BROWSER=1.
static HANDLE g_browserJob = NULL;
static void start_browser(void) {
    const char* on = getenv("WN_STEAM_BROWSER");
    if (!on || *on != '1') return;
    static const char kDir[] = "C:\\Program Files (x86)\\Steam\\bin\\cef\\cef.win64";
    char exe[MAX_PATH], cmd[2048];
    snprintf(exe, sizeof(exe), "%s\\steamwebhelper.exe", kDir);
    if (GetFileAttributesA(exe) == INVALID_FILE_ATTRIBUTES) { log_line("[wn-launcher] browser: no helper in bin\\cef, games get none"); return; }
    CreateDirectoryA("C:\\Program Files (x86)\\Steam\\htmlcache", NULL);
    CreateDirectoryA("C:\\Program Files (x86)\\Steam\\logs", NULL);
    // The browser draws on nothing, as the game asks for it, so a page without its design yet is see-through. Halo Infinite
    // looks at a few points of the picture and gives up after five empty ones. One rule: pages have a background from the start.
    CreateDirectoryA("C:\\Program Files (x86)\\Steam\\solid", NULL);
    static const char* kSolid[2][2] = {
        { "C:\\Program Files (x86)\\Steam\\solid\\manifest.json", "{ \"manifest_version\": 3, \"name\": \"Solid pages\", \"version\": \"1\", \"content_scripts\": [ { \"matches\": [\"<all_urls>\"], \"css\": [\"solid.css\"], \"run_at\": \"document_start\" } ] }\n" },
        { "C:\\Program Files (x86)\\Steam\\solid\\solid.css", ":where(html) { background-color: #fff; }\n" } };
    for (const auto& f : kSolid) if (FILE* o = fopen(f[0], "w")) { fputs(f[1], o); fclose(o); }
    const char* extra = getenv("WN_STEAM_BROWSER_ARGS");
    snprintf(cmd, sizeof(cmd),
             "\"%s\" -nocrashdialog -lang=en_US \"-cachedir=C:\\Program Files (x86)\\Steam\\htmlcache\" -steampid=%lu -buildid=0"
             " -steamid=0 \"-logdir=C:\\Program Files (x86)\\Steam\\logs\" -uimode=0 -startcount=0 -steamuniverse=Public -realm=Global"
             " \"-clientui=C:\\Program Files (x86)\\Steam\\clientui\" \"-steampath=C:\\Program Files (x86)\\Steam\\steam.exe\" -launcher=0"
             // With the graphics chip: drawn without it, the first picture is empty, and Halo Infinite takes that for a broken browser.
             " --no-sandbox --disable-breakpad --disable-component-update"
             // Fewer processes, more patience and no profiler (it stops the main thread all the time): under translation
             // each of these is the difference between a page and none.
             " --in-process-gpu --enable-features=NetworkServiceInProcess2 --ipc-connection-timeout=120 --disable-stack-profiler --disable-background-networking"
             // Security keys cannot be reached from here, and Microsoft would ask for one first.
             " --disable-blink-features=WebAuth \"--load-extension=C:\\Program Files (x86)\\Steam\\solid\""
             " \"--log-file=C:\\Program Files (x86)\\Steam\\logs\\cef_log.txt\" %s",
             exe, (unsigned long) GetCurrentProcessId(), extra ? extra : "");
    STARTUPINFOA si = {}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessA(exe, cmd, NULL, NULL, FALSE, CREATE_SUSPENDED, NULL, kDir, &si, &pi)) {
        log_line("[wn-launcher] browser: could not start the helper, error %lu", GetLastError());
        return;
    }
    // The helper and its own children end with us, however we end.
    g_browserJob = CreateJobObjectA(NULL, NULL);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (g_browserJob) {
        SetInformationJobObject(g_browserJob, JobObjectExtendedLimitInformation, &li, sizeof(li));
        AssignProcessToJobObject(g_browserJob, pi.hProcess);
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    log_line("[wn-launcher] browser: helper started, pid %lu", pi.dwProcessId);
}

static void seed_active_process_registry(uint32_t our_pid, uint32_t steam_account_id) {
    HKEY h = NULL;
    LONG rc = RegCreateKeyExA(HKEY_CURRENT_USER,
            "Software\\Valve\\Steam\\ActiveProcess",
            0, NULL, REG_OPTION_NON_VOLATILE, KEY_WRITE, NULL, &h, NULL);
    if (rc != ERROR_SUCCESS) {
        log_line("[wn-launcher] RegCreateKeyEx(ActiveProcess) failed rc=%ld", rc);
        return;
    }
    const char* clientDll   = "C:\\Program Files (x86)\\Steam\\steamclient.dll";
    const char* clientDll64 = "C:\\Program Files (x86)\\Steam\\steamclient64.dll";
    const char* installPath = "C:\\Program Files (x86)\\Steam";
    DWORD universe = 1;  // k_EUniversePublic
    DWORD pid_dw = (DWORD) our_pid;
    DWORD active_user = (DWORD) steam_account_id;
    RegSetValueExA(h, "SteamClientDll",   0, REG_SZ, (const BYTE*) clientDll,   (DWORD) strlen(clientDll)   + 1);
    RegSetValueExA(h, "SteamClientDll64", 0, REG_SZ, (const BYTE*) clientDll64, (DWORD) strlen(clientDll64) + 1);
    RegSetValueExA(h, "Universe",         0, REG_DWORD, (const BYTE*) &universe, sizeof(universe));
    RegSetValueExA(h, "pid",              0, REG_DWORD, (const BYTE*) &pid_dw,   sizeof(pid_dw));
    RegSetValueExA(h, "ActiveUser",       0, REG_DWORD, (const BYTE*) &active_user, sizeof(active_user));
    RegCloseKey(h);

    const char* appIdStr = getenv("WN_STEAM_APPID");
    if (appIdStr && *appIdStr) {
        char keyPath[256];
        snprintf(keyPath, sizeof(keyPath),
                 "Software\\Valve\\Steam\\Apps\\%s", appIdStr);
        HKEY h2 = NULL;
        if (RegCreateKeyExA(HKEY_CURRENT_USER, keyPath, 0, NULL,
                            REG_OPTION_NON_VOLATILE, KEY_WRITE, NULL, &h2, NULL) == ERROR_SUCCESS) {
            DWORD one = 1;
            DWORD zero = 0;
            RegSetValueExA(h2, "Installed", 0, REG_DWORD, (const BYTE*) &one,  sizeof(one));
            RegSetValueExA(h2, "Running",   0, REG_DWORD, (const BYTE*) &one,  sizeof(one));
            RegSetValueExA(h2, "Updating",  0, REG_DWORD, (const BYTE*) &zero, sizeof(zero));
            RegCloseKey(h2);
        }
    }
    {
        const char* steamFwd  = "c:/program files (x86)/steam";
        const char* steamExe  = "c:/program files (x86)/steam/steam.exe";
        const char* steamBack = "C:\\Program Files (x86)\\Steam";
        HKEY hk = NULL;
        if (RegCreateKeyExA(HKEY_CURRENT_USER, "Software\\Valve\\Steam", 0, NULL,
                REG_OPTION_NON_VOLATILE, KEY_WRITE, NULL, &hk, NULL) == ERROR_SUCCESS) {
            RegSetValueExA(hk, "SteamPath", 0, REG_SZ,
                           (const BYTE*) steamFwd, (DWORD) strlen(steamFwd) + 1);
            RegSetValueExA(hk, "SteamExe",  0, REG_SZ,
                           (const BYTE*) steamExe, (DWORD) strlen(steamExe) + 1);
            RegCloseKey(hk);
        }
        HKEY hm = NULL;
        if (RegCreateKeyExA(HKEY_LOCAL_MACHINE, "Software\\Valve\\Steam", 0, NULL,
                REG_OPTION_NON_VOLATILE, KEY_WRITE, NULL, &hm, NULL) == ERROR_SUCCESS) {
            RegSetValueExA(hm, "InstallPath", 0, REG_SZ,
                           (const BYTE*) steamBack, (DWORD) strlen(steamBack) + 1);
            RegSetValueExA(hm, "SteamPath",   0, REG_SZ,
                           (const BYTE*) steamFwd,  (DWORD) strlen(steamFwd) + 1);
            RegCloseKey(hm);
        }
        SetEnvironmentVariableA("SteamPath", steamBack);
    }

    log_line("[wn-launcher] HKCU ActiveProcess + Steam install registry seeded "
             "(pid=%u, activeUser=%u, SteamPath set)",
             our_pid, steam_account_id);
}

static void stage_steam_config(void) {
    const char* cfgDir = "C:\\Program Files (x86)\\Steam\\config";
    CreateDirectoryA(cfgDir, NULL);
    const char* files[2] = {
        "C:\\Program Files (x86)\\Steam\\config\\config.vdf",
        "C:\\Program Files (x86)\\Steam\\config\\local.vdf",
    };
    for (int i = 0; i < 2; ++i) {
        DWORD attr = GetFileAttributesA(files[i]);
        if (attr == INVALID_FILE_ATTRIBUTES) {
            HANDLE h = CreateFileA(files[i], GENERIC_WRITE, 0, NULL,
                                   CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
            if (h != INVALID_HANDLE_VALUE) {
                CloseHandle(h);
                log_line("[wn-launcher] staged empty %s", files[i]);
            }
        }
    }
}

static std::string vdf_escape(const char* s);   // defined below

// ---- Steam connection region seed (Bannerlator Settings -> Steam) ----------------
// WN_STEAM_CMLIST = path of a GameHub-format cmlist.json
//   {"datacenter":"<dc>","cm_list":[{"endpoint":"cmp1-<dc>.steamserver.net:443"},...]}
// BL_STEAM_REGION = short description ("auto", "auto:<dc>", "<dc>") reported over the
// agent channel. The genuine client keeps its CM cache in config\config.vdf under
//   InstallConfigStore/Software/Valve/Steam/CMWebSocket/"host:port"{LastPingTimestamp,
//   LastPingValue,LastLoadValue}
// and tries the cached entries before its own directory fetch, so before loading
// steamclient64.dll we (re)write that block from the list. Pure acceleration: any
// parse doubt -> skip and log, and the client's own discovery is untouched.

static bool read_small_file(const char* path, std::string& out) {
    out.clear();
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        out.append(buf, n);
        if (out.size() > (1u << 20)) break;   // config.vdf is small; never slurp a monster
    }
    fclose(f);
    return true;
}

static bool write_whole_file(const char* path, const std::string& body) {
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    bool ok = fwrite(body.data(), 1, body.size(), f) == body.size();
    fclose(f);
    return ok;
}

// Every "<key>":"<value>" pair whose key matches, in order (tiny JSON scanner, no nesting needs).
static std::vector<std::string> json_string_values(const std::string& json, const char* key) {
    std::vector<std::string> out;
    std::string needle = std::string("\"") + key + "\"";
    size_t pos = 0;
    while ((pos = json.find(needle, pos)) != std::string::npos) {
        size_t p = pos + needle.size();
        while (p < json.size() && (json[p] == ' ' || json[p] == '\t' || json[p] == '\r' || json[p] == '\n')) ++p;
        if (p >= json.size() || json[p] != ':') { pos = p; continue; }
        ++p;
        while (p < json.size() && (json[p] == ' ' || json[p] == '\t' || json[p] == '\r' || json[p] == '\n')) ++p;
        if (p >= json.size() || json[p] != '"') { pos = p; continue; }
        ++p;
        size_t e = json.find('"', p);
        if (e == std::string::npos) break;
        out.push_back(json.substr(p, e - p));
        pos = e + 1;
    }
    return out;
}

// Index of the '}' matching the '{' at open_idx (quotes respected), or npos.
static size_t vdf_match_brace(const std::string& s, size_t open_idx) {
    int depth = 0;
    bool in_str = false;
    for (size_t i = open_idx; i < s.size(); ++i) {
        char c = s[i];
        if (in_str) {
            if (c == '\\') { ++i; continue; }
            if (c == '"') in_str = false;
            continue;
        }
        if (c == '"') { in_str = true; continue; }
        if (c == '{') ++depth;
        else if (c == '}') { if (--depth == 0) return i; }
    }
    return std::string::npos;
}

static std::string build_cmwebsocket_block(const std::vector<std::string>& endpoints) {
    std::string b;
    b += "\t\t\t\t\"CMWebSocket\"\n\t\t\t\t{\n";
    unsigned long now = (unsigned long) time(NULL);
    for (size_t i = 0; i < endpoints.size(); ++i) {
        char line[512];
        snprintf(line, sizeof(line),
                 "\t\t\t\t\t\"%s\"\n\t\t\t\t\t{\n"
                 "\t\t\t\t\t\t\"LastPingTimestamp\"\t\t\"%lu\"\n"
                 "\t\t\t\t\t\t\"LastPingValue\"\t\t\"%lu\"\n"
                 "\t\t\t\t\t\t\"LastLoadValue\"\t\t\"0\"\n"
                 "\t\t\t\t\t}\n",
                 vdf_escape(endpoints[i].c_str()).c_str(), now, 10ul + 5ul * (unsigned long) i);
        b += line;
    }
    b += "\t\t\t\t}\n";
    return b;
}

static void seed_cm_list_from_env(void) {
    const char* region = getenv("BL_STEAM_REGION");
    if (region && *region) ac::set_region(region);
    const char* listPath = getenv("WN_STEAM_CMLIST");
    if (!listPath || !*listPath) {
        log_line("[wn-launcher] cmlist: no WN_STEAM_CMLIST (region=%s) - client discovers CMs itself",
                 region && *region ? region : "none");
        return;
    }
    std::string json;
    if (!read_small_file(listPath, json)) {
        log_line("[wn-launcher] cmlist: cannot read %s - skipping", listPath);
        return;
    }
    std::vector<std::string> dcs = json_string_values(json, "datacenter");
    std::vector<std::string> endpoints = json_string_values(json, "endpoint");
    // Keep only sane host:port entries (letters/digits/.-: only) so nothing odd lands in the VDF.
    std::vector<std::string> clean;
    for (const std::string& e : endpoints) {
        bool ok = !e.empty() && e.size() < 128 && e.find(':') != std::string::npos;
        for (char c : e) {
            if (!(isalnum((unsigned char) c) || c == '.' || c == '-' || c == ':')) { ok = false; break; }
        }
        if (ok) clean.push_back(e);
    }
    if (clean.empty()) {
        log_line("[wn-launcher] cmlist: no usable endpoint in %s - skipping", listPath);
        return;
    }
    const char* cfgPath = "C:\\Program Files (x86)\\Steam\\config\\config.vdf";
    std::string cfg;
    read_small_file(cfgPath, cfg);
    std::string block = build_cmwebsocket_block(clean);
    std::string outText;
    const char* how = "";
    if (cfg.find("\"InstallConfigStore\"") == std::string::npos) {
        // Empty / fresh prefix: write the minimal skeleton the client expects.
        outText = "\"InstallConfigStore\"\n{\n\t\"Software\"\n\t{\n\t\t\"Valve\"\n\t\t{\n\t\t\t\"Steam\"\n\t\t\t{\n"
                  + block + "\t\t\t}\n\t\t}\n\t}\n}\n";
        how = "fresh";
    } else {
        size_t key = cfg.find("\"CMWebSocket\"");
        if (key != std::string::npos) {
            size_t open = cfg.find('{', key);
            size_t close = (open == std::string::npos) ? std::string::npos : vdf_match_brace(cfg, open);
            if (close == std::string::npos) {
                log_line("[wn-launcher] cmlist: config.vdf CMWebSocket block unparsable - skipping");
                return;
            }
            // Replace from the start of the key's line through the closing brace (+ newline).
            size_t lineStart = cfg.rfind('\n', key);
            lineStart = (lineStart == std::string::npos) ? 0 : lineStart + 1;
            size_t end = close + 1;
            if (end < cfg.size() && cfg[end] == '\r') ++end;
            if (end < cfg.size() && cfg[end] == '\n') ++end;
            outText = cfg.substr(0, lineStart) + block + cfg.substr(end);
            how = "replaced";
        } else {
            size_t steamKey = cfg.find("\"Steam\"");
            size_t open = (steamKey == std::string::npos) ? std::string::npos : cfg.find('{', steamKey);
            if (open == std::string::npos) {
                log_line("[wn-launcher] cmlist: config.vdf has no Software/Valve/Steam block - skipping");
                return;
            }
            size_t after = open + 1;
            if (after < cfg.size() && cfg[after] == '\r') ++after;
            if (after < cfg.size() && cfg[after] == '\n') ++after;
            outText = cfg.substr(0, after) + block + cfg.substr(after);
            how = "inserted";
        }
    }
    CreateDirectoryA("C:\\Program Files (x86)\\Steam\\config", NULL);
    if (!write_whole_file(cfgPath, outText)) {
        log_line("[wn-launcher] cmlist: config.vdf write failed (GLE=%lu)", GetLastError());
        return;
    }
    log_line("[wn-launcher] cmlist: seeded config.vdf CMWebSocket (%s) dc=%s with %u endpoint(s), first=%s",
             how, dcs.empty() ? "?" : dcs[0].c_str(), (unsigned) clean.size(), clean[0].c_str());
}

// Escape a free-text value for a VDF/ACF quoted field: double backslashes, then
// escape quotes and newlines. Mirrors the Kotlin escapeString() so the C++ and
// Kotlin manifest paths produce identical, well-formed output.
static std::string vdf_escape(const char* s) {
    std::string out;
    if (!s) return out;
    for (const char* p = s; *p; ++p) {
        switch (*p) {
            case '\\': out += "\\\\"; break;
            case '"':  out += "\\\""; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            default:   out += *p; break;
        }
    }
    return out;
}

static void stage_app_manifest(uint32_t appId, const char* gameExe) {
    if (appId == 0 || !gameExe) return;
    const char* marker = "\\steamapps\\common\\";
    size_t mlen = strlen(marker);
    const char* hit = NULL;
    for (const char* s = gameExe; *s; ++s) {
        if (_strnicmp(s, marker, mlen) == 0) { hit = s; break; }
    }
    if (!hit) {
        log_line("[wn-launcher] app manifest: game not under steamapps\\common "
                 "— skipping (LaunchApp may report not-installed)");
        return;
    }
    const char* dirStart = hit + mlen;
    const char* dirEnd = strchr(dirStart, '\\');
    if (!dirEnd || dirEnd == dirStart) return;
    char installdir[260];
    size_t n = (size_t)(dirEnd - dirStart);
    if (n >= sizeof(installdir)) return;
    memcpy(installdir, dirStart, n);
    installdir[n] = '\0';

    CreateDirectoryA("C:\\Program Files (x86)\\Steam\\steamapps", NULL);
    char acf[MAX_PATH];
    snprintf(acf, sizeof(acf),
             "C:\\Program Files (x86)\\Steam\\steamapps\\appmanifest_%u.acf",
             appId);
    const char* owner = getenv("WN_STEAM_STEAMID");
    const char* depotsEnv = getenv("WN_STEAM_DEPOTS");
    const char* sharedEnv = getenv("WN_STEAM_SHARED_DEPOTS");
    const char* appName = getenv("WN_STEAM_APP_NAME");
    const char* installScriptsEnv = getenv("WN_STEAM_INSTALL_SCRIPTS");
    const char* language = getenv("WN_STEAM_LANGUAGE");
    const char* buildIdStr = getenv("WN_STEAM_BUILD_ID");
    const char* sizeOnDiskStr = getenv("WN_STEAM_SIZE_ON_DISK");
    const char* bytesToDownloadStr = getenv("WN_STEAM_BYTES_TO_DOWNLOAD");
    const char* bytesToStageStr = getenv("WN_STEAM_BYTES_TO_STAGE");
    if (!appName || !*appName) appName = installdir;
    if (!language || !*language) language = "english";
    unsigned long long buildId = (buildIdStr && *buildIdStr) ? strtoull(buildIdStr, NULL, 10) : 0ULL;
    unsigned long long sizeOnDisk = (sizeOnDiskStr && *sizeOnDiskStr) ? strtoull(sizeOnDiskStr, NULL, 10) : 0ULL;
    unsigned long long bytesToDownload = (bytesToDownloadStr && *bytesToDownloadStr) ? strtoull(bytesToDownloadStr, NULL, 10) : 0ULL;
    unsigned long long bytesToStage = (bytesToStageStr && *bytesToStageStr) ? strtoull(bytesToStageStr, NULL, 10) : 0ULL;
    FILE* f = fopen(acf, "w");
    if (!f) {
        log_line("[wn-launcher] app manifest: fopen(%s) failed", acf);
        return;
    }
    std::string nameEsc = vdf_escape(appName);
    std::string installdirEsc = vdf_escape(installdir);
    std::string languageEsc = vdf_escape(language);
    fprintf(f,
            "\"AppState\"\n"
            "{\n"
            "\t\"appid\"\t\t\"%u\"\n"
            "\t\"universe\"\t\t\"1\"\n"
            "\t\"LauncherPath\"\t\t\"C:\\\\Program Files (x86)\\\\Steam\\\\steam.exe\"\n"
            "\t\"name\"\t\t\"%s\"\n"
            "\t\"StateFlags\"\t\t\"4\"\n"
            "\t\"installdir\"\t\t\"%s\"\n"
            "\t\"LastUpdated\"\t\t\"%llu\"\n"
            "\t\"LastPlayed\"\t\t\"0\"\n"
            "\t\"SizeOnDisk\"\t\t\"%llu\"\n"
            "\t\"StagingSize\"\t\t\"0\"\n"
            "\t\"buildid\"\t\t\"%llu\"\n"
            "\t\"LastOwner\"\t\t\"%s\"\n"
            "\t\"DownloadType\"\t\t\"1\"\n"
            "\t\"UpdateResult\"\t\t\"0\"\n"
            "\t\"BytesToDownload\"\t\t\"%llu\"\n"
            "\t\"BytesDownloaded\"\t\t\"%llu\"\n"
            "\t\"BytesToStage\"\t\t\"%llu\"\n"
            "\t\"BytesStaged\"\t\t\"%llu\"\n"
            "\t\"TargetBuildID\"\t\t\"%llu\"\n"
            "\t\"AutoUpdateBehavior\"\t\t\"0\"\n"
            "\t\"AllowOtherDownloadsWhileRunning\"\t\t\"0\"\n"
            "\t\"ScheduledAutoUpdate\"\t\t\"0\"\n",
            appId, nameEsc.c_str(), installdirEsc.c_str(),
            (unsigned long long)time(NULL),
            sizeOnDisk, buildId,
            (owner && *owner) ? owner : "0",
            bytesToDownload, bytesToDownload,
            bytesToStage, bytesToStage, buildId);
    // Write InstalledDepots with depot data from WN_STEAM_DEPOTS env var.
    // Format: depotId:manifestGid:size[:dlcAppId],...
    if (depotsEnv && *depotsEnv) {
        fprintf(f, "\t\"InstalledDepots\"\n\t{\n");
        std::vector<char> buf(strlen(depotsEnv) + 1);
        memcpy(buf.data(), depotsEnv, buf.size());
        char* token = strtok(buf.data(), ",");
        while (token) {
            // Parse depotId:manifestGid:size[:dlcAppId]
            char* colon1 = strchr(token, ':');
            if (!colon1) { token = strtok(NULL, ","); continue; }
            *colon1 = '\0';
            const char* depotIdStr = token;
            char* manifestStart = colon1 + 1;
            char* colon2 = strchr(manifestStart, ':');
            if (!colon2) { token = strtok(NULL, ","); continue; }
            *colon2 = '\0';
            const char* manifestStr = manifestStart;
            char* sizeStart = colon2 + 1;
            char* colon3 = strchr(sizeStart, ':');
            const char* sizeStr, *dlcAppIdStr;
            if (colon3) {
                *colon3 = '\0';
                sizeStr = sizeStart;
                dlcAppIdStr = colon3 + 1;
            } else {
                sizeStr = sizeStart;
                dlcAppIdStr = NULL;
            }
            fprintf(f, "\t\t\"%s\"\n\t\t{\n"
                       "\t\t\t\"manifest\"\t\t\"%s\"\n"
                       "\t\t\t\"size\"\t\t\"%s\"\n",
                    depotIdStr, manifestStr, sizeStr);
            if (dlcAppIdStr && *dlcAppIdStr) {
                fprintf(f, "\t\t\t\"dlcappid\"\t\t\"%s\"\n", dlcAppIdStr);
            }
            fprintf(f, "\t\t}\n");
            token = strtok(NULL, ",");
        }
        fprintf(f, "\t}\n");
    } else {
        fprintf(f, "\t\"InstalledDepots\"\n\t{\n\t}\n");
    }
    // Write InstallScripts from WN_STEAM_INSTALL_SCRIPTS env var.
    // Format: depotId:scriptFilename,...
    if (installScriptsEnv && *installScriptsEnv) {
        fprintf(f, "\t\"InstallScripts\"\n\t{\n");
        std::vector<char> isbuf(strlen(installScriptsEnv) + 1);
        memcpy(isbuf.data(), installScriptsEnv, isbuf.size());
        char* istoken = strtok(isbuf.data(), ",");
        while (istoken) {
            char* iscolon = strchr(istoken, ':');
            if (!iscolon) { istoken = strtok(NULL, ","); continue; }
            *iscolon = '\0';
            std::string scriptEsc = vdf_escape(iscolon + 1);
            fprintf(f, "\t\t\"%s\"\t\t\"%s\"\n", istoken, scriptEsc.c_str());
            istoken = strtok(NULL, ",");
        }
        fprintf(f, "\t}\n");
    }
    // Write SharedDepots from WN_STEAM_SHARED_DEPOTS env var.
    // Format: sourceDepotId:targetAppId,...
    if (sharedEnv && *sharedEnv) {
        fprintf(f, "\t\"SharedDepots\"\n\t{\n");
        std::vector<char> sbuf(strlen(sharedEnv) + 1);
        memcpy(sbuf.data(), sharedEnv, sbuf.size());
        char* stoken = strtok(sbuf.data(), ",");
        while (stoken) {
            char* scolon = strchr(stoken, ':');
            if (!scolon) { stoken = strtok(NULL, ","); continue; }
            *scolon = '\0';
            fprintf(f, "\t\t\"%s\"\t\t\"%s\"\n", stoken, scolon + 1);
            stoken = strtok(NULL, ",");
        }
        fprintf(f, "\t}\n");
    }
    fprintf(f,
            "\t\"UserConfig\"\n"
            "\t{\n"
            "\t\t\"language\"\t\t\"%s\"\n"
            "\t}\n"
            "\t\"MountedConfig\"\n"
            "\t{\n"
            "\t\t\"language\"\t\t\"%s\"\n"
            "\t}\n"
            "}\n",
            languageEsc.c_str(), languageEsc.c_str());
    fclose(f);
    log_line("[wn-launcher] app manifest staged: %s (installdir=\"%s\", "
             "depots=%s shared=%s scripts=%s)",
             acf, installdir,
             depotsEnv && *depotsEnv ? depotsEnv : "(none)",
             sharedEnv && *sharedEnv ? sharedEnv : "(none)",
             installScriptsEnv && *installScriptsEnv ? installScriptsEnv : "(none)");
}

// ---- Launcher-chain awareness (agent p4, 2026-09-05) ------------------------------
// Some Steam titles are not launched as their own exe: Steam opens a URL/stub
// (EA titles: link2ea:// -> Link2EA.exe -> EADesktop.exe -> EASteamProxy.exe -> game),
// and the real game exe appears only after that chain - and after the user has
// signed in to EA, which can take minutes. The fixed 15 s appear-wait then gave up,
// tore the Steam session down and killed the chain mid-login (device: EA "Couldn't
// connect to servers ... log in to your EA account from Steam"). While any process
// named in WN_STEAM_LAUNCH_CHAIN (';' or ',' separated exe names) is alive, the agent
// keeps waiting for the game exe (cap WN_STEAM_CHAIN_WAIT_S, default 900 s), and it
// never CreateProcess-forks a title whose chain was seen (the exe path would start an
// unowned second instance).
static std::vector<std::string> g_launchChain;
static bool g_chainSeen = false;
static void load_launch_chain() {
    const char* e = getenv("WN_STEAM_LAUNCH_CHAIN");
    if (!e || !*e) return;
    std::string cur;
    for (const char* p = e; ; ++p) {
        if (*p == ';' || *p == ',' || *p == '\0') {
            while (!cur.empty() && (cur.back() == ' ' || cur.back() == '\t')) cur.pop_back();
            size_t b = 0; while (b < cur.size() && (cur[b] == ' ' || cur[b] == '\t')) ++b;
            if (b < cur.size()) g_launchChain.push_back(cur.substr(b));
            cur.clear();
            if (*p == '\0') break;
        } else cur.push_back(*p);
    }
}
// EA titles (launcher chain): EA's cached game licence (ProgramData\Electronic Arts\EA Services\License\
// <contentId>.dlf) runs out within about half an hour. The game's activation (OOA 4.2, e.g. NFS Most Wanted)
// then renews it with the token EA hands it, and a Steam-linked EA app hands its long JWS token, of which
// OOA reads 256 characters -> "unable to connect to EA servers to activate". With no licence file EA
// fetches a fresh licence through a short opaque token, which works. So before an EA-chain launch, drop
// licence files older than WN_EA_LICENCE_MAX_AGE_S (default 600 s; negative turns it off). Younger ones
// stay, so a quick relaunch still works offline.
static void ea_drop_stale_licences() {
    int maxAge = 600;
    if (const char* e = getenv("WN_EA_LICENCE_MAX_AGE_S")) maxAge = atoi(e);
    if (maxAge < 0) return;
    static const char dir[] = "C:\\ProgramData\\Electronic Arts\\EA Services\\License\\";
    char pat[MAX_PATH];
    snprintf(pat, sizeof(pat), "%s*.dlf", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    FILETIME nowFt; GetSystemTimeAsFileTime(&nowFt);
    ULARGE_INTEGER now; now.LowPart = nowFt.dwLowDateTime; now.HighPart = nowFt.dwHighDateTime;
    int dropped = 0, kept = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (strstr(fd.cFileName, "_cached")) continue;
        ULARGE_INTEGER t; t.LowPart = fd.ftLastWriteTime.dwLowDateTime; t.HighPart = fd.ftLastWriteTime.dwHighDateTime;
        long long ageS = now.QuadPart > t.QuadPart ? (long long) ((now.QuadPart - t.QuadPart) / 10000000ULL) : 0;
        if (ageS < maxAge) { kept++; continue; }
        char path[MAX_PATH];
        snprintf(path, sizeof(path), "%s%s", dir, fd.cFileName);
        if (DeleteFileA(path)) {
            dropped++;
            log_line("[wn-launcher] EA licence %s dropped (%lld s old) - EA fetches a fresh one", fd.cFileName, ageS);
        } else {
            log_line("[wn-launcher] EA licence %s: delete failed GLE=%lu", fd.cFileName, GetLastError());
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    log_line("[wn-launcher] EA licences: %d dropped, %d kept (younger than %d s)", dropped, kept, maxAge);
}

static int count_chain_processes() {
    if (g_launchChain.empty()) return 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32 pe; pe.dwSize = sizeof(pe);
    int count = 0;
    if (Process32First(snap, &pe)) {
        do {
            for (const std::string& n : g_launchChain)
                if (_stricmp(pe.szExeFile, n.c_str()) == 0) { count++; break; }
        } while (Process32Next(snap, &pe));
    }
    CloseHandle(snap);
    return count;
}

// Counts running game processes (matches LaunchApp's canonical name or the literal
// fallback name via wn_game_image_matches).
static int count_game_processes(const char* exeName) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return -1;
    PROCESSENTRY32 pe;
    pe.dwSize = sizeof(pe);
    int count = 0;
    if (Process32First(snap, &pe)) {
        do {
            if (wn_game_image_matches(pe.szExeFile, exeName)) count++;
        } while (Process32Next(snap, &pe));
    }
    CloseHandle(snap);
    return count;
}

// First matching game pid (same matcher as count_game_processes); 0 if none. Only
// used to decorate agent-channel events — never on the launch decision path.
static uint32_t find_game_pid(const char* exeName) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32 pe;
    pe.dwSize = sizeof(pe);
    uint32_t pid = 0;
    if (Process32First(snap, &pe)) {
        do {
            if (wn_game_image_matches(pe.szExeFile, exeName)) { pid = pe.th32ProcessID; break; }
        } while (Process32Next(snap, &pe));
    }
    CloseHandle(snap);
    return pid;
}

// pid of the last CreateProcess fallback spawn (agent-channel decoration only).
static uint32_t g_lastSpawnPid = 0;

// The shortcut's launch arguments (WN_STEAM_USER_ARGS), "" when none.
static const char* user_args() {
    const char* v = getenv("WN_STEAM_USER_ARGS");
    return v ? v : "";
}

// Direct launch when LaunchApp dispatches cleanly but never spawns the game (no
// real Steam UI/reaper under Wine to consume the request). Safe vs AlreadyRunning
// because the clean-shutdown arm reaps the CM session on exit. Logs the "game
// process started pid=" marker WnLauncherStatusTailer treats as launch-complete.
static bool create_process_game(const char* gameExe, const char* exeName) {
    char cwd[MAX_PATH];
    snprintf(cwd, sizeof(cwd), "%s", gameExe);
    char* slash = strrchr(cwd, '\\');
    if (slash) *slash = '\0'; else cwd[0] = '\0';

    // The same arguments LaunchApp is given, so they survive the fallback.
    std::string cmd = std::string("\"") + gameExe + "\"";
    if (*user_args()) cmd += std::string(" ") + user_args();

    STARTUPINFOA si;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof(pi));

    // Inherit our env (SteamAppId etc.) so the game's SteamAPI_Init attaches to
    // our logged-on steamclient session.
    BOOL ok = CreateProcessA(gameExe, &cmd[0], NULL, NULL, FALSE,
                             0, NULL, cwd[0] ? cwd : NULL, &si, &pi);
    if (!ok) {
        log_line("[wn-launcher] CreateProcess fallback FAILED for \"%s\" (GLE=%lu)",
                 exeName, GetLastError());
        return false;
    }
    log_line("[wn-launcher] game process started pid=%lu via CreateProcess "
             "fallback (\"%s\")", (unsigned long) pi.dwProcessId, exeName);
    g_lastSpawnPid = (uint32_t) pi.dwProcessId;
    if (pi.hThread) CloseHandle(pi.hThread);
    if (pi.hProcess) CloseHandle(pi.hProcess);
    return true;
}

static void dump_loaded_modules(const char* when) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32,
                                           GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) {
        log_line("[wn-launcher] modules(%s): CreateToolhelp32Snapshot failed GLE=%lu",
                 when, GetLastError());
        return;
    }
    MODULEENTRY32 me;
    me.dwSize = sizeof(me);
    int n = 0;
    if (Module32First(snap, &me)) {
        do {
            log_line("[wn-launcher] modules(%s): base=%p size=0x%lx name=%s path=%s",
                     when, me.modBaseAddr, (unsigned long) me.modBaseSize,
                     me.szModule, me.szExePath);
            n++;
        } while (Module32Next(snap, &me));
    }
    log_line("[wn-launcher] modules(%s): total=%d", when, n);
    CloseHandle(snap);
}

static LONG WINAPI launcher_unhandled_filter(EXCEPTION_POINTERS* info) {
    if (!info || !info->ExceptionRecord) return EXCEPTION_EXECUTE_HANDLER;
    const EXCEPTION_RECORD* er = info->ExceptionRecord;
    void* ip = er->ExceptionAddress;

    char modName[MAX_PATH] = {0};
    HMODULE faultMod = NULL;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
                           | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)ip, &faultMod)) {
        GetModuleFileNameA(faultMod, modName, sizeof(modName));
    }

    char bytes[3 * 16 + 1] = {0};
    {
        MEMORY_BASIC_INFORMATION mbi;
        if (VirtualQuery(ip, &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT) {
            const unsigned char* p = (const unsigned char*)ip;
            int hp = 0;
            for (int i = 0; i < 16 && hp + 3 < (int)sizeof(bytes); ++i) {
                hp += snprintf(bytes + hp, sizeof(bytes) - hp, "%02x ", p[i]);
            }
        }
    }

    log_line("[wn-launcher] UEF: tid=%lu pid=%lu exc=0x%lx at %p mod='%s' bytes=%s",
             (unsigned long) GetCurrentThreadId(),
             (unsigned long) GetCurrentProcessId(),
             er->ExceptionCode, ip, modName[0] ? modName : "(unknown)", bytes);
    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2) {
        const char* op = (er->ExceptionInformation[0] == 0) ? "read"
                       : (er->ExceptionInformation[0] == 1) ? "write"
                       : (er->ExceptionInformation[0] == 8) ? "DEP" : "?";
        log_line("[wn-launcher] UEF: AV %s fault_addr=0x%llx",
                 op, (unsigned long long) er->ExceptionInformation[1]);
    }

    {
        MEMORY_BASIC_INFORMATION mbi;
        if (VirtualQuery(ip, &mbi, sizeof(mbi))) {
            log_line("[wn-launcher] UEF: page base=%p size=0x%llx state=0x%lx "
                     "protect=0x%lx alloc_protect=0x%lx type=0x%lx",
                     mbi.BaseAddress, (unsigned long long) mbi.RegionSize,
                     mbi.State, mbi.Protect, mbi.AllocationProtect, mbi.Type);
        }
    }

    if (info->ContextRecord) {
        const CONTEXT* c = info->ContextRecord;
        log_line("[wn-launcher] UEF: ctx Rip=%llx Rsp=%llx Rbp=%llx",
                 (unsigned long long) c->Rip,
                 (unsigned long long) c->Rsp,
                 (unsigned long long) c->Rbp);
        log_line("[wn-launcher] UEF: ctx Rax=%llx Rcx=%llx Rdx=%llx Rbx=%llx",
                 (unsigned long long) c->Rax, (unsigned long long) c->Rcx,
                 (unsigned long long) c->Rdx, (unsigned long long) c->Rbx);
        log_line("[wn-launcher] UEF: ctx Rsi=%llx Rdi=%llx R8=%llx R9=%llx",
                 (unsigned long long) c->Rsi, (unsigned long long) c->Rdi,
                 (unsigned long long) c->R8,  (unsigned long long) c->R9);
        const uint64_t* sp = (const uint64_t*) c->Rsp;
        MEMORY_BASIC_INFORMATION smbi;
        if (sp && VirtualQuery((LPCVOID) sp, &smbi, sizeof(smbi))
            && smbi.State == MEM_COMMIT) {
            char chain[256]; int p = 0;
            for (int i = 0; i < 8; ++i) {
                p += snprintf(chain + p, sizeof(chain) - p, "%llx ",
                              (unsigned long long) sp[i]);
            }
            log_line("[wn-launcher] UEF: stack[0..7]=%s", chain);
        }
    }

    dump_loaded_modules("UEF");
    return EXCEPTION_EXECUTE_HANDLER;
}

static bool start_steam_client_service(void) {
    const char* kSvcName       = "Steam Client Service";
    const char* kSvcExe        = "C:\\Program Files (x86)\\Steam\\bin\\steamservice.exe";
    const char* kSvcBinPath    = "\"C:\\Program Files (x86)\\Steam\\bin\\steamservice.exe\" /RunAsService";

    DWORD attr = GetFileAttributesA(kSvcExe);
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        log_line("[wn-launcher] steamservice: binary not present at %s — "
                 "LaunchApp's IPC queue will have no peer; will use "
                 "CreateProcess fallback", kSvcExe);
        return false;
    }
    log_line("[wn-launcher] steamservice: found %s", kSvcExe);

    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    if (!scm) {
        log_line("[wn-launcher] steamservice: OpenSCManager failed GLE=%lu",
                 GetLastError());
        return false;
    }

    SC_HANDLE svc = OpenServiceA(scm, kSvcName, SERVICE_ALL_ACCESS);
    if (!svc) {
        DWORD err = GetLastError();
        if (err == ERROR_SERVICE_DOES_NOT_EXIST) {
            log_line("[wn-launcher] steamservice: service missing — "
                     "installing as \"%s\"", kSvcName);
            svc = CreateServiceA(
                scm, kSvcName, kSvcName,
                SERVICE_ALL_ACCESS,
                SERVICE_WIN32_OWN_PROCESS,
                SERVICE_DEMAND_START,
                SERVICE_ERROR_NORMAL,
                kSvcBinPath,
                NULL, NULL, NULL, NULL, NULL);
            if (!svc) {
                log_line("[wn-launcher] steamservice: CreateService failed GLE=%lu",
                         GetLastError());
                CloseServiceHandle(scm);
                return false;
            }
            log_line("[wn-launcher] steamservice: service installed");
        } else {
            log_line("[wn-launcher] steamservice: OpenService failed GLE=%lu", err);
            CloseServiceHandle(scm);
            return false;
        }
    }

    SERVICE_STATUS status;
    memset(&status, 0, sizeof(status));
    QueryServiceStatus(svc, &status);
    log_line("[wn-launcher] steamservice: pre-start state=%lu", status.dwCurrentState);

    if (status.dwCurrentState != SERVICE_RUNNING) {
        if (!StartServiceA(svc, 0, NULL)) {
            DWORD err = GetLastError();
            if (err != ERROR_SERVICE_ALREADY_RUNNING) {
                log_line("[wn-launcher] steamservice: StartService failed GLE=%lu",
                         err);
                CloseServiceHandle(svc);
                CloseServiceHandle(scm);
                return false;
            }
        }
        int waited = 0;
        while (waited < 30000) {
            if (!QueryServiceStatus(svc, &status)) break;
            if (status.dwCurrentState == SERVICE_RUNNING ||
                status.dwCurrentState == SERVICE_STOPPED) break;
            Sleep(200);
            waited += 200;
        }
        log_line("[wn-launcher] steamservice: post-start state=%lu after %dms",
                 status.dwCurrentState, waited);
    }

    bool running = (status.dwCurrentState == SERVICE_RUNNING);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return running;
}

static bool is_exec_ptr(void* p) {
    if (!p) return false;
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(p, &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    DWORD x = mbi.Protect & 0xFF;
    return x == PAGE_EXECUTE || x == PAGE_EXECUTE_READ ||
           x == PAGE_EXECUTE_READWRITE || x == PAGE_EXECUTE_WRITECOPY;
}

// Validates [p, p+n) is a committed, readable region — guards dereferences of
// callback param pointers so a torn/garbage callback can't AV the agent.
static bool is_readable_ptr(const void* p, size_t n) {
    if (!p) return false;
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(p, &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;
    DWORD x = mbi.Protect & 0xFF;
    bool readable = (x == PAGE_READONLY || x == PAGE_READWRITE ||
                     x == PAGE_WRITECOPY || x == PAGE_EXECUTE_READ ||
                     x == PAGE_EXECUTE_READWRITE || x == PAGE_EXECUTE_WRITECOPY);
    if (!readable) return false;
    const BYTE* end = (const BYTE*) mbi.BaseAddress + mbi.RegionSize;
    return (const BYTE*) p + n <= end;
}

// Unified achievement-unlock event sink. Both our on-demand fire AND natural
// in-game unlocks (UserAchievementStored callback) drop one normalized file per
// unlock into C:\wn-achievement-events\ ; the Bannerlator app watches that folder
// (FileObserver), pops the gold pill, updates its record, and deletes the file.
// Gives SteamLite parity with the Goldberg GSE-file watcher — one funnel, one pill.
static void emit_achievement_event(uint32_t appId, const char* apiName,
                                   const char* source) {
    if (!apiName || !*apiName) return;
    // Guard against a garbage name from a torn callback: API names are printable ASCII.
    for (const char* c = apiName; *c; ++c) {
        if ((unsigned char) *c < 0x20 || (unsigned char) *c > 0x7E) {
            log_line("[wn-launcher] achievement event: non-printable name — skip");
            return;
        }
    }
    CreateDirectoryA("C:\\wn-achievement-events", NULL);
    static volatile LONG s_counter = 0;
    LONG n = InterlockedIncrement(&s_counter);
    char path[MAX_PATH];
    _snprintf(path, sizeof(path), "C:\\wn-achievement-events\\%lu_%ld.txt",
              (unsigned long) GetTickCount(), (long) n);
    FILE* f = fopen(path, "w");
    if (!f) {
        log_line("[wn-launcher] achievement event: fopen(%s) failed", path);
        return;
    }
    fprintf(f, "%u\t%s\t%llu\t%s\n", appId, apiName,
            (unsigned long long) time(NULL), source ? source : "");
    fclose(f);
    log_line("[wn-launcher] achievement event emitted: appId=%u name=%s src=%s -> %s",
             appId, apiName, source ? source : "", path);
    ac::emit_achievement(apiName);
}

static const char* kRedistsMarkerPath = "C:\\wn-installed-redists.txt";

enum class RedistInstallResult {
    SKIPPED = 0,
    INSTALLED = 1,
    FAILED = 2,
    TIMED_OUT = 3,
};

static bool is_known_redist_installer(const std::filesystem::path& p) {
    if (!std::filesystem::is_regular_file(p)) return false;
    std::string name = p.filename().string();
    std::string ext  = p.extension().string();
    for (char& c : name) c = (char) std::tolower((unsigned char) c);
    for (char& c : ext)  c = (char) std::tolower((unsigned char) c);
    if (ext != ".exe" && ext != ".msi") return false;
    return name.find("vcredist") != std::string::npos ||
           name.find("vc_redist") != std::string::npos ||
           name.find("dxsetup") != std::string::npos ||
           name.find("directx") != std::string::npos ||
           name.find("physx") != std::string::npos ||
           name.find("oalinst") != std::string::npos ||
           name.find("openal") != std::string::npos ||
           name.find("dotnet") != std::string::npos ||
           name.find("ndp") != std::string::npos ||
           name.find("xna") != std::string::npos ||
           name.find("ue4prereq") != std::string::npos ||
           name.find("prereq") != std::string::npos ||
           name.find("redist") != std::string::npos;
}

static std::vector<std::filesystem::path> collect_redist_installers(const std::filesystem::path& gameExePath) {
    std::vector<std::filesystem::path> out;
    try {
        auto root = gameExePath.parent_path();
        if (root.empty()) return out;
        const std::vector<std::string> hotDirs = {
            "redist", "redists", "_redist", "redistributables", "installer",
            "installers", "support", "prereq", "prereqs", "commonredist",
        };
        for (auto it = std::filesystem::recursive_directory_iterator(root,
                     std::filesystem::directory_options::skip_permission_denied);
             it != std::filesystem::recursive_directory_iterator(); ++it) {
            const auto& p = it->path();
            if (it->is_directory()) {
                std::string lower = p.filename().string();
                for (char& c : lower) c = (char) std::tolower((unsigned char) c);
                bool keep = false;
                for (const auto& needle : hotDirs) {
                    if (lower.find(needle) != std::string::npos) { keep = true; break; }
                }
                if (!keep && p.parent_path() != root) {
                    it.disable_recursion_pending();
                }
                continue;
            }
            if (is_known_redist_installer(p)) out.push_back(p);
        }
    } catch (...) {}
    return out;
}

static bool marker_has_path(const std::string& line) {
    DWORD attr = GetFileAttributesA(line.c_str());
    return attr != INVALID_FILE_ATTRIBUTES;
}

static bool load_installed_redists(std::vector<std::string>& lines) {
    FILE* f = fopen(kRedistsMarkerPath, "r");
    if (!f) return false;
    char buf[MAX_PATH * 4];
    while (fgets(buf, sizeof(buf), f)) {
        size_t n = strlen(buf);
        while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = '\0';
        if (n) lines.emplace_back(buf);
    }
    fclose(f);
    return true;
}

static bool save_installed_redists(const std::vector<std::string>& lines) {
    FILE* f = fopen(kRedistsMarkerPath, "w");
    if (!f) return false;
    for (const auto& line : lines) fprintf(f, "%s\n", line.c_str());
    fclose(f);
    return true;
}

static bool marker_contains(const std::vector<std::string>& lines, const std::string& path) {
    for (const auto& line : lines) {
        if (_stricmp(line.c_str(), path.c_str()) == 0) return true;
    }
    return false;
}

static std::string redist_silent_args(const std::filesystem::path& installer) {
    std::string name = installer.filename().string();
    std::string ext  = installer.extension().string();
    for (char& c : name) c = (char) std::tolower((unsigned char) c);
    for (char& c : ext)  c = (char) std::tolower((unsigned char) c);
    if (ext == ".msi") return " /qn /norestart";
    if (name.find("dxsetup") != std::string::npos) return " /silent";
    if (name.find("ue4prereq") != std::string::npos) return " /quiet /norestart";
    if (name.find("physx") != std::string::npos) return " /quiet /norestart";
    return " /quiet /norestart";
}

static RedistInstallResult run_redist_installer(const std::filesystem::path& installer,
                                                DWORD* outExitCode) {
    std::string cmd = "\"" + installer.string() + "\"" + redist_silent_args(installer);
    std::vector<char> cmdVec(cmd.begin(), cmd.end());
    cmdVec.push_back('\0');

    STARTUPINFOA si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi = {};
    std::string cwdStr = installer.parent_path().string();
    if (!CreateProcessA(
            installer.string().c_str(),
            cmdVec.data(),
            nullptr, nullptr, FALSE,
            CREATE_NO_WINDOW,
            nullptr,
            cwdStr.empty() ? nullptr : cwdStr.c_str(),
            &si, &pi)) {
        log_line("[wn-launcher] redist install: CreateProcess failed for %s "
                  "(GLE=%lu)",
                  installer.string().c_str(), GetLastError());
        if (outExitCode) *outExitCode = 0xFFFFFFFFu;
        return RedistInstallResult::FAILED;
    }

    constexpr DWORD kPerInstallerTimeoutMs = 90 * 1000;
    DWORD waitResult = WaitForSingleObject(pi.hProcess, kPerInstallerTimeoutMs);
    DWORD exitCode = ~0u;
    bool timedOut = false;
    if (waitResult == WAIT_OBJECT_0) {
        GetExitCodeProcess(pi.hProcess, &exitCode);
    } else {
        log_line("[wn-launcher] redist install: %s — 90s timeout (silent "
                 "installer hung?)",
                 installer.filename().string().c_str());
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 5000);
        timedOut = true;
        exitCode = 0xFFFFFFFEu;
    }
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    if (outExitCode) *outExitCode = exitCode;
    if (timedOut) return RedistInstallResult::TIMED_OUT;
    return (exitCode == 0 || exitCode == 3010) ? RedistInstallResult::INSTALLED
                                               : RedistInstallResult::FAILED;
}

static void scan_and_install_redists(const char* gameExe) {
    if (!gameExe || !*gameExe) return;
    std::filesystem::path gamePath(gameExe);
    auto installers = collect_redist_installers(gamePath);
    if (installers.empty()) {
        log_line("[wn-launcher] redist scan: none found");
        return;
    }

    std::vector<std::string> marker;
    load_installed_redists(marker);

    int installed = 0, skipped = 0, failedMarked = 0, timedOut = 0;
    for (const auto& installer : installers) {
        std::string abs = installer.string();
        if (marker_contains(marker, abs)) {
            skipped++;
            continue;
        }
        DWORD exitCode = 0;
        log_line("[wn-launcher] redist install: %s%s",
                 installer.filename().string().c_str(),
                 redist_silent_args(installer).c_str());
        RedistInstallResult rc = run_redist_installer(installer, &exitCode);
        if (rc == RedistInstallResult::INSTALLED) {
            marker.push_back(abs);
            installed++;
            log_line("[wn-launcher] redist install: %s OK exit=%lu",
                     installer.filename().string().c_str(),
                     (unsigned long) exitCode);
        } else if (rc == RedistInstallResult::TIMED_OUT) {
            marker.push_back(abs);
            timedOut++;
            log_line("[wn-launcher] redist install: %s timed out — marking done "
                     "to avoid repeat hangs", installer.filename().string().c_str());
        } else {
            if (exitCode == 1638 || exitCode == 1603 || exitCode == 5100) {
                marker.push_back(abs);
                failedMarked++;
                log_line("[wn-launcher] redist install: %s exit=%lu — marking "
                         "done (already installed / not applicable)",
                         installer.filename().string().c_str(),
                         (unsigned long) exitCode);
            } else {
                log_line("[wn-launcher] redist install: %s FAILED exit=%lu",
                         installer.filename().string().c_str(),
                         (unsigned long) exitCode);
            }
        }
    }
    save_installed_redists(marker);
    log_line("[wn-launcher] redist scan done: installed %d, skipped %d, "
             "failed-marked %d, timed-out-unmarked %d (of %zu total)",
             installed, skipped, failedMarked, timedOut, installers.size());
}

// ---------------------------------------------------------------------------------
// Ownership/license sync + achievement fire helpers (RE-derived vtable slots above).
// All calls are guarded by is_exec_ptr; on any missing/bad slot we log and no-op so
// the existing login/launch flow (VAC games) is never disturbed.
// ---------------------------------------------------------------------------------

static void* wn_get_iclient_user(void* engine, int hUser, int pipe) {
    if (!engine) return NULL;
    void** engine_vt = *(void***) engine;
    void* fn = engine_vt[kVtEngine_GetIClientUser / 8];
    if (!is_exec_ptr(fn)) return NULL;
    typedef void* (WN_THISCALL *GetIClientUserFn)(void*, int, int, const char*);
    return ((GetIClientUserFn) fn)(engine, hUser, pipe, "CLIENTUSER_INTERFACE_VERSION001");
}

// -1 = slot not callable, 0 = not subscribed, 1 = subscribed
static int wn_bis_subscribed(void* iuser, uint32_t appId) {
    if (!iuser) return -1;
    void** vt = *(void***) iuser;
    void* fn = vt[kVtUser_BIsSubscribedApp / 8];
    if (!is_exec_ptr(fn)) return -1;
    typedef bool (WN_THISCALL *BIsSubscribedAppFn)(void*, uint32_t);
    return ((BIsSubscribedAppFn) fn)(iuser, appId) ? 1 : 0;
}

// Establish the account's ownership/licenses BEFORE RequestAppInfoUpdate so the CM
// grants (not DENIES) the PICS app-access tokens. Waits for BIsSubscribedApp(appId)
// to go true (the license list having been processed). Optional forced ownership-
// ticket refresh via WN_STEAM_OWNERSHIP_SLOT. Safe/no-op when ownership already fine.
static void wn_ownership_sync(void* engine, int hUser, int pipe, uint32_t appId,
                              Steam_BGetCallback_fn bGetCallback,
                              Steam_FreeLastCallback_fn freeLastCallback) {
    void* iuser = wn_get_iclient_user(engine, hUser, pipe);
    log_line("[wn-launcher] ownership: IClientUser=%p (BIsSubscribedApp slot 0x%x)",
             iuser, kVtUser_BIsSubscribedApp);
    if (!iuser) {
        log_line("[wn-launcher] ownership: no IClientUser — skipping ownership sync");
        return;
    }

    // Optional GameHub-parity forced app-ownership-ticket refresh. Only fires when the
    // user supplies a verified IClientUser vtable byte-offset (we could not pin it by RE).
    const char* ownSlotEnv = getenv("WN_STEAM_OWNERSHIP_SLOT");
    if (ownSlotEnv && *ownSlotEnv) {
        int slot = (int) strtol(ownSlotEnv, NULL, 0);
        void** vt = *(void***) iuser;
        void* fn = (slot > 0 && (slot % 8) == 0) ? vt[slot / 8] : NULL;
        if (fn && is_exec_ptr(fn)) {
            typedef bool (WN_THISCALL *UpdateOwnFn)(void*, uint32_t);
            bool r = ((UpdateOwnFn) fn)(iuser, appId);
            log_line("[wn-launcher] ownership: BUpdateAppOwnershipTicket[slot 0x%x]"
                     "(appId=%u) -> %d", slot, appId, r ? 1 : 0);
        } else {
            log_line("[wn-launcher] ownership: WN_STEAM_OWNERSHIP_SLOT=0x%x invalid or "
                     "not executable — skipping forced refresh", slot);
        }
    }

    int sub = wn_bis_subscribed(iuser, appId);
    log_line("[wn-launcher] ownership: BIsSubscribedApp(appId=%u) initial -> %d "
             "(-1=slot-unavailable 0=no 1=yes)", appId, sub);
    if (sub < 0) return;  // slot not callable — do not block the launch

    const char* waitEnv = getenv("WN_STEAM_OWNERSHIP_WAIT_MS");
    int maxMs = (waitEnv && *waitEnv) ? atoi(waitEnv) : 20000;
    if (maxMs < 0) maxMs = 0;
    int waited = 0;
    bool subscribed = (sub == 1);
    while (!subscribed && waited < maxMs) {
        if (bGetCallback && freeLastCallback) {
            char cb[64];
            while (bGetCallback(pipe, cb)) { af::on_callback(cb); freeLastCallback(pipe); }
        }
        Sleep(200);
        waited += 200;
        subscribed = (wn_bis_subscribed(iuser, appId) == 1);
    }
    log_line("[wn-launcher] ownership: BIsSubscribedApp(appId=%u)=%d after %dms — %s",
             appId, subscribed ? 1 : 0, waited,
             subscribed ? "ownership READY (app access tokens should be granted)"
                        : "still NOT subscribed (appinfo tokens may still be DENIED)");
}

// Sentinel-triggered achievement fire. Reuses the LIVE engine/pipe/user (no re-login):
// gets IClientUserStats, RequestCurrentStats, waits for UserStatsReceived, then either
// fires the names in the sentinel file or auto-picks up to 2 not-yet-achieved ones,
// SetAchievement + StoreStats each. Because it shares the resident session, a game
// running against this session receives UserAchievementStored -> in-game popup + sync.
static void wn_fire_achievements(void* engine, int hUser, int pipe, uint32_t appId,
                                 const char* sentinelPath,
                                 Steam_BGetCallback_fn bGetCallback,
                                 Steam_FreeLastCallback_fn freeLastCallback) {
    std::vector<std::string> wanted;
    FILE* f = fopen(sentinelPath, "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            size_t n = strlen(line);
            while (n && (line[n-1]=='\n' || line[n-1]=='\r' ||
                         line[n-1]==' '  || line[n-1]=='\t')) line[--n] = 0;
            if (n) wanted.emplace_back(line);
        }
        fclose(f);
    }
    log_line("[wn-launcher] achievement: sentinel '%s' seen; appId=%u names-in-file=%zu",
             sentinelPath, appId, wanted.size());
    if (!engine || appId == 0) {
        log_line("[wn-launcher] achievement: engine null or appId 0 — cannot fire");
        DeleteFileA(sentinelPath);
        return;
    }

    void** engine_vt = *(void***) engine;
    void* getStatsP = engine_vt[kVtEngine_GetIClientUserStats / 8];
    if (!is_exec_ptr(getStatsP)) {
        log_line("[wn-launcher] achievement: GetIClientUserStats slot 0x%x not exec — abort",
                 kVtEngine_GetIClientUserStats);
        DeleteFileA(sentinelPath);
        return;
    }
    typedef void* (WN_THISCALL *GetStatsFn)(void*, int, int);
    void* stats = ((GetStatsFn) getStatsP)(engine, hUser, pipe);
    log_line("[wn-launcher] achievement: IClientUserStats=%p (engine slot 0x%x)",
             stats, kVtEngine_GetIClientUserStats);
    if (!stats) { DeleteFileA(sentinelPath); return; }
    void** svt = *(void***) stats;

    uint64_t gameId = (uint64_t) appId;  // CGameID for a base app == appId

    void* pReq   = svt[kVtStats_RequestCurrentStats / 8];
    void* pNum   = svt[kVtStats_GetNumAchievements / 8];
    void* pName  = svt[kVtStats_GetAchievementName / 8];
    void* pGet   = svt[kVtStats_GetAchievement / 8];
    void* pSet   = svt[kVtStats_SetAchievement / 8];
    void* pStore = svt[kVtStats_StoreStats / 8];
    log_line("[wn-launcher] achievement: slots req=%p num=%p name=%p get=%p set=%p store=%p",
             pReq, pNum, pName, pGet, pSet, pStore);
    if (!is_exec_ptr(pReq) || !is_exec_ptr(pSet) || !is_exec_ptr(pStore)) {
        log_line("[wn-launcher] achievement: required UserStats slots not exec — abort");
        DeleteFileA(sentinelPath);
        return;
    }
    // CGameID is a non-trivial class → on the Win64/MSVC ABI it is passed BY HIDDEN
    // POINTER, exactly like IClientAppManager::LaunchApp above (which takes void*
    // pGameId and is called with &gameId, and works). Passing it by value made the
    // client deref the appId (220) as an address → AV read fault_addr=0xdc. Take a
    // pointer for the CGameID arg and pass &gameId at every call site below.
    // The 11157027 client added a trailing bool (handed to its stats job); false = the older
    // build's behaviour, and the older build ignores the extra argument.
    typedef bool        (WN_THISCALL *ReqFn)  (void*, void*, bool);
    typedef uint32_t    (WN_THISCALL *NumFn)  (void*, void*);
    typedef const char* (WN_THISCALL *NameFn) (void*, void*, uint32_t);
    typedef bool        (WN_THISCALL *GetFn)  (void*, void*, const char*, bool*);
    typedef bool        (WN_THISCALL *SetFn)  (void*, void*, const char*);
    typedef bool        (WN_THISCALL *StoreFn)(void*, void*);

    bool rq = ((ReqFn) pReq)(stats, &gameId, false);
    log_line("[wn-launcher] achievement: RequestCurrentStats(gameId=%llu) -> %d",
             (unsigned long long) gameId, rq ? 1 : 0);
    bool statsReady = false;
    int waited = 0;
    while (!statsReady && waited < 8000) {
        if (bGetCallback && freeLastCallback) {
            char cb[64];
            while (bGetCallback(pipe, cb)) {
                af::on_callback(cb);
                if (*(int*)(cb + 4) == kCbUserStatsReceived) statsReady = true;
                freeLastCallback(pipe);
            }
        }
        if (statsReady) break;
        Sleep(100);
        waited += 100;
    }
    log_line("[wn-launcher] achievement: UserStatsReceived %s after %dms",
             statsReady ? "received" : "NOT received (continuing anyway)", waited);

    std::vector<std::string> fire = wanted;
    if (fire.empty()) {
        // Production always writes explicit achievement API name(s) to the sentinel
        // (one per line). The old auto-pick enumerated via GetNumAchievements/
        // GetAchievementName/GetAchievement, but those client vtable slots are
        // unreliable on this build (reported a bogus count and AV-wrote into code
        // memory), and enumeration was only ever a test convenience — so skip it.
        // An empty sentinel fires nothing; name the achievement(s) to fire.
        log_line("[wn-launcher] achievement: sentinel empty — no API names to fire "
                 "(write one achievement API name per line); skipping");
        DeleteFileA(sentinelPath);
        return;
    }

    for (const std::string& nm : fire) {
        bool sr = ((SetFn) pSet)(stats, &gameId, nm.c_str());
        bool st = ((StoreFn) pStore)(stats, &gameId);
        log_line("[wn-launcher] FIRED achievement %s -> set=%d store=%d",
                 nm.c_str(), sr ? 1 : 0, st ? 1 : 0);
        // Feed the unified pop-up/record funnel (same sink natural unlocks use).
        emit_achievement_event(appId, nm.c_str(), "fire");
    }
    // Let UserAchievementStored/UserStatsStored propagate to the running game + server.
    for (int i = 0; i < 20; ++i) {
        if (bGetCallback && freeLastCallback) {
            char cb[64];
            while (bGetCallback(pipe, cb)) { af::on_callback(cb); freeLastCallback(pipe); }
        }
        Sleep(100);
    }
    DeleteFileA(sentinelPath);
    log_line("[wn-launcher] achievement: fire complete, sentinel removed");
}

// steam:// protocol launch: a launcher inside the container (EA Desktop's Play button on a Steam-owned
// game opens steam://run/<appid>) starts this agent with the URL instead of a spec. Returns the app id
// from steam://run/<id>, steam://rungameid/<id> or steam://launch/<id>, 0 when argv has no such URL.
static uint32_t steam_url_appid(int argc, char** argv) {
    static const char* verbs[] = { "rungameid/", "run/", "launch/" };
    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        if (!a || _strnicmp(a, "steam://", 8)) continue;
        for (const char* v : verbs) {
            size_t n = strlen(v);
            if (_strnicmp(a + 8, v, n)) continue;
            unsigned long long id = strtoull(a + 8 + n, NULL, 10);
            if (id && id <= 0xffffffffull) return (uint32_t) id;
        }
    }
    return 0;
}

// Valve's Windows steamclient64.dll only loads with Proton's lsteamclient redirect off. A shortcut
// launch gets PROTON_DISABLE_LSTEAMCLIENT from Bannerlator; a steam:// launch from inside the container
// does not, and Wine reads it at process start, so start a copy of this agent with it set.
static bool relaunch_with_lsteamclient_off(void) {
    if (GetEnvironmentVariableA("PROTON_DISABLE_LSTEAMCLIENT", NULL, 0)) return false;
    SetEnvironmentVariableA("PROTON_DISABLE_LSTEAMCLIENT", "1");
    wchar_t* cl = _wcsdup(GetCommandLineW());
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi;
    BOOL ok = cl && CreateProcessW(NULL, cl, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
    free(cl);
    if (!ok) return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

static int agent_main(int argc, char** argv) {
    setbuf(stderr, NULL);
    setbuf(stdout, NULL);
    const uint32_t urlAppId = steam_url_appid(argc, argv);
    if (urlAppId && relaunch_with_lsteamclient_off()) return 0;
    open_log();
    // Optional app event channel: pure no-op unless BL_AGENT_PORT is set + connects.
    ac::init_from_env(log_line);
    si::init_from_env(log_line);
    wn_launcher_set_exit_hook(ac::emit_shutdown);
    wn_launcher_set_log_sink(clean_shutdown_log_sink);
    log_line("[wn-launcher] Steam Launcher in-process Steam launcher starting (pid=%lu tid=%lu)",
             (unsigned long) GetCurrentProcessId(),
             (unsigned long) GetCurrentThreadId());

    const char* appIdStr = getenv("WN_STEAM_APPID");
    const char* user     = getenv("WN_STEAM_USERNAME");
    const char* token    = getenv("WN_STEAM_TOKEN");
    uint64_t    steamId  = env_u64("WN_STEAM_STEAMID");
    uint32_t    appId    = appIdStr ? (uint32_t) strtoul(appIdStr, NULL, 10) : 0;
    const char* gameExe  = NULL;
    static char gameExeBuf[1024];
    static char specAppBuf[64];
    // Per-shortcut spec: argv[1] may be a spec FILE (line1=exe path, line2=optional appId
    // override) so each game's shortcut is self-contained; falls back to env
    // WN_STEAM_GAMEEXE_FILE when no argv. A non-file argv[1] is treated as the exe path directly.
    // steam:// launch: the app comes from the URL and the game from Bannerlator's per-game spec
    // C:\<appid>.spec; its KEY=VALUE lines after the app id carry the per-game settings a shortcut launch
    // gets from Bannerlator's environment (launcher chain, language, arguments...).
    static char urlSpecPath[64];
    if (urlAppId) {
        snprintf(urlSpecPath, sizeof(urlSpecPath), "C:\\%u.spec", urlAppId);
        appId = urlAppId;
        log_line("[wn-launcher] steam:// launch for app %u, spec %s", urlAppId, urlSpecPath);
    }
    const char* specSrc = urlAppId ? urlSpecPath : (argc > 1) ? argv[1] : getenv("WN_STEAM_GAMEEXE_FILE");
    bool argIsSpecFile = false;
    if (specSrc) {
        FILE* gf = fopen(specSrc, "r");
        if (gf) {
            argIsSpecFile = true;
            if (fgets(gameExeBuf, sizeof(gameExeBuf), gf)) {
                size_t n = strlen(gameExeBuf);
                while (n && (gameExeBuf[n-1] == '\n' || gameExeBuf[n-1] == '\r')) gameExeBuf[--n] = 0;
                if (gameExeBuf[0]) gameExe = gameExeBuf;
            }
            if (fgets(specAppBuf, sizeof(specAppBuf), gf)) {
                uint32_t a = (uint32_t) strtoul(specAppBuf, NULL, 10);
                if (a) appId = a;   // per-game appId overrides the shared container env
            }
            if (urlAppId) {
                char line[4096];
                while (fgets(line, sizeof(line), gf)) {
                    size_t n = strlen(line);
                    while (n && (line[n-1] == '\n' || line[n-1] == '\r')) line[--n] = 0;
                    char* eq = strchr(line, '=');
                    if (!eq || eq == line) continue;
                    *eq = 0;
                    _putenv_s(line, eq + 1);
                    SetEnvironmentVariableA(line, eq + 1);
                    log_line("[wn-launcher] spec env %s", line);
                }
            }
            fclose(gf);
        }
    }
    if (!gameExe && argc > 1 && !argIsSpecFile && !urlAppId) gameExe = argv[1];

    log_line("[wn-launcher] env appId=%u steamId=%llu user=%s exe=%s",
             appId,
             (unsigned long long) steamId,
             user ? user : "(null)",
             gameExe ? gameExe : "(null)");
    ac::emit_started(appId);  // first event: effective appId (spec-file override applied)
    if (token && *token) {
        size_t tokenLen = strlen(token);
        log_line("[wn-launcher] token len=%zu prefix=%.*s suffix=%.*s",
                 tokenLen, tokenLen > 16 ? 16 : (int) tokenLen, token,
                 tokenLen > 12 ? 12 : (int) tokenLen,
                 tokenLen > 12 ? token + tokenLen - 12 : token);
        log_token_claims(token);
    } else {
        log_line("[wn-launcher] token missing");
    }
    if (urlAppId && (!token || !*token || !gameExe || !*gameExe)) {
        log_line("[wn-launcher] steam:// launch without %s - not starting",
                 (!token || !*token) ? "Steam sign-in in this session" : "a spec for the app");
        MessageBoxA(NULL, (!token || !*token)
                        ? "This game wants the real Steam. Start it with SteamLite."
                        : "This game has no Steam launch info here yet. Start it once with SteamLite.",
                    "SteamLite", MB_OK | MB_ICONWARNING);
        return 3;
    }
    bool loginOnly = (!gameExe || !*gameExe);  // gameExe may come from argv[1] OR WN_STEAM_GAMEEXE_FILE
    if (loginOnly) {
        log_line("[wn-launcher] M0 login-only mode (no argv[1] game exe) - will log in then exit");
    }

    const char* kSteamDir = "C:\\Program Files (x86)\\Steam";
    SetDllDirectoryA(kSteamDir);
    SetCurrentDirectoryA(kSteamDir);
    SetEnvironmentVariableA("SteamPath", kSteamDir);
    SetEnvironmentVariableA("SteamGameId", appIdStr ? appIdStr : "0");
    SetEnvironmentVariableA("SteamAppId",  appIdStr ? appIdStr : "0");
    SetEnvironmentVariableA("SteamUser",   user ? user : "");
    SetEnvironmentVariableA("Steam3Master", "127.0.0.1:27036");
    SetEnvironmentVariableA("SteamClientLaunch", "1");
    SetEnvironmentVariableA("SteamNoOverlayUIDrawing", "1");

    CreateDirectoryA("C:\\Program Files (x86)", NULL);
    CreateDirectoryA(kSteamDir, NULL);

    stage_steam_config();
    seed_cm_list_from_env();   // region seed for the client's CM cache (no-op without WN_STEAM_CMLIST)
    seed_active_process_registry(GetCurrentProcessId(), (uint32_t)(steamId & 0xFFFFFFFFu));
    stage_app_manifest(appId, gameExe);

    const char* preloadDlls[] = {
        "tier0_s64.dll",
        "vstdlib_s64.dll",
        "crashhandler64.dll",
        "steamservice.dll",
    };
    for (const char* dll : preloadDlls) {
        char path[MAX_PATH];
        snprintf(path, sizeof(path), "%s\\%s", kSteamDir, dll);
        HMODULE dm = LoadLibraryExA(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (dm) {
            log_line("[wn-launcher] preload %s: ok (%p)", dll, dm);
        } else {
            log_line("[wn-launcher] preload %s: FAIL GLE=%lu", dll, GetLastError());
        }
    }

    log_line("[wn-launcher] preloads done; installing unhandled-exception filter");
    LPTOP_LEVEL_EXCEPTION_FILTER prevFilter =
        SetUnhandledExceptionFilter(launcher_unhandled_filter);
    log_line("[wn-launcher] UEF installed (prev=%p)", prevFilter);
    dump_loaded_modules("pre-LoadLibrary");

    char steamclientPath[MAX_PATH];
    snprintf(steamclientPath, sizeof(steamclientPath),
             "%s\\steamclient64.dll", kSteamDir);

    struct LoadAttempt { DWORD flags; const char* desc; };
    const LoadAttempt attempts[] = {
        { LOAD_WITH_ALTERED_SEARCH_PATH, "LOAD_WITH_ALTERED_SEARCH_PATH" },
        { LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS,
          "DLL_LOAD_DIR|DEFAULT_DIRS" },
        { LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32,
          "DLL_LOAD_DIR|SYSTEM32" },
        { LOAD_IGNORE_CODE_AUTHZ_LEVEL | LOAD_WITH_ALTERED_SEARCH_PATH,
          "IGNORE_CODE_AUTHZ|ALTERED_SEARCH_PATH" },
    };

    const int kAttempts = (int)(sizeof(attempts) / sizeof(attempts[0]));
    HMODULE lsc = NULL;
    DWORD lastErr = 0;
    for (int i = 0; i < kAttempts && !lsc; i++) {
        lsc = LoadLibraryExA(steamclientPath, NULL, attempts[i].flags);
        if (lsc) {
            log_line("[wn-launcher] steamclient64.dll loaded at %p "
                     "(strategy %d/%d: %s)",
                     lsc, i + 1, kAttempts, attempts[i].desc);
            break;
        }
        lastErr = GetLastError();
        log_line("[wn-launcher] steamclient64.dll load fail strategy %d/%d (%s) "
                 "GLE=%lu",
                 i + 1, kAttempts, attempts[i].desc, lastErr);
        Sleep(50);
    }
    for (int round = 0; round < 3 && !lsc; round++) {
        log_line("[wn-launcher] steamclient64.dll cold-start retry "
                 "round %d/3 after 500ms", round + 1);
        Sleep(500);
        for (int i = 0; i < kAttempts && !lsc; i++) {
            lsc = LoadLibraryExA(steamclientPath, NULL, attempts[i].flags);
            if (!lsc) lastErr = GetLastError();
        }
        if (lsc) {
            log_line("[wn-launcher] steamclient64.dll loaded at %p "
                     "(retry round %d)", lsc, round + 1);
        }
    }
    if (!lsc) {
        lsc = LoadLibraryA(steamclientPath);
        if (lsc) {
            log_line("[wn-launcher] steamclient64.dll loaded at %p "
                     "(plain LoadLibraryA)", lsc);
        } else {
            lastErr = GetLastError();
        }
    }
    if (!lsc) {
        HMODULE probe = LoadLibraryExA(steamclientPath, NULL,
                                        LOAD_LIBRARY_AS_DATAFILE);
        if (probe) {
            log_line("[wn-launcher] diag: DATAFILE load OK — file is "
                     "well-formed; failure is in DllMain/runtime init");
        } else {
            log_line("[wn-launcher] diag: DATAFILE load also FAILED, GLE=%lu",
                     GetLastError());
        }
        log_line("[wn-launcher] LoadLibrary(%s) FAILED after all strategies, "
                 "last GLE=%lu", steamclientPath, lastErr);
        ac::set_shutdown_reason("steamclient-load-failed");
        return 2;
    }

    CreateInterfaceFn createInterface =
        (CreateInterfaceFn) GetProcAddress(lsc, "CreateInterface");
    Steam_CreateGlobalUser_fn createGlobalUser =
        (Steam_CreateGlobalUser_fn) GetProcAddress(lsc, "Steam_CreateGlobalUser");
    Steam_BLoggedOn_fn bLoggedOn =
        (Steam_BLoggedOn_fn) GetProcAddress(lsc, "Steam_BLoggedOn");
    Steam_BGetCallback_fn bGetCallback =
        (Steam_BGetCallback_fn) GetProcAddress(lsc, "Steam_BGetCallback");
    Steam_FreeLastCallback_fn freeLastCallback =
        (Steam_FreeLastCallback_fn) GetProcAddress(lsc, "Steam_FreeLastCallback");
    Breakpad_SteamSetAppID_fn breakpadSetAppId =
        (Breakpad_SteamSetAppID_fn) GetProcAddress(lsc, "Breakpad_SteamSetAppID");

    log_line("[wn-launcher] exports CreateInterface=%p CreateGlobalUser=%p "
             "BLoggedOn=%p BGetCallback=%p FreeLastCallback=%p Breakpad=%p",
             (void*) createInterface, (void*) createGlobalUser, (void*) bLoggedOn,
             (void*) bGetCallback, (void*) freeLastCallback, (void*) breakpadSetAppId);

    if (!createInterface || !createGlobalUser) {
        log_line("[wn-launcher] required steamclient exports missing");
        ac::set_shutdown_reason("steamclient-exports-missing");
        return 3;
    }

    if (breakpadSetAppId && appId != 0) {
        breakpadSetAppId(appId);
        log_line("[wn-launcher] Breakpad_SteamSetAppID(%u)", appId);
    }

    int retCode = 0;
    void* engine = createInterface("CLIENTENGINE_INTERFACE_VERSION005", &retCode);
    log_line("[wn-launcher] CreateInterface(CLIENTENGINE_INTERFACE_VERSION005) -> %p rc=%d",
             engine, retCode);
    if (!engine) {
        engine = createInterface("CLIENTENGINE_INTERFACE_VERSION004", &retCode);
        log_line("[wn-launcher] CreateInterface(CLIENTENGINE_INTERFACE_VERSION004) -> %p rc=%d",
                 engine, retCode);
    }
    if (!engine) {
        log_line("[wn-launcher] failed to acquire IClientEngine");
        ac::set_shutdown_reason("no-iclientengine");
        return 4;
    }

    int pipe = 0;
    int hUser = createGlobalUser(&pipe);
    log_line("[wn-launcher] Steam_CreateGlobalUser -> pipe=%d user=%d",
             pipe, hUser);
    if (pipe == 0 || hUser == 0) {
        log_line("[wn-launcher] invalid pipe/user from Steam_CreateGlobalUser");
        ac::set_shutdown_reason("invalid-pipe-user");
        return 5;
    }

    start_browser();

    // WN_STEAM_OFFLINE=1: Steam's offline mode, with what the client has kept from an earlier start of this game.
    const char* offlineEnv = getenv("WN_STEAM_OFFLINE");
    const bool offline = offlineEnv && *offlineEnv == '1';
    int offlineRc = 0;  // 1 = signed in offline
    uint64_t effectiveSid = steamId;  // SteamID actually used for LogOn (masked in events)
    if (user && *user && token && *token && steamId != 0) {
        void** engine_vt = *(void***) engine;
        typedef void* (WN_THISCALL *GetIClientUserFn)(void* self, int hUser, int hPipe, const char*);
        GetIClientUserFn getIClientUser = (GetIClientUserFn)
            engine_vt[kVtEngine_GetIClientUser / 8];
        void* iuser = getIClientUser(engine, hUser, pipe, "CLIENTUSER_INTERFACE_VERSION001");
        log_line("[wn-launcher] IClientEngine.GetIClientUser -> %p", iuser);
        // The client keeps this between starts, so it is also switched back.
        typedef void* (WN_THISCALL *GetIClientUtilsFn)(void* self, int hPipe);
        void* iutils = ((GetIClientUtilsFn) engine_vt[kVtEngine_GetIClientUtils / 8])(engine, pipe);
        if (iutils) {
            void** ut = *(void***) iutils;
            if (is_exec_ptr(ut[kVtUtils_SetOfflineMode / 8]) && is_exec_ptr(ut[kVtUtils_GetOfflineMode / 8])) {
                typedef void (WN_THISCALL *SetOfflineFn)(void* self, bool on);
                typedef bool (WN_THISCALL *GetOfflineFn)(void* self);
                bool was = ((GetOfflineFn) ut[kVtUtils_GetOfflineMode / 8])(iutils);
                if (was != offline) ((SetOfflineFn) ut[kVtUtils_SetOfflineMode / 8])(iutils, offline);
                if (was || offline) log_line("[wn-launcher] offline mode: %d -> %d", was ? 1 : 0, offline ? 1 : 0);
            }
        }
        if (iuser) {
            void** iuser_vt = *(void***) iuser;
            if (is_exec_ptr(iuser_vt[kVtUser_BHasCachedCreds / 8])) {
                typedef bool (WN_THISCALL *HasCachedCredsFn)(void* self, const char*);
                HasCachedCredsFn hasCachedCreds = (HasCachedCredsFn)
                    iuser_vt[kVtUser_BHasCachedCreds / 8];
                bool cached = hasCachedCreds(iuser, user);
                log_line("[wn-launcher] BHasCachedCredentials(%s) -> %d", user, cached ? 1 : 0);
            }
            if (is_exec_ptr(iuser_vt[kVtUser_SetLoginToken / 8])) {
                typedef int (WN_THISCALL *SetLoginTokenFn)(void* self, const char* token,
                                               const char* account);
                SetLoginTokenFn setLoginToken = (SetLoginTokenFn)
                    iuser_vt[kVtUser_SetLoginToken / 8];
                int tokRc = setLoginToken(iuser, token, user);
                log_line("[wn-launcher] SetLoginToken(tokenLen=%d, account=%s) -> %d",
                         (int) strlen(token), user, tokRc);

                typedef void* (WN_THISCALL *GetSteamIDFn)(void* self, void* outBuf);
                GetSteamIDFn getSteamID = (GetSteamIDFn)
                    iuser_vt[kVtUser_GetSteamID / 8];
                uint64_t outSid = 0;
                void* sidRet = getSteamID(iuser, &outSid);
                uint64_t logonSid = outSid;
                if (logonSid == 0 && sidRet) logonSid = *(uint64_t*) sidRet;
                if (logonSid == 0) {
                    logonSid = steamId;  // fall back to the env-supplied SteamID
                    log_line("[wn-launcher] GetSteamID returned 0 — falling back "
                             "to env steamId=%llu", (unsigned long long) steamId);
                } else {
                    log_line("[wn-launcher] GetSteamID -> %llu (env steamId=%llu)",
                             (unsigned long long) logonSid,
                             (unsigned long long) steamId);
                }

                effectiveSid = logonSid;
                if (offline) {
                    typedef int (WN_THISCALL *CanOfflineFn)(void* self);
                    typedef int (WN_THISCALL *LogOnOfflineFn)(void* self, bool);
                    // Another client build may have other methods at these slots.
                    const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*) ((const char*) lsc + ((const IMAGE_DOS_HEADER*) lsc)->e_lfanew);
                    const bool known = nt->FileHeader.TimeDateStamp == kOfflineClientStamp;
                    if (!known) log_line("[wn-launcher] offline: unknown client build %lx", (unsigned long) nt->FileHeader.TimeDateStamp);
                    if (known && is_exec_ptr(iuser_vt[kVtUser_CanLogonOffline / 8]) && is_exec_ptr(iuser_vt[kVtUser_LogOnOffline / 8])) {
                        int can = ((CanOfflineFn) iuser_vt[kVtUser_CanLogonOffline / 8])(iuser);
                        log_line("[wn-launcher] CanLogonOffline -> EResult=%d", can);
                        offlineRc = ((LogOnOfflineFn) iuser_vt[kVtUser_LogOnOffline / 8])(iuser, true);
                        log_line("[wn-launcher] LogOnOffline -> EResult=%d", offlineRc);
                        if (offlineRc == 1 && can != 1) log_line("[wn-launcher] offline although the client said %d", can);
                    }
                } else {
                typedef int (WN_THISCALL *LogOnFn)(void* self, uint64_t steamID);
                LogOnFn logOn = (LogOnFn) iuser_vt[kVtUser_LogOn / 8];
                int logonRc = logOn(iuser, logonSid);
                log_line("[wn-launcher] LogOn(%llu) -> EResult=%d "
                         "(1=OK 5=InvalidPassword 15=AccessDenied 16=Timeout 84=RateLimit)",
                         (unsigned long long) logonSid, logonRc);
                if (logonRc == 15) {
                    log_line("[wn-launcher] WARNING: LogOn returned AccessDenied "
                             "synchronously — credentials rejected pre-network");
                }
                }
            }
        }
    } else {
        log_line("[wn-launcher] no creds — skipping refresh-token logon "
                 "(game may run in offline / no-auth mode)");
    }

    bool loggedOn = false;
    bool cleanShutdownArmed = false;
    bool sawConnected = false, sawConnFail = false;
    int  connFailEResult = 0;
    int  polls = 0;
    if (offline) {
        if (offlineRc != 1) {
            log_line("[wn-launcher] no offline sign-in kept (EResult=%d) - not starting", offlineRc);
            ac::emit_login_failed(offlineRc, "OfflineNotReady");
            ac::set_shutdown_reason("offline-not-ready");
            return 8;
        }
        // The client reads its library now; nothing comes from Steam's servers.
        char cb[64];
        bool on = false;
        for (int i = 0; i < 30; ++i) {
            if (bGetCallback && freeLastCallback) while (bGetCallback(pipe, cb)) { log_line("[wn-launcher] offline callback id=%d", *(int*)(cb + 4)); freeLastCallback(pipe); }
            if (bLoggedOn && bLoggedOn(pipe, hUser)) on = true;
            Sleep(100);
        }
        log_line("[wn-launcher] offline: ready, Steam_BLoggedOn=%d", on ? 1 : 0);
        loggedOn = true;
        ac::emit_logged_in(effectiveSid);
        wn_launcher_arm_clean_shutdown(lsc, pipe, hUser, "C:\\wn-launcher.log");
        cleanShutdownArmed = true;
    } else if (bLoggedOn) {
        const int kMaxPolls = 600;  // 600 * 100ms = 60s
        char cbBuf[64] = {0};
        for (; polls < kMaxPolls; ++polls) {
            if (bGetCallback && freeLastCallback) {
                while (bGetCallback(pipe, cbBuf)) {
                    af::on_callback(cbBuf);   // counts the CM's post-logon presence stream (relay not armed yet)
                    int cbId = *(int*)(cbBuf + 4);
                    void* param = *(void**)(cbBuf + 8);
                    if (cbId == 101) {
                        sawConnected = true;
                        log_line("[wn-launcher] callback 101 SteamServersConnected");
                    } else if (cbId == 102) {
                        sawConnFail = true;
                        int er = param ? *(int*)param : -1;
                        connFailEResult = er;
                        log_line("[wn-launcher] callback 102 SteamServerConnectFailure "
                                 "EResult=%d (3=NoConnection 5=InvalidPassword "
                                 "15=AccessDenied 16=Timeout 84=RateLimit)", er);
                    } else if (cbId == 103) {
                        int er = param ? *(int*)param : -1;
                        log_line("[wn-launcher] callback 103 SteamServersDisconnected "
                                 "EResult=%d", er);
                    } else {
                        log_line("[wn-launcher] callback id=%d drained", cbId);
                    }
                    freeLastCallback(pipe);
                }
            }
            if (bLoggedOn(pipe, hUser)) {
                loggedOn = true;
                log_line("[wn-launcher] Steam_BLoggedOn=true after %dx100ms",
                         polls + 1);
                ac::emit_logged_in(effectiveSid);
                wn_launcher_arm_clean_shutdown(lsc, pipe, hUser, "C:\\wn-launcher.log");
                cleanShutdownArmed = true;
                // Friends/chat relay for the app (its own session is paused while we hold the
                // account). No-op unless BL_AGENT_FRIENDS=1 and the channel is up. Only the M1
                // resident client (no game) starts it here: for a game launch it is DEFERRED until
                // the game process is running (see the watch block) — creating the public
                // ISteamClient/ISteamFriends adapters before LaunchApp made the Steam-spawned game
                // crash at startup (agent p3, Brawlhalla: c0000005 in kernel32 right after spawn).
                if (loginOnly) {
                    af::init(createInterface, hUser, pipe, log_line, "M1 resident");
                } else {
                    log_line("[wn-launcher] friends: relay deferred until the game is running "
                             "(no public ISteamClient before LaunchApp)");
                }
                break;
            }
            if (sawConnFail && (connFailEResult == 5 ||
                                connFailEResult == 15 ||
                                connFailEResult == 84)) {
                log_line("[wn-launcher] hard auth failure (EResult=%d) — "
                         "skipping remaining logon wait", connFailEResult);
                break;
            }
            Sleep(100);
        }
    }
    if (!loggedOn) {
        log_line("[wn-launcher] WARNING: Steam_BLoggedOn not true after %dx100ms "
                 "(sawConnected=%d sawConnFail=%d) — proceeding with game launch "
                 "anyway (game may end up in offline mode)",
                 polls, sawConnected ? 1 : 0, sawConnFail ? 1 : 0);
        // One login_failed for both the hard-auth early exit and the plain timeout.
        int er = sawConnFail ? connFailEResult : 0;
        const char* why = !bLoggedOn ? "Steam_BLoggedOn export missing"
                        : er == 5    ? "InvalidPassword"
                        : er == 15   ? "AccessDenied"
                        : er == 84   ? "RateLimitExceeded"
                        : er == 16   ? "Timeout"
                        : er == 3    ? "NoConnection"
                        : er != 0    ? "SteamServerConnectFailure"
                                     : "timeout";
        ac::emit_login_failed(er, why);
    }

    if (loginOnly) {
        // M1: decoupled resident client. Do NOT launch a game and do NOT exit after
        // login — park here, keeping the Steam pipe/user alive and callbacks pumped,
        // so a separately-launched game can attach to this live session. Exits on a
        // C:\\wn-launcher.stop sentinel (clean teardown) or when the process is killed.
        log_line("[wn-launcher] M1: login done (loggedOn=%d) - PARKING as resident client (pipe=%d user=%d)",
                 loggedOn ? 1 : 0, pipe, hUser);
        int tick = 0;
        char cbBuf[64] = {0};
        bool acSessionUp = loggedOn;
        while (true) {
            if (bGetCallback && freeLastCallback) {
                while (bGetCallback(pipe, cbBuf)) { af::on_callback(cbBuf); freeLastCallback(pipe); }
            }
            af::tick();
            si::tick();
            if ((tick % 20) == 0) {
                bool on = bLoggedOn ? bLoggedOn(pipe, hUser) : false;
                log_line("[wn-launcher] M1: resident tick=%d BLoggedOn=%d", tick, on ? 1 : 0);
                if (acSessionUp && !on) { acSessionUp = false; ac::emit_session_lost(); }
            }
            // App-requested logoff over the agent channel: same exit as the stop sentinel,
            // plus the clean logoff teardown (only reachable when the channel is up).
            if (ac::logoff_requested()) {
                log_line("[wn-launcher] M1: app logoff request - leaving resident loop");
                ac::set_shutdown_reason("app-logoff");
                if (cleanShutdownArmed) {
                    wn_launcher_clean_shutdown_now("app-logoff");
                    wn_launcher_wait_clean_shutdown(12000);
                }
                break;
            }
            // Sentinel-triggered achievement fire (reuses this live session — no re-login).
            // No-op unless C:\wn-fire-achievement.txt appears; deletes it when handled.
            if (GetFileAttributesA("C:\\wn-fire-achievement.txt") != INVALID_FILE_ATTRIBUTES) {
                log_line("[wn-launcher] M1: achievement sentinel detected");
                wn_fire_achievements(engine, hUser, pipe, appId,
                                     "C:\\wn-fire-achievement.txt",
                                     bGetCallback, freeLastCallback);
            }
            if (GetFileAttributesA("C:\\wn-launcher.stop") != INVALID_FILE_ATTRIBUTES) {
                log_line("[wn-launcher] M1: stop sentinel found - leaving resident loop");
                ac::set_shutdown_reason("resident-stop");
                break;
            }
            Sleep(500);
            ++tick;
        }
        log_line("[wn-launcher] M1: resident client exiting");
        return loggedOn ? 0 : 6;
    }
    ac::set_shutdown_reason("exit");

    // Ownership/license sync — MUST run before RequestAppInfoUpdate. Without an
    // established account subscription the CM DENIES the PICS app-access tokens, so the
    // appinfo update never completes and strict version-check games read build 0. This
    // is a no-op for VAC games that already own+subscribe cleanly (BIsSubscribedApp
    // returns true immediately).
    if (loggedOn && !offline && engine && appId != 0) {
        wn_ownership_sync(engine, hUser, pipe, appId, bGetCallback, freeLastCallback);
    }

    // GameHub parity: when the app-info was already fetched app-side (via our own CM
    // client, which CAN get the PICS access tokens) and seeded into the prefix appcache,
    // an in-Wine RequestAppInfoUpdate is not just redundant — it fails (tokens DENIED for
    // a steam.exe-replacement agent) and that failed refresh POISONS the seeded build id,
    // so GetAppBuildId reverts to 0 and strict-version games show "INCORRECT VERSION".
    // GameHub's own launch config sets skipAppInfoRefresh=true for exactly this reason.
    // WN_STEAM_SKIP_APPINFO=1 makes us trust the seeded appcache and skip the refresh.
    const char* skipAiEnv = getenv("WN_STEAM_SKIP_APPINFO");
    bool skipAppInfo = offline || (skipAiEnv && (*skipAiEnv == '1' || *skipAiEnv == 't' || *skipAiEnv == 'T'));
    if (skipAppInfo) {
        log_line("[wn-launcher] WN_STEAM_SKIP_APPINFO set — trusting seeded appcache, "
                 "NOT calling in-Wine RequestAppInfoUpdate (GameHub skipAppInfoRefresh parity)");
    }
    // Agent-channel appinfo summary: -1 = RequestAppInfoUpdate wait not run, 0 = timed
    // out, 1 = AppInfoUpdateComplete received; state text resolved after install-state.
    int acAppInfoWait = -1;
    const char* acAppInfoState = "skipped";
    if (!skipAppInfo && loggedOn && engine && appId != 0) {
        void** engine_vt = *(void***) engine;
        typedef void* (WN_THISCALL *GetIClientAppsFn)(void* self, int hUser, int hPipe);
        GetIClientAppsFn getApps = (GetIClientAppsFn)
            engine_vt[kVtEngine_GetIClientApps / 8];
        void* iApps = getApps(engine, hUser, pipe);
        log_line("[wn-launcher] IClientEngine.GetIClientApps -> %p", iApps);
        if (iApps) {
            void** apps_vt = *(void***) iApps;
            void* reqP = apps_vt[kVtApps_RequestAppInfoUpdate / 8];
            if (!is_exec_ptr(reqP)) {
                log_line("[wn-launcher] RequestAppInfoUpdate slot not executable — "
                         "skipping appinfo refresh");
            } else {
                typedef bool (WN_THISCALL *RequestAppInfoUpdateFn)(void* self,
                                                       uint32_t* appIds, int count);
                RequestAppInfoUpdateFn reqInfo = (RequestAppInfoUpdateFn) reqP;
                uint32_t appIds[1] = { appId };
                bool reqRc = reqInfo(iApps, appIds, 1);
                log_line("[wn-launcher] RequestAppInfoUpdate(appId=%u) -> %d",
                         appId, reqRc ? 1 : 0);
                // Wait for AppInfoUpdateComplete_t (1003). With ownership established
                // above the CM now grants the PICS access tokens, so this should
                // actually complete (previously it timed out because tokens were DENIED
                // -> build id stayed 0 -> "INCORRECT VERSION"). Tunable via
                // WN_STEAM_APPINFO_WAIT_MS (default 30s); still early-exits on 1003 and
                // the dispatch below retries on MissingConfig.
                const char* aiEnv = getenv("WN_STEAM_APPINFO_WAIT_MS");
                int aiMaxMs = (aiEnv && *aiEnv) ? atoi(aiEnv) : 30000;
                if (aiMaxMs < 0) aiMaxMs = 0;
                bool appInfoDone = false;
                int  waited = 0;
                while (!appInfoDone && waited < aiMaxMs) {
                    if (bGetCallback && freeLastCallback) {
                        char cb[64];
                        while (bGetCallback(pipe, cb)) {
                            af::on_callback(cb);
                            if (*(int*)(cb + 4) == 1003) appInfoDone = true;
                            freeLastCallback(pipe);
                        }
                    }
                    if (!appInfoDone) { Sleep(100); waited += 100; }
                }
                log_line("[wn-launcher] AppInfoUpdateComplete_t %s after %dms",
                         appInfoDone ? "received" : "NOT received", waited);
                acAppInfoWait = appInfoDone ? 1 : 0;
            }
        }
    }

    if (loggedOn && engine && appId != 0) {
        void** engine_vt = *(void***) engine;
        typedef void* (WN_THISCALL *GetIfaceFn)(void* self, int hUser, int hPipe);
        void* appMgr = ((GetIfaceFn) engine_vt[kVtEngine_GetIClientAppManager / 8])
                           (engine, hUser, pipe);
        log_line("[wn-launcher] readiness: IClientAppManager=%p", appMgr);

        if (appMgr) {
            void** am_vt = *(void***) appMgr;
            void* refreshP = am_vt[kVtAppMgr_RefreshAppInfo / 8];
            void* stateP   = am_vt[kVtAppMgr_GetAppInstallState / 8];
            if (!skipAppInfo && is_exec_ptr(refreshP)) {
                typedef void (WN_THISCALL *RefreshAppInfoFn)(void* self);
                ((RefreshAppInfoFn) refreshP)(appMgr);
                log_line("[wn-launcher] RefreshAppInfo() called");
            } else if (skipAppInfo) {
                log_line("[wn-launcher] RefreshAppInfo() skipped (WN_STEAM_SKIP_APPINFO — "
                         "trusting seeded appcache)");
            }
            if (is_exec_ptr(stateP)) {
                typedef int (WN_THISCALL *GetAppInstallStateFn)(void* self, uint32_t app);
                GetAppInstallStateFn getInstallState = (GetAppInstallStateFn) stateP;
                // 2s — stage_app_manifest already wrote StateFlags=4, so this
                // usually returns FullyInstalled at once; loop absorbs a slow re-parse.
                int st = 0;
                for (int i = 0; i < 20; ++i) {
                    st = getInstallState(appMgr, appId);
                    if (st & 4) break;
                    if (bGetCallback && freeLastCallback) {
                        char cb[64];
                        while (bGetCallback(pipe, cb)) { af::on_callback(cb); freeLastCallback(pipe); }
                    }
                    Sleep(100);
                }
                log_line("[wn-launcher] GetAppInstallState(appId=%u) = 0x%x (%s)",
                         appId, st,
                         (st & 4) ? "FullyInstalled"
                                  : "NOT installed — LaunchApp may no-op");
                acAppInfoState = (st & 4) ? "installed"
                               : (acAppInfoWait == 0) ? "timeout" : "not_installed";
            }
        }
    }
    ac::emit_appinfo(acAppInfoState);

    scan_and_install_redists(gameExe);

    bool svcRunning = start_steam_client_service();
    log_line("[wn-launcher] steamservice running: %d", svcRunning ? 1 : 0);

    const char* exeName = strrchr(gameExe, '\\');
    exeName = exeName ? exeName + 1 : gameExe;

    // Teardown stops the game before logoff — that exit emits games-played([]),
    // which reaps the session and prevents AlreadyRunning next launch (logoff
    // alone doesn't clear it).
    wn_launcher_set_game_exe(exeName);

    // Pull cloud saves + set the teardown cloud context now, so the exit upload
    // has a baseline to diff.
    if (loggedOn && !offline && engine && appId != 0) {
        wn_launcher_set_cloud_context(engine, hUser, pipe, appId);
        wn_launcher_cloud_sync(engine, hUser, pipe, appId, 1, 0, 15000);
    }

    bool launchedViaApp = false;
    bool launchedViaFallback = false;
    // Steam Input (agent p7): with the per-game toggle on, configure the client's controller layer for
    // this app BEFORE LaunchApp so the game's steam_api sees an active layout from its first
    // ISteamInput::Init. Inert without WN_STEAM_INPUT=1; never blocks the launch.
    if (loggedOn && engine && appId != 0 && si::enabled()) {
        si::activate(engine, hUser, pipe, appId);
    }

    // True once any LaunchApp attempt was ACCEPTED by the client (EAppUpdateError=0/committed).
    // When accepted, Steam owns the launch and it will be VAC-secure; a CreateProcess fallback then
    // starts an INSECURE duplicate that overrides it ("insecure mode"). So an accepted launch must
    // NOT fall back — it's what let TF2 stay secure (its watch matched the agent's own steam.exe, so
    // the fallback never fired). We only CreateProcess when the client REFUSED the launch.
    bool launchAppAccepted = false;
    const char* launchFailureReason = "LaunchApp path unavailable";
    int acLastAppError = -1;  // last polled EAppUpdateError (agent-channel launch_refused)

    // User override: skip LaunchApp (it would spawn the app's configured entry, not the chosen exe) and CreateProcess the selected exe directly; the Steam session is already up.
    const char* directExeEnv = getenv("WN_STEAM_DIRECT_EXE");
    const bool directExe = directExeEnv && directExeEnv[0] != '\0';

    // Secure-launch policy from the app (agent p3b): WN_STEAM_VAC=0 means the title never needs a
    // Steam-owned (VAC-secure) launch, so an accepted-but-never-spawned LaunchApp falls back to a
    // direct start after ~15s instead of sitting on a black screen for the ~60s secure window.
    // Absent or anything else (=1) keeps the full secure window — a wrong "0" on a VAC title would
    // cost the secure launch, so the app only sends 0 for titles its app-info marks as non-VAC.
    load_launch_chain();
    if (!g_launchChain.empty()) {
        log_line("[wn-launcher] launcher chain configured: %zu exe name(s) (WN_STEAM_LAUNCH_CHAIN)", g_launchChain.size());
        ea_drop_stale_licences();
    }
    const char* vacEnv = getenv("WN_STEAM_VAC");
    const bool vacRequired = !(vacEnv && vacEnv[0] == '0' && vacEnv[1] == '\0');
    log_line("[wn-launcher] secure-launch policy: WN_STEAM_VAC=%s -> %s",
             vacEnv ? vacEnv : "(unset)",
             vacRequired ? "secure window (~60s) before any direct start"
                         : "no secure launch needed; direct start after ~15s");

    if (directExe) {
        log_line("[wn-launcher] WN_STEAM_DIRECT_EXE set — user-selected exe \"%s\"; "
                 "skipping Steam LaunchApp, launching directly via CreateProcess",
                 exeName);
        launchFailureReason = "direct-exe mode (LaunchApp skipped by override)";
    } else if (engine && appId != 0) {
        void** engine_vt = *(void***) engine;
        typedef void* (WN_THISCALL *GetIClientAppManagerFn)(void* self, int hUser, int hPipe);
        GetIClientAppManagerFn getAppMgr = (GetIClientAppManagerFn)
            engine_vt[kVtEngine_GetIClientAppManager / 8];
        void* appMgr = getAppMgr(engine, hUser, pipe);
        log_line("[wn-launcher] IClientEngine.GetIClientAppManager -> %p", appMgr);
        if (appMgr) {
            void** appMgr_vt = *(void***) appMgr;
            typedef uint64_t (WN_THISCALL *LaunchAppFn)(void* self, void* pGameId,
                                            uint32_t uLaunchOption,
                                            uint32_t eLaunchSource,
                                            const char* pszUserArgs);
            LaunchAppFn launchApp = (LaunchAppFn)
                appMgr_vt[kVtAppMgr_LaunchApp / 8];
            uint64_t gameId = (uint64_t)(appId & 0xFFFFFFu);

            // RefreshAppInfo() slot — re-primes appinfo between MissingConfig retries.
            void* refreshAppInfoP = appMgr_vt[kVtAppMgr_RefreshAppInfo / 8];

            // Cold launch may see 1-2 fast MissingConfig(9) retries; 5 stays inside
            // the 35s watchdog.
            const int kMaxLaunchAttempts = 5;
            if (*user_args())
                log_line("[wn-launcher] launch arguments from the shortcut: %zu chars (WN_STEAM_USER_ARGS)",
                         strlen(user_args()));
            for (int attempt = 1; attempt <= kMaxLaunchAttempts && !launchedViaApp; ++attempt) {
                uint64_t apiCall = launchApp(appMgr, &gameId, 0, 300, user_args());
                log_line("[wn-launcher] IClientAppManager.LaunchApp(appId=%u) "
                         "attempt=%d/%d -> HSteamAPICall=0x%llx", appId,
                         attempt, kMaxLaunchAttempts,
                         (unsigned long long) apiCall);

            int eAppError = -1;  // -1 = not polled / unknown
            if (apiCall != 0) {
                typedef void* (WN_THISCALL *GetIClientUtilsFn)(void* self, int hPipe);
                GetIClientUtilsFn getUtils = (GetIClientUtilsFn)
                    engine_vt[kVtEngine_GetIClientUtils / 8];
                void* utils = getUtils(engine, pipe);
                log_line("[wn-launcher] IClientEngine.GetIClientUtils -> %p", utils);
                if (utils) {
                    void** utils_vt = *(void***) utils;
                    void* isCompletedP = utils_vt[kVtUtils_IsAPICallCompleted / 8];
                    void* getResultP   = utils_vt[kVtUtils_GetAPICallResult / 8];
                    void* getReasonP   = utils_vt[kVtUtils_GetAPICallFailureReason / 8];
                    log_line("[wn-launcher] utils vt IsAPICallCompleted=%p "
                             "GetAPICallFailureReason=%p GetAPICallResult=%p",
                             isCompletedP, getReasonP, getResultP);
                    if (is_exec_ptr(isCompletedP) && is_exec_ptr(getResultP)) {
                        typedef bool (WN_THISCALL *IsAPICallCompletedFn)(void* self,
                                                       uint64_t apiCall, bool* pbFailed);
                        typedef int  (WN_THISCALL *GetFailureReasonFn)(void* self,
                                                       uint64_t apiCall);
                        typedef bool (WN_THISCALL *GetAPICallResultFn)(void* self,
                                                       uint64_t apiCall, void* pCb,
                                                       int cubCb, int iCbExpected,
                                                       bool* pbFailed);
                        IsAPICallCompletedFn isCompleted = (IsAPICallCompletedFn) isCompletedP;
                        GetFailureReasonFn   getReason   = (GetFailureReasonFn) getReasonP;
                        GetAPICallResultFn   getResult   = (GetAPICallResultFn) getResultP;

                        const int kPollMaxMs = 10000;
                        int  waited = 0;
                        bool failed = false;
                        bool completed = false;
                        while (waited < kPollMaxMs) {
                            failed = false;
                            completed = isCompleted(utils, apiCall, &failed);
                            if (completed) break;
                            if (bGetCallback && freeLastCallback) {
                                char cb[64];
                                while (bGetCallback(pipe, cb)) { af::on_callback(cb); freeLastCallback(pipe); }
                            }
                            Sleep(100);
                            waited += 100;
                        }
                        if (!completed) {
                            log_line("[wn-launcher] LaunchApp poll: TIMED OUT "
                                     "after %dms — job still pending", waited);
                        } else if (failed) {
                            int reason = is_exec_ptr(getReasonP) ? getReason(utils, apiCall) : -99;
                            log_line("[wn-launcher] LaunchApp poll: API CALL FAILED "
                                     "after %dms, reason=%d "
                                     "(-1=NoFailure 0=SteamGone 1=NetworkFailure "
                                     "2=InvalidHandle 3=MismatchedCallback)",
                                     waited, reason);
                        } else {
                            unsigned char buf[kLaunchAppResultSize];
                            memset(buf, 0, sizeof(buf));
                            bool resFailed = false;
                            bool got = getResult(utils, apiCall, buf,
                                                  kLaunchAppResultSize,
                                                  kLaunchAppResultCallbackId,
                                                  &resFailed);
                            eAppError = *(int*)(buf + kLaunchResultErrorOffset);
                            acLastAppError = eAppError;
                            log_line("[wn-launcher] LaunchApp poll: COMPLETED in %dms "
                                     "got=%d resFailed=%d EAppUpdateError=%d "
                                     "(0=NoError 1=Unspecified 2=Paused 3=Cancelled "
                                     "4=Suspended 5=NoSubscription 6=NoConnection "
                                     "7=Timeout 8=MissingKey 9=MissingConfig "
                                     "0xE=AppLocked 0xF=OtherSessionPlaying "
                                     "0x10=AlreadyRunning 0x21=33 0x23=35 0x2D=45)",
                                     waited, got ? 1 : 0, resFailed ? 1 : 0, eAppError);
                            char hex[3 * 32 + 1];
                            int hp = 0;
                            for (int i = 0; i < 32; ++i) {
                                hp += snprintf(hex + hp, sizeof(hex) - hp, "%02x ", buf[i]);
                            }
                            log_line("[wn-launcher] LaunchApp result hex+0..32: %s", hex);
                        }
                    } else {
                        log_line("[wn-launcher] LaunchApp poll: IClientUtils vtable "
                                 "slots not executable — skipping poll");
                    }
                }
            }

            if (apiCall == 0) {
                if (attempt < kMaxLaunchAttempts) {
                    log_line("[wn-launcher] LaunchApp attempt %d/%d: \"%s\" never "
                             "appeared — null call handle, retrying LaunchApp",
                             attempt, kMaxLaunchAttempts, exeName);
                    Sleep(500);
                } else {
                    log_line("[wn-launcher] LaunchApp returned a null call handle "
                             "after %d attempts", kMaxLaunchAttempts);
                    launchFailureReason = "LaunchApp returned a null call handle";
                }
                continue;
            }

            if (eAppError == 9 /* MissingConfig */) {
                // appinfo not landed — re-prime, settle, retry fast (nothing launched).
                // "never appeared … retrying" wording disarms the Android watchdog.
                if (!skipAppInfo && is_exec_ptr(refreshAppInfoP)) {
                    typedef void (WN_THISCALL *RefreshAppInfoFn)(void* self);
                    ((RefreshAppInfoFn) refreshAppInfoP)(appMgr);
                }
                log_line("[wn-launcher] LaunchApp attempt %d/%d: \"%s\" never "
                         "appeared — MissingConfig (appinfo not ready); refreshed "
                         "appinfo, retrying LaunchApp", attempt,
                         kMaxLaunchAttempts, exeName);
                for (int w = 0; w < 30; ++w) {  // ~3s of callback pumping
                    if (bGetCallback && freeLastCallback) {
                        char cb[64];
                        while (bGetCallback(pipe, cb)) { af::on_callback(cb); freeLastCallback(pipe); }
                    }
                    Sleep(100);
                }
            } else if (eAppError > 0 /* a real error, e.g. AlreadyRunning(0x10) */) {
                // Not retryable in-process (AlreadyRunning = prior session's
                // games-played still live server-side) — go straight to fallback.
                log_line("[wn-launcher] LaunchApp attempt %d/%d: \"%s\" never "
                         "appeared — EAppUpdateError=%d%s; not retryable in-process "
                         "— falling back", attempt, kMaxLaunchAttempts, exeName,
                         eAppError,
                         eAppError == 0x10
                             ? " (AlreadyRunning — prior session's games-played "
                               "registration still live server-side)"
                             : "");
                launchFailureReason = (eAppError == 0x10)
                    ? "LaunchApp returned AlreadyRunning (stale server session)"
                    : "LaunchApp returned a non-NoError EAppUpdateError";
                break;
            } else {
                // NoError(0)/indeterminate(-1): accepted. Wait WITHOUT re-dispatching
                // — a second LaunchApp while one is pending cancels the spawn (Wine).
                launchAppAccepted = true;
                ac::emit_launch_accepted();
                // VAC titles: 40 * 500ms = 20s (then the grace + extended secure windows below).
                // Non-VAC (WN_STEAM_VAC=0): 30 * 500ms = 15s, and that is the whole window.
                const int kGameAppearLoops = vacRequired ? 40 : 30;
                log_line("[wn-launcher] LaunchApp dispatched (attempt %d/%d, "
                         "EAppUpdateError=%d); waiting up to %ds for \"%s\" to "
                         "appear (committed — no re-dispatch)",
                         attempt, kMaxLaunchAttempts, eAppError,
                         kGameAppearLoops / 2, exeName);
                for (int w = 0; w < kGameAppearLoops && !launchedViaApp; ++w) {
                    if (count_game_processes(exeName) > 0) {
                        launchedViaApp = true;
                        break;
                    }
                    if (bGetCallback && freeLastCallback) {
                        char cb[64];
                        while (bGetCallback(pipe, cb)) { af::on_callback(cb); freeLastCallback(pipe); }
                    }
                    Sleep(500);
                }
                // Launcher chain (EA & co.): the game exe comes only after the chain and the
                // user's sign-in. Keep the session alive while any chain process is alive.
                if (!launchedViaApp && !g_launchChain.empty()) {
                    int chainWaitS = 900;
                    if (const char* cw = getenv("WN_STEAM_CHAIN_WAIT_S")) { int v = atoi(cw); if (v > 0) chainWaitS = v; }
                    const int kChainMaxTicks = chainWaitS * 2;
                    int idle = 0;
                    for (int t = 0; t < kChainMaxTicks && !launchedViaApp; ++t) {
                        if (count_game_processes(exeName) > 0) { launchedViaApp = true; break; }
                        const int c = count_chain_processes();
                        if (c > 0) {
                            if (!g_chainSeen) log_line("[wn-launcher] launcher chain detected (%d process) - holding the Steam session until \"%s\" appears (up to %ds)", c, exeName, chainWaitS);
                            g_chainSeen = true;
                            idle = 0;
                            if ((t % 60) == 0 && t) log_line("[wn-launcher] launcher chain alive (%d process) - still waiting for \"%s\" (%ds)", c, exeName, t / 2);
                        } else if (g_chainSeen) {
                            if (++idle >= 20) { log_line("[wn-launcher] launcher chain gone for 10s without \"%s\" - giving up", exeName); break; }
                        } else if (++idle >= 20) {
                            break;   // no chain ever appeared within 10s: normal (non-chain) title
                        }
                        if (bGetCallback && freeLastCallback) {
                            char cb[64];
                            while (bGetCallback(pipe, cb)) { af::on_callback(cb); freeLastCallback(pipe); }
                        }
                        Sleep(500);
                    }
                }
                if (launchedViaApp) {
                    log_line("[wn-launcher] LaunchApp: \"%s\" is running "
                             "(attempt %d/%d)", exeName, attempt,
                             kMaxLaunchAttempts);
                } else {
                    log_line("[wn-launcher] LaunchApp attempt %d/%d: \"%s\" "
                             "accepted (EAppUpdateError=%d) but never spawned in "
                             "%ds — not re-dispatching (would cancel the pending "
                             "launch) — falling back", attempt, kMaxLaunchAttempts,
                             exeName, eAppError, kGameAppearLoops / 2);
                    launchFailureReason =
                        "LaunchApp accepted but the game never spawned";
                    break;
                }
            }
            }
        } else {
            launchFailureReason = "IClientAppManager was null";
        }
    } else {
        launchFailureReason = engine ? "appId was 0" : "IClientEngine was null";
    }

    // Anti-double-launch grace window. A LaunchApp that returned EAppUpdateError=0 is
    // COMMITTED — the client will spawn the game — but the new pre-launch steps (ownership
    // sync + appinfo) can push that spawn past the appear-wait above. CreateProcess'ing now
    // would start a SECOND instance and the game aborts ("Only one instance of the game can
    // be running at one time"), leaving it half-dead + the agent then reaping the wrong
    // child. So before falling back, poll a while longer for the client's late spawn and
    // adopt it instead of forking. Only a genuine no-show (or an EAppUpdateError!=0 failure,
    // where the game process is already absent) proceeds to CreateProcess. directExe is the
    // explicit user override and always CreateProcess'es.
    if (!launchedViaApp && !directExe) {
        // Single launch_refused hook: covers null-handle exhaustion, EAppUpdateError>0,
        // MissingConfig retries exhausted, null IClientAppManager/engine and appId 0.
        // (An ACCEPTED-but-not-spawned launch is not a refusal; see insecure_fallback.)
        if (!launchAppAccepted) ac::emit_launch_refused(acLastAppError, launchFailureReason);
        // Accepted launches get a long, uninterrupted window: Steam owns a VAC-secure launch and a
        // CreateProcess race would only start an insecure duplicate. Refused launches get the short
        // grace then CreateProcess. (count_game_processes matches the game's base name, so it adopts
        // whatever arch/launcher exe Steam actually spawned — see wn_game_image_matches.)
        // 1) Short adopt window for the common fast secure spawn. count_game_processes matches the
        //    game's BASE name (see wn_game_image_matches), so it adopts whatever launcher/arch exe
        //    Steam actually spawned.
        //    Accepted + WN_STEAM_VAC=0: no grace at all — the 15s appear-wait above was the window.
        const int kGraceLoops = launchAppAccepted ? (vacRequired ? 40 : 0) : 60;  // accepted: 20s (VAC) / 0 (non-VAC), refused: 30s
        for (int g = 0; g < kGraceLoops && !launchedViaApp; ++g) {
            if (count_game_processes(exeName) > 0) { launchedViaApp = true; break; }
            if (bGetCallback && freeLastCallback) {
                char cb[64];
                while (bGetCallback(pipe, cb)) { af::on_callback(cb); freeLastCallback(pipe); }
            }
            Sleep(500);
        }
        // 2) Steam ACCEPTED → it owns a VAC-secure launch. Extend the watch a lot before any fallback,
        //    so a slow secure spawn is ADOPTED (secure) rather than raced by an insecure CreateProcess
        //    duplicate ("insecure mode"). Only after Steam clearly failed to start the game do we fall
        //    back — insecure, but at least the game RUNS instead of sitting on a black screen forever.
        if (!launchedViaApp && launchAppAccepted && vacRequired) {
            log_line("[wn-launcher] Steam accepted but \"%s\" not seen in %ds — extending the secure "
                     "window before any fallback", exeName, kGraceLoops / 2);
            const int kExtLoops = 80;  // +40s → ~60s total for Steam's secure spawn
            for (int g = 0; g < kExtLoops && !launchedViaApp; ++g) {
                if (count_game_processes(exeName) > 0) { launchedViaApp = true; break; }
                if (bGetCallback && freeLastCallback) {
                    char cb[64];
                    while (bGetCallback(pipe, cb)) { af::on_callback(cb); freeLastCallback(pipe); }
                }
                Sleep(500);
            }
        }
        if (launchedViaApp)
            log_line("[wn-launcher] LaunchApp: \"%s\" appeared — adopting it, NOT CreateProcess-forking "
                     "(secure launch preserved)", exeName);
        else if (launchAppAccepted && vacRequired)
            log_line("[wn-launcher] Steam ACCEPTED but never spawned \"%s\" in ~60s — Steam won't launch "
                     "it in this container; LAST-RESORT CreateProcess so it at least runs, but VAC will "
                     "be INSECURE (fix: point the shortcut at the game's launcher exe)", exeName);
        else if (launchAppAccepted)
            log_line("[wn-launcher] Steam ACCEPTED but never spawned \"%s\" in ~15s — this title needs no "
                     "secure launch (WN_STEAM_VAC=0); starting it directly via CreateProcess", exeName);
        else
            log_line("[wn-launcher] grace window elapsed, \"%s\" still absent — "
                     "CreateProcess fallback is safe", exeName);
    }

    // LaunchApp didn't bring the game up — start it directly; the "dispatched/never appeared/falling back" log markers disarm WnLauncherStatusTailer's post-dispatch watchdog.
    if (!launchedViaApp) {
        if (directExe) {
            log_line("[wn-launcher] direct-exe mode: launching user-selected \"%s\" via "
                     "CreateProcess (Steam LaunchApp skipped)", exeName);
            ac::emit_direct_exe(exeName);
        } else {
            log_line("[wn-launcher] LaunchApp dispatched but \"%s\" never appeared "
                     "— falling back to CreateProcess (%s)",
                     exeName, launchFailureReason);
            ac::emit_insecure_fallback(exeName, launchFailureReason, vacRequired);
        }
        if (g_chainSeen) {
            log_line("[wn-launcher] launcher chain was seen - not CreateProcess-forking \"%s\" (URL-launched title; a direct start would be an unowned second instance)", exeName);
            launchedViaFallback = false;
        } else {
            launchedViaFallback = create_process_game(gameExe, exeName);
        }
    }

    if (launchedViaApp || launchedViaFallback) {
        const char* path = launchedViaApp ? "LaunchApp path"
                                           : "CreateProcess fallback";
        log_line("[wn-launcher] watching \"%s\" for exit (%s)", exeName, path);
        if (ac::alive()) {
            // secure only when Steam itself owns the launch (LaunchApp adopted).
            uint32_t gpid = launchedViaApp ? find_game_pid(exeName) : g_lastSpawnPid;
            ac::emit_game_spawned(exeName, gpid, launchedViaApp && !directExe);
        }
        // Friends/chat relay — ONLY once the game process exists (LaunchApp-spawned or our
        // CreateProcess fallback) AND has been running for kRelayGraceTicks seconds, so the
        // game's own steam_api init is over before any public ISteamClient/ISteamFriends
        // adapter is created on the client. Deferred from logon on purpose: see the logon loop
        // comment. Still gated on BL_AGENT_FRIENDS=1 + a live channel inside init().
        const int kRelayGraceTicks = 5;
        int relayTicks = 0;
        bool relayStarted = false;
        bool acSessionUp = loggedOn;
        bool acLogoffAcked = false;
        // Declare exit after 2 consecutive absent polls (~2s) — tolerates a brief gap.
        // Launcher-chain titles (EA): the first game exe is a stub that exits after handing
        // off to the chain (ActivationUI / EASteamProxy / EADesktop relaunch the real exe up
        // to a minute later, after the user's EA sign-in). While the chain is alive and the
        // exe has NOT yet been relaunched once, its absence is a hand-off, not an exit.
        // (p6: later hand-offs are covered too, with a short window - see below.)
        int absent = 0;
        int chainHoldTicks = 0;      // consecutive ticks spent holding for the relaunch
        int relaunches = 0;          // times the exe came back after vanishing
        bool gameGone = false;
        int chainHoldCapS = 900;
        // steam:// launch from a launcher that is already open and signed in (EA app in a container
        // desktop): the launcher stays open after the game, so the long first-sign-in wait would keep
        // the Steam session for 15 minutes after a quit. The hand-off there takes seconds.
        if (urlAppId) chainHoldCapS = 60;
        if (const char* cw = getenv("WN_STEAM_CHAIN_WAIT_S")) { int v = atoi(cw); if (v > 0) chainHoldCapS = v; }
        // p6: a chain title can hand off MORE than once - EA restarts the game a second time
        // after a first-ever activation (licence written by ActivationUI, then EA Desktop
        // relaunches). Later hand-offs get a SHORT window (WN_STEAM_CHAIN_RELAUNCH_S, default
        // 60 s) so a resident EADesktop/EABackgroundService can't pin the session after a real
        // quit, and there are at most WN_STEAM_CHAIN_RELAUNCHES (default 3) relaunches.
        int maxRelaunches = 3;
        if (const char* cr = getenv("WN_STEAM_CHAIN_RELAUNCHES")) { int v = atoi(cr); if (v >= 0) maxRelaunches = v; }
        int relaunchHoldS = 60;
        if (const char* cr = getenv("WN_STEAM_CHAIN_RELAUNCH_S")) { int v = atoi(cr); if (v > 0) relaunchHoldS = v; }
        while (absent < 2) {
            Sleep(1000);
            if (!relayStarted && ++relayTicks >= kRelayGraceTicks && absent == 0) {
                relayStarted = true;
                af::init(createInterface, hUser, pipe, log_line, path);
            }
            if (ac::alive()) {
                // Cheap per-tick session check for the app; only when the channel is up.
                if (acSessionUp && !offline && bLoggedOn && !bLoggedOn(pipe, hUser)) {
                    acSessionUp = false;
                    ac::emit_session_lost();
                }
                // App logoff while the game runs: NEVER kill the game — just note it; the
                // normal game-exit teardown (logoff) runs as soon as the game is gone.
                if (!acLogoffAcked && ac::logoff_requested()) {
                    acLogoffAcked = true;
                    log_line("[wn-launcher] app logoff requested while \"%s\" is running — "
                             "deferring logoff until the game exits", exeName);
                }
            }
            af::tick();
            si::tick();
            if (bGetCallback && freeLastCallback) {
                char cb[64];
                while (bGetCallback(pipe, cb)) {
                    int cbid = *(int*) (cb + 4);
                    af::on_callback(cb);   // persona / chat callbacks (no-op when the relay is off)
                    si::on_callback(cb);   // Steam Input device (re)connects → re-activate (no-op when off)
                    if (cbid == kCbUserAchievementStored) {
                        // UserAchievementStored_t (pack 8): uint64 m_nGameID@0,
                        // bool m_bGroupAchievement@8, char m_rgchAchievementName[128]@9.
                        void* param = *(void**) (cb + 8);
                        char nm[128]; nm[0] = 0; uint64_t gid = 0;
                        if (is_readable_ptr(param, 140)) {
                            gid = *(uint64_t*) param;
                            const char* pn = (const char*) param + 9;
                            size_t i = 0;
                            for (; i < 127 && pn[i]; ++i) nm[i] = pn[i];
                            nm[i] = 0;
                        }
                        log_line("[wn-launcher] callback UserAchievementStored "
                                 "gameId=%llu name='%s'",
                                 (unsigned long long) gid, nm);
                        if (nm[0]) {
                            uint32_t aid = gid ? (uint32_t) (gid & 0xFFFFFFu) : appId;
                            emit_achievement_event(aid, nm, "game");
                        }
                    } else if (cbid == kCbUserStatsStored ||
                               cbid == kCbUserStatsReceived) {
                        log_line("[wn-launcher] callback id=%d (UserStats family) "
                                 "seen in game-watch loop", cbid);
                    }
                    freeLastCallback(pipe);
                }
            }
            // Sentinel-triggered achievement fire — poll here too. The login-only M1 park loop has
            // its own copy, but SteamLite has the agent LAUNCH the game, so it runs THIS watch loop
            // instead; without this the sentinel is never seen during a real game session.
            if (appId != 0 && GetFileAttributesA("C:\\wn-fire-achievement.txt") != INVALID_FILE_ATTRIBUTES) {
                log_line("[wn-launcher] achievement sentinel detected (game-watch loop)");
                wn_fire_achievements(engine, hUser, pipe, appId,
                                     "C:\\wn-fire-achievement.txt",
                                     bGetCallback, freeLastCallback);
            }
            if (count_game_processes(exeName) != 0) {
                if (gameGone) {
                    relaunches++;
                    log_line("[wn-launcher] \"%s\" is back after the launcher-chain hand-off (%d s) - relaunch #%d, watching it",
                             exeName, chainHoldTicks, relaunches);
                    if (ac::alive()) ac::emit_game_spawned(exeName, find_game_pid(exeName), launchedViaApp && !directExe);
                    gameGone = false;
                    chainHoldTicks = 0;
                }
                absent = 0;
            } else if (!g_launchChain.empty() && relaunches < maxRelaunches
                       && chainHoldTicks < (relaunches == 0 ? chainHoldCapS : relaunchHoldS)
                       && count_chain_processes() > 0) {
                if (!gameGone) {
                    gameGone = true;
                    g_chainSeen = true;
                    if (relaunches == 0)
                        log_line("[wn-launcher] \"%s\" is gone but the launcher chain is alive - holding the Steam session for the relaunch (cap %d s)",
                                 exeName, chainHoldCapS);
                    else
                        log_line("[wn-launcher] \"%s\" exited after relaunch #%d but the launcher chain is alive - holding %d s for another relaunch (activation restart?)",
                                 exeName, relaunches, relaunchHoldS);
                }
                chainHoldTicks++;
                if (chainHoldTicks % 60 == 0)
                    log_line("[wn-launcher] still holding for \"%s\" (%d s, chain %d process)", exeName, chainHoldTicks, count_chain_processes());
                absent = 0;
            } else {
                absent++;
            }
        }
        log_line("[wn-launcher] game \"%s\" exited (%s)", exeName, path);
        ac::emit_game_exited(-1);  // exit code not observable (handles closed / adopted)
        ac::set_shutdown_reason("game-exit");
        if (cleanShutdownArmed) {
            wn_launcher_clean_shutdown_now("game-exit");
            // Block until teardown finishes so returning from main() doesn't kill
            // the process mid-reap (cutting the logoff flush → AlreadyRunning).
            wn_launcher_wait_clean_shutdown(12000);
        }
        log_line("[wn-launcher] Steam Launcher shutdown");
        return 0;
    }

    log_line("[wn-launcher] could not start \"%s\" via LaunchApp or CreateProcess "
             "(%s)", exeName, launchFailureReason);
    ac::set_shutdown_reason("launch-failed");
    if (cleanShutdownArmed) wn_launcher_clean_shutdown_now("launch-failed");
    return 9;
}

// Thin wrapper so EVERY return path of the agent emits the final agent-channel
// "shutdown" event (no-op when BL_AGENT_PORT is unset). Behaviour and exit codes
// are unchanged.
int main(int argc, char** argv) {
    int rc = agent_main(argc, argv);
    ac::emit_shutdown(NULL, rc);
    // steam:// launch inside a container desktop: no session teardown follows, and returning runs
    // steamclient64's DLL detach, which hangs with its threads alive (the process stayed after
    // "Steam Launcher shutdown"). The logoff is already done, so end the process here.
    if (steam_url_appid(argc, argv)) {
        if (g_logFile) fflush(g_logFile);
        TerminateProcess(GetCurrentProcess(), (UINT) rc);
    }
    return rc;
}
