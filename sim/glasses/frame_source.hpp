#pragma once

// Where the camera's pixels come from: a video file decoded by the ffmpeg
// command-line tool (any format ffmpeg reads; looped or once), or a
// synthetic picture drawn from the scene truth when there is no video.

#include "sim_types.hpp"

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace agent::glasses {

class IFrameSource {
public:
    virtual ~IFrameSource() = default;
    virtual int width() const = 0;
    virtual int height() const = 0;
    // Fills rgb (width*height*3) with the next frame at the camera rate.
    // False at the end of a non-looping video.
    virtual bool next(const SceneTruth& truth, std::uint32_t seq, std::vector<std::uint8_t>& rgb) = 0;
};

// Shapes per label (a figure for person, a sign for text, stripes for
// hazard), so the viewer and the thumbnails show something meaningful.
class SyntheticSource final : public IFrameSource {
public:
    SyntheticSource(int width, int height) : width_(width), height_(height) {}
    int width() const override { return width_; }
    int height() const override { return height_; }
    bool next(const SceneTruth& truth, std::uint32_t seq, std::vector<std::uint8_t>& rgb) override;

private:
    int width_;
    int height_;
};

// ffmpeg -i FILE -vf fps=FPS,scale=W:H -f rawvideo -pix_fmt rgb24 -
class VideoFileSource final : public IFrameSource {
public:
    ~VideoFileSource() override;
    // width: decode width (height keeps the aspect ratio, even). fps: the
    // camera sensor rate. Returns null with error when ffmpeg or the file
    // is unusable.
    static std::unique_ptr<VideoFileSource> open(const std::string& path, int width,
                                                 std::uint32_t fps, bool loop, std::string& error);
    int width() const override { return width_; }
    int height() const override { return height_; }
    bool next(const SceneTruth& truth, std::uint32_t seq, std::vector<std::uint8_t>& rgb) override;
    double duration_s() const { return duration_s_; }

private:
    VideoFileSource() = default;
    std::FILE* pipe_ = nullptr;
    int width_ = 0;
    int height_ = 0;
    double duration_s_ = 0;
};

bool ffmpeg_available();

}  // namespace agent::glasses
