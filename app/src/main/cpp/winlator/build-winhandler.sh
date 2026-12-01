#!/usr/bin/env bash
# Builds winhandler.exe (x86_64, GUI subsystem) from winhandler.c + winhandler.rc with the pinned
# bylaws/llvm-mingw that BANNERIN-XInput uses (fetched by its build.sh when missing), then checks the
# result: x86-64 machine type, a VERSIONINFO resource, and only the expected DLL imports.
#
#   build-winhandler.sh <out.exe>
#
# Used by .github/workflows/_build.yml (into app/src/main/assets) and bake-windows-exes.yml.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="${1:?usage: build-winhandler.sh <out.exe>}"
die() { printf '::error::winhandler: %s\n' "$*" >&2; exit 1; }

XI="$HERE/../bannerin/xinput/build.sh"
"$XI" toolchain >/dev/null
case "$(uname -m)" in aarch64|arm64) SUFFIX=-aarch64 ;; *) SUFFIX= ;; esac
MINGW="${LLVM_MINGW:-$HOME/.cache/llvm-mingw-bylaws-20250920$SUFFIX}/bin"
[ -x "$MINGW/x86_64-w64-mingw32-clang" ] || die "no llvm-mingw at $MINGW"

tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
mkdir -p "$(dirname "$OUT")"
"$MINGW/x86_64-w64-mingw32-windres" "$HERE/winhandler.rc" -O coff -o "$tmp/ver.o"
"$MINGW/x86_64-w64-mingw32-clang" -std=gnu11 -O2 -Wall -Wextra -Werror -mwindows -s \
  -Wl,--no-insert-timestamp -o "$OUT" "$HERE/winhandler.c" "$tmp/ver.o" -lws2_32

R="$("$MINGW/llvm-readobj" --file-headers --coff-resources "$OUT")"
grep -q 'Machine: IMAGE_FILE_MACHINE_AMD64' <<<"$R" || die "not an x86-64 image"
grep -q 'Type: VERSIONINFO (ID 16)' <<<"$R" || die "no VERSIONINFO resource"
I="$("$MINGW/llvm-readobj" --coff-imports "$OUT")"
imports="$(sed -n 's/^ *Name: //p' <<<"$I" | tr 'A-Z' 'a-z' | sort -u)"
bad="$(grep -vxE 'kernel32\.dll|user32\.dll|shell32\.dll|ws2_32\.dll|api-ms-win-crt-[a-z0-9-]+\.dll' <<<"$imports" || true)"
[ -z "$bad" ] || die "unexpected imports: $(echo $bad)"
printf '== winhandler: %s %d bytes md5 %s imports: %s\n' "$OUT" "$(stat -c %s "$OUT")" \
  "$(md5sum "$OUT" | cut -c1-8)" "$(echo $imports)"
