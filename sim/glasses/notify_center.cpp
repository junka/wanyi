#include "notify_center.hpp"

namespace agent::glasses {
namespace {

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
    recent_.push_back({now_, d.level, notice.app_name.empty() ? notice.app_id.c_str() : notice.app_name.c_str(),
                       d.line.c_str(), d.reason});
    if (recent_.size() > 8) recent_.pop_front();
    if (d.level < link::NoticeLevel::show) return;
    ++shown_;
    last_line_ = d.line.c_str();
    if (out_.show) out_.show(d.line.c_str());
    if (d.level >= link::NoticeLevel::alert && out_.haptic) out_.haptic();
    if (d.level == link::NoticeLevel::ring) {
        ++rings_;
        ring_uid_ = notice.uid;
        const SimTime max_ms = notice.category == link::AncsCategory::incoming_call ? kRingMaxMs : kImRingMaxMs;
        ring_until_ = now_ + max_ms;
        if (out_.ring_start) out_.ring_start(d.line.c_str(), max_ms);
    }
    if (!d.speech.empty() && out_.speak) out_.speak(d.speech.c_str());
}

void NotifyCenter::on_removed(std::uint32_t uid) {
    if (uid != 0 && uid == ring_uid_) {
        ring_uid_ = 0;
        if (out_.ring_stop) out_.ring_stop();
        log("来电结束（手机移除了通知），通知 MCU 停止提醒");
    }
}

void NotifyCenter::tick(SimTime now) {
    now_ = now;
    if (ring_uid_ != 0 && now >= ring_until_) ring_uid_ = 0;  // the MCU timed out on its own
}

}  // namespace agent::glasses
