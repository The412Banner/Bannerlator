#!/bin/bash
# Builds Bannerlator's NeuralScale NPU pack from a Qualcomm AI Engine Direct (QAIRT) SDK zip, files unmodified,
# with Qualcomm's licence + notice. Qualcomm AI Stack License 1(iv): distribute only as incorporated in the app.
#   build-npu-pack.sh <qairt-zip> <version e.g. 2.48.40.260702> <pack-revision e.g. 1> <out-dir>
# SDK zips: https://softwarecenter.qualcomm.com/api/download/software/sdks/Qualcomm_AI_Runtime_Community/All/<v>/v<v>.zip
set -euo pipefail
ZIP=$1; V=$2; REV=$3; OUT=$4
B=qairt/$V
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
unzip -q "$ZIP" -d "$W/x" \
  "$B/lib/aarch64-android/libQnnHtp.so" "$B/lib/aarch64-android/libQnnHtpPrepare.so" "$B/lib/aarch64-android/libQnnSystem.so" \
  "$B/lib/aarch64-android/libQnnHtpV79Stub.so" "$B/lib/aarch64-android/libQnnHtpV81Stub.so" \
  "$B/lib/hexagon-v79/unsigned/libQnnHtpV79Skel.so" "$B/lib/hexagon-v79/unsigned/libQnnHtpV79.so" \
  "$B/lib/hexagon-v81/unsigned/libQnnHtpV81Skel.so" "$B/lib/hexagon-v81/unsigned/libQnnHtpV81.so" \
  "$B/lib/hexagon-v81/unsigned/libqnnhtpv81.cat" "$B/LICENSE.pdf" "$B/QNN_NOTICE.txt"
R=$W/root; mkdir -p "$R/lib" "$R/adsp" "$R/LICENSES"
cp "$W/x/$B"/lib/aarch64-android/*.so "$R/lib/"
cp "$W/x/$B"/lib/hexagon-v79/unsigned/* "$W/x/$B"/lib/hexagon-v81/unsigned/* "$R/adsp/"
cp "$W/x/$B/LICENSE.pdf" "$R/LICENSES/Qualcomm-AI-Stack-LICENSE.pdf"
cp "$W/x/$B/QNN_NOTICE.txt" "$R/LICENSES/QNN_NOTICE.txt"
cat > "$R/README.txt" <<TXT
Bannerlator NeuralScale NPU pack
================================

Part of Bannerlator's in-game upscaler (port of Winlator-NeuralScale v6). Bannerlator downloads this pack
on phones with a supported Qualcomm Hexagon NPU (HTP v79 / v81) that do not have their own Qualcomm
runtime, so FSR 4 can run on the NPU. It is distributed only as part of Bannerlator and is not meant to
be used on its own.

Contents: files from the Qualcomm AI Engine Direct SDK (Qualcomm AI Runtime / QAIRT) $V,
unmodified (sha256 in manifest.json match the SDK). Source: Qualcomm Software Center, public download
"Qualcomm_AI_Runtime_Community" $V.

  lib/   libQnnHtp.so, libQnnHtpPrepare.so, libQnnSystem.so, libQnnHtpV79Stub.so, libQnnHtpV81Stub.so
         (aarch64-android)
  adsp/  libQnnHtpV79Skel.so, libQnnHtpV79.so, libQnnHtpV81Skel.so, libQnnHtpV81.so,
         libqnnhtpv81.cat (Hexagon v79 / v81)

Licence: these files are Qualcomm's software, licensed under the Qualcomm AI Stack License
(LICENSES/Qualcomm-AI-Stack-LICENSE.pdf, the SDK's LICENSE.pdf, unchanged) with the SDK's notice file
(LICENSES/QNN_NOTICE.txt, unchanged). They are not covered by Bannerlator's GPL-3.0 licence.
Bannerlator: https://github.com/The412Banner/Bannerlator
TXT
python3 -I - "$R" "$V" "$REV" <<'PY'
import hashlib, json, os, sys
root, v, rev = sys.argv[1:4]
files = []
for d, _, fs in os.walk(root):
    for f in fs:
        p = os.path.join(d, f); rel = os.path.relpath(p, root)
        b = open(p, 'rb').read()
        files.append({"path": rel, "size": len(b), "sha256": hashlib.sha256(b).hexdigest()})
files.sort(key=lambda x: x["path"])
json.dump({"name": "Bannerlator NeuralScale NPU pack", "version": f"qairt-{v}-{rev}", "qairt": v, "htp": ["v79", "v81"],
           "files": files}, open(os.path.join(root, "manifest.json"), "w"), indent=1)
PY
mkdir -p "$OUT"; P="$OUT/neuralscale-npu-qairt-$V.tzst"
tar --sort=name --owner=0 --group=0 --numeric-owner --mtime='2026-12-06 00:00:00' -cf - -C "$R" lib adsp LICENSES README.txt manifest.json \
  | zstd -19 -T0 -q -f -o "$P"
echo "$P $(stat -c %s "$P") $(sha256sum "$P" | cut -d' ' -f1)"
