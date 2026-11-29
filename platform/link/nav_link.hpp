#pragma once

// Navigation data from the phone to the glasses (docs/hud-ui.md, "地图").
//
// The phone computes the route (iOS: MKDirections; Android: the maps SDK)
// and sends it once; afterwards only small position fixes follow. The
// glasses draw a vector route map (route line, position, heading-up) on the
// MCU, which also dead-reckons between fixes so the SoC can sleep.
//
//   phone -> glasses  {"type":"nav_route","dest":"星巴克","origin":[31.2367,121.4805],
//                      "steps":[["right",120,"河南中路"],...],
//                      "line":[0,0,0,1200,900,1200,...],      x, y pairs in decimeters
//                      "pois":[["星巴克",1320,3120],...]}       name, x, y (decimeters)
//                     {"type":"nav_fix","x":905,"y":1210,"heading":90,"speed":4.6}
//                                                          decimeters, degrees, km/h
//
// Coordinates are local: meters east (x) and north (y) of the route's origin,
// so the glasses never need latitude / longitude. Lines are simplified
// (Douglas-Peucker, 2 m) and capped at kMaxRoutePoints. Use one coordinate
// system per route: Chinese map data is often GCJ-02 while GPS is WGS-84.

#include <string>
#include <vector>

namespace agent::claude::json {
struct Value;
}

namespace agent::link {

constexpr std::size_t kMaxRoutePoints = 128;

struct NavPoint {
    double x = 0, y = 0;  // meters east / north of the origin
};

struct NavStepMsg {
    std::string turn;  // straight, left, right, slight_left, slight_right, u_turn, arrive
    int meters = 0;    // to walk before this turn
    std::string street;
};

struct NavPoi {
    std::string name;
    NavPoint at;
};

struct NavRouteMsg {
    std::string dest;
    double origin_lat = 0, origin_lon = 0;
    std::vector<NavStepMsg> steps;
    std::vector<NavPoint> line;
    std::vector<NavPoi> pois;
};

struct NavFixMsg {
    NavPoint at;
    float heading_deg = 0;  // clockwise from north
    float speed_kmh = 0;
};

// Latitude / longitude to local meters around an origin (equirectangular;
// fine for a walking or city route of a few kilometers).
NavPoint to_local(double lat, double lon, double origin_lat, double origin_lon);
// Douglas-Peucker with tolerance_m, then evenly thinned to at most max_points.
std::vector<NavPoint> simplify_line(const std::vector<NavPoint>& line, double tolerance_m,
                                    std::size_t max_points = kMaxRoutePoints);

std::string nav_route_frame(const NavRouteMsg& route);
std::string nav_fix_frame(const NavFixMsg& fix);
bool read_nav_route(const claude::json::Value& frame, NavRouteMsg& route);
bool read_nav_fix(const claude::json::Value& frame, NavFixMsg& fix);

}  // namespace agent::link
