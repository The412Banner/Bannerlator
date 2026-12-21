#!/usr/bin/env bash
# Builds lsfg-hostcheck (main.cpp + the app's lsfg_dll.cpp / lsfg_dxbc.cpp + vendored DXVK dxbc) for
# the build machine. Offline test only; not part of the app. VULKAN_INCLUDE: a directory with
# vulkan/vulkan.h when the host has none (the NDK sysroot's include dir works).
#   build.sh OUT_DIR        (CXX / LIBS override the compiler and link libraries)
set -euo pipefail
OUT="${1:?usage: build.sh OUT_DIR}"
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
CPP="$ROOT/app/src/main/cpp"
DX="$CPP/thirdparty/dxbc"
mkdir -p "$OUT/obj"
CXX="${CXX:-g++}"
FLAGS=(-std=c++17 -O2 -fPIC -w -I"$HERE" ${VULKAN_INCLUDE:+-isystem "$VULKAN_INCLUDE"} -I"$CPP/winlator" -isystem "$DX/include/dxbc" -isystem "$DX/include/spirv" -isystem "$DX/include/util" -isystem "$DX/include/dxvk")
objs=()
for f in "$DX"/src/dxbc/*.cpp "$DX"/src/spirv/*.cpp "$DX"/src/util/*.cpp "$CPP/winlator/lsfg/lsfg_dll.cpp" "$CPP/winlator/lsfg/lsfg_dxbc.cpp" "$HERE/main.cpp"; do
    o="$OUT/obj/$(basename "$(dirname "$f")")_$(basename "$f" .cpp).o"
    objs+=("$o")
    if [ ! -f "$o" ] || [ "$f" -nt "$o" ]; then "$CXX" "${FLAGS[@]}" -c "$f" -o "$o" & fi
done
wait
"$CXX" -o "$OUT/lsfg-hostcheck" "${objs[@]}" ${LIBS:--ldl -lpthread}
ls -l "$OUT/lsfg-hostcheck"
