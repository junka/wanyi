#include "sample_apps.hpp"

#include "actions.hpp"

#include <cstdio>
#include <cstring>
#include "glasses_simulator.hpp"
#include "imu.hpp"
#include "scene_taxonomy.hpp"

namespace agent::glasses {

// An action waiting for the wearer's confirmation (a payment code, a link):
// nothing leaves the glasses until a second tap or "确认" within the window.
struct PendingAction {
    static constexpr SimTime kWindowMs = 8000;
    GlassesAction action = GlassesAction::none;
    std::string payload;
    SimTime expires = 0;
    bool active(SimTime now) const { return action != GlassesAction::none && now < expires; }
    void clear() { action = GlassesAction::none; payload.clear(); }
    // The last text read or translated, so the same sign is not handled
    // twice in a row by different entry points (gaze, MCU text, tap).
    std::string last_text;
    SimTime last_text_at = 0;
};

namespace {

// --- MCU skills (bounded, no heap) -----------------------------------------

class LabelSkill final : public McuSkill {
public:
    // min_height: with boxes (a detector), only a detection at least this
    // tall (thousandths of the frame) counts: someone close, not a crowd.
    LabelSkill(const char* name, Label label, std::uint8_t min_score, Debouncer debouncer,
               const char* instant_text = nullptr, std::uint16_t min_height = 0)
        : name_(name), label_(label), min_score_(min_score), debouncer_(debouncer),
          instant_text_(instant_text), min_height_(min_height) {}

    const char* name() const override { return name_; }

