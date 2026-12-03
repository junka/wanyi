#pragma once

// Read-only lookups of what the phone already knows (docs/phone-tools.md):
// calendar events, reminders, contacts and the device's own state. One tool,
// phone_lookup, with the source as the first word of its argument:
//
//   calendar today | tomorrow | week | next | <keyword>
//   reminders [keyword]
//   contacts <name> [phone]
//   device
//
// Nothing here writes: no event, reminder or contact is created, changed or
// deleted, and no other app is opened. The phone answers it for its own chat
// (IOSToolExecutor) and for the glasses' requests (PhoneContextEngine).
//
// Privacy: contacts give names and organizations; phone numbers only when
// the argument asks for them ("phone").

#include <cstddef>
#include <string>
#include <vector>

namespace agent::link {

constexpr const char* kPhoneLookupTool = "phone_lookup";
// Within kToolDescriptionCapacity (128 bytes) / kToolArgHintCapacity (64).
constexpr const char* kPhoneLookupDescription =
    "只读查询手机：日程、提醒、联系人、设备、音乐、健康、附近";
constexpr const char* kPhoneLookupHint =
    "calendar,reminders,contacts,device,music,health,nearby";

enum class LookupSource { none, calendar, reminders, contacts, device, music, health, nearby };

struct LookupQuery {
    LookupSource source = LookupSource::none;
    int from_day = 0;        // calendar: 0 = today
    int days = 1;            // calendar: how many days from from_day
    bool next = false;       // calendar: only the next upcoming event
    std::string text;        // calendar / reminders keyword, contact name
    bool want_phone = false; // contacts: include phone numbers
};
LookupQuery parse_lookup(const std::string& arg);

struct PhoneEvent {
    std::string when;      // "今天 14:00-15:00", "周六 全天"
    std::string title;
    std::string location;  // may be empty
};
struct PhoneReminder {
    std::string title;
    std::string due;       // "明天 09:00", or empty
};
struct PhoneContact {
    std::string name;
    std::string org;       // may be empty
    std::string phone;     // filled only when asked for
};
// Now playing (MPNowPlayingInfoCenter): no permission on iOS; empty title when
// nothing is playing.
struct PhoneMusic {
    std::string title;
    std::string artist;   // may be empty
    std::string album;    // may be empty
    bool playing = false;
};

// Today's activity and the workout in progress (HealthKit read access). Zero
// steps with `available` false means the permission was not granted.
struct PhoneHealth {
    bool available = false;
    int steps_today = -1;
    double walking_distance_km = -1;
    int heart_rate_bpm = -1;    // the latest sample, -1 when none
    int resting_hr_bpm = -1;
    std::string workout;        // "跑步 3.2 km 18:40", empty when none
};

// A place near the wearer (MapKit search around the last fix).
struct PhoneNearby {
    std::string name;
    std::string category;   // "咖啡店", "地铁站"
    int distance_m = -1;
};

struct PhoneDevice {
    std::string model;     // "iPhone14,7"
    std::string os;        // "iOS 26.1"
    int battery_percent = -1;
    bool charging = false;
    bool low_power = false;
    double free_storage_gb = -1;
    std::string network;   // "Wi-Fi", "蜂窝", "无网络", or empty
    std::string thermal;   // "正常", "偏热", "过热", or empty
};

enum class LookupAccess {
    ok,
    denied,       // the user said no (Settings can change it)
    requested,    // permission asked just now; try again after the user answers
    unavailable,  // not on this device
};

// The phone's data. Implementations must be bounded (a tool call is
// synchronous): read what is there, never wait on the user.
class IPhoneLookup {
public:
    virtual ~IPhoneLookup() = default;
    // Events overlapping [from_day, from_day + days) (days counted from the
    // start of today), ordered by start; upcoming: only those not started
    // yet. Text (lower-case ASCII, if not empty) must appear in the title or
    // location, compared case-insensitively.
    virtual LookupAccess events(int from_day, int days, bool upcoming, const std::string& text,
                                std::vector<PhoneEvent>& out) = 0;
    // Incomplete reminders, by due date (none last); text filters titles.
    virtual LookupAccess reminders(const std::string& text, std::vector<PhoneReminder>& out) = 0;
    // Contacts whose name matches (case-insensitively); phone filled only
    // when with_phone.
    virtual LookupAccess contacts(const std::string& name, bool with_phone, std::vector<PhoneContact>& out) = 0;
    virtual LookupAccess device(PhoneDevice& out) = 0;
    // Now playing. Not a permission on iOS (the media remote is readable
    // without one), so unavailable only on a phone that does not implement it.
    virtual LookupAccess music(PhoneMusic& out) {
        (void)out;
        return LookupAccess::unavailable;
    }
    // Today's activity and the current workout. HealthKit needs read access;
    // denied / requested carry the usual meanings.
    virtual LookupAccess health(PhoneHealth& out) {
        (void)out;
        return LookupAccess::unavailable;
    }
    // Places near the wearer; text narrows by name or category. The phone
    // searches around the fix it already has, so no extra permission.
    virtual LookupAccess nearby(const std::string& text, std::size_t cap,
                                std::vector<PhoneNearby>& out) {
        (void)text;
        (void)cap;
        (void)out;
        return LookupAccess::unavailable;
    }
};

// Parses the argument, asks the source and formats the answer in at most
// cap bytes (a tool result is kTextCapacity = 192), never cutting a UTF-8
// character: "今天 2 项：14:00-15:00 牙医（徐汇诊所）；19:00 晚饭".
std::string run_phone_lookup(IPhoneLookup& lookup, const std::string& arg, std::size_t cap);

// At most n bytes of s, not cutting a UTF-8 character.
std::size_t utf8_cut(const std::string& s, std::size_t n);

}  // namespace agent::link
