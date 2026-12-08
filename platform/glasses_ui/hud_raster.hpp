#pragma once

// The display's renderer, as an interface (docs/ui-boundaries.md §5).
//
// A renderer turns the composed widgets (hud_ui.hpp) into the pixels of a
// framebuffer. There is exactly one per run, and which one it is depends on
// the target:
//
//   host / simulator   StbRasterizer (below) -- stb_truetype with a CJK system
//                      font, shapes filled scanline by scanline.
//   MCU / RTOS        a renderer over the target's UI library (LVGL, or a
//                      bitmap-font blitter). It implements IRasterizer and the
//                      host wires it in with GlassesSimulator::set_rasterizer()
//                      (or the firmware's equivalent); the templates, the layout
//                      engine and the widget semantics are untouched.
//
// Splitting this out is what makes the UI portable: everything above the
// interface (Widget, HudCard, the layout engine, the templates) is shared, and
// only the pixels-and-fonts layer is per-platform. The interface is deliberately
// small -- load_fonts / has_font / render -- because that is all a renderer
// needs; a target that has no font system (a bitmap-font MCU) returns false
// from load_fonts and still draws shapes and its own glyphs.
//
// Framebuffer lives here too: it is the pixel buffer both the renderer and the
// panel (microled_panel.hpp) work on, so it is part of the interface's contract,
// not of any one renderer.

#include "hud_ui.hpp"

#include <cstdint>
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

// Draws widgets into a framebuffer. One implementation per target; see the
// file comment. Implementations own whatever state they need (fonts, glyph
// caches) behind the interface.
class IRasterizer {
public:
    virtual ~IRasterizer() = default;

    // Load the fonts this renderer draws text with. `font` names an explicit
    // font file when the caller has one (empty: the implementation's default
    // search). Returns false when no usable font was found -- shapes still draw,
    // text does not; a target with no font system may always return false.
    virtual bool load_fonts(const std::string& font, std::string& error) = 0;
    // Whether text can be drawn (a font loaded). The viewer and the run report
    // show this; a shape-only renderer reports false.
    virtual bool has_font() const = 0;
    // Clears `fb` and draws the widgets with their origin at (ox, oy).
    virtual void render(const std::vector<Widget>& widgets, Framebuffer& fb, int ox, int oy) = 0;
};

// The host renderer: stb_truetype over a CJK system font (and a fallback for
// symbols such as ⚠), shapes filled scanline by scanline. This is the
// implementation the simulator runs; an MCU port replaces it (see above).
class StbRasterizer final : public IRasterizer {
public:
    StbRasterizer();
    ~StbRasterizer() override;
    StbRasterizer(const StbRasterizer&) = delete;
    StbRasterizer& operator=(const StbRasterizer&) = delete;

    bool load_fonts(const std::string& font, std::string& error) override;
    bool has_font() const override;
    void render(const std::vector<Widget>& widgets, Framebuffer& fb, int ox, int oy) override;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

// Builds the host renderer. A port that wants a different renderer returns its
// own IRasterizer here instead (the same plug-in shape as make_panel()).
std::unique_ptr<IRasterizer> make_rasterizer();

}  // namespace agent::glasses