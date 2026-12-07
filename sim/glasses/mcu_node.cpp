#include "mcu_node.hpp"

#include "hud_map.hpp"

#include <cmath>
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

McuNode::McuNode(ITinyModel& model, IIpcLink& ipc, Display& display, IHaptics& haptics,
                 PowerMeter& power, LogSink log)
    : model_(model), ipc_(ipc), display_(display), haptics_(haptics), power_(power), log_(std::move(log)) {
    rules_ = std::make_unique<Rules>();
    tools_ = std::make_unique<Tools>(*this);
    output_ = std::make_unique<Output>(*this);
    policy_.set("alert", ToolVerdict::allow);
    core_ = std::make_unique<AgentCore>(events_, store_, router_, store_, tokens_, nullptr, *rules_,
                                        *output_, nullptr, nullptr, tools_.get(), ContextBudget{},
                                        AgentTimeouts{1000, 0}, AgentLimits{}, &policy_);
    power_.set(rail::kMcu, power_.profile().mcu_idle_mw, 0);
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
    // The route chooser owns the screen: a swipe moves the cursor, a tap picks
    // the row (both stop here, so they do not also reach an app behind it).
    if (routes_active_ && event.kind == SensorKind::touch) {
        if (event.code == 1 && !routes_view_.options.empty()) {
            routes_view_.cursor = (routes_view_.cursor + 1) % static_cast<int>(routes_view_.options.size());
            display_.set_card(now_, HudLayer::app, routes_card(routes_view_));
        } else if (event.code == 2 && !routes_view_.options.empty()) {
            const int n = static_cast<int>(routes_view_.options.size());
            routes_view_.cursor = (routes_view_.cursor + n - 1) % n;
            display_.set_card(now_, HudLayer::app, routes_card(routes_view_));
        } else if (event.code == 0) {
            link::NavChooseMsg pick;
            pick.dest = routes_view_.dest;
            pick.index = routes_view_.cursor;
            pick.go = true;
            routes_active_ = false;
            display_.clear_card(HudLayer::app);
            if (route_choice_) route_choice_(pick);
            if (log_) {
                log_(now_, "MCU", "选择第 " + std::to_string(pick.index + 1) + " 条路线（到 " + pick.dest + "）");
            }
        }
        return;
    }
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
    if (sensor_events_.size() >= 8) {
        sensor_events_.pop_front();
    }
    sensor_events_.push_back(event);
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

void McuNode::haptic() { haptics_.pulse(now_); }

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
        power_.add_burst(rail::kMcu, power_.profile().mcu_infer_mw, latency);
    }
}

