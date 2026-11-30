#pragma once

// Which phone notifications reach the glasses, and how (docs/phone-notify.md).
//
// Every notification from ANCS (ancs.hpp) gets one level:
//
//   off     dropped (counted in the app's statistics)
//   quiet   counted only; nothing shown
//   show    one line on the display
//   alert   one line + haptic; spoken when it matched an important keyword
//   ring    a call: shown, haptic every 2 s until it is answered or ends,
//           the caller spoken once
//
// The level comes from the app's own rule if the user set one, else from
// the category (calls ring, messages show, news off, ...). Then, in order:
// ignore keywords drop it ("退订": SMS ads), important keywords raise it to
// alert, quiet hours cap it at quiet (calls may pass), a burst limit caps an
// app that floods (more than N in a window) at quiet, and nothing is shown
// while the glasses are off the face.
//
// The rules are set on the phone (settings) and sent to the glasses over the
// link; the glasses report per-app counts back, so the settings can show
// which apps push the most. Fixed capacities, no allocation in the filter
// itself (it runs on the MCU); the JSON codec is for the SoC and the phone.

#include "ancs.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace agent::claude::json {
struct Value;
}

namespace agent::link {

enum class NoticeLevel : std::uint8_t { off = 0, quiet = 1, show = 2, alert = 3, ring = 4 };
const char* notice_level_name(NoticeLevel level) noexcept;  // "show"
const char* notice_level_zh(NoticeLevel level) noexcept;    // "显示"
bool parse_notice_level(const char* name, NoticeLevel& out) noexcept;

// What a notification is, beyond its ANCS category.
enum class NoticeKind : std::uint8_t {
    call,         // incoming call (phone, FaceTime), or a WeChat / QQ voice / video call
    missed_call,
    voicemail,
    sms,          // Messages
    im,           // chat apps
    schedule,     // calendar, reminders, clock
    email,
    other,
};
const char* notice_kind_zh(NoticeKind kind) noexcept;
// WeChat / QQ voice and video calls arrive as ordinary social notifications
// ("邀请你语音通话"); with im_calls they count as calls.
NoticeKind classify_notice(const PhoneNotice& notice, bool im_calls) noexcept;

struct NotifyRules {
    static constexpr std::size_t kMaxApps = 32;
    static constexpr std::size_t kMaxWords = 12;
    using AppId = FixedText<64>;
    using Word = FixedText<24>;
    struct AppRule {
        AppId app_id;
        NoticeLevel level = NoticeLevel::show;
    };

    bool enabled = true;
    std::array<NoticeLevel, kAncsCategoryCount> category{};
    std::array<AppRule, kMaxApps> apps{};
    std::size_t app_count = 0;
    std::array<Word, kMaxWords> important{};
    std::size_t important_count = 0;
    std::array<Word, kMaxWords> ignore{};
    std::size_t ignore_count = 0;
    bool quiet_enabled = false;
    std::uint16_t quiet_from = 23 * 60;  // minutes of the day
    std::uint16_t quiet_to = 7 * 60;
    bool quiet_allow_calls = true;
    std::uint8_t burst_max = 3;          // per app per window; 0: no limit
    std::uint16_t burst_window_s = 60;
    bool im_calls = true;
    bool only_when_worn = true;

    // Calls ring; missed calls, voicemail, messages, finance show; schedule
    // alerts; email, health, location quiet; news, entertainment off.
    // Important: 紧急 / 验证码 / 取件码; ignore: 退订 / 【广告】.
    static NotifyRules defaults() noexcept;

