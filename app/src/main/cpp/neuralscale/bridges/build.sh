#!/usr/bin/env bash
# Builds the NeuralScale bridge DLLs (Windows x86-64) from this folder:
#
#   build.sh OUTDIR
#
# OUTDIR gets the DLLs NeuralScale v6 ships in app/src/main/assets/fsr4_bridge/, minus its frame-generation ones
# (wl_ffx_fg_dx12.dll, wl_optifg_dxgi.dll). Same sources, .def files and aliases as v6's build_win_dlls.ps1; every
# DLL's exports are checked against its .def plus its source's dllexport names (pe_check.py), and the build fails
# when they differ. The DLLs are not stamped as Wine builtins (v6 stamps its WINEDLLPATH copies at install time).
#
# Compiler: $CC, else llvm-mingw's x86_64-w64-mingw32-clang from $LLVM_MINGW (CI: the bylaws/llvm-mingw that
# _build.yml caches for BANNERIN-XInput), else x86_64-w64-mingw32-clang or -gcc on PATH.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
layer="$here/../layer"
mkdir -p "${1:?usage: build.sh OUTDIR}"
out="$(cd "$1" && pwd)"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

cc="${CC:-}"
if [ -z "$cc" ]; then
  for c in "${LLVM_MINGW:-$HOME/.cache/llvm-mingw-bylaws-20250920}/bin/x86_64-w64-mingw32-clang" \
           x86_64-w64-mingw32-clang x86_64-w64-mingw32-gcc; do
    if command -v "$c" >/dev/null 2>&1; then cc="$c"; break; fi
  done
fi
[ -n "$cc" ] || { echo "neuralscale-bridges: no x86_64-w64-mingw32 compiler (set CC or LLVM_MINGW)" >&2; exit 1; }
echo "neuralscale-bridges: $("$cc" --version | head -1)"

# wl_seam_client.h includes "../fsr4npu/fsr4_seam_proto.h" (v6 layout). The seam contract lives once, in the layer
# folder: give it that path through an include dir instead of editing the upstream include.
mkdir -p "$work/inc" "$work/fsr4npu"
cp "$layer/fsr4_seam_proto.h" "$work/fsr4npu/fsr4_seam_proto.h"

# v6 flags (build_win_dlls.ps1) plus: stripped, no link timestamp and no build paths, so the output only depends on
# the sources and the compiler; no identical-code folding, which made a GCC build drop ffxConfigure's export
# (DroidDeck d78ff7dd).
cflags=(-O2 -shared -Wall -Wextra -Wno-unused-function -static-libgcc -I"$here" -I"$work/inc"
        -s -Wl,--no-insert-timestamp -ffile-prefix-map="$here"=. -ffile-prefix-map="$work"=.)
if "$cc" --version | grep -qi clang; then cflags+=(-Wl,--icf=none); else cflags+=(-fno-ipa-icf); fi

build() { # build NAME SOURCE DEF [libs]
  local name=$1 src=$2 def=$3
  shift 3
  mkdir -p "$work/out"
  # ld derives the image base from the -o name: link under the bare DLL name.
  (cd "$work/out" && "$cc" "${cflags[@]}" "$here/$src" "$here/$def" "$@" -o "$name")
  python3 -I "$here/pe_check.py" "$work/out/$name" "$here/$def" "$here/$src"
}

alias_of() { # alias_of SRC_NAME NAME...
  local src=$1
  shift
  for n in "$@"; do cp "$work/out/$src" "$work/out/$n"; done
}

build amd_fidelityfx_vk.dll wl_ffx_bridge.c wl_ffx_bridge.def -lm
alias_of amd_fidelityfx_vk.dll amd_fidelityfx_dx12.dll amd_fidelityfx_upscaler_vk.dll \
         amd_fidelityfx_upscaler_dx12.dll amd_fidelityfx_loader_dx12.dll
build libxess.dll wl_xess_bridge.c libxess.def -lm
build ffx_fsr3upscaler_x64.dll wl_fsr23_bridge.c ffx_fsr3upscaler_x64.def -lm
build ffx_fsr2_api_x64.dll wl_fsr23_bridge.c ffx_fsr2_api_x64.def -lm
build nvngx.dll wl_ngx_bridge.c nvngx.def -lm
alias_of nvngx.dll _nvngx.dll nvngx_dlss.dll
build nvapi64.dll wl_nvapi_shim.c nvapi64.def

names=(_nvngx.dll amd_fidelityfx_dx12.dll amd_fidelityfx_loader_dx12.dll amd_fidelityfx_upscaler_dx12.dll
       amd_fidelityfx_upscaler_vk.dll amd_fidelityfx_vk.dll ffx_fsr2_api_x64.dll ffx_fsr3upscaler_x64.dll
       libxess.dll nvapi64.dll nvngx.dll nvngx_dlss.dll)
[ "$(ls "$work/out" | sort)" = "$(printf '%s\n' "${names[@]}" | sort)" ] || {
  echo "neuralscale-bridges: unexpected outputs: $(ls "$work/out" | tr '\n' ' ')" >&2; exit 1; }
for n in "${names[@]}"; do install -m 644 "$work/out/$n" "$out/$n"; done
echo "neuralscale-bridges: ${#names[@]} DLLs in $out"
