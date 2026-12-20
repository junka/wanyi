#include "soc_node.hpp"

#include "actions.hpp"
#include "app_process.hpp"
#include "card_frame.hpp"
#include "hud_map.hpp"
#include "imu.hpp"
#include "scene_taxonomy.hpp"
#include "vlm_prompts.hpp"
#include "vision_policy.hpp"
#include "jpeg.hpp"
#include "person_detector.hpp"
#include "link_codec.hpp"
#include "link_rpc.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace agent::glasses {

const char* soc_power_name(SocPower power) noexcept {
    switch (power) {
        case SocPower::off: return "off";
        case SocPower::booting: return "booting";
        case SocPower::active: return "active";
        case SocPower::sleeping: return "sleeping";
    }
    return "?";
}

class SocNode::Output final : public IAgentOutput {
public:
    explicit Output(SocNode& soc) : soc_(soc) {}
    bool publish(const AgentResponse& response) noexcept override {
        soc_.deliver_reply(response);
        return true;
    }

private:
    SocNode& soc_;
};

SocNode::SocNode(SocConfig config, ICamera& camera, IIpcLink& ipc, ISceneModel& scene_model,
                 SimLocalLlm& local_llm, ISpeaker& speaker, PowerMeter& power, SocBackends backends,
                 LogSink log)
    : config_(config),
      camera_(camera),
      ipc_(ipc),
      scene_model_(scene_model),
      local_llm_(local_llm),
      speaker_(speaker),
      power_(power),
      backends_(std::move(backends)),
      log_(std::move(log)) {
    output_ = std::make_unique<Output>(*this);
    // The app host comes first: an app registered with add_app may declare
    // wants_lifecycle() and then needs it for the rest of its life.
    host_ = std::make_unique<AppHost>(
        AppHost::Config{}, [this](SimTime t, const char* tag, const std::string& text) {
            if (log_) log_(t, tag, text);
        });
    tiered_ = std::make_unique<TieredInferenceEngine>(local_llm_, [this] { return now_; });
    tiered_->set_phone(backends_.phone, backends_.phone_up);
    tiered_->set_cloud(backends_.cloud, backends_.cloud_up);
    tiered_->set_prefer_phone(config_.prefer_phone);
    if (backends_.local_model != nullptr) {
        tiered_->set_local_engine(backends_.local_model, backends_.local_timing);
    }
    tiered_->set_vlm_frames([this](std::uint32_t event_id, VlmTask task) {
        event_tasks_[event_id] = task;
        while (event_tasks_.size() > 16) event_tasks_.erase(event_tasks_.begin());
        std::vector<std::uint32_t> seqs;
        for (const FramePtr& f : vlm_frames(event_id)) seqs.push_back(f->seq);
        return seqs;
    });
    tiered_->set_cost_note([this](std::uint32_t event_id, const VlmCost& c) {
        if (!log_) return;
        char line[256];
        std::snprintf(line, sizeof(line),
                      "事件 %u 图文模型[%s]：提示 %u token，复用 KV %u，新算 %u；"
                      "图 %u 张（ViT 计算 %u，缓存命中 %u）；首字 %.2f s",
                      event_id, vlm_task_name(c.task), c.prompt_tokens, c.cached_tokens,
                      c.prompt_tokens - c.cached_tokens, c.images, c.vit_runs, c.vit_hits,
                      static_cast<double>(c.ttft_ms) / 1000.0);
        log_(now_, "SoC", line);
    });
    tiered_->set_image_info([this](std::uint32_t event_id) {
        RequestImage info;
        if (!visual_event(event_id) || !frame_for_event(event_id)) return info;
        info.media_type = ImageMediaType::jpeg;
        info.width = 448;
        info.height = 448;
        return info;
    });
    tiered_->set_device_context([this](std::uint32_t) {
        // One "key: value" per line; the phone reads these to pick its own
        // sensor fields (platform/link/phone_context.hpp).
        static const char* const kMotion[] = {"unknown", "still", "walking", "running", "riding", "in_vehicle"};
        std::string c;
        if (!last_scene_path_.empty() && now_ - last_scene_at_ < 30000) {
            c += "glasses scene: " + last_scene_path_ + "\n";
        }
        if (motion_.activity != Activity::unknown) {
            c += std::string("glasses motion: ") + kMotion[static_cast<int>(motion_.activity)] + "\n";
        }
        if (ambient_ != Ambient::unknown) c += std::string("glasses ambient: ") + ambient_id(ambient_) + "\n";
        return c;
    });
    tiered_->set_hint_lookup([this](std::uint32_t event_id) {
        auto it = askers_.find(event_id);
        return it == askers_.end() ? Escalation::automatic : it->second.hint;
    });
    tiered_->set_route_note([this](std::uint32_t event_id, const TierDecision& decision) {
        if (log_) {
            const Escalation tier = decision.tier;
            const char* where = tier == Escalation::local   ? "SoC 中模型"
                                : tier == Escalation::phone ? "手机 Agent"
                                : tier == Escalation::cloud ? "云端大模型"
                                                            : "无可用后端（离线回复）";
            log_(now_, "SoC", "事件 " + std::to_string(event_id) + " 交给 " + where + "（" +
                                   tier_decision_text(decision) + "）");
        }
    });
    ContextBudget budget;
    budget.max_tokens = 2048;
    ITaskRouter& router = backends_.router != nullptr ? *backends_.router : local_router_;
    core_ = std::make_unique<AgentCore>(events_, store_, router, store_, tokens_, &compressor_,
                                        rules_, *output_, tiered_.get(), &network_, &tools_, budget,
                                        AgentTimeouts{90000, 0}, AgentLimits{}, &policy_);
    core_->set_memory_tools(true);
    power_.set(rail::kSoc, power_.profile().soc_off_mw, 0);
    NotifyOutputs out;
    out.show = [this](const char* line) { show(line); };
    out.toast = [this](const std::string& app, const std::string& title, const std::string& body,
                       const std::string& line) {
        if (display_ == nullptr) {
            show(line);
            return;
        }
        display_->record(now_, Core::soc, line);
        display_->enqueue_toast(now_, toast_card(app, title, body, app_color(app)));
    };
    out.haptic = [this] {
        IpcMessage buzz;
        buzz.type = IpcType::haptic;
        ipc_.send(Core::soc, buzz, now_);
    };
    out.speak = [this](const char* text) { speak(text); };
    out.worn = [this] { return notify_worn_ ? notify_worn_() : true; };
    out.record = [this](const std::string& line) {
        if (display_ != nullptr) display_->record(now_, Core::soc, line);
    };
    out.ring_start = [this](const std::string& caller, const std::string& via, SimTime max_ms) {
        IpcMessage ring;
        ring.type = IpcType::ring_start;
        ring.set_text((caller + "\t" + via).c_str());  // the MCU's call card
        ring.trigger.score = static_cast<std::uint8_t>(std::min<SimTime>(max_ms / 1000, 255));
        ipc_.send(Core::soc, ring, now_);
    };
    out.ring_stop = [this] {
        IpcMessage stop;
        stop.type = IpcType::ring_stop;
        ipc_.send(Core::soc, stop, now_);
    };
    out.log = [this](const std::string& line) {
        if (log_) log_(now_, "SoC", line);
    };
    notify_ = std::make_unique<NotifyCenter>(std::move(out));
}

