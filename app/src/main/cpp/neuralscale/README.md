# NeuralScale in-game upscaler (native parts)

Ported from [michaelisomer-cyber/Winlator-NeuralScale](https://github.com/michaelisomer-cyber/Winlator-NeuralScale)
release `v6`, commit `6d102e3386093368311ae5a1592a44b04d535591`, by michaelisomer-cyber. That project is a fork of
[StevenMXZ/Winlator-Ludashi](https://github.com/StevenMXZ/Winlator-Ludashi) and is licensed under the GPL-3.0
(its `LICENSE`, copied to `LICENSES/GPL-3.0.txt`), the licence of this repository as well.

| Here | Upstream path at v6 | What |
| --- | --- | --- |
| `layer/` | `app/src/main/cpp/fsr4npu/` | Android Vulkan layer `VK_LAYER_WINLATOR_fsr4_npu` (`libVkLayer_winlator_fsr4_npu.so`) |
| `bridges/` | `app/src/main/cpp/fsr4npu_win/` | Windows x86-64 DLLs standing in for the game's DLSS / FidelityFX / FSR 2-3 / XeSS libraries |
| `data.sha256` | `app/src/main/assets/fsr4/` | sha256 of every data file the layer loads (SPIR-V passes, weights, `.wpack` networks), `adsp/` excluded |

The layer, its library name and its `WINLATOR_FSR4_*` environment variables keep the upstream names so later
NeuralScale releases merge with little work. Every change against the upstream copy is its own commit
(`git log -- app/src/main/cpp/neuralscale`); fixes taken from the DroidDeck port of NeuralScale r5
(Droid-Deck/DroidDeck branch `feat/neural-upscaler`) name the DroidDeck commit they follow.

## What the build makes

- `lib/arm64-v8a/libVkLayer_winlator_fsr4_npu.so`: `app/src/main/cpp/CMakeLists.txt` adds `layer/` (its own
  CMakeLists). v6 loads every SPIR-V pass at run time from `WINLATOR_FSR4_DIR`; `layer/shaders/*.comp` are the
  sources of some of them and are not compiled by the build.
- `assets/neuralscale/VK_LAYER_WINLATOR_fsr4_npu.json`: the implicit-layer manifest v6's launcher writes, with
  `"library_path": "@LIBRARY_PATH@"` for the launcher to replace with the `.so` path
  (`nativeLibraryDir/libVkLayer_winlator_fsr4_npu.so`). Bannerlator adds `enable_environment`
  `WINLATOR_FSR4_ENABLE=1` (v6 has none and loads it in every game, pacer-only when the upscaler is off);
  `WINLATOR_FSR4_DISABLE_LAYER=1` turns it off.
- `assets/neuralscale/neuralscale-core.tzst` (CI, never committed): `build-core-pack.sh`. zstd tar with
  `VERSION` (`neuralscale-v6-6d102e33-<PACK_REV>`), `LICENSES/`, `dll/` (the 12 bridge DLLs from
  `bridges/build.sh`) and `fsr4/` (the upstream `assets/fsr4/` tree without `adsp/`, fetched from the pinned commit
  and checked against `data.sha256`): `fsr4/` is the folder `WINLATOR_FSR4_DIR` points at. `PACK_REV` goes up
  whenever the pack's inputs change; the script stops when they changed without it.

Local run: `app/src/main/cpp/neuralscale/build-core-pack.sh /tmp/neuralscale-core.tzst` (needs curl, zstd,
python3 and llvm-mingw or `gcc-mingw-w64-x86-64`).

## Environment the layer reads

| Variable | Meaning |
| --- | --- |
| `WINLATOR_FSR4_DIR` (then `DM_FSR4_DIR`) | Data folder (`fsr4/` of the pack; QNN files of the NPU pack in `jni/arm64-v8a/` and `adsp/`). Unset: falls back to `com.winlator.cmod`'s folder |
| `WINLATOR_FSR4_ENABLE=1` | Manifest switch (Bannerlator): the loader loads the layer only with it |
| `WINLATOR_FSR4_DISABLE_LAYER=1` | Manifest switch: the loader skips the layer |
| `WINLATOR_FSR4_PACER_ONLY=1` | Upscaler off: only the present pacer / FPS limiter runs, no extension or feature changes |
| `WINLATOR_FSR4_BACKEND` (then `_ENGINE`) | Start engine: `auto`, `fsr3_gpu`, `sgsr2_gpu`, `fsr4_1_lite_npu`, `fsr4_1_lite_gpu`, `fsr4_1_full_npu`, `fsr4_1_full_gpu` |
| `WINLATOR_FSR4_NPU_SYNC` | Read, but v6 forces async in the pipelines |
| `WINLATOR_FSR4_SHARPNESS` | RCAS 0.0-1.0 (default 0.55) |
| `WINLATOR_FPS_LIMIT` | FPS limit for the pacer (0 = off) |
| `WINLATOR_FSR4_ANTI_THROTTLE` | Passed to the pipeline config; v6's pipeline no longer uses it |
| `WINLATOR_FSR4_CTRL_FILE` | Live control file, read every 100 ms: `enabled=`, `backend=`/`engine=`, `npu_sync=`, `sharpness=`, `fps_limit=`, `anti_throttle=`, `thermal_headroom=`, `batt_temp_c=` |
| `WINLATOR_FSR4_STATUS_FILE` | Status file the layer writes (engine, NPU state, sizes, timings, reason) |
| `WINLATOR_PACER_HB_FILE` | Pacer heartbeat file, touched every 500 ms |
| `WINLATOR_FSR4_POWER` | HTP power vote: `burst`, `turbo`, `balanced` (default), `low` |
| `WINLATOR_FSR4_NPU=1/0` | Bannerlator: whether this phone's NPU can run the engines; Auto picks Full NPU only with 1. Unset: v6's own check (SM8750/SM8850 or Adreno 830/840 plus a staged skel and wpack) |
| `WINLATOR_FSR4_HTP_ARCH` | Bannerlator: HTP arch (`v79`, `v81`, `v85`, ...); else from SoC properties or `/vendor/lib64/libQnnHtpV<NN>Stub.so` |
| `WINLATOR_FSR4_NATIVELIB_DIR`, `LD_LIBRARY_PATH` | Extra places for staged QNN libraries; `ADSP_LIBRARY_PATH` gets `<dir>/adsp` prepended |
| `WINLATOR_FSR4_APP_DESCRIPTOR_BUFFER=1` | Bannerlator: show `VK_EXT_descriptor_buffer` to games again (hidden by default) |
| `WINLATOR_FSR4_SPOOF_DLSS=1` | Report `VK_NVX_binary_import`/`VK_NVX_image_view_handle` and their stubs |
| `WINLATOR_FSR4_GPU_SPOOF` | `rtx` (RTX 2060) or `rdna4` (RX 9070 XT) device/driver identity; `off` |
| `WINLATOR_FSR4_VRAM_OVERRIDE=1` + `WINLATOR_FSR4_VRAM_MB` (then `WRAPPER_VMEM_MAX_SIZE`) | Reported VRAM, 512-65536 MB |
| `WINLATOR_FSR4_NONLINEAR_COLOR`, `_FORCE_AUTO_EXPOSURE`, `_DISABLE_DISPLAY_RES_MV`, `_AVOID_FSR4` | Per-game quirks |
| `WINLATOR_FSR4_RDR2_PATCH=1` | RDR2 executable patch (off: breaks Arxan builds) |
| `WINLATOR_FSR4_LOG` | `>=2`: verbose QNN log |

The bridges read `WINLATOR_FSR4_BACKEND`/`_ENGINE` (until the layer's live control word arrives),
`WINLATOR_FSR4_VRAM_MB`/`WRAPPER_VMEM_MAX_SIZE` (nvapi64), `WINLATOR_FSR4_SIGFIX` (nvapi64: `0` = no import-table and
signature hooks; unset or `1` = hooks, as v6 always installs them) and `WINLATOR_FSR4_LOG` (nvngx D3D12
diagnostics); they log to `C:\windows\temp\wl_fsr4_bridge.log`.

## Licences

`LICENSES/` goes into the pack: `NOTICE.txt` (what is in it and where it comes from), `GPL-3.0.txt`,
`AMD-FidelityFX-SDK-MIT.txt` (FSR 4 model and shader payloads, per dvj5411/fsr4vk) and
`Qualcomm-SGSR-BSD-3-Clause.txt` (SGSR 2 passes). Qualcomm's QNN runtime is not in this repository or the APK.
