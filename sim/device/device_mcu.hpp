#pragma once

// Layer 2 device simulation: the MCU-side software as it runs on a minimal
// RTOS-like loop (docs/device-sim.md). No camera, no tiny model, no UI
// renderer: fixed-capacity AgentCore in rule-only mode, a bounded rule table
// for instant feedback, sensor inputs, and the IPC frames to the SoC.

#include "agent/agent_core.hpp"
#include "device_link.hpp"
#include "linux_adapters.hpp"

#include <functional>
#include <string>

namespace agent::device {

struct McuDeviceStats {
    std::uint32_t triggers = 0;
    std::uint32_t frames_in = 0;
    std::uint32_t hud = 0;
    std::uint32_t haptics = 0;
    std::uint32_t local_replies = 0;
};

class McuDevice {
public:
    using LineSink = std::function<void(std::uint64_t now_ms, const char* tag, const std::string& text)>;

    McuDevice(DeviceLink& link, LineSink log = {});
    ~McuDevice();
    McuDevice(const McuDevice&) = delete;
    McuDevice& operator=(const McuDevice&) = delete;

    // Wearer/sensor inputs. `utterance` (optional) rides in the trigger
    // detail; the SoC treats it as the spoken text after the wake word.
    void wake_word(const char* utterance = nullptr);
    void tap();
    void fall();

    // One firmware iteration: drain IPC from the SoC, then step the rule core.
    void tick(std::uint64_t now_ms);

    bool soc_awake() const { return soc_awake_; }
    std::uint32_t haptics() const { return stats_.haptics; }
    const std::string& last_hud() const { return last_hud_; }
    const std::string& last_local_reply() const { return last_local_reply_; }
    const McuDeviceStats& stats() const { return stats_; }

private:
    class Rules;
    class Output;

    void send_trigger(glasses::Trigger trigger, const char* note);
    void show(const std::string& text);

    DeviceLink& link_;
    LineSink log_;
    linux_port::FixedEventQueue events_;
    linux_port::LinuxAgentStore store_;
    linux_port::StubTaskRouter router_;
    linux_port::ApproxTokenCounter tokens_;
    std::unique_ptr<Rules> rules_;
    std::unique_ptr<Output> output_;
    std::unique_ptr<AgentCore> core_;
    std::uint64_t now_ = 0;
    std::uint32_t next_event_ = 0;
    bool soc_awake_ = false;
    std::string last_hud_;
    std::string last_local_reply_;
    McuDeviceStats stats_;
};

}  // namespace agent::device
