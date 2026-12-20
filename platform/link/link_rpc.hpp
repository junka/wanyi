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
#include "claude_messages.hpp"
#include "link_codec.hpp"
#include "link_endpoint.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace agent::link {

// Request/response calls over the endpoint. Owner thread only (the SoC's
// core thread); pump() must run before every core tick.
class LinkRemote {
public:
    enum class CallState { pending, ok, failed, unknown };

    // timeout_ms is shorter than AgentCore's default 90 s wait (and the cloud
    // engines' 120 s HTTP timeout), so a lost phone answer fails the call and
    // enters the core's retry path before the core's own timeout. A timed-out
    // call also sends "cancel" to the phone so it stops spending a model slot.
    explicit LinkRemote(LinkEndpoint& endpoint, std::uint32_t timeout_ms = 60000);

    // Takes everything the endpoint received: call results are matched to
    // their calls; every other message goes to other. Fails pending calls
    // when the link drops or they time out (sending "cancel" on timeout).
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

// Outside the engine: the image bytes beside a request (the core's
// InferenceRequest carries metadata only). Returns false when there is none.
using LinkImageSource = std::function<bool(const InferenceRequest& request, RequestImageData& out)>;

// SoC: the large model on the phone. While the phone is away it answers
// with offline_reply (visible, never a made-up answer) so the glasses still
// respond; rule-handled events (wake word, gesture) never get here.
//
// When an image source returns a frame for a request of a visual event, the
// image travels inside the infer frame (link_codec's optional "image" member,
// one 448x448 JPEG as base64). A frame too large for the link budget fails
// the submit with "图片过大" (the core reports it through failure_detail and
// retries); a tool-step continuation resends the same frame.
class LinkInferenceEngine final : public IInferenceEngine {
public:
    explicit LinkInferenceEngine(LinkRemote& remote,
                                 std::string offline_reply = "手机未连接，眼镜现在只能处理唤醒和手势")
        : remote_(remote), offline_reply_(std::move(offline_reply)) {}
    bool submit(const InferenceRequest& request, RequestId& id) noexcept override;
    PollStatus poll(RequestId id, AgentDecision& decision) noexcept override;
    void cancel(RequestId id) noexcept override;
    const std::string& last_error() const noexcept { return last_error_; }
    const char* failure_detail() const noexcept override {
        return last_error_.empty() ? nullptr : last_error_.c_str();
    }
    void clear_error() noexcept { last_error_.clear(); }
    // Images attached to requests: called once per submit (each tool step
    // resends them). Null: text only.
    void set_image_source(LinkImageSource source) { image_source_ = std::move(source); }

private:
    struct Slot {
        RequestId id = 0;
        std::uint32_t call = 0;  // 0: offline reply.
        bool active = false;
    };
    Slot* find(RequestId id) noexcept;

    LinkRemote& remote_;
    std::string offline_reply_;
    LinkImageSource image_source_;
    std::array<Slot, 4> slots_{};
    RequestId next_id_ = 0;
    std::string last_error_;
};

// Phone: answers the SoC's route and infer calls with the given backends
// (separate instances from the phone's own core, so the two never compete
// for slots). Owner thread only. The engine should declare the tools each
// request offers (per-request tools): they are the glasses' tools.
//
// Images: an infer frame may carry one optional image (link_codec). It is
// kept in a bounded in-memory LinkImageStore for the life of the job (never
// written to disk) and removed when the job finishes, is cancelled or the
// link drops. A serving engine wired with link_image_lookup(store) hands it
// to its model as the request's image; the store key is the glasses event id
// and is separate from the phone's own event images (no collision).
class LinkService {
public:
    using ErrorText = std::function<std::string()>;

    // store: an external bounded image store (so the serving engine's image
    // lookup can read the same entries); null keeps a private one.
    LinkService(LinkEndpoint& endpoint, ITaskRouter& router, IInferenceEngine& engine,
                ErrorText engine_error = {}, LinkImageStore* store = nullptr);
    ~LinkService();

    // Handles route / infer / cancel; false for any other message type.
    bool handle(const LinkMessage& message);
    // Polls in-flight jobs and sends their results.
    void poll();
    bool busy() const { return !jobs_.empty(); }
    // Drops in-flight jobs (the link went down) and their images.
    void reset();
    // Images received over the link and still attached to in-flight jobs.
    LinkImageStore& images() noexcept { return images_; }
    const LinkImageStore& images() const noexcept { return images_; }

private:
    struct Job {
        std::uint32_t remote_id = 0;
        bool infer = false;
        RequestId local_id = 0;
        bool has_image = false;
        std::uint32_t image_event_id = 0;
    };
    void reply_error(bool infer, std::uint32_t remote_id, const std::string& error);

    LinkEndpoint& endpoint_;
    ITaskRouter& router_;
    IInferenceEngine& engine_;
    ErrorText engine_error_;
    LinkImageStore owned_images_;
    LinkImageStore& images_;
    std::map<std::uint32_t, Job> jobs_;  // By remote id.
};

// An ImageLookup (claude::ImageInput) over a LinkImageStore: every submit of
// an event with a stored image returns that one image; an event without one
// returns empty. The engine's lookup runs on the owner thread, like the store.
std::function<std::vector<claude::ImageInput>(std::uint32_t event_id)>
link_image_lookup(const LinkImageStore& store);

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
