#include "android_agent.hpp"

#include "capabilities.hpp"
// claude::ImageInput lives here; agent_llm is always built, with or without
// libcurl, so the image store has it even when WANYI_WITH_HTTP is off.
#include "claude_messages.hpp"
#include "link_codec.hpp"
#include "link_crypto.hpp"
#include "link_rpc.hpp"
#include "linux_adapters.hpp"
#include "notify_filter.hpp"
#include "pairing_store.hpp"

#if WANYI_WITH_HTTP
#include "claude_inference.hpp"
#include "http_router.hpp"
#include "openai_inference.hpp"
#endif
#if WANYI_WITH_SQLITE
#include "sqlite_store.hpp"
#endif

#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace agent::android_app {
namespace {

std::uint64_t wall_clock_ms() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
}

// Largest prefix of text that fits, ending on a UTF-8 boundary.
void assign_truncated(Text& out, const std::string& text) {
    std::size_t cut = text.size();
    if (cut > out.capacity()) {
        cut = out.capacity();
        while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) {
            --cut;
        }
    }
    out.assign(text.data(), cut);
}

AgentStateUi map_state(AgentState state) {
    switch (state) {
        case AgentState::waiting_task_route: return AgentStateUi::routing;
        case AgentState::waiting_compression: return AgentStateUi::compressing;
        case AgentState::waiting_inference: return AgentStateUi::inferring;
        case AgentState::waiting_network: return AgentStateUi::network;
        case AgentState::waiting_tool: return AgentStateUi::running_tool;
        case AgentState::waiting_approval: return AgentStateUi::awaiting_approval;
        case AgentState::waiting_sub_agent: return AgentStateUi::running_tool;
        case AgentState::idle: break;
    }
    return AgentStateUi::idle;
}

LinkStateUi map_link_state(link::LinkState state, bool enabled) {
    using link::LinkState;
    switch (state) {
        case LinkState::listening:
        case LinkState::idle: return enabled ? LinkStateUi::searching : LinkStateUi::off;
        case LinkState::connecting:
        case LinkState::handshaking: return LinkStateUi::connecting;
        case LinkState::pairing_required: return LinkStateUi::pairing_required;
        case LinkState::connected: return LinkStateUi::connected;
        case LinkState::retry_wait: return LinkStateUi::retrying;
        case LinkState::stopped: break;
    }
    return LinkStateUi::off;
}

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

// Images of recent events, for the engine's lookup on the core thread while
// the app thread adds new ones. Bounded: the oldest event's images go once a
// few newer messages carry images.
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

struct SensorRuleConfig {
    Text wake_reply;
    Text gesture_reply;
    double limit = std::nan("");
    bool above = true;
};

SensorRuleConfig make_sensor_rule_config(const SensorRules& rules) {
    SensorRuleConfig config;
    config.wake_reply.assign_prefix(rules.wake_reply.c_str(), rules.wake_reply.size());
    config.gesture_reply.assign_prefix(rules.gesture_reply.c_str(),
                                       rules.gesture_reply.size());
    config.limit = rules.threshold_limit;
    config.above = rules.alert_above;
    return config;
}

// Configurable local rules for sensor events. Only the core thread calls
// configure() and evaluate().
class SensorRuleEngine final : public IRuleEngine {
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
            return decision.tool_name.assign("sensor_alert") &&
                   decision.tool_args.assign(text);
        }
        const bool alert = config_.above ? reading > config_.limit : reading < config_.limit;
        if (!alert) {
            std::snprintf(line, sizeof(line), "读数 %g 正常（阈值 %g）", reading,
                          config_.limit);
            return decision.text.assign(line);
        }
        std::snprintf(line, sizeof(line), "读数 %g %s阈值 %g", reading,
                      config_.above ? "高于" : "低于", config_.limit);
        decision.kind = DecisionKind::call_tool;
        return decision.tool_name.assign("sensor_alert") &&
               decision.tool_args.assign(line);
    }

    SensorRuleConfig config_;
};

// Device tools. All synchronous and bounded; the data sources are injected
// (IPhoneLookup / IPhoneSensors, so the JNI shim answers calendar, contacts,
// location and activity with Android APIs). The clipboard write is the app's:
// the tool reports success and the shim copies the text.
class DeviceToolExecutor final : public ISystemToolExecutor {
public:
    bool describe(ToolCatalog& catalog) noexcept override {
        return build_tool_catalog(link::phone_capabilities(), catalog);
    }

    void set_lookup(link::IPhoneLookup* lookup) noexcept { lookup_ = lookup; }
    void set_apps(link::IPhoneApps* apps) noexcept { apps_ = apps; }
    void set_sensors(link::IPhoneSensors* sensors) noexcept { sensors_ = sensors; }
    void set_maps(link::PhoneMapsTool* maps) noexcept { maps_ = maps; }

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
        assign_truncated(slot->result, result);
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

