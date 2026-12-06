#!/usr/bin/env bash
# build.sh [out dir]: DInputRumbleTest.exe (i386) + DInputRumbleTest64.exe (x86_64) with mingw-w64.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
out="${1:-$here/out}"
mkdir -p "$out"
flags=(-O2 -s -std=c11 -Wall -Wextra -Wno-missing-field-initializers -mwindows -static -Wl,--no-insert-timestamp)
libs=(-ldinput8 -ldxguid -lgdi32 -luser32 -lole32)
i686-w64-mingw32-gcc "${flags[@]}" -o "$out/DInputRumbleTest.exe" "$here/rumbletest.c" "${libs[@]}"
x86_64-w64-mingw32-gcc "${flags[@]}" -o "$out/DInputRumbleTest64.exe" "$here/rumbletest.c" "${libs[@]}"
(cd "$out" && sha256sum DInputRumbleTest.exe DInputRumbleTest64.exe)
