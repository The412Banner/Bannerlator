// Machlator's Steam host: Valve's Steam client for Android (libsteamclient.so, downloaded by the player from Valve's
// server) signed in with the launcher's own Steam session, in a process of its own (":steam", SteamHostService.kt).
//
// Games reach it the way a desktop game reaches a running Steam client: the game process loads the same
// libsteamclient.so (runtime/frameworks/steam_bridge.cpp), whose pipe goes to this process over loopback (the ports in
// Steam3Master / SteamClientService). This file signs in, keeps the session and says how it stands:
//   - a status file the launcher reads (state=..., one key a line, replaced whole);
//   - a log with a PASS / FAIL line for each step (the game's logs folder gets a copy from the launcher).
// The account's refresh token comes in through JNI from the launcher process and is never written anywhere.
//
// Private client interfaces are reached through their vtables. The slots of IClientUser are not taken on trust: they
// are read from the library's own table of method names ("InterfaceMapBase<IClientUser>", the names in vtable order;
// slot = index + 1 for the one local method before them). Every slot used is checked to point into libsteamclient.so.

#include <android/log.h>
#include <arpa/inet.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <jni.h>
#include <netinet/in.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Bannerlator: runtime/ sits one folder higher here (machlator/runtime), see BANNERLATOR.md.
#include "../../../../runtime/frameworks/steam_sem_compat.hpp"

namespace {

constexpr const char* kTag = "MLR_STEAMHOST";
constexpr int kMasterPort = 57343;   // Steam3Master: the client's pipe server
constexpr int kServicePort = 57344;  // SteamClientService: steamservice.so's server

std::atomic<bool> g_stop{false};
std::mutex g_io;
std::string g_status_path;
std::string g_log_path;
FILE* g_log = nullptr;
std::map<std::string, std::string> g_status;

void logf(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    __android_log_print(ANDROID_LOG_INFO, kTag, "%s", buf);
    std::lock_guard<std::mutex> lock(g_io);
    if (g_log) {
        time_t t = time(nullptr);
        struct tm tm {};
        localtime_r(&t, &tm);
        fprintf(g_log, "[%02d:%02d:%02d] %s\n", tm.tm_hour, tm.tm_min, tm.tm_sec, buf);
        fflush(g_log);
    }
}

void check(bool ok, const char* step, const char* fmt = "", ...) {
    char buf[512] = "";
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    logf("%s  %-16s %s", ok ? "PASS" : "FAIL", step, buf);
}

// The status file: written whole to a temporary file, then renamed over the old one.
void status(const char* state, const std::string& detail = std::string()) {
    std::lock_guard<std::mutex> lock(g_io);
    g_status["state"] = state;
    g_status["detail"] = detail;
    g_status["time"] = std::to_string(static_cast<long long>(time(nullptr)));
    g_status["pid"] = std::to_string(getpid());
    if (g_status_path.empty()) return;
    const std::string tmp = g_status_path + ".tmp";
    FILE* f = fopen(tmp.c_str(), "w");
    if (!f) return;
    for (auto& [k, v] : g_status) fprintf(f, "%s=%s\n", k.c_str(), v.c_str());
    fclose(f);
    rename(tmp.c_str(), g_status_path.c_str());
}

void set_status_key(const char* k, const std::string& v) {
    std::lock_guard<std::mutex> lock(g_io);
    g_status[k] = v;
}

bool port_free(int port) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return false;
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in a {};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<uint16_t>(port));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const bool ok = bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0;
    close(s);
    return ok;
}

void write_if_missing(const std::string& path, const char* text) {
    struct stat st {};
    if (stat(path.c_str(), &st) == 0) return;
    if (FILE* f = fopen(path.c_str(), "w")) { fputs(text, f); fclose(f); }
}

void mkdirs(const std::string& path) {
    std::string cur;
    for (size_t i = 0; i < path.size(); ++i) {
        cur += path[i];
        if ((path[i] == '/' && i > 0) || i + 1 == path.size()) mkdir(cur.c_str(), 0700);
    }
}

