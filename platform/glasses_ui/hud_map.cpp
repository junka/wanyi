#include "hud_map.hpp"

#include "hud_layout.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace agent::glasses {
namespace {

constexpr double kDeg = 3.14159265358979323846 / 180.0;
constexpr Rgb kTraveled{40, 70, 90};
constexpr Rgb kFrame{38, 42, 51};

double seg_len(const MapPoint& a, const MapPoint& b) { return std::hypot(b.x - a.x, b.y - a.y); }

// Liang-Barsky: clip a segment to the rectangle; false when it misses.
bool clip(double& x0, double& y0, double& x1, double& y1, double xmin, double ymin, double xmax, double ymax) {
    double t0 = 0, t1 = 1;
    const double dx = x1 - x0, dy = y1 - y0;
    const double p[4] = {-dx, dx, -dy, dy};
    const double q[4] = {x0 - xmin, xmax - x0, y0 - ymin, ymax - y0};
    for (int i = 0; i < 4; ++i) {
        if (p[i] == 0) {
            if (q[i] < 0) return false;
        } else {
            const double t = q[i] / p[i];
            if (p[i] < 0) t0 = std::max(t0, t);
            else t1 = std::min(t1, t);
            if (t0 > t1) return false;
        }
    }
    x1 = x0 + t1 * dx, y1 = y0 + t1 * dy;
    x0 = x0 + t0 * dx, y0 = y0 + t0 * dy;
    return true;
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

// World meters -> screen pixels, heading-up around the wearer.
struct Projector {
    double px, py, cos_h, sin_h, mpp, cx, cy;
    void operator()(const MapPoint& m, double& sx, double& sy) const {
        const double dx = m.x - px, dy = m.y - py;
        const double u = dx * cos_h - dy * sin_h;  // to the right of the heading
        const double v = dx * sin_h + dy * cos_h;  // ahead
        sx = cx + u / mpp;
        sy = cy - v / mpp;
    }
};

// One polyline (world points) as clipped line primitives.
void add_path(const std::vector<MapPoint>& pts, const Projector& proj, int x, int y, int w, int h, Rgb c, int stroke,
              std::vector<Widget>& out) {
    for (std::size_t i = 0; i + 1 < pts.size(); ++i) {
        double x0, y0, x1, y1;
        proj(pts[i], x0, y0);
        proj(pts[i + 1], x1, y1);
        const double m = stroke / 2.0 + 1;  // keep round caps inside the frame
        if (!clip(x0, y0, x1, y1, x + m, y + m, x + w - m, y + h - m)) continue;
        Widget l = make(WidgetType::line, 0, 0, 0, 0, c);
        l.stroke = static_cast<std::uint8_t>(stroke);
        l.push_point(static_cast<std::int16_t>(std::lround(x0)));
        l.push_point(static_cast<std::int16_t>(std::lround(y0)));
        l.push_point(static_cast<std::int16_t>(std::lround(x1)));
        l.push_point(static_cast<std::int16_t>(std::lround(y1)));
        out.push_back(std::move(l));
    }
}

int nice_scale(double meters) {
    static const int kSteps[] = {10, 20, 50, 100, 200, 500, 1000, 2000, 5000};
    for (int s : kSteps) {
        if (s >= meters) return s;
    }
    return 10000;
}

}  // namespace

double route_length(const NavRoute& r) {
    double len = 0;
    for (std::size_t i = 0; i + 1 < r.line.size(); ++i) len += seg_len(r.line[i], r.line[i + 1]);
    return len;
}

double route_progress(const NavRoute& r, const MapPoint& p, double* off) {
    double best = 1e18, along = 0, best_along = 0;
    for (std::size_t i = 0; i + 1 < r.line.size(); ++i) {
        const MapPoint& a = r.line[i];
        const MapPoint& b = r.line[i + 1];
        const double len = seg_len(a, b);
        double t = len > 0 ? ((p.x - a.x) * (b.x - a.x) + (p.y - a.y) * (b.y - a.y)) / (len * len) : 0;
        t = std::clamp(t, 0.0, 1.0);
        const double d = std::hypot(a.x + t * (b.x - a.x) - p.x, a.y + t * (b.y - a.y) - p.y);
        if (d < best) best = d, best_along = along + t * len;
        along += len;
    }
    if (off != nullptr) *off = best < 1e17 ? best : 0;
    return best_along;
}

MapPoint route_position(const NavRoute& r, double walked, float* heading) {
    if (r.line.empty()) return {};
    if (r.line.size() == 1) return r.line.front();
    double left = std::max(0.0, walked);
    for (std::size_t i = 0; i + 1 < r.line.size(); ++i) {
        const MapPoint& a = r.line[i];
        const MapPoint& b = r.line[i + 1];
        const double len = seg_len(a, b);
        if (left <= len || i + 2 == r.line.size()) {
            const double t = len > 0 ? std::min(1.0, left / len) : 0;
            if (heading != nullptr) {
                double deg = std::atan2(b.x - a.x, b.y - a.y) / kDeg;  // clockwise from north
                if (deg < 0) deg += 360;
                *heading = static_cast<float>(deg);
            }
            return {a.x + t * (b.x - a.x), a.y + t * (b.y - a.y)};
        }
        left -= len;
    }
    return r.line.back();
}

double map_scale_for(float speed_kmh) { return std::clamp(0.45 + std::max(0.0f, speed_kmh) * 0.06, 0.45, 4.0); }

void map_widgets(const MapView& v, int x, int y, int w, int h, std::vector<Widget>& out) {
    Widget frame = make(WidgetType::frame, x, y, w, h, kFrame);
    frame.radius = 14;
    frame.stroke = 2;
    out.push_back(frame);
    if (v.route == nullptr || v.route->line.size() < 2) return;
    const NavRoute& r = *v.route;
    // The wearer sits low in the view: more of the way ahead is visible.
    const Projector proj{v.pos.x, v.pos.y, std::cos(v.heading_deg * kDeg), std::sin(v.heading_deg * kDeg),
                         v.meters_per_px, x + w / 2.0, y + h * 0.7};
    // Split the line at the wearer: traveled (dim) and remaining (bright).
    std::vector<MapPoint> done, ahead;
    double left = std::max(0.0, v.walked_m);
    std::size_t i = 0;
    done.push_back(r.line.front());
    for (; i + 1 < r.line.size(); ++i) {
        const double len = seg_len(r.line[i], r.line[i + 1]);
        if (left <= len) break;
        left -= len;
        done.push_back(r.line[i + 1]);
    }
    done.push_back(v.pos);
    ahead.push_back(v.pos);
    for (std::size_t k = i + 1; k < r.line.size(); ++k) ahead.push_back(r.line[k]);
    // Points of interest under the route (not in the scale-bar or north corners).
    const auto visible = [&](double sx, double sy) {
        if (sx < x + 12 || sx > x + w - 12 || sy < y + 12 || sy > y + h - 34) return false;
        return !(sx > x + w - 64 && sy < y + 64);
    };
    for (std::size_t k = 0; k < r.pois.size(); ++k) {
        if (r.pois[k].first == r.dest) continue;
        double sx, sy;
        proj(r.pois[k].second, sx, sy);
        if (!visible(sx, sy)) continue;
        out.push_back(make(WidgetType::circle, static_cast<int>(sx) - 4, static_cast<int>(sy) - 4, 9, 9, palette::warn));
        Widget t = make(WidgetType::text, static_cast<int>(sx) + 8, static_cast<int>(sy) + 6,
                        std::max(0, x + w - 8 - (static_cast<int>(sx) + 8)), 0, palette::dim);
        t.set_text(r.pois[k].first);
        t.size = 14;
        out.push_back(t);
    }
    add_path(done, proj, x, y, w, h, kTraveled, 4, out);
    add_path(ahead, proj, x, y, w, h, palette::nav, 7, out);
    // The destination pin on top.
    for (const auto& poi : r.pois) {
        if (poi.first != r.dest) continue;
        double sx, sy;
        proj(poi.second, sx, sy);
        if (!visible(sx, sy)) break;
        Widget pin = make(WidgetType::icon, static_cast<int>(sx) - 14, static_cast<int>(sy) - 26, 28, 28, palette::bad);
        pin.value = static_cast<std::uint8_t>(Icon::location);
        out.push_back(pin);
        break;
    }
    // The wearer: an upright arrow (heading-up).
    Widget me = make(WidgetType::icon, x + w / 2 - 15, static_cast<int>(y + h * 0.7) - 15, 30, 30, palette::text);
    me.value = static_cast<std::uint8_t>(Icon::navigation);
    out.push_back(me);
    // Scale bar, bottom left.
    const int meters = nice_scale(v.meters_per_px * 70);
    const int px = static_cast<int>(meters / v.meters_per_px);
    Widget bar = make(WidgetType::line, 0, 0, 0, 0, palette::dim);
    bar.stroke = 2;
    const int bx = x + 14, by = y + h - 14;
    bar.push_point(static_cast<std::int16_t>(bx));
    bar.push_point(static_cast<std::int16_t>(by - 5));
    bar.push_point(static_cast<std::int16_t>(bx));
    bar.push_point(static_cast<std::int16_t>(by));
    bar.push_point(static_cast<std::int16_t>(bx + px));
    bar.push_point(static_cast<std::int16_t>(by));
    bar.push_point(static_cast<std::int16_t>(bx + px));
    bar.push_point(static_cast<std::int16_t>(by - 5));
    out.push_back(bar);
    Widget label = make(WidgetType::text, bx + px + 6, by + 2, 0, 0, palette::dim);
    label.set_text(meters >= 1000 ? std::to_string(meters / 1000) + " km" : std::to_string(meters) + " m");
    label.size = 14;
    out.push_back(label);
    // North: a small N where north points, near the top-right corner.
    const double nx = -std::sin(v.heading_deg * kDeg), ny = std::cos(v.heading_deg * kDeg);
    const int ncx = x + w - 26, ncy = y + 26;
    Widget n_ring = make(WidgetType::ring, ncx - 16, ncy - 16, 32, 32, kFrame);
    n_ring.stroke = 2;
    n_ring.value = 100;
    out.push_back(n_ring);
    Widget needle = make(WidgetType::line, 0, 0, 0, 0, palette::bad);
    needle.stroke = 3;
    needle.push_point(static_cast<std::int16_t>(ncx));
    needle.push_point(static_cast<std::int16_t>(ncy));
    needle.push_point(static_cast<std::int16_t>(ncx + nx * 11));
    needle.push_point(static_cast<std::int16_t>(ncy - ny * 11));
    out.push_back(needle);
    Widget n = make(WidgetType::text, ncx - 20, ncy + 30, 40, 0, palette::dim);
    n.set_text("N");
    n.size = 12;
    n.align = 1;
    n.bold = true;
    out.push_back(n);
}

HudCard nav_map_card(const NavView& v, const MapView& m) {
    using namespace ui;
    HudCard c;
    c.name = "nav";
    map_widgets(m, 20, 16, 330, 316, c.widgets);
    char dist[32];
    if (v.step_meters >= 1000) std::snprintf(dist, sizeof(dist), "%.1f km", v.step_meters / 1000.0);
    else std::snprintf(dist, sizeof(dist), "%d m", std::max(0, v.step_meters));
    layout(column({arrow(v.turn, 96, palette::nav), text(dist, 52, palette::text, true),
                   text(std::string(turn_zh(v.turn)), 24, palette::nav, true),
                   text(v.street, 24, palette::nav, false, 2), spacer(),
                   text(v.dest, 20, palette::dim)},
                  6, Align::start),
           370, 20, kHudWidth - 390, 312, c.widgets);
    const int done = v.total_meters > 0 ? 100 - std::clamp(v.left_meters * 100 / v.total_meters, 0, 100) : 0;
    char left[64];
    std::snprintf(left, sizeof(left), "剩余 %d m · 约 %d 分钟", std::max(0, v.left_meters), std::max(1, v.minutes));
    layout(column({progress(done, 8, palette::nav), text(left, 20, palette::text)}, 10), 20, 344, kHudWidth - 40, 48,
           c.widgets);
    return c;
}

NavRoute route_from_msg(const link::NavRouteMsg& m) {
    NavRoute r;
    r.dest = m.dest;
    for (const link::NavStepMsg& s : m.steps) {
        Turn t = Turn::straight;
        parse_turn(s.turn, t);
        r.steps.push_back({t, s.meters, s.street});
    }
    for (const link::NavPoint& p : m.line) r.line.push_back({p.x, p.y});
    for (const link::NavPoi& p : m.pois) r.pois.push_back({p.name, {p.at.x, p.at.y}});
    return r;
}

link::NavRouteMsg route_to_msg(const NavRoute& r) {
    link::NavRouteMsg m;
    m.dest = r.dest;
    for (const NavStep& s : r.steps) m.steps.push_back({turn_id(s.turn), s.meters, s.street});
    for (const MapPoint& p : r.line) m.line.push_back({p.x, p.y});
    for (const auto& p : r.pois) m.pois.push_back({p.first, {p.second.x, p.second.y}});
    return m;
}

}  // namespace agent::glasses
