#pragma once

// The phone's maps tool (phone_maps): a headless map service that chooses a
// provider by the device's region, asks it for a route, and hands the result
// to the glasses over nav_link's messages.
//
// This is the phone's tool and its backing, not a core service: the UI and
// the map live on the glasses (the MCU draws the route line and the turn
// card, docs/hud-ui.md), and the provider is a native mobile SDK, so both the
// SDK and this code stay on the phone. The shape matches phone_lookup
// (platform/link/phone_lookup.hpp): a tool face the model calls (kPhoneMapsTool,
// parse_maps_arg, a <=192-byte reply) over an interface the platform fills in
// (IMapProvider -- iOS: Objective-C++ over AMap / GoogleMaps; Android: Kotlin
// over com.amap.api / GMS). The SDKs must not enter the dependency-free core
// (docs/porting.md); MapService and the helpers below are the portable,
// host-testable part a platform adapter plugs into.
//
// Region switch: mainland China uses AMap (GCJ-02), everywhere else uses
// Google Maps (WGS-84). The decision is made from the phone's coordinates --
// a coarse bounding box over China -- not from the SDK being present, so a
// device that has only one configured still works: if the chosen provider is
// unavailable the other is used (and the choice is reported). The two never
// run at once.
//
// Coordinate systems differ: AMap returns GCJ-02, Google WGS-84. A route is
// normalised to local meters from its own origin (nav_link.hpp to_local), so
// the glasses never see either datum; only the origin the glasses might show
// as a name is kept. When a WGS-84 fix (the phone's GPS) is mixed with a
// GCJ-02 route the origins disagree by up to ~500 m, so the adapter must keep
// one datum per route (a fix is converted to the route's datum before
// to_local()). MapRouteResult.gcj02 records which datum a route is in.

#include "agent/platform.hpp"
#include "nav_link.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace agent::link {

// Which maps SDK backs a request.
enum class MapProvider : std::uint8_t {
    none,    // No provider configured or reachable.
    amap,    // AMap / 高德 (mainland China, GCJ-02).
    google,  // Google Maps (elsewhere, WGS-84).
};

const char* map_provider_id(MapProvider provider) noexcept;
bool parse_map_provider(const std::string& id, MapProvider& provider) noexcept;

// A route request the phone resolves: where to go, optionally from where.
// The origin is left 0,0 to mean "the device's current position" (the provider
// fills it); a real origin is for planning from somewhere else.
struct MapRouteRequest {
    std::string destination;  // free text ("星巴克") or "lat,lon"
    double origin_lat = 0, origin_lon = 0;
    bool has_origin = false;
    // Walking by default: the glasses guide a walker. ("walking" | "driving" |
    // "transit" | "cycling", provider-mapped.)
    std::string mode = "walking";
    std::string language;  // preferred turn-instruction language, e.g. "zh-CN"
};

// What a provider returns: the link's own route message plus what the service
// needs to keep together (the coordinate system, so fixes can be matched).
struct MapRouteResult {
    MapProvider provider = MapProvider::none;
    // GCJ-02 (amap) or WGS-84 (google): which datum the route's origin and
    // coordinates are in, so a later fix is converted before to_local().
    bool gcj02 = false;
    NavRouteMsg route;
    std::string error;  // non-empty means no route (route is then empty)
};

// One maps SDK. Implemented by a platform adapter (iOS: Objective-C++ over
// AMap / GoogleMaps; Android: Kotlin over com.amap.api / GMS). submit() starts
// the work and returns at once; poll() advances it without blocking and
// reports ready / failed once, then the slot is free. Per the core's async
// contract (docs/porting.md §2): submit copies its input, poll writes a
// caller-owned result.
class IMapProvider {
public:
    virtual ~IMapProvider() = default;
    virtual MapProvider kind() const noexcept = 0;
    // A short description for logs and the settings screen ("高德", "Google Maps").
    virtual const char* description() const noexcept = 0;
    // Whether the SDK is configured (key present, SDK linked). A provider that
    // is not configured never gets submit()ed.
    virtual bool available() const noexcept = 0;

