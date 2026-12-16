#pragma once

// Objects around the movie player (av_media) that a game's own code takes part in:
//  - AVAssetResourceLoader and its requests: a movie whose URL has a scheme of the game's own (Unity keeps its clips
//    inside .resource files, "unityvideo://...") is read through the game's delegate;
//  - MTAudioProcessingTap: the game's callbacks see (and may take) the movie's sound;
//  - CVMetalTextureCache: pictures as Metal textures.

#include <cstddef>
#include <cstdint>
#include <memory>

#include "../objc/objc_runtime.hpp"
#include "av_media.hpp"

namespace machlator::frameworks::av {

// Registers the Objective-C classes. `nsobject_class`: NSObject.
void register_av_object_classes(objc::ObjcClass* nsobject_class);

// An AVAssetResourceLoader for an asset whose URL object is `url` (retained), +1.
objc::ObjcObject* make_resource_loader(objc::ObjcObject* url);
// The movie's bytes, read through that loader's delegate (set at any time before the first read).
std::shared_ptr<ByteSource> resource_loader_bytes(objc::ObjcObject* loader);

// MediaToolbox (the tap is a CF object: CFRetain / CFRelease work on it).
int32_t audio_tap_create(void* allocator, const void* callbacks, uint32_t flags, void** out);
void* audio_tap_storage(void* tap);
int32_t audio_tap_source_audio(void* tap, int64_t frames, void* buffer_list, uint32_t* flags_out, void* time_range_out,
                               int64_t* frames_out);
std::shared_ptr<AudioTap> audio_tap_for_playback(void* tap);  // retains it; null for nullptr

// CoreVideo.
int32_t metal_texture_cache_create(void* allocator, void* cache_attrs, void* device, void* texture_attrs, void** out);
int32_t metal_texture_from_image(void* allocator, void* cache, void* image, void* attrs, uint64_t pixel_format,
                                 size_t width, size_t height, size_t plane, void** out);
void* metal_texture_of(void* cv_texture);
void metal_texture_cache_flush(void* cache, uint64_t options);

}  // namespace machlator::frameworks::av
