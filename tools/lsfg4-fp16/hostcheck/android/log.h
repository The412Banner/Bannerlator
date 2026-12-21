/* Host stand-in for <android/log.h> (tools/lsfg4-fp16/hostcheck only). */
#pragma once
#include <stdio.h>
#define ANDROID_LOG_INFO 4
#define ANDROID_LOG_WARN 5
#define ANDROID_LOG_ERROR 6
#define __android_log_print(prio, tag, ...) \
    (fprintf(stderr, "%s/%s: ", (prio) >= ANDROID_LOG_ERROR ? "E" : "I", (tag)), fprintf(stderr, __VA_ARGS__), fprintf(stderr, "\n"))
