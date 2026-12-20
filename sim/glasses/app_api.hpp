#pragma once

// Application API of the glasses (docs/glasses-sim.md, "开发应用").
//
// An application is split along the hardware:
//
//   McuSkill  runs on the MCU, inside the perception task, for every tiny-
//             model result and sensor event. It must be bounded and
//             allocation-free (it will be compiled for FreeRTOS). It decides
//             whether an event is worth waking the SoC, by filling a Trigger.
//             It can also act alone: show a line, buzz the haptic motor.
//
//   SocApp    runs on the SoC (Linux) once it is awake. It receives the
//             triggers it wants together with the medium model's scene
//             analysis, and can show, speak, or ask the agent; the agent's
//             answer comes from the SoC's medium model, the phone, or a cloud
//             model (Escalation).
//
// Write an app as a pair, register both with GlassesSimulator, and replay
// scenarios against it. Sample apps: sim/glasses/sample_apps.*.

#include "agent/types.hpp"
#include "hud_ui.hpp"
#include "sensors.hpp"
#include "sim_types.hpp"
#include "vision_policy.hpp"
#include "vlm_prompts.hpp"
#include "workout_link.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace agent::glasses {

// What an MCU skill may do. All calls are non-blocking and bounded.
class McuContext {
public:
    virtual ~McuContext() = default;
    virtual SimTime now() const = 0;
    // A short line on the display (the MCU drives it directly).
    virtual void show(const char* text) = 0;
    virtual void haptic() = 0;
    virtual bool soc_awake() const = 0;
    // The latest reading of an MCU sensor by id (sensors.hpp), e.g.
    // "temperature"; null when no such sensor is attached or it has not
    // published yet.
    virtual const SensorReading* sensor(const std::string& id) const {
        (void)id;
        return nullptr;
    }
};

class McuSkill {
public:
    virtual ~McuSkill() = default;
    virtual const char* name() const = 0;
    // One tiny-model result (label none included). Return true with wake
    // filled to wake / notify the SoC.
    virtual bool on_perception(const PerceptionResult& result, McuContext& ctx, Trigger& wake) {
        (void)result;
        (void)ctx;
        (void)wake;
        return false;
    }
    virtual bool on_sensor(const SensorEvent& event, McuContext& ctx, Trigger& wake) {
        (void)event;
        (void)ctx;
        (void)wake;
        return false;
    }
};

// Fixed-size helper for skills: fire after `hits` detections within
// `window_ms`, then stay quiet for `cooldown_ms`.
class Debouncer {
public:
    Debouncer(std::uint8_t hits, SimTime window_ms, SimTime cooldown_ms)
        : hits_(hits), window_ms_(window_ms), cooldown_ms_(cooldown_ms) {}

    bool hit(SimTime now) {
        if (now < quiet_until_) {
            return false;
        }
        if (count_ == 0 || now - first_ > window_ms_) {
            first_ = now;
            count_ = 0;
        }
        if (++count_ < hits_) {
            return false;
        }
        count_ = 0;
        quiet_until_ = now + cooldown_ms_;
        return true;
    }

private:
    std::uint8_t hits_;
    SimTime window_ms_;
    SimTime cooldown_ms_;
    std::uint8_t count_ = 0;
    SimTime first_ = 0;
    SimTime quiet_until_ = 0;
};

// The head, as an app sees it: where it points and how steady it is. Polled
// from on_tick (or on_trigger) for head-controlled interaction -- a game aims
// by turning the head and firing while it is still. yaw_deg is the integrated
// gyro (turning left is positive); pitch_deg positive looking down; rate the
// current angular speed (rad/s); still_ms how long the head has been still
// (|gyro| under ~0.25 rad/s). All from the MCU's IMU; zero/unknown when there
// is no IMU.
struct HeadInput {
    float yaw_deg = 0;
    float pitch_deg = 0;
    float rate = 0;        // rad/s
    SimTime still_ms = 0;
};

// ---------------------------------------------------------------- lifecycle

// The app host's bounded state for one app (docs/app-host.md §4.5).
//
// A fixed buffer the app writes its own structure into before the host ends
// its process: 4 KiB, and the host refuses (returns false from on_suspend)
// anything larger rather than growing the budget. Not a memory image -- the
// layout is the app's, versioned, and the host never interprets it.
constexpr std::size_t kSocStateCap = 4096;

