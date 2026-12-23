#include "claude_inference.hpp"

#include "mini_json.hpp"

#include <curl/curl.h>

namespace agent::claude {
namespace {

std::size_t on_write(char* data, std::size_t size, std::size_t count, void* user) {
    auto* response = static_cast<std::string*>(user);
    response->append(data, size * count);
    return size * count;
}

}  // namespace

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
    if (!recorded_.collect(request.steps, turns)) {
        last_error_ = "tool step has no recorded assistant turn";
        return false;
    }

    CURL* easy = curl_easy_init();
    if (easy == nullptr) {
        last_error_ = "curl_easy_init failed";
        return false;
    }
    next_id_ = next_id_ == UINT32_MAX ? 1 : next_id_ + 1;
    slot->id = next_id_;
    slot->easy = easy;
    std::vector<ImageInput> images;
    if (images_) {
        images = images_(request.event.id);
    }
    slot->body = build_request_body(config_, request, turns, images);

    const std::string key_header = "x-api-key: " + config_.api_key;
    curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "content-type: application/json");
    const std::string version_header = std::string("anthropic-version: ") + kAnthropicVersion;
    headers = curl_slist_append(headers, version_header.c_str());
    headers = curl_slist_append(headers, key_header.c_str());
    if (config_.refusal_fallback) {
        const std::string beta_header = std::string("anthropic-beta: ") + kRefusalFallbackBeta;
        headers = curl_slist_append(headers, beta_header.c_str());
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

void ClaudeInferenceEngine::drain_stream(Slot& slot) noexcept {
    // SSE frames are separated by blank lines; events are "event: X" plus
    // "data: {...}" lines. Only complete frames (up to a blank line) are
    // processed; a partial tail waits for the next poll.
    while (true) {
        std::size_t frame_end = slot.scanned;
        bool found = false;
        for (; frame_end + 1 < slot.response.size(); ++frame_end) {
            if (slot.response[frame_end] == '\n' && slot.response[frame_end + 1] == '\n') {
                found = true;
                break;
            }
            if (slot.response[frame_end] == '\r' && frame_end + 3 < slot.response.size() &&
                slot.response[frame_end + 1] == '\n' &&
                slot.response[frame_end + 2] == '\r' &&
                slot.response[frame_end + 3] == '\n') {
                found = true;
                break;
            }
        }
        if (!found) {
            return;
        }
        const std::string frame = slot.response.substr(slot.scanned, frame_end - slot.scanned);
        const bool crlf = slot.response[frame_end] == '\r';
        slot.scanned = frame_end + (crlf ? 4 : 2);

        std::string data;
        std::size_t pos = 0;
        while (pos < frame.size()) {
            std::size_t end = frame.find('\n', pos);
            if (end == std::string::npos) end = frame.size();
            std::string line = frame.substr(pos, end - pos);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.rfind("data:", 0) == 0) {
                std::string part = line.substr(5);
                if (!part.empty() && part[0] == ' ') part.erase(0, 1);
                if (!data.empty()) data += '\n';
                data += part;
            }
            pos = end + 1;
        }
        if (data.empty() || data == "[DONE]") {
            continue;
        }
        json::Value event;
        std::string error;
        if (!json::parse(data, event, error) || event.kind != json::Value::Kind::object) {
            continue;
        }
        const std::string type = event.get("type") != nullptr ? event.get("type")->str() : "";
        if (type == "error") {
            slot.stream_error = true;
            const json::Value* err = event.get("error");
            slot.stream_error_text = "stream error";
            if (err != nullptr && err->get("message") != nullptr) {
                slot.stream_error_text += ": " + err->get("message")->str();
            }
            continue;
        }
        if (type == "content_block_start") {
            const json::Value* index_value = event.get("index");
            const json::Value* block = event.get("content_block");
            if (index_value == nullptr || block == nullptr) continue;
            const std::size_t index = static_cast<std::size_t>(index_value->number);
            if (index >= slot.blocks.size()) slot.blocks.resize(index + 1);
            StreamBlock& out = slot.blocks[index];
            out = StreamBlock{};
            out.type = block->get("type") != nullptr ? block->get("type")->str() : "";
            out.id = block->get("id") != nullptr ? block->get("id")->str() : "";
            out.name = block->get("name") != nullptr ? block->get("name")->str() : "";
            if (block->get("text") != nullptr) out.text = block->get("text")->str();
            if (block->get("thinking") != nullptr) out.text = block->get("thinking")->str();
            if (block->get("signature") != nullptr) out.signature = block->get("signature")->str();
        } else if (type == "content_block_delta") {
            const json::Value* index_value = event.get("index");
            const json::Value* delta = event.get("delta");
            if (index_value == nullptr || delta == nullptr) continue;
            const std::size_t index = static_cast<std::size_t>(index_value->number);
            if (index >= slot.blocks.size()) slot.blocks.resize(index + 1);
            StreamBlock& out = slot.blocks[index];
            const std::string delta_type =
                delta->get("type") != nullptr ? delta->get("type")->str() : "";
            if (delta_type == "text_delta") {
                const std::string text = delta->get("text") != nullptr ? delta->get("text")->str() : "";
                out.text += text;
                if (delta_) delta_(false, text);
            } else if (delta_type == "thinking_delta") {
                const std::string text =
                    delta->get("thinking") != nullptr ? delta->get("thinking")->str() : "";
                out.text += text;
                if (delta_) delta_(true, text);
            } else if (delta_type == "input_json_delta") {
                const std::string part =
                    delta->get("partial_json") != nullptr ? delta->get("partial_json")->str() : "";
                out.partial_json += part;
            } else if (delta_type == "signature_delta") {
                if (delta->get("signature") != nullptr) {
                    out.signature += delta->get("signature")->str();
                }
            }
        } else if (type == "message_delta") {
            const json::Value* delta = event.get("delta");
            if (delta != nullptr && delta->get("stop_reason") != nullptr) {
                slot.stop_reason = delta->get("stop_reason")->str();
            }
        } else if (type == "message_stop") {
            slot.saw_stop = true;
        }
    }
}

