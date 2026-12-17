#pragma once

// Composing screens from components (docs/hud-ui.md). A screen is a tree of
// nodes: containers (row, column, stack, box) arrange their children;
// leaves (text, icon, progress, ring, badge, sparkline, divider, image,
// arrow, spacer) draw. layout() measures the tree, places it in a rectangle
// and emits the primitives (hud_ui.hpp) for the renderer:
//
//   using namespace agent::glasses::ui;
//   HudCard card;
//   layout(box(row({icon(Icon::phone, 40, palette::ok),
//                   column({text("电话 · 来电", 20, palette::ok, true),
//                           text("妈妈", 48, palette::text, true)}),
//                   spacer()}),
//              BoxStyle().padding(16, 16).background(Rgb{12, 26, 18}, 14)),
//          16, 8, 608, 184, card.widgets);
//
// Sizes come from a font-independent text estimate (CJK = one em, Latin
// about half), so the MCU can lay out without font metrics; the renderer
// clips and ellipsizes what does not fit. Higher-level parts (list_item,
// button, chip, stat, status_bar) are built from the same nodes.

#include "hud_ui.hpp"

#include <memory>
#include <string>
#include <vector>

namespace agent::glasses::ui {

enum class Align : std::uint8_t { start, center, end, stretch };

struct Size {
    int w = 0, h = 0;
};

class NodeBase {
public:
    virtual ~NodeBase() = default;
    // The preferred size when at most max_w wide.
    virtual Size measure(int max_w) const = 0;
    // Draw into (x, y, w, h).
    virtual void place(int x, int y, int w, int h, std::vector<Widget>& out) const = 0;
    int flex = 0;           // share of the free space along a row / column
    bool stretch = false;   // fill the container's cross axis
};
using Node = std::shared_ptr<NodeBase>;

// --- leaves ---------------------------------------------------------------
Node text(const std::string& s, int size, Rgb color, bool bold = false, int max_lines = 1, std::uint8_t align = 0);
Node icon(Icon id, int size, Rgb color, int level = 0);
Node spacer(int w = 0, int h = 0, int flex = 1);  // flex 0: a fixed gap
Node progress(int percent, int h, Rgb color);     // stretches along the cross axis of a column
Node ring(int percent, int diameter, int stroke, Rgb color, const std::string& center = {}, int center_size = 0);
Node badge(const std::string& s, int size, Rgb fill, Rgb fg = Rgb{0, 0, 0});
Node sparkline(const std::vector<int>& values, int w, int h, Rgb color);  // values 0..1000
Node divider(Rgb color, int thickness = 2);
Node arrow(Turn turn, int size, Rgb color);
Node image(std::shared_ptr<const std::vector<std::uint8_t>> rgb, int pw, int ph, int w, int h);
// An image with a per-pixel alpha plane (pw * ph bytes) at the same size, so
// it blends onto the screen instead of covering it: a baked sprite with a
// transparent background. Both buffers are borrowed, as image()'s is.
Node image(std::shared_ptr<const std::vector<std::uint8_t>> rgb,
           std::shared_ptr<const std::vector<std::uint8_t>> alpha, int pw, int ph, int w, int h);

// --- containers -------------------------------------------------------------
Node row(std::vector<Node> children, int gap = 10, Align cross = Align::center);
Node column(std::vector<Node> children, int gap = 6, Align cross = Align::stretch);  // children full width
Node stack(std::vector<Node> children);  // all in the same place, later ones on top
struct BoxStyle {
    int pad = 0;               // all sides
    int pad_x = -1, pad_y = -1;  // override pad per axis when >= 0
    Rgb bg{0, 0, 0};
    bool has_bg = false;
    int radius = 0;
    Rgb border{0, 0, 0};
    int border_w = 0;
    int w = 0, h = 0;          // fixed size (0: from the child)
    Align align = Align::start;  // the child inside a fixed size
    Rgb accent{0, 0, 0};       // a bar on the left edge
    int accent_w = 0;

    // Chainable: BoxStyle().padding(14, 8).background(c, 12).outline(c, 2)
    BoxStyle& padding(int x, int y) { pad_x = x, pad_y = y; return *this; }
    BoxStyle& background(Rgb c, int r = 0) { bg = c, has_bg = true, radius = r; return *this; }
    BoxStyle& outline(Rgb c, int width = 2, int r = -1) {
        border = c, border_w = width;
        if (r >= 0) radius = r;
        return *this;
    }
    BoxStyle& size(int width, int height) { w = width, h = height; return *this; }
    BoxStyle& aligned(Align a) { align = a; return *this; }
    BoxStyle& accent_bar(Rgb c, int width = 6) { accent = c, accent_w = width; return *this; }
};
Node box(Node child, BoxStyle style);
Node flexible(Node node, int flex = 1);
Node stretched(Node node);

// Lays out root in (x, y, w, h) and appends its primitives to out.
void layout(const Node& root, int x, int y, int w, int h, std::vector<Widget>& out);

// --- components ---------------------------------------------------------------
// An icon, a title and an optional subtitle, something on the right.
Node list_item(Icon id, Rgb icon_color, const std::string& title, const std::string& subtitle,
               const std::string& trailing = {}, Rgb trailing_color = palette::dim);
// A rounded button with a label (filled when primary).
Node button(const std::string& label, Rgb color, bool primary = false);
// A small outlined tag.
Node chip(const std::string& label, Rgb color);
// A big number over a caption ("72" / "心率").
Node stat(const std::string& value, const std::string& unit, const std::string& caption, Rgb color);
// Time on the left, status icons on the right.
struct StatusInfo {
    int minute_of_day = 12 * 60;
    bool phone = false, ble = false, wifi = false;
    int battery = -1;
};
Node status_bar(const StatusInfo& info);

// Text width estimate used by the layout (font-independent).
int text_width(const std::string& s, int size);

}  // namespace agent::glasses::ui
