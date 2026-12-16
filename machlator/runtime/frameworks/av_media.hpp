#pragma once

// Movie playback for the AVFoundation shim (AVURLAsset / AVPlayerItem / AVPlayer / AVPlayerItemVideoOutput):
// demuxing with the NDK's AMediaExtractor, decoding with AMediaCodec (the phone's hardware decoders), video frames
// handed out as NV12 (kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, what games ask their video output for), the
// sound played through an AAudio stream of its own. No Objective-C here: frameworks_core.cpp wraps it.

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace machlator::frameworks::av {

// The bytes of a movie that is not a file of its own: the game hands them out (AVAssetResourceLoader, av_objects.cpp).
// Called from the decoding threads and from the media framework's threads. `stop` (may be null) becomes true when
// nobody waits for the answer any more.
class ByteSource {
public:
    virtual ~ByteSource() = default;
    virtual int64_t size(const std::atomic<bool>* stop) = 0;  // -1: not known (the source failed)
    // Bytes read (fewer only at the end), 0 at the end, -1 on failure.
    virtual int64_t read_at(int64_t offset, void* buf, size_t n, const std::atomic<bool>* stop) = 0;
};

// Where a movie is: a host file, or a byte source (then `path` only names it in the log).
struct MediaLocation {
    std::string path;
    std::shared_ptr<ByteSource> bytes;
};

// What a movie file holds (one video track, at most one sound track are used).
struct MediaInfo {
    bool ok = false;           // the file opened and has a video track some decoder here takes
    std::string error;         // why not
    std::string video_mime;    // "video/avc", "video/hevc", ...
    std::string audio_mime;
    uint32_t video_fourcc = 0; // CoreMedia media subtype: 'avc1', 'hvc1', ...
    int width = 0;             // picture size (display size, without the decoder's padding)
    int height = 0;
    float fps = 0.0f;
    int64_t duration_us = 0;
    bool has_audio = false;
    int audio_rate = 0;
    int audio_channels = 0;
    uint32_t audio_fourcc = 0;     // CoreAudio format id: 'aac ', '.mp3', ...
    std::string audio_language;    // as the file names it ("und" if it does not)
    float video_bit_rate = 0.0f;   // bits per second (0: the file does not say)
    float audio_bit_rate = 0.0f;
};
MediaInfo probe(const MediaLocation& where, const std::shared_ptr<std::atomic<bool>>& stop = nullptr);

// Reads the sound of a movie on its way to the output (MTAudioProcessingTap, av_objects.cpp). All calls come from the
// movie's sound thread.
class AudioTap {
public:
    virtual ~AudioTap() = default;
    virtual void prepare(double rate, int channels, int max_frames) = 0;
    virtual void unprepare() = 0;
    // `samples`: interleaved float, changed in place (what the tap leaves is played). The time range is item time.
    virtual void process(float* samples, int frames, int channels, int64_t time_us, int64_t duration_us, bool start) = 0;
};

// One decoded picture: NV12, plane 0 luma (width x height), plane 1 interleaved CbCr (width x height / 2).
struct VideoFrame {
    bool full_range = false;    // luma 0..255 (else 16..235)
    int matrix = 709;           // YCbCr matrix: 601, 709 or 2020
    std::vector<uint8_t> bgra;  // the same picture as 8-bit BGRA, tightly packed rows; empty until make_bgra
    std::vector<uint8_t> i420;  // three planes (Y, Cb, Cr), tightly packed; empty until make_i420
    int width = 0;
    int height = 0;
    int64_t pts_us = 0;
    size_t y_stride = 0;
    size_t uv_stride = 0;
    std::vector<uint8_t> data;  // luma rows, then chroma rows
    uint8_t* plane(int i) { return i == 0 ? data.data() : data.data() + y_stride * static_cast<size_t>(height); }
};
void make_bgra(VideoFrame& f);  // fills f.bgra (once)
void make_i420(VideoFrame& f);  // fills f.i420 (once)

// AVAssetReaderTrackOutput: one track of a movie decoded in order, as fast as it is read (no clock, no sound output).
// Times are media times. Sound comes out as interleaved float at the rate and channel count asked for.
class TrackDecoder {
public:
    // end_us: INT64_MAX for "to the end". out_rate / out_channels: 0 keeps the track's own.
    TrackDecoder(MediaLocation where, MediaInfo info, bool video, int64_t start_us, int64_t end_us, int out_rate = 0,
                 int out_channels = 0);
    ~TrackDecoder();
    TrackDecoder(const TrackDecoder&) = delete;
    TrackDecoder& operator=(const TrackDecoder&) = delete;
    bool open(std::string* err);
    // 1: a picture / a block of sound; 0: the end of the range; -1: the decoder failed (error() says why).
    // A block of sound is 8192 frames (the last one of the range: what is left), whatever the decoder's buffers are.
    int next_video(std::shared_ptr<VideoFrame>* out);
    int next_audio(std::vector<float>* samples, int64_t* pts_us);
    int out_rate() const;
    int out_channels() const;
    int64_t frame_us() const;
    const std::string& error() const;
    void cancel();  // a read in progress returns soon (-1)

private:
    struct Impl;
    std::unique_ptr<Impl> d_;
};

// One movie being played: its clock, the decoding threads and the sound stream. Times here are media times (of the
// file); a composition that stretches or squeezes the movie has item time = media time / time_scale().
class Playback {
public:
    Playback(MediaLocation where, MediaInfo info);
    ~Playback();
    Playback(const Playback&) = delete;
    Playback& operator=(const Playback&) = delete;

    const MediaInfo& info() const { return info_; }
    // AVPlayer -play / -pause / -setRate: the clock starts once the first picture is decoded.
    void play();
    void pause();
    // -setRate: with a rate above 0 (the clock and the sound run that much faster; the pitch follows).
    void set_rate(float r);
    float rate() const { return wants_play() ? rate_.load(std::memory_order_relaxed) : 0.0f; }
    // Media seconds in one item second.
    void set_time_scale(double s);
    double time_scale() const { return scale_.load(std::memory_order_relaxed); }
    // AVPlayerActionAtItemEndNone: the rate stays at the end of the movie, a seek back goes on playing.
    void set_keep_rate_at_end(bool keep) { keep_rate_at_end_.store(keep, std::memory_order_relaxed); }
    // Pictures are converted to BGRA as they are decoded (a video output asked for that format).
    void set_want_bgra() { want_bgra_.store(true, std::memory_order_relaxed); }
    // The item's audio mix: a volume and a tap (null: none); the sound track's on / off switch.
    void set_mix(float volume, std::shared_ptr<AudioTap> tap);
    void set_audio_enabled(bool on) { audio_enabled_.store(on, std::memory_order_relaxed); }
    int64_t frame_us() const { return frame_us_; }
    bool wants_play() const { return want_play_.load(std::memory_order_acquire); }
    // AVPlayerTimeControlStatus: 0 paused, 1 waiting (play asked, no picture yet), 2 playing.
    int time_control_status() const;
    void seek(int64_t us);
    int64_t time_us() const;
    void set_volume(float v) { volume_.store(v, std::memory_order_relaxed); }
    float volume() const { return volume_.load(std::memory_order_relaxed); }
    void set_muted(bool m) { muted_.store(m, std::memory_order_relaxed); }
    bool muted() const { return muted_.load(std::memory_order_relaxed); }
    // Called once each time the clock reaches the end (from a decoding thread).
    void set_end_callback(std::function<void()> cb);

    // AVPlayerItemVideoOutput: a picture for item time `t` that was not handed out yet (half a frame of slack: games
    // step their item time by 1 / round(fps), the file's timestamps are rounded differently).
    bool has_new_frame(int64_t t_us);
    // The newest picture for `t` (a new one if there is, else the last one handed out); nullptr before the first.
    std::shared_ptr<VideoFrame> frame_for(int64_t t_us, int64_t* pts_us);

    // Stops the threads and forgets the end callback (the owner is going away); frames already decoded stay readable.
    void shutdown();

private:
    void video_thread();
    void audio_thread();
    void start_clock_locked(int64_t now_us);
    int64_t time_locked(int64_t now_us) const;
    void drop_stale_locked(int64_t t_us);
    void check_end();
    void play_locked();
    void rebase_clock_locked();  // before the speed of a running clock changes
    double speed() const {
        return static_cast<double>(rate_.load(std::memory_order_relaxed)) * scale_.load(std::memory_order_relaxed);
    }

    const MediaLocation where_;
    const std::string path_;  // for the log
    const MediaInfo info_;
    const int64_t frame_us_;

    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::shared_ptr<VideoFrame>> frames_;
    std::shared_ptr<VideoFrame> last_;
    bool clock_running_ = false;
    int64_t clock_media_us_ = 0;  // media time at clock_wall_us_ (the time while the clock stands)
    int64_t clock_wall_us_ = 0;
    uint64_t seek_gen_ = 0;
    int64_t seek_target_us_ = 0;
    bool video_eos_ = false;
    bool ended_ = false;
    int64_t play_asked_us_ = 0;
    std::function<void()> on_end_;
    std::shared_ptr<AudioTap> tap_;
    uint64_t tap_gen_ = 0;

    // Shared with the reads of a byte source, which may outlive this object by a moment.
    const std::shared_ptr<std::atomic<bool>> stop_reads_ = std::make_shared<std::atomic<bool>>(false);
    std::atomic<bool> want_play_{false};
    std::atomic<bool> stop_{false};
    std::atomic<float> rate_{1.0f};
    std::atomic<double> scale_{1.0};
    std::atomic<bool> keep_rate_at_end_{false};
    std::atomic<bool> want_bgra_{false};
    std::atomic<float> mix_volume_{1.0f};
    std::atomic<bool> audio_enabled_{true};
    std::atomic<float> volume_{1.0f};
    std::atomic<bool> muted_{false};
    std::thread video_;
    std::thread audio_;
};

// CVPixelBuffer (a host Objective-C object, so CFRetain / CFRelease / CVBufferRelease work on it) around a frame.
void register_pixel_buffer_class(void* nsobject_class);
constexpr uint32_t kPixelFormatNv12 = 0x34323076;  // '420v'
constexpr uint32_t kPixelFormatNv12Full = 0x34323066;  // '420f' (pictures of either range are handed out as they are)
constexpr uint32_t kPixelFormatBgra = 0x42475241;  // 'BGRA'
constexpr uint32_t kPixelFormatI420 = 0x79343230;  // 'y420' (kCVPixelFormatType_420YpCbCr8Planar: Y, Cb, Cr planes)
void* make_pixel_buffer(std::shared_ptr<VideoFrame> frame, uint32_t pixel_format);  // +1
// What the CVPixelBuffer functions answer for a buffer (planes = 0: not planar, everything in entry 0).
struct PixelBufferView {
    int width = 0, height = 0;
    uint32_t format = 0;
    int planes = 0;
    uint8_t* base[3] = {};
    size_t stride[3] = {};
    int plane_width[3] = {}, plane_height[3] = {};
    size_t bytes = 0;
};
bool pixel_buffer_view(const void* pb, PixelBufferView* out);  // false: not one of ours

// CMSampleBuffer (a picture, or a block of sound in a CMBlockBuffer) from AVAssetReaderTrackOutput; host objects, so
// CFRetain / CFRelease work on them. CFGetTypeID tells the three kinds apart (CVPixelBufferGetTypeID and so on).
constexpr uint64_t kTypeIdPixelBuffer = 0x120, kTypeIdSampleBuffer = 0x121, kTypeIdBlockBuffer = 0x122;
void* make_video_sample(void* pixel_buffer, int64_t pts_us, int64_t duration_us);  // +1; takes the buffer's reference
void* make_audio_sample(std::vector<float> samples, int channels, int rate, int64_t pts_us);  // +1
struct SampleView {
    bool video = false;
    int64_t pts_us = 0, duration_us = 0;
    int64_t num_samples = 0;     // pictures: 1; sound: frames
    void* image_buffer = nullptr;
    void* block_buffer = nullptr;
    int channels = 0, rate = 0;
};
bool sample_view(const void* sb, SampleView* out);  // false: not one of ours
bool block_view(const void* bb, uint8_t** data, size_t* size);

// CMFormatDescription of a track. The structures below are read by the game through the returned pointers.
struct AudioStreamDescription {  // AudioStreamBasicDescription
    double sample_rate;
    uint32_t format_id, format_flags, bytes_per_packet, frames_per_packet, bytes_per_frame, channels, bits, reserved;
};
static_assert(sizeof(AudioStreamDescription) == 40);
struct AudioFormatItem {  // AudioFormatListItem
    AudioStreamDescription asbd;
    uint32_t layout_tag;
};
static_assert(sizeof(AudioFormatItem) == 48);
struct FormatDescription {
    bool video = true;
    uint32_t fourcc = 0;
    int width = 0, height = 0;
    AudioFormatItem audio{};
};
void* make_format_description(const MediaInfo& info, bool video);  // +1
const FormatDescription* format_description(const void* fd);       // nullptr: not one of ours

}  // namespace machlator::frameworks::av
