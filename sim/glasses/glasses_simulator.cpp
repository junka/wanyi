#include "glasses_simulator.hpp"
#include "hud_map.hpp"

#include "mini_json.hpp"

#include <algorithm>

#include <chrono>
#include <cstdio>
#include <cstdlib>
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
                                   std::shared_ptr<ITinyModel> tiny,
                                   std::shared_ptr<ISceneModel> scene)
    : config_(config),
      log_(std::move(log)),
      display_(log_),
      speaker_(std::make_unique<Speaker>(log_)),
      haptics_(std::make_unique<HapticMotor>(log_)),
      power_(config_.power),
      camera_(make_camera(config_.camera)),
      ipc_port_(make_ipc_link(config_.ipc)),
      ipc_name_(config_.ipc.transport == IpcTransport::shared_memory ? "共享内存" : "UART"),
      tiny_model_(config_.seed, config_.tiny_model),
      scene_model_(config_.scene_model_ms),
      local_llm_(config_.local_llm_ms),
      raster_(make_rasterizer()),
      panel_(make_panel(config_.panel)) {
    custom_tiny_ = std::move(tiny);
    ITinyModel& model = custom_tiny_ ? *custom_tiny_ : static_cast<ITinyModel&>(tiny_model_);
    mcu_ = std::make_unique<McuNode>(model, ipc_port_, display_, haptics_, power_, log_);
    custom_scene_ = std::move(scene);
    ISceneModel& scene_model =
        custom_scene_ ? *custom_scene_ : static_cast<ISceneModel&>(scene_model_);
    if (!backends.phone_speed) {
        backends.phone_speed = [this] {
            const ImuSimulator* imu = this->imu();
            return imu != nullptr ? imu->gps_speed(now_) : -1.0f;
        };
    }
    soc_ = std::make_unique<SocNode>(config_.soc, camera_, ipc_port_, scene_model, local_llm_, speaker_,
                                     power_, std::move(backends), log_);
    McuNode* mcu = mcu_.get();
    SocNode* soc = soc_.get();
    camera_.set_mcu_sink([mcu](const FramePtr& frame) { mcu->on_frame(frame); });
    camera_.set_gyro_probe([this] {
        const ImuSimulator* imu = this->imu();
        return imu != nullptr ? imu->gyro_rate() : 0.0f;
    });
    camera_.set_soc_sink([soc](const FramePtr& frame) { soc->on_frame(frame); });
    power_.set(rail::kCamera, config_.power.camera_low_mw, 0);
    // The color display: SoC cards land on the MCU's panel; navigation runs on the MCU.
    soc_->set_display(&display_);
    SocNode::NavHooks nav;
    nav.start = [mcu](const NavRoute& route) { mcu->start_nav(route); };
    nav.stop = [mcu] { mcu->stop_nav(); };
    nav.active = [mcu] { return mcu->navigating(); };
    soc_->set_nav_hooks(std::move(nav));
    SocNode::WorkoutHooks run;
    run.command = [this](const std::string& c) { return workout_remote_ ? workout_remote_(c) : phone_workout(c); };
    run.backdrop = [mcu](link::RunBackdrop b) { mcu->set_run_backdrop(b); };
    run.active = [mcu] { return mcu->working_out(); };
    soc_->set_workout_hooks(std::move(run));
    SocNode::CaptionHooks captions;
    captions.show = [mcu](const std::string& text, bool translation, const CaptionAnchor& anchor) {
        mcu->show_caption(text, translation ? McuNode::CaptionKind::translation : McuNode::CaptionKind::answer, anchor);
    };
    captions.capture = [mcu](float x, float y) { return mcu->capture_anchor(x, y); };
    soc_->set_caption_hooks(std::move(captions));
    // The wearer's route pick fans out to the phone's in-process maps session
    // (when one is on) and to any remote sender (a linked phone). One handler
    // owns the MCU callback so both can be live at once.
    mcu_->set_route_choice([this](const link::NavChooseMsg& pick) { on_route_choice(pick); });
    // The micro-display: fonts for the MCU's renderer, and the panel's power-on.
    std::string font_error;
    if (!raster_->load_fonts(config_.font, font_error) && log_) log_(0, "显示屏", font_error);
    panel_->init(0);
    power_.set(rail::kDisplay, panel_->power_mw(), 0);
    // The speaker bills an amplifier burst on the "amp" rail, created on
    // the first thing said (so an untouched run does not show it).
    if (auto* spk = dynamic_cast<Speaker*>(speaker_.get())) {
        spk->account_power(&power_, config_.power.amp_mw);
    }
    // The SoC's BlueZ side of ANCS, and an iPhone in range that connects.
    auto gatt = std::make_unique<link::AncsGattPhone>(phone_ancs_);
    phone_ = std::move(gatt);
    ancs_ = std::make_unique<link::AncsSession>(phone_->ble(), soc_->notify().listener());
    soc_->set_notify_worn([mcu] { return mcu->worn(); });
    // The head, for head-controlled apps (a game aims by turning the head): the
    // MCU's integrated yaw plus its steadiness, as one HeadInput.
    soc_->set_head_input([mcu] {
        HeadInput h;
        const HeadPose p = mcu->head_pose();
        const HeadState s = mcu->head();
        h.yaw_deg = p.yaw_deg;
        h.pitch_deg = p.pitch_deg;
        h.rate = s.rate;
        h.still_ms = s.still_ms;
        return h;
    });
    ancs_->start(0);
    phone_->connect();
}

