#pragma once

// The ANCS connection life cycle on the glasses (docs/phone-notify.md), over
// a thin BLE interface that each stack implements (BlueZ on the SoC:
// platform/linux/bluez_ancs.hpp; the simulator and tests: a GATT-level
// iPhone model).
//
//   advertising   connectable, soliciting the ANCS service, so iOS lists the
//                 glasses and reconnects to them once bonded
//   connected     the iPhone connected; look for ANCS on it
//   pairing       ANCS is only visible / readable over an encrypted, bonded
//                 link: pair (iOS asks the user once), then look again
//   waiting       bonded but no ANCS: the user has not allowed "share system
//                 notifications" yet; look again every 10 s
//   subscribing   Data Source first, then Notification Source (Apple's
//                 order: no notification arrives before its answers can)
//   ready         notifications flow into AncsClient
//
// Any step that does not answer in 15 s, and any disconnect, goes back to
// advertising (the bond stays; iOS reconnects on its own). Single-threaded:
// the backend calls the on_* events on the thread that calls tick().

#include "ancs.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

namespace agent::link {

// ANCS GATT UUIDs (Apple, "ANCS Specification").
constexpr const char* kAncsServiceUuid = "7905f431-b5ce-4e99-a40f-4b1e122d00d0";
constexpr const char* kAncsNotificationSourceUuid = "9fbf120d-6301-42d9-8c58-25e699a21dbd";
constexpr const char* kAncsControlPointUuid = "69d1d8f3-45e1-49a8-9821-9bbdfdaad9d9";
constexpr const char* kAncsDataSourceUuid = "22eac6e9-24d6-4bb5-be44-b36ace7c7bfb";

enum class AncsChar : std::uint8_t { notification_source, control_point, data_source };

// ATT errors that matter here.
constexpr std::uint8_t kAttInsufficientAuthentication = 0x05;
constexpr std::uint8_t kAttInsufficientEncryption = 0x0F;
// ANCS Control Point errors.
constexpr std::uint8_t kAncsErrorUnknownCommand = 0xA0;
constexpr std::uint8_t kAncsErrorInvalidCommand = 0xA1;
constexpr std::uint8_t kAncsErrorInvalidParameter = 0xA2;  // e.g. the uid is gone
constexpr std::uint8_t kAncsErrorActionFailed = 0xA3;

// What a BLE stack does for the session. Every call starts an operation and
// returns at once (false: could not start); the result comes back as the
// matching AncsSession::on_* event.
class IAncsBle {
public:
    virtual ~IAncsBle() = default;
    virtual bool advertise(bool on) = 0;   // connectable; solicits kAncsServiceUuid
    virtual bool pair() = 0;               // -> on_paired
    virtual bool discover() = 0;           // ANCS on the connected phone -> on_discovered
    virtual bool subscribe(AncsChar ch) = 0;  // enable notifications -> on_subscribed
    virtual bool write_control(const std::uint8_t* data, std::size_t size) = 0;  // -> on_write_done
    virtual bool disconnect() = 0;         // -> on_disconnected
};

class AncsSession final : private AncsClient::Transport {
public:
    enum class State : std::uint8_t { stopped, advertising, connected, pairing, waiting, subscribing, ready };

    AncsSession(IAncsBle& ble, AncsClient::Listener& listener) noexcept : ble_(ble), client_(*this, listener) {}

    void start(std::uint32_t now_ms) noexcept;
    void stop() noexcept;

    // Events from the BLE backend.
    void on_connected(bool bonded) noexcept;
    void on_disconnected() noexcept;
    void on_paired(bool ok) noexcept;
    void on_discovered(bool found) noexcept;
    void on_subscribed(AncsChar ch, bool ok, std::uint8_t att_error) noexcept;
    void on_notify(AncsChar ch, const std::uint8_t* data, std::size_t size) noexcept;
    void on_write_done(bool ok, std::uint8_t att_error) noexcept;
    void tick(std::uint32_t now_ms) noexcept;

