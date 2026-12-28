#pragma once

// The Android app's agent facade: the portable C++ half of what
// ios/AgentBridge/AGTAgent owns on iOS. Pure C++17, no JNI and no Android
// framework types, so it ports, compiles and is tested on the host (and the
// JNI shim is a thin, separately built layer).
//
// What it does: owns one AgentCore and one background thread that alone calls
// tick(); public methods may be called from any thread and post work to that
// thread; callbacks are delivered on a caller-supplied dispatcher (the JNI
// shim posts them to the Android main looper).
//
// What it deliberately leaves to the app (the Android equivalents of
// AGTPhoneSensors / AGTPhoneLookup / Workout / Speech):
//   - the platform IPhoneSensors / IPhoneLookup implementations (FusedLocation,
//     Geocoder, Activity Recognition, CalendarContract, ContactsContract),
//     injected before start() as pointers that outlive the agent;
//   - JPEG encoding and the image clipboard (the app hands base64 images in);
//   - mDNS discovery: Android has no dns_sd, so the app runs NsdManager and
//     passes the glasses' host/port to the configuration.
//
// Model transport is platform/http (libcurl); without it the agent runs the
// offline stub backend, exactly as the iOS app does without an API key.

#include "agent/agent_core.hpp"
#include "ancs.hpp"
#include "link_endpoint.hpp"
#include "nav_link.hpp"
#include "map_service.hpp"
#include "phone_apps.hpp"
#include "phone_context.hpp"
#include "phone_lookup.hpp"
#include "phone_notice.hpp"
#include "workout_link.hpp"

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace agent::android_app {

// ---------------------------------------------------------------------------
// Value types crossing the facade. These mirror the AGT* objects in
// ios/AgentBridge/AGTAgent.h one for one, minus the Foundation types.
// ---------------------------------------------------------------------------

// Same values as AGTAgentState / AGTLinkState in AGTAgent.h, so the JNI shim
// and the Kotlin side can share one enum.
enum class AgentStateUi : std::uint8_t {
    idle,
    routing,
    compressing,
    inferring,
    network,
    running_tool,
    awaiting_approval,
};

enum class LinkStateUi : std::uint8_t {
    off,
    searching,
    connecting,
    pairing_required,
    connected,
    retrying,
};

struct SensorRules {
    std::string wake_reply = "我在，请说";
    std::string gesture_reply = "收到手势";
    // NaN alerts on every reading.
    double threshold_limit = std::nan("");
    bool alert_above = true;
};

struct Response {
    std::uint32_t event_id = 0;
    std::uint32_t task_id = 0;
    bool is_error = false;
    bool is_approval_request = false;
    bool is_retry_notice = false;
    std::string text;
};

struct ToolCall {
    // The event this approval belongs to (the same id the approval_request
    // response carried); pass it back to resolve_approval_for_event so
    // concurrent turns can be answered independently.
    std::uint32_t event_id = 0;
    std::string name;
    std::string arguments;
};

struct TaskInfo {
    std::uint32_t task_id = 0;
    std::string title;
    std::string summary;
    bool active = false;
    std::uint32_t turn_count = 0;
    std::uint64_t updated_at_ms = 0;
};

struct LinkStatusUi {
    LinkStateUi state = LinkStateUi::off;
    std::string peer_name;
    std::string host;
    std::string detail;
};

enum class GlassesEventKind : std::uint8_t {
    input,         // the glasses took an input
    reply,         // the glasses showed a reply
    status,        // battery and state
    notify_stats,  // JSON array of per-app notification counts
    action,        // a soc_action ("workout", "pay", "open_link", ...)
};

struct GlassesEvent {
    GlassesEventKind kind = GlassesEventKind::input;
    std::string text;
    bool is_error = false;
    bool is_sensor = false;
    std::uint32_t event_id = 0;
    std::uint32_t task_id = 0;
    int battery = -1;
    std::string action_kind;
};

// One image with the user's message: JPEG or PNG bytes, already base64.
struct ImageInput {
    std::string media_type;  // image/jpeg or image/png
    std::string base64;
};

// Where an image came from, so the facade can reject the wrong shape early.
bool image_media_type(const std::uint8_t* bytes, std::size_t size, std::string& media_type);

struct Configuration {
    // Model provider (platform/http). Empty key with requires_api_key=false
    // and a base URL selects a local OpenAI-compatible server; no model at all
    // selects the offline stub.
    std::string provider_name;
    std::string api_key;
    bool requires_api_key = true;
    std::string model;
    std::string base_url;
    std::string router_model;
    // OpenAI-compatible: the model accepts images (Claude always does).
    bool supports_vision = false;
    bool use_openai_api = false;

    // Device identity and durable state. Empty database_path keeps tasks in
    // memory for this run.
    std::string device_id;
    std::string device_name;
    std::string database_path;
    bool confirm_clipboard = true;
    bool memory_tools = true;
    std::uint32_t wait_timeout_ms = 0;       // 0: 90 s with a model, 2 s stub
    std::uint32_t approval_timeout_ms = 0;

    // Glasses link (the phone serves their routing and inference).
    bool link_enabled = false;
    std::string link_host;  // empty: the app supplies mDNS results
    std::uint16_t link_port = 0;
    std::string link_pair_code;
    std::string link_state_path;  // empty: pairings in memory

    SensorRules sensor_rules;
};

enum class Route : std::uint8_t { automatic, new_task, resume_task };

struct SendOptions {
    Route route = Route::automatic;
    std::uint32_t task_id = 0;
    bool important = false;
    bool archive = false;
    bool search_archive = false;
};

enum class Sensor : std::uint8_t { wake_word, gesture, threshold };

// Callbacks. All optional. dispatch, when set, receives each callback and is
// how the JNI shim posts them to the Android main looper; without one they run
// on the core thread (convenient for host tests, not for UI code).
struct Callbacks {
    std::function<void(std::function<void()>)> dispatch;
    std::function<void(const Response&)> on_response;
    std::function<void(AgentStateUi)> on_state;
    std::function<void(const ToolCall&)> on_approval;
    std::function<void(const std::string&)> on_trace;
    std::function<void(const LinkStatusUi&)> on_link;
    std::function<void(const GlassesEvent&)> on_glasses_event;
};

// Why a send was refused, for the JNI layer to map to an error message.
enum class SendError : std::uint8_t {
    none,
    not_running,
    empty_text,
    text_too_long,
    queue_full,
    bad_image,
    too_many_images,
};

class AndroidAgent {
public:
    // Limits, matching AGTAgent.h so the two ports stay aligned.
    static constexpr std::size_t kMaxImages = 4;
    static constexpr std::size_t kMaxImageBytes = 3700 * 1024;
    static constexpr std::size_t kMaxMessageBytes = kTextCapacity - 1;

    // The facade does not own the platform implementations: set them before
    // start() when the link is enabled (they may be null, which disables the
    // corresponding phone tools for the glasses).
    void set_phone_sensors(link::IPhoneSensors* sensors) noexcept { sensors_ = sensors; }
    void set_phone_lookup(link::IPhoneLookup* lookup) noexcept { lookup_ = lookup; }
    // App foreground/background control (phone_apps): open an app / go home.
    void set_phone_apps(link::IPhoneApps* apps) noexcept { apps_ = apps; }
    // The maps tool (map_service.hpp). Unlike the other two it is owned by the
    // caller and driven by the core thread: the facade only calls its call()
    // (via the executor) and its pump() (in pump_link). Null disables the tool.
    void set_phone_maps(link::PhoneMapsTool* maps) noexcept { maps_ = maps; }
    void set_callbacks(Callbacks callbacks) noexcept { callbacks_ = std::move(callbacks); }

    explicit AndroidAgent(Configuration configuration) noexcept;
    ~AndroidAgent();
    AndroidAgent(const AndroidAgent&) = delete;
    AndroidAgent& operator=(const AndroidAgent&) = delete;

    // Starts the core thread and restores the persisted active task.
    bool start(std::string& error);
    // Cancels in-flight turns and joins the thread. Called by the destructor.
    void stop();

    // "Claude (claude-opus-5-5)", "离线 Stub（未配置 API Key）", ...
    const std::string& backend_description() const noexcept { return backend_description_; }
    const std::string& router_description() const noexcept { return router_description_; }
    bool supports_images() const noexcept { return supports_images_; }
    // Set when the database or the link could not be opened.
    const std::string& storage_warning() const noexcept { return storage_warning_; }
    const std::string& link_warning() const noexcept { return link_warning_; }

    // Queues a user message. Returns its event id, or 0 with the reason.
    std::uint32_t send(const std::string& text, const std::vector<ImageInput>& images,
                       const SendOptions& options, SendError& error);
    std::uint32_t send(const std::string& text, SendError& error) {
        return send(text, {}, SendOptions{}, error);
    }
    // A sensor event, answered by the local rule engine (no model).
    std::uint32_t send_sensor(Sensor sensor, const std::string& value, SendError& error);

    // Replaces the sensor rules; applies from the next sensor event.
    void update_sensor_rules(const SensorRules& rules);
    // Answers the pending approval request (the first turn awaiting one).
    void resolve_approval(bool approved);
    // Answers the approval of one event (ToolCall::event_id). False when that
    // event is not awaiting approval.
    void resolve_approval_for_event(std::uint32_t event_id, bool approved);
    // Abandons the in-flight turns (answered with error responses).
    void cancel_turn();

    // Glasses link. False when not connected.
    bool send_to_glasses(const std::string& text);
    bool send_sensor_to_glasses(Sensor sensor, const std::string& value);
    // Notification rules as JSON ({"enabled","categories","apps",...}).
    bool send_notify_rules(const std::string& rules_json);
    // A workout update for the run screen.
    bool send_workout(const link::WorkoutMsg& frame);
    // Turn-by-turn from another maps app on the phone (no route line); a
    // guide with active = false ends it. False when the link is not up.
    bool send_nav_guide(const link::NavGuideMsg& guide);
    // A pre-built link frame, for the maps tool's sink (map_service.hpp builds
    // nav_route / nav_guide frames and pushes them through it). False when the
    // link is not up.
    bool send_link_frame(const std::string& frame);
    // A phone notification the app read itself (Android NotificationListenerService)
    // for the glasses to show: the same frame ANCS would produce. The glasses
    // filter it with the rules from send_notify_rules and report counts back
    // as GlassesEventKind::notify_stats. event removed cancels a ring by uid.
    // Callers that start from Android's StatusBarNotification should use
    // post_notice() instead, so the uid is stable.
    bool send_notice(const link::PhoneNotice& notice, link::AncsEvent event);
    // Builds the PhoneNotice from what Android reports and pushes it with the
    // uid allocated for key (the shim's stable package/id/tag key), so a later
    // remove_notice(key) cancels the same ring. Returns the uid, or 0 when the
    // notification was unusable or the link is down. An empty key falls back to
    // package + title.
    std::uint32_t post_notice(const link::PhoneNoticeDraft& draft, const std::string& key);
    // The phone pulled the notification it earlier posted under this
    // package/id/tag key: post a removal for the uid it was given.
    bool remove_notice(const std::string& key);
    void pair_glasses(const std::string& code);
    void forget_glasses();
    // Latest link status, readable from any thread (callbacks also deliver it).
    // Off when the link is disabled.
    LinkStatusUi link_status() const;
    // Android discovery: the app resolves the glasses with NsdManager and
    // hands the address here when no fixed host was configured.
    void set_glasses_target(const std::string& host, std::uint16_t port);

    // The active task (first, if any) then suspended tasks, newest first.
    // Delivered on the dispatcher thread.
    void fetch_tasks(std::function<void(std::vector<TaskInfo>)> completion);
    void erase_task(std::uint32_t task_id, std::function<void(bool)> completion);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    Callbacks callbacks_;
    link::IPhoneSensors* sensors_ = nullptr;
    link::IPhoneLookup* lookup_ = nullptr;
    link::IPhoneApps* apps_ = nullptr;
    link::PhoneMapsTool* maps_ = nullptr;
    std::string backend_description_;
    std::string router_description_;
    bool supports_images_ = false;
    std::string storage_warning_;
    std::string link_warning_;
};

}  // namespace agent::android_app
