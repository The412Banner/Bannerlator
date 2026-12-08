#!/data/data/com.termux/files/usr/bin/bash
# Builds app/src/main/assets/gnutls-accel.tzst: GnuTLS 3.8.9 with aarch64 hardware acceleration, a drop-in
# for the imagefs libgnutls.so (same version, Termux build with --disable-hardware-acceleration).
# Runs in Termux on an arm64 Android device (needs: clang make pkg-config libnettle libgmp libidn2
# libunistring zlib zstd) plus patchelf/zstd for the last step. Termux recipe it follows:
# termux/termux-packages b1eb82ef packages/libgnutls/build.sh (3.8.9).
set -euo pipefail
SRC_URL=https://www.gnupg.org/ftp/gcrypt/gnutls/v3.8/gnutls-3.8.9.tar.xz
SRC_SHA256=69e113d802d1670c4d5ac1b99040b1f2d5c7c05daec5003813c049b5184820ed
W=${W:-$HOME/gnutls-accel-build}
rm -rf "$W" && mkdir -p "$W" && cd "$W"
curl -fsSL -o gnutls-3.8.9.tar.xz "$SRC_URL"
echo "$SRC_SHA256  gnutls-3.8.9.tar.xz" | sha256sum -c -
tar xf gnutls-3.8.9.tar.xz && cd gnutls-3.8.9
export CFLAGS="-O2 -DNO_INLINE_GETPASS=1"
export LDFLAGS="-Wl,-rpath,/data/data/com.termux/files/usr/lib:/data/data/com.winlator/files/imagefs/usr/lib"
# Termux 3.8.9 options, except: hardware acceleration ON; tests/tools/libdane/tpm off (only libgnutls.so is used).
./configure --prefix="$W/out" --enable-cxx --enable-hardware-acceleration --disable-openssl-compatibility \
  --with-default-trust-store-file="$PREFIX/etc/tls/cert.pem" --with-system-priority-file="$PREFIX/etc/gnutls/default-priorities" \
  --with-included-libtasn1 --enable-local-libopts --without-brotli --with-zlib=dlopen --with-zstd=dlopen --without-p11-kit \
  --without-tpm --without-tpm2 --disable-guile --disable-doc --disable-tests --disable-tools --disable-libdane
grep -q "Hardware accel:       aarch64" config.log || { echo "hardware acceleration not enabled"; exit 1; }
make -j"$(nproc)"
mkdir -p "$W/pkg" && cp lib/.libs/libgnutls.so "$W/pkg/libgnutls.so"
# Match the imagefs copy's dependency names and runpath exactly.
patchelf --replace-needed libidn2.so libidn2.so.0 --replace-needed libgmp.so libgmp.so.10 \
  --set-rpath /data/data/com.termux/files/usr/lib:/data/data/com.winlator/files/imagefs/usr/lib "$W/pkg/libgnutls.so"
tar -C "$W/pkg" --owner=0 --group=0 -cf - libgnutls.so | zstd -19 -q -o "$W/gnutls-accel.tzst"
sha256sum "$W/pkg/libgnutls.so" "$W/gnutls-accel.tzst"
