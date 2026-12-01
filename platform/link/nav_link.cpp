#include "nav_link.hpp"

#include "mini_json.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace agent::link {
namespace {

namespace json = claude::json;

constexpr double kPi = 3.14159265358979323846;

double seg_distance(const NavPoint& p, const NavPoint& a, const NavPoint& b) {
    const double dx = b.x - a.x, dy = b.y - a.y;
    const double len2 = dx * dx + dy * dy;
    double t = len2 > 0 ? ((p.x - a.x) * dx + (p.y - a.y) * dy) / len2 : 0;
    t = std::clamp(t, 0.0, 1.0);
    const double ex = a.x + t * dx - p.x, ey = a.y + t * dy - p.y;
    return std::sqrt(ex * ex + ey * ey);
}

void dp(const std::vector<NavPoint>& in, std::size_t lo, std::size_t hi, double tol, std::vector<bool>& keep) {
    if (hi <= lo + 1) return;
    double worst = -1;
    std::size_t at = lo;
    for (std::size_t i = lo + 1; i < hi; ++i) {
        const double d = seg_distance(in[i], in[lo], in[hi]);
        if (d > worst) worst = d, at = i;
    }
    if (worst > tol) {
        keep[at] = true;
        dp(in, lo, at, tol, keep);
        dp(in, at, hi, tol, keep);
    }
}

int dm(double meters) { return static_cast<int>(std::lround(meters * 10.0)); }

double num(const json::Value* v, double fallback = 0) {
    return v != nullptr && v->kind == json::Value::Kind::number ? v->number : fallback;
}

}  // namespace

NavPoint to_local(double lat, double lon, double origin_lat, double origin_lon) {
    const double k_lat = 110540.0;                                   // meters per degree of latitude
    const double k_lon = 111320.0 * std::cos(origin_lat * kPi / 180.0);  // ... of longitude here
    return {(lon - origin_lon) * k_lon, (lat - origin_lat) * k_lat};
}

std::vector<NavPoint> simplify_line(const std::vector<NavPoint>& line, double tolerance_m, std::size_t max_points) {
    if (line.size() <= 2) return line;
    std::vector<bool> keep(line.size(), false);
    keep.front() = keep.back() = true;
    dp(line, 0, line.size() - 1, tolerance_m, keep);
    std::vector<NavPoint> out;
    for (std::size_t i = 0; i < line.size(); ++i) {
        if (keep[i]) out.push_back(line[i]);
    }
    if (out.size() > max_points && max_points >= 2) {  // still too many: keep an even spread
        std::vector<NavPoint> thin;
        for (std::size_t k = 0; k < max_points; ++k) thin.push_back(out[k * (out.size() - 1) / (max_points - 1)]);
        out.swap(thin);
    }
    return out;
}

std::string nav_route_frame(const NavRouteMsg& r) {
    std::string o = "{\"type\":\"nav_route\",\"dest\":";
    json::append_string(o, r.dest);
    char origin[64];
    std::snprintf(origin, sizeof(origin), ",\"origin\":[%.6f,%.6f]", r.origin_lat, r.origin_lon);
    o += origin;
    o += ",\"steps\":[";
    for (std::size_t i = 0; i < r.steps.size(); ++i) {
        if (i > 0) o += ',';
        o += '[';
        json::append_string(o, r.steps[i].turn);
        o += ',' + std::to_string(r.steps[i].meters) + ',';
        json::append_string(o, r.steps[i].street);
        o += ']';
    }
    o += "],\"line\":[";
    for (std::size_t i = 0; i < r.line.size(); ++i) {
        if (i > 0) o += ',';
        o += std::to_string(dm(r.line[i].x)) + ',' + std::to_string(dm(r.line[i].y));
    }
    o += "],\"pois\":[";
    for (std::size_t i = 0; i < r.pois.size(); ++i) {
        if (i > 0) o += ',';
        o += '[';
        json::append_string(o, r.pois[i].name);
        o += ',' + std::to_string(dm(r.pois[i].at.x)) + ',' + std::to_string(dm(r.pois[i].at.y)) + ']';
    }
    return o + "]}";
}

