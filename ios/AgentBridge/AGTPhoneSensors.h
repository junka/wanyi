#pragma once

// The phone's sensors for the glasses' requests and the phone_sensors tool
// (platform/link/phone_context.hpp, docs/phone-context.md):
//
//   CoreLocation       position, GPS speed and course
//   CLGeocoder         the place name, district and country (reverse geocoding,
//                      again after 100 m or 2 min)
//   MapKit             the category of the nearest point of interest
//   CMMotionActivity   stationary / walking / running / cycling / automotive
//   CMAltimeter        pressure and relative altitude (change over 5 min)
//   UIDevice           battery
//
// Started on the first read (that is when iOS asks for permission); reads
// never block and return what is known so far. Thread-safe.

#include "phone_context.hpp"

#include <memory>

namespace agent::apple {

class PhoneSensors final : public link::IPhoneSensors {
public:
    PhoneSensors();
    ~PhoneSensors() override;
    bool read(link::PhoneSnapshot& snapshot) override;
    // The last fix, for callers that need coordinates (the nearby search).
    // False until a location has arrived.
    bool last_location(double& latitude, double& longitude);
    // The last fix with the heading and speed the navigation session needs
    // (map_service.hpp PhoneMapsTool::PhoneFix). Field by field:
    //   lat, lon, heading_deg, speed_kmh, has_position
    // speed_kmh is negative when unknown, which the session reads as "stopped".
    struct LastFix {
        double lat = 0, lon = 0;
        float heading_deg = 0;
        float speed_kmh = 0;
        bool has_position = false;
    };
    LastFix last_fix();

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

// One instance for the app: the glasses' requests and the phone's own
// phone_sensors tool share it.
PhoneSensors& shared_phone_sensors();

}  // namespace agent::apple
