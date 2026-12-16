#include <android/native_window_jni.h>
#include <dirent.h>
#include <jni.h>
#include <pthread.h>
#include <sched.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "core/controller_use.hpp"
#include "core/device_info.hpp"
#include "core/logger.hpp"
#include "darwin/thread_placement.hpp"
#include "frameworks/frameworks_core.hpp"
#include "frameworks/host_net.hpp"
#include "game/game_profile.hpp"
#include "game/game_runner.hpp"
#include "graphics/framegen/lsfg_host.hpp"
#include "graphics/metal/compile_governor.hpp"
#include "graphics/metal/metal_api.hpp"
#include "graphics/metal/metal_runtime_particles.hpp"
#include "graphics/nn/nn_vk.hpp"
#include "graphics/vulkan/gpu_turbo.hpp"
#include "graphics/vulkan/perf_hint.hpp"
#include "graphics/vulkan/vk_context.hpp"
#include "vfs/net_crypto.hpp"
#include "vfs/net_vfs.hpp"

#include <vector>

namespace {

std::string jstring_to_std(JNIEnv* env, jstring s) {
    if (!s) return {};
    const char* utf = env->GetStringUTFChars(s, nullptr);
    if (!utf) return {};
    std::string out(utf);
    env->ReleaseStringUTFChars(s, utf);
    return out;
}

// Game setting "Disable Discord SDK" (MachlatorJni.nativeSetDiscordStub, before nativeRunGame).
bool g_discord_stub = true;
// Game setting "Steam DRM-free" (MachlatorJni.nativeSetSteamDrmFree, before nativeRunGame): RunnerConfig::steam_drm_free.
bool g_steam_drm_free = false;
// Game setting "HDR output" (MachlatorJni.nativeSetHdrOutput, before nativeRunGame): RunnerConfig::hdr_output.
bool g_hdr_output = false;
// Game setting "Mac's network address" (MachlatorJni.nativeSetMacAddress, before nativeRunGame): RunnerConfig::mac_address.
std::string g_mac_address;
// Game setting "The game's own controller support" (MachlatorJni.nativeSetGameGamepad): RunnerConfig::game_gamepad.
bool g_game_gamepad = false;
// Debug switch "Split large indexed draws" (MachlatorJni.nativeSetIndexedDrawSplit, before nativeRunGame):
// RunnerConfig::split_indexed_draws, 0 = Auto, 1 = Off, 2 = On.
uint32_t g_split_indexed_draws = 0;

// The rumble motors for CoreHaptics: MachlatorJni.vibrate(left, right, durationMs), called from the runtime's haptics
// mixer thread (attached to the VM once; that thread lives as long as the process).
JavaVM* g_vm = nullptr;
jclass g_jni_class = nullptr;
jmethodID g_vibrate = nullptr;

// Attaches the calling thread to the VM under the name it already has. ART renames an attached thread to the name
// in JavaVMAttachArgs (or to "Thread-N" without one), and the kernel name stays after the detach. Until 0.2.60 the
// network bridge attached as "mlr-net": the game thread that made the first SecTrust call (Resident Evil Village's
// GameThread, log machlator_20261209_161635) was named mlr-net for the rest of the run, so the CPU reports blamed the
// network for the game's own work (41% of a core) and ADPF lost the thread it hints by the name GameThread.
jint attach_keeping_name(JNIEnv** env) {
    char name[16] = {};
    if (::pthread_getname_np(::pthread_self(), name, sizeof(name)) != 0) name[0] = 0;
    JavaVMAttachArgs args{JNI_VERSION_1_6, name[0] ? name : nullptr, nullptr};
    const jint r = g_vm->AttachCurrentThread(env, &args);
    // ART may still have renamed it (an empty name, or a VM that names attached threads itself): put it back.
    if (r == JNI_OK && name[0]) {
        char now[16] = {};
        if (::pthread_getname_np(::pthread_self(), now, sizeof(now)) == 0 && std::strcmp(now, name) != 0) {
            ::pthread_setname_np(::pthread_self(), name);
        }
    }
    return r;
}

// A thread attached here for good (the haptics caller, called often) is detached when it exits: ART aborts the
// process when an attached thread ends without DetachCurrentThread. Until 2026-12-09 only the mixer thread was
// expected here, but any game thread that plays a haptic pattern reaches this.
void detach_at_thread_exit(void*) {
    if (g_vm) g_vm->DetachCurrentThread();
}
bool attach_until_thread_exit(JNIEnv** env) {
    static pthread_key_t s_key;
    static const bool s_key_ok = ::pthread_key_create(&s_key, &detach_at_thread_exit) == 0;
    if (!s_key_ok) return false;  // never stay attached without a way to detach
    if (attach_keeping_name(env) != JNI_OK) return false;
    ::pthread_setspecific(s_key, reinterpret_cast<void*>(1));  // non-null: the destructor runs at thread exit
    return true;
}

void haptics_to_vibrator(int left, int right, int duration_ms) {
    if (!g_vm || !g_jni_class || !g_vibrate) return;
    JNIEnv* env = nullptr;
    if (g_vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) {
        if (!attach_until_thread_exit(&env)) return;
    }
    env->CallStaticVoidMethod(g_jni_class, g_vibrate, static_cast<jint>(left), static_cast<jint>(right),
                              static_cast<jint>(duration_ms));
    if (env->ExceptionCheck()) env->ExceptionClear();
}

// A link the game asks the system to open (-[NSWorkspace openURL:]) -> MachlatorJni.openUrl(url): the phone's browser.
// Called on whatever game thread asked; a thread that is not attached to the VM is attached for the call and detached
// after it (an attached thread may not exit).
jmethodID g_open_url = nullptr;

bool open_url_in_browser(const char* url);  // below: it needs run_on_jni_stack

// --- The game's network (runtime/frameworks/host_net.hpp) -> HostNet.kt ---------------------------------------------
// Called on the runtime's connection threads and on the game's own network threads (SecTrust): a thread that is not
// attached to the VM is attached for the call and detached after it (an attached thread may not exit).
jclass g_hostnet_cls = nullptr;
jmethodID g_hostnet_perform = nullptr;
jmethodID g_hostnet_verify = nullptr;
jfieldID g_res_status = nullptr, g_res_url = nullptr, g_res_names = nullptr, g_res_values = nullptr,
         g_res_body = nullptr, g_res_error = nullptr, g_res_message = nullptr;

class VmThread {
public:
    VmThread() {
        if (!g_vm) return;
        if (g_vm->GetEnv(reinterpret_cast<void**>(&env_), JNI_VERSION_1_6) == JNI_OK) return;
        // Under the thread's own name: a game thread must not come out of a network call renamed (attach_keeping_name).
        if (attach_keeping_name(&env_) == JNI_OK) {
            attached_ = true;
        } else {
            env_ = nullptr;
        }
    }
    ~VmThread() {
        if (attached_) g_vm->DetachCurrentThread();
    }
    JNIEnv* env() const { return env_; }

private:
    JNIEnv* env_ = nullptr;
    bool attached_ = false;
};

jbyteArray to_bytes(JNIEnv* env, const void* p, size_t n) {
    jbyteArray a = env->NewByteArray(static_cast<jsize>(n));
    if (a && n) env->SetByteArrayRegion(a, 0, static_cast<jsize>(n), static_cast<const jbyte*>(p));
    return a;
}
jbyteArray to_bytes(JNIEnv* env, const std::string& s) { return to_bytes(env, s.data(), s.size()); }
jobjectArray to_byte_arrays(JNIEnv* env, const std::vector<std::vector<uint8_t>>& list) {
    jclass ba = env->FindClass("[B");
    jobjectArray a = env->NewObjectArray(static_cast<jsize>(list.size()), ba, nullptr);
    for (size_t i = 0; a && i < list.size(); ++i) {
        jbyteArray b = to_bytes(env, list[i].data(), list[i].size());
        env->SetObjectArrayElement(a, static_cast<jsize>(i), b);
        env->DeleteLocalRef(b);
    }
    return a;
}
std::string string_field(JNIEnv* env, jobject o, jfieldID f) {
    auto s = static_cast<jstring>(env->GetObjectField(o, f));
    std::string out = jstring_to_std(env, s);
    if (s) env->DeleteLocalRef(s);
    return out;
}

bool on_pthread_stack() {
    pthread_attr_t attr;
    if (::pthread_getattr_np(::pthread_self(), &attr) != 0) return false;
    void* base = nullptr;
    size_t size = 0;
    const int rc = ::pthread_attr_getstack(&attr, &base, &size);
    ::pthread_attr_destroy(&attr);
    if (rc != 0 || !base || size <= (128u << 10)) return false;
    const uintptr_t sp = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
    const uintptr_t lo = reinterpret_cast<uintptr_t>(base);
    return sp >= lo + (128u << 10) && sp < lo + size;
}

// Guest main() runs on an mmap'd 64 MiB stack (mlr_call_on_stack), outside the JVM thread's OS stack bounds.
// Calling into ART directly from that stack triggers an immediate StackOverflowError before Kotlin's try/catch runs.
template <typename Fn>
void run_on_jni_stack(Fn&& fn) {
    if (on_pthread_stack()) {
        fn();
        return;
    }
    std::thread([&] { fn(); }).join();
}

std::string take_jni_exception(JNIEnv* env) {
    jthrowable exc = env->ExceptionOccurred();
    if (!exc) return {};
    env->ExceptionClear();
    jclass cls = env->GetObjectClass(exc);
    jmethodID mid = cls ? env->GetMethodID(cls, "toString", "()Ljava/lang/String;") : nullptr;
    auto msg = mid ? static_cast<jstring>(env->CallObjectMethod(exc, mid)) : nullptr;
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        msg = nullptr;
    }
    std::string out = msg ? jstring_to_std(env, msg) : std::string();
    if (msg) env->DeleteLocalRef(msg);
    if (cls) env->DeleteLocalRef(cls);
    env->DeleteLocalRef(exc);
    return out;
}

