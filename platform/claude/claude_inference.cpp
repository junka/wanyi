#include "claude_inference.hpp"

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
