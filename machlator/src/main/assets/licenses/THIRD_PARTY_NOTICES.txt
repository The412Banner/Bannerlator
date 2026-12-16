# Third-party notices

Machlator's own code is under the MIT licence (`LICENSE`). This file lists third-party code that is part of the
repository or the APK, its licence, and where it is used.

The APK contains the LSFG frame-generation engine, which is under the GPL-3.0. The APK as a whole is therefore
distributed under the terms of the GPL-3.0 (`GPL-3.0.txt` below); the licences of the other components allow that.
Its source is the Machlator repository at the tag of the release, <https://github.com/K1rAQu/Machlator>, built with
`tools/build_apk.py`. Machlator's own code stays available under the MIT licence on its own.

The APK carries these texts under `assets/licenses/`:

| File in the APK | Source in the repository / build |
|---|---|
| `LICENSE.txt` | `LICENSE` |
| `THIRD_PARTY_NOTICES.md` | this file |
| `GPL-3.0.txt` | `runtime/third_party/lsfg/LICENSE` |
| `DXVK-zlib.txt` | `runtime/third_party/dxbc/LICENSE.md` |
| `AMD-FidelityFX-MIT.txt` | `runtime/third_party/fsr3/LICENSE.txt` |
| `Kotlin-Apache-2.0.txt`, `Kotlin-NOTICE.txt` | `license/LICENSE.txt` and `license/NOTICE.txt` of the Kotlin compiler used for the build |
| `Steam-LIBRARIES.txt`, `Steam-*.txt` | the list in `tools/steam_libs.py` (`NOTICE`) and the licence / notice files found inside those libraries |

Not part of this project, and never in the repository or the APK: the files of any game, the `Lossless.dll` of
Lossless Scaling, Valve's Steam client, and any GPU driver the user installs. The user supplies these (the Steam
client is downloaded on the phone from Valve's servers). There is no Apple code either: the Metal, MetalFX, Objective-C
runtime and Darwin interfaces that the runtime provides are written from scratch.

## Summary

