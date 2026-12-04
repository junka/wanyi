#pragma once

// Value types shared by the glasses simulator (docs/glasses-sim.md).
//
// The simulated glasses have two processors fed by one MIPI camera:
//   MCU (FreeRTOS)   always on: low-res perception with a tiny model, wake
//                    word, IMU, touch, display; decides when to wake the SoC.
//   SoC (tiny Linux) mostly asleep: full-res scene analysis with a medium
//                    model, the agent core, the phone link and cloud access.
// Everything runs on a virtual millisecond clock, so a scenario replays the
// same way every time (seeded randomness) and can run faster than real time.

#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace agent::glasses {

using SimTime = std::uint64_t;  // Virtual milliseconds since the start.

// What the camera can see; the tiny model on the MCU classifies frames into
// these. Extend here (and in label_name/parse_label) for new detectors.
enum class Label : std::uint8_t {
    none,
    person,
    text,
    hazard,
    hand_gesture,
    object,
    road,  // The road surface / a road ahead (the MCU wakes the SoC for it).
};
constexpr std::size_t kLabelCount = 7;

const char* label_name(Label label) noexcept;
bool parse_label(const std::string& name, Label& label) noexcept;

// Ground truth of the scene in view, set by the scenario. Simulated models
// read it (with noise); real models would read the pixels.
struct SceneTruth {
    Label label = Label::none;
    std::string detail;  // Who the person is, what the text says, ...
    // Where it is in the image (0..1), when the annotation says ("@0.7,0.35").
    bool at = false;
    float x = 0.5f, y = 0.5f;
};

// One camera frame. The MIPI stream is split in hardware: the MCU and the
// SoC receive the same frame buffer (shared, immutable) through their own
// CSI receivers. The MCU only reads the binned thumbnail.
struct Frame {
    static constexpr int kThumbW = 64;
    static constexpr int kThumbH = 48;

    std::uint32_t seq = 0;
    SimTime t = 0;
    int width = 0;   // Working resolution of rgb (the sensor's is higher).
    int height = 0;
    std::vector<std::uint8_t> rgb;  // width * height * 3, the SoC's view.
    SceneTruth truth;
    // The MCU's view: binned 8-bit luma, what a simple tiny model gets.
    std::array<std::uint8_t, kThumbW * kThumbH> thumb{};
    // The MCU's NN input when the camera has an NN pipe (STM32N6 DCMIPP):
    // RGB, nn_size x nn_size, stretched. Filled on MCU frames only.
    int nn_size = 0;
    std::vector<std::uint8_t> nn;
    // Head angular speed when captured (rad/s): above ~1 rad/s a frame is
    // motion-blurred (the simulator's video does not blur; the metadata does).
    float gyro_rate = 0;
};

// Above this head speed a frame is too blurred to look at (rad/s).
constexpr float kBlurGyroRate = 1.0f;
using FramePtr = std::shared_ptr<const Frame>;

// A detection box in thousandths of the frame (fixed size for the MCU).
struct PerceptionBox {
    std::uint16_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    std::uint8_t score = 0;  // 0..100
    Label label = Label::none;
    std::uint8_t class_id = 0;  // Detector class (COCO index), for display.
};

// Tiny-model output on the MCU (fixed size, no heap).
struct PerceptionResult {
    std::uint32_t frame_seq = 0;
    SimTime t = 0;
    Label label = Label::none;
    std::uint8_t score = 0;  // 0..100
    // Boxes of a detector (none for a classifier), best first.
    std::array<PerceptionBox, 4> boxes{};
    std::uint8_t box_count = 0;
};

enum class TriggerReason : std::uint8_t {
    perception,  // A skill judged a camera event worth the SoC.
    wake_word,   // The keyword spotter heard the wake word.
    touch,       // Touchpad.
    sensor,      // IMU or another sensor rule.
};

const char* reason_name(TriggerReason reason) noexcept;

// What the MCU sends to wake (or notify) the SoC. Fixed size: it crosses
// the MCU <-> SoC link as one IPC frame.
// Sound events the MCU's audio classifier reports (docs/sensors.md).
enum class SoundType : std::uint8_t { none, speech, horn, siren, bike_bell, dog_bark, alarm };
enum class SoundDir : std::uint8_t { unknown, front, left, right, back, left_back, right_back };
// The ambient sound scene, a slow-changing label from the same classifier.
enum class Ambient : std::uint8_t { unknown, quiet_indoor, street, restaurant, vehicle_cabin, nature };

// The wearer's activity from the IMU (MCU, imu.hpp).
enum class Activity : std::uint8_t { unknown, still, walking, running, riding, in_vehicle };

struct MotionState {
    Activity activity = Activity::unknown;
    std::uint8_t confidence = 0;
    float speed_kmh = -1;  // the phone's GPS, < 0 when unknown
};

struct Trigger {
    TriggerReason reason = TriggerReason::perception;
    Label label = Label::none;
    std::uint8_t score = 0;
    std::uint8_t skill = 0;  // Index of the MCU skill that fired.
    std::uint32_t frame_seq = 0;
    SimTime t = 0;
    Activity motion = Activity::unknown;  // the MCU's activity when it fired
    Ambient ambient = Ambient::unknown;   // the MCU's ambient sound label
    char detail[48] = {};

    void set_detail(const char* text) noexcept {
        std::strncpy(detail, text, sizeof(detail) - 1);
        detail[sizeof(detail) - 1] = '\0';
    }
};

// Medium-model output on the SoC.
// One detector class in a scene: how many, and the tallest box (thousandths
// of the frame height), so rules can tell "a person close" from a crowd.
struct SceneObject {
    int class_id = 0;  // COCO id
    int count = 0;
    std::uint16_t max_height = 0;
};

struct SceneResult {
    std::uint32_t frame_seq = 0;
    SimTime t = 0;
    Label label = Label::none;
    std::uint8_t confidence = 0;
    std::string caption;  // A short description.
    std::string name;     // person: who (empty when unknown).
    std::string text;     // text: what it says (OCR).
    bool text_at = false;  // where the text is in the image (0..1), when known
    float text_x = 0.5f, text_y = 0.5f;
    std::string qr;       // a QR code decoded in the frame (SoC, zxing-cpp).
    std::vector<SceneObject> objects;  // detector inventory (real models only)
    bool ego_visible = false;          // the wearer's hands / handlebar in view
    MotionState motion;                // from the MCU's IMU classifier (+ phone GPS)
    Ambient ambient = Ambient::unknown;  // the MCU's ambient sound label
};

enum class SensorKind : std::uint8_t {
    wake_word,  // Audio front end (MCU keyword spotting).
    touch,
    fall,       // IMU free fall + impact.
    sound,      // Audio event classifier (code: SoundType, dir: SoundDir).
    gaze,       // Head held still, looking down at something (gyro + pitch).
};

struct SensorEvent {
    SensorKind kind = SensorKind::touch;
    SimTime t = 0;
    std::uint8_t code = 0;  // sound: SoundType
    std::uint8_t dir = 0;   // sound: SoundDir
};

// Where a question for the agent should be answered.
enum class Escalation : std::uint8_t {
    automatic,  // Medium model if it can, else phone / cloud by policy.
    local,      // The SoC's medium model only.
    phone,      // The phone's agent.
    cloud,      // A cloud model called directly from the SoC.
};

const char* escalation_name(Escalation escalation) noexcept;

}  // namespace agent::glasses