// The game's main thread runs on the runtime's own stack, where a call into ART fails at once (run_on_jni_stack):
// until 0.3.8 a link opened from there did nothing, and the reason was not logged.
bool open_url_in_browser(const char* url) {
    if (!g_vm || !g_jni_class || !g_open_url || !url) return false;
    bool ok = false;
    run_on_jni_stack([&] {
        VmThread vm;
        JNIEnv* env = vm.env();
        if (!env) return;
        if (jstring s = env->NewStringUTF(url)) {
            ok = env->CallStaticBooleanMethod(g_jni_class, g_open_url, s) == JNI_TRUE;
            if (!env->ExceptionCheck()) env->DeleteLocalRef(s);
        }
        if (env->ExceptionCheck()) {
            const std::string exc = take_jni_exception(env);
            MLR_LOGW("MLR_FW", "openURL: exception: %s", exc.c_str());
            ok = false;
        }
    });
    return ok;
}

// A window of AppKit controls the game shows (frameworks::set_ui_form_sink) -> MachlatorJni.uiForm(json): the launcher
// draws it as a form (UiForms). Called on the game's main thread, which runs on the runtime's own stack.
jmethodID g_ui_form = nullptr;
void ui_form_to_launcher(const char* json) {
    if (!g_vm || !g_jni_class || !g_ui_form) return;
    run_on_jni_stack([&] {
        VmThread vm;
        JNIEnv* env = vm.env();
        if (!env) return;
        if (jstring s = env->NewStringUTF(json ? json : "")) {
            env->CallStaticVoidMethod(g_jni_class, g_ui_form, s);
            if (!env->ExceptionCheck()) env->DeleteLocalRef(s);
        }
        if (env->ExceptionCheck()) {
            const std::string exc = take_jni_exception(env);
            MLR_LOGW("MLR_FW", "uiForm: exception: %s", exc.c_str());
        }
    });
}

// The game ended after asking for another app (game::set_relaunch_sink) -> MachlatorJni.relaunch(file): the launcher
// starts that app. Called on the thread that ends the process, right before it ends.
jmethodID g_relaunch = nullptr;

void relaunch_through_launcher(const char* request_file) {
    if (!g_vm || !g_jni_class || !g_relaunch || !request_file) return;
    run_on_jni_stack([&] {
        VmThread vm;
        JNIEnv* env = vm.env();
        if (!env) return;
        if (jstring s = env->NewStringUTF(request_file)) {
            env->CallStaticVoidMethod(g_jni_class, g_relaunch, s);
            if (!env->ExceptionCheck()) env->DeleteLocalRef(s);
        }
        if (env->ExceptionCheck()) {
            const std::string exc = take_jni_exception(env);
            MLR_LOGW("MLR_RUN", "relaunch: exception: %s", exc.c_str());
        }
    });
}

void host_http_impl(const machlator::frameworks::HostHttpRequest& req, machlator::frameworks::HostHttpResponse& resp) {
    VmThread vm;
    JNIEnv* env = vm.env();
    if (!env || !g_hostnet_perform) {
        resp.error = -1009;
        resp.message = "the network bridge is not available";
        return;
    }
    if (env->PushLocalFrame(64) != 0) {
        env->ExceptionClear();
        resp.error = -1;
        resp.message = "out of JNI references";
        return;
    }
    std::vector<std::vector<uint8_t>> names, values;
    for (const auto& [k, v] : req.headers) {
        names.emplace_back(k.begin(), k.end());
        values.emplace_back(v.begin(), v.end());
    }
    jobject r = env->CallStaticObjectMethod(
        g_hostnet_cls, g_hostnet_perform, to_bytes(env, req.method), to_bytes(env, req.url), to_byte_arrays(env, names),
        to_byte_arrays(env, values), req.body.empty() ? nullptr : to_bytes(env, req.body.data(), req.body.size()),
        static_cast<jint>(req.timeout_ms), static_cast<jboolean>(req.follow_redirects ? JNI_TRUE : JNI_FALSE),
        static_cast<jlong>(reinterpret_cast<intptr_t>(req.progress.get())));
    if (env->ExceptionCheck() || !r) {
        const std::string exc = take_jni_exception(env);
        if (!exc.empty()) MLR_LOGW("MLR_NET", "HostNet.perform exception: %s", exc.c_str());
        resp.error = -1;
        resp.message = exc.empty() ? "the network bridge failed" : exc;
        env->PopLocalFrame(nullptr);
        return;
    }
    resp.status = env->GetIntField(r, g_res_status);
    resp.error = env->GetIntField(r, g_res_error);
    resp.url = string_field(env, r, g_res_url);
    resp.message = string_field(env, r, g_res_message);
    auto hn = static_cast<jobjectArray>(env->GetObjectField(r, g_res_names));
    auto hv = static_cast<jobjectArray>(env->GetObjectField(r, g_res_values));
    const jsize count = hn && hv ? std::min(env->GetArrayLength(hn), env->GetArrayLength(hv)) : 0;
    for (jsize i = 0; i < count; ++i) {
        auto k = static_cast<jstring>(env->GetObjectArrayElement(hn, i));
        auto v = static_cast<jstring>(env->GetObjectArrayElement(hv, i));
        resp.headers.emplace_back(jstring_to_std(env, k), jstring_to_std(env, v));
        env->DeleteLocalRef(k);
        env->DeleteLocalRef(v);
    }
    if (auto body = static_cast<jbyteArray>(env->GetObjectField(r, g_res_body))) {
        const jsize n = env->GetArrayLength(body);
        resp.body.resize(static_cast<size_t>(n));
        if (n) env->GetByteArrayRegion(body, 0, n, reinterpret_cast<jbyte*>(resp.body.data()));
    }
    env->PopLocalFrame(nullptr);
}

void host_http(const machlator::frameworks::HostHttpRequest& req, machlator::frameworks::HostHttpResponse& resp) {
    run_on_jni_stack([&] { host_http_impl(req, resp); });
}

bool host_trust_impl(const machlator::frameworks::HostTrustQuery& q, std::string& why) {
    VmThread vm;
    JNIEnv* env = vm.env();
    if (!env || !g_hostnet_verify) {
        why = "the certificate check bridge is not available";
        return false;
    }
    if (env->PushLocalFrame(32) != 0) {
        env->ExceptionClear();
        why = "out of JNI references";
        return false;
    }
    auto r = static_cast<jstring>(env->CallStaticObjectMethod(
        g_hostnet_cls, g_hostnet_verify, to_byte_arrays(env, q.chain), to_bytes(env, q.host),
        to_byte_arrays(env, q.anchors), static_cast<jboolean>(q.anchors_only)));
    bool ok = false;
    if (env->ExceptionCheck()) {
        const std::string exc = take_jni_exception(env);
        if (!exc.empty()) MLR_LOGW("MLR_NET", "HostNet.verifyChain exception: %s", exc.c_str());
        why = exc.empty() ? "the certificate check failed" : exc;
    } else if (r) {
        why = jstring_to_std(env, r);
        if (!why.empty() && why[0] == '+') {  // trusted: "+<leaf subject> | issued by <issuer> | root <anchor>"
            why.erase(0, 1);
            ok = true;
        }
    } else {
        why = "trusted";
        ok = true;
    }
    env->PopLocalFrame(nullptr);
    return ok;
}

bool host_trust(const machlator::frameworks::HostTrustQuery& q, std::string& why) {
    bool ok = false;
    run_on_jni_stack([&] { ok = host_trust_impl(q, why); });
    return ok;
}

}  // namespace

extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetHostNet(JNIEnv* env, jclass /*clazz*/, jboolean on) {
    if (on != JNI_TRUE) {
        machlator::frameworks::set_host_net(nullptr, nullptr);
        return;
    }
    if (!g_vm) env->GetJavaVM(&g_vm);
    if (!g_hostnet_cls) {
        // Looked up here, on a thread of the app's class loader: threads attached later see only the system classes.
        jclass c = env->FindClass("com/K1rAQu/Machlator/HostNet");
        jclass rc = env->FindClass("com/K1rAQu/Machlator/HostNet$Result");
        if (c && rc) {
            g_hostnet_perform = env->GetStaticMethodID(
                c, "perform", "([B[B[[B[[B[BIZJ)Lcom/K1rAQu/Machlator/HostNet$Result;");
            g_hostnet_verify = env->GetStaticMethodID(c, "verifyChain", "([[B[B[[BZ)Ljava/lang/String;");
            g_res_status = env->GetFieldID(rc, "status", "I");
            g_res_url = env->GetFieldID(rc, "url", "Ljava/lang/String;");
            g_res_names = env->GetFieldID(rc, "names", "[Ljava/lang/String;");
            g_res_values = env->GetFieldID(rc, "values", "[Ljava/lang/String;");
            g_res_body = env->GetFieldID(rc, "body", "[B");
            g_res_error = env->GetFieldID(rc, "error", "I");
            g_res_message = env->GetFieldID(rc, "message", "Ljava/lang/String;");
        }
        if (env->ExceptionCheck() || !g_hostnet_perform || !g_hostnet_verify || !g_res_message) {
            env->ExceptionClear();
            g_hostnet_perform = nullptr;
            g_hostnet_verify = nullptr;
            MLR_LOGE("MLR_NET", "HostNet not found: the game gets no network");
            machlator::frameworks::set_host_net(nullptr, nullptr);
            return;
        }
        g_hostnet_cls = static_cast<jclass>(env->NewGlobalRef(c));
    }
    machlator::frameworks::set_host_net(&host_http, &host_trust);
}

