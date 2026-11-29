#pragma once

// Apple Notification Center Service (ANCS), the glasses side
// (docs/phone-notify.md).
//
// iOS does not let an app read other apps' notifications. What it offers
// accessories instead is ANCS: a BLE accessory bonded with the iPhone
// subscribes to the ANCS GATT service and iOS pushes every notification to
// it (calls, messages, WeChat, calendar alerts, ...) with the app's
// identifier, category, title and text. This is how watches and bands get
// them, and how the glasses do: the glasses' BLE (on the MCU) is the ANCS
// client; the phone app is not involved.
//
//   Notification Source (notify)   8 bytes per event: added / modified /
//                                  removed, flags, category, uid
//   Control Point (write)          "get notification attributes" for a uid,
//                                  "get app attributes" for an app id
//   Data Source (notify)           the answers, split across packets
//
// AncsClient turns those packets into PhoneNotice records. Fixed buffers, no
// allocation (it runs on the MCU). AncsPhoneModel plays the iPhone side for
// the simulator and tests (it allocates; host only).

#include "agent/fixed_text.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <vector>

namespace agent::link {

enum class AncsCategory : std::uint8_t {
    other = 0,
    incoming_call = 1,
    missed_call = 2,
    voicemail = 3,
    social = 4,
    schedule = 5,
    email = 6,
    news = 7,
    health_fitness = 8,
    business_finance = 9,
    location = 10,
    entertainment = 11,
};
constexpr std::size_t kAncsCategoryCount = 12;
const char* ancs_category_name(AncsCategory category) noexcept;  // "incoming_call"
const char* ancs_category_zh(AncsCategory category) noexcept;    // "来电"
bool parse_ancs_category(const char* name, AncsCategory& out) noexcept;

enum class AncsEvent : std::uint8_t { added = 0, modified = 1, removed = 2 };

enum AncsFlag : std::uint8_t {
    kAncsSilent = 1u << 0,
    kAncsImportant = 1u << 1,
    kAncsPreExisting = 1u << 2,
    kAncsPositiveAction = 1u << 3,
    kAncsNegativeAction = 1u << 4,
};

// One Notification Source packet.
struct AncsSourceEvent {
    AncsEvent event = AncsEvent::added;
    std::uint8_t flags = 0;
    AncsCategory category = AncsCategory::other;
    std::uint8_t category_count = 0;
    std::uint32_t uid = 0;
};
constexpr std::size_t kAncsSourceSize = 8;
bool parse_ancs_source(const std::uint8_t* data, std::size_t size, AncsSourceEvent& out) noexcept;
void write_ancs_source(const AncsSourceEvent& event, std::uint8_t out[kAncsSourceSize]) noexcept;

enum class AncsCommand : std::uint8_t { get_notification_attributes = 0, get_app_attributes = 1 };
enum class AncsAttr : std::uint8_t {
    app_identifier = 0,
    title = 1,
    subtitle = 2,
    message = 3,
    message_size = 4,
    date = 5,
    positive_label = 6,
    negative_label = 7,
};
constexpr std::uint8_t kAncsAppDisplayName = 0;

// One notification, as the glasses keep it.
struct PhoneNotice {
    std::uint32_t uid = 0;
    AncsCategory category = AncsCategory::other;
    std::uint8_t flags = 0;
    FixedText<64> app_id;    // "com.tencent.xin"
    FixedText<32> app_name;  // "微信"
    FixedText<64> title;     // the sender, the caller, the event
    FixedText<64> subtitle;
    FixedText<160> message;
};

// Control Point commands; return the length written (0 when cap is short).
std::size_t ancs_get_notification_attributes(std::uint32_t uid, std::uint8_t* out, std::size_t cap) noexcept;
std::size_t ancs_get_app_attributes(const char* app_id, std::uint8_t* out, std::size_t cap) noexcept;
// The lengths the client asks for (the phone truncates to them).
constexpr std::uint16_t kAncsTitleMax = 63;
constexpr std::uint16_t kAncsSubtitleMax = 63;
constexpr std::uint16_t kAncsMessageMax = 159;

class AncsClient {
public:
    class Transport {
    public:
        virtual ~Transport() = default;
        // Write to the Control Point; false when the link is busy or down.
        virtual bool write_control(const std::uint8_t* data, std::size_t size) = 0;
    };
    class Listener {
    public:
        virtual ~Listener() = default;
        virtual void on_notice(const PhoneNotice& notice, AncsEvent event) = 0;
        virtual void on_removed(std::uint32_t uid) = 0;
    };

