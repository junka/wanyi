#pragma once

// The vector route map (docs/hud-ui.md, "地图"): the route line on black,
// heading-up around the wearer's position, drawn with the display's
// primitives (lines, circles, icons, text) clipped to a viewport — thin
// bright lines that read well on a waveguide and cost little to draw or
// to send (the route comes once from the phone, nav_link.hpp).
//
//   remaining route   bright, thick         traveled part   dim, thin
//   position          upright arrow (heading-up)
//   destination       pin;  points of interest  dots with names
//   scale bar         bottom left;  north     a small N on the edge

#include "hud_ui.hpp"
#include "nav_link.hpp"

#include <vector>

namespace agent::glasses {

// Where walked meters along the route put the wearer, and the heading there.
MapPoint route_position(const NavRoute& route, double walked_m, float* heading_deg = nullptr);
// The route length on the ground.
double route_length(const NavRoute& route);
// Meters along the route of the point on it nearest to p (map matching of a
// position fix), and how far p is from the route.
double route_progress(const NavRoute& route, const MapPoint& p, double* off_route_m = nullptr);

struct MapView {
    const NavRoute* route = nullptr;
    double walked_m = 0;      // progress along the line
    MapPoint pos;             // the wearer (usually route_position(walked_m))
    float heading_deg = 0;    // up on screen
    double meters_per_px = 0.6;
};
// Meters per pixel for a speed: walking ~0.6 (about 180 m across 300 px),
// faster zooms out.
double map_scale_for(float speed_kmh);

// Appends the map's primitives for the viewport (x, y, w, h).
void map_widgets(const MapView& view, int x, int y, int w, int h, std::vector<Widget>& out);

// Navigation with the map: the map on the left, the next turn on the right.
HudCard nav_map_card(const NavView& nav, const MapView& map);

// From the link message (local coordinates) to the display's route.
NavRoute route_from_msg(const link::NavRouteMsg& msg);
link::NavRouteMsg route_to_msg(const NavRoute& route);

}  // namespace agent::glasses
