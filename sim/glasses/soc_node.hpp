#pragma once

// The SoC (trimmed Linux) side: asleep until the MCU triggers it.
//
//   off/sleep --trigger--> booting (cold boot or resume) --> active
//   active: powers the CSI receiver (full frames), runs the medium vision
//           model for triggers that need it, dispatches to SocApps, runs the
//           agent core (TieredInferenceEngine: own medium model, the phone,
//           or a cloud model), shows replies through the MCU's display
//   idle for idle_timeout_ms --> sleep (CSI off, MCU notified)

#include "agent/agent_core.hpp"
#include "capabilities.hpp"
#include "app_api.hpp"
#include "app_host.hpp"
#include "app_process.hpp"
#include "app_network.hpp"
#include "camera.hpp"
#include "devices.hpp"
#include "ipc.hpp"
#include "linux_adapters.hpp"
#include "hud_caption.hpp"
#include "nav_link.hpp"
#include "models.hpp"
#include "notify_center.hpp"
#include "power.hpp"
#include "sensors.hpp"
#include "tiered_inference.hpp"

#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <vector>

namespace agent::link {
struct RequestImageData;
}

namespace agent::glasses {

enum class SocPower : std::uint8_t { off, booting, active, sleeping };
const char* soc_power_name(SocPower power) noexcept;

struct SocConfig {
    SimTime cold_boot_ms = 900;   // From off (first trigger).
    SimTime resume_ms = 150;      // From suspend to RAM.
    SimTime idle_timeout_ms = 6000;
    SimTime asr_ms = 300;         // Speech recognition after the wake word.
    bool prefer_phone = true;     // Phone before cloud when both are there.
    // Watch mode for the SoC's vision-language model: while awake, encode a
    // frame every period into the ViT cache, so a "what moved" request finds
    // the frame of a second ago already encoded (docs/soc-prompts.md).
    bool vlm_watch = false;
    SimTime vlm_watch_period_ms = 1000;
    // Decode QR codes in every scene frame (zxing-cpp on the SoC CPU).
    bool read_qr = true;
    SimTime qr_ms = 15;
};

// What the SoC can reach beyond itself; all optional.
struct SocBackends {
    ITaskRouter* router = nullptr;      // Semantic routing (the phone's); null: local rules.
    IInferenceEngine* phone = nullptr;
    std::function<bool()> phone_up;
    IInferenceEngine* cloud = nullptr;
    std::function<bool()> cloud_up;
    // Called every tick while awake (pump the phone link).
    std::function<void()> pump;
    // Mirror a frame to the phone (soc_event / soc_response), if linked.
    std::function<void(const std::string& frame)> mirror;
    // The SoC's own model on the host (e.g. llama.cpp serving InternVL3.5),
    // with the target's timing; null keeps the simulated SimLocalLlm.
    IInferenceEngine* local_model = nullptr;
    LocalModelTiming local_timing;
    // The phone's GPS speed in km/h (< 0 unknown), over the link.
    std::function<float()> phone_speed;
};

struct SocStats {
    std::uint32_t boots = 0;
    std::uint32_t resumes = 0;
    std::uint32_t triggers = 0;
    std::uint32_t scenes = 0;
    std::uint32_t bt_wakes = 0;  // woken from suspend by the Bluetooth chip (ANCS), camera off
    SimTime bt_awake_ms = 0;     // time spent awake for those wakes
    SimTime awake_ms = 0;
};

class SocNode : private SocContext {
public:
    SocNode(SocConfig config, ICamera& camera, IIpcLink& ipc, ISceneModel& scene_model,
            SimLocalLlm& local_llm, ISpeaker& speaker, PowerMeter& power, SocBackends backends,
            LogSink log);
    ~SocNode() override;

