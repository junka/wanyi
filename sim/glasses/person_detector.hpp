#pragma once

// Real person detection for the MCU tier: the int8 ST YOLOX-nano person
// models of the STM32 model zoo (st_yoloxn_d033_w025_192/256, COCO person),
// the same files ST Edge AI Core compiles for the STM32N6 Neural-ART NPU,
// run on the host with ONNX Runtime so the simulator decides from the video
// pixels exactly as the device would (docs/glasses-sim.md, "MCU 用真实模型").
//
// The decoder follows ST's training-side post-processing (model zoo
// services, object_detection/tf/src/postprocessing/postprocess.py
// yolo_head / decode_yolo_predictions, utils/parse_config.py): three levels
// (strides 8/16/32); every level uses all anchors of the model's config,
// scaled by input/stride; each anchor has 5 + C channels [tx, ty, tw, th,
// objectness, class logits...]; xy = (sigmoid + grid) / dims, wh = exp *
// anchor / dims, score = sigmoid(objectness) * softmax(class); then
// class-agnostic NMS. The ONNX export is NCHW (channel = anchor * (5+C) + k).
//
// Two model zoo variants are recognized by their channel count:
//   6   person models, 1 anchor (0.5, 0.5) (the default when the config sets
//       none), 1 class;
//   255 COCO-80 models, 3 anchors (0.5, 0.5), (0.07, 0.25), (0.23, 0.7)
//       (st_yoloxn_d100_w025_480_config.yaml), 80 classes.
//
// Preprocessing follows the model's config: RGB, stretched to the input size
// ("aspect_ratio: fit", nearest), scaled by 1/255.

#include "models.hpp"
#include "sim_types.hpp"

#include <array>
#include <memory>
#include <string>
#include <vector>

namespace agent::glasses {

struct Detection {
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;  // Normalized [0, 1].
    float score = 0;
    int class_id = 0;
};

// One output level: NCHW float tensor [1, A * (5 + C), h, w].
struct YoloLevel {
    const float* data = nullptr;
    int h = 0;
    int w = 0;
};

// The model's head layout: anchors (w, h pairs, relative) and classes.
struct YoloxSpec {
    std::vector<std::pair<float, float>> anchors{{0.5f, 0.5f}};
    int num_classes = 1;
    std::vector<std::string> class_names{"person"};

    // Person (6 channels) or COCO-80 (255 channels); false otherwise.
    static bool from_channels(int channels, YoloxSpec& spec);
};

const std::vector<std::string>& coco_class_names();
// COCO classes unlikely in a wearer's street view (airplane, boat, train,
// farm and zoo animals, ...); the decoder keeps them only at score >= 0.8,
// since a small model hallucinates them at night and in clutter.
bool implausible_outdoors(int class_id);
// A short Chinese name for common COCO classes (the English name otherwise).
std::string coco_class_zh(int class_id);

// Decodes the three levels (any order; sorted by size internally), keeps
// scores >= threshold, applies NMS, returns at most max_out boxes, best first.
std::vector<Detection> decode_st_yoloxn(std::vector<YoloLevel> levels, int input_size,
                                        float threshold, float iou_threshold,
                                        std::size_t max_out = 8,
                                        const YoloxSpec& spec = YoloxSpec{});

// Stretch-resize (nearest) of an RGB image to size x size: what the
// STM32N6's DCMIPP ancillary pipe hands the NPU.
void resize_nearest_rgb(const std::uint8_t* rgb, int width, int height, int size,
                        std::vector<std::uint8_t>& out);

bool onnxruntime_available() noexcept;

// ONNX Runtime session over an ST YOLOX-nano person model. Built only with
// ONNX Runtime; otherwise open() fails with a message.
class OnnxPersonDetector {
public:
    OnnxPersonDetector();
    ~OnnxPersonDetector();
    OnnxPersonDetector(const OnnxPersonDetector&) = delete;
    OnnxPersonDetector& operator=(const OnnxPersonDetector&) = delete;

    bool open(const std::string& model_path, std::string& error);
    int input_size() const { return input_size_; }
    const YoloxSpec& spec() const { return spec_; }
    // rgb: size x size x 3 (already resized) or any size (resized here).
    bool detect(const std::uint8_t* rgb, int width, int height, float threshold,
                std::vector<Detection>& out, std::string& error);
    // Host wall time of the last run (the virtual latency is configured).
    double last_ms() const { return last_ms_; }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    int input_size_ = 0;
    double last_ms_ = 0;
    YoloxSpec spec_;
};

// The wearer's own body: a "person" box that reaches the bottom edge but
// lies in the lower part of the view (hands on handlebars, arms, legs), or
// one far wider than tall (no upright person looks like that). width and
// height are the frame's pixels, for the true aspect ratio.
bool is_ego_body(const Detection& d, int width, int height);

// Glasses labels from COCO detections: people; vehicles close enough to be a
// hazard (box at least `near` of the frame height, centered in the view);
// everything else object.
Label label_for_detection(const Detection& d, const YoloxSpec& spec, float near = 0.4f);

// The MCU's tiny model with real vision. A person model yields people; a
// COCO-80 model yields people, nearby vehicles (hazard) and other objects.
// What the model cannot see (text, gestures, non-vehicle hazards such as a
// step) still comes from the scene annotation through SimTinyModel.
struct VisionModelConfig {
    float threshold = 0.45f;
    SimTime latency_ms = 20;  // Virtual NPU latency (measure on the target).
};

class VisionTinyModel final : public ITinyModel {
public:
    VisionTinyModel(std::unique_ptr<OnnxPersonDetector> detector, std::uint32_t seed,
                    VisionModelConfig config = {}, TinyModelConfig annotated = {});
    PerceptionResult infer(const Frame& frame) override;
    SimTime latency_ms() const override { return config_.latency_ms; }
    const std::string& last_error() const { return error_; }

private:
    std::unique_ptr<OnnxPersonDetector> detector_;
    SimTinyModel annotated_;
    VisionModelConfig config_;
    std::string error_;
};

// The SoC's medium model with real vision: a (larger) person detector on
// the full frame confirms people; who they are (face ID), text (OCR) and
// other classes still come from the annotation through SimSceneModel.
class PaddleOcr;

class VisionSceneModel final : public ISceneModel {
public:
    // ocr may be null (text then comes from the annotation).
    VisionSceneModel(std::unique_ptr<OnnxPersonDetector> detector, SimTime latency_ms = 280,
                     float threshold = 0.5f, std::unique_ptr<PaddleOcr> ocr = nullptr);
    // Text whose box center falls in one of these normalized rectangles is
    // ignored (burned-in watermarks and HUD overlays of recorded videos).
    void add_ocr_ignore(float x0, float y0, float x1, float y1) {
        ignore_.push_back({x0, y0, x1, y1});
    }
    ~VisionSceneModel() override;
    SceneResult analyze(const Frame& frame) override;
    SimTime latency_ms() const override { return latency_ms_; }

private:
    std::unique_ptr<OnnxPersonDetector> detector_;
    std::unique_ptr<PaddleOcr> ocr_;
    std::vector<std::array<float, 4>> ignore_;
    SimSceneModel annotated_;
    SimTime latency_ms_;
    float threshold_;
    std::string error_;
};

}  // namespace agent::glasses
