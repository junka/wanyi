#include "sample_apps.hpp"

#include "actions.hpp"
#include "archery_game.hpp"

#include <cstdio>
#include <cstring>
#include "glasses_simulator.hpp"
#include "imu.hpp"
#include "mini_json.hpp"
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
    // Ordering from a table code: the menu on the glasses until ordered or closed.
    struct Menu {
        bool active = false;
        bool confirming = false;  // the order summary is up
        MenuView view;
    } menu;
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
        // The touchpad: tap, or a swipe forward / back (SensorEvent::code).
        if (event.kind == SensorKind::touch && event.code != 0) {
            wake.set_detail(event.code == 1 ? "swipe_fwd" : "swipe_back");
        } else {
            wake.set_detail(detail_);
        }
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
// --- ordering from a table code ----------------------------------------------

// The menu behind a table code, from the phone's recorded traffic
// (network.jsonl, app_network.hpp): on a product the phone fetches it from
// the ordering service; here the session supplies the answer. Without one
// the app says so — there is no built-in menu any more.
bool menu_from_phone(const std::string& code, SocContext& ctx, MenuView& v) {
    v = MenuView{};
    std::size_t start = code.find("://");
    start = start == std::string::npos ? 0 : start + 3;
    const std::size_t end = code.find_first_of("?/", start);
    v.shop = code.substr(start, end == std::string::npos ? std::string::npos : end - start);
    if (v.shop.empty() || v.shop.find('.') != std::string::npos) v.shop = "本店";
    const std::size_t t = code.find("table=");
    if (t != std::string::npos) v.table = code.substr(t + 6, code.find('&', t) - (t + 6)) + " 号桌";
    //   {"shop":"外婆家","table":"12 号桌","items":[["茶香鸡",48],["米饭",3]]}
    const std::string body = ctx.lookup_app(code);
    if (body.empty()) return false;
    claude::json::Value root;
    std::string why;
    if (!claude::json::parse(body, root, why)) return false;
    if (const claude::json::Value* shop = root.get("shop")) v.shop = shop->str();
    if (const claude::json::Value* table = root.get("table")) v.table = table->str();
    const claude::json::Value* items = root.get("items");
    if (items == nullptr || items->kind != claude::json::Value::Kind::array) return false;
    for (const claude::json::Value& e : items->array) {
        if (e.kind != claude::json::Value::Kind::array || e.array.size() < 2) continue;
        const int price = e.array[1].kind == claude::json::Value::Kind::number
                              ? static_cast<int>(e.array[1].number)
                              : 0;
        v.items.push_back({e.array[0].str(), price});
    }
    return !v.items.empty();  // an empty menu is no menu
}

void show_menu(PendingAction& p, SocContext& ctx) {
    ctx.show_card(HudLayer::app, p.menu.confirming ? order_card(p.menu.view) : menu_card(p.menu.view));
    ctx.keep_awake(15000);
}

int menu_total(const MenuView& v, int* count = nullptr) {
    int total = 0, n = 0;
    for (const MenuItem& i : v.items) {
        total += i.price * i.count;
        n += i.count;
    }
    if (count != nullptr) *count = n;
    return total;
}

void close_menu(PendingAction& p, SocContext& ctx) {
    p.menu = PendingAction::Menu{};
    ctx.clear_card(HudLayer::app);
}

// The order to the phone, which submits it to the ordering service.
void place_order(PendingAction& p, SocContext& ctx) {
    int count = 0;
    const int total = menu_total(p.menu.view, &count);
    if (count == 0) {
        p.menu.confirming = false;
        show_menu(p, ctx);
        ctx.speak("还没有点菜");
        return;
    }
    std::string order = "{\"shop\":\"" + p.menu.view.shop + "\",\"table\":\"" + p.menu.view.table + "\",\"items\":[";
    bool first = true;
    for (const MenuItem& i : p.menu.view.items) {
        if (i.count == 0) continue;
        order += std::string(first ? "" : ",") + "[\"" + i.name + "\"," + std::to_string(i.count) + "," +
                 std::to_string(i.price) + "]";
        first = false;
    }
    order += "],\"total\":" + std::to_string(total) + "}";
    const bool sent = ctx.hand_off("order", order);
    close_menu(p, ctx);
    if (sent) {
        ctx.show_card(HudLayer::alert, done_card("已下单 " + std::to_string(count) + " 份 · ¥" + std::to_string(total),
                                                 "已交给手机提交，结账时在手机上付款"));
        ctx.speak("已下单，共" + std::to_string(total) + "元");
    } else {
        ctx.show("手机未连接，无法下单");
        ctx.speak("手机没有连接，无法下单");
    }
}

