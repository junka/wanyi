#include "apple_claude_inference.hpp"

#import <Foundation/Foundation.h>

#include <array>
#include <mutex>

#if !__has_feature(objc_arc)
#error "apple_claude_inference.mm must be compiled with ARC (-fobjc-arc)"
#endif

namespace agent::apple {
namespace {

// Written by the URLSession completion handler, read by poll(). Shared so a
// handler that fires after cancel() writes into memory nobody reads.
struct Outcome {
    std::mutex mutex;
    bool done = false;
    long http_status = 0;
    std::string body;
    std::string transport_error;
};

struct Slot {
    RequestId id = 0;
    NSURLSessionDataTask* task = nil;
    std::shared_ptr<Outcome> outcome;
};

}  // namespace

struct AppleClaudeInferenceEngine::Impl {
    claude::ClaudeConfig config;
    std::function<void()> on_ready;
    NSURLSession* session = nil;
    std::array<Slot, kMaxInFlight> slots{};
    RequestId next_id = 0;
    claude::RecordedTurnStore recorded;
    ImageLookup images;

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

AppleClaudeInferenceEngine::AppleClaudeInferenceEngine(claude::ClaudeConfig config,
                                                       std::function<void()> on_ready)
    : impl_(std::make_unique<Impl>()) {
    impl_->config = std::move(config);
    impl_->on_ready = std::move(on_ready);
    // Ephemeral: no cookies, cache or credentials written to disk.
    NSURLSessionConfiguration* cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.timeoutIntervalForRequest = impl_->config.http_timeout_ms / 1000.0;
    cfg.timeoutIntervalForResource = impl_->config.http_timeout_ms / 1000.0;
    cfg.waitsForConnectivity = NO;
    impl_->session = [NSURLSession sessionWithConfiguration:cfg];
}

AppleClaudeInferenceEngine::~AppleClaudeInferenceEngine() {
    for (Slot& slot : impl_->slots) {
        impl_->release(slot);
    }
    [impl_->session invalidateAndCancel];
}

void AppleClaudeInferenceEngine::set_image_lookup(ImageLookup lookup) {
    impl_->images = std::move(lookup);
}

void AppleClaudeInferenceEngine::set_tools(std::vector<claude::ToolSpec> tools) {
    impl_->config.tools = std::move(tools);
}

bool AppleClaudeInferenceEngine::submit(const InferenceRequest& request,
                                        RequestId& id) noexcept {
    @autoreleasepool {
        Impl& impl = *impl_;
        if (impl.config.api_key.empty()) {
            last_error_ = "missing API key";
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
            last_error_ = "all request slots busy";
            return false;
        }
        std::vector<claude::RecordedToolTurn> turns;
        if (!impl.recorded.collect(request.steps, turns)) {
            last_error_ = "tool step has no recorded assistant turn";
            return false;
        }

        std::vector<claude::ImageInput> images;
        if (impl.images) {
            images = impl.images(request.event.id);
        }
        const std::string body =
            claude::build_request_body(impl.config, request, turns, images);
        const std::string url_text = impl.config.base_url + "/v1/messages";
        NSURL* url = [NSURL URLWithString:[NSString stringWithUTF8String:url_text.c_str()]];
        if (url == nil) {
            last_error_ = "invalid base URL";
            return false;
        }
        NSMutableURLRequest* http = [NSMutableURLRequest requestWithURL:url];
        http.HTTPMethod = @"POST";
        http.HTTPBody = [NSData dataWithBytes:body.data() length:body.size()];
        [http setValue:@"application/json" forHTTPHeaderField:@"content-type"];
        [http setValue:@(claude::kAnthropicVersion) forHTTPHeaderField:@"anthropic-version"];
        [http setValue:[NSString stringWithUTF8String:impl.config.api_key.c_str()]
            forHTTPHeaderField:@"x-api-key"];
        if (impl.config.refusal_fallback) {
            [http setValue:@(claude::kRefusalFallbackBeta) forHTTPHeaderField:@"anthropic-beta"];
        }

        auto outcome = std::make_shared<Outcome>();
        std::function<void()> on_ready = impl.on_ready;
        NSURLSessionDataTask* task = [impl.session
            dataTaskWithRequest:http
              completionHandler:^(NSData* data, NSURLResponse* response, NSError* error) {
                {
                    std::lock_guard<std::mutex> lock(outcome->mutex);
                    if (error != nil) {
                        // Localized description only; it never includes headers.
                        outcome->transport_error = error.localizedDescription.UTF8String ?: "error";
                    } else {
                        if ([response isKindOfClass:[NSHTTPURLResponse class]]) {
                            outcome->http_status = ((NSHTTPURLResponse*)response).statusCode;
                        }
                        if (data != nil) {
                            outcome->body.assign(static_cast<const char*>(data.bytes), data.length);
                        }
                    }
                    outcome->done = true;
                }
                if (on_ready) {
                    on_ready();
                }
              }];
        if (task == nil) {
            last_error_ = "cannot create data task";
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

PollStatus AppleClaudeInferenceEngine::poll(RequestId id, AgentDecision& decision) noexcept {
    Impl& impl = *impl_;
    Slot* slot = impl.find(id);
    if (slot == nullptr) {
        return PollStatus::failed;
    }
    long http_status = 0;
    std::string body;
    std::string transport_error;
    {
        std::lock_guard<std::mutex> lock(slot->outcome->mutex);
        if (!slot->outcome->done) {
            return PollStatus::pending;
        }
        http_status = slot->outcome->http_status;
        body.swap(slot->outcome->body);
        transport_error.swap(slot->outcome->transport_error);
    }
    // The task finished; drop it without cancelling.
    *slot = Slot{};

    if (!transport_error.empty()) {
        last_error_ = "transport: " + transport_error;
        return PollStatus::failed;
    }
    claude::RecordedToolTurn turn;
    if (!claude::parse_response(http_status, body, decision, last_error_, &turn)) {
        return PollStatus::failed;
    }
    if (decision.kind == DecisionKind::call_tool) {
        decision.continuation = impl.recorded.put(std::move(turn));
    }
    return PollStatus::ready;
}

void AppleClaudeInferenceEngine::cancel(RequestId id) noexcept {
    Slot* slot = impl_->find(id);
    if (slot != nullptr) {
        impl_->release(*slot);
    }
}

}  // namespace agent::apple
