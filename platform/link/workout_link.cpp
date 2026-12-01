#include "workout_link.hpp"

#include "mini_json.hpp"

#include <cmath>
#include <cstdio>

namespace agent::link {
namespace {

namespace json = claude::json;

int num(const json::Value* v, int fallback = 0) {
    return v != nullptr && v->kind == json::Value::Kind::number ? static_cast<int>(std::lround(v->number)) : fallback;
}

}  // namespace

const char* workout_state_id(WorkoutState s) {
    switch (s) {
        case WorkoutState::start: return "start";
        case WorkoutState::run: return "run";
        case WorkoutState::pause: return "pause";
        case WorkoutState::end: return "end";
    }
    return "run";
}

const char* backdrop_id(RunBackdrop v) {
    switch (v) {
        case RunBackdrop::data: return "data";
        case RunBackdrop::nav: return "nav";
        case RunBackdrop::map: return "map";
    }
    return "map";
}

const char* sport_id(WorkoutSport s) { return s == WorkoutSport::ride ? "ride" : "run"; }

bool parse_backdrop(const std::string& id, RunBackdrop& v) {
    for (RunBackdrop b : {RunBackdrop::data, RunBackdrop::nav, RunBackdrop::map}) {
        if (id == backdrop_id(b)) {
            v = b;
            return true;
        }
    }
    return false;
}

std::string workout_frame(const WorkoutMsg& m) {
    char buf[288];
    std::snprintf(buf, sizeof(buf),
                  "{\"type\":\"workout\",\"state\":\"%s\",\"t\":%d,\"dist\":%ld,\"pace\":%d,\"avg\":%d,\"hr\":%d,"
                  "\"hr_age\":%d,\"max_hr\":%d,\"view\":\"%s\",\"sport\":\"%s\"}",
                  workout_state_id(m.state), m.seconds, std::lround(m.meters), m.pace_s, m.avg_pace_s, m.hr, m.hr_age_s,
                  m.max_hr, backdrop_id(m.view), sport_id(m.sport));
    return buf;
}

bool read_workout(const json::Value& v, WorkoutMsg& m) {
    if (v.kind != json::Value::Kind::object) return false;
    const json::Value* state = v.get("state");
    if (state == nullptr) return false;
    m = WorkoutMsg{};
    const std::string s = state->str();
    if (s == "start") m.state = WorkoutState::start;
    else if (s == "run") m.state = WorkoutState::run;
    else if (s == "pause") m.state = WorkoutState::pause;
    else if (s == "end") m.state = WorkoutState::end;
    else return false;
    m.seconds = num(v.get("t"));
    m.meters = num(v.get("dist"));
    m.pace_s = num(v.get("pace"));
    m.avg_pace_s = num(v.get("avg"));
    m.hr = num(v.get("hr"));
    m.hr_age_s = num(v.get("hr_age"));
    m.max_hr = num(v.get("max_hr"), 190);
    if (m.max_hr < 100 || m.max_hr > 230) m.max_hr = 190;
    if (const json::Value* view = v.get("view")) parse_backdrop(view->str(), m.view);
    if (const json::Value* sport = v.get("sport"); sport != nullptr && sport->str() == "ride") {
        m.sport = WorkoutSport::ride;
    }
    return m.seconds >= 0 && m.meters >= 0;
}

std::string pace_text(int s) {
    if (s <= 0 || s >= 60 * 30) return "--'--\"";
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%d'%02d\"", s / 60, s % 60);
    return buf;
}

std::string speed_text(int s) {
    if (s <= 0 || s >= 60 * 30) return "--";
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%.1f", 3600.0 / s);
    return buf;
}

}  // namespace agent::link