std::string ClaudeInferenceEngine::stream_body(const Slot& slot) const {
    // Rebuild the non-streaming response shape so parse_response (the single
    // place that maps content to AgentDecision and keeps the recorded turn)
    // handles streaming and non-streaming identically.
    std::string out = "{\"stop_reason\":";
    json::append_string(out, slot.stop_reason);
    out += ",\"content\":[";
    bool first = true;
    for (const StreamBlock& block : slot.blocks) {
        if (block.type.empty()) continue;
        if (!first) out += ',';
        first = false;
        if (block.type == "text") {
            out += "{\"type\":\"text\",\"text\":";
            json::append_string(out, block.text);
            out += "}";
        } else if (block.type == "thinking") {
            out += "{\"type\":\"thinking\",\"thinking\":";
            json::append_string(out, block.text);
            out += ",\"signature\":";
            json::append_string(out, block.signature);
            out += "}";
        } else if (block.type == "tool_use") {
            out += "{\"type\":\"tool_use\",\"id\":";
            json::append_string(out, block.id);
            out += ",\"name\":";
            json::append_string(out, block.name);
            out += ",\"input\":";
            // partial_json is the tool input object as JSON text; validate it
            // is an object and embed it (or an empty object when empty).
            json::Value input;
            std::string error;
            if (!block.partial_json.empty() &&
                json::parse(block.partial_json, input, error) &&
                input.kind == json::Value::Kind::object) {
                json::write(out, input);
            } else {
                out += "{}";
            }
            out += "}";
        } else {
            // Unknown block type: keep it opaque so parse_response skips it.
            out += "{\"type\":";
            json::append_string(out, block.type);
            out += "}";
        }
    }
    out += "]}";
    return out;
}

PollStatus ClaudeInferenceEngine::poll(RequestId id, AgentDecision& decision) noexcept {
    Slot* slot = find(id);
    if (slot == nullptr) {
        return PollStatus::failed;
    }
    if (config_.stream && !slot->done) {
        // Drain complete SSE frames even while the transfer is still open, so
        // deltas reach the sink as they arrive.
        if (slot->http_status == 0 || slot->http_status == 200) {
            drain_stream(*slot);
        }
    }
    if (!slot->done) {
        drive();
        if (config_.stream && (slot->http_status == 0 || slot->http_status == 200)) {
            drain_stream(*slot);
        }
        if (!slot->done) {
            return PollStatus::pending;
        }
    }
    bool ok = false;
    if (slot->curl_code != CURLE_OK) {
        last_error_ = std::string("transport: ") +
                      curl_easy_strerror(static_cast<CURLcode>(slot->curl_code));
    } else if (config_.stream && slot->http_status == 200) {
        // Flush any remaining complete frames after the transfer closed.
        drain_stream(*slot);
        if (slot->stream_error) {
            last_error_ = slot->stream_error_text;
        } else {
            RecordedToolTurn turn;
            std::string thinking;
            const std::string body = stream_body(*slot);
            ok = parse_response(slot->http_status, body, decision, last_error_, &turn,
                                &thinking);
            if (ok && !thinking.empty() && reasoning_) {
                reasoning_(thinking);
            }
            if (ok && decision.kind == DecisionKind::call_tool) {
                decision.continuation = recorded_.put(std::move(turn));
            }
        }
    } else if (config_.stream) {
        // HTTP error body (JSON error envelope).
        RecordedToolTurn turn;
        std::string thinking;
        ok = parse_response(slot->http_status, slot->response, decision, last_error_,
                            &turn, &thinking);
    } else {
        RecordedToolTurn turn;
        std::string thinking;
        ok = parse_response(slot->http_status, slot->response, decision, last_error_,
                            &turn, &thinking);
        if (ok && !thinking.empty() && reasoning_) {
            reasoning_(thinking);
        }
        if (ok && decision.kind == DecisionKind::call_tool) {
            decision.continuation = recorded_.put(std::move(turn));
        }
    }
    release(*slot);
    return ok ? PollStatus::ready : PollStatus::failed;
}

void ClaudeInferenceEngine::cancel(RequestId id) noexcept {
    Slot* slot = find(id);
    if (slot != nullptr) {
        release(*slot);
    }
}

}  // namespace agent::claude
