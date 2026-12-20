#include "device_mcu.hpp"

#include <algorithm>
#include <cstring>

namespace agent::device {
namespace {

using namespace agent::glasses;

}  // namespace

class McuDevice::Rules final : public IRuleEngine {
public:
    bool evaluate(const AgentEvent& event, AgentDecision& decision) noexcept override {
        if (event.kind != EventKind::sensor) return false;
        decision = AgentDecision{};
        switch (event.sensor) {
            case SensorCode::wake_word:
                return decision.text.assign("聆听中…");
            case SensorCode::threshold:
                return decision.text.assign("检测到跌倒，正在通知紧急联系人");
            case SensorCode::gesture:
                return decision.text.assign("收到手势");
            case SensorCode::none:
                return false;
        }
        return false;
    }
};

class McuDevice::Output final : public IAgentOutput {
public:
    explicit Output(McuDevice& mcu) : mcu_(mcu) {}
    bool publish(const AgentResponse& response) noexcept override {
        mcu_.show(response.text.c_str());
        return true;
    }

private:
    McuDevice& mcu_;
};

McuDevice::McuDevice(DeviceLink& link, LineSink log) : link_(link), log_(std::move(log)) {
    rules_ = std::make_unique<Rules>();
    output_ = std::make_unique<Output>(*this);
    core_ = std::make_unique<AgentCore>(events_, store_, router_, store_, tokens_, nullptr, *rules_,
                                        *output_, nullptr, nullptr, nullptr, ContextBudget{},
                                        AgentTimeouts{1000, 0}, AgentLimits{});
}

McuDevice::~McuDevice() = default;

void McuDevice::send_trigger(Trigger trigger, const char* note) {
    IpcMessage message;
    message.type = IpcType::trigger;
    message.trigger = trigger;
    if (!link_.send(message)) {
        if (log_) log_(now_, "MCU", "核间链路断开，触发被丢弃");
        return;
    }
    ++stats_.triggers;
    if (log_) {
        std::string line = std::string(soc_awake_ ? "通知 SoC：" : "唤醒 SoC：") +
                           reason_name(trigger.reason) + "/" + label_name(trigger.label);
        if (note != nullptr && note[0] != '\0') line += std::string(" ") + note;
        log_(now_, "MCU", line);
    }
}

void McuDevice::show(const std::string& text) {
    last_local_reply_ = text;
    ++stats_.local_replies;
    if (log_) log_(now_, "MCU", "显示：" + text);
}

void McuDevice::wake_word(const char* utterance) {
    Trigger trigger;
    trigger.reason = TriggerReason::wake_word;
    if (utterance != nullptr) trigger.set_detail(utterance);
    send_trigger(trigger, utterance);
    AgentEvent event;
    event.kind = EventKind::sensor;
    event.sensor = SensorCode::wake_word;
    event.id = ++next_event_;
    event.timestamp_ms = now_;
    events_.try_push(event);
}

void McuDevice::tap() {
    Trigger trigger;
    trigger.reason = TriggerReason::touch;
    send_trigger(trigger, nullptr);
}

void McuDevice::fall() {
    Trigger trigger;
    trigger.reason = TriggerReason::sensor;
    trigger.label = Label::hazard;
    send_trigger(trigger, "跌倒");
    AgentEvent event;
    event.kind = EventKind::sensor;
    event.sensor = SensorCode::threshold;
    event.id = ++next_event_;
    event.timestamp_ms = now_;
    event.text.assign("fall");
    events_.try_push(event);
}

void McuDevice::tick(std::uint64_t now_ms) {
    now_ = now_ms;
    IpcMessage incoming;
    while (link_.receive(incoming)) {
        ++stats_.frames_in;
        switch (incoming.type) {
            case IpcType::hud:
                last_hud_ = incoming.text;
                ++stats_.hud;
                if (log_) log_(now_, "MCU", "显示（SoC）：" + last_hud_);
                break;
            case IpcType::haptic:
                ++stats_.haptics;
                break;
            case IpcType::awake_notice:
                soc_awake_ = true;
                break;
            case IpcType::sleep_notice:
                soc_awake_ = false;
                break;
            default:
                break;
        }
    }
    core_->tick(static_cast<std::uint32_t>(now_ms));
}

}  // namespace agent::device
