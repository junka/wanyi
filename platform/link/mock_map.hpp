#pragma once

// A deterministic IMapProvider for the host: the stand-in for AMap / Google
// Maps when no SDK is linked (unit tests, the simulator's phone). It is a
// verification adapter like platform/linux/realtime_loopback.hpp -- not a
// product code path -- and says so: description() names the mock. It is built
// as agent_link_mock (demo/tests only), never linked into the phone-side
// agent_link or the port libraries.
//
// It plans a fixed street-grid route to any destination: go north, turn, go
// along, arrive. The geometry is built so the line length equals the sum of
// the turn steps, which is what the glasses' nav_view (hud_ui.cpp) and the
// link's route_summary() assume. The datum matches a real provider's: amap
// returns GCJ-02, google returns WGS-84 (map_service.hpp), so the session's
// fix-to-route conversion is exercised for real.
//
// At most kMaxRouteOptions routes come back, best first; the first is the
// shortest. Set how many with set_alternatives() (1 means "not a choice",
// the single-route shortcut). set_latency() holds the answer for a few polls
// so the async contract is exercised (submit returns at once, poll pending
// then ready).

#include "map_service.hpp"

#include <cstddef>
#include <string>
#include <vector>

namespace agent::link {

class MockMapProvider final : public IMapProvider {
public:
    // kind: amap (GCJ-02, description "高德（模拟）") or google (WGS-84,
    // "Google Maps（模拟）"). available false models an unconfigured SDK: it
    // never gets submit()ed and forces the region fallback.
    explicit MockMapProvider(MapProvider kind, bool available = true);

    MapProvider kind() const noexcept override { return kind_; }
    const char* description() const noexcept override;
    bool available() const noexcept override { return available_; }

    bool submit(const MapRouteRequest& request, RequestId& id) noexcept override;
    PollStatus poll(RequestId id, MapRouteResult& result) noexcept override;
    void cancel(RequestId id) noexcept override;

    // How many alternatives poll() returns (clamped to [1, kMaxRouteOptions]).
    void set_alternatives(std::size_t count) { alternatives_ = count; }
    void set_available(bool available) noexcept { available_ = available; }
    // Hold the answer for this many polls (0: ready at the first poll).
    void set_latency(std::size_t polls) { latency_ = polls; }

    const MapRouteRequest& last_request() const noexcept { return last_; }
    std::size_t waits() const noexcept { return waits_; }
    std::size_t cancels() const noexcept { return cancels_; }

private:
    MapProvider kind_;
    const char* desc_;
    bool available_;
    std::size_t alternatives_ = 2;  // a real SDK offers more than one
    std::size_t latency_ = 0;

    MapRouteRequest last_;
    bool active_ = false;
    RequestId next_id_ = 0;
    std::size_t remaining_ = 0;
    std::size_t waits_ = 0;
    std::size_t cancels_ = 0;
};

// The phone's GPS following a planned route, for runs without a device: a
// deterministic walker that reports where the phone is (WGS-84) as it moves
// along the route at a speed. This is the fix source PhoneMapsTool::fix() is
// wired to, so its adaptive cadence, map-matched progress and re-planning run
// on real geometry. The route's own datum is honoured: a fix is reported in
// WGS-84 (what the phone's GPS gives) whatever datum the route is in, so the
// session's conversion has something to convert.
//
// The phone has GPS before any route exists (its position picks the region and
// is the plan's origin), so fix() reports a position from construction on, at
// home until set_route() seats the walker on a route.
class RouteWalker {
public:
    RouteWalker(double home_lat = 31.2367, double home_lon = 121.4805)
        : lat_(home_lat), lon_(home_lon) {}

    // The route being followed and whether it is in GCJ-02 (MapRouteResult).
    // Seats the walker at the route's start (it stands where the plan began).
    void set_route(const NavRouteMsg& route, bool gcj02);
    // Where the wearer is now, and what heading they are going.
    PhoneMapsTool::PhoneFix fix() const;
    // Meters along the route so far (0 before a route, or on the line).
    double along_m() const { return along_m_; }
    // True once the walker is within 0.5 m of the end (nothing to walk to).
    bool finished() const;

    // Moves the walker along the route by speed/3.6*dt seconds, never past the
    // end. Before a route is set, or off it, it stays at home.
    void advance(float speed_kmh, std::uint64_t dt_ms);
    // Puts the walker at a given distance along the route (a test placing the
    // wearer).
    void seek(double along_m);
    // A deliberate detour: report a position this far to the side of the
    // route, so the session sees an off-route fix. 0 is back on the line.
    void set_side_m(double side_m) { side_m_ = side_m; }

private:
    void seat();  // recompute the reported position from along_m_ / side_m_

    NavRouteMsg route_;
    bool gcj02_ = false;
    bool has_ = false;
    double along_m_ = 0;
    double side_m_ = 0;
    float speed_kmh_ = 4.5f;  // the speed fix() reports (set by advance)
    double lat_ = 0, lon_ = 0;  // the reported WGS-84 position
};

}  // namespace agent::link
