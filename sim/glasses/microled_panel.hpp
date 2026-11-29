#pragma once

// The glasses' micro-display and its driver (docs/hud-ui.md).
//
// Reference part: JBD Hummingbird I polychrome projector — three 0.13"
// 640x480 MicroLED panels (R, G, B) combined by an X-cube prism, 8 bits per
// color, MIPI interface (JBD product pages; JBD lists 150 mW typical, the
// launch press release 0.26 W). JBD's init sequence and register map are
// under NDA, so this driver uses only the standard MIPI DCS command set in
// command mode, the way such panels are driven from an MCU:
//
//   0x11 exit_sleep_mode, 0x29 set_display_on / 0x28 set_display_off,
//   0x51 set_display_brightness,
//   0x2A set_column_address, 0x2B set_page_address, 0x2C write_memory_start
//
// The panel keeps its own frame memory, so only what changed is sent: each
// present() diffs against the last frame and writes the changed bands as
// windows (0x2A/0x2B/0x2C + RGB888). A frame that is all black turns the
// panel off (MicroLED is emissive: black pixels draw nothing, an empty
// screen draws almost nothing).
//
// Power: static (driver + backplane) plus a part proportional to the light
// emitted: the average pixel level (luminance-weighted) times the
// brightness. full_white_mw is an assumption to calibrate against the
// real part.

#include "hud_raster.hpp"
#include "sim_types.hpp"

#include <cstdint>
#include <deque>
#include <string>

namespace agent::glasses {

struct MicroLedSpec {
    std::string name = "JBD Hummingbird I（X-cube 全彩，3×0.13\" 640×480 MicroLED）";
    int width = 640, height = 480;
    int bits_per_color = 8;
    int dsi_lanes = 2;            // assumption
    double lane_mbps = 500.0;     // assumption; DSI HS rate per lane
    double static_mw = 15.0;      // display on, all black (assumption)
    double full_white_mw = 260.0; // all pixels white at full brightness (assumption)
    double off_mw = 0.3;          // display off, sleep
};

class MicroLedPanel {
public:
    explicit MicroLedPanel(MicroLedSpec spec = {});

    const MicroLedSpec& spec() const { return spec_; }
    // Power-on sequence: exit sleep, brightness, display on.
    void init(SimTime now);
    void set_brightness(std::uint8_t level, SimTime now);  // 0x51
    // Sends what changed since the last frame.
    void present(const Framebuffer& frame, SimTime now);

    // What the panel shows now (its frame memory, off = black).
    const Framebuffer& pixels() const { return gram_; }
    bool on() const { return on_; }
    double power_mw() const;
    double apl() const { return apl_; }  // average pixel level 0..1

    struct Stats {
        std::uint32_t presents = 0;   // frames that changed something
        std::uint32_t windows = 0;    // 0x2C writes
        std::uint32_t full = 0;       // writes covering the whole panel
        std::uint64_t bytes = 0;      // on the DSI link (commands + pixels)
        double link_ms = 0;           // time the link was busy
        int last_x = 0, last_y = 0, last_w = 0, last_h = 0;  // the last window
        std::uint32_t version = 0;    // bumps with every change of pixels()
    };
    const Stats& stats() const { return stats_; }
    // The last DCS commands, newest last ("0x2A 0000 027F", ...).
    const std::deque<std::string>& trace() const { return trace_; }

private:
    void dcs(std::uint8_t cmd, const std::string& args, std::size_t bytes);
    void write_window(const Framebuffer& f, int x0, int y0, int x1, int y1);

    MicroLedSpec spec_;
    Framebuffer gram_;
    bool initialized_ = false, on_ = false;
    std::uint8_t brightness_ = 200;
    double apl_ = 0;
    Stats stats_;
    std::deque<std::string> trace_;
};

}  // namespace agent::glasses