    void add_app(SocApp* app);
    // The device hooks a process-mode app's SocContext is served from. Built
    // once at add_app; the methods it calls are the same ones the in-process
    // path calls, so the two cannot drift.
    AppProcess::Host make_app_host_hooks();
    // The app host (docs/app-host.md): if an app declares wants_lifecycle(),
    // it is registered there and gets focus/freeze/evict semantics. Called
    // from add_app; exposed for a caller that wants to override the policy
    // before apps are added.
    AppHost& host() { return *host_; }
    const AppHost& host() const { return *host_; }
    // Put an app in front (or null for the system UI). Only a hosted app can
    // take focus; an unhosted one is always "in front" on the old path.
    void focus_app(SocApp* app);
    // Memory pressure: evict background apps (largest first) until
    // need_bytes are free. Returns what was released. Never touches the app
    // in front. In-process there is no real cgroup water mark to watch, so
    // nothing calls this on its own yet: it is the hook a host with one would
    // call (docs/app-host.md §4.4), and how a test forces the scenario.
    std::size_t relieve_memory(std::size_t need_bytes);
    // The SoC's own sensors (sensors.hpp): read only while awake, as the
    // camera is. Apps read the latest reading through SocContext::sensor().
    SensorBus& sensors() { return sensors_; }
    const SensorBus& sensors() const { return sensors_; }
    // Phone notifications over ANCS (BlueZ on the SoC; notify_center.hpp).
    NotifyCenter& notify() { return *notify_; }
    const NotifyCenter& notify() const { return *notify_; }
    // The Bluetooth chip's host-wake line: a notification arrived. A sleeping
    // SoC resumes for busy_ms to handle it (no camera) and sleeps again.
    void radio_wake(SimTime busy_ms = 300);
    // Whether the glasses are worn (the MCU's proximity sensor).
    void set_notify_worn(std::function<bool()> worn) { notify_worn_ = std::move(worn); }
    // The head's orientation and steadiness, from the MCU's IMU (the simulator
    // wires this to McuNode::head_input()). Apps poll it through SocContext.
    void set_head_input(std::function<HeadInput()> head) { head_input_ = std::move(head); }
    // Recorded phone traffic (app_network.hpp): an app's answer by URL, if a
    // session supplied one. Set by the simulator when a bundle has network.jsonl.
    void set_app_network(const AppNetwork* network) { app_network_v_ = network; }
    // The phone's routes for apps to start navigation with (phone_route); the
    // simulator points this at its session's route list for the whole run.
    void set_phone_routes(const std::vector<link::NavRouteMsg>* routes) { phone_routes_ = routes; }
    // The display the MCU drives: cards the SoC sends land there (on hardware
    // as template frames over the core link).
    void set_display(Display* display) { display_ = display; }
    // The MCU's navigation guide (start with a route, stop, is it running).
    struct NavHooks {
        std::function<void(const NavRoute&)> start;
        std::function<void()> stop;
        std::function<bool()> active;
        // The phone plans and drives navigation itself ("导航到 X"): the SoC
        // delegates to the phone's maps session, which offers alternatives and
        // pushes the frames the glasses decode. Empty: no phone maps, so the
        // app falls back to a route the session already has (phone_route).
        std::function<std::string(const std::string& dest, const std::string& mode)> maps_route;
        // Ends navigation on the phone's maps session too ("结束导航"), so it
        // stops pushing fixes and does not later report an arrival. Empty: none.
        std::function<void()> maps_stop;
    };
    void set_nav_hooks(NavHooks hooks) { nav_ = std::move(hooks); }
    // The current hooks, so a caller can add one field (the simulator wires
    // the phone maps' maps_route after construction).
    NavHooks& nav_hooks() { return nav_; }

    // Running: commands go to the phone's workout; the backdrop to the MCU.
    struct WorkoutHooks {
        std::function<bool(const std::string&)> command;
        std::function<void(link::RunBackdrop)> backdrop;
        std::function<bool()> active;
    };
    void set_workout_hooks(WorkoutHooks hooks) { workout_ = std::move(hooks); }
    // The MCU's captions: answers scroll, translations follow their text
    // (on hardware a caption frame with the text, sent once).
    struct CaptionHooks {
        std::function<void(const std::string& text, bool translation, const CaptionAnchor& anchor)> show;
        std::function<CaptionAnchor(float x, float y)> capture;
    };
    void set_caption_hooks(CaptionHooks hooks) { captions_ = std::move(hooks); }
    bool phone_up() const { return phone_connected(); }
    // Must be called once after apps are added (reads the tool catalog).
    bool start(std::string& error);
    void tick(SimTime now);

    // SoC CSI receiver (SoC tap of the MIPI splitter).
    void on_frame(const FramePtr& frame);
    // The user's words after the wake word, buffered by the audio front end.
    // A new command clears any previous claim, so each trigger's words can be
    // claimed once.
    void set_utterance(const std::string& text) {
        utterance_ = text;
        utterance_claimed_ = false;
    }
    // Input from the phone (Wi-Fi wake): ask the agent directly.
    void remote_input(const AgentEvent& event);