    bool run(const ToolRequest& request, std::string& result) const {
        const std::string args(request.args.c_str(), request.args.size());
        if (request.name.equals(link::kCurrentTimeTool)) {
            result = local_time_text();
            return true;
        }
        if (request.name.equals(link::kPhoneLookupTool)) {
            if (lookup_ == nullptr) {
                result = "phone lookup unavailable on this device";
                return true;
            }
            result = link::run_phone_lookup(*lookup_, args, Text{}.capacity());
            return true;
        }
        if (request.name.equals(link::kPhoneAppsTool)) {
            if (apps_ == nullptr) {
                result = "phone app control unavailable on this device";
                return true;
            }
            result = link::run_phone_apps(*apps_, args, Text{}.capacity());
            return true;
        }
        if (request.name.equals(link::kPhoneMapsTool)) {
            if (maps_ == nullptr) {
                result = "phone maps unavailable on this device";
                return true;
            }
            // call() starts the route and replies at once; the finished route
            // is pushed to the glasses later (pump_link drives pump()).
            result = maps_->call(args, Text{}.capacity());
            return true;
        }
        if (request.name.equals(link::kClipboardTool)) {
            result = "copied to clipboard";
            return true;
        }
        if (request.name.equals(link::kEchoTool)) {
            result = "tool: " + args;
            return true;
        }
        if (request.name.equals(link::kSensorAlertTool)) {
            result = "alert: " + args;
            return true;
        }
        if (request.name.equals(link::kPhoneSensorsTool)) {
            if (sensors_ == nullptr) {
                result = "no phone sensor data yet";
                return true;
            }
            link::PhoneSnapshot snapshot;
            sensors_->read(snapshot);
            const unsigned fields = link::parse_phone_fields(args);
            result = link::format_phone_block(snapshot,
                                              fields != 0 ? fields : link::kPhoneAll);
            if (result.empty()) {
                result = "no phone sensor data yet";
            }
            return true;
        }
        return false;
    }

    // "2026-11-30 周日 18:42" in the device's local time, without pulling in a
    // date library so the facade stays free of a platform date layer.
    static std::string local_time_text() {
        const std::time_t now = std::time(nullptr);
        std::tm local{};
#if defined(_WIN32)
        localtime_s(&local, &now);
#else
        localtime_r(&now, &local);
#endif
        static const char* const kWeekdays[] = {"周日", "周一", "周二", "周三",
                                                "周四", "周五", "周六"};
        char line[64];
        std::snprintf(line, sizeof(line), "%04d-%02d-%02d %s %02d:%02d",
                      local.tm_year + 1900, local.tm_mon + 1, local.tm_mday,
                      kWeekdays[local.tm_wday % 7], local.tm_hour, local.tm_min);
        return line;
    }

    std::array<Slot, 4> slots_{};
    RequestId next_id_ = 0;
    link::IPhoneLookup* lookup_ = nullptr;
    link::IPhoneApps* apps_ = nullptr;
    link::IPhoneSensors* sensors_ = nullptr;
    // The maps tool owns its own async work; the executor only forwards the
    // model's call. Its pump() runs on the core thread (pump_link).
    link::PhoneMapsTool* maps_ = nullptr;
};

}  // namespace

TaskInfo to_task_info(const TaskSnapshot& snapshot, bool active) {
    TaskInfo info;
    info.task_id = snapshot.id;
    info.title = snapshot.title.c_str();
    info.summary = snapshot.summary.c_str();
    info.active = active;
    info.turn_count = snapshot.turn_count;
    info.updated_at_ms = snapshot.updated_at_ms;
    return info;
}

// ---------------------------------------------------------------------------
// Impl: everything the core needs, plus the thread that ticks it.
// ---------------------------------------------------------------------------

struct AndroidAgent::Impl : IAgentOutput, IAgentTracer {
    Configuration configuration;
    // Shared with AndroidAgent::callbacks_ so set_callbacks works before or
    // after start(); only replaced from the owner thread.
    Callbacks* callbacks = nullptr;
    // The caller-owned maps tool; the core thread drives its pump() (pump_link).
    link::PhoneMapsTool* maps = nullptr;
    LockedEventQueue events;
    linux_port::LinuxAgentStore memory_store;  // Fallback when no SQLite file.
    ITaskSnapshotStore* snapshots = &memory_store;
    ITaskMemory* memory = &memory_store;
#if WANYI_WITH_SQLITE
    sqlite::SqliteAgentStore sqlite_store;
#endif

    ImageAttachmentStore images;
    linux_port::ApproxTokenCounter token_counter;
    linux_port::BoundedExtractiveCompressor compressor;
    SensorRuleEngine rules;
    linux_port::StubInferenceEngine stub_inference;
    linux_port::LoopbackNetworkClient network;
    DeviceToolExecutor tools;
    CapabilityPolicy policy{link::phone_capabilities()};

    // Model backends; the core's, and a second pair serving the glasses.
#if WANYI_WITH_HTTP
    std::unique_ptr<claude::ClaudeInferenceEngine> claude_inference;
    std::unique_ptr<openai::CurlChatInferenceEngine> openai_inference;
    std::unique_ptr<http::CurlModelTaskRouter> claude_router;
    std::unique_ptr<IInferenceEngine> serve_engine;   // phones the glasses' tools
    std::unique_ptr<ITaskRouter> serve_router;
    std::function<std::string()> serve_error;
#endif
    linux_port::StubTaskRouter stub_router;
    std::unique_ptr<AgentCore> core;

    // Glasses link.
    bool link_enabled = false;
    std::string link_fixed_host;
    std::uint16_t link_port = link::kDefaultPort;
    std::unique_ptr<link::IPairingStore> pairings;
    std::unique_ptr<link::LinkEndpoint> link;
    std::unique_ptr<link::PhoneContextEngine> serve_context;
    // Frames sent by the glasses over the link, in memory only (never
    // persisted, separate from the phone's own event images).
    link::LinkImageStore serve_images;
    std::unique_ptr<link::LinkService> service;
    link::LinkState last_link_state = link::LinkState::stopped;
    std::string last_link_detail;
    std::string last_peer_id;
    std::mutex status_mutex;
    LinkStatusUi last_status;
    // Android notification uid table; guarded by status_mutex (post_notice and
    // remove_notice are called from the app's listener thread, not the core).
    link::NoticeUidAllocator notice_uids;

