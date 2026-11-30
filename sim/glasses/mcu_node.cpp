#include "mcu_node.hpp"

#include "hud_map.hpp"

#include <cstdio>
#include <cstring>

namespace agent::glasses {

// Wake word and fall get an immediate answer on the MCU, before (or
// without) the SoC: the user sees the glasses react within milliseconds.
class McuNode::Rules final : public IRuleEngine {
public:
    bool evaluate(const AgentEvent& event, AgentDecision& decision) noexcept override {
        if (event.kind != EventKind::sensor) {
            return false;
        }
        decision = AgentDecision{};
        switch (event.sensor) {
            case SensorCode::wake_word:
                return decision.text.assign("聆听中…");
            case SensorCode::threshold:  // Fall detected by the IMU rule.
                decision.kind = DecisionKind::call_tool;
                return decision.tool_name.assign("alert") && decision.tool_args.assign("跌倒");
            case SensorCode::gesture:
            case SensorCode::none:
                return false;
        }
        return false;
    }
};

class McuNode::Tools final : public ISystemToolExecutor {
public:
    explicit Tools(McuNode& mcu) : mcu_(mcu) {}
    bool describe(ToolCatalog& catalog) noexcept override {
        catalog = ToolCatalog{};
        ToolDescriptor& tool = catalog.items[0];
        tool.name.assign("alert");
        tool.description.assign("Buzz and show an alert on the glasses.");
        tool.arg_hint.assign("What happened.");
        tool.user_only = true;
        catalog.count = 1;
        return true;
    }
    bool submit(const ToolRequest& request, RequestId& id) noexcept override {
        if (!request.name.equals("alert")) {
            return false;
        }
        for (int i = 0; i < 3; ++i) {
            mcu_.haptic();
        }
        result_.assign("⚠ 检测到");
        result_.append(request.args.c_str(), request.args.size());
        id = ++next_;
        pending_ = id;
        return true;
    }
    PollStatus poll(RequestId id, Text& result) noexcept override {
        if (id == 0 || id != pending_) {
            return PollStatus::failed;
        }
        pending_ = 0;
        result = result_;
        return PollStatus::ready;
    }

private:
    McuNode& mcu_;
    Text result_;
    RequestId next_ = 0;
    RequestId pending_ = 0;
};

class McuNode::Output final : public IAgentOutput {
public:
    explicit Output(McuNode& mcu) : mcu_(mcu) {}
    bool publish(const AgentResponse& response) noexcept override {
        mcu_.show(response.text.c_str());
        return true;
    }

private:
    McuNode& mcu_;
};

McuNode::McuNode(ITinyModel& model, IpcLink& ipc, Display& display, PowerMeter& power, LogSink log)
    : model_(model), ipc_(ipc), display_(display), power_(power), log_(std::move(log)) {
    rules_ = std::make_unique<Rules>();
    tools_ = std::make_unique<Tools>(*this);
    output_ = std::make_unique<Output>(*this);
    policy_.set("alert", ToolVerdict::allow);
    core_ = std::make_unique<AgentCore>(events_, store_, router_, store_, tokens_, nullptr, *rules_,
                                        *output_, nullptr, nullptr, tools_.get(), ContextBudget{},
                                        AgentTimeouts{1000, 0}, AgentLimits{}, &policy_);
    power_.set(Rail::mcu, power_.profile().mcu_idle_mw, 0);
}

McuNode::~McuNode() = default;

void McuNode::add_skill(McuSkill* skill) {
    if (skill != nullptr && skills_.size() < 16) {
        skills_.push_back(skill);
    }
}

void McuNode::on_frame(const FramePtr& frame) {
    ++stats_.frames_in;
    // Gyro metadata says the head was turning fast: the frame is blurred,
    // skip it rather than spend the NPU on it (the next one comes in 1 s).
    if (frame->gyro_rate > kBlurGyroRate) {
        ++stats_.blurred;
        return;
    }
    if (frames_.size() >= 2) {
        frames_.pop_front();
        ++stats_.frames_dropped;
    }
    frames_.push_back(frame);
}

void McuNode::on_sensor(SensorKind kind, SimTime now) {
    SensorEvent event;
    event.kind = kind;
    event.t = now;
    on_sensor_event(event);
}

void McuNode::on_sensor_event(const SensorEvent& event) {
    // A tap while a call rings only silences it here (the phone keeps ringing).
    if (event.kind == SensorKind::touch && ring_until_ != 0) {
        ring_until_ = 0;
        display_.set_card(now_, HudLayer::alert, [&] {
            HudCard c = call_card(ring_caller_, ring_via_, true);
            c.ttl_ms = 3000;
            return c;
        }());
        if (log_) log_(now_, "MCU", "轻触：来电提醒已静音");
        return;
    }
    if (sensors_.size() >= 8) {
        sensors_.pop_front();
    }
    sensors_.push_back(event);
}

void McuNode::on_wear(bool worn) {
    if (worn == worn_) return;
    worn_ = worn;
    frames_.clear();
    if (log_) {
        log_(now_, "MCU", worn ? "佩戴检测：戴上，打开相机" : "佩戴检测：摘下，关闭相机，暂停感知和跌倒检测");
    }
}

void McuNode::on_sound(SoundType type, SoundDir dir, std::uint8_t level) {
    if (!worn_ || type == SoundType::none) return;
    ++stats_.sounds;
    if (log_) {
        log_(now_, "MCU", std::string("声音：") + sound_dir_zh(dir) + sound_type_zh(type) + " " +
                             std::to_string(level) + " dB");
    }
    SensorEvent event;
    event.kind = SensorKind::sound;
    event.t = now_;
    event.code = static_cast<std::uint8_t>(type);
    event.dir = static_cast<std::uint8_t>(dir);
    on_sensor_event(event);
}

void McuNode::set_ambient(Ambient ambient) {
    if (ambient == ambient_) return;
    ambient_ = ambient;
    if (log_) log_(now_, "MCU", std::string("环境声：") + ambient_zh(ambient));
}

void McuNode::show(const char* text) {
    const std::string line = text;
    // Some lines have their own screen: listening and hazards.
    if (line.rfind("聆听", 0) == 0) {
        display_.record(now_, Core::mcu, line);
        // Over everything without ending a notification on screen.
        if (const HudCard* a = display_.screen().card(HudLayer::alert); a == nullptr || a->name == "listening") {
            display_.set_card(now_, HudLayer::alert, listening_card());
        }
        return;
    }
    if (line.rfind("⚠", 0) == 0) {
        display_.record(now_, Core::mcu, line);
        display_.set_card(now_, HudLayer::alert, hazard_card(line));
        return;
    }
    display_.show(now_, Core::mcu, line);
}

HeadPose McuNode::head_pose() const {
    HeadPose p;
    p.yaw_deg = static_cast<float>(yaw_deg_);
    p.pitch_deg = motion_.head(now_).pitch_deg;
    return p;
}

CaptionAnchor McuNode::capture_anchor(float cam_x, float cam_y) const {
    CaptionAnchor a;
    a.on = true;
    a.cam_x = cam_x;
    a.cam_y = cam_y;
    a.then = head_pose();
    return a;
}

void McuNode::show_caption(const std::string& text, CaptionKind kind, const CaptionAnchor& anchor) {
    if (kind == CaptionKind::translation) {
        // A new translation replaces the last one (it is about another sign).
        CaptionStream::Style st;
        st.title = "翻译";
        st.accent = palette::ok;
        st.size = 22;
        st.wrap_px = anchor.on ? 340 : 520;
        st.max_lines = anchor.on ? 3 : 4;
        st.hold_ms = 9000;
        translation_.set_style(st);
        translation_.clear();
        translation_.push(text, now_);
        anchor_ = anchor;
    } else {
        CaptionStream::Style st;
        st.title = "回答";
        answers_.set_style(st);
        answers_.push(text, now_);  // follows what is already scrolling
    }
    next_ui_ = now_;
}

// Every 100 ms: reveal / scroll / fade the captions, and move an anchored
// label by how far the head has turned since its frame.
void McuNode::run_ui() {
    if (now_ < next_ui_) return;
    next_ui_ = now_ + 100;
    const bool answers_changed = answers_.tick(now_);  // both tick every time
    const bool translation_changed = translation_.tick(now_);
    const bool changed = answers_changed || translation_changed;
    const bool following = translation_.active() && anchor_.on;
    if (!changed && !following) return;
    if (!answers_.active() && !translation_.active()) {
        display_.clear_card(HudLayer::caption);
        return;
    }
    // Above a notification when one is up.
    const int bottom = display_.screen().card(HudLayer::toast) != nullptr ? 244 : 392;
    HudCard card = caption_card(answers_, now_, bottom);
    card.name = "caption";
    if (translation_.active()) {
        if (anchor_.on) {
            float ux = 0, uy = 0;
            const bool inside = anchor_point(anchor_, head_pose(), HudOptics{}, ux, uy);
            anchored_widgets(translation_, now_, ux, uy, inside, card.widgets);
        } else {
            const HudCard t = caption_card(translation_, now_, answers_.active() ? 200 : bottom);
            card.widgets.insert(card.widgets.end(), t.widgets.begin(), t.widgets.end());
        }
    }
    display_.set_card(now_, HudLayer::caption, std::move(card));
}

void McuNode::haptic() {
    ++haptics_;
    if (log_) {
        log_(now_, "MCU", "振动");
    }
}

void McuNode::send_trigger(const Trigger& trigger, const char* skill_name) {
    IpcMessage message;
    message.type = IpcType::trigger;
    message.trigger = trigger;
    message.trigger.t = now_;
    message.trigger.motion = motion_.state().activity;
    message.trigger.ambient = ambient_;
    if (!ipc_.send(Core::mcu, message, now_)) {
        if (log_) {
            log_(now_, "MCU", "核间队列已满，触发被丢弃");
        }
        return;
    }
    ++stats_.triggers;
    if (log_) {
        std::string line = std::string(soc_awake_ ? "通知 SoC：" : "唤醒 SoC：") +
                           reason_name(trigger.reason) + "/" + label_name(trigger.label);
        if (skill_name != nullptr) {
            line += "（技能 " + std::string(skill_name) + "）";
        }
        if (trigger.detail[0] != '\0') {
            line += " " + std::string(trigger.detail);
        }
        log_(now_, "MCU", line);
    }
}

void McuNode::run_perception() {
    if (in_model_ && now_ >= model_done_at_) {
        const PerceptionResult result = model_.infer(*in_model_);
        in_model_.reset();
        ++stats_.inferences;
        if (observer_) {
            observer_(result);
        }
        for (std::size_t i = 0; i < skills_.size(); ++i) {
            Trigger wake;
            if (skills_[i]->on_perception(result, *this, wake)) {
                wake.reason = TriggerReason::perception;
                wake.skill = static_cast<std::uint8_t>(i);
                if (wake.frame_seq == 0) {
                    wake.frame_seq = result.frame_seq;
                }
                send_trigger(wake, skills_[i]->name());
            }
        }
    }
    if (!in_model_ && !frames_.empty()) {
        in_model_ = frames_.front();
        frames_.pop_front();
        const SimTime latency = model_.latency_ms();
        model_done_at_ = now_ + latency;
        stats_.busy_ms += latency;
        power_.add_burst(Rail::mcu, power_.profile().mcu_infer_mw, latency);
    }
}

void McuNode::run_sensors() {
    while (!sensors_.empty()) {
        const SensorEvent event = sensors_.front();
        sensors_.pop_front();
        AgentEvent rule_event;
        rule_event.kind = EventKind::sensor;
        rule_event.id = next_event_++;
        bool to_core = false;
        if (event.kind == SensorKind::wake_word) {
            rule_event.sensor = SensorCode::wake_word;
            to_core = true;
            Trigger wake;
            wake.reason = TriggerReason::wake_word;
            send_trigger(wake, nullptr);
        } else if (event.kind == SensorKind::fall) {
            rule_event.sensor = SensorCode::threshold;
            to_core = true;
        }
        if (to_core) {
            events_.try_push(rule_event);
        }
        for (std::size_t i = 0; i < skills_.size(); ++i) {
            Trigger wake;
            if (skills_[i]->on_sensor(event, *this, wake)) {
                wake.skill = static_cast<std::uint8_t>(i);
                send_trigger(wake, skills_[i]->name());
            }
        }
    }
}

void McuNode::run_ipc() {
    IpcMessage message;
    while (ipc_.receive(Core::mcu, now_, message)) {
        switch (message.type) {
            case IpcType::hud:
                display_.show(now_, Core::soc, message.text);
                break;
            case IpcType::haptic:
                haptic();
                break;
            case IpcType::ring_start: {
                const std::string text = message.text;  // "caller\tvia"
                const std::size_t tab = text.find('\t');
                ring_caller_ = text.substr(0, tab);
                ring_via_ = tab == std::string::npos ? std::string() : text.substr(tab + 1);
                ring_until_ = now_ + static_cast<SimTime>(message.trigger.score) * 1000;
                next_ring_ = now_ + 2000;  // the SoC already buzzed once
                ring_pulses_ = 0;
                display_.set_card(now_, HudLayer::alert, call_card(ring_caller_, ring_via_, false));
                next_nav_ = now_;  // navigation moves to the bottom half now
                break;
            }
            case IpcType::ring_stop:
                if (ring_until_ != 0 && log_) log_(now_, "MCU", "来电结束，停止提醒");
                ring_until_ = 0;
                if (const HudCard* c = display_.screen().card(HudLayer::alert); c != nullptr && c->name == "call") {
                    display_.clear_card(HudLayer::alert);
                }
                next_nav_ = now_;  // and back to the full layout
                break;
            case IpcType::awake_notice:
                soc_awake_ = true;
                break;
            case IpcType::sleep_notice:
                soc_awake_ = false;
                break;
            case IpcType::trigger:
            case IpcType::motion:
                break;
        }
    }
}

// Pulses for a ringing call: every 2 s, the line again every third pulse
// (newer messages stay readable), until stopped, timed out or taken off.
void McuNode::run_ring() {
    if (ring_until_ == 0) return;
    if (now_ >= ring_until_ || !worn_) {
        ring_until_ = 0;
        if (const HudCard* c = display_.screen().card(HudLayer::alert); c != nullptr && c->name == "call") {
            display_.clear_card(HudLayer::alert);
        }
        return;
    }
    if (now_ >= next_ring_) {
        haptic();
        ++ring_pulses_;
        next_ring_ = now_ + 2000;
    }
}

void McuNode::start_nav(const NavRoute& route) {
    nav_route_ = route;
    nav_walked_m_ = 0;
    nav_alerted_.clear();
    nav_active_ = true;
    next_nav_ = now_;
    last_nav_ = now_;
    if (log_) log_(now_, "MCU", "导航开始：" + route.dest + "（" + std::to_string(route.total_meters()) + " m）");
}

void McuNode::stop_nav() {
    if (!nav_active_) return;
    nav_active_ = false;
    display_.clear_card(HudLayer::app);
    if (log_) log_(now_, "MCU", "导航结束");
}

void McuNode::run_nav() {
    if (!nav_active_ || now_ < next_nav_) return;
    // Dead reckoning between the phone's fixes: a pace for what the IMU says
    // the wearer is doing (a probe can override it).
    float kmh = speed_probe_ ? speed_probe_() : -1.0f;
    if (kmh <= 0.5f) {
        switch (motion_.state().activity) {
            case Activity::still: kmh = 0.0f; break;
            case Activity::running: kmh = 9.0f; break;
            case Activity::riding: kmh = 15.0f; break;
            case Activity::in_vehicle: kmh = 30.0f; break;
            default: kmh = 4.5f; break;  // walking, or not known yet
        }
    }
    nav_walked_m_ += kmh / 3.6 * static_cast<double>(now_ - last_nav_) / 1000.0;
    last_nav_ = now_;
    next_nav_ = now_ + 1000;
    bool arrived = false;
    const NavView view = nav_view(nav_route_, nav_walked_m_, kmh, arrived);
    if (arrived) {
        nav_active_ = false;
        display_.set_card(now_, HudLayer::app, arrived_card(nav_route_.dest));
        haptic();
        if (log_) log_(now_, "MCU", "导航：已到达 " + nav_route_.dest);
        return;
    }
    // One pulse ~30 m before each turn.
    const std::string key = std::string(turn_id(view.turn)) + view.street;
    if (view.step_meters <= 30 && key != nav_alerted_) {
        nav_alerted_ = key;
        haptic();
        if (log_) log_(now_, "MCU", "导航：" + std::to_string(view.step_meters) + " 米后" + turn_zh(view.turn) +
                                      (view.street.empty() ? "" : "进入" + view.street));
    }
    const HudCard* alert = display_.screen().card(HudLayer::alert);
    const bool call_up = alert != nullptr && alert->name == "call";  // over the top half
    if (call_up || nav_route_.line.size() < 2) {
        display_.set_card(now_, HudLayer::app, nav_card(view, call_up));
        return;
    }
    // The route map, heading-up at the dead-reckoned position.
    MapView map;
    map.route = &nav_route_;
    map.walked_m = nav_walked_m_;
    map.pos = route_position(nav_route_, nav_walked_m_, &map.heading_deg);
    map.meters_per_px = map_scale_for(kmh);
    display_.set_card(now_, HudLayer::app, nav_map_card(view, map));
}

double McuNode::nav_fix(const MapPoint& at) {
    if (!nav_active_ || nav_route_.line.size() < 2) return 0;
    double off = 0;
    const double along = route_progress(nav_route_, at, &off);
    const double correction = along - nav_walked_m_;
    nav_walked_m_ = along;
    next_nav_ = now_;  // redraw at the corrected place
    if (log_) {
        char line[160];
        std::snprintf(line, sizeof(line), "导航：手机定位校正 %+.1f m（推算 %.1f → %.1f m，偏离路线 %.1f m）", correction,
                      along - correction, along, off);
        log_(now_, "MCU", line);
    }
    return correction;
}

void McuNode::on_imu(const ImuSample& sample) {
    motion_.push(sample);
    // Yaw: the head turning left is a positive rate about the gyro's y axis.
    if (imu_seen_ && sample.t > last_imu_t_) {
        yaw_deg_ += sample.gy * static_cast<double>(sample.t - last_imu_t_) / 1000.0 * 57.29578;
    }
    last_imu_t_ = sample.t;
    imu_seen_ = true;
}

void McuNode::run_imu() {
    if (!worn_) {
        motion_.take_fall();  // a dropped pair of glasses also falls and hits the floor
        return;
    }
    // Gaze: the head held still for 2 s while looking down at something
    // (pitch 10-50 degrees for 1.5 s: standing still looking ahead is not
    // reading), standing or sitting. Once per dwell, at most every 20 s.
    const HeadState h = motion_.head(now_);
    const Activity act = motion_.state().activity;
    const bool down = h.pitch_deg >= 10 && h.pitch_deg <= 50;
    if (!down) {
        pitch_ok_since_ = -1;
        gaze_armed_ = true;
    } else if (pitch_ok_since_ < 0) {
        pitch_ok_since_ = static_cast<std::int64_t>(now_);
    }
    if (h.still_ms < 500) gaze_armed_ = true;
    const bool down_long = down && static_cast<std::int64_t>(now_) - pitch_ok_since_ >= 1500;
    if (gaze_armed_ && h.still_ms >= 2000 && down_long &&
        (act == Activity::still || act == Activity::unknown) &&
        static_cast<std::int64_t>(now_) - last_gaze_ >= 20000) {
        gaze_armed_ = false;
        last_gaze_ = static_cast<std::int64_t>(now_);
        ++stats_.gazes;
        if (log_) {
            char line[96];
            std::snprintf(line, sizeof(line), "陀螺仪：头部静止 %.1f s，低头 %.0f°，判定在看东西",
                          static_cast<double>(h.still_ms) / 1000.0, static_cast<double>(h.pitch_deg));
            log_(now_, "MCU", line);
        }
        on_sensor(SensorKind::gaze, now_);
    }
    if (motion_.take_fall()) {
        if (log_) log_(now_, "MCU", "IMU：失重后撞击，判定跌倒");
        on_sensor(SensorKind::fall, now_);
    }
    if (!motion_.update(now_)) {
        return;
    }
    const MotionState& m = motion_.state();
    const MotionFeatures& f = motion_.features();
    if (log_) {
        char line[160];
        std::snprintf(line, sizeof(line), "IMU：%s（波动 %.2f，振动 %.2f，步频周期性 %.2f @ %.1f Hz）",
                      activity_zh(m.activity), f.variation, f.vibration, f.periodicity, f.cadence_hz);
        log_(now_, "MCU", line);
    }
    if (soc_awake_) {
        IpcMessage message;
        message.type = IpcType::motion;
        message.trigger.motion = m.activity;
        message.trigger.score = m.confidence;
        ipc_.send(Core::mcu, message, now_);
    }
}

void McuNode::tick(SimTime now) {
    now_ = now;
    run_ipc();
    run_ring();
    run_nav();
    run_ui();
    run_imu();
    run_sensors();
    run_perception();
    core_->tick(static_cast<std::uint32_t>(now));
}

}  // namespace agent::glasses
