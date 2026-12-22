#include <jni.h>
#include <android/native_window_jni.h>
#include <android/bitmap.h>
#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdlib>
#include <cstring>
#include "../adrenotools/include/adrenotools/driver.h"
#include "VulkanRendererContext.h"

static void* openAdrenotoolsDriver(const char* driverPath, const char* libraryName, const char* nativeLibDir) {
    if (!driverPath || !libraryName || !nativeLibDir) return nullptr;
    if (access(driverPath, F_OK) != 0) {
        __android_log_print(ANDROID_LOG_ERROR,"Winlator_Renderer",
            "openAdrenotoolsDriver: driverPath not accessible: %s", driverPath);
        return nullptr;
    }
    char tmpdir[512];
    snprintf(tmpdir, sizeof(tmpdir), "%stemp", driverPath);
    mkdir(tmpdir, S_IRWXU | S_IRWXG);
    __android_log_print(ANDROID_LOG_DEBUG,"Winlator_Renderer",
        "openAdrenotoolsDriver: driverPath=%s lib=%s nativeLibDir=%s tmp=%s",
        driverPath, libraryName, nativeLibDir, tmpdir);
    setenv("ADRENOTOOLS_DRIVER_PATH", driverPath, 1);
    setenv("ADRENOTOOLS_DRIVER_NAME", libraryName, 1);
    setenv("ADRENOTOOLS_HOOKS_PATH", nativeLibDir, 1);
    const char* redirectDir = getenv("ADRENOTOOLS_REDIRECT_DIR");
    int featureFlags = ADRENOTOOLS_DRIVER_CUSTOM;
    if (redirectDir && redirectDir[0] != '\0') {
        featureFlags |= ADRENOTOOLS_DRIVER_FILE_REDIRECT;
    } else {
        unsetenv("ADRENOTOOLS_DRIVER_FILE_REDIRECT");
    }
    void* handle = adrenotools_open_libvulkan(
        RTLD_LOCAL | RTLD_NOW,
        featureFlags,
        tmpdir,
        nativeLibDir,
        driverPath,
        libraryName,
        (redirectDir && redirectDir[0] != '\0') ? redirectDir : nullptr,
        nullptr);
    if (!handle) {
        __android_log_print(ANDROID_LOG_ERROR,"Winlator_Renderer",
            "openAdrenotoolsDriver: adrenotools_open_libvulkan failed");
    } else {
        __android_log_print(ANDROID_LOG_DEBUG,"Winlator_Renderer",
            "openAdrenotoolsDriver: SUCCESS handle=%p", handle);
    }
    return handle;
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeInit(
    JNIEnv* env, jobject, jobject surface, jint w, jint h,
    jstring jDriverPath, jstring jLibraryName, jstring jNativeLibDir, jboolean jLsfgVk11Compat)
{
    ANativeWindow* win = ANativeWindow_fromSurface(env, surface);
    if (!win) return 0;
    void* adrenotoolsHandle = nullptr;
    if (jDriverPath && jLibraryName && jNativeLibDir) {
        const char* dp  = env->GetStringUTFChars(jDriverPath,   nullptr);
        const char* lib = env->GetStringUTFChars(jLibraryName,  nullptr);
        const char* nld = env->GetStringUTFChars(jNativeLibDir, nullptr);
        adrenotoolsHandle = openAdrenotoolsDriver(dp, lib, nld);
        env->ReleaseStringUTFChars(jDriverPath,   dp);
        env->ReleaseStringUTFChars(jLibraryName,  lib);
        env->ReleaseStringUTFChars(jNativeLibDir, nld);
    }
    try { return reinterpret_cast<jlong>(new VulkanRendererContext(win, w, h, adrenotoolsHandle,
                                                                   jLsfgVk11Compat == JNI_TRUE)); }
    catch (...) {
        ANativeWindow_release(win);
        if (adrenotoolsHandle) dlclose(adrenotoolsHandle);
        return 0;
    }
}
extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeResize(JNIEnv*, jobject, jlong h, jint w, jint ht) {
    auto* r=reinterpret_cast<VulkanRendererContext*>(h); if (r) r->onSurfaceResized(w,ht);
}
extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeDestroy(JNIEnv*, jobject, jlong h) {
    delete reinterpret_cast<VulkanRendererContext*>(h);
}
extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeUpdateWindowContent(
    JNIEnv* env, jobject, jlong handle, jlong id, jobject buf, jshort w, jshort h, jshort stride, jint x, jint y)
{
    auto* r=reinterpret_cast<VulkanRendererContext*>(handle);
    if (!r||!buf) return;
    void* px=env->GetDirectBufferAddress(buf);
    if (px && env->GetDirectBufferCapacity(buf)>=(jlong)w*h*4)
        r->updateWindowContent(id,px,w,h,stride,x,y);
}
extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeUpdateWindowContentAHB(
    JNIEnv*, jobject, jlong handle, jlong id, jlong ahbPtr, jshort w, jshort h, jint x, jint y)
{
    auto* r=reinterpret_cast<VulkanRendererContext*>(handle);
    if (r&&ahbPtr) r->updateWindowContentAHB(id,reinterpret_cast<AHardwareBuffer*>(ahbPtr),w,h,x,y);
}
extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeSetTransform(
    JNIEnv*, jobject, jlong handle, jfloat ox, jfloat oy, jfloat sx, jfloat sy)
{
    auto* r=reinterpret_cast<VulkanRendererContext*>(handle); if (r) r->setTransform(ox,oy,sx,sy);
}
extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeSetPointerPos(JNIEnv*, jobject, jlong handle, jshort x, jshort y) {
    auto* r=reinterpret_cast<VulkanRendererContext*>(handle); if (r) r->updatePointerPosition(x,y);
}
extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeSetCursorVisible(JNIEnv*, jobject, jlong handle, jboolean v) {
    auto* r=reinterpret_cast<VulkanRendererContext*>(handle); if (r) r->setCursorVisible(v);
}
extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeUpdateCursorImage(
    JNIEnv* env, jobject, jlong handle, jobject buf, jshort w, jshort h, jshort hotX, jshort hotY)
{
    auto* r=reinterpret_cast<VulkanRendererContext*>(handle);
    if (!r||!buf) return;
    void* px=env->GetDirectBufferAddress(buf);
    if (px && env->GetDirectBufferCapacity(buf)>=(jlong)w*h*4)
        r->updateCursorImage(px,w,h,hotX,hotY);
}
extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeSetRenderList(
    JNIEnv* env, jobject, jlong handle, jlongArray jids, jintArray jxs, jintArray jys, jint count)
{
    auto* r=reinterpret_cast<VulkanRendererContext*>(handle);
    if (!r||count<=0) return;

    jlong* ids=(jlong*)env->GetPrimitiveArrayCritical(jids,nullptr);
    jint*  xs =(jint*) env->GetPrimitiveArrayCritical(jxs, nullptr);
    jint*  ys =(jint*) env->GetPrimitiveArrayCritical(jys, nullptr);
    r->setRenderList(reinterpret_cast<const int64_t*>(ids),xs,ys,count);
    env->ReleasePrimitiveArrayCritical(jys, ys,  JNI_ABORT);
    env->ReleasePrimitiveArrayCritical(jxs, xs,  JNI_ABORT);
    env->ReleasePrimitiveArrayCritical(jids,ids, JNI_ABORT);
}
extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeRemoveWindow(JNIEnv*, jobject, jlong handle, jlong id) {
    auto* r=reinterpret_cast<VulkanRendererContext*>(handle); if (r) r->removeWindow(id);
}

extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeInitScanout(JNIEnv*, jobject, jlong handle) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (r) r->initScanout();
}

extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeDestroyScanout(JNIEnv*, jobject, jlong handle) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (r) r->destroyScanout();
}

extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeScanoutSetBuffer(
    JNIEnv*, jobject, jlong handle, jlong ahbPtr, jint x, jint y, jint w, jint h, jint fenceFd)
{
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (r && ahbPtr) r->scanoutSetBuffer(reinterpret_cast<AHardwareBuffer*>(ahbPtr), x, y, w, h, (int)fenceFd);
}

extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeScanoutSetCursorImage(
    JNIEnv* env, jobject, jlong handle, jobject buf, jshort w, jshort h, jshort stride)
{
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (!r || !buf) return;
    void* px = env->GetDirectBufferAddress(buf);
    if (px && env->GetDirectBufferCapacity(buf) >= (jlong)w*h*4)
        r->scanoutSetCursorImage(px, w, h, stride);
}

extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeScanoutSetCursorPos(
    JNIEnv*, jobject, jlong handle, jshort x, jshort y, jshort hotX, jshort hotY)
{
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (r) r->scanoutSetCursorPos(x, y, hotX, hotY);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeIsScanoutActive(JNIEnv*, jobject, jlong handle) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    return r ? (jboolean)r->scanoutActive.load() : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeScanoutSetDst(
    JNIEnv*, jobject, jlong handle, jint x, jint y, jint w, jint h)
{
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (r) r->scanoutSetDst(x, y, w, h);
}

// On-screen controls inside the frame (VulkanRendererControls.cpp).
extern "C" JNIEXPORT jboolean JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeControlsUpdate(
    JNIEnv* env, jobject, jlong handle, jobject bitmap, jint l, jint t, jint r, jint b,
    jint x, jint y, jint surfW, jint surfH)
{
    auto* ctx = reinterpret_cast<VulkanRendererContext*>(handle);
    AndroidBitmapInfo info{};
    void* px = nullptr;
    if (!ctx || !bitmap || AndroidBitmap_getInfo(env, bitmap, &info) != ANDROID_BITMAP_RESULT_SUCCESS ||
        info.format != ANDROID_BITMAP_FORMAT_RGBA_8888 ||
        AndroidBitmap_lockPixels(env, bitmap, &px) != ANDROID_BITMAP_RESULT_SUCCESS) return JNI_FALSE;
    ctx->controlsUpdate((const uint8_t*)px, info.stride, (int)info.width, (int)info.height, {l, t, r, b}, x, y, surfW, surfH);
    AndroidBitmap_unlockPixels(env, bitmap);
    return JNI_TRUE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeControlsShow(JNIEnv*, jobject, jlong handle, jboolean on)
{
    auto* ctx = reinterpret_cast<VulkanRendererContext*>(handle);
    if (ctx) ctx->controlsShow(on == JNI_TRUE);
}

extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeControlsNudge(JNIEnv*, jobject, jlong handle)
{
    auto* ctx = reinterpret_cast<VulkanRendererContext*>(handle);
    if (ctx) ctx->controlsNudge();
}

extern "C" JNIEXPORT jint JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeControlsCapableMs(JNIEnv*, jobject, jlong handle)
{
    auto* ctx = reinterpret_cast<VulkanRendererContext*>(handle);
    return ctx ? ctx->controlsCapableMs() : -1;
}

// #413: compositor clip rect (surface px) used as the swapchain scissor in recordCmdBuf so FILL/STRETCH
// overflow is cropped to the game's half. A full-surface (or w<=0) rect disables the clip.
extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeSetClipRegion(
    JNIEnv*, jobject, jlong handle, jint x, jint y, jint w, jint h)
{
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (r) r->setClipRegion(x, y, w, h);
}

extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeSetScanoutWindow(
    JNIEnv* env, jobject, jlong handle, jobject gameSurface, jobject cursorSurface)
{
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (!r) return;
    ANativeWindow* gw = ANativeWindow_fromSurface(env, gameSurface);
    ANativeWindow* cw = ANativeWindow_fromSurface(env, cursorSurface);
    if (!gw || !cw) {
        if (gw) ANativeWindow_release(gw);
        if (cw) ANativeWindow_release(cw);
        r->initScanout();
        return;
    }
    r->initScanoutFromWindows(gw, cw);
}

extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeSetVerboseLog(JNIEnv*, jobject, jlong handle, jboolean v) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (r) r->setVerboseLog((bool)v);
}

extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeDumpRendererInfo(JNIEnv*, jobject, jlong handle) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (r) r->dumpRendererInfo();
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeIsGameFrameDelivered(JNIEnv*, jobject, jlong handle) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    return r ? (jboolean)r->gameFrameDelivered.load() : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeSetFilterMode(JNIEnv*, jobject, jlong handle, jint mode) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (r) r->setFilterMode((int)mode);
}

