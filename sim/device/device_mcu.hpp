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

// The MCU runs three periodic task classes over the 1 ms base tick, like the
// FreeRTOS tasks the full simulator models: the IPC task (1 ms, highest
// priority: SoC frames must not wait), the sensor/input task (10 ms) and the
// rule-core task (5 ms: AgentCore in rule-only mode). Costs are modeled in
// milliseconds so the worst-case per-task time and the wake latency can be
// reported on the virtual clock.
struct McuSchedulerConfig {
    std::uint64_t ipc_period_ms = 1;
    std::uint64_t sensor_period_ms = 10;
    std::uint64_t rule_period_ms = 5;
    std::uint64_t ipc_cost_ms = 1;
    std::uint64_t sensor_cost_ms = 1;
    std::uint64_t rule_cost_ms = 2;
};

struct McuTaskTiming {
    std::uint32_t runs = 0;
    std::uint64_t total_ms = 0;
    std::uint64_t worst_ms = 0;
};

struct McuDeviceStats {
    std::uint32_t triggers = 0;
    std::uint32_t frames_in = 0;
    std::uint32_t hud = 0;
    std::uint32_t haptics = 0;
    std::uint32_t local_replies = 0;
    McuTaskTiming ipc_task;
    McuTaskTiming sensor_task;
    McuTaskTiming rule_task;
    // Time from a trigger sent to the SoC to the first frame back (awake or
    // HUD); 0 when no round trip completed.
    std::uint64_t last_wake_latency_ms = 0;
    std::uint64_t worst_wake_latency_ms = 0;
};

class McuDevice {
public:
    using LineSink = std::function<void(std::uint64_t now_ms, const char* tag, const std::string& text)>;

    McuDevice(DeviceLink& link, LineSink log = {}, McuSchedulerConfig scheduler = {});
    ~McuDevice();
    const McuSchedulerConfig& scheduler() const { return scheduler_; }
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
    McuSchedulerConfig scheduler_;
    std::uint64_t now_ = 0;
    std::uint64_t next_ipc_ = 0;
    std::uint64_t next_sensor_ = 0;
    std::uint64_t next_rule_ = 0;
    bool pending_wake_ = false;
    std::uint64_t wake_sent_at_ = 0;
    std::uint32_t next_event_ = 0;
    bool soc_awake_ = false;
    std::string last_hud_;
    std::string last_local_reply_;
    McuDeviceStats stats_;
};

}  // namespace agent::device