SocNode::~SocNode() = default;

void SocNode::radio_wake(SimTime busy_ms) {
    if (power_state_ == SocPower::active || power_state_ == SocPower::booting) return;
    if (bt_until_ == 0) {
        ++stats_.bt_wakes;
        power_.set(rail::kSoc, power_.profile().soc_active_mw, now_);
        if (log_) log_(now_, "SoC", "蓝牙唤醒：处理手机通知（不开相机）");
    }
    bt_until_ = std::max(bt_until_, now_ + busy_ms);
}

void SocNode::add_app(SocApp* app) {
    if (app == nullptr) return;
    apps_.push_back(app);
    // An app that understands the process model joins the host, cold: it gets
    // no callbacks until something brings it to the front (a launch word or a
    // trigger it wants). Everything else stays on the old always-on path, so
    // nothing changes for compiled-in apps that never asked
    // (docs/app-host.md §12).
    if (app->wants_lifecycle()) {
        host_->add(app, now_);
    }
    if (auto* process = dynamic_cast<AppProcess*>(app)) {
        // A process-mode app: start it now, and hand it the host's devices.
        // A start that fails is logged and left to the host's retry path --
        // the simulator itself keeps running, which is the point of a separate
        // process (docs/app-host.md §13: a crashed app must not take the
        // glasses with it).
        processes_.push_back(process);
        process->set_host(make_app_host_hooks());
        std::string error;
        // A test may have started it already (it needs the handshake's answer
        // before it can register); starting twice would only be an error.
        if (!process->running() && !process->start(error) && log_) {
            log_(now_, "应用宿主", std::string(process->name()) + "：启动失败（" + error + "）");
        }
    }
}

