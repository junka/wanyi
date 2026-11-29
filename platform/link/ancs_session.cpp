#include "ancs_session.hpp"

namespace agent::link {
namespace {

constexpr std::uint32_t kStepTimeoutMs = 15000;
constexpr std::uint32_t kPermissionRetryMs = 10000;

bool needs_security(std::uint8_t att_error) noexcept {
    return att_error == kAttInsufficientAuthentication || att_error == kAttInsufficientEncryption;
}

}  // namespace

const char* AncsSession::state_name(State s) noexcept {
    switch (s) {
        case State::stopped: return "stopped";
        case State::advertising: return "advertising";
        case State::connected: return "connected";
        case State::pairing: return "pairing";
        case State::waiting: return "waiting";
        case State::subscribing: return "subscribing";
        case State::ready: return "ready";
    }
    return "?";
}

void AncsSession::enter(State s) noexcept {
    state_ = s;
    entered_ = now_;
}

void AncsSession::start(std::uint32_t now_ms) noexcept {
    now_ = now_ms;
    client_.reset();
    enter(State::advertising);
    ble_.advertise(true);
}

void AncsSession::stop() noexcept {
    if (state_ == State::stopped) return;
    ble_.advertise(false);
    if (state_ != State::advertising) ble_.disconnect();
    client_.reset();
    enter(State::stopped);
}

void AncsSession::restart() noexcept {
    client_.reset();
    ble_.disconnect();
    enter(State::advertising);
    ble_.advertise(true);
}

void AncsSession::on_connected(bool bonded) noexcept {
    if (state_ == State::stopped) return;
    ++connections_;
    bonded_ = bonded;
    pair_tried_ = false;
    ds_ready_ = false;
    client_.reset();
    ble_.advertise(false);
    enter(State::connected);
    if (!ble_.discover()) restart();
}

void AncsSession::on_disconnected() noexcept {
    if (state_ == State::stopped) return;
    client_.reset();
    ds_ready_ = false;
    enter(State::advertising);
    ble_.advertise(true);
}

void AncsSession::on_paired(bool ok) noexcept {
    if (state_ != State::pairing) return;
    if (!ok) {
        restart();
        return;
    }
    bonded_ = true;
    // ANCS shows up (or becomes readable) once the link is encrypted.
    enter(State::connected);
    if (!ble_.discover()) restart();
}

void AncsSession::on_discovered(bool found) noexcept {
    if (state_ != State::connected && state_ != State::waiting) return;
    if (found) {
        enter(State::subscribing);
        if (!ble_.subscribe(AncsChar::data_source)) restart();
        return;
    }
    if (!bonded_ && !pair_tried_) {
        pair_tried_ = true;
        enter(State::pairing);
        if (!ble_.pair()) restart();
        return;
    }
    enter(State::waiting);  // bonded, but iOS does not share notifications (yet)
}

void AncsSession::on_subscribed(AncsChar ch, bool ok, std::uint8_t att_error) noexcept {
    if (state_ != State::subscribing) return;
    if (!ok) {
        if (needs_security(att_error) && !pair_tried_) {
            pair_tried_ = true;
            enter(State::pairing);
            if (!ble_.pair()) restart();
        } else {
            restart();
        }
        return;
    }
    if (ch == AncsChar::data_source) {
        ds_ready_ = true;
        if (!ble_.subscribe(AncsChar::notification_source)) restart();
    } else if (ch == AncsChar::notification_source && ds_ready_) {
        client_.reset();
        enter(State::ready);
    }
}

void AncsSession::on_notify(AncsChar ch, const std::uint8_t* data, std::size_t size) noexcept {
    if (state_ != State::ready && state_ != State::subscribing) return;
    if (ch == AncsChar::notification_source) {
        client_.on_notification_source(data, size);
    } else if (ch == AncsChar::data_source) {
        client_.on_data_source(data, size);
    }
}

void AncsSession::on_write_done(bool ok, std::uint8_t att_error) noexcept {
    if (!ok) client_.on_control_error(att_error);
}

bool AncsSession::write_control(const std::uint8_t* data, std::size_t size) {
    return state_ == State::ready && ble_.write_control(data, size);
}

void AncsSession::tick(std::uint32_t now_ms) noexcept {
    now_ = now_ms;
    client_.tick(now_ms);
    switch (state_) {
        case State::connected:
        case State::pairing:
        case State::subscribing:
            if (now_ms - entered_ > kStepTimeoutMs) restart();
            break;
        case State::waiting:
            if (now_ms - entered_ > kPermissionRetryMs) {
                enter(State::connected);
                if (!ble_.discover()) restart();
            }
            break;
        default:
            break;
    }
}

// ------------------------------------------------------- GATT-level phone

void AncsGattPhone::connect() {
    if (!advertising_ || connected_) return;
    connected_ = true;
    advertising_ = false;
    paired_ = bonded_;  // a bonded phone encrypts the link at once
    events_.push_back({Kind::connected, bonded_});
}

void AncsGattPhone::drop() {
    if (!connected_) return;
    connected_ = paired_ = ns_on_ = ds_on_ = false;
    events_.push_back({Kind::disconnected});
}

bool AncsGattPhone::advertise(bool on) {
    advertising_ = on && !connected_;
    return true;
}

bool AncsGattPhone::pair() {
    if (!connected_) return false;
    if (silent) return true;
    paired_ = bonded_ = accept_pairing;
    events_.push_back({Kind::paired, accept_pairing});
    return true;
}

bool AncsGattPhone::discover() {
    if (!connected_) return false;
    if (silent) return true;
    events_.push_back({Kind::discovered, paired_ && share_notifications});
    return true;
}

bool AncsGattPhone::subscribe(AncsChar ch) {
    if (!connected_) return false;
    if (silent) return true;
    if (!paired_) {
        events_.push_back({Kind::subscribed, false, ch, kAttInsufficientAuthentication});
        return true;
    }
    subscribed_.push_back(ch);
    (ch == AncsChar::notification_source ? ns_on_ : ds_on_) = true;
    events_.push_back({Kind::subscribed, true, ch});
    if (ch == AncsChar::notification_source) phone_.announce_existing();
    return true;
}

bool AncsGattPhone::write_control(const std::uint8_t* data, std::size_t size) {
    if (!connected_ || !paired_) return false;
    const std::size_t before = phone_.pending();
    phone_.on_control(data, size);
    // Nothing queued: iOS answers the write with an ATT error instead.
    const bool answered = phone_.pending() > before;
    events_.push_back({Kind::write_done, answered, AncsChar::control_point,
                       answered ? std::uint8_t{0} : kAncsErrorInvalidParameter});
    return true;
}

bool AncsGattPhone::disconnect() {
    if (!connected_) return true;
    connected_ = paired_ = ns_on_ = ds_on_ = false;
    events_.push_back({Kind::disconnected});
    return true;
}

bool AncsGattPhone::pump(AncsSession& session) {
    bool any = false;
    for (;;) {
        if (!events_.empty()) {
            const Event e = events_.front();
            events_.pop_front();
            any = true;
            switch (e.kind) {
                case Kind::connected: session.on_connected(e.ok); break;
                case Kind::disconnected: session.on_disconnected(); break;
                case Kind::paired: session.on_paired(e.ok); break;
                case Kind::discovered: session.on_discovered(e.ok); break;
                case Kind::subscribed: session.on_subscribed(e.ch, e.ok, e.error); break;
                case Kind::write_done: session.on_write_done(e.ok, e.error); break;
            }
            continue;
        }
        AncsPhoneModel::Packet p;
        if (!phone_.take(p)) break;
        any = true;
        // Notifications reach the glasses only on subscribed characteristics.
        const bool ns = p.channel == AncsPhoneModel::Channel::notification_source;
        if (connected_ && (ns ? ns_on_ : ds_on_)) {
            session.on_notify(ns ? AncsChar::notification_source : AncsChar::data_source, p.bytes.data(),
                              p.bytes.size());
        }
    }
    return any;
}

}  // namespace agent::link
