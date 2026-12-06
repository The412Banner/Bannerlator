#!/usr/bin/env bash
# BANNERIN-DInput: build the replacement dinput8.dll / dinput.dll and their CI tests. Used by
# .github/workflows/_build.yml (DLLs into the APK assets) and .github/workflows/bannerin-dinput.yml.
#
#   build.sh toolchain        the pinned llvm-mingw (../xinput/build.sh's) and the Rust Windows targets
#   build.sh dlls <outdir>    <outdir>/{x86_64,i386,arm64x}/{dinput,dinput8}.dll, each export table
#                             (both views of an ARM64X image), import list and machine type checked,
#                             plus <outdir>/manifest.json
#   build.sh tests <outdir>   <outdir>/{x86_64,i386,aarch64}/: dinput_test.exe (the Wine test program)
#                             and the stand-in for Wine's DirectInput it runs against
#                             (bannerin_wine_dinput8.dll / bannerin_wine_dinput.dll, test/mock_dinput.c)
#   build.sh host             the Rust unit tests and the reader against the app's writer (cargo test)
#   build.sh wine-check <dlls dir> <root>...  our DLLs against the export tables of the Wine builtin
#                             DirectInput DLLs found under <root>, and every Wine module importing from
#                             one (winmm.dll, joy.cpl, ...) resolved against ours (test/wine_check.py)
#
# The code is Rust (src/, no_std), compiled once per Windows target into a static library and linked
# with the pinned bylaws/llvm-mingw like ../xinput: x86_64-pc-windows-gnullvm, i686-pc-windows-gnullvm,
# and for the ARM64X image (system32 of an arm64ec Wine) arm64ec-pc-windows-msvc (EC view) plus
# aarch64-pc-windows-gnullvm (native view), linked into one image (lld -m arm64xpe, the .def for the EC
# view, -defarm64native for the native view; ../xinput/src/notls.c ahead of the CRT so the image has no
# TLS directory). One library is linked once per DLL name with that name's .def file (def/), so each
# DLL has exactly the exports and ordinals of the Wine builtin it stands in for.
#
# Every DLL carries a VERSIONINFO resource with the file version of the Wine builtin it replaces.
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
XI="$HERE/../xinput"
LLVM_MINGW_VER="$(sed -n 's/^LLVM_MINGW_VER=//p' "$XI/build.sh")"
case "$(uname -m)" in
  aarch64|arm64) HOST_SUFFIX=-aarch64 ;;
  *) HOST_SUFFIX= ;;
esac
LLVM_MINGW="${LLVM_MINGW:-$HOME/.cache/llvm-mingw-bylaws-${LLVM_MINGW_VER}${HOST_SUFFIX}}"

DLLS="dinput dinput8"
ARCHES="x86_64 i386 arm64x"
RUST_TARGETS="x86_64-pc-windows-gnullvm i686-pc-windows-gnullvm aarch64-pc-windows-gnullvm arm64ec-pc-windows-msvc"

say() { printf '== bannerin-dinput: %s\n' "$*"; }
die() { printf '::error::bannerin-dinput: %s\n' "$*" >&2; exit 1; }

toolchain() {
  LLVM_MINGW="$LLVM_MINGW" "$XI/build.sh" toolchain >/dev/null
  export PATH="$LLVM_MINGW/bin:$PATH"
  command -v cargo >/dev/null || die "no cargo"
  if command -v rustup >/dev/null; then
    # shellcheck disable=SC2086
    rustup target add $RUST_TARGETS >/dev/null 2>&1 || rustup target add $RUST_TARGETS
  fi
  say "llvm-mingw $LLVM_MINGW_VER, $(rustc -V)"
}

# File version of the Wine builtin each DLL replaces (dlls/<name>/version.rc).
DLL_VERSIONS='dinput:5,1,2600,881 dinput8:5,1,2600,881'

windres_for() {
  case "$1" in
    x86_64) echo x86_64-w64-mingw32-windres ;;
    i386) echo i686-w64-mingw32-windres ;;
    arm64x) echo aarch64-w64-mingw32-windres ;;
    *) die "unknown arch $1" ;;
  esac
}