AppProcess::Host SocNode::make_app_host_hooks() {
    AppProcess::Host host;
    // The hooks are the same SocContext calls the in-process path makes, so a
    // process-mode app and an in-process app see one behaviour, not two.
    host.show = [this](const std::string& text) { show(text); };
    host.speak = [this](const std::string& text) { speak(text); };
    host.ask = [this](const std::string& text, Escalation where) { return ask(text, where); };
    host.log = [this](const std::string& text) {
        if (log_) log_(now_, current_app_ != nullptr ? current_app_->name() : "SoC", text);
    };
    host.camera_granted = [this] { return host_->camera_granted(current_app_); };
    host.foreground = [this] {
        return current_app_ != nullptr && host_->foreground() == current_app_ &&
               host_->callable(current_app_);
    };
    host.keep_awake = [this](SimTime ms) { keep_awake(ms); };
    host.utterance = [this](bool claim) { return claim ? claim_utterance() : utterance(); };
    host.phone_connected = [this] { return phone_connected(); };
    host.can_see_locally = [this](VlmTask task) { return can_see_locally(task); };
    host.can_see_in_cloud = [this](VlmTask task) { return can_see_in_cloud(task); };
    host.vision_side = [this](VlmTask task) { return vision_side(task); };
    host.hand_off = [this](const std::string& kind, const std::string& payload) {
        return hand_off(kind, payload);
    };
    host.show_card = [this](HudLayer layer, HudCard card) { show_card(layer, std::move(card)); };
    host.clear_card = [this](HudLayer layer) { clear_card(layer); };
    host.release_focus = [this] { release_focus(); };
    host.sensor = [this](const std::string& id) { return sensor(id); };
    host.now = [this] { return now_; };
    host.head_input = [this] { return head_input(); };
    return host;
}

void SocNode::focus_app(SocApp* app) {
    SocApp* previous = host_->foreground();
    if (previous == app) return;
    // A background app does not own the app layer (docs/app-host.md §8): the
    // card it left there goes when something else takes the front. An app
    // that gives up the front itself (release_focus) keeps its last card --
    // that is why this is here and not inside the host.
    host_->focus(app, now_);
    // Focus loss also ends the camera: zero the ring of any process that is
    // no longer in front, so a frozen app's mapping holds no live pixels
    // (docs/app-host.md §4.6).
    for (AppProcess* process : processes_) {
        if (!host_->camera_granted(process)) process->clear_camera_ring();
    }
    if (previous != nullptr && display_ != nullptr && host_->foreground() != previous) {
        display_->clear_card(HudLayer::app);
        shown_card_.clear();
    }
}

std::size_t SocNode::relieve_memory(std::size_t need_bytes) {
    return host_->relieve(need_bytes, now_);
}

bool SocNode::start(std::string& error) {
    if (!core_->restore_active_task()) {
        error = "SoC agent cannot restore its task";
        return false;
    }
    return true;
}

FramePtr SocNode::frame_for_event(std::uint32_t event_id) const {
    auto it = event_frames_.find(event_id);
    return it == event_frames_.end() ? nullptr : it->second.now;
}

bool SocNode::event_image(std::uint32_t event_id, link::RequestImageData& out) const {
    out = link::RequestImageData{};
    // Same gate as every other path that shows a model the frame.
    if (!visual_event(event_id)) return false;
    const FramePtr frame = frame_for_event(event_id);
    if (!frame || frame->rgb.empty()) return false;
    std::vector<std::uint8_t> tile;
    resize_nearest_rgb(frame->rgb.data(), frame->width, frame->height, 448, tile);
    out.media_type = ImageMediaType::jpeg;
    out.width = 448;
    out.height = 448;
    out.base64 = base64_encode(encode_jpeg(tile.data(), 448, 448, 85));
    return out.present();
}

bool SocNode::can_see_locally(VlmTask task) const {
    return vision_side(task) == VisionSide::local;
}

bool SocNode::can_see_in_cloud(VlmTask task) const {
    const bool cloud_up = backends_.cloud != nullptr &&
                          (!backends_.cloud_up || backends_.cloud_up());
    return vision_side_for(task, false, false, cloud_up, config_.prefer_phone) == VisionSide::cloud;
}

VisionSide SocNode::vision_side(VlmTask task) const {
    const bool phone_up = backends_.phone != nullptr && phone_connected();
    const bool cloud_up = backends_.cloud != nullptr &&
                          (!backends_.cloud_up || backends_.cloud_up());
    return vision_side_for(task, backends_.local_model != nullptr, phone_up, cloud_up,
                           config_.prefer_phone);
}

void SocNode::note_visual(std::uint32_t event_id, const char* text) {
    event_visual_[event_id] = vision_shows_frame(plan_vlm(text), text);
    while (event_visual_.size() > 32) event_visual_.erase(event_visual_.begin());
}

bool SocNode::visual_event(std::uint32_t event_id) const {
    auto it = event_visual_.find(event_id);
    return it != event_visual_.end() && it->second;
}

