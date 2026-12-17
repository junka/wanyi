#pragma once

// The whole glasses on one virtual clock: MIPI camera (split to both
// cores), MCU, SoC, the IPC link between them, display, speaker and power
// rails. Inputs come from a scenario script or the API below; the phone and
// the cloud are optional backends of the SoC (SocBackends).
//
//   GlassesSimulator sim(config, backends, log);
//   SampleApps apps = SampleApps::create();
//   apps.install(sim);
//   sim.start(error);
//   sim.play(scenario);
//   sim.run_until(scenario.end + 10000);

#include "app_api.hpp"
#include "app_network.hpp"
#include "camera.hpp"
#include "devices.hpp"
#include "ipc.hpp"
#include "imu.hpp"
#include "microled_panel.hpp"
#include "mcu_node.hpp"
#include "models.hpp"
#include "navigation_replay.hpp"
#include "phone_maps_sim.hpp"
#include "power.hpp"
#include "scenario.hpp"
#include "sensors.hpp"
#include "soc_node.hpp"

#include <deque>
#include <memory>
#include <string>

namespace agent::glasses {

// Which MCU the simulation models (docs/mcu-perception.md).
enum class McuProfile : std::uint8_t {
    generic,  // A small Cortex-M with a 64x48 luma thumbnail.
    stm32n6,  // STM32N6: DCMIPP NN pipe (RGB), Neural-ART NPU figures.
};

struct GlassesConfig {
    std::uint32_t seed = 1;
    CameraConfig camera;
    TinyModelConfig tiny_model;
    SimTime scene_model_ms = 280;
    SimTime local_llm_ms = 450;
    IpcConfig ipc;
    SocConfig soc;
    PowerProfile power;
    // The micro-display part (microled_panel.hpp); --panel sets it. The MCU
    // renders the UI into this spec's frame memory.
    MicroLedSpec panel;
    // Hold virtual time while the SoC waits for a host model (fast replays),
    // so the host's speed never leaks into the target's timing.
    bool lockstep = false;
    // A CJK .ttf/.ttc for the display renderer (empty: system fonts).
    std::string font;
};

// Applies the STM32N6 figures: an RGB NN pipe of nn_size, NPU latency and
// power (public ST figures, see docs/mcu-perception.md; measure your board).
void apply_mcu_profile(GlassesConfig& config, McuProfile profile, int nn_size = 192);

// Everything a front end (web viewer, SDL window) shows about the state.
struct SimSnapshot {
    SimTime t = 0;
    SocPower soc = SocPower::off;
    AgentState agent = AgentState::idle;
    SceneTruth scene;
    std::uint32_t fps = 0, mcu_fps = 0, soc_fps = 0;
    std::uint32_t frames = 0, mcu_frames = 0, soc_frames = 0;
    std::uint32_t inferences = 0, triggers = 0, haptics = 0;
    std::uint32_t boots = 0, resumes = 0, scenes = 0;
    double mcu_cpu_pct = 0, awake_pct = 0, avg_mw = 0, battery_h = 0;
    std::array<std::uint32_t, 4> tiers{};  // By Escalation (automatic = offline).
    // Each rail's energy so far, in the meter's order (ids in rail_id).
    std::vector<RailSample> rails;
    SimTime soc_npu_ms = 0;  // The SoC's own language/vision model.
    SimTime soc_cpu_ms = 0;  // What stays on the SoC CPU around it.
    // IMU (when one is attached): the MCU's verdict and features, the
    // phone's GPS speed, and the last few seconds of samples for plots.
    bool imu = false;
    int imu_rate_hz = 0;
    MotionState motion;
    MotionFeatures motion_features;
    float gps_kmh = -1;
    std::vector<ImuSample> imu_recent;  // oldest first, kImuHistoryMs
    bool worn = true;
    Ambient ambient = Ambient::unknown;
    HeadState head;
    SoundSpec last_sound;               // type none until one was heard
    std::uint32_t blurred = 0;          // MCU frames skipped for head motion
    std::uint32_t gazes = 0;
    // Phone notifications (ANCS on the SoC).
    const char* ancs = "stopped";
    std::uint32_t notices = 0, notices_shown = 0, bt_wakes = 0;
    bool ringing = false;
    std::string last_notice;
    // The color display: the widgets on screen now (bottom card first).
    std::vector<Widget> hud;
    std::vector<std::string> hud_layers;
    // The panel's pixels (shared, replaced when they change).
    FramePtr panel;
    std::uint32_t panel_version = 0;
    // Every sensor plug-in's latest reading (MCU and SoC), by id order.
    std::vector<SensorReading> sensors;
};

constexpr SimTime kImuHistoryMs = 4000;

class GlassesSimulator {
public:
    // tiny: the MCU's model; null uses the scene-annotation SimTinyModel. It
    // may be shared: a looped run rebuilds the simulator each round but keeps
    // the loaded models (loading an ONNX model is slow, the state is stateless).
    GlassesSimulator(GlassesConfig config, SocBackends backends, LogSink log,
                     std::shared_ptr<ITinyModel> tiny = nullptr,
                     std::shared_ptr<ISceneModel> scene = nullptr);