    std::thread thread;
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<std::function<void()>> commands;
    bool woken = false;
    bool stopping = false;
    std::atomic<std::uint32_t> next_event_id{1};
    std::chrono::steady_clock::time_point epoch = std::chrono::steady_clock::now();

    AgentState last_state = AgentState::idle;
    // Events already announced through on_approval, so a turn that starts
    // waiting while an earlier approval is still pending is announced too.
    std::array<std::uint32_t, AgentCore::kMaxConcurrentTurns> announced_approvals{};
    std::size_t announced_count = 0;

    // Stand-in sensor source when the app injects none, so PhoneContextEngine
    // (which needs a reference) can still be built; reads report nothing.
    struct EmptySensors final : link::IPhoneSensors {
        bool read(link::PhoneSnapshot&) override { return false; }
    } null_sensors;

    // --- plumbing -----------------------------------------------------------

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

    template <typename Fn>
    void deliver(Fn fn) {
        if (callbacks->dispatch) {
            callbacks->dispatch(std::move(fn));
        } else {
            fn();
        }
    }

    // IAgentOutput: called from tick() on the core thread.
    bool publish(const AgentResponse& response) noexcept override {
        Response value;
        value.event_id = response.event_id;
        value.task_id = response.task_id;
        value.is_error = response.is_error;
        value.is_approval_request = response.kind == ResponseKind::approval_request;
        value.is_retry_notice = response.kind == ResponseKind::retry_notice;
        value.text = std::string(response.text.c_str(), response.text.size());
        deliver([this, value] {
            if (callbacks->on_response) {
                callbacks->on_response(value);
            }
        });
        return true;
    }

    // IAgentTracer: bounded formatting, then delivered like the rest.
    void on_trace(const TraceEvent& event) noexcept override {
        if (!callbacks->on_trace) {
            return;
        }
        char line[192];
        int written = std::snprintf(line, sizeof(line), "%s event=%u task=%u",
                                    to_string(event.kind), event.event_id, event.task_id);
        if (event.state != AgentState::idle && written > 0 &&
            static_cast<std::size_t>(written) < sizeof(line)) {
            written += std::snprintf(line + written, sizeof(line) - static_cast<std::size_t>(written),
                                     " state=%s", to_string(event.state));
        }
        if (event.detail != nullptr && written > 0 &&
            static_cast<std::size_t>(written) < sizeof(line)) {
            std::snprintf(line + written, sizeof(line) - static_cast<std::size_t>(written),
                          " detail=%s", event.detail);
        }
        const std::string text = line;
        deliver([this, text] {
            if (callbacks->on_trace) {
                callbacks->on_trace(text);
            }
        });
    }

    void notify_changes() {
        const AgentState state = core->state();
        if (state != last_state) {
            last_state = state;
            const AgentStateUi mapped = map_state(state);
            deliver([this, mapped] {
                if (callbacks->on_state) {
                    callbacks->on_state(mapped);
                }
            });
        }
        // Announce every pending approval not announced before (a turn may
        // start waiting while another approval is still pending).
        AgentCore::PendingApproval approvals[AgentCore::kMaxConcurrentTurns];
        std::size_t approval_count = 0;
        core->pending_approvals(approvals, AgentCore::kMaxConcurrentTurns, approval_count);
        // Drop announcements for events that no longer wait (resolved, denied,
        // timed out or cancelled).
        std::size_t kept = 0;
        for (std::size_t i = 0; i < announced_count; ++i) {
            bool still_pending = false;
            for (std::size_t j = 0; j < approval_count; ++j) {
                if (approvals[j].event_id == announced_approvals[i]) {
                    still_pending = true;
                    break;
                }
            }
            if (still_pending) {
                announced_approvals[kept++] = announced_approvals[i];
            }
        }
        announced_count = kept;
        for (std::size_t j = 0; j < approval_count; ++j) {
            bool announced = false;
            for (std::size_t i = 0; i < announced_count; ++i) {
                if (announced_approvals[i] == approvals[j].event_id) {
                    announced = true;
                    break;
                }
            }
            if (announced) {
                continue;
            }
            if (announced_count == announced_approvals.size()) {
                break;
            }
            announced_approvals[announced_count++] = approvals[j].event_id;
            ToolCall call;
            call.event_id = approvals[j].event_id;
            call.name = std::string(approvals[j].request.name.c_str(),
                                    approvals[j].request.name.size());
            call.arguments = std::string(approvals[j].request.args.c_str(),
                                         approvals[j].request.args.size());
            deliver([this, call] {
                if (callbacks->on_approval) {
                    callbacks->on_approval(call);
                }
            });
        }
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
        LinkStatusUi value;
        value.state = map_link_state(status.state, true);
        value.peer_name = status.peer_name;
        value.host = status.host;
        value.detail = status.detail;
        {
            // Read by AndroidAgent::link_status() on any thread (the JNI layer
            // can ask before the first on_link callback arrives).
            std::lock_guard<std::mutex> lock(status_mutex);
            last_status = value;
        }
        deliver([this, value] {
            if (callbacks->on_link) {
                callbacks->on_link(value);
            }
        });
    }