void McuNode::run_sensors() {
    while (!sensor_events_.empty()) {
        const SensorEvent event = sensor_events_.front();
        sensor_events_.pop_front();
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
    if (run_active_) next_run_ = now_;  // the run screen without the route
    else display_.clear_card(HudLayer::app);
    if (log_) log_(now_, "MCU", "导航结束");
}

void McuNode::run_nav() {
    if (!nav_active_) {
        // Guidance from another maps app: redraw the turn card (a call moves
        // it to the bottom half); the run screen shows it itself.
        if (!guide_active_ || run_active_ || now_ < next_nav_) return;
        next_nav_ = now_ + 1000;
        const HudCard* alert = display_.screen().card(HudLayer::alert);
        display_.set_card(now_, HudLayer::app, nav_card(guide_view_, alert != nullptr && alert->name == "call"));
        return;
    }
    if (now_ < next_nav_) return;
    // Dead reckoning between the phone's fixes: a pace for what the IMU says
    // the wearer is doing (a probe can override it).
    float kmh = speed_probe_ ? speed_probe_() : -1.0f;
    if (kmh <= 0.5f && run_active_ && run_msg_.state == link::WorkoutState::run && run_msg_.pace_s > 0) {
        kmh = 3600.0f / static_cast<float>(run_msg_.pace_s);  // the run's pace from the phone
    }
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
    nav_view_ = view;
    nav_kmh_ = kmh;
    if (arrived) {
        nav_active_ = false;
        if (run_active_) {
            // The run screen stays; arriving is a notice over it.
            display_.enqueue_toast(now_, toast_card("导航", "已到达", nav_route_.dest, palette::nav));
            next_run_ = now_;
        } else {
            display_.set_card(now_, HudLayer::app, arrived_card(nav_route_.dest));
        }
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
    if (run_active_) return;  // the run screen draws the route behind its numbers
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

void McuNode::nav_guide(const link::NavGuideMsg& g) {
    const std::string via = g.source.empty() ? std::string("地图 App") : g.source;
    Turn turn = Turn::straight;
    parse_turn(g.turn, turn);
    if (!g.active || turn == Turn::arrive) {
        if (!guide_active_) return;
        guide_active_ = false;
        guide_alerted_.clear();
        if (turn == Turn::arrive) {
            const std::string dest = !g.dest.empty() ? g.dest : guide_view_.dest;
            if (run_active_) display_.enqueue_toast(now_, toast_card("导航", "已到达", dest, palette::nav));
            else if (!nav_active_) display_.set_card(now_, HudLayer::app, arrived_card(dest));
            haptic();
            if (log_) log_(now_, "MCU", "导航（" + via + "）：已到达 " + dest);
        } else {
            if (!run_active_ && !nav_active_) {
                if (const HudCard* c = display_.screen().card(HudLayer::app); c != nullptr && c->name == "nav") {
                    display_.clear_card(HudLayer::app);
                }
            }
            if (log_) log_(now_, "MCU", "导航结束（" + via + "）");
        }
        if (run_active_) next_run_ = now_;
        return;
    }
    if (!guide_active_) {
        guide_total_ = 1;
        if (log_) log_(now_, "MCU", "导航开始（" + via + "）" + (g.dest.empty() ? "" : "：" + g.dest));
    }
    guide_active_ = true;
    NavView v;
    v.dest = !g.dest.empty() ? g.dest : guide_view_.dest;
    v.turn = turn;
    v.step_meters = g.meters;
    v.street = g.street;
    v.left_meters = g.remain_meters;
    guide_total_ = std::max(guide_total_, g.remain_meters);
    v.total_meters = guide_total_;
    v.minutes = g.remain_seconds >= 0 ? (g.remain_seconds + 59) / 60 : -1;
    guide_view_ = v;
    // One pulse ~30 m before each turn, as with a route.
    const std::string key = std::string(turn_id(turn)) + g.street;
    if (g.meters >= 0 && g.meters <= 30 && key != guide_alerted_) {
        guide_alerted_ = key;
        haptic();
        if (log_) log_(now_, "MCU", "导航：" + std::to_string(g.meters) + " 米后" + turn_zh(turn) +
                                      (g.street.empty() ? "" : "进入" + g.street));
    }
    if (run_active_) next_run_ = now_;
    else next_nav_ = now_;
}

void McuNode::nav_routes(const link::NavRoutesMsg& routes) {
    if (routes.options.empty()) return;
    // One option is not a choice: the phone starts it itself (it also avoids a
    // chooser that flashes and disappears). Nothing to show here.
    if (routes.options.size() == 1) {
        if (log_) log_(now_, "MCU", "只有一条到 " + routes.dest + " 的路线，直接开始（" +
                                      std::to_string(routes.options[0].meters) + " m）");
        return;
    }
    routes_view_ = RoutesView{};
    routes_view_.dest = routes.dest;
    routes_view_.cursor = 0;
    for (const link::NavRouteSummary& s : routes.options) {
        routes_view_.options.push_back(RouteOption{s.meters, s.seconds, s.via});
    }
    routes_active_ = true;
    display_.set_card(now_, HudLayer::app, routes_card(routes_view_));
    haptic();
    if (log_) {
        log_(now_, "MCU", "到 " + routes.dest + " 有 " + std::to_string(routes.options.size()) +
                              " 条路线，等佩戴者选择");
    }
}

void McuNode::set_run_backdrop(link::RunBackdrop b) {
    run_backdrop_ = b;
    backdrop_said_ = true;
    next_run_ = now_;
    if (log_) {
        static const char* const zh[] = {"只看数据", "导航", "地图"};
        log_(now_, "MCU", std::string("跑步背景：") + zh[static_cast<int>(b)]);
    }
}

void McuNode::workout(const link::WorkoutMsg& m) {
    if (m.state == link::WorkoutState::end) {
        if (!run_active_) return;
        run_active_ = false;
        if (const HudCard* c = display_.screen().card(HudLayer::app); c != nullptr && c->name == "run") {
            display_.clear_card(HudLayer::app);
        }
        const bool ride = run_msg_.sport == link::WorkoutSport::ride || m.sport == link::WorkoutSport::ride;
        const char* sport = ride ? "骑行" : "跑步";
        char detail[96];
        if (ride) {
            std::snprintf(detail, sizeof(detail), "%.2f 公里 · %s · 均速 %s km/h", m.meters / 1000.0,
                          clock_text(m.seconds).c_str(), link::speed_text(m.avg_pace_s).c_str());
        } else {
            std::snprintf(detail, sizeof(detail), "%.2f 公里 · %s · 均配 %s", m.meters / 1000.0,
                          clock_text(m.seconds).c_str(), link::pace_text(m.avg_pace_s).c_str());
        }
        display_.enqueue_toast(now_, toast_card(sport, std::string(sport) + "结束", detail, palette::ok, 8000));
        if (nav_active_ || guide_active_) next_nav_ = now_;
        if (log_) log_(now_, "MCU", std::string(sport) + "结束：" + detail);
        return;
    }
    if (!run_active_) {
        // A start, or a run already going when the glasses connected.
        run_active_ = true;
        run_splits_ = static_cast<int>(m.meters / 1000.0);
        split_start_s_ = m.seconds;
        split_hr_sum_ = split_hr_n_ = 0;
        hr_high_since_ = 0;
        run_view_ = RunView{};
        run_view_.meters = m.meters;
        last_run_ = now_;
        if (log_) {
            log_(now_, "MCU", m.sport == link::WorkoutSport::ride ? "骑行开始：显示速度、心率、距离"
                                                                  : "跑步开始：显示配速、心率、距离");
        }
    } else if (log_ && m.state == link::WorkoutState::run && std::abs(m.meters - run_view_.meters) >= 3) {
        char line[96];
        std::snprintf(line, sizeof(line), "跑步：手机距离校正 %+.1f m", m.meters - run_view_.meters);
        log_(now_, "MCU", line);
    }
    if (!backdrop_said_) run_backdrop_ = m.view;
    run_msg_ = m;
    run_msg_at_ = now_;
    run_view_.meters = m.meters;
    if (m.hr > 0 && m.hr_age_s <= 15) {
        split_hr_sum_ += m.hr;
        ++split_hr_n_;
    }
    next_run_ = now_;
}

void McuNode::run_workout() {
    const Activity act = motion_.state().activity;
    if (!run_active_) {
        // Running without a workout: suggest recording one, once.
        if (act == Activity::running) {
            if (running_since_ == 0) running_since_ = now_;
            last_running_ = now_;
            if (!run_suggested_ && now_ - running_since_ >= 30000) {
                run_suggested_ = true;
                display_.enqueue_toast(now_, toast_card("跑步", "检测到在跑步", "说“开始跑步”，显示配速和心率", palette::ok));
                if (log_) log_(now_, "MCU", "检测到跑步，提示开始记录");
            }
        } else {
            running_since_ = 0;
            if (run_suggested_ && now_ - last_running_ >= 300000) run_suggested_ = false;
        }
        return;
    }
    if (now_ < next_run_) return;
    next_run_ = now_ + 1000;
    const bool moving = run_msg_.state == link::WorkoutState::run || run_msg_.state == link::WorkoutState::start;
    const double dt = static_cast<double>(now_ - last_run_) / 1000.0;
    last_run_ = now_;
    RunView& v = run_view_;
    v.paused = run_msg_.state == link::WorkoutState::pause;
    // Between frames: the clock runs on, the distance grows at the last pace.
    double mps = run_msg_.pace_s > 0 ? 1000.0 / run_msg_.pace_s : 0;
    if (mps <= 0 && act == Activity::running) mps = 9.0 / 3.6;  // no pace yet (just started): a typical run
    if (moving) v.meters += mps * dt;
    const int since = static_cast<int>((now_ - run_msg_at_) / 1000);
    v.seconds = run_msg_.seconds + (moving ? since : 0);
    v.pace_s = moving ? run_msg_.pace_s : 0;
    v.avg_pace_s = run_msg_.avg_pace_s;
    v.hr = run_msg_.hr;
    v.hr_stale = run_msg_.hr > 0 && run_msg_.hr_age_s + since > 15;
    v.max_hr = run_msg_.max_hr;
    v.sport = run_msg_.sport;
    const char* sport = v.sport == link::WorkoutSport::ride ? "骑行" : "跑步";
    const bool stepping = act == Activity::running || act == Activity::walking;
    v.cadence = stepping ? static_cast<int>(std::lround(motion_.features().cadence_hz * 60.0f)) : 0;
    // The autocorrelation can lock onto a stride (two steps): a runner's
    // pace with a walker's cadence is that octave error.
    if (v.cadence > 0 && v.cadence < 120 && v.pace_s > 0 && v.pace_s < 8 * 60) v.cadence *= 2;
    // A kilometer done: its time and heart rate, one pulse.
    const int km = static_cast<int>(v.meters / 1000.0);
    if (km > run_splits_ && moving) {
        run_splits_ = km;
        const int split = v.seconds - split_start_s_;
        split_start_s_ = v.seconds;
        std::string detail = "用时 " + link::pace_text(split);
        if (split_hr_n_ > 0) detail += " · 均心率 " + std::to_string(split_hr_sum_ / split_hr_n_);
        split_hr_sum_ = split_hr_n_ = 0;
        display_.enqueue_toast(now_, toast_card(sport, "第 " + std::to_string(km) + " 公里", detail, palette::ok));
        haptic();
        if (log_) log_(now_, "MCU", std::string(sport) + "：第 " + std::to_string(km) + " 公里，" + detail);
    }
    // Heart rate in zone 5 (>= 92 % of max) for 10 s: slow down, at most once a minute.
    if (!v.hr_stale && v.hr > 0 && v.hr * 100 >= v.max_hr * 92 && moving) {
        if (hr_high_since_ == 0) hr_high_since_ = now_;
        if (now_ - hr_high_since_ >= 10000 && (hr_alarm_at_ == 0 || now_ - hr_alarm_at_ >= 60000)) {
            hr_alarm_at_ = now_;
            display_.enqueue_toast(now_, toast_card("心率", "心率过高 " + std::to_string(v.hr), "已到 Z5，放慢一点", palette::bad));
            haptic();
            if (log_) log_(now_, "MCU", "跑步：心率过高 " + std::to_string(v.hr) + "，提醒放慢");
        }
    } else {
        hr_high_since_ = 0;
    }
    // The screen, with the route behind it when one is being followed.
    if (nav_active_ && nav_route_.line.size() >= 2) {
        MapView map;
        map.route = &nav_route_;
        map.walked_m = nav_walked_m_;
        map.pos = route_position(nav_route_, nav_walked_m_, &map.heading_deg);
        map.meters_per_px = map_scale_for(nav_kmh_);
        display_.set_card(now_, HudLayer::app, run_card(v, run_backdrop_, &nav_view_, &map));
    } else if (guide_active_) {
        // Guidance without a line: no map to draw, so a map backdrop shows the big turn card.
        const link::RunBackdrop backdrop =
            run_backdrop_ == link::RunBackdrop::map ? link::RunBackdrop::nav : run_backdrop_;
        display_.set_card(now_, HudLayer::app, run_card(v, backdrop, &guide_view_, nullptr));
    } else {
        display_.set_card(now_, HudLayer::app, run_card(v, run_backdrop_, nullptr, nullptr));
    }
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
    // The sensor plug-ins, read while the glasses are worn (a taken-off pair
    // reads nothing, as the camera is off). They publish their readings.
    if (worn_) sensors_.tick(now);
    run_ipc();
    run_ring();
    run_nav();
    run_workout();
    run_ui();
    run_imu();
    run_sensors();
    run_perception();
    core_->tick(static_cast<std::uint32_t>(now));
}

}  // namespace agent::glasses
