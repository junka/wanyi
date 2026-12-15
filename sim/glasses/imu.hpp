#pragma once

// The glasses' 6-axis IMU (accelerometer + gyroscope) and what the MCU makes
// of it: the wearer's activity and falls. Design: docs/imu.md.
//
// Axes, glasses frame: x to the wearer's right, y up, z forward. At rest
// the accelerometer reads +9.81 m/s^2 on y (gravity). Gyroscope in rad/s.
//
// Speed is not integrated from the accelerometer (it drifts within
// seconds); it comes from the phone's GPS when linked, and only refines the
// activity (an e-bike at 18 km/h vs. a car at 50).
//
// Simulation input is JSON (parse_imu_json): motion segments the simulator
// synthesizes signals for, recorded raw samples, GPS speed, falls.

#include "sensors.hpp"
#include "sim_types.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <random>
#include <string>
#include <vector>

namespace agent::glasses {

struct ImuSample {
    SimTime t = 0;
    float ax = 0, ay = 0, az = 0;  // m/s^2
    float gx = 0, gy = 0, gz = 0;  // rad/s
};

struct ImuSegment {
    SimTime from = 0;
    SimTime until = 0;
    Activity mode = Activity::still;
};

struct GpsFix {
    SimTime t = 0;
    float speed_kmh = 0;
};

struct WearChange {
    SimTime t = 0;
    bool worn = true;
};

struct SoundSpec {
    SimTime t = 0;
    SoundType type = SoundType::none;
    SoundDir dir = SoundDir::unknown;
    std::uint8_t level = 70;  // dB(A), roughly
};

struct AmbientSpan {
    SimTime from = 0;
    SimTime until = 0;
    Ambient ambient = Ambient::unknown;
};

// Head movements on top of the activity: a quick turn (the gyroscope's yaw
// spikes, frames blur) or a dwell (head held still, pitched down by
// pitch_deg: reading a menu, a sign, a screen).
struct HeadAction {
    enum class Kind : std::uint8_t { turn_left, turn_right, dwell } kind = Kind::dwell;
    SimTime from = 0;
    SimTime until = 0;
    float pitch_deg = 0;
};

// The sensor timeline for a run (docs/sensors.md); the IMU part is above.
struct ImuScript {
    int rate_hz = 50;
    std::vector<ImuSegment> segments;  // synthesized where no raw sample covers
    std::vector<ImuSample> samples;    // recorded, sorted by t
    std::vector<GpsFix> gps;           // the phone's speed, step-wise
    std::vector<SimTime> falls;        // synthesized falls (free fall + impact)
    std::vector<WearChange> wear;      // proximity sensor; worn from the start by default
    std::vector<SoundSpec> sounds;     // audio events (labels, not audio)
    std::vector<AmbientSpan> ambient;  // ambient sound scene
    std::vector<HeadAction> head;      // turns and dwells
};

// {"rate_hz":50,
//  "segments":[{"t":0,"until":20,"mode":"walk"},{"t":20,"until":60,"mode":"ride","speed_kmh":18}],
//  "samples":[[t,ax,ay,az,gx,gy,gz],...],          (t in seconds)
//  "gps":[{"t":0,"speed_kmh":4}],                   (a segment's speed_kmh adds a fix)
//  "falls":[{"t":65}]}
// Modes: still, walk, run, ride, vehicle.
bool parse_imu_json(const std::string& text, ImuScript& script, std::string& error);
bool load_imu_json(const std::string& path, ImuScript& script, std::string& error);
bool parse_activity(const std::string& name, Activity& activity);
const char* activity_id(Activity activity);
const char* activity_zh(Activity activity);
bool parse_sound_type(const std::string& name, SoundType& type);
bool parse_sound_dir(const std::string& name, SoundDir& dir);
bool parse_ambient(const std::string& name, Ambient& ambient);
const char* sound_type_zh(SoundType type);
const char* sound_dir_zh(SoundDir dir);
const char* ambient_zh(Ambient ambient);
const char* sound_type_id(SoundType type);
const char* ambient_id(Ambient ambient);
// Horn, siren, bike bell: something may be coming at the wearer.
bool is_warning_sound(SoundType type);

// The IMU chip: samples at rate_hz from the script, synthesized for
// segments (deterministic for a seed), with live overrides from scenarios.
//
// This is the first sensor plug-in (sensors.hpp): attached to the MCU's
// SensorBus it publishes its reading under id "imu" (the classified
// activity as text, its confidence as the number, once a second). Its typed
// callbacks stay for what a single reading cannot carry: every raw sample
// (the MCU's classifier), sounds, ambient and wear.
class ImuSimulator final : public SensorSource {
public:
    explicit ImuSimulator(ImuScript script, std::uint32_t seed = 1);
    // From now on, this mode (and GPS speed, < 0 to keep), until changed.
    void set_mode(Activity mode, float speed_kmh, SimTime now);
    void add_fall(SimTime at) { script_.falls.push_back(at); }
    void set_worn(bool worn, SimTime now) { script_.wear.push_back({now, worn}); }
    void add_sound(const SoundSpec& sound) { script_.sounds.push_back(sound); }
    void set_ambient(Ambient ambient, SimTime now);
    void add_head(const HeadAction& action) { script_.head.push_back(action); }
    // A sustained head rotation, for mouse-drag steering (the viewer's display
    // area): set the yaw rate (rad/s, positive = turning left) the head holds
    // from now on. 0 stops it (the head is still -> an app can aim). Unlike a
    // HeadAction turn (a brief half-sine), this is a constant rate that lasts
    // until changed, so dragging turns the view continuously.
    void set_head_rotation(float rad_per_s) { head_rotation_ = rad_per_s; }
    float head_rotation() const { return head_rotation_; }
    bool worn(SimTime now) const;
    Ambient ambient(SimTime now) const;
    // Appends the sound events with last < t <= now.
    void sounds_until(SimTime now, std::vector<SoundSpec>& out);
    // |gyro| of the latest sample (rad/s), for frame metadata.
    float gyro_rate() const { return gyro_rate_; }
    // Appends the samples with last < t <= now.
    void samples_until(SimTime now, std::vector<ImuSample>& out);
    // The phone's GPS speed at a time, < 0 when unknown.
    float gps_speed(SimTime now) const;
    int rate_hz() const { return script_.rate_hz; }