    // The frame the SoC saw when the agent was asked about an event (the
    // image a vision-language model gets); null when none.
    FramePtr frame_for_event(std::uint32_t event_id) const;
    // The frame as it is sent to a remote model: one 448x448 JPEG at q85,
    // base64, when the vision policy says the event is about what the wearer
    // sees and a frame was recorded (docs/soc-prompts.md section 8). False
    // otherwise. The bytes live in the caller's RequestImageData (never in
    // the core's InferenceRequest).
    bool event_image(std::uint32_t event_id, link::RequestImageData& out) const;
    // Whether a request is about what the wearer sees (sim/glasses/vision_policy.hpp:
    // the visual tasks and questions about the scene). Only those are shown
    // the frame by a model asked directly, so a text-only request is not
    // billed for an image.
    bool visual_event(std::uint32_t event_id) const;
    // The frames the vision-language model gets for an event, oldest first:
    // the frame when asked, preceded for the motion task by the frame about
    // a second earlier (one already in the ViT cache when there is one).
    std::vector<FramePtr> vlm_frames(std::uint32_t event_id) const;
    // A local model request waits for the host; poll_host() advances it
    // without moving the SoC's virtual time (simulator lockstep).
    bool waiting_on_host() const { return tiered_->waiting_on_host(); }
    void poll_host();

    SocPower power() const { return power_state_; }
    const SocStats& stats() const { return stats_; }
    const TieredInferenceEngine& inference() const { return *tiered_; }
    AgentState agent_state() const { return core_->state(); }

private:
    class Output;
    struct Pending {
        Trigger trigger;
        SimTime ready_at = 0;  // ASR delay for voice triggers.
    };
    struct SceneJob {
        bool active = false;
        Trigger trigger;
        FramePtr frame;
        SimTime done_at = 0;
    };

    // SocContext
    SimTime now() const override { return now_; }
    // The head's orientation and steadiness, from the MCU's IMU via a hook the
    // simulator wires (GlassesSimulator). Zero when there is no IMU or no hook.
    HeadInput head_input() const override { return head_input_ ? head_input_() : HeadInput{}; }
    // The latest SoC frame's average luma, 0..1 (0.5 before any frame). An AR
    // overlay tints itself with it so it sits in the scene's light.
    float ambient_light() const override;
    // The latest SoC frame (the CSI tap's newest picture); null before one
    // arrives. An AR app draws it as its background instead of black.
    // Granted by focus, not by process lifetime (docs/app-host.md §4.6): a
    // frozen app sees no new frame, and nothing at all on the way back until a
    // fresh one arrives.
    FramePtr camera_frame() const override;
    // The luma of last_frame_ regardless of who is in front (ambient_light()
    // goes through it after the grant check).
    float ambient_light_of_last_frame() const;
    void show(const std::string& text) override;
    void speak(const std::string& text) override;
    std::uint32_t ask(const std::string& text, Escalation where) override;
    void keep_awake(SimTime ms) override;
    std::string take_utterance() override;
    std::string utterance() const override { return utterance_; }
    // Take the words and mark them handled: the first app to claim gets them,
    // later apps get "" (so exactly one app acts on one command).
    std::string claim_utterance() override;
    bool phone_connected() const override;
    void log(const std::string& text) override;
    bool can_see_locally(VlmTask task) const override;
    bool can_see_in_cloud(VlmTask task) const override;
    VisionSide vision_side(VlmTask task) const override;
    bool local_vision_model() const override { return backends_.local_model != nullptr; }
    bool cloud_vision_model() const override {
        return backends_.cloud != nullptr && (!backends_.cloud_up || backends_.cloud_up());
    }
    bool hand_off(const std::string& kind, const std::string& payload) override;
    void show_card(HudLayer layer, HudCard card) override;
    void clear_card(HudLayer layer) override;
    // The app in front is done (SocContext::release_focus): it leaves the
    // front, so it is not ticked and the camera is revoked. Its last card
    // stays up.
    void release_focus() override;
    std::string lookup_app(const std::string& url) const override;
    // The session's route to this destination, if a navigation replay has one
    // (only a route line and its steps; the MCU follows fixes from there).
    bool phone_route(const std::string& dest, NavRoute& out) const override;
    std::string maps_route(const std::string& dest, const std::string& mode) override;
    void start_navigation(const NavRoute& route) override;
    void stop_navigation() override;
    bool navigating() const override;
    bool workout_command(const std::string& command) override {
        return workout_.command && phone_connected() && workout_.command(command);
    }
    void set_run_backdrop(link::RunBackdrop backdrop) override {
        if (workout_.backdrop) workout_.backdrop(backdrop);
    }
    bool working_out() const override { return workout_.active && workout_.active(); }
    void anchor_next_ask(float x, float y) override;
    const SensorReading* sensor(const std::string& id) const override {
        return sensors_.latest(id);
    }

