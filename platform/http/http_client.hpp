#pragma once

// Asynchronous JSON POST over libcurl's multi interface, shared by the host
// model adapters (inference engines and the task router) on Linux, macOS and
// Android. It mirrors platform/apple/apple_messages_client.hpp, which is the
// same client over NSURLSession for Apple hosts.
//
// submit() starts a transfer and returns at once; poll() advances transfers
// without blocking and reports ready/failed once a response is complete.
// drive() advances every in-flight transfer, for a tick loop that wants to
// make progress without polling one specific request. cancel() aborts a
// transfer and later polls of its id report failed.
//
// Single-threaded like the core: call every method from the thread that ticks
// AgentCore. A port that needs a wake-up when a response lands can call
// drive() from a helper thread only if its own hand-off is synchronized; the
// engines and router here assume one caller.

#include "agent/platform.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace agent::http {

// Where requests go and which headers carry the credentials.
struct HttpEndpoint {
    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;
    // Empty when requests may be sent; otherwise why not (e.g. no API key).
    std::string unusable;

    // POST {base_url}/v1/messages with x-api-key and the API version.
    static HttpEndpoint claude(const std::string& api_key, const std::string& base_url,
                               const char* beta = nullptr);
    // POST {base_url}/chat/completions with a Bearer token; a local server
    // may need no key.
    static HttpEndpoint openai(const std::string& api_key, const std::string& base_url);
};

class HttpClient {
public:
    static constexpr std::size_t kMaxInFlight = 4;

    struct Result {
        long http_status = 0;
        std::string body;
        std::string transport_error;  // Non-empty when no HTTP response arrived.
    };

    explicit HttpClient(HttpEndpoint endpoint, std::uint32_t timeout_ms) noexcept;
    ~HttpClient();
    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;

    // False when the endpoint is unusable (no key, no URL) or libcurl is off.
    bool usable() const noexcept;
    // On failure returns false with a diagnostic in error (never the API key).
    bool submit(const std::string& body, RequestId& id, std::string& error);
    // ready fills result and frees the slot; failed means an unknown id.
    PollStatus poll(RequestId id, Result& result);
    void cancel(RequestId id);
    void drive() noexcept;
    // A transfer is in flight, so poll() will make progress soon.
    bool busy() const noexcept;

private:
    struct Slot {
        RequestId id = 0;
        void* easy = nullptr;     // CURL*
        void* headers = nullptr;  // curl_slist*
        std::string body;
        std::string response;
        bool done = false;
        int curl_code = 0;
        long http_status = 0;
    };

    Slot* find(RequestId id) noexcept;
    void release(Slot& slot) noexcept;

    HttpEndpoint endpoint_;
    std::uint32_t timeout_ms_ = 120000;
    void* multi_ = nullptr;  // CURLM*
    std::array<Slot, kMaxInFlight> slots_{};
    RequestId next_id_ = 0;
};

}  // namespace agent::http