// Voice while the menu is up; false when the words were not for the menu.
bool menu_voice(PendingAction& p, const std::string& said, SocContext& ctx) {
    if (!p.menu.active) return false;
    const auto has = [&said](const char* w) { return said.find(w) != std::string::npos; };
    if (has("退出") || has("关闭菜单") || has("不点了")) {
        close_menu(p, ctx);
        ctx.speak("已关闭菜单");
        return true;
    }
    if (p.menu.confirming && (has("确认") || has("好的") || has("下单吧"))) {
        place_order(p, ctx);
        return true;
    }
    if (has("返回") || has("继续点")) {
        p.menu.confirming = false;
        show_menu(p, ctx);
        return true;
    }
    if (has("下单") || has("结账") || has("好了") || has("就这些")) {
        p.menu.confirming = true;
        show_menu(p, ctx);
        ctx.speak("共" + std::to_string(menu_total(p.menu.view)) + "元，说确认下单");
        return true;
    }
    if (has("清空")) {
        for (MenuItem& i : p.menu.view.items) i.count = 0;
        show_menu(p, ctx);
        return true;
    }
    // "来两份西湖醋鱼" / "加一个米饭" / "西湖醋鱼不要了"
    for (std::size_t k = 0; k < p.menu.view.items.size(); ++k) {
        MenuItem& item = p.menu.view.items[k];
        if (!has(item.name.c_str())) continue;
        if (has("不要") || has("减")) {
            item.count = std::max(0, item.count - 1);
        } else {
            int n = 1;
            static const char* const kNums[] = {"一", "两", "三", "四", "五"};
            for (int d = 0; d < 5; ++d) {
                if (has((std::string(kNums[d]) + "份").c_str()) || has((std::string(kNums[d]) + "个").c_str()) ||
                    has((std::string(kNums[d]) + "碗").c_str()) || has((std::string(kNums[d]) + "杯").c_str())) {
                    n = d + 1;
                }
            }
            item.count += n;
        }
        p.menu.view.cursor = static_cast<int>(k);
        p.menu.confirming = false;
        show_menu(p, ctx);
        return true;
    }
    return false;
}

// Touchpad while the menu is up: swipe to move, tap to add one (or, on the
// summary, to order).
void menu_touch(PendingAction& p, const std::string& gesture, SocContext& ctx) {
    MenuView& v = p.menu.view;
    const int n = static_cast<int>(v.items.size());
    if (p.menu.confirming) {
        if (gesture == "tap") {
            place_order(p, ctx);
        } else {
            p.menu.confirming = false;  // a swipe goes back to the list
            show_menu(p, ctx);
        }
        return;
    }
    if (gesture == "swipe_fwd") {
        v.cursor = (v.cursor + 1) % n;
    } else if (gesture == "swipe_back") {
        v.cursor = (v.cursor + n - 1) % n;
    } else {
        ++v.items[static_cast<std::size_t>(v.cursor)].count;
        ctx.log("点菜：" + v.items[static_cast<std::size_t>(v.cursor)].name + " +1");
    }
    show_menu(p, ctx);
}

// --- navigation ---------------------------------------------------------------

// "导航到星巴克" / "带我去外滩" / "去南京东路怎么走"; empty when not a request.
std::string nav_destination(const std::string& said) {
    for (const char* lead : {"导航到", "导航去", "带我去", "带我到"}) {
        const std::size_t at = said.find(lead);
        if (at != std::string::npos) {
            std::string dest = said.substr(at + std::strlen(lead));
            for (const char* tail : {"。", "吧", "怎么走"}) {
                const std::size_t t = dest.find(tail);
                if (t != std::string::npos) dest = dest.substr(0, t);
            }
            return dest;
        }
    }
    const std::size_t how = said.find("怎么走");
    if (how != std::string::npos && said.rfind("去", how) != std::string::npos) {
        const std::size_t go = said.rfind("去", how);
        return said.substr(go + 3, how - go - 3);
    }
    return {};
}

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
            PayView view;
            view.what = what;
            view.link = !pay;
            view.seconds_left = view.seconds_total = static_cast<int>(PendingAction::kWindowMs / 1000);
            ctx.show(what + (pay ? "，再轻触确认付款" : "，再轻触在手机打开"));  // the log line
            ctx.show_card(HudLayer::alert, pay_card(view));
            ctx.speak(pay ? "看到" + what + "，再轻触或说确认来付款"
                          : "二维码是 " + what + "，再轻触或说确认在手机上打开");
            pending.action = d.action;
            pending.payload = d.payload;
            pending.expires = ctx.now() + PendingAction::kWindowMs;
            ctx.keep_awake(PendingAction::kWindowMs);
            return;
        }
        case GlassesAction::order_menu: {
            MenuView view;
            if (!menu_from_phone(d.payload, ctx, view)) {
                // No recorded answer for this code: say so, do not invent one.
                ctx.show("这台手机上还没有这家店的菜单");
                ctx.speak("找不到这家店的菜单");
                return;
            }
            pending.menu = PendingAction::Menu{};
            pending.menu.active = true;
            pending.menu.view = std::move(view);
            show_menu(pending, ctx);
            ctx.speak("已打开" + pending.menu.view.shop + "的菜单，前后滑动选菜，轻触加一份，说下单");
            return;
        }
        case GlassesAction::translate:
            // The answer will follow the sign it translates.
            if (d.anchored) ctx.anchor_next_ask(d.anchor_x, d.anchor_y);
            // Short text: the SoC's VLM translates with the frame and the OCR
            // text as a hint; long text or no real model: phone or cloud.
            if (ctx.can_see_locally(VlmTask::translate) && d.payload.size() <= 90) {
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
        ctx.show_card(HudLayer::alert, pay ? done_card("已发到手机", "请在支付 App 里输入金额并完成付款")
                                           : done_card("已在手机上打开", ""));
        ctx.speak(pay ? "已发到手机，请在手机上完成付款" : "已在手机上打开");
    } else {
        ctx.clear_card(HudLayer::alert);
        ctx.show("手机未连接");
        ctx.speak("手机没有连接，无法继续");
    }
    pending.clear();
}