    void add_skill(McuSkill* skill) { mcu_->add_skill(skill); }
    void set_perception_observer(McuNode::PerceptionObserver observer) {
        mcu_->set_perception_observer(std::move(observer));
    }
    void add_app(SocApp* app) { soc_->add_app(app); }
    // The app host (docs/app-host.md): who is in front, who is frozen, who is
    // evicted. Only an app that declares wants_lifecycle() is hosted; the rest
    // keep the old always-on behaviour.
    AppHost& app_host() { return soc_->host(); }
    void focus_app(SocApp* app) { soc_->focus_app(app); }
    std::size_t relieve_memory(std::size_t need_bytes) { return soc_->relieve_memory(need_bytes); }
    bool start(std::string& error) { return soc_->start(error); }

    // Inputs (applied at the current virtual time).
    void set_scene(Label label, const std::string& detail = {});
    void wake_word();
    void say(const std::string& text);  // Wake word followed by these words.
    void tap();
    // Temple touchpad swipe: forward (toward the eye) or back.
    void swipe(bool forward);
    void fall();
    void remote_input(const AgentEvent& event) { soc_->remote_input(event); }
    bool apply(const ScenarioStep& step, std::string& error);

    // Scenario steps are applied as the clock passes them.
    void play(const Scenario& scenario);
    bool scenario_done() const { return next_step_ >= scenario_.steps.size(); }
    // Loads/parses a script that may use attached sensors' own commands
    // ("temperature set 36"): a line whose command names a sensor is taken.
    bool parse_scenario(const std::string& text, Scenario& scenario, std::string& error) const;
    bool load_scenario(const std::string& path, Scenario& scenario, std::string& error) const;

    // Advances the clock one millisecond at a time up to t.
    void run_until(SimTime t);
    void run_for(SimTime ms) { run_until(now_ + ms); }
    SimTime now() const { return now_; }

    std::string status() const;
    SimSnapshot snapshot() const;
    std::string report() const;