void GlassesSimulator::set_phone_link(std::unique_ptr<link::IPhoneLink> phone) {
    if (!phone) return;
    // The session drives the new backend; restart the connection so it
    // re-advertises and picks up whatever the phone already has.
    phone_ = std::move(phone);
    ancs_ = std::make_unique<link::AncsSession>(phone_->ble(), soc_->notify().listener());
    ancs_->start(static_cast<std::uint32_t>(now_));
    phone_->connect();
}

void GlassesSimulator::set_camera(std::unique_ptr<ICamera> camera) {
    if (!camera) return;
    // Carry the scenario's current annotation over to the replacement.
    const SceneTruth truth = camera_.scene();
    camera_ = CameraPort(std::move(camera));
    camera_.set_scene(truth);
    // Rewire what the old camera held: both receivers and the gyro probe.
    McuNode* mcu = mcu_.get();
    SocNode* soc = soc_.get();
    camera_.set_mcu_sink([mcu](const FramePtr& frame) { mcu->on_frame(frame); });
    camera_.set_soc_sink([soc](const FramePtr& frame) { soc->on_frame(frame); });
    camera_.set_gyro_probe([this] {
        const ImuSimulator* imu = this->imu();
        return imu != nullptr ? imu->gyro_rate() : 0.0f;
    });
}

void GlassesSimulator::set_speaker(std::unique_ptr<ISpeaker> speaker) {
    if (speaker) speaker_ = SpeakerPort(std::move(speaker));
}

void GlassesSimulator::set_panel(std::unique_ptr<IPanel> panel) {
    if (!panel) return;
    panel_ = std::move(panel);
    frame_ = Framebuffer(panel_->spec().width, panel_->spec().height);
    // Power-on at the current time so the display rail starts from its draw.
    panel_->init(now_);
    power_.set(rail::kDisplay, panel_->power_mw(), now_);
    drawn_version_ = ~0u;  // redraw into the new frame memory
}

// Swap the renderer (a port's IRasterizer, hud_raster.hpp). The new one is
// loaded with the configured font, as the constructor does for the host's.
void GlassesSimulator::set_rasterizer(std::unique_ptr<IRasterizer> rasterizer) {
    if (!rasterizer) return;
    raster_ = std::move(rasterizer);
    std::string font_error;
    if (!raster_->load_fonts(config_.font, font_error) && log_) log_(0, "显示屏", font_error);
    drawn_version_ = ~0u;  // redraw with the new renderer
}

void GlassesSimulator::set_ipc_link(std::unique_ptr<IIpcLink> link) {
    if (link) ipc_port_ = IpcLinkPort(std::move(link));
}

void GlassesSimulator::set_imu(ImuScript script) {
    mcu_->set_imu_rate(script.rate_hz);
    auto source = std::make_unique<ImuSimulator>(std::move(script), config_.seed);
    // The MCU's classifier verdict becomes the bus reading; the node owns the
    // classifier, so this is read back through the node each second.
    McuNode* mcu = mcu_.get();
    source->set_verdict([mcu] { return mcu->motion(); });
    mcu_->sensors().add(std::move(source));
}

void GlassesSimulator::set_app_network(std::shared_ptr<const AppNetwork> network) {
    app_network_ = std::move(network);
    soc_->set_app_network(app_network_.get());
}

void GlassesSimulator::set_navigation(NavigationReplay replay) {
    // The routes stay available for an app to start navigation with
    // ("导航到外婆家"); fixes and guides are applied by time. nav_replay_ is a
    // member, so the pointer the SoC holds stays valid for the whole run.
    nav_replay_ = std::move(replay);
    next_nav_event_ = 0;
    soc_->set_phone_routes(&nav_replay_.routes());
    if (log_) {
        log_(now_, "导航", "会话导航：" + std::to_string(nav_replay_.events().size()) + " 条事件，" +
                               std::to_string(nav_replay_.routes().size()) + " 条路线");
    }
}

ImuSimulator* GlassesSimulator::imu() const {
    auto* source = mcu_->sensors().find("imu");
    auto* imu = dynamic_cast<ImuSimulator*>(source);  // the id belongs to the IMU
    return imu;
}

void GlassesSimulator::ensure_imu() {
    if (imu() == nullptr) set_imu(ImuScript{});
}

SensorSource* GlassesSimulator::add_sensor(std::unique_ptr<SensorSource> source) {
    if (!source) return nullptr;
    SensorBus& bus = source->domain() == SensorDomain::soc ? soc_->sensors() : mcu_->sensors();
    return bus.add(std::move(source));
}

SensorSource* GlassesSimulator::add_sensor(const SensorSpec& spec, std::string& error) {
    std::unique_ptr<SensorSource> source = make_sensor(spec, error);
    if (!source) return nullptr;
    return add_sensor(std::move(source));
}

bool GlassesSimulator::remove_sensor(const std::string& id) {
    return mcu_->sensors().remove(id) || soc_->sensors().remove(id);
}

SensorSource* GlassesSimulator::find_sensor(const std::string& id) const {
    SensorSource* source = mcu_->sensors().find(id);
    return source != nullptr ? source : soc_->sensors().find(id);
}

const SensorReading* GlassesSimulator::latest_sensor(const std::string& id) const {
    if (const SensorReading* r = mcu_->sensors().latest(id)) return r;
    return soc_->sensors().latest(id);
}

std::vector<SensorReading> GlassesSimulator::sensors() const {
    std::vector<SensorReading> out = mcu_->sensors().snapshot();
    const std::vector<SensorReading> soc = soc_->sensors().snapshot();
    out.insert(out.end(), soc.begin(), soc.end());
    return out;
}