// --- the private interfaces --------------------------------------------------------------------------------------

struct CallbackMsg {
    int32_t user;
    int32_t id;
    uint8_t* data;
    int32_t size;
};

using CreateInterfaceFn = void* (*)(const char*, int*);
using CreateGlobalUserFn = int32_t (*)(int32_t*);
using BGetCallbackFn = bool (*)(int32_t, CallbackMsg*);
using FreeLastCallbackFn = bool (*)(int32_t);
using BLoggedOnFn = bool (*)(int32_t, int32_t);
using LogOffFn = void (*)(int32_t, int32_t);
using ReleaseUserFn = void (*)(int32_t, int32_t);
using BReleaseSteamPipeFn = bool (*)(int32_t);
using StartThreadFn = void* (*)(const char*);

template <typename R, typename... A>
R vcall(void* obj, int slot, A... a) {
    void** vt = *reinterpret_cast<void***>(obj);
    return reinterpret_cast<R (*)(void*, A...)>(vt[slot])(obj, a...);
}

std::string g_client_path;

// Whether the first [count] slots of [obj]'s vtable point into libsteamclient.so.
bool vtable_in_client(void* obj, int count, int* bad_slot) {
    if (!obj) return false;
    void** vt = *reinterpret_cast<void***>(obj);
    for (int i = 0; i < count; ++i) {
        Dl_info info {};
        if (!dladdr(vt[i], &info) || !info.dli_fname || !strstr(info.dli_fname, "libsteamclient.so")) {
            if (bad_slot) *bad_slot = i;
            return false;
        }
    }
    return true;
}

// IClientUser's slots by name, read from the library file's table of method names.
struct UserSlots {
    int log_on = -1, b_logged_on = -1, b_has_cached = -1, set_account_cached = -1, set_login_info = -1,
        set_login_token = -1, update_ownership = -1;
    bool complete() const {
        return log_on > 0 && b_logged_on > 0 && b_has_cached > 0 && set_account_cached > 0 && set_login_info > 0 &&
               set_login_token > 0 && update_ownership > 0;
    }
};

UserSlots read_user_slots(const std::string& path) {
    UserSlots s;
    std::ifstream in(path, std::ios::binary);
    std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const std::string marker = std::string("InterfaceMapBaseI11IClientUserE") + '\0';
    size_t at = data.find(marker);
    if (at == std::string::npos) return s;
    at = data.find(std::string("11IClientUser") + '\0', at);
    if (at == std::string::npos) return s;
    size_t p = at + strlen("11IClientUser") + 1;
    for (int index = 0; index < 400 && p < data.size(); ++index) {
        while (p < data.size() && data[p] == '\0') ++p;
        const size_t e = data.find('\0', p);
        if (e == std::string::npos) break;
        const std::string name = data.substr(p, e - p);
        p = e + 1;
        if (name.empty() || name.find("IClient") != std::string::npos) break;  // the next interface's table
        const int slot = index + 1;
        if (name == "LogOn" && s.log_on < 0) s.log_on = slot;
        else if (name == "BLoggedOn" && s.b_logged_on < 0) s.b_logged_on = slot;
        else if (name == "BHasCachedCredentials" && s.b_has_cached < 0) s.b_has_cached = slot;
        else if (name == "SetAccountNameForCachedCredentialLogin" && s.set_account_cached < 0) s.set_account_cached = slot;
        else if (name == "SetLoginInformation" && s.set_login_info < 0) s.set_login_info = slot;
        else if (name == "SetLoginToken" && s.set_login_token < 0) s.set_login_token = slot;
        else if (name == "BUpdateAppOwnershipTicket" && s.update_ownership < 0) s.update_ownership = slot;
    }
    return s;
}

// IClientEngine is local to the library (no table of names): its slots are the ones seen in client builds
// 1788291500 .. 1794536281, checked to point into the library before use.
constexpr int kEngineGetIClientUser = 8;
constexpr int kEngineGetIClientFriends = 13;
constexpr int kFriendsSetPersonaState = 5;

