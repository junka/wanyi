#include "hud_caption.hpp"

#include "hud_layout.hpp"

#include <algorithm>
#include <cmath>

namespace agent::glasses {
namespace {

Rgb faded(Rgb c, float a) {
    const auto f = [a](std::uint8_t v) { return static_cast<std::uint8_t>(std::lround(v * std::clamp(a, 0.0f, 1.0f))); };
    return Rgb{f(c.r), f(c.g), f(c.b)};  // toward black: toward transparent
}

Widget make(WidgetType type, int x, int y, int w, int h, Rgb c) {
    Widget wd;
    wd.type = type;
    wd.x = static_cast<std::int16_t>(x);
    wd.y = static_cast<std::int16_t>(y);
    wd.w = static_cast<std::int16_t>(w);
    wd.h = static_cast<std::int16_t>(h);
    wd.color = c;
    return wd;
}

int utf8_len(const std::string& s, std::size_t i) {
    const auto c = static_cast<unsigned char>(s[i]);
    return c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
}

int line_height(int size) { return size * 138 / 100; }

}  // namespace

bool anchor_point(const CaptionAnchor& a, const HeadPose& now, const HudOptics& o, float& ux, float& uy) {
    // Angles from the view's center, then pixels on the display.
    const float x_deg = (a.cam_x - 0.5f) * o.cam_hfov_deg + (now.yaw_deg - a.then.yaw_deg);
    const float y_deg = (a.cam_y - 0.5f) * o.cam_vfov_deg - (now.pitch_deg - a.then.pitch_deg);
    ux = kHudWidth / 2.0f + x_deg * (640.0f / o.disp_hfov_deg);
    uy = kHudHeight / 2.0f + y_deg * (480.0f / o.disp_vfov_deg);
    return ux >= 0 && ux <= kHudWidth && uy >= 0 && uy <= kHudHeight;
}

std::vector<std::string> wrap_text(const std::string& text, int size, int wrap_px) {
    std::vector<std::string> lines(1);
    int width = 0;
    for (std::size_t i = 0; i < text.size();) {
        const int n = utf8_len(text, i);
        const std::string ch = text.substr(i, static_cast<std::size_t>(n));
        i += static_cast<std::size_t>(n);
        if (ch == "\n") {
            lines.emplace_back();
            width = 0;
            continue;
        }
        const int w = ui::text_width(ch, size);
        // No line starts with closing punctuation: keep it on the line before.
        const bool closing = ch == "，" || ch == "。" || ch == "、" || ch == "！" || ch == "？" || ch == "；" ||
                             ch == "：" || ch == "）" || ch == "," || ch == "." || ch == "”";
        if (width + w > wrap_px && !lines.back().empty() && !closing) {
            lines.emplace_back();
            width = 0;
        }
        if (lines.back().empty() && ch == " ") continue;
        lines.back() += ch;
        width += w;
    }
    lines.erase(std::remove(lines.begin(), lines.end(), std::string()), lines.end());
    return lines;
}

void CaptionStream::push(const std::string& text, SimTime now) {
    for (std::string& l : wrap_text(text, style_.size, style_.wrap_px)) pending_.push_back(std::move(l));
    if (visible_.empty() || next_reveal_ < now) next_reveal_ = now;
}

void CaptionStream::clear() {
    pending_.clear();
    visible_.clear();
}

bool CaptionStream::tick(SimTime now) {
    bool changed = false;
    // Lines that have been up long enough go, oldest first.
    while (!visible_.empty() && now - visible_.front().shown >= style_.hold_ms) {
        visible_.pop_front();
        changed = true;
    }
    // The next line at a reading pace (~15 characters a second, 0.6-1.8 s a line).
    if (!pending_.empty() && now >= next_reveal_) {
        const std::string line = std::move(pending_.front());
        pending_.pop_front();
        const SimTime pace = std::clamp<SimTime>(static_cast<SimTime>(ui::text_width(line, 10)) * 7, 600, 1800);
        next_reveal_ = now + pace;
        visible_.push_back({line, now});
        while (visible_.size() > style_.max_lines) visible_.pop_front();  // scroll up
        changed = true;
    }
    // Fading lines redraw in steps.
    std::uint32_t step = 0;
    for (const Line& l : visible_) step = step * 7 + static_cast<std::uint32_t>(alpha(l, now) * 8);
    if (step != fade_step_) {
        fade_step_ = step;
        changed = true;
    }
    return changed;
}

float CaptionStream::alpha(const Line& l, SimTime now) const {
    const SimTime age = now > l.shown ? now - l.shown : 0;
    const SimTime fade_from = style_.hold_ms > style_.fade_ms ? style_.hold_ms - style_.fade_ms : 0;
    if (age <= fade_from) return 1.0f;
    return std::clamp(1.0f - static_cast<float>(age - fade_from) / static_cast<float>(style_.fade_ms), 0.0f, 1.0f);
}

HudCard caption_card(const CaptionStream& st, SimTime now, int bottom_y) {
    HudCard c;
    c.name = "caption";
    const CaptionStream::Style& s = st.style();
    const auto& lines = st.visible();
    if (lines.empty()) return c;
    const int lh = line_height(s.size);
    const int title_h = s.title.empty() ? 0 : 26;
    const int h = 20 + title_h + static_cast<int>(lines.size()) * lh;
    const int y = bottom_y - h;
    Widget bg = make(WidgetType::rect, 20, y, kHudWidth - 40, h, Rgb{16, 20, 28});
    bg.radius = 14;
    c.widgets.push_back(bg);
    c.widgets.push_back(make(WidgetType::rect, 20, y, 6, h, s.accent));
    if (!s.title.empty()) {
        Widget t = make(WidgetType::text, 40, y + 28, 0, 0, s.accent);
        t.set_text(s.title);
        t.size = 16;
        t.bold = true;
        c.widgets.push_back(t);
    }
    int by = y + 10 + title_h + s.size;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        // The newest line full bright, older ones a little dimmer, all fading at the end.
        const float age_dim = 1.0f - 0.12f * static_cast<float>(lines.size() - 1 - i);
        Widget t = make(WidgetType::text, 40, by, kHudWidth - 80, 0, faded(palette::text, age_dim * st.alpha(lines[i], now)));
        t.set_text(lines[i].text);
        t.size = static_cast<std::uint8_t>(s.size);
        c.widgets.push_back(t);
        by += lh;
    }
    return c;
}

