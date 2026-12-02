#pragma once

// The phone's location replay: where the wearer is, one fix per line, from a
// recorded session (session_bundle.hpp). It feeds the same IPhoneSensors the
// real phone implements (docs/phone-context.md), so the glasses' prompts see
// a real place, GPS speed and course without a GPS.
//
// location.jsonl, `t` in seconds:
//
//   {"t":0,"lat":31.2367,"lon":121.4805,"accuracy_m":15,
//    "place":"南京东路步行街","category":"商业街","locality":"上海市黄浦区",
//    "country":"中国","activity":"walking","activity_confidence":80,
//    "speed_kmh":4,"course_deg":90,"pressure_kpa":101.2,"altitude_change_m":0,
//    "local_time":"周五 18:40","battery":76}
//
// Each line changes only the fields it names, from its `t` on (a "timeline"
// in phone_sim.hpp); the last line at or before now wins. `lat`/`lon` must
// come together.
//
// A GPX track is the surveyor's format and also accepted: <trkpt lat lon>
// with <time>, converted to fixes at the clock the track starts. Both are
// parsed by LocationReplay::parse.

#include "phone_context.hpp"
#include "sim_types.hpp"

#include <functional>
#include <string>
#include <vector>

namespace agent::glasses {

class LocationReplay final : public link::IPhoneSensors {
public:
    using Clock = std::function<SimTime()>;
    void set_clock(Clock clock) { clock_ = std::move(clock); }

    bool parse_jsonl(const std::string& text, std::string& error);
    bool load_jsonl(const std::string& path, std::string& error);
    // A GPX track (the same fixes, a standard file format).
    bool parse_gpx(const std::string& text, std::string& error);
    bool load_gpx(const std::string& path, std::string& error);

    bool read(link::PhoneSnapshot& snapshot) override;
    std::size_t fixes() const { return entries_.size(); }
    // Last local_time seen ("周五 18:40"), for callers that need the clock.
    const std::string& local_time() const { return local_time_; }

private:
    struct Entry {
        SimTime t = 0;
        std::string json;  // the fields the line names, applied over the previous state
    };
    std::vector<Entry> entries_;
    Clock clock_;
    std::string local_time_;
};

}  // namespace agent::glasses