    void deliver_glasses(GlassesEvent event) {
        deliver([this, event] {
            if (callbacks->on_glasses_event) {
                callbacks->on_glasses_event(event);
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
            GlassesEvent value_out;
            value_out.kind = GlassesEventKind::input;
            value_out.text = event.text.c_str();
            value_out.is_sensor = event.kind == EventKind::sensor;
            if (value_out.is_sensor) {
                switch (event.sensor) {
                    case SensorCode::wake_word: value_out.text = "（唤醒词）"; break;
                    case SensorCode::gesture: value_out.text = "（手势）"; break;
                    case SensorCode::threshold:
                        value_out.text = "（阈值读数）" + value_out.text;
                        break;
                    case SensorCode::none: break;
                }
            }
            value_out.event_id = event.id;
            deliver_glasses(std::move(value_out));
        } else if (message.type == "soc_response") {
            AgentResponse response;
            const link::json::Value* body = value.get("response");
            if (body == nullptr || !link::read_response(*body, response)) {
                return;
            }
            GlassesEvent value_out;
            value_out.kind = GlassesEventKind::reply;
            value_out.text = std::string(response.text.c_str(), response.text.size());
            value_out.is_error = response.is_error;
            value_out.event_id = response.event_id;
            value_out.task_id = response.task_id;
            deliver_glasses(std::move(value_out));
        } else if (message.type == "notify_stats") {
            const link::json::Value* apps = value.get("apps");
            if (apps == nullptr || apps->kind != link::json::Value::Kind::array) {
                return;
            }
            std::string text;
            link::json::write(text, *apps);
            GlassesEvent value_out;
            value_out.kind = GlassesEventKind::notify_stats;
            value_out.text = text;
            deliver_glasses(std::move(value_out));
        } else if (message.type == "soc_action") {
            const link::json::Value* kind = value.get("kind");
            const link::json::Value* payload = value.get("payload");
            if (kind == nullptr) {
                return;
            }
            GlassesEvent value_out;
            value_out.kind = GlassesEventKind::action;
            value_out.text = payload != nullptr ? payload->str() : std::string();
            value_out.action_kind = kind->str();
            deliver_glasses(std::move(value_out));
        } else if (message.type == "nav_choose") {
            // The wearer picked an alternative (or dismissed the list): the
            // running phone_maps session decides what to do with it.
            if (maps == nullptr) {
                return;
            }
            link::NavChooseMsg pick;
            if (!link::read_nav_choose(value, pick)) {
                return;
            }
            maps->choose(pick);
        } else if (message.type == "soc_status") {
            const link::json::Value* state = value.get("state");
            const link::json::Value* battery = value.get("battery");
            GlassesEvent value_out;
            value_out.kind = GlassesEventKind::status;
            value_out.text = state != nullptr ? state->str() : std::string();
            if (battery != nullptr && battery->kind == link::json::Value::Kind::number) {
                value_out.battery = static_cast<int>(battery->number);
            }
            deliver_glasses(std::move(value_out));
        }
    }

    void pump_link() {
        if (!link) {
            return;
        }
        link::LinkMessage message;
        while (link->receive(message)) {
            if (service && service->handle(message)) {
                continue;
            }
            on_glasses_message(message);
        }
        if (service) {
            service->poll();
        }
        // The phone_maps session advances here: fixes, turn cards, re-plans.
        if (maps != nullptr) {
            maps->pump(now_ms());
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
                command();
            }
            if (stop) {
                core->cancel_turn();
                notify_changes();
                if (service) {
                    service->reset();
                }
                return;
            }
            pump_link();
            TickResult result = core->tick(now_ms());
            notify_changes();
            if (result == TickResult::progress || result == TickResult::error) {
                continue;
            }
            if (service && service->busy()) {
                result = TickResult::waiting;
            }
            // Idle: sleep until an event or command arrives; waiting on a model
            // response: the engine wakes us, the short cap keeps stub backends
            // and the wait/approval timeouts moving.
            const auto cap = result == TickResult::idle ? std::chrono::milliseconds(1000)
                                                        : std::chrono::milliseconds(10);
            std::unique_lock<std::mutex> lock(mutex);
            wake.wait_for(lock, cap, [this] { return woken || stopping; });
        }
    }
};

// ---------------------------------------------------------------------------
// AndroidAgent
// ---------------------------------------------------------------------------

bool image_media_type(const std::uint8_t* bytes, std::size_t size, std::string& media_type) {
    if (size >= 3 && bytes[0] == 0xFF && bytes[1] == 0xD8 && bytes[2] == 0xFF) {
        media_type = "image/jpeg";
        return true;
    }
    static const std::uint8_t kPng[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    if (size >= 8 && std::memcmp(bytes, kPng, 8) == 0) {
        media_type = "image/png";
        return true;
    }
    return false;
}

AndroidAgent::AndroidAgent(Configuration configuration) noexcept
    : impl_(std::make_unique<Impl>()) {
    impl_->configuration = std::move(configuration);
    impl_->callbacks = &callbacks_;
    supports_images_ = impl_->configuration.use_openai_api
                           ? impl_->configuration.supports_vision
                           : true;
}

AndroidAgent::~AndroidAgent() { stop(); }

bool AndroidAgent::start(std::string& error) {
    if (impl_->thread.joinable()) {
        return true;
    }
    Impl& impl = *impl_;
    const Configuration& config = impl.configuration;
    // The heap object outlives this call; captures must not reference the
    // local `impl` above (a thread would outlive the stack frame).
    Impl* const impl_ptr = impl_.get();

#if WANYI_WITH_SQLITE
    if (!config.database_path.empty()) {
        if (impl.sqlite_store.open(config.database_path.c_str())) {
            impl.snapshots = &impl.sqlite_store;
            impl.memory = &impl.sqlite_store;
        } else {
            storage_warning_ = "无法打开数据库，任务仅保存在内存中：" +
                               impl.sqlite_store.last_error();
        }
    }
#endif

    impl.tools.set_lookup(lookup_);
    impl.tools.set_apps(apps_);
    impl.tools.set_sensors(sensors_);
    impl.tools.set_maps(maps_);
    impl.maps = maps_;

    std::uint32_t wait_timeout_ms = config.wait_timeout_ms;

    IInferenceEngine* inference = &impl.stub_inference;
    ITaskRouter* router = &impl.stub_router;

#if WANYI_WITH_HTTP
    // A key, or a keyless local server with a base URL: anything else runs
    // the offline stub.
    const bool has_model = !config.api_key.empty() ||
                           (!config.requires_api_key && !config.base_url.empty());
    if (has_model) {
        const std::string boundaries =
            link::boundary_prompt(link::phone_capabilities());
        auto make_engine = [&](bool per_request_tools) -> std::unique_ptr<IInferenceEngine> {
            if (config.use_openai_api) {
                openai::ChatConfig chat;
                chat.api_key = config.api_key;
                chat.base_url = config.base_url;
                chat.model = config.model;
                chat.vision = config.supports_vision;
                chat.per_request_tools = per_request_tools;
                chat.boundaries = boundaries;
                auto engine = std::make_unique<openai::CurlChatInferenceEngine>(chat);
                auto* raw = engine.get();
                raw->set_image_lookup([impl_ptr](std::uint32_t event_id) {
                    return impl_ptr->images.get(event_id);
                });
                return engine;
            }
            claude::ClaudeConfig claude;
            claude.api_key = config.api_key;
            if (!config.model.empty()) claude.model = config.model;
            if (!config.base_url.empty()) claude.base_url = config.base_url;
            claude.per_request_tools = per_request_tools;
            claude.boundaries = boundaries;
            claude.http_timeout_ms = wait_timeout_ms != 0 ? wait_timeout_ms : 120000;
            auto engine = std::make_unique<claude::ClaudeInferenceEngine>(claude);
            auto* raw = engine.get();
            raw->set_image_lookup([impl_ptr](std::uint32_t event_id) {
                return impl_ptr->images.get(event_id);
            });
            return engine;
        };
        const std::string router_model = !config.router_model.empty()
                                             ? config.router_model
                                             : config.model;
        auto make_router = [&]() -> std::unique_ptr<http::CurlModelTaskRouter> {
            if (config.use_openai_api) {
                openai::RouterChatConfig chat;
                chat.api_key = config.api_key;
                chat.base_url = config.base_url;
                chat.model = router_model;
                return std::make_unique<http::CurlModelTaskRouter>(chat);
            }
            claude::RouterConfig claude;
            claude.api_key = config.api_key;
            if (!config.base_url.empty()) claude.base_url = config.base_url;
            if (!config.router_model.empty()) claude.model = router_model;
            return std::make_unique<http::CurlModelTaskRouter>(claude);
        };

        if (config.use_openai_api) {
            impl.openai_inference.reset(
                static_cast<openai::CurlChatInferenceEngine*>(make_engine(false).release()));
            inference = impl.openai_inference.get();
        } else {
            impl.claude_inference.reset(
                static_cast<claude::ClaudeInferenceEngine*>(make_engine(false).release()));
            inference = impl.claude_inference.get();
        }
        impl.claude_router = make_router();
        router = impl.claude_router.get();
        if (wait_timeout_ms == 0) {
            wait_timeout_ms = 90000;
        }
        const std::string provider = config.provider_name.empty()
                                         ? (config.use_openai_api ? "OpenAI 兼容" : "Claude")
                                         : config.provider_name;
        backend_description_ = provider + " (" + config.model + ")";
        router_description_ = "模型路由（" + router_model + "）";
    } else {
        backend_description_ = "离线 Stub（未配置 API Key）";
        router_description_ = "规则路由（离线）";
    }
#else
    backend_description_ = "离线 Stub（未编译 libcurl 传输）";
    router_description_ = "规则路由（离线）";
#endif
    if (wait_timeout_ms == 0) {
        wait_timeout_ms = 2000;
    }

#if WANYI_WITH_HTTP
    // Glasses link: the phone serves their routing and inference with a
    // separate backend pair, so the two never compete for request slots.
    if (config.link_enabled) {
        const bool has_http_backend = has_model;
        if (has_http_backend) {
            // Same construction as above, with per-request tools (the glasses
            // declare their own tool set each turn).
            if (config.use_openai_api) {
                openai::ChatConfig chat;
                chat.api_key = config.api_key;
                chat.base_url = config.base_url;
                chat.model = config.model;
                chat.vision = config.supports_vision;
                chat.per_request_tools = true;
                impl.serve_engine = std::make_unique<openai::CurlChatInferenceEngine>(chat);
                auto* raw = static_cast<openai::CurlChatInferenceEngine*>(
                    impl.serve_engine.get());
                raw->set_image_lookup(link::link_image_lookup(impl_ptr->serve_images));
                impl.serve_error = [raw] { return raw->last_error(); };
            } else {
                claude::ClaudeConfig claude;
                claude.api_key = config.api_key;
                if (!config.model.empty()) claude.model = config.model;
                if (!config.base_url.empty()) claude.base_url = config.base_url;
                claude.per_request_tools = true;
                impl.serve_engine = std::make_unique<claude::ClaudeInferenceEngine>(claude);
                auto* raw = static_cast<claude::ClaudeInferenceEngine*>(
                    impl.serve_engine.get());
                raw->set_image_lookup(link::link_image_lookup(impl_ptr->serve_images));
                impl.serve_error = [raw] { return raw->last_error(); };
            }
            if (config.use_openai_api) {
                openai::RouterChatConfig chat;
                chat.api_key = config.api_key;
                chat.base_url = config.base_url;
                chat.model = !config.router_model.empty() ? config.router_model
                                                          : config.model;
                impl.serve_router = std::make_unique<http::CurlModelTaskRouter>(chat);
            } else {
                claude::RouterConfig claude;
                claude.api_key = config.api_key;
                if (!config.base_url.empty()) claude.base_url = config.base_url;
                impl.serve_router = std::make_unique<http::CurlModelTaskRouter>(claude);
            }
        } else {
            impl.serve_engine = std::make_unique<linux_port::StubInferenceEngine>();
            impl.serve_router = std::make_unique<linux_port::StubTaskRouter>();
        }
    }
#endif

    impl.rules.configure(make_sensor_rule_config(config.sensor_rules));
    impl.policy.set_confirm(link::kClipboardTool, config.confirm_clipboard);

    ContextBudget budget;
    budget.max_tokens = 2048;
    impl.core = std::make_unique<AgentCore>(
        impl.events, *impl.snapshots, *router, *impl.memory, impl.token_counter,
        &impl.compressor, impl.rules, impl, inference, &impl.network, &impl.tools,
        budget, AgentTimeouts{wait_timeout_ms, config.approval_timeout_ms},
        AgentLimits{}, &impl.policy);
    impl.core->set_memory_tools(config.memory_tools);
    // Observe the core the way the iOS bridge does (AGTAgent.mm); the tracer
    // is what turns on on_trace reporting.
    impl.core->set_tracer(&impl);

#if WANYI_WITH_HTTP
    if (impl.claude_inference || impl.openai_inference) {
        ToolCatalog catalog;
        if (!impl.core->model_tool_catalog(catalog)) {
            error = "无法读取工具目录";
            impl.core.reset();
            return false;
        }
        const std::vector<claude::ToolSpec> tools = claude::tools_from_catalog(catalog);
        if (impl.claude_inference) {
            impl.claude_inference->set_tools(tools);
        } else {
            impl.openai_inference->set_tools(tools);
        }
    }
#endif

    if (!impl.core->restore_active_task()) {
        error = "无法恢复上次的活动任务";
        impl.core.reset();
        return false;
    }

    // Glasses link setup (shared by both backends).
    if (config.link_enabled) {
        if (config.link_state_path.empty()) {
            impl.pairings = std::make_unique<link::MemoryPairingStore>();
        } else {
            impl.pairings = std::make_unique<link::FilePairingStore>(config.link_state_path);
        }
        link::LinkConfig link_config;
        link_config.role = link::LinkRole::phone;
        link_config.device_id = !config.device_id.empty()
                                    ? config.device_id
                                    : "phone-" + link::random_hex(6);
        link_config.device_name = !config.device_name.empty() ? config.device_name : "Android";
        link_config.host = config.link_host;
        link_config.port = config.link_port != 0 ? config.link_port : link::kDefaultPort;
        link_config.pair_code = config.link_pair_code;
        link_config.pairings = impl.pairings.get();
        link_config.on_activity = [impl_ptr] { impl_ptr->signal(); };
        impl.link_enabled = true;
        impl.link_fixed_host = link_config.host;
        impl.link_port = link_config.port;
        impl.link = std::make_unique<link::LinkEndpoint>(link_config);
#if WANYI_WITH_HTTP
        if (impl.serve_engine) {
            impl.serve_context = std::make_unique<link::PhoneContextEngine>(
                *impl.serve_engine,
                sensors_ != nullptr ? *sensors_ : impl.null_sensors,
                [](const std::string& what) { (void)what; });
            impl.serve_context->set_lookup(lookup_);
            impl.serve_context->set_apps(apps_);
            impl.serve_context->set_maps(maps_);
            impl.service = std::make_unique<link::LinkService>(
                *impl.link, *impl.serve_router, *impl.serve_context, impl.serve_error,
                &impl_ptr->serve_images);
        }
#endif
        if (!impl.service) {
            link_warning_ = "眼镜链路需要模型后端（未配置模型）";
        }
        if (sensors_ != nullptr) {
            link::PhoneSnapshot warmup;
            sensors_->read(warmup);
        }
    }

    std::string link_error;
    if (impl.link) {
        if (!impl.link->start(link_error)) {
            link_warning_ = link_error;
            impl.service.reset();
            impl.link.reset();
        }
    }

    impl.thread = std::thread([impl_ptr] { impl_ptr->run(); });
    return true;
}

void AndroidAgent::stop() {
    Impl& impl = *impl_;
    if (!impl.thread.joinable()) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(impl.mutex);
        impl.stopping = true;
    }
    impl.wake.notify_one();
    impl.thread.join();
    if (impl.link) {
        impl.link->stop();
    }
    impl.service.reset();
    impl.link.reset();
    impl.core.reset();
}

std::uint32_t AndroidAgent::send(const std::string& text,
                                 const std::vector<ImageInput>& images,
                                 const SendOptions& options, SendError& error) {
    Impl& impl = *impl_;
    error = SendError::none;
    if (!impl.thread.joinable()) {
        error = SendError::not_running;
        return 0;
    }
    if (images.size() > kMaxImages) {
        error = SendError::too_many_images;
        return 0;
    }
    std::vector<claude::ImageInput> inputs;
    inputs.reserve(images.size());
    for (const ImageInput& image : images) {
        if (image.base64.size() > kMaxImageBytes ||
            (image.media_type != "image/jpeg" && image.media_type != "image/png")) {
            error = SendError::bad_image;
            return 0;
        }
        inputs.push_back({image.media_type, image.base64});
    }

    // Trim surrounding whitespace like the iOS bridge.
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && (text[begin] == ' ' || text[begin] == '\n' ||
                           text[begin] == '\t' || text[begin] == '\r')) {
        ++begin;
    }
    while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\n' ||
                           text[end - 1] == '\t' || text[end - 1] == '\r')) {
        --end;
    }
    if (begin == end) {
        error = SendError::empty_text;
        return 0;
    }
    const std::string trimmed = text.substr(begin, end - begin);

    AgentEvent event;
    event.kind = EventKind::user_text;
    if (!event.text.assign(trimmed.c_str(), trimmed.size())) {
        error = SendError::text_too_long;
        return 0;
    }
    switch (options.route) {
        case Route::automatic: break;
        case Route::new_task:
            event.task_route_hint = TaskRouteHint::new_task;
            break;
        case Route::resume_task:
            event.task_route_hint = TaskRouteHint::resume_task;
            event.requested_task_id = options.task_id;
            break;
    }
    if (options.important) {
        event.importance = 2;
        event.protected_fact = true;
        event.retention = RetentionPolicy::archive_allowed;
    }
    if (options.archive) {
        event.retention = RetentionPolicy::archive_allowed;
    }
    event.search_archive = options.search_archive;

    event.id = impl.next_event_id.fetch_add(1);
    event.timestamp_ms = wall_clock_ms();
    const bool has_images = !inputs.empty();
    if (has_images) {
        impl.images.put(event.id, std::move(inputs));
    }
    if (!impl.events.try_push(event)) {
        if (has_images) {
            impl.images.remove(event.id);
        }
        error = SendError::queue_full;
        return 0;
    }
    impl.signal();
    return event.id;
}

