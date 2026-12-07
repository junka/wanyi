#pragma once

// The MCU (FreeRTOS) side of the glasses, written as the tasks a firmware
// would run, each stepped by the simulator's virtual clock:
//
//   camera ISR      -> frame queue (2 deep, oldest dropped)
//   perception task -> tiny model on the thumbnail -> skills -> trigger
//   sensor task     -> wake word / touch / IMU -> local rules (AgentCore in
//                      rule-only mode: no model, no network) and skills
//   imu task        -> 6-axis samples -> activity classifier (1 Hz) and fall
//                      detector; the activity rides along with every trigger
//   ipc task        -> triggers to the SoC; display lines and power notices
//                      from the SoC
//
// The MCU never waits for the SoC: it shows instant feedback itself and
// hands richer work over through the IPC link.

#include "agent/agent_core.hpp"
#include "app_api.hpp"
#include "devices.hpp"
#include "imu.hpp"
#include "ipc.hpp"
#include "linux_adapters.hpp"
#include "hud_caption.hpp"
#include "hud_run.hpp"
#include "models.hpp"
#include "power.hpp"

#include <array>
#include <deque>
#include <functional>
#include <memory>
#include <vector>

namespace agent::glasses {

struct McuStats {
    std::uint32_t frames_in = 0;
    std::uint32_t frames_dropped = 0;  // Arrived while the queue was full.
    std::uint32_t inferences = 0;
    std::uint32_t triggers = 0;
    SimTime busy_ms = 0;  // Time spent in the tiny model.
    std::uint32_t blurred = 0;  // Frames skipped while the head turned fast.
    std::uint32_t sounds = 0;   // Audio events heard (while worn).
    std::uint32_t gazes = 0;    // Dwell triggers.
};

class McuNode : private McuContext {
public:
    McuNode(ITinyModel& model, IIpcLink& ipc, Display& display, IHaptics& haptics, PowerMeter& power,
            LogSink log);
    ~McuNode() override;

    void add_skill(McuSkill* skill);
    // The MCU's sensors (sensors.hpp): read every tick while the glasses are
    // worn; skills read the latest reading through McuContext::sensor().
    SensorBus& sensors() { return sensors_; }
    const SensorBus& sensors() const { return sensors_; }
    // Camera ISR / DMA completion (MCU tap of the MIPI splitter).
    void on_frame(const FramePtr& frame);
    void on_sensor(SensorKind kind, SimTime now);
    void on_sensor_event(const SensorEvent& event);
    // Proximity sensor on the nose pad.
    void on_wear(bool worn);
    bool worn() const { return worn_; }
    // Audio front end: an event from the sound classifier, and the ambient
    // scene label (slow-changing, carried with every trigger).
    void on_sound(SoundType type, SoundDir dir, std::uint8_t level);
    void set_ambient(Ambient ambient);
    Ambient ambient() const { return ambient_; }
    HeadState head() const { return motion_.head(now_); }
    // IMU FIFO drain (one sample at a time, at the IMU's rate).
    void on_imu(const ImuSample& sample);
    void set_imu_rate(int rate_hz) { motion_ = MotionClassifier(rate_hz); }
    const MotionState& motion() const { return motion_.state(); }
    const MotionFeatures& motion_features() const { return motion_.features(); }
    void tick(SimTime now);

    using PerceptionObserver = std::function<void(const PerceptionResult&)>;
    void set_perception_observer(PerceptionObserver observer) { observer_ = std::move(observer); }
    const McuStats& stats() const { return stats_; }
    bool soc_awake() const override { return soc_awake_; }
    std::uint32_t haptics() const { return haptics_.pulses(); }
    // A call the SoC asked the MCU to ring for (pulses run here, the SoC sleeps).
    bool ringing() const { return ring_until_ != 0; }
    // Turn-by-turn guidance: the route comes once from the SoC; progress
    // comes from the walking speed (phone GPS when known); the MCU redraws
    // the navigation card every second.
    void start_nav(const NavRoute& route);
    void stop_nav();
    bool navigating() const { return nav_active_; }
    void set_speed_probe(std::function<float()> kmh) { speed_probe_ = std::move(kmh); }
    // A position fix from the phone (its GPS, sent every few seconds): snap
    // the dead-reckoned progress to it. Returns the correction in meters.
    double nav_fix(const MapPoint& at);
    double nav_walked_m() const { return nav_walked_m_; }
    // Turn-by-turn from another maps app on the phone (link nav_guide): no
    // route line, so no dead reckoning and no map; the phone's latest turn,
    // distance and street are shown as the turn card until it ends them.
    // A route from start_nav wins while both are on.
    void nav_guide(const link::NavGuideMsg& guide);
    bool guiding() const { return guide_active_; }
    const NavView& guide_view() const { return guide_view_; }
    // The route chooser: the phone offered more than one route and the wearer
    // picks one before navigation starts. The MCU shows the list and reports
    // the pick through a callback (the SoC forwards it to the phone); a tap
    // confirms the cursor row, a swipe moves it. While choosing, the chooser
    // owns the app layer and no route is being followed.
    void nav_routes(const link::NavRoutesMsg& routes);
    bool choosing_route() const { return routes_active_; }
    const RoutesView& routes_view() const { return routes_view_; }
    // What the wearer picked (or a cancel): sent to the phone once. The MCU
    // clears the chooser as it does. Empty when nothing was picked.
    void set_route_choice(std::function<void(const link::NavChooseMsg&)> send) {
        route_choice_ = std::move(send);
    }
    // Captions (hud_caption.hpp): an answer scrolls in the bottom panel; a
    // translation with an anchor follows its text as the head turns.
    enum class CaptionKind : std::uint8_t { answer, translation };
    void show_caption(const std::string& text, CaptionKind kind, const CaptionAnchor& anchor);
    // The head now, to anchor a label to what the camera sees at this moment.
    CaptionAnchor capture_anchor(float cam_x, float cam_y) const;
    HeadPose head_pose() const;
    const CaptionStream& answers() const { return answers_; }
    const CaptionStream& translation() const { return translation_; }
    const NavRoute& nav_route() const { return nav_route_; }
    // Running (hud_run.hpp): the phone sends a workout frame every few
    // seconds; the MCU draws the run screen every second, running the clock
    // and the distance on at the last pace in between, with cadence from its
    // IMU; km splits and a heart rate too high come up as notices.
    void workout(const link::WorkoutMsg& msg);
    bool working_out() const { return run_active_; }
    // What runs behind the numbers while following a route (the phone's
    // setting, or said: "跑步显示地图").
    void set_run_backdrop(link::RunBackdrop backdrop);
    link::RunBackdrop run_backdrop() const { return run_backdrop_; }
    const RunView& run_view() const { return run_view_; }

private:
    class Rules;
    class Tools;
    class Output;

