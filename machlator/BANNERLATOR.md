# Machlator in Bannerlator ("Mac games")

This folder is **Machlator 0.4.12** by **[K1rAQu](https://github.com/K1rAQu)**
([K1rAQu/Machlator](https://github.com/K1rAQu/Machlator), tag `v0.4.12`, commit `544576e`), built into Bannerlator as
its Mac games part. Machlator runs native macOS arm64 games straight on the phone: it loads the game's own Mach-O
binaries and provides the parts of macOS a game uses (Darwin layer, Objective-C runtime, frameworks, Metal on Vulkan).
No Wine, no container, no CPU emulation.

Licence: Machlator's own code is MIT (`LICENSE`, © 2026 K1rAQu and the CyPort-Android contributors).
`runtime/third_party/lsfg/` is GPL-3.0, `runtime/third_party/dxbc/` zlib, `runtime/third_party/fsr3/` see its
`LICENSE.txt`; `THIRD_PARTY_NOTICES.md` lists every component. Both files also ship in the APK under
`assets/licenses/`.

## What was taken

- `runtime/` as it is.
- `android-app/src/main/{kotlin,cpp,res,assets}` → `src/main/` (Kotlin package `com.K1rAQu.Machlator` kept: the JNI
  symbols and the native code's class lookups use it).
- `android-app/CMakeLists.txt` → `CMakeLists.txt`.

Left out: `tests/`, `tools/`, `linux/`, the `.github` workflow, and Machlator's own APK build (`tools/build_apk.py`).

## Changes against 0.4.12

- `AndroidManifest.xml` written for a library: no `<application>` attributes (the host's apply; Bannerlator already
  extracts native libs, which the custom-driver hook needs), no launcher entry on `LibraryActivity`, no
  `AppUpdateReceiver`, provider authorities `${applicationId}.logs` / `.saves`, Machlator's theme set on its two
  launcher screens.
- `res/`: Machlator's launcher icons removed (they would mix into Bannerlator's own launcher icon).
- `AppUpdate.kt`: the self-updater is off inside Bannerlator (`BannerlatorHost.EMBEDDED`). Bannerlator's package
  names `com.tencent.ig` and `com.ludashi.benchmark` are also Machlator variant names, so it would otherwise offer
  Machlator APKs.
- `LibraryActivity.kt`: `EXTRA_ADD_GAME` opens the add-a-game choice at once (Bannerlator's "+" → Mac game).
- `BannerlatorHost.kt` (new).
- `CMakeLists.txt`: `RUNTIME_DIR` points at `runtime/` here; the defines and flags `tools/build_apk.py` adds
  (`MLR_BUILD_VERSION_RAW`, `MLR_TRANSLATOR_ID`, `-gline-tables-only -fno-omit-frame-pointer`).
- `build.gradle` (new): library module, minSdk 31, c++_static, NDK as the app's. JavaSteam comes from the fork
  Bannerlator already ships (`io.github.joshuatam:javasteam`, same packages as JavaSteam 1.8.0).

## Updating to a newer Machlator

1. Copy the same folders again, re-apply the changes above (each is marked `Bannerlator:` in the code).
2. Recompute `MLR_TRANSLATOR_ID`: the first 16 hex digits of the SHA-256 over every `.cpp/.hpp/.inl/.h` in
   `runtime/graphics/metal/` except `metal_runtime*`, file name then contents (CRLF → LF), in sorted order
   (`tools/build_apk.py` `translator_id()`). A wrong id only empties the shader cache once.
3. Compare `tools/build_apk.py` (flags, downloaded jars) with `build.gradle` and `CMakeLists.txt`.
