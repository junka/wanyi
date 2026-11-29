#pragma once

// Draws the display's widgets (hud_ui.hpp) into pixels, the way the MCU's
// UI library would before the frame goes to the panel (microled_panel.hpp).
// Text uses stb_truetype with a CJK system font (and a fallback for symbols
// such as ⚠); shapes are filled scanline by scanline.

#include "hud_ui.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace agent::glasses {

struct Framebuffer {
    int width = 0, height = 0;
    std::vector<std::uint8_t> rgb;  // width * height * 3
    Framebuffer() = default;
    Framebuffer(int w, int h) : width(w), height(h), rgb(static_cast<std::size_t>(w) * h * 3, 0) {}
    void clear() { std::fill(rgb.begin(), rgb.end(), std::uint8_t{0}); }
};

class HudRasterizer {
public:
    HudRasterizer();
    ~HudRasterizer();
    HudRasterizer(const HudRasterizer&) = delete;
    HudRasterizer& operator=(const HudRasterizer&) = delete;

    // The first CJK font found (font: an explicit .ttf/.ttc first); false
    // without one (shapes still draw, text does not).
    bool load_fonts(const std::string& font, std::string& error);
    bool has_font() const;
    // Clears fb and draws the widgets with their origin at (ox, oy).
    void render(const std::vector<Widget>& widgets, Framebuffer& fb, int ox, int oy);

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

}  // namespace agent::glasses
