#pragma once

// libcurl.4.dylib for the games that use the system's: HTTP and HTTPS requests on the host's network (host_net.hpp).
// Registered with the whole core set (register_darwin_compat_shims), over the "cannot connect" fallbacks of
// frameworks_ext.cpp, which a game with a thinner set of its own keeps.
//
// What is different from the real one: a response arrives whole before the first callback sees a byte of it; the
// certificate of a server is always checked, against the phone's authorities; proxies, client certificates, the cookie
// store and protocols other than HTTP(S) are not there (what a game sets of these is named in the log once).

#include <cstdint>

#include "host_net.hpp"

namespace machlator::frameworks {

void register_curl_shims(loader::SymbolResolver& resolver);

// The variadic calls of libcurl with the argument(s) already taken off the stack (Darwin arm64 puts them there).
extern "C" {
int mlr_curl_easy_setopt_arg(void* easy, int option, uint64_t arg);
int mlr_curl_getinfo_arg(void* easy, int info, void* out);
int mlr_curl_multi_setopt_arg(void* multi, int option, uint64_t arg);
int mlr_curl_share_setopt_arg(void* share, int option, uint64_t arg);
int mlr_curl_formadd_args(void** first, void** last, const uint64_t* args);
}

}  // namespace machlator::frameworks
