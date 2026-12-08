#include "hud_run.hpp"

#include "hud_layout.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace agent::glasses {
namespace {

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

Widget label(int x, int y, int w, const std::string& s, int size, Rgb c, bool bold = false, std::uint8_t align = 1) {
    Widget t = make(WidgetType::text, x, y, w, 0, c);
    t.set_text(s);
    t.size = static_cast<std::uint8_t>(size);
    t.bold = bold;
    t.align = align;
    return t;
}

Rgb scale(Rgb c, float f) {
    const auto s = [f](std::uint8_t v) { return static_cast<std::uint8_t>(std::lround(v * std::clamp(f, 0.0f, 1.0f))); };
    return Rgb{s(c.r), s(c.g), s(c.b)};
}

constexpr Rgb kBand{14, 17, 24};

}  // namespace

int hr_zone(int hr, int max_hr) {
    if (hr <= 0 || max_hr <= 0) return 0;
    const int pct = hr * 100 / max_hr;
    return pct < 60 ? 1 : pct < 70 ? 2 : pct < 80 ? 3 : pct < 90 ? 4 : 5;
}

Rgb zone_color(int zone) {
    switch (zone) {
        case 1: return palette::dim;
        case 2: return palette::accent;
        case 3: return palette::ok;
        case 4: return palette::warn;
        case 5: return palette::bad;
        default: return palette::dim;
    }
}

std::string clock_text(int s) {
    s = std::max(0, s);
    char buf[16];
    if (s >= 3600) std::snprintf(buf, sizeof(buf), "%d:%02d:%02d", s / 3600, s / 60 % 60, s % 60);
    else std::snprintf(buf, sizeof(buf), "%d:%02d", s / 60, s % 60);
    return buf;
}

void dim_widgets(std::vector<Widget>& ws, std::size_t first, float f) {
    for (std::size_t i = first; i < ws.size(); ++i) {
        ws[i].color = scale(ws[i].color, f);
        ws[i].aux_color = scale(ws[i].aux_color, f);
    }
}

HudCard run_card(const RunView& v, link::RunBackdrop backdrop, const NavView* nav, const MapView* map) {
    HudCard c;
    c.name = "run";
    auto& out = c.widgets;
    const bool route = nav != nullptr;
    // Behind: the whole route map, dimmed to a faint backdrop.
    if (route && backdrop == link::RunBackdrop::map && map != nullptr && map->route != nullptr) {
        map_widgets(*map, 0, 0, kHudWidth, 262, out);
        dim_widgets(out, 0, kRunMapDim);
    }
    // The next turn, top right (both route backdrops): small, bright, glanceable.
    if (route && backdrop != link::RunBackdrop::data) {
        const bool big = backdrop == link::RunBackdrop::nav;
        const int w = big ? 220 : 210, h = big ? 150 : 74, x = kHudWidth - 16 - w, y = 12;
        Widget bg = make(WidgetType::rect, x, y, w, h, kBand);
        bg.radius = 14;
        out.push_back(bg);
        char dist[32];
        if (nav->step_meters >= 1000) std::snprintf(dist, sizeof(dist), "%.1f km", nav->step_meters / 1000.0);
        else if (nav->step_meters >= 0) std::snprintf(dist, sizeof(dist), "%d m", nav->step_meters);
        else std::snprintf(dist, sizeof(dist), "--");
        const int a = big ? 76 : 52;
        Widget arrow = make(WidgetType::arrow, x + 12, y + (big ? 14 : 11), a, a, palette::nav);
        arrow.value = static_cast<std::uint8_t>(nav->turn);
        out.push_back(arrow);
        out.push_back(label(x + 20 + a, y + (big ? 56 : 46), w - 28 - a, dist, big ? 36 : 28, palette::text, true, 0));
        if (big) {
            out.push_back(label(x + 20 + a, y + 84, w - 28 - a, turn_zh(nav->turn), 18, palette::nav, true, 0));
            Widget street = label(x + 14, y + 128, w - 28, nav->street, 18, palette::nav, false, 0);
            out.push_back(street);
        }
    }
    // The band: pace | heart rate | distance, then zones, time, cadence.
    const int top = 266, bottom = 392;
    Widget band = make(WidgetType::rect, 20, top, kHudWidth - 40, bottom - top, kBand);
    band.radius = 16;
    out.push_back(band);
    const float bright = v.paused ? 0.55f : 1.0f;
    const int col = (kHudWidth - 40) / 3;
    const bool ride = v.sport == link::WorkoutSport::ride;
    out.push_back(label(20, top + 56, col, ride ? link::speed_text(v.pace_s) : link::pace_text(v.pace_s), 44,
                        scale(palette::text, bright), true));
    out.push_back(label(20, top + 82, col, ride ? "速度 km/h" : "配速 /km", 16, palette::dim));
    const int zone = v.hr_stale ? 0 : hr_zone(v.hr, v.max_hr);
    const Rgb hc = v.hr <= 0 || v.hr_stale ? palette::dim : scale(zone_color(zone), bright);
    const std::string hr = v.hr <= 0 || v.hr_stale ? "--" : std::to_string(v.hr);
    const int hr_w = ui::text_width(hr, 44);
    Widget heart = make(WidgetType::icon, 20 + col + col / 2 - hr_w / 2 - 34, top + 24, 28, 28, hc);
    heart.value = static_cast<std::uint8_t>(Icon::heart);
    out.push_back(heart);
    out.push_back(label(20 + col + 8, top + 56, col, hr, 44, hc, true));
    std::string hr_caption = "心率";
    if (v.hr <= 0) hr_caption = "无心率设备";
    else if (v.hr_stale) hr_caption = "心率信号断开";
    else hr_caption += " · Z" + std::to_string(zone);
    out.push_back(label(20 + col, top + 82, col, hr_caption, 16, v.hr_stale ? palette::warn : palette::dim));
    char km[16];
    std::snprintf(km, sizeof(km), "%.2f", v.meters / 1000.0);
    out.push_back(label(20 + 2 * col, top + 56, col, km, 44, scale(palette::text, bright), true));
    out.push_back(label(20 + 2 * col, top + 82, col, "公里", 16, palette::dim));
    // Zone bar: five segments, the current one lit.
    for (int z = 1; z <= 5; ++z) {
        Widget seg = make(WidgetType::rect, 44 + (z - 1) * 34, top + 102, 30, 8,
                          z == zone ? zone_color(z) : scale(zone_color(z), 0.28f));
        seg.radius = 3;
        out.push_back(seg);
    }
    std::string foot = clock_text(v.seconds);
    if (v.cadence > 0) foot += "  ·  步频 " + std::to_string(v.cadence);
    if (v.avg_pace_s > 0) {
        foot += ride ? "  ·  均速 " + link::speed_text(v.avg_pace_s) + " km/h" : "  ·  均配 " + link::pace_text(v.avg_pace_s);
    }
    out.push_back(label(230, top + 112, kHudWidth - 40 - 230, foot, 18, palette::text, false, 2));
    if (v.paused) {
        Widget chip = make(WidgetType::rect, kHudWidth / 2 - 50, top - 40, 100, 32, palette::warn);
        chip.radius = 16;
        out.push_back(chip);
        out.push_back(label(kHudWidth / 2 - 50, top - 17, 100, "已暂停", 18, Rgb{0, 0, 0}, true));
    }
    return c;
}

}  // namespace agent::glasses
