#pragma once

// Asynchronous JSON POST over NSURLSession, shared by the Apple model
// adapters (Claude Messages and OpenAI-compatible Chat Completions; inference
// engines and task routers). Plain C++ header; the implementation is
// Objective-C++ (ARC).

#include "agent/platform.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace agent::apple {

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

// submit() starts a data task and returns at once; the completion handler
// runs on a URLSession queue and only fills a mutex-guarded slot, then calls
// on_ready (optional, must be thread-safe) so the owner can wake its loop.
// Everything else is called from one thread (the core's).
class AppleMessagesClient {
public:
    static constexpr std::size_t kMaxInFlight = 4;

    struct Result {
        long http_status = 0;
        std::string body;
        std::string transport_error;  // Non-empty when no HTTP response arrived.
    };

    AppleMessagesClient(HttpEndpoint endpoint, std::uint32_t timeout_ms,
                        std::function<void()> on_ready = {});
    ~AppleMessagesClient();
    AppleMessagesClient(const AppleMessagesClient&) = delete;
    AppleMessagesClient& operator=(const AppleMessagesClient&) = delete;

    bool usable() const noexcept;
    // On failure returns false with a diagnostic (never the API key).
    bool submit(const std::string& body, RequestId& id, std::string& error);
    // ready fills result and frees the slot; failed means an unknown id.
    PollStatus poll(RequestId id, Result& result);
    void cancel(RequestId id);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace agent::apple
