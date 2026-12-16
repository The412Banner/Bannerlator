#pragma once

#include "../loader/symbol_resolver.hpp"

namespace machlator::darwin {

// Registers Apple libc++.1.dylib (std::__1::*) and libc++abi symbols into SymbolResolver,
// using Apple-compatible 24-byte DarwinString (_LIBCPP_ABI_ALTERNATE_STRING_LAYOUT)
// and NDK libc++_static/libc++abi implementations where ABI matches.
void register_libcxx_symbols(loader::SymbolResolver& resolver);

}  // namespace machlator::darwin
