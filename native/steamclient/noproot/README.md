# libddnatv-hook.so

Lets the Steam screen's small Linux base (files/steamfs) run directly on Android, without proot. It is
preloaded into every program there: it maps the base's paths, starts programs through the base's own
loader, and answers the system calls Android blocks. The app side is `SteamNoProot.kt`.

From [DroidDeck](https://github.com/Droid-Deck/DroidDeck) `tools/nativeguest`, commit
3fcbe6862b6cc5c2919ee2f3b1f91ecb697163bb, which derives from the Apache-2.0 `libcortex-hook` of
[ssfuisu/cortex](https://github.com/ssfuisu/cortex) (see `LICENSE`). `guest_dns.h` and
`named_semaphores.h` are DroidDeck's `tools/linuxfs/preload` (GPL-3.0).

Changes here: the include paths of those two headers, `noproot.c` (lets it build against glibc 2.43),
and no support for static Go programs (`gosys`), which the base has none of.
