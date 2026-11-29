#include "notify_center.hpp"

namespace agent::glasses {
namespace {

constexpr SimTime kRingBuzzMs = 2000;
constexpr SimTime kRingMaxMs = 30000;    // phone calls end with "removed" before this
constexpr SimTime kImRingMaxMs = 15000;  // WeChat / QQ: no "removed" when the call ends

}  // namespace

void NotifyCenter::on_notice(const link::PhoneNotice& notice, link::AncsEvent event) {
    if (event == link::AncsEvent::modified) return;  // the same notification updated (badge counts etc.)
    ++received_;
    const bool worn = out_.worn ? out_.worn() : true;
    const link::NoticeDecision d =
        filter_.decide(notice, static_cast<std::uint32_t>(now_), minute_of_day(now_), worn);
    log(std::string("通知 ") + notice.app_id.c_str() + "（" + link::ancs_category_zh(notice.category) + "）→ " +
        link::notice_level_zh(d.level) + "，" + d.reason + "：" + d.line.c_str());
    if (d.level < link::NoticeLevel::show) return;
    ++shown_;
    last_line_ = d.line.c_str();
    if (out_.show) out_.show(d.line.c_str());
    if (d.level >= link::NoticeLevel::alert && out_.haptic) out_.haptic();
    if (d.level == link::NoticeLevel::ring) {
        ++rings_;
        ring_uid_ = notice.uid;
        ring_line_ = d.line.c_str();
        ring_until_ = now_ + (notice.category == link::AncsCategory::incoming_call ? kRingMaxMs : kImRingMaxMs);
        next_buzz_ = now_ + kRingBuzzMs;
        buzzes_ = 0;
    }
    if (!d.speech.empty() && out_.speak) out_.speak(d.speech.c_str());
}

void NotifyCenter::on_removed(std::uint32_t uid) {
    if (uid != 0 && uid == ring_uid_) {
        ring_uid_ = 0;
        log("来电结束，停止提醒");
    }
}

void NotifyCenter::tick(SimTime now) {
    now_ = now;
    if (ring_uid_ == 0) return;
    if (now >= ring_until_ || (out_.worn && !out_.worn())) {
        ring_uid_ = 0;
        return;
    }
    if (now >= next_buzz_) {
        if (out_.haptic) out_.haptic();
        // The line again every third pulse, so newer messages stay readable.
        if (++buzzes_ % 3 == 0 && out_.show) out_.show(ring_line_.c_str());
        next_buzz_ = now + kRingBuzzMs;
    }
}

void NotifyCenter::silence() {
    if (ring_uid_ == 0) return;
    ring_uid_ = 0;
    log("轻触：来电提醒已静音");
}

}  // namespace agent::glasses
