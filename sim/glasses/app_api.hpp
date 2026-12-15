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
#include "workout_link.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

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

// What a SoC app may do.
class SocContext {
public:
    virtual ~SocContext() = default;
    virtual SimTime now() const = 0;
    // The head's orientation and steadiness (HeadInput), from the MCU's IMU.
    // Zero when there is no IMU. Poll it from on_tick for head control.
    virtual HeadInput head_input() const { return {}; }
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
    // A real vision-language model runs on the SoC (InternVL), not only the
    // simulated keyword model: local translation and description are good.
    virtual bool local_vision_model() const { return false; }
    // A cloud model the SoC reaches directly, which can be shown the frame:
    // the stand-in for the on-device vision model when there is none. (A
    // phone over the link carries text only, never frames.)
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