version_res() { # version_res <arch> <dll> <tmpdir> -> path of a COFF object with the DLL's VERSIONINFO
  local ver="" kv rc="$3/$2.rc" obj="$3/$2-ver-$1.o"
  for kv in $DLL_VERSIONS; do [ "${kv%%:*}" = "$2" ] && ver="${kv#*:}"; done
  [ -n "$ver" ] || die "no version for $2 in DLL_VERSIONS"
  cat >"$rc" <<EOF
1 VERSIONINFO
FILEVERSION $ver
PRODUCTVERSION $ver
FILEFLAGSMASK 0x3f
FILEFLAGS 0x0
FILEOS 0x40004
FILETYPE 0x2
FILESUBTYPE 0x0
BEGIN
  BLOCK "StringFileInfo"
  BEGIN
    BLOCK "040904b0"
    BEGIN
      VALUE "CompanyName", "The412Banner"
      VALUE "FileDescription", "BANNERIN-DInput DirectInput (Bannerlator)"
      VALUE "FileVersion", "${ver//,/.}"
      VALUE "InternalName", "$2"
      VALUE "LegalCopyright", "Copyright (C) The412Banner. GPL-3.0; parts ported from Wine (LGPL-2.1)"
      VALUE "OriginalFilename", "$2.dll"
      VALUE "ProductName", "Bannerlator"
      VALUE "ProductVersion", "${ver//,/.}"
    END
  END
  BLOCK "VarFileInfo"
  BEGIN
    VALUE "Translation", 0x409, 1200
  END
END
EOF
  "$(windres_for "$1")" "$rc" -O coff -o "$obj"
  echo "$obj"
}

# stdcall argument bytes of every export (i386 decoration).
I386_DECOR='DirectInput8Create:20 DirectInputCreateA:16 DirectInputCreateW:16 DirectInputCreateEx:20 DllCanUnloadNow:0 DllGetClassObject:12 DllRegisterServer:0 DllUnregisterServer:0'

def_for() { # def_for <arch> <dll> <tmpdir> -> path of the .def to link with
  local src="$HERE/def/$2.def"
  if [ "$1" != i386 ]; then echo "$src"; return; fi
  awk -v table="$I386_DECOR" 'BEGIN { n = split(table, a, " "); for (i = 1; i <= n; i++) { split(a[i], kv, ":"); m[kv[1]] = kv[2] } }
       ($1 in m) { sub($1, $1 "@" m[$1]) } { print }' "$src" > "$3/$2.def"
  echo "$3/$2.def"
}

# expected "<ordinal> <name|->" lines of a .def
def_exports() {
  awk 'f && NF && $1 !~ /^;/ { ord = ""; for (i = 2; i <= NF; i++) if ($i ~ /^@[0-9]+$/) ord = substr($i, 2);
                 name = $1; for (i = 2; i <= NF; i++) if ($i == "NONAME") name = "-";
                 print (ord == "" ? "?" : ord), name }
       /^EXPORTS/ { f = 1 }' "$1" | sort
}