bool GlassesSimulator::apply_sensor_command(const ScenarioStep& step, std::string& error) {
    // The line is "<sensor id> <verb> <args>": the id names the step command.
    std::istringstream line(step.args);
    std::string verb;
    line >> verb;
    std::string rest;
    std::getline(line, rest);
    const std::size_t begin = rest.find_first_not_of(' ');
    rest = begin == std::string::npos ? std::string() : rest.substr(begin);
    SensorSource* source = find_sensor(step.command);
    if (source == nullptr) return false;
    if (!source->command(now_, verb, rest, error)) {
        if (error.empty()) error = "传感器 " + step.command + " 不接受命令 " + verb;
    }
    return true;
}

const MotionState& GlassesSimulator::mcu_motion() const { return mcu_->motion(); }

void GlassesSimulator::set_scene(Label label, const std::string& detail) {
    camera_.set_scene({label, detail});
    if (log_) {
        log_(now_, "场景", std::string(label_name(label)) + (detail.empty() ? "" : " " + detail));
    }
}

void GlassesSimulator::wake_word() {
    last_ui_ = now_;
    if (log_) {
        log_(now_, "麦克风", "（唤醒词）");
    }
    mcu_->on_sensor(SensorKind::wake_word, now_);
}

void GlassesSimulator::say(const std::string& text) {
    last_ui_ = now_;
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
    seen_notices_ = soc_->notify().shown();  // a look clears the unread badge
    last_ui_ = now_;
    mcu_->on_sensor(SensorKind::touch, now_);
}

void GlassesSimulator::swipe(bool forward) {
    last_ui_ = now_;
    if (log_) log_(now_, "触控", forward ? "前滑" : "后滑");
    SensorEvent e;
    e.kind = SensorKind::touch;
    e.t = now_;
    e.code = forward ? 1 : 2;
    mcu_->on_sensor_event(e);
}

// The phone's maps session (a real PhoneMapsTool over the mock provider) runs
// on the simulator's clock: it advances its GPS stand-in and pushes whatever is
// due as the link's own frames, which remote_nav_message() decodes and hands to
// the MCU. This is the product path (phone_maps on the phone), not a built-in
// route: plan, alternatives, the pick, adaptive-cadence fixes, re-planning and
// arrival all come from the session.
void GlassesSimulator::phone_maps_tick() {
    if (phone_maps_ == nullptr) return;
    const ImuSimulator* imu = this->imu();
    const float kmh = imu != nullptr ? imu->gps_speed(now_) : -1.0f;
    phone_maps_->tick(now_, kmh);
}

// The one navigation-frame entry point: decodes the frame (link::decode_nav_frame)
// and applies it to the MCU. Both a linked phone's frames (the app dispatch) and
// the simulated phone's frames (the phone_maps session's sink, below) come
// through here, so the two paths cannot drift.
void GlassesSimulator::remote_nav_message(const std::string& frame) {
    link::NavRoutesMsg routes;
    link::NavRouteMsg route;
    link::NavFixMsg fix;
    link::NavGuideMsg guide;
    std::string type, error;
    if (!link::decode_nav_frame(frame, type, routes, route, fix, guide, error)) return;
    if (type == "nav_routes") {
        if (log_) log_(now_, "手机→眼镜", "到 " + routes.dest + " 有 " + std::to_string(routes.options.size()) +
                                               " 条路线");
        mcu_->nav_routes(routes);
    } else if (type == "nav_route") {
        mcu_->start_nav(route_from_msg(route));
        if (log_) log_(now_, "导航", "开始导航到 " + route.dest + "（手机选定）");
    } else if (type == "nav_fix") {
        mcu_->nav_fix(MapPoint{fix.at.x, fix.at.y});
    } else if (type == "nav_guide") {
        mcu_->nav_guide(guide);
    }
}

// The wearer's route pick (or cancel) fans out: to the phone's in-process
// session (which starts the chosen route and begins pushing fixes) and to any
// remote sender (a linked phone gets a nav_choose frame). Both may be set; the
// MCU reports a pick through this single handler.
void GlassesSimulator::on_route_choice(const link::NavChooseMsg& pick) {
    if (log_) {
        log_(now_, "眼镜→手机", "选择路线 " + std::to_string(pick.index + 1) + (pick.go ? "" : "（取消）") +
                                     " → " + pick.dest);
    }
    if (phone_maps_ != nullptr) phone_maps_->choose(pick);
    if (nav_choose_remote_) nav_choose_remote_(pick);  // a linked phone, over the link
}

void GlassesSimulator::enable_phone_maps(PhoneMapSession::Config config) {
    if (phone_maps_ != nullptr) return;
    phone_maps_ = std::make_unique<PhoneMapSession>(
        config, [this](const std::string& frame) { remote_nav_message(frame); });
    // The SoC delegates "导航到 X" to this session; the MCU's pick goes back.
    SocNode::NavHooks nav = soc_->nav_hooks();
    nav.maps_route = [this](const std::string& dest, const std::string& mode) {
        return phone_maps_ != nullptr ? phone_maps_->route(dest, mode) : std::string();
    };
    nav.maps_stop = [this] {
        if (phone_maps_ != nullptr) phone_maps_->stop();
    };
    soc_->set_nav_hooks(std::move(nav));
    if (log_) log_(now_, "手机", "仿真手机地图已启动（真实 phone_maps 会话 + mock 地图）");
}

