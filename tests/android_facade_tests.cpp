// Host tests for the portable Android facade (platform/android), driven end to
// end with the offline stub backend: the same conversation the iOS bridge test
// runs, plus image validation, task listing/erasure, rule-engine sensors and
// the glasses link (the facade acting as the phone, a bare LinkEndpoint as the
// glasses). A device build compiles the same source; only the JNI shim and the
// Android platform implementations differ, so this covers the logic that the
// app's Kotlin layer relies on.

#include "android_agent.hpp"

#include "link_codec.hpp"
#include "link_endpoint.hpp"
#include "link_rpc.hpp"
#include "notify_filter.hpp"
#include "pairing_store.hpp"
#include "phone_notice.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace app = agent::android_app;
namespace link = agent::link;
namespace json = agent::claude::json;

int g_failures = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__,     \
                         __LINE__, #cond);                                 \
            ++g_failures;                                                  \
        }                                                                  \
    } while (0)

// Collects what the facade reports; the dispatcher is unset, so callbacks run
// on the core thread and every accessor takes the lock.
struct Recorder {
    std::mutex mutex;
    std::vector<app::Response> responses;
    std::vector<app::ToolCall> approvals;
    std::vector<std::string> traces;
    std::vector<app::GlassesEvent> glasses;
    app::AgentStateUi state = app::AgentStateUi::idle;
    app::LinkStateUi link_state = app::LinkStateUi::off;

    app::Callbacks callbacks() {
        app::Callbacks cb;
        cb.on_response = [this](const app::Response& response) {
            std::lock_guard<std::mutex> lock(mutex);
            responses.push_back(response);
        };
        cb.on_approval = [this](const app::ToolCall& call) {
            std::lock_guard<std::mutex> lock(mutex);
            approvals.push_back(call);
        };
        cb.on_trace = [this](const std::string& line) {
            std::lock_guard<std::mutex> lock(mutex);
            traces.push_back(line);
        };
        cb.on_glasses_event = [this](const app::GlassesEvent& event) {
            std::lock_guard<std::mutex> lock(mutex);
            glasses.push_back(event);
        };
        cb.on_state = [this](app::AgentStateUi value) {
            std::lock_guard<std::mutex> lock(mutex);
            state = value;
        };
        cb.on_link = [this](const app::LinkStatusUi& status) {
            std::lock_guard<std::mutex> lock(mutex);
            link_state = status.state;
        };
        return cb;
    }

    std::size_t count() {
        std::lock_guard<std::mutex> lock(mutex);
        return responses.size();
    }
    app::Response at(std::size_t index) {
        std::lock_guard<std::mutex> lock(mutex);
        return responses[index];
    }
    app::AgentStateUi current_state() {
        std::lock_guard<std::mutex> lock(mutex);
        return state;
    }
    bool saw_glasses(app::GlassesEventKind kind) {
        std::lock_guard<std::mutex> lock(mutex);
        for (const app::GlassesEvent& event : glasses) {
            if (event.kind == kind) {
                return true;
            }
        }
        return false;
    }
};

