#pragma once

// Scrolling captions and target-following labels (docs/hud-ui.md, "字幕").
//
// Answers to questions and translations are text that arrives at once but
// is read line by line: the MCU wraps it, reveals one line at a reading
// pace, scrolls older lines up (at most max_lines visible), and lets each
// line fade out a while after it appeared — so the screen clears itself.
// The SoC sends the text once and can sleep.
//
// A translation can follow its source: the label stays next to the sign it
// translates. The SoC tells where the text was in the camera image; the MCU
// keeps the head's yaw (integrated gyro) and pitch (accelerometer) from that
// moment and moves the label by how far the head has turned since, so it
// stays on the sign (world-locked) between camera frames. Off the display's
// field of view, the label holds at the edge with an arrow toward the sign.

#include "hud_ui.hpp"

#include <deque>
#include <string>
#include <vector>

namespace agent::glasses {

// Fields of view: the camera sees far more than the display shows.
struct HudOptics {
    float cam_hfov_deg = 78, cam_vfov_deg = 60;   // the glasses' camera (assumption)
    float disp_hfov_deg = 24, disp_vfov_deg = 18; // 30° diagonal, 4:3 (JBD Hummingbird I)
};

struct HeadPose {
    float yaw_deg = 0;    // turning left is positive (integrated gyro)
    float pitch_deg = 0;  // looking down is positive
};

struct CaptionAnchor {
    bool on = false;
    float cam_x = 0.5f, cam_y = 0.5f;  // where the target was in the camera image, 0..1
    HeadPose then;                      // the head when the frame was taken
};

// Where the target is now in UI coordinates (640x400); false when outside
// the display's view (ux, uy still say where, beyond the edge).
bool anchor_point(const CaptionAnchor& anchor, const HeadPose& now, const HudOptics& optics, float& ux, float& uy);

class CaptionStream {
public:
    struct Line {
        std::string text;
        SimTime shown = 0;
    };
    struct Style {
        std::string title;   // "回答", "翻译"
        Rgb accent = palette::accent;
        int size = 24;
        int wrap_px = 520;  // less than the panel's 560: real glyphs run a little wider than the estimate
        std::size_t max_lines = 4;
        SimTime hold_ms = 7000;  // a line stays this long after it appears
        SimTime fade_ms = 1500;  // of which the last part fades out
    };

    void set_style(const Style& style) { style_ = style; }
    const Style& style() const { return style_; }
    // Wraps text into lines that follow what is already on screen.
    void push(const std::string& text, SimTime now);
    void clear();
    // Reveals the next line, scrolls and expires; true when what shows changed.
    bool tick(SimTime now);
    bool active() const { return !visible_.empty() || !pending_.empty(); }
    const std::deque<Line>& visible() const { return visible_; }
    std::size_t pending() const { return pending_.size(); }
    // 1 while fresh, falling to 0 over the fade.
    float alpha(const Line& line, SimTime now) const;

private:
    Style style_;
    std::deque<std::string> pending_;
    std::deque<Line> visible_;
    SimTime next_reveal_ = 0;
    std::uint32_t fade_step_ = 0;
};

// Splits text into lines no wider than wrap_px at this size (the layout's
// width estimate; breaks at newlines too).
std::vector<std::string> wrap_text(const std::string& text, int size, int wrap_px);

// The bottom panel: the visible lines, older ones dimmer; bottom_y is where
// it ends (higher when a notification is up).
HudCard caption_card(const CaptionStream& stream, SimTime now, int bottom_y);
// A label next to the target at (ux, uy), with a leader line and a marker;
// inside false: held at the edge with an arrow toward it.
void anchored_widgets(const CaptionStream& stream, SimTime now, float ux, float uy, bool inside, std::vector<Widget>& out);

}  // namespace agent::glasses