    State state() const noexcept { return state_; }
    static const char* state_name(State state) noexcept;  // "advertising", ...
    bool bonded() const noexcept { return bonded_; }
    AncsClient& client() noexcept { return client_; }
    std::uint32_t connections() const noexcept { return connections_; }

private:
    bool write_control(const std::uint8_t* data, std::size_t size) override;
    void enter(State state) noexcept;
    void restart() noexcept;  // drop the connection, advertise again

    IAncsBle& ble_;
    AncsClient client_;
    State state_ = State::stopped;
    bool bonded_ = false;
    bool pair_tried_ = false;
    bool ds_ready_ = false;
    std::uint32_t now_ = 0;
    std::uint32_t entered_ = 0;  // when the current step started
    std::uint32_t connections_ = 0;
};

// The phone's side of the link as the simulator drives it: the GATT backend
// the session talks to, plus what a scenario does to the phone (push a
// notification, drop out of range) and what the viewer shows. AncsGattPhone
// below is the simulated iPhone; a port can plug in another IPhoneLink (a
// bridge to a real phone, a replay log) and the simulator does not change.
class IPhoneLink {
public:
    virtual ~IPhoneLink() = default;
    // The BLE stack the ANCS session drives.
    virtual IAncsBle& ble() = 0;
    // The console's / scenario's phone controls.
    virtual std::uint32_t post(const AncsPhoneModel::Post& post) = 0;
    virtual void remove(std::uint32_t uid) = 0;
    virtual void connect() = 0;    // in range (or back in range)
    virtual void drop() = 0;       // out of range
    virtual bool in_range() const = 0;
    // Radio work waiting for the glasses? (a sleeping SoC is woken for it)
    virtual bool has_pending() const = 0;
    // Moves the phone's queued events and packets into the session; true
    // if it moved anything (a caller may loop until it stops).
    virtual bool pump(AncsSession& session) = 0;
};

// The iPhone as a BLE stack sees it, for the simulator and tests (host only;
// allocates). Wraps AncsPhoneModel: ANCS is hidden until the link is paired,
// and until the user shares notifications; subscribing before pairing fails
// with insufficient authentication; a Control Point write for a uid that is
// gone fails with 0xA2. Events wait in a queue the caller pumps into the
// session (never re-entrant). connect() is the iPhone connecting.
class AncsGattPhone final : public IAncsBle, public IPhoneLink {
public:
    explicit AncsGattPhone(AncsPhoneModel& phone) : phone_(phone) {}

    bool share_notifications = true;  // iOS "share system notifications"
    bool accept_pairing = true;
    bool silent = false;              // stops answering GATT requests (a hung link)

    IAncsBle& ble() override { return *this; }
    std::uint32_t post(const AncsPhoneModel::Post& post) override { return phone_.post(post); }
    void remove(std::uint32_t uid) override { phone_.remove(uid); }
    void connect() override;                   // the iPhone connects (if advertising)
    void drop() override;                      // out of range
    bool in_range() const override { return connected_; }
    bool has_pending() const override { return !events_.empty() || phone_.pending() > 0; }
    // Moves queued events and phone packets into the session; true if any.
    bool pump(AncsSession& session) override;

    bool advertising() const { return advertising_; }
    bool connected() const { return connected_; }
    bool paired() const { return paired_; }
    const std::vector<AncsChar>& subscribe_order() const { return subscribed_; }

    bool advertise(bool on) override;
    bool pair() override;
    bool discover() override;
    bool subscribe(AncsChar ch) override;
    bool write_control(const std::uint8_t* data, std::size_t size) override;
    bool disconnect() override;

private:
    enum class Kind { connected, disconnected, paired, discovered, subscribed, write_done };
    struct Event {
        Kind kind;
        bool ok = true;
        AncsChar ch = AncsChar::data_source;
        std::uint8_t error = 0;
    };
    AncsPhoneModel& phone_;
    std::deque<Event> events_;
    bool advertising_ = false, connected_ = false, paired_ = false, bonded_ = false;
    bool ns_on_ = false, ds_on_ = false;
    std::vector<AncsChar> subscribed_;
};

}  // namespace agent::link
