#pragma once

// What the phone already knows, read-only, for phone_lookup
// (platform/link/phone_lookup.hpp, docs/phone-tools.md):
//
//   EventKit    calendar events, incomplete reminders (full read access)
//   Contacts    names, organizations; phone numbers only when asked
//   UIKit etc.  model, iOS version, battery, low power mode, free storage,
//               network path (Network framework), thermal state
//   MediaPlayer the track now playing (no permission)
//   HealthKit   today's steps / walking distance / heart rate, the workout
//               in progress (read access)
//   MapKit      places around the phone's last fix (reuses the location)
//
// Nothing is written and no other app is opened. A source not yet allowed
// asks for permission on first use and answers "requested" (the call never
// waits for the user). Thread-safe; calls block at most ~1.5 s (reminders
// are fetched asynchronously by EventKit).

#include "phone_lookup.hpp"

#include <memory>

namespace agent::apple {

class PhoneLookup final : public link::IPhoneLookup {
public:
    PhoneLookup();
    ~PhoneLookup() override;
    link::LookupAccess events(int from_day, int days, bool upcoming, const std::string& text,
                              std::vector<link::PhoneEvent>& out) override;
    link::LookupAccess reminders(const std::string& text, std::vector<link::PhoneReminder>& out) override;
    link::LookupAccess contacts(const std::string& name, bool with_phone,
                                std::vector<link::PhoneContact>& out) override;
    link::LookupAccess device(link::PhoneDevice& out) override;
    // music: MPNowPlayingInfoCenter (no permission). health: HealthKit read
    // access (steps, distance, heart rate, the workout in progress). nearby:
    // MapKit search around the phone's last fix (the location it already has).
    link::LookupAccess music(link::PhoneMusic& out) override;
    link::LookupAccess health(link::PhoneHealth& out) override;
    link::LookupAccess nearby(const std::string& text, std::size_t cap,
                              std::vector<link::PhoneNearby>& out) override;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

// One instance for the app: the phone's chat and the glasses' requests.
PhoneLookup& shared_phone_lookup();

}  // namespace agent::apple
