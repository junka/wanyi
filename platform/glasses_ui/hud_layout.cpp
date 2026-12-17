#include "hud_layout.hpp"

#include <algorithm>
#include <cstdio>

namespace agent::glasses::ui {
namespace {

Widget base(WidgetType type, int x, int y, int w, int h, Rgb color) {
    Widget wd;
    wd.type = type;
    wd.x = static_cast<std::int16_t>(x);
    wd.y = static_cast<std::int16_t>(y);
    wd.w = static_cast<std::int16_t>(w);
    wd.h = static_cast<std::int16_t>(h);
    wd.color = color;
    return wd;
}

// Codepoint widths: wide (CJK, full-width forms) one em, the rest about half.
int cp_width(std::uint32_t cp, int size) {
    if (cp >= 0x2E80 || (cp >= 0x2010 && cp <= 0x2027)) return size;
    // Slightly generous: overlap is worse than a little extra space.
    if (cp == ' ') return size * 32 / 100;
    if (cp >= '0' && cp <= '9') return size * 64 / 100;
    if (cp >= 'A' && cp <= 'Z') return size * 70 / 100;
    if (cp == ':' || cp == '.' || cp == ',') return size * 32 / 100;
    return size * 56 / 100;
}

std::vector<std::uint32_t> decode(const std::string& s) {
    std::vector<std::uint32_t> out;
    for (std::size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        std::uint32_t cp = c;
        std::size_t n = 1;
        if (c >= 0xF0) cp = c & 0x07, n = 4;
        else if (c >= 0xE0) cp = c & 0x0F, n = 3;
        else if (c >= 0xC0) cp = c & 0x1F, n = 2;
        if (i + n > s.size()) break;
        for (std::size_t k = 1; k < n; ++k) cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
        out.push_back(cp);
        i += n;
    }
    return out;
}

int line_height(int size) { return size * 132 / 100; }

// --- leaves -----------------------------------------------------------------

class TextNode final : public NodeBase {
public:
    TextNode(std::string s, int size, Rgb c, bool bold, int lines, std::uint8_t align)
        : s_(std::move(s)), size_(size), c_(c), bold_(bold), lines_(std::max(1, lines)), align_(align) {}
    Size measure(int max_w) const override {
        const int w = text_width(s_, size_);
        int lines = 1;
        if (lines_ > 1 && max_w > 0 && w > max_w) lines = std::min(lines_, (w + max_w - 1) / max_w);
        return {std::min(w, max_w > 0 ? max_w : w), lines * line_height(size_)};
    }
    void place(int x, int y, int w, int h, std::vector<Widget>& out) const override {
        (void)h;
        // The width is an estimate: clip (ellipsize) only when the container
        // really gave less than the text wants; otherwise let it draw at its
        // real width (aligned within the slot, with some slack).
        const int natural = text_width(s_, size_);
        int bx = x, bw = w;
        if (lines_ == 1 && w >= natural) {
            if (align_ == 0) bw = 0;                         // no clipping
            else if (align_ == 1) bx -= size_ / 2, bw += size_;
            else bx -= size_, bw += size_;
        }
        Widget t = base(WidgetType::text, bx, y + size_ * 98 / 100, bw, 0, c_);  // y: the first baseline
        t.set_text(s_);
        t.size = static_cast<std::uint8_t>(size_);
        t.bold = bold_;
        t.max_lines = static_cast<std::uint8_t>(lines_);
        t.align = align_;
        out.push_back(t);
    }

private:
    std::string s_;
    int size_;
    Rgb c_;
    bool bold_;
    int lines_;
    std::uint8_t align_;
};

class IconNode final : public NodeBase {
public:
    IconNode(Icon id, int size, Rgb c, int level) : id_(id), size_(size), c_(c), level_(level) {}
    Size measure(int) const override { return {size_, size_}; }
    void place(int x, int y, int w, int h, std::vector<Widget>& out) const override {
        Widget i = base(WidgetType::icon, x + (w - size_) / 2, y + (h - size_) / 2, size_, size_, c_);
        i.value = static_cast<std::uint8_t>(id_);
        i.aux = static_cast<std::uint8_t>(std::clamp(level_, 0, 100));
        out.push_back(i);
    }

private:
    Icon id_;
    int size_;
    Rgb c_;
    int level_;
};

class SpacerNode final : public NodeBase {
public:
    SpacerNode(int w, int h) : w_(w), h_(h) {}
    Size measure(int) const override { return {w_, h_}; }
    void place(int, int, int, int, std::vector<Widget>&) const override {}

private:
    int w_, h_;
};

// A primitive filling its whole slot (progress bar, divider).
class FillNode final : public NodeBase {
public:
    FillNode(Widget proto, int min_w, int h) : proto_(std::move(proto)), min_w_(min_w), h_(h) {}
    Size measure(int max_w) const override { return {std::min(min_w_, max_w > 0 ? max_w : min_w_), h_}; }
    void place(int x, int y, int w, int h, std::vector<Widget>& out) const override {
        Widget wd = proto_;
        wd.x = static_cast<std::int16_t>(x);
        wd.y = static_cast<std::int16_t>(y + (h - h_) / 2);
        wd.w = static_cast<std::int16_t>(w);
        wd.h = static_cast<std::int16_t>(h_);
        out.push_back(wd);
    }

private:
    Widget proto_;
    int min_w_, h_;
};

// A primitive of a fixed size, centered in its slot.
class FixedNode final : public NodeBase {
public:
    FixedNode(std::vector<Widget> parts, int w, int h) : parts_(std::move(parts)), w_(w), h_(h) {}
    Size measure(int) const override { return {w_, h_}; }
    void place(int x, int y, int w, int h, std::vector<Widget>& out) const override {
        const int dx = x + (w - w_) / 2, dy = y + (h - h_) / 2;
        for (Widget wd : parts_) {
            wd.x = static_cast<std::int16_t>(wd.x + dx);
            wd.y = static_cast<std::int16_t>(wd.y + dy);
            out.push_back(std::move(wd));
        }
    }

private:
    std::vector<Widget> parts_;  // relative to the node's corner
    int w_, h_;
};

// --- containers ---------------------------------------------------------------

class LinearNode final : public NodeBase {
public:
    LinearNode(std::vector<Node> kids, int gap, Align cross, bool horizontal)
        : kids_(std::move(kids)), gap_(gap), cross_(cross), horizontal_(horizontal) {}

