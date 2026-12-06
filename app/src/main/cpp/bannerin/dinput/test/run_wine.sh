#!/usr/bin/env bash
# run_wine.sh <dlls dir> <tests dir> <feeder binary>
#
# The BANNERIN-DInput end-to-end test under Wine. For each case a fresh directory with the DLLs under
# test next to dinput_test.exe (forced native with WINEDLLOVERRIDES, the same override the app sets):
#
#   v8 / v7  the stand-in for Wine's DirectInput (mock_dinput.c, named by BANNERIN_DINPUT_WINE8 /
#            _WINE7) and the feeder publishing scripted pad states into a slot file with the app's
#            writer engine (FAKE_EVDEV_MEMFD_PATHS, as the app sets it);
#   real     this Wine's own builtin dinput8.dll / dinput.dll copied next to the DLLs under the names
#            the app gives them (bannerin_wine_dinput8.dll / bannerin_wine_dinput.dll), no slot files.
#
# CASES = "<dll dir>:<test dir> ...". Default (x86_64 runner, wine64 + wine32): the x86_64 DLLs and
# the i386 DLLs under WoW64. On an aarch64 runner with Hangover: "arm64x:aarch64 arm64x:x86_64
# i386:i386" (the ARM64X image's native view, its EC view under FEX, i386 under WoW64 FEX).
set -uo pipefail

DLLS="$(cd "${1:?dlls dir}" && pwd)"
TESTS="$(cd "${2:?tests dir}" && pwd)"
FEEDER="$(cd "$(dirname "${3:?feeder}")" && pwd)/$(basename "$3")"
: "${WINEPREFIX:=$HOME/.wine-bdi}"
export WINEPREFIX WINEDEBUG="${WINEDEBUG:--all,err+all}"
CASES="${CASES:-x86_64:x86_64 i386:i386}"
OVR="dinput,dinput8=n;mscoree,mshtml="
# the force-feedback BXR1 datagrams go here (dinput_test.exe listens on it)
RUMBLE_PORT="${RUMBLE_PORT:-47961}"
WINE="${WINE:-wine}"

if [ ! -f "$WINEPREFIX/system.reg" ]; then
  echo "== creating the Wine prefix"
  WINEDLLOVERRIDES="mscoree,mshtml=" timeout 600 "$WINE" wineboot -i >/dev/null 2>&1
  timeout 60 wineserver -w || true
fi
"$WINE" --version

# this Wine's builtin DirectInput per Windows arch, for the "real" phase
declare -A BUILTIN
for root in /usr/lib /usr/lib64 /usr/local/lib /opt; do
  [ -d "$root" ] || continue
  while IFS= read -r d; do
    [ -f "$d/dinput8.dll" ] && [ -f "$d/dinput.dll" ] || continue
    case "$(basename "$d")" in
      x86_64-windows) BUILTIN[x86_64]="$d" ;;
      i386-windows) BUILTIN[i386]="$d" ;;
      aarch64-windows) BUILTIN[arm64x]="$d" ;;
    esac
  done < <(find "$root" -maxdepth 5 -type d -name '*-windows' -path '*wine*' 2>/dev/null)
done
for k in "${!BUILTIN[@]}"; do echo "builtin DirectInput for $k: ${BUILTIN[$k]}"; done

