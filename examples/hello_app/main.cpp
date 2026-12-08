// An example glasses app plugin (docs/glasses-sim.md "开发应用"): the smallest
// thing that loads. It shows a card when the wearer taps, proving the whole
// chain — SDK header, plugin .so, the host's loader, the UI library — works.
//
// Build (from the repo root, after building the simulator):
//
//   cmake -S examples/hello_app -B build-hello
//   cmake --build build-hello
//
// Run:
//
//   ./build/wanyi_glasses_sim --session sim/sessions/hud_apps.tar \
//       --plugin build-hello/libhello_app.so --view --open
//
// Then tap the touchpad: the card appears.

#include <glasses/app.hpp>

using namespace agent::glasses;

namespace {

// The app: on a touch trigger, draw a card on the app layer.
class HelloApp final : public SocApp {
public:
    const char* name() const override { return "你好应用"; }
    // Only interested in touch (the tap that loads this demo).
    bool wants(const Trigger& t) const override { return t.reason == TriggerReason::touch; }
    void on_trigger(const Trigger&, const SceneResult*, SocContext& ctx) override {
        // A card built with the UI library's layout engine (bounded elements,
        // docs/ui-boundaries.md).
        using namespace ui;
        HudCard card;
        layout(box(column({text("你好，眼镜", 40, palette::text, true),
                           text("这是一个第三方应用插件", 22, palette::dim, false, 2),
                           row({icon(Icon::check, 32, palette::ok), text("插件已加载", 20, palette::ok)}, 10)}),
                   BoxStyle().padding(28, 20).background(Rgb{18, 22, 30}, 16).accent_bar(palette::accent, 8)),
               40, 120, kHudWidth - 80, 160, card.widgets);
        ctx.show_card(HudLayer::app, std::move(card));
        ctx.speak("你好，应用插件已加载");
    }
};

// The MCU skill: none for this demo (the app reacts to touch directly).

}  // namespace

// The one symbol the host's loader looks for (include/glasses/plugin.hpp).
// The creators are named functions, not lambdas: a captureless lambda converts
// to a function pointer only in some contexts, and the descriptor's fields are
// plain function pointers.
SocApp* create_hello_app() { return new HelloApp(); }
void destroy_hello_app(SocApp* a) { delete a; }

WANYI_APP("你好应用", &create_hello_app, &destroy_hello_app, nullptr, nullptr)