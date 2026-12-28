#import "AGTAgent.h"
#import "AGTPhoneLookup.h"
#import "AGTPhoneApps.h"
#import "AGTPhoneMaps.h"
#import "AGTPhoneSensors.h"

#include "agent/agent_core.hpp"
#include "agent/capability.hpp"
#include "apple_claude_inference.hpp"
#include "apple_model_router.hpp"
#include "apple_openai_inference.hpp"
#include "capabilities.hpp"
#include "link_codec.hpp"
#include "link_crypto.hpp"
#include "link_discovery.hpp"
#include "link_endpoint.hpp"
#include "link_rpc.hpp"
#include "linux_adapters.hpp"
#include "nav_link.hpp"
#include "notify_filter.hpp"
#include "workout_link.hpp"
#include "pairing_store.hpp"
#include "phone_apps.hpp"
#include "phone_context.hpp"
#include "sqlite_store.hpp"

#import <TargetConditionals.h>
#if TARGET_OS_IOS
#import <UIKit/UIKit.h>
#endif

#include <sys/sysctl.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#if !__has_feature(objc_arc)
#error "AGTAgent.mm must be compiled with ARC (-fobjc-arc)"
#endif

NSErrorDomain const AGTAgentErrorDomain = @"AGTAgentErrorDomain";

typedef NS_ENUM(NSInteger, AGTAgentErrorCode) {
    AGTAgentErrorEmptyText = 1,
    AGTAgentErrorTextTooLong = 2,
    AGTAgentErrorQueueFull = 3,
    AGTAgentErrorNotRunning = 4,
    AGTAgentErrorStartup = 5,
    AGTAgentErrorBadImage = 6,
};

static constexpr std::size_t kMaxImages = 4;
// The Messages API caps an image at 5 MB; base64 adds a third.
static constexpr std::size_t kMaxImageBytes = 3700 * 1024;

static NSError* AGTMakeError(AGTAgentErrorCode code, NSString* message) {
    return [NSError errorWithDomain:AGTAgentErrorDomain
                               code:code
                           userInfo:@{NSLocalizedDescriptionKey : message}];
}

static NSString* AGTString(const char* text) {
    return [[NSString alloc] initWithUTF8String:text] ?: @"";
}

// Largest prefix of text that fits Text and ends on a UTF-8 boundary.
static void AGTAssignTruncated(agent::Text& out, const std::string& text) {
    std::size_t cut = text.size();
    if (cut > out.capacity()) {
        cut = out.capacity();
        while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) {
            --cut;
        }
    }
    out.assign(text.data(), cut);
}

static std::uint64_t AGTWallClockMs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
}

#pragma mark - Value objects

@implementation AGTSensorRules
- (instancetype)init {
    if ((self = [super init])) {
        _wakeReply = @"我在，请说";
        _gestureReply = @"收到手势";
        _thresholdLimit = NAN;
        _alertAbove = YES;
    }
    return self;
}

- (id)copyWithZone:(NSZone*)zone {
    AGTSensorRules* copy = [[AGTSensorRules allocWithZone:zone] init];
    copy.wakeReply = _wakeReply;
    copy.gestureReply = _gestureReply;
    copy.thresholdLimit = _thresholdLimit;
    copy.alertAbove = _alertAbove;
    return copy;
}
@end

@implementation AGTAgentConfiguration
- (instancetype)init {
    if ((self = [super init])) {
        _sensorRules = [AGTSensorRules new];
        _api = AGTModelAPIAnthropic;
        _providerName = @"Claude";
        _apiKey = @"";
        _requiresAPIKey = YES;
        _model = @"claude-opus-5-5";
        _routerModel = @"claude-haiku-5-5";
        _baseURL = @"https://api.anthropic.com";
        _linkHost = @"";
        _linkPort = agent::link::kDefaultPort;
        _linkPairCode = @"";
        _deviceId = @"";
        _deviceName = @"iPhone";
        _confirmClipboard = YES;
        _memoryTools = YES;
        _amapKey = @"";
        _googleMapsKey = @"";
    }
    return self;
}
@end

@implementation AGTSendOptions
@end

@implementation AGTResponse
- (instancetype)initWithResponse:(const agent::AgentResponse&)response {
    if ((self = [super init])) {
        _eventId = response.event_id;
        _taskId = response.task_id;
        _isError = response.is_error;
        _isApprovalRequest = response.kind == agent::ResponseKind::approval_request;
        _isRetryNotice = response.kind == agent::ResponseKind::retry_notice;
        _text = AGTString(response.text.c_str());
    }
    return self;
}
@end

@implementation AGTTask
- (instancetype)initWithSnapshot:(const agent::TaskSnapshot&)snapshot active:(BOOL)active {
    if ((self = [super init])) {
        _taskId = snapshot.id;
        _title = AGTString(snapshot.title.c_str());
        _summary = AGTString(snapshot.summary.c_str());
        _active = active;
        _turnCount = snapshot.turn_count;
        _updatedAt = [NSDate dateWithTimeIntervalSince1970:snapshot.updated_at_ms / 1000.0];
    }
    return self;
}
@end

@implementation AGTLinkStatus
- (instancetype)initWithStatus:(const agent::link::LinkStatus&)status enabled:(BOOL)enabled {
    if ((self = [super init])) {
        using agent::link::LinkState;
        switch (status.state) {
            case LinkState::stopped: _state = AGTLinkStateOff; break;
            case LinkState::listening:
            case LinkState::idle: _state = enabled ? AGTLinkStateSearching : AGTLinkStateOff; break;
            case LinkState::connecting:
            case LinkState::handshaking: _state = AGTLinkStateConnecting; break;
            case LinkState::pairing_required: _state = AGTLinkStatePairingRequired; break;
            case LinkState::connected: _state = AGTLinkStateConnected; break;
            case LinkState::retry_wait: _state = AGTLinkStateRetrying; break;
        }
        _peerName = AGTString(status.peer_name.c_str());
        _host = AGTString(status.host.c_str());
        _detail = AGTString(status.detail.c_str());
    }
    return self;
}

- (instancetype)initOff {
    if ((self = [super init])) {
        _state = AGTLinkStateOff;
        _peerName = @"";
        _host = @"";
        _detail = @"";
    }
    return self;
}
@end

@implementation AGTGlassesEvent
- (instancetype)initWithKind:(AGTGlassesEventKind)kind text:(NSString*)text {
    if ((self = [super init])) {
        _kind = kind;
        _text = [text copy];
        _battery = -1;
        _actionKind = @"";
    }
    return self;
}

- (void)setEventId:(uint32_t)eventId taskId:(uint32_t)taskId error:(BOOL)error sensor:(BOOL)sensor {
    _eventId = eventId;
    _taskId = taskId;
    _isError = error;
    _isSensor = sensor;
}

- (void)setBattery:(NSInteger)battery {
    _battery = battery;
}

- (void)setActionKind:(NSString*)kind {
    _actionKind = [kind copy];
}
@end

@implementation AGTWorkoutFrame
- (instancetype)init {
    if ((self = [super init])) {
        _state = AGTWorkoutStateRun;
        _maxHeartRate = 190;
        _backdrop = AGTRunBackdropMap;
        _sport = AGTWorkoutSportRun;
    }
    return self;
}
@end