    // McuContext
    SimTime now() const override { return now_; }
    void show(const char* text) override;
    void haptic() override;
    const SensorReading* sensor(const std::string& id) const override {
        return sensors_.latest(id);
    }

    void send_trigger(const Trigger& trigger, const char* skill_name);
    void run_perception();
    void run_sensors();
    void run_ipc();
    void run_imu();
    void run_ring();
    void run_nav();
    void run_workout();

    ITinyModel& model_;
    IIpcLink& ipc_;
    Display& display_;
    IHaptics& haptics_;
    PowerMeter& power_;
    LogSink log_;
    std::vector<McuSkill*> skills_;
    PerceptionObserver observer_;
    SimTime now_ = 0;

    // Fixed-depth queues, as FreeRTOS queues would be.
    std::deque<FramePtr> frames_;
    std::deque<SensorEvent> sensor_events_;
    SensorBus sensors_;  // the attached sensor plug-ins and their readings
    MotionClassifier motion_;
    bool worn_ = true;
    Ambient ambient_ = Ambient::unknown;
    std::int64_t last_gaze_ = -100000;
    std::int64_t pitch_ok_since_ = -1;  // looking down (10-50 degrees) since
    bool gaze_armed_ = true;
    FramePtr in_model_;
    SimTime model_done_at_ = 0;
    bool soc_awake_ = false;
    SimTime ring_until_ = 0, next_ring_ = 0;
    int ring_pulses_ = 0;
    std::string ring_caller_, ring_via_;
    bool nav_active_ = false;
    NavRoute nav_route_;
    double nav_walked_m_ = 0;
    std::string nav_alerted_;
    SimTime next_nav_ = 0, last_nav_ = 0;
    std::function<float()> speed_probe_;
    NavView nav_view_;  // the last navigation state (the run screen shows it)
    bool guide_active_ = false;
    NavView guide_view_;
    int guide_total_ = 1;  // the longest remaining distance seen, for the progress bar
    std::string guide_alerted_;
    float nav_kmh_ = 0;
    // The route chooser (nav_routes): the list on screen until the wearer picks.
    bool routes_active_ = false;
    RoutesView routes_view_;
    std::function<void(const link::NavChooseMsg&)> route_choice_;
    // Running.
    bool run_active_ = false;
    link::WorkoutMsg run_msg_;
    SimTime run_msg_at_ = 0, next_run_ = 0, last_run_ = 0;
    RunView run_view_;
    link::RunBackdrop run_backdrop_ = link::RunBackdrop::map;
    bool backdrop_said_ = false;  // a spoken choice wins over the phone's setting
    int run_splits_ = 0, split_start_s_ = 0, split_hr_sum_ = 0, split_hr_n_ = 0;
    SimTime hr_high_since_ = 0, hr_alarm_at_ = 0;
    SimTime running_since_ = 0, last_running_ = 0;
    bool run_suggested_ = false;
    // Captions and the head's yaw (gyro, integrated) for anchored labels.
    void run_ui();
    CaptionStream answers_, translation_;
    CaptionAnchor anchor_;
    SimTime next_ui_ = 0;
    double yaw_deg_ = 0;
    SimTime last_imu_t_ = 0;
    bool imu_seen_ = false;
    McuStats stats_;

    // Rule-only agent core for instant local responses.
    std::unique_ptr<Rules> rules_;
    std::unique_ptr<Tools> tools_;
    std::unique_ptr<Output> output_;
    linux_port::FixedEventQueue events_;
    linux_port::LinuxAgentStore store_;
    linux_port::StubTaskRouter router_;
    linux_port::ApproxTokenCounter tokens_;
    linux_port::StaticToolPolicy policy_;
    std::unique_ptr<AgentCore> core_;
    std::uint32_t next_event_ = 1;
};

}  // namespace agent::glasses