// A session's navigation (navigation_replay.hpp): a route once, then fixes
// and guides, the same path a connected phone's frames take.
void GlassesSimulator::replay_navigation() {
    const std::vector<NavEvent>& events = nav_replay_.events();
    // A recorded navigation and the live phone maps session are two phones: the
    // session drives the route itself, so the replay yields it the fixes and
    // guides (a bundle route is still offered to apps, for the fallback path).
    const bool live = phone_maps_ != nullptr;
    while (next_nav_event_ < events.size() && events[next_nav_event_].t <= now_) {
        const NavEvent& e = events[next_nav_event_++];
        switch (e.kind) {
            case NavEvent::Kind::route:
                // The route is offered to apps (phone_route); it only starts
                // guidance at this time when the session means it to, marked
                // by a "start":true field. Without one the user's own command
                // ("导航到外婆家") starts navigation with this route.
                if (e.start && !live) {
                    mcu_->start_nav(route_from_msg(e.route));
                    if (log_) log_(now_, "导航", "开始导航到 " + e.route.dest);
                }
                break;
            case NavEvent::Kind::fix:
                if (!live) mcu_->nav_fix(MapPoint{e.fix.at.x, e.fix.at.y});
                break;
            case NavEvent::Kind::guide:
                if (!live) mcu_->nav_guide(e.guide);
                break;
        }
    }
}

bool GlassesSimulator::phone_workout(const std::string& command) {
    if (command == "start") {
        if (run_on_) return true;
        run_on_ = true;
        run_paused_ = false;
        run_m_ = 0;
        run_moving_ms_ = 0;
        run_at_ = now_;
        run_trail_.clear();
        if (hr_ <= 0) hr_ = 72;
        if (log_) log_(now_, "手机", "开始跑步记录（GPS 距离配速，心率带心率）");
        send_workout(link::WorkoutState::start);
    } else if (command == "pause" || command == "resume") {
        if (!run_on_) return false;
        run_paused_ = command == "pause";
        send_workout(run_paused_ ? link::WorkoutState::pause : link::WorkoutState::run);
    } else if (command == "end") {
        if (!run_on_) return false;
        run_on_ = false;
        send_workout(link::WorkoutState::end);
        if (log_) log_(now_, "手机", "跑步记录已保存");
    } else {
        return false;
    }
    return true;
}

void GlassesSimulator::send_workout(link::WorkoutState state) {
    link::WorkoutMsg m;
    m.state = state;
    m.seconds = static_cast<int>(run_moving_ms_ / 1000);
    m.meters = run_m_;
    // Current pace over the last 30 s of moving; average over the whole run.
    if (run_trail_.size() >= 2) {
        const double dm = run_trail_.back().second - run_trail_.front().second;
        const double ds = static_cast<double>(run_trail_.back().first - run_trail_.front().first) / 1000.0;
        if (dm > 1 && ds > 1) m.pace_s = static_cast<int>(std::lround(ds / dm * 1000.0));
    }
    if (run_m_ > 10) m.avg_pace_s = static_cast<int>(std::lround(static_cast<double>(run_moving_ms_) / run_m_));
    m.hr = static_cast<int>(std::lround(hr_fixed_ > 0 ? hr_fixed_ : hr_));
    m.hr_age_s = hr_lost_at_ != 0 ? static_cast<int>((now_ - hr_lost_at_) / 1000) + 1 : 1;
    m.max_hr = 190;
    m.view = run_view_pref_;
    // Over the link as a workout frame (workout_link.hpp), passed on to the MCU.
    claude::json::Value v;
    std::string error;
    link::WorkoutMsg back;
    if (claude::json::parse(link::workout_frame(m), v, error) && link::read_workout(v, back)) mcu_->workout(back);
    next_workout_ = now_ + 5000;
}

void GlassesSimulator::phone_run() {
    if (!run_on_) return;
    const double dt = static_cast<double>(now_ - run_at_) / 1000.0;
    run_at_ = now_;
    const ImuSimulator* imu = this->imu();
    float kmh = imu != nullptr ? imu->gps_speed(now_) : -1.0f;
    if (kmh < 0) kmh = 10.0f;  // no script: a steady 6'00" runner
    if (!run_paused_) {
        run_moving_ms_ += static_cast<SimTime>(dt * 1000.0);
        run_m_ += kmh / 3.6 * dt;
        run_trail_.emplace_back(run_moving_ms_, run_m_);
        while (run_trail_.size() > 2 && run_moving_ms_ - run_trail_.front().first > 30000) run_trail_.pop_front();
    }
    // Heart rate follows the effort with a ~25 s lag: ~150 at 10 km/h.
    const double target = run_paused_ || kmh < 1 ? 85.0 : std::clamp(62.0 + (kmh - 3.0) * 13.0, 90.0, 195.0);
    // A lost strap: the phone keeps the last value, getting older.
    if (hr_lost_at_ == 0) hr_ += (target - hr_) * std::min(1.0, dt / 25.0);
    if (now_ >= next_workout_) send_workout(run_paused_ ? link::WorkoutState::pause : link::WorkoutState::run);
}

// The MCU renders the screen into a frame and sends what changed to the
// panel; the panel's draw follows the light it emits.
void GlassesSimulator::refresh_panel() {
    const std::uint32_t version = display_.screen().version();
    if (version == drawn_version_) return;
    drawn_version_ = version;
    // As the screen looks now: countdowns, meters and blinking resolved.
    const std::vector<Widget> widgets = display_.screen().compose(now_);
    // The 640x400 UI area, centered on the panel (a different-size part
    // still renders; the UI is laid out at kHudWidth x kHudHeight).
    const MicroLedSpec& spec = panel_->spec();
    if (frame_.width != spec.width || frame_.height != spec.height) {
        frame_ = Framebuffer(spec.width, spec.height);
    }
    raster_->render(widgets, frame_, (frame_.width - kHudWidth) / 2, (frame_.height - kHudHeight) / 2);
    panel_->present(frame_, now_);
    power_.set(rail::kDisplay, panel_->power_mw(), now_);
    if (panel_->stats().version != shot_version_) {
        shot_version_ = panel_->stats().version;
        auto shot = std::make_shared<Frame>();
        shot->t = now_;
        shot->width = panel_->pixels().width;
        shot->height = panel_->pixels().height;
        shot->rgb = panel_->pixels().rgb;
        panel_shot_ = std::move(shot);
    }
}

