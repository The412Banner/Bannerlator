# Third-Party Notices

This file lists third-party components that are **not** covered by this project's GPL-3.0
license and are used under their own terms.

## Samsung Galaxy Performance SDK

The optional **Galaxy Performance** feature (`com.winlator.star.perf.galaxy.*`) integrates
Samsung's **Galaxy Performance SDK** (`com.samsung.sdk.sperf`, `perfsdk-v1.0.0.jar`) to control
CPU / GPU / RAM-bus performance levels on Samsung Galaxy devices.

- The SDK is **proprietary to Samsung Electronics** and is **NOT** covered by this project's
  GPL-3.0 license. It is used under the terms of Samsung's SDK License Agreement.
- The SDK jar is **not distributed with this repository**. It is git-ignored and must be
  supplied at build time by the person building the app (see
  `app/libs/GalaxyPerf/README.md`). The application references the SDK only through reflection
  and functions normally, with the feature dormant, when the jar is absent.
- Source: https://developer.samsung.com/galaxy-performance
- If you redistribute a build that bundles this SDK, verify your right to redistribute it under
  the license you accepted.

## NeuralScale in-game upscaler (Winlator-NeuralScale v6)

The in-game upscaler (`app/src/main/cpp/neuralscale/`, the Vulkan layer `libVkLayer_winlator_fsr4_npu.so` and the
core pack `assets/neuralscale/neuralscale-core.tzst`) is ported from
[michaelisomer-cyber/Winlator-NeuralScale](https://github.com/michaelisomer-cyber/Winlator-NeuralScale) release v6,
commit `6d102e3386093368311ae5a1592a44b04d535591`, by michaelisomer-cyber (a fork of StevenMXZ/Winlator-Ludashi).

- **Layer and bridge DLLs** (`layer/`, `bridges/`): GPL-3.0, the licence in that repository's `LICENSE` (no file
  there says "or later"). Bannerlator changes are separate commits; some follow the DroidDeck port
  (Droid-Deck/DroidDeck). The NGX and NVAPI shims follow OptiScaler's approach.
- **AMD FidelityFX / FSR data** (`fsr4/fsr411_full/`, `fsr4/fsr412_lite/` in the pack: FSR 4.1.1 Full and FSR 4.1.2
  Lite SPIR-V passes, weights and network descriptions; the AMD RCAS parts of the FSR 3.1-style passes): AMD's MIT
  licence, as shipped by [dvj5411/fsr4vk](https://github.com/dvj5411/fsr4vk) (one of the FSR 4 references
  NeuralScale credits), text in `app/src/main/cpp/neuralscale/LICENSES/AMD-FidelityFX-SDK-MIT.txt`. The current
  AMD FidelityFX SDK licence file (`docs/license.md`) lists the FSR 4 ML files outside its MIT section; their MIT
  status rests on fsr4vk's statement and was not confirmed with AMD.
- **Qualcomm Snapdragon Game Super Resolution 2** (`fsr4/sgsr2_*.spv`, from `layer/shaders/sgsr2_*.comp`, based on
  [SnapdragonStudios/snapdragon-gsr](https://github.com/SnapdragonStudios/snapdragon-gsr)): BSD-3-Clause, text in
  `app/src/main/cpp/neuralscale/LICENSES/Qualcomm-SGSR-BSD-3-Clause.txt`.
- **Qualcomm QNN / QAIRT HTP runtime**: **not** in this repository or the APK. The NPU engines use the phone's own
  QNN runtime or a separate NPU pack that carries Qualcomm's own licence.
- **Pre-built NPU graphs** (`assets/neuralscale/npu-graphs/<key>/*_cache.bin`): the FSR 4.1.2 Lite and FSR 4.1.1 Full
  graphs above, compiled for Hexagon HTP v79 on an AYN Odin 3 Portal by the layer's own on-device compile (QAIRT
  2.48.40 from the NPU pack). Shipped so a v79 phone does not compile them in its first game; used only with that
  NPU pack and upscaler data version (the folder name), otherwise compiled on the device as before.

## Material icons (androidx.compose.material:material-icons-extended 1.6.1)

`app/src/main/java/androidx/compose/material/icons/` holds 215 icon source files copied unchanged from the
sources jar of `androidx.compose.material:material-icons-extended-android:1.6.1` (Google Maven), the icons
Bannerlator uses that are not in `material-icons-core`. Copyright The Android Open Source Project, Apache
License 2.0 (header kept in every file). The full library is no longer a dependency.