void anchored_widgets(const CaptionStream& st, SimTime now, float ux, float uy, bool inside, std::vector<Widget>& out) {
    const CaptionStream::Style& s = st.style();
    const auto& lines = st.visible();
    if (lines.empty()) return;
    int text_w = 0;
    for (const auto& l : lines) text_w = std::max(text_w, ui::text_width(l.text, s.size));
    const int lh = line_height(s.size);
    const int w = std::min(kHudWidth - 16, text_w + 36);
    const int h = 16 + 22 + static_cast<int>(lines.size()) * lh;
    // The target, kept on screen (at the edge when it is out of view).
    const float tx = std::clamp(ux, 14.0f, kHudWidth - 14.0f), ty = std::clamp(uy, 14.0f, kHudHeight - 14.0f);
    // The label below the target in the top half, above it in the bottom half.
    const bool below = ty < kHudHeight / 2.0f;
    int bx = static_cast<int>(tx) - w / 2;
    int by = below ? static_cast<int>(ty) + 34 : static_cast<int>(ty) - 34 - h;
    bx = std::clamp(bx, 8, kHudWidth - 8 - w);
    by = std::clamp(by, 8, kHudHeight - 8 - h);
    // Leader line from the label to the target.
    Widget leader = make(WidgetType::line, 0, 0, 0, 0, s.accent);
    leader.stroke = 2;
    const int lx = std::clamp(static_cast<int>(tx), bx + 16, bx + w - 16);
    const int ly = below ? by : by + h;
    leader.push_point(static_cast<std::int16_t>(lx));
    leader.push_point(static_cast<std::int16_t>(ly));
    leader.push_point(static_cast<std::int16_t>(tx));
    leader.push_point(static_cast<std::int16_t>(ty));
    out.push_back(leader);
    if (inside) {
        Widget mark = make(WidgetType::ring, static_cast<int>(tx) - 10, static_cast<int>(ty) - 10, 20, 20, s.accent);
        mark.stroke = 3;
        mark.value = 100;
        out.push_back(mark);
    } else {
        // An arrow at the edge, pointing to where the text went.
        const float dx = ux - tx, dy = uy - ty, len = std::max(1.0f, std::hypot(dx, dy));
        const float nx = dx / len, ny = dy / len, px = -ny, py = nx;
        Widget head = make(WidgetType::line, 0, 0, 0, 0, s.accent);
        head.stroke = 4;
        head.push_point(static_cast<std::int16_t>(tx - nx * 12 + px * 10));
        head.push_point(static_cast<std::int16_t>(ty - ny * 12 + py * 10));
        head.push_point(static_cast<std::int16_t>(tx));
        head.push_point(static_cast<std::int16_t>(ty));
        head.push_point(static_cast<std::int16_t>(tx - nx * 12 - px * 10));
        head.push_point(static_cast<std::int16_t>(ty - ny * 12 - py * 10));
        out.push_back(head);
    }
    Widget bg = make(WidgetType::rect, bx, by, w, h, Rgb{16, 20, 28});
    bg.radius = 12;
    out.push_back(bg);
    Widget border = make(WidgetType::frame, bx, by, w, h, faded(s.accent, 0.7f));
    border.radius = 12;
    border.stroke = 2;
    out.push_back(border);
    Widget title = make(WidgetType::text, bx + 16, by + 26, 0, 0, s.accent);
    title.set_text(s.title);
    title.size = 15;
    title.bold = true;
    out.push_back(title);
    int y = by + 26 + 8 + s.size;
    for (const auto& l : lines) {
        Widget t = make(WidgetType::text, bx + 16, y, w - 32, 0, faded(palette::text, st.alpha(l, now)));
        t.set_text(l.text);
        t.size = static_cast<std::uint8_t>(s.size);
        out.push_back(t);
        y += lh;
    }
}

}  // namespace agent::glasses
