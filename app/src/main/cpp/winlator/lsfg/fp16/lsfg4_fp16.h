/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * C interface of liblsfg4fp16.so: half-precision conversion of translated LSFG 4 shaders with
 * SPIRV-Tools, adapted from MAKO's engine/mako-backend/src/extraction/spirv_fp16.cpp
 * (https://github.com/eugeniosegala/MAKO, commit 118f9a7, Copyright (C) 2025-2026 Eugenio Segala
 * and contributors) by way of snoozeGG's LSFG4-Android (lsfg4/fp16.cpp, commit e8129d8).
 *
 * The library is built apart from the app's CMake (tools/lsfg4-fp16/build.sh, cached in CI) because
 * SPIRV-Tools is large; lsfg_dll.cpp loads it with dlopen and builds an fp32-only LSFG 4 set when
 * it is missing. No Lossless Scaling code or shader is part of it.
 */
#ifndef LSFG4_FP16_H
#define LSFG4_FP16_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LSFG4_FP16_ABI 1

/* Result codes of lsfg4_fp16_convert. */
#define LSFG4_FP16_OK              0
#define LSFG4_FP16_BAD_INPUT       1  /* not a SPIR-V module */
#define LSFG4_FP16_RELAX_FAILED    2  /* private-to-local / relax passes refused the module */
#define LSFG4_FP16_ANALYSIS_FAILED 3  /* parsing for the exact-input analysis failed */
#define LSFG4_FP16_CONVERT_FAILED  4  /* relaxed-to-half pass refused the module */
#define LSFG4_FP16_INVALID         5  /* the converted module does not validate */
#define LSFG4_FP16_NO_HALF_MATH    6  /* valid, but no float arithmetic ended up in half */

typedef int (*lsfg4_fp16_abi_fn)(void);
typedef const char* (*lsfg4_fp16_version_fn)(void);
typedef int (*lsfg4_fp16_convert_fn)(const uint32_t* words, size_t count, uint32_t** out, size_t* out_count);
typedef int (*lsfg4_fp16_validate_fn)(const uint32_t* words, size_t count);
typedef void (*lsfg4_fp16_free_fn)(uint32_t* words);

/* LSFG4_FP16_ABI. */
int lsfg4_fp16_abi(void);
/* "SPIRV-Tools <commit>" this library was built from. */
const char* lsfg4_fp16_version(void);
/* Convert one SPIR-V module (target environment Vulkan 1.2, as the translated LSFG 4 modules are
 * SPIR-V 1.5 with the Vulkan memory model). LSFG4_FP16_OK: *out holds the converted module
 * (free it with lsfg4_fp16_free). Any other code: *out is NULL. Thread-safe. */
int lsfg4_fp16_convert(const uint32_t* words, size_t count, uint32_t** out, size_t* out_count);
/* 1 when the module validates for Vulkan 1.2 (spirv-val rules), else 0. Thread-safe. */
int lsfg4_fp16_validate(const uint32_t* words, size_t count);
void lsfg4_fp16_free(uint32_t* words);

#ifdef __cplusplus
}
#endif

#endif