void GlassesSimulator::refresh_home() {
    constexpr SimTime kHomeTimeoutMs = 10000;
    const HudScreen& screen = display_.screen();
    if (screen.card(HudLayer::app) != nullptr || screen.card(HudLayer::caption) != nullptr ||
        screen.card(HudLayer::toast) != nullptr || screen.card(HudLayer::alert) != nullptr) {
        last_ui_ = now_;  // something is up: the watch face comes back after it
    }
    if (now_ - last_ui_ > kHomeTimeoutMs) {
        if (screen.card(HudLayer::home) != nullptr) {
            display_.clear_card(HudLayer::home);
            home_key_.clear();
        }
        return;
    }
    HomeInfo info;
    info.minute_of_day = soc_->notify().minute_of_day(now_);
    const double used = power_.total_mwh();
    info.battery_percent =
        std::max(0, static_cast<int>(100.0 - used / config_.power.battery_mwh * 100.0 + 0.5));
    info.phone = soc_->phone_up();
    info.ble = ancs_->state() == link::AncsSession::State::ready;
    const std::uint32_t shown = soc_->notify().shown();
    info.unread = shown > seen_notices_ ? shown - seen_notices_ : 0;
    if (imu() != nullptr) info.activity = activity_zh(mcu_->motion().activity);
    const std::string key = std::to_string(info.minute_of_day) + "|" + std::to_string(info.battery_percent) + "|" +
                            (info.phone ? "p" : "") + (info.ble ? "b" : "") + "|" + std::to_string(info.unread) +
                            "|" + info.activity;
    if (key == home_key_) return;
    home_key_ = key;
    display_.set_card(now_, HudLayer::home, home_card(info));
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
        // "... @0.7,0.35": where it is in the camera image.
        float ax = 0.5f, ay = 0.5f;
        bool at = false;
        const std::size_t pos = detail.rfind(" @");
        if (pos != std::string::npos && std::sscanf(detail.c_str() + pos + 2, "%f,%f", &ax, &ay) == 2) {
            detail = detail.substr(0, pos);
            at = true;
        } else if (detail.rfind("@", 0) == 0 && std::sscanf(detail.c_str() + 1, "%f,%f", &ax, &ay) == 2) {
            detail.clear();
            at = true;
        }
        set_scene(label, detail);
        if (at) camera_.set_scene_position(ax, ay);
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
        // The IMU's timeline (docs/sensors.md): the IMU is attached on first use.
        ensure_imu();
        ImuSimulator* imu = this->imu();
        std::istringstream args(step.args);
        std::string a, b;
        float c = -1, d = -1;
        args >> a >> b >> c >> d;
        if (step.command == "wear") {
            if (a != "on" && a != "off") {
                error = "wear takes on|off";
                return false;
            }
            imu->set_worn(a == "on", now_);
        } else if (step.command == "sound") {
            SoundSpec sound;
            sound.t = now_;
            if (!parse_sound_type(a, sound.type) || (!b.empty() && !parse_sound_dir(b, sound.dir))) {
                error = "sound takes speech|horn|siren|bike_bell|dog_bark|alarm [front|left|right|back|left_back|right_back] [dB]";
                return false;
            }
            if (c > 0) sound.level = static_cast<std::uint8_t>(c);
            imu->add_sound(sound);
        } else if (step.command == "ambient") {
            Ambient ambient = Ambient::unknown;
            if (!parse_ambient(a, ambient)) {
                error = "ambient takes quiet_indoor|street|restaurant|vehicle_cabin|nature";
                return false;
            }
            imu->set_ambient(ambient, now_);
        } else {
            HeadAction h;
            h.from = now_;
            if (a == "rotate") {
                // A sustained head rotation for mouse-drag steering: the rate
                // (rad/s, positive = left) the head holds until changed; 0 stops
                // it (the head is still, an app can aim).
                const float rate = std::strtof(b.empty() ? "0" : b.c_str(), nullptr);
                imu->set_head_rotation(rate);
                return true;
            }
            if (a == "turn") {
                h.kind = b == "right" ? HeadAction::Kind::turn_right : HeadAction::Kind::turn_left;
                h.until = now_ + 600;
            } else if (a == "dwell") {
                h.kind = HeadAction::Kind::dwell;
                h.pitch_deg = std::strtof(b.empty() ? "25" : b.c_str(), nullptr);
                h.until = now_ + static_cast<SimTime>((c > 0 ? c : 3.0f) * 1000);
            } else {
                error = "head takes turn left|right, dwell <pitch degrees> <seconds>, or rotate <rad/s>";
                return false;
            }
            imu->add_head(h);
        }
    } else if (step.command == "motion" || step.command == "imu_fall") {
        ensure_imu();
        ImuSimulator* imu = this->imu();
        if (step.command == "imu_fall") {
            imu->add_fall(now_);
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
            imu->set_mode(activity, speed, now_);
            if (log_) log_(now_, "IMU", "仿真运动：" + std::string(activity_zh(activity)));
        }
    } else if (step.command == "notify") {
        // notify <app id> <category> <title> | <text>
        std::istringstream args(step.args);
        link::AncsPhoneModel::Post post;
        std::string category;
        args >> post.app_id >> category;
        std::string rest;
        std::getline(args, rest);
        const std::size_t bar = rest.find('|');
        const auto trim = [](std::string v) {
            const std::size_t b = v.find_first_not_of(' '), e = v.find_last_not_of(' ');
            return b == std::string::npos ? std::string() : v.substr(b, e - b + 1);
        };
        post.title = trim(rest.substr(0, bar));
        post.message = bar == std::string::npos ? std::string() : trim(rest.substr(bar + 1));
        if (post.app_id.empty() || !link::parse_ancs_category(category.c_str(), post.category)) {
            error = "notify takes <app id> <other|social|schedule|email|news|...> <title> | <text>";
            return false;
        }
        phone_->post(post);
    } else if (step.command == "call") {
        // call <name> [seconds] [answered]
        std::istringstream args(step.args);
        CallEnd end;
        float seconds = 8;
        std::string answered;
        args >> end.caller >> seconds >> answered;
        if (end.caller.empty()) {
            error = "call takes <name> [seconds] [answered]";
            return false;
        }
        link::AncsPhoneModel::Post post;
        post.app_id = "com.apple.mobilephone";
        post.category = link::AncsCategory::incoming_call;
        post.flags = link::kAncsPositiveAction | link::kAncsNegativeAction;
        post.title = end.caller;
        post.message = "来电";
        end.uid = phone_->post(post);
        end.at = now_ + static_cast<SimTime>(seconds * 1000);
        end.answered = answered == "answered";
        call_ends_.push_back(end);
    } else if (step.command == "ui_demo") {
        // The component gallery on the app layer: ui_demo 1|2|off
        if (step.args == "off") {
            display_.clear_card(HudLayer::app);
        } else {
            display_.set_card(now_, HudLayer::app, gallery_card(std::atoi(step.args.c_str())));
        }
        last_ui_ = now_;
    } else if (step.command == "swipe") {
        if (step.args != "f" && step.args != "b") {
            error = "swipe takes f|b";
            return false;
        }
        swipe(step.args == "f");
    } else if (step.command == "phone_ble") {
        if (step.args == "off") {
            phone_->drop();
        } else if (step.args == "on") {
            phone_->connect();
        } else {
            error = "phone_ble takes off|on";
            return false;
        }
    } else if (step.command == "clock") {
        int h = 0, m = 0;
        if (std::sscanf(step.args.c_str(), "%d:%d", &h, &m) != 2 || h < 0 || h > 23 || m < 0 || m > 59) {
            error = "clock takes HH:MM";
            return false;
        }
        // Local time now = HH:MM: shift the base so minute_of_day(now) matches.
        const int now_min = static_cast<int>((now_ / 60000) % 1440);
        soc_->notify().set_local_time(((h * 60 + m - now_min) % 1440 + 1440) % 1440);
    } else if (step.command == "workout") {
        // workout start|pause|resume|end | view data|nav|map | hr <bpm>|auto|off|on
        std::istringstream args(step.args);
        std::string what, value;
        args >> what >> value;
        if (what == "view") {
            if (!link::parse_backdrop(value, run_view_pref_)) {
                error = "workout view takes data|nav|map";
                return false;
            }
            if (run_on_) send_workout(run_paused_ ? link::WorkoutState::pause : link::WorkoutState::run);
        } else if (what == "hr") {
            if (value == "off") hr_lost_at_ = now_;
            else if (value == "on") hr_lost_at_ = 0;
            else if (value == "auto") hr_fixed_ = 0;
            else hr_fixed_ = std::atoi(value.c_str());
        } else if (!phone_workout(what)) {
            error = "workout takes start|pause|resume|end, view data|nav|map, or hr <bpm>|auto|off|on";
            return false;
        }
    } else if (step.command != "end") {
        // Anything else is a sensor's own command ("temperature set 36.5",
        // "imu mode ride 18"): it goes to the sensor whose id names it.
        std::string sensor_error;
        if (!apply_sensor_command(step, sensor_error)) {
            error = "unknown command " + step.command;
            return false;
        }
        if (!sensor_error.empty()) {
            error = sensor_error;
            return false;
        }
    }
    return true;
}

