#include "claude_inference.hpp"

#include "mini_json.hpp"

#include <curl/curl.h>

#include <cstring>

namespace agent::claude {
namespace {

// Text holds kTextCapacity - 1 bytes; the prompt asks for well under that.
constexpr const char* kSystemPrompt =
    "You are the assistant of an on-device agent. The device shows your reply "
    "verbatim on a small screen with a hard limit of 180 bytes of UTF-8, so "
    "answer in one or two short plain-text sentences (at most about 50 Chinese "
    "characters or 150 English characters), with no Markdown. Reply in the "
    "user's language. Facts listed under 'Protected facts' and 'Recent turns' "
    "come from earlier in this task; use them to answer. When the user asks "
    "for something one of the tools does, call that tool instead of replying.";

constexpr const char* kEllipsis = "\xE2\x80\xA6";  // U+2026, 3 bytes

void append_section(std::string& out, const char* title, const char* data,
                    std::size_t size) {
    if (size == 0) {
        return;
    }
    out += title;
    out += ":\n";
    out.append(data, size);
    if (out.back() != '\n') {
        out += '\n';
    }
    out += '\n';
}

// Largest prefix of text no longer than limit that ends on a UTF-8 boundary.
std::size_t utf8_prefix(const std::string& text, std::size_t limit) {
    if (text.size() <= limit) {
        return text.size();
    }
    std::size_t cut = limit;
    while (cut > 0 &&
           (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) {
        --cut;
    }
    return cut;
}

std::size_t on_write(char* data, std::size_t size, std::size_t count, void* user) {
    auto* response = static_cast<std::string*>(user);
    response->append(data, size * count);
    return size * count;
}

}  // namespace

std::vector<ToolSpec> tools_from_catalog(const ToolCatalog& catalog) {
    std::vector<ToolSpec> tools;
    for (std::size_t i = 0; i < catalog.count && i < catalog.items.size(); ++i) {
        const ToolDescriptor& tool = catalog.items[i];
        if (tool.user_only) {
            continue;
        }
        tools.push_back({tool.name.c_str(), tool.description.c_str(), tool.arg_hint.c_str()});
    }
    return tools;
}

std::string build_request_body(const ClaudeConfig& config,
                               const InferenceRequest& request,
                               const std::vector<RecordedToolTurn>& turns) {
    std::string body = "{\"model\":";
    json::append_string(body, config.model);
    body += ",\"max_tokens\":" + std::to_string(config.max_tokens);
    body += ",\"output_config\":{\"effort\":";
    json::append_string(body, config.effort);
    body += "}";
    if (config.refusal_fallback) {
        body += ",\"fallbacks\":\"default\"";
    }
    body += ",\"system\":";
    json::append_string(body, kSystemPrompt);

    const std::vector<ToolSpec> tools =
        config.per_request_tools ? tools_from_catalog(request.tools) : config.tools;
    if (!tools.empty()) {
        body += ",\"tools\":[";
        for (std::size_t i = 0; i < tools.size(); ++i) {
            const ToolSpec& tool = tools[i];
            if (i != 0) {
                body += ',';
            }
            body += "{\"name\":";
            json::append_string(body, tool.name);
            body += ",\"description\":";
            json::append_string(body, tool.description);
            body += ",\"strict\":true,\"input_schema\":{\"type\":\"object\","
                    "\"properties\":{\"text\":{\"type\":\"string\",\"description\":";
            json::append_string(body, tool.text_description);
            body += "}},\"required\":[\"text\"],\"additionalProperties\":false}}";
        }
        body += ']';
        // The core runs one tool per step, so ask for at most one call.
        body += ",\"tool_choice\":{\"type\":\"auto\",\"disable_parallel_tool_use\":true}";
    }

    // Volatile per-turn context goes in the user message so the system prompt
    // and tools stay a stable prefix.
    std::string content;
    const TaskSnapshot& task = request.task;
    append_section(content, "Task", task.title.c_str(), task.title.size());
    const MemoryContext& memory = request.memory;
    append_section(content, "Task summary", memory.summary.c_str(),
                   memory.summary.size());
    append_section(content, "Protected facts", memory.protected_facts.c_str(),
                   memory.protected_facts.size());
    append_section(content, "Recent turns", memory.recent.c_str(),
                   memory.recent.size());
    append_section(content, "Retrieved archive", memory.archive.c_str(),
                   memory.archive.size());
    content += "User: ";
    content.append(request.event.text.c_str(), request.event.text.size());

    // The first user message is rebuilt identically on every step of a turn,
    // so the history only ever grows by appending.
    body += ",\"messages\":[{\"role\":\"user\",\"content\":";
    json::append_string(body, content);
    body += '}';
    const ToolSteps& steps = request.steps;
    for (std::size_t i = 0; i < steps.count && i < turns.size(); ++i) {
        const ToolStep& step = steps.items[i];
        body += ",{\"role\":\"assistant\",\"content\":";
        body += turns[i].content_json;
        body += "},{\"role\":\"user\",\"content\":[{\"type\":\"tool_result\","
                "\"tool_use_id\":";
        json::append_string(body, turns[i].tool_use_id);
        body += ",\"content\":";
        json::append_string(body, step.result.c_str(), step.result.size());
        if (step.failed) {
            body += ",\"is_error\":true";
        }
        body += "}]}";
    }
    body += "]}";
    return body;
}

bool parse_response(long http_status,
                    const std::string& body,
                    AgentDecision& decision,
                    std::string& error,
                    RecordedToolTurn* turn) {
    json::Value root;
    std::string parse_error;
    const bool parsed = json::parse(body, root, parse_error);
    if (http_status != 200) {
        error = "HTTP " + std::to_string(http_status);
        const json::Value* err = parsed ? root.get("error") : nullptr;
        if (err != nullptr) {
            const json::Value* type = err->get("type");
            const json::Value* message = err->get("message");
            if (type != nullptr) {
                error += " " + type->str();
            }
            if (message != nullptr) {
                error += ": " + message->str();
            }
        }
        return false;
    }
    if (!parsed) {
        error = "malformed response: " + parse_error;
        return false;
    }

    const json::Value* stop = root.get("stop_reason");
    const std::string stop_reason = stop != nullptr ? stop->str() : std::string();
    if (stop_reason == "refusal") {
        error = "refusal";
        const json::Value* details = root.get("stop_details");
        const json::Value* category =
            details != nullptr ? details->get("category") : nullptr;
        if (category != nullptr && !category->str().empty()) {
            error += " (" + category->str() + ")";
        }
        return false;
    }

    const json::Value* content = root.get("content");
    if (content == nullptr || content->kind != json::Value::Kind::array) {
        error = "response has no content array";
        return false;
    }

    std::string text;
    for (const json::Value& block : content->array) {
        const std::string& type =
            block.get("type") != nullptr ? block.get("type")->str() : std::string();
        if (type == "tool_use" && stop_reason == "tool_use") {
            const json::Value* name = block.get("name");
            const json::Value* input = block.get("input");
            const json::Value* arg = input != nullptr ? input->get("text") : nullptr;
            decision = AgentDecision{};
            decision.kind = DecisionKind::call_tool;
            if (name == nullptr ||
                !decision.tool_name.assign(name->str().c_str())) {
                error = "tool name missing or too long";
                return false;
            }
            const std::string args = arg != nullptr ? arg->str() : std::string();
            if (!decision.tool_args.assign(args.c_str(), args.size())) {
                error = "tool arguments exceed ToolArgs capacity";
                return false;
            }
            const json::Value* id = block.get("id");
            if (id == nullptr || id->str().empty()) {
                error = "tool_use block has no id";
                return false;
            }
            if (turn != nullptr) {
                turn->content_json.clear();
                json::write(turn->content_json, *content);
                turn->tool_use_id = id->str();
            }
            return true;
        }
        if (type == "text") {
            text += block.get("text") != nullptr ? block.get("text")->str()
                                                 : std::string();
        }
    }

    if (text.empty()) {
        error = "empty reply (stop_reason " + stop_reason + ")";
        return false;
    }
    decision = AgentDecision{};
    decision.kind = DecisionKind::reply;
    const std::size_t limit = decision.text.capacity();
    if (text.size() > limit) {
        const std::size_t keep = utf8_prefix(text, limit - std::strlen(kEllipsis));
        text.resize(keep);
        text += kEllipsis;
    }
    if (!decision.text.assign(text.c_str(), text.size())) {
        error = "reply does not fit Text";
        return false;
    }
    return true;
}

ClaudeInferenceEngine::ClaudeInferenceEngine(ClaudeConfig config) noexcept
    : config_(std::move(config)) {
    static const bool initialized = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
    if (initialized) {
        multi_ = curl_multi_init();
    }
}

ClaudeInferenceEngine::~ClaudeInferenceEngine() {
    for (Slot& slot : slots_) {
        release(slot);
    }
    if (multi_ != nullptr) {
        curl_multi_cleanup(static_cast<CURLM*>(multi_));
    }
}

ClaudeInferenceEngine::Slot* ClaudeInferenceEngine::find(RequestId id) noexcept {
    for (Slot& slot : slots_) {
        if (slot.easy != nullptr && slot.id == id) {
            return &slot;
        }
    }
    return nullptr;
}

void ClaudeInferenceEngine::release(Slot& slot) noexcept {
    if (slot.easy != nullptr) {
        curl_multi_remove_handle(static_cast<CURLM*>(multi_),
                                 static_cast<CURL*>(slot.easy));
        curl_easy_cleanup(static_cast<CURL*>(slot.easy));
    }
    if (slot.headers != nullptr) {
        curl_slist_free_all(static_cast<curl_slist*>(slot.headers));
    }
    slot = Slot{};
}

bool ClaudeInferenceEngine::submit(const InferenceRequest& request,
                                   RequestId& id) noexcept {
    if (multi_ == nullptr || config_.api_key.empty()) {
        last_error_ = multi_ == nullptr ? "libcurl unavailable" : "missing API key";
        return false;
    }
    Slot* slot = nullptr;
    for (Slot& candidate : slots_) {
        if (candidate.easy == nullptr) {
            slot = &candidate;
            break;
        }
    }
    if (slot == nullptr) {
        last_error_ = "all request slots busy";
        return false;
    }

    std::vector<RecordedToolTurn> turns;
    turns.reserve(request.steps.count);
    for (std::size_t i = 0; i < request.steps.count; ++i) {
        const RecordedToolTurn* turn = recorded(request.steps.items[i].continuation);
        if (turn == nullptr) {
            last_error_ = "tool step has no recorded assistant turn";
            return false;
        }
        turns.push_back(*turn);
    }

    CURL* easy = curl_easy_init();
    if (easy == nullptr) {
        last_error_ = "curl_easy_init failed";
        return false;
    }
    next_id_ = next_id_ == UINT32_MAX ? 1 : next_id_ + 1;
    slot->id = next_id_;
    slot->easy = easy;
    slot->body = build_request_body(config_, request, turns);

    const std::string key_header = "x-api-key: " + config_.api_key;
    curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "content-type: application/json");
    headers = curl_slist_append(headers, "anthropic-version: 2026-10-21");
    headers = curl_slist_append(headers, key_header.c_str());
    if (config_.refusal_fallback) {
        headers = curl_slist_append(headers,
                                    "anthropic-beta: server-side-fallback-2026-07-01");
    }
    slot->headers = headers;

