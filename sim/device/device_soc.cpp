#include "device_soc.hpp"

#include <algorithm>

namespace agent::device {
namespace {

using namespace agent::glasses;

}  // namespace

class SocDevice::Rules final : public IRuleEngine {
public:
    bool evaluate(const AgentEvent& event, AgentDecision& decision) noexcept override {
        if (event.kind != EventKind::sensor) return false;
        decision = AgentDecision{};
        switch (event.sensor) {
            case SensorCode::wake_word:
                return decision.text.assign("我在，请说");
            case SensorCode::gesture:
                return decision.text.assign("收到手势");
            case SensorCode::threshold:
                return decision.text.assign("检测到跌倒");
            case SensorCode::none:
                return false;
        }
        return false;
    }
};

class SocDevice::Output final : public IAgentOutput {
public:
    explicit Output(SocDevice& soc) : soc_(soc) {}
    bool publish(const AgentResponse& response) noexcept override {
        soc_.last_response_ = response.text.c_str();
        ++soc_.stats_.responses;
        if (soc_.log_) {
            soc_.log_(soc_.now_, response.is_error ? "SoC 错误" : "SoC", response.text.c_str());
        }
        IpcMessage hud;
        hud.type = IpcType::hud;
        hud.set_text(response.text.c_str());
        soc_.send_frame(hud);
        IpcMessage haptic;
        haptic.type = IpcType::haptic;
        soc_.send_frame(haptic);
        return true;
    }

private:
    SocDevice& soc_;
};

// Deterministic on-device stand-in: one pending poll, then "SoC: <text>".
class SocDevice::EchoInference final : public IInferenceEngine {
public:
    bool submit(const InferenceRequest& request, RequestId& id) noexcept override {
        ++next_;
        id = next_;
        request_ = request;
        have_request_ = true;
        polls_left_ = 1;
        return true;
    }
    PollStatus poll(RequestId id, AgentDecision& decision) noexcept override {
        if (id != next_ || !have_request_) return PollStatus::failed;
        if (polls_left_ > 0) {
            --polls_left_;
            return PollStatus::pending;
        }
        decision = AgentDecision{};
        if (!decision.text.append("SoC: ") ||
            !decision.text.append(request_.event.text.c_str(), request_.event.text.size())) {
            return PollStatus::failed;
        }
        have_request_ = false;
        return PollStatus::ready;
    }
    void cancel(RequestId id) noexcept override {
        if (id == next_) have_request_ = false;
    }

private:
    InferenceRequest request_;
    RequestId next_ = 0;
    std::uint8_t polls_left_ = 0;
    bool have_request_ = false;
};

SocDevice::SocDevice(DeviceLink& link, SocDeviceConfig config, LineSink log)
    : link_(link), config_(config), log_(std::move(log)), tool_policy_(ToolVerdict::deny) {
    rules_ = std::make_unique<Rules>();
    output_ = std::make_unique<Output>(*this);
    inference_ = config_.echo_inference ? std::make_unique<EchoInference>() : nullptr;
    tool_policy_.set("echo", ToolVerdict::allow);
    ITaskRouter& router = config_.router_link != nullptr ? *config_.router_link : router_;
    IInferenceEngine* inference =
        config_.inference_link != nullptr ? config_.inference_link : inference_.get();
    ContextBudget budget;
    budget.max_tokens = 2048;
    core_ = std::make_unique<AgentCore>(
        events_, store_, router, store_, tokens_, nullptr, *rules_, *output_, inference,
        &network_, &tools_, budget,
        AgentTimeouts{config_.wait_timeout_ms, 0}, AgentLimits{}, &tool_policy_);
}

SocDevice::~SocDevice() = default;

void SocDevice::send_frame(const IpcMessage& message) {
    if (!link_.send(message) && log_) {
        log_(now_, "SoC", "核间链路断开，回复未送达");
    }
}

void SocDevice::wake(std::uint64_t now_ms, const Trigger& trigger) {
    ++stats_.triggers;
    const bool was_awake = awake_ || booting_;
    if (!was_awake) {
        booting_ = true;
        awake_ = false;
        if (slept_) {
            ready_at_ = now_ms + config_.resume_ms;
            if (log_) log_(now_, "SoC", "收到触发，从休眠恢复 " + std::to_string(config_.resume_ms) + " ms");
        } else {
            ready_at_ = now_ms + config_.boot_ms;
            ++stats_.boots;
            if (log_) log_(now_, "SoC", "收到触发，冷启动 " + std::to_string(config_.boot_ms) + " ms");
        }
    }
    last_busy_ = now_ms;
    // Queue the trigger's work: a wake word with text is a spoken request,
    // anything else is a sensor event handled by the rule core.
    AgentEvent event;
    event.id = ++next_event_id_;
    event.timestamp_ms = now_ms;
    if (trigger.reason == TriggerReason::wake_word) {
        if (trigger.detail[0] != '\0') {
            event.kind = EventKind::user_text;
            event.text.assign(trigger.detail);
        } else {
            event.kind = EventKind::sensor;
            event.sensor = SensorCode::wake_word;
        }
    } else if (trigger.reason == TriggerReason::touch) {
        event.kind = EventKind::sensor;
        event.sensor = SensorCode::gesture;
    } else {
        event.kind = EventKind::sensor;
        event.sensor = SensorCode::threshold;
        event.text.assign(trigger.detail[0] != '\0' ? trigger.detail : "sensor");
    }
    if (!events_.try_push(event) && log_) {
        log_(now_, "SoC", "事件队列已满");
    }
    (void)was_awake;
}

void SocDevice::tick(std::uint64_t now_ms) {
    now_ = now_ms;
    IpcMessage incoming;
    while (link_.receive(incoming)) {
        if (incoming.type != IpcType::trigger) continue;
        wake(now_ms, incoming.trigger);
    }
    if (booting_ && now_ms >= ready_at_) {
        booting_ = false;
        awake_ = true;
        last_busy_ = now_ms;
        IpcMessage awake;
        awake.type = IpcType::awake_notice;
        send_frame(awake);
        if (log_) log_(now_, "SoC", "就绪");
    }
    if (!awake_) return;
    ++stats_.awake_ms;
    if (config_.pump) config_.pump();
    const TickResult result = core_->tick(static_cast<std::uint32_t>(now_ms));
    const bool busy = result != TickResult::idle || core_->state() != AgentState::idle ||
                      core_->active_turns() > 0;
    if (busy) {
        last_busy_ = now_ms;
    } else if (now_ms - last_busy_ >= config_.idle_timeout_ms) {
        awake_ = false;
        slept_ = true;
        ++stats_.sleep_notices;
        IpcMessage sleep;
        sleep.type = IpcType::sleep_notice;
        send_frame(sleep);
        if (log_) log_(now_, "SoC", "空闲休眠");
    }
}

}  // namespace agent::device