    bool set_app(const char* app_id, NoticeLevel level) noexcept;  // false when full
    bool clear_app(const char* app_id) noexcept;
    const AppRule* app(const char* app_id) const noexcept;
    bool add_important(const char* word) noexcept;
    bool add_ignore(const char* word) noexcept;
};

struct NoticeDecision {
    NoticeLevel level = NoticeLevel::off;
    NoticeKind kind = NoticeKind::other;
    const char* reason = "";   // why, for logs: "分类"、"App 设置"、"忽略词"、"免打扰"、"刷屏"…
    FixedText<96> line;        // for the display: "微信 张三：晚上吃什么"
    FixedText<48> speech;      // spoken (ring / important), else empty
};

struct NotifyAppStat {
    FixedText<64> app_id;
    FixedText<32> name;
    std::uint32_t count = 0;     // all notifications seen
    std::uint32_t shown = 0;     // shown / alerted / rang
    std::uint32_t filtered = 0;  // off or quiet
    // Burst window.
    std::uint32_t window_start_ms = 0;
    std::uint16_t window_count = 0;
};

class NotifyFilter {
public:
    static constexpr std::size_t kMaxStats = 32;

    NotifyFilter() noexcept : rules_(NotifyRules::defaults()) {}
    void set_rules(const NotifyRules& rules) noexcept { rules_ = rules; }
    const NotifyRules& rules() const noexcept { return rules_; }

    // minute_of_day: local time (quiet hours); worn: the glasses are on.
    NoticeDecision decide(const PhoneNotice& notice, std::uint32_t now_ms, int minute_of_day, bool worn) noexcept;

    std::size_t stat_count() const noexcept { return stat_count_; }
    const NotifyAppStat& stat(std::size_t i) const noexcept { return stats_[i]; }
    // True once after a new app appeared or counts changed (to report back).
    bool take_stats_changed() noexcept {
        const bool changed = stats_changed_;
        stats_changed_ = false;
        return changed;
    }

private:
    NotifyAppStat& stat_for(const PhoneNotice& notice, std::uint32_t now_ms) noexcept;

    NotifyRules rules_;
    std::array<NotifyAppStat, kMaxStats> stats_{};
    std::size_t stat_count_ = 0;
    bool stats_changed_ = false;
};

// JSON: the rules (phone -> glasses) and the per-app counts (glasses -> phone).
//   {"enabled":true,"categories":{"incoming_call":"ring",...},
//    "apps":{"com.taobao.taobao4iphone":"off"},"important":["紧急"],
//    "ignore":["退订"],"quiet":{"enabled":true,"from":"23:00","to":"07:00","calls":true},
//    "burst":{"max":3,"window_s":60},"im_calls":true,"only_when_worn":true}
std::string write_notify_rules(const NotifyRules& rules);
// Missing fields keep their defaults; false only for a malformed document.
bool read_notify_rules(const claude::json::Value& value, NotifyRules& rules);

std::string notify_rules_frame(const NotifyRules& rules);  // {"type":"notify_rules","rules":{...}}
std::string notify_stats_frame(const NotifyFilter& filter);  // {"type":"notify_stats","apps":[...]}

// Notifications a phone pushes to the glasses itself, for platforms that let
// an app read other apps' notifications (Android's NotificationListenerService;
// iOS cannot, which is why it uses ANCS instead, docs/phone-notify.md). The
// glasses run the same NotifyFilter and NotifyCenter on these as on ANCS.
//
//   phone -> SoC   {"type":"notice","event":"added"|"removed","uid":N,
//                   "flags":0,"category":"incoming_call","app":"com.tencent.mm",
//                   "name":"微信","title":"张三","subtitle":"","message":"晚上吃什么"}
//   SoC -> phone   {"type":"notify_stats","apps":[...]}   (unchanged, see above)
//
// flags are the ANCS Notification Source bits the filter reads (silent,
// important); a phone without ANCS sets them from its own notification state.
// Missing optional fields (flags, name, subtitle, message) read as empty/zero;
// a missing app, category or uid fails. "removed" only needs uid (the rest is
// ignored), so an ended call can cancel its ring.
std::string notice_frame(const PhoneNotice& notice, AncsEvent event);
bool read_notice(const claude::json::Value& frame, PhoneNotice& notice, AncsEvent& event);

struct NotifyStatRow {
    std::string app_id, name;
    std::uint32_t count = 0, shown = 0, filtered = 0;
};
bool read_notify_stats(const claude::json::Value& frame, std::vector<NotifyStatRow>& rows);

}  // namespace agent::link