    const Display& display() const { return display_; }
    const ISpeaker& speaker() const { return speaker_; }
    const McuNode& mcu() const { return *mcu_; }
    const SocNode& soc() const { return *soc_; }
    const IIpcLink& ipc() const { return ipc_port_; }
    const ICamera& camera() const { return camera_; }
    const PowerMeter& power() const { return power_; }
    IIpcLink& ipc_mut() { return ipc_port_; }
    // Replace the MCU <-> SoC link (ipc.hpp): a real UART/SPI driver on a
    // hardware port, or another simulated transport. Must be called before
    // the nodes start using it (right after construction).
    void set_ipc_link(std::unique_ptr<IIpcLink> link);
    // For viewers: camera source and taps, display and speaker observers.
    ICamera& camera_mut() { return camera_; }
    // Replace the camera (camera.hpp): a port's V4L2/DCMI sensor, or a test
    // source. The splitter rates and the sinks are wired by the simulator at
    // construction, so swap before start-ish use.
    void set_camera(std::unique_ptr<ICamera> camera);
    Display& display_mut() { return display_; }
    ISpeaker& speaker_mut() { return speaker_; }
    IHaptics& haptics_mut() { return haptics_; }
    // Fit or remove the haptic motor (devices.hpp); DetachedHaptics is no
    // motor at all, which is the design's case (docs/bom.md).
    void set_haptics(std::unique_ptr<IHaptics> motor) { if (motor) haptics_ = HapticsPort(std::move(motor)); }
    // Replace the speaker (devices.hpp): a real audio path on a port.
    void set_speaker(std::unique_ptr<ISpeaker> speaker);
    SensorBus& mcu_sensors() { return mcu_->sensors(); }
    SensorBus& soc_sensors() { return soc_->sensors(); }

    // A 6-axis IMU for the MCU (imu.hpp), from JSON segments / recorded
    // samples; scenarios can switch modes ("motion ride 18", "imu_fall").
    void set_imu(ImuScript script);
    const MotionState& mcu_motion() const;

    // A recorded session's phone traffic and navigation (session_bundle.hpp):
    // an app's answer by URL for menu / order lookups, and the routes and
    // position fixes the phone's maps app sends, applied as the clock passes
    // their times. Both are optional and independent.
    void set_app_network(std::shared_ptr<const AppNetwork> network);
    void set_navigation(NavigationReplay replay);

    // Any other sensor (sensors.hpp): attached to the MCU or the SoC by its
    // domain. The IMU is one too, attached the same way by set_imu(). A
    // sensor whose command() accepts the verb gets scenario lines first
    // ("temperature set 36.5"), so a new kind needs no change here.
    SensorSource* add_sensor(std::unique_ptr<SensorSource> source);
    SensorSource* add_sensor(const SensorSpec& spec, std::string& error);
    bool remove_sensor(const std::string& id);
    SensorSource* find_sensor(const std::string& id) const;
    const SensorReading* latest_sensor(const std::string& id) const;
    // Every sensor's latest reading, MCU and SoC.
    std::vector<SensorReading> sensors() const;

    // Phone notifications over ANCS (docs/phone-notify.md): the simulated
    // iPhone (AncsGattPhone) is bonded and connects to the SoC's BlueZ side
    // (AncsSession, as on hardware); the SoC's notification center filters
    // and sends lines / pulses to the MCU. Scenarios: "notify <app id>
    // <category> <title> | <text>", "call <name> [seconds] [answered]",
    // "clock HH:MM", "phone_ble off|on" (out of / back in range).
    std::uint32_t post_notice(const link::AncsPhoneModel::Post& post) { return phone_->post(post); }
    // A notification the phone pushed over the Wi-Fi link instead of ANCS
    // (Android's NotificationListenerService; notify_center.hpp).
    void remote_notice(const link::PhoneNotice& notice, link::AncsEvent event) {
        soc_->notify().on_phone_notice(notice, event);
    }
    void set_notify_rules(const link::NotifyRules& rules) { soc_->notify().set_rules(rules); }
    const NotifyCenter& notify() const { return soc_->notify(); }
    bool take_notify_stats_changed() { return soc_->notify().take_stats_changed(); }
    const link::AncsSession& ancs() const { return *ancs_; }
    // The micro-display panel (microled_panel.hpp): what it shows, its link
    // traffic and power. The MCU redraws and sends a frame when the screen
    // changes.
    const IPanel& panel() const { return *panel_; }
    // Replace the projector's driver (microled_panel.hpp), e.g. another
    // part from --panel FILE.json; the MCU renders to the new spec's size.
    void set_panel(std::unique_ptr<IPanel> panel);
    // The renderer that draws the widgets into the panel's frame
    // (hud_raster.hpp). The host runs StbRasterizer (stb_truetype); a port
    // swaps in its own IRasterizer (LVGL on an MCU) with set_rasterizer()
    // before start() -- the templates, layout and widget semantics are
    // untouched. Null-safe: the simulator owns one by default.
    const IRasterizer& rasterizer() const { return *raster_; }
    // Replace the renderer (a port's IRasterizer). Takes ownership; the new
    // renderer is loaded with the configured font. Call before start().
    void set_rasterizer(std::unique_ptr<IRasterizer> rasterizer);
    // The panel's pixels as a frame (shared; a new one after each change).
    const FramePtr& panel_frame() const { return panel_shot_; }
    bool phone_in_range() const { return phone_->in_range(); }
    // Replace the phone side of the ANCS link (platform/link/ancs_session.hpp).
    void set_phone_link(std::unique_ptr<link::IPhoneLink> phone);
    // The viewer's notification panel: ANCS state, counts, Bluetooth wakes,
    // the last decisions and per-app statistics, as one JSON object.
    std::string notify_json() const;
    std::string notify_report() const;
    std::string panel_report() const;
    // "  传感器：MCU 温度 31.0 °C；..." for the report (empty when none).
    std::string sensor_line() const;

private:
    void step(SimTime t);