std::uint32_t AndroidAgent::send_sensor(Sensor sensor, const std::string& value,
                                        SendError& error) {
    Impl& impl = *impl_;
    error = SendError::none;
    if (!impl.thread.joinable()) {
        error = SendError::not_running;
        return 0;
    }
    AgentEvent event;
    event.kind = EventKind::sensor;
    switch (sensor) {
        case Sensor::wake_word: event.sensor = SensorCode::wake_word; break;
        case Sensor::gesture: event.sensor = SensorCode::gesture; break;
        case Sensor::threshold: event.sensor = SensorCode::threshold; break;
    }
    if (!value.empty() && !event.text.assign(value.c_str(), value.size())) {
        error = SendError::text_too_long;
        return 0;
    }
    event.id = impl.next_event_id.fetch_add(1);
    event.timestamp_ms = wall_clock_ms();
    if (!impl.events.try_push(event)) {
        error = SendError::queue_full;
        return 0;
    }
    impl.signal();
    return event.id;
}

void AndroidAgent::update_sensor_rules(const SensorRules& rules) {
    Impl& impl = *impl_;
    impl.configuration.sensor_rules = rules;
    if (!impl.thread.joinable()) {
        return;
    }
    const SensorRuleConfig config = make_sensor_rule_config(rules);
    SensorRuleEngine* engine = &impl.rules;
    impl.post([engine, config] { engine->configure(config); });
}