bool GlassesSimulator::parse_scenario(const std::string& text, Scenario& scenario, std::string& error) const {
    // A sensor's id is a command the parser accepts: the simulator routes it
    // to the sensor at run time (apply_sensor_command).
    return agent::glasses::parse_scenario(
        text, scenario, error, [this](const std::string& command) { return find_sensor(command) != nullptr; });
}
bool GlassesSimulator::load_scenario(const std::string& path, Scenario& scenario, std::string& error) const {
    const auto filter = [this](const std::string& command) { return find_sensor(command) != nullptr; };
    return agent::glasses::load_scenario(path, scenario, error, filter);
}

void GlassesSimulator::play(const Scenario& scenario) {    scenario_ = scenario;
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
    // Calls that end: removed, and a missed-call notification if unanswered.
    for (std::size_t i = 0; i < call_ends_.size();) {
        if (call_ends_[i].at > now_) {
            ++i;
            continue;
        }
        const CallEnd end = call_ends_[i];
        call_ends_.erase(call_ends_.begin() + static_cast<std::ptrdiff_t>(i));
        phone_->remove(end.uid);
        if (!end.answered) {
            link::AncsPhoneModel::Post missed;
            missed.app_id = "com.apple.mobilephone";
            missed.category = link::AncsCategory::missed_call;
            missed.title = end.caller;
            missed.message = "未接来电";
            phone_->post(missed);
        }
    }
    // Bluetooth: the iPhone's GATT events and ANCS packets to the SoC; each
    // burst wakes a sleeping SoC briefly (host wake).
    if (phone_->has_pending()) {
        soc_->radio_wake();
        phone_->pump(*ancs_);
    }
    ancs_->tick(static_cast<std::uint32_t>(now_));
    if (ancs_->state() != ancs_state_) {
        ancs_state_ = ancs_->state();
        if (log_) log_(now_, "蓝牙", std::string("ANCS ") + link::AncsSession::state_name(ancs_state_));
    }
    display_.tick(now_);
    if (now_ >= next_home_) {
        next_home_ = now_ + 1000;
        refresh_home();
    }
    phone_maps_tick();
    replay_navigation();
    phone_run();
    refresh_panel();
    camera_.tick(now_);
    if (ImuSimulator* imu = this->imu()) {
        // Proximity, audio and IMU front ends of the MCU.
        const bool worn = imu->worn(now_);
        mcu_->on_wear(worn);
        camera_.set_powered(worn);
        mcu_->set_ambient(imu->ambient(now_));
        sound_buf_.clear();
        imu->sounds_until(now_, sound_buf_);
        for (const SoundSpec& s : sound_buf_) {
            mcu_->on_sound(s.type, s.dir, s.level);
            last_sound_ = s;
        }
        imu_buf_.clear();
        imu->samples_until(now_, imu_buf_);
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
        power_.set(rail::kCamera,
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
            // A host model or remote backend answers in wall time without
            // advancing virtual time; yield the CPU briefly instead of busy
            // looping a thousand times a second.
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
                  mcu_->stats().inferences, mcu_->stats().triggers, ipc_port_.frames());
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
    s.rails = power_.samples();
    if (const ImuSimulator* imu = this->imu()) {
        s.imu = true;
        s.imu_rate_hz = imu->rate_hz();
        s.motion = mcu_->motion();
        s.motion_features = mcu_->motion_features();
        s.gps_kmh = imu->gps_speed(now_);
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
    s.sensors = sensors();
    const NotifyCenter& n = soc_->notify();
    s.ancs = link::AncsSession::state_name(ancs_->state());
    s.notices = n.received();
    s.notices_shown = n.shown();
    s.bt_wakes = soc_->stats().bt_wakes;
    s.ringing = mcu_->ringing();
    if (!n.recent().empty()) s.last_notice = n.recent().back().line;
    s.panel = panel_shot_;
    s.panel_version = shot_version_;
    for (const HudCard* card : display_.screen().visible()) {
        s.hud_layers.push_back(card->name);
        s.hud.insert(s.hud.end(), card->widgets.begin(), card->widgets.end());
    }
    return s;
}

std::string GlassesSimulator::panel_report() const {
    const IPanel::Stats& st = panel_->stats();
    char line[320];
    std::snprintf(line, sizeof(line),
                  "  显示屏（%dx%d，MIPI DSI 命令模式）：刷新 %u 次，写窗口 %u 个（整屏 %u），"
                  "链路 %.1f KB / %.1f ms；当前 %s，平均亮度 %.1f%%\n",
                  panel_->spec().width, panel_->spec().height, st.presents, st.windows, st.full,
                  static_cast<double>(st.bytes) / 1024.0, st.link_ms, panel_->on() ? "点亮" : "关闭", panel_->apl() * 100.0);
    return line;
}

// "  通知：..." lines for the report; empty when no notification arrived.
std::string GlassesSimulator::notify_report() const {
    const NotifyCenter& n = soc_->notify();
    const SocStats& s = soc_->stats();
    if (n.received() == 0 && s.bt_wakes == 0) return {};
    // What the Bluetooth wakes cost: the SoC awake instead of suspended.
    const double extra_mw = config_.power.soc_active_mw - config_.power.soc_sleep_mw;
    const double wake_mwh = extra_mw * static_cast<double>(s.bt_awake_ms) / 3.6e6;
    char line[512];
    std::snprintf(line, sizeof(line),
                  "  通知（ANCS，%s，连接 %u 次）：收到 %u 条，显示 %u 条，来电提醒 %u 次；"
                  "蓝牙唤醒 SoC %u 次，共 %.1f s（多耗约 %.3f mWh，不开相机）\n",
                  link::AncsSession::state_name(ancs_->state()), ancs_->connections(), n.received(), n.shown(),
                  n.rings(), s.bt_wakes, static_cast<double>(s.bt_awake_ms) / 1000.0, wake_mwh);
    std::string out = line;
    // The apps that pushed the most.
    std::vector<std::size_t> order(n.filter().stat_count());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(),
              [&n](std::size_t a, std::size_t b) { return n.filter().stat(a).count > n.filter().stat(b).count; });
    std::string apps;
    for (std::size_t k = 0; k < order.size() && k < 5; ++k) {
        const link::NotifyAppStat& st = n.filter().stat(order[k]);
        char row[160];
        std::snprintf(row, sizeof(row), "%s%s %u（显示 %u，过滤 %u）", k == 0 ? "" : "，",
                      st.name.empty() ? st.app_id.c_str() : st.name.c_str(), st.count, st.shown, st.filtered);
        apps += row;
    }
    if (!apps.empty()) out += "    按 App：" + apps + "\n";
    return out;
}

std::string GlassesSimulator::notify_json() const {
    const NotifyCenter& n = soc_->notify();
    const SocStats& s = soc_->stats();
    const int minute = n.minute_of_day(now_);
    char head[400];
    std::snprintf(head, sizeof(head),
                  "{\"state\":\"%s\",\"in_range\":%s,\"connections\":%u,\"bt_wakes\":%u,\"bt_awake_ms\":%llu,"
                  "\"received\":%u,\"shown\":%u,\"rings\":%u,\"ringing\":%s,\"clock\":\"%02d:%02d\"",
                  link::AncsSession::state_name(ancs_->state()), phone_->in_range() ? "true" : "false",
                  ancs_->connections(), s.bt_wakes, static_cast<unsigned long long>(s.bt_awake_ms), n.received(),
                  n.shown(), n.rings(), mcu_->ringing() ? "true" : "false", minute / 60, minute % 60);
    std::string out = head;
    out += ",\"recent\":[";
    bool first = true;
    for (const NotifyCenter::Entry& e : n.recent()) {
        out += first ? "{" : ",{";
        first = false;
        out += "\"ago\":" + std::to_string(static_cast<long long>(now_) - static_cast<long long>(e.t));
        out += ",\"level\":\"" + std::string(link::notice_level_name(e.level)) + "\",\"zh\":";
        claude::json::append_string(out, link::notice_level_zh(e.level));
        out += ",\"app\":";
        claude::json::append_string(out, e.app);
        out += ",\"line\":";
        claude::json::append_string(out, e.line);
        out += ",\"reason\":";
        claude::json::append_string(out, e.reason);
        out += "}";
    }
    out += "],\"apps\":[";
    // Most notifications first.
    std::vector<std::size_t> order(n.filter().stat_count());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(),
              [&n](std::size_t a, std::size_t b) { return n.filter().stat(a).count > n.filter().stat(b).count; });
    first = true;
    for (std::size_t i : order) {
        const link::NotifyAppStat& st = n.filter().stat(i);
        out += first ? "{\"name\":" : ",{\"name\":";
        first = false;
        claude::json::append_string(out, st.name.empty() ? st.app_id.c_str() : st.name.c_str());
        out += ",\"id\":";
        claude::json::append_string(out, st.app_id.c_str());
        out += ",\"count\":" + std::to_string(st.count) + ",\"shown\":" + std::to_string(st.shown) +
               ",\"filtered\":" + std::to_string(st.filtered) + "}";
    }
    return out + "]}";
}

