#include "person_detector.hpp"

#include "ocr.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>

#if defined(AGENT_HAVE_ONNXRUNTIME)
#include <onnxruntime_cxx_api.h>
#endif

namespace agent::glasses {
namespace {

float sigmoid(float x) { return 1.0f / (1.0f + std::exp(-x)); }

float iou(const Detection& a, const Detection& b) {
    const float ix = std::max(0.0f, std::min(a.x1, b.x1) - std::max(a.x0, b.x0));
    const float iy = std::max(0.0f, std::min(a.y1, b.y1) - std::max(a.y0, b.y0));
    const float inter = ix * iy;
    const float uni = (a.x1 - a.x0) * (a.y1 - a.y0) + (b.x1 - b.x0) * (b.y1 - b.y0) - inter;
    return uni > 0 ? inter / uni : 0;
}

constexpr int kStrides[3] = {8, 16, 32};

}  // namespace

const std::vector<std::string>& coco_class_names() {
    static const std::vector<std::string> names = {
        "person", "bicycle", "car", "motorcycle", "airplane", "bus", "train", "truck", "boat",
        "traffic light", "fire hydrant", "stop sign", "parking meter", "bench", "bird", "cat",
        "dog", "horse", "sheep", "cow", "elephant", "bear", "zebra", "giraffe", "backpack",
        "umbrella", "handbag", "tie", "suitcase", "frisbee", "skis", "snowboard", "sports ball",
        "kite", "baseball bat", "baseball glove", "skateboard", "surfboard", "tennis racket",
        "bottle", "wine glass", "cup", "fork", "knife", "spoon", "bowl", "banana", "apple",
        "sandwich", "orange", "broccoli", "carrot", "hot dog", "pizza", "donut", "cake", "chair",
        "couch", "potted plant", "bed", "dining table", "toilet", "tv", "laptop", "mouse",
        "remote", "keyboard", "cell phone", "microwave", "oven", "toaster", "sink",
        "refrigerator", "book", "clock", "vase", "scissors", "teddy bear", "hair drier",
        "toothbrush"};
    return names;
}

std::string coco_class_zh(int class_id) {
    switch (class_id) {
        case 0: return "人";
        case 1: return "自行车";
        case 2: return "汽车";
        case 3: return "摩托车";
        case 5: return "公交车";
        case 6: return "火车";
        case 7: return "卡车";
        case 9: return "红绿灯";
        case 11: return "停车标志";
        case 13: return "长椅";
        case 15: return "猫";
        case 16: return "狗";
        case 24: return "背包";
        case 25: return "雨伞";
        case 26: return "手提包";
        case 39: return "瓶子";
        case 41: return "杯子";
        case 56: return "椅子";
        case 60: return "桌子";
        case 62: return "电视";
        case 63: return "笔记本电脑";
        case 67: return "手机";
        case 73: return "书";
        case 4: return "飞机";
        case 8: return "船";
        case 10: return "消防栓";
        case 12: return "停车计时器";
        case 14: return "鸟";
        case 17: return "马";
        case 27: return "领带";
        case 28: return "行李箱";
        case 32: return "球";
        case 36: return "滑板";
        case 58: return "盆栽";
        case 61: return "马桶";
        case 74: return "时钟";
        default: {
            const auto& names = coco_class_names();
            return class_id >= 0 && class_id < static_cast<int>(names.size())
                       ? names[static_cast<std::size_t>(class_id)]
                       : "物体";
        }
    }
}

bool YoloxSpec::from_channels(int channels, YoloxSpec& spec) {
    if (channels == 6) {
        spec = YoloxSpec{};
        return true;
    }
    if (channels == 255) {
        spec.anchors = {{0.5f, 0.5f}, {0.07f, 0.25f}, {0.23f, 0.7f}};
        spec.num_classes = 80;
        spec.class_names = coco_class_names();
        return true;
    }
    return false;
}

bool is_ego_body(const Detection& d, int width, int height) {
    if (d.class_id != 0) {
        return false;
    }
    if (d.y1 >= 0.95f && d.y0 >= 0.45f) {
        return true;
    }
    const float w = (d.x1 - d.x0) * static_cast<float>(width);
    const float h = (d.y1 - d.y0) * static_cast<float>(height);
    return w > 0 && h / w < 0.5f;
}

Label label_for_detection(const Detection& d, const YoloxSpec& spec, float near) {
    if (spec.num_classes == 1 || d.class_id == 0) {
        return Label::person;
    }
    // bicycle, car, motorcycle, bus, truck: close (tall box) and ahead
    // (centered), not parked at the side of the view.
    const int id = d.class_id;
    const bool vehicle = id == 1 || id == 2 || id == 3 || id == 5 || id == 7;
    const float cx = (d.x0 + d.x1) / 2;
    if (vehicle && d.y1 - d.y0 >= near && cx > 0.25f && cx < 0.75f) {
        return Label::hazard;
    }
    return Label::object;
}

bool implausible_outdoors(int class_id) {
    // airplane, boat, horse, sheep, cow, elephant, bear, zebra, giraffe, train,
    // surfboard, skis, snowboard: real on a street only when very clear.
    switch (class_id) {
        case 4: case 6: case 8: case 17: case 18: case 19: case 20: case 21: case 22: case 23:
        case 30: case 31: case 37:
            return true;
        default:
            return false;
    }
}

std::vector<Detection> decode_st_yoloxn(std::vector<YoloLevel> levels, int input_size,
                                        float threshold, float iou_threshold,
                                        std::size_t max_out, const YoloxSpec& spec) {
    std::sort(levels.begin(), levels.end(),
              [](const YoloLevel& a, const YoloLevel& b) { return a.h > b.h; });
    const int attrs = 5 + spec.num_classes;
    std::vector<Detection> candidates;
    for (std::size_t level = 0; level < levels.size() && level < 3; ++level) {
        const YoloLevel& l = levels[level];
        const int plane = l.h * l.w;
        const float scale = static_cast<float>(input_size) / static_cast<float>(kStrides[level]);
        for (std::size_t a = 0; a < spec.anchors.size(); ++a) {
            const float* base = l.data + a * static_cast<std::size_t>(attrs) * static_cast<std::size_t>(plane);
            const float anchor_w = spec.anchors[a].first * scale;
            const float anchor_h = spec.anchors[a].second * scale;
            for (int y = 0; y < l.h; ++y) {
                for (int x = 0; x < l.w; ++x) {
                    const int i = y * l.w + x;
                    const float objectness = sigmoid(base[4 * plane + i]);
                    if (objectness < threshold) {
                        continue;  // score = objectness * p <= objectness
                    }
                    int best = 0;
                    float prob = 1.0f;
                    if (spec.num_classes > 1) {
                        float max_logit = base[5 * plane + i];
                        for (int c = 1; c < spec.num_classes; ++c) {
                            const float v = base[(5 + c) * plane + i];
                            if (v > max_logit) {
                                max_logit = v;
                                best = c;
                            }
                        }
                        float sum = 0;
                        for (int c = 0; c < spec.num_classes; ++c) {
                            sum += std::exp(base[(5 + c) * plane + i] - max_logit);
                        }
                        prob = 1.0f / sum;
                    }
                    const float score = objectness * prob;
                    if (score < threshold ||
                        (spec.num_classes > 1 && implausible_outdoors(best) && score < 0.8f)) {
                        continue;
                    }
                    const float cx = (sigmoid(base[0 * plane + i]) + static_cast<float>(x)) / static_cast<float>(l.w);
                    const float cy = (sigmoid(base[1 * plane + i]) + static_cast<float>(y)) / static_cast<float>(l.h);
                    const float bw = std::exp(base[2 * plane + i]) * anchor_w / static_cast<float>(l.w);
                    const float bh = std::exp(base[3 * plane + i]) * anchor_h / static_cast<float>(l.h);
                    Detection d;
                    d.x0 = std::clamp(cx - bw / 2, 0.0f, 1.0f);
                    d.y0 = std::clamp(cy - bh / 2, 0.0f, 1.0f);
                    d.x1 = std::clamp(cx + bw / 2, 0.0f, 1.0f);
                    d.y1 = std::clamp(cy + bh / 2, 0.0f, 1.0f);
                    d.score = score;
                    d.class_id = best;
                    candidates.push_back(d);
                }
            }
        }
    }
    std::sort(candidates.begin(), candidates.end(),
              [](const Detection& a, const Detection& b) { return a.score > b.score; });
    std::vector<Detection> kept;
    for (const Detection& d : candidates) {
        bool overlaps = false;
        for (const Detection& k : kept) {
            overlaps = overlaps || iou(d, k) > iou_threshold;
        }
        if (!overlaps) {
            kept.push_back(d);
            if (kept.size() >= max_out) break;
        }
    }
    return kept;
}

void resize_nearest_rgb(const std::uint8_t* rgb, int width, int height, int size,
                        std::vector<std::uint8_t>& out) {
    out.resize(static_cast<std::size_t>(size) * size * 3);
    for (int y = 0; y < size; ++y) {
        const int sy = y * height / size;
        for (int x = 0; x < size; ++x) {
            const int sx = x * width / size;
            const std::size_t s = (static_cast<std::size_t>(sy) * width + sx) * 3;
            const std::size_t d = (static_cast<std::size_t>(y) * size + x) * 3;
            out[d] = rgb[s];
            out[d + 1] = rgb[s + 1];
            out[d + 2] = rgb[s + 2];
        }
    }
}

#if defined(AGENT_HAVE_ONNXRUNTIME)

bool onnxruntime_available() noexcept { return true; }

struct OnnxPersonDetector::Impl {
    Ort::Env env{ORT_LOGGING_LEVEL_WARNING, "glasses-sim"};
    std::unique_ptr<Ort::Session> session;
    std::string input_name;
    std::vector<std::string> output_names;
    std::vector<float> input;
    std::vector<std::uint8_t> resized;
};

OnnxPersonDetector::OnnxPersonDetector() : impl_(std::make_unique<Impl>()) {}
OnnxPersonDetector::~OnnxPersonDetector() = default;

bool OnnxPersonDetector::open(const std::string& model_path, std::string& error) {
    try {
        Ort::SessionOptions options;
        options.SetIntraOpNumThreads(2);
        impl_->session = std::make_unique<Ort::Session>(impl_->env, model_path.c_str(), options);
        Ort::AllocatorWithDefaultOptions allocator;
        Ort::Session& s = *impl_->session;
        if (s.GetInputCount() != 1 || s.GetOutputCount() != 3) {
            error = "不是 ST YOLOX-nano 格式（需要 1 个输入、3 个输出）";
            return false;
        }
        impl_->input_name = s.GetInputNameAllocated(0, allocator).get();
        const Ort::TypeInfo info = s.GetInputTypeInfo(0);
        const std::vector<int64_t> shape = info.GetTensorTypeAndShapeInfo().GetShape();
        if (shape.size() != 4 || shape[1] != 3 || shape[2] != shape[3] || shape[2] <= 0) {
            error = "输入不是 [N,3,S,S]";
            return false;
        }
        input_size_ = static_cast<int>(shape[2]);
        impl_->output_names.clear();
        for (std::size_t i = 0; i < 3; ++i) {
            impl_->output_names.push_back(s.GetOutputNameAllocated(i, allocator).get());
        }
        const Ort::TypeInfo out_info = s.GetOutputTypeInfo(0);
        const std::vector<int64_t> out_shape = out_info.GetTensorTypeAndShapeInfo().GetShape();
        if (out_shape.size() != 4 ||
            !YoloxSpec::from_channels(static_cast<int>(out_shape[1]), spec_)) {
            error = "不认识的输出通道数（支持 6：人体，255：COCO 80 类）";
            return false;
        }
        return true;
    } catch (const Ort::Exception& e) {
        error = std::string("ONNX Runtime：") + e.what();
        return false;
    }
}

bool OnnxPersonDetector::detect(const std::uint8_t* rgb, int width, int height, float threshold,
                                std::vector<Detection>& out, std::string& error) {
    if (!impl_->session) {
        error = "model not open";
        return false;
    }
    const int size = input_size_;
    const std::uint8_t* pixels = rgb;
    if (width != size || height != size) {
        resize_nearest_rgb(rgb, width, height, size, impl_->resized);
        pixels = impl_->resized.data();
    }
    // HWC uint8 -> CHW float, x / 255.
    const std::size_t plane = static_cast<std::size_t>(size) * size;
    impl_->input.resize(plane * 3);
    for (std::size_t i = 0; i < plane; ++i) {
        for (std::size_t c = 0; c < 3; ++c) {
            impl_->input[c * plane + i] = static_cast<float>(pixels[i * 3 + c]) / 255.0f;
        }
    }
    try {
        const std::array<int64_t, 4> shape{1, 3, size, size};
        Ort::MemoryInfo memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        Ort::Value tensor = Ort::Value::CreateTensor<float>(memory, impl_->input.data(),
                                                           impl_->input.size(), shape.data(),
                                                           shape.size());
        const char* input_names[] = {impl_->input_name.c_str()};
        const char* output_names[3] = {impl_->output_names[0].c_str(),
                                       impl_->output_names[1].c_str(),
                                       impl_->output_names[2].c_str()};
        const auto start = std::chrono::steady_clock::now();
        std::vector<Ort::Value> outputs =
            impl_->session->Run(Ort::RunOptions{nullptr}, input_names, &tensor, 1, output_names, 3);
        last_ms_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                       .count();
        std::vector<YoloLevel> levels;
        for (Ort::Value& value : outputs) {
            const std::vector<int64_t> s = value.GetTensorTypeAndShapeInfo().GetShape();
            if (s.size() != 4 || s[1] != static_cast<int64_t>(spec_.anchors.size()) *
                                                  (5 + spec_.num_classes)) {
                error = "unexpected output shape";
                return false;
            }
            levels.push_back({value.GetTensorData<float>(), static_cast<int>(s[2]),
                              static_cast<int>(s[3])});
        }
        out = decode_st_yoloxn(levels, size, threshold, 0.5f, 16, spec_);
        return true;
    } catch (const Ort::Exception& e) {
        error = std::string("ONNX Runtime：") + e.what();
        return false;
    }
}

#else  // !AGENT_HAVE_ONNXRUNTIME

bool onnxruntime_available() noexcept { return false; }

struct OnnxPersonDetector::Impl {};
OnnxPersonDetector::OnnxPersonDetector() : impl_(std::make_unique<Impl>()) {}
OnnxPersonDetector::~OnnxPersonDetector() = default;

bool OnnxPersonDetector::open(const std::string&, std::string& error) {
    error = "built without ONNX Runtime (brew install onnxruntime, then reconfigure)";
    return false;
}

bool OnnxPersonDetector::detect(const std::uint8_t*, int, int, float, std::vector<Detection>&,
                                std::string& error) {
    error = "built without ONNX Runtime";
    return false;
}

#endif

VisionTinyModel::VisionTinyModel(std::unique_ptr<OnnxPersonDetector> detector, std::uint32_t seed,
                                 VisionModelConfig config, TinyModelConfig annotated)
    : detector_(std::move(detector)), annotated_(seed, annotated), config_(config) {}

namespace {

int label_rank(Label label) {
    switch (label) {
        case Label::hazard: return 3;
        case Label::person: return 2;
        case Label::object: return 1;
        default: return 0;
    }
}

}  // namespace

PerceptionResult VisionTinyModel::infer(const Frame& frame) {
    const YoloxSpec& spec = detector_->spec();
    const bool coco = spec.num_classes > 1;
    // What the detector can produce is never taken from the annotation.
    Frame annotated = Frame{};
    annotated.seq = frame.seq;
    annotated.t = frame.t;
    const Label truth = frame.truth.label;
    const bool model_covers = truth == Label::person || (coco && truth == Label::object);
    if (!model_covers) {
        annotated.truth = frame.truth;
    }
    PerceptionResult result = annotated_.infer(annotated);
    if (result.label == Label::person || (coco && result.label == Label::object)) {
        result = PerceptionResult{};  // A false positive the detector owns.
        result.frame_seq = frame.seq;
        result.t = frame.t;
    }

    std::vector<Detection> found;
    const bool have_nn = frame.nn_size > 0 && !frame.nn.empty();
    const bool ok = have_nn ? detector_->detect(frame.nn.data(), frame.nn_size, frame.nn_size,
                                                config_.threshold, found, error_)
                            : detector_->detect(frame.rgb.data(), frame.width, frame.height,
                                                config_.threshold, found, error_);
    // Boxes are normalized to the frame, so its aspect ratio applies.
    found.erase(std::remove_if(found.begin(), found.end(),
                               [&](const Detection& d) {
                                   return is_ego_body(d, frame.width, frame.height);
                               }),
                found.end());
    if (!ok || found.empty()) {
        return result;
    }
    // The most urgent label wins (hazard > person > object); an annotated
    // hazard or text the model cannot see keeps precedence over objects.
    Label best = Label::none;
    float best_score = 0;
    for (const Detection& d : found) {
        const Label label = label_for_detection(d, spec);
        if (label_rank(label) > label_rank(best) ||
            (label == best && d.score > best_score)) {
            best = label;
            best_score = d.score;
        }
    }
    if (result.label != Label::none && label_rank(result.label) >= label_rank(best) &&
        result.label != Label::object) {
        return result;
    }
    if (best == Label::object && result.label != Label::none) {
        return result;  // Annotated text / gesture over a generic object.
    }
    result.label = best;
    result.score = static_cast<std::uint8_t>(std::lround(best_score * 100));
    result.box_count = 0;
    for (const Detection& d : found) {
        if (result.box_count >= result.boxes.size()) break;
        PerceptionBox& box = result.boxes[result.box_count++];
        box.x0 = static_cast<std::uint16_t>(std::lround(d.x0 * 1000));
        box.y0 = static_cast<std::uint16_t>(std::lround(d.y0 * 1000));
        box.x1 = static_cast<std::uint16_t>(std::lround(d.x1 * 1000));
        box.y1 = static_cast<std::uint16_t>(std::lround(d.y1 * 1000));
        box.score = static_cast<std::uint8_t>(std::lround(d.score * 100));
        box.label = label_for_detection(d, spec);
        box.class_id = static_cast<std::uint8_t>(d.class_id);
    }
    return result;
}

VisionSceneModel::VisionSceneModel(std::unique_ptr<OnnxPersonDetector> detector, SimTime latency_ms,
                                   float threshold, std::unique_ptr<PaddleOcr> ocr)
    : detector_(std::move(detector)), ocr_(std::move(ocr)), annotated_(latency_ms),
      latency_ms_(latency_ms), threshold_(threshold) {}

VisionSceneModel::~VisionSceneModel() = default;

SceneResult VisionSceneModel::analyze(const Frame& frame) {
    SceneResult annotated = annotated_.analyze(frame);
    SceneResult result;
    result.frame_seq = frame.seq;
    result.t = frame.t;

    std::vector<Detection> found;
    const bool detected =
        detector_->detect(frame.rgb.data(), frame.width, frame.height, threshold_, found, error_);
    if (!detected) {
        return annotated;
    }
    const std::size_t before_ego = found.size();
    found.erase(std::remove_if(found.begin(), found.end(),
                               [&](const Detection& d) {
                                   return is_ego_body(d, frame.width, frame.height);
                               }),
                found.end());
    result.ego_visible = found.size() < before_ego;
    const YoloxSpec& spec = detector_->spec();

    // Real text when OCR is there; the annotation otherwise.
    std::string text;
    bool text_at = false;
    float text_x = 0.5f, text_y = 0.5f;  // the first line's center (a translation label follows it)
    if (ocr_) {
        std::vector<OcrLine> lines;
        if (ocr_->read(frame.rgb.data(), frame.width, frame.height, lines, error_, 0.85f)) {
            for (const OcrLine& line : lines) {
                const float cx = (line.x0 + line.x1) / 2;
                const float cy = (line.y0 + line.y1) / 2;
                bool ignored = false;
                for (const auto& r : ignore_) {
                    ignored = ignored || (cx >= r[0] && cx <= r[2] && cy >= r[1] && cy <= r[3]);
                }
                if (ignored) continue;
                if (!text_at) text_at = true, text_x = cx, text_y = cy;
                if (!text.empty()) text += ' ';
                text += line.text;
                if (text.size() > 120) break;
            }
        }
    } else if (annotated.label == Label::text) {
        text = annotated.text;
        text_at = annotated.text_at, text_x = annotated.text_x, text_y = annotated.text_y;
    }

    // Count what was found, by class, in order of first appearance.
    std::vector<std::pair<int, int>> counts;
    bool hazard = false;
    int hazard_class = 0;
    int people = 0;
    float best_person = 0;
    for (const Detection& d : found) {
        const Label label = label_for_detection(d, spec);
        if (label == Label::hazard && !hazard) {
            hazard = true;
            hazard_class = d.class_id;
        }
        if (d.class_id == 0) {
            ++people;
            best_person = std::max(best_person, d.score);
        }
        auto it = std::find_if(counts.begin(), counts.end(),
                               [&](const std::pair<int, int>& c) { return c.first == d.class_id; });
        if (it == counts.end()) {
            counts.emplace_back(d.class_id, 1);
        } else {
            ++it->second;
        }
        const auto height = static_cast<std::uint16_t>(std::lround(std::clamp(d.y1 - d.y0, 0.0f, 1.0f) * 1000));
        auto obj = std::find_if(result.objects.begin(), result.objects.end(),
                                [&](const SceneObject& o) { return o.class_id == d.class_id; });
        if (obj == result.objects.end()) {
            result.objects.push_back({d.class_id, 1, height});
        } else {
            ++obj->count;
            obj->max_height = std::max(obj->max_height, height);
        }
    }
    std::string inventory;
    for (const auto& c : counts) {
        if (!inventory.empty()) inventory += "、";
        const bool vehicle = c.first == 1 || c.first == 2 || c.first == 3 || c.first == 5 || c.first == 7;
        inventory += std::to_string(c.second) + (vehicle ? " 辆" : " 个") + coco_class_zh(c.first);
        if (spec.num_classes == 1) {
            inventory = std::to_string(c.second) + " 个人";
        }
    }

    result.text = text;
    result.text_at = text_at && !text.empty();
    result.text_x = text_x;
    result.text_y = text_y;
    if (hazard) {
        result.label = Label::hazard;
        result.confidence = 90;
        result.caption = "注意，" + coco_class_zh(hazard_class) + "离得很近";
    } else if (people > 0) {
        result.label = Label::person;
        result.confidence = static_cast<std::uint8_t>(std::lround(best_person * 100));
        // Face ID: annotated until a real model is plugged in.
        result.name = frame.truth.label == Label::person ? frame.truth.detail : std::string();
        if (!result.name.empty()) {
            result.caption = "前方是" + result.name;
        } else if (people == 1 && counts.size() == 1) {
            result.caption = "前方有一位不认识的人";
        } else {
            result.caption = "前方有 " + inventory;
        }
    } else if (!text.empty()) {
        result.label = Label::text;
        result.confidence = 80;
        result.caption = "看到文字：" + text;
    } else if (!found.empty()) {
        result.label = Label::object;
        result.confidence = 80;
        result.caption = "前方有 " + inventory;
    } else if (annotated.label != Label::person && annotated.label != Label::object) {
        annotated.text = text.empty() ? annotated.text : text;
        return annotated;  // Annotated hazard (a step) or gesture.
    } else {
        result.confidence = 60;
        result.caption = "前方没有需要注意的东西";
    }
    if (!text.empty() && result.label != Label::text) {
        result.caption += "，还有文字：" + text;
    }
    return result;
}

}  // namespace agent::glasses