std::vector<FramePtr> SocNode::vlm_frames(std::uint32_t event_id) const {
    std::vector<FramePtr> frames;
    // The same frame gate as a cloud model: a greeting or a knowledge question
    // is answered without an image (vision_policy.hpp).
    if (!visual_event(event_id)) return frames;
    auto it = event_frames_.find(event_id);
    if (it == event_frames_.end() || !it->second.now) return frames;
    auto task = event_tasks_.find(event_id);
    if (task != event_tasks_.end() && vlm_template(task->second).images == 2 && it->second.before) {
        frames.push_back(it->second.before);
    }
    frames.push_back(it->second.now);
    return frames;
}

void SocNode::record_event_frames(std::uint32_t event_id) {
    const FramePtr base = pinned_frame_ ? pinned_frame_ : last_frame_;
    if (!base) return;
    EventFrames f;
    f.now = base;
    // The frame about a second ago: the newest one already in the ViT cache
    // (watch mode) if it is 0.5-1.5 periods old, else the closest in time.
    const SimTime period = config_.vlm_watch_period_ms;
    const SimTime want = base->t > period ? base->t - period : 0;
    for (auto h = history_.rbegin(); h != history_.rend(); ++h) {
        if ((*h)->t > base->t) continue;
        const SimTime age = base->t - (*h)->t;
        if (age >= period / 2 && age <= period + period / 2 &&
            tiered_->vlm_cache().vit_cached((*h)->seq)) {
            f.before = *h;
            break;
        }
    }
    if (!f.before) {
        SimTime best = 0;
        for (const FramePtr& h : history_) {
            const SimTime d = h->t > want ? h->t - want : want - h->t;
            if (h->t < base->t && (!f.before || d < best)) {
                f.before = h;
                best = d;
            }
        }
    }
    event_frames_[event_id] = f;
    while (event_frames_.size() > 8) {
        event_frames_.erase(event_frames_.begin());
    }
}

void SocNode::poll_host() {
    // Pump the phone link first, as tick() does: a delegated request's result
    // comes through the endpoint's pump callbacks and the link service.
    if (backends_.pump) backends_.pump();
    core_->tick(static_cast<std::uint32_t>(now_));
}

void SocNode::on_frame(const FramePtr& frame) {
    last_frame_ = frame;
    history_.push_back(frame);
    while (!history_.empty() && frame->t - history_.front()->t > 2000) {
        history_.pop_front();
    }
    if (frames_.size() >= 4) {
        frames_.pop_front();
    }
    frames_.push_back(frame);
    // A process-mode app in front gets the frame over its ring; a frozen one
    // gets nothing (the host stops writing, docs/app-host.md §4.6).
    for (AppProcess* process : processes_) {
        if (host_->camera_granted(process) && process->camera_allowed()) {
            process->push_camera_frame(*frame);
        }
    }
}

void SocNode::set_power(SocPower state) {
    power_state_ = state;
    const PowerProfile& p = power_.profile();
    double mw = p.soc_off_mw;
    switch (state) {
        case SocPower::off: mw = p.soc_off_mw; break;
        case SocPower::booting: mw = p.soc_boot_mw; break;
        case SocPower::active: mw = p.soc_active_mw; break;
        case SocPower::sleeping: mw = p.soc_sleep_mw; break;
    }
    power_.set(rail::kSoc, mw, now_);
    const bool radio = state == SocPower::active && backends_.phone_up && backends_.phone_up();
    power_.set(rail::kRadio, radio ? p.radio_mw : 0.0, now_);
}

void SocNode::wake(SimTime now, const char* why) {
    if (power_state_ == SocPower::active || power_state_ == SocPower::booting) {
        return;
    }
    const bool cold = power_state_ == SocPower::off;
    ready_at_ = now + (cold ? config_.cold_boot_ms : config_.resume_ms);
    if (cold) {
        ++stats_.boots;
    } else {
        ++stats_.resumes;
    }
    set_power(SocPower::booting);
    if (log_) {
        log_(now, "SoC", std::string(cold ? "冷启动" : "从休眠恢复") + "（" + why + "），预计 " +
                             std::to_string(ready_at_ - now) + " ms 后就绪");
    }
}

void SocNode::remote_input(const AgentEvent& event) {
    wake(now_, "手机输入");
    AgentEvent copy = event;
    copy.id = next_event_++;
    copy.timestamp_ms = now_;
    if (events_.try_push(copy)) {
        askers_[copy.id] = {};
        note_visual(copy.id, copy.text.c_str());
        if (visual_event(copy.id)) record_event_frames(copy.id);
        last_busy_ = now_;
    }
}

void SocNode::show(const std::string& text) {
    IpcMessage message;
    message.type = IpcType::hud;
    message.set_text(text.c_str());
    ipc_.send(Core::soc, message, now_);
}

void SocNode::speak(const std::string& text) { speaker_.say(now_, text); }

