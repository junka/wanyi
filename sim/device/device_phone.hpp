#pragma once

// Layer 2 phone-side service: the same LinkService/PhoneAgent stack the
// simulator uses (platform/link), as a separate minimal process/thread that
// the SoC device talks to over the real encrypted loopback link. It answers
// route and infer calls with a deterministic local model, so the device-side
// SoC software can be validated against the real link protocol without a
// phone or cloud account.

#include "linux_adapters.hpp"
#include "link_endpoint.hpp"
#include "link_rpc.hpp"
#include "pairing_store.hpp"
#include "phone_agent.hpp"

#include <functional>
#include <memory>
#include <string>

namespace agent::device {

struct PhoneDeviceStats {
    std::uint32_t routes = 0;
    std::uint32_t inferences = 0;
    std::uint32_t connected_events = 0;
};

class PhoneDevice {
public:
    using LineSink = std::function<void(const char* tag, const std::string& text)>;

    PhoneDevice(std::uint16_t port, std::string pair_code, std::string id = "device-phone",
                LineSink log = {});
    ~PhoneDevice();
    PhoneDevice(const PhoneDevice&) = delete;
    PhoneDevice& operator=(const PhoneDevice&) = delete;

    bool start(std::string& error);
    void stop();
    bool connected() const { return link_ && link_->connected(); }
    // Drains the link and answers in-flight jobs; call from the owner loop.
    void tick();
    const PhoneDeviceStats& stats() const { return stats_; }
    const std::string& last_error() const { return last_error_; }

private:
    class EchoModel;

    std::string id_;
    LineSink log_;
    std::uint16_t port_ = 0;
    std::string pair_code_;
    link::MemoryPairingStore store_;
    std::unique_ptr<link::LinkEndpoint> link_;
    std::unique_ptr<EchoModel> model_;
    std::unique_ptr<link::PhoneAgent> agent_;
    std::unique_ptr<link::PhoneRouter> router_;
    std::unique_ptr<link::PhoneEngine> engine_;
    std::unique_ptr<link::LinkService> service_;
    PhoneDeviceStats stats_;
    std::string last_error_;
};

// SoC-side link client for the device simulator: listens on loopback (port 0
// picks a free one) and exposes LinkTaskRouter / LinkInferenceEngine to the
// SocDevice. The phone connects with the printed pair code.
class SocLinkClient {
public:
    SocLinkClient(std::string pair_code = "123456", std::string id = "device-soc");
    ~SocLinkClient();
    SocLinkClient(const SocLinkClient&) = delete;
    SocLinkClient& operator=(const SocLinkClient&) = delete;

    bool start(std::string& error);
    void stop();
    std::uint16_t port() const { return port_; }
    const std::string& pair_code() const { return pair_code_; }
    bool connected() const { return link_ && link_->connected(); }
    void pump();
    link::LinkTaskRouter& router() { return *router_; }
    link::LinkInferenceEngine& inference() { return *inference_; }
    const std::string& last_error() const { return last_error_; }

private:
    std::string id_;
    std::string pair_code_;
    std::uint16_t port_ = 0;
    link::MemoryPairingStore store_;
    std::unique_ptr<link::LinkEndpoint> link_;
    std::unique_ptr<link::LinkRemote> remote_;
    std::unique_ptr<link::LinkTaskRouter> router_;
    std::unique_ptr<link::LinkInferenceEngine> inference_;
    std::string last_error_;
};

}  // namespace agent::device