class SocStateWriter {
public:
    // put_* return false when the buffer is full; nothing is truncated
    // silently (the app decides what to drop). put_text is length-prefixed.
    bool put_u8(std::uint8_t v) { return put(&v, sizeof(v)); }
    bool put_u16(std::uint16_t v) { return put(&v, sizeof(v)); }
    bool put_u32(std::uint32_t v) { return put(&v, sizeof(v)); }
    bool put_i32(std::int32_t v) { return put(&v, sizeof(v)); }
    bool put_float(float v) { return put(&v, sizeof(v)); }
    bool put_text(const std::string& text) {
        if (text.size() > 0xFFFFu) return false;
        const auto n = static_cast<std::uint16_t>(text.size());
        return put_u16(n) && put(text.data(), text.size());
    }
    // The app's own format version, written at the start of the payload. A
    // host that restores state whose version the app no longer knows must let
    // the app discard it (SocStateReader::version()).
    void set_version(std::uint32_t v) {
        version_ = v;
        if (size_ >= sizeof(v)) {
            std::memcpy(buf_.data(), &v, sizeof(v));
        }
    }
    std::uint32_t version() const { return version_; }
    bool ok() const { return ok_; }
    std::size_t size() const { return size_; }
    const std::uint8_t* data() const { return buf_.data(); }

private:
    bool put(const void* data, std::size_t n) {
        if (!ok_) return false;
        if (size_ + n > buf_.size()) {
            ok_ = false;
            return false;
        }
        if (n > 0) std::memcpy(buf_.data() + size_, data, n);
        size_ += n;
        return true;
    }

    std::array<std::uint8_t, kSocStateCap> buf_{};
    std::size_t size_ = 4;  // the version word is reserved, see set_version
    std::uint32_t version_ = 0;
    bool ok_ = true;

    friend class SocStateReader;
};

class SocStateReader {
public:
    // Empty: no state was saved (the app returned false from on_suspend).
    SocStateReader() = default;
    SocStateReader(const std::uint8_t* data, std::size_t size) : data_(data), size_(size) {
        if (size_ < 4) {
            size_ = 0;
            bad_ = true;
            return;
        }
        std::memcpy(&version_, data_, sizeof(version_));
        at_ = 4;
    }
    // get_* return false when the buffer ends early (a truncated or foreign
    // state); check ok() once at the end rather than every read.
    bool get_u8(std::uint8_t& v) { return get(&v, sizeof(v)); }
    bool get_u16(std::uint16_t& v) { return get(&v, sizeof(v)); }
    bool get_u32(std::uint32_t& v) { return get(&v, sizeof(v)); }
    bool get_i32(std::int32_t& v) { return get(&v, sizeof(v)); }
    bool get_float(float& v) { return get(&v, sizeof(v)); }
    bool get_text(std::string& text) {
        std::uint16_t n = 0;
        if (!get_u16(n) || at_ + n > size_) {
            bad_ = true;
            return false;
        }
        text.assign(reinterpret_cast<const char*>(data_ + at_), n);
        at_ += n;
        return true;
    }
    std::uint32_t version() const { return version_; }
    bool ok() const { return !bad_; }
    bool empty() const { return size_ == 0; }
    // The bytes as the host holds them, version word included. A process-mode
    // host hands these back verbatim (app_process.cpp), so the app's own
    // layout, not the host's, is what survives.
    const std::uint8_t* data() const { return data_; }
    std::size_t size() const { return size_; }

private:
    bool get(void* out, std::size_t n) {
        if (bad_ || at_ + n > size_) {
            bad_ = true;
            return false;
        }
        std::memcpy(out, data_ + at_, n);
        at_ += n;
        return true;
    }

    const std::uint8_t* data_ = nullptr;
    std::size_t size_ = 0;
    std::size_t at_ = 0;
    std::uint32_t version_ = 0;
    bool bad_ = false;
};

// Why the user sees the app again (docs/app-host.md §4.5). The two cases are
// not interchangeable: after an eviction the process is new and only what
// on_suspend wrote survives; after a freeze the memory is intact and only the
// host's grants were revoked.
enum class ResumeReason : std::uint8_t {
    shown,     // the process survived (was frozen): nothing was lost
    restored,  // a fresh process after an eviction: `in` is the saved state
};
inline const char* resume_reason_name(ResumeReason why) noexcept {
    switch (why) {
        case ResumeReason::shown: return "shown";
        case ResumeReason::restored: return "restored";
    }
    return "?";
}

