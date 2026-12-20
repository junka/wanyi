#include "link_codec.hpp"

#include <cmath>
#include <cstdint>

namespace agent::link {
namespace {

// Incremental object writer: {"a":1,"b":"x"}.
class Obj {
public:
    explicit Obj(std::string& out) : out_(out) { out_ += '{'; }
    ~Obj() { out_ += '}'; }
    Obj(const Obj&) = delete;
    Obj& operator=(const Obj&) = delete;

    std::string& key(const char* name) {
        if (!first_) {
            out_ += ',';
        }
        first_ = false;
        json::append_string(out_, name, std::char_traits<char>::length(name));
        out_ += ':';
        return out_;
    }
    template <std::size_t N>
    void text(const char* name, const FixedText<N>& value) {
        json::append_string(key(name), value.c_str(), value.size());
    }
    void num(const char* name, std::uint64_t value) { key(name) += std::to_string(value); }
    void flag(const char* name, bool value) { key(name) += value ? "true" : "false"; }
    void str(const char* name, const std::string& value) {
        json::append_string(key(name), value);
    }

private:
    std::string& out_;
    bool first_ = true;
};

template <std::size_t N>
bool get_text(const json::Value& in, const char* name, FixedText<N>& out) {
    const json::Value* v = in.get(name);
    if (v == nullptr || v->kind != json::Value::Kind::string) {
        return false;
    }
    return out.assign(v->string.c_str(), v->string.size());
}

template <typename T>
bool get_num(const json::Value& in, const char* name, T& out, double max) {
    const json::Value* v = in.get(name);
    if (v == nullptr || v->kind != json::Value::Kind::number || v->number < 0 ||
        v->number > max || std::floor(v->number) != v->number) {
        return false;
    }
    out = static_cast<T>(v->number);
    return true;
}

bool get_flag(const json::Value& in, const char* name, bool& out) {
    const json::Value* v = in.get(name);
    if (v == nullptr || v->kind != json::Value::Kind::boolean) {
        return false;
    }
    out = v->boolean;
    return true;
}

// Enums travel as their numeric value, checked against the last member.
template <typename E>
bool get_enum(const json::Value& in, const char* name, E& out, E last) {
    unsigned value = 0;
    if (!get_num(in, name, value, static_cast<double>(last))) {
        return false;
    }
    out = static_cast<E>(value);
    return true;
}

template <typename E>
void put_enum(Obj& o, const char* name, E value) {
    o.num(name, static_cast<std::uint64_t>(value));
}

constexpr double kU32 = 4294967295.0;
// Exact in a double; wall-clock milliseconds fit for millions of years.
constexpr double kU53 = 9007199254740991.0;

void write_memory(std::string& out, const MemoryContext& memory) {
    Obj o(out);
    o.text("summary", memory.summary);
    o.text("recent", memory.recent);
    o.text("protected", memory.protected_facts);
    o.text("archive", memory.archive);
    o.flag("recent_truncated", memory.recent_truncated);
    // Optional cross-session user facts (newer peers): omitted when empty so
    // frames without user memory stay byte-identical to older protocol.
    if (!memory.user_facts.empty()) {
        o.text("user_facts", memory.user_facts);
        if (memory.user_facts_truncated) {
            o.flag("user_facts_truncated", true);
        }
    }
}

bool read_memory(const json::Value& in, MemoryContext& memory) {
    memory.user_facts.clear();
    memory.user_facts_truncated = false;
    if (!(get_text(in, "summary", memory.summary) && get_text(in, "recent", memory.recent) &&
          get_text(in, "protected", memory.protected_facts) &&
          get_text(in, "archive", memory.archive) &&
          get_flag(in, "recent_truncated", memory.recent_truncated))) {
        return false;
    }
    const json::Value* facts = in.get("user_facts");
    if (facts != nullptr && !get_text(in, "user_facts", memory.user_facts)) {
        return false;
    }
    const json::Value* truncated = in.get("user_facts_truncated");
    if (truncated != nullptr && !get_flag(in, "user_facts_truncated",
                                          memory.user_facts_truncated)) {
        return false;
    }
    return true;
}

void write_catalog(std::string& out, const ToolCatalog& catalog) {
    out += '[';
    for (std::size_t i = 0; i < catalog.count && i < catalog.items.size(); ++i) {
        if (i != 0) {
            out += ',';
        }
        const ToolDescriptor& tool = catalog.items[i];
        Obj o(out);
        o.text("name", tool.name);
        o.text("description", tool.description);
        o.text("hint", tool.arg_hint);
        o.flag("user_only", tool.user_only);
    }
    out += ']';
}

bool read_catalog(const json::Value* in, ToolCatalog& catalog) {
    if (in == nullptr || in->kind != json::Value::Kind::array ||
        in->array.size() > catalog.items.size()) {
        return false;
    }
    catalog = ToolCatalog{};
    for (const json::Value& item : in->array) {
        ToolDescriptor& tool = catalog.items[catalog.count];
        if (!get_text(item, "name", tool.name) || !get_text(item, "description", tool.description) ||
            !get_text(item, "hint", tool.arg_hint) || !get_flag(item, "user_only", tool.user_only)) {
            return false;
        }
        ++catalog.count;
    }
    return true;
}

void write_steps(std::string& out, const ToolSteps& steps) {
    out += '[';
    for (std::size_t i = 0; i < steps.count && i < steps.items.size(); ++i) {
        if (i != 0) {
            out += ',';
        }
        const ToolStep& step = steps.items[i];
        Obj o(out);
        o.text("name", step.name);
        o.text("args", step.args);
        o.text("result", step.result);
        o.flag("failed", step.failed);
        o.num("continuation", step.continuation);
    }
    out += ']';
}

bool read_steps(const json::Value* in, ToolSteps& steps) {
    if (in == nullptr || in->kind != json::Value::Kind::array ||
        in->array.size() > steps.items.size()) {
        return false;
    }
    steps = ToolSteps{};
    for (const json::Value& item : in->array) {
        ToolStep& step = steps.items[steps.count];
        if (!get_text(item, "name", step.name) || !get_text(item, "args", step.args) ||
            !get_text(item, "result", step.result) || !get_flag(item, "failed", step.failed) ||
            !get_num(item, "continuation", step.continuation, kU32)) {
            return false;
        }
        ++steps.count;
    }
    return true;
}

}  // namespace

void write_event(std::string& out, const AgentEvent& event) {
    Obj o(out);
    o.num("id", event.id);
    o.num("ts", event.timestamp_ms);
    put_enum(o, "kind", event.kind);
    put_enum(o, "sensor", event.sensor);
    o.num("importance", event.importance);
    put_enum(o, "hint", event.task_route_hint);
    o.num("requested_task", event.requested_task_id);
    put_enum(o, "retention", event.retention);
    put_enum(o, "sync", event.sync);
    o.flag("protected", event.protected_fact);
    o.flag("search_archive", event.search_archive);
    o.text("archive_query", event.archive_query);
    o.text("text", event.text);
}

bool read_event(const json::Value& in, AgentEvent& event) {
    event = AgentEvent{};
    return get_num(in, "id", event.id, kU32) && get_num(in, "ts", event.timestamp_ms, kU53) &&
           get_enum(in, "kind", event.kind, EventKind::sensor) &&
           get_enum(in, "sensor", event.sensor, SensorCode::threshold) &&
           get_num(in, "importance", event.importance, 255) &&
           get_enum(in, "hint", event.task_route_hint, TaskRouteHint::resume_task) &&
           get_num(in, "requested_task", event.requested_task_id, kU32) &&
           get_enum(in, "retention", event.retention, RetentionPolicy::archive_allowed) &&
           get_enum(in, "sync", event.sync, SyncScope::cloud) &&
           get_flag(in, "protected", event.protected_fact) &&
           get_flag(in, "search_archive", event.search_archive) &&
           get_text(in, "archive_query", event.archive_query) && get_text(in, "text", event.text);
}

void write_snapshot(std::string& out, const TaskSnapshot& task) {
    Obj o(out);
    o.num("id", task.id);
    put_enum(o, "status", task.status);
    o.num("updated", task.updated_at_ms);
    o.num("turns", task.turn_count);
    put_enum(o, "sync", task.sync);
    o.text("title", task.title);
    o.text("summary", task.summary);
}

bool read_snapshot(const json::Value& in, TaskSnapshot& task) {
    task = TaskSnapshot{};
    return get_num(in, "id", task.id, kU32) &&
           get_enum(in, "status", task.status, TaskStatus::completed) &&
           get_num(in, "updated", task.updated_at_ms, kU53) &&
           get_num(in, "turns", task.turn_count, kU32) &&
           get_enum(in, "sync", task.sync, SyncScope::cloud) && get_text(in, "title", task.title) &&
           get_text(in, "summary", task.summary);
}

void write_route_request(std::string& out, const TaskRouteRequest& request) {
    Obj o(out);
    write_event(o.key("event"), request.event);
    o.flag("has_active", request.has_active_task);
    write_snapshot(o.key("active"), request.active_task);
    std::string& list = o.key("suspended");
    list += '[';
    const TaskSnapshotList& suspended = request.suspended_tasks;
    for (std::size_t i = 0; i < suspended.count && i < suspended.items.size(); ++i) {
        if (i != 0) {
            list += ',';
        }
        write_snapshot(list, suspended.items[i]);
    }
    list += ']';
    o.flag("truncated", suspended.truncated);
}

bool read_route_request(const json::Value& in, TaskRouteRequest& request) {
    request = TaskRouteRequest{};
    const json::Value* event = in.get("event");
    const json::Value* active = in.get("active");
    const json::Value* suspended = in.get("suspended");
    if (event == nullptr || active == nullptr || suspended == nullptr ||
        suspended->kind != json::Value::Kind::array ||
        suspended->array.size() > request.suspended_tasks.items.size()) {
        return false;
    }
    if (!read_event(*event, request.event) || !get_flag(in, "has_active", request.has_active_task) ||
        !read_snapshot(*active, request.active_task) ||
        !get_flag(in, "truncated", request.suspended_tasks.truncated)) {
        return false;
    }
    for (const json::Value& item : suspended->array) {
        if (!read_snapshot(item, request.suspended_tasks.items[request.suspended_tasks.count])) {
            return false;
        }
        ++request.suspended_tasks.count;
    }
    return true;
}

void write_route_decision(std::string& out, const TaskRouteDecision& decision) {
    Obj o(out);
    put_enum(o, "action", decision.action);
    o.num("task_id", decision.task_id);
    o.flag("search_archive", decision.search_archive);
    o.text("archive_query", decision.archive_query);
    o.text("clarification", decision.clarification);
    o.text("title", decision.new_task_title);
}

bool read_route_decision(const json::Value& in, TaskRouteDecision& decision) {
    decision = TaskRouteDecision{};
    return get_enum(in, "action", decision.action, TaskRouteAction::clarify) &&
           get_num(in, "task_id", decision.task_id, kU32) &&
           get_flag(in, "search_archive", decision.search_archive) &&
           get_text(in, "archive_query", decision.archive_query) &&
           get_text(in, "clarification", decision.clarification) &&
           get_text(in, "title", decision.new_task_title);
}

bool write_inference_request(std::string& out, const InferenceRequest& request,
                             const RequestImageData* image, std::string* error) {
    if (image != nullptr && image->present() && image->base64.size() > kMaxImageBase64Bytes) {
        if (error != nullptr) *error = "图片过大";
        out.clear();
        return false;
    }
    Obj o(out);
    o.num("task_id", request.task_id);
    write_snapshot(o.key("task"), request.task);
    write_event(o.key("event"), request.event);
    write_memory(o.key("memory"), request.memory);
    write_catalog(o.key("tools"), request.tools);
    write_steps(o.key("steps"), request.steps);
    if (!request.device_context.empty()) {
        o.text("device_context", request.device_context);
    }
    if (image != nullptr && image->present()) {
        Obj io(o.key("image"));
        put_enum(io, "type", image->media_type);
        io.num("width", image->width);
        io.num("height", image->height);
        io.str("data", image->base64);
    }
    return true;
}

bool read_inference_request(const json::Value& in, InferenceRequest& request,
                            RequestImageData* image, std::string* error) {
    request = InferenceRequest{};
    if (image != nullptr) *image = RequestImageData{};
    const json::Value* task = in.get("task");
    const json::Value* event = in.get("event");
    const json::Value* memory = in.get("memory");
    if (task == nullptr || event == nullptr || memory == nullptr ||
        !get_num(in, "task_id", request.task_id, kU32) || !read_snapshot(*task, request.task) ||
        !read_event(*event, request.event) || !read_memory(*memory, request.memory) ||
        !read_catalog(in.get("tools"), request.tools) || !read_steps(in.get("steps"), request.steps)) {
        return false;
    }
    // Optional (newer glasses): absent stays empty.
    if (in.get("device_context") != nullptr &&
        !get_text(in, "device_context", request.device_context)) {
        return false;
    }
    const json::Value* img = in.get("image");
    if (img == nullptr) {
        return true;
    }
    if (img->kind != json::Value::Kind::object) {
        if (error != nullptr) *error = "无效的图片";
        return false;
    }
    unsigned type = 0;
    std::uint16_t width = 0;
    std::uint16_t height = 0;
    if (!get_num(*img, "type", type, static_cast<double>(ImageMediaType::gif)) ||
        type == static_cast<unsigned>(ImageMediaType::none) ||
        !get_num(*img, "width", width, 65535.0) ||
        !get_num(*img, "height", height, 65535.0)) {
        if (error != nullptr) *error = "无效的图片";
        return false;
    }
    const json::Value* data = img->get("data");
    if (data == nullptr || data->kind != json::Value::Kind::string || data->string.empty()) {
        if (error != nullptr) *error = "无效的图片";
        return false;
    }
    if (data->string.size() > kMaxImageBase64Bytes) {
        if (error != nullptr) *error = "图片过大";
        return false;
    }
    request.image.media_type = static_cast<ImageMediaType>(type);
    request.image.width = width;
    request.image.height = height;
    request.image.bytes = static_cast<std::uint32_t>(data->string.size());
    if (image != nullptr) {
        image->media_type = request.image.media_type;
        image->width = width;
        image->height = height;
        image->base64 = data->string;
    }
    return true;
}

ImageMediaType image_media_type_from_name(const std::string& media_type) noexcept {
    if (media_type == "image/jpeg") return ImageMediaType::jpeg;
    if (media_type == "image/png") return ImageMediaType::png;
    if (media_type == "image/webp") return ImageMediaType::webp;
    if (media_type == "image/gif") return ImageMediaType::gif;
    return ImageMediaType::none;
}

const char* image_media_type_name(ImageMediaType type) noexcept {
    switch (type) {
        case ImageMediaType::jpeg: return "image/jpeg";
        case ImageMediaType::png: return "image/png";
        case ImageMediaType::webp: return "image/webp";
        case ImageMediaType::gif: return "image/gif";
        case ImageMediaType::none: break;
    }
    return "";
}

void LinkImageStore::put(std::uint32_t event_id, RequestImageData image) {
    remove(event_id);
    if (entries_.size() == kCapacity) {
        entries_.pop_front();
    }
    entries_.emplace_back(event_id, std::move(image));
}

void LinkImageStore::remove(std::uint32_t event_id) {
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
        if (it->first == event_id) {
            entries_.erase(it);
            return;
        }
    }
}

