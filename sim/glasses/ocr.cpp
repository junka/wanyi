#include "ocr.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <chrono>
#include <cmath>
#include <fstream>

#if defined(AGENT_HAVE_ONNXRUNTIME)
#include <onnxruntime_cxx_api.h>
#endif

namespace agent::glasses {

std::string ctc_greedy_decode(const float* probs, int steps, int classes,
                              const std::vector<std::string>& keys, float& score) {
    std::string text;
    int previous = 0;
    float sum = 0;
    int count = 0;
    for (int t = 0; t < steps; ++t) {
        const float* row = probs + static_cast<std::size_t>(t) * classes;
        int best = 0;
        for (int c = 1; c < classes; ++c) {
            if (row[c] > row[best]) best = c;
        }
        if (best != 0 && best != previous) {
            if (best - 1 < static_cast<int>(keys.size())) {
                text += keys[static_cast<std::size_t>(best - 1)];
            } else {
                text += ' ';  // The extra class after the dictionary.
            }
            sum += row[best];
            ++count;
        }
        previous = best;
    }
    score = count > 0 ? sum / static_cast<float>(count) : 0;
    return text;
}

#if defined(AGENT_HAVE_ONNXRUNTIME)

namespace {

struct Box {
    int x0, y0, x1, y1;
    float score;
};

// Bilinear resize of an RGB crop into a float CHW tensor, BGR order, with
// a per-channel (x/255 - mean) / std.
void to_tensor(const std::uint8_t* rgb, int width, int x0, int y0, int cw, int ch, int out_w,
               int out_h, const float mean[3], const float stdev[3], float* out) {
    const std::size_t plane = static_cast<std::size_t>(out_w) * out_h;
    for (int y = 0; y < out_h; ++y) {
        const float sy = (static_cast<float>(y) + 0.5f) * static_cast<float>(ch) / static_cast<float>(out_h) - 0.5f;
        const int y_lo = std::clamp(static_cast<int>(std::floor(sy)), 0, ch - 1);
        const int y_hi = std::min(y_lo + 1, ch - 1);
        const float fy = std::clamp(sy - static_cast<float>(y_lo), 0.0f, 1.0f);
        for (int x = 0; x < out_w; ++x) {
            const float sx = (static_cast<float>(x) + 0.5f) * static_cast<float>(cw) / static_cast<float>(out_w) - 0.5f;
            const int x_lo = std::clamp(static_cast<int>(std::floor(sx)), 0, cw - 1);
            const int x_hi = std::min(x_lo + 1, cw - 1);
            const float fx = std::clamp(sx - static_cast<float>(x_lo), 0.0f, 1.0f);
            for (int c = 0; c < 3; ++c) {
                const int src_c = 2 - c;  // BGR planes from RGB pixels.
                auto at = [&](int yy, int xx) {
                    return static_cast<float>(
                        rgb[(static_cast<std::size_t>(y0 + yy) * width + (x0 + xx)) * 3 + src_c]);
                };
                const float v = (at(y_lo, x_lo) * (1 - fx) + at(y_lo, x_hi) * fx) * (1 - fy) +
                                (at(y_hi, x_lo) * (1 - fx) + at(y_hi, x_hi) * fx) * fy;
                out[static_cast<std::size_t>(c) * plane + static_cast<std::size_t>(y) * out_w + x] =
                    (v / 255.0f - mean[c]) / stdev[c];
            }
        }
    }
}

// Connected components of prob > thresh (4-neighborhood), as boxes with the
// mean probability of their pixels.
std::vector<Box> components(const float* prob, int w, int h, float thresh) {
    std::vector<std::uint8_t> seen(static_cast<std::size_t>(w) * h, 0);
    std::vector<Box> boxes;
    std::vector<int> stack;
    for (int start = 0; start < w * h; ++start) {
        if (seen[static_cast<std::size_t>(start)] || prob[start] <= thresh) continue;
        Box box{start % w, start / w, start % w, start / w, 0};
        double sum = 0;
        int count = 0;
        stack.assign(1, start);
        seen[static_cast<std::size_t>(start)] = 1;
        while (!stack.empty()) {
            const int i = stack.back();
            stack.pop_back();
            const int x = i % w, y = i / w;
            box.x0 = std::min(box.x0, x);
            box.x1 = std::max(box.x1, x);
            box.y0 = std::min(box.y0, y);
            box.y1 = std::max(box.y1, y);
            sum += prob[i];
            ++count;
            const int n[4] = {x > 0 ? i - 1 : -1, x + 1 < w ? i + 1 : -1, y > 0 ? i - w : -1,
                              y + 1 < h ? i + w : -1};
            for (int j : n) {
                if (j >= 0 && !seen[static_cast<std::size_t>(j)] && prob[j] > thresh) {
                    seen[static_cast<std::size_t>(j)] = 1;
                    stack.push_back(j);
                }
            }
        }
        if (count >= 10) {
            box.score = static_cast<float>(sum / count);
            boxes.push_back(box);
        }
    }
    return boxes;
}

}  // namespace

struct PaddleOcr::Impl {
    Ort::Env env{ORT_LOGGING_LEVEL_WARNING, "glasses-ocr"};
    std::unique_ptr<Ort::Session> det;
    std::unique_ptr<Ort::Session> rec;
    std::string det_in, det_out, rec_in, rec_out;
    std::vector<std::string> keys;
};

PaddleOcr::PaddleOcr() : impl_(std::make_unique<Impl>()) {}
PaddleOcr::~PaddleOcr() = default;

bool PaddleOcr::open(const std::string& det, const std::string& rec, const std::string& keys,
                     std::string& error) {
    std::ifstream in(keys);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        impl_->keys.push_back(line);
    }
    if (impl_->keys.size() < 1000) {
        error = "读不到字典 " + keys;
        return false;
    }
    try {
        Ort::SessionOptions options;
        options.SetIntraOpNumThreads(2);
        impl_->det = std::make_unique<Ort::Session>(impl_->env, det.c_str(), options);
        impl_->rec = std::make_unique<Ort::Session>(impl_->env, rec.c_str(), options);
        Ort::AllocatorWithDefaultOptions allocator;
        impl_->det_in = impl_->det->GetInputNameAllocated(0, allocator).get();
        impl_->det_out = impl_->det->GetOutputNameAllocated(0, allocator).get();
        impl_->rec_in = impl_->rec->GetInputNameAllocated(0, allocator).get();
        impl_->rec_out = impl_->rec->GetOutputNameAllocated(0, allocator).get();
    } catch (const Ort::Exception& e) {
        error = std::string("ONNX Runtime：") + e.what();
        return false;
    }
    return true;
}

