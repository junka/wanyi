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

// The camera behind an interface, so the sensor and its splitter are a
// plug-in: MipiCamera below is the CSI-2 sensor with a hardware splitter
// feeding both cores. A port that drives a real V4L2/DCMI sensor implements
// the same methods; so does a test that feeds frames by hand.
class ICamera {
public:
    virtual ~ICamera() = default;
    using Sink = std::function<void(const FramePtr&)>;
    using Observer = std::function<void(const FramePtr&, CameraTap)>;

    // A video (or other) source; null goes back to the synthetic picture.
    virtual void set_source(std::unique_ptr<IFrameSource> source) = 0;
    virtual void set_mcu_sink(Sink sink) = 0;
    virtual void set_soc_sink(Sink sink) = 0;
    virtual void set_observer(Observer observer) = 0;
    // The SoC powers its CSI receiver while awake.
    virtual void set_soc_stream(bool on) = 0;
    virtual bool soc_stream() const = 0;
    // The MCU powers the sensor down while the glasses are not worn.
    virtual void set_powered(bool on) = 0;
    virtual bool powered() const = 0;
    // Angular speed at capture (rad/s), from the IMU synchronized with the
    // sensor (the same data electronic stabilization uses).
    virtual void set_gyro_probe(std::function<float()> probe) = 0;
    virtual void set_nn_size(int size) = 0;
    virtual void set_scene(SceneTruth truth) = 0;
    // Where the annotated thing is in the image (0..1).
    virtual void set_scene_position(float x, float y) = 0;
    virtual const SceneTruth& scene() const = 0;

    // Emits every frame due by now.
    virtual void tick(SimTime now) = 0;

    virtual const CameraConfig& config() const = 0;
    virtual int width() const = 0;
    virtual int height() const = 0;
    virtual std::uint32_t frames() const = 0;
    virtual std::uint32_t mcu_frames() const = 0;
    virtual std::uint32_t soc_frames() const = 0;
    virtual bool ended() const = 0;
};

// Builds the camera the simulator runs: the synthetic CSI-2 sensor, or (on
// a port) another ICamera. The splitter rates come from the config.
std::unique_ptr<ICamera> make_camera(const CameraConfig& config);

// A stable handle for the camera, so the SoC can hold a reference while the
// simulator swaps the sensor (set_camera) without dangling.
class CameraPort final : public ICamera {
public:
    explicit CameraPort(std::unique_ptr<ICamera> camera) : camera_(std::move(camera)) {}
    void set_source(std::unique_ptr<IFrameSource> source) override { camera_->set_source(std::move(source)); }
    void set_mcu_sink(Sink sink) override { camera_->set_mcu_sink(std::move(sink)); }
    void set_soc_sink(Sink sink) override { camera_->set_soc_sink(std::move(sink)); }
    void set_observer(Observer observer) override { camera_->set_observer(std::move(observer)); }
    void set_soc_stream(bool on) override { camera_->set_soc_stream(on); }
    bool soc_stream() const override { return camera_->soc_stream(); }
    void set_powered(bool on) override { camera_->set_powered(on); }
    bool powered() const override { return camera_->powered(); }
    void set_gyro_probe(std::function<float()> probe) override { camera_->set_gyro_probe(std::move(probe)); }
    void set_nn_size(int size) override { camera_->set_nn_size(size); }
    void set_scene(SceneTruth truth) override { camera_->set_scene(std::move(truth)); }
    void set_scene_position(float x, float y) override { camera_->set_scene_position(x, y); }
    const SceneTruth& scene() const override { return camera_->scene(); }
    void tick(SimTime now) override { camera_->tick(now); }
    const CameraConfig& config() const override { return camera_->config(); }
    int width() const override { return camera_->width(); }
    int height() const override { return camera_->height(); }
    std::uint32_t frames() const override { return camera_->frames(); }
    std::uint32_t mcu_frames() const override { return camera_->mcu_frames(); }
    std::uint32_t soc_frames() const override { return camera_->soc_frames(); }
    bool ended() const override { return camera_->ended(); }
    ICamera* get() const { return camera_.get(); }

private:
    std::unique_ptr<ICamera> camera_;
};

class MipiCamera final : public ICamera {
public:
    explicit MipiCamera(CameraConfig config = {});

    void set_source(std::unique_ptr<IFrameSource> source) override;
    void set_mcu_sink(Sink sink) override { mcu_sink_ = std::move(sink); }
    void set_soc_sink(Sink sink) override { soc_sink_ = std::move(sink); }
    void set_observer(Observer observer) override { observer_ = std::move(observer); }
    void set_soc_stream(bool on) override { soc_stream_ = on; }
    void set_powered(bool on) override { powered_ = on; }
    bool powered() const override { return powered_; }
    void set_gyro_probe(std::function<float()> probe) override { gyro_probe_ = std::move(probe); }
    bool soc_stream() const override { return soc_stream_; }

    void set_nn_size(int size) override { config_.nn_size = size; }
    void set_scene(SceneTruth truth) override { truth_ = std::move(truth); }
    void set_scene_position(float x, float y) override {
        truth_.at = true;
        truth_.x = x;
        truth_.y = y;
    }
    const SceneTruth& scene() const override { return truth_; }

    void tick(SimTime now) override;

    const CameraConfig& config() const override { return config_; }
    int width() const override { return source_->width(); }
    int height() const override { return source_->height(); }
    std::uint32_t frames() const override { return seq_; }
    std::uint32_t mcu_frames() const override { return mcu_frames_; }
    std::uint32_t soc_frames() const override { return soc_frames_; }
    bool ended() const override { return ended_; }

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
