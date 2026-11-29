#include "sample_apps.hpp"

#include "glasses_simulator.hpp"

namespace agent::glasses {
namespace {

bool has_latin(const std::string& text) {
    for (unsigned char c : text) {
        if ((c | 0x20) >= 'a' && (c | 0x20) <= 'z') return true;
    }
    return false;
}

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

// --- SoC apps ----------------------------------------------------------------

class VoiceAssistant final : public SocApp {
public:
    const char* name() const override { return "语音助手"; }
    bool wants(const Trigger& t) const override { return t.reason == TriggerReason::wake_word; }
    void on_trigger(const Trigger&, const SceneResult*, SocContext& ctx) override {
        const std::string said = ctx.take_utterance();
        if (said.empty()) {
            ctx.show("我在，请说");
            ctx.keep_awake(5000);
            return;
        }
        ctx.log("听到：" + said);
        ctx.ask(said);
    }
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

class TextTranslator final : public SocApp {
public:
    const char* name() const override { return "文字翻译"; }
    bool wants(const Trigger& t) const override {
        return t.reason == TriggerReason::perception && t.label == Label::text;
    }
    void on_trigger(const Trigger&, const SceneResult* scene, SocContext& ctx) override {
        if (scene == nullptr || scene->text.empty()) {
            return;
        }
        if (!has_latin(scene->text)) {
            ctx.show(scene->text);
            return;
        }
        ctx.ask("翻译成中文：" + scene->text);
    }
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

class FallResponder final : public SocApp {
public:
    const char* name() const override { return "跌倒求助"; }
    bool wants(const Trigger& t) const override { return t.reason == TriggerReason::sensor; }
    void on_trigger(const Trigger&, const SceneResult*, SocContext& ctx) override {
        ctx.speak("检测到跌倒，正在通知紧急联系人");
        ctx.ask("[紧急] 眼镜检测到用户可能跌倒，请通知紧急联系人并告诉我结果", Escalation::phone);
        ctx.keep_awake(10000);
    }
};

// Touch: describe what is in front; with text in view, read it (and have it
// translated when it is not Chinese).
class LookAround final : public SocApp {
public:
    const char* name() const override { return "看一看"; }
    bool wants(const Trigger& t) const override { return t.reason == TriggerReason::touch; }
    bool needs_scene(const Trigger&) const override { return true; }
    void on_trigger(const Trigger&, const SceneResult* scene, SocContext& ctx) override {
        if (scene != nullptr && !scene->text.empty()) {
            if (has_latin(scene->text)) {
                ctx.ask("翻译成中文：" + scene->text);
            } else {
                ctx.show(scene->text);
                ctx.speak("上面写着：" + scene->text);
            }
            return;
        }
        ctx.ask("[场景] 我看到了什么？", Escalation::local);
    }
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
    apps.apps.push_back(std::make_unique<VoiceAssistant>());
    apps.apps.push_back(std::make_unique<PersonReminder>());
    apps.apps.push_back(std::make_unique<TextTranslator>());
    apps.apps.push_back(std::make_unique<HazardNarrator>());
    apps.apps.push_back(std::make_unique<FallResponder>());
    apps.apps.push_back(std::make_unique<LookAround>());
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
