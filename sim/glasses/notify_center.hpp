#pragma once

// Phone notifications on the glasses (docs/phone-notify.md). ANCS runs on
// the SoC over BlueZ (the Wi-Fi/Bluetooth combo chip; on hardware:
// app/ancs_daemon.cpp with platform/linux/bluez_ancs.cpp): the Bluetooth
// chip wakes the SoC from suspend for each notification (host wake, no
// camera), the SoC filters it and sends what to show / buzz to the MCU.
//
//   show    one line on the display (IPC to the MCU)
//   alert   the line + one haptic pulse; important ones are also spoken
//   ring    a call: the line, the caller spoken once, and "ring" handed to
//           the MCU, which pulses every 2 s on its own until the call ends
//           (ANCS "removed" -> ring_stop), the wearer taps (handled on the
//           MCU), or 30 s pass (15 s for WeChat / QQ calls, whose notification
//           is not withdrawn when they end). The SoC goes back to sleep.
//   quiet / off   nothing (counted in the per-app statistics)
//
// In the simulator the iPhone side is AncsGattPhone over AncsPhoneModel and
// the same AncsSession as on hardware drives the connection.

#include "ancs.hpp"
#include "ancs_session.hpp"
#include "notify_filter.hpp"
#include "sim_types.hpp"

#include <deque>
#include <functional>
#include <string>

namespace agent::glasses {

struct NotifyOutputs {
    std::function<void(const char*)> show;    // a line on the display
    std::function<void()> haptic;             // one pulse
    std::function<void(const char*)> speak;   // TTS
    std::function<bool()> worn;               // the proximity sensor (from the MCU)
    // A styled notification card (app, title, text) and the line for the log;
    // without it show(line) is used.
    std::function<void(const std::string&, const std::string&, const std::string&, const std::string&)> toast;
    std::function<void(const std::string&, const std::string&, SimTime)> ring_start;  // caller, via, how long
    std::function<void(const std::string&)> record;  // log a shown line without a card
    std::function<void()> ring_stop;
    std::function<void(const std::string&)> log;
};

class NotifyCenter final : private link::AncsClient::Listener {
public:
    explicit NotifyCenter(NotifyOutputs out) : out_(std::move(out)) {}

    // The ANCS client feeds decisions here (it is AncsSession's listener).
    link::AncsClient::Listener& listener() { return *this; }

    // A notification the phone pushed over the Wi-Fi link itself (Android's
    // NotificationListenerService; docs/phone-notify.md). Runs the same
    // filter and outputs as an ANCS notice; usable even without BLE/ANCS, so
    // an Android phone needs no ANCS support on the glasses at all. A removal
    // goes to on_removed, exactly like the ANCS "removed" event.
    void on_phone_notice(const link::PhoneNotice& notice, link::AncsEvent event) {
        if (event == link::AncsEvent::removed) {
            on_removed(notice.uid);
        } else {
            on_notice(notice, event);
        }
    }
    void on_phone_removed(std::uint32_t uid) { on_removed(uid); }

    void set_rules(const link::NotifyRules& rules) { filter_.set_rules(rules); }
    const link::NotifyFilter& filter() const { return filter_; }
    bool take_stats_changed() { return filter_.take_stats_changed(); }
    // Local time of day at simulation time 0 (quiet hours), in minutes.
    void set_local_time(int minute_at_zero) { minute_at_zero_ = minute_at_zero; }
    int minute_of_day(SimTime now) const { return static_cast<int>((minute_at_zero_ + now / 60000) % 1440); }

    void tick(SimTime now);

    std::uint32_t received() const { return received_; }
    std::uint32_t shown() const { return shown_; }
    std::uint32_t rings() const { return rings_; }
    // A call is in progress (the MCU may have been silenced by a tap).
    bool call_active() const { return ring_uid_ != 0; }
    const std::string& last_line() const { return last_line_; }

    // The last few decisions, newest last (for the viewer).
    struct Entry {
        SimTime t = 0;
        link::NoticeLevel level = link::NoticeLevel::off;
        std::string app, line, reason;
    };
    const std::deque<Entry>& recent() const { return recent_; }

private:
    void on_notice(const link::PhoneNotice& notice, link::AncsEvent event) override;
    void on_removed(std::uint32_t uid) override;
    void log(const std::string& line) const {
        if (out_.log) out_.log(line);
    }

    NotifyOutputs out_;
    link::NotifyFilter filter_;
    int minute_at_zero_ = 12 * 60;
    SimTime now_ = 0;
    // The call that is ringing.
    std::uint32_t ring_uid_ = 0;
    SimTime ring_until_ = 0;
    std::uint32_t received_ = 0, shown_ = 0, rings_ = 0;
    std::string last_line_;
    std::deque<Entry> recent_;
};

}  // namespace agent::glasses