// Running by voice: the workout itself runs on the phone; what shows behind
// the numbers while following a route is the MCU's.
bool run_voice(const std::string& said, SocContext& ctx) {
    const auto has = [&said](const char* w) { return said.find(w) != std::string::npos; };
    const char* command = nullptr;
    const char* reply = nullptr;
    if (has("开始跑步") || has("开始跑") || has("记录跑步")) command = "start", reply = "开始跑步，加油";
    else if (has("暂停跑步")) command = "pause", reply = "已暂停";
    else if (has("继续跑步")) command = "resume", reply = "继续";
    else if (has("结束跑步") || has("停止跑步") || has("跑完了")) command = "end", reply = "跑步结束";
    if (command != nullptr) {
        if (ctx.workout_command(command)) ctx.speak(reply);
        else ctx.speak("手机没有连接，无法记录跑步");
        return true;
    }
    const bool show = has("显示") || has("只看") || has("切换");
    const bool running = ctx.working_out() || has("跑步");
    if (!running) return false;
    if (has("只看数据") || has("只显示数据") || has("关掉地图") || has("不要地图") || has("关掉导航")) {
        ctx.set_run_backdrop(link::RunBackdrop::data);
        ctx.speak("只显示跑步数据");
        return true;
    }
    if (show && has("地图")) {
        ctx.set_run_backdrop(link::RunBackdrop::map);
        ctx.speak("跑步时在背景显示地图");
        return true;
    }
    if (show && has("导航")) {
        ctx.set_run_backdrop(link::RunBackdrop::nav);
        ctx.speak("跑步时显示转向提示");
        return true;
    }
    return false;
}