// HostNet.perform, while it reads an answer's body: how far it has come (HostHttpProgress of the request it runs, alive
// for as long as that call; 0 = nobody asked).
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeHttpProgress(JNIEnv* /*env*/, jclass /*clazz*/, jlong handle, jlong received,
                                                          jlong expected) {
    auto* p = reinterpret_cast<machlator::frameworks::HostHttpProgress*>(static_cast<intptr_t>(handle));
    if (!p) return;
    p->expected.store(static_cast<int64_t>(expected), std::memory_order_relaxed);
    p->received.store(static_cast<int64_t>(received), std::memory_order_relaxed);
}

extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetDiscordStub(JNIEnv* /*env*/, jclass /*clazz*/, jboolean on) {
    g_discord_stub = (on == JNI_TRUE);
}

extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetSteamDrmFree(JNIEnv* /*env*/, jclass /*clazz*/, jboolean on) {
    g_steam_drm_free = (on == JNI_TRUE);
}

extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetHdrOutput(JNIEnv* /*env*/, jclass /*clazz*/, jboolean on) {
    g_hdr_output = (on == JNI_TRUE);
    machlator::game::set_hdr_output_setting(g_hdr_output);  // the overlay's switch while the game runs
}

// Before nativeRunGame and while the game runs. False: the running copy of the game does not allow it.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetGameGamepad(JNIEnv* /*env*/, jclass /*clazz*/, jboolean on) {
    g_game_gamepad = (on == JNI_TRUE);
    machlator::game::GameProfile* profile = machlator::game::active_profile();
    return !profile || profile->set_own_gamepad(g_game_gamepad) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetMacAddress(JNIEnv* env, jclass /*clazz*/, jstring address) {
    g_mac_address = jstring_to_std(env, address);
}