// Scaling mode enum (see VulkanRendererContext::upscalerMode):
//   0=none 1=linear 2=nearest 3=sgsr 4=fsr(fill) 5=fsr_fit(letterbox)
//   6=sharpen 7=nis 8=sgsr_quality
extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeSetUpscaler(JNIEnv*, jobject, jlong handle, jint mode) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (r) r->setUpscaler((int)mode);
}

extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeSetSwapRB(JNIEnv*, jobject, jlong handle, jboolean enabled) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (r) r->setSwapRB(enabled == JNI_TRUE);
}

// High-quality supersampling downscale toggle (render res > display res).
// Independent of the scaling-mode enum.
extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeSetHqDownscale(JNIEnv*, jobject, jlong handle, jboolean enabled) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (r) r->setHqDownscale(enabled == JNI_TRUE);
}

// Composable AMD CAS sharpen (layers on top of any scaling mode, runs at native res).
extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeSetCas(JNIEnv*, jobject, jlong handle, jboolean enabled, jint sharpness) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (r) r->setCas(enabled == JNI_TRUE, (int)sharpness);
}

// Composable fake-HDR (binary on/off).
extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeSetHdr(JNIEnv*, jobject, jlong handle, jboolean enabled) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (r) r->setHdr(enabled == JNI_TRUE);
}