class VoiceAssistant final : public SocApp {
public:
    explicit VoiceAssistant(PendingAction& pending) : pending_(pending) {}
    const char* name() const override { return "语音助手"; }
    bool wants(const Trigger& t) const override { return t.reason == TriggerReason::wake_word; }
    // A command about what is in view ("扫一下", "翻译一下") needs the scene.
    bool needs_scene_for(const Trigger&, const std::string& utterance) const override {
        return intent_of(utterance) != GlassesAction::none && !pending_.menu.active;
    }
    void on_trigger(const Trigger&, const SceneResult* scene, SocContext& ctx) override {
        // Claim the command. If words were said but another app already claimed
        // them (a game starting on "开始射箭"), stay out of the way rather than
        // answering "我在，请说" over it.
        const bool something_said = !ctx.utterance().empty();
        const std::string said = ctx.take_utterance();
        if (said.empty()) {
            if (something_said) return;  // claimed by another app: silent
            ctx.show("我在，请说");
            ctx.keep_awake(5000);
            return;
        }
        ctx.log("听到：" + said);
        if (menu_voice(pending_, said, ctx)) return;
        if (pending_.active(ctx.now()) && said.find("确认") != std::string::npos) {
            confirm(pending_, ctx);
            return;
        }
        if (said.find("结束导航") != std::string::npos || said.find("停止导航") != std::string::npos ||
            said.find("取消导航") != std::string::npos) {
            ctx.stop_navigation();
            ctx.speak("已结束导航");
            return;
        }
        if (run_voice(said, ctx)) return;
        const std::string dest = nav_destination(said);
        if (!dest.empty()) {
            // The phone runs the maps: the SoC asks it to plan and drive, and
            // the phone offers alternatives (nav_routes) and pushes the frames
            // the glasses decode. The reply is the phone's own line. This is a
            // product build's path (phone_maps on the phone).
            const std::string reply = ctx.maps_route(dest);
            if (!reply.empty()) {
                ctx.speak(reply);
                return;
            }
            // No phone maps: fall back to a route the session already has
            // (navigation.jsonl, phone_route). Without one there is nothing to
            // follow, so say so.
            NavRoute route;
            if (!ctx.phone_route(dest, route)) {
                ctx.show("手机上没有到" + dest + "的路线");
                ctx.speak("手机上找不到到" + dest + "的路线");
                return;
            }
            ctx.start_navigation(route);
            ctx.speak("开始导航到" + dest + "，全程" + std::to_string(route.total_meters()) + "米，先沿" +
                      (route.steps.empty() ? std::string("前方") : route.steps.front().street) + "直行");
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
            d.anchored = scene->text_at;  // the label follows the sign
            d.anchor_x = scene->text_x;
            d.anchor_y = scene->text_y;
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

// The road ahead (the MCU's road detector, after a debounce + cooldown). The
// glasses look at it on their own: vision_side (vision_policy.hpp) decides
// which tier can see the frame — the SoC's local vision model, else the phone
// over the link (which carries the frame) or the cloud model the SoC calls
// directly, in the preferred order; either remote side is the other's
// fallback. Cooldown keeps a walk down the same street from asking twice in a
// minute.
class RoadWatcher final : public SocApp {
public:
    const char* name() const override { return "前方道路"; }
    bool wants(const Trigger& t) const override {
        return t.reason == TriggerReason::perception && t.label == Label::road;
    }
    void on_trigger(const Trigger&, const SceneResult* scene, SocContext& ctx) override {
        if (scene != nullptr) {
            // The medium model's own view when the SoC has nothing better.
            const ScenePath p = classify_scene(*scene);
            ctx.log("前方道路：" + p.path() + "；" + scene->caption);
        }
        const char* question = "[道路] 前方道路的情况，一句话提醒我注意什么";
        switch (ctx.vision_side(VlmTask::road)) {
            case VisionSide::local:
                ctx.ask(question, Escalation::local);
                break;
            case VisionSide::phone:
                ctx.ask(question, Escalation::phone);
                break;
            case VisionSide::cloud:
                ctx.ask(question, Escalation::cloud);
                break;
            case VisionSide::none:
                ctx.log("前方没有可看路的模型（本地图文模型、手机和云端都不可用），只给了中模型的描述");
                break;
        }
        ctx.keep_awake(6000);
    }
    // A quiet reminder: shown as a caption, not spoken, so it does not
    // interrupt a conversation or a call.
    bool on_reply(const AgentResponse& response, Escalation, SocContext& ctx) override {
        if (!response.is_error) ctx.show(response.text.c_str());
        return true;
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
    // A confirming tap, a swipe, or a tap on the open menu needs no new scene.
    bool needs_scene(const Trigger& t) const override {
        return pending_.action == GlassesAction::none && !pending_.menu.active && std::strcmp(t.detail, "tap") == 0;
    }
    void on_trigger(const Trigger& t, const SceneResult* scene, SocContext& ctx) override {
        if (pending_.menu.active) {
            menu_touch(pending_, t.detail, ctx);
            return;
        }
        if (std::strcmp(t.detail, "tap") != 0) {
            ctx.log(std::string("触控 ") + t.detail + "：当前界面没有可翻动的内容");
            return;
        }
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
        if (d.refine && ctx.can_see_locally(VlmTask::classify_domain)) {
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
    // The road: wake the SoC for it, but sparingly (2 hits over 2.5 s, then
    // quiet for a minute) so a walk down one street is one look, not ten.
    apps.skills.push_back(std::make_unique<LabelSkill>("道路检测", Label::road, 65,
                                                       Debouncer(2, 2500, 60000)));
    apps.skills.push_back(std::make_unique<SensorSkill>("跌倒检测", SensorKind::fall,
                                                        TriggerReason::sensor, "fall"));
    apps.skills.push_back(std::make_unique<SensorSkill>("轻触", SensorKind::touch,
                                                        TriggerReason::touch, "tap"));
    apps.skills.push_back(std::make_unique<SoundSkill>());
    apps.skills.push_back(std::make_unique<GazeSkill>());
    apps.pending = std::make_shared<PendingAction>();
    // The AR archery mini-game: a demo of the SDK's head control (HeadInput)
    // and the app loop (on_tick). Starts on "开始射箭" / "打僵尸". Registered
    // before the voice assistant so it claims that command first (the assistant
    // then sees it claimed and stays out of the way).
    apps.apps.push_back(std::make_unique<ArcheryGame>());
    apps.apps.push_back(std::make_unique<VoiceAssistant>(*apps.pending));
    apps.apps.push_back(std::make_unique<PersonReminder>());
    apps.apps.push_back(std::make_unique<TextTranslator>(*apps.pending));
    apps.apps.push_back(std::make_unique<HazardNarrator>());
    apps.apps.push_back(std::make_unique<RoadWatcher>());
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
