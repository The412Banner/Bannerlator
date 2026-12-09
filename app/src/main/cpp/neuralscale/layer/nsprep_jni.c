// Bannerlator: JNI entry for NeuralScalePrepService (runs in its own process, ":nsprep"): builds the NPU graph caches
// before a game needs them (fsr4_qnn.c wl_fsr4_qnn_precompile).
#include <jni.h>

#include "fsr4_qnn.h"

JNIEXPORT jint JNICALL
Java_com_winlator_star_core_neuralscale_NeuralScalePrepNative_nativePrecompile(
        JNIEnv *env, jclass cls, jstring dir, jstring wpack, jstring cache, jstring graph, jstring power) {
    (void)cls;
    if (!dir || !wpack || !cache || !graph || !power) return 0;
    const char *d = (*env)->GetStringUTFChars(env, dir, NULL);
    const char *w = (*env)->GetStringUTFChars(env, wpack, NULL);
    const char *c = (*env)->GetStringUTFChars(env, cache, NULL);
    const char *g = (*env)->GetStringUTFChars(env, graph, NULL);
    const char *p = (*env)->GetStringUTFChars(env, power, NULL);
    int rc = (d && w && c && g && p) ? wl_fsr4_qnn_precompile(d, w, c, g, p) : 0;
    if (p) (*env)->ReleaseStringUTFChars(env, power, p);
    if (g) (*env)->ReleaseStringUTFChars(env, graph, g);
    if (c) (*env)->ReleaseStringUTFChars(env, cache, c);
    if (w) (*env)->ReleaseStringUTFChars(env, wpack, w);
    if (d) (*env)->ReleaseStringUTFChars(env, dir, d);
    return rc;
}

JNIEXPORT jstring JNICALL
Java_com_winlator_star_core_neuralscale_NeuralScalePrepNative_nativeLastError(JNIEnv *env, jclass cls) {
    (void)cls;
    return (*env)->NewStringUTF(env, wl_fsr4_qnn_last_error());
}
