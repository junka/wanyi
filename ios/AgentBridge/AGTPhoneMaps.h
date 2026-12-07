#pragma once

// The phone's maps SDKs behind the maps tool (platform/link/map_service.hpp,
// docs/phone-tools.md §2b, docs/hud-ui.md "导航"):
//
//   AMap (高德)      AMapSearchKit's walking / driving route search. Returns
//                    GCJ-02, so the phone's WGS-84 fix is converted first.
//                    Mainland China.
//   Google Maps      the Directions web service (the GoogleMaps iOS SDK only
//                    renders; it does not plan routes), over NSURLSession.
//                    Returns WGS-84. Everywhere else.
//
// The two never run at once: MapService picks one by the phone's position
// (in_mainland_china) and only submits to the other when the first is
// unavailable. Each provider is independent and reports available() false
// when its SDK is not linked or its key is missing, so a build with only one
// still works.
//
// Location is the fix the phone already has (shared_phone_sensors()), so a
// route needs no extra permission. The origin is also what selects the region.

#include "map_service.hpp"

#include <memory>

namespace agent::apple {

// One provider per SDK. Constructed with the API key; available() is false
// when the key is empty or the SDK was not linked at build time.
class AMapProvider final : public link::IMapProvider {
public:
    explicit AMapProvider(const std::string& key = {});
    ~AMapProvider() override;
    link::MapProvider kind() const noexcept override { return link::MapProvider::amap; }
    const char* description() const noexcept override { return "高德"; }
    bool available() const noexcept override;
    bool submit(const link::MapRouteRequest& request, RequestId& id) noexcept override;
    PollStatus poll(RequestId id, link::MapRouteResult& result) noexcept override;
    void cancel(RequestId id) noexcept override;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

class GoogleMapsProvider final : public link::IMapProvider {
public:
    explicit GoogleMapsProvider(const std::string& key = {});
    ~GoogleMapsProvider() override;
    link::MapProvider kind() const noexcept override { return link::MapProvider::google; }
    const char* description() const noexcept override { return "Google Maps"; }
    bool available() const noexcept override;
    bool submit(const link::MapRouteRequest& request, RequestId& id) noexcept override;
    PollStatus poll(RequestId id, link::MapRouteResult& result) noexcept override;
    void cancel(RequestId id) noexcept override;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

// The two providers and the service over them, for the app. This is what the
// bridge hands to PhoneMapsTool: `maps().service()`, with a fix from
// shared_phone_sensors() and a sink that sends nav_route / nav_guide frames
// over the glasses link. Keys come from the app's settings (one each).
struct PhoneMaps {
    AMapProvider amap;
    GoogleMapsProvider google;
    link::MapService service;
    explicit PhoneMaps(const std::string& amap_key = {}, const std::string& google_key = {});
};

}  // namespace agent::apple