@implementation AGTNavGuide
- (instancetype)init {
    if ((self = [super init])) {
        _turn = @"straight";
        _meters = -1;
        _street = @"";
        _destination = @"";
        _remainingMeters = -1;
        _remainingSeconds = -1;
        _source = @"";
        _active = YES;
    }
    return self;
}
@end

@implementation AGTToolCall
- (instancetype)initWithRequest:(const agent::ToolRequest&)request eventId:(uint32_t)eventId {
    if ((self = [super init])) {
        _eventId = eventId;
        _name = AGTString(request.name.c_str());
        _arguments = AGTString(request.args.c_str());
    }
    return self;
}
@end

@interface AGTAgent ()
- (void)setLinkStatusFromEngine:(AGTLinkStatus*)status;
@end

namespace {

using namespace agent;

#pragma mark - Platform adapters

// IEventQueue shared by the producer (any thread) and the core thread.
class LockedEventQueue final : public IEventQueue {
public:
    static constexpr std::size_t kCapacity = 16;

    bool try_push(const AgentEvent& event) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (events_.size() >= kCapacity) {
            return false;
        }
        events_.push_back(event);
        return true;
    }

    bool try_pop(AgentEvent& event) noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (events_.empty()) {
            return false;
        }
        event = events_.front();
        events_.pop_front();
        return true;
    }

private:
    std::mutex mutex_;
    std::deque<AgentEvent> events_;
};

// Device tools. All run synchronously and are bounded; the clipboard write
// is handed to the main queue (UIKit) and reported as done once queued.
// Images of recent events, for the Claude engine's lookup on the core thread
// while the UI thread adds new ones. Bounded: the oldest event's images go
// once a few newer messages carry images.
class ImageAttachmentStore {
public:
    using Images = std::vector<claude::ImageInput>;

    void put(std::uint32_t event_id, Images images) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (entries_.size() == kEvents) {
            entries_.pop_front();
        }
        entries_.emplace_back(event_id, std::make_shared<const Images>(std::move(images)));
    }

    void remove(std::uint32_t event_id) {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            if (it->first == event_id) {
                entries_.erase(it);
                return;
            }
        }
    }

    Images get(std::uint32_t event_id) const {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& entry : entries_) {
            if (entry.first == event_id) {
                return *entry.second;
            }
        }
        return {};
    }

private:
    static constexpr std::size_t kEvents = 4;
    mutable std::mutex mutex_;
    std::deque<std::pair<std::uint32_t, std::shared_ptr<const Images>>> entries_;
};

// Configurable local rules for sensor events. Only the core thread calls
// configure() and evaluate().
struct SensorRuleConfig {
    Text wake_reply;
    Text gesture_reply;
    double limit = NAN;
    bool above = true;
};

static SensorRuleConfig MakeSensorRuleConfig(AGTSensorRules* rules) {
    SensorRuleConfig config;
    const char* wake = (rules.wakeReply ?: @"").UTF8String;
    const char* gesture = (rules.gestureReply ?: @"").UTF8String;
    config.wake_reply.assign_prefix(wake, std::strlen(wake));
    config.gesture_reply.assign_prefix(gesture, std::strlen(gesture));
    config.limit = rules.thresholdLimit;
    config.above = rules.alertAbove;
    return config;
}

class IOSSensorRules final : public IRuleEngine {
public:
    void configure(const SensorRuleConfig& config) noexcept { config_ = config; }

    bool evaluate(const AgentEvent& event, AgentDecision& decision) noexcept override {
        if (event.kind != EventKind::sensor) {
            return false;
        }
        decision = AgentDecision{};
        decision.kind = DecisionKind::reply;
        switch (event.sensor) {
            case SensorCode::wake_word:
                decision.text = config_.wake_reply;
                return !decision.text.empty();
            case SensorCode::gesture:
                decision.text = config_.gesture_reply;
                return !decision.text.empty();
            case SensorCode::threshold:
                return threshold(event, decision);
            case SensorCode::none:
                return false;
        }
        return false;
    }

private:
    bool threshold(const AgentEvent& event, AgentDecision& decision) const noexcept {
        const char* text = event.text.c_str();
        char* end = nullptr;
        const double reading = std::strtod(text, &end);
        if (end == text || *end != '\0' || !std::isfinite(reading)) {
            return decision.text.assign("读数无效，请输入数字");
        }
        char line[96];
        if (std::isnan(config_.limit)) {
            decision.kind = DecisionKind::call_tool;
            return decision.tool_name.assign("sensor_alert") && decision.tool_args.assign(text);
        }
        const bool alert = config_.above ? reading > config_.limit : reading < config_.limit;
        if (!alert) {
            std::snprintf(line, sizeof(line), "读数 %g 正常（阈值 %g）", reading, config_.limit);
            return decision.text.assign(line);
        }
        std::snprintf(line, sizeof(line), "读数 %g %s阈值 %g", reading,
                      config_.above ? "高于" : "低于", config_.limit);
        decision.kind = DecisionKind::call_tool;
        return decision.tool_name.assign("sensor_alert") && decision.tool_args.assign(line);
    }

    SensorRuleConfig config_;
};

class IOSToolExecutor final : public ISystemToolExecutor {
public:
    // The phone's capability list (platform/link/capabilities.cpp) is the
    // one place its tools, their policy and the model's boundary come from.
    bool describe(ToolCatalog& catalog) noexcept override {
        return agent::build_tool_catalog(agent::link::phone_capabilities(), catalog);
    }

    bool submit(const ToolRequest& request, RequestId& id) noexcept override {
        Slot* slot = nullptr;
        for (Slot& candidate : slots_) {
            if (candidate.id == 0) {
                slot = &candidate;
                break;
            }
        }
        if (slot == nullptr) {
            return false;
        }
        std::string result;
        if (!run(request, result)) {
            return false;
        }
        next_id_ = next_id_ == UINT32_MAX ? 1 : next_id_ + 1;
        slot->id = next_id_;
        AGTAssignTruncated(slot->result, result);
        id = slot->id;
        return true;
    }

    PollStatus poll(RequestId id, Text& result) noexcept override {
        for (Slot& slot : slots_) {
            if (id != 0 && slot.id == id) {
                result = slot.result;
                slot = Slot{};
                return PollStatus::ready;
            }
        }
        return PollStatus::failed;
    }

    void cancel(RequestId id) noexcept override {
        for (Slot& slot : slots_) {
            if (id != 0 && slot.id == id) {
                slot = Slot{};
            }
        }
    }

    // The phone_maps tool (AGTPhoneMaps.h), installed when a maps SDK is
    // configured; nullptr makes the tool refuse its calls.
    void set_maps(link::PhoneMapsTool* maps) noexcept { maps_ = maps; }

private:
    struct Slot {
        RequestId id = 0;
        Text result;
    };