// The online status the player chose in the store (SteamHost.setPersonaState): EPersonaState as a number in the file
// "persona" next to the status file. 0 offline, 1 online, 2 busy, 3 away, 7 invisible; anything else (or no file):
// online, as before the choice existed.
int read_persona() {
    if (g_status_path.empty()) return 1;
    const size_t slash = g_status_path.rfind('/');
    const std::string path = (slash == std::string::npos ? std::string(".") : g_status_path.substr(0, slash)) + "/persona";
    FILE* f = fopen(path.c_str(), "r");
    if (!f) return 1;
    int v = -1;
    if (fscanf(f, "%d", &v) != 1) v = -1;
    fclose(f);
    return (v == 0 || v == 1 || v == 2 || v == 3 || v == 7) ? v : 1;
}

// EResults that end the wait for a logon at once: the credentials are refused, not the connection.
bool auth_refused(int r) {
    switch (r) {
        case 5: case 15: case 17: case 18: case 37: case 50: case 63: case 65: case 85: return true;
        default: return false;
    }
}

std::string jstr(JNIEnv* env, jstring s) {
    if (!s) return {};
    const char* c = env->GetStringUTFChars(s, nullptr);
    std::string out = c ? c : "";
    if (c) env->ReleaseStringUTFChars(s, c);
    return out;
}

