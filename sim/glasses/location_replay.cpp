#include "location_replay.hpp"

#include "mini_json.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace agent::glasses {
namespace {

namespace json = claude::json;

// Applies the fields a line names over the previous state (a timeline entry;
// phone_sim.hpp does the same for its JSON document).
void apply(const json::Value& e, link::PhoneSnapshot& s) {
    const auto str = [&](const char* key, std::string& out) {
        if (const json::Value* v = e.get(key)) out = v->str();
    };
    const auto num = [&](const char* key, auto& out) {
        if (const json::Value* v = e.get(key); v != nullptr && v->kind == json::Value::Kind::number) {
            out = static_cast<std::remove_reference_t<decltype(out)>>(v->number);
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

// The text between two markers, advancing `at`. Empty when not found.
std::string between(const std::string& text, const std::string& open, const std::string& close,
                    std::size_t& at) {
    const std::size_t b = text.find(open, at);
    if (b == std::string::npos) return {};
    const std::size_t start = b + open.size();
    const std::size_t e = text.find(close, start);
    if (e == std::string::npos) return {};
    at = e + close.size();
    return text.substr(start, e - start);
}

}  // namespace

bool LocationReplay::parse_jsonl(const std::string& text, std::string& error) {
    entries_.clear();
    std::istringstream in(text);
    std::string line;
    int line_no = 0;
    while (std::getline(in, line)) {
        ++line_no;
        const std::size_t begin = line.find_first_not_of(" \t\r");
        if (begin == std::string::npos || line[begin] == '#') continue;
        json::Value v;
        std::string why;
        if (!json::parse(line.substr(begin), v, why)) {
            error = "location.jsonl line " + std::to_string(line_no) + ": " + why;
            return false;
        }
        if (v.kind != json::Value::Kind::object) {
            error = "location.jsonl line " + std::to_string(line_no) + ": not an object";
            return false;
        }
        Entry entry;
        if (const json::Value* t = v.get("t"); t != nullptr && t->kind == json::Value::Kind::number) {
            entry.t = static_cast<SimTime>(std::max(0.0, t->number) * 1000.0 + 0.5);
        }
        json::write(entry.json, v);
        entries_.push_back(std::move(entry));
    }
    std::stable_sort(entries_.begin(), entries_.end(), [](const Entry& a, const Entry& b) { return a.t < b.t; });
    return true;
}

bool LocationReplay::load_jsonl(const std::string& path, std::string& error) {
    std::ifstream in(path);
    if (!in) {
        error = "cannot open " + path;
        return false;
    }
    std::stringstream buffer;
    buffer << in.rdbuf();
    return parse_jsonl(buffer.str(), error);
}

bool LocationReplay::parse_gpx(const std::string& text, std::string& error) {
    entries_.clear();
    // Each <trkpt lat="…" lon="…">…<time>…</time>…</trkpt> is one fix. Times
    // are ISO-8601; a track is replayed from its first point at t=0.
    std::size_t at = 0;
    bool seen_time = false;
    SimTime first = 0;
    for (;;) {
        const std::size_t open = text.find("<trkpt", at);
        if (open == std::string::npos) break;
        const std::size_t tag_end = text.find('>', open);
        const std::size_t close = text.find("</trkpt>", tag_end);
        if (tag_end == std::string::npos || close == std::string::npos) break;
        const std::string attrs = text.substr(open, tag_end - open);
        const auto attr = [&attrs](const char* key) -> double {
            const std::size_t k = attrs.find(key);
            if (k == std::string::npos) return 0;
            return std::strtod(attrs.c_str() + k + std::strlen(key), nullptr);
        };
        const double lat = attr("lat=\"");
        const double lon = attr("lon=\"");
        const std::string inner = text.substr(tag_end, close - tag_end);
        // <time>2026-01-01T09:00:00Z</time> -> milliseconds since the track start.
        SimTime t = 0;
        std::size_t tat = 0;
        if (const std::string stamp = between(inner, "<time>", "</time>", tat); !stamp.empty()) {
            int h = 0, m = 0, s = 0;
            if (std::sscanf(stamp.c_str() + (stamp.find('T') == std::string::npos ? 0 : stamp.find('T') + 1), "%d:%d:%d", &h,
                            &m, &s) == 3) {
                const SimTime day_ms = static_cast<SimTime>((h * 3600 + m * 60 + s) * 1000);
                if (!seen_time) {
                    first = day_ms;
                    seen_time = true;
                }
                t = day_ms >= first ? day_ms - first : 0;
            }
        }
        Entry entry;
        entry.t = t;
        char body[160];
        std::snprintf(body, sizeof(body), "{\"lat\":%.7f,\"lon\":%.7f}", lat, lon);
        entry.json = body;
        entries_.push_back(std::move(entry));
        at = close + 8;
    }
    if (entries_.empty()) {
        error = "GPX: no <trkpt> found";
        return false;
    }
    std::stable_sort(entries_.begin(), entries_.end(), [](const Entry& a, const Entry& b) { return a.t < b.t; });
    return true;
}

bool LocationReplay::load_gpx(const std::string& path, std::string& error) {
    std::ifstream in(path);
    if (!in) {
        error = "cannot open " + path;
        return false;
    }
    std::stringstream buffer;
    buffer << in.rdbuf();
    return parse_gpx(buffer.str(), error);
}

bool LocationReplay::read(link::PhoneSnapshot& snapshot) {
    snapshot = link::PhoneSnapshot{};
    const SimTime now = clock_ ? clock_() : 0;
    bool any = false;
    for (const Entry& e : entries_) {
        if (e.t > now) break;
        json::Value v;
        std::string why;
        if (json::parse(e.json, v, why)) {
            apply(v, snapshot);
            any = true;
        }
    }
    if (any) local_time_ = snapshot.local_time;
    return any;
}

}  // namespace agent::glasses
