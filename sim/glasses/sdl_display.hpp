#pragma once

// Native window for the glasses simulator (SDL3 + SDL3_ttf), the desktop
// counterpart of the web viewer: the camera view with the glasses display
// overlaid (the lens region top right, speech captions at the bottom), what
// the MCU and the SoC each receive, the micro-display, state and the log.
//
// Keys: W wake word, T touch, F fall, 0-5 label the scene (none, person,
// text, hazard, hand gesture, object), Enter to type (a sentence for the
// glasses, or a /command), S to save a screenshot, Esc to cancel typing or
// quit.
//
// SDL wants the main thread on macOS: create it and call pump() from the
// thread that runs the simulation loop. Built only when SDL3 is found.

#include "camera.hpp"
#include "devices.hpp"
#include "glasses_simulator.hpp"

#include <memory>
#include <string>
#include <vector>

namespace agent::glasses {

struct SdlDisplayOptions {
    std::string title = "眼镜模拟器";
    std::string font;  // A TTF/TTC with CJK glyphs; empty tries system fonts.
    int width = 1280;
    int height = 760;
};

class SdlDisplay {
public:
    SdlDisplay();
    ~SdlDisplay();
    SdlDisplay(const SdlDisplay&) = delete;
    SdlDisplay& operator=(const SdlDisplay&) = delete;

    bool open(const SdlDisplayOptions& options, std::string& error);
    void close();

    // Feeds (call on the window's thread).
    void set_frame(CameraTap tap, const FramePtr& frame);
    void add_line(const ShownLine& line);
    void set_speech(SimTime t, const std::string& text);
    void add_log(SimTime t, const std::string& tag, const std::string& text);
    void set_status(const SimSnapshot& snapshot, const std::string& link, const std::string& source);
    // The MCU's latest perception (boxes are drawn on the camera and MCU views).
    void set_perception(const PerceptionResult& result);

    // Saves the next drawn frame as a JPEG (also the S key, to
    // glasses-<time>.jpg in the working directory).
    void request_shot(const std::string& path);

    // Handles input (appending console commands) and redraws at ~30 fps.
    // False once the window was closed.
    bool pump(std::vector<std::string>& commands);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace agent::glasses
