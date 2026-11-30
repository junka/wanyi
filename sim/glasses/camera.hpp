#pragma once

// MIPI CSI-2 camera with a hardware splitter: every frame is one immutable
// buffer delivered to both receivers. The sensor runs at `fps`; the MCU
// receiver keeps `mcu_fps` (binned thumbnail for the tiny model) and is
// always on; the SoC receiver keeps `soc_fps` full frames and is powered
// only while the SoC is awake.

#include "frame_source.hpp"
#include "sim_types.hpp"

#include <functional>
#include <memory>

namespace agent::glasses {

struct CameraConfig {
    std::uint32_t fps = 30;      // Sensor rate.
    std::uint32_t mcu_fps = 1;   // MCU tap.
    std::uint32_t soc_fps = 10;  // SoC tap (5 or 10 typical).
    // Synthetic source size (a video source sets its own).
    int width = 640;
    int height = 360;
    // MCU NN pipe (STM32N6 DCMIPP ancillary pipe): RGB, nn_size x nn_size,
    // stretched, on MCU frames. 0 keeps only the 64x48 luma thumbnail.
    int nn_size = 0;
};

enum class CameraTap : std::uint8_t { sensor, mcu, soc };

class MipiCamera {
public:
    using Sink = std::function<void(const FramePtr&)>;
    using Observer = std::function<void(const FramePtr&, CameraTap)>;

    explicit MipiCamera(CameraConfig config = {});

    // A video (or other) source; null goes back to the synthetic picture.
    void set_source(std::unique_ptr<IFrameSource> source);
    void set_mcu_sink(Sink sink) { mcu_sink_ = std::move(sink); }
    void set_soc_sink(Sink sink) { soc_sink_ = std::move(sink); }
    void set_observer(Observer observer) { observer_ = std::move(observer); }
    // The SoC powers its CSI receiver while awake.
    void set_soc_stream(bool on) { soc_stream_ = on; }
    // The MCU powers the sensor down while the glasses are not worn: frames
    // still pass (the world goes on, a video keeps playing) but reach neither
    // receiver.
    void set_powered(bool on) { powered_ = on; }
    bool powered() const { return powered_; }
    // Angular speed at capture (rad/s), from the IMU synchronized with the
    // sensor (the same data electronic stabilization uses).
    void set_gyro_probe(std::function<float()> probe) { gyro_probe_ = std::move(probe); }
    bool soc_stream() const { return soc_stream_; }

    void set_nn_size(int size) { config_.nn_size = size; }
    void set_scene(SceneTruth truth) { truth_ = std::move(truth); }
    // Where the annotated thing is in the image (0..1).
    void set_scene_position(float x, float y) {
        truth_.at = true;
        truth_.x = x;
        truth_.y = y;
    }
    const SceneTruth& scene() const { return truth_; }

    // Emits every frame due by now.
    void tick(SimTime now);

    const CameraConfig& config() const { return config_; }
    int width() const { return source_->width(); }
    int height() const { return source_->height(); }
    std::uint32_t frames() const { return seq_; }
    std::uint32_t mcu_frames() const { return mcu_frames_; }
    std::uint32_t soc_frames() const { return soc_frames_; }
    bool ended() const { return ended_; }

private:
    FramePtr capture(SimTime t, bool for_mcu);
    std::uint32_t divider(std::uint32_t tap_fps) const;

    CameraConfig config_;
    std::unique_ptr<IFrameSource> source_;
    Sink mcu_sink_;
    Sink soc_sink_;
    Observer observer_;
    bool soc_stream_ = false;
    bool powered_ = true;
    std::function<float()> gyro_probe_;
    bool ended_ = false;
    SceneTruth truth_;
    std::uint32_t seq_ = 0;
    std::uint32_t mcu_frames_ = 0;
    std::uint32_t soc_frames_ = 0;
    SimTime next_ms_ = 0;
    FramePtr last_;
};

}  // namespace agent::glasses
