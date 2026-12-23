#pragma once

// Layer 2 device simulation: the SoC-side software as a minimal Linux-style
// process loop (docs/device-sim.md): boots on an MCU trigger, runs the agent
// core with a deterministic local inference backend, answers over the IPC
// link (HUD frames to the MCU), and sleeps after an idle timeout.

#include "agent/agent_core.hpp"
#include "device_link.hpp"
#include "linux_adapters.hpp"

#include <functional>
#include <string>

namespace agent::device {

struct SocDeviceConfig {
    std::uint64_t boot_ms = 50;
    std::uint64_t resume_ms = 5;
    std::uint64_t idle_timeout_ms = 600;
    std::uint32_t wait_timeout_ms = 2000;
    bool echo_inference = true;
    // Optional external backends (for example the link to a phone service):
    // when router_link is non-null, every route and inference request goes
    // there instead of the deterministic local stubs; pump() runs before each
    // core tick, connected() gates whether the SoC should wait for the link.
    agent::ITaskRouter* router_link = nullptr;
    agent::IInferenceEngine* inference_link = nullptr;
    std::function<void()> pump;
    std::function<bool()> link_connected;
};

struct SocDeviceStats {
    std::uint32_t triggers = 0;
    std::uint32_t boots = 0;
    std::uint32_t responses = 0;
    std::uint32_t sleep_notices = 0;
    std::uint32_t awake_ms = 0;
};

class SocDevice {
public:
    using LineSink = std::function<void(std::uint64_t now_ms, const char* tag, const std::string& text)>;

    SocDevice(DeviceLink& link, SocDeviceConfig config = {}, LineSink log = {});
    ~SocDevice();
    SocDevice(const SocDevice&) = delete;
    SocDevice& operator=(const SocDevice&) = delete;

    void tick(std::uint64_t now_ms);
    bool awake() const { return awake_; }
    bool booting() const { return booting_; }
    const SocDeviceStats& stats() const { return stats_; }
    const std::string& last_response() const { return last_response_; }

private:
    class Rules;
    class Output;
    class EchoInference;

    void wake(std::uint64_t now_ms, const glasses::Trigger& trigger);
    void send_frame(const glasses::IpcMessage& message);

    DeviceLink& link_;
    SocDeviceConfig config_;
    LineSink log_;
    linux_port::FixedEventQueue events_;
    linux_port::LinuxAgentStore store_;
    linux_port::StubTaskRouter router_;
    linux_port::ApproxTokenCounter tokens_;
    linux_port::LoopbackNetworkClient network_;
    linux_port::DemoToolExecutor tools_;
    linux_port::StaticToolPolicy tool_policy_;
    std::unique_ptr<Rules> rules_;
    std::unique_ptr<Output> output_;
    std::unique_ptr<EchoInference> inference_;
    std::unique_ptr<AgentCore> core_;
    std::uint64_t now_ = 0;
    std::uint64_t ready_at_ = 0;
    std::uint64_t last_busy_ = 0;
    bool booting_ = false;
    bool awake_ = false;
    bool slept_ = false;  // powered and booted before: a wake is a resume
    std::uint32_t next_event_id_ = 0;
    std::string last_response_;
    SocDeviceStats stats_;
};

}  // namespace agent::device