std::uint32_t SocNode::ask(const std::string& text, Escalation where) {
    AgentEvent event;
    event.kind = EventKind::user_text;
    event.id = next_event_++;
    event.timestamp_ms = now_;
    if (!event.text.assign(text.c_str(), text.size()) || !events_.try_push(event)) {
        return 0;
    }
    askers_[event.id] = {current_app_, where};
    // Whether a model shown this event gets the frame is the vision policy's
    // call (vision_policy.hpp): fixed visual tasks and questions about the
    // scene do, greetings and knowledge questions do not.
    note_visual(event.id, text.c_str());
    if (pending_anchor_.on) {
        anchors_[event.id] = pending_anchor_;
        pending_anchor_ = CaptionAnchor{};
    }
    if (text.rfind("[翻译]", 0) == 0 || text.rfind("翻译", 0) == 0) translations_[event.id] = true;
    while (askers_.size() > 32) {
        askers_.erase(askers_.begin());
    }
    if (visual_event(event.id)) record_event_frames(event.id);
    if (backends_.mirror) {
        backends_.mirror(link::soc_event_frame(event));
    }
    if (log_) {
        log_(now_, "SoC", "问 Agent（" + std::string(escalation_name(where)) + "）：" + text);
    }
    last_busy_ = now_;
    return event.id;
}

void SocNode::keep_awake(SimTime ms) {
    // Counted per app when the caller is a hosted one: a frozen app must not
    // hold the SoC awake (docs/app-host.md §15). Otherwise the old global
    // deadline, which is what every compiled-in app still uses.
    if (current_app_ != nullptr && host_->hosts(current_app_)) {
        host_->keep_awake(current_app_, now_ + ms);
        last_busy_ = now_;
        return;
    }
    if (now_ + ms > keep_awake_until_) {
        keep_awake_until_ = now_ + ms;
    }
}

std::string SocNode::take_utterance() { return claim_utterance(); }

// Take the words and mark them handled: the first app to claim gets them, later
// apps get "" (so exactly one app acts on one command -- a game starting on
// "开始射箭" while the voice assistant also hears it stays out of its way).
// The words themselves stay in utterance_ (the peek still shows them), so an
// app that peeks and then finds the claim empty can tell "claimed by another"
// from "nothing was said".
std::string SocNode::claim_utterance() {
    if (utterance_claimed_) return {};
    utterance_claimed_ = true;
    return utterance_;
}

bool SocNode::phone_connected() const { return backends_.phone_up && backends_.phone_up(); }

// Average luma of the latest SoC frame (Rec. 601 weights), 0..1. Before any
// frame arrives the scene's light is unknown, so it reports mid-grey: an
// overlay renders naturally rather than blown out.
float SocNode::ambient_light() const {
    if (!host_->camera_granted(current_app_)) return 0.5f;
    return ambient_light_of_last_frame();
}

float SocNode::ambient_light_of_last_frame() const {
    if (!last_frame_ || last_frame_->rgb.empty()) return 0.5f;
    const std::vector<std::uint8_t>& rgb = last_frame_->rgb;
    // Every 17th pixel is enough for an average over a whole frame, and it
    // keeps this out of the per-tick budget (apps poll it every tick).
    const std::size_t stride = 3 * 17;
    double sum = 0;
    std::size_t n = 0;
    for (std::size_t at = 0; at + 2 < rgb.size(); at += stride) {
        sum += 0.299 * rgb[at] + 0.587 * rgb[at + 1] + 0.114 * rgb[at + 2];
        ++n;
    }
    return n == 0 ? 0.5f : static_cast<float>(sum / (255.0 * static_cast<double>(n)));
}

FramePtr SocNode::camera_frame() const {
    if (!host_->camera_granted(current_app_)) return nullptr;
    return last_frame_;
}

bool SocNode::hand_off(const std::string& kind, const std::string& payload) {
    const bool sent = phone_connected() && backends_.mirror;
    if (sent) {
        backends_.mirror(link::soc_action_frame(kind.c_str(), payload));
    }
    if (log_) {
        log_(now_, "SoC", (sent ? "交给手机：" : "手机未连接，无法交给手机：") + kind + " " + payload);
    }
    return sent;
}

void SocNode::show_card(HudLayer layer, HudCard card) {
    if (display_ == nullptr) return;
    // Every card crosses the host's boundary, even in-process: a card that
    // does not serialize is refused (and logged), not drawn. That keeps the
    // in-process path honest -- the real host would only ever see the bytes.
    CardFrame frame;
    frame.layer = layer;
    frame.card = std::move(card);
    std::vector<std::uint8_t> bytes;
    std::string error;
    if (!encode_card_frame(frame, bytes, error)) {
        host_->note_card_refused();
        if (log_) log_(now_, "SoC", "界面被拒绝：" + error);
        return;
    }
    CardFrame decoded;
    if (!decode_card_frame(bytes.data(), bytes.size(), decoded, error)) {
        host_->note_card_refused();
        if (log_) log_(now_, "SoC", "界面被拒绝（解码）：" + error);
        return;
    }
    host_->note_card();
    // Log the card when it changes, not on every redraw: an app with a loop
    // (the archery game) rebuilds its card ~20 times a second, and one log
    // line each turned the log into noise. A different name is a new screen.
    if (log_ && decoded.card.name != shown_card_) {
        shown_card_ = decoded.card.name;
        log_(now_, "SoC", "界面：" + decoded.card.name);
    }
    display_->set_card(now_, layer, std::move(decoded.card));
}

