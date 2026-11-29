#pragma once

// Application layer of the SoC <-> phone link.
//
// The SoC runs its own AgentCore: rules, task stack, memory and tools stay
// on the glasses. The two capabilities it cannot afford, semantic task
// routing and the large model, are injected as ITaskRouter /
// IInferenceEngine implementations that forward each request over the link
// (LinkTaskRouter, LinkInferenceEngine); the phone answers them with its own
// configured model (LinkService). The core's contracts are unchanged:
// submit copies the request and returns at once, poll never blocks.
//
// Frames (besides the endpoint's own handshake and heartbeat):
//   SoC -> phone   {"type":"route"|"infer","id":N,"request":{...}}
//                  {"type":"cancel","id":N}
//                  {"type":"soc_event","event":{...}}       an input the glasses took
//                  {"type":"soc_response","response":{...}} what the glasses showed
//                  {"type":"soc_status","state":"idle","battery":87,...}
//   phone -> SoC   {"type":"route_result"|"infer_result","id":N,"ok":true,"decision":{...}}
//                  {"type":"route_result"|"infer_result","id":N,"ok":false,"error":"..."}
//                  {"type":"soc_input","kind":"text"|"wake_word"|"gesture"|"threshold","text":"..."}

#include "agent/platform.hpp"
#include "link_endpoint.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <string>

namespace agent::link {

// Request/response calls over the endpoint. Owner thread only (the SoC's
// core thread); pump() must run before every core tick.
class LinkRemote {
public:
    enum class CallState { pending, ok, failed, unknown };

    explicit LinkRemote(LinkEndpoint& endpoint, std::uint32_t timeout_ms = 60000);

    // Takes everything the endpoint received: call results are matched to
    // their calls; every other message goes to other. Fails pending calls
    // when the link drops or they time out.
    void pump(const std::function<void(const LinkMessage&)>& other);
    bool connected() const { return endpoint_.connected(); }
    LinkEndpoint& endpoint() { return endpoint_; }

    // False when the link is down or the send buffer is full.
    bool call(const char* op, const std::string& request_json, std::uint32_t& id);
    // ok/failed hand over the result frame (or an error) and forget the call.
    CallState take(std::uint32_t id, std::string& frame, std::string& error);
    void cancel(std::uint32_t id);
    std::size_t pending() const { return calls_.size(); }

private:
    struct Call {
        std::uint64_t deadline_ms = 0;
        bool done = false;
        bool ok = false;
        std::string frame;
        std::string error;
    };

    LinkEndpoint& endpoint_;
    std::uint32_t timeout_ms_;
    std::uint32_t next_id_ = 0;
    std::map<std::uint32_t, Call> calls_;
};

// SoC: semantic routing on the phone. Route hints and the first message
// are decided locally; when the phone is unreachable or fails, the
// fallback continues the active task (never blocks the conversation).
class LinkTaskRouter final : public ITaskRouter {
public:
    explicit LinkTaskRouter(LinkRemote& remote) : remote_(remote) {}
    bool submit(const TaskRouteRequest& request, RequestId& id) noexcept override;
    PollStatus poll(RequestId id, TaskRouteDecision& decision) noexcept override;
    void cancel(RequestId id) noexcept override;
    const std::string& last_error() const noexcept { return last_error_; }
    void clear_error() noexcept { last_error_.clear(); }

private:
    struct Slot {
        RequestId id = 0;
        std::uint32_t call = 0;  // 0: decided locally.
        bool active = false;
        TaskRouteRequest request;
        TaskRouteDecision decision;
    };
    Slot* find(RequestId id) noexcept;

    LinkRemote& remote_;
    std::array<Slot, 4> slots_{};
    RequestId next_id_ = 0;
    std::string last_error_;
};

// SoC: the large model on the phone. While the phone is away it answers
// with offline_reply (visible, never a made-up answer) so the glasses still
// respond; rule-handled events (wake word, gesture) never get here.
class LinkInferenceEngine final : public IInferenceEngine {
public:
    explicit LinkInferenceEngine(LinkRemote& remote,
                                 std::string offline_reply = "手机未连接，眼镜现在只能处理唤醒和手势")
        : remote_(remote), offline_reply_(std::move(offline_reply)) {}
    bool submit(const InferenceRequest& request, RequestId& id) noexcept override;
    PollStatus poll(RequestId id, AgentDecision& decision) noexcept override;
    void cancel(RequestId id) noexcept override;
    const std::string& last_error() const noexcept { return last_error_; }
    void clear_error() noexcept { last_error_.clear(); }

private:
    struct Slot {
        RequestId id = 0;
        std::uint32_t call = 0;  // 0: offline reply.
        bool active = false;
    };
    Slot* find(RequestId id) noexcept;

    LinkRemote& remote_;
    std::string offline_reply_;
    std::array<Slot, 4> slots_{};
    RequestId next_id_ = 0;
    std::string last_error_;
};

// Phone: answers the SoC's route and infer calls with the given backends
// (separate instances from the phone's own core, so the two never compete
// for slots). Owner thread only. The engine should declare the tools each
// request offers (per-request tools): they are the glasses' tools.
class LinkService {
public:
    using ErrorText = std::function<std::string()>;

    LinkService(LinkEndpoint& endpoint, ITaskRouter& router, IInferenceEngine& engine,
                ErrorText engine_error = {});
    ~LinkService();

    // Handles route / infer / cancel; false for any other message type.
    bool handle(const LinkMessage& message);
    // Polls in-flight jobs and sends their results.
    void poll();
    bool busy() const { return !jobs_.empty(); }
    // Drops in-flight jobs (the link went down).
    void reset();

private:
    struct Job {
        std::uint32_t remote_id = 0;
        bool infer = false;
        RequestId local_id = 0;
    };
    void reply_error(bool infer, std::uint32_t remote_id, const std::string& error);

    LinkEndpoint& endpoint_;
    ITaskRouter& router_;
    IInferenceEngine& engine_;
    ErrorText engine_error_;
    std::map<std::uint32_t, Job> jobs_;  // By remote id.
};

// Notification frames.
std::string soc_event_frame(const AgentEvent& event);
std::string soc_response_frame(const AgentResponse& response);
std::string soc_status_frame(const char* state, int battery_percent, const std::string& detail);
std::string soc_input_frame(const char* kind, const std::string& text);
// An action the wearer confirmed on the glasses for the phone to carry out:
// kind "pay" (open the payment app with the code) or "open_link".
std::string soc_action_frame(const char* kind, const std::string& payload);
// A soc_input frame as an event for the SoC's queue (id/timestamp unset).
bool read_soc_input(const std::string& frame, AgentEvent& event, std::string& error);

}  // namespace agent::link
