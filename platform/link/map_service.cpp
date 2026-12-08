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

std::uint32_t fix_interval_ms(float speed_kmh) {
    if (!(speed_kmh > 0.5f)) return kFixMaxMs;  // stopped or unknown: the heartbeat
    const double mps = static_cast<double>(speed_kmh) / 3.6;
    const double ms = kFixSpacingM / mps * 1000.0;
    if (ms < static_cast<double>(kFixMinMs)) return kFixMinMs;
    if (ms > static_cast<double>(kFixMaxMs)) return kFixMaxMs;
    return static_cast<std::uint32_t>(ms + 0.5);
}

void PhoneMapsTool::end_guidance(const char* turn) {
    if (!sink_) return;
    NavGuideMsg guide;
    guide.turn = turn;
    guide.dest = dest_;
    guide.source = map_provider_id(provider_);
    guide.active = false;
    sink_(nav_guide_frame(guide));
}

void PhoneMapsTool::push_guide(const char* turn, int meters, const std::string& street, bool active) {
    if (!sink_) return;
    NavGuideMsg guide;
    guide.turn = turn;
    guide.meters = meters;
    guide.street = street;
    guide.dest = dest_;
    guide.source = map_provider_id(provider_);
    guide.active = active;
    if (active && !route_.line.empty()) {
        const double left = route_length(route_) - along_m_;
        guide.remain_meters = left > 0 ? static_cast<int>(left + 0.5) : 0;
        if (route_.seconds > 0 && route_length(route_) > 1) {
            guide.remain_seconds = static_cast<int>(route_.seconds * left / route_length(route_) + 0.5);
        }
    }
    sink_(nav_guide_frame(guide));
}

std::size_t PhoneMapsTool::begin_route(std::size_t index, std::uint64_t now_ms) {
    if (index >= alternatives_.size()) index = 0;
    route_ = alternatives_[index];
    alternatives_.clear();
    state_ = SessionState::running;
    replanning_ = false;
    along_m_ = 0;
    off_route_count_ = 0;
    guide_leg_ = 0;
    guide_bucket_ = -1;
    next_fix_ = now_ms;  // the first fix goes out at once
    std::size_t pushed = 0;
    if (sink_) {
        sink_(nav_route_frame(route_));
        ++pushed;
    }
    // The first turn card, so the glasses show something the instant the route
    // lands rather than waiting for the first fix. Step 0 is "straight, 0 m"
    // (the start), so the card names the street ahead: step 1's turn.
    if (route_.steps.size() >= 2) {
        const NavStepMsg& step = route_.steps[1];
        guide_leg_ = 1;
        guide_bucket_ = step.meters / 50;
        push_guide(step.turn.empty() ? "straight" : step.turn.c_str(), step.meters, step.street, true);
        ++pushed;
    } else if (!route_.steps.empty()) {
        guide_leg_ = 1;
        const NavStepMsg& step = route_.steps.front();
        push_guide(step.turn.empty() ? "straight" : step.turn.c_str(), step.meters, step.street, true);
        ++pushed;
    }
    return pushed;
}

void PhoneMapsTool::request_replan() {
    MapRouteRequest request;
    request.destination = dest_;
    request.mode = mode_;
    const PhoneFix fix = fix_ ? fix_() : PhoneFix{};
    if (fix.has_position) {
        request.origin_lat = fix.lat;
        request.origin_lon = fix.lon;
        request.has_origin = true;
    }
    RequestId id = 0;
    if (!service_.request_route(request, id)) return;  // keep the old route, try again next fix
    request_ = id;
    replanning_ = true;
    off_route_count_ = 0;
}

