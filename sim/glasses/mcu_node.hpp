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
    McuNode(ITinyModel& model, IpcLink& ipc, Display& display, PowerMeter& power, LogSink log);
    ~McuNode() override;

    void add_skill(McuSkill* skill);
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
    std::uint32_t haptics() const { return haptics_; }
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

private:
    class Rules;
    class Tools;
    class Output;

    // McuContext
    SimTime now() const override { return now_; }
    void show(const char* text) override;
    void haptic() override;

    void send_trigger(const Trigger& trigger, const char* skill_name);
    void run_perception();
    void run_sensors();
    void run_ipc();
    void run_imu();
    void run_ring();
    void run_nav();

    ITinyModel& model_;
    IpcLink& ipc_;
    Display& display_;
    PowerMeter& power_;
    LogSink log_;
    std::vector<McuSkill*> skills_;
    PerceptionObserver observer_;
    SimTime now_ = 0;

    // Fixed-depth queues, as FreeRTOS queues would be.
    std::deque<FramePtr> frames_;
    std::deque<SensorEvent> sensors_;
    MotionClassifier motion_;
    bool worn_ = true;
    Ambient ambient_ = Ambient::unknown;
    std::int64_t last_gaze_ = -100000;
    std::int64_t pitch_ok_since_ = -1;  // looking down (10-50 degrees) since
    bool gaze_armed_ = true;
    FramePtr in_model_;
    SimTime model_done_at_ = 0;
    bool soc_awake_ = false;
    std::uint32_t haptics_ = 0;
    SimTime ring_until_ = 0, next_ring_ = 0;
    int ring_pulses_ = 0;
    std::string ring_caller_, ring_via_;
    bool nav_active_ = false;
    NavRoute nav_route_;
    double nav_walked_m_ = 0;
    std::string nav_alerted_;
    SimTime next_nav_ = 0, last_nav_ = 0;
    std::function<float()> speed_probe_;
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
