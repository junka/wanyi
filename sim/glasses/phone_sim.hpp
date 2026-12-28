#pragma once

// A phone inside the simulator for runs without an iPhone: its sensors come
// from a JSON timeline, its model is any IInferenceEngine (the cloud engine
// when configured, else the stub), and PhoneContextEngine adds the phone's
// sensors to the glasses' requests as the real app does
// (docs/phone-context.md).
//
//   {"timeline": [
//     {"t": 0,  "place": "星巴克", "category": "咖啡店", "locality": "上海市黄浦区",
//      "country": "中国", "lat": 31.2345, "lon": 121.4789, "activity": "stationary",
//      "speed_kmh": 0, "pressure_kpa": 100.9, "altitude_change_m": 0,
//      "local_time": "周五 18:42", "battery": 76},
//     {"t": 40, "activity": "cycling", "speed_kmh": 18, "course_deg": 45}
//   ]}
//
// Each entry changes only the fields it names, from its time on.
//
// What the phone already knows, for phone_lookup (docs/phone-tools.md):
//
//   "calendar":  [{"day": 0, "start": "19:00", "end": "20:30", "title": "晚饭",
//                  "location": "外婆家"}, {"day": 1, "all_day": true, "title": "出差"}],
//   "reminders": [{"title": "买牛奶", "due": "今天 20:00"}],
//   "contacts":  [{"name": "张伟", "org": "设计部", "phone": "138 0000 0000"}],
//   "apps":      [{"name": "微信"}, {"name": "钉钉"}]   // phone_apps: openable apps

#include "phone_apps.hpp"
#include "phone_context.hpp"
#include "sim_types.hpp"

#include <functional>
#include <string>
#include <vector>

namespace agent::glasses {

class JsonPhoneSensors final : public link::IPhoneSensors,
                               public link::IPhoneLookup,
                               public link::IPhoneApps {
public:
    using Clock = std::function<SimTime()>;
    bool load(const std::string& path, std::string& error);
    bool parse(const std::string& text, std::string& error);
    void set_clock(Clock clock) { clock_ = std::move(clock); }
    bool read(link::PhoneSnapshot& snapshot) override;

    link::LookupAccess events(int from_day, int days, bool upcoming, const std::string& text,
                              std::vector<link::PhoneEvent>& out) override;
    link::LookupAccess reminders(const std::string& text, std::vector<link::PhoneReminder>& out) override;
    link::LookupAccess contacts(const std::string& name, bool with_phone,
                                std::vector<link::PhoneContact>& out) override;
    link::LookupAccess device(link::PhoneDevice& out) override;
    // The newer sources come from the JSON's "music" / "health" / "nearby"
    // blocks when present; without one the phone answers unavailable.
    link::LookupAccess music(link::PhoneMusic& out) override;
    link::LookupAccess health(link::PhoneHealth& out) override;
    link::LookupAccess nearby(const std::string& text, std::size_t cap,
                              std::vector<link::PhoneNearby>& out) override;

    // phone_apps (foreground/background). The JSON's "apps" list (names the
    // phone can open, optional) backs list and open; background always
    // succeeds; the opened app is remembered in last_foreground() so a run
    // log or test can see it.
    bool foreground(const std::string& name, std::string& error) override;
    bool background(std::string& error) override;
    std::vector<std::string> apps() override;
    const std::string& last_foreground() const { return last_foreground_; }
    bool backgrounded() const { return backgrounded_; }

private:
    struct Event {
        int day = 0;
        std::string start, end, title, location;
        bool all_day = false;
    };
    struct Entry {
        SimTime t = 0;
        std::string json;  // the entry, applied over the previous state
    };
    std::vector<Entry> entries_;
    std::vector<Event> events_;
    std::vector<link::PhoneReminder> reminders_;
    std::vector<link::PhoneContact> contacts_;
    // Optional blocks; has_* says whether the JSON carried one.
    link::PhoneMusic music_;
    bool has_music_ = false;
    link::PhoneHealth health_;
    bool has_health_ = false;
    std::vector<link::PhoneNearby> nearby_;
    std::vector<std::string> apps_;
    std::string last_foreground_;
    bool backgrounded_ = false;
    Clock clock_;
};

}  // namespace agent::glasses
