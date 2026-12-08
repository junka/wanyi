// A minimal glasses app plugin for the loader regression test
// (tests/glasses_sim_tests.cpp). It is built as a shared library and dlopen'd
// by the test, proving the whole chain: SDK header -> plugin .so -> the host's
// loader -> a registered SocApp that runs.
//
// It records that it was created and that its app ran, so the test can check
// both without reaching into the simulator's internals.

#include <glasses/app.hpp>

using namespace agent::glasses;

namespace {

// Counters the test reads back through the descriptor's name and a global.
// (A plugin and the test share the process, so a global is the simplest channel;
// a real plugin would not need one.)
int g_hello_created = 0;
int g_hello_triggered = 0;

class TestApp final : public SocApp {
public:
    const char* name() const override { return "测试插件"; }
    bool wants(const Trigger& t) const override { return t.reason == TriggerReason::touch; }
    void on_trigger(const Trigger&, const SceneResult*, SocContext& ctx) override {
        ++g_hello_triggered;
        ctx.show("测试插件已运行");
    }
};

SocApp* create_test_app() {
    ++g_hello_created;
    return new TestApp();
}
void destroy_test_app(SocApp* a) { delete a; }

}  // namespace

// The symbols the test reads (not part of the plugin ABI; the test links this
// .so's symbols through the dlopen'd handle's namespace via dlsym, or simply
// reads them because the test and the plugin are in one process).
extern "C" int wanyi_test_hello_created() { return g_hello_created; }
extern "C" int wanyi_test_hello_triggered() { return g_hello_triggered; }

WANYI_APP("测试插件", &create_test_app, &destroy_test_app, nullptr, nullptr)