// The console variables of the game's settings for an Unreal game (runtime/engines/ue4: apply_user_cvars reads
// MACHLATOR_UE_PROFILE_CVARS when the engine module registers, before the game's code runs).
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetUeCvars(JNIEnv* env, jclass /*clazz*/, jstring lines) {
    const std::string text = jstring_to_std(env, lines);
    if (text.empty()) {
        ::unsetenv("MACHLATOR_UE_PROFILE_CVARS");
    } else {
        ::setenv("MACHLATOR_UE_PROFILE_CVARS", text.c_str(), 1);
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetIndexedDrawSplit(JNIEnv* /*env*/, jclass /*clazz*/, jint mode) {
    g_split_indexed_draws = (mode == 1 || mode == 2) ? static_cast<uint32_t>(mode) : 0;
}

extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetVibrator(JNIEnv* env, jclass clazz, jboolean present) {
    if (present != JNI_TRUE) {
        machlator::frameworks::set_haptics_sink(nullptr);
        return;
    }
    if (!g_vm) env->GetJavaVM(&g_vm);
    if (!g_jni_class) g_jni_class = static_cast<jclass>(env->NewGlobalRef(clazz));
    if (!g_vibrate) g_vibrate = env->GetStaticMethodID(g_jni_class, "vibrate", "(III)V");
    if (env->ExceptionCheck()) env->ExceptionClear();
    machlator::frameworks::set_haptics_sink(g_vibrate ? &haptics_to_vibrator : nullptr);
}

extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetUrlOpener(JNIEnv* env, jclass clazz, jboolean present) {
    if (present != JNI_TRUE) {
        machlator::frameworks::set_open_url_sink(nullptr);
        return;
    }
    if (!g_vm) env->GetJavaVM(&g_vm);
    if (!g_jni_class) g_jni_class = static_cast<jclass>(env->NewGlobalRef(clazz));
    if (!g_open_url) g_open_url = env->GetStaticMethodID(g_jni_class, "openUrl", "(Ljava/lang/String;)Z");
    if (env->ExceptionCheck()) env->ExceptionClear();
    machlator::frameworks::set_open_url_sink(g_open_url ? &open_url_in_browser : nullptr);
}

extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetUiFormSink(JNIEnv* env, jclass clazz, jboolean present) {
    if (present != JNI_TRUE) {
        machlator::frameworks::set_ui_form_sink(nullptr);
        return;
    }
    if (!g_vm) env->GetJavaVM(&g_vm);
    if (!g_jni_class) g_jni_class = static_cast<jclass>(env->NewGlobalRef(clazz));
    if (!g_ui_form) g_ui_form = env->GetStaticMethodID(g_jni_class, "uiForm", "(Ljava/lang/String;)V");
    if (env->ExceptionCheck()) env->ExceptionClear();
    machlator::frameworks::set_ui_form_sink(g_ui_form ? &ui_form_to_launcher : nullptr);
}

// What the player did in the form (UiForms): acted on in the game's main thread. The text of a password field passes
// here too: it is not logged.
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeUiFormEvent(JNIEnv* env, jclass, jint id, jint kind, jstring text, jdouble number) {
    const std::string t = text ? jstring_to_std(env, text) : std::string();
    machlator::frameworks::ui_form_event(static_cast<int>(id), static_cast<int>(kind), t.c_str(), static_cast<double>(number));
}

extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetRelaunchSink(JNIEnv* env, jclass clazz, jboolean present) {
    if (present != JNI_TRUE) {
        machlator::game::set_relaunch_sink(nullptr);
        return;
    }
    if (!g_vm) env->GetJavaVM(&g_vm);
    if (!g_jni_class) g_jni_class = static_cast<jclass>(env->NewGlobalRef(clazz));
    if (!g_relaunch) g_relaunch = env->GetStaticMethodID(g_jni_class, "relaunch", "(Ljava/lang/String;)V");
    if (env->ExceptionCheck()) env->ExceptionClear();
    machlator::game::set_relaunch_sink(g_relaunch ? &relaunch_through_launcher : nullptr);
}

extern "C" JNIEXPORT jint JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeRunGame(
    JNIEnv* env,
    jclass /*clazz*/,
    jobject surface,
    jint width,
    jint height,
    jstring game_root,
    jstring data_dir,
    jstring log_path,
    jint alarm_seconds,
    jboolean debug_log,
    jboolean shader_debug,
    jboolean pso_warmup_only,
    jstring vk_driver_dir,
    jstring vk_driver_lib,
    jstring tu_debug,
    jint gpu_turbo,
    jint startup_build,
    jboolean perf_diagnostics,
    jstring tu_autotune_algo,
    jstring ir3_shader_debug,
    jstring lsfg_dll,
    jint frame_gen,
    jint fg_flow_percent,
    jboolean fg_performance,
    jfloat display_hz,
    jint ab_flags,
    jboolean gpu_breadcrumbs,
    jstring profile_id,
    jstring app_bundle_dir,
    jstring exe_path,
    jstring bundle_id) {
    ANativeWindow* window = surface ? ANativeWindow_fromSurface(env, surface) : nullptr;

    machlator::game::RunnerConfig cfg;
    cfg.profile_id = jstring_to_std(env, profile_id);
    cfg.app_bundle_dir = jstring_to_std(env, app_bundle_dir);
    cfg.exe_path = jstring_to_std(env, exe_path);
    cfg.bundle_id = jstring_to_std(env, bundle_id);
    cfg.game_root = jstring_to_std(env, game_root);
    cfg.data_dir = jstring_to_std(env, data_dir);
    cfg.log_file_path = jstring_to_std(env, log_path);
    cfg.window = window;
    cfg.width = width > 0 ? static_cast<uint32_t>(width) : 1920;
    cfg.height = height > 0 ? static_cast<uint32_t>(height) : 1080;
    cfg.alarm_seconds = alarm_seconds > 0 ? static_cast<uint32_t>(alarm_seconds) : 0;
    cfg.run_loop_max_ms = (cfg.alarm_seconds > 0) ? 3000 : 0;
    cfg.redirect_stdio_to_log = true;
    cfg.min_log_level = (debug_log == JNI_TRUE) ? machlator::LogLevel::Debug : machlator::LogLevel::Info;
    cfg.shader_debug = (shader_debug == JNI_TRUE);
    cfg.pso_warmup_only = (pso_warmup_only == JNI_TRUE);
    cfg.vk_driver_dir = jstring_to_std(env, vk_driver_dir);
    cfg.vk_driver_lib = jstring_to_std(env, vk_driver_lib);
    cfg.tu_debug = jstring_to_std(env, tu_debug);
    cfg.tu_autotune_algo = jstring_to_std(env, tu_autotune_algo);
    cfg.ir3_shader_debug = jstring_to_std(env, ir3_shader_debug);
    cfg.gpu_turbo = (gpu_turbo >= machlator::gfx::vk::kGpuTurboOff && gpu_turbo <= machlator::gfx::vk::kGpuTurboKeepAwake)
                        ? static_cast<int>(gpu_turbo)
                        : machlator::gfx::vk::kGpuTurboOff;
    cfg.startup_build = startup_build;
    cfg.perf_diagnostics = (perf_diagnostics == JNI_TRUE);
    cfg.gpu_breadcrumbs = (gpu_breadcrumbs == JNI_TRUE);
    cfg.discord_stub = g_discord_stub;
    cfg.steam_drm_free = g_steam_drm_free;
    cfg.hdr_output = g_hdr_output;
    cfg.mac_address = g_mac_address;
    cfg.game_gamepad = g_game_gamepad;
    cfg.split_indexed_draws = g_split_indexed_draws;
    cfg.lsfg_dll = jstring_to_std(env, lsfg_dll);
    cfg.frame_gen = (frame_gen == 2 || frame_gen == 3) ? static_cast<uint32_t>(frame_gen) : 0;
    cfg.fg_flow_percent = fg_flow_percent >= 25 && fg_flow_percent <= 100 ? static_cast<uint32_t>(fg_flow_percent) : 50;
    cfg.fg_performance = (fg_performance == JNI_TRUE);
    cfg.display_hz = display_hz;
    cfg.ab_flags = static_cast<uint32_t>(ab_flags) & machlator::game::RunnerConfig::kAbKnown;

    // The phone's language and region (java.util.Locale.getDefault(), a BCP 47 tag such as "ru-RU") for the game's
    // NSLocale / CFLocale: the runtime reads it from MACHLATOR_LOCALE and knows nothing of Java.
    if (jclass locale_cls = env->FindClass("java/util/Locale")) {
        jmethodID get_default = env->GetStaticMethodID(locale_cls, "getDefault", "()Ljava/util/Locale;");
        jmethodID to_tag = env->GetMethodID(locale_cls, "toLanguageTag", "()Ljava/lang/String;");
        jobject loc = get_default ? env->CallStaticObjectMethod(locale_cls, get_default) : nullptr;
        auto tag = (loc && to_tag) ? static_cast<jstring>(env->CallObjectMethod(loc, to_tag)) : nullptr;
        if (env->ExceptionCheck()) env->ExceptionClear();
        if (tag) setenv("MACHLATOR_LOCALE", jstring_to_std(env, tag).c_str(), 1);
    }

    int ret = machlator::game::run_game(cfg);

    if (window) {
        ANativeWindow_release(window);
    }
    return static_cast<jint>(ret);
}

// The game library's question "is there a profile for this bundle?": the profile's id for a CFBundleIdentifier, ""
// when none is built in. Callable in the launcher process (nothing of the runtime is started).
extern "C" JNIEXPORT jstring JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeProfileForBundle(JNIEnv* env, jclass /*clazz*/, jstring bundle_id) {
    machlator::game::GameProfile* profile = machlator::game::find_profile(jstring_to_std(env, bundle_id));
    return env->NewStringUTF(profile ? profile->id() : "");
}

extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeGetPerfStats(
    JNIEnv* env,
    jclass /*clazz*/,
    jlongArray out_stats) {
    const jsize n = out_stats ? env->GetArrayLength(out_stats) : 0;
    if (n < 4) return;
    machlator::gfx::metal::MetalPerfStats ps{};
    machlator::gfx::metal::get_perf_stats(ps);
    jlong vals[7] = {
        static_cast<jlong>(ps.fps_x10),
        static_cast<jlong>(ps.total_frames),
        static_cast<jlong>(ps.draws_per_sec),
        static_cast<jlong>(ps.gpu_busy_ns),        // [3] cumulative GPU busy time from timestamps, ns
        static_cast<jlong>(ps.generated_frames),   // [4] frames added by frame generation (cumulative)
        static_cast<jlong>(ps.gpu_fault_stubs),    // [5] shaders running as stubs after GPU faults
        static_cast<jlong>(ps.gpu_queue_busy_ns),  // [6] cumulative GPU busy time seen from the CPU, ns (always)
    };
    env->SetLongArrayRegion(out_stats, 0, n < 7 ? n : 7, vals);
}

// Full-HUD "Pipelines" row: numbers into out (layout in MachlatorJni.nativeGetPipelineStats), the name of the last
// pipeline compiled from scratch as the result.
extern "C" JNIEXPORT jstring JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeGetPipelineStats(JNIEnv* env, jclass /*clazz*/, jlongArray out) {
    machlator::gfx::metal::PipelineHudStats s{};
    machlator::gfx::metal::get_pipeline_hud_stats(s);
    const jsize n = out ? env->GetArrayLength(out) : 0;
    jlong vals[12] = {
        s.building_gfx, s.building_cs, static_cast<jlong>(s.queue_urgent), static_cast<jlong>(s.queue_background),
        static_cast<jlong>(s.done_cached), static_cast<jlong>(s.done_compiled), static_cast<jlong>(s.translated),
        static_cast<jlong>(s.waits), static_cast<jlong>(s.wait_ns), static_cast<jlong>(s.skips), s.last_ms_x10,
        static_cast<jlong>(machlator::gfx::metal::pipelines_holding_frame()),
    };
    if (n > 0) env->SetLongArrayRegion(out, 0, n < 12 ? n : 12, vals);
    return env->NewStringUTF(s.last_name);
}

// On-screen controller -> virtual GCController (runtime/frameworks). Sticks: -1..1 with +y up.
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetGamepadState(
    JNIEnv* /*env*/,
    jclass /*clazz*/,
    jint buttons,
    jfloat lx,
    jfloat ly,
    jfloat rx,
    jfloat ry,
    jfloat lt,
    jfloat rt) {
    machlator::frameworks::VirtualGamepadState st;
    st.buttons = static_cast<uint32_t>(buttons);
    st.lx = lx;
    st.ly = ly;
    st.rx = rx;
    st.ry = ry;
    st.lt = lt;
    st.rt = rt;
    machlator::frameworks::set_virtual_gamepad_state(st);
}

// The player has a controller: a real one is connected, or the layout on the screen is a gamepad.
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetControllerPresent(JNIEnv* /*env*/, jclass /*clazz*/, jboolean present) {
    machlator::frameworks::set_gamepad_present(present == JNI_TRUE);
}

// Whether the game reads controllers: its profile knows, or it has shown so far that it does (core/controller_use.hpp).
extern "C" JNIEXPORT jboolean JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeGameReadsControllers(JNIEnv* /*env*/, jclass /*clazz*/) {
    if (const machlator::game::GameProfile* profile = machlator::game::active_profile()) {
        if (const int known = profile->reads_controllers(); known >= 0) return known ? JNI_TRUE : JNI_FALSE;
    }
    return machlator::game_reads_controllers() || machlator::frameworks::gc_gamepad_read_by_game() ? JNI_TRUE : JNI_FALSE;
}

// Touch scheme (TouchControlsView) -> AppKit mouse / keyboard events for the game's GameView (runtime/frameworks).
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeMouseMove(JNIEnv* /*env*/, jclass /*clazz*/, jfloat dx, jfloat dy) {
    machlator::frameworks::push_mouse_move_relative(dx, dy);
}

extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeMouseMoveTo(JNIEnv* /*env*/, jclass /*clazz*/, jfloat nx, jfloat ny) {
    machlator::frameworks::push_mouse_move_absolute(nx, ny);
}

// The mouse mode's pointer: its place and the mouse's own motion, in parts of the game view.
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeMousePointer(
    JNIEnv* /*env*/, jclass /*clazz*/, jfloat nx, jfloat ny, jfloat dnx, jfloat dny) {
    machlator::frameworks::push_mouse_pointer(nx, ny, dnx, dny);
}

// Where the game put the free cursor since the last call: x in the high 32 bits, y in the low ones (floats), -1 = nowhere.
extern "C" JNIEXPORT jlong JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeTakeCursorWarp(JNIEnv* /*env*/, jclass /*clazz*/) {
    float p[2];
    if (!machlator::frameworks::take_cursor_warp(p[0], p[1])) return -1;
    uint32_t b[2];
    std::memcpy(b, p, sizeof(b));
    return static_cast<jlong>((static_cast<uint64_t>(b[0]) << 32) | b[1]);
}

extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeMouseButton(JNIEnv* /*env*/, jclass /*clazz*/, jint button, jboolean down) {
    machlator::frameworks::push_mouse_button(static_cast<int>(button), down == JNI_TRUE);
}

extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeMouseScroll(JNIEnv* /*env*/, jclass /*clazz*/, jfloat dx, jfloat dy) {
    machlator::frameworks::push_mouse_scroll(dx, dy);
}

extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeKey(JNIEnv* /*env*/, jclass /*clazz*/, jint mac_key_code, jboolean down) {
    machlator::frameworks::push_key(static_cast<uint16_t>(mac_key_code), down == JNI_TRUE);
}

// A key of a connected keyboard: the character it types in the phone's layout (0: none) and whether it repeats.
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeHardwareKey(
    JNIEnv* /*env*/, jclass /*clazz*/, jint mac_key_code, jboolean down, jint character, jboolean repeat) {
    machlator::frameworks::push_key(static_cast<uint16_t>(mac_key_code), down == JNI_TRUE,
                                    static_cast<uint32_t>(character), repeat == JNI_TRUE);
}

// Text committed by the Android keyboard (InputConnection.commitText): any script, one key press per character.
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeText(JNIEnv* env, jclass /*clazz*/, jstring text) {
    if (!text) return;
    const char* utf = env->GetStringUTFChars(text, nullptr);
    if (!utf) return;
    // GetStringUTFChars gives modified UTF-8 (characters outside the BMP as two 3-byte surrogates): rebuild them.
    std::string s(utf);
    env->ReleaseStringUTFChars(text, utf);
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const auto b = [&](size_t k) { return static_cast<uint8_t>(s[k]); };
        if (i + 5 < s.size() && b(i) == 0xED && (b(i + 1) & 0xF0) == 0xA0 && b(i + 3) == 0xED &&
            (b(i + 4) & 0xF0) == 0xB0) {
            const uint32_t hi = 0xD000 | ((b(i + 1) & 0x3F) << 6) | (b(i + 2) & 0x3F);
            const uint32_t lo = 0xD000 | ((b(i + 4) & 0x3F) << 6) | (b(i + 5) & 0x3F);
            const uint32_t cp = 0x10000 + ((hi - 0xD800) << 10) + (lo - 0xDC00);
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            i += 6;
        } else {
            out.push_back(s[i++]);
        }
    }
    machlator::frameworks::push_text(out);
}

extern "C" JNIEXPORT jint JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeGetCursorMode(JNIEnv* /*env*/, jclass /*clazz*/) {
    return static_cast<jint>(machlator::frameworks::cursor_mode());
}

// The game hid the system pointer: the arrow of the controls' mouse mode fades (ControlsView.syncPointer).
extern "C" JNIEXPORT jboolean JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeIsCursorHidden(JNIEnv* /*env*/, jclass /*clazz*/) {
    return machlator::frameworks::cursor_hidden() ? JNI_TRUE : JNI_FALSE;
}

// The game's swapchain is HDR10 now: GameActivity switches its window to the HDR color mode while it is.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeIsHdrOutput(JNIEnv* /*env*/, jclass /*clazz*/) {
    return machlator::gfx::metal::hdr_output_on() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetAppFocused(JNIEnv* /*env*/, jclass /*clazz*/, jboolean focused) {
    machlator::frameworks::set_app_focused(focused == JNI_TRUE);
    // In the background the process may be killed at any time: write out what the pipeline cache gained.
    if (focused != JNI_TRUE) {
        machlator::gfx::metal::on_app_background();
        machlator::vfs::flush();  // a game run from a PC: which cache blocks are present
    }
}

// Android onTrimMemory: the runtime gives back GPU memory it holds without using (docs/runtime-audit.md V1).
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeTrimMemory(JNIEnv* /*env*/, jclass /*clazz*/, jint level) {
    machlator::gfx::metal::on_memory_trim(static_cast<int>(level));
}

// The game panel's Debug "Frame probe": the next frame is probed (works without the Debug tab's diagnostics).
extern "C" JNIEXPORT jboolean JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeRequestFrameProbe(JNIEnv* env, jclass /*clazz*/, jstring label,
                                                               jstring log_dir) {
    auto get = [env](jstring s) {
        std::string out;
        if (!s) return out;
        if (const char* c = env->GetStringUTFChars(s, nullptr)) {
            out = c;
            env->ReleaseStringUTFChars(s, c);
        }
        return out;
    };
    return machlator::gfx::metal::request_frame_probe(get(label), get(log_dir)) ? JNI_TRUE : JNI_FALSE;
}

// The player quits: the game is asked to end (frameworks::request_app_quit); nativeQuitState() is 2 when it has.
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeRequestQuit(JNIEnv* /*env*/, jclass /*clazz*/) {
    machlator::frameworks::request_app_quit();
}
extern "C" JNIEXPORT jint JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeQuitState(JNIEnv* /*env*/, jclass /*clazz*/) {
    return static_cast<jint>(machlator::frameworks::app_quit_state());
}

// Orderly exit (Back twice, or the game returned): pipeline cache and log reach the disk before the launcher kills
// the process. Blocks for the duration of the cache write; call it off the UI thread.
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeShutdown(JNIEnv* /*env*/, jclass /*clazz*/) {
    machlator::gfx::metal::shutdown_flush();
    machlator::vfs::flush();
}

// --- In-game settings panel: values changed while the game runs ---------------------------------------------------


// What runs the game's MetalFX temporal upscaler: 1 = SGSR 2, 2 = FSR 3.1 (also for any other value), 3 = FSR 4
// (FSR 3.1 + the INT8 network). Before or while the game runs.
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetMtlfxUpscaler(JNIEnv* /*env*/, jclass /*clazz*/, jint impl) {
    machlator::gfx::metal::set_mtlfx_upscaler(static_cast<uint32_t>(impl));
}

// The present-time spatial upscaler of a game without a MetalFX upscaler: 0 = bilinear, 1 = AMD FSR 1, 2 = SGSR 1;
// sharpness in percent. Before or while the game runs.
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetPresentUpscaler(JNIEnv* /*env*/, jclass /*clazz*/, jint mode,
                                                                 jint sharpness_pct) {
    machlator::gfx::metal::set_present_upscaler(mode >= 1 && mode <= 2 ? static_cast<uint32_t>(mode) : 0u,
                                                static_cast<float>(sharpness_pct) / 100.0f);
}

// What the last present really did: layout in MachlatorJni.nativeGetPictureState.
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeGetPictureState(JNIEnv* env, jclass /*clazz*/, jintArray out) {
    const machlator::gfx::metal::PictureState s = machlator::gfx::metal::picture_state();
    const jint vals[7] = {static_cast<jint>(s.upscaler), static_cast<jint>(s.frame_w),  static_cast<jint>(s.frame_h),
                          static_cast<jint>(s.screen_w), static_cast<jint>(s.screen_h), static_cast<jint>(s.scene_w),
                          static_cast<jint>(s.scene_h)};
    if (out && env->GetArrayLength(out) >= 7) env->SetIntArrayRegion(out, 0, 7, vals);
}

// FSR 4's network: the package the launcher installed ("" = none) and the benchmark mode (random weights, picture
// unchanged). Before or while the game runs; the package is read and checked at once (MLR_FSR4 lines).
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetFsr4(JNIEnv* env, jclass /*clazz*/, jstring path, jboolean benchmark) {
    std::string p;
    if (path) {
        const char* c = env->GetStringUTFChars(path, nullptr);
        if (c) {
            p = c;
            env->ReleaseStringUTFChars(path, c);
        }
    }
    machlator::gfx::nn::set_config(p, benchmark == JNI_TRUE);
}

// Why FSR 4 fell back to FSR 3.1 the last time ("" while it runs or was not asked for).
extern "C" JNIEXPORT jstring JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeGetFsr4Reason(JNIEnv* env, jclass /*clazz*/) {
    const machlator::gfx::nn::Status st = machlator::gfx::nn::status();
    return env->NewStringUTF(st.state == machlator::gfx::nn::kStateFallback ? st.reason.c_str() : "");
}

// out[0] = 1 when the game used the MetalFX temporal upscaler within the last 2 s, out[1] = implementation that ran
// (0 basic passes, 1 SGSR 2, 2 FSR 3.1, 3 FSR 4), out[2..5] = its frame width, height -> output width, height. With room for 9:
// out[6] = FSR 4 state (0 not running, 1 the network runs, 2 fell back to FSR 3.1: nativeGetFsr4Reason), out[7] = the
// network's GPU time in microseconds (recent average, 0 = not measured yet), out[8] = conv path (0 not chosen yet /
// calibrating, 1 dot = OpSDot, 2 plain); + 16 when the weights are the benchmark's random ones.
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeGetMtlfxState(JNIEnv* env, jclass /*clazz*/, jintArray out) {
    if (!out || env->GetArrayLength(out) < 6) return;
    machlator::gfx::metal::MtlfxUpscaleState st;
    machlator::gfx::metal::get_mtlfx_upscale_state(st);
    const jint vals[6] = {
        st.active ? 1 : 0,          static_cast<jint>(st.impl),  static_cast<jint>(st.in_w),
        static_cast<jint>(st.in_h), static_cast<jint>(st.out_w), static_cast<jint>(st.out_h),
    };
    env->SetIntArrayRegion(out, 0, 6, vals);
    if (env->GetArrayLength(out) < 9) return;
    const machlator::gfx::nn::Status nn = machlator::gfx::nn::status();
    const jint nv[3] = {static_cast<jint>(nn.state), static_cast<jint>(nn.avg_us),
                        static_cast<jint>(nn.path + (nn.benchmark ? 16 : 0))};
    env->SetIntArrayRegion(out, 6, 3, nv);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetGpuTurbo(JNIEnv* /*env*/, jclass /*clazz*/, jint mode) {
    return machlator::gfx::vk::set_gpu_turbo(static_cast<int>(mode)) ? JNI_TRUE : JNI_FALSE;
}

extern "C" void darwin_set_reported_memory(uint64_t bytes);  // runtime/darwin/darwin_sysctl_env.cpp

// Launcher setting "memory the game sees", in MiB; 0 = the device's real RAM. Call before nativeRunGame.
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetReportedMemoryMb(JNIEnv* /*env*/, jclass /*clazz*/, jint mb) {
    darwin_set_reported_memory(mb > 0 ? static_cast<uint64_t>(mb) << 20 : 0);
}

// The screen the game sees gets another size while it runs (in-game "widescreen" switch).
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetDisplaySize(JNIEnv* /*env*/, jclass /*clazz*/, jint width,
                                                              jint height) {
    if (width > 0 && height > 0) {
        machlator::frameworks::request_display_resize(static_cast<uint32_t>(width), static_cast<uint32_t>(height));
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetFpsLimit(JNIEnv* /*env*/, jclass /*clazz*/, jint fps) {
    machlator::gfx::metal::set_fps_limit(fps > 0 ? static_cast<uint32_t>(fps) : 0);
}

// The refresh rate the game is told its screen has (game settings, "Screen rate for the game"); before nativeRunGame.
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetGameScreenRate(JNIEnv* /*env*/, jclass /*clazz*/, jfloat hz) {
    machlator::frameworks::set_screen_rate(hz);
}

extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetThermalGuard(JNIEnv* /*env*/, jclass /*clazz*/, jboolean on) {
    machlator::gfx::metal::set_thermal_guard(on == JNI_TRUE);
}

// Shader compiling (game settings): 0 fast, 1 balanced, 2 quiet (gfx::metal::compile_gov); before nativeRunGame.
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetCompileMode(JNIEnv* /*env*/, jclass /*clazz*/, jint mode) {
    machlator::gfx::metal::compile_gov::set_mode(mode);
}

// The hottest CPU sensor (GameActivity, every 2 s): the compile governor slows the background compiles by it.
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetCpuTemp(JNIEnv* /*env*/, jclass /*clazz*/, jfloat celsius) {
    machlator::gfx::metal::compile_gov::set_cpu_temp(celsius);
}

// Arguments of the game's store for the next start (game::set_store_args); before nativeRunGame.
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetStoreArgs(JNIEnv* env, jclass /*clazz*/, jobjectArray args) {
    std::vector<std::string> out;
    const jsize n = args ? env->GetArrayLength(args) : 0;
    for (jsize i = 0; i < n; ++i) {
        auto s = static_cast<jstring>(env->GetObjectArrayElement(args, i));
        out.push_back(jstring_to_std(env, s));
        if (s) env->DeleteLocalRef(s);
    }
    machlator::game::set_store_args(std::move(out));
}

// The bundle's launch script as the launcher read it (game::set_launch_script): arguments, "KEY=VALUE" variables and the
// working folder ("" = none); before nativeRunGame.
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetLaunchScript(JNIEnv* env, jclass /*clazz*/, jobjectArray args,
                                                           jobjectArray vars, jstring cwd) {
    auto read = [env](jobjectArray a) {
        std::vector<std::string> out;
        const jsize n = a ? env->GetArrayLength(a) : 0;
        for (jsize i = 0; i < n; ++i) {
            auto s = static_cast<jstring>(env->GetObjectArrayElement(a, i));
            out.push_back(jstring_to_std(env, s));
            if (s) env->DeleteLocalRef(s);
        }
        return out;
    };
    std::vector<std::pair<std::string, std::string>> kv;
    for (const std::string& s : read(vars)) {
        const size_t eq = s.find('=');
        if (eq != std::string::npos && eq > 0) kv.emplace_back(s.substr(0, eq), s.substr(eq + 1));
    }
    machlator::game::set_launch_script(read(args), std::move(kv), jstring_to_std(env, cwd));
}

// "Do not wait for shader compiles" (gfx::metal::set_render_pipelines_no_wait); before or while the game runs.
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetPipelinesNoWait(JNIEnv* /*env*/, jclass /*clazz*/, jboolean on) {
    machlator::gfx::metal::set_render_pipelines_no_wait(on == JNI_TRUE);
}

// Low latency without frame generation (gfx::metal::set_low_latency); before or while the game runs.
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetLowLatency(JNIEnv* /*env*/, jclass /*clazz*/, jboolean on) {
    machlator::gfx::metal::set_low_latency(on == JNI_TRUE);
}

extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetPresentUnlocked(JNIEnv* /*env*/, jclass /*clazz*/, jboolean on) {
    machlator::gfx::metal::set_present_unlocked(on == JNI_TRUE);
}

// The game's own frame generation (gfx::metal::set_game_fg): generator 0 auto, 1 camera, 2 motion vectors, 3 LSFG,
// 4 AMD FSR 3.1. Before or while the game runs.
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetGameFg(JNIEnv* /*env*/, jclass /*clazz*/, jint engine) {
    machlator::gfx::metal::set_game_fg(engine < 0 ? 0u : static_cast<uint32_t>(engine));
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeGetGameFgStatus(JNIEnv* env, jclass /*clazz*/) {
    // ASCII and Cyrillic literals plus ASCII reasons: valid (modified) UTF-8.
    return env->NewStringUTF(machlator::gfx::metal::game_fg_status_text().c_str());
}

// ADPF performance hint session (gfx::vk::perf_hint): 0 = off, 1 = on, 2 = on + prefer power efficiency.
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetAdpf(JNIEnv* /*env*/, jclass /*clazz*/, jint mode) {
    machlator::gfx::vk::perf_hint::configure(mode > 0, mode == 2);
}

// The start screen's "Skip compiling" (metal_runtime_particles.hpp). Nothing outside the stages 1 and 2, nor twice.
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSkipStartupCompiling(JNIEnv* /*env*/, jclass /*clazz*/) {
    machlator::gfx::metal::skip_startup_compiling();
}

// out[0] = stage (gfx::metal::StartupStage, kStartupStageParticles or kStartupStageFirst), out[1] = done, out[2] = total (0 for stages
// without a count).
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeGetStartupProgress(JNIEnv* env, jclass /*clazz*/, jintArray out) {
    if (!out || env->GetArrayLength(out) < 3) return;
    int stage = 0;
    uint32_t done = 0, total = 0;
    machlator::gfx::metal::get_startup_progress(stage, done, total);
    // [3]: the compile governor's heat level (0 cool .. 4 hot) when the array has room for it.
    const jint vals[4] = {stage, static_cast<jint>(done), static_cast<jint>(total),
                          machlator::gfx::metal::compile_gov::level()};
    env->SetIntArrayRegion(out, 0, env->GetArrayLength(out) >= 4 ? 4 : 3, vals);
}

extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeLogLine(JNIEnv* env, jclass /*clazz*/, jstring text) {
    MLR_LOGI("MLR_UI", "%s", jstring_to_std(env, text).c_str());
}

// The game's config variables, through the active game profile (runtime/game/game_profile.hpp; without a profile
// every call reports "not available"). type: 1 bool, 2 int, 3 float (a hint, used only for a variable of an unlisted
// class); mode: 0 = the value itself, 1 = the game's own value times `value`.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeGameVarsReady(JNIEnv* /*env*/, jclass /*clazz*/) {
    machlator::game::GameProfile* profile = machlator::game::active_profile();
    return profile && profile->vars_ready() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeGameVarSet(JNIEnv* env, jclass /*clazz*/, jstring group, jstring name,
                                                          jint type, jint mode, jfloat value) {
    namespace cg = machlator::game;
    cg::GameProfile* profile = cg::active_profile();
    if (!profile) return JNI_FALSE;
    const std::string g = jstring_to_std(env, group), n = jstring_to_std(env, name);
    return profile->var_set(g.c_str(), n.c_str(), static_cast<cg::GameVarType>(type),
                            mode == 1 ? cg::GameVarMode::Scale : cg::GameVarMode::Absolute, value)
               ? JNI_TRUE
               : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeGameVarReset(JNIEnv* env, jclass /*clazz*/, jstring group,
                                                            jstring name) {
    machlator::game::GameProfile* profile = machlator::game::active_profile();
    if (!profile) return JNI_FALSE;
    const std::string g = jstring_to_std(env, group), n = jstring_to_std(env, name);
    return profile->var_reset(g.c_str(), n.c_str()) ? JNI_TRUE : JNI_FALSE;
}

// out[0] = current value, out[1] = the game's value (differs from out[0] under an override), out[2] = 1 overridden.
// Returns false when the variable is not available (unknown build, not registered, config system not created yet).
extern "C" JNIEXPORT jboolean JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeGameVarGet(JNIEnv* env, jclass /*clazz*/, jstring group, jstring name,
                                                          jint type, jfloatArray out) {
    namespace cg = machlator::game;
    cg::GameProfile* profile = cg::active_profile();
    if (!profile) return JNI_FALSE;
    const std::string g = jstring_to_std(env, group), n = jstring_to_std(env, name);
    const cg::GameVarValue v = profile->var_get(g.c_str(), n.c_str(), static_cast<cg::GameVarType>(type));
    if (!v.found) return JNI_FALSE;
    if (out && env->GetArrayLength(out) >= 3) {
        const jfloat vals[3] = {v.current, v.game, v.overridden ? 1.0f : 0.0f};
        env->SetFloatArrayRegion(out, 0, 3, vals);
    }
    return JNI_TRUE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetFrameGen(JNIEnv* /*env*/, jclass /*clazz*/, jint multiplier,
                                                           jint flow_percent, jboolean performance) {
    machlator::gfx::framegen::set_live(multiplier > 0 ? static_cast<uint32_t>(multiplier) : 0,
                                       flow_percent > 0 ? static_cast<uint32_t>(flow_percent) : 50,
                                       performance == JNI_TRUE);
}

// The display's refresh rate changed while the game runs (the activity polls Display.refreshRate): frame pacing
// (game frame generation, its battery saver, LSFG) follows it. The rate the game itself is told does not change.
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetDisplayRate(JNIEnv* /*env*/, jclass /*clazz*/, jfloat hz) {
    machlator::gfx::framegen::set_display_hz(hz);
}

// The screen's HDR capabilities (Display.getHdrCapabilities), before nativeRunGame: logged when the game first asks
// NSScreen for its EDR headroom. `types`: bit (HdrCapabilities type - 1) per supported type.
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetDisplayHdr(JNIEnv* /*env*/, jclass /*clazz*/, jint types,
                                                           jfloat max_nits, jfloat max_avg_nits, jfloat min_nits) {
    machlator::frameworks::set_display_hdr(static_cast<uint32_t>(types), max_nits, max_avg_nits, min_nits);
}

// Which engine makes the frames of frame generation at present (gfx::metal::set_present_fg_engine): 0 = LSFG, 1 = the
// built-in AMD FSR 3.1 frame generation. Before the game starts (the runner then sizes the swapchain for it) or while
// it runs.
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetFrameGenEngine(JNIEnv* /*env*/, jclass /*clazz*/, jint engine) {
    machlator::gfx::metal::set_present_fg_engine(engine == 1 ? 1u : 0u);
}

extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetFsrUiFix(JNIEnv* /*env*/, jclass /*clazz*/, jboolean hudless,
                                                         jboolean shader_guard) {
    machlator::gfx::metal::set_present_fg_fsr_ui(hudless == JNI_TRUE, shader_guard == JNI_TRUE);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeGetFrameGenStatus(JNIEnv* env, jclass /*clazz*/) {
    // Built from ASCII and Cyrillic literals plus the engine's ASCII reason: valid (modified) UTF-8. The line of the
    // engine the player chose.
    if (machlator::gfx::metal::present_fg_fsr_chosen()) {
        return env->NewStringUTF(machlator::gfx::metal::present_fg_fsr_status_text().c_str());
    }
    return env->NewStringUTF(machlator::gfx::framegen::status_text().c_str());
}

// What the player should be told about FSR 3.1 frame generation (metal_api.hpp present_fg_fsr_hint): 0 nothing,
// 1 no motion vectors and LSFG stands in, 2 no motion vectors and no frames, 3 vectors but no frames (send the log).
extern "C" JNIEXPORT jint JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeGetFsrFgHint(JNIEnv* /*env*/, jclass /*clazz*/) {
    return static_cast<jint>(machlator::gfx::metal::present_fg_fsr_hint());
}

// CPU cores the game may run on: bit i = core i. Applied to every thread the process has now; threads created later
// inherit the mask of the thread that creates them. Returns the number of threads the kernel refused (0 = all set),
// -1 when the mask names no core.
extern "C" JNIEXPORT jint JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetCpuAffinity(JNIEnv* /*env*/, jclass /*clazz*/, jlong mask) {
    cpu_set_t set;
    CPU_ZERO(&set);
    int cores = 0;
    for (int i = 0; i < 64; ++i) {
        if ((static_cast<uint64_t>(mask) >> i) & 1ULL) {
            CPU_SET(i, &set);
            ++cores;
        }
    }
    if (cores == 0) {
        MLR_LOGW("MLR_JNI", "CPU affinity: empty mask ignored");
        return -1;
    }
    int threads = 0, failed = 0, first_errno = 0;
    if (DIR* dir = opendir("/proc/self/task")) {
        while (dirent* e = readdir(dir)) {
            const int tid = atoi(e->d_name);
            if (tid <= 0) continue;
            ++threads;
            if (sched_setaffinity(tid, sizeof(set), &set) != 0) {
                // ESRCH: the thread ended while the list was read.
                if (errno != ESRCH) {
                    if (failed++ == 0) first_errno = errno;
                }
            }
        }
        closedir(dir);
    } else {
        failed = 1;
        first_errno = errno;
    }
    if (failed) {
        MLR_LOGW("MLR_JNI", "CPU affinity mask 0x%llx (%d cores): refused for %d of %d threads (%s; cores outside the "
                 "app's cpuset cannot be used)", static_cast<unsigned long long>(mask), cores, failed, threads,
                 strerror(first_errno));
    } else {
        MLR_LOGI("MLR_JNI", "CPU affinity mask 0x%llx (%d cores) set for %d threads", static_cast<unsigned long long>(mask),
                 cores, threads);
    }
    // The frame threads and the background work go back to their share of these cores (thread_placement.cpp).
    machlator::darwin::placement::cores_changed();
    return failed;
}

// The SoC's marketing name from the launcher's table (SocNames.kt): the log's device line and the CPU name the game
// reads (sysctl machdep.cpu.brand_string). Called before nativeRunGame.
extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetSocName(JNIEnv* env, jclass /*clazz*/, jstring name) {
    machlator::device::set_soc_brand(jstring_to_std(env, name).c_str());
}

extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSurfaceLost(JNIEnv* /*env*/, jclass /*clazz*/) {
    machlator::gfx::metal::surface_lost();
}

extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSurfaceResized(JNIEnv* /*env*/, jclass /*clazz*/, jint width,
                                                              jint height) {
    machlator::gfx::metal::surface_resized(width > 0 ? static_cast<uint32_t>(width) : 0,
                                           height > 0 ? static_cast<uint32_t>(height) : 0);
}

extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSurfaceAvailable(JNIEnv* env, jclass /*clazz*/, jobject surface) {
    ANativeWindow* window = surface ? ANativeWindow_fromSurface(env, surface) : nullptr;
    // Ownership of the acquired window passes to the Metal layer.
    if (window) machlator::gfx::metal::surface_available(window);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeGetRecentLog(
    JNIEnv* env,
    jclass /*clazz*/,
    jint max_lines) {
    char buf[4096];
    machlator::get_recent_log_lines(buf, sizeof(buf), static_cast<int>(max_lines));
    // NewStringUTF expects modified UTF-8; replace bytes that could make it abort
    // (embedded invalid sequences from game strings) with '?'.
    for (unsigned char* p = reinterpret_cast<unsigned char*>(buf); *p; ++p) {
        if (*p >= 0x80) *p = '?';
    }
    return env->NewStringUTF(buf);
}

// --- Games run from a PC over the local network (runtime/vfs, tools/machlator_host.py) -------------------------------
// The launcher keeps the paired PCs (NetHosts.kt) and passes one as address, port, client id and key (hex) per call.
// Results that may fail come back as "ok\t..." or "err\t<reason>" text; the reason starts with a code word
// ("unreachable:", "auth_failed:", ... net_client.cpp) the launcher turns into a message.

namespace {

// UTF-8 (file and PC names) -> a Java string; NewStringUTF would reject characters outside the BMP.
jstring utf8_to_jstring(JNIEnv* env, const std::string& s) {
    std::u16string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const auto c = static_cast<uint8_t>(s[i]);
        uint32_t cp = 0xFFFD;
        size_t n = 1;
        if (c < 0x80) {
            cp = c;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
            cp = ((c & 0x1F) << 6) | (static_cast<uint8_t>(s[i + 1]) & 0x3F);
            n = 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
            cp = ((c & 0x0F) << 12) | ((static_cast<uint8_t>(s[i + 1]) & 0x3F) << 6) |
                 (static_cast<uint8_t>(s[i + 2]) & 0x3F);
            n = 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < s.size()) {
            cp = ((c & 0x07) << 18) | ((static_cast<uint8_t>(s[i + 1]) & 0x3F) << 12) |
                 ((static_cast<uint8_t>(s[i + 2]) & 0x3F) << 6) | (static_cast<uint8_t>(s[i + 3]) & 0x3F);
            n = 4;
        }
        i += n;
        if (cp >= 0x10000 && cp <= 0x10FFFF) {
            cp -= 0x10000;
            out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
        } else {
            out.push_back(static_cast<char16_t>(cp > 0xFFFF ? 0xFFFD : cp));
        }
    }
    return env->NewString(reinterpret_cast<const jchar*>(out.data()), static_cast<jsize>(out.size()));
}

// Java string -> UTF-8 (GetStringUTFChars gives modified UTF-8, wrong for characters outside the BMP).
std::string jstring_to_utf8(JNIEnv* env, jstring s) {
    if (!s) return {};
    const jsize n = env->GetStringLength(s);
    const jchar* p = env->GetStringChars(s, nullptr);
    if (!p) return {};
    std::string out;
    out.reserve(static_cast<size_t>(n));
    for (jsize i = 0; i < n; ++i) {
        uint32_t cp = p[i];
        if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < n && p[i + 1] >= 0xDC00 && p[i + 1] < 0xE000) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (p[i + 1] - 0xDC00);
            ++i;
        }
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    env->ReleaseStringChars(s, p);
    return out;
}

bool make_host(JNIEnv* env, jstring addr, jint port, jstring client_id, jstring key_hex,
               machlator::vfs::PairedHost& h) {
    h.addr = jstring_to_utf8(env, addr);
    h.port = static_cast<uint16_t>(port > 0 && port < 65536 ? port : machlator::vfs::kHostTcpPort);
    h.client_id = jstring_to_utf8(env, client_id);
    return machlator::vfs::from_hex(jstring_to_utf8(env, key_hex), h.key) && h.key.size() == 32 && !h.addr.empty();
}

std::string net_config_text(const std::string& err) { return "err\t" + err; }

}  // namespace

// The game this process runs comes from a PC: before nativeRunGame. gameDir = files/games/<id>; the launcher passes
// <gameDir>/netcache/tree as the game root and the .app inside it.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeSetNetGame(JNIEnv* env, jclass /*clazz*/, jstring addr, jint port,
                                                       jstring client_id, jstring key_hex, jstring root_name,
                                                       jstring remote_base, jstring game_dir, jlong cache_limit_mb) {
    machlator::vfs::NetGameConfig cfg;
    if (!make_host(env, addr, port, client_id, key_hex, cfg.host)) return JNI_FALSE;
    cfg.root_name = jstring_to_utf8(env, root_name);
    cfg.remote_base = jstring_to_utf8(env, remote_base);
    cfg.game_dir = jstring_to_utf8(env, game_dir);
    // 0 = automatic (the runtime picks it from the free space); else 1..64 GiB. Either is capped to the free space.
    const int64_t mb = cache_limit_mb <= 0 ? 0 : (cache_limit_mb < 1024 ? 1024 : (cache_limit_mb > 65536 ? 65536 : cache_limit_mb));
    cfg.cache_limit = static_cast<uint64_t>(mb) << 20;
    machlator::vfs::set_net_game(cfg);
    return JNI_TRUE;
}

// Full HUD "Network" row: [bytes fetched, blocks hit, blocks missed, blocks prefetched, cache used, cache limit,
// errors]; false while no game from a PC runs.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeGetNetStats(JNIEnv* env, jclass /*clazz*/, jlongArray out) {
    machlator::vfs::NetCacheStats s{};
    if (!machlator::vfs::get_net_stats(s)) return JNI_FALSE;
    const jsize n = out ? env->GetArrayLength(out) : 0;
    const jlong vals[7] = {
        static_cast<jlong>(s.bytes_fetched), static_cast<jlong>(s.blocks_hit), static_cast<jlong>(s.blocks_missed),
        static_cast<jlong>(s.blocks_prefetched), static_cast<jlong>(s.used), static_cast<jlong>(s.limit),
        static_cast<jlong>(s.errors),
    };
    if (n > 0) env->SetLongArrayRegion(out, 0, n < 7 ? n : 7, vals);
    return JNI_TRUE;
}

// PCs running Machlator Host: "id\tname\taddr\tport\tversion" lines. Blocks for timeoutMs (call off the UI thread).
extern "C" JNIEXPORT jstring JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeNetDiscover(JNIEnv* env, jclass /*clazz*/, jint timeout_ms,
                                                        jstring direct) {
    std::string out;
    for (const auto& h : machlator::vfs::discover_hosts(timeout_ms > 0 ? timeout_ms : 1500,
                                                        jstring_to_utf8(env, direct))) {
        out += h.id + "\t" + h.name + "\t" + h.addr + "\t" + std::to_string(h.port) + "\t" +
               std::to_string(h.version) + "\n";
    }
    return utf8_to_jstring(env, out);
}

// Pairing, step 1: "ok\t<handle>\t<code>\t<host id>\t<host name>" (the phone shows the code, the PC's console asks
// for it) or "err\t<reason>".
extern "C" JNIEXPORT jstring JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeNetPairBegin(JNIEnv* env, jclass /*clazz*/, jstring addr, jint port,
                                                         jstring phone_name) {
    std::string code, host_id, host_name, err;
    const int h = machlator::vfs::pair_begin(jstring_to_utf8(env, addr),
                                             static_cast<uint16_t>(port > 0 && port < 65536 ? port : 47632),
                                             jstring_to_utf8(env, phone_name), code, host_id, host_name, err);
    if (h <= 0) return utf8_to_jstring(env, net_config_text(err));
    return utf8_to_jstring(env, "ok\t" + std::to_string(h) + "\t" + code + "\t" + host_id + "\t" + host_name);
}

// Pairing, step 2: waits for the PC (the code typed there): "ok\t<client id>\t<key hex>" or "err\t<reason>".
extern "C" JNIEXPORT jstring JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeNetPairFinish(JNIEnv* env, jclass /*clazz*/, jint handle,
                                                          jint timeout_ms) {
    std::string client_id, err;
    std::vector<uint8_t> key;
    if (!machlator::vfs::pair_finish(handle, timeout_ms, client_id, key, err)) {
        return utf8_to_jstring(env, net_config_text(err));
    }
    return utf8_to_jstring(env, "ok\t" + client_id + "\t" + machlator::vfs::to_hex(key.data(), key.size()));
}

extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeNetPairCancel(JNIEnv* /*env*/, jclass /*clazz*/, jint handle) {
    machlator::vfs::pair_cancel(handle);
}

// "" when the paired PC answers, else the reason.
extern "C" JNIEXPORT jstring JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeNetCheck(JNIEnv* env, jclass /*clazz*/, jstring addr, jint port,
                                                     jstring client_id, jstring key_hex) {
    machlator::vfs::PairedHost h;
    if (!make_host(env, addr, port, client_id, key_hex, h)) return utf8_to_jstring(env, "auth_failed: bad key");
    std::string err;
    machlator::vfs::check_host(h, err);
    return utf8_to_jstring(env, err);
}

// The PC's shared folders and the .app bundles in them: "ok\n" + "root\t<name>" / "app\t<root>\t<path>" lines, or
// "err\t<reason>".
extern "C" JNIEXPORT jstring JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeNetBrowse(JNIEnv* env, jclass /*clazz*/, jstring addr, jint port,
                                                      jstring client_id, jstring key_hex) {
    machlator::vfs::PairedHost h;
    if (!make_host(env, addr, port, client_id, key_hex, h)) return utf8_to_jstring(env, "err\tauth_failed: bad key");
    std::string out, err;
    if (!machlator::vfs::browse_host(h, out, err)) return utf8_to_jstring(env, net_config_text(err));
    return utf8_to_jstring(env, "ok\n" + out);
}

// One small file of the PC (Info.plist of a bundle before it is added), at most maxBytes; null when it cannot be read.
extern "C" JNIEXPORT jbyteArray JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeNetReadFile(JNIEnv* env, jclass /*clazz*/, jstring addr, jint port,
                                                        jstring client_id, jstring key_hex, jstring root_name,
                                                        jstring rel, jint max_bytes) {
    machlator::vfs::PairedHost h;
    if (!make_host(env, addr, port, client_id, key_hex, h)) return nullptr;
    std::vector<uint8_t> data;
    std::string err;
    if (!machlator::vfs::read_remote_file(h, jstring_to_utf8(env, root_name), jstring_to_utf8(env, rel),
                                          static_cast<size_t>(max_bytes > 0 ? max_bytes : (1 << 20)), data, err)) {
        return nullptr;
    }
    jbyteArray arr = env->NewByteArray(static_cast<jsize>(data.size()));
    if (arr && !data.empty()) {
        env->SetByteArrayRegion(arr, 0, static_cast<jsize>(data.size()), reinterpret_cast<const jbyte*>(data.data()));
    }
    return arr;
}

// Mirrors a PC's game folder into <gameDir>/netcache/tree and fetches what the library reads of the bundle
// (appRel: the .app inside the game folder). "" or the reason. Blocks (call off the UI thread);
// nativeNetSyncProgress follows it.
extern "C" JNIEXPORT jstring JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeNetSyncGame(JNIEnv* env, jclass /*clazz*/, jstring addr, jint port,
                                                        jstring client_id, jstring key_hex, jstring root_name,
                                                        jstring remote_base, jstring game_dir, jstring app_rel) {
    machlator::vfs::NetGameConfig cfg;
    if (!make_host(env, addr, port, client_id, key_hex, cfg.host)) return utf8_to_jstring(env, "auth_failed: bad key");
    cfg.root_name = jstring_to_utf8(env, root_name);
    cfg.remote_base = jstring_to_utf8(env, remote_base);
    cfg.game_dir = jstring_to_utf8(env, game_dir);
    std::string err;
    if (machlator::vfs::sync_for_library(cfg, jstring_to_utf8(env, app_rel), err)) err.clear();
    else if (err.empty()) err = "remote: sync failed";
    return utf8_to_jstring(env, err);
}

extern "C" JNIEXPORT void JNICALL
Java_com_K1rAQu_Machlator_MachlatorJni_nativeNetSyncProgress(JNIEnv* env, jclass /*clazz*/, jlongArray out) {
    uint64_t done = 0, total = 0;
    machlator::vfs::sync_progress(done, total);
    const jlong vals[2] = {static_cast<jlong>(done), static_cast<jlong>(total)};
    if (out && env->GetArrayLength(out) >= 2) env->SetLongArrayRegion(out, 0, 2, vals);
}
