#pragma once

#include "macho_mapper.hpp"

namespace machlator::loader {

// Makes C++ exceptions thrown in a mapped Mach-O image unwind through its frames. The host unwinder (LLVM libunwind
// inside this library) only knows ELF modules, so a throw in guest code found no frame information and ended in
// std::terminate. The image's __TEXT,__unwind_info (Darwin compact unwind) is rewritten as DWARF call frame
// information and registered together with the image's own __TEXT,__eh_frame entries.
// Call after the image's fixups are bound (the personality routines are read from its GOT) and its segments have
// their final protections.
void register_image_unwind(const LoadedImage& img);

}  // namespace machlator::loader