std::string PhoneMapsTool::call(const std::string& arg, std::size_t cap) {
    const MapsQuery q = parse_maps_arg(arg);
    if (q.action == MapsAction::stop) {
        end_guidance("straight");
        if (request_ != 0) service_.cancel_route(request_);
        request_ = 0;
        alternatives_.clear();
        state_ = SessionState::idle;
        replanning_ = false;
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
    const PhoneFix fix = fix_ ? fix_() : PhoneFix{};
    if (fix.has_position) {
        request.origin_lat = fix.lat;
        request.origin_lon = fix.lon;
        request.has_origin = true;
    }
    // A new destination replaces whatever was in flight or running: cancel the
    // old plan so its service slot is freed (poll_route, which frees it, is
    // never called once we forget the id).
    if (request_ != 0) service_.cancel_route(request_);
    request_ = 0;
    RequestId id = 0;
    if (!service_.request_route(request, id)) {
        return "地图服务不可用";
    }
    request_ = id;
    dest_ = q.destination;
    mode_ = q.mode;
    state_ = SessionState::planning;
    replanning_ = false;
    const std::string via = service_.provider_description(service_.provider_of(id));
    std::string reply = "正在规划到" + q.destination + "的路线（" + via + "），算好后同步到眼镜";
    return reply.substr(0, utf8_cut(reply, cap));
}

std::string PhoneMapsTool::choose(const NavChooseMsg& pick) {
    if (state_ != SessionState::choosing) return "没有待选的路线";
    if (!pick.go) {
        alternatives_.clear();
        state_ = SessionState::idle;
        end_guidance("straight");
        return "已取消导航";
    }
    if (pick.index < 0 || static_cast<std::size_t>(pick.index) >= alternatives_.size()) {
        return "没有这条路线";
    }
    // now_ms 0: the first fix is due at once, so the next pump pushes it.
    begin_route(static_cast<std::size_t>(pick.index), 0);
    return "开始导航";
}

std::size_t PhoneMapsTool::pump(std::uint64_t now_ms) {
    std::size_t pushed = 0;
    // 1. A plan in flight (the first one, or a re-plan after leaving the route).
    if (request_ != 0) {
        MapRouteResult result;
        const PollStatus status = service_.poll_route(request_, result);
        if (status != PollStatus::pending) {
            request_ = 0;
            if (status == PollStatus::ready && result.error.empty() && !result.routes.empty()) {
                provider_ = result.provider;
                gcj02_ = result.gcj02;
                if (replanning_) {
                    // Swap in the new route at the wearer's current position:
                    // its origin is where they are now, so progress restarts.
                    route_ = result.routes.front();
                    replanning_ = false;
                    along_m_ = 0;
                    off_route_count_ = 0;
                    guide_leg_ = 0;
                    guide_bucket_ = -1;
                    if (sink_) {
                        sink_(nav_route_frame(route_));
                        ++pushed;
                    }
                    next_fix_ = now_ms;
                } else {
                    alternatives_ = std::move(result.routes);
                    if (alternatives_.size() > kMaxRouteOptions) alternatives_.resize(kMaxRouteOptions);
                    // One route is not a choice: start it rather than showing a
                    // list of one and making the wearer pick or wait.
                    if (alternatives_.size() == 1) {
                        return pushed + begin_route(0, now_ms);
                    }
                    NavRoutesMsg list;
                    list.dest = dest_;
                    for (const NavRouteMsg& r : alternatives_) list.options.push_back(route_summary(r));
                    if (sink_) {
                        sink_(nav_routes_frame(list));
                        ++pushed;
                    }
                    state_ = SessionState::choosing;
                    choose_deadline_ = now_ms + kChooseTimeoutMs;
                    return pushed;
                }
            } else {
                // Planning failed. A re-plan just keeps the route being followed;
                // a first plan tells the glasses guidance is not coming.
                if (!replanning_) {
                    state_ = SessionState::idle;
                    dest_.clear();
                    end_guidance("straight");
                    ++pushed;
                }
                replanning_ = false;
            }
        }
    }
    // 2. No pick yet: after the timeout, go with the best route.
    if (state_ == SessionState::choosing && now_ms >= choose_deadline_) {
        pushed += begin_route(0, now_ms);
    }
    // 3. The running session: a fix on the adaptive cadence, and -- when the
    //    route has no line to draw -- a turn card as the next turn approaches.
    //    The position-based decisions (arrival, off-route counting) happen once
    //    per fix, not on every pump: pump runs on the phone's loop, far more
    //    often than the cadence, and "three fixes off the route" must mean
    //    three GPS samples, not three loop iterations.
    if (state_ != SessionState::running) return pushed;
    const PhoneFix fix = fix_ ? fix_() : PhoneFix{};
    const bool fix_due = now_ms >= next_fix_;
    float kmh = 0;
    // The fix and the route share a datum: convert the phone's WGS-84 GPS fix to
    // the route's datum (GCJ-02 for AMap) once, before anything uses it -- both
    // the map-matched progress below and the frame pushed to the glasses. Mixing
    // the two datums would put the glasses' position hundreds of metres off the
    // line (the ~500 m trap map_service.hpp warns about).
    double fix_lat = fix.lat, fix_lon = fix.lon;
    if (fix.has_position && gcj02_) wgs84_to_gcj02(fix.lat, fix.lon, fix_lat, fix_lon);
    const NavPoint at = fix.has_position
                            ? to_local(fix_lat, fix_lon, route_.origin_lat, route_.origin_lon)
                            : NavPoint{};
    if (fix.has_position && fix_due) {
        double off = 0;
        const double along = route_progress(route_, at, &off);
        along_m_ = along;
        kmh = fix.speed_kmh;
        // Arrived: end the session at the destination.
        if (route_length(route_) - along_m_ <= kArriveM) {
            push_guide("arrive", 0, std::string(), true);
            state_ = SessionState::idle;
            return pushed + 1;
        }
        // Off the route for a few fixes in a row: re-plan from where they are.
        if (off > kOffRouteM) {
            ++off_route_count_;
            if (off_route_count_ >= kOffRouteFixes && !replanning_ && request_ == 0) {
                request_replan();
            }
        } else {
            off_route_count_ = 0;
        }
        // The turn card, but only for a route with no line: with one, the
        // glasses dead-reckon from the fixes and draw the card (and the map)
        // themselves, so a guide from here would fight them.
        if (route_.line.size() < 2) {
            const std::size_t leg = guide_leg_ < route_.steps.size() ? guide_leg_ : route_.steps.size();
            // Same walk as the glasses' nav_view (hud_ui.cpp) so the two agree:
            // step i's turn is at the running sum of steps[1..i].meters, and the
            // leg is the first turn still ahead.
            std::size_t next = 1;
            double before = 0;
            for (; next < route_.steps.size(); ++next) {
                if (along_m_ < before + route_.steps[next].meters) break;
                before += route_.steps[next].meters;
            }
            if (next < route_.steps.size()) {
                const NavStepMsg& step = route_.steps[next];
                const int to_turn = static_cast<int>(before + step.meters - along_m_ + 0.5);
                const int bucket = to_turn <= 0 ? 0 : to_turn / 50;
                if (next != leg || bucket != guide_bucket_) {
                    guide_leg_ = next;
                    guide_bucket_ = bucket;
                    push_guide(step.turn.empty() ? "straight" : step.turn.c_str(), to_turn, step.street, true);
                    ++pushed;
                }
            }
        }
    }
    if (fix_due) {
        if (sink_) {
            // The frame carries the fix in the route's datum (already converted
            // above), so the glasses' mark lands on the line they drew.
            const NavFixMsg out = fix.has_position
                                      ? fix_from_latlon(fix_lat, fix_lon, route_.origin_lat, route_.origin_lon,
                                                        fix.heading_deg, fix.speed_kmh)
                                      : NavFixMsg{};
            sink_(nav_fix_frame(out));
            ++pushed;
        }
        next_fix_ = now_ms + fix_interval_ms(kmh);
    }
    return pushed;
}

}  // namespace agent::link