void AndroidAgent::resolve_approval(bool approved) {
    Impl& impl = *impl_;
    if (!impl.thread.joinable()) {
        return;
    }
    AgentCore* core = impl.core.get();
    impl.post([core, approved] { core->resolve_approval(approved); });
}

void AndroidAgent::resolve_approval_for_event(std::uint32_t event_id, bool approved) {
    Impl& impl = *impl_;
    if (!impl.thread.joinable()) {
        return;
    }
    AgentCore* core = impl.core.get();
    impl.post([core, event_id, approved] { core->resolve_approval(event_id, approved); });
}

void AndroidAgent::cancel_turn() {
    Impl& impl = *impl_;
    if (!impl.thread.joinable()) {
        return;
    }
    AgentCore* core = impl.core.get();
    impl.post([core] { core->cancel_turn(); });
}

bool AndroidAgent::send_to_glasses(const std::string& text) {
    Impl& impl = *impl_;
    if (!impl.thread.joinable() || !impl.link) {
        return false;
    }
    if (text.empty() || text.size() > kMaxMessageBytes) {
        return false;
    }
    return impl.link->send(link::soc_input_frame("text", text));
}

bool AndroidAgent::send_sensor_to_glasses(Sensor sensor, const std::string& value) {
    Impl& impl = *impl_;
    if (!impl.thread.joinable() || !impl.link) {
        return false;
    }
    const char* kind = sensor == Sensor::wake_word  ? "wake_word"
                       : sensor == Sensor::gesture ? "gesture"
                                                   : "threshold";
    return impl.link->send(link::soc_input_frame(kind, value));
}

