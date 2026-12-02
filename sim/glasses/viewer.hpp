#pragma once

// Local web viewer for the glasses simulator: a page with the camera view
// and the glasses display overlaid on it, what the MCU and the SoC each
// receive, the micro-display, speech captions, state, power, and the log.
//
//   GET  /                  the page
//   GET  /frame/<name>.jpg  newest JPEG of camera, mcu, soc or oled
//   GET  /stream/<name>     the same as MJPEG (multipart/x-mixed-replace), for players
//   GET  /stream/camera.h264  the camera view as an Annex-B H.264 stream (WebCodecs)
//   GET  /events            Server-Sent Events, one JSON object per event
//   POST /cmd               one console command (e.g. "/scene person 张三")
//
// Producers (the simulator thread) only swap in the newest JPEG, append an
// event, or hand over one coded picture; each HTTP connection has its own
// thread. Binds 127.0.0.1 only.

#include "sim_types.hpp"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace agent::glasses {

class Viewer {
public:
    Viewer();
    ~Viewer();
    Viewer(const Viewer&) = delete;
    Viewer& operator=(const Viewer&) = delete;

    bool start(std::uint16_t port, std::string& error);
    void stop();
    std::uint16_t port() const;

    // stream: "camera", "mcu" or "soc".
    void publish_frame(const std::string& stream, std::string jpeg);
    // One coded picture of the camera's H.264 stream. Kept until every
    // connected /stream/camera.h264 reader has taken it, then dropped; a
    // reader that falls behind by more than kMaxVideoQueue pictures is
    // skipped forward to a keyframe instead of growing the queue.
    void publish_video(std::vector<std::uint8_t> annexb, bool key);
    // True once a page has asked for the video stream (or any frame): lets
    // the app skip encoding when nobody is watching.
    bool video_wanted() const;
    // One JSON object (no newlines), kept in a short history replayed to
    // pages that connect later.
    void publish_event(const std::string& json);
    // The latest state snapshot (replaces the previous one; not history).
    void publish_state(const std::string& json);
    // A command posted from the page, if any.
    bool next_command(std::string& line);

private:
    struct State;
    std::shared_ptr<State> state_;
};

// Encodes frames for the viewer on its own thread, newest frame only, so
// the simulation never waits for JPEG encoding (slow builds just show
// fewer frames).
class FrameEncoder {
public:
    explicit FrameEncoder(Viewer& viewer);
    ~FrameEncoder();
    FrameEncoder(const FrameEncoder&) = delete;
    FrameEncoder& operator=(const FrameEncoder&) = delete;

    // thumbnail: encode the MCU's 64x48 luma instead of the full frame.
    void submit(const std::string& stream, const FramePtr& frame, bool thumbnail);

private:
    struct Pending {
        FramePtr frame;
        bool thumbnail = false;
    };
    void run();

    Viewer& viewer_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::map<std::string, Pending> pending_;
    bool stopping_ = false;
    std::thread thread_;
};

// The page served at /.
const char* viewer_page();

}  // namespace agent::glasses
