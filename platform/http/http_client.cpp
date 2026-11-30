#include "http_client.hpp"

#include "claude_messages.hpp"
#include "openai_chat.hpp"

#include <curl/curl.h>

namespace agent::http {
namespace {

std::size_t on_write(char* data, std::size_t size, std::size_t count, void* user) {
    static_cast<std::string*>(user)->append(data, size * count);
    return size * count;
}

}  // namespace

HttpEndpoint HttpEndpoint::claude(const std::string& api_key, const std::string& base_url,
                                  const char* beta) {
    HttpEndpoint endpoint;
    std::string base = base_url;
    while (!base.empty() && base.back() == '/') {
        base.pop_back();
    }
    endpoint.url = base + "/v1/messages";
    endpoint.headers.emplace_back("x-api-key", api_key);
    endpoint.headers.emplace_back("anthropic-version", claude::kAnthropicVersion);
    if (beta != nullptr) {
        endpoint.headers.emplace_back("anthropic-beta", beta);
    }
    if (api_key.empty()) {
        endpoint.unusable = "missing API key";
    }
    return endpoint;
}

HttpEndpoint HttpEndpoint::openai(const std::string& api_key, const std::string& base_url) {
    HttpEndpoint endpoint;
    endpoint.url = openai::chat_completions_url(base_url);
    if (!api_key.empty()) {
        endpoint.headers.emplace_back("authorization", "Bearer " + api_key);
    }
    if (base_url.empty()) {
        endpoint.unusable = "missing API base URL";
    }
    return endpoint;
}

HttpClient::HttpClient(HttpEndpoint endpoint, std::uint32_t timeout_ms) noexcept {
    endpoint_ = std::move(endpoint);
    timeout_ms_ = timeout_ms == 0 ? 120000 : timeout_ms;
    static const bool initialized = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
    if (!initialized) {
        endpoint_.unusable = "libcurl unavailable";
        return;
    }
    multi_ = curl_multi_init();
    if (multi_ == nullptr) {
        endpoint_.unusable = "libcurl unavailable";
    }
}

HttpClient::~HttpClient() {
    for (Slot& slot : slots_) {
        release(slot);
    }
    if (multi_ != nullptr) {
        curl_multi_cleanup(static_cast<CURLM*>(multi_));
    }
}

bool HttpClient::usable() const noexcept { return multi_ != nullptr && endpoint_.unusable.empty(); }

HttpClient::Slot* HttpClient::find(RequestId id) noexcept {
    for (Slot& slot : slots_) {
        if (slot.easy != nullptr && slot.id == id) {
            return &slot;
        }
    }
    return nullptr;
}

void HttpClient::release(Slot& slot) noexcept {
    if (slot.easy != nullptr) {
        curl_multi_remove_handle(static_cast<CURLM*>(multi_), static_cast<CURL*>(slot.easy));
        curl_easy_cleanup(static_cast<CURL*>(slot.easy));
    }
    if (slot.headers != nullptr) {
        curl_slist_free_all(static_cast<curl_slist*>(slot.headers));
    }
    slot.body.clear();
    slot.response.clear();
    slot.id = 0;
    slot.easy = nullptr;
    slot.headers = nullptr;
    slot.done = false;
    slot.curl_code = 0;
    slot.http_status = 0;
}

bool HttpClient::busy() const noexcept {
    for (const Slot& slot : slots_) {
        if (slot.easy != nullptr) {
            return true;
        }
    }
    return false;
}

bool HttpClient::submit(const std::string& body, RequestId& id, std::string& error) {
    if (!usable()) {
        error = endpoint_.unusable;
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
        error = "all request slots busy";
        return false;
    }
    CURL* easy = curl_easy_init();
    if (easy == nullptr) {
        error = "curl_easy_init failed";
        return false;
    }
    slot->body = body;
    curl_slist* headers = curl_slist_append(nullptr, "content-type: application/json");
    for (const auto& header : endpoint_.headers) {
        const std::string line = header.first + ": " + header.second;
        curl_slist* appended = curl_slist_append(headers, line.c_str());
        if (appended == nullptr) {
            curl_slist_free_all(headers);
            curl_easy_cleanup(easy);
            slot->body.clear();
            error = "curl_slist_append failed";
            return false;
        }
        headers = appended;
    }
    slot->easy = easy;
    slot->headers = headers;
    curl_easy_setopt(easy, CURLOPT_URL, endpoint_.url.c_str());
    curl_easy_setopt(easy, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(easy, CURLOPT_POSTFIELDS, slot->body.c_str());
    curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE,
                     static_cast<curl_off_t>(slot->body.size()));
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, on_write);
    curl_easy_setopt(easy, CURLOPT_WRITEDATA, &slot->response);
    curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, static_cast<long>(timeout_ms_));
    curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
    if (curl_multi_add_handle(static_cast<CURLM*>(multi_), easy) != CURLM_OK) {
        error = "curl_multi_add_handle failed";
        release(*slot);
        return false;
    }
    next_id_ = next_id_ == UINT32_MAX ? 1 : next_id_ + 1;
    slot->id = next_id_;
    id = slot->id;
    drive();
    return true;
}

void HttpClient::drive() noexcept {
    if (multi_ == nullptr) {
        return;
    }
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

PollStatus HttpClient::poll(RequestId id, Result& result) {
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
    PollStatus status = PollStatus::failed;
    if (slot->curl_code != CURLE_OK) {
        result.transport_error =
            curl_easy_strerror(static_cast<CURLcode>(slot->curl_code));
    } else {
        result.http_status = slot->http_status;
        result.body = std::move(slot->response);
        status = PollStatus::ready;
    }
    release(*slot);
    return status;
}

void HttpClient::cancel(RequestId id) {
    Slot* slot = find(id);
    if (slot != nullptr) {
        release(*slot);
    }
}

}  // namespace agent::http
