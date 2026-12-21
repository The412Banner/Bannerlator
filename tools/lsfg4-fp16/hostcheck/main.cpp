// SPDX-License-Identifier: GPL-3.0-or-later
// Host check of the LSFG shader cache builder (winlator/lsfg/lsfg_dll.cpp, unchanged): builds the
// cache of a Lossless.dll the way the app does, with liblsfg4fp16.so from LD_LIBRARY_PATH.
//   lsfg-hostcheck Lossless.dll out.cache
#include "lsfg/lsfg_dll.h"

#include <cstdio>

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: %s Lossless.dll out.cache\n", argv[0]);
        return 2;
    }
    const lsfg::DllStatus v = lsfg::validateDll(argv[1]);
    std::printf("validateDll: %s\n", lsfg::statusName(v));
    std::printf("chainFingerprint: %016llx\n", (unsigned long long)lsfg::chainFingerprint(argv[1]));
    const lsfg::DllStatus s = lsfg::buildCache(argv[1], argv[2], false);
    std::printf("buildCache: %s\n", lsfg::statusName(s));
    bool matches = false;
    lsfg::cacheMatchesSource(argv[2], argv[1], matches);
    std::printf("cacheMatchesSource: %d\n", matches ? 1 : 0);
    lsfg::ModuleSet set;
    const lsfg::DllStatus l = lsfg::loadModules(argv[2], set);
    std::printf("loadModules (C++ engines, 3.1 only): %s, %zu modules, variant %s\n",
                lsfg::statusName(l), set.modules.size(), lsfg::variantName(set.variant));
    return s == lsfg::DllStatus::Ok && l == lsfg::DllStatus::Ok && matches ? 0 : 1;
}
