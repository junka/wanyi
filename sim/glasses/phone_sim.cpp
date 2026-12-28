#include "phone_sim.hpp"

#include "mini_json.hpp"

#include <algorithm>
#include <type_traits>
#include <cctype>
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

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool contains(const std::string& haystack, const std::string& needle) {
    return needle.empty() || lower(haystack).find(needle) != std::string::npos;
}

std::string text_of(const json::Value& e, const char* key) {
    const json::Value* v = e.get(key);
    return v != nullptr && v->kind == json::Value::Kind::string ? v->str() : std::string();
}

const char* day_name(int day) {
    switch (day) {
        case 0: return "今天";
        case 1: return "明天";
        case 2: return "后天";
        default: return nullptr;
    }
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
    events_.clear();
    reminders_.clear();
    contacts_.clear();
    if (const json::Value* list = root.get("calendar"); list != nullptr && list->kind == json::Value::Kind::array) {
        for (const json::Value& e : list->array) {
            Event ev;
            if (const json::Value* d = e.get("day"); d != nullptr && d->kind == json::Value::Kind::number) {
                ev.day = static_cast<int>(d->number);
            }
            ev.start = text_of(e, "start");
            ev.end = text_of(e, "end");
            ev.title = text_of(e, "title");
            ev.location = text_of(e, "location");
            const json::Value* all_day = e.get("all_day");
            ev.all_day = all_day != nullptr && all_day->kind == json::Value::Kind::boolean && all_day->boolean;
            events_.push_back(std::move(ev));
        }
        std::stable_sort(events_.begin(), events_.end(), [](const Event& a, const Event& b) {
            return a.day != b.day ? a.day < b.day : a.start < b.start;
        });
    }
    if (const json::Value* list = root.get("reminders"); list != nullptr && list->kind == json::Value::Kind::array) {
        for (const json::Value& e : list->array) reminders_.push_back({text_of(e, "title"), text_of(e, "due")});
    }
    if (const json::Value* list = root.get("contacts"); list != nullptr && list->kind == json::Value::Kind::array) {
        for (const json::Value& e : list->array) {
            contacts_.push_back({text_of(e, "name"), text_of(e, "org"), text_of(e, "phone")});
        }
    }
    // Optional: apps the simulated phone can bring to the foreground.
    apps_.clear();
    if (const json::Value* list = root.get("apps"); list != nullptr && list->kind == json::Value::Kind::array) {
        for (const json::Value& e : list->array) {
            const std::string name = text_of(e, "name");
            if (!name.empty()) apps_.push_back(name);
        }
    }
    // Optional: now playing, today's health, places near the keep.
    music_ = link::PhoneMusic{};
    has_music_ = false;
    if (const json::Value* m = root.get("music"); m != nullptr && m->kind == json::Value::Kind::object) {
        music_.title = text_of(*m, "title");
        music_.artist = text_of(*m, "artist");
        music_.album = text_of(*m, "album");
        const json::Value* playing = m->get("playing");
        music_.playing = playing == nullptr || playing->kind != json::Value::Kind::boolean || playing->boolean;
        has_music_ = !music_.title.empty();
    }
    health_ = link::PhoneHealth{};
    has_health_ = false;
    if (const json::Value* h = root.get("health"); h != nullptr && h->kind == json::Value::Kind::object) {
        const auto num = [h](const char* key, auto& out) {
            if (const json::Value* v = h->get(key); v != nullptr && v->kind == json::Value::Kind::number) {
                out = static_cast<std::remove_reference_t<decltype(out)>>(v->number);
            }
        };
        health_.available = true;
        num("steps", health_.steps_today);
        num("distance_km", health_.walking_distance_km);
        num("heart_rate", health_.heart_rate_bpm);
        num("resting_hr", health_.resting_hr_bpm);
        health_.workout = text_of(*h, "workout");
        has_health_ = true;
    }
    nearby_.clear();
    if (const json::Value* list = root.get("nearby"); list != nullptr && list->kind == json::Value::Kind::array) {
        for (const json::Value& e : list->array) {
            link::PhoneNearby p;
            p.name = text_of(e, "name");
            p.category = text_of(e, "category");
            if (const json::Value* d = e.get("distance_m"); d != nullptr && d->kind == json::Value::Kind::number) {
                p.distance_m = static_cast<int>(d->number);
            }
            nearby_.push_back(std::move(p));
        }
    }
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

link::LookupAccess JsonPhoneSensors::events(int from_day, int days, bool upcoming, const std::string& text,
                                            std::vector<link::PhoneEvent>& out) {
    out.clear();
    // "Now" for upcoming: the clock at the end of the current local_time ("周五 18:42").
    link::PhoneSnapshot now;
    read(now);
    const std::string clock = now.local_time.size() >= 5 ? now.local_time.substr(now.local_time.size() - 5) : "";
    for (const Event& e : events_) {
        if (e.day < from_day || e.day >= from_day + days) continue;
        if (upcoming && e.day == 0 && (e.all_day || e.start < clock)) continue;
        if (!contains(e.title, text) && !contains(e.location, text)) continue;
        const char* name = day_name(e.day);
        std::string when = name != nullptr ? name : std::to_string(e.day) + " 天后";
        when += e.all_day ? " 全天" : " " + e.start + (e.end.empty() ? "" : "-" + e.end);
        out.push_back({when, e.title, e.location});
    }
    return link::LookupAccess::ok;
}

link::LookupAccess JsonPhoneSensors::reminders(const std::string& text, std::vector<link::PhoneReminder>& out) {
    out.clear();
    for (const link::PhoneReminder& r : reminders_) {
        if (contains(r.title, text)) out.push_back(r);
    }
    return link::LookupAccess::ok;
}

link::LookupAccess JsonPhoneSensors::contacts(const std::string& name, bool with_phone,
                                              std::vector<link::PhoneContact>& out) {
    out.clear();
    for (const link::PhoneContact& c : contacts_) {
        if (!contains(c.name, name)) continue;
        out.push_back({c.name, c.org, with_phone ? c.phone : std::string()});
    }
    return link::LookupAccess::ok;
}

link::LookupAccess JsonPhoneSensors::device(link::PhoneDevice& out) {
    out = link::PhoneDevice{};
    link::PhoneSnapshot now;
    read(now);
    out.model = "仿真手机";
    out.battery_percent = now.battery_percent;
    out.network = "Wi-Fi";
    out.thermal = "正常";
    return link::LookupAccess::ok;
}

link::LookupAccess JsonPhoneSensors::music(link::PhoneMusic& out) {
    if (!has_music_) return link::LookupAccess::unavailable;
    out = music_;
    return link::LookupAccess::ok;
}

link::LookupAccess JsonPhoneSensors::health(link::PhoneHealth& out) {
    if (!has_health_) return link::LookupAccess::unavailable;
    out = health_;
    return link::LookupAccess::ok;
}

link::LookupAccess JsonPhoneSensors::nearby(const std::string& text, std::size_t cap,
                                            std::vector<link::PhoneNearby>& out) {
    if (nearby_.empty()) return link::LookupAccess::unavailable;
    out.clear();
    std::size_t used = 0;
    for (const link::PhoneNearby& p : nearby_) {
        if (!text.empty() && !contains(p.name, text) && !contains(p.category, text)) continue;
        if (used >= cap / 8) break;  // a handful fit a tool result
        out.push_back(p);
        ++used;
    }
    return link::LookupAccess::ok;
}

bool JsonPhoneSensors::foreground(const std::string& name, std::string& error) {
    std::string target = name;
    while (!target.empty() && (target.front() == ' ' || target.front() == '\t')) target.erase(0, 1);
    while (!target.empty() && (target.back() == ' ' || target.back() == '\t')) target.pop_back();
    if (target.empty()) {
        error = "缺少应用名";
        return false;
    }
    if (target.find("://") == std::string::npos && !apps_.empty()) {
        bool known = false;
        for (const std::string& app : apps_) {
            if (lower(app) == lower(target)) {
                known = true;
                break;
            }
        }
        if (!known) {
            error = "不认识的应用：" + target;
            return false;
        }
    }
    last_foreground_ = target;
    backgrounded_ = false;
    return true;
}

bool JsonPhoneSensors::background(std::string& error) {
    (void)error;
    backgrounded_ = true;
    return true;
}

std::vector<std::string> JsonPhoneSensors::apps() { return apps_; }

}  // namespace agent::glasses
