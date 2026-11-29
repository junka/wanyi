#pragma once

// Asynchronous POST /v1/messages over NSURLSession, shared by the Apple
// Claude adapters (inference engine, task router). Plain C++ header; the
// implementation is Objective-C++ (ARC).

#include "agent/platform.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace agent::apple {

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

    AppleMessagesClient(std::string api_key, std::string base_url, std::uint32_t timeout_ms,
                        std::function<void()> on_ready = {});
    ~AppleMessagesClient();
    AppleMessagesClient(const AppleMessagesClient&) = delete;
    AppleMessagesClient& operator=(const AppleMessagesClient&) = delete;

    bool has_api_key() const noexcept;
    // beta: value of the anthropic-beta header, or nullptr. On failure
    // returns false with a diagnostic (never the API key) in error.
    bool submit(const std::string& body, const char* beta, RequestId& id, std::string& error);
    // ready fills result and frees the slot; failed means an unknown id.
    PollStatus poll(RequestId id, Result& result);
    void cancel(RequestId id);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace agent::apple