void SocNode::clear_card(HudLayer layer) {
    if (display_ != nullptr) display_->clear_card(layer);
}

void SocNode::release_focus() {
    // Only the app in front can give up the front, and giving it up is not the
    // same as being evicted: the entry goes back to the background (frozen,
    // memory intact) and its card stays. An unhosted app has no front entry,
    // so this is a no-op for it.
    if (current_app_ != nullptr && host_->foreground() == current_app_) {
        host_->focus(nullptr, now_);
        for (AppProcess* process : processes_) {
            if (!host_->camera_granted(process)) process->clear_camera_ring();
        }
    }
}

std::string SocNode::lookup_app(const std::string& url) const {
    if (app_network_v_ == nullptr) return {};
    const AppExchange* e = app_network_v_->lookup(url, now_);
    return e == nullptr ? std::string() : e->body;
}

bool SocNode::phone_route(const std::string& dest, NavRoute& out) const {
    if (phone_routes_ == nullptr || dest.empty()) return false;
    for (const link::NavRouteMsg& msg : *phone_routes_) {
        if (msg.dest != dest) continue;
        out = route_from_msg(msg);
        return true;
    }
    return false;
}

std::string SocNode::maps_route(const std::string& dest, const std::string& mode) {
    // The phone plans and drives: the hook starts its session, which offers
    // alternatives on the glasses and pushes the frames later. The reply is
    // what the phone said, to speak. No hook: no phone maps.
    if (!nav_.maps_route) return {};
    return nav_.maps_route(dest, mode);
}

void SocNode::start_navigation(const NavRoute& route) {
    if (nav_.start) nav_.start(route);
}

void SocNode::stop_navigation() {
    // Stop the MCU's guidance and, when a phone drives the maps, tell it to
    // stop its session too (or it keeps pushing fixes and reports an arrival).
    if (nav_.maps_stop) nav_.maps_stop();
    if (nav_.stop) nav_.stop();
}

bool SocNode::navigating() const { return nav_.active && nav_.active(); }

void SocNode::anchor_next_ask(float x, float y) {
    if (captions_.capture) pending_anchor_ = captions_.capture(x, y);
}

void SocNode::log(const std::string& text) {
    if (log_) {
        log_(now_, current_app_ != nullptr ? current_app_->name() : "SoC", text);
    }
}

void SocNode::deliver_reply(const AgentResponse& response) {
    if (backends_.mirror) {
        backends_.mirror(link::soc_response_frame(response));
    }
    SocApp* app = nullptr;
    auto it = askers_.find(response.event_id);
    if (it != askers_.end()) {
        app = it->second.app;
    }
    const Escalation tier = tiered_->tier_of(response.event_id);
    // A reply for an app that has left the front is not delivered: in the
    // process model the app was frozen or killed, and the host does not hold
    // its unfinished requests (docs/app-host.md §14). The answer still shows
    // as a caption, which is what the wearer needs anyway.
    const bool went_away = app != nullptr && host_->hosts(app) && !host_->callable(app);
    SocApp* previous = current_app_;
    current_app_ = app;
    auto frames = event_frames_.find(response.event_id);
    pinned_frame_ = frames != event_frames_.end() ? frames->second.now : nullptr;
    const bool handled = app != nullptr && !went_away && app->on_reply(response, tier, *this);
    pinned_frame_ = nullptr;
    current_app_ = previous;
    if (!handled) {
        // Answers scroll as captions on the MCU; a translation follows its text.
        const auto anchor = anchors_.find(response.event_id);
        const bool translation = translations_.count(response.event_id) != 0;
        if (captions_.show && display_ != nullptr && !response.is_error) {
            display_->record(now_, Core::soc, response.text.c_str());
            captions_.show(response.text.c_str(), translation,
                           anchor != anchors_.end() ? anchor->second : CaptionAnchor{});
        } else {
            show(response.text.c_str());
        }
        speak(response.text.c_str());
    }
    anchors_.erase(response.event_id);
    translations_.erase(response.event_id);
    last_busy_ = now_;
}