// The closed capability catalog's names (docs/app-host.md §6.5). An app asks
// ctx.granted(capability::kCameraFrames) instead of guessing from a call's
// outcome; the host's ruling is the `caps` array of the hello message.
namespace capability {
inline constexpr const char* kDisplayApp = "display.app";
inline constexpr const char* kDisplayToast = "display.toast";
inline constexpr const char* kDisplayAlert = "display.alert";
inline constexpr const char* kAudioSpeak = "audio.speak";
inline constexpr const char* kVoiceHear = "voice.hear";
inline constexpr const char* kCameraFrames = "camera.frames";
inline constexpr const char* kAgentAsk = "agent.ask";
inline constexpr const char* kSensorRead = "sensor.read";
inline constexpr const char* kLinkStatus = "link.status";
inline constexpr const char* kLinkHandoff = "link.handoff";
}  // namespace capability

// What the host said about the app's last SocContext request. A capability the
// app did not get is answered `denied` explicitly (host reply ok=false,
// error="denied") and shows up here -- never as a silent no-op the app cannot
// tell from success (docs/app-host.md §6.5).
enum class CallStatus : std::uint8_t { ok, denied, failed };
inline const char* call_status_name(CallStatus status) noexcept {
    switch (status) {
        case CallStatus::ok: return "ok";
        case CallStatus::denied: return "denied";
        case CallStatus::failed: return "failed";
    }
    return "?";
}

