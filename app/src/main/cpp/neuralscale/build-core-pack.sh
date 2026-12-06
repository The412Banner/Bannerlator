#!/usr/bin/env bash
# Builds the NeuralScale core pack: the bridge DLLs and the data files the upscaler layer loads.
#
#   build-core-pack.sh OUT.tzst      (CI: app/src/main/assets/neuralscale/neuralscale-core.tzst, never committed)
#
# Layout (zstd-compressed tar, entry names without "./", like the APK's other .tzst assets):
#   VERSION     neuralscale-v6-<upstream commit, 8>-<PACK_REV>
#   LICENSES/   NOTICE.txt, GPL-3.0.txt, AMD-FidelityFX-SDK-MIT.txt, Qualcomm-SGSR-BSD-3-Clause.txt
#   dll/        the 12 Windows x86-64 bridge DLLs (bridges/build.sh)
#   fsr4/       Winlator-NeuralScale v6 app/src/main/assets/fsr4/ without adsp/, unchanged: the folder the layer
#               reads through WINLATOR_FSR4_DIR (fsr3_*.spv, sgsr2_*.spv, fsr411_full/{quality,performance}/,
#               fsr412_lite/). The NPU pack's QNN files (jni/arm64-v8a/, adsp/) go into the same folder.
#
# The data files are fetched from the pinned upstream commit and each one is checked against data.sha256.
# Env: NS_DLL_DIR     use the bridge DLLs already built there (CI) instead of running bridges/build.sh
#      NS_DATA_CACHE  keep the downloaded data files there between runs (re-checked on every use)
set -euo pipefail
export LC_ALL=C

here="$(cd "$(dirname "$0")" && pwd)"
UPSTREAM=6d102e3386093368311ae5a1592a44b04d535591
DATA_URL="https://raw.githubusercontent.com/michaelisomer-cyber/Winlator-NeuralScale/$UPSTREAM/app/src/main/assets/fsr4"
# PACK_REV goes up whenever what goes into the pack changes, so a launcher comparing VERSION re-extracts it. When the
# check below fails: bump PACK_REV and set PACK_INPUTS to the hash it prints.
PACK_REV=2
PACK_INPUTS=3548c56d5f490dac
VERSION="neuralscale-v6-${UPSTREAM:0:8}-$PACK_REV"
DLLS="_nvngx.dll amd_fidelityfx_dx12.dll amd_fidelityfx_loader_dx12.dll amd_fidelityfx_upscaler_dx12.dll
amd_fidelityfx_upscaler_vk.dll amd_fidelityfx_vk.dll ffx_fsr2_api_x64.dll ffx_fsr3upscaler_x64.dll libxess.dll
nvapi64.dll nvngx.dll nvngx_dlss.dll"

die() { echo "neuralscale-pack: $*" >&2; exit 1; }
out="${1:?usage: build-core-pack.sh OUT.tzst}"
mkdir -p "$(dirname "$out")"
out="$(cd "$(dirname "$out")" && pwd)/$(basename "$out")"
for t in curl zstd tar sha256sum python3; do command -v "$t" >/dev/null || die "$t not found"; done

inputs="$(cd "$here" && sha256sum data.sha256 LICENSES/* bridges/*.c bridges/*.h bridges/*.def bridges/build.sh \
          bridges/pe_check.py layer/fsr4_seam_proto.h | sha256sum | cut -c1-16)"
[ "$inputs" = "$PACK_INPUTS" ] || die "pack inputs changed ($inputs, recorded $PACK_INPUTS for rev $PACK_REV):" \
  "set PACK_REV=$((PACK_REV + 1)) and PACK_INPUTS=$inputs in build-core-pack.sh"

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
stage="$work/stage"
cache="${NS_DATA_CACHE:-$work/cache}"
mkdir -p "$stage/fsr4" "$stage/dll" "$stage/LICENSES" "$cache"
cache="$(cd "$cache" && pwd)"

# Data: download what the cache lacks (in parallel), then check every file.
need="$work/need.curl"
: > "$need"
n_data=0
while read -r sum path; do
  [ -n "$sum" ] || continue
  case "$path" in /*|*..*|adsp/*) die "bad path in data.sha256: $path" ;; esac
  n_data=$((n_data + 1))
  f="$cache/$path"
  if [ ! -f "$f" ] || [ "$(sha256sum "$f" | cut -d' ' -f1)" != "$sum" ]; then
    mkdir -p "$(dirname "$f")"
    printf 'url = "%s/%s"\noutput = "%s"\n' "$DATA_URL" "$path" "$f" >> "$need"
  fi
done < "$here/data.sha256"
if [ -s "$need" ]; then
  echo "neuralscale-pack: fetching $(grep -c '^url' "$need") of $n_data data files from $UPSTREAM"
  curl -fsSL --retry 5 --retry-delay 3 --parallel --parallel-max 8 -K "$need"
fi
while read -r sum path; do
  [ -n "$sum" ] || continue
  got="$(sha256sum "$cache/$path" | cut -d' ' -f1)"
  [ "$got" = "$sum" ] || die "$path: sha256 $got, want $sum"
  install -D -m 644 "$cache/$path" "$stage/fsr4/$path"
done < "$here/data.sha256"

# Bridge DLLs.
dll_dir="${NS_DLL_DIR:-}"
if [ -z "$dll_dir" ]; then
  "$here/bridges/build.sh" "$work/dll"
  dll_dir="$work/dll"
fi
[ "$(ls "$dll_dir" | sort)" = "$(printf '%s\n' $DLLS | sort)" ] || die "$dll_dir does not hold exactly the 12 bridge DLLs"
for d in $DLLS; do install -m 644 "$dll_dir/$d" "$stage/dll/$d"; done

printf '%s\n' "$VERSION" > "$stage/VERSION"
install -m 644 "$here"/LICENSES/* "$stage/LICENSES/"

tar --format=gnu --sort=name --owner=0 --group=0 --numeric-owner --mtime=@0 --mode='u=rwX,go=rX' \
    -C "$stage" -cf "$work/pack.tar" VERSION LICENSES dll fsr4
zstd -q -19 -f "$work/pack.tar" -o "$work/pack.tzst"

# Check the archive as written: every staged file present and byte-equal.
mkdir -p "$work/check"
tar --use-compress-program=unzstd -xf "$work/pack.tzst" -C "$work/check"
diff -r "$stage" "$work/check" >/dev/null || die "archive differs from the staged files"
files="$(tar --use-compress-program=unzstd -tf "$work/pack.tzst" | grep -vc '/$')"
want=$((1 + $(ls "$here/LICENSES" | wc -l) + 12 + n_data))
[ "$files" -eq "$want" ] || die "archive has $files files, want $want"
mv -f "$work/pack.tzst" "$out"
echo "neuralscale-pack: $VERSION, $files files ($n_data data, 12 DLLs), $(stat -c %s "$out") bytes," \
     "sha256 $(sha256sum "$out" | cut -d' ' -f1) -> $out"
