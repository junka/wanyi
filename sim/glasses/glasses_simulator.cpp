#include "glasses_simulator.hpp"

#include <chrono>
#include <cstdio>
#include <sstream>
#include <thread>

namespace agent::glasses {

void apply_mcu_profile(GlassesConfig& config, McuProfile profile, int nn_size) {
    if (profile != McuProfile::stm32n6) {
        return;
    }
    config.camera.nn_size = nn_size;
    // Neural-ART runs a YOLOX-nano class detector in tens of ms or less;
    // 20 ms is an estimate until measured (ST Edge AI Developer Cloud).
    config.tiny_model.latency_ms = 20;
    // AN6000: core domain ~10 mW in Stop. ST's benchmark wiki: ~225 mW
    // whole-system average while the NPU runs YOLOv8n-256 (an upper bound
    // for the smaller person model).
    config.power.mcu_idle_mw = 10.0;
    config.power.mcu_infer_mw = 215.0;
}

GlassesSimulator::GlassesSimulator(GlassesConfig config, SocBackends backends, LogSink log,
                                   std::unique_ptr<ITinyModel> tiny,
                                   std::unique_ptr<ISceneModel> scene)
    : config_(config),
      log_(std::move(log)),
      display_(log_),
      speaker_(log_),
      power_(config_.power),
      camera_(config_.camera),
      ipc_(config_.ipc),
      tiny_model_(config_.seed, config_.tiny_model),
      scene_model_(config_.scene_model_ms),
      local_llm_(config_.local_llm_ms) {
    custom_tiny_ = std::move(tiny);
    ITinyModel& model = custom_tiny_ ? *custom_tiny_ : static_cast<ITinyModel&>(tiny_model_);
    mcu_ = std::make_unique<McuNode>(model, ipc_, display_, power_, log_);
    custom_scene_ = std::move(scene);
    ISceneModel& scene_model =
        custom_scene_ ? *custom_scene_ : static_cast<ISceneModel&>(scene_model_);
    if (!backends.phone_speed) {
        backends.phone_speed = [this] { return imu_ ? imu_->gps_speed(now_) : -1.0f; };
    }
    soc_ = std::make_unique<SocNode>(config_.soc, camera_, ipc_, scene_model, local_llm_, speaker_,
                                     power_, std::move(backends), log_);
    McuNode* mcu = mcu_.get();
    SocNode* soc = soc_.get();
    camera_.set_mcu_sink([mcu](const FramePtr& frame) { mcu->on_frame(frame); });
    camera_.set_gyro_probe([this] { return imu_ ? imu_->gyro_rate() : 0.0f; });
    camera_.set_soc_sink([soc](const FramePtr& frame) { soc->on_frame(frame); });
    power_.set(Rail::camera, config_.power.camera_low_mw, 0);
}

void GlassesSimulator::set_imu(ImuScript script) {
    mcu_->set_imu_rate(script.rate_hz);
    imu_ = std::make_unique<ImuSimulator>(std::move(script), config_.seed);
}

const MotionState& GlassesSimulator::mcu_motion() const { return mcu_->motion(); }

void GlassesSimulator::set_scene(Label label, const std::string& detail) {
    camera_.set_scene({label, detail});
    if (log_) {
        log_(now_, "场景", std::string(label_name(label)) + (detail.empty() ? "" : " " + detail));
    }
}

void GlassesSimulator::wake_word() {
    if (log_) {
        log_(now_, "麦克风", "（唤醒词）");
    }
    mcu_->on_sensor(SensorKind::wake_word, now_);
}

void GlassesSimulator::say(const std::string& text) {
    if (log_) {
        log_(now_, "麦克风", "（唤醒词）" + text);
    }
    // The audio front end buffers the words while the SoC wakes up.
    soc_->set_utterance(text);
    mcu_->on_sensor(SensorKind::wake_word, now_);
}

void GlassesSimulator::tap() {
    if (log_) {
        log_(now_, "触控", "轻触");
    }
    mcu_->on_sensor(SensorKind::touch, now_);
}

void GlassesSimulator::fall() {
    if (log_) {
        log_(now_, "IMU", "跌倒");
    }
    mcu_->on_sensor(SensorKind::fall, now_);
}

bool GlassesSimulator::apply(const ScenarioStep& step, std::string& error) {
    if (step.command == "scene") {
        std::istringstream args(step.args);
        std::string name;
        args >> name;
        std::string detail;
        std::getline(args, detail);
        const std::size_t begin = detail.find_first_not_of(' ');
        detail = begin == std::string::npos ? std::string() : detail.substr(begin);
        Label label;
        if (!parse_label(name, label)) {
            error = "unknown label " + name;
            return false;
        }
        set_scene(label, detail);
    } else if (step.command == "wake") {
        wake_word();
    } else if (step.command == "say") {
        say(step.args);
    } else if (step.command == "tap") {
        tap();
    } else if (step.command == "fall") {
        fall();
    } else if (step.command == "wear" || step.command == "sound" || step.command == "ambient" ||
               step.command == "head") {
        if (!imu_) set_imu(ImuScript{});
        std::istringstream args(step.args);
        std::string a, b;
        float c = -1, d = -1;
        args >> a >> b >> c >> d;
        if (step.command == "wear") {
            if (a != "on" && a != "off") {
                error = "wear takes on|off";
                return false;
            }
            imu_->set_worn(a == "on", now_);
        } else if (step.command == "sound") {
            SoundSpec sound;
            sound.t = now_;
            if (!parse_sound_type(a, sound.type) || (!b.empty() && !parse_sound_dir(b, sound.dir))) {
                error = "sound takes speech|horn|siren|bike_bell|dog_bark|alarm [front|left|right|back|left_back|right_back] [dB]";
                return false;
            }
            if (c > 0) sound.level = static_cast<std::uint8_t>(c);
            imu_->add_sound(sound);
        } else if (step.command == "ambient") {
            Ambient ambient = Ambient::unknown;
            if (!parse_ambient(a, ambient)) {
                error = "ambient takes quiet_indoor|street|restaurant|vehicle_cabin|nature";
                return false;
            }
            imu_->set_ambient(ambient, now_);
        } else {
            HeadAction h;
            h.from = now_;
            if (a == "turn") {
                h.kind = b == "right" ? HeadAction::Kind::turn_right : HeadAction::Kind::turn_left;
                h.until = now_ + 600;
            } else if (a == "dwell") {
                h.kind = HeadAction::Kind::dwell;
                h.pitch_deg = std::strtof(b.empty() ? "25" : b.c_str(), nullptr);
                h.until = now_ + static_cast<SimTime>((c > 0 ? c : 3.0f) * 1000);
            } else {
                error = "head takes turn left|right, or dwell <pitch degrees> <seconds>";
                return false;
            }
            imu_->add_head(h);
        }
    } else if (step.command == "motion" || step.command == "imu_fall") {
        if (!imu_) set_imu(ImuScript{});
        if (step.command == "imu_fall") {
            imu_->add_fall(now_);
        } else {
            std::istringstream args(step.args);
            std::string mode;
            float speed = -1;
            args >> mode >> speed;
            Activity activity = Activity::still;
            if (!parse_activity(mode, activity)) {
                error = "motion takes still|walk|run|ride|vehicle [km/h]";
                return false;
            }
            imu_->set_mode(activity, speed, now_);
            if (log_) log_(now_, "IMU", "仿真运动：" + std::string(activity_zh(activity)));
        }
    } else if (step.command != "end") {
        error = "unknown command " + step.command;
        return false;
    }
    return true;
}

void GlassesSimulator::play(const Scenario& scenario) {
    scenario_ = scenario;
    for (ScenarioStep& step : scenario_.steps) {
        step.t += now_;  // Scenario time starts now.
    }
    next_step_ = 0;
}

void GlassesSimulator::step(SimTime t) {
    now_ = t;
    while (next_step_ < scenario_.steps.size() && scenario_.steps[next_step_].t <= now_) {
        std::string error;
        if (!apply(scenario_.steps[next_step_], error) && log_) {
            log_(now_, "场景", error);
        }
        ++next_step_;
    }
    camera_.tick(now_);
    if (imu_) {
        // Proximity, audio and IMU front ends of the MCU.
        const bool worn = imu_->worn(now_);
        mcu_->on_wear(worn);
        camera_.set_powered(worn);
        mcu_->set_ambient(imu_->ambient(now_));
        sound_buf_.clear();
        imu_->sounds_until(now_, sound_buf_);
        for (const SoundSpec& s : sound_buf_) {
            mcu_->on_sound(s.type, s.dir, s.level);
            last_sound_ = s;
        }
        imu_buf_.clear();
        imu_->samples_until(now_, imu_buf_);
        for (const ImuSample& s : imu_buf_) {
            mcu_->on_imu(s);
            imu_history_.push_back(s);
        }
        while (!imu_history_.empty() && now_ - imu_history_.front().t > kImuHistoryMs) {
            imu_history_.pop_front();
        }
    }
    mcu_->tick(now_);
    soc_->tick(now_);
    const int camera_state = !camera_.powered() ? 0 : camera_.soc_stream() ? 2 : 1;
    if (camera_state != camera_state_) {
        camera_state_ = camera_state;
        power_.set(Rail::camera,
                   camera_state == 0   ? 0.0
                   : camera_state == 2 ? config_.power.camera_full_mw
                                       : config_.power.camera_low_mw,
                   now_);
    }
    power_.advance(now_);
}

void GlassesSimulator::run_until(SimTime t) {
    while (now_ < t) {
        if (config_.lockstep && soc_->waiting_on_host()) {
            soc_->poll_host();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        step(now_ + 1);
    }
}

std::string GlassesSimulator::status() const {
    char line[256];
    std::snprintf(line, sizeof(line),
                  "t=%llu ms  SoC=%s  Agent=%s  相机帧=%u（给 SoC %u）  MCU 推理=%u 触发=%u  核间帧=%u",
                  static_cast<unsigned long long>(now_), soc_power_name(soc_->power()),
                  to_string(soc_->agent_state()), camera_.frames(), camera_.soc_frames(),
                  mcu_->stats().inferences, mcu_->stats().triggers, ipc_.frames());
    return line;
}

SimSnapshot GlassesSimulator::snapshot() const {
    SimSnapshot s;
    s.t = now_;
    s.soc = soc_->power();
    s.agent = soc_->agent_state();
    s.scene = camera_.scene();
    s.fps = camera_.config().fps;
    s.mcu_fps = camera_.config().mcu_fps;
    s.soc_fps = camera_.config().soc_fps;
    s.frames = camera_.frames();
    s.mcu_frames = camera_.mcu_frames();
    s.soc_frames = camera_.soc_frames();
    const McuStats& m = mcu_->stats();
    const SocStats& soc = soc_->stats();
    s.inferences = m.inferences;
    s.triggers = m.triggers;
    s.haptics = mcu_->haptics();
    s.boots = soc.boots;
    s.resumes = soc.resumes;
    s.scenes = soc.scenes;
    const double elapsed = static_cast<double>(now_ > 0 ? now_ : 1);
    s.mcu_cpu_pct = 100.0 * static_cast<double>(m.busy_ms) / elapsed;
    s.awake_pct = 100.0 * static_cast<double>(soc.awake_ms) / elapsed;
    s.avg_mw = power_.average_mw(now_);
    s.battery_h = power_.battery_hours(now_);
    for (int i = 0; i < 4; ++i) {
        s.tiers[static_cast<std::size_t>(i)] = soc_->inference().count(static_cast<Escalation>(i));
    }
    for (std::size_t i = 0; i < kRailCount; ++i) {
        s.rails_mwh[i] = power_.energy_mwh(static_cast<Rail>(i));
    }
    if (imu_) {
        s.imu = true;
        s.imu_rate_hz = imu_->rate_hz();
        s.motion = mcu_->motion();
        s.motion_features = mcu_->motion_features();
        s.gps_kmh = imu_->gps_speed(now_);
        s.imu_recent.assign(imu_history_.begin(), imu_history_.end());
        s.worn = mcu_->worn();
        s.ambient = mcu_->ambient();
        s.head = mcu_->head();
        s.last_sound = last_sound_;
        s.blurred = mcu_->stats().blurred;
        s.gazes = mcu_->stats().gazes;
    }
    s.soc_npu_ms = soc_->inference().npu_ms();
    s.soc_cpu_ms = soc_->inference().cpu_ms();
    return s;
}

std::string GlassesSimulator::report() const {
    const McuStats& m = mcu_->stats();
    const SocStats& s = soc_->stats();
    const TieredInferenceEngine& tiers = soc_->inference();
    char text[1024];
    std::snprintf(
        text, sizeof(text),
        "运行 %.1f s\n"
        "  MCU：收到 %u 帧，丢弃 %u，小模型推理 %u 次（CPU 占用 %.1f%%），触发 SoC %u 次，振动 %u 次\n"
        "  SoC：冷启动 %u 次，恢复 %u 次，清醒 %.1f s（%.0f%%），处理触发 %u 个，中模型分析 %u 次\n"
        "  Agent：SoC 中模型 %u，手机 %u，云端 %u，离线 %u（SoC 模型 NPU %.1f s，CPU %.2f s）\n"
        "  核间：%u 帧 / %u 字节，CRC 错误 %u，丢弃 %u\n"
        "  功耗：%s",
        static_cast<double>(now_) / 1000.0, m.frames_in, m.frames_dropped, m.inferences,
        now_ > 0 ? 100.0 * static_cast<double>(m.busy_ms) / static_cast<double>(now_) : 0.0,
        m.triggers, mcu_->haptics(), s.boots, s.resumes, static_cast<double>(s.awake_ms) / 1000.0,
        now_ > 0 ? 100.0 * static_cast<double>(s.awake_ms) / static_cast<double>(now_) : 0.0,
        s.triggers, s.scenes, tiers.count(Escalation::local), tiers.count(Escalation::phone),
        tiers.count(Escalation::cloud), tiers.count(Escalation::automatic),
        static_cast<double>(tiers.npu_ms()) / 1000.0, static_cast<double>(tiers.cpu_ms()) / 1000.0,
        ipc_.frames(),
        ipc_.bytes(), ipc_.crc_errors(), ipc_.dropped(), power_.report(now_).c_str());
    return text;
}

}  // namespace agent::glasses
