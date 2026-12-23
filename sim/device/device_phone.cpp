#include "device_phone.hpp"

namespace agent::device {

// Deterministic phone model: replies "手机: <text>" after one poll.
class PhoneDevice::EchoModel final : public IInferenceEngine {
public:
    bool submit(const InferenceRequest& request, RequestId& id) noexcept override {
        ++next_;
        id = next_;
        request_ = request;
        active_ = true;
        polls_left_ = 1;
        return true;
    }
    PollStatus poll(RequestId id, AgentDecision& decision) noexcept override {
        if (id != next_ || !active_) return PollStatus::failed;
        if (polls_left_ > 0) {
            --polls_left_;
            return PollStatus::pending;
        }
        decision = AgentDecision{};
        if (!decision.text.append("手机: ") ||
            !decision.text.append(request_.event.text.c_str(), request_.event.text.size())) {
            active_ = false;
            return PollStatus::failed;
        }
        active_ = false;
        return PollStatus::ready;
    }
    void cancel(RequestId id) noexcept override {
        if (id == next_) active_ = false;
    }

private:
    InferenceRequest request_;
    RequestId next_ = 0;
    std::uint8_t polls_left_ = 0;
    bool active_ = false;
};

PhoneDevice::PhoneDevice(std::uint16_t port, std::string pair_code, std::string id, LineSink log)
    : id_(std::move(id)), log_(std::move(log)), port_(port), pair_code_(std::move(pair_code)) {}

PhoneDevice::~PhoneDevice() { stop(); }

bool PhoneDevice::start(std::string& error) {
    if (link_) return true;
    link::LinkConfig config;
    config.role = link::LinkRole::phone;
    config.device_id = id_;
    config.device_name = "模拟手机（设备侧）";
    config.host = "127.0.0.1";
    config.port = port_;
    config.pairings = &store_;
    config.pair_code = pair_code_;
    config.retry_min_ms = 30;
    config.retry_max_ms = 100;
    link_ = std::make_unique<link::LinkEndpoint>(config);
    if (!link_->start(error)) {
        link_.reset();
        return false;
    }
    model_ = std::make_unique<EchoModel>();
    agent_ = std::make_unique<link::PhoneAgent>(*model_, nullptr, nullptr, nullptr,
                                                [this](const std::string& what) {
                                                    if (log_) log_("手机", what);
                                                });
    router_ = std::make_unique<link::PhoneRouter>(*agent_);
    engine_ = std::make_unique<link::PhoneEngine>(*agent_);
    service_ = std::make_unique<link::LinkService>(*link_, *router_, *engine_);
    if (log_) log_("手机", "已连接目标 127.0.0.1:" + std::to_string(port_));
    return true;
}

void PhoneDevice::stop() {
    service_.reset();
    engine_.reset();
    router_.reset();
    agent_.reset();
    model_.reset();
    if (link_) {
        link_->stop();
        link_.reset();
    }
}

void PhoneDevice::tick() {
    if (!link_) return;
    link::LinkMessage message;
    while (link_->receive(message)) {
        if (message.type == "route") ++stats_.routes;
        if (message.type == "infer") ++stats_.inferences;
        service_->handle(message);
    }
    service_->poll();
}

SocLinkClient::SocLinkClient(std::string pair_code, std::string id)
    : id_(std::move(id)), pair_code_(std::move(pair_code)) {}

SocLinkClient::~SocLinkClient() { stop(); }

bool SocLinkClient::start(std::string& error) {
    if (link_) return true;
    link::LinkConfig config;
    config.role = link::LinkRole::soc;
    config.device_id = id_;
    config.device_name = "设备侧 SoC";
    config.pairings = &store_;
    config.pair_code = pair_code_;
    config.port = 0;
    link_ = std::make_unique<link::LinkEndpoint>(config);
    if (!link_->start(error)) {
        link_.reset();
        return false;
    }
    const link::LinkStatus status = link_->status();
    port_ = status.port;
    if (!status.pair_code.empty()) pair_code_ = status.pair_code;
    remote_ = std::make_unique<link::LinkRemote>(*link_, 60000);
    router_ = std::make_unique<link::LinkTaskRouter>(*remote_);
    inference_ = std::make_unique<link::LinkInferenceEngine>(*remote_);
    return true;
}

void SocLinkClient::stop() {
    inference_.reset();
    router_.reset();
    remote_.reset();
    if (link_) {
        link_->stop();
        link_.reset();
    }
}

void SocLinkClient::pump() {
    if (!remote_) return;
    remote_->pump({});
    if (!router_->last_error().empty()) {
        last_error_ = router_->last_error();
        router_->clear_error();
    }
    if (!inference_->last_error().empty()) {
        last_error_ = inference_->last_error();
        inference_->clear_error();
    }
}

}  // namespace agent::device
