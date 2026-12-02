#include "camera.hpp"

#include "person_detector.hpp"

namespace agent::glasses {

std::unique_ptr<ICamera> make_camera(const CameraConfig& config) {
    return std::make_unique<MipiCamera>(config);
}

MipiCamera::MipiCamera(CameraConfig config)
    : config_(config), source_(std::make_unique<SyntheticSource>(config.width, config.height)) {}

void MipiCamera::set_source(std::unique_ptr<IFrameSource> source) {
    source_ = source ? std::move(source)
                     : std::make_unique<SyntheticSource>(config_.width, config_.height);
    ended_ = false;
}

std::uint32_t MipiCamera::divider(std::uint32_t tap_fps) const {
    if (tap_fps == 0 || config_.fps == 0) {
        return 0;
    }
    const std::uint32_t d = config_.fps / tap_fps;
    return d == 0 ? 1 : d;
}

FramePtr MipiCamera::capture(SimTime t, bool for_mcu) {
    auto frame = std::make_shared<Frame>();
    frame->seq = seq_ + 1;
    frame->t = t;
    frame->truth = truth_;
    frame->gyro_rate = gyro_probe_ ? gyro_probe_() : 0.0f;
    if (!source_->next(truth_, frame->seq, frame->rgb)) {
        ended_ = true;
        return nullptr;
    }
    ++seq_;
    frame->width = source_->width();
    frame->height = source_->height();
    // Bin to the MCU thumbnail (area average of luma).
    const int w = frame->width;
    const int h = frame->height;
    for (int ty = 0; ty < Frame::kThumbH; ++ty) {
        const int y0 = ty * h / Frame::kThumbH;
        const int y1 = (ty + 1) * h / Frame::kThumbH;
        for (int tx = 0; tx < Frame::kThumbW; ++tx) {
            const int x0 = tx * w / Frame::kThumbW;
            const int x1 = (tx + 1) * w / Frame::kThumbW;
            unsigned sum = 0;
            unsigned count = 0;
            for (int y = y0; y < y1; y += 2) {
                for (int x = x0; x < x1; x += 2) {
                    const std::size_t i = (static_cast<std::size_t>(y) * w + x) * 3;
                    sum += (77u * frame->rgb[i] + 150u * frame->rgb[i + 1] + 29u * frame->rgb[i + 2]) >> 8;
                    ++count;
                }
            }
            frame->thumb[static_cast<std::size_t>(ty * Frame::kThumbW + tx)] =
                static_cast<std::uint8_t>(count > 0 ? sum / count : 0);
        }
    }
    if (for_mcu && config_.nn_size > 0) {
        frame->nn_size = config_.nn_size;
        resize_nearest_rgb(frame->rgb.data(), w, h, config_.nn_size, frame->nn);
    }
    return frame;
}

void MipiCamera::tick(SimTime now) {
    const SimTime period = config_.fps > 0 ? 1000 / config_.fps : 1000;
    const std::uint32_t mcu_div = divider(config_.mcu_fps);
    const std::uint32_t soc_div = divider(config_.soc_fps);
    while (next_ms_ <= now && !ended_) {
        const SimTime t = next_ms_;
        next_ms_ += period;
        const bool for_mcu = mcu_div > 0 && (seq_ + 1) % mcu_div == 0;
        const FramePtr frame = capture(t, for_mcu);
        if (!frame) {
            break;
        }
        if (observer_) {
            observer_(frame, CameraTap::sensor);
        }
        // Both receivers get the same buffer: no copy, no re-capture.
        if (!powered_) {
            continue;
        }
        if (for_mcu) {
            ++mcu_frames_;
            if (mcu_sink_) mcu_sink_(frame);
            if (observer_) observer_(frame, CameraTap::mcu);
        }
        if (soc_stream_ && soc_div > 0 && frame->seq % soc_div == 0) {
            ++soc_frames_;
            if (soc_sink_) soc_sink_(frame);
            if (observer_) observer_(frame, CameraTap::soc);
        }
    }
}

}  // namespace agent::glasses