fails=0
run_one() { # run_one <dll dir> <test dir> <mode>
  local arch="$1" tarch="$2" mode="$3" d rc frc=0 fpid=""
  d="$(mktemp -d)"
  mkdir -p "$d/slots" "$d/bin"
  cp "$DLLS/$arch/dinput.dll" "$DLLS/$arch/dinput8.dll" "$TESTS/$tarch/dinput_test.exe" "$d/bin/"
  echo
  echo "======== $arch DLLs, $tarch test program, $mode"
  local env=()
  if [ "$mode" = real ]; then
    local src="${BUILTIN[$arch]:-}"
    if [ -z "$src" ]; then echo "no builtin DirectInput for $arch in this Wine: real phase skipped"; return; fi
    cp "$src/dinput8.dll" "$d/bin/bannerin_wine_dinput8.dll"
    cp "$src/dinput.dll" "$d/bin/bannerin_wine_dinput.dll"
    : >"$d/ctl"
  else
    cp "$TESTS/$tarch/bannerin_wine_dinput8.dll" "$TESTS/$tarch/bannerin_wine_dinput.dll" "$d/bin/"
    "$FEEDER" script "$d/slots" "$d/ctl" >"$d/feeder.log" 2>&1 &
    fpid=$!
    for _ in $(seq 1 200); do [ -f "$d/ctl.ready" ] && break; sleep 0.05; done
    [ -f "$d/ctl.ready" ] || { echo "feeder did not start"; cat "$d/feeder.log"; fails=$((fails + 1)); return; }
    local bin_dos="Z:$(echo "$d/bin" | tr / '\\')"
    env=(FAKE_EVDEV_MEMFD_PATHS="0=$d/slots/pad0" BANNERIN_DINPUT_WINE8="$bin_dos\\bannerin_wine_dinput8.dll"
         BANNERIN_DINPUT_WINE7="$bin_dos\\bannerin_wine_dinput.dll" BANNERIN_XINPUT_RUMBLE_PORT="$RUMBLE_PORT")
  fi
  local ctl_dos="Z:$(echo "$d/ctl" | tr / '\\')"
  env "${env[@]}" WINEDLLOVERRIDES="$OVR" timeout 240 "$WINE" "$d/bin/dinput_test.exe" "$ctl_dos" "$mode" >"$d/stdout.log" 2>"$d/stderr.log"
  rc=$?
  cat "$d/stdout.log"
  if [ -n "$fpid" ]; then
    [ "$rc" = 0 ] || printf '%08u %08u\n' 999 $((99999999 - 999)) >"$d/ctl"
    wait "$fpid"; frc=$?
    echo "---- feeder"; cat "$d/feeder.log"
  fi
  echo "---- DLL diagnostics (Wine's stderr)"
  grep -a 'BANNERIN-DInput' "$d/stderr.log" | head -40 || true
  for pat in 'loaded into .*dinput_test.exe' 'forwarding to Wine'"'"'s DirectInput'; do
    if grep -aq "$pat" "$d/stderr.log"; then echo "    found: $pat"; else echo "!!!! missing diagnostic: $pat"; rc=1; fi
  done
  if [ "$mode" != real ] && ! grep -aq 'slot 0 (.*): wrapped Generic HID Gamepad 0' "$d/stderr.log"; then
    echo "!!!! missing diagnostic: the pad wrapped"; rc=1
  fi
  if [ "$mode" != real ]; then
    for pat in 'DirectInput force feedback offered by this DLL' 'DirectInput force feedback left to Wine'; do
      [ "$mode" = v7 ] && [ "$pat" = 'DirectInput force feedback left to Wine' ] && continue
      if grep -aq "$pat" "$d/stderr.log"; then echo "    found: $pat"; else echo "!!!! missing diagnostic: $pat"; rc=1; fi
    done
    if grep -aq 'force feedback: datagram to\|no engine thread' "$d/stderr.log"; then
      echo "!!!! force-feedback runtime failure:"; grep -a 'force feedback: datagram to\|no engine thread' "$d/stderr.log" | head -5; rc=1
    fi
  fi
  if [ "$rc" != 0 ] || [ "$frc" != 0 ]; then
    echo "!!!! $arch/$tarch/$mode failed: test exit $rc, feeder exit $frc"
    echo "---- stderr (tail)"; tail -40 "$d/stderr.log"
    fails=$((fails + 1))
  else
    echo "==== $arch/$tarch/$mode passed"
  fi
  timeout 30 wineserver -w || true
}

for c in $CASES; do
  IFS=: read -r a t <<<"$c"
  for m in v8 v7 real; do run_one "$a" "$t" "$m"; done
done

echo
echo "== $fails run(s) failed"
[ "$fails" = 0 ]