    bool run(const ToolRequest& request, std::string& result) {
        @autoreleasepool {
            const std::string args(request.args.c_str(), request.args.size());
            if (request.name.equals("current_time")) {
                NSDateFormatter* formatter = [[NSDateFormatter alloc] init];
                formatter.locale = [NSLocale currentLocale];
                formatter.dateFormat = @"yyyy-MM-dd EEEE HH:mm:ss zzzz";
                result = [formatter stringFromDate:[NSDate date]].UTF8String ?: "";
                return true;
            }
            if (request.name.equals(agent::link::kPhoneLookupTool)) {
                result = agent::link::run_phone_lookup(agent::apple::shared_phone_lookup(), args, Text{}.capacity());
                return true;
            }
            if (request.name.equals(agent::link::kPhoneAppsTool)) {
                result = agent::link::run_phone_apps(agent::apple::shared_phone_apps(), args, Text{}.capacity());
                return true;
            }
            if (request.name.equals("copy_to_clipboard")) {
#if TARGET_OS_IOS
                NSString* text = AGTString(args.c_str());
                dispatch_async(dispatch_get_main_queue(), ^{
                    [UIPasteboard generalPasteboard].string = text;
                });
                result = "copied to clipboard";
                return true;
#else
                return false;
#endif
            }
            if (request.name.equals("echo")) {
                result = "tool: " + args;
                return true;
            }
            if (request.name.equals("sensor_alert")) {
                result = "alert: " + args;
                return true;
            }
            if (request.name.equals(agent::link::kPhoneSensorsTool)) {
                agent::link::PhoneSnapshot snapshot;
                agent::apple::shared_phone_sensors().read(snapshot);
                unsigned fields = agent::link::parse_phone_fields(args);
                result = agent::link::format_phone_block(snapshot, fields != 0 ? fields : agent::link::kPhoneAll);
                if (result.empty()) result = "no phone sensor data yet";
                return true;
            }
            if (request.name.equals(agent::link::kPhoneMapsTool)) {
                if (maps_ == nullptr) {
                    result = "phone maps unavailable on this device";
                    return true;
                }
                // Starts the route and replies at once; the finished route is
                // pushed to the glasses later (the core thread's pump_link
                // drives PhoneMapsTool::pump()).
                result = maps_->call(args, Text{}.capacity());
                return true;
            }
            return false;
        }
    }

    std::array<Slot, 4> slots_{};
    RequestId next_id_ = 0;
    // The maps tool owns its own async work; the executor only forwards the
    // model's call. Its pump() runs on the core thread (pump_link).
    link::PhoneMapsTool* maps_ = nullptr;
};

AGTAgentState MapState(AgentState state) {
    switch (state) {
        case AgentState::idle: return AGTAgentStateIdle;
        case AgentState::waiting_task_route: return AGTAgentStateRouting;
        case AgentState::waiting_compression: return AGTAgentStateCompressing;
        case AgentState::waiting_inference: return AGTAgentStateInferring;
        case AgentState::waiting_network: return AGTAgentStateNetwork;
        case AgentState::waiting_tool: return AGTAgentStateRunningTool;
        case AgentState::waiting_approval: return AGTAgentStateAwaitingApproval;
        case AgentState::waiting_sub_agent: return AGTAgentStateRunningTool;
    }
    return AGTAgentStateIdle;
}

}  // namespace

#pragma mark - Engine

// Everything the core needs, plus the thread that ticks it. Lives behind the
// AGTAgent pointer so no C++ types leak into the Objective-C header.
struct AGTEngine final : IAgentOutput, IAgentTracer {
    __weak AGTAgent* owner = nil;
    std::atomic<bool> trace_enabled{false};

    LockedEventQueue events;
    linux_port::LinuxAgentStore memory_store;
    sqlite::SqliteAgentStore sqlite_store;
    ITaskSnapshotStore* snapshots = &memory_store;
    ITaskMemory* memory = &memory_store;
    // The linux_port adapters are portable C++ verification backends: a
    // hint-driven router (the offline fallback for claude_router), a bytes/4
    // token estimate and an extractive compressor.
    linux_port::StubTaskRouter router;
    // With a model configured a small model routes each message (start:).
    std::unique_ptr<apple::AppleModelTaskRouter> claude_router;
    linux_port::ApproxTokenCounter token_counter;
    linux_port::BoundedExtractiveCompressor compressor;
    IOSSensorRules rules;
    linux_port::StubInferenceEngine stub_inference;
    // Declared before the engine whose lookup reads it.
    ImageAttachmentStore images;
    std::unique_ptr<apple::AppleClaudeInferenceEngine> claude_inference;
    std::unique_ptr<apple::AppleOpenAIInferenceEngine> openai_inference;
    linux_port::LoopbackNetworkClient network;
    IOSToolExecutor tools;
    agent::CapabilityPolicy policy{agent::link::phone_capabilities()};
    std::unique_ptr<AgentCore> core;

    // Glasses link: the endpoint, mDNS browser, and the backends that answer
    // the glasses (separate from the core's own so they never compete).
    bool link_enabled = false;
    std::string link_fixed_host;
    std::uint16_t link_port = link::kDefaultPort;
    std::unique_ptr<link::IPairingStore> pairings;
    std::unique_ptr<link::LinkEndpoint> link;
    std::unique_ptr<link::LinkBrowser> browser;
    std::unique_ptr<IInferenceEngine> serve_engine;
    // In front of serve_engine: adds the phone's sensors to the glasses'
    // requests by scene and answers phone_sensors on the phone.
    std::unique_ptr<link::PhoneContextEngine> serve_context;
    std::unique_ptr<ITaskRouter> serve_router;
    std::function<std::string()> serve_error;
    // Frames sent by the glasses over the link, in memory only (never
    // persisted, separate from the phone's own event images).
    link::LinkImageStore serve_images;
    std::unique_ptr<link::LinkService> service;
    // The phone_maps tool: the maps SDKs, the service that picks between them
    // by region, and the tool the model calls (docs/phone-tools.md §2b). Both
    // are null until a maps key is configured; then the glasses' served context
    // offers the tool too (the phone's own catalog lists it either way).
    std::unique_ptr<apple::PhoneMaps> phone_maps;
    std::unique_ptr<link::PhoneMapsTool> maps_tool;
    link::LinkState last_link_state = link::LinkState::stopped;
    std::string last_link_detail;
    std::string last_peer_id;
    std::atomic<bool> browse_changed{false};

    std::thread thread;
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<std::function<void()>> commands;
    bool woken = false;
    bool stopping = false;
    std::atomic<std::uint32_t> next_event_id{1};
    std::chrono::steady_clock::time_point epoch = std::chrono::steady_clock::now();

    AgentState last_state = AgentState::idle;
    static constexpr std::size_t kApprovalNotifiedCapacity = AgentCore::kMaxConcurrentTurns;
    std::array<std::uint32_t, kApprovalNotifiedCapacity> approval_notified_ids{};
    std::size_t approval_notified_count = 0;

