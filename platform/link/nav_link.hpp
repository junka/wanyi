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
// Turn-by-turn guidance without a route line, when the route comes from
// another maps app on the phone (Android: its spoken prompts, transcribed):
//
//   phone -> glasses  {"type":"nav_guide","turn":"right","m":120,"street":"河南中路",
//                      "dest":"星巴克","left_m":1320,"left_s":540,"src":"amap","active":true}
//
// m, left_m and left_s are -1 when unknown; "active":false ends guidance.
// The glasses show the turn card (no map: there is no line to draw).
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
// Alternatives offered for one destination (the glasses show at most this many).
constexpr std::size_t kMaxRouteOptions = 3;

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
    int seconds = -1;  // the provider's estimate; -1 unknown
};

// A route length on the ground, from the line (meters). 0 for a route with no
// line. The provider's own distance is not trusted for this: the glasses and
// the phone must agree, so both walk the same line.
double route_length(const NavRouteMsg& route);
// Meters along the route of the point nearest to p (map matching a fix), and
// how far p is from the route (off_route_m; 0 when there is no line). This is
// how the phone turns a GPS fix into "gone N meters, M left" without asking
// the SDK, so its numbers and the glasses' dead reckoning start from the same
// distance.
double route_progress(const NavRouteMsg& route, NavPoint p, double* off_route_m = nullptr);

// One line for the alternatives list the glasses shows before a route is
// chosen: how long, how long it takes, and the roads it runs along.
struct NavRouteSummary {
    int meters = 0;
    int seconds = -1;   // -1 unknown
    std::string via;    // "河南中路 · 南京东路", from the early steps
};
NavRouteSummary route_summary(const NavRouteMsg& route, std::size_t via_steps = 2);

// The alternatives, sent when a route is planned but not yet chosen. The
// glasses show the list; the wearer picks one, and the phone answers with the
// full route (nav_route) and starts the session.
struct NavRoutesMsg {
    std::string dest;
    std::vector<NavRouteSummary> options;
};

// The glasses' answer to that list. index is which option (0-based; ignored
// when go is false). go false ends the whole navigation, chosen or not.
struct NavChooseMsg {
    std::string dest;
    int index = -1;
    bool go = true;  // false: cancel (the wearer dismissed the list or stopped)
};

struct NavGuideMsg {
    std::string turn = "straight";  // same vocabulary as NavStepMsg::turn
    int meters = -1;                // to the next turn, -1 unknown
    std::string street;             // after the turn
    std::string dest;
    int remain_meters = -1;
    int remain_seconds = -1;
    std::string source;  // the maps app, e.g. "amap"
    bool active = true;  // false ends guidance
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
std::string nav_guide_frame(const NavGuideMsg& guide);
// The alternatives list and the wearer's pick from it (route selection).
std::string nav_routes_frame(const NavRoutesMsg& routes);
std::string nav_choose_frame(const NavChooseMsg& choose);
bool read_nav_route(const claude::json::Value& frame, NavRouteMsg& route);
bool read_nav_fix(const claude::json::Value& frame, NavFixMsg& fix);
// False for a frame that is not an object; an unknown turn reads as straight.
bool read_nav_guide(const claude::json::Value& frame, NavGuideMsg& guide);
// False for a frame with no usable option list. A go with no valid index, or
// an index past the offered options, is refused.
bool read_nav_routes(const claude::json::Value& frame, NavRoutesMsg& routes);
bool read_nav_choose(const claude::json::Value& frame, NavChooseMsg& choose);

// Decodes one frame a phone sent (nav_routes / nav_route / nav_fix / nav_guide)
// into its message: type says which, the frame is parsed, and the matching
// out-parameter is filled. The one decoder both ends of the glasses use: the
// app dispatches a linked phone's frames through it, and the simulator's
// in-process phone_maps session delivers its frames through it too, so the two
// paths cannot drift. Returns false for a frame that is not one of those
// types, or one of that type that fails to decode (error says why on a parse
// failure). nav_choose is not here: the phone receives it (the wearer's pick),
// the glasses send it (read_nav_choose decodes it).
bool decode_nav_frame(const std::string& frame, std::string& type, NavRoutesMsg& routes,
                      NavRouteMsg& route, NavFixMsg& fix, NavGuideMsg& guide, std::string& error);

}  // namespace agent::link