void SocNode::dispatch(const Trigger& trigger, const SceneResult* scene) {
    if (scene != nullptr) {
        local_llm_.set_scene(*scene);
    }
    bool handled = false;
    for (SocApp* app : apps_) {
        if (!app->wants(trigger)) {
            continue;
        }
        if (host_->hosts(app)) {
            // A hosted app is only dispatched while it is in front, and a
            // frozen process is never called (docs/app-host.md §8). A voice
            // trigger brings a background app forward only when it claims the
            // words -- otherwise every app that wants wake words would be
            // launched by "你好".
            if (host_->foreground() != app) {
                const bool launcher_wants = trigger.reason == TriggerReason::wake_word
                                                ? app->wants_utterance(utterance_)
                                                : true;
                if (!launcher_wants) continue;
                focus_app(app);
            }
            if (!host_->callable(app)) continue;
        }
        current_app_ = app;
        app->on_trigger(trigger, scene, *this);
        current_app_ = nullptr;
        handled = true;
    }
    if (!handled && log_) {
        log_(now_, "SoC", std::string("没有应用处理触发 ") + reason_name(trigger.reason) + "/" +
                             label_name(trigger.label));
    }
    last_busy_ = now_;
}

void SocNode::run_scene() {
    if (scene_job_.active) {
        if (now_ < scene_job_.done_at) {
            return;
        }
        SceneResult scene = scene_model_.analyze(*scene_job_.frame);
        const Frame& frame = *scene_job_.frame;
        scene.motion = motion_;
        scene.ambient = ambient_;
        scene.motion.speed_kmh = backends_.phone_speed ? backends_.phone_speed() : -1.0f;
        scene.motion.activity = refine_activity(motion_.activity, scene.motion.speed_kmh);
        if (config_.read_qr && !frame.rgb.empty()) {
            const std::vector<QrCode> codes = read_qr(frame.rgb.data(), frame.width, frame.height);
            if (!codes.empty()) scene.qr = codes.front().text;
        }
        ++stats_.scenes;
        scene_job_.active = false;
        {
            const ScenePath p = classify_scene(scene);
            last_scene_path_ = std::string(domain_id(p.domain)) + "/" + scene_kind_info(p.kind).id + " (" + p.path() + ")";
            last_scene_at_ = now_;
        }
        if (log_) {
            std::string motion;
            if (scene.motion.activity != Activity::unknown) {
                motion = std::string("；运动：") + activity_zh(scene.motion.activity);
                if (scene.motion.speed_kmh >= 0) {
                    motion += " " + std::to_string(static_cast<int>(scene.motion.speed_kmh + 0.5f)) + " km/h";
                }
            }
            log_(now_, "SoC", "中模型：" + scene.caption +
                                 (scene.qr.empty() ? "" : "；二维码：" + scene.qr) + motion + "（帧 " +
                                 std::to_string(scene.frame_seq) + "）");
        }
        pinned_frame_ = scene_job_.frame;
        dispatch(scene_job_.trigger, &scene);
        pinned_frame_ = nullptr;
        return;
    }
    if (triggers_.empty() || now_ < triggers_.front().ready_at) {
        return;
    }
    const Trigger trigger = triggers_.front().trigger;
    bool scene_needed = false;
    for (SocApp* app : apps_) {
        scene_needed = scene_needed || (app->wants(trigger) && app->needs_scene_for(trigger, utterance_));
    }
    if (!scene_needed) {
        triggers_.pop_front();
        dispatch(trigger, nullptr);
        return;
    }
    // A fresh frame from after wake-up: the trigger frame itself lived only
    // in the MCU's view; the scene may have moved during boot.
    while (!frames_.empty() && frames_.front()->t < active_since_) {
        frames_.pop_front();
    }
    if (frames_.empty()) {
        return;
    }
    // A steady frame: the newest captured while the head was not turning
    // fast (gyro metadata). If all are blurred, wait up to 400 ms for one.
    FramePtr pick;
    std::size_t blurred = 0;
    for (auto it = frames_.rbegin(); it != frames_.rend(); ++it) {
        if ((*it)->gyro_rate <= kBlurGyroRate) {
            pick = *it;
            break;
        }
        ++blurred;
    }
    if (!pick) {
        if (!blur_waiting_) {
            blur_waiting_ = true;
            blur_wait_since_ = now_;
        }
        if (now_ - blur_wait_since_ < 400) {
            return;
        }
        pick = *std::min_element(frames_.begin(), frames_.end(), [](const FramePtr& a, const FramePtr& b) {
            return a->gyro_rate < b->gyro_rate;
        });
    }
    blur_waiting_ = false;
    if (blurred > 0 && log_) {
        log_(now_, "SoC", "跳过 " + std::to_string(blurred) + " 个转头模糊帧，用稳定帧 " +
                             std::to_string(pick->seq));
    }
    triggers_.pop_front();
    scene_job_.active = true;
    scene_job_.trigger = trigger;
    scene_job_.frame = pick;
    frames_.clear();
    // The analyzers run side by side on their own units (detector on the NPU,
    // OCR on the GPU / CPU, QR decoding on the CPU): the slowest one counts.
    const SimTime latency = std::max<SimTime>(
        scene_model_.latency_ms(), config_.read_qr && qr_reader_available() ? config_.qr_ms : 0);
    scene_job_.done_at = now_ + latency;
    power_.add_burst(rail::kSoc, power_.profile().soc_infer_mw, latency);
}

