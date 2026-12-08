#include "mock_map.hpp"

#include <algorithm>
#include <cmath>

namespace agent::link {
namespace {

constexpr double kPi = 3.14159265358979323846;
// Meters per degree, as nav_link.cpp's to_local() uses, so the mock's geometry
// and the link's agree.
constexpr double kLatM = 110540.0;
double lon_m(double lat) { return 111320.0 * std::cos(lat * kPi / 180.0); }

// The mock's route, as lat/lon in the provider's own datum: 200 m north, then
// 300 m along the street, then 150 m more -- a grid with two turns and a final
// leg, the shape a city walk has. The line carries extra vertices so the
// renderer has a bend to draw.
std::vector<std::pair<double, double>> grid_line(double lat, double lon) {
    const double dlat = 1.0 / kLatM;   // 1 m north
    const double dlon = 1.0 / lon_m(lat);
    return {
        {lat, lon},
        {lat + 120 * dlat, lon},
        {lat + 120 * dlat, lon + 40 * dlon},   // a small jog, kept by the line
        {lat + 200 * dlat, lon + 40 * dlon},
        {lat + 200 * dlat, lon + 340 * dlon},
        {lat + 250 * dlat, lon + 480 * dlon},
    };
}

double seg_len(const NavPoint& a, const NavPoint& b) { return std::hypot(b.x - a.x, b.y - a.y); }

}  // namespace

MockMapProvider::MockMapProvider(MapProvider kind, bool available)
    : kind_(kind), desc_(kind == MapProvider::amap ? "高德（模拟）" : "Google Maps（模拟）"),
      available_(available) {}

const char* MockMapProvider::description() const noexcept { return desc_; }

bool MockMapProvider::submit(const MapRouteRequest& request, RequestId& id) noexcept {
    if (!available_) return false;
    last_ = request;
    id = ++next_id_;
    active_ = true;
    remaining_ = latency_;
    return true;
}

PollStatus MockMapProvider::poll(RequestId id, MapRouteResult& result) noexcept {
    result = MapRouteResult{};
    if (!active_ || id != next_id_) {
        result.error = "没有这个路线请求";
        return PollStatus::failed;
    }
    if (remaining_ > 0) {
        --remaining_;
        ++waits_;
        return PollStatus::pending;
    }
    active_ = false;
    result.provider = kind_;
    result.gcj02 = kind_ == MapProvider::amap;
    // The origin: the request's, or a fixed stand-in when it carried none
    // (the adapter geocodes; here the destination is on the mock's grid).
    const double o_lat = last_.has_origin ? last_.origin_lat : 31.2367;
    const double o_lon = last_.has_origin ? last_.origin_lon : 121.4805;
    // A real provider returns its route in its own datum; the caller passes
    // WGS-84 coordinates in, so a GCJ-02 provider would hand back GCJ-02. The
    // request origin is the phone's WGS-84 GPS fix and the route starts there,
    // so convert both the origin and the line -- exactly what an AMap adapter
    // does. (map_service.hpp: the datum must be kept consistent per route.)
    const auto to_datum = [this](double lat, double lon, double& out_lat, double& out_lon) {
        if (kind_ == MapProvider::amap) wgs84_to_gcj02(lat, lon, out_lat, out_lon);
        else { out_lat = lat; out_lon = lon; }
    };
    double r_lat = 0, r_lon = 0;
    to_datum(o_lat, o_lon, r_lat, r_lon);
    const std::size_t count = std::max<std::size_t>(1, std::min(alternatives_, kMaxRouteOptions));
    for (std::size_t i = 0; i < count; ++i) {
        // A later alternative is a detour: the same start, a longer east leg,
        // so a summary and a length tell them apart.
        std::vector<std::pair<double, double>> wgs = grid_line(o_lat, o_lon);
        if (i > 0) {
            const double extra = 30.0 * static_cast<double>(i);
            for (std::size_t k = 4; k < wgs.size(); ++k) wgs[k].second += extra / lon_m(o_lat);
        }
        std::vector<std::pair<double, double>> line;
        line.reserve(wgs.size());
        for (const auto& p : wgs) {
            double la = 0, lo = 0;
            to_datum(p.first, p.second, la, lo);
            line.emplace_back(la, lo);
        }
        const std::vector<NavStepMsg> steps = {
            {"straight", 0, "起点街"},
            {"right", 200, i == 0 ? "河南中路" : "中山东一路"},
            {"left", 300, i == 0 ? "福州路" : "南京东路"},
        };
        const std::vector<std::pair<std::string, std::pair<double, double>>> pois = {
            {last_.destination, wgs.back()},
        };
        NavRouteMsg r = build_route_msg(last_.destination, r_lat, r_lon, line, steps, pois);
        // The provider's own time estimate, from a walking pace with a little
        // slack, so a summary has a real number.
        r.seconds = static_cast<int>(std::lround(route_length(r) / 1.2));
        result.routes.push_back(std::move(r));
    }
    return PollStatus::ready;
}

void MockMapProvider::cancel(RequestId id) noexcept {
    if (active_ && id == next_id_) active_ = false;
    ++cancels_;
}

// --- RouteWalker -----------------------------------------------------------

void RouteWalker::set_route(const NavRouteMsg& route, bool gcj02) {
    route_ = route;
    gcj02_ = gcj02;
    has_ = route_.line.size() >= 2;
    along_m_ = 0;
    side_m_ = 0;
    seat();
}

bool RouteWalker::finished() const { return has_ && route_length(route_) - along_m_ <= 0.5; }

void RouteWalker::advance(float speed_kmh, std::uint64_t dt_ms) {
    if (!has_ || !(speed_kmh > 0)) return;
    speed_kmh_ = speed_kmh;
    const double total = route_length(route_);
    along_m_ = std::min(total, along_m_ + static_cast<double>(speed_kmh) / 3.6 *
                                          static_cast<double>(dt_ms) / 1000.0);
    seat();
}

void RouteWalker::seek(double along_m) {
    along_m_ = std::max(0.0, std::min(route_length(route_), along_m));
    seat();
}

// Recomputes the reported WGS-84 position from along_m_ / side_m_: walk the
// line to that distance, offset sideways, then map local metres back to the
// phone's datum (WGS-84). The route may be in GCJ-02, so the point is built in
// the route's datum and shifted back -- the session shifts it forward again.
void RouteWalker::seat() {
    if (!has_) return;  // stay at home until a route is set
    double left = along_m_;
    double px = route_.line.front().x, py = route_.line.front().y;
    double hx = 0, hy = 0;
    for (std::size_t i = 0; i + 1 < route_.line.size(); ++i) {
        const NavPoint& a = route_.line[i];
        const NavPoint& b = route_.line[i + 1];
        const double len = seg_len(a, b);
        hx = b.x - a.x;
        hy = b.y - a.y;
        if (left <= len || i + 2 == route_.line.size()) {
            const double t = len > 0 ? std::min(1.0, left / len) : 0;
            px = a.x + t * (b.x - a.x);
            py = a.y + t * (b.y - a.y);
            break;
        }
        left -= len;
    }
    // Perpendicular to the heading, to the right, is the side offset.
    const double hlen = std::hypot(hx, hy);
    const double nx = hlen > 0 ? hy / hlen : 0;
    const double ny = hlen > 0 ? -hx / hlen : 0;
    const double x = px + nx * side_m_;
    const double y = py + ny * side_m_;
    // Local metres back to a lat/lon in the route's datum, then to WGS-84.
    const double rlat = route_.origin_lat + y / kLatM;
    const double rlon = route_.origin_lon + x / lon_m(route_.origin_lat);
    if (gcj02_) gcj02_to_wgs84(rlat, rlon, lat_, lon_);
    else lat_ = rlat, lon_ = rlon;
}

PhoneMapsTool::PhoneFix RouteWalker::fix() const {
    PhoneMapsTool::PhoneFix out;
    out.has_position = true;  // the phone has GPS with or without a route
    out.lat = lat_;
    out.lon = lon_;
    // Heading along the route (the last segment walked), 0 before one / at home.
    double deg = 0;
    if (has_) {
        double left = along_m_;
        for (std::size_t i = 0; i + 1 < route_.line.size(); ++i) {
            const NavPoint& a = route_.line[i];
            const NavPoint& b = route_.line[i + 1];
            const double len = seg_len(a, b);
            if (left <= len || i + 2 == route_.line.size()) {
                deg = std::atan2(b.x - a.x, b.y - a.y) / kPi * 180.0;
                if (deg < 0) deg += 360;
                break;
            }
            left -= len;
        }
    }
    out.heading_deg = static_cast<float>(deg);
    out.speed_kmh = speed_kmh_;
    return out;
}

}  // namespace agent::link
