#pragma once
// Force-included into every file of this directory (tools/build_apk.py, -include): the engine logs through
// __android_log_print (logcat), which Machlator's log file never sees. The name is redirected to mlr_lsfg_log
// (lsfg_bridge.cpp), which hands each formatted line to the host's sink (lsfgb_set_log) and falls back to logcat
// when none is set.
#include <android/log.h>

#ifdef __cplusplus
extern "C" {
#endif
int mlr_lsfg_log(int prio, const char *tag, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
#ifdef __cplusplus
}
#endif

#ifndef MLR_LSFG_LOG_IMPL
#define __android_log_print mlr_lsfg_log
#endif