    GlassesConfig config_;
    LogSink log_;
    SimTime now_ = 0;
    Display display_;
    SpeakerPort speaker_;
    HapticsPort haptics_;
    PowerMeter power_;
    CameraPort camera_;
    IpcLinkPort ipc_port_;
    std::string ipc_name_;  // "UART" or "共享内存" for the report
    SimTinyModel tiny_model_;
    std::shared_ptr<ITinyModel> custom_tiny_;
    std::shared_ptr<ISceneModel> custom_scene_;
    SimSceneModel scene_model_;
    SimLocalLlm local_llm_;
    std::unique_ptr<McuNode> mcu_;
    std::unique_ptr<SocNode> soc_;
    // Commands for a sensor line ("temperature set 36") are routed to the
    // sensor whose id matches the first word, on either domain.
    bool apply_sensor_command(const ScenarioStep& step, std::string& error);
    // The IMU, while one is attached: looked up by id in the MCU's bus, so
    // its typed accessors (gps speed, head) cannot outlive a replacement.
    ImuSimulator* imu() const;
    // Attaches a default IMU if none is attached (scenario commands do).
    void ensure_imu();
    std::vector<ImuSample> imu_buf_;
    std::deque<ImuSample> imu_history_;
    std::vector<SoundSpec> sound_buf_;
    SoundSpec last_sound_;
    int camera_state_ = 1;  // 0 off (not worn), 1 MCU only, 2 SoC streaming
    Scenario scenario_;
    std::size_t next_step_ = 0;
    // The iPhone's side of ANCS (a plug-in: IPhoneLink), and calls waiting to end.
    // The default AncsGattPhone holds a reference to phone_ancs_, so it must
    // outlive phone_.
    link::AncsPhoneModel phone_ancs_{20};
    std::unique_ptr<link::IPhoneLink> phone_;
    std::unique_ptr<link::AncsSession> ancs_;
    link::AncsSession::State ancs_state_ = link::AncsSession::State::stopped;
    struct CallEnd {
        SimTime at = 0;
        std::uint32_t uid = 0;
        std::string caller;
        bool answered = false;
    };
    std::vector<CallEnd> call_ends_;
    // The home screen (watch face), redrawn when its content changes.
    void refresh_home();
    SimTime next_home_ = 0;
    std::string home_key_;
    std::uint32_t seen_notices_ = 0;  // shown count at the last look (tap)
    // The watch face shows for a while after the last interaction or card,
    // then the screen goes black (the emissive panel turns off).
    SimTime last_ui_ = 0;
    // The phone's maps session (a real PhoneMapsTool over the mock provider):
    // the product path, in-process. When it is on, "导航到 X" delegates to it
    // -- it plans, offers alternatives, and pushes the link's own frames, which
    // remote_nav_message() decodes exactly as a linked phone's would be. This
    // replaces the old fabricated phone_nav() driver.
    void phone_maps_tick();
    void on_route_choice(const link::NavChooseMsg& pick);
    std::unique_ptr<PhoneMapSession> phone_maps_;
    // A session's navigation: apply events as the clock passes them.
    void replay_navigation();
    NavigationReplay nav_replay_;
    std::size_t next_nav_event_ = 0;
    std::shared_ptr<const AppNetwork> app_network_;
    // The phone during a run: distance and pace from its GPS (the IMU
    // script's speed), heart rate from a strap or watch (a model that rises
    // with speed), a workout frame to the glasses every 5 s.
public:
    bool phone_workout(const std::string& command);
    // A real phone records the run: commands go to it (soc_action
    // "workout"), its workout frames come back through remote_workout.
    void set_workout_remote(std::function<bool(const std::string&)> send) { workout_remote_ = std::move(send); }
    void remote_workout(const link::WorkoutMsg& msg) { mcu_->workout(msg); }
    // One navigation frame from the phone (link nav_routes / nav_route /
    // nav_fix / nav_guide), decoded through link::decode_nav_frame -- the one
    // decoder the in-process phone_maps session delivers its frames through
    // too, so a linked phone and the simulated one cannot drift. nav_routes
    // opens the chooser (the wearer's pick goes back as a nav_choose frame);
    // nav_route starts the route; nav_fix snaps the dead-reckoned progress;
    // nav_guide is turn-by-turn from another maps app.
    void remote_nav_message(const std::string& frame);
    // A sender for the wearer's route pick (a linked phone's nav_choose frame).
    // The in-process maps session (enable_phone_maps) is fed the pick too, so a
    // run may have either or both.
    void set_nav_choose_remote(std::function<bool(const link::NavChooseMsg&)> send) {
        nav_choose_remote_ = std::move(send);
    }
    bool choosing_route() const { return mcu_->choosing_route(); }
    // Turn the simulated phone's maps on: a real PhoneMapsTool over the mock
    // provider runs in-process, and "导航到 X" delegates to it. The frames it
    // pushes are the link's JSON, decoded through the same path a linked
    // phone's frames take (remote_nav_message). Idempotent.
    void enable_phone_maps(PhoneMapSession::Config config = {});
    bool phone_maps_on() const { return phone_maps_ != nullptr; }
private:
    std::function<bool(const std::string&)> workout_remote_;
    std::function<bool(const link::NavChooseMsg&)> nav_choose_remote_;
    void phone_run();
    void send_workout(link::WorkoutState state);
    bool run_on_ = false, run_paused_ = false;
    double run_m_ = 0;
    SimTime run_moving_ms_ = 0, run_at_ = 0, next_workout_ = 0;
    std::deque<std::pair<SimTime, double>> run_trail_;  // (moving ms, meters), the last 30 s
    double hr_ = 0;
    int hr_fixed_ = 0;           // scenario override (bpm), 0: the model
    SimTime hr_lost_at_ = 0;     // the strap's signal lost since (0: fine)
    link::RunBackdrop run_view_pref_ = link::RunBackdrop::map;  // the phone's setting
    // The panel, the renderer that draws for it, and the frame they share.
    void refresh_panel();
    std::unique_ptr<IRasterizer> raster_;
    std::unique_ptr<IPanel> panel_;
    Framebuffer frame_{640, 480};
    std::uint32_t drawn_version_ = ~0u;
    FramePtr panel_shot_;  // a copy of the panel's pixels for viewers
    std::uint32_t shot_version_ = ~0u;

};

}  // namespace agent::glasses
