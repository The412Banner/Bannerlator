#pragma once

#include "../loader/symbol_resolver.hpp"

namespace machlator::frameworks {

// Registers remaining CoreFoundation, Foundation, AppKit, CoreGraphics, IOKit,
// Security, SystemConfiguration, libcurl.4.dylib, and libbz2.1.0.dylib symbols.
void register_extended_framework_shims(loader::SymbolResolver& resolver);

}  // namespace machlator::frameworks