    void signal() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            woken = true;
        }
        wake.notify_one();
    }

    void post(std::function<void()> command) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            commands.push_back(std::move(command));
            woken = true;
        }
        wake.notify_one();
    }

    std::uint32_t now_ms() const {
        return static_cast<std::uint32_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - epoch)
                .count());
    }

    void deliver(void (^block)(AGTAgent* agent)) {
        __weak AGTAgent* weak_owner = owner;
        dispatch_async(dispatch_get_main_queue(), ^{
            AGTAgent* strong = weak_owner;
            if (strong != nil) {
                block(strong);
            }
        });
    }

    // IAgentOutput: called from tick() on the core thread.
    bool publish(const AgentResponse& response) noexcept override {
        AGTResponse* object = [[AGTResponse alloc] initWithResponse:response];
        deliver(^(AGTAgent* agent) {
            [agent.delegate agent:agent didPublishResponse:object];
        });
        return true;
    }

    // IAgentTracer: bounded formatting, then handed to the main queue.
    void on_trace(const TraceEvent& event) noexcept override {
        if (!trace_enabled.load(std::memory_order_relaxed)) {
            return;
        }
        NSMutableString* line = [NSMutableString
            stringWithFormat:@"%s event=%u task=%u", to_string(event.kind), event.event_id,
                             event.task_id];
        if (event.state != AgentState::idle) {
            [line appendFormat:@" state=%s request=%u", to_string(event.state), event.request_id];
        }
        if (event.outcome != TraceOutcome::none) {
            [line appendFormat:@" outcome=%s", to_string(event.outcome)];
        }
        if (event.tool != nullptr) {
            [line appendFormat:@" tool=%s", event.tool->c_str()];
        }
        if (event.detail != nullptr) {
            [line appendFormat:@" detail=%s", event.detail];
        }
        if (event.clock_valid) {
            [line appendFormat:@" t=%ums", event.now_ms];
        }
        NSString* text = [line copy];
        deliver(^(AGTAgent* agent) {
            id<AGTAgentDelegate> delegate = agent.delegate;
            if ([delegate respondsToSelector:@selector(agent:didTrace:)]) {
                [delegate agent:agent didTrace:text];
            }
        });
    }

    void notify_changes() {
        const AgentState state = core->state();
        if (state != last_state) {
            last_state = state;
            const AGTAgentState mapped = MapState(state);
            deliver(^(AGTAgent* agent) {
                [agent.delegate agent:agent didChangeState:mapped];
            });
        }
        // Announce every pending approval not announced before (a turn may
        // start waiting while another approval is still pending).
        AgentCore::PendingApproval approvals[AgentCore::kMaxConcurrentTurns];
        std::size_t approval_count = 0;
        core->pending_approvals(approvals, AgentCore::kMaxConcurrentTurns, approval_count);
        // Drop announcements for events that no longer wait.
        std::size_t kept = 0;
        for (std::size_t i = 0; i < approval_notified_count; ++i) {
            bool still_pending = false;
            for (std::size_t j = 0; j < approval_count; ++j) {
                if (approvals[j].event_id == approval_notified_ids[i]) {
                    still_pending = true;
                    break;
                }
            }
            if (still_pending) {
                approval_notified_ids[kept++] = approval_notified_ids[i];
            }
        }
        approval_notified_count = kept;
        for (std::size_t j = 0; j < approval_count; ++j) {
            bool announced = false;
            for (std::size_t i = 0; i < approval_notified_count; ++i) {
                if (approval_notified_ids[i] == approvals[j].event_id) {
                    announced = true;
                    break;
                }
            }
            if (announced) {
                continue;
            }
            if (approval_notified_count == kApprovalNotifiedCapacity) {
                break;
            }
            approval_notified_ids[approval_notified_count++] = approvals[j].event_id;
            AGTToolCall* call = [[AGTToolCall alloc] initWithRequest:approvals[j].request
                                                             eventId:approvals[j].event_id];
            deliver(^(AGTAgent* agent) {
                [agent.delegate agent:agent didRequestApproval:call];
            });
        }
    }

    // Pushes a finished lazily-built frame (a phone_maps nav_route / nav_guide)
    // over the glasses link. Called from the core thread, where PhoneMapsTool's
    // pump() runs; false when the link is not connected yet.
    bool send_frame(const std::string& frame) {
        if (!link || frame.empty()) {
            return false;
        }
        return link->send(frame);
    }

    void deliver_link_status() {
        if (!link) {
            return;
        }
        const link::LinkStatus status = link->status();
        if (status.state == last_link_state && status.detail == last_link_detail) {
            return;
        }
        if (last_link_state == link::LinkState::connected &&
            status.state != link::LinkState::connected && service) {
            service->reset();
        }
        if (!status.peer_id.empty()) {
            last_peer_id = status.peer_id;
        }
        last_link_state = status.state;
        last_link_detail = status.detail;
        AGTLinkStatus* object = [[AGTLinkStatus alloc] initWithStatus:status enabled:YES];
        deliver(^(AGTAgent* agent) {
            [agent setLinkStatusFromEngine:object];
            id<AGTAgentDelegate> delegate = agent.delegate;
            if ([delegate respondsToSelector:@selector(agent:didChangeLink:)]) {
                [delegate agent:agent didChangeLink:object];
            }
        });
    }

    void deliver_glasses(AGTGlassesEvent* event) {        deliver(^(AGTAgent* agent) {
            id<AGTAgentDelegate> delegate = agent.delegate;
            if ([delegate respondsToSelector:@selector(agent:didReceiveGlassesEvent:)]) {
                [delegate agent:agent didReceiveGlassesEvent:event];
            }
        });
    }

    // Notifications from the glasses, for the phone's chat.
    void on_glasses_message(const link::LinkMessage& message) {
        link::json::Value value;
        std::string error;
        if (!link::json::parse(message.json, value, error)) {
            return;
        }
        if (message.type == "soc_event") {
            AgentEvent event;
            const link::json::Value* body = value.get("event");
            if (body == nullptr || !link::read_event(*body, event)) {
                return;
            }
            NSString* text = AGTString(event.text.c_str());
            const bool sensor = event.kind == EventKind::sensor;
            if (sensor) {
                switch (event.sensor) {
                    case SensorCode::wake_word: text = @"（唤醒词）"; break;
                    case SensorCode::gesture: text = @"（手势）"; break;
                    case SensorCode::threshold:
                        text = [@"（阈值读数）" stringByAppendingString:text];
                        break;
                    case SensorCode::none: break;
                }
            }
            AGTGlassesEvent* object = [[AGTGlassesEvent alloc] initWithKind:AGTGlassesEventInput
                                                                       text:text];
            [object setEventId:event.id taskId:0 error:NO sensor:sensor];
            deliver_glasses(object);
        } else if (message.type == "soc_response") {
            AgentResponse response;
            const link::json::Value* body = value.get("response");
            if (body == nullptr || !link::read_response(*body, response)) {
                return;
            }
            AGTGlassesEvent* object =
                [[AGTGlassesEvent alloc] initWithKind:AGTGlassesEventReply
                                                 text:AGTString(response.text.c_str())];
            [object setEventId:response.event_id
                        taskId:response.task_id
                         error:response.is_error
                        sensor:NO];
            deliver_glasses(object);
        } else if (message.type == "notify_stats") {
            const link::json::Value* apps = value.get("apps");
            if (apps == nullptr || apps->kind != link::json::Value::Kind::array) {
                return;
            }
            std::string text;
            link::json::write(text, *apps);
            deliver_glasses([[AGTGlassesEvent alloc] initWithKind:AGTGlassesEventNotifyStats
                                                             text:AGTString(text.c_str())]);
        } else if (message.type == "soc_action") {
            const link::json::Value* kind = value.get("kind");
            const link::json::Value* payload = value.get("payload");
            if (kind == nullptr) return;
            AGTGlassesEvent* object = [[AGTGlassesEvent alloc]
                initWithKind:AGTGlassesEventAction
                        text:AGTString(payload != nullptr ? payload->str().c_str() : "")];
            [object setActionKind:AGTString(kind->str().c_str())];
            deliver_glasses(object);
        } else if (message.type == "nav_choose") {
            // The wearer picked an alternative (or dismissed the list): hand it
            // to the running phone_maps session, which answers with a route or
            // an ending.
            if (!maps_tool) return;
            link::NavChooseMsg pick;
            if (!link::read_nav_choose(value, pick)) return;
            maps_tool->choose(pick);
        } else if (message.type == "soc_status") {
            const link::json::Value* state = value.get("state");
            const link::json::Value* battery = value.get("battery");
            AGTGlassesEvent* object = [[AGTGlassesEvent alloc]
                initWithKind:AGTGlassesEventStatus
                        text:AGTString(state != nullptr ? state->str().c_str() : "")];
            if (battery != nullptr && battery->kind == link::json::Value::Kind::number) {
                [object setBattery:static_cast<NSInteger>(battery->number)];
            }
            deliver_glasses(object);
        }
    }

    // Picks the glasses to connect to when no address is configured: the
    // ones we paired with, else the first found.
    void follow_discovery() {
        if (!browser || !link_fixed_host.empty() || !browse_changed.exchange(false)) {
            return;
        }
        const std::vector<link::DiscoveredDevice> devices = browser->devices();
        const link::DiscoveredDevice* chosen = nullptr;
        for (const link::DiscoveredDevice& device : devices) {
            if (!device.device_id.empty() && !pairings->secret(device.device_id).empty()) {
                chosen = &device;
                break;
            }
        }
        if (chosen == nullptr && !devices.empty()) {
            chosen = &devices.front();
        }
        if (chosen != nullptr) {
            link->set_target(chosen->host, chosen->port);
        }
    }

    void pump_link() {
        if (!link) {
            return;
        }
        follow_discovery();
        link::LinkMessage message;
        while (link->receive(message)) {
            if (service->handle(message)) {
                continue;
            }
            on_glasses_message(message);
        }
        service->poll();
        // The phone_maps session advances here: adaptive fixes, turn cards and
        // re-plans, all of which push frames to the glasses through the sink.
        if (maps_tool) {
            maps_tool->pump(now_ms());
        }
        deliver_link_status();
    }

    void run() {
        for (;;) {
            std::deque<std::function<void()>> pending;
            bool stop = false;
            {
                std::lock_guard<std::mutex> lock(mutex);
                pending.swap(commands);
                stop = stopping;
                woken = false;
            }
            for (auto& command : pending) {
                @autoreleasepool {
                    command();
                }
            }
            if (stop) {
                core->cancel_turn();
                notify_changes();
                if (service) {
                    service->reset();
                }
                return;
            }
            TickResult result;
            @autoreleasepool {
                pump_link();
                result = core->tick(now_ms());
                notify_changes();
            }
            if (result == TickResult::progress || result == TickResult::error) {
                continue;
            }
            if (service && service->busy()) {
                result = TickResult::waiting;
            }
            // Idle: sleep until an event or command arrives. Waiting: the
            // Claude engine wakes us when a response lands; the short cap
            // keeps stub backends and the wait/approval timeouts moving.
            const auto cap = result == TickResult::idle ? std::chrono::milliseconds(1000)
                                                        : std::chrono::milliseconds(10);
            std::unique_lock<std::mutex> lock(mutex);
            wake.wait_for(lock, cap, [this] { return woken || stopping; });
        }
    }
};

