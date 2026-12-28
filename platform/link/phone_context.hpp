#pragma once

// The phone's sensors in the glasses' requests (docs/phone-context.md).
//
// The phone knows more than the glasses: where the wearer is (GPS, the
// place it falls in), how they move (motion coprocessor activity, GPS speed
// and course), altitude changes (barometer), the local time. When the
// glasses delegate a request, PhoneContextEngine sits in front of the
// phone's model and
//
//   1. reads the glasses' context from the request (scene: domain/kind,
//      motion, ambient) and, by scene, adds the phone fields that help
//      there as a "phone ..." block in the request's device context: one
//      read, no extra model round trip;
//   2. offers the model a phone_sensors tool and runs it on the phone (a
//      call for more detail is answered here and the model asked again);
//      tool calls for the glasses' own tools go back to the glasses as
//      before. With an IPhoneLookup set, phone_lookup (calendar,
//      reminders, contacts, device; read-only) is offered and answered the
//      same way.
//
// Privacy: places and localities go into prompts; coordinates only when
// the model asks for them explicitly (phone_sensors "coords").

#include "agent/platform.hpp"
#include "phone_apps.hpp"
#include "phone_lookup.hpp"

#include <array>
#include <functional>
#include <string>

namespace agent::link {

// Forward-declared: the phone's maps tool (map_service.hpp), offered like
// phone_lookup but pushing its route to the glasses asynchronously.
class PhoneMapsTool;

struct PhoneSnapshot {
    // Location (CoreLocation) and the place it is in (reverse geocoding / POI).
    bool has_location = false;
    double latitude = 0;
    double longitude = 0;
    float accuracy_m = 0;
    std::string place;           // "星巴克（南京东路店）"
    std::string place_category;  // "咖啡店", "地铁站", "医院"
    std::string locality;        // "上海市黄浦区"
    std::string country;         // "中国"
    // Motion: GPS speed / course, motion coprocessor activity.
    float speed_kmh = -1;
    float course_deg = -1;       // 0 = north, clockwise
    std::string activity;        // stationary, walking, running, cycling, automotive
    int activity_confidence = 0; // 0-100
    // Barometer.
    bool has_pressure = false;
    float pressure_kpa = 0;
    float altitude_change_m = 0;  // over the last few minutes
    // Clock and battery.
    std::string local_time;      // "周五 18:42"
    int battery_percent = -1;
};

class IPhoneSensors {
public:
    virtual ~IPhoneSensors() = default;
    // The latest readings (cached; never blocks on a GPS fix).
    virtual bool read(PhoneSnapshot& snapshot) = 0;
};

// Which phone fields a block contains.
enum PhoneField : unsigned {
    kPhonePlace = 1u << 0,     // place, category, locality, country
    kPhoneMotion = 1u << 1,    // activity, speed, course
    kPhoneAltitude = 1u << 2,  // pressure, altitude change
    kPhoneTime = 1u << 3,      // local time, battery
    kPhoneCoords = 1u << 4,    // latitude / longitude (explicit only)
    kPhoneAll = kPhonePlace | kPhoneMotion | kPhoneAltitude | kPhoneTime,
};

// What the glasses said about the moment ("scene: traffic/riding" etc.).
struct GlassesContext {
    std::string domain;   // traffic, commerce, reading, social, indoor, outdoor
    std::string kind;     // riding, pay_code, foreign_text, ...
    std::string motion;   // riding, walking, ...
    std::string ambient;  // street, restaurant, ...
};
GlassesContext parse_glasses_context(const std::string& device_context);

// The phone fields worth adding for a scene: traffic -> motion and place;
// commerce -> place; reading foreign text -> country (the language);
// outdoor -> altitude; always the local time. Unknown scenes get place +
// time.
unsigned phone_fields_for(const GlassesContext& glasses);

// "phone place: 星巴克（咖啡店），上海市黄浦区，中国" ... one line per field
// that has data.
std::string format_phone_block(const PhoneSnapshot& snapshot, unsigned fields);
// The fields a phone_sensors argument asks for ("place", "motion,altitude",
// "coords", "all"); 0 for none recognized.
unsigned parse_phone_fields(const std::string& arg);

constexpr const char* kPhoneSensorsTool = "phone_sensors";

class PhoneContextEngine final : public IInferenceEngine {
public:
    // note: what was added, for logs (may be empty).
    using Note = std::function<void(const std::string& what)>;
    PhoneContextEngine(IInferenceEngine& inner, IPhoneSensors& sensors, Note note = {})
        : inner_(inner), sensors_(sensors), note_(std::move(note)) {}

    bool submit(const InferenceRequest& request, RequestId& id) noexcept override;
    PollStatus poll(RequestId id, AgentDecision& decision) noexcept override;
    void cancel(RequestId id) noexcept override;
    const char* failure_detail() const noexcept override {
        return inner_.failure_detail();
    }

    // Also offer phone_lookup (phone_lookup.hpp); nullptr turns it off.
    void set_lookup(IPhoneLookup* lookup) { lookup_ = lookup; }
    // Also offer phone_maps (map_service.hpp); nullptr turns it off. The tool
    // owns the async route work; the phone's loop must call its pump().
    void set_maps(PhoneMapsTool* maps) { maps_ = maps; }
    // Also offer phone_apps (platform app foreground/background); nullptr
    // turns it off.
    void set_apps(IPhoneApps* apps) { apps_ = apps; }

    std::uint32_t phone_tool_calls() const { return phone_tool_calls_; }

private:
    struct Slot {
        bool active = false;
        RequestId id = 0;
        RequestId inner = 0;
        InferenceRequest request;
    };
    Slot* find(RequestId id) noexcept;

    IInferenceEngine& inner_;
    IPhoneSensors& sensors_;
    IPhoneLookup* lookup_ = nullptr;
    PhoneMapsTool* maps_ = nullptr;
    IPhoneApps* apps_ = nullptr;
    Note note_;
    std::array<Slot, 4> slots_{};
    RequestId next_id_ = 0;
    std::uint32_t phone_tool_calls_ = 0;
};

}  // namespace agent::link
