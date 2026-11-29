#pragma once

// mDNS / DNS-SD for the link: the SoC advertises _wanyi._tcp with its device
// id in the TXT record; the phone browses and resolves to host and port.
// Uses <dns_sd.h> (Apple's mDNSResponder; avahi-compat-libdns_sd on Linux).
// Without it, available() is false and the phone needs a manual address.

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace agent::link {

struct DiscoveredDevice {
    std::string service_name;  // Shown to the user.
    std::string host;          // e.g. "glasses.local."
    std::uint16_t port = 0;
    std::string device_id;     // From TXT "id"; empty if absent.
};

bool discovery_available() noexcept;

class LinkAdvertiser {
public:
    LinkAdvertiser();
    ~LinkAdvertiser();
    LinkAdvertiser(const LinkAdvertiser&) = delete;
    LinkAdvertiser& operator=(const LinkAdvertiser&) = delete;

    bool start(const std::string& name, std::uint16_t port, const std::string& device_id,
               std::string& error);
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Browses and resolves on its own thread. on_change (optional, thread-safe)
// fires when the device list changes.
class LinkBrowser {
public:
    LinkBrowser();
    ~LinkBrowser();
    LinkBrowser(const LinkBrowser&) = delete;
    LinkBrowser& operator=(const LinkBrowser&) = delete;

    bool start(std::function<void()> on_change, std::string& error);
    void stop();
    std::vector<DiscoveredDevice> devices() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace agent::link
