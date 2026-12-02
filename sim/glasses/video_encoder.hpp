#pragma once

// The camera view for the web page as an H.264 stream instead of JPEG
// round-trips: one encoder process (ffmpeg) turns the frames the simulator
// already decoded into Annex-B H.264, and the page decodes it with WebCodecs
// (or feeds the same bytes to a MediaSource, or a <video> given the raw
// stream). The bytes are shared by every viewer, so the cost is paid once.
//
// Why not JPEG: the built-in encoder is ~5.4 ms per 640x360 frame, so 30 fps
// costs 16% of a core and still moves 480 KB/s; x264 superfast is ~1.9 ms
// and 70 KB/s, and the browser decodes H.264 far more cheaply than a JPEG
// decode plus a new image upload.
//
// The stream is Annex-B with an access unit delimiter before every picture,
// a keyframe every 15 frames (x264/VAAPI both repeat the SPS/PPS in front of
// every IDR), so a viewer that connects mid-stream starts at the next
// keyframe with no side channel. Only the newest frame is encoded; a frame
// arriving while the previous one is still being encoded is dropped, never
// queued.

#include "sim_types.hpp"

#include <sys/types.h>

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace agent::glasses {

struct VideoEncoderOptions {
    int width = 640;
    int height = 360;
    int fps = 30;
    // "auto" uses VAAPI when ffmpeg encodes with it on this machine and falls
    // back to x264; "vaapi" and "x264" force one (start() fails if the forced
    // one does not work).
    std::string backend = "auto";
    std::string ffmpeg = "ffmpeg";
};

// Splits an Annex-B H.264 byte stream into coded pictures (access units). The
// encoder inserts an access unit delimiter (NAL type 9) before every picture,
// so a picture is what lies between two delimiters; only complete pictures
// are emitted. Every emitted keyframe carries the SPS/PPS: both encoder
// backends already repeat them in front of an IDR, but the splitter keeps its
// own copy and adds it when missing, so a viewer joining mid-stream never
// depends on an encoder default that a flag could change.
class H264AccessUnits {
public:
    // annexb: one coded picture, key: it can start a stream on its own.
    using Sink = std::function<void(std::vector<std::uint8_t>&& annexb, bool key)>;

    explicit H264AccessUnits(Sink sink) : sink_(std::move(sink)) {}

    void push(const std::uint8_t* data, std::size_t size);
    // Emits whatever is left when the stream ended.
    void finish();

private:
    // Length of a start code at i (0 when there is none).
    static std::size_t start_code(const std::vector<std::uint8_t>& b, std::size_t i);
    void parse();
    void remember_parameter_set(std::size_t at, int type);
    std::size_t next_start_code(std::size_t from) const;
    void emit(std::size_t from, std::size_t to);

    Sink sink_;
    std::vector<std::uint8_t> buffer_;
    std::vector<std::uint8_t> sps_;
    std::vector<std::uint8_t> pps_;
    std::optional<std::size_t> au_start_;
    std::size_t scanned_ = 0;
};

class VideoEncoder {
public:
    // One access unit (a coded picture), key = contains an IDR.
    using Sink = std::function<void(std::vector<std::uint8_t>&& annexb, bool key)>;

    VideoEncoder() = default;
    ~VideoEncoder();
    VideoEncoder(const VideoEncoder&) = delete;
    VideoEncoder& operator=(const VideoEncoder&) = delete;

    // Starts the encoder process; sink is called on the encoder's thread,
    // one access unit at a time, in coding order.
    bool start(const VideoEncoderOptions& options, Sink sink);
    void stop();
    bool running() const { return pid_ > 0; }
    // "vaapi" or "x264": what start() ended up using.
    const std::string& backend() const { return backend_; }

    // Hands a decoded frame over. Never blocks the simulation.
    void submit(const FramePtr& frame);

private:
    VideoEncoderOptions options_;
    std::string backend_ = "x264";
    pid_t pid_ = -1;
    int to_encoder_ = -1;    // write end: rgb24 frames
    int from_encoder_ = -1;  // read end: Annex-B H.264
    std::thread writer_;
    std::thread reader_;
    std::mutex input_mutex_;
    std::condition_variable input_wake_;
    FramePtr pending_;
    bool input_stopping_ = false;
    Sink sink_;
};

}  // namespace agent::glasses