    // The plug-in interface: id "imu", on the MCU, a reading once a second
    // (the classifier's rate) if a classifier has been attached.
    const char* id() const override { return "imu"; }
    SensorDomain domain() const override { return SensorDomain::mcu; }
    void tick(SimTime now, SensorBus& bus) override;
    bool command(SimTime now, const std::string& verb, const std::string& args,
                 std::string& error) override;

    // The MCU's classifier, to publish its verdict as the reading. The MCU
    // node owns it; null until it is attached (no reading is published).
    using Verdict = std::function<MotionState()>;
    void set_verdict(Verdict verdict) { verdict_ = std::move(verdict); }

private:
    Activity mode_at(SimTime t) const;
    ImuSample synthesize(SimTime t, Activity mode);

    ImuScript script_;
    std::mt19937 rng_;
    std::normal_distribution<float> noise_{0.0f, 1.0f};
    bool started_ = false;
    SimTime last_ = 0;
    bool sounds_started_ = false;
    SimTime last_sound_ = 0;
    float gyro_rate_ = 0;
    float head_rotation_ = 0;  // sustained yaw rate (rad/s) from mouse-drag steering; 0 = still
    std::size_t next_raw_ = 0;
    bool overridden_ = false;
    Activity override_mode_ = Activity::still;
    SimTime override_from_ = 0;
    Verdict verdict_;
    SimTime next_reading_ = 0;
    bool reading_started_ = false;
};

// The SoC's refinement with the phone's GPS speed (the MCU has no GPS): a
// "ride" faster than 35 km/h is a vehicle; "still" while moving faster than
// 8 km/h is a smooth vehicle (a train); "walking" faster than 16 km/h is the
// MCU lagging behind a switch to riding (or a vehicle above 35 km/h).
Activity refine_activity(Activity mcu, float gps_speed_kmh);

// The MCU's activity classifier: a fixed ring of the last 2 s of samples,
// evaluated once a second; a new activity must hold for two evaluations.
// Features: periodicity of |a| at step cadence (autocorrelation), vibration
// (high-frequency energy of |a|), overall variation.
struct MotionFeatures {
    float variation = 0;  // std of |a|, m/s^2
    float vibration = 0;  // high-frequency rms of |a|, m/s^2
    float periodicity = 0;  // autocorrelation peak at 1.3-4 Hz, 0..1
    float cadence_hz = 0;
};

// The head, from the gyroscope and gravity's direction: peak angular speed
// (decays over ~0.3 s), how long the head has been still, pitch (positive
// looking down).
struct HeadState {
    float rate = 0;        // rad/s
    SimTime still_ms = 0;  // |w| < 0.25 rad/s for this long
    float pitch_deg = 0;
};

class MotionClassifier {
public:
    static constexpr std::size_t kCapacity = 256;  // 2 s at up to 128 Hz

    explicit MotionClassifier(int rate_hz = 50);
    void push(const ImuSample& sample);
    // Evaluates at most once per second; true when the state changed.
    bool update(SimTime now, float gps_speed_kmh = -1);
    const MotionState& state() const { return state_; }
    const MotionFeatures& features() const { return features_; }
    // Free fall (|a| < 3 m/s^2 for >= 150 ms) followed within 500 ms by an
    // impact (|a| > 25 m/s^2). Consumed on read.
    bool take_fall();
    HeadState head(SimTime now) const;

    static Activity classify(const MotionFeatures& f, float gps_speed_kmh, std::uint8_t& confidence);

private:
    MotionFeatures compute() const;

    int rate_hz_;
    std::array<float, kCapacity> magnitude_{};
    std::size_t head_ = 0;
    std::size_t count_ = 0;
    std::int64_t last_eval_ = -1000;  // signed: SimTime is unsigned
    Activity candidate_ = Activity::unknown;
    MotionState state_;
    MotionFeatures features_;
    // Fall detector.
    std::int64_t free_fall_since_ = -1;
    std::int64_t free_fall_end_ = -1;
    bool fall_ = false;
    std::int64_t fall_at_ = -100000;  // the impact stays in the window for 2 s
    // Head.
    float rate_peak_ = 0;
    std::int64_t still_since_ = -1;
    float pitch_deg_ = 0;
    bool pitch_init_ = false;
};

}  // namespace agent::glasses