    const std::string url = config_.base_url + "/v1/messages";
    curl_easy_setopt(easy, CURLOPT_URL, url.c_str());
    curl_easy_setopt(easy, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(easy, CURLOPT_POSTFIELDS, slot->body.c_str());
    curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE,
                     static_cast<curl_off_t>(slot->body.size()));
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, on_write);
    curl_easy_setopt(easy, CURLOPT_WRITEDATA, &slot->response);
    curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS,
                     static_cast<long>(config_.http_timeout_ms));
    curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);

    if (curl_multi_add_handle(static_cast<CURLM*>(multi_), easy) != CURLM_OK) {
        last_error_ = "curl_multi_add_handle failed";
        release(*slot);
        return false;
    }
    id = slot->id;
    drive();
    return true;
}

void ClaudeInferenceEngine::drive() noexcept {
    CURLM* multi = static_cast<CURLM*>(multi_);
    int running = 0;
    curl_multi_perform(multi, &running);
    int remaining = 0;
    while (CURLMsg* message = curl_multi_info_read(multi, &remaining)) {
        if (message->msg != CURLMSG_DONE) {
            continue;
        }
        for (Slot& slot : slots_) {
            if (slot.easy == message->easy_handle) {
                slot.done = true;
                slot.curl_code = static_cast<int>(message->data.result);
                curl_easy_getinfo(message->easy_handle, CURLINFO_RESPONSE_CODE,
                                  &slot.http_status);
            }
        }
    }
}