std::string nav_fix_frame(const NavFixMsg& f) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "{\"type\":\"nav_fix\",\"x\":%d,\"y\":%d,\"heading\":%.0f,\"speed\":%.1f}", dm(f.at.x),
                  dm(f.at.y), static_cast<double>(f.heading_deg), static_cast<double>(f.speed_kmh));
    return buf;
}

std::string nav_guide_frame(const NavGuideMsg& g) {
    std::string o = "{\"type\":\"nav_guide\",\"turn\":";
    json::append_string(o, g.turn);
    o += ",\"m\":" + std::to_string(g.meters) + ",\"street\":";
    json::append_string(o, g.street);
    o += ",\"dest\":";
    json::append_string(o, g.dest);
    o += ",\"left_m\":" + std::to_string(g.remain_meters) + ",\"left_s\":" + std::to_string(g.remain_seconds);
    o += ",\"src\":";
    json::append_string(o, g.source);
    o += g.active ? ",\"active\":true}" : ",\"active\":false}";
    return o;
}

bool read_nav_route(const json::Value& v, NavRouteMsg& r) {
    if (v.kind != json::Value::Kind::object) return false;
    r = NavRouteMsg{};
    if (const json::Value* d = v.get("dest")) r.dest = d->str();
    if (const json::Value* o = v.get("origin"); o != nullptr && o->kind == json::Value::Kind::array && o->array.size() == 2) {
        r.origin_lat = num(&o->array[0]);
        r.origin_lon = num(&o->array[1]);
    }
    if (const json::Value* s = v.get("steps"); s != nullptr && s->kind == json::Value::Kind::array) {
        for (const json::Value& e : s->array) {
            if (e.kind != json::Value::Kind::array || e.array.size() < 3) return false;
            r.steps.push_back({e.array[0].str(), static_cast<int>(num(&e.array[1])), e.array[2].str()});
        }
    }
    if (const json::Value* l = v.get("line"); l != nullptr && l->kind == json::Value::Kind::array) {
        if (l->array.size() % 2 != 0 || l->array.size() / 2 > kMaxRoutePoints) return false;
        for (std::size_t i = 0; i + 1 < l->array.size(); i += 2) {
            r.line.push_back({num(&l->array[i]) / 10.0, num(&l->array[i + 1]) / 10.0});
        }
    }
    if (const json::Value* p = v.get("pois"); p != nullptr && p->kind == json::Value::Kind::array) {
        for (const json::Value& e : p->array) {
            if (e.kind != json::Value::Kind::array || e.array.size() < 3) continue;
            r.pois.push_back({e.array[0].str(), {num(&e.array[1]) / 10.0, num(&e.array[2]) / 10.0}});
        }
    }
    return !r.steps.empty() && r.line.size() >= 2;
}

bool read_nav_guide(const json::Value& v, NavGuideMsg& g) {
    if (v.kind != json::Value::Kind::object) return false;
    g = NavGuideMsg{};
    static const char* const kTurns[] = {"straight", "left", "right", "slight_left", "slight_right", "u_turn", "arrive"};
    if (const json::Value* t = v.get("turn")) {
        const std::string turn = t->str();
        for (const char* k : kTurns) {
            if (turn == k) g.turn = turn;
        }
    }
    g.meters = static_cast<int>(std::lround(num(v.get("m"), -1)));
    if (const json::Value* s = v.get("street")) g.street = s->str();
    if (const json::Value* d = v.get("dest")) g.dest = d->str();
    g.remain_meters = static_cast<int>(std::lround(num(v.get("left_m"), -1)));
    g.remain_seconds = static_cast<int>(std::lround(num(v.get("left_s"), -1)));
    if (const json::Value* s = v.get("src")) g.source = s->str();
    if (const json::Value* a = v.get("active"); a != nullptr && a->kind == json::Value::Kind::boolean) {
        g.active = a->boolean;
    }
    return true;
}

bool read_nav_fix(const json::Value& v, NavFixMsg& f) {
    if (v.kind != json::Value::Kind::object || v.get("x") == nullptr || v.get("y") == nullptr) return false;
    f.at = {num(v.get("x")) / 10.0, num(v.get("y")) / 10.0};
    f.heading_deg = static_cast<float>(num(v.get("heading")));
    f.speed_kmh = static_cast<float>(num(v.get("speed")));
    return true;
}

}  // namespace agent::link