# actual "<ordinal> <name|->" lines of a DLL (view: main | hybrid, see ../xinput/build.sh)
dll_exports() {
  llvm-readobj --coff-exports "$1" | awk -v view="${2:-main}" '
    /HybridObject \{/ { h = 1; next }
    (view == "main" && h) || (view == "hybrid" && !h) { next }
    /^ *Export \{/ { o = ""; n = "-"; r = "" }
    /^ *Ordinal:/ { o = $2 }
    /^ *Name:/ { if (NF >= 2) n = $2 }
    /^ *RVA:/ { r = $2 }
    /^ *\}/ { if (o != "" && r != "" && r != "0x0") print o, n; o = "" }' | sort
}

compare_exports() { # compare_exports <label> <file> <dll> <view>
  local want got
  want="$(def_exports "$HERE/def/$3.def")"
  got="$(dll_exports "$2" "$4")"
  if [ "$want" != "$got" ]; then
    printf 'want:\n%s\ngot:\n%s\n' "$want" "$got"
    die "$1 exports differ from def/$3.def"
  fi
}

check_dll() { # check_dll <arch> <dll name> <file>
  local arch="$1" name="$2" f="$3" fmts fmt hyb machine lc imports bad res
  fmts="$(llvm-readobj --file-headers "$f" | sed -n 's/^ *Format: //p')"
  fmt="$(sed -n 1p <<<"$fmts")"
  hyb="$(sed -n 2p <<<"$fmts")"
  case "$arch" in
    x86_64) [ "$fmt" = "COFF-x86-64" ] && [ -z "$hyb" ] || die "$f is $fmt${hyb:+ + $hyb}, want COFF-x86-64" ;;
    i386) [ "$fmt" = "COFF-i386" ] && [ -z "$hyb" ] || die "$f is $fmt${hyb:+ + $hyb}, want COFF-i386" ;;
    arm64x)
      machine="$(python3 -c 'import struct,sys; d=open(sys.argv[1],"rb").read(4096); o=struct.unpack_from("<I",d,0x3c)[0]; print(hex(struct.unpack_from("<H",d,o+4)[0]) if d[o:o+4]==b"PE\0\0" else "?")' "$f")"
      [ "$machine" = 0xaa64 ] || die "$f PE header machine is $machine, want 0xaa64 (ARM64)"
      [ "$hyb" = "COFF-ARM64EC" ] || die "$f has no ARM64EC hybrid view (formats: $(echo $fmts))"
      lc="$(llvm-readobj --coff-load-config "$f")"
      grep -q 'CHPEMetadata' <<<"$lc" || die "$f has no CHPE metadata"
      grep -q 'Arm64X' <<<"$lc" || die "$f has no ARM64X dynamic relocations"
      llvm-readobj --file-headers "$f" | grep -q 'TLSTableRVA: 0x[1-9a-fA-F]' && die "$f has a TLS directory"
      fmt="$fmt/$hyb/$machine"
      ;;
  esac
  compare_exports "$arch/$name.dll" "$f" "$name" main
  [ "$arch" != arm64x ] || compare_exports "$arch/$name.dll (EC view)" "$f" "$name" hybrid
  imports="$(llvm-readobj --coff-imports "$f" | sed -n 's/^ *Name: //p' | tr 'A-Z' 'a-z' | sort -u)"
  bad="$(grep -vxE 'kernel32\.dll|ws2_32\.dll|ucrtbase\.dll|msvcrt\.dll|api-ms-win-crt-[a-z0-9-]+\.dll' <<<"$imports" || true)"
  [ -z "$bad" ] || die "$arch/$name.dll imports $(echo $bad) (only kernel32, ws2_32 (force-feedback datagrams) and the C runtime are allowed)"
  grep -aq 'BANNERIN-DInput' "$f" || die "$arch/$name.dll lacks its BANNERIN-DInput marker"
  res="$(llvm-readobj --coff-resources "$f")"
  grep -q 'Type: VERSIONINFO (ID 16)' <<<"$res" || die "$arch/$name.dll has no VERSIONINFO resource"
  printf '     %-7s %-12s %7d bytes  %-24s imports: %s\n' "$arch" "$name.dll" "$(stat -c %s "$f")" "$fmt" "$(echo $imports)"
}

# The objects and archives the toolchain links into an aarch64 DLL (see ../xinput/build.sh).
native_link_inputs() { # native_link_inputs <tmpdir>
  printf 'int x;\n' > "$1/empty.c"
  aarch64-w64-mingw32-clang -shared -o "$1/empty.dll" "$1/empty.c" -lws2_32 -### 2>&1 | python3 -c '
import os, shlex, sys
line = [l for l in sys.stdin.read().splitlines() if "ld.lld" in l or "lld-link" in l]
if not line:
    sys.exit("no link line in the -### output")
toks = shlex.split(line[-1])
dirs = [t[2:] for t in toks if t.startswith("-L")]
out = []
for t in toks[1:]:
    if t.startswith("-l"):
        name = t[2:]
        hit = next((os.path.join(d, c) for d in dirs for c in ("lib%s.a" % name, "lib%s.dll.a" % name, "%s.lib" % name)
                    if os.path.isfile(os.path.join(d, c))), None)
        if not hit:
            sys.exit("cannot resolve -l%s in %s" % (name, dirs))
        out.append(hit)
    elif t.endswith((".o", ".a", ".obj", ".lib")) and os.path.isabs(t) and os.path.isfile(t):
        out.append(t)
seen = set()
print("\n".join(p for p in out if not (p in seen or seen.add(p))))
'
}

