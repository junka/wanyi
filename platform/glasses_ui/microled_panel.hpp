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

// Parses the panel config (docs/hud-ui.md):
//
//   {"panel":{"name":"...","width":1280,"height":960,"static_mw":20}}
//
// Every field is optional; one that is absent keeps MicroLedSpec's default,
// so a file can name just the part it changes. An empty/absent "panel" is
// not an error (the caller keeps the default part).
bool parse_panel_json(const std::string& text, MicroLedSpec& spec, std::string& error);
bool load_panel_json(const std::string& path, MicroLedSpec& spec, std::string& error);
// The display's interface: the simulator talks to this, so the projector's
// driver is a plug-in (a different DCS sequence, an LCOS or OLED part, a
// panel without partial updates). MicroLedPanel is the reference driver; a
// new part implements the same methods and make_panel() returns it.
class IPanel {
public:
    virtual ~IPanel() = default;
    virtual const MicroLedSpec& spec() const = 0;
    // Power-on sequence: exit sleep, brightness, display on.
    virtual void init(SimTime now) = 0;
    virtual void set_brightness(std::uint8_t level, SimTime now) = 0;
    // Sends what changed since the last frame.
    virtual void present(const Framebuffer& frame, SimTime now) = 0;

    // What the panel shows now (its frame memory, off = black).
    virtual const Framebuffer& pixels() const = 0;
    virtual bool on() const = 0;
    virtual double power_mw() const = 0;
    virtual double apl() const = 0;  // average pixel level 0..1

    struct Stats {
        std::uint32_t presents = 0;   // frames that changed something
        std::uint32_t windows = 0;    // 0x2C writes
        std::uint32_t full = 0;       // writes covering the whole panel
        std::uint64_t bytes = 0;      // on the DSI link (commands + pixels)
        double link_ms = 0;           // time the link was busy
        int last_x = 0, last_y = 0, last_w = 0, last_h = 0;  // the last window
        std::uint32_t version = 0;    // bumps with every change of pixels()
    };
    virtual const Stats& stats() const = 0;
    // The last DCS commands, newest last ("0x2A 0000 027F", ...).
    virtual const std::deque<std::string>& trace() const = 0;
};

// Builds the panel named by spec (the driver the simulator runs).
std::unique_ptr<IPanel> make_panel(MicroLedSpec spec);

// The reference driver: the standard MIPI DCS sequence above.
class MicroLedPanel final : public IPanel {
public:
    explicit MicroLedPanel(MicroLedSpec spec = {});

    const MicroLedSpec& spec() const override { return spec_; }
    void init(SimTime now) override;
    void set_brightness(std::uint8_t level, SimTime now) override;
    void present(const Framebuffer& frame, SimTime now) override;

    const Framebuffer& pixels() const override { return gram_; }
    bool on() const override { return on_; }
    double power_mw() const override;
    double apl() const override { return apl_; }

    using Stats = IPanel::Stats;
    const Stats& stats() const override { return stats_; }
    const std::deque<std::string>& trace() const override { return trace_; }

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
