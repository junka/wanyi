// Layer 2 device-side simulation tests (sim/device, docs/device-sim.md):
// the minimal MCU firmware process and SoC software process wired by the same
// IPC wire frames the full simulator uses.

#include "device_link.hpp"
#include "device_node.hpp"
#if defined(AGENT_DEVICE_HAVE_LINK)
#include "device_phone.hpp"
#endif

#include <chrono>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include <sys/socket.h>
#include <unistd.h>

namespace {

using namespace agent;
using namespace agent::glasses;
using namespace agent::device;

bool expect(bool condition, const char* message) {
    if (!condition) std::cerr << "FAIL: " << message << '\n';
    return condition;
}

bool test_frame_stream() {
    IpcMessage hud;
    hud.type = IpcType::hud;
    hud.set_text("你好，世界");
    std::uint8_t wire[kIpcMaxFrame];
    const std::size_t size = encode_ipc(hud, wire, sizeof(wire));

    FrameStream stream;
    // Leading junk and a byte-by-byte stream around the frame.
    const std::uint8_t junk[] = {0x00, 0x11, 0x22};
    stream.feed(junk, sizeof(junk));
    for (std::size_t i = 0; i < size; ++i) {
        stream.feed(&wire[i], 1);
    }
    IpcMessage got;
    bool ok = expect(stream.frames() == 1 && stream.next(got) && got.type == IpcType::hud &&
                         std::string(got.text) == "你好，世界",
                     "a frame split into single bytes reassembles after junk");
    ok = expect(!stream.next(got) && stream.buffered() == 0, "the stream becomes empty after the frame") && ok;

    // Corrupt CRC: the byte is counted and the stream recovers on the next frame.
    std::uint8_t broken[kIpcMaxFrame];
    std::memcpy(broken, wire, size);
    broken[size - 1] ^= 0x55;
    stream.feed(broken, size);
    ok = expect(stream.frames() == 1 && stream.crc_errors() >= 1,
                "a flipped CRC bit is counted, not delivered") && ok;
    stream.feed(wire, size);
    ok = expect(stream.next(got) && std::string(got.text) == "你好，世界",
                "the next valid frame after a CRC error is delivered") && ok;
    return ok;
}

bool test_fd_endpoint() {
    int fds[2] = {-1, -1};
    bool ok = expect(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair");
    if (!ok) return false;
    FdEndpoint a(fds[0]);
    FdEndpoint b(fds[1]);
    IpcMessage trigger;
    trigger.type = IpcType::trigger;
    trigger.trigger.reason = TriggerReason::wake_word;
    trigger.trigger.label = Label::person;
    trigger.trigger.score = 77;
    trigger.trigger.set_detail("前面有人吗");
    IpcMessage got;
    ok = expect(a.send(trigger) && b.receive(got, 100), "a trigger crosses the fd transport") && ok;
    ok = expect(got.type == IpcType::trigger && got.trigger.reason == TriggerReason::wake_word &&
                    got.trigger.score == 77 && std::string(got.trigger.detail) == "前面有人吗",
                "every field survives the byte transport") && ok;
    IpcMessage hud;
    hud.type = IpcType::hud;
    hud.set_text("收到");
    ok = expect(b.send(hud) && a.receive(got, 100) && got.type == IpcType::hud &&
                    std::string(got.text) == "收到",
                "the reverse direction crosses too") && ok;
    return ok;
}

bool test_wake_word_roundtrip() {
    std::string log;
    DeviceNode node([&log](std::uint64_t t, const char* tag, const std::string& text) {
        log += std::to_string(t) + " [" + tag + "] " + text + "\n";
    });
    node.wake_word("今天天气怎么样");
    node.run_until(60);
    bool ok = expect(node.mcu().soc_awake() && node.soc().awake(), "the SoC boots on the wake trigger");
    ok = expect(node.mcu().last_local_reply() == "聆听中…", "the MCU answers the wake word itself") && ok;
    node.run_until(200);
    ok = expect(node.soc().stats().boots == 1 && node.soc().stats().responses == 1,
                "the SoC boots once and answers once") && ok;
    ok = expect(node.soc().last_response() == "SoC: 今天天气怎么样",
                "the utterance rides the trigger to the SoC and is answered") && ok;
    ok = expect(node.mcu().last_hud() == "SoC: 今天天气怎么样" && node.mcu().stats().hud == 1 &&
                    node.mcu().stats().haptics == 1,
                "the answer returns as an HUD frame and a haptic pulse") && ok;
    if (!ok) std::cerr << "  log:\n" << log << '\n';
    return ok;
}

bool test_fall_is_immediate_on_mcu() {
    std::string log;
    DeviceNode node([&log](std::uint64_t t, const char* tag, const std::string& text) {
        log += std::to_string(t) + " [" + tag + "] " + text + "\n";
    });
    node.fall();
    node.run_until(2);
    bool ok = expect(node.mcu().last_local_reply() == "检测到跌倒，正在通知紧急联系人",
                     "a fall is answered on the MCU without waiting for the SoC");
    ok = expect(node.soc().stats().triggers == 1, "the fall still wakes the SoC") && ok;
    node.run_until(150);
    ok = expect(node.soc().last_response() == "检测到跌倒", "the SoC handles the sensor trigger") && ok;
    if (!ok) std::cerr << "  log:\n" << log << '\n';
    return ok;
}

bool test_idle_sleep() {
    DeviceNode node;
    node.tap();
    node.run_until(60);
    bool ok = expect(node.mcu().soc_awake() && node.soc().awake(), "booted and awake");
    node.run_until(1000);
    ok = expect(!node.soc().awake() && !node.mcu().soc_awake() && node.soc().stats().sleep_notices == 1,
                "after the idle timeout the SoC sleeps and tells the MCU") && ok;
    // A second trigger wakes it again (resume, no second cold boot).
    node.wake_word("在吗");
    node.run_until(1000 + 60);
    ok = expect(node.soc().awake() && node.soc().stats().boots == 1,
                "a later trigger wakes the same SoC without rebooting") && ok;
    return ok;
}

// The MCU runs three periodic task classes (IPC 1 ms, sensor 10 ms, rules
// 5 ms); the virtual clock records each task's run count and cost, and the
// wake-to-first-frame latency is measured in virtual milliseconds.
bool test_mcu_scheduler_timing() {
    std::string log;
    DeviceNode node([&log](std::uint64_t t, const char* tag, const std::string& text) {
        log += std::to_string(t) + " [" + tag + "] " + text + "\n";
    });
    node.run_until(100);
    const McuDeviceStats& s = node.mcu().stats();
    bool ok = expect(s.ipc_task.runs == 100 && s.ipc_task.worst_ms == 1,
                     "the IPC task runs every millisecond");
    ok = expect(s.sensor_task.runs == 10 && s.rule_task.runs == 20,
                "sensor (10 ms) and rule (5 ms) tasks follow their periods") && ok;
    ok = expect(s.rule_task.total_ms == 40, "rule task cost accumulates the modeled WCET") && ok;
    node.wake_word("你好");
    node.run_until(300);
    ok = expect(node.soc().stats().responses == 1 &&
                    node.mcu().stats().last_wake_latency_ms >= 50 &&
                    node.mcu().stats().last_wake_latency_ms <= 70,
                "wake latency is boot (50 ms) plus the IPC/rule tick, measured on the virtual clock") && ok;
    if (!ok) {
        std::cerr << "  ipc=" << s.ipc_task.runs << " sensor=" << s.sensor_task.runs
                  << " rule=" << s.rule_task.runs << " latency=" << s.last_wake_latency_ms << "\n";
    }
    return ok;
}

#if defined(AGENT_DEVICE_HAVE_LINK)
// The second-layer SoC speaks the real encrypted link protocol to a phone
// service process: route and infer requests go over loopback TCP and come
// back answered by the phone's model.
bool test_device_soc_over_phone_link() {
    SocLinkClient client("123456", "device-soc");
    std::string error;
    bool ok = expect(client.start(error), "the SoC link listener starts");
    if (!ok) return false;
    PhoneDevice phone(client.port(), client.pair_code(), "device-phone");
    ok = expect(phone.start(error), "the phone service connects to the loopback link") && ok;
    if (!ok) return false;
    SocDeviceConfig config;
    config.router_link = &client.router();
    config.inference_link = &client.inference();
    config.pump = [&client] { client.pump(); };
    std::string log;
    DeviceNode node(
        [&log](std::uint64_t t, const char* tag, const std::string& text) {
            log += std::to_string(t) + " [" + tag + "] " + text + "\n";
        },
        config);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!(phone.connected() && client.connected()) &&
           std::chrono::steady_clock::now() < deadline) {
        phone.tick();
        client.pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ok = expect(phone.connected() && client.connected(), "the phone and SoC endpoints pair and connect") && ok;
    node.wake_word("你好");
    // The link answers on wall-clock threads; advance virtual time in slices
    // while pumping both endpoints until the HUD comes back.
    const auto reply_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (node.mcu().stats().hud == 0 && std::chrono::steady_clock::now() < reply_deadline) {
        client.pump();
        phone.tick();
        node.run_until(node.now() + 10);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    ok = expect(node.mcu().stats().hud == 1 && node.mcu().last_hud() == "手机: 你好",
                "the phone's model answer crosses the link and returns as an HUD frame") && ok;
    ok = expect(phone.stats().inferences == 1, "the phone service handled one inference request") && ok;
    if (!ok) std::cerr << "  log:\n" << log << "  phone error: " << client.last_error() << "\n";
    return ok;
}
#endif

bool test_disconnected_link() {
    MemoryLink a;
    MemoryLink b;
    MemoryLink::pair(a, b);
    a.set_connected(false);
    McuDevice mcu(a);
    SocDevice soc(b);
    mcu.wake_word("你好");
    mcu.tick(1);
    soc.tick(1);
    return expect(soc.stats().triggers == 0 && mcu.stats().triggers == 0,
                  "a trigger on a disconnected link is dropped, not counted as sent");
}

}  // namespace

int main() {
    bool ok = true;
    ok = test_frame_stream() && ok;
    ok = test_fd_endpoint() && ok;
    ok = test_wake_word_roundtrip() && ok;
    ok = test_fall_is_immediate_on_mcu() && ok;
    ok = test_idle_sleep() && ok;
    ok = test_mcu_scheduler_timing() && ok;
#if defined(AGENT_DEVICE_HAVE_LINK)
    ok = test_device_soc_over_phone_link() && ok;
#endif
    ok = test_disconnected_link() && ok;
    if (!ok) return 1;
    std::cout << "All device simulation tests passed\n";
    return 0;
}
