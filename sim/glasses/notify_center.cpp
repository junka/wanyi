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
    const std::string app = notice.app_name.empty() ? notice.app_id.c_str() : notice.app_name.c_str();
    if (d.level == link::NoticeLevel::ring) {
        if (out_.show && !out_.toast) out_.show(d.line.c_str());  // the call card shows it
    } else if (out_.toast) {
        const std::string title = d.kind == link::NoticeKind::missed_call ? "未接来电" : notice.title.c_str();
        const std::string body = d.kind == link::NoticeKind::missed_call ? notice.title.c_str() : notice.message.c_str();
        out_.toast(app, title, body, d.line.c_str());
    } else if (out_.show) {
        out_.show(d.line.c_str());
    }
    if (d.level >= link::NoticeLevel::alert && out_.haptic) out_.haptic();
    if (d.level == link::NoticeLevel::ring) {
        ++rings_;
        ring_uid_ = notice.uid;
        const SimTime max_ms = notice.category == link::AncsCategory::incoming_call ? kRingMaxMs : kImRingMaxMs;
        ring_until_ = now_ + max_ms;
        const std::string via =
            notice.category == link::AncsCategory::incoming_call ? "电话 · 来电"
                                                                  : app + (notice.message.contains("视频", 6) ? " · 视频通话" : " · 语音通话");
        if (out_.ring_start) out_.ring_start(notice.title.c_str(), via, max_ms);
        if (out_.toast) out_.toast(app, notice.title.c_str(), via, d.line.c_str());  // logged; the call card covers it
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
