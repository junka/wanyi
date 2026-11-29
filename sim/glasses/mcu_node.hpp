#pragma once

// The MCU (FreeRTOS) side of the glasses, written as the tasks a firmware
// would run, each stepped by the simulator's virtual clock:
//
//   camera ISR      -> frame queue (2 deep, oldest dropped)
//   perception task -> tiny model on the thumbnail -> skills -> trigger
//   sensor task     -> wake word / touch / IMU -> local rules (AgentCore in
//                      rule-only mode: no model, no network) and skills
//   ipc task        -> triggers to the SoC; display lines and power notices
//                      from the SoC
//
// The MCU never waits for the SoC: it shows instant feedback itself and
// hands richer work over through the IPC link.

#include "agent/agent_core.hpp"
#include "app_api.hpp"
#include "devices.hpp"
#include "ipc.hpp"
#include "linux_adapters.hpp"
#include "models.hpp"
#include "power.hpp"

#include <array>
#include <deque>
#include <functional>
#include <memory>
#include <vector>

namespace agent::glasses {

struct McuStats {
    std::uint32_t frames_in = 0;
    std::uint32_t frames_dropped = 0;  // Arrived while the queue was full.
    std::uint32_t inferences = 0;
    std::uint32_t triggers = 0;
    SimTime busy_ms = 0;  // Time spent in the tiny model.
};

class McuNode : private McuContext {
public:
    McuNode(ITinyModel& model, IpcLink& ipc, Display& display, PowerMeter& power, LogSink log);
    ~McuNode() override;

    void add_skill(McuSkill* skill);
    // Camera ISR / DMA completion (MCU tap of the MIPI splitter).
    void on_frame(const FramePtr& frame);
    void on_sensor(SensorKind kind, SimTime now);
    void tick(SimTime now);

    using PerceptionObserver = std::function<void(const PerceptionResult&)>;
    void set_perception_observer(PerceptionObserver observer) { observer_ = std::move(observer); }
    const McuStats& stats() const { return stats_; }
    bool soc_awake() const override { return soc_awake_; }
    std::uint32_t haptics() const { return haptics_; }

private:
    class Rules;
    class Tools;
    class Output;

    // McuContext
    SimTime now() const override { return now_; }
    void show(const char* text) override;
    void haptic() override;

    void send_trigger(const Trigger& trigger, const char* skill_name);
    void run_perception();
    void run_sensors();
    void run_ipc();

    ITinyModel& model_;
    IpcLink& ipc_;
    Display& display_;
    PowerMeter& power_;
    LogSink log_;
    std::vector<McuSkill*> skills_;
    PerceptionObserver observer_;
    SimTime now_ = 0;

    // Fixed-depth queues, as FreeRTOS queues would be.
    std::deque<FramePtr> frames_;
    std::deque<SensorEvent> sensors_;
    FramePtr in_model_;
    SimTime model_done_at_ = 0;
    bool soc_awake_ = false;
    std::uint32_t haptics_ = 0;
    McuStats stats_;

    // Rule-only agent core for instant local responses.
    std::unique_ptr<Rules> rules_;
    std::unique_ptr<Tools> tools_;
    std::unique_ptr<Output> output_;
    linux_port::FixedEventQueue events_;
    linux_port::LinuxAgentStore store_;
    linux_port::StubTaskRouter router_;
    linux_port::ApproxTokenCounter tokens_;
    linux_port::StaticToolPolicy policy_;
    std::unique_ptr<AgentCore> core_;
    std::uint32_t next_event_ = 1;
};

}  // namespace agent::glasses
