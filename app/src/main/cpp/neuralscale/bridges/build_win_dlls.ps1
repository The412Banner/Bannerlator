$ErrorActionPreference = "Stop"
$srcDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$outDir = Resolve-Path (Join-Path $srcDir "..\..\assets") | ForEach-Object { Join-Path $_.Path "fsr4_bridge" }
New-Item -ItemType Directory -Force -Path $outDir | Out-Null

$cc = "x86_64-w64-mingw32-gcc"
$cflags = @("-O2", "-shared", "-Wall", "-Wextra", "-Wno-unused-function", "-static-libgcc", "-I$srcDir", "-I$srcDir\..\fsr4npu")

Write-Host "Building FidelityFX API 2.0 (FSR 4.1.1) Vulkan + DX12 bridge DLL..."
$ffxOut = Join-Path $outDir "amd_fidelityfx_vk.dll"
& $cc @cflags "$srcDir\wl_ffx_bridge.c" "$srcDir\wl_ffx_bridge.def" -lm -o $ffxOut
foreach ($alias in @("amd_fidelityfx_dx12.dll", "amd_fidelityfx_upscaler_vk.dll", "amd_fidelityfx_upscaler_dx12.dll", "amd_fidelityfx_loader_dx12.dll")) {
    Copy-Item -Force $ffxOut (Join-Path $outDir $alias)
}

Write-Host "Building Intel XeSS (libxess.dll) DX12 + Vulkan -> FSR 4 NPU bridge..."
$xessOut = Join-Path $outDir "libxess.dll"
& $cc @cflags "$srcDir\wl_xess_bridge.c" "$srcDir\libxess.def" -lm -o $xessOut

Write-Host "Building AMD FSR 3 (ffx_fsr3upscaler_x64.dll) DX12 + Vulkan -> FSR 4 NPU bridge..."
$fsr3Out = Join-Path $outDir "ffx_fsr3upscaler_x64.dll"
& $cc @cflags "$srcDir\wl_fsr23_bridge.c" "$srcDir\ffx_fsr3upscaler_x64.def" -lm -o $fsr3Out

Write-Host "Building AMD FSR 2 (ffx_fsr2_api_x64.dll) DX12 + Vulkan -> FSR 4 NPU bridge..."
$fsr2Out = Join-Path $outDir "ffx_fsr2_api_x64.dll"
& $cc @cflags "$srcDir\wl_fsr23_bridge.c" "$srcDir\ffx_fsr2_api_x64.def" -lm -o $fsr2Out

Write-Host "Building OptiScaler-style nvngx.dll (Vulkan + DX12 DLSS -> FSR 4 NPU)..."
$ngxOut = Join-Path $outDir "nvngx.dll"
& $cc @cflags "$srcDir\wl_ngx_bridge.c" "$srcDir\nvngx.def" -lm -o $ngxOut
foreach ($alias in @("_nvngx.dll", "nvngx_dlss.dll")) {
    Copy-Item -Force $ngxOut (Join-Path $outDir $alias)
}

Write-Host "Building nvapi64.dll RTX/DLSS unlock shim..."
$nvapiOut = Join-Path $outDir "nvapi64.dll"
& $cc @cflags "$srcDir\wl_nvapi_shim.c" "$srcDir\nvapi64.def" -o $nvapiOut

Get-ChildItem $outDir | Select-Object Name, Length
