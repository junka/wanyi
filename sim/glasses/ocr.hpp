#pragma once

// Text reading for the SoC tier (Linux can afford it): PaddleOCR PP-OCRv4
// mobile, text detection (DB) + recognition (CRNN/SVTR, CTC), ONNX exports
// from the RapidOCR project, run with ONNX Runtime. Apache-2.0 models.
// See docs/mcu-perception.md, "SoC 读字".
//
// Follows PaddleOCR's own pre/post-processing (ppocr/data/imaug/operators.py
// DetResizeForTest + NormalizeImage, ppocr/postprocess/db_postprocess.py,
// ppocr/postprocess/rec_postprocess.py CTCLabelDecode):
//   detection   image in BGR order (PaddleOCR reads with OpenCV), longest
//               side limited to 960, both sides rounded to multiples of 32,
//               (x/255 - mean) / std with mean (0.485, 0.456, 0.406) and std
//               (0.229, 0.224, 0.225); probability map > 0.3; regions with a
//               mean score >= 0.6 are kept and grown by area * 1.5 / perimeter
//               (the "unclip" ratio).
//   recognition crops resized to height 48 (width keeps the aspect ratio),
//               (x/255 - 0.5) / 0.5, BGR; greedy CTC over 6625 classes: 0 is
//               blank, 1..6623 the ppocr_keys_v1.txt characters, 6624 space.
//
// Simplification: regions are axis-aligned boxes (connected components),
// not the rotated rectangles of the reference; tilted text reads worse.

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace agent::glasses {

struct OcrLine {
    std::string text;
    float score = 0;              // Mean character confidence.
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;  // Normalized box.
};

class PaddleOcr {
public:
    PaddleOcr();
    ~PaddleOcr();
    PaddleOcr(const PaddleOcr&) = delete;
    PaddleOcr& operator=(const PaddleOcr&) = delete;

    // det/rec: the PP-OCRv4 ONNX files; keys: ppocr_keys_v1.txt.
    bool open(const std::string& det, const std::string& rec, const std::string& keys,
              std::string& error);
    // Lines top to bottom, left to right, with score >= min_score.
    bool read(const std::uint8_t* rgb, int width, int height, std::vector<OcrLine>& lines,
              std::string& error, float min_score = 0.6f);
    double last_ms() const { return last_ms_; }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    double last_ms_ = 0;
};

// Greedy CTC decode of one [T, C] probability matrix (exposed for tests).
std::string ctc_greedy_decode(const float* probs, int steps, int classes,
                              const std::vector<std::string>& keys, float& score);

}  // namespace agent::glasses
