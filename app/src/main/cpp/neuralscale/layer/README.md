# Winlator Ludashi — FSR 4.1.1 on Qualcomm Hexagon HTP v81 NPU

This directory implements the in-process zero-copy **AMD FSR 4.1.1 INT8 + Qualcomm Hexagon HTP v81 NPU** upscaling stack for Winlator Ludashi (targeting Snapdragon 8 Elite Gen 5 / Adreno 840 / Hexagon HTP v81, and clean-fallback compatible on other Adreno devices).

## Architecture

```text
Windows Game (Wine / Proton / FEX / Box64)
  ├─ Native FSR 3.1 / 4 (Vulkan or DX12 via vkd3d-proton):
  │    amd_fidelityfx_{vk,dx12}.dll / amd_fidelityfx_upscaler_{vk,dx12}.dll
  ├─ DLSS -> FSR 4 (OptiScaler-style, e.g. RDR2 Vulkan or RotTR DX12):
  │    nvngx.dll / _nvngx.dll + nvapi64.dll
  └─ Optional external OptiScaler (FSR2/XeSS -> amd_fidelityfx_*.dll)
         │  in-process zero-copy Vulkan Seam Mailbox + Doorbell (vkCmdUpdateBuffer)
         ▼
Android Native Vulkan Layer: libVkLayer_winlator_fsr4_npu.so (VK_LAYER_WINLATOR_fsr4_npu)
  ├─ pass-00.spv (auto-exposure) + pass-01-npu.spv (reprojection -> AHardwareBuffer)
  ├─ Async GPU-retire-gated Hexagon HTP v81 worker (libQnnHtp.so -> nf4_k1h.bin / nf4up_k1h.bin)
  └─ pass-28.spv (postprocess + history accumulation) -> blit to game output VkImage
```

## Staging the Proprietary QNN HTP v81 & FSR 4.1.1 Assets

Neither AMD's FSR 4.1.1 model weights/SPIR-V shaders nor Qualcomm's QNN runtime binaries are redistributed in this repo. Winlator supports **two** ways to supply them:

### Option 1: Runtime folder on device (no APK rebuild needed)
Copy your asset pack onto the phone at **`/sdcard/Download/fsr4_npu/`** (or `/sdcard/Winlator/fsr4_npu/`):

```text
/sdcard/Download/fsr4_npu/
├── jni/arm64-v8a/
│   ├── libQnnHtp.so
│   ├── libQnnHtpV81Stub.so
│   ├── libQairtHtpV81Stub.so
│   └── libQnnSystem.so
├── adsp/
│   ├── libQnnHtpV81.so
│   ├── libQnnHtpV81Skel.so
│   ├── libQairtHtpV81Skel.so
│   ├── libqnnhtpv81.cat
│   └── libqairthtpv81.cat
├── v81/
│   ├── nf4_k1h.bin        # 1080p Performance (2x)
│   └── nf4up_k1h.bin      # 1080p Ultra Performance (3x)
└── 1080/
    ├── performance/
    │   ├── pass-00.spv
    │   ├── pass-01-npu.spv
    │   ├── pass-28.spv
    │   └── initializers.bin
    └── ultraperf/
        ├── pass-00.spv
        ├── pass-01-npu.spv
        ├── pass-28.spv
        └── initializers.bin
```

On container launch, `Fsr4NpuManager` automatically syncs these into app-private storage (`filesDir/fsr4/`) with executable permissions so `dlopen()` and FastRPC ADSP loading pass Android SELinux checks.

### Option 2: Compile-time APK bundling
Pass Gradle properties pointing to the same folder structure:

```sh
./gradlew assembleDebug -PwinlatorFsr4Npu=true -PwinlatorFsr4AssetsDir=/path/to/fsr4_npu
```

## Container / Shortcut Modes

Select **FSR 4 (Hexagon NPU)** in Container or Shortcut settings:
- **Off**: Standard Winlator behavior (layer and bridge DLLs inactive).
- **Auto (FSR 4 + DLSS -> NPU)**: Spoofs RTX 4090 + unlocks both DLSS (Vulkan/DX12, e.g. RDR2) and native FidelityFX FSR 4.1.1, routing both to the Hexagon HTP NPU.
- **FSR 4 Native (RDNA 4 -> NPU)**: Spoofs AMD Radeon RX 9070 XT (`0x1002:0x7550`) + `VKD3D_SHADER_MODEL=6_8` for games that gate FSR 4 strictly on RDNA 4 GPUs.
- **DLSS -> FSR 4 (RTX / RDR2 -> NPU)**: Spoofs RTX 4090 + `VK_NVX_binary_import` + `nvapi64.dll` + `nvngx.dll` for DLSS titles like Red Dead Redemption 2.
- **Ultra Performance (3x NPU)**: Forces the 3x (`nf4up_k1h.bin`) NPU model.

## Rebuilding Windows Bridge DLLs
On Windows (with MSYS2 MinGW-w64 `x86_64-w64-mingw32-gcc`):
```powershell
powershell -ExecutionPolicy Bypass -File app\src\main\cpp\fsr4npu_win\build_win_dlls.ps1
```
