#pragma once

// CPU compatibility patches of the main executable: macOS ARM64 games are built for Apple M1 (ARMv8.5 with SHA3 and
// FRINTTS) and use its instructions unconditionally; phones with older cores get equivalent code instead. The sites
// are found by instruction encoding, so this works for any game.

namespace machlator::loader {
struct LoadedImage;
}

namespace machlator::game {

// Applies whatever this CPU needs (nothing on a CPU that has the features). Called once the image is mapped, before
// any of its code runs.
void apply_cpu_compat_patches(loader::LoadedImage* img);

}  // namespace machlator::game