bool AndroidAgent::send_notify_rules(const std::string& rules_json) {
    Impl& impl = *impl_;
    if (!impl.thread.joinable() || !impl.link) {
        return false;
    }
    link::json::Value value;
    std::string error;
    link::NotifyRules rules = link::NotifyRules::defaults();
    if (!link::json::parse(rules_json, value, error) ||
        !link::read_notify_rules(value, rules)) {
        return false;
    }
    return impl.link->send(link::notify_rules_frame(rules));
}

bool AndroidAgent::send_workout(const link::WorkoutMsg& frame) {
    Impl& impl = *impl_;
    if (!impl.thread.joinable() || !impl.link) {
        return false;
    }
    return impl.link->send(link::workout_frame(frame));
}

bool AndroidAgent::send_nav_guide(const link::NavGuideMsg& guide) {
    Impl& impl = *impl_;
    if (!impl.thread.joinable() || !impl.link) {
        return false;
    }
    return impl.link->send(link::nav_guide_frame(guide));
}

bool AndroidAgent::send_link_frame(const std::string& frame) {
    Impl& impl = *impl_;
    if (!impl.thread.joinable() || !impl.link || frame.empty()) {
        return false;
    }
    return impl.link->send(frame);
}

bool AndroidAgent::send_notice(const link::PhoneNotice& notice, link::AncsEvent event) {
    Impl& impl = *impl_;
    if (!impl.thread.joinable() || !impl.link) {
        return false;
    }
    // A "removed" only needs the uid. An "added" must name the app, or the
    // frame is unusable on the other side (read_notice rejects it).
    if (event != link::AncsEvent::removed && notice.app_id.empty()) {
        return false;
    }
    return impl.link->send(link::notice_frame(notice, event));
}

