# gnutls-accel

`app/src/main/assets/gnutls-accel.tzst` holds one file, `libgnutls.so`: GnuTLS 3.8.9 built with aarch64
hardware acceleration. `ImageFsInstaller.installGnutlsAccel()` puts it over the imagefs `usr/lib/libgnutls.so`
on the next app start (stamp `.gnutls-3.8.9-accel-1`), so existing installs get it without an imagefs re-extract.

## Why
The imagefs copy (GnuTLS 3.8.9, sha256 56377c8816d02ecc…) is a Termux build, and Termux configures GnuTLS with
`--disable-hardware-acceleration`. Without acceleration, GnuTLS's generic CBC code (lib/nettle/cipher.c,
`_cbc_decrypt`/`_cbc_encrypt`) passes the IV size as the block size. Wine's bcrypt does not set an IV when the
program gives none, so the block size is 0 and nettle aborts the process:
`cbc.c:72: nettle_cbc_decrypt ... assertion "!(length % block_size)" failed`.
Seen with A Plague Tale: Requiem (and Innocence, issues #407/#477): every save load died. The accelerated
AES-CBC path keeps its own zeroed 16-byte IV, so the same call works, as on desktop Linux distributions.
The proton-wine layers also get a Wine-side fix (bcrypt passes a zero IV); this asset covers every Wine
version Bannerlator offers, including ones we do not build.

## Checks done (2026-12-07, Pocket FIT)
- configure: `Hardware accel: aarch64`; at run time GnuTLS logs "Aarch64 AES/SHA1/SHA2/PMULL was detected".
- Exported symbols: all of the old library's, plus 5 `_gnutls_*_aarch64`. No TEXTREL. SONAME `libgnutls.so`;
  NEEDED and RUNPATH set to the old copy's values.
- Native test with the imagefs nettle/hogweed/gmp/idn2/unistring: AES-128-CBC decrypt of one block with no IV:
  old library aborts with the assertion above, new library returns 0; its output equals the old library's
  output with an explicit zero IV.

## Files
- libgnutls.so   sha256 22817f98eae76fd11ea512df967fec1d4ce5359eeb508038a26d47fbeb9ad8bf
- gnutls-accel.tzst   sha256 da74237147c68996712a394645e4a1362577ba5ac5be9ae9c26858a918df97cd
- Source: https://www.gnupg.org/ftp/gcrypt/gnutls/v3.8/gnutls-3.8.9.tar.xz
  sha256 69e113d802d1670c4d5ac1b99040b1f2d5c7c05daec5003813c049b5184820ed (unmodified)
- Build: `build.sh` in this folder (Termux on arm64 Android).

Licence: GnuTLS is LGPL-2.1-or-later; see NOTICE_GNUTLS.txt.