    bool on_perception(const PerceptionResult& result, McuContext& ctx, Trigger& wake) override {
        if (result.label != label_ || result.score < min_score_) {
            return false;
        }
        if (min_height_ > 0 && result.box_count > 0) {
            bool close = false;
            for (std::size_t i = 0; i < result.box_count; ++i) {
                const PerceptionBox& b = result.boxes[i];
                close = close || (b.label == label_ && b.y1 - b.y0 >= min_height_);
            }
            if (!close) {
                return false;
            }
        }
        if (!debouncer_.hit(ctx.now())) {
            return false;
        }
        if (instant_text_ != nullptr) {
            // React before the SoC is even awake.
            ctx.show(instant_text_);
            ctx.haptic();
        }
        wake.label = label_;
        wake.score = result.score;
        return true;
    }

private:
    const char* name_;
    Label label_;
    std::uint8_t min_score_;
    Debouncer debouncer_;
    const char* instant_text_;
    std::uint16_t min_height_;
};

class SensorSkill final : public McuSkill {
public:
    SensorSkill(const char* name, SensorKind kind, TriggerReason reason, const char* detail)
        : name_(name), kind_(kind), reason_(reason), detail_(detail) {}
    const char* name() const override { return name_; }
    bool on_sensor(const SensorEvent& event, McuContext&, Trigger& wake) override {
        if (event.kind != kind_) {
            return false;
        }
        wake.reason = reason_;
        wake.set_detail(detail_);
        return true;
    }

private:
    const char* name_;
    SensorKind kind_;
    TriggerReason reason_;
    const char* detail_;
};

// Horn, siren, bike bell: warn at once on the MCU (the car may be outside
// the camera's view), then let the SoC say where it came from.
class SoundSkill final : public McuSkill {
public:
    const char* name() const override { return "声音提醒"; }
    bool on_sensor(const SensorEvent& event, McuContext& ctx, Trigger& wake) override {
        const auto type = static_cast<SoundType>(event.code);
        if (event.kind != SensorKind::sound || !is_warning_sound(type) || !debouncer_.hit(ctx.now())) {
            return false;
        }
        const auto dir = static_cast<SoundDir>(event.dir);
        const std::string text = std::string("⚠ ") + sound_dir_zh(dir) + sound_type_zh(type);
        ctx.show(text.c_str());
        ctx.haptic();
        wake.reason = TriggerReason::sensor;
        wake.label = Label::hazard;
        const std::string detail = std::string("sound ") + sound_type_id(type) + " " +
                                   std::to_string(event.dir);
        wake.set_detail(detail.c_str());
        return true;
    }

private:
    Debouncer debouncer_{1, 0, 3000};  // one alert per 3 s
};

// Looking at something (head still, pitched down): let the SoC read it.
class GazeSkill final : public McuSkill {
public:
    const char* name() const override { return "注视"; }
    bool on_sensor(const SensorEvent& event, McuContext&, Trigger& wake) override {
        if (event.kind != SensorKind::gaze) return false;
        wake.reason = TriggerReason::sensor;
        wake.set_detail("gaze");
        return true;
    }
};

// --- SoC apps ----------------------------------------------------------------

// Carries out a decided action; shared by the tap and voice entry points.
void run_action(const ActionDecision& d, PendingAction& pending, SocContext& ctx) {
    if (!d.missing.empty()) {
        ctx.show(d.missing);
        ctx.speak(d.missing);
        return;
    }
    const bool text_action = d.action == GlassesAction::translate || d.action == GlassesAction::read_text;
    if (text_action && d.payload == pending.last_text && ctx.now() - pending.last_text_at < 15000) {
        ctx.log("同一段文字 15 秒内已处理过，跳过：" + d.payload);
        return;
    }
    if (text_action) {
        pending.last_text = d.payload;
        pending.last_text_at = ctx.now();
    }
    ctx.log(std::string("动作 ") + action_name(d.action) + "（" + d.why + "）");
    switch (d.action) {
        case GlassesAction::none:
            return;
        case GlassesAction::hazard_alert:
            ctx.show("⚠ " + d.payload);
            ctx.speak(d.payload);
            return;
        case GlassesAction::scan_pay:
        case GlassesAction::open_link: {
            QrCode code;
            code.text = d.payload;
            code.kind = classify_qr(d.payload);
            const std::string what = describe_qr(code);
            const bool pay = d.action == GlassesAction::scan_pay;
            ctx.show(what + (pay ? "，再轻触确认付款" : "，再轻触在手机打开"));
            ctx.speak(pay ? "看到" + what + "，再轻触或说确认来付款"
                          : "二维码是 " + what + "，再轻触或说确认在手机上打开");
            pending.action = d.action;
            pending.payload = d.payload;
            pending.expires = ctx.now() + PendingAction::kWindowMs;
            ctx.keep_awake(PendingAction::kWindowMs);
            return;
        }
        case GlassesAction::translate:
            // Short text: the SoC's VLM translates with the frame and the OCR
            // text as a hint; long text or no real model: phone or cloud.
            if (ctx.local_vision_model() && d.payload.size() <= 90) {
                ctx.ask("[翻译] " + d.payload, Escalation::local);
            } else {
                ctx.ask("翻译成中文：" + d.payload);
            }
            return;
        case GlassesAction::read_text:
            ctx.show(d.payload);
            ctx.speak("上面写着：" + d.payload);
            return;
        case GlassesAction::describe:
            ctx.ask("[场景] 我看到了什么？", Escalation::local);
            return;
    }
}

// Confirms the pending action: the phone carries it out.
void confirm(PendingAction& pending, SocContext& ctx) {
    const bool pay = pending.action == GlassesAction::scan_pay;
    if (ctx.hand_off(pay ? "pay" : "open_link", pending.payload)) {
        ctx.show(pay ? "已发到手机，请在支付 App 里完成付款" : "已在手机上打开");
        ctx.speak(pay ? "已发到手机，请在手机上完成付款" : "已在手机上打开");
    } else {
        ctx.show("手机未连接");
        ctx.speak("手机没有连接，无法继续");
    }
    pending.clear();
}

class VoiceAssistant final : public SocApp {
public:
    explicit VoiceAssistant(PendingAction& pending) : pending_(pending) {}
    const char* name() const override { return "语音助手"; }
    bool wants(const Trigger& t) const override { return t.reason == TriggerReason::wake_word; }
    // A command about what is in view ("扫一下", "翻译一下") needs the scene.
    bool needs_scene_for(const Trigger&, const std::string& utterance) const override {
        return intent_of(utterance) != GlassesAction::none;
    }
    void on_trigger(const Trigger&, const SceneResult* scene, SocContext& ctx) override {
        const std::string said = ctx.take_utterance();
        if (said.empty()) {
            ctx.show("我在，请说");
            ctx.keep_awake(5000);
            return;
        }
        ctx.log("听到：" + said);
        if (pending_.active(ctx.now()) && said.find("确认") != std::string::npos) {
            confirm(pending_, ctx);
            return;
        }
        if (scene != nullptr) {
            const ActionDecision d = decide_action(*scene, said);
            if (d.action != GlassesAction::none || !d.missing.empty()) {
                run_action(d, pending_, ctx);
                return;
            }
        }
        ctx.ask(said);
    }

private:
    PendingAction& pending_;
};

class PersonReminder final : public SocApp {
public:
    const char* name() const override { return "熟人提醒"; }
    bool wants(const Trigger& t) const override {
        return t.reason == TriggerReason::perception && t.label == Label::person;
    }
    void on_trigger(const Trigger&, const SceneResult* scene, SocContext& ctx) override {
        if (scene == nullptr || scene->label != Label::person) {
            ctx.log("人已离开画面");
            return;
        }
        if (scene->name.empty()) {
            ctx.log("不认识的人，不打扰");
            return;
        }
        ctx.show(scene->name);
        // The phone's agent has the user's memory and calendar.
        ctx.ask("[场景] 前方是" + scene->name + "，我需要记得关于他的什么？", Escalation::phone);
    }
    bool on_reply(const AgentResponse& response, Escalation, SocContext& ctx) override {
        ctx.show(response.text.c_str());  // Quiet: display only, no speech.
        return true;
    }
};

// Text noticed by the MCU: Chinese is shown, foreign text translated, a
// brand name in Latin letters left alone.
class TextTranslator final : public SocApp {
public:
    explicit TextTranslator(PendingAction& pending) : pending_(pending) {}
    const char* name() const override { return "文字翻译"; }
    bool wants(const Trigger& t) const override {
        return t.reason == TriggerReason::perception && t.label == Label::text;
    }
    void on_trigger(const Trigger&, const SceneResult* scene, SocContext& ctx) override {
        if (scene == nullptr || scene->text.empty()) {
            return;
        }
        if (text_script(scene->text) == TextScript::foreign) {
            ActionDecision d;
            d.action = GlassesAction::translate;
            d.payload = scene->text;
            d.why = "OCR：外文";
            run_action(d, pending_, ctx);
            return;
        }
        ctx.show(scene->text);
    }

private:
    PendingAction& pending_;
};

class HazardNarrator final : public SocApp {
public:
    const char* name() const override { return "危险提醒"; }
    bool wants(const Trigger& t) const override {
        return t.reason == TriggerReason::perception && t.label == Label::hazard;
    }
    void on_trigger(const Trigger&, const SceneResult* scene, SocContext& ctx) override {
        ctx.speak(scene != nullptr ? scene->caption : "注意前方");
    }
};

// A warning sound: where it came from, spoken (the MCU already buzzed).
class SoundAlert final : public SocApp {
public:
    const char* name() const override { return "声音提醒"; }
    bool wants(const Trigger& t) const override {
        return t.reason == TriggerReason::sensor && std::strncmp(t.detail, "sound ", 6) == 0;
    }
    void on_trigger(const Trigger& t, const SceneResult*, SocContext& ctx) override {
        char type_id[16] = {};
        int dir = 0;
        std::sscanf(t.detail, "sound %15s %d", type_id, &dir);
        SoundType type = SoundType::horn;
        parse_sound_type(type_id, type);
        const char* where = sound_dir_zh(static_cast<SoundDir>(dir));
        ctx.speak(std::string("注意，") + (where[0] != '\0' ? where : "附近") + "有" + sound_type_zh(type) + "声");
    }
};

// Looking at something: read or translate text in view, quietly skip
// anything else (never pay: that needs an explicit tap or "扫一下").
class GazeReader final : public SocApp {
public:
    explicit GazeReader(PendingAction& pending) : pending_(pending) {}
    const char* name() const override { return "注视读字"; }
    bool wants(const Trigger& t) const override {
        return t.reason == TriggerReason::sensor && std::strcmp(t.detail, "gaze") == 0;
    }
    bool needs_scene(const Trigger&) const override { return true; }
    void on_trigger(const Trigger&, const SceneResult* scene, SocContext& ctx) override {
        if (scene == nullptr) return;
        const ActionDecision d = decide_action(*scene, "");
        if (d.action == GlassesAction::read_text || d.action == GlassesAction::translate) {
            run_action(d, pending_, ctx);
        } else {
            ctx.log("注视：画面里没有可读的文字，不打扰（" + d.path + "）");
        }
    }

private:
    PendingAction& pending_;
};

class FallResponder final : public SocApp {
public:
    const char* name() const override { return "跌倒求助"; }
    bool wants(const Trigger& t) const override {
        return t.reason == TriggerReason::sensor && std::strcmp(t.detail, "fall") == 0;
    }
    void on_trigger(const Trigger&, const SceneResult*, SocContext& ctx) override {
        ctx.speak("检测到跌倒，正在通知紧急联系人");
        ctx.ask("[紧急] 眼镜检测到用户可能跌倒，请通知紧急联系人并告诉我结果", Escalation::phone);
        ctx.keep_awake(10000);
    }
};

// Touch: classify the scene (domain -> kind, scene_taxonomy.hpp) and act on
// its kind, or confirm a pending payment / link. When the rules are unsure
// and a real VLM runs on the SoC, it is asked step by step on the same
// frame: the domain, then the kind within it, then the task itself; each
// step is a short fixed prompt after the image, so the image is computed
// once.
class LookAround final : public SocApp {
public:
    explicit LookAround(PendingAction& pending) : pending_(pending) {}
    const char* name() const override { return "看一看"; }
    bool wants(const Trigger& t) const override { return t.reason == TriggerReason::touch; }
    // A confirming tap needs no new scene.
    bool needs_scene(const Trigger&) const override { return pending_.action == GlassesAction::none; }
    void on_trigger(const Trigger&, const SceneResult* scene, SocContext& ctx) override {
        if (pending_.active(ctx.now())) {
            confirm(pending_, ctx);
            return;
        }
        pending_.clear();
        refine_ = Refine{};
        if (scene == nullptr) {
            ctx.ask("[场景] 我看到了什么？", Escalation::local);  // the window had expired
            return;
        }
        const ActionDecision d = decide_action(*scene, "");
        if (d.refine && ctx.local_vision_model()) {
            refine_.active = true;
            refine_.scene = *scene;
            const ScenePath p = classify_scene(*scene);
            if (p.next == ScenePath::Next::vlm_kind) {
                // The domain is known (e.g. from ambient sound): only the kind.
                refine_.domain = p.domain;
                ctx.log("场景：" + d.path + "（" + p.why + "），请图文模型判断小类");
                refine_.event = ctx.ask(std::string("[分类] 小类 ") + domain_id(p.domain), Escalation::local);
                return;
            }
            ctx.log("场景：" + d.path + "，规则不确定，请图文模型判断大类");
            refine_.event = ctx.ask("[分类] 大类", Escalation::local);
            return;
        }
        ctx.log("场景：" + d.path);
        run_action(d, pending_, ctx);
    }
    bool on_reply(const AgentResponse& response, Escalation, SocContext& ctx) override {
        if (!refine_.active || response.event_id != refine_.event) {
            return false;  // the final task's answer: shown and spoken
        }
        const std::string reply = response.text.c_str();
        if (refine_.domain == SceneDomain::unknown) {
            SceneDomain domain = SceneDomain::unknown;
            if (!parse_domain(json_enum_value(reply, "domain"), domain)) {
                ctx.log("图文模型没给出大类：" + reply);
                finish(classify_scene(refine_.scene), ctx);
                return true;
            }
            refine_.domain = domain;
            const ScenePath p = classify_scene(refine_.scene, domain);
            ctx.log(std::string("图文模型：大类 ") + domain_zh(domain));
            if (p.next == ScenePath::Next::vlm_kind) {
                refine_.event = ctx.ask(std::string("[分类] 小类 ") + domain_id(domain), Escalation::local);
                return true;
            }
            finish(p, ctx);
            return true;
        }
        SceneKind kind = SceneKind::unknown;
        parse_kind(json_enum_value(reply, "kind"), kind);
        ctx.log(std::string("图文模型：小类 ") + scene_kind_info(kind).zh);
        finish(classify_scene(refine_.scene, refine_.domain, kind), ctx);
        return true;
    }

private:
    struct Refine {
        bool active = false;
        SceneResult scene;
        SceneDomain domain = SceneDomain::unknown;
        std::uint32_t event = 0;
    };
    void finish(const ScenePath& p, SocContext& ctx) {
        ActionDecision d = action_for(p, refine_.scene);
        const char* src = p.kind_source == SceneSource::vlm     ? "图文模型"
                          : p.domain_source == SceneSource::vlm ? "图文模型 + 规则"
                                                                : "规则";
        ctx.log("场景：" + p.path() + "（" + src + "）");
        refine_.active = false;
        run_action(d, pending_, ctx);
    }