std::uint32_t AndroidAgent::post_notice(const link::PhoneNoticeDraft& draft,
                                        const std::string& key) {
    Impl& impl = *impl_;
    if (!impl.thread.joinable() || !impl.link) {
        return 0;
    }
    link::PhoneNotice notice;
    if (!link::fill_notice(draft, notice)) {
        return 0;
    }
    const std::string stable_key =
        key.empty() ? draft.package_name + "\n" + draft.title : key;
    {
        std::lock_guard<std::mutex> lock(impl.status_mutex);
        notice.uid = impl.notice_uids.uid_for(stable_key);
    }
    if (!impl.link->send(link::notice_frame(notice, link::AncsEvent::added))) {
        return 0;
    }
    return notice.uid;
}

bool AndroidAgent::remove_notice(const std::string& key) {
    Impl& impl = *impl_;
    if (!impl.thread.joinable() || !impl.link) {
        return false;
    }
    std::uint32_t uid = 0;
    {
        std::lock_guard<std::mutex> lock(impl.status_mutex);
        uid = impl.notice_uids.uid_for(key);
    }
    link::PhoneNotice removed;
    removed.uid = uid;
    const bool sent = impl.link->send(link::notice_frame(removed, link::AncsEvent::removed));
    if (sent) {
        std::lock_guard<std::mutex> lock(impl.status_mutex);
        impl.notice_uids.release(uid);
    }
    return sent;
}

void AndroidAgent::pair_glasses(const std::string& code) {
    Impl& impl = *impl_;
    if (!impl.thread.joinable() || !impl.link) {
        return;
    }
    std::string digits = code;
    while (!digits.empty() && (digits.back() == ' ' || digits.back() == '\n')) {
        digits.pop_back();
    }
    std::size_t begin = 0;
    while (begin < digits.size() && (digits[begin] == ' ' || digits[begin] == '\n')) {
        ++begin;
    }
    impl.link->set_pair_code(digits.substr(begin));
}

LinkStatusUi AndroidAgent::link_status() const {
    Impl& impl = *impl_;
    std::lock_guard<std::mutex> lock(impl.status_mutex);
    return impl.last_status;
}

void AndroidAgent::forget_glasses() {
    Impl& impl = *impl_;
    if (!impl.thread.joinable() || !impl.link) {
        return;
    }
    link::LinkEndpoint* endpoint = impl.link.get();
    std::string* last_peer = &impl.last_peer_id;
    impl.post([endpoint, last_peer] {
        const std::string peer = endpoint->status().peer_id;
        endpoint->forget(peer.empty() ? *last_peer : peer);
    });
}

void AndroidAgent::set_glasses_target(const std::string& host, std::uint16_t port) {
    Impl& impl = *impl_;
    if (!impl.thread.joinable() || !impl.link || host.empty()) {
        return;
    }
    impl.link_fixed_host = host;
    impl.link_port = port != 0 ? port : link::kDefaultPort;
    link::LinkEndpoint* endpoint = impl.link.get();
    const std::uint16_t target_port = impl.link_port;
    impl.post([endpoint, host, target_port] { endpoint->set_target(host, target_port); });
}

void AndroidAgent::fetch_tasks(std::function<void(std::vector<TaskInfo>)> completion) {
    Impl& impl = *impl_;
    if (!impl.thread.joinable()) {
        if (completion) {
            impl.deliver([completion] { completion({}); });
        }
        return;
    }
    AgentCore* core = impl.core.get();
    ITaskSnapshotStore* snapshots = impl.snapshots;
    Impl* owner = &impl;
    impl.post([core, snapshots, owner, completion] {
        std::vector<TaskInfo> tasks;
        const TaskStack& stack = core->tasks();
        if (stack.has_active_task()) {
            tasks.push_back(to_task_info(stack.active_task(), true));
        }
        TaskSnapshotList list;
        if (snapshots->list_suspended(list)) {
            for (std::size_t i = 0; i < list.count && i < list.items.size(); ++i) {
                tasks.push_back(to_task_info(list.items[i], false));
            }
        }
        owner->deliver([completion, tasks = std::move(tasks)]() mutable {
            if (completion) {
                completion(std::move(tasks));
            }
        });
    });
}

void AndroidAgent::erase_task(std::uint32_t task_id, std::function<void(bool)> completion) {
    Impl& impl = *impl_;
    if (!impl.thread.joinable()) {
        if (completion) {
            impl.deliver([completion] { completion(false); });
        }
        return;
    }
    AgentCore* core = impl.core.get();
    Impl* owner = &impl;
    impl.post([core, task_id, owner, completion] {
        const bool ok = core->erase_task(task_id);
        owner->deliver([completion, ok] {
            if (completion) {
                completion(ok);
            }
        });
    });
}

}  // namespace agent::android_app
