#include "map_service.hpp"

#include "phone_lookup.hpp"  // utf8_cut

#include <cmath>
#include <cstdlib>
#include <cstring>

namespace agent::link {
namespace {

constexpr double kPi = 3.14159265358979323846;
// GCJ-02's Krasovsky 1940 ellipsoid and the standard shift constants.
constexpr double kA = 6378245.0;
constexpr double kEE = 0.00669342162296594323;

bool out_of_china(double lat, double lon) {
    // Coarse box: outside it the GCJ shift is identity.
    return lon < 72.004 || lon > 137.8347 || lat < 0.8293 || lat > 55.8271;
}

double transform_lat(double x, double y) {
    double ret = -100.0 + 2.0 * x + 3.0 * y + 0.2 * y * y + 0.1 * x * y + 0.2 * std::sqrt(std::fabs(x));
    ret += (20.0 * std::sin(6.0 * x * kPi) + 20.0 * std::sin(2.0 * x * kPi)) * 2.0 / 3.0;
    ret += (20.0 * std::sin(y * kPi) + 40.0 * std::sin(y / 3.0 * kPi)) * 2.0 / 3.0;
    ret += (160.0 * std::sin(y / 12.0 * kPi) + 320.0 * std::sin(y * kPi / 30.0)) * 2.0 / 3.0;
    return ret;
}

double transform_lon(double x, double y) {
    double ret = 300.0 + x + 2.0 * y + 0.1 * x * x + 0.1 * x * y + 0.1 * std::sqrt(std::fabs(x));
    ret += (20.0 * std::sin(6.0 * x * kPi) + 20.0 * std::sin(2.0 * x * kPi)) * 2.0 / 3.0;
    ret += (20.0 * std::sin(x * kPi) + 40.0 * std::sin(x / 3.0 * kPi)) * 2.0 / 3.0;
    ret += (150.0 * std::sin(x / 12.0 * kPi) + 300.0 * std::sin(x / 30.0 * kPi)) * 2.0 / 3.0;
    return ret;
}

}  // namespace

const char* map_provider_id(MapProvider provider) noexcept {
    switch (provider) {
        case MapProvider::none: return "none";
        case MapProvider::amap: return "amap";
        case MapProvider::google: return "google";
    }
    return "none";
}

bool parse_map_provider(const std::string& id, MapProvider& provider) noexcept {
    if (id == "none") { provider = MapProvider::none; return true; }
    if (id == "amap" || id == "高德") { provider = MapProvider::amap; return true; }
    if (id == "google" || id == "谷歌") { provider = MapProvider::google; return true; }
    return false;
}

bool in_mainland_china(double lat, double lon) {
    return !out_of_china(lat, lon);
}

void wgs84_to_gcj02(double lat, double lon, double& out_lat, double& out_lon) {
    // The standard closed-form WGS-84 -> GCJ-02 shift (no iteration).
    if (out_of_china(lat, lon)) {
        out_lat = lat;
        out_lon = lon;
        return;
    }
    const double d_lat = transform_lat(lon - 105.0, lat - 35.0);
    const double d_lon = transform_lon(lon - 105.0, lat - 35.0);
    const double rad_lat = lat / 180.0 * kPi;
    double magic = std::sin(rad_lat);
    magic = 1 - kEE * magic * magic;
    const double sqrt_magic = std::sqrt(magic);
    const double d_lat_deg = (d_lat * 180.0) / ((kA * (1 - kEE)) / (magic * sqrt_magic) * kPi);
    const double d_lon_deg = (d_lon * 180.0) / (kA / sqrt_magic * std::cos(rad_lat) * kPi);
    out_lat = lat + d_lat_deg;
    out_lon = lon + d_lon_deg;
}

void gcj02_to_wgs84(double lat, double lon, double& out_lat, double& out_lon) {
    if (out_of_china(lat, lon)) {
        out_lat = lat;
        out_lon = lon;
        return;
    }
    // Iterate: a forward WGS->GCJ guess inverted to convergence.
    double wgs_lat = lat, wgs_lon = lon;
    for (int i = 0; i < 8; ++i) {
        double gcj_lat, gcj_lon;
        wgs84_to_gcj02(wgs_lat, wgs_lon, gcj_lat, gcj_lon);
        wgs_lat += lat - gcj_lat;
        wgs_lon += lon - gcj_lon;
    }
    out_lat = wgs_lat;
    out_lon = wgs_lon;
}

bool parse_latlon(const std::string& text, double& out_lat, double& out_lon) {
    const std::size_t comma = text.find(',');
    if (comma == std::string::npos) return false;
    std::string a = text.substr(0, comma);
    std::string b = text.substr(comma + 1);
    const auto trim = [](std::string& s) {
        while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(s.begin());
        while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
    };
    trim(a);
    trim(b);
    if (a.empty() || b.empty()) return false;
    char* end_a = nullptr;
    char* end_b = nullptr;
    const double lat = std::strtod(a.c_str(), &end_a);
    const double lon = std::strtod(b.c_str(), &end_b);
    if (end_a == a.c_str() || *end_a != '\0' || end_b == b.c_str() || *end_b != '\0') return false;
    if (lat < -90 || lat > 90 || lon < -180 || lon > 180) return false;
    out_lat = lat;
    out_lon = lon;
    return true;
}

NavRouteMsg build_route_msg(const std::string& destination, double origin_lat, double origin_lon,
                            const std::vector<std::pair<double, double>>& line_latlon,
                            const std::vector<NavStepMsg>& steps,
                            const std::vector<std::pair<std::string, std::pair<double, double>>>& pois,
                            double simplify_tolerance_m) {
    NavRouteMsg msg;
    msg.dest = destination;
    msg.origin_lat = origin_lat;
    msg.origin_lon = origin_lon;
    msg.steps = steps;
    if (!msg.steps.empty() && msg.steps.back().turn != "arrive") {
        NavStepMsg arrive;
        arrive.turn = "arrive";
        arrive.street = destination;
        msg.steps.push_back(arrive);
    }
    std::vector<NavPoint> line;
    line.reserve(line_latlon.size());
    for (const auto& p : line_latlon) {
        line.push_back(to_local(p.first, p.second, origin_lat, origin_lon));
    }
    msg.line = simplify_line(line, simplify_tolerance_m, kMaxRoutePoints);
    for (const auto& poi : pois) {
        NavPoi p;
        p.name = poi.first;
        p.at = to_local(poi.second.first, poi.second.second, origin_lat, origin_lon);
        msg.pois.push_back(p);
    }
    return msg;
}

// --- MapService ------------------------------------------------------------

MapService::Job* MapService::find(RequestId id) noexcept {
    for (Job& j : jobs_) {
        if (j.active && j.id == id) return &j;
    }
    return nullptr;
}

MapService::Job* MapService::take_slot() noexcept {
    for (Job& j : jobs_) {
        if (!j.active) return &j;
    }
    return nullptr;
}

RequestId MapService::fresh_id() noexcept {
    // The service's own id space (the caller's handle), kept apart from any
    // provider's: 0 means "no request", so the ids run 1..max and wrap.
    const RequestId id = next_id_;
    next_id_ = next_id_ == UINT32_MAX ? 1 : next_id_ + 1;
    return id;
}

IMapProvider* MapService::pick(MapProvider provider) const {
    if (provider == MapProvider::amap) return amap_;
    if (provider == MapProvider::google) return google_;
    return nullptr;
}

MapProvider MapService::provider_for_position(double lat, double lon) const {
    // Mainland China -> AMap; elsewhere -> Google. Fall back to the other when
    // the preferred one is missing or unconfigured, so a single-SDK build
    // still works everywhere (callers report which was used).
    const bool china = in_mainland_china(lat, lon);
    const auto usable = [](IMapProvider* p) { return p != nullptr && p->available(); };
    const MapProvider first = china ? MapProvider::amap : MapProvider::google;
    const MapProvider second = china ? MapProvider::google : MapProvider::amap;
    if (usable(pick(first))) return first;
    if (usable(pick(second))) return second;
    // Neither is configured: still report the region-appropriate one so the
    // error names the SDK the user expects ("高德" inside China).
    return first;
}

const char* MapService::provider_description(MapProvider provider) const {
    IMapProvider* p = pick(provider);
    return p != nullptr ? p->description() : map_provider_id(provider);
}

bool MapService::request_route(const MapRouteRequest& request, RequestId& id) {
    // The origin decides the provider; without one, the request carries no
    // location yet, so both providers are candidates and the first configured
    // is used (the adapter geocodes the destination and fills the origin).
    MapProvider provider = MapProvider::none;
    if (request.has_origin) {
        provider = provider_for_position(request.origin_lat, request.origin_lon);
    } else if (google_ != nullptr && google_->available()) {
        provider = MapProvider::google;
    } else if (amap_ != nullptr && amap_->available()) {
        provider = MapProvider::amap;
    }
    IMapProvider* impl = pick(provider);
    if (impl == nullptr || !impl->available()) {
        id = 0;
        return false;
    }
    Job* slot = take_slot();
    if (slot == nullptr) {
        id = 0;
        return false;
    }
    RequestId inner = 0;
    if (!impl->submit(request, inner)) {
        *slot = Job{};
        id = 0;
        return false;
    }
    *slot = Job{};
    slot->active = true;
    slot->id = fresh_id();
    slot->provider = provider;
    slot->impl = impl;
    slot->inner = inner;
    id = slot->id;
    return true;
}

PollStatus MapService::poll_route(RequestId id, MapRouteResult& result) {
    result = MapRouteResult{};
    Job* slot = find(id);
    if (slot == nullptr) {
        result.error = "未知的路线请求";
        return PollStatus::failed;
    }
    result.provider = slot->provider;
    if (!slot->impl->available()) {
        result.error = "地图服务不可用";
        *slot = Job{};
        return PollStatus::failed;
    }
    const PollStatus status = slot->impl->poll(slot->inner, result);
    if (status != PollStatus::pending) {
        *slot = Job{};
    }
    return status;
}

void MapService::cancel_route(RequestId id) {
    Job* slot = find(id);
    if (slot == nullptr) return;
    slot->impl->cancel(slot->inner);
    *slot = Job{};
}

MapProvider MapService::provider_of(RequestId id) const {
    for (const Job& j : jobs_) {
        if (j.active && j.id == id) return j.provider;
    }
    return MapProvider::none;
}

// --- phone_maps ------------------------------------------------------------

NavFixMsg fix_from_latlon(double lat, double lon, double origin_lat, double origin_lon,
                          float heading_deg, float speed_kmh) {
    NavFixMsg fix;
    fix.at = to_local(lat, lon, origin_lat, origin_lon);
    fix.heading_deg = heading_deg;
    fix.speed_kmh = speed_kmh;
    return fix;
}

MapsQuery parse_maps_arg(const std::string& arg) {
    MapsQuery q;
    // The first word selects the action; the rest is the destination.
    std::size_t i = 0;
    while (i < arg.size() && (arg[i] == ' ' || arg[i] == '\t')) ++i;
    const std::size_t word_start = i;
    while (i < arg.size() && arg[i] != ' ' && arg[i] != '\t') ++i;
    std::string word = arg.substr(word_start, i - word_start);
    for (char& c : word) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    std::size_t rest = i;
    while (rest < arg.size() && (arg[rest] == ' ' || arg[rest] == '\t')) ++rest;
    std::string tail = arg.substr(rest);

    if (word == "stop" || word == "end" || word == "cancel" || word == "停止" || word == "结束" ||
        word == "停止导航") {
        q.action = MapsAction::stop;
        return q;
    }
    // English action words and the Chinese ones ("导航", "去", "路线", "步行", "驾车").
    const bool route_word = word == "route" || word == "navigate" || word == "nav" || word == "go" ||
                            word == "walk" || word == "walking" || word == "drive" || word == "driving" ||
                            word == "去" || word == "导航" || word == "路线" || word == "步行" ||
                            word == "走路" || word == "驾车" || word == "开车";
    if (!route_word) return q;
    q.action = MapsAction::route;
    q.destination = tail;
    if (word == "drive" || word == "driving" || word == "驾车" || word == "开车") q.mode = "driving";
    return q;
}

std::string PhoneMapsTool::call(const std::string& arg, std::size_t cap) {
    const MapsQuery q = parse_maps_arg(arg);
    if (q.action == MapsAction::stop) {
        NavGuideMsg guide;
        guide.turn = "straight";
        guide.active = false;
        const std::string frame = nav_guide_frame(guide);
        if (sink_) sink_(frame);
        // Drop any route still being planned, so its service slot is freed.
        if (request_ != 0) service_.cancel_route(request_);
        request_ = 0;
        dest_.clear();
        return "已结束导航";
    }
    if (q.action == MapsAction::none || q.destination.empty()) {
        return "用法：route <目的地>|drive <目的地>|stop";
    }
    MapRouteRequest request;
    request.destination = q.destination;
    request.mode = q.mode;
    // The phone's own fix is the origin: it decides the region (and so the SDK)
    // and keeps the route's datum consistent with the fixes that follow.
    if (fix_) {
        double lat = 0, lon = 0;
        if (fix_(lat, lon)) {
            request.origin_lat = lat;
            request.origin_lon = lon;
            request.has_origin = true;
        }
    }
    // A new destination replaces the one in flight: cancel it first, or its
    // service slot stays taken (poll_route, which frees it, is never called).
    if (request_ != 0) service_.cancel_route(request_);
    request_ = 0;
    RequestId id = 0;
    if (!service_.request_route(request, id)) {
        return "地图服务不可用";
    }
    request_ = id;
    dest_ = q.destination;
    const MapProvider provider = service_.provider_of(id);
    const std::string via = service_.provider_description(provider);
    std::string reply = "正在规划到" + q.destination + "的路线（" + via + "），算好后同步到眼镜";
    return reply.substr(0, utf8_cut(reply, cap));
}

std::size_t PhoneMapsTool::pump() {
    if (request_ == 0) return 0;
    MapRouteResult result;
    const PollStatus status = service_.poll_route(request_, result);
    if (status == PollStatus::pending) return 0;
    request_ = 0;
    if (status != PollStatus::ready || !result.error.empty()) {
        // Tell the glasses guidance stopped, naming the provider that failed.
        if (sink_) {
            NavGuideMsg guide;
            guide.turn = "straight";
            guide.dest = dest_;
            guide.active = false;
            guide.source = map_provider_id(result.provider);
            sink_(nav_guide_frame(guide));
        }
        return 1;
    }
    if (sink_) sink_(nav_route_frame(result.route));
    // A guidance card for the turn the route starts with, so the glasses show
    // something the instant the route lands (the SoC keeps it updated after).
    if (sink_ && !result.route.steps.empty()) {
        const NavStepMsg& step = result.route.steps.front();
        NavGuideMsg guide;
        guide.turn = step.turn.empty() ? "straight" : step.turn;
        guide.meters = step.meters;
        guide.street = step.street;
        guide.dest = result.route.dest;
        guide.source = map_provider_id(result.provider);
        guide.active = true;
        sink_(nav_guide_frame(guide));
    }
    return 1;
}

}  // namespace agent::link