int run_host(const std::string& lib_dir, const std::string& home, const std::string& ca_file, const std::string& account,
             std::string token, uint64_t steam_id, int app_id) {
    prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
    status("starting");
    logf("Machlator Steam host, pid %d, runtime %s, account %s, app %d", getpid(), lib_dir.c_str(),
         account.empty() ? "-" : "(set)", app_id);

    // 1. The client's home: Steam/config/{config,local}.vdf must exist (without them the client gives up silently).
    const std::string steam_dir = home + "/Steam";
    mkdirs(steam_dir + "/config");
    mkdirs(steam_dir + "/logs");
    mkdirs(home + "/dumps");
    write_if_missing(steam_dir + "/config/config.vdf", "\"InstallConfigStore\"\n{\n}\n");
    write_if_missing(steam_dir + "/config/local.vdf", "\"MachineUserConfigStore\"\n{\n}\n");
    setenv("HOME", home.c_str(), 1);
    setenv("STEAM_BASE_FOLDER", steam_dir.c_str(), 1);
    setenv("STEAM_SSL_CERT_FILE", ca_file.c_str(), 1);
    setenv("SSL_CERT_FILE", ca_file.c_str(), 1);
    setenv("BREAKPAD_DUMP_LOCATION", (home + "/dumps").c_str(), 1);
    setenv("LD_LIBRARY_PATH", lib_dir.c_str(), 1);
    char port[32];
    snprintf(port, sizeof(port), "127.0.0.1:%d", kMasterPort);
    setenv("Steam3Master", port, 1);
    snprintf(port, sizeof(port), "127.0.0.1:%d", kServicePort);
    setenv("SteamClientService", port, 1);
    if (app_id > 0) {
        setenv("SteamAppId", std::to_string(app_id).c_str(), 1);
        setenv("SteamGameId", std::to_string(app_id).c_str(), 1);
    }
    struct stat st {};
    check(stat(ca_file.c_str(), &st) == 0 && st.st_size > 0, "CA BUNDLE", "%s (%lld bytes)", ca_file.c_str(),
          static_cast<long long>(st.st_size));

    // 2. The loopback ports must be free: another host (or a stale one) would answer the games instead.
    const bool m_free = port_free(kMasterPort), s_free = port_free(kServicePort);
    check(m_free && s_free, "LOOPBACK PORTS", "%d %s, %d %s", kMasterPort, m_free ? "free" : "BUSY", kServicePort,
          s_free ? "free" : "BUSY");
    if (!m_free || !s_free) { status("failed", "ports busy"); return 3; }

    // 3. The libraries, dependencies first, all global (the client finds its siblings by name). Each one gets working
    // named semaphores as soon as it is loaded, before anything of it runs (steam_sem_compat.hpp: Android has no
    // sem_open, and every semaphore of the client is made with it).
    int sem_slots = 0;
    for (const char* dep : {"libtier0_s.so", "libvstdlib_s.so", "libsteamnetworkingsockets.so", "steamservice.so"}) {
        const std::string p = lib_dir + "/" + dep;
        void* h = dlopen(p.c_str(), RTLD_NOW | RTLD_GLOBAL);
        check(h != nullptr, "PRELOAD", "%s%s%s", dep, h ? "" : ": ", h ? "" : dlerror());
        if (!h) { status("failed", std::string("cannot load ") + dep); return 4; }
        sem_slots += std::max(0, mlr_sem_compat::patch_library(dep));
        if (strcmp(dep, "steamservice.so") == 0) {
            auto start = reinterpret_cast<StartThreadFn>(dlsym(h, "SteamService_StartThread"));
            // The name must be exactly SteamClientService_<pid>: the client looks its service up by it.
            const std::string name = "SteamClientService_" + std::to_string(getpid());
            void* server = start ? start(name.c_str()) : nullptr;
            check(server != nullptr, "CLIENT SERVICE", "%s", name.c_str());
        }
    }
    g_client_path = lib_dir + "/libsteamclient.so";
    void* client = dlopen(g_client_path.c_str(), RTLD_NOW | RTLD_GLOBAL);
    check(client != nullptr, "STEAMCLIENT", "%s", client ? "libsteamclient.so loaded" : dlerror());
    if (!client) { status("failed", "cannot load libsteamclient.so"); return 4; }
    sem_slots += std::max(0, mlr_sem_compat::patch_library("libsteamclient.so"));
    // Not a reason to stop: the sign-in itself never needed a semaphore.
    check(sem_slots > 0, "SEMAPHORES", "%d import slots of sem_open / sem_close answered here%s", sem_slots,
          sem_slots > 0 ? "" : " - none found: a wait on a client semaphore will not return");

    auto create_interface = reinterpret_cast<CreateInterfaceFn>(dlsym(client, "CreateInterface"));
    auto create_global_user = reinterpret_cast<CreateGlobalUserFn>(dlsym(client, "Steam_CreateGlobalUser"));
    auto get_callback = reinterpret_cast<BGetCallbackFn>(dlsym(client, "Steam_BGetCallback"));
    auto free_callback = reinterpret_cast<FreeLastCallbackFn>(dlsym(client, "Steam_FreeLastCallback"));
    auto b_logged_on = reinterpret_cast<BLoggedOnFn>(dlsym(client, "Steam_BLoggedOn"));
    auto log_off = reinterpret_cast<LogOffFn>(dlsym(client, "Steam_LogOff"));
    auto release_user = reinterpret_cast<ReleaseUserFn>(dlsym(client, "Steam_ReleaseUser"));
    auto release_pipe = reinterpret_cast<BReleaseSteamPipeFn>(dlsym(client, "Steam_BReleaseSteamPipe"));
    const bool entries = create_interface && create_global_user && get_callback && free_callback && b_logged_on &&
                         log_off && release_user && release_pipe;
    check(entries, "ENTRY POINTS", "%s", entries ? "all found" : "missing in this build");
    if (!entries) { status("failed", "entry points missing"); return 5; }

    // 4. The user and the private interfaces.
    int32_t pipe = 0;
    const int32_t user = create_global_user(&pipe);
    void* engine = create_interface("CLIENTENGINE_INTERFACE_VERSION005", nullptr);
    int bad = -1;
    const bool engine_ok = engine && vtable_in_client(engine, kEngineGetIClientFriends + 1, &bad);
    check(user != 0 && engine_ok, "CLIENT ENGINE", "user %d pipe %d engine %p%s", user, pipe, engine,
          engine_ok ? "" : " (vtable outside the library)");
    if (user == 0 || !engine_ok) { status("failed", "no client engine"); return 6; }
    void* cuser = vcall<void*>(engine, kEngineGetIClientUser, user, pipe, "CLIENTUSER_INTERFACE_VERSION001");
    const UserSlots slots = read_user_slots(g_client_path);
    const int top = std::max({slots.log_on, slots.b_logged_on, slots.b_has_cached, slots.set_account_cached,
                              slots.set_login_info, slots.set_login_token, slots.update_ownership});
    const bool slots_ok = cuser && slots.complete() && vtable_in_client(cuser, top + 1, &bad);
    check(slots_ok, "VTABLE", "IClientUser %p: LogOn %d, BLoggedOn %d, SetLoginToken %d, ownership %d%s", cuser,
          slots.log_on, slots.b_logged_on, slots.set_login_token, slots.update_ownership,
          slots_ok ? "" : " - the slot table does not match this build");
    if (!slots_ok) { status("failed", "this Steam client build is not understood"); return 7; }

    // 5. Sign in with the launcher's session: cached credentials when the client kept some, else the refresh token.
    status("signing_in");
    const bool cached = vcall<bool>(cuser, slots.b_has_cached, account.c_str());
    if (cached) {
        vcall<void>(cuser, slots.set_account_cached, account.c_str(), true);
    } else {
        vcall<void>(cuser, slots.set_login_info, account.c_str(), "", true);
        vcall<void>(cuser, slots.set_login_token, token.c_str(), account.c_str());
    }
    // The token is not needed any more in this process.
    std::fill(token.begin(), token.end(), '\0');
    vcall<int>(cuser, slots.log_on, steam_id);
    logf("logon started (%s)", cached ? "cached credentials" : "refresh token");

    int refused = 0;
    const auto start = std::chrono::steady_clock::now();
    bool logged_on = false;
    while (!g_stop.load()) {
        CallbackMsg msg {};
        while (get_callback(pipe, &msg)) {
            if (msg.id == 102 && msg.data && msg.size >= 4) {  // SteamServerConnectFailure_t { EResult; bool retrying }
                const int r = *reinterpret_cast<int32_t*>(msg.data);
                logf("connect failure: EResult %d", r);
                if (auth_refused(r)) refused = r;
            } else if (msg.id == 101) {
                logf("connected to Steam");
            } else if (msg.id == 103 && msg.data && msg.size >= 4) {  // SteamServersDisconnected_t
                logf("disconnected: EResult %d", *reinterpret_cast<int32_t*>(msg.data));
            }
            free_callback(pipe);
        }
        if (b_logged_on(pipe, user)) { logged_on = true; break; }
        if (refused) break;
        if (std::chrono::steady_clock::now() - start > std::chrono::seconds(45)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (g_stop.load()) { status("stopped"); return 0; }
    check(logged_on, "LOGON", "%s", logged_on ? "logged on" :
          refused ? ("refused, EResult " + std::to_string(refused)).c_str() : "no answer in 45 s");
    if (!logged_on) {
        status("login_failed", refused ? "EResult " + std::to_string(refused) : "timeout");
        log_off(pipe, user);
        return 2;
    }

    // 6. The status for friends the player chose (online unless told otherwise), and the game's ownership ticket
    // ready before it asks.
    void* friends = vcall<void*>(engine, kEngineGetIClientFriends, user, pipe, "CLIENTFRIENDS_INTERFACE_VERSION001");
    const bool friends_ok = friends && vtable_in_client(friends, kFriendsSetPersonaState + 1, &bad);
    int persona = read_persona();
    if (friends_ok) vcall<void>(friends, kFriendsSetPersonaState, persona);
    check(friends_ok, "PERSONA", "state %d%s", persona, friends_ok ? "" : " not set: no IClientFriends");
    set_status_key("persona", std::to_string(persona));
    if (app_id > 0) {
        status("ownership");  // the launcher shows the stage (up to 5 s when Steam does not answer)
        bool ticket = false;
        for (int i = 0; i < 10 && !ticket && !g_stop.load(); ++i) {
            ticket = vcall<bool>(cuser, slots.update_ownership, static_cast<uint32_t>(app_id), false);
            if (!ticket) std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        check(ticket, "OWNERSHIP", "app %d: %s", app_id, ticket ? "ticket ready" : "no ticket (not owned, or Steam did not answer)");
        set_status_key("ownership", ticket ? "yes" : "no");
    }
    set_status_key("app", std::to_string(app_id));
    status("ready");
    logf("host ready: games may connect on 127.0.0.1:%d", kMasterPort);

    // 7. Pump the callbacks until asked to stop; a lost session is said, the client reconnects by itself.
    bool was_on = true;
    int tick = 0;
    while (!g_stop.load()) {
        CallbackMsg msg {};
        while (get_callback(pipe, &msg)) {
            // Why a session ends is Steam's answer (EResult 6 / 34: the account signed in somewhere else).
            if (msg.id == 103 && msg.data && msg.size >= 4) {
                logf("disconnected: EResult %d", *reinterpret_cast<int32_t*>(msg.data));
            } else if (msg.id == 102 && msg.data && msg.size >= 4) {
                logf("connect failure: EResult %d", *reinterpret_cast<int32_t*>(msg.data));
            } else if (msg.id == 101) {
                logf("connected to Steam");
            }
            free_callback(pipe);
        }
        const bool on = b_logged_on(pipe, user);
        if (on != was_on) {
            status(on ? "ready" : "reconnecting");
            logf("session %s", on ? "back" : "lost; the client reconnects");
            was_on = on;
        }
        // A status chosen in the store while the host runs applies at once (the file is looked at once a second).
        if (friends_ok && ++tick >= 50) {
            tick = 0;
            const int want = read_persona();
            if (want != persona) {
                vcall<void>(friends, kFriendsSetPersonaState, want);
                logf("persona state %d -> %d", persona, want);
                persona = want;
                set_status_key("persona", std::to_string(persona));
                status(on ? "ready" : "reconnecting");
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    logf("stopping: logging off");
    log_off(pipe, user);
    release_user(pipe, user);
    release_pipe(pipe);
    status("stopped");
    return 0;
}

}  // namespace

extern "C" JNIEXPORT jint JNICALL Java_com_K1rAQu_Machlator_SteamHostJni_run(
    JNIEnv* env, jclass, jstring lib_dir, jstring home, jstring ca_file, jstring account, jstring token, jlong steam_id,
    jint app_id, jstring status_path, jstring log_path) {
    g_stop.store(false);
    g_status_path = jstr(env, status_path);
    g_log_path = jstr(env, log_path);
    {
        std::lock_guard<std::mutex> lock(g_io);
        g_log = fopen(g_log_path.c_str(), "a");
    }
    const int rc = run_host(jstr(env, lib_dir), jstr(env, home), jstr(env, ca_file), jstr(env, account),
                            jstr(env, token), static_cast<uint64_t>(steam_id), app_id);
    logf("host ended with %d", rc);
    std::lock_guard<std::mutex> lock(g_io);
    if (g_log) { fclose(g_log); g_log = nullptr; }
    return rc;
}

// A game started while the host runs: the log goes on next to that game's (the launcher copied what came before).
extern "C" JNIEXPORT void JNICALL Java_com_K1rAQu_Machlator_SteamHostJni_setLog(JNIEnv* env, jclass, jstring log_path) {
    const std::string path = jstr(env, log_path);
    if (path.empty()) return;
    std::string state = "?";
    {
        std::lock_guard<std::mutex> lock(g_io);
        FILE* f = fopen(path.c_str(), "a");
        if (!f) return;
        if (g_log) fclose(g_log);
        g_log = f;
        g_log_path = path;
        if (auto it = g_status.find("state"); it != g_status.end()) state = it->second;
    }
    logf("log continues here for a game; host state %s", state.c_str());
}

extern "C" JNIEXPORT void JNICALL Java_com_K1rAQu_Machlator_SteamHostJni_stop(JNIEnv*, jclass) {
    g_stop.store(true);
}
