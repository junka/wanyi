#pragma once

// A workout from the phone to the glasses (docs/hud-ui.md, "跑步").
//
// The phone runs the workout (iOS: HealthKit for heart rate from an Apple
// Watch, or CoreBluetooth to a chest strap or a watch broadcasting heart
// rate; Core Location for distance and pace) and sends a small frame every
// few seconds. The glasses' MCU draws the run screen and fills the time in
// between: the clock runs on, distance grows at the last pace, cadence comes
// from its own IMU.
//
//   phone -> glasses  {"type":"workout","state":"run","t":1834,"dist":4210,
//                      "pace":312,"avg":318,"hr":156,"hr_age":2,"max_hr":190,
//                      "view":"map"}
//
//   state   start | run | pause | end
//   t       seconds since the start (paused time not counted)
//   dist    meters
//   pace    current pace, seconds per km (0: not moving / unknown)
//   avg     average pace, seconds per km
//   hr      beats per minute (0: no heart rate source)
//   hr_age  seconds since that heart rate sample (a strap sends ~1 Hz; a
//           watch relays every few seconds)
//   max_hr  the wearer's maximum heart rate, for zones (set on the phone)
//   view    what runs behind the numbers: data (nothing) | nav | map
//   sport   run | ride (absent: run). A ride shows speed (km/h) instead of
//           pace; pace and avg stay seconds per km on the wire.

#include <cstdio>
#include <string>

namespace agent::claude::json {
struct Value;
}

namespace agent::link {

enum class WorkoutState : unsigned char { start, run, pause, end };
// Behind the run numbers while a route is being followed.
enum class RunBackdrop : unsigned char { data, nav, map };
enum class WorkoutSport : unsigned char { run, ride };

struct WorkoutMsg {
    WorkoutState state = WorkoutState::run;
    int seconds = 0;
    double meters = 0;
    int pace_s = 0;   // s/km
    int avg_pace_s = 0;
    int hr = 0;
    int hr_age_s = 0;
    int max_hr = 190;
    RunBackdrop view = RunBackdrop::map;
    WorkoutSport sport = WorkoutSport::run;
};

const char* workout_state_id(WorkoutState state);
const char* backdrop_id(RunBackdrop view);
const char* sport_id(WorkoutSport sport);
bool parse_backdrop(const std::string& id, RunBackdrop& view);

std::string workout_frame(const WorkoutMsg& msg);
bool read_workout(const claude::json::Value& frame, WorkoutMsg& msg);

// 5'12" for 312 s/km; --'--" when not moving. Pure formatting (no link state),
// so it lives here inline: the UI library uses it without linking workout_link's
// translation unit (which needs mini_json).
inline std::string pace_text(int seconds_per_km) {
    if (seconds_per_km <= 0 || seconds_per_km >= 60 * 30) return "--'--\"";
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%d'%02d\"", seconds_per_km / 60, seconds_per_km % 60);
    return buf;
}
// 11.5 for 312 s/km (km/h, one decimal); -- when not moving.
inline std::string speed_text(int seconds_per_km) {
    if (seconds_per_km <= 0 || seconds_per_km >= 60 * 30) return "--";
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%.1f", 3600.0 / seconds_per_km);
    return buf;
}

}  // namespace agent::link
