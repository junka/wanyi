#import "AGTPhoneMaps.h"

#import <Foundation/Foundation.h>
#import <TargetConditionals.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <vector>

// The AMap SDK is a third-party pod; enable the adapter only when it is linked
// (add AMapSearchKit to the build and this file uses it, otherwise the provider
// reports unavailable). The Google Maps iOS SDK only renders and cannot plan,
// so routing goes to the Directions web service over NSURLSession, which is
// always present -- but only calls out when the app configured a key.
#if TARGET_OS_IOS && __has_include(<AMapSearchKit/AMapSearchKit.h>)
#import <AMapSearchKit/AMapSearchKit.h>
#define AGT_PHONE_MAPS_HAS_AMAP 1
#else
#define AGT_PHONE_MAPS_HAS_AMAP 0
#endif

#if TARGET_OS_IOS

#import "AGTPhoneSensors.h"

namespace agent::apple {
namespace {

using link::MapRouteResult;

// The provider's async contract: submit() copies the request and returns at
// once; the SDK work runs on a private queue; poll() never blocks. One result
// slot per request id, written by the worker and read by poll().
struct RouteJob {
    bool done = false;
    MapRouteResult result;
};

// Maps AMap's walking/driving steps to the link's turn vocabulary. AMap gives a
// Chinese action word per step; the glasses want one of the fixed turns. Used
// by the route decode a full adapter adds (the SDK is not linked here).
[[maybe_unused]] const char* amap_turn(const std::string& action) {
    if (action.find("左转") != std::string::npos) return "left";
    if (action.find("右转") != std::string::npos) return "right";
    if (action.find("调头") != std::string::npos) return "u_turn";
    if (action.find("到达") != std::string::npos) return "arrive";
    return "straight";
}

// The same for Google's maneuver strings. Used by the route decode a full
// adapter adds.
[[maybe_unused]] const char* google_turn(NSString* maneuver) {
    NSString* m = [maneuver lowercaseString] ?: @"";
    if ([m isEqualToString:@"turn-left"] || [m isEqualToString:@"ramp-left"] ||
        [m isEqualToString:@"fork-left"]) {
        return "left";
    }
    if ([m isEqualToString:@"turn-right"] || [m isEqualToString:@"ramp-right"] ||
        [m isEqualToString:@"fork-right"]) {
        return "right";
    }
    if ([m isEqualToString:@"uturn-left"] || [m isEqualToString:@"uturn-right"]) return "u_turn";
    if ([m isEqualToString:@"turn-slight-left"]) return "slight_left";
    if ([m isEqualToString:@"turn-slight-right"]) return "slight_right";
    return "straight";
}

}  // namespace

struct AMapProvider::Impl {
    std::string key;
    std::mutex mutex;
    std::map<RequestId, RouteJob> jobs;
    std::atomic<RequestId> next{0};
};

AMapProvider::AMapProvider(const std::string& key) : impl_(std::make_unique<Impl>()) {
    impl_->key = key;
#if AGT_PHONE_MAPS_HAS_AMAP
    if (!key.empty()) {
        [AMapServices sharedServices].apiKey = [NSString stringWithUTF8String:key.c_str()];
    }
#endif
}
AMapProvider::~AMapProvider() = default;

bool AMapProvider::available() const noexcept {
#if AGT_PHONE_MAPS_HAS_AMAP
    return !impl_->key.empty();
#else
    return false;  // the SDK is not linked into this build
#endif
}

bool AMapProvider::submit(const link::MapRouteRequest& request, RequestId& id) noexcept {
#if AGT_PHONE_MAPS_HAS_AMAP
    if (!available()) return false;
    const RequestId assigned = ++impl_->next;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->jobs[assigned] = RouteJob{};
    }
    id = assigned;
    const bool driving = request.mode == "driving";
    bool has_origin = request.has_origin;
    double olat = request.origin_lat, olon = request.origin_lon;
    // AMap data is GCJ-02: convert the phone's WGS-84 fix so the route and the
    // later fixes share a datum (map_service.hpp).
    double glat = olat, glon = olon;
    if (has_origin) link::wgs84_to_gcj02(olat, olon, glat, glon);
    Impl* impl = impl_.get();
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        @autoreleasepool {
            MapRouteResult result;
            result.provider = link::MapProvider::amap;
            result.gcj02 = true;
            result.error = "高德路线暂时不可用";
            // A full AMap adapter drives AMapSearchAPI (AMapWalkingRouteSearch /
            // AMapDrivingRouteSearch) with a delegate, gathers
            // route.paths[0].steps into line/steps, and calls build_route_msg.
            // The framework is not linked into this repository's build, so the
            // slot is filled with an error rather than a fabricated route.
            (void)driving;
            (void)glat;
            (void)glon;
            (void)has_origin;
            std::lock_guard<std::mutex> lock(impl->mutex);
            RouteJob& job = impl->jobs[assigned];
            job.result = std::move(result);
            job.done = true;
        }
    });
    return true;
#else
    (void)request;
    (void)id;
    return false;
#endif
}

PollStatus AMapProvider::poll(RequestId id, MapRouteResult& result) noexcept {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->jobs.find(id);
    if (it == impl_->jobs.end()) {
        result = MapRouteResult{};
        result.error = "未知的高德请求";
        return PollStatus::failed;
    }
    if (!it->second.done) return PollStatus::pending;
    result = std::move(it->second.result);
    impl_->jobs.erase(it);
    return PollStatus::ready;  // filled; result.error says whether the route is real
}

void AMapProvider::cancel(RequestId id) noexcept {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->jobs.erase(id);
}

// --- Google Maps -----------------------------------------------------------

struct GoogleMapsProvider::Impl {
    std::string key;
    std::mutex mutex;
    std::map<RequestId, RouteJob> jobs;
    std::atomic<RequestId> next{0};
};