    void wake(SimTime now, const char* why);
    void set_power(SocPower state);
    void dispatch(const Trigger& trigger, const SceneResult* scene);
    void run_scene();
    bool busy() const;
    void deliver_reply(const AgentResponse& response);

    SocConfig config_;
    ICamera& camera_;
    IIpcLink& ipc_;
    ISceneModel& scene_model_;
    SimLocalLlm& local_llm_;
    ISpeaker& speaker_;
    PowerMeter& power_;
    SocBackends backends_;
    LogSink log_;
    std::vector<SocApp*> apps_;
    // The subset of apps_ that runs in its own process (app_process.hpp). Kept
    // apart because they also need the camera ring fed; everything else about
    // them is the ordinary SocApp path.
    std::vector<AppProcess*> processes_;

    SimTime now_ = 0;
    SocPower power_state_ = SocPower::off;
    SimTime ready_at_ = 0;
    SimTime active_since_ = 0;
    SimTime last_busy_ = 0;
    SimTime keep_awake_until_ = 0;
    std::deque<FramePtr> frames_;
    std::deque<Pending> triggers_;
    SceneJob scene_job_;
    std::string utterance_;
    bool utterance_claimed_ = false;  // an app has claimed this trigger's words
    SocApp* current_app_ = nullptr;
    struct Asker {
        SocApp* app = nullptr;
        Escalation hint = Escalation::automatic;
    };
    std::map<std::uint32_t, Asker> askers_;
    FramePtr last_frame_;
    struct EventFrames {
        FramePtr now;
        FramePtr before;  // about vlm_watch_period_ms earlier
    };
    void record_event_frames(std::uint32_t event_id);
    void note_visual(std::uint32_t event_id, const char* text);
    std::map<std::uint32_t, EventFrames> event_frames_;
    std::map<std::uint32_t, VlmTask> event_tasks_;
    // Events whose request is about what the wearer sees (vision_policy.hpp);
    // a text-only request is not shown a frame.
    std::map<std::uint32_t, bool> event_visual_;
    std::deque<FramePtr> history_;  // the last ~2 s of SoC frames
    // The frame questions refer to while an app reacts to a scene or a reply:
    // every step of a multi-step inference uses the same frame (its KV and
    // ViT output are reused), not whatever the camera shows by then.
    FramePtr pinned_frame_;
    MotionState motion_;  // the MCU's latest activity (triggers, motion messages)
    Ambient ambient_ = Ambient::unknown;
    // The last scene analysis, for the context of delegated requests.
    std::string last_scene_path_;  // "traffic/riding (出行 › 骑行)"
    SimTime last_scene_at_ = 0;
    SimTime blur_wait_since_ = 0;  // waiting for a steady frame since
    bool blur_waiting_ = false;
    SimTime last_watch_ = 0;
    SocStats stats_;
    SensorBus sensors_;  // the SoC's sensor plug-ins, read while active

    std::unique_ptr<Output> output_;
    std::unique_ptr<AppHost> host_;
    std::unique_ptr<TieredInferenceEngine> tiered_;
    linux_port::FixedEventQueue events_;
    linux_port::LinuxAgentStore store_;
    linux_port::StubTaskRouter local_router_;
    linux_port::ApproxTokenCounter tokens_;
    linux_port::BoundedExtractiveCompressor compressor_;
    linux_port::DemoToolExecutor tools_;
    linux_port::LoopbackNetworkClient network_;
    // Verdicts from the glasses' capability list (docs/agent-boundaries.md).
    CapabilityPolicy policy_{link::glasses_capabilities()};
    struct NoRules final : IRuleEngine {
        bool evaluate(const AgentEvent&, AgentDecision&) noexcept override { return false; }
    } rules_;
    std::unique_ptr<AgentCore> core_;
    std::unique_ptr<NotifyCenter> notify_;
    SimTime bt_until_ = 0;
    std::function<bool()> notify_worn_;
    std::function<HeadInput()> head_input_;
    Display* display_ = nullptr;
    std::string shown_card_;  // the card last logged, so a redraw is not a new log line
    const AppNetwork* app_network_v_ = nullptr;
    const std::vector<link::NavRouteMsg>* phone_routes_ = nullptr;
    NavHooks nav_;
    WorkoutHooks workout_;
    CaptionHooks captions_;
    CaptionAnchor pending_anchor_;
    std::map<std::uint32_t, CaptionAnchor> anchors_;  // by event
    std::map<std::uint32_t, bool> translations_;      // events that ask for a translation
    std::uint32_t next_event_ = 1;
};

}  // namespace agent::glasses
