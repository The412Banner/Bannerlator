#!/bin/sh
# usage: build.sh <aarch64 glibc gcc> <output libddnatv-hook.so>
set -eu
here=$(cd "$(dirname "$0")" && pwd)
"$1" -std=gnu11 -shared -fPIC -O2 -fno-delete-null-pointer-checks -Wall -Wno-nonnull-compare \
  -Wno-format-truncation -Wno-stringop-truncation -Wl,-z,max-page-size=16384 \
  -o "$2" "$here/noproot.c" -ldl
