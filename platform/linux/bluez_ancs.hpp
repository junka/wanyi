#pragma once

// ANCS over BlueZ on the glasses' SoC (Linux, the Wi-Fi/Bluetooth combo
// chip; docs/phone-notify.md). Implements link::IAncsBle with BlueZ's D-Bus
// API (GDBus):
//
//   advertise   org.bluez.LEAdvertisingManager1.RegisterAdvertisement of an
//               exported LEAdvertisement1: connectable ("peripheral"), the
//               glasses' name, appearance "eye-glasses", soliciting ANCS so
//               iOS offers the glasses in Bluetooth settings
//   pair        org.bluez.Device1.Pair on the connected iPhone, with an
//               exported Agent1 (NoInputNoOutput by default: iOS asks the
//               user, the glasses accept)
//   discover    the iPhone's GATT objects BlueZ resolved (ServicesResolved):
//               the ANCS service and its three characteristics; after
//               pairing iOS may add ANCS late (Service Changed), so this
//               waits up to 4 s for it
//   subscribe   GattCharacteristic1.AcquireNotify: a socket that carries
//               every notification as one packet (PropertiesChanged "Value"
//               signals can be coalesced by bluetoothd and lose packets);
//               StartNotify + "Value" as a fallback
//   write       GattCharacteristic1.WriteValue with type "request"; ATT and
//               ANCS errors (0xA0-0xA3) are parsed from the D-Bus error
//
// Single-threaded: open(), iterate() and the session must run on the same
// thread; D-Bus replies and signals are dispatched inside iterate() and go
// straight to the attached AncsSession.
//
// Build: only on Linux with gio-2.0 (CMake option AGENT_WITH_BLUEZ).

#include "ancs_session.hpp"

#include <functional>
#include <memory>
#include <string>

namespace agent::linux_bt {

struct BluezAncsConfig {
    std::string adapter = "hci0";
    std::string name = "Wanyi Glasses";
    // The session bus instead of the system bus (tests against a mock BlueZ).
    bool session_bus = false;
    // Agent1 capability: "NoInputNoOutput" (Just Works), "DisplayYesNo"
    // (numeric comparison; the code goes to on_passkey).
    std::string agent_capability = "NoInputNoOutput";
};

class BluezAncs final : public link::IAncsBle {
public:
    using Log = std::function<void(const std::string& line)>;
    using Passkey = std::function<void(unsigned code)>;

    explicit BluezAncs(BluezAncsConfig config, Log log = {});
    ~BluezAncs() override;
    BluezAncs(const BluezAncs&) = delete;
    BluezAncs& operator=(const BluezAncs&) = delete;

    // Connects to D-Bus, powers the adapter, registers the pairing agent and
    // reads the objects BlueZ already has (a bonded iPhone may be connected).
    bool open(std::string& error);
    void attach(link::AncsSession* session);
    void set_passkey_handler(Passkey handler);
    // Dispatches D-Bus traffic for up to timeout_ms.
    void iterate(int timeout_ms);
    // Milliseconds on the monotonic clock (for AncsSession::tick).
    static std::uint32_t now_ms();

    bool advertise(bool on) override;
    bool pair() override;
    bool discover() override;
    bool subscribe(link::AncsChar ch) override;
    bool write_control(const std::uint8_t* data, std::size_t size) override;
    bool disconnect() override;

    // The connected phone's object path, empty when none.
    std::string device() const;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

// ATT / ANCS error code in a BlueZ D-Bus error ("... ATT error: 0xa2",
// "Insufficient Authentication", "Not paired"); 0 when none is recognizable.
std::uint8_t parse_bluez_att_error(const std::string& name, const std::string& message);

}  // namespace agent::linux_bt
