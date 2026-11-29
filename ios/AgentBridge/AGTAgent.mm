#import "AGTAgent.h"

#include "agent/agent_core.hpp"
#include "apple_claude_inference.hpp"
#include "apple_claude_router.hpp"
#include "linux_adapters.hpp"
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
        _apiKey = @"";
        _model = @"claude-opus-5-5";
        _routerModel = @"claude-haiku-5-5";
        _baseURL = @"https://api.anthropic.com";
        _confirmClipboard = YES;
        _memoryTools = YES;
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

@implementation AGTToolCall
- (instancetype)initWithRequest:(const agent::ToolRequest&)request {
    if ((self = [super init])) {
        _name = AGTString(request.name.c_str());
        _arguments = AGTString(request.args.c_str());
    }
    return self;
}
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
    bool describe(ToolCatalog& catalog) noexcept override {
        catalog = ToolCatalog{};
        struct Entry {
            const char* name;
            const char* description;
            const char* hint;
            bool user_only;
        };
        static const Entry kTools[] = {
            {"current_time", "Read the device's current local date, time and time zone.",
             "Unused; pass an empty string.", false},
            {"device_info", "Read the device model, OS version, power and thermal state.",
             "Unused; pass an empty string.", false},
            {"copy_to_clipboard", "Copy text to the device clipboard so the user can paste it.",
             "The exact text to copy.", false},
            {"echo", "Echo the given text back on the device screen.",
             "The exact text to echo.", false},
            {"sensor_alert", "Raise a sensor alert on the device.", "The sensor reading.", true},
        };
        for (const Entry& entry : kTools) {
            ToolDescriptor& tool = catalog.items[catalog.count];
            if (!tool.name.assign(entry.name) || !tool.description.assign(entry.description) ||
                !tool.arg_hint.assign(entry.hint)) {
                return false;
            }
            tool.user_only = entry.user_only;
            ++catalog.count;
        }
        return true;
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

private:
    struct Slot {
        RequestId id = 0;
        Text result;
    };

    static bool run(const ToolRequest& request, std::string& result) {
        @autoreleasepool {
            const std::string args(request.args.c_str(), request.args.size());
            if (request.name.equals("current_time")) {
                NSDateFormatter* formatter = [[NSDateFormatter alloc] init];
                formatter.locale = [NSLocale currentLocale];
                formatter.dateFormat = @"yyyy-MM-dd EEEE HH:mm:ss zzzz";
                result = [formatter stringFromDate:[NSDate date]].UTF8String ?: "";
                return true;
            }
            if (request.name.equals("device_info")) {
                char machine[64] = {};
                std::size_t size = sizeof(machine) - 1;
                if (sysctlbyname("hw.machine", machine, &size, nullptr, 0) != 0) {
                    machine[0] = '\0';
                }
                NSProcessInfo* info = [NSProcessInfo processInfo];
                static const char* kThermal[] = {"nominal", "fair", "serious", "critical"};
                const NSInteger thermal = info.thermalState;
                result = std::string("model ") + machine + ", " +
                         (info.operatingSystemVersionString.UTF8String ?: "") +
                         ", low power " + (info.lowPowerModeEnabled ? "on" : "off") +
                         ", thermal " + (thermal >= 0 && thermal < 4 ? kThermal[thermal] : "?");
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
            return false;
        }
    }

    std::array<Slot, 4> slots_{};
    RequestId next_id_ = 0;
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
    // With an API key a small model routes each message (see start:).
    std::unique_ptr<apple::AppleClaudeTaskRouter> claude_router;
    linux_port::ApproxTokenCounter token_counter;
    linux_port::BoundedExtractiveCompressor compressor;
    IOSSensorRules rules;
    linux_port::StubInferenceEngine stub_inference;
    // Declared before the engine whose lookup reads it.
    ImageAttachmentStore images;
    std::unique_ptr<apple::AppleClaudeInferenceEngine> claude_inference;
    linux_port::LoopbackNetworkClient network;
    IOSToolExecutor tools;
    linux_port::StaticToolPolicy policy;
    std::unique_ptr<AgentCore> core;

    std::thread thread;
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<std::function<void()>> commands;
    bool woken = false;
    bool stopping = false;
    std::atomic<std::uint32_t> next_event_id{1};
    std::chrono::steady_clock::time_point epoch = std::chrono::steady_clock::now();

    AgentState last_state = AgentState::idle;
    bool approval_notified = false;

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
        const ToolRequest* pending = core->pending_approval();
        if (pending == nullptr) {
            approval_notified = false;
        } else if (!approval_notified) {
            approval_notified = true;
            AGTToolCall* call = [[AGTToolCall alloc] initWithRequest:*pending];
            deliver(^(AGTAgent* agent) {
                [agent.delegate agent:agent didRequestApproval:call];
            });
        }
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
                return;
            }
            TickResult result;
            @autoreleasepool {
                result = core->tick(now_ms());
                notify_changes();
            }
            if (result == TickResult::progress || result == TickResult::error) {
                continue;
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
    if (_configuration.apiKey.length > 0) {
        agent::claude::ClaudeConfig config;
        config.api_key = _configuration.apiKey.UTF8String;
        if (_configuration.model.length > 0) {
            config.model = _configuration.model.UTF8String;
        }
        if (_configuration.baseURL.length > 0) {
            config.base_url = _configuration.baseURL.UTF8String;
        }
        engine->claude_inference = std::make_unique<agent::apple::AppleClaudeInferenceEngine>(
            config, [raw] { raw->signal(); });
        agent::claude::RouterConfig router_config;
        router_config.api_key = config.api_key;
        router_config.base_url = config.base_url;
        if (_configuration.routerModel.length > 0) {
            router_config.model = _configuration.routerModel.UTF8String;
        }
        engine->claude_router = std::make_unique<agent::apple::AppleClaudeTaskRouter>(
            router_config, [raw] { raw->signal(); });
        engine->claude_inference->set_image_lookup(
            [raw](std::uint32_t event_id) { return raw->images.get(event_id); });
        inference = engine->claude_inference.get();
        _supportsImages = YES;
        if (wait_timeout_ms == 0) {
            wait_timeout_ms = 90000;
        }
        _backendDescription = [NSString stringWithFormat:@"Claude (%s)", config.model.c_str()];
        _routerDescription = [NSString stringWithFormat:@"模型路由（%s）", router_config.model.c_str()];
    } else {
        if (wait_timeout_ms == 0) {
            wait_timeout_ms = 2000;
        }
        _backendDescription = @"离线 Stub（未配置 API Key）";
        _routerDescription = @"规则路由（离线）";
    }

    engine->rules.configure(MakeSensorRuleConfig(_configuration.sensorRules));

    using agent::ToolVerdict;
    engine->policy.set("current_time", ToolVerdict::allow);
    engine->policy.set("device_info", ToolVerdict::allow);
    engine->policy.set("copy_to_clipboard",
                       _configuration.confirmClipboard ? ToolVerdict::ask : ToolVerdict::allow);
    engine->policy.set("echo", ToolVerdict::allow);
    engine->policy.set("sensor_alert", ToolVerdict::allow);
    engine->policy.set(agent::kRememberFactTool, ToolVerdict::allow);
    engine->policy.set(agent::kInvalidateFactTool, ToolVerdict::allow);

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

    if (engine->claude_inference) {
        agent::ToolCatalog catalog;
        if (!engine->core->model_tool_catalog(catalog)) {
            if (error) *error = AGTMakeError(AGTAgentErrorStartup, @"无法读取工具目录");
            return NO;
        }
        engine->claude_inference->set_tools(agent::claude::tools_from_catalog(catalog));
    }
    // The thread is not running yet, so this call is the core's only user.
    if (!engine->core->restore_active_task()) {
        if (error) *error = AGTMakeError(AGTAgentErrorStartup, @"无法恢复上次的活动任务");
        return NO;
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
    _engine.reset();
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
