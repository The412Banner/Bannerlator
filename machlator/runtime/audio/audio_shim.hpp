#pragma once

#include <cstdint>
#include <vector>

#include "../loader/symbol_resolver.hpp"

namespace machlator::loader {
struct LoadedImage;
}

namespace machlator::audio {

// Registers CoreAudio, AudioToolbox (AUGraph / AudioQueue / AudioUnit), and AVFAudio
// shims backed by Android AAudio when an output unit/graph starts.
void register_audio_shims(loader::SymbolResolver& resolver);

// --- Runtime audit O2 (docs/runtime-audit.md): what Wwise renders ------------------------------------------------
// The game's Wwise sink (AkAVAudioEngineSink::Init, vm 0x1004984b8; its spatial gate at vm 0x100498f5c) goes
// "spatial" when the sink parameter Allow3DAudio is set (the game's init bank sets it), the output node reports 2
// channels, the requested config is not mono and the sink context's panning rule is Headphones - which is what the
// game asks for by default (/audio/misc/NoSpatialAudio = false -> AkOutputSettings.ePanningRule = Headphones). A real
// Mac with stereo output takes the same path: Wwise then renders a 36-channel 5th-order ambisonic main mix (config
// 0x224) plus a stereo passthrough and up to ~130 mono object voices for Apple's AVAudioEnvironmentNode, and our
// AAudio mixer folds all of that to stereo, using only ACN 0 and 1 of the 36 channels. No AVAudio answer keeps the
// gate closed (the sink never checks the node class, and the only other exit is an ObjC exception from
// connect:to:format:), so the stereo path patches the gate's one conditional branch (vm 0x100499010, b.ne -> nop,
// 20 instruction words checked first). The sink then takes its non-spatial path, which reads the output node's
// stereo layout, exactly like the first engine the game starts before its settings are applied.
//
// false (the default) = stereo: the gate is patched, Wwise renders a 2-channel main mix.
// true = the legacy spatial output (36-channel ambisonic bed + object voices), the binary left as it is.
// Call it once at start, before the game runs (launcher -> JNI, like the other A/B setters); it only stores the
// value and logs one line (to logcat when the log file is not open yet). The profile that applies it logs the mode again.
void set_legacy_spatial_output(bool legacy);
bool legacy_spatial_output();

// Output gain of every AAudio stream, percent (25..400; 200 by default: Wwise's desktop master is quiet on a phone
// speaker). Above -1.9 dBFS a soft limiter rounds the peaks off instead of clipping. Any thread, any time (launcher at
// start, in-game panel live; JNI nativeSetAudioGain).
void set_output_gain_percent(int percent);

// A profile that applies the mode above to its game (cp2077: the Wwise sink's spatial gate) says what it did; `text` is a
// literal, shown in the audio lines of the log.
void note_output_mode(const char* text);

// CoreAudio AudioChannelLayout decoded into per-channel labels (kAudioChannelLabel_* values, in buffer order).
// `known` is false when the tag / labels could not be decoded (logged once per tag by the decoder).
struct ChannelLayoutDesc {
    uint32_t tag = 0;       // mChannelLayoutTag as given (UseChannelDescriptions / UseChannelBitmap included)
    uint32_t channels = 0;  // channel count the layout describes
    std::vector<uint32_t> labels;
    bool known = false;
};
ChannelLayoutDesc describe_channel_layout_tag(uint32_t tag);
// `acl` points to an AudioChannelLayout (tag, bitmap, number of descriptions, descriptions[]).
ChannelLayoutDesc describe_channel_layout(const void* acl);
// Default layout for a plain channel count (mono, stereo, else unlabelled discrete channels).
ChannelLayoutDesc default_channel_layout(uint32_t channels);

// AVFAudio AVAudioEngine graph, mixed into one stereo AAudio stream. A source node is pulled only while it is
// connected (connect:to:format: .. disconnectNodeOutput:) in an engine that is running, like AVAudioEngine.
void av_source_register(void* node, void* render_block, double sample_rate, const ChannelLayoutDesc& layout,
                        bool interleaved);
void av_source_forget(void* node);  // node deallocated
void av_source_set_position(void* node, float x, float y, float z);
void av_source_get_position(void* node, float* x, float* y, float* z);
void av_source_set_volume(void* node, float volume);
float av_source_volume(void* node);
void av_engine_attach(void* engine, void* node);
void av_engine_detach(void* engine, void* node);
void av_engine_set_connected(void* engine, void* node, bool connected);
void av_engine_start(void* engine);
void av_engine_stop(void* engine);
void av_engine_forget(void* engine);  // engine deallocated
bool av_engine_is_running(void* engine);

}  // namespace machlator::audio