#pragma mark - AGTAgent

@implementation AGTAgent {
    AGTAgentConfiguration* _configuration;
    std::unique_ptr<AGTEngine> _engine;
    BOOL _running;
    AGTLinkStatus* _linkStatus;
}

- (AGTLinkStatus*)linkStatus {
    return _linkStatus ?: [[AGTLinkStatus alloc] initOff];
}

- (void)setLinkStatusFromEngine:(AGTLinkStatus*)status {
    _linkStatus = status;
}

+ (NSUInteger)maxImages {
    return kMaxImages;
}

+ (NSUInteger)maxImageBytes {
    return kMaxImageBytes;
}

+ (NSUInteger)maxMessageBytes {
    return agent::kTextCapacity - 1;
}

- (instancetype)initWithConfiguration:(AGTAgentConfiguration*)configuration {
    if ((self = [super init])) {
        _configuration = configuration;
        _backendDescription = @"";
        _routerDescription = @"";
    }
    return self;
}

- (void)dealloc {
    [self stop];
}

- (void)setDelegate:(id<AGTAgentDelegate>)delegate {
    _delegate = delegate;
    if (_engine) {
        _engine->trace_enabled = [delegate respondsToSelector:@selector(agent:didTrace:)];
    }
}

- (BOOL)start:(NSError**)error {
    if (_running) {
        return YES;
    }
    auto engine = std::make_unique<AGTEngine>();
    AGTEngine* raw = engine.get();
    engine->owner = self;
    engine->trace_enabled = [_delegate respondsToSelector:@selector(agent:didTrace:)];

    if (_configuration.databasePath.length > 0) {
        if (engine->sqlite_store.open(_configuration.databasePath.fileSystemRepresentation)) {
            engine->snapshots = &engine->sqlite_store;
            engine->memory = &engine->sqlite_store;
        } else {
            _storageWarning = [NSString
                stringWithFormat:@"无法打开数据库，任务仅保存在内存中：%s",
                                 engine->sqlite_store.last_error().c_str()];
        }
    }

    IInferenceEngine* inference = &engine->stub_inference;
    std::uint32_t wait_timeout_ms = _configuration.waitTimeoutMs;
    const BOOL openai_api = _configuration.api == AGTModelAPIOpenAICompatible;
    const BOOL has_model = _configuration.apiKey.length > 0 ||
                           (openai_api && !_configuration.requiresAPIKey &&
                            _configuration.baseURL.length > 0);
    const std::string api_key = (_configuration.apiKey ?: @"").UTF8String;
    const std::string model = (_configuration.model ?: @"").UTF8String;
    const std::string base_url = (_configuration.baseURL ?: @"").UTF8String;
    const std::string router_model = _configuration.routerModel.length > 0
                                         ? _configuration.routerModel.UTF8String
                                         : model;
    // Builds the configured provider's engine and router; called twice when
    // the glasses link is on (the glasses get their own pair).
    auto make_engine = [&](bool per_request_tools,
                           bool serving) -> std::unique_ptr<IInferenceEngine> {
        if (openai_api) {
            agent::openai::ChatConfig config;
            config.api_key = api_key;
            config.base_url = base_url;
            config.model = model;
            config.vision = _configuration.supportsVision;
            config.per_request_tools = per_request_tools;
            config.boundaries = agent::link::boundary_prompt(agent::link::phone_capabilities());
            auto engine_ptr = std::make_unique<agent::apple::AppleOpenAIInferenceEngine>(
                config, [raw] { raw->signal(); });
            if (serving) {
                engine_ptr->set_image_lookup(
                    agent::link::link_image_lookup(engine->serve_images));
            } else {
                engine_ptr->set_image_lookup(
                    [raw](std::uint32_t event_id) { return raw->images.get(event_id); });
            }
            return engine_ptr;
        }
        agent::claude::ClaudeConfig config;
        config.api_key = api_key;
        if (!model.empty()) config.model = model;
        if (!base_url.empty()) config.base_url = base_url;
        config.per_request_tools = per_request_tools;
        config.boundaries = agent::link::boundary_prompt(agent::link::phone_capabilities());
        auto engine_ptr = std::make_unique<agent::apple::AppleClaudeInferenceEngine>(
            config, [raw] { raw->signal(); });
        if (serving) {
            engine_ptr->set_image_lookup(
                agent::link::link_image_lookup(engine->serve_images));
        } else {
            engine_ptr->set_image_lookup(
                [raw](std::uint32_t event_id) { return raw->images.get(event_id); });
        }
        return engine_ptr;
    };
    auto make_router = [&]() -> std::unique_ptr<agent::apple::AppleModelTaskRouter> {
        if (openai_api) {
            agent::openai::RouterChatConfig config;
            config.api_key = api_key;
            config.base_url = base_url;
            config.model = router_model;
            return std::make_unique<agent::apple::AppleModelTaskRouter>(
                config, [raw] { raw->signal(); });
        }
        agent::claude::RouterConfig config;
        config.api_key = api_key;
        if (!base_url.empty()) config.base_url = base_url;
        if (_configuration.routerModel.length > 0) config.model = router_model;
        return std::make_unique<agent::apple::AppleModelTaskRouter>(config,
                                                                    [raw] { raw->signal(); });
    };
    NSString* provider = _configuration.providerName.length > 0 ? _configuration.providerName
                                                                : (openai_api ? @"OpenAI 兼容" : @"Claude");
    if (has_model) {
        auto main_engine = make_engine(false, false);
        if (openai_api) {
            engine->openai_inference.reset(
                static_cast<agent::apple::AppleOpenAIInferenceEngine*>(main_engine.release()));
            inference = engine->openai_inference.get();
            _supportsImages = _configuration.supportsVision;
        } else {
            engine->claude_inference.reset(
                static_cast<agent::apple::AppleClaudeInferenceEngine*>(main_engine.release()));
            inference = engine->claude_inference.get();
            _supportsImages = YES;
        }
        engine->claude_router = make_router();
        if (wait_timeout_ms == 0) {
            wait_timeout_ms = 90000;
        }
        _backendDescription = [NSString stringWithFormat:@"%@ (%s)", provider, model.c_str()];
        _routerDescription = [NSString stringWithFormat:@"模型路由（%s）", router_model.c_str()];
    } else {
        if (wait_timeout_ms == 0) {
            wait_timeout_ms = 2000;
        }
        _backendDescription = @"离线 Stub（未配置 API Key）";
        _routerDescription = @"规则路由（离线）";
    }

    // The phone_maps tool: the maps SDKs are only built when a key is
    // configured, so with no key the tool's calls answer "phone maps
    // unavailable" and the glasses' served context does not offer it (the
    // phone's own catalog lists it either way, as the capability list does
    // for the other tools). Created before the link block, whose
    // PhoneContextEngine also offers it; the origin comes from the phone's
    // own fix, which picks the provider's region too (AMap in China, Google
    // elsewhere).
    {
        const std::string amap_key = (_configuration.amapKey ?: @"").UTF8String;
        const std::string google_key = (_configuration.googleMapsKey ?: @"").UTF8String;
        if (!amap_key.empty() || !google_key.empty()) {
            engine->phone_maps = std::make_unique<agent::apple::PhoneMaps>(amap_key, google_key);
            engine->maps_tool = std::make_unique<agent::link::PhoneMapsTool>(
                engine->phone_maps->service, [raw](const std::string& frame) { raw->send_frame(frame); },
                [] {
                    // The session's origin, region and cadence all come from the
                    // phone's own fix (map_service.hpp PhoneMapsTool::PhoneFix).
                    const agent::apple::PhoneSensors::LastFix fix =
                        agent::apple::shared_phone_sensors().last_fix();
                    return agent::link::PhoneMapsTool::PhoneFix{fix.lat, fix.lon, fix.heading_deg, fix.speed_kmh,
                                                                fix.has_position};
                });
            engine->tools.set_maps(engine->maps_tool.get());
        }
    }

    // Glasses link: the phone serves their routing and inference.
    if (_configuration.linkEnabled) {
        if (has_model) {
            engine->serve_engine = make_engine(true, true);
            engine->serve_router = make_router();
            IInferenceEngine* serving = engine->serve_engine.get();
            engine->serve_error = [serving, openai_api]() -> std::string {
                if (openai_api) {
                    return static_cast<agent::apple::AppleOpenAIInferenceEngine*>(serving)->last_error();
                }
                return static_cast<agent::apple::AppleClaudeInferenceEngine*>(serving)->last_error();
            };
        } else {
            engine->serve_engine = std::make_unique<linux_port::StubInferenceEngine>();
            engine->serve_router = std::make_unique<linux_port::StubTaskRouter>();
        }
        if (_configuration.linkStatePath.length > 0) {
            engine->pairings = std::make_unique<agent::link::FilePairingStore>(
                _configuration.linkStatePath.fileSystemRepresentation);
        } else {
            engine->pairings = std::make_unique<agent::link::MemoryPairingStore>();
        }
        agent::link::LinkConfig link_config;
        link_config.role = agent::link::LinkRole::phone;
        link_config.device_id = _configuration.deviceId.length > 0
                                    ? _configuration.deviceId.UTF8String
                                    : "phone-" + agent::link::random_hex(6);
        link_config.device_name = (_configuration.deviceName ?: @"iPhone").UTF8String;
        link_config.host = (_configuration.linkHost ?: @"").UTF8String;
        link_config.port = _configuration.linkPort != 0 ? _configuration.linkPort
                                                        : agent::link::kDefaultPort;
        link_config.pair_code = (_configuration.linkPairCode ?: @"").UTF8String;
        link_config.pairings = engine->pairings.get();
        link_config.on_activity = [raw] { raw->signal(); };
        engine->link_enabled = true;
        engine->link_fixed_host = link_config.host;
        engine->link_port = link_config.port;
        engine->link = std::make_unique<agent::link::LinkEndpoint>(link_config);
        engine->serve_context = std::make_unique<agent::link::PhoneContextEngine>(
            *engine->serve_engine, agent::apple::shared_phone_sensors(),
            [](const std::string& note) { NSLog(@"[phone-context] %@", AGTString(note.c_str())); });
        // Start the sensors with the link, so the first request already has a
        // place (iOS asks for permission now, not mid-request).
        engine->serve_context->set_lookup(&agent::apple::shared_phone_lookup());
        engine->serve_context->set_apps(&agent::apple::shared_phone_apps());
        if (engine->maps_tool) engine->serve_context->set_maps(engine->maps_tool.get());
        agent::link::PhoneSnapshot warmup;
        agent::apple::shared_phone_sensors().read(warmup);
        engine->service = std::make_unique<agent::link::LinkService>(
            *engine->link, *engine->serve_router, *engine->serve_context, engine->serve_error,
            &engine->serve_images);
    }

    engine->rules.configure(MakeSensorRuleConfig(_configuration.sensorRules));

    // Verdicts come from the capability list; the one setting is whether
    // copying to the clipboard waits for a yes.
    engine->policy.set_confirm(agent::link::kClipboardTool, _configuration.confirmClipboard);

    agent::ContextBudget budget;
    budget.max_tokens = 2048;
    engine->core = std::make_unique<agent::AgentCore>(
        engine->events, *engine->snapshots,
        engine->claude_router ? static_cast<agent::ITaskRouter&>(*engine->claude_router)
                              : static_cast<agent::ITaskRouter&>(engine->router),
        *engine->memory,
        engine->token_counter, &engine->compressor, engine->rules, *engine, inference,
        &engine->network, &engine->tools, budget,
        agent::AgentTimeouts{wait_timeout_ms, _configuration.approvalTimeoutMs},
        agent::AgentLimits{}, &engine->policy);
    engine->core->set_tracer(engine.get());
    engine->core->set_memory_tools(_configuration.memoryTools);

    if (engine->claude_inference || engine->openai_inference) {
        agent::ToolCatalog catalog;
        if (!engine->core->model_tool_catalog(catalog)) {
            if (error) *error = AGTMakeError(AGTAgentErrorStartup, @"无法读取工具目录");
            return NO;
        }
        if (engine->claude_inference) {
            engine->claude_inference->set_tools(agent::claude::tools_from_catalog(catalog));
        } else {
            engine->openai_inference->set_tools(agent::claude::tools_from_catalog(catalog));
        }
    }
    // The thread is not running yet, so this call is the core's only user.
    if (!engine->core->restore_active_task()) {
        if (error) *error = AGTMakeError(AGTAgentErrorStartup, @"无法恢复上次的活动任务");
        return NO;
    }

    // Device self-test of phone_lookup without a model (docs/testing.md):
    // -phoneLookupProbe "calendar week;reminders;contacts 林;device" logs each
    // answer now and again after 20 s (time to answer permission prompts).
    if (NSString* probe = [[NSUserDefaults standardUserDefaults] stringForKey:@"phoneLookupProbe"];
        probe.length > 0) {
        NSArray<NSString*>* queries = [probe componentsSeparatedByString:@";"];
        for (int64_t delay : {int64_t{1}, int64_t{20}}) {
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delay * static_cast<int64_t>(NSEC_PER_SEC)),
                           dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                               for (NSString* q in queries) {
                                   const std::string arg = q.UTF8String ?: "";
                                   const std::string answer = agent::link::run_phone_lookup(
                                       agent::apple::shared_phone_lookup(), arg, agent::Text{}.capacity());
                                   NSLog(@"[phone-lookup] %@ -> %@", q, AGTString(answer.c_str()));
                               }
                           });
        }
    }

    if (engine->link) {
        std::string link_error;
        if (!engine->link->start(link_error)) {
            _linkWarning = AGTString(link_error.c_str());
            engine->service.reset();
            engine->link.reset();
        } else if (engine->link_fixed_host.empty()) {
            engine->browser = std::make_unique<agent::link::LinkBrowser>();
            if (!engine->browser->start(
                    [raw] {
                        raw->browse_changed = true;
                        raw->signal();
                    },
                    link_error)) {
                _linkWarning = AGTString(link_error.c_str());
                engine->browser.reset();
            }
        }
    }

    _engine = std::move(engine);
    _engine->thread = std::thread([raw] { raw->run(); });
    _running = YES;
    return YES;
}

