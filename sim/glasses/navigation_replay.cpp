#include "navigation_replay.hpp"

#include "mini_json.hpp"

#include <algorithm>
#include <fstream>
#include <sstream>

namespace agent::glasses {
namespace {

namespace json = claude::json;

double number(const json::Value* v, double fallback = 0.0) {
    return v != nullptr && v->kind == json::Value::Kind::number ? v->number : fallback;
}

int integer(const json::Value* v, int fallback = 0) {
    return v != nullptr && v->kind == json::Value::Kind::number ? static_cast<int>(v->number) : fallback;
}

SimTime seconds(const json::Value* v) {
    return static_cast<SimTime>(std::max(0.0, number(v)) * 1000.0 + 0.5);
}

bool parse_route(const json::Value& v, link::NavRouteMsg& r) {
    r = link::NavRouteMsg{};
    if (const json::Value* d = v.get("dest")) r.dest = d->str();
    if (const json::Value* o = v.get("origin"); o != nullptr && o->kind == json::Value::Kind::array &&
                                               o->array.size() == 2) {
        r.origin_lat = number(&o->array[0]);
        r.origin_lon = number(&o->array[1]);
    }
    if (const json::Value* s = v.get("steps"); s != nullptr && s->kind == json::Value::Kind::array) {
        for (const json::Value& e : s->array) {
            if (e.kind != json::Value::Kind::array || e.array.size() < 3) return false;
            r.steps.push_back({e.array[0].str(), integer(&e.array[1]), e.array[2].str()});
        }
    }
    if (const json::Value* l = v.get("line"); l != nullptr && l->kind == json::Value::Kind::array) {
        if (l->array.size() % 2 != 0) return false;
        for (std::size_t i = 0; i + 1 < l->array.size(); i += 2) {
            r.line.push_back({number(&l->array[i]), number(&l->array[i + 1])});
        }
    }
    // lat/lon form: converted to local meters around the origin.
    if (const json::Value* l = v.get("line_latlon"); l != nullptr && l->kind == json::Value::Kind::array &&
                                                          (v.get("origin") != nullptr)) {
        for (const json::Value& p : l->array) {
            if (p.kind != json::Value::Kind::array || p.array.size() < 2) return false;
            r.line.push_back(link::to_local(number(&p.array[0]), number(&p.array[1]), r.origin_lat, r.origin_lon));
        }
    }
    if (const json::Value* p = v.get("pois"); p != nullptr && p->kind == json::Value::Kind::array) {
        for (const json::Value& e : p->array) {
            if (e.kind != json::Value::Kind::array || e.array.size() < 3) return false;
            r.pois.push_back({e.array[0].str(), {number(&e.array[1]), number(&e.array[2])}});
        }
    }
    return true;
}

}  // namespace

bool NavigationReplay::parse_jsonl(const std::string& text, std::string& error) {
    events_.clear();
    routes_.clear();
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
            error = "navigation.jsonl line " + std::to_string(line_no) + ": " + why;
            return false;
        }
        if (v.kind != json::Value::Kind::object) {
            error = "navigation.jsonl line " + std::to_string(line_no) + ": not an object";
            return false;
        }
        NavEvent e;
        e.t = seconds(v.get("t"));
        const std::string type = v.get("type") != nullptr ? v.get("type")->str() : "route";
        if (type == "route") {
            e.kind = NavEvent::Kind::route;
            if (!parse_route(v, e.route)) {
                error = "navigation.jsonl line " + std::to_string(line_no) + ": bad route";
                return false;
            }
            routes_.push_back(e.route);  // what the phone can hand an app on request
            if (const json::Value* s = v.get("start"); s != nullptr && s->kind == json::Value::Kind::boolean) {
                e.start = s->boolean;
            }
        } else if (type == "fix") {
            e.kind = NavEvent::Kind::fix;
            e.fix.at = {number(v.get("x")), number(v.get("y"))};
            e.fix.heading_deg = static_cast<float>(number(v.get("heading")));
            e.fix.speed_kmh = static_cast<float>(number(v.get("speed_kmh")));
        } else if (type == "guide") {
            e.kind = NavEvent::Kind::guide;
            e.guide.turn = v.get("turn") != nullptr ? v.get("turn")->str() : "straight";
            e.guide.meters = integer(v.get("meters"), -1);
            e.guide.street = v.get("street") != nullptr ? v.get("street")->str() : "";
            e.guide.dest = v.get("dest") != nullptr ? v.get("dest")->str() : "";
            e.guide.remain_meters = integer(v.get("remain_meters"), -1);
            e.guide.remain_seconds = integer(v.get("remain_seconds"), -1);
            e.guide.source = v.get("source") != nullptr ? v.get("source")->str() : "";
            const json::Value* active = v.get("active");
            e.guide.active = active == nullptr || active->kind != json::Value::Kind::boolean || active->boolean;
        } else {
            error = "navigation.jsonl line " + std::to_string(line_no) + ": unknown type \"" + type +
                    "\" (route, fix, guide)";
            return false;
        }
        events_.push_back(std::move(e));
    }
    std::stable_sort(events_.begin(), events_.end(), [](const NavEvent& a, const NavEvent& b) { return a.t < b.t; });
    return true;
}

bool NavigationReplay::load_jsonl(const std::string& path, std::string& error) {
    std::ifstream in(path);
    if (!in) {
        error = "cannot open " + path;
        return false;
    }
    std::stringstream buffer;
    buffer << in.rdbuf();
    return parse_jsonl(buffer.str(), error);
}

void NavigationReplay::collect(SimTime from, SimTime until, std::vector<NavEvent>& out) const {
    for (const NavEvent& e : events_) {
        if (e.t >= until) break;
        if (e.t >= from) out.push_back(e);
    }
}

}  // namespace agent::glasses