bool SocNode::busy() const {
    // A hosted app's keep_awake lives in the host and counts only while it is
    // in front; the global deadline is what compiled-in apps still use.
    const SimTime held_awake = std::max(keep_awake_until_, host_->awake_until());
    return scene_job_.active || !triggers_.empty() || core_->state() != AgentState::idle ||
           events_.size() > 0 || now_ < held_awake || tiered_->local_busy();
}

void SocNode::tick(SimTime now) {
    now_ = now;
    IpcMessage message;
    while (ipc_.receive(Core::soc, now_, message)) {
        if (message.type == IpcType::motion) {
            motion_.activity = message.trigger.motion;
            motion_.confidence = message.trigger.score;
            continue;
        }
        if (message.type != IpcType::trigger) {
            continue;
        }
        if (message.trigger.motion != Activity::unknown) {
            motion_.activity = message.trigger.motion;
        }
        ambient_ = message.trigger.ambient;
        ++stats_.triggers;
        Pending pending;
        pending.trigger = message.trigger;
        pending.ready_at = message.trigger.reason == TriggerReason::wake_word ? now_ + config_.asr_ms
                                                                              : now_;
        if (triggers_.size() < 8) {
            triggers_.push_back(pending);
        }
        wake(now_, reason_name(message.trigger.reason));
        last_busy_ = now_;
    }

    if (power_state_ == SocPower::booting && now_ >= ready_at_) {
        set_power(SocPower::active);
        active_since_ = now_;
        last_busy_ = now_;
        camera_.set_soc_stream(true);
        IpcMessage awake;
        awake.type = IpcType::awake_notice;
        ipc_.send(Core::soc, awake, now_);
        if (log_) {
            log_(now_, "SoC", "就绪，打开 CSI 接收全分辨率帧");
        }
        // ASR runs once the SoC is up.
        for (Pending& pending : triggers_) {
            if (pending.trigger.reason == TriggerReason::wake_word) {
                pending.ready_at = now_ + config_.asr_ms;
            }
        }
    }
    if (backends_.pump) {
        backends_.pump();  // The link stays associated (Wi-Fi wake) even asleep.
    }
    notify_->tick(now_);
    if (bt_until_ != 0 && power_state_ != SocPower::active && power_state_ != SocPower::booting) {
        ++stats_.bt_awake_ms;  // tick runs once per simulated millisecond
    }
    if (bt_until_ != 0 && now_ >= bt_until_) {
        bt_until_ = 0;
        if (power_state_ != SocPower::active && power_state_ != SocPower::booting) set_power(power_state_);
    }
    if (power_state_ != SocPower::active) {
        return;
    }
    ++stats_.awake_ms;
    sensors_.tick(now_);  // the SoC's own sensors, on only while awake
    if (config_.vlm_watch && backends_.local_model != nullptr && last_frame_ &&
        now_ - last_watch_ >= config_.vlm_watch_period_ms) {
        tiered_->watch_encode(last_frame_->seq);
        last_watch_ = now_;
    }
    run_scene();
    // Apps with a loop of their own (a game, an animation) advance here, every
    // tick while the SoC is awake. Default on_tick does nothing, so apps without
    // a loop are unaffected.
    //
    // A hosted app is asked at tick_hz, not at the simulator's 1 kHz: the host
    // owns the cadence (docs/app-host.md §7.1), so an app cannot make the
    // device busy by looping as fast as it is called. A frozen app is never
    // asked -- its only wake-up is on_resume.
    for (SocApp* app : apps_) {
        if (!host_->tick_due(app, now_)) continue;
        // current_app_ is what makes the context's capability checks
        // (camera_frame, ambient_light) answer for the app being called.
        current_app_ = app;
        app->on_tick(now_, *this);
        current_app_ = nullptr;
        host_->note_tick(app, now_);
    }
    core_->tick(static_cast<std::uint32_t>(now_));
    if (busy()) {
        last_busy_ = now_;
    } else if (now_ - last_busy_ >= config_.idle_timeout_ms) {
        camera_.set_soc_stream(false);
        frames_.clear();
        set_power(SocPower::sleeping);
        IpcMessage sleep;
        sleep.type = IpcType::sleep_notice;
        ipc_.send(Core::soc, sleep, now_);
        if (log_) {
            log_(now_, "SoC", "空闲 " + std::to_string(config_.idle_timeout_ms) + " ms，进入休眠");
        }
    }
}

}  // namespace agent::glasses