PollStatus ClaudeInferenceEngine::poll(RequestId id, AgentDecision& decision) noexcept {
    Slot* slot = find(id);
    if (slot == nullptr) {
        return PollStatus::failed;
    }
    if (!slot->done) {
        drive();
        if (!slot->done) {
            return PollStatus::pending;
        }
    }
    bool ok = false;
    if (slot->curl_code != CURLE_OK) {
        last_error_ = std::string("transport: ") +
                      curl_easy_strerror(static_cast<CURLcode>(slot->curl_code));
    } else {
        RecordedToolTurn turn;
        ok = parse_response(slot->http_status, slot->response, decision, last_error_,
                            &turn);
        if (ok && decision.kind == DecisionKind::call_tool) {
            // Overwrite the oldest record; handles are never 0 and not reused
            // until the 32-bit counter wraps.
            next_handle_ = next_handle_ == UINT32_MAX ? 1 : next_handle_ + 1;
            Recorded& entry = recorded_[next_handle_ % kRecordedTurns];
            entry.handle = next_handle_;
            entry.turn = std::move(turn);
            decision.continuation = next_handle_;
        }
    }
    release(*slot);
    return ok ? PollStatus::ready : PollStatus::failed;
}

const RecordedToolTurn* ClaudeInferenceEngine::recorded(std::uint32_t handle) const noexcept {
    if (handle == 0) {
        return nullptr;
    }
    const Recorded& entry = recorded_[handle % kRecordedTurns];
    return entry.handle == handle ? &entry.turn : nullptr;
}

void ClaudeInferenceEngine::cancel(RequestId id) noexcept {
    Slot* slot = find(id);
    if (slot != nullptr) {
        release(*slot);
    }
}

}  // namespace agent::claude
