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

// What a provider returns: the link's own route messages (usually more than
// one -- the wearer picks) plus what the service needs to keep together (the
// coordinate system, so fixes can be matched). A provider that finds only one
// route returns one.
struct MapRouteResult {
    MapProvider provider = MapProvider::none;
    // GCJ-02 (amap) or WGS-84 (google): which datum the routes' origin and
    // coordinates are in, so a later fix is converted before to_local().
    bool gcj02 = false;
    // Planned routes, best first, at most kMaxRouteOptions. Empty on failure
    // (error says why).
    std::vector<NavRouteMsg> routes;
    std::string error;  // non-empty means no route (routes is then empty)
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
//
// This is the phone's whole navigation capability, projected to the glasses,
// which run no map at all (the SoC and MCU are out of this). The lifecycle:
//
//   call("route 星巴克")   plan -> alternatives offered to the glasses
//                                        (nav_routes); the wearer picks
//   choose(index)          the pick (a nav_choose frame) -> the full route
//                                        (nav_route) and the session begins
//   pump(now_ms)           the session: an adaptive-cadence nav_fix (position
//                          + the actual distance along the route, map-matched
//                          from the phone's GPS), a nav_guide when the next
//                          turn changes, and a fresh nav_route when the wearer
//                          leaves the route (re-planning). Arrival and "stop"
//                          end it with an inactive nav_guide.
//
// Everything is asynchronous and non-blocking, per the core's contract
// (docs/porting.md §2): call() and choose() return at once and never wait on
// the SDK; pump() advances one tick and pushes whatever is due.
class PhoneMapsTool {
public:
    // sink receives frames for the glasses (nav_routes / nav_route / nav_fix /
    // nav_guide); the caller sends them over the link. Never called from call().
    using Sink = std::function<void(const std::string& frame)>;
    // The phone's latest fix (GPS). The position decides the region (AMap
    // inside China, Google outside), so a route cannot pick the right SDK
    // without it; heading and speed drive the session's cadence and the
    // re-plan decision. has_position false means "no fix yet" -- the request
    // then carries no origin and the provider geocodes and fills it.
    struct PhoneFix {
        double lat = 0, lon = 0;
        float heading_deg = 0;
        float speed_kmh = 0;
        bool has_position = false;
    };
    using Fix = std::function<PhoneFix()>;

    PhoneMapsTool(MapService& service, Sink sink, Fix fix = {})
        : service_(service), sink_(std::move(sink)), fix_(std::move(fix)) {}

    // Handles one call: parses it, starts or stops navigation, and returns the
    // reply for the model, in at most cap bytes (kTextCapacity = 192), never
    // cutting a UTF-8 character. Planning finishes later; pump() pushes the
    // alternatives or the failure. Synchronous and bounded -- never waits.
    std::string call(const std::string& arg, std::size_t cap);

    // The wearer's answer to the alternatives list: pick index, or go=false to
    // cancel. Returns a short line for the log (and the phone's own reply). A
    // pick that arrives when nothing is waiting is ignored ("没有待选的路线").
    std::string choose(const NavChooseMsg& pick);

    // Advances the session and pushes due frames. now_ms is the phone's clock
    // (a monotonic millisecond count); the tool uses it for the adaptive fix
    // cadence and the re-plan / arrival decisions, and never reads a clock
    // itself. Owner thread; returns the number of frames pushed. Call it from
    // the phone's loop, next to the link pump.
    std::size_t pump(std::uint64_t now_ms);

    // True while a route is chosen and being guided (the session is running).
    bool navigating() const { return state_ == SessionState::running; }
    // True while alternatives are on the glasses, waiting for the wearer.
    bool choosing() const { return state_ == SessionState::choosing; }
    // True while a plan request is in flight with the provider.
    bool planning() const { return state_ == SessionState::planning; }
    // The route being followed (empty when idle): the origin, line and steps
    // as the glasses got them. For a phone-side driver that must follow the
    // same geometry (the simulator's GPS stand-in), so it walks the line the
    // session maps fixes onto.
    const NavRouteMsg& route() const { return route_; }
    // The datum of route(): true when it came from AMap (GCJ-02). A fix is
    // converted to this before map-matching (the same flag the session uses).
    bool route_gcj02() const { return gcj02_; }

private:
    enum class SessionState : std::uint8_t { idle, planning, choosing, running };

    // Sends the inactive guide that ends guidance on the glasses.
    void end_guidance(const char* turn);
    // Starts the chosen route (index into alternatives_) and the session;
    // returns the number of frames pushed (the route, then the first card).
    std::size_t begin_route(std::size_t index, std::uint64_t now_ms);
    // Pushes a nav_guide for the turn the session is now approaching.
    void push_guide(const char* turn, int meters, const std::string& street, bool active);
    // Starts a fresh plan from where the wearer now is (off the route).
    void request_replan();

    MapService& service_;
    Sink sink_;
    Fix fix_;

    SessionState state_ = SessionState::idle;
    RequestId request_ = 0;         // the plan in flight (planning state)
    bool replanning_ = false;       // the in-flight plan replaces a running one
    MapProvider provider_ = MapProvider::none;  // the SDK serving this session
    std::string dest_;
    std::string mode_ = "walking";
    bool gcj02_ = false;
    std::vector<NavRouteMsg> alternatives_;  // offered, best first
    NavRouteMsg route_;             // the chosen, running route
    double along_m_ = 0;            // map-matched distance walked (the truth)
    int off_route_count_ = 0;       // consecutive fixes off the route
    std::size_t guide_leg_ = 0;     // the leg the glasses were last told about
    int guide_bucket_ = -1;         // ... and the 50 m distance bucket
    std::uint64_t next_fix_ = 0;    // the next adaptive fix is due
    std::uint64_t choose_deadline_ = 0;
};

// How often the phone pushes a position fix at a given speed: roughly every
// kFixSpacingM of travel, so fast movement is tracked closely and a walker or
// a stopped wearer costs few frames. Clamped to [kFixMinMs, kFixMaxMs]. Pure
// and tested (0 speed -> the slow heartbeat).
std::uint32_t fix_interval_ms(float speed_kmh);

// The session's decisions, as constants a test can name.
constexpr double kFixSpacingM = 6.0;     // one fix per this many metres travelled
constexpr std::uint32_t kFixMinMs = 1000;
constexpr std::uint32_t kFixMaxMs = 15000;  // stopped: a slow heartbeat
constexpr double kOffRouteM = 40.0;         // past this, a fix counts as off-route
constexpr int kOffRouteFixes = 3;           // ... this many in a row re-plans
constexpr double kArriveM = 15.0;           // within this of the end, arrived
constexpr std::uint64_t kChooseTimeoutMs = 30000;  // no pick: start the best route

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
