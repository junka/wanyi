// SoC <-> phone link tests over loopback TCP: crypto vectors, the strict
// codec, pairing and authentication, and a glasses AgentCore whose routing
// and inference run on a "phone" LinkService (tool round trip included).

#include "agent/agent_core.hpp"
#include "link_codec.hpp"
#include "link_crypto.hpp"
#include "link_endpoint.hpp"
#include "link_rpc.hpp"
#include "linux_adapters.hpp"
#include "pairing_store.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <functional>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace agent;

bool expect(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

bool wait_for(const std::function<bool()>& done, int timeout_ms = 5000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (done()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return done();
}

link::LinkConfig soc_config(link::IPairingStore& store, const char* code = "123456") {
    link::LinkConfig config;
    config.role = link::LinkRole::soc;
    config.device_id = "soc-test";
    config.device_name = "glasses";
    config.port = 0;
    config.pairings = &store;
    config.pair_code = code;
    return config;
}

link::LinkConfig phone_config(link::IPairingStore& store, std::uint16_t port,
                              const std::string& code) {
    link::LinkConfig config;
    config.role = link::LinkRole::phone;
    config.device_id = "phone-test";
    config.device_name = "iPhone";
    config.host = "127.0.0.1";
    config.port = port;
    config.pairings = &store;
    config.pair_code = code;
    config.retry_min_ms = 50;
    config.retry_max_ms = 200;
    return config;
}

bool test_crypto() {
    const link::Digest abc = link::sha256("abc", 3);
    bool ok = expect(link::to_hex(abc) ==
                         "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
                     "sha256(abc)");
    const std::string million(1000000, 'a');
    ok = expect(link::to_hex(link::sha256(million.data(), million.size())) ==
                    "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0",
                "sha256 of a million a's (multi-block)") && ok;
    ok = expect(link::to_hex(link::hmac_sha256("Jefe", "what do ya want for nothing?")) ==
                    "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843",
                "RFC 4231 HMAC test case 2") && ok;
    ok = expect(link::random_hex(16).size() == 32 && link::random_hex(16) != link::random_hex(16),
                "random nonces") && ok;
    return ok;
}

bool test_codec() {
    InferenceRequest request;
    request.task_id = 9;
    request.task.id = 9;
    request.task.title.assign("购物");
    request.event.id = 4;
    request.event.timestamp_ms = 1764400000123ULL;
    request.event.text.assign("买 \"牛奶\"\n");
    request.event.retention = RetentionPolicy::archive_allowed;
    request.memory.recent.assign("user: hi\n");
    request.tools.count = 1;
    request.tools.items[0].name.assign("echo");
    request.tools.items[0].description.assign("Echo");
    request.steps.count = 1;
    request.steps.items[0].name.assign("echo");
    request.steps.items[0].result.assign("ok");
    request.steps.items[0].continuation = 77;

    std::string text;
    link::write_inference_request(text, request);
    link::json::Value value;
    std::string error;
    InferenceRequest back;
    bool ok = expect(link::json::parse(text, value, error) &&
                         link::read_inference_request(value, back),
                     "an inference request survives the round trip");
    ok = expect(back.task_id == 9 && back.event.timestamp_ms == 1764400000123ULL &&
                    back.event.text.equals("买 \"牛奶\"\n") &&
                    back.event.retention == RetentionPolicy::archive_allowed &&
                    back.memory.recent.equals("user: hi\n") && back.tools.count == 1 &&
                    back.steps.count == 1 && back.steps.items[0].continuation == 77,
                "every field is kept") && ok;

    std::string decision_text;
    AgentDecision decision;
    decision.kind = DecisionKind::call_tool;
    decision.tool_name.assign("echo");
    decision.tool_args.assign("x");
    decision.continuation = 5;
    link::write_decision(decision_text, decision);
    AgentDecision decoded;
    ok = expect(link::json::parse(decision_text, value, error) &&
                    link::read_decision(value, decoded) && decoded.kind == DecisionKind::call_tool &&
                    decoded.continuation == 5,
                "a decision survives the round trip") && ok;

    const std::string too_long = "{\"kind\":0,\"text\":\"" + std::string(400, 'a') +
                                 "\",\"tool\":\"\",\"args\":\"\",\"continuation\":0}";
    ok = expect(link::json::parse(too_long, value, error) && !link::read_decision(value, decoded),
                "an over-capacity text is rejected, not cut") && ok;
    const std::string bad_enum = "{\"kind\":9,\"text\":\"\",\"tool\":\"\",\"args\":\"\",\"continuation\":0}";
    ok = expect(link::json::parse(bad_enum, value, error) && !link::read_decision(value, decoded),
                "an unknown enum value is rejected") && ok;
    return ok;
}

bool test_pairing() {
    link::MemoryPairingStore soc_store;
    link::MemoryPairingStore phone_store;
    link::LinkEndpoint soc(soc_config(soc_store));
    std::string error;
    bool ok = expect(soc.start(error), "the SoC listens");
    const std::uint16_t port = soc.status().port;

    // A stranger speaking garbage is dropped without disturbing the SoC.
    {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        const char junk[] = "\x00\x00\x00\x05hello";
        (void)!::write(fd, junk, sizeof(junk) - 1);
        char buffer[512];
        ssize_t n = 0;
        wait_for([&] {
            n = ::recv(fd, buffer, sizeof(buffer), MSG_DONTWAIT);
            return n == 0;
        });
        ::close(fd);
    }

    {
        link::LinkEndpoint phone(phone_config(phone_store, port, "000000"));
        ok = expect(phone.start(error), "the phone starts") && ok;
        ok = expect(wait_for([&] {
                        return phone.status().state == link::LinkState::pairing_required;
                    }),
                    "a wrong code leaves the phone waiting for a code") && ok;
        ok = expect(phone.status().detail == "配对码错误", "the phone is told the code was wrong") &&
             ok;
        phone.set_pair_code("123456");
        ok = expect(wait_for([&] { return phone.connected() && soc.connected(); }),
                    "the right code pairs and connects") && ok;
        ok = expect(!soc_store.secret("phone-test").empty() &&
                        soc_store.secret("phone-test") == phone_store.secret("soc-test"),
                    "both ends keep the same derived secret") && ok;
        ok = expect(phone.status().peer_name == "glasses" && soc.status().peer_name == "iPhone",
                    "each end knows the other's name") && ok;

        ok = expect(phone.send("{\"type\":\"hello_app\",\"n\":1}"), "the phone sends") && ok;
        link::LinkMessage message;
        ok = expect(wait_for([&] { return soc.receive(message); }) && message.type == "hello_app",
                    "the SoC receives application frames") && ok;
    }
    ok = expect(wait_for([&] { return soc.status().state == link::LinkState::listening; }),
                "the SoC notices the phone left") && ok;

    // Reconnect with the stored secret: no code needed.
    {
        link::LinkEndpoint phone(phone_config(phone_store, port, ""));
        phone.start(error);
        ok = expect(wait_for([&] { return phone.connected(); }),
                    "a paired phone reconnects without a code") && ok;
        soc.forget("phone-test");
        ok = expect(wait_for([&] {
                        return phone.status().state == link::LinkState::pairing_required;
                    }),
                    "after the SoC forgets the phone it must pair again") && ok;
        ok = expect(soc_store.secret("phone-test").empty(), "the SoC dropped the secret") && ok;
    }

    // A phone with a stale secret is refused and drops it.
    {
        link::MemoryPairingStore stale;
        stale.put({"soc-test", "glasses", std::string(64, 'a')});
        link::LinkEndpoint phone(phone_config(stale, port, ""));
        phone.start(error);
        ok = expect(wait_for([&] {
                        return phone.status().state == link::LinkState::pairing_required;
                    }),
                    "a stale secret leads back to pairing") && ok;
        ok = expect(stale.secret("soc-test").empty(), "the stale secret is dropped") && ok;
    }
    return ok;
}

// The glasses' display for the test.
class CapturingOutput final : public IAgentOutput {
public:
    bool publish(const AgentResponse& response) noexcept override {
        responses.push_back(response);
        return true;
    }
    std::vector<AgentResponse> responses;
};

bool test_remote_core() {
    link::MemoryPairingStore soc_store;
    link::MemoryPairingStore phone_store;
    link::LinkEndpoint soc_link(soc_config(soc_store));
    std::string error;
    soc_link.start(error);
    auto phone_link = std::make_unique<link::LinkEndpoint>(
        phone_config(phone_store, soc_link.status().port, "123456"));
    phone_link->start(error);
    bool ok = expect(wait_for([&] { return phone_link->connected() && soc_link.connected(); }),
                     "the pair connects");

    // Phone: its own model backends serve the glasses.
    linux_port::StubTaskRouter phone_router;
    linux_port::StubInferenceEngine phone_engine;
    auto service = std::make_unique<link::LinkService>(*phone_link, phone_router, phone_engine);

    // Glasses: a full core whose routing and inference go over the link.
    link::LinkRemote remote(soc_link, 5000);
    link::LinkTaskRouter router(remote);
    link::LinkInferenceEngine inference(remote);
    linux_port::FixedEventQueue events;
    linux_port::LinuxAgentStore store;
    linux_port::ApproxTokenCounter tokens;
    linux_port::BoundedExtractiveCompressor compressor;
    linux_port::DemoToolExecutor tools;
    linux_port::LoopbackNetworkClient network;
    linux_port::StaticToolPolicy policy;
    policy.set("echo", ToolVerdict::allow);
    CapturingOutput output;
    struct NoRules final : IRuleEngine {
        bool evaluate(const AgentEvent&, AgentDecision&) noexcept override { return false; }
    } rules;
    AgentCore core(events, store, router, store, tokens, &compressor, rules, output, &inference,
                   &network, &tools, ContextBudget{}, AgentTimeouts{5000, 0}, AgentLimits{},
                   &policy);

    std::uint32_t clock = 0;
    std::uint32_t next_id = 1;
    const auto say = [&](const char* text) {
        AgentEvent event;
        event.id = next_id++;
        event.timestamp_ms = 1764400000000ULL + event.id;
        event.text.assign(text);
        events.try_push(event);
    };
    const auto run_until_reply = [&](std::size_t count) {
        return wait_for([&] {
            remote.pump({});
            core.tick(clock += 5);
            if (service) {
                link::LinkMessage message;
                while (phone_link->receive(message)) {
                    service->handle(message);
                }
                service->poll();
            }
            return output.responses.size() >= count;
        });
    };

    say("你好");
    ok = expect(run_until_reply(1), "the first message is answered") && ok;
    ok = expect(output.responses.size() >= 1 &&
                    output.responses[0].text.equals("Linux demo: 你好") &&
                    !output.responses[0].is_error,
                "the phone's model wrote the glasses' reply") && ok;

    say("还在吗");
    ok = expect(run_until_reply(2), "a follow-up is routed on the phone and answered") && ok;
    ok = expect(phone_router.last_request().event.text.equals("还在吗") &&
                    phone_router.last_request().has_active_task,
                "the phone router saw the glasses' task stack") && ok;
    ok = expect(output.responses[1].task_id == output.responses[0].task_id,
                "the follow-up stays in the same task") && ok;

    say("tool:眼镜工具");
    ok = expect(run_until_reply(3), "a tool round trip completes") && ok;
    ok = expect(output.responses.size() >= 3 && output.responses[2].text.equals("tool: 眼镜工具"),
                "the model's tool call ran on the glasses and the result came back") && ok;
    ok = expect(phone_engine.last_request().tools.count > 0,
                "the phone saw the glasses' tool catalog") && ok;

    // The phone goes away: the glasses still answer, visibly offline.
    service.reset();
    phone_link.reset();
    ok = expect(wait_for([&] { return !soc_link.connected(); }), "the SoC notices") && ok;
    say("今天天气");
    ok = expect(run_until_reply(4), "the glasses answer while offline") && ok;
    ok = expect(output.responses.size() >= 4 &&
                    std::string(output.responses[3].text.c_str()).find("手机未连接") == 0,
                "the offline answer says the phone is missing") && ok;
    return ok;
}

bool test_soc_input() {
    AgentEvent event;
    std::string error;
    bool ok = expect(link::read_soc_input(link::soc_input_frame("text", "打开导航"), event, error) &&
                         event.kind == EventKind::user_text && event.text.equals("打开导航"),
                     "text input from the phone");
    ok = expect(link::read_soc_input(link::soc_input_frame("wake_word", ""), event, error) &&
                    event.kind == EventKind::sensor && event.sensor == SensorCode::wake_word,
                "sensor input from the phone") && ok;
    ok = expect(!link::read_soc_input(link::soc_input_frame("laser", ""), event, error),
                "unknown kinds are rejected") && ok;
    return ok;
}

}  // namespace

int main() {
    bool ok = test_crypto();
    ok = test_codec() && ok;
    ok = test_soc_input() && ok;
    ok = test_pairing() && ok;
    ok = test_remote_core() && ok;
    if (!ok) {
        return 1;
    }
    std::cout << "All link tests passed\n";
    return 0;
}
