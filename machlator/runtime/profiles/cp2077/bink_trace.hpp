#pragma once

#include <string>

namespace machlator::game {

// Export interceptor for libBink2MacArm64.dylib: returns a logging wrapper for the Bink entry points the game
// imports (open / async decode / frame buffers / sound), or `addr` unchanged. The wrappers call the real
// functions and log arguments and results (bounded), so video playback failures show up in the run log.
void* bink_trace_intercept(const std::string& image_basename, const std::string& name, void* addr);

}  // namespace machlator::game