std::string GlassesSimulator::report() const {
    const McuStats& m = mcu_->stats();
    const SocStats& s = soc_->stats();
    const TieredInferenceEngine& tiers = soc_->inference();
    const TieredInferenceEngine::LocalHealth& local = tiers.local_health();
    char local_line[160];
    // Only when a local engine was configured: otherwise there is nothing to
    // degrade, and the line would be noise.
    local_line[0] = '\0';
    if (local.requests != 0) {
        std::snprintf(local_line, sizeof(local_line),
                      "  SoC 本地模型：请求 %u，失败 %u（其中 %u 次由模拟回答代替）\n",
                      local.requests, local.failed, local.fell_back);
    }
    char text[2048];
    std::snprintf(
        text, sizeof(text),
        "运行 %.1f s\n"
        "  MCU：收到 %u 帧，丢弃 %u，小模型推理 %u 次（CPU 占用 %.1f%%），触发 SoC %u 次，振动 %u 次\n"
        "  SoC：冷启动 %u 次，恢复 %u 次，清醒 %.1f s（%.0f%%），处理触发 %u 个，中模型分析 %u 次\n"
        "  Agent：SoC 中模型 %u，手机 %u，云端 %u，离线 %u（SoC 模型 NPU %.1f s，CPU %.2f s）\n"
        "%s"
        "%s"
        "  核间（%s）：%u 帧 / %u 字节，CRC 错误 %u，丢弃 %u\n"
        "%s"
        "%s"
        "  功耗：%s",
        static_cast<double>(now_) / 1000.0, m.frames_in, m.frames_dropped, m.inferences,
        now_ > 0 ? 100.0 * static_cast<double>(m.busy_ms) / static_cast<double>(now_) : 0.0,
        m.triggers, mcu_->haptics(), s.boots, s.resumes, static_cast<double>(s.awake_ms) / 1000.0,
        now_ > 0 ? 100.0 * static_cast<double>(s.awake_ms) / static_cast<double>(now_) : 0.0,
        s.triggers, s.scenes, tiers.count(Escalation::local), tiers.count(Escalation::phone),
        tiers.count(Escalation::cloud), tiers.count(Escalation::automatic),
        static_cast<double>(tiers.npu_ms()) / 1000.0, static_cast<double>(tiers.cpu_ms()) / 1000.0,
        local_line, sensor_line().c_str(),
        ipc_name_.c_str(), ipc_port_.frames(), ipc_port_.bytes(), ipc_port_.crc_errors(), ipc_port_.dropped(),
        notify_report().c_str(), panel_report().c_str(), power_.report(now_).c_str());
    return text;
}

// "  传感器：MCU 温度 31.0 °C；SoC soc_temperature 42.0 °C" (empty when none).
std::string GlassesSimulator::sensor_line() const {
    std::string out;
    for (const SensorReading& r : sensors()) {
        if (r.id == "imu") continue;
        const SensorDomain domain = soc_->sensors().find(r.id) != nullptr ? SensorDomain::soc : SensorDomain::mcu;
        out += (out.empty() ? "  传感器：" : "；") + std::string(sensor_domain_zh(domain)) + " " + r.name + " " +
               r.display();
    }
    return out.empty() ? out : out + "\n";
}

}  // namespace agent::glasses