- (void)stop {
    if (!_running) {
        return;
    }
    _running = NO;
    {
        std::lock_guard<std::mutex> lock(_engine->mutex);
        _engine->stopping = true;
    }
    _engine->wake.notify_one();
    if (_engine->thread.joinable()) {
        _engine->thread.join();
    }
    if (_engine->browser) {
        _engine->browser->stop();
    }
    if (_engine->link) {
        _engine->link->stop();
    }
    _engine.reset();
    _linkStatus = nil;
}

- (uint32_t)enqueue:(agent::AgentEvent&)event error:(NSError**)error {
    return [self enqueue:event images:{} error:error];
}

- (uint32_t)enqueue:(agent::AgentEvent&)event
             images:(std::vector<agent::claude::ImageInput>)images
              error:(NSError**)error {
    if (!_running) {
        if (error) *error = AGTMakeError(AGTAgentErrorNotRunning, @"Agent 尚未启动");
        return 0;
    }
    event.id = _engine->next_event_id.fetch_add(1);
    event.timestamp_ms = AGTWallClockMs();
    // Stored before the event is visible, so its first request finds them.
    const bool has_images = !images.empty();
    if (has_images) {
        _engine->images.put(event.id, std::move(images));
    }
    if (!_engine->events.try_push(event)) {
        if (has_images) _engine->images.remove(event.id);
        if (error) *error = AGTMakeError(AGTAgentErrorQueueFull, @"事件队列已满，请稍后再试");
        return 0;
    }
    _engine->signal();
    return event.id;
}