bool wait_until(const std::function<bool()>& done, double seconds = 5.0) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(static_cast<int>(seconds * 1000));
    while (std::chrono::steady_clock::now() < deadline) {
        if (done()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return done();
}

bool contains(const std::string& text, const char* needle) {
    return text.find(needle) != std::string::npos;
}

void test_stub_conversation() {
    Recorder recorder;
    app::AndroidAgent agent(app::Configuration{});
    agent.set_callbacks(recorder.callbacks());
    std::string error;
    CHECK(agent.start(error));
    CHECK(contains(agent.backend_description(), "Stub"));
    CHECK(agent.supports_images());

    app::SendError send_error = app::SendError::none;
    const std::uint32_t first = agent.send("hello", send_error);
    CHECK(first != 0 && send_error == app::SendError::none);
    CHECK(wait_until([&] { return recorder.count() >= 1; }));
    CHECK(recorder.at(0).event_id == first);
    CHECK(!recorder.at(0).is_error);
    CHECK(recorder.at(0).task_id != 0);
    CHECK(!recorder.traces.empty());

    // The stub turns "tool:<x>" into an echo tool call; its result is the reply.
    agent.send("tool:ping", send_error);
    CHECK(wait_until([&] { return recorder.count() >= 2; }));
    CHECK(recorder.at(1).text == "tool: ping");

    // Sensor events are answered by the local rule engine.
    agent.send_sensor(app::Sensor::wake_word, "", send_error);
    CHECK(wait_until([&] { return recorder.count() >= 3; }));
    CHECK(recorder.at(2).text == "我在，请说");

    // A new task suspends the first; both are listed, active first.
    app::SendOptions options;
    options.route = app::Route::new_task;
    agent.send("second task", {}, options, send_error);
    CHECK(wait_until([&] { return recorder.count() >= 4; }));
    CHECK(recorder.at(3).task_id != recorder.at(0).task_id);

    std::vector<app::TaskInfo> tasks;
    std::atomic<bool> fetched{false};
    agent.fetch_tasks([&](std::vector<app::TaskInfo> result) {
        tasks = std::move(result);
        fetched = true;
    });
    CHECK(wait_until([&] { return fetched.load(); }));
    CHECK(tasks.size() == 2);
    CHECK(!tasks.empty() && tasks[0].active);
    CHECK(!tasks.empty() && tasks[0].task_id == recorder.at(3).task_id);
    CHECK(wait_until([&] { return recorder.current_state() == app::AgentStateUi::idle; }));

    // Input validation happens before the core sees anything.
    const std::string too_long(app::AndroidAgent::kMaxMessageBytes + 1, 'x');
    CHECK(agent.send(too_long, send_error) == 0 && send_error == app::SendError::text_too_long);
    CHECK(agent.send("   ", send_error) == 0 && send_error == app::SendError::empty_text);

    // Images: only JPEG/PNG, bounded, and too many is refused.
    app::ImageInput good;
    good.media_type = "image/jpeg";
    good.base64 = "/9j/AA==";
    CHECK(agent.send("look", {good}, app::SendOptions{}, send_error) != 0);
    app::ImageInput bad;
    bad.media_type = "image/gif";
    bad.base64 = "R0lG";
    CHECK(agent.send("look", {bad}, app::SendOptions{}, send_error) == 0 &&
          send_error == app::SendError::bad_image);
    std::vector<app::ImageInput> many(app::AndroidAgent::kMaxImages + 1, good);
    CHECK(agent.send("look", many, app::SendOptions{}, send_error) == 0 &&
          send_error == app::SendError::too_many_images);

    agent.stop();
    CHECK(agent.send("after stop", send_error) == 0 &&
          send_error == app::SendError::not_running);
}

void test_sensor_rules() {
    app::Configuration config;
    config.sensor_rules.gesture_reply = "wave";
    config.sensor_rules.threshold_limit = 30;
    Recorder recorder;
    app::AndroidAgent agent(config);
    agent.set_callbacks(recorder.callbacks());
    std::string error;
    CHECK(agent.start(error));

    app::SendError send_error = app::SendError::none;
    agent.send_sensor(app::Sensor::gesture, "", send_error);
    CHECK(wait_until([&] { return recorder.count() >= 1; }));
    CHECK(recorder.at(0).text == "wave");

    agent.send_sensor(app::Sensor::threshold, "25", send_error);
    CHECK(wait_until([&] { return recorder.count() >= 2; }));
    CHECK(contains(recorder.at(1).text, "正常"));

    agent.send_sensor(app::Sensor::threshold, "31.5", send_error);
    CHECK(wait_until([&] { return recorder.count() >= 3; }));
    CHECK(contains(recorder.at(2).text, "alert:"));
    CHECK(contains(recorder.at(2).text, "31.5"));

    agent.send_sensor(app::Sensor::threshold, "abc", send_error);
    CHECK(wait_until([&] { return recorder.count() >= 4; }));
    CHECK(contains(recorder.at(3).text, "无效"));

    // Rules change while running; the next event uses them.
    app::SensorRules rules;
    rules.wake_reply = "hi";
    rules.threshold_limit = 10;
    rules.alert_above = false;
    agent.update_sensor_rules(rules);
    agent.send_sensor(app::Sensor::wake_word, "你好", send_error);
    CHECK(wait_until([&] { return recorder.count() >= 5; }));
    CHECK(recorder.at(4).text == "hi");
    agent.send_sensor(app::Sensor::threshold, "5", send_error);
    CHECK(wait_until([&] { return recorder.count() >= 6; }));
    CHECK(contains(recorder.at(5).text, "低于"));
    agent.stop();
}

// The facade is the phone; a bare LinkEndpoint plays the glasses. A message
// typed for the glasses reaches it, and an action it sends reaches the facade.
void test_glasses_link() {
    link::MemoryPairingStore soc_store;
    link::LinkConfig soc_config;
    soc_config.role = link::LinkRole::soc;
    soc_config.device_id = "soc-test";
    soc_config.device_name = "glasses";
    soc_config.port = 0;
    soc_config.pairings = &soc_store;
    soc_config.pair_code = "123456";
    link::LinkEndpoint soc(soc_config);
    std::string error;
    CHECK(soc.start(error));

    app::Configuration config;
    config.link_enabled = true;
    config.link_host = "127.0.0.1";
    config.link_port = soc.status().port;
    config.link_pair_code = "123456";
    config.device_name = "Android";
    Recorder recorder;
    app::AndroidAgent agent(config);
    agent.set_callbacks(recorder.callbacks());
    CHECK(agent.start(error));

    // The phone's own chat still works with the link on (stub backend).
    app::SendError send_error = app::SendError::none;
    agent.send("hello", send_error);
    CHECK(wait_until([&] { return recorder.count() >= 1; }));

    CHECK(wait_until([&] { return soc.connected(); }));
    CHECK(wait_until([&] { return recorder.link_state == app::LinkStateUi::connected; }));

    // "发给眼镜" arrives at the glasses as a soc_input frame.
    CHECK(agent.send_to_glasses("hi glasses"));
    std::string seen;
    CHECK(wait_until([&] {
        link::LinkMessage message;
        while (soc.receive(message)) {
            if (message.type == "soc_input") {
                seen = message.json;
                return true;
            }
        }
        return false;
    }));
    CHECK(contains(seen, "hi glasses"));

    // An action the wearer asked for reaches the facade's glasses callback.
    CHECK(soc.send(link::soc_action_frame("workout", "start")));
    CHECK(wait_until([&] { return recorder.saw_glasses(app::GlassesEventKind::action); }));

    // A notification-rules frame is accepted and forwarded.
    CHECK(agent.send_notify_rules(R"({"enabled":true})"));

    // A notification the app read itself is pushed as a notice frame the
    // glasses can parse and filter like an ANCS one (docs/phone-notify.md).
    link::PhoneNotice notice;
    notice.uid = 42;
    notice.category = link::AncsCategory::social;
    notice.app_id.assign("com.tencent.mm");
    notice.app_name.assign("微信");
    notice.title.assign("张三");
    notice.message.assign("晚上吃什么");
    CHECK(agent.send_notice(notice, link::AncsEvent::added));
    link::PhoneNotice seen_notice;
    link::AncsEvent seen_event = link::AncsEvent::modified;
    CHECK(wait_until([&] {
        link::LinkMessage message;
        while (soc.receive(message)) {
            if (message.type != "notice") {
                continue;
            }
            json::Value value;
            std::string parse_error;
            return json::parse(message.json, value, parse_error) &&
                   link::read_notice(value, seen_notice, seen_event);
        }
        return false;
    }));
    CHECK(seen_event == link::AncsEvent::added);
    CHECK(seen_notice.uid == 42 && seen_notice.title.equals("张三") &&
          seen_notice.app_name.equals("微信") &&
          seen_notice.message.equals("晚上吃什么"));

    // "removed" cancels a ring by uid and needs nothing else.
    link::PhoneNotice removed;
    removed.uid = 42;
    CHECK(agent.send_notice(removed, link::AncsEvent::removed));

    // The Android path: the shim reports a StatusBarNotification shape, the
    // facade assigns a stable uid, and a removal by the same key cancels it.
    link::PhoneNoticeDraft call;
    call.package_name = "com.android.dialer";
    call.app_name = "电话";
    call.title = "妈妈";
    call.category = "call";
    const std::uint32_t call_uid = agent.post_notice(call, "dialer\u0012tag");
    CHECK(call_uid != 0);
    CHECK(agent.link_status().state == app::LinkStateUi::connected);

    link::PhoneNotice seen_call;
    link::AncsEvent seen_call_event = link::AncsEvent::modified;
    CHECK(wait_until([&] {
        link::LinkMessage message;
        while (soc.receive(message)) {
            if (message.type != "notice") {
                continue;
            }
            json::Value value;
            std::string parse_error;
            if (!json::parse(message.json, value, parse_error) ||
                !link::read_notice(value, seen_call, seen_call_event)) {
                continue;
            }
            if (seen_call.uid == call_uid) {
                return true;
            }
        }
        return false;
    }));
    CHECK(seen_call_event == link::AncsEvent::added);
    CHECK(seen_call.category == link::AncsCategory::incoming_call &&
          seen_call.title.equals("妈妈"));

    // The same key posts under the same uid (an update, not a new call).
    CHECK(agent.post_notice(call, "dialer\u0012tag") == call_uid);

    // Pulling the notification by key sends a removal for that uid.
    CHECK(agent.remove_notice("dialer\u0012tag"));
    link::PhoneNotice seen_removal;
    link::AncsEvent seen_removal_event = link::AncsEvent::added;
    CHECK(wait_until([&] {
        link::LinkMessage message;
        while (soc.receive(message)) {
            if (message.type != "notice") {
                continue;
            }
            json::Value value;
            std::string parse_error;
            if (!json::parse(message.json, value, parse_error) ||
                !link::read_notice(value, seen_removal, seen_removal_event)) {
                continue;
            }
            if (seen_removal_event == link::AncsEvent::removed &&
                seen_removal.uid == call_uid) {
                return true;
            }
        }
        return false;
    }));
    // A draft without a package is refused before it reaches the link.
    link::PhoneNoticeDraft bad;
    CHECK(agent.post_notice(bad, "nokey") == 0);

    agent.stop();
    soc.stop();
}

}  // namespace

int main() {
    test_stub_conversation();
    test_sensor_rules();
    test_glasses_link();
    if (g_failures != 0) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("All Android facade tests passed\n");
    return 0;
}