// What a SoC app may do.
class SocContext {
public:
    virtual ~SocContext() = default;
    // Whether the host granted `capability` right now (one of capability::k*).
    // In-process compiled-in apps are first-party and always allowed. A
    // process-mode app reads the host's ruling from the hello and sees
    // runtime revocations as events, so this is a local, cheap check.
    virtual bool granted(const char* cap) const {
        (void)cap;
        return true;
    }
    // The outcome of the last synchronous/awaited capability call.
    virtual CallStatus last_status() const { return CallStatus::ok; }
    virtual SimTime now() const = 0;
    // The head's orientation and steadiness (HeadInput), from the MCU's IMU.
    // Zero when there is no IMU. Poll it from on_tick for head control.
    virtual HeadInput head_input() const { return {}; }
    // The average brightness of what the SoC's camera sees right now, 0 (dark)
    // .. 1 (bright), from the latest frame's luma. An AR overlay uses it to
    // match the scene -- a sprite tinted to the ambient light reads as part of
    // the world instead of pasted on it. 0.5 when there is no frame yet.
    virtual float ambient_light() const { return 0.5f; }
    // The latest frame the SoC's camera delivered (its CSI tap), or null before
    // the first one / while the SoC's stream is off. Borrowed: hold it only
    // while you use it. An AR app draws it behind its own content -- the screen
    // image the simulator renders is what the panel emits, and a panel has no
    // world behind it, so an app that wants a passthrough look paints one.
    virtual FramePtr camera_frame() const { return nullptr; }
    // Display (sent to the MCU, which drives the panel) and speaker (TTS).
    virtual void show(const std::string& text) = 0;
    virtual void speak(const std::string& text) = 0;
    // Ask the agent; the reply arrives in on_reply of the app that asked
    // (and is shown and spoken by default). Returns the event id, 0 when the
    // agent's queue is full or the text is too long.
    virtual std::uint32_t ask(const std::string& text, Escalation where = Escalation::automatic) = 0;
    // Stay awake at least this long (e.g. waiting for a follow-up).
    virtual void keep_awake(SimTime ms) = 0;
    // What the user said after the wake word (ASR on the SoC). Three views on
    // the same words, for the case where more than one app hears one command
    // (a game starting on "开始射箭" while the voice assistant also hears it):
    //   utterance()       peek -- the words, without consuming them. Anyone can
    //                     read it; empty when nothing was said.
    //   claim_utterance() take the words AND mark them handled: returns them the
    //                     first time, "" afterwards, so exactly one app acts on
    //                     a command. An app that decides to handle a command
    //                     claims it; others that peek first and see it claimed
    //                     stay out of the way.
    //   take_utterance()  the old consuming take, kept for compatibility; it is
    //                     claim_utterance().
    virtual std::string utterance() const { return {}; }
    virtual std::string claim_utterance() { return take_utterance(); }
    virtual std::string take_utterance() = 0;
    virtual bool phone_connected() const = 0;
    virtual void log(const std::string& text) = 0;
    // Vision capability boundary (sim/glasses/vision_policy.hpp): whether
    // the SoC's own vision model may take this task over the frame, or a
    // cloud model the SoC reaches directly may. The policy table decides,
    // not the caller: a task the small model cannot do (motion, long text)
    // is not local even when a local model runs.
    virtual bool can_see_locally(VlmTask task) const { (void)task; return false; }
    virtual bool can_see_in_cloud(VlmTask task) const { (void)task; return false; }
    // The one vision routing decision for a fixed visual task
    // (vision_policy.hpp: vision_side_for): local when a real local model may
    // take it, otherwise the reachable remote side in the preferred order
    // (phone first by default; the SoC's direct cloud is the fallback). Apps
    // ask this instead of chaining "local? cloud?" themselves.
    virtual VisionSide vision_side(VlmTask task) const { (void)task; return VisionSide::none; }
    // A real vision-language model runs on the SoC (InternVL), not only the
    // simulated keyword model.
    virtual bool local_vision_model() const { return false; }
    // A cloud model the SoC reaches directly, which can be shown the frame:
    // the stand-in for the on-device vision model when there is none. (A
    // phone over the link can also be shown the frame; use vision_side() to
    // pick the tier.)
    virtual bool cloud_vision_model() const { return false; }
    // Hands a confirmed action to the phone (kind "pay" / "open_link" with
    // the QR text); the phone opens the payment app or the link. False when
    // the phone is not connected.
    virtual bool hand_off(const std::string& kind, const std::string& payload) {
        (void)kind;
        (void)payload;
        return false;
    }
    // The color display (hud_ui.hpp): a card on a layer (sent to the MCU as a
    // template, which renders it), and clearing it.
    virtual void show_card(HudLayer layer, HudCard card) {
        (void)layer;
        (void)card;
    }
    virtual void clear_card(HudLayer layer) { (void)layer; }
    // This app is done and gives up the front. Its last card stays on screen
    // (a score or "done" screen is the app's last word), but it stops getting
    // ticks and the camera, and the voice channel is free again
    // (docs/app-host.md §8). A hosted app calls this when it finishes; an
    // unhosted one has no front to give up and this does nothing.
    virtual void release_focus() {}
    // Turn-by-turn guidance on the MCU: the SoC hands over the route once,
    // the MCU follows progress and updates the screen while the SoC sleeps.
    // The next ask() is about text at (x, y) in the current camera image
    // (0..1): its answer is shown as a label that follows that text.
    virtual void anchor_next_ask(float x, float y) {
        (void)x;
        (void)y;
    }
    // The phone's answer to an app's internet request (a menu behind a table
    // code, an order confirmation), from the session's recorded traffic
    // (app_network.hpp). Null when nothing recorded matches: the app falls
    // back to its own data.
    virtual std::string lookup_app(const std::string& url) const {
        (void)url;
        return {};
    }
    // The route the phone's maps app has for this destination (a session's
    // navigation.jsonl, navigation_replay.hpp): the app starts navigation
    // with it instead of inventing one. False when the phone has none.
    virtual bool phone_route(const std::string& dest, NavRoute& out) const {
        (void)dest;
        (void)out;
        return false;
    }
    // Asks the phone to plan a route and drive the glasses itself: the phone's
    // maps session (a product phone's phone_maps; the simulator's mock) offers
    // alternatives (nav_routes), starts the chosen route (nav_route) and pushes
    // position fixes (nav_fix) and turn guidance (nav_guide), which the glasses
    // decode and draw. Returns the phone's short reply to speak ("正在规划到…"),
    // or empty when no phone/maps is available. Async: the route arrives later.
    virtual std::string maps_route(const std::string& dest, const std::string& mode = "walking") {
        (void)dest;
        (void)mode;
        return {};
    }
    virtual void start_navigation(const NavRoute& route) { (void)route; }
    virtual void stop_navigation() {}
    virtual bool navigating() const { return false; }
    // A workout on the phone: "start", "pause", "resume", "end" (the phone
    // records it and streams workout frames to the MCU). False when the
    // phone is not connected.
    virtual bool workout_command(const std::string& command) {
        (void)command;
        return false;
    }
    // What the run screen shows behind its numbers while following a route.
    virtual void set_run_backdrop(link::RunBackdrop backdrop) { (void)backdrop; }
    virtual bool working_out() const { return false; }
    // The latest reading of an SoC sensor by id (sensors.hpp), e.g.
    // "soc_temperature"; null when none is attached or it has not published.
    // SoC sensors are read only while the SoC is awake.
    virtual const SensorReading* sensor(const std::string& id) const {
        (void)id;
        return nullptr;
    }
};

