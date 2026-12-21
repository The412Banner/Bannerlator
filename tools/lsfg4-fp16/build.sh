#!/usr/bin/env bash
# Builds liblsfg4fp16.so (app/src/main/cpp/winlator/lsfg/fp16): SPIRV-Tools half-precision
# conversion for the LSFG 4 shader cache. SPIRV-Tools and SPIRV-Headers are fetched at the commits
# pinned in pins.env (the same commits snoozeGG's LSFG4-Android pins as submodules) and checked by
# their git commit id.
#
#   build.sh android OUT.so     arm64-v8a, needs ANDROID_NDK_HOME (CI: _build.yml, cached)
#   build.sh host OUT.so        the build machine, for offline tests
#
# WORK (default: $TMPDIR/lsfg4-fp16) holds the checkouts and the build tree.
set -euo pipefail

MODE="${1:?usage: build.sh android|host OUT.so}"
OUT="${2:?usage: build.sh android|host OUT.so}"
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
SRC="$ROOT/app/src/main/cpp/winlator/lsfg/fp16"
# shellcheck source=pins.env
. "$HERE/pins.env"
WORK="${WORK:-${TMPDIR:-/tmp}/lsfg4-fp16}"
mkdir -p "$WORK"

fetch() { # dir url commit
    local dir="$1" url="$2" commit="$3"
    if [ -d "$dir/.git" ] && [ "$(git -C "$dir" rev-parse HEAD 2>/dev/null)" = "$commit" ]; then
        return 0
    fi
    rm -rf "$dir"
    git init -q "$dir"
    git -C "$dir" remote add origin "$url"
    local n
    for n in 1 2 3; do
        if git -C "$dir" fetch -q --depth 1 origin "$commit"; then break; fi
        [ "$n" = 3 ] && { echo "fetch of $url @ $commit failed" >&2; exit 1; }
        sleep $((n * 10))
    done
    git -C "$dir" -c advice.detachedHead=false checkout -q FETCH_HEAD
    test "$(git -C "$dir" rev-parse HEAD)" = "$commit" || { echo "$url: got $(git -C "$dir" rev-parse HEAD), want $commit" >&2; exit 1; }
}

fetch "$WORK/spirv-tools" https://github.com/KhronosGroup/SPIRV-Tools.git "$SPIRV_TOOLS_COMMIT"
fetch "$WORK/spirv-headers" https://github.com/KhronosGroup/SPIRV-Headers.git "$SPIRV_HEADERS_COMMIT"

GEN=()
command -v ninja >/dev/null 2>&1 && GEN=(-G Ninja)
ARGS=(
    -DCMAKE_BUILD_TYPE=Release
    -DSPIRV_TOOLS_DIR="$WORK/spirv-tools"
    -DSPIRV_HEADERS_DIR="$WORK/spirv-headers"
    -DSPIRV_TOOLS_COMMIT="${SPIRV_TOOLS_COMMIT:0:12}"
)
case "$MODE" in
    android)
        NDK="${ANDROID_NDK_HOME:?ANDROID_NDK_HOME not set}"
        BUILD="$WORK/build-android"
        ARGS+=(
            -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake"
            -DANDROID_ABI=arm64-v8a
            -DANDROID_PLATFORM=android-26
            -DANDROID_STL=c++_static
        )
        ;;
    host)
        BUILD="$WORK/build-host"
        ;;
    *) echo "mode: android or host" >&2; exit 1 ;;
esac

cmake -S "$SRC" -B "$BUILD" "${GEN[@]}" "${ARGS[@]}"
cmake --build "$BUILD" --target lsfg4fp16 --parallel "$(nproc)"
mkdir -p "$(dirname "$OUT")"
cp "$BUILD/liblsfg4fp16.so" "$OUT"
ls -l "$OUT"
