#pragma once

#include <string>

namespace machlator::loader {
struct LoadedImage;
}

namespace machlator::game {

// Before the game starts (GameProfile::prepare).
void log_game_archive_tree(const std::string& game_root);
void serve_user_ini(const std::string& data_dir);
void register_engine_hooks();  // the surfel GI dispatch guard

// The main image is mapped, nothing of it has run (GameProfile::patch_image).
// Stereo instead of Wwise's 36-channel ambisonic bed (audio_shim.hpp, set_legacy_spatial_output): 20 words are checked,
// one branch becomes a nop; a mismatch is logged and the binary left as it is.
void apply_audio_output_mode(const loader::LoadedImage& main_img);
void arm_fg_present_checkpoint(const loader::LoadedImage& img);

}  // namespace machlator::game
