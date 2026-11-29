#include "mcu_node.hpp"

#include <cstring>

namespace agent::glasses {

// Wake word and fall get an immediate answer on the MCU, before (or
// without) the SoC: the user sees the glasses react within milliseconds.
class McuNode::Rules final : public IRuleEngine {
public:
    bool evaluate(const AgentEvent& event, AgentDecision& decision) noexcept override {
        if (event.kind != EventKind::sensor) {
            return false;
        }
        decision = AgentDecision{};
        switch (event.sensor) {
            case SensorCode::wake_word:
                return decision.text.assign("聆听中…");
            case SensorCode::threshold:  // Fall detected by the IMU rule.
                decision.kind = DecisionKind::call_tool;
                return decision.tool_name.assign("alert") && decision.tool_args.assign("跌倒");
            case SensorCode::gesture:
            case SensorCode::none:
                return false;
        }
        return false;
    }
};

class McuNode::Tools final : public ISystemToolExecutor {
public:
    explicit Tools(McuNode& mcu) : mcu_(mcu) {}
    bool describe(ToolCatalog& catalog) noexcept override {
        catalog = ToolCatalog{};
        ToolDescriptor& tool = catalog.items[0];
        tool.name.assign("alert");
        tool.description.assign("Buzz and show an alert on the glasses.");
        tool.arg_hint.assign("What happened.");
        tool.user_only = true;
        catalog.count = 1;
        return true;
    }
    bool submit(const ToolRequest& request, RequestId& id) noexcept override {
        if (!request.name.equals("alert")) {
            return false;
        }
        for (int i = 0; i < 3; ++i) {
            mcu_.haptic();
        }
        result_.assign("⚠ 检测到");
        result_.append(request.args.c_str(), request.args.size());
        id = ++next_;
        pending_ = id;
        return true;
    }
    PollStatus poll(RequestId id, Text& result) noexcept override {
        if (id == 0 || id != pending_) {
            return PollStatus::failed;
        }
        pending_ = 0;
        result = result_;
        return PollStatus::ready;
    }

private:
    McuNode& mcu_;
    Text result_;
    RequestId next_ = 0;
    RequestId pending_ = 0;
};

class McuNode::Output final : public IAgentOutput {
public:
    explicit Output(McuNode& mcu) : mcu_(mcu) {}
    bool publish(const AgentResponse& response) noexcept override {
        mcu_.show(response.text.c_str());
        return true;
    }

private:
    McuNode& mcu_;
};

McuNode::McuNode(ITinyModel& model, IpcLink& ipc, Display& display, PowerMeter& power, LogSink log)
    : model_(model), ipc_(ipc), display_(display), power_(power), log_(std::move(log)) {
    rules_ = std::make_unique<Rules>();
    tools_ = std::make_unique<Tools>(*this);
    output_ = std::make_unique<Output>(*this);
    policy_.set("alert", ToolVerdict::allow);
    core_ = std::make_unique<AgentCore>(events_, store_, router_, store_, tokens_, nullptr, *rules_,
                                        *output_, nullptr, nullptr, tools_.get(), ContextBudget{},
                                        AgentTimeouts{1000, 0}, AgentLimits{}, &policy_);
    power_.set(Rail::mcu, power_.profile().mcu_idle_mw, 0);
}

McuNode::~McuNode() = default;

void McuNode::add_skill(McuSkill* skill) {
    if (skill != nullptr && skills_.size() < 16) {
        skills_.push_back(skill);
    }
}

void McuNode::on_frame(const FramePtr& frame) {
    ++stats_.frames_in;
    if (frames_.size() >= 2) {
        frames_.pop_front();
        ++stats_.frames_dropped;
    }
    frames_.push_back(frame);
}

void McuNode::on_sensor(SensorKind kind, SimTime now) {
    if (sensors_.size() >= 8) {
        sensors_.pop_front();
    }
    sensors_.push_back({kind, now});
}

void McuNode::show(const char* text) { display_.show(now_, Core::mcu, text); }

void McuNode::haptic() {
    ++haptics_;
    if (log_) {
        log_(now_, "MCU", "振动");
    }
}

void McuNode::send_trigger(const Trigger& trigger, const char* skill_name) {
    IpcMessage message;
    message.type = IpcType::trigger;
    message.trigger = trigger;
    message.trigger.t = now_;
    if (!ipc_.send(Core::mcu, message, now_)) {
        if (log_) {
            log_(now_, "MCU", "核间队列已满，触发被丢弃");
        }
        return;
    }
    ++stats_.triggers;
    if (log_) {
        std::string line = std::string(soc_awake_ ? "通知 SoC：" : "唤醒 SoC：") +
                           reason_name(trigger.reason) + "/" + label_name(trigger.label);
        if (skill_name != nullptr) {
            line += "（技能 " + std::string(skill_name) + "）";
        }
        if (trigger.detail[0] != '\0') {
            line += " " + std::string(trigger.detail);
        }
        log_(now_, "MCU", line);
    }
}

void McuNode::run_perception() {
    if (in_model_ && now_ >= model_done_at_) {
        const PerceptionResult result = model_.infer(*in_model_);
        in_model_.reset();
        ++stats_.inferences;
        if (observer_) {
            observer_(result);
        }
        for (std::size_t i = 0; i < skills_.size(); ++i) {
            Trigger wake;
            if (skills_[i]->on_perception(result, *this, wake)) {
                wake.reason = TriggerReason::perception;
                wake.skill = static_cast<std::uint8_t>(i);
                if (wake.frame_seq == 0) {
                    wake.frame_seq = result.frame_seq;
                }
                send_trigger(wake, skills_[i]->name());
            }
        }
    }
    if (!in_model_ && !frames_.empty()) {
        in_model_ = frames_.front();
        frames_.pop_front();
        const SimTime latency = model_.latency_ms();
        model_done_at_ = now_ + latency;
        stats_.busy_ms += latency;
        power_.add_burst(Rail::mcu, power_.profile().mcu_infer_mw, latency);
    }
}

void McuNode::run_sensors() {
    while (!sensors_.empty()) {
        const SensorEvent event = sensors_.front();
        sensors_.pop_front();
        AgentEvent rule_event;
        rule_event.kind = EventKind::sensor;
        rule_event.id = next_event_++;
        bool to_core = false;
        if (event.kind == SensorKind::wake_word) {
            rule_event.sensor = SensorCode::wake_word;
            to_core = true;
            Trigger wake;
            wake.reason = TriggerReason::wake_word;
            send_trigger(wake, nullptr);
        } else if (event.kind == SensorKind::fall) {
            rule_event.sensor = SensorCode::threshold;
            to_core = true;
        }
        if (to_core) {
            events_.try_push(rule_event);
        }
        for (std::size_t i = 0; i < skills_.size(); ++i) {
            Trigger wake;
            if (skills_[i]->on_sensor(event, *this, wake)) {
                wake.skill = static_cast<std::uint8_t>(i);
                send_trigger(wake, skills_[i]->name());
            }
        }
    }
}

void McuNode::run_ipc() {
    IpcMessage message;
    while (ipc_.receive(Core::mcu, now_, message)) {
        switch (message.type) {
            case IpcType::hud:
                display_.show(now_, Core::soc, message.text);
                break;
            case IpcType::awake_notice:
                soc_awake_ = true;
                break;
            case IpcType::sleep_notice:
                soc_awake_ = false;
                break;
            case IpcType::trigger:
                break;
        }
    }
}

void McuNode::tick(SimTime now) {
    now_ = now;
    run_ipc();
    run_sensors();
    run_perception();
    core_->tick(static_cast<std::uint32_t>(now));
}

}  // namespace agent::glasses