// Terminal debanding / dither pass (TPDF/IGN). strength 0..200 -> strength/100 LSBs.
extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeSetDeband(JNIEnv*, jobject, jlong handle, jboolean enabled, jint strength) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (r) r->setDeband(enabled == JNI_TRUE, (int)strength);
}

// Real upscaler sharpness (RCAS stops + SGSR EdgeSharpness) from a 0..100 slider.
extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeSetUpscaleSharpness(JNIEnv*, jobject, jlong handle, jint sharpness) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (r) r->setUpscaleSharpness((int)sharpness);
}

// --- Phase 2 composable screen effects (GL EffectComposer parity) ---
extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeSetFxaa(JNIEnv*, jobject, jlong handle, jboolean enabled) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (r) r->setFxaa(enabled == JNI_TRUE);
}
extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeSetToon(JNIEnv*, jobject, jlong handle, jboolean enabled) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (r) r->setToon(enabled == JNI_TRUE);
}
extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeSetCrt(JNIEnv*, jobject, jlong handle, jboolean enabled) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (r) r->setCrt(enabled == JNI_TRUE);
}
extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeSetNtsc(JNIEnv*, jobject, jlong handle, jboolean enabled) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (r) r->setNtsc(enabled == JNI_TRUE);
}
// Color grade: brightness/contrast as the raw -100..100 sliders, gamma 0.5..3.0,
// saturation as the raw 0..200 percent slider (100 = neutral).
extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeSetColorGrade(JNIEnv*, jobject, jlong handle, jfloat brightness, jfloat contrast, jfloat gamma, jfloat saturation) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (r) r->setColorGrade((float)brightness, (float)contrast, (float)gamma, (float)saturation);
}

extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeSetPresentMode(JNIEnv*, jobject, jlong handle, jint mode) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (r) r->setPresentMode((VkPresentModeKHR)mode);
}

extern "C" JNIEXPORT jintArray JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeGetSupportedPresentModes(JNIEnv* env, jobject, jlong handle) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (!r) return env->NewIntArray(0);
    auto modes = r->getSupportedPresentModes();
    jintArray arr = env->NewIntArray((jsize)modes.size());
    if (!modes.empty()) env->SetIntArrayRegion(arr,0,(jsize)modes.size(),modes.data());
    return arr;
}

extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeDetachSurface(JNIEnv*, jobject, jlong handle) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (r) r->detachSurface();
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeReattachSurface(JNIEnv* env, jobject, jlong handle, jobject surface) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (!r || !surface) return JNI_FALSE;
    ANativeWindow* win = ANativeWindow_fromSurface(env, surface);
    if (!win) return JNI_FALSE;
    bool ok = r->reattachSurface(win);
    if (ok && r->scanoutActive.load()) {
        r->destroyScanout();
    }
    return (jboolean)ok;
}

// ---------------------------------------------------------------------------
// Native LSFG frame generation — capability verdict.
//
// Answers "can this device run the compositor-side LSFG chain at all", settled
// at device + swapchain creation. Returns null when the renderer is gone, so
// the caller treats an absent renderer as "unknown" rather than "unsupported".
// ---------------------------------------------------------------------------
extern "C" JNIEXPORT jboolean JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeLsfgSupported(JNIEnv*, jobject, jlong handle) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    return (jboolean)(r && r->lsfgCaps().supported());
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeLsfgCapsReason(JNIEnv* env, jobject, jlong handle) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (!r) return nullptr;
    return env->NewStringUTF(r->lsfgCaps().reason);
}

// Why native frame gen cannot run: -1 unknown yet, 0 fine, 1 driver lacks what the
// selected engine needs, 2 the engine failed to start. See frameGenProblem().
extern "C" JNIEXPORT jint JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeFrameGenProblem(JNIEnv*, jobject, jlong handle) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    return r ? (jint)r->frameGenProblem() : (jint)-1;
}

// --- Native LSFG frame generation: arming and tuning ------------------------
extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeSetFrameGenArmed(
        JNIEnv*, jobject, jlong handle, jboolean armed, jint multiplier) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (r) r->setFrameGenArmed(armed == JNI_TRUE, (int)multiplier);
}

extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeSetLsfgCachePath(
        JNIEnv* env, jobject, jlong handle, jstring path) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (!r) return;
    if (!path) { r->setLsfgCachePath(nullptr); return; }
    const char* chars = env->GetStringUTFChars(path, nullptr);
    r->setLsfgCachePath(chars);
    if (chars) env->ReleaseStringUTFChars(path, chars);
}

extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeSetFrameGenTuning(
        JNIEnv*, jobject, jlong handle, jfloat flowScale, jfloat refreshHz,
        jint captureHeight) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    // captureHeight: 0 = panel, -1 = the game's own height (resolved natively
    // from the X screen), otherwise a pixel height.
    if (r) r->setFrameGenTuning((float)flowScale, (float)refreshHz, (int32_t)captureHeight);
}

// Which native engine generates (0 = LSFG, 1 = win-fg) and win-fg's own knobs.
extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeSetFrameGenEngine(
        JNIEnv*, jobject, jlong handle, jint kind) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (r) r->setFrameGenEngine((int)kind);
}

extern "C" JNIEXPORT void JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeSetWinFgTuning(
        JNIEnv*, jobject, jlong handle, jint model, jint perfPreset) {
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (r) r->setWinFgTuning((int)model, (int)perfPreset);
}

// Live frame-gen telemetry: {accepted, planned, sourceFps, presentedFps, thermal, chainMsPerGen}
extern "C" JNIEXPORT jfloatArray JNICALL
Java_com_winlator_star_renderer_vulkan_VulkanRenderer_nativeFrameGenStats(
        JNIEnv* env, jobject, jlong handle) {
    float stats[6] = {0.f, 0.f, 0.f, 0.f, -1.f, -1.f};
    auto* r = reinterpret_cast<VulkanRendererContext*>(handle);
    if (r) r->frameGenStats(stats);
    jfloatArray arr = env->NewFloatArray(6);
    if (arr) env->SetFloatArrayRegion(arr, 0, 6, stats);
    return arr;
}
