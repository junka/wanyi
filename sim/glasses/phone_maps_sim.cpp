#include "phone_maps_sim.hpp"

#include <cmath>

namespace agent::glasses {
namespace {

// A run without an IMU script still moves, as the old phone driver did.
constexpr float kDefaultWalkKmh = 4.0f;

// A route's identity, to notice when a re-plan swaps in a fresh one (its
// origin is where the wearer now is, so the walker must be re-seated).
bool same_route(const link::NavRouteMsg& a, const link::NavRouteMsg& b) {
    return a.origin_lat == b.origin_lat && a.origin_lon == b.origin_lon && a.line.size() == b.line.size();
}

}  // namespace

PhoneMapSession::PhoneMapSession(Config config, Sink sink)
    : amap_(link::MapProvider::amap, config.amap),
      google_(link::MapProvider::google, config.google),
      service_(&amap_, &google_),
      tool_(service_, [this](const std::string& frame) { if (sink_) sink_(frame); },
            [this] { return walker_.fix(); }),
      sink_(std::move(sink)) {
    amap_.set_alternatives(config.alternatives);
    google_.set_alternatives(config.alternatives);
}

std::string PhoneMapSession::route(const std::string& dest, const std::string& mode) {
    // "route <dest>" plus the mode word, so parse_maps_arg picks walking /
    // driving exactly as the model's argument would.
    const std::string arg = (mode == "driving" ? "drive " : "route ") + dest;
    return tool_.call(arg, 192);
}

std::string PhoneMapSession::stop() { return tool_.call("stop", 192); }

void PhoneMapSession::adopt_route() {
    walker_.set_route(tool_.route(), tool_.route_gcj02());
    followed_ = tool_.route();
    started_ = true;
}

void PhoneMapSession::tick(std::uint64_t now_ms, float speed_kmh) {
    const bool running = tool_.navigating();
    // The GPS stand-in follows the route the session is following. It is only
    // meaningful while navigating, so (re)point it whenever a session starts or
    // a re-plan swaps the route out from under it.
    if (running && (!started_ || !same_route(followed_, tool_.route()))) adopt_route();
    if (!running) started_ = false;
    if (running && last_ms_ != 0 && now_ms > last_ms_) {
        const float kmh = speed_kmh > 0.5f ? speed_kmh : kDefaultWalkKmh;
        walker_.advance(kmh, now_ms - last_ms_);
    }
    last_ms_ = now_ms;
    tool_.pump(now_ms);
}

}  // namespace agent::glasses