- (uint32_t)sendText:(NSString*)text options:(AGTSendOptions*)options error:(NSError**)error {
    return [self sendText:text images:nil options:options error:error];
}

// JPEG or PNG by signature; other formats are rejected rather than guessed.
static const char* AGTImageMediaType(NSData* data) {
    const auto* bytes = static_cast<const unsigned char*>(data.bytes);
    if (data.length >= 3 && bytes[0] == 0xFF && bytes[1] == 0xD8 && bytes[2] == 0xFF) {
        return "image/jpeg";
    }
    static const unsigned char png[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    if (data.length >= 8 && std::memcmp(bytes, png, 8) == 0) {
        return "image/png";
    }
    return nullptr;
}

- (uint32_t)sendText:(NSString*)text
              images:(NSArray<NSData*>*)images
             options:(AGTSendOptions*)options
               error:(NSError**)error {
    std::vector<agent::claude::ImageInput> inputs;
    if (images.count > kMaxImages) {
        if (error) {
            *error = AGTMakeError(AGTAgentErrorBadImage,
                                  [NSString stringWithFormat:@"最多 %zu 张图片", kMaxImages]);
        }
        return 0;
    }
    for (NSData* data in images) {
        const char* media_type = AGTImageMediaType(data);
        if (media_type == nullptr || data.length > kMaxImageBytes) {
            if (error) {
                *error = AGTMakeError(AGTAgentErrorBadImage,
                                      media_type == nullptr ? @"只支持 JPEG 或 PNG 图片"
                                                            : @"图片过大");
            }
            return 0;
        }
        NSString* encoded = [data base64EncodedStringWithOptions:0];
        inputs.push_back({media_type, encoded.UTF8String});
    }
    NSString* trimmed =
        [text stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    if (trimmed.length == 0) {
        if (error) *error = AGTMakeError(AGTAgentErrorEmptyText, @"消息为空");
        return 0;
    }
    const char* utf8 = trimmed.UTF8String;
    const std::size_t length = std::strlen(utf8);
    agent::AgentEvent event;
    event.kind = agent::EventKind::user_text;
    if (!event.text.assign(utf8, length)) {
        if (error) {
            *error = AGTMakeError(
                AGTAgentErrorTextTooLong,
                [NSString stringWithFormat:@"消息过长（%zu/%lu 字节）", length,
                                           (unsigned long)AGTAgent.maxMessageBytes]);
        }
        return 0;
    }
    if (options != nil) {
        switch (options.route) {
            case AGTRouteAutomatic: break;
            case AGTRouteNewTask:
                event.task_route_hint = agent::TaskRouteHint::new_task;
                break;
            case AGTRouteResumeTask:
                event.task_route_hint = agent::TaskRouteHint::resume_task;
                event.requested_task_id = options.taskId;
                break;
        }
        if (options.important) {
            event.importance = 2;
            event.protected_fact = true;
            event.retention = agent::RetentionPolicy::archive_allowed;
        }
        if (options.archive) {
            event.retention = agent::RetentionPolicy::archive_allowed;
        }
        event.search_archive = options.searchArchive;
    }
    return [self enqueue:event images:std::move(inputs) error:error];
}

- (uint32_t)sendSensor:(AGTSensor)sensor value:(NSString*)value error:(NSError**)error {
    agent::AgentEvent event;
    event.kind = agent::EventKind::sensor;
    switch (sensor) {
        case AGTSensorWakeWord: event.sensor = agent::SensorCode::wake_word; break;
        case AGTSensorGesture: event.sensor = agent::SensorCode::gesture; break;
        case AGTSensorThreshold: event.sensor = agent::SensorCode::threshold; break;
    }
    if (value.length > 0 && !event.text.assign(value.UTF8String)) {
        if (error) *error = AGTMakeError(AGTAgentErrorTextTooLong, @"传感器数值过长");
        return 0;
    }
    return [self enqueue:event error:error];
}

- (void)updateSensorRules:(AGTSensorRules*)rules {
    _configuration.sensorRules = rules;
    if (!_running) return;
    AGTEngine* engine = _engine.get();
    const SensorRuleConfig config = MakeSensorRuleConfig(rules);
    engine->post([engine, config] { engine->rules.configure(config); });
}

- (void)resolveApproval:(BOOL)approved {
    if (!_running) return;
    AGTEngine* engine = _engine.get();
    engine->post([engine, approved] { engine->core->resolve_approval(approved); });
}

- (void)resolveApprovalForEvent:(uint32_t)eventId approved:(BOOL)approved {
    if (!_running) return;
    AGTEngine* engine = _engine.get();
    engine->post([engine, eventId, approved] {
        engine->core->resolve_approval(eventId, approved);
    });
}

- (BOOL)sendNotifyRulesToGlasses:(NSString*)rulesJSON {
    if (!_running || !_engine->link) return NO;
    agent::link::json::Value value;
    std::string error;
    agent::link::NotifyRules rules = agent::link::NotifyRules::defaults();
    if (!agent::link::json::parse((rulesJSON ?: @"").UTF8String ?: "", value, error) ||
        !agent::link::read_notify_rules(value, rules)) {
        return NO;
    }
    return _engine->link->send(agent::link::notify_rules_frame(rules));
}

- (BOOL)sendWorkoutToGlasses:(AGTWorkoutFrame*)frame {
    if (!_running || !_engine->link || frame == nil) return NO;
    agent::link::WorkoutMsg m;
    switch (frame.state) {
        case AGTWorkoutStateStart: m.state = agent::link::WorkoutState::start; break;
        case AGTWorkoutStateRun: m.state = agent::link::WorkoutState::run; break;
        case AGTWorkoutStatePause: m.state = agent::link::WorkoutState::pause; break;
        case AGTWorkoutStateEnd: m.state = agent::link::WorkoutState::end; break;
    }
    m.seconds = static_cast<int>(std::max<NSInteger>(0, frame.seconds));
    m.meters = std::max(0.0, frame.meters);
    m.pace_s = static_cast<int>(std::max<NSInteger>(0, frame.paceSeconds));
    m.avg_pace_s = static_cast<int>(std::max<NSInteger>(0, frame.averagePaceSeconds));
    m.hr = static_cast<int>(std::max<NSInteger>(0, frame.heartRate));
    m.hr_age_s = static_cast<int>(std::max<NSInteger>(0, frame.heartRateAge));
    m.max_hr = static_cast<int>(frame.maxHeartRate);
    switch (frame.backdrop) {
        case AGTRunBackdropData: m.view = agent::link::RunBackdrop::data; break;
        case AGTRunBackdropNav: m.view = agent::link::RunBackdrop::nav; break;
        case AGTRunBackdropMap: m.view = agent::link::RunBackdrop::map; break;
    }
    m.sport = frame.sport == AGTWorkoutSportRide ? agent::link::WorkoutSport::ride : agent::link::WorkoutSport::run;
    return _engine->link->send(agent::link::workout_frame(m));
}

- (BOOL)sendNavGuideToGlasses:(AGTNavGuide*)guide {
    if (!_running || !_engine->link || guide == nil) return NO;
    agent::link::NavGuideMsg g;
    g.turn = guide.turn.length > 0 ? std::string(guide.turn.UTF8String) : std::string("straight");
    g.meters = static_cast<int>(guide.meters);
    g.street = guide.street.length > 0 ? std::string(guide.street.UTF8String) : std::string();
    g.dest = guide.destination.length > 0 ? std::string(guide.destination.UTF8String) : std::string();
    g.remain_meters = static_cast<int>(guide.remainingMeters);
    g.remain_seconds = static_cast<int>(guide.remainingSeconds);
    g.source = guide.source.length > 0 ? std::string(guide.source.UTF8String) : std::string();
    g.active = guide.active;
    return _engine->link->send(agent::link::nav_guide_frame(g));
}

- (BOOL)sendTextToGlasses:(NSString*)text {
    if (!_running || !_engine->link) return NO;
    NSString* trimmed =
        [text stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    const char* utf8 = trimmed.UTF8String;
    if (utf8 == nullptr || *utf8 == '\0' || std::strlen(utf8) > AGTAgent.maxMessageBytes) {
        return NO;
    }
    return _engine->link->send(agent::link::soc_input_frame("text", utf8));
}

- (BOOL)sendSensorToGlasses:(AGTSensor)sensor value:(NSString*)value {
    if (!_running || !_engine->link) return NO;
    const char* kind = sensor == AGTSensorWakeWord  ? "wake_word"
                       : sensor == AGTSensorGesture ? "gesture"
                                                    : "threshold";
    return _engine->link->send(agent::link::soc_input_frame(kind, (value ?: @"").UTF8String));
}

- (void)pairGlassesWithCode:(NSString*)code {
    if (!_running || !_engine->link) return;
    NSString* digits =
        [code stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    _engine->link->set_pair_code(digits.UTF8String);
}

- (void)forgetGlasses {
    if (!_running || !_engine->link) return;
    AGTEngine* engine = _engine.get();
    engine->post([engine] {
        const std::string peer = engine->link->status().peer_id;
        engine->link->forget(peer.empty() ? engine->last_peer_id : peer);
    });
}

- (void)cancelTurn {
    if (!_running) return;
    AGTEngine* engine = _engine.get();
    engine->post([engine] { engine->core->cancel_turn(); });
}

- (void)fetchTasks:(void (^)(NSArray<AGTTask*>*))completion {
    if (!_running) {
        dispatch_async(dispatch_get_main_queue(), ^{ completion(@[]); });
        return;
    }
    AGTEngine* engine = _engine.get();
    void (^done)(NSArray<AGTTask*>*) = [completion copy];
    engine->post([engine, done] {
        NSMutableArray<AGTTask*>* tasks = [NSMutableArray array];
        const agent::TaskStack& stack = engine->core->tasks();
        if (stack.has_active_task()) {
            [tasks addObject:[[AGTTask alloc] initWithSnapshot:stack.active_task() active:YES]];
        }
        agent::TaskSnapshotList list;
        if (engine->snapshots->list_suspended(list)) {
            for (std::size_t i = 0; i < list.count && i < list.items.size(); ++i) {
                [tasks addObject:[[AGTTask alloc] initWithSnapshot:list.items[i] active:NO]];
            }
        }
        NSArray<AGTTask*>* result = [tasks copy];
        dispatch_async(dispatch_get_main_queue(), ^{ done(result); });
    });
}

- (void)eraseTask:(uint32_t)taskId completion:(void (^)(BOOL))completion {
    if (!_running) {
        if (completion) dispatch_async(dispatch_get_main_queue(), ^{ completion(NO); });
        return;
    }
    AGTEngine* engine = _engine.get();
    void (^done)(BOOL) = [completion copy];
    engine->post([engine, taskId, done] {
        const BOOL ok = engine->core->erase_task(taskId);
        if (done) dispatch_async(dispatch_get_main_queue(), ^{ done(ok); });
    });
}

@end