    PendingAction& pending_;
    Refine refine_;
};

}  // namespace

SampleApps SampleApps::create() {
    SampleApps apps;
    // Someone close enough to greet (box >= 30% of the frame height), not
    // every passer-by in a crowd.
    apps.skills.push_back(std::make_unique<LabelSkill>("熟人检测", Label::person, 70,
                                                       Debouncer(2, 2500, 15000), nullptr, 300));
    apps.skills.push_back(std::make_unique<LabelSkill>("文字检测", Label::text, 70,
                                                       Debouncer(2, 2500, 20000)));
    apps.skills.push_back(std::make_unique<LabelSkill>("危险检测", Label::hazard, 60,
                                                       Debouncer(1, 0, 5000), "⚠ 注意前方"));
    apps.skills.push_back(std::make_unique<SensorSkill>("跌倒检测", SensorKind::fall,
                                                        TriggerReason::sensor, "fall"));
    apps.skills.push_back(std::make_unique<SensorSkill>("轻触", SensorKind::touch,
                                                        TriggerReason::touch, "tap"));
    apps.skills.push_back(std::make_unique<SoundSkill>());
    apps.skills.push_back(std::make_unique<GazeSkill>());
    apps.pending = std::make_shared<PendingAction>();
    apps.apps.push_back(std::make_unique<VoiceAssistant>(*apps.pending));
    apps.apps.push_back(std::make_unique<PersonReminder>());
    apps.apps.push_back(std::make_unique<TextTranslator>(*apps.pending));
    apps.apps.push_back(std::make_unique<HazardNarrator>());
    apps.apps.push_back(std::make_unique<FallResponder>());
    apps.apps.push_back(std::make_unique<SoundAlert>());
    apps.apps.push_back(std::make_unique<GazeReader>(*apps.pending));
    apps.apps.push_back(std::make_unique<LookAround>(*apps.pending));
    return apps;
}

void SampleApps::install(GlassesSimulator& sim) {
    for (auto& skill : skills) {
        sim.add_skill(skill.get());
    }
    for (auto& app : apps) {
        sim.add_app(app.get());
    }
}

}  // namespace agent::glasses