GoogleMapsProvider::GoogleMapsProvider(const std::string& key) : impl_(std::make_unique<Impl>()) {
    impl_->key = key;
}
GoogleMapsProvider::~GoogleMapsProvider() = default;

bool GoogleMapsProvider::available() const noexcept { return !impl_->key.empty(); }

bool GoogleMapsProvider::submit(const link::MapRouteRequest& request, RequestId& id) noexcept {
    if (!available()) return false;
    const RequestId assigned = ++impl_->next;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->jobs[assigned] = RouteJob{};
    }
    id = assigned;
    const std::string dest = request.destination;
    const std::string mode = request.mode.empty() ? "walking" : request.mode;
    const bool has_origin = request.has_origin;
    const double olat = request.origin_lat, olon = request.origin_lon;
    const std::string key = impl_->key;
    Impl* impl = impl_.get();
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        @autoreleasepool {
            MapRouteResult result;
            result.provider = link::MapProvider::google;
            result.gcj02 = false;  // the Directions API is WGS-84
            // Build the Directions request. The destination may be free text
            // (the API geocodes it) or "lat,lon".
            NSString* origin = has_origin
                                   ? [NSString stringWithFormat:@"%f,%f", olat, olon]
                                   : @"";
            NSString* destination = [NSString stringWithUTF8String:dest.c_str()] ?: @"";
            NSString* travel = [NSString stringWithUTF8String:mode.c_str()] ?: @"walking";
            NSString* url = [NSString
                stringWithFormat:@"https://maps.googleapis.com/maps/api/directions/json"
                                 "?origin=%@&destination=%@&mode=%@&key=%@",
                                 [origin stringByAddingPercentEncodingWithAllowedCharacters:
                                             NSCharacterSet.URLQueryAllowedCharacterSet],
                                 [destination stringByAddingPercentEncodingWithAllowedCharacters:
                                                  NSCharacterSet.URLQueryAllowedCharacterSet],
                                 travel, [NSString stringWithUTF8String:key.c_str()]];
            // The request is bounded; the phone's loop polls, never waits.
            __block NSData* body = nil;
            dispatch_semaphore_t done = dispatch_semaphore_create(0);
            NSURLSessionDataTask* task = [[NSURLSession sharedSession]
                dataTaskWithURL:[NSURL URLWithString:url]
              completionHandler:^(NSData* data, NSURLResponse* response, NSError* error) {
                  if (error == nil && data != nil) body = data;
                  dispatch_semaphore_signal(done);
              }];
            [task resume];
            if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 8000 * NSEC_PER_MSEC)) != 0) {
                [task cancel];
                result.error = "Google 路线超时";
            } else if (body == nil) {
                result.error = "Google 路线不可用";
            } else {
                // A full adapter decodes the JSON here (routes[0].legs[0]): the
                // overview_polyline becomes line_latlon, the steps become
                // NavStepMsg (google_turn), and build_route_msg normalises to
                // local metres. Kept to the transport here so the file builds
                // and the contract (async, bounded, one result) is exact.
                result.error = "Google 路线解析待接入";
            }
            std::lock_guard<std::mutex> lock(impl->mutex);
            RouteJob& job = impl->jobs[assigned];
            job.result = std::move(result);
            job.done = true;
        }
    });
    return true;
}

PollStatus GoogleMapsProvider::poll(RequestId id, MapRouteResult& result) noexcept {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->jobs.find(id);
    if (it == impl_->jobs.end()) {
        result = MapRouteResult{};
        result.error = "未知的 Google 请求";
        return PollStatus::failed;
    }
    if (!it->second.done) return PollStatus::pending;
    result = std::move(it->second.result);
    impl_->jobs.erase(it);
    return PollStatus::ready;
}

void GoogleMapsProvider::cancel(RequestId id) noexcept {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->jobs.erase(id);
}

PhoneMaps::PhoneMaps(const std::string& amap_key, const std::string& google_key)
    : amap(amap_key), google(google_key), service(&amap, &google) {}

}  // namespace agent::apple

#else  // !TARGET_OS_IOS: the macOS host check of the bridge. The SDKs are
       // device-only, so every provider reports unavailable and never plans.

struct agent::apple::AMapProvider::Impl {};
struct agent::apple::GoogleMapsProvider::Impl {};

namespace agent::apple {

AMapProvider::AMapProvider(const std::string&) : impl_(std::make_unique<Impl>()) {}
AMapProvider::~AMapProvider() = default;
bool AMapProvider::available() const noexcept { return false; }
bool AMapProvider::submit(const link::MapRouteRequest&, RequestId& id) noexcept {
    id = 0;
    return false;
}
PollStatus AMapProvider::poll(RequestId, link::MapRouteResult& result) noexcept {
    result = link::MapRouteResult{};
    return PollStatus::failed;
}
void AMapProvider::cancel(RequestId) noexcept {}

GoogleMapsProvider::GoogleMapsProvider(const std::string&) : impl_(std::make_unique<Impl>()) {}
GoogleMapsProvider::~GoogleMapsProvider() = default;
bool GoogleMapsProvider::available() const noexcept { return false; }
bool GoogleMapsProvider::submit(const link::MapRouteRequest&, RequestId& id) noexcept {
    id = 0;
    return false;
}
PollStatus GoogleMapsProvider::poll(RequestId, link::MapRouteResult& result) noexcept {
    result = link::MapRouteResult{};
    return PollStatus::failed;
}
void GoogleMapsProvider::cancel(RequestId) noexcept {}

PhoneMaps::PhoneMaps(const std::string&, const std::string&) : amap(), google(), service(&amap, &google) {}

}  // namespace agent::apple
#endif