    virtual bool submit(const MapRouteRequest& request, RequestId& id) noexcept = 0;
    // PollStatus::ready with a filled result, pending, or failed (the result's
    // error says why). Never blocks.
    virtual PollStatus poll(RequestId id, MapRouteResult& result) noexcept = 0;
    virtual void cancel(RequestId id) noexcept = 0;
};

// The service: holds both providers (either may be null), picks by region, and
// turns the answer into the frames the glasses already understand.
class MapService {
public:
    // amap: mainland provider (may be null). google: the other (may be null).
    MapService(IMapProvider* amap, IMapProvider* google) : amap_(amap), google_(google) {}

    // The provider for a position: mainland China -> amap, else google. Falls
    // back to the other when the chosen one is null or unavailable; none when
    // neither can serve. Deterministic and side-effect free.
    MapProvider provider_for_position(double lat, double lon) const;
    // Which provider would handle this position, for a UI/log. Same as above.
    const char* provider_description(MapProvider provider) const;

    // Starts a route request. On success, id is set and the caller polls
    // poll_route() until ready or failed. The result already carries the local
    // coordinate line (simplified) and the turn steps, ready to send as
    // NavRouteMsg. The origin, if the request had none, is the provider's
    // current fix.
    bool request_route(const MapRouteRequest& request, RequestId& id);

    // Advances a route request. ready: result is filled (check result.error);
    // pending: call again; failed: the provider itself failed (result.error
    // says why, result.provider is the one that was tried).
    PollStatus poll_route(RequestId id, MapRouteResult& result);

    // Drops a request (the wearer cancelled).
    void cancel_route(RequestId id);

    // The provider a request used, for the reply's source label.
    MapProvider provider_of(RequestId id) const;

private:
    struct Job {
        bool active = false;
        RequestId id = 0;  // the service's own id (the caller's handle)
        MapProvider provider = MapProvider::none;
        IMapProvider* impl = nullptr;
        RequestId inner = 0;  // the provider's id for this request
    };
    static constexpr std::size_t kSlots = 4;
    Job* find(RequestId id) noexcept;
    Job* take_slot() noexcept;
    IMapProvider* pick(MapProvider provider) const;
    RequestId fresh_id() noexcept;

    IMapProvider* amap_ = nullptr;
    IMapProvider* google_ = nullptr;
    Job jobs_[kSlots];
    RequestId next_id_ = 1;
};

// --- The tool the model calls (phone_maps) ---------------------------------
//
// Same shape as phone_lookup: one tool, the first word of the argument selects
// the action, the answer is a short line. But a route is not a value to return
// -- it is a message for the glasses -- so this face starts the work and pushes
// the finished NavRouteMsg through a sink (the phone's link to the glasses),
// rather than returning it. call() answers the model at once; pump() advances
// in-flight work and pushes whatever is ready, from the phone's own loop. That
// keeps the core's non-blocking contract (docs/porting.md §2): submit returns
// at once, poll never blocks.

constexpr const char* kPhoneMapsTool = "phone_maps";
// Within kToolDescriptionCapacity (128 bytes) / kToolArgHintCapacity (64).
constexpr const char* kPhoneMapsDescription = "规划步行或驾车路线并同步到眼镜的导航界面";
constexpr const char* kPhoneMapsHint = "route,drive,walk,stop";

enum class MapsAction : std::uint8_t {
    none,   // Unrecognised: the reply explains the usage.
    route,  // Plan a route and send it to the glasses.
    stop,   // End navigation (send a "not active" guide message).
};

struct MapsQuery {
    MapsAction action = MapsAction::none;
    std::string destination;    // route: free text ("星巴克") or "lat,lon"
    std::string mode = "walking";  // walking | driving
};
// "route 星巴克" / "导航 星巴克" / "walk 星巴克" / "drive 公司" / "stop" / "停止导航".
// An empty or unknown first word yields action none.
MapsQuery parse_maps_arg(const std::string& arg);

