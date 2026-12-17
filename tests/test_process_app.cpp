// A minimal process-mode glasses app (docs/app-host.md §12, step 2), used by
// the app-host tests and as the worked example for the process model.
//
// It is a program, not a .so: it creates its SocApp and hands it to
// run_app_process(), which owns the loop and talks to the host over the
// inherited channel. The same app code also builds as an in-process app (it
// only uses the public API), which is exactly what the design wants: "the same
// source builds as a plugin and as a process".
//
// What it does:
//   - on touch, draws a card and says so;
//   - on tick, keeps a counter and every 500 ms updates the card's second line;
//   - on the launch word "计数", starts counting from the caller's number;
//   - on_suspend writes its counter, so a restore from an eviction continues
//     where it was;
//   - the environment variable WANYI_TEST_HANG makes a tick never return, so a
//     test can check that the host kills it (the callback budget).

#include <glasses/app.hpp>

#include "app_client.hpp"

#include <cstdlib>
#include <fcntl.h>
#include <string>

using namespace agent::glasses;

namespace {

class CounterApp final : public SocApp {
public:
    const char* name() const override { return "计数"; }
    bool wants(const Trigger& t) const override { return t.reason == TriggerReason::touch; }

    bool wants_lifecycle() const override { return true; }

    // What a process-mode host needs before it can dispatch anything: the
    // app is frozen most of the time and cannot be asked per event.
    Interests describe() const override {
        Interests out;
        out.reasons = {TriggerReason::touch};
        out.launch_words = {"计数"};
        return out;
    }

    bool wants_utterance(const std::string& words) const override {
        return words.find("计数") != std::string::npos;
    }

    void on_trigger(const Trigger&, const SceneResult*, SocContext& ctx) override {
        ++count_;
        draw(ctx, "点了一下");
        ctx.speak("计数 " + std::to_string(count_));
        // A toast, which the host may or may not have granted. It is sent
        // either way: what a grant does is decide, on the host's side, not to
        // put it on the screen -- the app is never told a comfortable lie.
        ctx.show("计数：轻触 " + std::to_string(count_));
    }

    void on_tick(SimTime now, SocContext& ctx) override {
        // The hang switch: a test turns this on to prove the host's callback
        // budget kills a process that stopped making progress.
        if (const char* hang = std::getenv("WANYI_TEST_HANG"); hang != nullptr && hang[0] == '1') {
            for (;;) {
            }
        }
        if (probe_enabled()) probe(now, ctx);
        if (last_draw_ != 0 && now - last_draw_ < 500) return;
        last_draw_ = now;
        // Say whether the camera ring delivered, so the host's test can check
        // the bytes really crossed (the grant is the host's; this is the ring).
        const FramePtr frame = ctx.camera_frame();
        ctx.log(frame ? "计数：看到相机" : "计数：没有相机");
        draw(ctx, frame ? "看到相机" : "运行中");
    }

    bool on_suspend(SocStateWriter& out) override {
        out.set_version(1);
        out.put_u32(count_);
        return true;
    }

    void on_resume(ResumeReason why, SocStateReader& in, SimTime away_ms) override {
        if (why == ResumeReason::restored) {
            std::uint32_t saved = 0;
            if (in.version() == 1 && in.get_u32(saved)) count_ = saved;
        }
        last_draw_ = 0;  // redraw at once: the host cleared the layer
        (void)away_ms;
    }

private:
    static bool probe_enabled() {
        const char* p = std::getenv("WANYI_TEST_PROBE");
        return p != nullptr && p[0] == '1';
    }
    // One line per draw, so the host's permission tests can read the app's
    // view of its grants: what the host allowed, denied or revoked.
    void probe(SimTime now, SocContext& ctx) {
        if (last_probe_ != 0 && now - last_probe_ < 500) return;
        last_probe_ = now;
        const int fd4 = ::fcntl(4, F_GETFD);
        const bool cam_granted = ctx.granted(capability::kCameraFrames);
        const FramePtr frame = ctx.camera_frame();
        const SensorReading* temp = ctx.sensor("soc_temperature");
        const std::string sensor_status = call_status_name(ctx.last_status());
        const SensorReading* other = ctx.sensor("temperature");
        const std::string other_status = call_status_name(ctx.last_status());
        const std::string words = ctx.utterance();
        const std::string voice_status = call_status_name(ctx.last_status());
        const bool phone = ctx.phone_connected();
        const std::string link_status = call_status_name(ctx.last_status());
        const std::uint32_t ask_id = ctx.ask("探测");
        const std::string ask_status = call_status_name(ctx.last_status());
        const bool paid = ctx.hand_off("pay", "probe");
        const std::string pay_status = call_status_name(ctx.last_status());
        const bool ordered = ctx.hand_off("order", "probe");
        const std::string order_status = call_status_name(ctx.last_status());
        ctx.clear_card(HudLayer::toast);
        ctx.clear_card(HudLayer::alert);
        std::string line = "探测 相机=" + std::string(cam_granted ? "1" : "0") +
                           " 画面=" + (frame ? "有" : "无") +
                           " fd4=" + (fd4 >= 0 ? "有" : "无") +
                           " 温度=" + (temp ? "有" : "无") + "/" + sensor_status +
                           " 温度外=" + (other ? "有" : "无") + "/" + other_status +
                           " 语音=" + (words.empty() ? "无" : "有") + "/" + voice_status +
                           " 链路=" + (phone ? "1" : "0") + "/" + link_status +
                           " 问答=" + (ask_id != 0 ? "有" : "无") + "/" + ask_status +
                           " 支付=" + (paid ? "1" : "0") + "/" + pay_status +
                           " 订单=" + (ordered ? "1" : "0") + "/" + order_status;
        ctx.log(line);
    }
    SimTime last_probe_ = 0;
    void draw(SocContext& ctx, const char* state) {
        using namespace ui;
        HudCard card;
        card.name = "counter";
        layout(column({text("计数", 40, palette::text, true),
                       text(state, 24, palette::accent),
                       text(std::to_string(count_), 56, palette::text, true)},
                      12, Align::center),
               0, 0, kHudWidth, kHudHeight, card.widgets);
        ctx.show_card(HudLayer::app, std::move(card));
    }

    std::uint32_t count_ = 0;
    SimTime last_draw_ = 0;
};

}  // namespace

int main(int, char**) {
    CounterApp app;
    return run_app_process(app);
}
