#include "link_rpc.hpp"

#include "claude_router.hpp"
#include "link_codec.hpp"

#include <chrono>
#include <cstring>

namespace agent::link {
namespace {

std::uint64_t now_ms() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

bool parse_object(const std::string& frame, json::Value& value) {
    std::string error;
    return json::parse(frame, value, error) && value.kind == json::Value::Kind::object;
}

std::uint32_t frame_id(const json::Value& value) {
    const json::Value* id = value.get("id");
    if (id == nullptr || id->kind != json::Value::Kind::number || id->number < 1 ||
        id->number > 4294967295.0) {
        return 0;
    }
    return static_cast<std::uint32_t>(id->number);
}

}  // namespace

// --- LinkRemote ------------------------------------------------------------

LinkRemote::LinkRemote(LinkEndpoint& endpoint, std::uint32_t timeout_ms)
    : endpoint_(endpoint), timeout_ms_(timeout_ms) {}

void LinkRemote::pump(const std::function<void(const LinkMessage&)>& other) {
    LinkMessage message;
    while (endpoint_.receive(message)) {
        if (message.type == "route_result" || message.type == "infer_result") {
            json::Value value;
            if (!parse_object(message.json, value)) {
                continue;
            }
            auto it = calls_.find(frame_id(value));
            if (it == calls_.end() || it->second.done) {
                continue;  // Cancelled or timed out.
            }
            Call& call = it->second;
            call.done = true;
            const json::Value* ok = value.get("ok");
            call.ok = ok != nullptr && ok->boolean;
            if (call.ok) {
                call.frame = std::move(message.json);
            } else {
                const json::Value* error = value.get("error");
                call.error = error != nullptr && !error->str().empty() ? error->str()
                                                                       : "手机处理失败";
            }
            continue;
        }
        if (other) {
            other(message);
        }
    }
    const bool up = endpoint_.connected();
    const std::uint64_t now = now_ms();
    for (auto& entry : calls_) {
        Call& call = entry.second;
        if (call.done) {
            continue;
        }
        if (!up) {
            call.done = true;
            call.error = "手机连接已断开";
        } else if (now > call.deadline_ms) {
            call.done = true;
            call.error = "手机响应超时";
            // Stop the phone from spending a model slot on a request the SoC
            // has already given up on.
            endpoint_.send("{\"type\":\"cancel\",\"id\":" + std::to_string(entry.first) + "}");
        }
    }
}

bool LinkRemote::call(const char* op, const std::string& request_json, std::uint32_t& id) {
    next_id_ = next_id_ == UINT32_MAX ? 1 : next_id_ + 1;
    std::string frame = "{\"type\":\"";
    frame += op;
    frame += "\",\"id\":" + std::to_string(next_id_) + ",\"request\":" + request_json + "}";
    if (!endpoint_.send(frame)) {
        return false;
    }
    Call call;
    call.deadline_ms = now_ms() + timeout_ms_;
    calls_[next_id_] = std::move(call);
    id = next_id_;
    return true;
}

LinkRemote::CallState LinkRemote::take(std::uint32_t id, std::string& frame, std::string& error) {
    auto it = calls_.find(id);
    if (it == calls_.end()) {
        return CallState::unknown;
    }
    if (!it->second.done) {
        return CallState::pending;
    }
    const bool ok = it->second.ok;
    frame = std::move(it->second.frame);
    error = std::move(it->second.error);
    calls_.erase(it);
    return ok ? CallState::ok : CallState::failed;
}

void LinkRemote::cancel(std::uint32_t id) {
    auto it = calls_.find(id);
    if (it == calls_.end()) {
        return;
    }
    if (!it->second.done) {
        endpoint_.send("{\"type\":\"cancel\",\"id\":" + std::to_string(id) + "}");
    }
    calls_.erase(it);
}

// --- LinkTaskRouter --------------------------------------------------------

LinkTaskRouter::Slot* LinkTaskRouter::find(RequestId id) noexcept {
    for (Slot& slot : slots_) {
        if (slot.active && slot.id == id) {
            return &slot;
        }
    }
    return nullptr;
}

bool LinkTaskRouter::submit(const TaskRouteRequest& request, RequestId& id) noexcept {
    Slot* slot = nullptr;
    for (Slot& candidate : slots_) {
        if (!candidate.active) {
            slot = &candidate;
            break;
        }
    }
    if (slot == nullptr) {
        last_error_ = "all routing slots busy";
        return false;
    }
    *slot = Slot{};
    slot->request = request;
    if (!claude::route_without_model(request, slot->decision)) {
        std::string body;
        write_route_request(body, request);
        if (!remote_.call("route", body, slot->call)) {
            last_error_ = "手机未连接，按规则继续当前任务";
            claude::fallback_route(request, slot->decision);
            slot->call = 0;
        }
    }
    next_id_ = next_id_ == UINT32_MAX ? 1 : next_id_ + 1;
    slot->id = next_id_;
    slot->active = true;
    id = slot->id;
    return true;
}

PollStatus LinkTaskRouter::poll(RequestId id, TaskRouteDecision& decision) noexcept {
    Slot* slot = find(id);
    if (slot == nullptr) {
        return PollStatus::failed;
    }
    if (slot->call != 0) {
        std::string frame;
        std::string error;
        const LinkRemote::CallState state = remote_.take(slot->call, frame, error);
        if (state == LinkRemote::CallState::pending) {
            return PollStatus::pending;
        }
        json::Value value;
        const json::Value* body = nullptr;
        if (state == LinkRemote::CallState::ok && parse_object(frame, value)) {
            body = value.get("decision");
        }
        if (body == nullptr || !read_route_decision(*body, slot->decision)) {
            last_error_ = error.empty() ? "invalid route result" : error;
            claude::fallback_route(slot->request, slot->decision);
        }
    }
    decision = slot->decision;
    *slot = Slot{};
    return PollStatus::ready;
}

void LinkTaskRouter::cancel(RequestId id) noexcept {
    Slot* slot = find(id);
    if (slot == nullptr) {
        return;
    }
    if (slot->call != 0) {
        remote_.cancel(slot->call);
    }
    *slot = Slot{};
}

// --- LinkInferenceEngine ---------------------------------------------------

LinkInferenceEngine::Slot* LinkInferenceEngine::find(RequestId id) noexcept {
    for (Slot& slot : slots_) {
        if (slot.active && slot.id == id) {
            return &slot;
        }
    }
    return nullptr;
}

bool LinkInferenceEngine::submit(const InferenceRequest& request, RequestId& id) noexcept {
    Slot* slot = nullptr;
    for (Slot& candidate : slots_) {
        if (!candidate.active) {
            slot = &candidate;
            break;
        }
    }
    if (slot == nullptr) {
        last_error_ = "all inference slots busy";
        return false;
    }
    *slot = Slot{};
    if (remote_.connected()) {
        RequestImageData image;
        const bool has_image = image_source_ && image_source_(request, image) && image.present();
        std::string body;
        std::string error;
        if (!write_inference_request(body, request, has_image ? &image : nullptr, &error)) {
            last_error_ = error.empty() ? "图片过大" : error;
            return false;
        }
        if (!remote_.call("infer", body, slot->call)) {
            slot->call = 0;
        }
    }
    next_id_ = next_id_ == UINT32_MAX ? 1 : next_id_ + 1;
    slot->id = next_id_;
    slot->active = true;
    id = slot->id;
    return true;
}

PollStatus LinkInferenceEngine::poll(RequestId id, AgentDecision& decision) noexcept {
    Slot* slot = find(id);
    if (slot == nullptr) {
        return PollStatus::failed;
    }
    if (slot->call == 0) {
        decision = AgentDecision{};
        decision.kind = DecisionKind::reply;
        decision.text.assign_prefix(offline_reply_.data(), offline_reply_.size());
        *slot = Slot{};
        return PollStatus::ready;
    }
    std::string frame;
    std::string error;
    const LinkRemote::CallState state = remote_.take(slot->call, frame, error);
    if (state == LinkRemote::CallState::pending) {
        return PollStatus::pending;
    }
    *slot = Slot{};
    json::Value value;
    const json::Value* body = nullptr;
    if (state == LinkRemote::CallState::ok && parse_object(frame, value)) {
        body = value.get("decision");
    }
    if (body == nullptr || !read_decision(*body, decision)) {
        last_error_ = error.empty() ? "invalid inference result" : error;
        return PollStatus::failed;
    }
    return PollStatus::ready;
}

void LinkInferenceEngine::cancel(RequestId id) noexcept {
    Slot* slot = find(id);
    if (slot == nullptr) {
        return;
    }
    if (slot->call != 0) {
        remote_.cancel(slot->call);
    }
    *slot = Slot{};
}

// --- LinkService -----------------------------------------------------------

LinkService::LinkService(LinkEndpoint& endpoint, ITaskRouter& router, IInferenceEngine& engine,
                         ErrorText engine_error, LinkImageStore* store)
    : endpoint_(endpoint), router_(router), engine_(engine), engine_error_(std::move(engine_error)),
      images_(store != nullptr ? *store : owned_images_) {}

LinkService::~LinkService() { reset(); }

std::function<std::vector<claude::ImageInput>(std::uint32_t event_id)>
link_image_lookup(const LinkImageStore& store) {
    return [&store](std::uint32_t event_id) -> std::vector<claude::ImageInput> {
        RequestImageData data;
        if (!store.get(event_id, data)) return {};
        const char* name = image_media_type_name(data.media_type);
        if (name[0] == '\0') return {};
        return {claude::ImageInput{name, data.base64}};
    };
}

void LinkService::reply_error(bool infer, std::uint32_t remote_id, const std::string& error) {
    std::string frame = infer ? "{\"type\":\"infer_result\"" : "{\"type\":\"route_result\"";
    frame += ",\"id\":" + std::to_string(remote_id) + ",\"ok\":false,\"error\":";
    json::append_string(frame, error);
    frame += '}';
    endpoint_.send(frame);
}

bool LinkService::handle(const LinkMessage& message) {
    const bool route = message.type == "route";
    const bool infer = message.type == "infer";
    if (!route && !infer && message.type != "cancel") {
        return false;
    }
    json::Value value;
    if (!parse_object(message.json, value)) {
        return true;
    }
    const std::uint32_t remote_id = frame_id(value);
    if (remote_id == 0) {
        return true;
    }
    if (message.type == "cancel") {
        auto it = jobs_.find(remote_id);
        if (it != jobs_.end()) {
            if (it->second.infer) {
                engine_.cancel(it->second.local_id);
            } else {
                router_.cancel(it->second.local_id);
            }
            if (it->second.has_image) images_.remove(it->second.image_event_id);
            jobs_.erase(it);
        }
        return true;
    }
    const json::Value* body = value.get("request");
    Job job;
    job.remote_id = remote_id;
    job.infer = infer;
    if (route) {
        TaskRouteRequest request;
        if (body == nullptr || !read_route_request(*body, request)) {
            reply_error(false, remote_id, "无效的路由请求");
            return true;
        }
        if (!router_.submit(request, job.local_id)) {
            reply_error(false, remote_id, "手机路由繁忙");
            return true;
        }
    } else {
        InferenceRequest request;
        RequestImageData image;
        std::string read_error;
        if (body == nullptr || !read_inference_request(*body, request, &image, &read_error)) {
            reply_error(true, remote_id, read_error.empty() ? "无效的推理请求" : read_error);
            return true;
        }
        if (image.present()) {
            // In memory for this job only; the engine's image lookup reads it
            // by the glasses event id during submit and every tool step.
            images_.put(request.event.id, image);
            job.has_image = true;
            job.image_event_id = request.event.id;
        }
        if (!engine_.submit(request, job.local_id)) {
            if (job.has_image) images_.remove(job.image_event_id);
            const char* engine_detail = engine_.failure_detail();
            const std::string detail = engine_detail != nullptr && engine_detail[0] != '\0'
                                           ? std::string(engine_detail)
                                           : (engine_error_ ? engine_error_() : std::string());
            reply_error(true, remote_id,
                        detail.empty() ? "手机模型不可用" : "手机模型不可用：" + detail);
            return true;
        }
    }
    jobs_[remote_id] = job;
    return true;
}

void LinkService::poll() {
    for (auto it = jobs_.begin(); it != jobs_.end();) {
        Job& job = it->second;
        std::string frame;
        if (job.infer) {
            AgentDecision decision;
            const PollStatus status = engine_.poll(job.local_id, decision);
            if (status == PollStatus::pending) {
                ++it;
                continue;
            }
            if (status == PollStatus::ready) {
                frame = "{\"type\":\"infer_result\",\"id\":" + std::to_string(job.remote_id) +
                        ",\"ok\":true,\"decision\":";
                write_decision(frame, decision);
                frame += '}';
                endpoint_.send(frame);
            } else {
                const char* engine_detail = engine_.failure_detail();
                const std::string detail = engine_detail != nullptr && engine_detail[0] != '\0'
                                               ? std::string(engine_detail)
                                               : (engine_error_ ? engine_error_() : std::string());
                reply_error(true, job.remote_id,
                            detail.empty() ? "手机推理失败" : "手机推理失败：" + detail);
            }
            if (job.has_image) images_.remove(job.image_event_id);
        } else {
            TaskRouteDecision decision;
            const PollStatus status = router_.poll(job.local_id, decision);
            if (status == PollStatus::pending) {
                ++it;
                continue;
            }
            if (status == PollStatus::ready) {
                frame = "{\"type\":\"route_result\",\"id\":" + std::to_string(job.remote_id) +
                        ",\"ok\":true,\"decision\":";
                write_route_decision(frame, decision);
                frame += '}';
                endpoint_.send(frame);
            } else {
                reply_error(false, job.remote_id, "手机路由失败");
            }
        }
        it = jobs_.erase(it);
    }
}

void LinkService::reset() {
    for (auto& entry : jobs_) {
        if (entry.second.infer) {
            engine_.cancel(entry.second.local_id);
        } else {
            router_.cancel(entry.second.local_id);
        }
    }
    jobs_.clear();
    images_.clear();
}

// --- Notifications ---------------------------------------------------------

std::string soc_event_frame(const AgentEvent& event) {
    std::string frame = "{\"type\":\"soc_event\",\"event\":";
    write_event(frame, event);
    frame += '}';
    return frame;
}

std::string soc_response_frame(const AgentResponse& response) {
    std::string frame = "{\"type\":\"soc_response\",\"response\":";
    write_response(frame, response);
    frame += '}';
    return frame;
}

std::string soc_status_frame(const char* state, int battery_percent, const std::string& detail) {
    std::string frame = "{\"type\":\"soc_status\",\"state\":";
    json::append_string(frame, state, std::strlen(state));
    frame += ",\"battery\":" + std::to_string(battery_percent) + ",\"detail\":";
    json::append_string(frame, detail);
    frame += '}';
    return frame;
}

std::string soc_input_frame(const char* kind, const std::string& text) {
    std::string frame = "{\"type\":\"soc_input\",\"kind\":";
    json::append_string(frame, kind, std::strlen(kind));
    frame += ",\"text\":";
    json::append_string(frame, text);
    frame += '}';
    return frame;
}

std::string soc_action_frame(const char* kind, const std::string& payload) {
    std::string frame = "{\"type\":\"soc_action\",\"kind\":";
    json::append_string(frame, kind, std::strlen(kind));
    frame += ",\"payload\":";
    json::append_string(frame, payload);
    frame += '}';
    return frame;
}

bool read_soc_input(const std::string& frame, AgentEvent& event, std::string& error) {
    json::Value value;
    if (!parse_object(frame, value)) {
        error = "invalid soc_input";
        return false;
    }
    event = AgentEvent{};
    const std::string kind = value.get("kind") != nullptr ? value.get("kind")->str() : "";
    const std::string text = value.get("text") != nullptr ? value.get("text")->str() : "";
    if (kind == "text") {
        event.kind = EventKind::user_text;
        if (text.empty()) {
            error = "empty text";
            return false;
        }
    } else {
        event.kind = EventKind::sensor;
        if (kind == "wake_word") {
            event.sensor = SensorCode::wake_word;
        } else if (kind == "gesture") {
            event.sensor = SensorCode::gesture;
        } else if (kind == "threshold") {
            event.sensor = SensorCode::threshold;
        } else {
            error = "unknown input kind";
            return false;
        }
    }
    if (!event.text.assign(text.c_str(), text.size())) {
        error = "text too long";
        return false;
    }
    return true;
}

}  // namespace agent::link
