# runtime/third_party: code from other projects

The project rule is to write the runtime from scratch and not to pull in heavy dependencies.
This folder holds the one exception, made at the project owner's explicit request: LSFG frame generation. To keep
the exception contained, the LSFG code:

- is built into a **separate** library, `libmlr_lsfg.so` (target `mlr_lsfg` in `android-app/CMakeLists.txt`,
  `build_lsfg` in `tools/build_apk.py`);
- is **not linked** with `libmachlator.so`. The runtime opens it with `dlopen` only when the launcher has passed the path
  of a `Lossless.dll` (`runtime/graphics/framegen/lsfg_host.cpp`), and talks to it only through the C functions
  `lsfgb_*` (`lsfg/lsfg_bridge.h`);
- contains no Lossless Scaling shaders. They are read from the user's own `Lossless.dll` (Steam, app 993090), which
  is in neither the repository nor the APK.

| Folder | What it is | Where it comes from | Licence |
|---|---|---|---|
| `lsfg/` | The frame-generation engine: the LSFG 3.1 shader chain (alpha / beta / gamma / delta / generate), the pacer, the `Lossless.dll` parser, the shader cache | An Android port of lsfg-vk by way of Eden and WinNative (the exact origin: `THIRD_PARTY_NOTICES.md`, "LSFG frame-generation engine"), taken from the project owner's nx2android port (`dm/third_party/lsfg`) | **GPL-3.0** (`lsfg/LICENSE`) |
| `dxbc/` | DXVK's DXBC → SPIR-V translator (v2.6.2, split out into a standalone library) | The same port (`dm/third_party/dxbc`) | zlib (`dxbc/LICENSE.md`) |
| `fsr3/` | AMD FSR 3.1 shaders (GLSL): the upscaler (the "FSR 3.1" choice of the game's MetalFX upscaler), frame interpolation and optical flow (the "FSR 3.1" frame generation). Shaders only: `tools/build_fsr3_shaders.py` compiles them to SPIR-V (`runtime/graphics/metal/shaders/fsr3_*.spv.inc`, `fsr3fi_*.spv.inc`, `fsr3of_*.spv.inc`), which is compiled into `libmachlator.so`; the host code is our own (`metal_runtime_mtlfx.inl`, `mtlfx::fsr3`; `metal_runtime_mtlfx_fsrfg.inl`, `mtlfx::fsrfg`) | AMD FidelityFX SDK 1.1.4 (FSR 3.1.4), `sdk/include/FidelityFX/gpu` and `sdk/src/backends/vk/shaders/{fsr3upscaler,frameinterpolation,opticalflow}` | MIT (`fsr3/LICENSE.txt`) |

## Changes from the original sources

- `lsfg/lsfg_bridge.h`, `lsfg/lsfg_bridge.cpp`: rewritten for Machlator.
  - `lsfgb_start(dll, cache)` is given its paths explicitly. The original looked for `Lossless.dll` in the data
    folder.
  - `lsfgb_generate` takes a target index, so several generated frames fit in one command buffer.
  - `lsfgb_set_log` sets a receiver for log lines.
  - Translator exceptions are caught.
  - The "Vulkan 1.1 through extensions" path is off: the host only enables the needed features on 1.2+.
- `lsfg/lsfg_log_redirect.h`: new. It is force-included into every file in `lsfg/` and sends `__android_log_print`
  to the runtime's log (tags `MLR_FG/<engine tag>`).
- `lsfg/lsfg_bridge.cpp` also has `#undef __android_log_print` after its includes, so its own logcat fallback is the
  real function and not the redirect (which would call itself).
- The other files in `lsfg/`, and all of `dxbc/`, are unchanged. Only a `.gitignore` was removed from `dxbc/`.
- `fsr3/`: only shader files are taken (the GLSL ones of the upscaler, frame interpolation and optical flow; no HLSL,
  no debug view pass, no host library). Frame interpolation and optical flow (2026-12-08), changes marked "Machlator":
  - `fsr3/gpu/frameinterpolation/ffx_frameinterpolation_callbacks_glsl.h`: the game's depth and motion vectors are
    `texture2DArray`, read with coordinates clamped to the render size; standard depth is flipped by specialization
    constant 0; non-finite motion becomes 0; the sampler moved from binding 1000 to 20; the output image has a fixed
    format (`FFX_FRAMEINTERPOLATION_OUTPUT_FORMAT`: rgba8 or rgba16f, one permutation of the two storing passes each)
    instead of AMD's unformatted one; its three accessors swap red and blue when the constant buffer's spare word
    (AMD's `_pad1`) is set, for a frame that is then copied as raw bytes into a BGRA texture; `rw_mlr_ui_mask` (`r8ui`,
    binding 11 of `ffx_frameinterpolation_pass.glsl`) holds per-pixel static UI confidence across frames;
  - `fsr3/gpu/frameinterpolation/ffx_frameinterpolation_common.h`, `ffx_frameinterpolation.h` and
    `ffx_frameinterpolation_inpainting.h`: optional shader-side UI stabilization flag
    (`FFX_FRAMEINTERPOLATION_DISPATCH_MLR_UI_GUARD` in `dispatchFlags`, off by default) — prevents 3D disocclusion and
    post-reset warm-up from overriding clean optical-flow matches, pins stationary HUD pixels/strokes against moving 3D
    motion vectors via `rw_mlr_ui_mask`, and tightens anti-aliased glyph edges when combined with `HUDLess`;
  - `fsr3/gpu/opticalflow/ffx_opticalflow_compute_optical_flow_v5.h` and
    `fsr3/passes/ffx_opticalflow_compute_optical_flow_advanced_pass_v5.glsl`: `BlockSad64` and
    `SadMapMinReduction256` reduce over the work group through one shared word and atomics instead of subgroup (wave)
    operations (AMD's code is right only where a subgroup holds 32 or 64 invocations; phones differ), and the pass no
    longer defines `FFX_WAVE` or requires `GL_KHR_shader_subgroup_basic`.

  The upscaler's one changed file is
  `fsr3/gpu/fsr3upscaler/ffx_fsr3upscaler_callbacks_glsl.h` (changes marked "Machlator"):
  - colour, depth and motion vectors are `texture2DArray` (the game's textures only have 2D-array views), read with
    coordinates clamped to the render size;
  - standard (non-reversed) depth is flipped by specialization constant 0;
  - NaN/Inf in colour and motion vectors become 0, and colour is clamped to 65000;
  - the output is an `image2DArray`, written only inside the output size;
  - the two samplers moved from bindings 1000/1001 to 13/14;
  - the luma history is declared `rgba16f`, which matches its allocation.

## What this means for the licence

The engine is under GPL-3.0. The APK built by `tools/build_apk.py` contains `libmlr_lsfg.so`, so anyone who
distributes that APK must meet the GPL-3.0 terms for this library:

- **licence text:** it travels inside the APK, in `assets/licenses/GPL-3.0.txt`;
- **corresponding source:** the library's complete source, and the script that builds it, are in this repository.

The rest of the project is MIT-licensed. MIT is compatible with GPL-3.0, so if the APK as a whole is treated as one
combined work, it can be distributed under GPL-3.0 terms, and the MIT parts stay usable under MIT on their own.

To distribute an APK without GPL code, leave the library out: remove the `build_lsfg` call from
`tools/build_apk.py`. The runtime then writes `dlopen(libmlr_lsfg.so) failed` to the log and keeps working, without
LSFG frame generation (the game's MetalFX frame generation keeps its own generators, all but the LSFG one).

`THIRD_PARTY_NOTICES.md` in the repository root lists every third-party component.