    Size measure(int max_w) const override {
        int main = 0, cross = 0;
        for (std::size_t i = 0; i < kids_.size(); ++i) {
            const Size s = kids_[i]->measure(horizontal_ ? max_w : max_w);
            main += horizontal_ ? s.w : s.h;
            cross = std::max(cross, horizontal_ ? s.h : s.w);
            if (i > 0) main += gap_;
        }
        return horizontal_ ? Size{std::min(main, max_w > 0 ? max_w : main), cross} : Size{cross, main};
    }

    void place(int x, int y, int w, int h, std::vector<Widget>& out) const override {
        const int avail = horizontal_ ? w : h;
        std::vector<Size> sizes(kids_.size());
        int used = 0, flex = 0;
        for (std::size_t i = 0; i < kids_.size(); ++i) {
            if (kids_[i]->flex > 0) {
                flex += kids_[i]->flex;
                sizes[i] = kids_[i]->measure(horizontal_ ? 0 : w);  // flex: its share decides
                if (horizontal_) sizes[i].w = 0;
                else sizes[i].h = 0;
            } else {
                sizes[i] = kids_[i]->measure(horizontal_ ? std::max(0, avail - used) : w);
            }
            used += horizontal_ ? sizes[i].w : sizes[i].h;
            if (i > 0) used += gap_;
        }
        const int free_space = std::max(0, avail - used);
        int pos = horizontal_ ? x : y, given = 0, flex_seen = 0;
        for (std::size_t i = 0; i < kids_.size(); ++i) {
            const NodeBase& k = *kids_[i];
            int main = horizontal_ ? sizes[i].w : sizes[i].h;
            if (k.flex > 0) {
                flex_seen += k.flex;
                const int share = free_space * flex_seen / std::max(1, flex) - given;
                given += share;
                main += share;
            }
            // Never past the end.
            main = std::min(main, (horizontal_ ? x + w : y + h) - pos);
            const int cross_avail = horizontal_ ? h : w;
            int cross = horizontal_ ? sizes[i].h : sizes[i].w;
            if (k.stretch || cross_ == Align::stretch) cross = cross_avail;
            cross = std::min(cross, cross_avail);
            int off = 0;
            if (cross_ == Align::center) off = (cross_avail - cross) / 2;
            if (cross_ == Align::end) off = cross_avail - cross;
            if (horizontal_) {
                k.place(pos, y + off, main, cross, out);
            } else {
                k.place(x + off, pos, cross, main, out);
            }
            pos += main + gap_;
        }
    }

private:
    std::vector<Node> kids_;
    int gap_;
    Align cross_;
    bool horizontal_;
};

class StackNode final : public NodeBase {
public:
    explicit StackNode(std::vector<Node> kids) : kids_(std::move(kids)) {}
    Size measure(int max_w) const override {
        Size s;
        for (const Node& k : kids_) {
            const Size m = k->measure(max_w);
            s.w = std::max(s.w, m.w), s.h = std::max(s.h, m.h);
        }
        return s;
    }
    void place(int x, int y, int w, int h, std::vector<Widget>& out) const override {
        for (const Node& k : kids_) {
            const Size m = k->measure(w);
            const int cw = k->stretch ? w : std::min(m.w, w), ch = k->stretch ? h : std::min(m.h, h);
            k->place(x + (w - cw) / 2, y + (h - ch) / 2, cw, ch, out);
        }
    }

private:
    std::vector<Node> kids_;
};

class BoxNode final : public NodeBase {
public:
    BoxNode(Node child, BoxStyle st) : child_(std::move(child)), st_(st) {}
    int px() const { return (st_.pad_x >= 0 ? st_.pad_x : st_.pad) + st_.accent_w; }
    int py() const { return st_.pad_y >= 0 ? st_.pad_y : st_.pad; }
    int pr() const { return st_.pad_x >= 0 ? st_.pad_x : st_.pad; }
    Size measure(int max_w) const override {
        const int inner_max = (st_.w > 0 ? st_.w : max_w) - px() - pr();
        const Size c = child_ ? child_->measure(std::max(0, inner_max)) : Size{};
        return {st_.w > 0 ? st_.w : c.w + px() + pr(), st_.h > 0 ? st_.h : c.h + 2 * py()};
    }
    void place(int x, int y, int w, int h, std::vector<Widget>& out) const override {
        if (st_.has_bg) {
            Widget bg = base(WidgetType::rect, x, y, w, h, st_.bg);
            bg.radius = static_cast<std::uint8_t>(st_.radius);
            out.push_back(bg);
        }
        if (st_.accent_w > 0) {
            Widget a = base(WidgetType::rect, x, y, st_.accent_w, h, st_.accent);
            out.push_back(a);
        }
        if (st_.border_w > 0) {
            Widget b = base(WidgetType::frame, x, y, w, h, st_.border);
            b.radius = static_cast<std::uint8_t>(st_.radius);
            b.stroke = static_cast<std::uint8_t>(st_.border_w);
            out.push_back(b);
        }
        if (!child_) return;
        const int iw = w - px() - pr(), ih = h - 2 * py();
        Size c = child_->measure(iw);
        if (child_->stretch || st_.align == Align::stretch) c = {iw, ih};
        c.w = std::min(c.w, iw), c.h = std::min(c.h, ih);
        if (st_.w == 0 && st_.h == 0 && st_.align == Align::start) c.w = iw;  // fit content: full width
        int cx = x + px(), cy = y + py();
        if (st_.align == Align::center) cx += (iw - c.w) / 2, cy += (ih - c.h) / 2;
        if (st_.align == Align::end) cx += iw - c.w, cy += ih - c.h;
        child_->place(cx, cy, c.w, c.h, out);
    }

private:
    Node child_;
    BoxStyle st_;
};

}  // namespace

int text_width(const std::string& s, int size) {
    int w = 0;
    for (std::uint32_t cp : decode(s)) w += cp_width(cp, size);
    return w;
}

Node text(const std::string& s, int size, Rgb color, bool bold, int max_lines, std::uint8_t align) {
    return std::make_shared<TextNode>(s, size, color, bold, max_lines, align);
}

Node icon(Icon id, int size, Rgb color, int level) { return std::make_shared<IconNode>(id, size, color, level); }

Node spacer(int w, int h, int flex) {
    auto n = std::make_shared<SpacerNode>(w, h);
    n->flex = flex;
    return n;
}

Node progress(int percent, int h, Rgb color) {
    Widget bar = base(WidgetType::bar, 0, 0, 0, h, color);
    bar.value = static_cast<std::uint8_t>(std::clamp(percent, 0, 100));
    bar.radius = static_cast<std::uint8_t>(h / 2);
    auto n = std::make_shared<FillNode>(bar, 40, h);
    n->stretch = true;
    return n;
}

Node divider(Rgb color, int thickness) {
    auto n = std::make_shared<FillNode>(base(WidgetType::rect, 0, 0, 0, thickness, color), 1, thickness);
    n->stretch = true;
    return n;
}

Node ring(int percent, int d, int stroke, Rgb color, const std::string& center, int center_size) {
    std::vector<Widget> parts;
    Widget r = base(WidgetType::ring, 0, 0, d, d, color);
    r.value = static_cast<std::uint8_t>(std::clamp(percent, 0, 100));
    r.stroke = static_cast<std::uint8_t>(stroke);
    parts.push_back(r);
    if (!center.empty()) {
        const int size = center_size > 0 ? center_size : d / 4;
        Widget t = base(WidgetType::text, 0, d / 2 + size * 36 / 100, d, 0, palette::text);
        t.set_text(center);
        t.size = static_cast<std::uint8_t>(size);
        t.bold = true;
        t.align = 1;
        parts.push_back(t);
    }
    return std::make_shared<FixedNode>(std::move(parts), d, d);
}

Node badge(const std::string& s, int size, Rgb fill, Rgb fg) {
    const int h = size * 160 / 100, w = std::max(h, text_width(s, size) + size);
    Widget b = base(WidgetType::badge, 0, 0, w, h, fill);
    b.set_text(s);
    b.size = static_cast<std::uint8_t>(size);
    b.bold = true;
    b.aux_color = fg;
    return std::make_shared<FixedNode>(std::vector<Widget>{b}, w, h);
}

Node sparkline(const std::vector<int>& values, int w, int h, Rgb color) {
    Widget s = base(WidgetType::sparkline, 0, 0, w, h, color);
    for (int v : values) s.push_point(static_cast<std::int16_t>(std::clamp(v, 0, 1000)));
    s.stroke = 3;
    return std::make_shared<FixedNode>(std::vector<Widget>{s}, w, h);
}

Node arrow(Turn turn, int size, Rgb color) {
    Widget a = base(WidgetType::arrow, 0, 0, size, size, color);
    a.value = static_cast<std::uint8_t>(turn);
    return std::make_shared<FixedNode>(std::vector<Widget>{a}, size, size);
}

Node image(std::shared_ptr<const std::vector<std::uint8_t>> rgb, int pw, int ph, int w, int h) {
    return image(std::move(rgb), nullptr, pw, ph, w, h);
}

Node image(std::shared_ptr<const std::vector<std::uint8_t>> rgb,
           std::shared_ptr<const std::vector<std::uint8_t>> alpha, int pw, int ph, int w, int h) {
    Widget i = base(WidgetType::image, 0, 0, w, h, palette::text);
    // Bounded (docs/ui-boundaries.md): the buffer is borrowed, and an image
    // larger than kWidgetImageCap bytes is not drawn (the node still lays out,
    // so the rest of the screen is unaffected). The alpha plane, when given,
    // must be pw * ph bytes; a wrong-sized one is dropped (the image draws
    // opaque) rather than read out of bounds.
    if (rgb && static_cast<std::size_t>(pw) * ph * 3 <= kWidgetImageCap) {
        i.pixels = std::move(rgb);
        if (alpha && alpha->size() == static_cast<std::size_t>(pw) * ph) i.alpha = std::move(alpha);
        i.pw = static_cast<std::int16_t>(pw);
        i.ph = static_cast<std::int16_t>(ph);
    }
    return std::make_shared<FixedNode>(std::vector<Widget>{i}, w, h);
}

Node row(std::vector<Node> children, int gap, Align cross) {
    return std::make_shared<LinearNode>(std::move(children), gap, cross, true);
}

Node column(std::vector<Node> children, int gap, Align cross) {
    return std::make_shared<LinearNode>(std::move(children), gap, cross, false);
}

Node stack(std::vector<Node> children) { return std::make_shared<StackNode>(std::move(children)); }

Node box(Node child, BoxStyle style) {
    return std::make_shared<BoxNode>(std::move(child), style);
}

Node flexible(Node node, int flex) {
    node->flex = flex;
    return node;
}

Node stretched(Node node) {
    node->stretch = true;
    return node;
}

void layout(const Node& root, int x, int y, int w, int h, std::vector<Widget>& out) {
    if (root) root->place(x, y, w, h, out);
}

// --- components -------------------------------------------------------------------

Node list_item(Icon id, Rgb icon_color, const std::string& title, const std::string& subtitle,
               const std::string& trailing, Rgb trailing_color) {
    std::vector<Node> lines{text(title, 24, palette::text, true)};
    if (!subtitle.empty()) lines.push_back(text(subtitle, 18, palette::dim));
    std::vector<Node> parts{icon(id, 34, icon_color), flexible(column(std::move(lines), 2))};
    if (!trailing.empty()) parts.push_back(text(trailing, 20, trailing_color, true));
    return box(row(std::move(parts), 14), BoxStyle().padding(14, 8));
}

Node button(const std::string& label, Rgb color, bool primary) {
    BoxStyle st = BoxStyle().padding(18, 8).aligned(Align::center);
    if (primary) {
        st.background(color, 18);
    } else {
        st.outline(color, 2, 18);
    }
    return box(text(label, 20, primary ? Rgb{0, 0, 0} : color, true), st);
}

Node chip(const std::string& label, Rgb color) {
    return box(text(label, 16, color), BoxStyle().padding(10, 3).outline(color, 1, 12));
}

Node stat(const std::string& value, const std::string& unit, const std::string& caption, Rgb color) {
    return column({row({text(value, 44, color, true), text(unit, 18, palette::dim)}, 6, Align::end),
                   text(caption, 16, palette::dim)},
                  0);
}

Node status_bar(const StatusInfo& i) {
    char clock[8];
    std::snprintf(clock, sizeof(clock), "%02d:%02d", (i.minute_of_day / 60) % 24, i.minute_of_day % 60);
    std::vector<Node> right;
    if (i.phone) right.push_back(icon(Icon::phone, 22, palette::dim));
    if (i.wifi) right.push_back(icon(Icon::wifi, 22, palette::dim));
    if (i.ble) right.push_back(icon(Icon::bluetooth, 22, palette::dim));
    if (i.battery >= 0) {
        right.push_back(icon(Icon::battery, 30, palette::dim, i.battery));
        right.push_back(text(std::to_string(i.battery) + "%", 18, i.battery <= 20 ? palette::warn : palette::dim));
    }
    std::vector<Node> parts{text(clock, 20, palette::text, true), spacer()};
    parts.insert(parts.end(), right.begin(), right.end());
    return row(std::move(parts), 8);
}

}  // namespace agent::glasses::ui