    AncsClient(Transport& transport, Listener& listener) noexcept : transport_(transport), listener_(listener) {}

    // Notifications that were already on the phone when the glasses
    // connected are skipped by default (no flood on every reconnect).
    void set_skip_preexisting(bool skip) noexcept { skip_preexisting_ = skip; }
    void on_notification_source(const std::uint8_t* data, std::size_t size) noexcept;
    void on_data_source(const std::uint8_t* data, std::size_t size) noexcept;
    // The phone refused the last Control Point write (an ATT / ANCS error
    // such as 0xA2: the notification is already gone): skip that request.
    void on_control_error(std::uint8_t att_error) noexcept;
    // Retries / drops a request the phone never answered (2 s).
    void tick(std::uint32_t now_ms) noexcept;
    // The BLE link dropped: forget the queue and the request in flight.
    void reset() noexcept;

    std::uint32_t received() const noexcept { return received_; }
    std::uint32_t dropped() const noexcept { return dropped_; }

private:
    enum class Waiting : std::uint8_t { none, notification, app };
    struct Pending {
        AncsSourceEvent source;
    };
    struct AppName {
        FixedText<64> app_id;
        FixedText<32> name;
    };

    void send_next() noexcept;
    bool parse_notification_response() noexcept;
    bool parse_app_response() noexcept;
    void finish() noexcept;
    const char* cached_name(const char* app_id) const noexcept;

    Transport& transport_;
    Listener& listener_;
    bool skip_preexisting_ = true;
    std::array<Pending, 16> queue_{};
    std::size_t head_ = 0, count_ = 0;
    Waiting waiting_ = Waiting::none;
    std::uint32_t sent_at_ = 0, now_ = 0;
    bool timing_ = false;
    PhoneNotice current_;
    AncsEvent current_event_ = AncsEvent::added;
    std::array<std::uint8_t, 512> buffer_{};
    std::size_t buffered_ = 0;
    std::array<AppName, 16> names_{};
    std::size_t next_name_ = 0;
    std::uint32_t received_ = 0, dropped_ = 0;
};

// The iPhone side, for the simulator and tests. Notifications are posted
// with post(); packets for the glasses wait in an outbox the caller drains
// (so the client is never re-entered). Data Source answers are split into
// mtu-sized packets like BLE does.
class AncsPhoneModel {
public:
    enum class Channel { notification_source, data_source };
    struct Packet {
        Channel channel;
        std::vector<std::uint8_t> bytes;
    };
    struct Post {
        std::string app_id;
        std::string app_name;  // empty: a built-in name for known apps
        AncsCategory category = AncsCategory::other;
        std::uint8_t flags = 0;
        std::string title, subtitle, message;
    };

    explicit AncsPhoneModel(std::size_t mtu = 20) : mtu_(mtu < 8 ? 8 : mtu) {}
    std::uint32_t post(const Post& post);
    void remove(std::uint32_t uid);
    // What iOS does when the glasses subscribe to Notification Source: every
    // notification already on the phone, flagged PreExisting.
    void announce_existing();
    // A Control Point write from the glasses.
    void on_control(const std::uint8_t* data, std::size_t size);
    bool take(Packet& packet);
    std::size_t pending() const { return outbox_.size(); }

    // Names iOS would report for a few common apps ("com.tencent.xin" -> 微信).
    static std::string known_app_name(const std::string& app_id);

private:
    void source(AncsEvent event, std::uint32_t uid, const Post& post);
    void data(const std::vector<std::uint8_t>& answer);

    std::size_t mtu_;
    std::uint32_t next_uid_ = 1;
    std::map<std::uint32_t, Post> live_;
    std::deque<Packet> outbox_;
};

}  // namespace agent::link