rust_lib() { # rust_lib <target> -> path of the static library
  (cd "$HERE" && cargo rustc --release --target "$1" --crate-type staticlib -q) >&2
  case "$1" in
    *-msvc) echo "$HERE/target/$1/release/bannerin_dinput.lib" ;;
    *) echo "$HERE/target/$1/release/libbannerin_dinput.a" ;;
  esac
}

dlls() {
  local out="${1:?usage: build.sh dlls <outdir>}" tmp arch name def lib lec la64 kill
  toolchain
  mkdir -p "$out"; out="$(cd "$out" && pwd)"
  tmp="$(mktemp -d)"
  for arch in $ARCHES; do
    mkdir -p "$out/$arch"
    case "$arch" in
      x86_64)
        lib="$(rust_lib x86_64-pc-windows-gnullvm)"
        for name in $DLLS; do
          x86_64-w64-mingw32-clang -shared -s -Wl,--no-insert-timestamp -o "$out/$arch/$name.dll" "$lib" \
            "$(version_res "$arch" "$name" "$tmp")" "$HERE/def/$name.def" -lws2_32 -lkernel32
          check_dll "$arch" "$name" "$out/$arch/$name.dll"
        done ;;
      i386)
        lib="$(rust_lib i686-pc-windows-gnullvm)"
        for name in $DLLS; do
          def="$(def_for i386 "$name" "$tmp")"
          i686-w64-mingw32-clang -shared -s -Wl,--no-insert-timestamp -Wl,--kill-at -o "$out/$arch/$name.dll" "$lib" \
            "$(version_res "$arch" "$name" "$tmp")" "$def" -lws2_32 -lkernel32
          check_dll "$arch" "$name" "$out/$arch/$name.dll"
        done ;;
      arm64x)
        lec="$(rust_lib arm64ec-pc-windows-msvc)"
        la64="$(rust_lib aarch64-pc-windows-gnullvm)"
        arm64ec-w64-mingw32-clang -O2 -c "$XI/src/notls.c" -o "$tmp/notls-arm64ec.o"
        aarch64-w64-mingw32-clang -O2 -c "$XI/src/notls.c" -o "$tmp/notls-aarch64.o"
        native_link_inputs "$tmp" >"$tmp/native-inputs"
        local nat=()
        mapfile -t nat <"$tmp/native-inputs"
        for name in $DLLS; do
          arm64ec-w64-mingw32-clang -shared -s -Wl,--no-insert-timestamp -Wl,-marm64xpe "-Wl,--Xlink=-defarm64native:$HERE/def/$name.def" \
            -o "$out/$arch/$name.dll" "$lec" "$tmp/notls-arm64ec.o" "$la64" "$tmp/notls-aarch64.o" \
            "$(version_res "$arch" "$name" "$tmp")" "$HERE/def/$name.def" "${nat[@]}" -lws2_32 -lkernel32
          check_dll "$arch" "$name" "$out/$arch/$name.dll"
        done ;;
    esac
  done
  rm -rf "$tmp"
  local ver
  ver="$(sed -n 's/^version = "\(.*\)"/\1/p' "$HERE/Cargo.toml" | head -1)"
  python3 - "$out" "$DLLS" "$ARCHES" "$ver" <<'PY'
