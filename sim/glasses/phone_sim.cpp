#include "phone_sim.hpp"

#include "mini_json.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <sstream>

namespace agent::glasses {
namespace {

namespace json = claude::json;

void apply(const json::Value& e, link::PhoneSnapshot& s) {
    const auto str = [&](const char* key, std::string& out) {
        if (const json::Value* v = e.get(key)) out = v->str();
    };
    const auto num = [&](const char* key, auto& out) {
        if (const json::Value* v = e.get(key)) {
            if (v->kind == json::Value::Kind::number) out = static_cast<std::remove_reference_t<decltype(out)>>(v->number);
        }
    };
    str("place", s.place);
    str("category", s.place_category);
    str("locality", s.locality);
    str("country", s.country);
    str("activity", s.activity);
    str("local_time", s.local_time);
    if (e.get("lat") != nullptr && e.get("lon") != nullptr) {
        s.has_location = true;
        num("lat", s.latitude);
        num("lon", s.longitude);
        num("accuracy_m", s.accuracy_m);
    }
    num("speed_kmh", s.speed_kmh);
    num("course_deg", s.course_deg);
    num("activity_confidence", s.activity_confidence);
    if (e.get("pressure_kpa") != nullptr) {
        s.has_pressure = true;
        num("pressure_kpa", s.pressure_kpa);
    }
    num("altitude_change_m", s.altitude_change_m);
    num("battery", s.battery_percent);
}

}  // namespace

bool JsonPhoneSensors::load(const std::string& path, std::string& error) {
    std::ifstream in(path);
    if (!in) {
        error = "cannot open " + path;
        return false;
    }
    std::stringstream buffer;
    buffer << in.rdbuf();
    return parse(buffer.str(), error);
}

bool JsonPhoneSensors::parse(const std::string& text, std::string& error) {
    json::Value root;
    if (!json::parse(text, root, error)) {
        error = "phone JSON: " + error;
        return false;
    }
    const json::Value* timeline = root.get("timeline");
    if (timeline == nullptr || timeline->kind != json::Value::Kind::array) {
        error = "phone JSON: needs a \"timeline\" array";
        return false;
    }
    entries_.clear();
    for (const json::Value& e : timeline->array) {
        Entry entry;
        const json::Value* t = e.get("t");
        entry.t = t != nullptr ? static_cast<SimTime>(std::llround(std::max(0.0, t->number) * 1000)) : 0;
        json::write(entry.json, e);
        entries_.push_back(std::move(entry));
    }
    std::stable_sort(entries_.begin(), entries_.end(), [](const Entry& a, const Entry& b) { return a.t < b.t; });
    return true;
}

bool JsonPhoneSensors::read(link::PhoneSnapshot& snapshot) {
    snapshot = link::PhoneSnapshot{};
    const SimTime now = clock_ ? clock_() : 0;
    bool any = false;
    for (const Entry& e : entries_) {
        if (e.t > now) break;
        json::Value v;
        std::string error;
        if (json::parse(e.json, v, error)) {
            apply(v, snapshot);
            any = true;
        }
    }
    return any;
}

}  // namespace agent::glasses
