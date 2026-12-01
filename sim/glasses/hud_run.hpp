#pragma once

// The run screen (docs/hud-ui.md, "跑步"): pace, heart rate with its zone,
// distance, time and cadence in a band at the bottom, so the road ahead
// stays clear. While following a route the wearer picks what runs behind
// the numbers: nothing, the next turn, or the route map dimmed to a faint
// backdrop (on an additive display black is transparent, so a dimmer map is
// a more see-through one).

#include "hud_map.hpp"
#include "hud_ui.hpp"
#include "workout_link.hpp"

namespace agent::glasses {

struct RunView {
    bool paused = false;
    int seconds = 0;
    double meters = 0;
    int pace_s = 0;      // s/km, 0 unknown
    int avg_pace_s = 0;
    int hr = 0;          // 0: no source
    bool hr_stale = false;  // the last sample is old (strap off, watch out of range)
    int max_hr = 190;
    int cadence = 0;     // steps a minute (the MCU's IMU)
    link::WorkoutSport sport = link::WorkoutSport::run;  // a ride shows km/h, not pace
};

// Zones by share of the maximum: Z1 < 60 %, Z2 < 70 %, Z3 < 80 %, Z4 < 90 %, Z5 above.
int hr_zone(int hr, int max_hr);
Rgb zone_color(int zone);
// 28:14, or 1:02:05 past an hour.
std::string clock_text(int seconds);

// How bright the map backdrop is drawn (0..1).
constexpr float kRunMapDim = 0.38f;

// nav and map are given when a route is being followed (map for the map backdrop).
HudCard run_card(const RunView& view, link::RunBackdrop backdrop, const NavView* nav, const MapView* map);

// Scales every widget's colors from index first on toward black.
void dim_widgets(std::vector<Widget>& widgets, std::size_t first, float factor);

}  // namespace agent::glasses