| Component | Licence | Where | In the APK |
|---|---|---|---|
| LSFG frame-generation engine | GPL-3.0 | `runtime/third_party/lsfg/` | yes, as the separate `libmlr_lsfg.so` |
| DXVK DXBC → SPIR-V translator 2.6.2 | zlib | `runtime/third_party/dxbc/` | yes, inside `libmlr_lsfg.so` |
| Khronos SPIR-V headers (`spirv.hpp`, `GLSL.std.450.h`) | Khronos (MIT-style) | `runtime/third_party/dxbc/include/spirv/thirdparty/` | compiled in |
| AMD FidelityFX Super Resolution 1 (EASU, RCAS) | MIT | `runtime/graphics/metal/shaders/mtlfx_rcas.comp`, `fsr1_easu.frag`, `fsr1_rcas.frag` | yes, as SPIR-V inside `libmachlator.so` |
| Qualcomm Snapdragon Game Super Resolution 1 and 2 | BSD-3-Clause | `runtime/graphics/metal/shaders/sgsr1.frag`, `sgsr2_convert.comp`, `sgsr2_upscale.comp` | yes, as SPIR-V inside `libmachlator.so` |
| AMD FidelityFX Super Resolution 3.1: upscaler, frame interpolation, optical flow (FidelityFX SDK 1.1.4) | MIT | `runtime/third_party/fsr3/` | yes, as SPIR-V inside `libmachlator.so` |
| Kotlin standard library | Apache-2.0 | dexed from the Kotlin compiler distribution | yes, in `classes.dex` |
| Libraries of the launcher's Steam client: JavaSteam and what it needs at run time (see below) | MIT, BSD, Apache-2.0 | downloaded from Maven Central by `tools/steam_libs.py`; not in the repository | yes, in `classes.dex`; zstd-jni also as `libzstd-jni-*.so` |
| LLVM libc++ / libc++abi (Android NDK) | Apache-2.0 WITH LLVM-exception | statically linked | yes, in every `.so` |
| CyPort (Thijs2004/CyPort) | MIT | reference and specification; see below | no code |
| [libadrenotools](https://github.com/bylaws/libadrenotools), [liblinkernsbypass](https://github.com/bylaws/liblinkernsbypass) | BSD-2-Clause | the loader of custom Vulkan drivers (`runtime/graphics/vulkan/vk_driver_loader.cpp`) follows their method and takes their driver packages (a `.zip` with `meta.json`) | no code: an implementation of our own |
| Mesa BPTC tables (BC6H / BC7 partitions, anchors, modes) | MIT | `runtime/graphics/metal/shaders/bcn_decode_tables.glsl` | yes, as SPIR-V inside `libmachlator.so` |
| Android NDK interfaces (AAudio, media, native_window, log) | Apache-2.0 | `linux/compat/`: declarations of the part the runtime uses, with the NDK's values; implemented by `linux/host/android_*.cpp` | no; Linux build only |
| LLVM libc++ / libc++abi / libunwind 18.1.8, built with the NDK's `__ndk1` namespace | Apache-2.0 WITH LLVM-exception | `linux/docker/Dockerfile`, statically linked | no; in the Linux `machlator` executable |

---

## LSFG frame-generation engine: GPL-3.0

- Where: `runtime/third_party/lsfg/`. It is built into its own library, `libmlr_lsfg.so`. The runtime (`libmachlator.so`)
  does not link against it. It loads the library with `dlopen` only when the user has chosen a `Lossless.dll`, and
  talks to it only through the C functions in `lsfg_bridge.h`.
- Origin: taken from Bannerlator (<https://github.com/The412Banner/bannerlator>, GPL-3.0,
  `app/src/main/cpp/winlator/lsfg`), which ported it from WinNative; the port is credited to Camille LaVey / the Eden
  Emulator Project and follows lsfg-vk. `runtime/third_party/README.md` lists the changes made here.
- Licence: GNU General Public License, version 3. The full text is in `runtime/third_party/lsfg/LICENSE`,
  and in the APK as `assets/licenses/GPL-3.0.txt`.
- Source: the complete source of `libmlr_lsfg.so`, and the build script that produces it (`tools/build_apk.py`,
  `build_lsfg`), are in this repository.
- The Lossless Scaling shaders are not included. They are read at run time from the user's own copy of `Lossless.dll`
  (Lossless Scaling on Steam, app 993090).

## DXVK DXBC → SPIR-V translator: zlib

- Where: `runtime/third_party/dxbc/`. This is DXVK's shader translator (v2.6.2), split out into a standalone library
  (the repository it was taken from says: "This GitHub repo hosts the files for running DXVK's shader translation
  independently of DXVK"). The LSFG engine uses it to translate the shaders in `Lossless.dll`.
- Original project: DXVK, <https://github.com/doitsujin/dxvk>.
- Changes: none to the sources (only a `.gitignore` was removed).

```
                  Copyright (c) 2017 Philip Rebohle
                  Copyright (c) 2019 Joshua Ashton
                  Copyright (c) 2019 Robin Kertels
                  Copyright (c) 2023 Jeffrey Ellison

                          zlib/libpng license

This software is provided 'as-is', without any express or implied
warranty. In no event will the authors be held liable for any damages
arising from the use of this software.

Permission is granted to anyone to use this software for any purpose,
including commercial applications, and to alter it and redistribute it
freely, subject to the following restrictions:

– The origin of this software must not be misrepresented; you must not
  claim that you wrote the original software. If you use this software
  in a product, an acknowledgment in the product documentation would be
  appreciated but is not required.

– Altered source versions must be plainly marked as such, and must not
  be misrepresented as being the original software.

– This notice may not be removed or altered from any source distribution.
```

## Khronos SPIR-V headers

- Where: `runtime/third_party/dxbc/include/spirv/thirdparty/spirv.hpp` and `GLSL.std.450.h`, shipped with the DXVK
  translator above.

```
Copyright (c) 2014-2024 The Khronos Group Inc.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and/or associated documentation files (the "Materials"),
to deal in the Materials without restriction, including without limitation
the rights to use, copy, modify, merge, publish, distribute, sublicense,
and/or sell copies of the Materials, and to permit persons to whom the
Materials are furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Materials.

MODIFICATIONS TO THIS FILE MAY MEAN IT NO LONGER ACCURATELY REFLECTS KHRONOS
STANDARDS. THE UNMODIFIED, NORMATIVE VERSIONS OF KHRONOS SPECIFICATIONS AND
HEADER INFORMATION ARE LOCATED AT https://www.khronos.org/registry/

THE MATERIALS ARE PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
FROM,OUT OF OR IN CONNECTION WITH THE MATERIALS OR THE USE OR OTHER DEALINGS
IN THE MATERIALS.
```

## AMD FidelityFX Super Resolution 1: MIT

- Where: `runtime/graphics/metal/shaders/mtlfx_rcas.comp` adapts RCAS (the sharpening pass of AMD's `ffx_fsr1.h`)
  to linear HDR input. It is compiled to SPIR-V and embedded in `libmachlator.so`, and sharpens the output of a game's
  MetalFX spatial upscaler (and of its temporal one when neither FSR 3.1 nor SGSR 2 can run). `fsr1_easu.frag` and `fsr1_rcas.frag` adapt EASU and RCAS as fragment passes for the
  "AMD FSR 1" choice of the overlay's upscaler (games without a MetalFX upscaler), which enlarges the frame to the
  screen when it is presented (`present_up` in `metal_runtime_present.inl`).
- Original: AMD FidelityFX FSR 1.0, <https://github.com/GPUOpen-Effects/FidelityFX-FSR>.

```
Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
```

## Mesa BPTC tables: MIT

- Where: `runtime/graphics/metal/shaders/bcn_decode_tables.glsl` holds the BC6H / BC7 partition, anchor and mode
  tables of Mesa's `src/util/format/texcompress_bptc_tmp.h`, repacked for GLSL. They are part of the GPU decoder
  `bcn_decode.comp` (written for this project), which unpacks BC textures on GPUs without BC support. Compiled to
  SPIR-V and embedded in `libmachlator.so`.
- Original: <https://gitlab.freedesktop.org/mesa/mesa>, `src/util/format/texcompress_bptc_tmp.h`.

```
Copyright (C) 2014 Intel Corporation

Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the "Software"),
to deal in the Software without restriction, including without limitation
the rights to use, copy, modify, merge, publish, distribute, sublicense,
and/or sell copies of the Software, and to permit persons to whom the
Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice (including the next
paragraph) shall be included in all copies or substantial portions of the
Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
DEALINGS IN THE SOFTWARE.
```

## Qualcomm Snapdragon Game Super Resolution 2: BSD-3-Clause

- Where: `runtime/graphics/metal/shaders/sgsr2_convert.comp` and `sgsr2_upscale.comp` are adapted from the two-pass
  compute variant of SGSR 2 (`sgsr/v2/include/glsl_2_pass_cs/`, commit d926f07). The changes are listed in the header
  of each file: the game's MetalFX inputs (reversed-Z depth, full-screen motion vectors), dynamic resolution, NaN
  cleaning, push constants instead of the uniform buffer, the five-sample path only. They are compiled to SPIR-V and
  embedded in `libmachlator.so`, and power the "SGSR 2" choice of the game's MetalFX upscaler.
- `runtime/graphics/metal/shaders/sgsr1.frag` adapts the one-pass SGSR 1 fragment shader (copyright 2023, same
  licence and repository) for the "Snapdragon SGSR 1" choice of the overlay's upscaler (games without a MetalFX
  upscaler), compiled to SPIR-V and embedded in `libmachlator.so`.
- Original: Snapdragon Game Super Resolution, <https://github.com/SnapdragonStudios/snapdragon-gsr>.

```
Copyright (c) 2023-2024, Qualcomm Innovation Center, Inc. All rights reserved.
SPDX-License-Identifier: BSD-3-Clause

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

1. Redistributions of source code must retain the above copyright notice, this
   list of conditions and the following disclaimer.

2. Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.

3. Neither the name of the copyright holder nor the names of its
   contributors may be used to endorse or promote products derived from
   this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```

## AMD FidelityFX Super Resolution 3.1 (upscaler, frame interpolation, optical flow): MIT

- Where: `runtime/third_party/fsr3/` holds GLSL shaders of the FidelityFX SDK 1.1.4 (FSR 3.1.4): `gpu/` (common
  headers, `fsr3upscaler/`, `frameinterpolation/`, `opticalflow/`, `spd/`, `fsr1/`) and `passes/` (the compute passes:
  eight of the upscaler, ten of frame interpolation, seven of optical flow). `tools/build_fsr3_shaders.py` compiles
  them to SPIR-V (`runtime/graphics/metal/shaders/fsr3_*.spv.inc`, `fsr3fi_*.spv.inc`, `fsr3of_*.spv.inc`), which is
  embedded in `libmachlator.so`. Shaders only: AMD's host library is not used, the code that records the passes is
  written for this project (`metal_runtime_mtlfx.inl`, `metal_runtime_mtlfx_fsrfg.inl`).
- The upscaler powers the "FSR 3.1" choice of the game's MetalFX upscaler. Changed (marked "Machlator"):
  `gpu/fsr3upscaler/ffx_fsr3upscaler_callbacks_glsl.h`: the game's colour, depth and motion vectors are read from
  2D-array views with clamped coordinates, standard depth is flipped by a specialization constant, NaN/Inf in the
  inputs are cleaned, the output is a 2D-array storage image written only inside the output size, the two samplers
  moved to bindings 13 and 14, and the luma history is declared rgba16f.
- Frame interpolation and optical flow power the "FSR 3.1" frame generation (the game's own frame generation and frame
  generation at present). Changed (marked "Machlator"):
  `gpu/frameinterpolation/ffx_frameinterpolation_callbacks_glsl.h`: the game's depth and motion vectors are read from
  2D-array views with clamped coordinates, standard depth is flipped by a specialization constant, non-finite motion is
  cleaned, the sampler moved to binding 20, the output image has a fixed format (rgba8 or rgba16f, two permutations)
  and can hold its colour in BGRA byte order (the constant buffer's spare word says so);
  `gpu/frameinterpolation/ffx_frameinterpolation.h`: an optional guard for a UI drawn into the frame;
  `gpu/frameinterpolation/ffx_frameinterpolation_inpainting.h`: a translucent UI is put over the generated scene by the
  share of the scene seen through it;
  `gpu/opticalflow/ffx_opticalflow_compute_optical_flow_v5.h` and
  `passes/ffx_opticalflow_compute_optical_flow_advanced_pass_v5.glsl`: the two reductions over the work group use
  shared memory and atomics instead of subgroup (wave) operations, so the pass does not depend on the GPU's subgroup
  size.
- Original: AMD FidelityFX SDK, <https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK>.
- The licence text ships in the APK as `assets/licenses/AMD-FidelityFX-MIT.txt`.

```
Copyright (C) 2024 Advanced Micro Devices, Inc.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files(the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and /or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions :

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
```

## Kotlin standard library: Apache-2.0

- Where: the launcher and the in-game overlay are written in Kotlin. The build dexes `kotlin-stdlib.jar`, from the
  Kotlin compiler it builds with, into the APK.
- Copyright JetBrains s.r.o. and Kotlin Programming Language contributors. <https://github.com/JetBrains/kotlin>
- Licence: Apache License, Version 2.0, <https://www.apache.org/licenses/LICENSE-2.0>. The build copies the licence
  and the NOTICE file of the compiler distribution it uses into the APK (`Kotlin-Apache-2.0.txt`,
  `Kotlin-NOTICE.txt`).

## Libraries of the launcher's Steam client: MIT, BSD, Apache-2.0

- Where: the launcher's Steam sign-in and downloads (`SteamSession.kt`, `SteamDownload.kt`) use JavaSteam. The
  libraries are not in the repository: `tools/steam_libs.py` downloads pinned versions from Maven Central, checks each
  file against a recorded SHA-256, and the build dexes them into the APK unmodified.
- JavaSteam 1.8.0 and its depot downloader (in.dragonbra): MIT, <https://github.com/Longi94/JavaSteam>
- Bouncy Castle 1.83 (org.bouncycastle): MIT, <https://www.bouncycastle.org/licence.html>
- Protocol Buffers 4.31.1 (com.google.protobuf): BSD-3-Clause, <https://github.com/protocolbuffers/protobuf>
- SLF4J API 2.0.17 (org.slf4j): MIT, <https://www.slf4j.org/license.html>
- XZ for Java 1.10 (org.tukaani): BSD Zero Clause, <https://tukaani.org/xz/java.html>. It also unpacks disk images
  packed with LZMA (`DmgImage.kt`).
- zstd-jni 1.5.7-6 with Zstandard (com.github.luben): BSD-2-Clause, <https://github.com/luben/zstd-jni>. Its native
  library is in the APK as `libzstd-jni-1.5.7-6.so`.
- Ktor 3.3.3 (io.ktor): Apache-2.0, <https://github.com/ktorio/ktor>
- OkHttp 5.3.2 and Okio 3.16.4 (com.squareup): Apache-2.0, <https://github.com/square>
- kotlinx.coroutines 1.10.2, kotlinx.serialization 1.9.0, kotlinx-io 0.8.0 (org.jetbrains.kotlinx): Apache-2.0
- Apache Commons Lang 3.20.0 (org.apache.commons): Apache-2.0, <https://commons.apache.org/proper/commons-lang/>
- In the APK: `assets/licenses/Steam-LIBRARIES.txt` (this list) and the licence and notice files found inside the
  libraries (`Steam-*.txt`). The text of the Apache License 2.0 is `Kotlin-Apache-2.0.txt`.

## LLVM libc++ and libc++abi: Apache-2.0 WITH LLVM-exception

- Where: every native library is linked with `-static-libstdc++` against the Android NDK's libc++.
- Licence: Apache License v2.0 with LLVM Exceptions, <https://llvm.org/LICENSE.txt>. The LLVM exception allows
  portions of the runtime that are embedded in object code to be redistributed without the attribution requirements
  of the Apache licence. They are listed here for completeness.

---

## CyPort: MIT

CyPort (<https://github.com/Thijs2004/CyPort>) runs the macOS build of Cyberpunk 2077 on iOS. CyPort-Android is a
separate project for Android. It reuses none of CyPort's iOS code (Swift launcher, UIKit, direct Metal). It does use
CyPort as a technical specification: its approach to retargeting load commands, the list of AppKit / IOKit /
CoreAudio classes and stubs the game needs, and its ideas for memory patches, worker threads and input. In particular:

- `tools/android_retarget.py` follows the method of CyPort's `tools/ios_retarget.py`: parse the load commands, and
  check the expected bytes before every patch;
- the GOG Galaxy SignIn timeout shim in `runtime/loader/symbol_resolver.cpp` follows CyPort's idea of not waiting for a
  desktop client that is not there.

CyPort's licence notice is reproduced below for those adapted parts:

```
MIT License

Copyright (c) 2026 Thijs Mussig

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```