bool LinkImageStore::get(std::uint32_t event_id, RequestImageData& out) const {
    const RequestImageData* found = find(event_id);
    if (found == nullptr) return false;
    out = *found;
    return true;
}

const RequestImageData* LinkImageStore::find(std::uint32_t event_id) const {
    for (const auto& entry : entries_) {
        if (entry.first == event_id) return &entry.second;
    }
    return nullptr;
}

void write_decision(std::string& out, const AgentDecision& decision) {
    Obj o(out);
    put_enum(o, "kind", decision.kind);
    o.text("text", decision.text);
    o.text("tool", decision.tool_name);
    o.text("args", decision.tool_args);
    o.num("continuation", decision.continuation);
}

bool read_decision(const json::Value& in, AgentDecision& decision) {
    decision = AgentDecision{};
    return get_enum(in, "kind", decision.kind, DecisionKind::delegate_remote) &&
           get_text(in, "text", decision.text) && get_text(in, "tool", decision.tool_name) &&
           get_text(in, "args", decision.tool_args) &&
           get_num(in, "continuation", decision.continuation, kU32);
}

void write_response(std::string& out, const AgentResponse& response) {
    Obj o(out);
    o.num("event_id", response.event_id);
    o.num("task_id", response.task_id);
    put_enum(o, "kind", response.kind);
    o.flag("error", response.is_error);
    o.text("text", response.text);
}

bool read_response(const json::Value& in, AgentResponse& response) {
    response = AgentResponse{};
    return get_num(in, "event_id", response.event_id, kU32) &&
           get_num(in, "task_id", response.task_id, kU32) &&
           get_enum(in, "kind", response.kind, ResponseKind::retry_notice) &&
           get_flag(in, "error", response.is_error) && get_text(in, "text", response.text);
}

}  // namespace agent::link
