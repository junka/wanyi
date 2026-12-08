#pragma once

// The glasses app SDK: the C entry point a plugin (.so) exports so the host
// (the glasses simulator, and later the firmware's app host) can load it.
//
// A third party builds an app as a shared library against this SDK, drops the
// .so where the host looks, and the host dlopen's it, reads the descriptor and
// registers the app's SocApp / McuSkill. The descriptor is a C struct with a
// stable layout; the SocApp / McuSkill it hands back are the host's own C++
// types, which is sound because the plugin and the host are built with the same
// toolchain and libstdc++ (the development model: develop on Linux against the
// simulator, run the same .so on the glasses).
//
// Write an app:
//
//   #include <glasses/app.hpp>
//   using namespace agent::glasses;
//
//   class MyApp final : public SocApp {
//   public:
//       const char* name() const override { return "我的应用"; }
//       bool wants(const Trigger& t) const override { return t.label == Label::object; }
//       void on_trigger(const Trigger&, const SceneResult* scene, SocContext& ctx) override {
//           ctx.show_card(HudLayer::app, my_card());   // draw with the UI library
//       }
//   };
//
//   WANYI_APP("我的应用", [] { return new MyApp(); }, nullptr, nullptr)
//
// The macro defines the one exported symbol, wanyi_app_descriptor().

#include "app_api.hpp"

#include <cstddef>

namespace agent::glasses {

// The plugin's ABI version. Bump when the descriptor layout or the SocApp /
// McuSkill interface changes in a way that breaks an already-built plugin; the
// host refuses a .so whose version it does not know, rather than misreading it.
constexpr int kGlassesAppAbi = 1;

// What a plugin exports (a C struct, stable layout). The host reads it after
// dlopen and calls the creators to get the app's objects.
struct WanyiAppDescriptor {
    int abi_version = kGlassesAppAbi;   // must equal kGlassesAppAbi
    const char* name = "";              // the app's name (for logs and the UI)
    // Create / destroy the app's SocApp and McuSkill. Either creator may be
    // null (an app with no MCU skill, or a skill-only bundle). The host calls
    // the creators once at load and the destroyers at unload; it does not copy
    // or re-create the objects.
    SocApp* (*create_app)() = nullptr;
    void (*destroy_app)(SocApp*) = nullptr;
    McuSkill* (*create_skill)() = nullptr;
    void (*destroy_skill)(McuSkill*) = nullptr;
};

// The one symbol a plugin .so must export. Implemented by WANYI_APP below.
extern "C" const WanyiAppDescriptor* wanyi_app_descriptor();

}  // namespace agent::glasses

// Defines the plugin's entry point. usage:
//
//   WANYI_APP("名字", [] { return new MyApp(); },
//             [] { return new MySkill(); },
//             [](SocApp* a) { delete a; },
//             [](McuSkill* s) { delete s; })
//
// The creators and destroyers are any callable convertible to the descriptor's
// function pointers (lambdas without capture, function pointers). The app and
// skill creators may be nullptr (an app-only or skill-only bundle); the
// destroyers must then also be nullptr for that half.
#define WANYI_APP(NAME, CREATE_APP, DESTROY_APP, CREATE_SKILL, DESTROY_SKILL)                  \
    extern "C" const ::agent::glasses::WanyiAppDescriptor* wanyi_app_descriptor() {            \
        static const ::agent::glasses::WanyiAppDescriptor d = {                                 \
            ::agent::glasses::kGlassesAppAbi, (NAME),                                          \
            (CREATE_APP), (DESTROY_APP), (CREATE_SKILL), (DESTROY_SKILL)};                     \
        return &d;                                                                             \
    }