bool PaddleOcr::read(const std::uint8_t* rgb, int width, int height, std::vector<OcrLine>& lines,
                     std::string& error, float min_score) {
    lines.clear();
    if (!impl_->det) {
        error = "OCR not open";
        return false;
    }
    const auto started = std::chrono::steady_clock::now();
    try {
        Ort::MemoryInfo memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        // --- Detection ---------------------------------------------------
        const float scale = std::min(1.0f, 960.0f / static_cast<float>(std::max(width, height)));
        const int dw = std::max(32, static_cast<int>(std::lround(width * scale / 32.0f)) * 32);
        const int dh = std::max(32, static_cast<int>(std::lround(height * scale / 32.0f)) * 32);
        static const float kDetMean[3] = {0.485f, 0.456f, 0.406f};
        static const float kDetStd[3] = {0.229f, 0.224f, 0.225f};
        std::vector<float> input(static_cast<std::size_t>(3) * dw * dh);
        to_tensor(rgb, width, 0, 0, width, height, dw, dh, kDetMean, kDetStd, input.data());
        const std::array<int64_t, 4> det_shape{1, 3, dh, dw};
        Ort::Value det_tensor = Ort::Value::CreateTensor<float>(memory, input.data(), input.size(),
                                                               det_shape.data(), 4);
        const char* det_in[] = {impl_->det_in.c_str()};
        const char* det_out[] = {impl_->det_out.c_str()};
        std::vector<Ort::Value> det_result =
            impl_->det->Run(Ort::RunOptions{nullptr}, det_in, &det_tensor, 1, det_out, 1);
        const float* prob = det_result[0].GetTensorData<float>();
        std::vector<Box> boxes = components(prob, dw, dh, 0.3f);

        // --- Recognition per region -----------------------------------------
        static const float kRecMean[3] = {0.5f, 0.5f, 0.5f};
        static const float kRecStd[3] = {0.5f, 0.5f, 0.5f};
        const float sx = static_cast<float>(width) / static_cast<float>(dw);
        const float sy = static_cast<float>(height) / static_cast<float>(dh);
        for (const Box& b : boxes) {
            if (b.score < 0.6f) continue;
            // Unclip: grow by area * ratio / perimeter.
            const float bw = static_cast<float>(b.x1 - b.x0 + 1);
            const float bh = static_cast<float>(b.y1 - b.y0 + 1);
            const float d = bw * bh * 1.5f / (2.0f * (bw + bh));
            const int x0 = std::clamp(static_cast<int>((static_cast<float>(b.x0) - d) * sx), 0, width - 1);
            const int y0 = std::clamp(static_cast<int>((static_cast<float>(b.y0) - d) * sy), 0, height - 1);
            const int x1 = std::clamp(static_cast<int>((static_cast<float>(b.x1) + 1 + d) * sx), x0 + 1, width);
            const int y1 = std::clamp(static_cast<int>((static_cast<float>(b.y1) + 1 + d) * sy), y0 + 1, height);
            const int cw = x1 - x0;
            const int ch = y1 - y0;
            if (ch < 6 || cw < 6) continue;
            const int rh = 48;
            const int rw = std::clamp(static_cast<int>(std::ceil(48.0f * cw / ch)), 16, 1280);
            std::vector<float> crop(static_cast<std::size_t>(3) * rw * rh);
            to_tensor(rgb, width, x0, y0, cw, ch, rw, rh, kRecMean, kRecStd, crop.data());
            const std::array<int64_t, 4> rec_shape{1, 3, rh, rw};
            Ort::Value rec_tensor = Ort::Value::CreateTensor<float>(memory, crop.data(), crop.size(),
                                                                   rec_shape.data(), 4);
            const char* rec_in[] = {impl_->rec_in.c_str()};
            const char* rec_out[] = {impl_->rec_out.c_str()};
            std::vector<Ort::Value> rec_result =
                impl_->rec->Run(Ort::RunOptions{nullptr}, rec_in, &rec_tensor, 1, rec_out, 1);
            const std::vector<int64_t> shape = rec_result[0].GetTensorTypeAndShapeInfo().GetShape();
            if (shape.size() != 3) continue;
            OcrLine line;
            line.text = ctc_greedy_decode(rec_result[0].GetTensorData<float>(),
                                          static_cast<int>(shape[1]), static_cast<int>(shape[2]),
                                          impl_->keys, line.score);
            if (line.text.empty() || line.score < min_score) continue;
            line.x0 = static_cast<float>(x0) / static_cast<float>(width);
            line.y0 = static_cast<float>(y0) / static_cast<float>(height);
            line.x1 = static_cast<float>(x1) / static_cast<float>(width);
            line.y1 = static_cast<float>(y1) / static_cast<float>(height);
            lines.push_back(line);
        }
    } catch (const Ort::Exception& e) {
        error = std::string("ONNX Runtime：") + e.what();
        return false;
    }
    std::sort(lines.begin(), lines.end(), [](const OcrLine& a, const OcrLine& b) {
        return std::fabs(a.y0 - b.y0) > 0.02f ? a.y0 < b.y0 : a.x0 < b.x0;
    });
    last_ms_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    return true;
}

#else

struct PaddleOcr::Impl {};
PaddleOcr::PaddleOcr() : impl_(std::make_unique<Impl>()) {}
PaddleOcr::~PaddleOcr() = default;
bool PaddleOcr::open(const std::string&, const std::string&, const std::string&, std::string& error) {
    error = "built without ONNX Runtime";
    return false;
}
bool PaddleOcr::read(const std::uint8_t*, int, int, std::vector<OcrLine>&, std::string& error, float) {
    error = "built without ONNX Runtime";
    return false;
}

#endif

}  // namespace agent::glasses