class SocApp {
public:
    virtual ~SocApp() = default;
    virtual const char* name() const = 0;
    virtual bool wants(const Trigger& trigger) const = 0;
    // Whether the app wants to be told about the app host's lifecycle at all
    // (docs/app-host.md §4). Only a host that runs apps as separate processes
    // (--app-dir, or the in-process shim) asks; a compiled-in app under the
    // plain simulator keeps its old behaviour and is never frozen or evicted.
    // A plugin declares it in its descriptor.
    virtual bool wants_lifecycle() const { return false; }
    // The words that launch this app from the background: the host's launcher
    // asks a frozen app this before it is brought forward, because a frozen
    // app is never asked anything else (docs/app-host.md §8). Only consulted
    // for hosted apps; empty words / false means "voice cannot start me".
    virtual bool wants_utterance(const std::string& words) const {
        (void)words;
        return false;
    }
    // The host is about to end this process: capacity (LRU) or memory
    // pressure. Write what you need into `out`; return false for "nothing
    // worth keeping" (the host just kills the process). Bounded: 4 KiB.
    virtual bool on_suspend(SocStateWriter& out) {
        (void)out;
        return false;
    }
    // Back in front. `why` says whether in-memory state survived; away_ms is
    // how long the user was gone. on_tick's clock is the host's clock and it
    // did NOT stop while the app was frozen (docs/app-host.md §4.7): the next
    // `now` is larger by about away_ms, so anything measured with
    // `now - last` has to be re-anchored here. The host does not replay the
    // ticks that were missed.
    virtual void on_resume(ResumeReason why, SocStateReader& in, SimTime away_ms) {
        (void)why;
        (void)in;
        (void)away_ms;
    }
    // What the app is interested in, as data (docs/app-host.md §12 step 2).
    // A host that runs the app as a separate process cannot ask it "do you
    // want this trigger?" per event -- the app may be frozen, and a round trip
    // per app per event is not a design. So the app declares it once at
    // startup and the host dispatches from the declaration.
    //
    // An in-process app need not override this: wants() answers directly, and
    // the host only consults the declaration for a process-mode app. An app
    // that runs both ways should override both, and describe() should agree
    // with wants() -- a test checks exactly that for the reference app.
    struct Interests {
        std::vector<TriggerReason> reasons;  // empty: no trigger dispatches to it
        std::vector<Label> labels;           // empty: any label of a wanted reason
        std::vector<std::string> launch_words;  // substrings that start it by voice
    };
    virtual Interests describe() const { return {}; }
    // Run the medium vision model on a fresh frame before on_trigger.
    virtual bool needs_scene(const Trigger& trigger) const {
        return trigger.reason == TriggerReason::perception;
    }
    // The same, knowing what the user said after the wake word (empty for
    // other triggers): a voice command about what is in view needs a scene.
    virtual bool needs_scene_for(const Trigger& trigger, const std::string& utterance) const {
        (void)utterance;
        return needs_scene(trigger);
    }
    // scene is null when needs_scene was false.
    virtual void on_trigger(const Trigger& trigger, const SceneResult* scene, SocContext& ctx) = 0;
    // Called every tick while the SoC is awake (docs/glasses-sim.md). For apps
    // with a loop of their own -- a game, an animation, anything that advances
    // with time rather than only on triggers. Read the head with ctx.head_input()
    // and keep the SoC awake with ctx.keep_awake() while it runs. Default: does
    // nothing, so existing apps are unaffected.
    virtual void on_tick(SimTime now, SocContext& ctx) {
        (void)now;
        (void)ctx;
    }
    // The agent answered a question this app asked. Return false to let the
    // default output (show + speak) happen, true when the app handled it.
    virtual bool on_reply(const AgentResponse& response, Escalation answered_by, SocContext& ctx) {
        (void)response;
        (void)answered_by;
        (void)ctx;
        return false;
    }
};

}  // namespace agent::glasses
