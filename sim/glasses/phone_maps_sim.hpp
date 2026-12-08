#pragma once

// The simulated phone's maps session: a real PhoneMapsTool over a
// deterministic MockMapProvider, with a RouteWalker standing in for the
// phone's GPS. It is the same service code a device runs
// (platform/link/map_service.{hpp,cpp}); only the SDK behind IMapProvider is
// mocked, and only the GPS is a stand-in. Every frame it pushes is the link's
// own JSON, so the glasses decode it exactly as they decode a linked phone's.
//
// This replaces the simulator's old built-in drivers: the fabricated
// phone_nav() that invented fixes in-process, and the canned 420 m route. The
// navigation the wearer sees now comes from the same session a product phone
// runs -- plan, alternatives, the wearer's pick, adaptive-cadence fixes with
// map-matched progress, off-route re-planning, arrival.

#include "mock_map.hpp"
#include "nav_link.hpp"

#include <cstdint>
#include <functional>
#include <string>

namespace agent::glasses {

class PhoneMapSession {
public:
    struct Config {
        bool amap = true;              // an AMap stand-in is configured
        bool google = true;            // ... and a Google one (region fallback)
        std::size_t alternatives = 2;  // routes offered per plan
    };
    // sink receives each frame (nav_routes / nav_route / nav_fix / nav_guide)
    // as the link would carry it; the simulator decodes and delivers it to the
    // same remote_nav_* entry points a linked phone's frames take.
    using Sink = std::function<void(const std::string& frame)>;

    PhoneMapSession(Config config, Sink sink);

    // The glasses ask for a route: the reply line the model would get, exactly
    // as PhoneMapsTool::call() answers it ("正在规划到…的路线（高德（模拟））…").
    std::string route(const std::string& dest, const std::string& mode = "walking");
    // End navigation ("结束导航"); an inactive guide ends it on the glasses.
    std::string stop();
    // The wearer's pick from the chooser (the nav_choose frame's contents).
    std::string choose(const link::NavChooseMsg& pick) { return tool_.choose(pick); }

    // The phone's loop: advance the GPS stand-in by the current speed, then let
    // the tool push whatever is due. now_ms is the simulator's clock. speed_kmh
    // < 0 (unknown) walks at the product default so a run without an IMU
    // script still moves, as the old phone_nav() did.
    void tick(std::uint64_t now_ms, float speed_kmh);

    bool navigating() const { return tool_.navigating(); }
    bool choosing() const { return tool_.choosing(); }
    // The phone's latest fix (where the wearer is), for the report and tests.
    link::PhoneMapsTool::PhoneFix fix() const { return walker_.fix(); }

private:
    void adopt_route();  // point the walker at the session's current route

    link::MockMapProvider amap_;
    link::MockMapProvider google_;
    link::MapService service_;
    link::RouteWalker walker_;
    link::PhoneMapsTool tool_;
    Sink sink_;
    link::NavRouteMsg followed_;  // the route the walker is on (re-plan watch)
    bool started_ = false;
    std::uint64_t last_ms_ = 0;
};

}  // namespace agent::glasses
