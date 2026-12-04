#include "frame_source.hpp"

#include <cstdlib>
#include <cstring>

namespace agent::glasses {
namespace {

void fill_rect(std::vector<std::uint8_t>& rgb, int w, int h, int x0, int y0, int x1, int y1,
               std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    for (int y = y0 < 0 ? 0 : y0; y < y1 && y < h; ++y) {
        for (int x = x0 < 0 ? 0 : x0; x < x1 && x < w; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * w + x) * 3;
            rgb[i] = r;
            rgb[i + 1] = g;
            rgb[i + 2] = b;
        }
    }
}

void fill_circle(std::vector<std::uint8_t>& rgb, int w, int h, int cx, int cy, int radius,
                 std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    for (int y = cy - radius; y <= cy + radius; ++y) {
        for (int x = cx - radius; x <= cx + radius; ++x) {
            if (x < 0 || y < 0 || x >= w || y >= h ||
                (x - cx) * (x - cx) + (y - cy) * (y - cy) > radius * radius) {
                continue;
            }
            const std::size_t i = (static_cast<std::size_t>(y) * w + x) * 3;
            rgb[i] = r;
            rgb[i + 1] = g;
            rgb[i + 2] = b;
        }
    }
}

std::string shell_quote(const std::string& text) {
    std::string out = "'";
    for (char c : text) {
        if (c == '\'') {
            out += "'\\''";
        } else {
            out += c;
        }
    }
    return out + "'";
}

std::string run(const std::string& command) {
    std::string out;
    if (std::FILE* p = ::popen(command.c_str(), "r")) {
        char buffer[256];
        while (std::fgets(buffer, sizeof(buffer), p) != nullptr) {
            out += buffer;
        }
        ::pclose(p);
    }
    return out;
}

}  // namespace

bool SyntheticSource::next(const SceneTruth& truth, std::uint32_t seq, std::vector<std::uint8_t>& rgb) {
    const int w = width_;
    const int h = height_;
    rgb.assign(static_cast<std::size_t>(w) * h * 3, 0);
    // Sky and ground, with a slow drift so consecutive frames differ.
    const int drift = static_cast<int>(seq % 120);
    fill_rect(rgb, w, h, 0, 0, w, h / 2, 120, 160, 200);
    fill_rect(rgb, w, h, 0, h / 2, w, h, 90, 90, 80);
    for (int x = -drift; x < w; x += 60) {
        fill_rect(rgb, w, h, x, h / 2 + h / 8, x + 30, h / 2 + h / 8 + 4, 200, 200, 190);
    }
    const int cx = w / 2;
    switch (truth.label) {
        case Label::person:
            fill_circle(rgb, w, h, cx, h / 3, h / 10, 230, 190, 160);
            fill_rect(rgb, w, h, cx - h / 9, h / 3 + h / 10, cx + h / 9, h - h / 8, 40, 70, 150);
            break;
        case Label::text:
            fill_rect(rgb, w, h, cx - w / 5, h / 4, cx + w / 5, h / 2, 20, 120, 60);
            for (int row = 0; row < 2; ++row) {
                fill_rect(rgb, w, h, cx - w / 6, h / 4 + h / 16 + row * h / 10, cx + w / 6,
                          h / 4 + h / 16 + row * h / 10 + h / 30, 240, 240, 240);
            }
            break;
        case Label::hazard:
            for (int i = 0; i < 6; ++i) {
                const bool yellow = i % 2 == 0;
                fill_rect(rgb, w, h, w / 6 + i * w / 9, h * 2 / 3, w / 6 + (i + 1) * w / 9, h * 3 / 4,
                          yellow ? 250 : 20, yellow ? 200 : 20, 20);
            }
            break;
        case Label::hand_gesture:
            fill_circle(rgb, w, h, cx, h * 2 / 3, h / 8, 230, 190, 160);
            break;
        case Label::object:
            fill_rect(rgb, w, h, cx - h / 8, h / 2, cx + h / 8, h / 2 + h / 4, 160, 60, 160);
            break;
        case Label::road:
            // A road receding to the horizon: asphalt with a dashed centre line.
            fill_rect(rgb, w, h, 0, h * 2 / 3, w, h, 70, 70, 74);
            for (int x = -w; x < w * 2; x += w / 8) {
                fill_rect(rgb, w, h, x, h * 5 / 6, x + w / 16, h * 5 / 6 + h / 24, 230, 230, 220);
            }
            for (int i = 0; i < 5; ++i) {
                fill_rect(rgb, w, h, cx - 3, h / 2 + i * h / 12, cx + 3, h / 2 + i * h / 12 + h / 40,
                          235, 235, 225);
            }
            break;
        case Label::none:
            break;
    }
    return true;
}

bool ffmpeg_available() {
    return run("ffmpeg -hide_banner -version 2>/dev/null").find("ffmpeg version") != std::string::npos;
}

std::unique_ptr<VideoFileSource> VideoFileSource::open(const std::string& path, int width,
                                                       std::uint32_t fps, bool loop,
                                                       std::string& error) {
    if (!ffmpeg_available()) {
        error = "需要 ffmpeg 命令行工具来解码视频（brew install ffmpeg / apt install ffmpeg）";
        return nullptr;
    }
    const std::string probe = run(
        "ffprobe -v error -select_streams v:0 -show_entries stream=width,height:format=duration "
        "-of default=noprint_wrappers=1 " +
        shell_quote(path) + " 2>/dev/null");
    int src_w = 0;
    int src_h = 0;
    double duration = 0;
    std::size_t at = probe.find("width=");
    if (at != std::string::npos) src_w = std::atoi(probe.c_str() + at + 6);
    at = probe.find("height=");
    if (at != std::string::npos) src_h = std::atoi(probe.c_str() + at + 7);
    at = probe.find("duration=");
    if (at != std::string::npos) duration = std::atof(probe.c_str() + at + 9);
    if (src_w <= 0 || src_h <= 0) {
        error = "读不出视频尺寸：" + path;
        return nullptr;
    }
    std::unique_ptr<VideoFileSource> source(new VideoFileSource());
    source->width_ = width & ~1;
    source->height_ = (static_cast<int>(static_cast<double>(width) * src_h / src_w) + 1) & ~1;
    source->duration_s_ = duration;
    const std::string command = "ffmpeg -v error -nostdin " +
                                std::string(loop ? "-stream_loop -1 " : "") + "-i " +
                                shell_quote(path) + " -an -vf fps=" + std::to_string(fps) +
                                ",scale=" + std::to_string(source->width_) + ":" +
                                std::to_string(source->height_) +
                                " -f rawvideo -pix_fmt rgb24 - 2>/dev/null";
    source->pipe_ = ::popen(command.c_str(), "r");
    if (source->pipe_ == nullptr) {
        error = "无法启动 ffmpeg";
        return nullptr;
    }
    return source;
}

VideoFileSource::~VideoFileSource() {
    if (pipe_ != nullptr) {
        ::pclose(pipe_);
    }
}

bool VideoFileSource::next(const SceneTruth&, std::uint32_t, std::vector<std::uint8_t>& rgb) {
    const std::size_t size = static_cast<std::size_t>(width_) * height_ * 3;
    rgb.resize(size);
    std::size_t done = 0;
    while (done < size) {
        const std::size_t n = std::fread(rgb.data() + done, 1, size - done, pipe_);
        if (n == 0) {
            return false;
        }
        done += n;
    }
    return true;
}

}  // namespace agent::glasses