import hashlib, json, os, sys
out, dlls, arches, ver = sys.argv[1], sys.argv[2].split(), sys.argv[3].split(), sys.argv[4]
files = []
for arch in arches:
    for name in dlls:
        p = os.path.join(out, arch, name + ".dll")
        files.append({"arch": arch, "name": name + ".dll", "asset": f"{arch}/{name}.dll",
                      "sha256": hashlib.sha256(open(p, "rb").read()).hexdigest()})
tag = hashlib.sha256("".join(f["sha256"] for f in files).encode()).hexdigest()[:12]
json.dump({"name": "BANNERIN-DInput", "version": ver + "+" + tag, "dlls": dlls, "arches": arches, "files": files},
          open(os.path.join(out, "manifest.json"), "w"), indent=1)
print(f"== bannerin-dinput: manifest.json: {len(files)} dlls, version {ver}+{tag}")
PY
}

cc_for() {
  case "$1" in
    x86_64) echo x86_64-w64-mingw32-clang ;;
    i386) echo i686-w64-mingw32-clang ;;
    aarch64) echo aarch64-w64-mingw32-clang ;;
    *) die "unknown arch $1" ;;
  esac
}

tests() {
  local out="${1:?usage: build.sh tests <outdir>}" arch cc tmp flags
  toolchain
  mkdir -p "$out"
  tmp="$(mktemp -d)"
  for arch in x86_64 i386 aarch64; do
    cc="$(cc_for "$arch")"
    flags="-std=gnu11 -O2 -Wall -Wextra -Werror -I$HERE/test"
    [ "$arch" = i386 ] && flags="$flags -msse2 -mfpmath=sse"
    mkdir -p "$out/$arch"
    # shellcheck disable=SC2086
    "$cc" $flags -o "$out/$arch/dinput_test.exe" "$HERE/test/dinput_test.c" -luuid -lws2_32
    for name in dinput dinput8; do
      local d="DINPUT_MOCK_V8=1"; [ "$name" = dinput ] && d="DINPUT_MOCK_V8=0"
      local mdef="$tmp/mock-$name-$arch.def"
      if [ "$name" = dinput8 ]; then
        printf 'LIBRARY bannerin_wine_dinput8.dll\nEXPORTS\n    DirectInput8Create%s\n    DllGetClassObject%s\n' \
          "$([ "$arch" = i386 ] && echo @20)" "$([ "$arch" = i386 ] && echo @12)" > "$mdef"
      else
        printf 'LIBRARY bannerin_wine_dinput.dll\nEXPORTS\n    DirectInputCreateEx%s\n    DllGetClassObject%s\n' \
          "$([ "$arch" = i386 ] && echo @20)" "$([ "$arch" = i386 ] && echo @12)" > "$mdef"
      fi
      local kill=""; [ "$arch" = i386 ] && kill="-Wl,--kill-at"
      # shellcheck disable=SC2086
      "$cc" $flags -D$d -shared $kill -o "$out/$arch/bannerin_wine_$name.dll" "$HERE/test/mock_dinput.c" "$mdef" -luuid -lkernel32
    done
    say "$arch: dinput_test.exe + mock bannerin_wine_dinput8.dll / bannerin_wine_dinput.dll"
  done
  rm -rf "$tmp"
}

host() {
  (cd "$HERE" && cargo test --no-fail-fast -- --test-threads=1)
}

wine_check() {
  local ours="${1:?usage: build.sh wine-check <dlls dir> <root>...}"
  shift
  [ "$#" -gt 0 ] || die "usage: build.sh wine-check <dlls dir> <root>..."
  LLVM_MINGW="$LLVM_MINGW" "$XI/build.sh" toolchain >/dev/null
  export PATH="$LLVM_MINGW/bin:$PATH"
  python3 -I "$HERE/test/wine_check.py" "$(cd "$ours" && pwd)" "$@"
}

case "${1:-}" in
  toolchain) toolchain ;;
  wine-check) shift; wine_check "$@" ;;
  dlls) dlls "${2:-}" ;;
  tests) tests "${2:-}" ;;
  host) host ;;
  *) die "usage: $0 toolchain | dlls <outdir> | tests <outdir> | host | wine-check <dlls dir> <root>..." ;;
esac