// One phone_maps call, wired to a MapService, the phone's position and the
// glasses' link.
class PhoneMapsTool {
public:
    // sink receives finished frames for the glasses (nav_route / nav_guide);
    // the caller sends them over the link. Never called from call().
    using Sink = std::function<void(const std::string& frame)>;
    // The phone's latest fix (GPS), for the origin of a route. It also decides
    // the region (AMap inside China, Google outside), so without it a route
    // cannot pick the right SDK. False means "no fix yet" -- the request then
    // carries no origin and the provider geocodes the destination and fills it.
    using Fix = std::function<bool(double& lat, double& lon)>;

    PhoneMapsTool(MapService& service, Sink sink, Fix fix = {})
        : service_(service), sink_(std::move(sink)), fix_(std::move(fix)) {}

    // Handles one call: parses it, starts or stops navigation, and returns the
    // reply for the model, in at most cap bytes (kTextCapacity = 192), never
    // cutting a UTF-8 character. A started route finishes later; pump() pushes
    // it. Synchronous and bounded -- it never waits on the provider.
    std::string call(const std::string& arg, std::size_t cap);

    // Advances in-flight requests and pushes finished ones through the sink.
    // Owner thread; returns the number of frames pushed. Call it from the
    // phone's loop, next to the link pump.
    std::size_t pump();

    bool navigating() const { return request_ != 0; }

private:
    MapService& service_;
    Sink sink_;
    Fix fix_;
    RequestId request_ = 0;  // 0: no route in flight.
    std::string dest_;       // the destination the in-flight route was for.
};

// A position fix for the glasses: the phone's latitude / longitude as local
// meters around the route's origin (nav_link.hpp NavFixMsg). The fix and the
// origin must share a datum -- the adapter converts a WGS-84 GPS fix to GCJ-02
// when the route is AMap's (MapRouteResult.gcj02). This is how "定位同步到眼镜"
// is done: the phone pushes a small fix, the glasses draw the mark.
NavFixMsg fix_from_latlon(double lat, double lon, double origin_lat, double origin_lon,
                          float heading_deg = 0, float speed_kmh = 0);

// --- Region and coordinate helpers (pure, tested on the host) --------------

// Whether a coordinate is in mainland China, by a coarse bounding box (the
// same one navigation SDKs use to pick a datum). This decides AMap vs Google.
bool in_mainland_china(double lat, double lon);

// WGS-84 <-> GCJ-02 (the datum shift Chinese map data applies). Standard
// public-domain algorithm; accurate to a few meters, which is all the glasses
// need. out_of_china leaves the point unchanged (the shift only applies inside
// China). Round-trips: gcj02_to_wgs84(wgs84_to_gcj02(p)) is within ~1 m.
void wgs84_to_gcj02(double lat, double lon, double& out_lat, double& out_lon);
void gcj02_to_wgs84(double lat, double lon, double& out_lat, double& out_lon);

// A "lat,lon" destination ("31.2367,121.4805") parses into out_lat/out_lon.
// Free-text destinations return false (the provider geocodes them).
bool parse_latlon(const std::string& text, double& out_lat, double& out_lon);

// Builds the link's route message from a provider's raw answer: an origin, a
// polyline (in the route's datum), turn steps and points of interest. The line
// is converted to local meters around the origin and simplified. gcj02 says
// the inputs are in GCJ-02 (kept as a flag in the result, the numbers become
// local either way). This is the one place a provider's answer becomes the
// link's shape, so every provider goes through it.
NavRouteMsg build_route_msg(const std::string& destination, double origin_lat, double origin_lon,
                            const std::vector<std::pair<double, double>>& line_latlon,
                            const std::vector<NavStepMsg>& steps,
                            const std::vector<std::pair<std::string, std::pair<double, double>>>& pois,
                            double simplify_tolerance_m = 2.0);

}  // namespace agent::link
