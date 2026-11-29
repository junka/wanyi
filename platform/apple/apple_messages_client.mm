#include "apple_messages_client.hpp"

#include "claude_messages.hpp"
#include "openai_chat.hpp"

#import <Foundation/Foundation.h>

#include <array>
#include <mutex>

#if !__has_feature(objc_arc)
#error "apple_messages_client.mm must be compiled with ARC (-fobjc-arc)"
#endif

namespace agent::apple {
namespace {

// Written by the URLSession completion handler, read by poll(). Shared so a
// handler that fires after cancel() writes into memory nobody reads.
struct Outcome {
    std::mutex mutex;
    bool done = false;
    AppleMessagesClient::Result result;
};

struct Slot {
    RequestId id = 0;
    NSURLSessionDataTask* task = nil;
    std::shared_ptr<Outcome> outcome;
};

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

struct AppleMessagesClient::Impl {
    HttpEndpoint endpoint;
    std::function<void()> on_ready;
    NSURLSession* session = nil;
    std::array<Slot, kMaxInFlight> slots{};
    RequestId next_id = 0;

    Slot* find(RequestId id) {
        for (Slot& slot : slots) {
            if (slot.task != nil && slot.id == id) {
                return &slot;
            }
        }
        return nullptr;
    }

    void release(Slot& slot) {
        if (slot.task != nil) {
            [slot.task cancel];
        }
        slot = Slot{};
    }
};

AppleMessagesClient::AppleMessagesClient(HttpEndpoint endpoint, std::uint32_t timeout_ms,
                                         std::function<void()> on_ready)
    : impl_(std::make_unique<Impl>()) {
    impl_->endpoint = std::move(endpoint);
    impl_->on_ready = std::move(on_ready);
    // Ephemeral: no cookies, cache or credentials written to disk.
    NSURLSessionConfiguration* cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.timeoutIntervalForRequest = timeout_ms / 1000.0;
    cfg.timeoutIntervalForResource = timeout_ms / 1000.0;
    cfg.waitsForConnectivity = NO;
    impl_->session = [NSURLSession sessionWithConfiguration:cfg];
}

AppleMessagesClient::~AppleMessagesClient() {
    for (Slot& slot : impl_->slots) {
        impl_->release(slot);
    }
    [impl_->session invalidateAndCancel];
}

bool AppleMessagesClient::usable() const noexcept { return impl_->endpoint.unusable.empty(); }

bool AppleMessagesClient::submit(const std::string& body, RequestId& id, std::string& error) {
    @autoreleasepool {
        Impl& impl = *impl_;
        if (!impl.endpoint.unusable.empty()) {
            error = impl.endpoint.unusable;
            return false;
        }
        Slot* slot = nullptr;
        for (Slot& candidate : impl.slots) {
            if (candidate.task == nil) {
                slot = &candidate;
                break;
            }
        }
        if (slot == nullptr) {
            error = "all request slots busy";
            return false;
        }
        NSURL* url = [NSURL URLWithString:[NSString stringWithUTF8String:impl.endpoint.url.c_str()]];
        if (url == nil) {
            error = "invalid base URL";
            return false;
        }
        NSMutableURLRequest* http = [NSMutableURLRequest requestWithURL:url];
        http.HTTPMethod = @"POST";
        http.HTTPBody = [NSData dataWithBytes:body.data() length:body.size()];
        [http setValue:@"application/json" forHTTPHeaderField:@"content-type"];
        for (const auto& header : impl.endpoint.headers) {
            [http setValue:[NSString stringWithUTF8String:header.second.c_str()]
                forHTTPHeaderField:[NSString stringWithUTF8String:header.first.c_str()]];
        }

        auto outcome = std::make_shared<Outcome>();
        std::function<void()> on_ready = impl.on_ready;
        NSURLSessionDataTask* task = [impl.session
            dataTaskWithRequest:http
              completionHandler:^(NSData* data, NSURLResponse* response, NSError* failure) {
                {
                    std::lock_guard<std::mutex> lock(outcome->mutex);
                    Result& result = outcome->result;
                    if (failure != nil) {
                        // Localized description only; it never includes headers.
                        result.transport_error = failure.localizedDescription.UTF8String ?: "error";
                    } else {
                        if ([response isKindOfClass:[NSHTTPURLResponse class]]) {
                            result.http_status = ((NSHTTPURLResponse*)response).statusCode;
                        }
                        if (data != nil) {
                            result.body.assign(static_cast<const char*>(data.bytes), data.length);
                        }
                    }
                    outcome->done = true;
                }
                if (on_ready) {
                    on_ready();
                }
              }];
        if (task == nil) {
            error = "cannot create data task";
            return false;
        }
        impl.next_id = impl.next_id == UINT32_MAX ? 1 : impl.next_id + 1;
        slot->id = impl.next_id;
        slot->task = task;
        slot->outcome = std::move(outcome);
        [task resume];
        id = slot->id;
        return true;
    }
}

PollStatus AppleMessagesClient::poll(RequestId id, Result& result) {
    Slot* slot = impl_->find(id);
    if (slot == nullptr) {
        return PollStatus::failed;
    }
    {
        std::lock_guard<std::mutex> lock(slot->outcome->mutex);
        if (!slot->outcome->done) {
            return PollStatus::pending;
        }
        result = std::move(slot->outcome->result);
    }
    // The task finished; drop it without cancelling.
    *slot = Slot{};
    return PollStatus::ready;
}

void AppleMessagesClient::cancel(RequestId id) {
    Slot* slot = impl_->find(id);
    if (slot != nullptr) {
        impl_->release(*slot);
    }
}

}  // namespace agent::apple
