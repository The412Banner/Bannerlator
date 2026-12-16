#pragma once

// Where the functions of a mapped image begin and what they are called, for diagnostics (game/cpu_profiler.hpp).

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace machlator::loader {

struct LoadedImage;

// Offsets from the image's __TEXT, in order (LC_FUNCTION_STARTS). Empty when the file does not say.
std::vector<uint32_t> function_starts(const LoadedImage& img);

// (offset, symbol) of the functions in `starts` that have a symbol in the file (symbol table, exports trie), in order.
// Copies: they stay when the image is unmapped.
std::vector<std::pair<uint32_t, std::string>> function_names(const LoadedImage& img, const std::vector<uint32_t>& starts);

}  // namespace machlator::loader
