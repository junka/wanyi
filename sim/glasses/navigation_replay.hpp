#pragma once

// The phone's navigation messages replayed from a recorded session
// (session_bundle.hpp): the route once, then position fixes, exactly what the
// real phone sends over the link (nav_link.hpp). The simulator feeds these
// into the same path a connected phone uses, so the MCU's map and turn card
// come from the session's data; there is no built-in route.
//
// navigation.jsonl, `t` in seconds. Two kinds of line:
//
//   a route (sent once per journey; `line` is x,y pairs in meters east/north,
//   `steps` are ["turn", meters, street] and `pois` are [name, x, y]):
//   {"t":0,"type":"route","dest":"星巴克",
//    "steps":[["straight",0,"南京东路"],["right",120,"河南中路"],["arrive",60,"星巴克"]],
//    "line":[0,0,2,60,0,120,45,122,90,120],
//    "pois":[["星巴克",90,120],["地铁 2 号线",-30,100]]}
//
//   a position fix (the phone's GPS; the MCU dead-reckons between them):
//   {"t":5,"type":"fix","x":12,"y":30,"heading":80,"speed_kmh":4.5}
//
//   turn-by-turn without a route line (another maps app's spoken prompts):
//   {"t":40,"type":"guide","turn":"right","meters":120,"street":"河南中路",
//    "remain_meters":1320,"remain_seconds":540,"dest":"星巴克","active":true}
//
// The route may also come as lat/lon: "origin":[31.2367,121.4805] and
// "line_latlon":[[31.23,121.47],...], converted with to_local().

#include "nav_link.hpp"
#include "sim_types.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace agent::glasses {

struct NavEvent {
    enum class Kind : std::uint8_t { route, fix, guide } kind = Kind::route;
    SimTime t = 0;
    link::NavRouteMsg route;
    link::NavFixMsg fix;
    link::NavGuideMsg guide;
    // A route normally only offers the phone's data to the app; "start":true
    // makes it start guidance at its time (a route the phone pushes itself).
    bool start = false;
};

class NavigationReplay {
public:
    bool parse_jsonl(const std::string& text, std::string& error);
    bool load_jsonl(const std::string& path, std::string& error);
    const std::vector<NavEvent>& events() const { return events_; }
    // The routes the session holds (each is what the phone's maps app has for
    // that destination), in time order: an app asks for one when the user
    // starts navigating. Fixes and guides still arrive by time from events().
    const std::vector<link::NavRouteMsg>& routes() const { return routes_; }
    // Events with t in [from, until), appended in time order.
    void collect(SimTime from, SimTime until, std::vector<NavEvent>& out) const;

private:
    std::vector<NavEvent> events_;  // sorted by t
    std::vector<link::NavRouteMsg> routes_;
};

}  // namespace agent::glasses
