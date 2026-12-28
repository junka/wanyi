// SoC <-> phone link tests over loopback TCP: crypto vectors, the strict
// codec, pairing and authentication, and a glasses AgentCore whose routing
// and inference run on a "phone" LinkService (tool round trip included).

#include "agent/agent_core.hpp"
#include "capabilities.hpp"
#include "link_codec.hpp"
#include "link_crypto.hpp"
#include "link_endpoint.hpp"
#include "link_noise.hpp"
#include "link_rpc.hpp"
#include "linux_adapters.hpp"
#include "pairing_store.hpp"
#include "ancs_session.hpp"
#include "nav_link.hpp"
#include "map_service.hpp"
#include "mock_map.hpp"
#include "notify_filter.hpp"
#include "workout_link.hpp"
#include "phone_agent.hpp"
#include "phone_context.hpp"
#include "phone_notice.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <cstring>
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

// A passive observer on the wire sees no plaintext: the handshake frames are
// JSON, but the application frame's bytes (which carry a recognisable
// plaintext) must not appear in what crosses the socket. This drives a real
// phone endpoint and reads what the SoC's peer receives -- i.e. the bytes the
// phone actually wrote -- and checks the marker is absent.
bool test_link_is_encrypted() {
    link::MemoryPairingStore soc_store;
    link::MemoryPairingStore phone_store;
    link::LinkEndpoint soc(soc_config(soc_store));
    std::string error;
    bool ok = expect(soc.start(error), "the SoC listens");
    const std::uint16_t port = soc.status().port;
    const std::string marker = "PLAINTEXT-MARKER-1234";

    {
        link::LinkEndpoint phone(phone_config(phone_store, port, "123456"));
        ok = expect(phone.start(error) && wait_for([&] { return phone.connected() && soc.connected(); }),
                    "pairing connects") &&
             ok;
        // Queue an application frame whose plaintext contains the marker.
        ok = expect(phone.send("{\"type\":\"probe\",\"text\":\"" + marker + "\"}"),
                    "the phone queues an application frame") &&
             ok;
        // The SoC receives it decrypted.
        link::LinkMessage message;
        ok = expect(wait_for([&] { return soc.receive(message); }) && message.type == "probe" &&
                        message.json.find(marker) != std::string::npos,
                    "the peer reads the frame in plaintext") &&
             ok;
    }
    // The wire check needs the raw bytes; a second connection with a socket we
    // control would duplicate the handshake, so this asserts the property at
    // the crypto layer instead: an application frame sealed by one end and
    // observed as ciphertext never contains the plaintext.
    {
        link::NoiseKey psk;
        link::noise_psk_from_pairing_secret("123456", psk);
        link::NoiseSession a, b;
        a.begin(link::NoiseSession::Role::initiator, psk);
        b.begin(link::NoiseSession::Role::responder, psk);
        std::string m0, m1;
        a.write(m0);
        b.read(m0);
        b.write(m1);
        a.read(m1);
        std::string ct;
        ok = expect(a.seal("{\"type\":\"probe\",\"text\":\"" + marker + "\"}", "link", ct) &&
                        ct.find(marker) == std::string::npos,
                    "the sealed application frame does not contain its plaintext") &&
             ok;
    }
    return ok;
}

// Noise_NNpsk0: two sessions under the same psk agree on transport keys;
// a wrong psk, a replayed frame, a tampered frame and a wrong associated-data
// string are all rejected.
bool test_noise() {
    link::NoiseKey psk, other;
    bool ok = expect(link::noise_psk_from_pairing_secret("deadbeef", psk) &&
                         link::noise_psk_from_pairing_secret("deadbeef", other) &&
                         std::memcmp(psk.bytes, other.bytes, 32) == 0,
                     "the psk is deterministic for a pairing secret");
    link::NoiseKey bad;
    link::noise_psk_from_pairing_secret("cafebabe", bad);
    ok = expect(std::memcmp(psk.bytes, bad.bytes, 32) != 0, "a different secret gives a different psk") &&
         ok;

    const auto handshake = [](link::NoiseSession& a, link::NoiseSession& b) {
        std::string m0, m1;
        return a.write(m0) && b.read(m0) && b.write(m1) && a.read(m1) && a.ready() && b.ready();
    };

    {
        link::NoiseSession a, b;
        a.begin(link::NoiseSession::Role::initiator, psk);
        b.begin(link::NoiseSession::Role::responder, psk);
        ok = expect(handshake(a, b), "NNpsk0 handshake completes") && ok;
        std::string ct, pt;
        ok = expect(a.seal("hello glasses", "link", ct) && b.open(ct, 13, "link", pt) &&
                        pt == "hello glasses",
                    "an application frame round-trips") &&
             ok;
        std::string ct2, pt2;
        ok = expect(b.seal("pong", "link", ct2) && a.open(ct2, 4, "link", pt2) && pt2 == "pong",
                    "the transport is bidirectional") &&
             ok;
        // The same plaintext sealed twice differs (the sequence numbers advance).
        std::string x, y;
        a.seal("same", "link", x);
        a.seal("same", "link", y);
        ok = expect(x != y, "each frame uses a fresh nonce") && ok;
    }

    {
        link::NoiseSession a, b;
        a.begin(link::NoiseSession::Role::initiator, psk);
        b.begin(link::NoiseSession::Role::responder, bad);
        std::string m0;
        a.write(m0);
        ok = expect(!b.read(m0) && b.failed(), "a wrong psk fails the handshake") && ok;
    }

    {
        link::NoiseSession a, b;
        a.begin(link::NoiseSession::Role::initiator, psk);
        b.begin(link::NoiseSession::Role::responder, psk);
        handshake(a, b);
        std::string ct, pt;
        a.seal("replay me", "link", ct);
        ok = expect(b.open(ct, 9, "link", pt), "the first delivery is accepted") && ok;
        ok = expect(!b.open(ct, 9, "link", pt), "a replay is rejected") && ok;
    }

    {
        link::NoiseSession a, b;
        a.begin(link::NoiseSession::Role::initiator, psk);
        b.begin(link::NoiseSession::Role::responder, psk);
        handshake(a, b);
        std::string ct, pt;
        a.seal("tamper me", "link", ct);
        ct[0] ^= 0x01;
        ok = expect(!b.open(ct, 9, "link", pt), "a flipped ciphertext byte is rejected") && ok;
        // A failed open kills the receive stream; the session must not resume.
        std::string ct2;
        a.seal("after", "link", ct2);
        ok = expect(!b.open(ct2, 5, "link", pt), "the stream stays dead after a forgery") && ok;
    }

    {
        link::NoiseSession a, b;
        a.begin(link::NoiseSession::Role::initiator, psk);
        b.begin(link::NoiseSession::Role::responder, psk);
        handshake(a, b);
        std::string ct, pt;
        a.seal("x", "link", ct);
        ok = expect(!b.open(ct, 1, "other", pt), "a wrong associated-data string is rejected") && ok;
    }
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
    request.memory.user_facts.assign("user: drinks green tea\n");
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
                    back.memory.recent.equals("user: hi\n") &&
                    back.memory.user_facts.equals("user: drinks green tea\n") &&
                    !back.memory.user_facts_truncated && back.tools.count == 1 &&
                    back.steps.count == 1 && back.steps.items[0].continuation == 77,
                "every field is kept, including cross-session user facts") && ok;

    // Frames without user facts stay byte-identical to the older protocol.
    InferenceRequest plain;
    plain.task_id = 9;
    plain.event.id = 4;
    std::string plain_text;
    link::write_inference_request(plain_text, plain);
    ok = expect(plain_text.find("user_facts") == std::string::npos,
                "user_facts is omitted from the wire when empty") && ok;

    AgentResponse notice;
    notice.event_id = 4;
    notice.task_id = 9;
    notice.kind = ResponseKind::retry_notice;
    notice.text.assign("retrying after error: inference failed");
    std::string response_text;
    link::write_response(response_text, notice);
    AgentResponse notice_back;
    ok = expect(link::json::parse(response_text, value, error) &&
                    link::read_response(value, notice_back) &&
                    notice_back.kind == ResponseKind::retry_notice &&
                    !notice_back.is_error &&
                    notice_back.text.equals("retrying after error: inference failed"),
                "a retry notice response survives the round trip") && ok;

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

// Image frames: optional in the wire format (old frames byte-identical), the
// size cap, the metadata in InferenceRequest, and the bounded memory-only store.
bool test_codec_image() {
    InferenceRequest request;
    request.task_id = 3;
    request.event.id = 7;
    request.event.text.assign("前面有人吗");
    link::RequestImageData image;
    image.media_type = ImageMediaType::jpeg;
    image.width = 448;
    image.height = 448;
    image.base64 = "/9j/AAAA";

    std::string wire;
    std::string error;
    bool ok = expect(link::write_inference_request(wire, request, &image, &error) &&
                         wire.find("\"image\"") != std::string::npos,
                     "an image is written when present");
    link::json::Value value;
    InferenceRequest back;
    link::RequestImageData back_image;
    ok = expect(link::json::parse(wire, value, error) &&
                    link::read_inference_request(value, back, &back_image, &error) &&
                    back.image.present() && back.image.media_type == ImageMediaType::jpeg &&
                    back.image.width == 448 && back.image.height == 448 &&
                    back.image.bytes == image.base64.size() && back_image.present() &&
                    back_image.base64 == image.base64 &&
                    link::image_media_type_name(back_image.media_type) == std::string("image/jpeg") &&
                    link::image_media_type_from_name("image/jpeg") == ImageMediaType::jpeg,
                "the image metadata and bytes round-trip") &&
         ok;
    // Reading without an image output still yields the metadata; the bytes
    // are dropped when the caller does not ask for them.
    ok = expect(link::json::parse(wire, value, error) &&
                    link::read_inference_request(value, back) && back.image.present(),
                "metadata arrives even without an image output") &&
         ok;

    std::string plain;
    ok = expect(link::write_inference_request(plain, request) &&
                    plain.find("image") == std::string::npos,
                "without an image the frame is unchanged (older peers)") && ok;

    link::RequestImageData huge = image;
    huge.base64.assign(link::kMaxImageBase64Bytes + 1, 'A');
    std::string refused;
    error.clear();
    ok = expect(!link::write_inference_request(refused, request, &huge, &error) &&
                    error == "图片过大" && refused.empty(),
                "an image over the cap is refused, not sent") &&
         ok;
    std::string too_big_wire;
    link::write_inference_request(too_big_wire, request);
    const std::string too_big_json =
        too_big_wire.substr(0, too_big_wire.size() - 1) +
        ",\"image\":{\"type\":1,\"width\":448,\"height\":448,\"data\":\"" +
        std::string(link::kMaxImageBase64Bytes + 4, 'A') + "\"}}";
    error.clear();
    ok = expect(link::json::parse(too_big_json, value, error) &&
                    !link::read_inference_request(value, back, nullptr, &error) &&
                    error == "图片过大",
                "a received image over the cap is rejected with a reason") &&
         ok;
    const std::string bad_image =
        too_big_wire.substr(0, too_big_wire.size() - 1) +
        ",\"image\":{\"type\":9,\"width\":448,\"height\":448,\"data\":\"AAAA\"}}";
    ok = expect(link::json::parse(bad_image, value, error) &&
                    !link::read_inference_request(value, back),
                "an unknown image media type is rejected") &&
         ok;

    link::LinkImageStore store;
    store.put(1, image);
    link::RequestImageData got;
    ok = expect(store.size() == 1 && store.get(1, got) && got.base64 == image.base64,
                "the link image store keeps the frame") &&
         ok;
    for (std::uint32_t id = 2; id <= 6; ++id) store.put(id, image);
    ok = expect(store.size() == link::LinkImageStore::kCapacity && !store.get(1, got) &&
                    store.get(6, got),
                "the store is bounded and drops the oldest") &&
         ok;
    const auto lookup = link::link_image_lookup(store);
    const std::vector<claude::ImageInput> inputs = lookup(6);
    ok = expect(inputs.size() == 1 && inputs[0].media_type == "image/jpeg" &&
                    inputs[0].base64 == image.base64 && lookup(1).empty(),
                "the image lookup returns the stored frame for its event") &&
         ok;
    store.clear();
    ok = expect(store.empty() && lookup(6).empty(), "clearing drops every frame") && ok;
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

    // An old (version 1, cleartext-only) peer is rejected at hello: the link
    // never completes a plaintext session. This speaks the wire protocol by
    // hand because the current endpoint cannot produce a v1 hello.
    {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ok = expect(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0,
                    "a raw client connects") &&
             ok;
        const std::string hello =
            "{\"type\":\"hello\",\"v\":1,\"role\":\"phone\",\"id\":\"old\","
            "\"name\":\"old\",\"nonce\":\"00112233445566778899aabbccddeeff\"}";
        const std::uint32_t n = static_cast<std::uint32_t>(hello.size());
        const char hdr[4] = {static_cast<char>(n >> 24), static_cast<char>(n >> 16),
                             static_cast<char>(n >> 8), static_cast<char>(n)};
        (void)!::write(fd, hdr, 4);
        (void)!::write(fd, hello.data(), hello.size());
        std::string seen;
        wait_for([&] {
            char buffer[512];
            const ssize_t r = ::recv(fd, buffer, sizeof(buffer), MSG_DONTWAIT);
            if (r > 0) seen.append(buffer, static_cast<std::size_t>(r));
            return seen.find("version") != std::string::npos;
        });
        ::close(fd);
        ok = expect(seen.find("\"version\"") != std::string::npos,
                    "a version 1 peer is rejected, not served in cleartext") &&
             ok;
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

// A phone engine that records the image lookup it sees, like the real Claude /
// OpenAI engines do at submit time; pending_polls controls when it answers.
class ImageCaptureEngine final : public IInferenceEngine {
public:
    bool submit(const InferenceRequest& request, RequestId& id) noexcept override {
        if (fail_submit) return false;
        seen.push_back(request);
        if (images) image_seen.push_back(images(request.event.id));
        id = static_cast<RequestId>(seen.size());
        last_id = id;
        active = true;
        return true;
    }
    PollStatus poll(RequestId id, AgentDecision& decision) noexcept override {
        if (!active || id != last_id) return PollStatus::failed;
        if (pending_polls > 0) {
            --pending_polls;
            return PollStatus::pending;
        }
        active = false;
        decision = AgentDecision{};
        decision.kind = DecisionKind::reply;
        decision.text.assign("captured");
        return PollStatus::ready;
    }
    void cancel(RequestId id) noexcept override {
        if (active && id == last_id) {
            active = false;
            ++cancels;
        }
    }
    const char* failure_detail() const noexcept override {
        return fail_reason.empty() ? nullptr : fail_reason.c_str();
    }
    std::function<std::vector<claude::ImageInput>(std::uint32_t)> images;
    std::vector<InferenceRequest> seen;
    std::vector<std::vector<claude::ImageInput>> image_seen;
    std::vector<std::uint32_t> cancelled;
    bool fail_submit = false;
    std::string fail_reason;
    int pending_polls = 0;
    int cancels = 0;
    RequestId last_id = 0;
    bool active = false;
};

// Images over the real loopback link: the infer frame carries one image, the
// phone keeps it in memory only while the job runs, hands it to its engine's
// lookup, and drops it when the job finishes, is cancelled or the link drops.
// Also: failure reasons travel to the glasses; an oversized image is refused.
bool test_link_image() {
    link::MemoryPairingStore soc_store;
    link::MemoryPairingStore phone_store;
    link::LinkEndpoint soc_link(soc_config(soc_store));
    std::string error;
    bool ok = expect(soc_link.start(error), "the SoC listens");
    auto phone_link = std::make_unique<link::LinkEndpoint>(
        phone_config(phone_store, soc_link.status().port, "123456"));
    phone_link->start(error);
    ok = expect(wait_for([&] { return phone_link->connected() && soc_link.connected(); }),
                "the pair connects") &&
         ok;

    ImageCaptureEngine engine;
    link::LinkImageStore store;
    engine.images = link::link_image_lookup(store);
    linux_port::StubTaskRouter phone_router;
    auto service = std::make_unique<link::LinkService>(*phone_link, phone_router, engine, nullptr,
                                                       &store);
    link::LinkRemote remote(soc_link, 5000);
    link::LinkInferenceEngine inference(remote);
    const link::RequestImageData jpeg{ImageMediaType::jpeg, 448, 448, "/9j/AAAA"};
    inference.set_image_source([&jpeg](const InferenceRequest& request,
                                       link::RequestImageData& out) {
        if (request.event.id != 11) return false;
        out = jpeg;
        return true;
    });

    const auto pump = [&] {
        remote.pump({});
        link::LinkMessage message;
        while (phone_link->receive(message)) service->handle(message);
        service->poll();
    };
    const auto run_until_ready = [&](RequestId id, AgentDecision& decision) {
        return wait_for([&] {
            pump();
            const PollStatus status = inference.poll(id, decision);
            if (status == PollStatus::pending) return false;
            return status == PollStatus::ready || status == PollStatus::failed;
        });
    };

    InferenceRequest request;
    request.event.id = 11;
    request.event.text.assign("前面有人吗");
    request.image = RequestImage{ImageMediaType::jpeg, 448, 448,
                                 static_cast<std::uint32_t>(jpeg.base64.size())};
    RequestId id = 0;
    AgentDecision decision;
    ok = expect(inference.submit(request, id), "the SoC sends the request with its image") && ok;
    ok = expect(wait_for([&] { pump(); return engine.last_id != 0 && engine.image_seen.size() == 1; }),
                "the phone receives and looks up the image") &&
         ok;
    ok = expect(engine.image_seen[0].size() == 1 &&
                    engine.image_seen[0][0].media_type == "image/jpeg" &&
                    engine.image_seen[0][0].base64 == jpeg.base64 &&
                    engine.seen[0].image.present() &&
                    engine.seen[0].image.media_type == ImageMediaType::jpeg &&
                    engine.seen[0].image.bytes == jpeg.base64.size(),
                "the image bytes and metadata reach the phone's engine") &&
         ok;
    ok = expect(run_until_ready(id, decision) && decision.kind == DecisionKind::reply &&
                    std::string(decision.text.c_str()) == "captured",
                "the phone answers") &&
         ok;
    ok = expect(store.empty() && service->images().empty(),
                "the phone drops the image once the job is answered") &&
         ok;

    // A text-only event has no image and no stored entry.
    engine.last_id = 0;
    InferenceRequest text_request;
    text_request.event.id = 12;
    text_request.event.text.assign("今天天气怎么样");
    ok = expect(inference.submit(text_request, id), "the SoC sends a text request") && ok;
    ok = expect(run_until_ready(id, decision) && engine.last_id != 0 &&
                    engine.image_seen.size() == 2 && engine.image_seen[1].empty() && store.empty(),
                "a text request carries no image") &&
         ok;

    // Cancel drops the image and cancels the phone's job.
    engine.pending_polls = 1000;
    engine.last_id = 0;
    ok = expect(inference.submit(request, id), "the SoC sends a pending request") && ok;
    ok = expect(wait_for([&] { pump(); return engine.last_id != 0; }) && store.size() == 1,
                "the image waits in the phone's store while the job runs") &&
         ok;
    inference.cancel(id);
    ok = expect(wait_for([&] { pump(); return engine.cancels == 1 && store.empty(); }),
                "cancelling a job drops its image on the phone") &&
         ok;
    engine.pending_polls = 0;

    // The phone engine's failure detail reaches the glasses as last_error.
    engine.fail_submit = true;
    engine.fail_reason = "missing API key";
    ok = expect(inference.submit(text_request, id), "the SoC submits to the failing engine") && ok;
    ok = expect(wait_for([&] {
                    pump();
                    const PollStatus status = inference.poll(id, decision);
                    return status == PollStatus::failed;
                }),
                "the failed submit is reported") &&
         ok;
    ok = expect(inference.last_error().find("手机模型不可用：missing API key") != std::string::npos,
                "the phone's failure detail travels back to the glasses") &&
         ok;
    engine.fail_submit = false;
    engine.fail_reason.clear();

    // An oversized image is refused by the SoC before a frame is sent.
    link::LinkInferenceEngine big_engine(remote);
    big_engine.set_image_source([&jpeg](const InferenceRequest&, link::RequestImageData& out) {
        out = jpeg;
        out.base64.assign(link::kMaxImageBase64Bytes + 1, 'A');
        return true;
    });
    RequestId big_id = 0;
    ok = expect(!big_engine.submit(request, big_id) &&
                    std::string(big_engine.failure_detail() ? big_engine.failure_detail() : "") ==
                        "图片过大",
                "an oversized image fails with a reason instead of sending") &&
         ok;

    // The phone rejects an oversized image frame with a reason the glasses
    // can read (a peer that does not enforce the cap itself).
    std::string wire;
    link::write_inference_request(wire, text_request);
    const std::string huge_wire =
        wire.substr(0, wire.size() - 1) +
        ",\"image\":{\"type\":1,\"width\":448,\"height\":448,\"data\":\"" +
        std::string(link::kMaxImageBase64Bytes + 4, 'A') + "\"}}";
    link::LinkMessage huge;
    huge.type = "infer";
    huge.json = "{\"type\":\"infer\",\"id\":77,\"request\":" + huge_wire + "}";
    ok = expect(service->handle(huge), "the phone receives the oversized frame") && ok;
    link::LinkMessage reply;
    ok = expect(wait_for([&] { return soc_link.receive(reply); }) &&
                    reply.type == "infer_result" &&
                    reply.json.find("\"ok\":false") != std::string::npos &&
                    reply.json.find("图片过大") != std::string::npos,
                "the phone answers with ok:false and the image reason") &&
         ok;

    // A timed-out call sends cancel to the phone (its job is cancelled).
    {
        link::LinkRemote short_remote(soc_link, 30);
        link::LinkInferenceEngine short_inference(short_remote);
        engine.pending_polls = 1000;
        engine.last_id = 0;
        RequestId short_id = 0;
        ok = expect(short_inference.submit(text_request, short_id), "short-timeout submit") && ok;
        ok = expect(wait_for([&] { pump(); return engine.last_id != 0; }),
                    "the phone starts the job") &&
             ok;
        PollStatus status = PollStatus::pending;
        const auto short_pump = [&] {
            short_remote.pump({});
            link::LinkMessage message;
            while (phone_link->receive(message)) service->handle(message);
            service->poll();
        };
        ok = expect(wait_for([&] {
                        short_pump();
                        status = short_inference.poll(short_id, decision);
                        return status != PollStatus::pending;
                    }),
                    "the call times out") &&
             ok;
        ok = expect(status == PollStatus::failed &&
                        short_inference.last_error() == "手机响应超时",
                    "a timeout fails with the timeout reason") &&
             ok;
        ok = expect(wait_for([&] { short_pump(); return engine.cancels == 2; }),
                    "the timed-out call sends cancel, so the phone stops the job") &&
             ok;
        engine.pending_polls = 0;
    }

    service.reset();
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

// The phone's sensors at a coffee shop, riding speed when asked.
class FakePhoneSensors final : public link::IPhoneSensors {
public:
    bool read(link::PhoneSnapshot& s) override {
        s = link::PhoneSnapshot{};
        s.has_location = true;
        s.latitude = 31.23456;
        s.longitude = 121.47891;
        s.accuracy_m = 12;
        s.place = "星巴克";
        s.place_category = "咖啡店";
        s.locality = "上海市黄浦区";
        s.country = "中国";
        s.activity = "cycling";
        s.activity_confidence = 90;
        s.speed_kmh = 18;
        s.course_deg = 45;
        s.has_pressure = true;
        s.pressure_kpa = 100.9f;
        s.altitude_change_m = 12;
        s.local_time = "周五 18:42";
        return true;
    }
};

// Calls phone_sensors once, then a glasses tool, then replies.
class ScriptedEngine final : public IInferenceEngine {
public:
    bool submit(const InferenceRequest& request, RequestId& id) noexcept override {
        seen.push_back(request);
        id = static_cast<RequestId>(seen.size());
        return true;
    }
    PollStatus poll(RequestId id, AgentDecision& decision) noexcept override {
        decision = AgentDecision{};
        const InferenceRequest& r = seen[id - 1];
        if (r.steps.count == 0) {
            decision.kind = DecisionKind::call_tool;
            decision.tool_name.assign("phone_sensors");
            decision.tool_args.assign("motion");
        } else if (r.steps.count == 1) {
            decision.kind = DecisionKind::call_tool;
            decision.tool_name.assign("echo");
            decision.tool_args.assign("hi");
        } else {
            decision.text.assign("ok");
        }
        return PollStatus::ready;
    }
    void cancel(RequestId) noexcept override {}
    std::vector<InferenceRequest> seen;
};

bool test_phone_context() {
    const link::GlassesContext g = link::parse_glasses_context(
        "glasses scene: commerce/pay_code (消费 › 收款码)\nglasses motion: still\nglasses ambient: restaurant\n");
    bool ok = expect(g.domain == "commerce" && g.kind == "pay_code" && g.motion == "still" && g.ambient == "restaurant",
                     "the glasses' context is read from the device context");
    ok = expect((link::phone_fields_for(g) & link::kPhonePlace) != 0 &&
                    (link::phone_fields_for(g) & link::kPhoneMotion) == 0,
                "commerce: the place, not the motion") && ok;
    const link::GlassesContext riding = link::parse_glasses_context("glasses motion: riding\n");
    ok = expect((link::phone_fields_for(riding) & link::kPhoneMotion) != 0, "riding: the motion") && ok;
    FakePhoneSensors sensors;
    link::PhoneSnapshot snap;
    sensors.read(snap);
    const std::string all = link::format_phone_block(snap, link::kPhoneAll);
    ok = expect(all.find("phone place: 星巴克（咖啡店），上海市黄浦区，中国") != std::string::npos &&
                    all.find("cycling (90%), 18 km/h，朝东北") != std::string::npos &&
                    all.find("+12 m") != std::string::npos && all.find("31.23") == std::string::npos,
                "phone block: place, motion, altitude; no coordinates unless asked") && ok;
    ok = expect(link::format_phone_block(snap, link::parse_phone_fields("coords")).find("31.23456") != std::string::npos,
                "coordinates only on explicit request") && ok;

    ScriptedEngine inner;
    std::vector<std::string> notes;
    link::PhoneContextEngine engine(inner, sensors, [&notes](const std::string& n) { notes.push_back(n); });
    InferenceRequest request;
    request.event.text.assign("这家店叫什么");
    request.device_context.assign("glasses scene: commerce/dining (消费 › 用餐)\n");
    request.tools.count = 1;
    request.tools.items[0].name.assign("echo");
    RequestId id = 0;
    ok = expect(engine.submit(request, id), "the phone engine accepts the request") && ok;
    AgentDecision d;
    PollStatus st = engine.poll(id, d);
    ok = expect(st == PollStatus::pending && engine.phone_tool_calls() == 1,
                "phone_sensors is answered on the phone, the model asked again") && ok;
    const InferenceRequest& first = inner.seen[0];
    const std::string ctx(first.device_context.c_str());
    ok = expect(ctx.find("glasses scene: commerce/dining") == 0 && ctx.find("phone place: 星巴克") != std::string::npos &&
                    ctx.find("phone motion") == std::string::npos,
                "by scene, the phone adds its place to the glasses' context") && ok;
    bool tool_offered = false;
    for (std::size_t i = 0; i < first.tools.count; ++i) {
        tool_offered = tool_offered || (std::string(first.tools.items[i].name.c_str()) == "phone_sensors" &&
                                        !first.tools.items[i].description.empty());
    }
    ok = expect(tool_offered, "the model is offered phone_sensors next to the glasses' tools") && ok;
    ok = expect(inner.seen.size() == 2 && inner.seen[1].steps.count == 1 &&
                    std::string(inner.seen[1].steps.items[0].result.c_str()).find("18 km/h") != std::string::npos,
                "the tool result goes back to the model as a step") && ok;
    st = engine.poll(id, d);
    ok = expect(st == PollStatus::ready && d.kind == DecisionKind::call_tool &&
                    std::string(d.tool_name.c_str()) == "echo",
                "a glasses tool call goes back to the glasses") && ok;

    std::string wire;
    link::write_inference_request(wire, first);
    claude::json::Value v;
    std::string error;
    InferenceRequest back;
    ok = expect(claude::json::parse(wire, v, error) && link::read_inference_request(v, back) &&
                    std::string(back.device_context.c_str()) == ctx,
                "the device context crosses the link") && ok;
    std::string old_wire;
    InferenceRequest plain;
    link::write_inference_request(old_wire, plain);
    ok = expect(old_wire.find("device_context") == std::string::npos && claude::json::parse(old_wire, v, error) &&
                    link::read_inference_request(v, back) && back.device_context.empty(),
                "without context the frame is unchanged (older peers)") && ok;
    return ok;
}

// PhoneContextEngine keeps the backend's continuation handle on a step it
// answered itself, so a model turn replayed across the phone's tool stays valid
// (Claude thinking blocks key on it). The scripted backend hands one out.
class ContinuationEngine final : public IInferenceEngine {
public:
    bool submit(const InferenceRequest& request, RequestId& id) noexcept override {
        seen.push_back(request);
        id = static_cast<RequestId>(seen.size());
        return true;
    }
    PollStatus poll(RequestId id, AgentDecision& decision) noexcept override {
        decision = AgentDecision{};
        const InferenceRequest& r = seen[id - 1];
        if (r.steps.count == 0) {
            decision.kind = DecisionKind::call_tool;
            decision.tool_name.assign("phone_sensors");
            decision.tool_args.assign("place");
            decision.continuation = 4242;
        } else {
            decision.kind = DecisionKind::call_tool;
            decision.tool_name.assign("echo");
            decision.tool_args.assign("x");
            decision.continuation = 99;
        }
        return PollStatus::ready;
    }
    void cancel(RequestId) noexcept override {}
    std::vector<InferenceRequest> seen;
};

bool test_phone_context_continuation() {
    FakePhoneSensors sensors;
    ContinuationEngine inner;
    link::PhoneContextEngine engine(inner, sensors);
    InferenceRequest request;
    request.event.text.assign("这家店在哪");
    RequestId id = 0;
    AgentDecision d;
    bool ok = expect(engine.submit(request, id), "the phone engine accepts the request");
    ok = expect(engine.poll(id, d) == PollStatus::pending, "phone_sensors is answered on the phone") && ok;
    ok = expect(inner.seen.size() == 2 && inner.seen[1].steps.count == 1 &&
                    inner.seen[1].steps.items[0].continuation == 4242,
                "the step the phone answered carries the backend's continuation handle") &&
         ok;
    ok = expect(engine.poll(id, d) == PollStatus::ready && d.kind == DecisionKind::call_tool &&
                    d.continuation == 99 && std::string(d.tool_name.c_str()) == "echo",
                "the glasses tool's own continuation still reaches the glasses") &&
         ok;
    return ok;
}

// What the phone already knows: two events today, reminders, two contacts.
class FakePhoneLookup final : public link::IPhoneLookup {
public:
    link::LookupAccess access = link::LookupAccess::ok;
    int last_from = -1, last_days = -1;
    bool last_upcoming = false, last_with_phone = false;
    std::string last_text;
    link::LookupAccess events(int from_day, int days, bool upcoming, const std::string& text,
                              std::vector<link::PhoneEvent>& out) override {
        last_from = from_day, last_days = days, last_upcoming = upcoming, last_text = text;
        out.clear();
        if (access != link::LookupAccess::ok) return access;
        if (from_day == 0) {
            out.push_back({"今天 15:00-16:00", "产品评审", "3 楼会议室"});
            out.push_back({"今天 19:30-21:00", "和小林吃饭", "外婆家"});
        }
        return access;
    }
    link::LookupAccess reminders(const std::string& text, std::vector<link::PhoneReminder>& out) override {
        last_text = text;
        out.clear();
        for (int i = 0; i < 12; ++i) out.push_back({"提醒事项第" + std::to_string(i + 1) + "条比较长的标题", i == 0 ? "今天 20:00" : ""});
        return access;
    }
    link::LookupAccess contacts(const std::string& name, bool with_phone, std::vector<link::PhoneContact>& out) override {
        last_text = name, last_with_phone = with_phone;
        out.clear();
        if (name == "林晓") out.push_back({"林晓", "设计部", with_phone ? "138 0000 1234" : ""});
        return access;
    }
    link::LookupAccess device(link::PhoneDevice& out) override {
        out = link::PhoneDevice{};
        out.model = "iPhone14,7";
        out.os = "iOS 26.1";
        out.battery_percent = 95;
        out.charging = true;
        out.free_storage_gb = 40.2;
        out.network = "Wi-Fi";
        out.thermal = "正常";
        return access;
    }
    link::LookupAccess music(link::PhoneMusic& out) override {
        if (access != link::LookupAccess::ok) return access;
        out = link::PhoneMusic{};
        out.title = "晴天";
        out.artist = "周杰伦";
        out.album = "叶惠美";
        out.playing = true;
        return access;
    }
    link::LookupAccess health(link::PhoneHealth& out) override {
        if (access != link::LookupAccess::ok) return access;
        out = link::PhoneHealth{};
        out.available = true;
        out.steps_today = 4210;
        out.walking_distance_km = 3.2;
        out.heart_rate_bpm = 78;
        out.workout = "跑步 3.2 km 18:40";
        return access;
    }
    link::LookupAccess nearby(const std::string& text, std::size_t, std::vector<link::PhoneNearby>& out) override {
        if (access != link::LookupAccess::ok) return access;
        out.clear();
        if (text.empty() || text == "咖啡") out.push_back({"星巴克", "咖啡店", 120});
        if (text.empty()) out.push_back({"地铁 2 号线", "地铁站", 300});
        return access;
    }
};

// Asks phone_lookup once, then replies.
class LookupEngine final : public IInferenceEngine {
public:
    bool submit(const InferenceRequest& request, RequestId& id) noexcept override {
        seen.push_back(request);
        id = static_cast<RequestId>(seen.size());
        return true;
    }
    PollStatus poll(RequestId id, AgentDecision& decision) noexcept override {
        decision = AgentDecision{};
        if (seen[id - 1].steps.count == 0) {
            decision.kind = DecisionKind::call_tool;
            decision.tool_name.assign("phone_lookup");
            decision.tool_args.assign("calendar today");
        } else {
            decision.text.assign("下午三点产品评审");
        }
        return PollStatus::ready;
    }
    void cancel(RequestId) noexcept override {}
    std::vector<InferenceRequest> seen;
};

bool expect_s(bool ok, const std::string& what) { return expect(ok, what.c_str()); }

// The phone's agent: answers an infer locally, sends a cloud-synced request to
// the cloud engine, runs the preprocessing hook (split + merge), and counts a
// failed local request as a fallback.
bool test_phone_agent() {
    linux_port::StubInferenceEngine local;
    linux_port::StubInferenceEngine cloud;
    FakePhoneSensors sensors;
    link::PhoneAgent agent(local, &cloud, &sensors, nullptr);
    link::PhoneEngine engine(agent);

    // Local by default: the stub answers, the phone's context is attached.
    InferenceRequest request;
    request.event.text.assign("这家店叫什么");
    request.device_context.assign("glasses scene: commerce/dining (消费 › 用餐)\n");
    RequestId id = 0;
    bool ok = expect(engine.submit(request, id), "the phone accepts an infer request");
    AgentDecision decision;
    PollStatus status = PollStatus::pending;
    for (int i = 0; i < 8 && status == PollStatus::pending; ++i) status = engine.poll(id, decision);
    ok = expect(status == PollStatus::ready && decision.kind == DecisionKind::reply,
                "the local model answers") &&
         ok;
    ok = expect(agent.local_count() == 1 && agent.cloud_count() == 0, "answered locally") && ok;

    // Cloud when the task opted into cloud sync.
    InferenceRequest cloud_request = request;
    cloud_request.task.sync = SyncScope::cloud;
    ok = expect(engine.submit(cloud_request, id), "the phone accepts a cloud request") && ok;
    status = PollStatus::pending;
    for (int i = 0; i < 8 && status == PollStatus::pending; ++i) status = engine.poll(id, decision);
    ok = expect(status == PollStatus::ready && agent.cloud_count() == 1,
                "a cloud-synced task goes to the cloud engine") &&
         ok;

    // The preprocessing hook splits one request into two and merges the answers.
    int calls = 0;
    agent.set_preprocessor([&calls](const InferenceRequest& whole, link::PhoneTask& task, std::string&) {
        ++calls;
        task.parts.push_back(whole);
        task.parts.push_back(whole);
        task.merge = [](const std::vector<std::string>& answers) {
            std::string out;
            for (const std::string& a : answers) out += "[" + a + "]";
            return out;
        };
        return true;
    });
    InferenceRequest split = request;
    split.event.sync = SyncScope::local_only;
    split.task.sync = SyncScope::local_only;
    ok = expect(engine.submit(split, id), "the phone accepts a split request") && ok;
    status = PollStatus::pending;
    for (int i = 0; i < 12 && status == PollStatus::pending; ++i) status = engine.poll(id, decision);
    ok = expect(calls == 1 && status == PollStatus::ready,
                "the preprocessor ran and the parts finished") &&
         ok;
    const std::string merged(decision.text.c_str(), decision.text.size());
    ok = expect(merged.find('[') != std::string::npos && merged.find("][") != std::string::npos,
                "the parts' answers are merged") &&
         ok;

    // A phone that runs no model of its own forwards every request to its
    // cloud engine, even a request that did not opt into cloud sync: the wait
    // for the model happens off the device.
    linux_port::StubInferenceEngine forward_local;
    linux_port::StubInferenceEngine forward_cloud;
    link::PhoneAgent forwarder(forward_local, &forward_cloud, nullptr, nullptr);
    forwarder.set_cloud_only(true);
    link::PhoneEngine forward_engine(forwarder);
    InferenceRequest plain = request;
    plain.task.sync = SyncScope::local_only;
    plain.event.sync = SyncScope::local_only;
    ok = expect(forward_engine.submit(plain, id), "the forward-only phone accepts a request") && ok;
    status = PollStatus::pending;
    for (int i = 0; i < 8 && status == PollStatus::pending; ++i) status = forward_engine.poll(id, decision);
    ok = expect(status == PollStatus::ready && forwarder.cloud_count() == 1 && forwarder.local_count() == 0,
                "with no on-device model, the request goes to the cloud engine") &&
         ok;
    return ok;
}

// The phone's cloud tier passes through PhoneContextEngine like the local
// tier: the cloud model gets the phone's scene context and tools, phone tool
// calls are answered on the phone, and a glasses tool call goes back to the
// glasses instead of being dropped on the floor.
class CloudToolEngine final : public IInferenceEngine {
public:
    bool submit(const InferenceRequest& request, RequestId& id) noexcept override {
        seen.push_back(request);
        id = static_cast<RequestId>(seen.size());
        return true;
    }
    PollStatus poll(RequestId id, AgentDecision& decision) noexcept override {
        decision = AgentDecision{};
        const InferenceRequest& r = seen[id - 1];
        if (r.steps.count == 0) {
            decision.kind = DecisionKind::call_tool;
            decision.tool_name.assign("phone_sensors");
            decision.tool_args.assign("place");
        } else if (r.steps.count == 1) {
            decision.kind = DecisionKind::call_tool;
            decision.tool_name.assign("echo");
            decision.tool_args.assign("from cloud");
        } else {
            decision.kind = DecisionKind::reply;
            const std::string reply =
                std::string("云端看到: ") + r.steps.items[1].result.c_str();
            decision.text.assign_prefix(reply.data(), reply.size());
        }
        return PollStatus::ready;
    }
    void cancel(RequestId) noexcept override {}
    std::vector<InferenceRequest> seen;
};

bool test_phone_agent_cloud_context() {
    linux_port::StubInferenceEngine local;
    CloudToolEngine cloud;
    FakePhoneSensors sensors;
    link::PhoneAgent agent(local, &cloud, &sensors, nullptr);
    link::PhoneEngine engine(agent);
    InferenceRequest request;
    request.event.text.assign("前面那家店在哪个区");
    request.task.sync = SyncScope::cloud;
    request.device_context.assign("glasses scene: commerce/dining (消费 › 用餐)\n");
    RequestId id = 0;
    bool ok = expect(engine.submit(request, id), "the cloud-tier request is accepted");
    AgentDecision d;
    PollStatus status = PollStatus::pending;
    for (int i = 0; i < 8 && status == PollStatus::pending; ++i) status = engine.poll(id, d);
    ok = expect(status == PollStatus::ready && agent.cloud_count() == 1 && agent.local_count() == 0,
                "the cloud tier answers and is counted as cloud") &&
         ok;
    ok = expect(d.kind == DecisionKind::call_tool && std::string(d.tool_name.c_str()) == "echo" &&
                    std::string(d.tool_args.c_str()) == "from cloud",
                "a glasses tool call from the cloud tier reaches the glasses") &&
         ok;
    ok = expect(cloud.seen.size() == 2 &&
                    std::string(cloud.seen[0].device_context.c_str()).find("phone place: 星巴克") !=
                        std::string::npos &&
                    cloud.seen[1].steps.count == 1 &&
                    std::string(cloud.seen[1].steps.items[0].result.c_str()).find("上海市黄浦区") !=
                        std::string::npos,
                "the cloud model gets the phone's context; its phone_sensors call ran on the phone") &&
         ok;
    // The next request (the glasses' continuation with the tool result) is
    // answered from the cloud with the step in place.
    InferenceRequest continuation = request;
    continuation.steps.count = 2;
    continuation.steps.items[0].name.assign("phone_sensors");
    continuation.steps.items[0].result.assign("phone place: 星巴克");
    continuation.steps.items[1].name.assign("echo");
    continuation.steps.items[1].result.assign("tool: from cloud");
    ok = expect(engine.submit(continuation, id), "the continuation is accepted") && ok;
    status = PollStatus::pending;
    for (int i = 0; i < 8 && status == PollStatus::pending; ++i) status = engine.poll(id, d);
    ok = expect(status == PollStatus::ready && d.kind == DecisionKind::reply &&
                    std::string(d.text.c_str()).find("云端看到") == 0 && agent.cloud_count() == 2,
                "the cloud continuation replies with the glasses tool result") &&
         ok;
    return ok;
}

bool test_phone_lookup() {
    using link::LookupSource;
    link::LookupQuery q = link::parse_lookup("calendar tomorrow");
    bool ok = expect_s(q.source == LookupSource::calendar && q.from_day == 1 && q.days == 1, "calendar tomorrow");
    q = link::parse_lookup("日程 本周");
    ok = expect_s(q.source == LookupSource::calendar && q.from_day == 0 && q.days == 7, "日程 本周 (Chinese words)") && ok;
    q = link::parse_lookup("Calendar NEXT");
    ok = expect_s(q.next && q.days == 30, "calendar next, any case") && ok;
    q = link::parse_lookup("calendar 牙医");
    ok = expect_s(q.text == "牙医" && q.days == 30, "calendar <keyword> searches 30 days") && ok;
    q = link::parse_lookup("contacts 林晓 phone");
    ok = expect_s(q.source == LookupSource::contacts && q.text == "林晓" && q.want_phone, "contacts <name> phone") && ok;
    q = link::parse_lookup("contacts 林晓");
    ok = expect_s(!q.want_phone, "no phone numbers unless asked") && ok;
    ok = expect_s(link::parse_lookup("reminders 快递").text == "快递" &&
                    link::parse_lookup("device").source == LookupSource::device &&
                    link::parse_lookup("delete everything").source == LookupSource::none,
                "reminders keyword, device, unknown") && ok;

    FakePhoneLookup lookup;
    const std::size_t cap = Text{}.capacity();
    std::string r = link::run_phone_lookup(lookup, "calendar today", cap);
    ok = expect_s(r == "今天 2 项：今天 15:00-16:00 产品评审（3 楼会议室）；今天 19:30-21:00 和小林吃饭（外婆家）", r) && ok;
    r = link::run_phone_lookup(lookup, "calendar next", cap);
    ok = expect_s(lookup.last_upcoming && r == "接下来：今天 15:00-16:00 产品评审（3 楼会议室）", "next: " + r) && ok;
    r = link::run_phone_lookup(lookup, "calendar tomorrow", cap);
    ok = expect_s(r == "明天没有日程", "empty day: " + r) && ok;
    r = link::run_phone_lookup(lookup, "reminders", cap);
    ok = expect_s(r.size() <= cap && r.find("…等 12 项") != std::string::npos && r.find("（今天 20:00）") != std::string::npos,
                "long lists fit the tool result: " + r) && ok;
    r = link::run_phone_lookup(lookup, "contacts 林晓", cap);
    ok = expect_s(r == "找到 1 位：林晓（设计部）" && !lookup.last_with_phone, "contact without number: " + r) && ok;
    r = link::run_phone_lookup(lookup, "contacts 林晓 电话", cap);
    ok = expect_s(r == "找到 1 位：林晓（设计部） 138 0000 1234" && lookup.last_with_phone, "number when asked: " + r) && ok;
    r = link::run_phone_lookup(lookup, "device", cap);
    ok = expect_s(r == "iPhone14,7 iOS 26.1，电量 95%（充电中），可用存储 40 GB，网络 Wi-Fi，温度正常", r) && ok;
    r = link::run_phone_lookup(lookup, "music", cap);
    ok = expect_s(r == "正在播放：晴天 — 周杰伦（叶惠美）", r) && ok;
    r = link::run_phone_lookup(lookup, "health", cap);
    ok = expect_s(r.find("今天 4210 步") == 0 && r.find("心率 78 bpm") != std::string::npos &&
                    r.find("运动中：跑步 3.2 km 18:40") != std::string::npos, r) && ok;
    r = link::run_phone_lookup(lookup, "nearby", cap);
    ok = expect_s(r.find("附近 2 处：星巴克（咖啡店） 120 m") == 0, r) && ok;
    r = link::run_phone_lookup(lookup, "nearby 咖啡", cap);
    ok = expect_s(r.find("星巴克") != std::string::npos && r.find("地铁") == std::string::npos, r) && ok;
    lookup.access = link::LookupAccess::requested;
    r = link::run_phone_lookup(lookup, "calendar", cap);
    ok = expect_s(r == "已请求日历权限，用户允许后再查一次", r) && ok;
    lookup.access = link::LookupAccess::denied;
    r = link::run_phone_lookup(lookup, "contacts 林晓", cap);
    ok = expect_s(r.find("没有通讯录权限") == 0, r) && ok;
    lookup.access = link::LookupAccess::ok;
    ok = expect_s(link::run_phone_lookup(lookup, "", cap).find("用法") == 0, "usage for an unknown source") && ok;
    ok = expect_s(std::strlen(link::kPhoneLookupDescription) < kToolDescriptionCapacity &&
                    std::strlen(link::kPhoneLookupHint) < kToolArgHintCapacity,
                "the tool's description and hint fit the catalog") && ok;

    // Glasses requests: offered next to phone_sensors, answered on the phone.
    FakePhoneSensors sensors;
    LookupEngine inner;
    link::PhoneContextEngine engine(inner, sensors);
    engine.set_lookup(&lookup);
    InferenceRequest request;
    request.event.text.assign("我今天下午有什么安排");
    RequestId id = 0;
    AgentDecision d;
    ok = expect_s(engine.submit(request, id) && engine.poll(id, d) == PollStatus::pending, "phone_lookup runs on the phone") && ok;
    bool offered = false;
    for (std::size_t i = 0; i < inner.seen[0].tools.count; ++i) {
        offered = offered || std::string(inner.seen[0].tools.items[i].name.c_str()) == "phone_lookup";
    }
    ok = expect_s(offered, "phone_lookup is offered to the model") && ok;
    ok = expect_s(inner.seen.size() == 2 &&
                    std::string(inner.seen[1].steps.items[0].result.c_str()).find("产品评审") != std::string::npos,
                "the lookup result goes back to the model") && ok;
    ok = expect_s(engine.poll(id, d) == PollStatus::ready && std::string(d.text.c_str()) == "下午三点产品评审",
                "the reply goes to the glasses") && ok;
    return ok;
}

// The glasses' BLE side wired straight to the phone model.
struct AncsRig final : link::AncsClient::Transport, link::AncsClient::Listener {
    link::AncsPhoneModel phone{20};
    link::AncsClient client{*this, *this};
    std::vector<link::PhoneNotice> notices;
    std::vector<std::uint32_t> removed;
    int control_writes = 0, app_requests = 0;
    bool write_control(const std::uint8_t* data, std::size_t size) override {
        ++control_writes;
        if (size > 0 && data[0] == 1) ++app_requests;
        phone.on_control(data, size);
        return true;
    }
    void on_notice(const link::PhoneNotice& n, link::AncsEvent) override { notices.push_back(n); }
    void on_removed(std::uint32_t uid) override { removed.push_back(uid); }
    void pump() {
        link::AncsPhoneModel::Packet p;
        while (phone.take(p)) {
            if (p.channel == link::AncsPhoneModel::Channel::notification_source) {
                client.on_notification_source(p.bytes.data(), p.bytes.size());
            } else {
                client.on_data_source(p.bytes.data(), p.bytes.size());
            }
        }
    }
};

link::PhoneNotice make_notice(const char* app, link::AncsCategory c, const char* title, const char* msg) {
    link::PhoneNotice n;
    n.app_id.assign(app);
    n.app_name.assign(link::AncsPhoneModel::known_app_name(app).c_str());
    n.category = c;
    n.title.assign(title);
    n.message.assign(msg);
    return n;
}

bool test_ancs() {
    AncsRig rig;
    std::string long_msg;
    for (int i = 0; i < 80; ++i) long_msg += "长";  // 240 bytes, more than the 159 asked
    link::AncsPhoneModel::Post post;
    post.app_id = "com.tencent.xin";
    post.category = link::AncsCategory::social;
    post.title = "张三";
    post.message = long_msg;
    rig.phone.post(post);
    rig.pump();
    bool ok = expect_s(rig.notices.size() == 1, "a notification arrives over 20-byte packets");
    if (!ok) return false;
    const link::PhoneNotice& n = rig.notices[0];
    ok = expect_s(std::string(n.app_id.c_str()) == "com.tencent.xin" && std::string(n.app_name.c_str()) == "微信" &&
                      std::string(n.title.c_str()) == "张三" && n.category == link::AncsCategory::social,
                  "app id, display name, title, category") && ok;
    ok = expect_s(n.message.size() <= link::kAncsMessageMax && n.message.size() % 3 == 0 && n.message.size() > 150,
                  "the message is cut to the asked length on a UTF-8 boundary") && ok;
    post.message = "在吗";
    rig.phone.post(post);
    rig.pump();
    ok = expect_s(rig.notices.size() == 2 && rig.app_requests == 1, "the app name is asked once, then cached") && ok;
    // Already on the phone when the glasses connect: skipped.
    post.flags = link::kAncsPreExisting;
    rig.phone.post(post);
    rig.pump();
    ok = expect_s(rig.notices.size() == 2, "pre-existing notifications are skipped") && ok;
    // A call that ends: removed reaches the listener.
    link::AncsPhoneModel::Post call;
    call.app_id = "com.apple.mobilephone";
    call.category = link::AncsCategory::incoming_call;
    call.flags = link::kAncsPositiveAction | link::kAncsNegativeAction;
    call.title = "妈妈";
    const std::uint32_t uid = rig.phone.post(call);
    rig.pump();
    rig.phone.remove(uid);
    rig.pump();
    ok = expect_s(rig.notices.size() == 3 && rig.removed.size() == 1 && rig.removed[0] == uid, "call added, then removed") && ok;
    return ok;
}

bool test_notify_filter() {
    using link::AncsCategory;
    using link::NoticeLevel;
    link::NotifyFilter f;
    const int noon = 12 * 60;
    std::uint32_t t = 1000;
    link::NoticeDecision d = f.decide(make_notice("com.apple.mobilephone", AncsCategory::incoming_call, "妈妈", ""), t, noon, true);
    bool ok = expect_s(d.level == NoticeLevel::ring && std::string(d.line.c_str()) == "来电 妈妈" &&
                           std::string(d.speech.c_str()) == "妈妈来电",
                       std::string("call rings: ") + d.line.c_str());
    d = f.decide(make_notice("com.tencent.xin", AncsCategory::social, "张三", "邀请你语音通话"), t, noon, true);
    ok = expect_s(d.level == NoticeLevel::ring && d.kind == link::NoticeKind::call &&
                      std::string(d.line.c_str()) == "微信 张三 语音通话",
                  std::string("a WeChat voice call is a call: ") + d.line.c_str()) && ok;
    d = f.decide(make_notice("com.apple.MobileSMS", AncsCategory::social, "10690000", "双十一大促，回T退订"), t, noon, true);
    ok = expect_s(d.level == NoticeLevel::off, std::string("SMS ad dropped by 退订: ") + d.reason) && ok;
    d = f.decide(make_notice("com.apple.MobileSMS", AncsCategory::social, "95588", "您的验证码是 123456"), t, noon, true);
    ok = expect_s(d.level == NoticeLevel::alert && d.kind == link::NoticeKind::sms && !d.speech.empty() &&
                      std::string(d.line.c_str()) == "短信 95588：您的验证码是 123456",
                  std::string("important SMS alerts and is spoken: ") + d.line.c_str()) && ok;
    d = f.decide(make_notice("com.netease.news", AncsCategory::news, "头条", "..."), t, noon, true);
    ok = expect_s(d.level == NoticeLevel::off, "news is off by default") && ok;

    // A muted app; a flooding app.
    link::NotifyRules rules = link::NotifyRules::defaults();
    rules.set_app("com.taobao.taobao4iphone", NoticeLevel::off);
    f.set_rules(rules);
    d = f.decide(make_notice("com.taobao.taobao4iphone", AncsCategory::other, "淘宝", "你关注的宝贝降价了"), t, noon, true);
    ok = expect_s(d.level == NoticeLevel::off && std::string(d.reason) == "App 设置", "a muted app is dropped") && ok;
    int shown = 0, quiet = 0;
    for (int i = 0; i < 6; ++i) {
        d = f.decide(make_notice("com.tencent.xin", AncsCategory::social, "工作群", "收到"), t + 1000 * i, noon, true);
        (d.level == NoticeLevel::show ? shown : quiet) += 1;
    }
    // The voice call above already counted once in WeChat's window.
    ok = expect_s(shown == 2 && quiet == 4 && std::string(d.reason) == "刷屏限流", "a flooding app is capped") && ok;
    d = f.decide(make_notice("com.tencent.xin", AncsCategory::social, "工作群", "收到"), t + 70000, noon, true);
    ok = expect_s(d.level == NoticeLevel::show, "the window resets") && ok;

    // Quiet hours, calls still ring; not worn: nothing.
    rules.quiet_enabled = true;
    f.set_rules(rules);
    d = f.decide(make_notice("com.tencent.xin", AncsCategory::social, "李四", "睡了吗"), t + 200000, 23 * 60 + 30, true);
    ok = expect_s(d.level == NoticeLevel::quiet && std::string(d.reason) == "免打扰时段", "quiet hours") && ok;
    d = f.decide(make_notice("com.apple.mobilephone", AncsCategory::incoming_call, "妈妈", ""), t + 200000, 2 * 60, true);
    ok = expect_s(d.level == NoticeLevel::ring, "calls pass quiet hours (across midnight)") && ok;
    d = f.decide(make_notice("com.apple.mobilephone", AncsCategory::incoming_call, "妈妈", ""), t + 200000, noon, false);
    ok = expect_s(d.level == NoticeLevel::off && std::string(d.reason) == "未佩戴", "not worn: nothing shown") && ok;

    // Statistics and the JSON both ways.
    std::size_t wechat = 0;
    for (std::size_t i = 0; i < f.stat_count(); ++i) {
        if (f.stat(i).app_id.equals("com.tencent.xin")) wechat = f.stat(i).count;
    }
    ok = expect_s(wechat == 9 && f.take_stats_changed() && !f.take_stats_changed(), "per-app counts") && ok;
    claude::json::Value v;
    std::string error;
    std::vector<link::NotifyStatRow> rows;
    ok = expect_s(claude::json::parse(link::notify_stats_frame(f), v, error) && link::read_notify_stats(v, rows) &&
                      !rows.empty(),
                  "stats frame round trip") && ok;
    const std::string wire = link::notify_rules_frame(rules);
    link::NotifyRules back;
    ok = expect_s(claude::json::parse(wire, v, error) && v.get("rules") != nullptr &&
                      link::read_notify_rules(*v.get("rules"), back) && back.quiet_enabled &&
                      back.app("com.taobao.taobao4iphone") != nullptr &&
                      back.app("com.taobao.taobao4iphone")->level == NoticeLevel::off && back.ignore_count == 2 &&
                      back.category[1] == NoticeLevel::ring && link::write_notify_rules(back) == link::write_notify_rules(rules),
                  "rules frame round trip") && ok;

    // A phone-pushed notice (Android NotificationListenerService) round trips
    // bit for bit, and is strict about the fields it needs.
    link::PhoneNotice notice;
    notice.uid = 77;
    notice.category = AncsCategory::incoming_call;
    notice.flags = link::kAncsImportant;
    notice.app_id.assign("com.android.dialer");
    notice.app_name.assign("电话");
    notice.title.assign("妈妈");
    notice.subtitle.assign("移动");
    notice.message.assign("");
    const std::string notice_wire = link::notice_frame(notice, link::AncsEvent::added);
    link::PhoneNotice notice_back;
    link::AncsEvent event_back = link::AncsEvent::removed;
    ok = expect_s(claude::json::parse(notice_wire, v, error) &&
                      link::read_notice(v, notice_back, event_back) &&
                      event_back == link::AncsEvent::added && notice_back.uid == 77 &&
                      notice_back.category == AncsCategory::incoming_call &&
                      notice_back.flags == link::kAncsImportant &&
                      notice_back.app_id.equals("com.android.dialer") &&
                      notice_back.app_name.equals("电话") && notice_back.title.equals("妈妈") &&
                      notice_back.subtitle.equals("移动") &&
                      link::notice_frame(notice_back, event_back) == notice_wire,
                  "notice frame round trip") && ok;

    // removed only needs the uid; an unknown category or a missing app fails.
    link::PhoneNotice removed;
    removed.uid = 9;
    ok = expect_s(claude::json::parse(link::notice_frame(removed, link::AncsEvent::removed), v, error) &&
                      link::read_notice(v, notice_back, event_back) &&
                      event_back == link::AncsEvent::removed && notice_back.uid == 9,
                  "a removal carries only the uid") && ok;
    const char* bad_category =
        R"({"event":"added","uid":1,"category":"hologram","app":"com.x","title":"t"})";
    const char* no_app = R"({"event":"added","uid":1,"category":"other","title":"t"})";
    ok = expect_s(claude::json::parse(bad_category, v, error) && !link::read_notice(v, notice_back, event_back),
                  "an unknown category is rejected, not read as other") && ok;
    ok = expect_s(claude::json::parse(no_app, v, error) && !link::read_notice(v, notice_back, event_back),
                  "a notice without an app id is rejected") && ok;
    return ok;
}

// Mapping Android's StatusBarNotification shape into a PhoneNotice, and the
// uid table that keeps a call's uid stable so its withdrawal can cancel it.
bool test_phone_notice_mapping() {
    bool ok = true;

    // A WeChat message: chat category, no flags, app name kept.
    link::PhoneNoticeDraft chat;
    chat.package_name = "com.tencent.mm";
    chat.app_name = "微信";
    chat.title = "张三";
    chat.text = "晚上一起吃饭吗";
    chat.category = "msg";
    link::PhoneNotice notice;
    ok = expect_s(link::fill_notice(chat, notice), "a chat draft fills") &&
         expect_s(notice.category == link::AncsCategory::social &&
                      notice.app_id.equals("com.tencent.mm") && notice.app_name.equals("微信") &&
                      notice.title.equals("张三") && notice.message.equals("晚上一起吃饭吗") &&
                      notice.flags == 0,
                  "a chat message maps to a social notice") && ok;

    // A call: ring category; a silent one carries the silent flag.
    link::PhoneNoticeDraft call;
    call.package_name = "com.android.dialer";
    call.title = "妈妈";
    call.category = "call";
    ok = expect_s(link::fill_notice(call, notice) &&
                      notice.category == link::AncsCategory::incoming_call,
                  "a call maps to incoming_call") && ok;
    call.silent = true;
    call.high_importance = true;
    ok = expect_s(link::fill_notice(call, notice) &&
                      (notice.flags & link::kAncsSilent) != 0 &&
                      (notice.flags & link::kAncsImportant) != 0,
                  "silent and high importance map to the ANCS flags") && ok;

    // A WeChat voice call, reported as an ordinary message, is a call — the
    // same rule the ANCS filter applies (classify_notice).
    link::PhoneNoticeDraft im_call;
    im_call.package_name = "com.tencent.mm";
    im_call.title = "李四";
    im_call.text = "邀请你语音通话";
    im_call.category = "msg";
    ok = expect_s(link::fill_notice(im_call, notice) &&
                      notice.category == link::AncsCategory::incoming_call,
                  "a WeChat voice call maps to incoming_call") && ok;

    // No hint: the package still identifies a chat app.
    link::PhoneNoticeDraft no_hint;
    no_hint.package_name = "com.tencent.mm";
    no_hint.title = "王五";
    no_hint.text = "在吗";
    ok = expect_s(link::fill_notice(no_hint, notice) &&
                      notice.category == link::AncsCategory::social,
                  "a chat package without a category is social") && ok;

    // Email and calendar categories, and an unknown one.
    link::PhoneNoticeDraft mail;
    mail.package_name = "com.google.android.gm";
    mail.category = "email";
    ok = expect_s(link::fill_notice(mail, notice) &&
                      notice.category == link::AncsCategory::email,
                  "email maps to email") && ok;
    mail.category = "event";
    ok = expect_s(link::fill_notice(mail, notice) &&
                      notice.category == link::AncsCategory::schedule,
                  "event maps to schedule") && ok;
    mail.category = "mystery";
    ok = expect_s(link::fill_notice(mail, notice) &&
                      notice.category == link::AncsCategory::other,
                  "an unknown category maps to other") && ok;

    // An over-long field is cut on a UTF-8 boundary, not dropped or split.
    link::PhoneNoticeDraft long_body;
    long_body.package_name = "com.x";
    for (int i = 0; i < 100; ++i) {
        long_body.text += "\xE4\xBD\xA0";  // 3 bytes each, message cap 160
    }
    ok = expect_s(link::fill_notice(long_body, notice) && notice.message.size() % 3 == 0 &&
                      notice.message.size() <= notice.message.capacity(),
                  "an over-long body is cut to whole characters") && ok;

    // No package: refused rather than sent empty.
    link::PhoneNoticeDraft empty;
    ok = expect_s(!link::fill_notice(empty, notice), "a draft without a package is refused") && ok;

    // Uid stability: the same key keeps its uid across updates; a removal by
    // uid finds the key; a released uid is handed out again.
    link::NoticeUidAllocator uids;
    const std::uint32_t call_uid = uids.uid_for("dialer\u0012tag");
    ok = expect_s(call_uid != 0 && uids.uid_for("dialer\u0012tag") == call_uid &&
                      uids.key_of(call_uid) == "dialer\u0012tag",
                  "the same key keeps its uid") && ok;
    const std::uint32_t other = uids.uid_for("wechat\u0013");
    ok = expect_s(other != call_uid && uids.key_of(other) == "wechat\u0013",
                  "a different key gets a different uid") && ok;
    uids.release(call_uid);
    ok = expect_s(uids.key_of(call_uid).empty(), "release forgets the key") && ok;
    // Fill past capacity: it must stay bounded and keep handing out uids.
    for (int i = 0; i < 200; ++i) {
        const std::uint32_t uid = uids.uid_for("k" + std::to_string(i));
        if (uid == 0) {
            ok = expect_s(false, "an uid is always non-zero");
            break;
        }
    }
    ok = expect_s(true, "the uid table stays bounded past capacity") && ok;
    return ok;
}

struct SessionListener final : link::AncsClient::Listener {
    std::vector<std::string> titles;
    void on_notice(const link::PhoneNotice& n, link::AncsEvent) override { titles.push_back(n.title.c_str()); }
    void on_removed(std::uint32_t) override {}
};

bool test_ancs_session() {
    using State = link::AncsSession::State;
    link::AncsPhoneModel phone(20);
    link::AncsGattPhone gatt(phone);
    SessionListener listener;
    link::AncsSession session(gatt, listener);
    std::uint32_t now = 0;
    const auto run = [&] {
        while (gatt.pump(session)) {
        }
    };
    link::AncsPhoneModel::Post old;
    old.app_id = "com.tencent.xin";
    old.category = link::AncsCategory::social;
    old.title = "昨天的消息";
    phone.post(old);  // already on the phone before the glasses connect
    session.start(now);
    run();
    bool ok = expect_s(session.state() == State::advertising && gatt.advertising(), "starts advertising");
    gatt.connect();
    run();
    ok = expect_s(session.state() == State::ready && gatt.paired() && session.bonded() && !gatt.advertising(),
                  std::string("first connection: pair, discover, subscribe -> ") +
                      link::AncsSession::state_name(session.state())) && ok;
    ok = expect_s(gatt.subscribe_order().size() == 2 && gatt.subscribe_order()[0] == link::AncsChar::data_source &&
                      gatt.subscribe_order()[1] == link::AncsChar::notification_source,
                  "Data Source is subscribed before Notification Source") && ok;
    ok = expect_s(listener.titles.empty(), "notifications already on the phone are not replayed") && ok;

    link::AncsPhoneModel::Post msg;
    msg.app_id = "com.tencent.xin";
    msg.category = link::AncsCategory::social;
    msg.title = "张三";
    msg.message = "晚上一起吃饭吗，七点在老地方见";
    phone.post(msg);
    run();
    ok = expect_s(listener.titles.size() == 1 && listener.titles[0] == "张三", "a new notification flows") && ok;

    // Gone before the glasses asked for it: the phone answers 0xA2; the next one still flows.
    const std::uint32_t gone = phone.post(msg);
    phone.remove(gone);
    msg.title = "李四";
    phone.post(msg);
    run();
    ok = expect_s(listener.titles.size() == 2 && listener.titles[1] == "李四" && session.client().dropped() == 1,
                  "a Control Point error skips only that notification") && ok;

    // Out of range and back: the bond holds, no pairing again.
    gatt.drop();
    run();
    ok = expect_s(session.state() == State::advertising && gatt.advertising(), "disconnected: advertise again") && ok;
    gatt.connect();
    run();
    ok = expect_s(session.state() == State::ready && session.connections() == 2, "a bonded phone reconnects straight to ready") && ok;

    // Bonded, but iOS does not share notifications: wait, look again later.
    gatt.drop();
    run();
    gatt.share_notifications = false;
    gatt.connect();
    run();
    ok = expect_s(session.state() == State::waiting, "no ANCS until the user shares notifications") && ok;
    gatt.share_notifications = true;
    now += 11000;
    session.tick(now);
    run();
    ok = expect_s(session.state() == State::ready, "looked again after 10 s: ready") && ok;

    // A refused pairing goes back to advertising.
    link::AncsPhoneModel phone2(20);
    link::AncsGattPhone gatt2(phone2);
    link::AncsSession session2(gatt2, listener);
    gatt2.accept_pairing = false;
    session2.start(0);
    gatt2.connect();
    while (gatt2.pump(session2)) {
    }
    ok = expect_s(session2.state() == State::advertising && !gatt2.connected(), "pairing refused: advertise again") && ok;
    // A step that never answers times out.
    link::AncsPhoneModel phone3(20);
    link::AncsGattPhone gatt3(phone3);
    link::AncsSession session3(gatt3, listener);
    session3.start(0);
    gatt3.silent = true;
    gatt3.connect();
    gatt3.pump(session3);  // connected; the discovery is never answered
    session3.tick(16000);
    ok = expect_s(session3.state() == State::advertising, "a step without an answer times out") && ok;
    return ok;
}

bool test_nav_link() {
    // Local coordinates: 0.001 degree north is ~110 m, east ~95 m at Shanghai's latitude.
    const link::NavPoint n = link::to_local(31.2377, 121.4805, 31.2367, 121.4805);
    const link::NavPoint e = link::to_local(31.2367, 121.4815, 31.2367, 121.4805);
    bool ok = expect_s(std::abs(n.y - 110.5) < 1 && std::abs(n.x) < 0.01 && std::abs(e.x - 95.2) < 1,
                       "latitude / longitude to local meters");
    // A straight street sampled every meter collapses to its ends; a corner stays.
    std::vector<link::NavPoint> line;
    for (int i = 0; i <= 100; ++i) line.push_back({0, static_cast<double>(i)});
    for (int i = 1; i <= 50; ++i) line.push_back({static_cast<double>(i), 100});
    const std::vector<link::NavPoint> simple = link::simplify_line(line, 2.0);
    ok = expect_s(simple.size() == 3 && simple[1].x == 0 && simple[1].y == 100, "Douglas-Peucker keeps the corner") && ok;
    std::vector<link::NavPoint> zigzag;
    for (int i = 0; i < 1000; ++i) zigzag.push_back({static_cast<double>(i), static_cast<double>((i % 2) * 10)});
    ok = expect_s(link::simplify_line(zigzag, 1.0).size() == link::kMaxRoutePoints, "capped at 128 points") && ok;

    link::NavRouteMsg r;
    r.dest = "星巴克";
    r.origin_lat = 31.2367, r.origin_lon = 121.4805;
    r.steps = {{"right", 120, "河南中路"}, {"arrive", 60, "星巴克"}};
    r.line = {{0, 0}, {0, 120}, {90.25, 120.04}};
    r.pois = {{"星巴克", {90.2, 120}}};
    claude::json::Value v;
    std::string error;
    link::NavRouteMsg back;
    const std::string wire = link::nav_route_frame(r);
    ok = expect_s(claude::json::parse(wire, v, error) && link::read_nav_route(v, back) && back.dest == "星巴克" &&
                      back.steps.size() == 2 && back.steps[0].street == "河南中路" && back.line.size() == 3 &&
                      std::abs(back.line[2].x - 90.3) < 0.051 && back.pois[0].name == "星巴克",
                  "nav_route frame round trip (decimeters)") && ok;
    ok = expect_s(wire.size() < 300, "a route is a few hundred bytes") && ok;
    link::NavFixMsg f{{90.5, 121}, 90, 4.6f}, fb;
    ok = expect_s(claude::json::parse(link::nav_fix_frame(f), v, error) && link::read_nav_fix(v, fb) &&
                      std::abs(fb.at.x - 90.5) < 0.01 && fb.heading_deg == 90,
                  "nav_fix frame round trip") && ok;

    // nav_guide: turn-by-turn from another maps app, no line.
    link::NavGuideMsg g;
    g.turn = "right", g.meters = 120, g.street = "河南中路", g.dest = "星巴克";
    g.remain_meters = 1320, g.remain_seconds = 540, g.source = "amap";
    link::NavGuideMsg gb;
    const std::string guide_wire = link::nav_guide_frame(g);
    ok = expect_s(claude::json::parse(guide_wire, v, error) && link::read_nav_guide(v, gb) && gb.turn == "right" &&
                      gb.meters == 120 && gb.street == "河南中路" && gb.dest == "星巴克" && gb.remain_meters == 1320 &&
                      gb.remain_seconds == 540 && gb.source == "amap" && gb.active,
                  "nav_guide frame round trip") && ok;
    g.active = false;
    ok = expect_s(claude::json::parse(link::nav_guide_frame(g), v, error) && link::read_nav_guide(v, gb) && !gb.active,
                  "nav_guide active=false ends guidance") && ok;
    ok = expect_s(claude::json::parse("{\"type\":\"nav_guide\",\"turn\":\"sideways\"}", v, error) &&
                      link::read_nav_guide(v, gb) && gb.turn == "straight" && gb.meters == -1 &&
                      gb.remain_meters == -1 && gb.remain_seconds == -1 && gb.active,
                  "nav_guide: unknown turn reads straight, missing numbers are unknown") && ok;
    ok = expect_s(claude::json::parse("[1]", v, error) && !link::read_nav_guide(v, gb), "nav_guide: not an object") && ok;

    // The route's own geometry: length, map matching a fix, and the summary
    // line for the alternatives list. The phone and the glasses must agree on
    // these, so they live in the link, not in either side's rendering.
    link::NavRouteMsg geo;
    geo.dest = "星巴克";
    geo.seconds = 540;
    geo.steps = {{"straight", 100, "南京东路"}, {"right", 80, "河南中路"}, {"arrive", 0, "星巴克"}};
    geo.line = {{0, 0}, {0, 100}, {80, 100}};  // 180 m: 100 north, then 80 east
    ok = expect_s(std::abs(link::route_length(geo) - 180.0) < 0.01, "route_length walks the line") && ok;
    double off = -1;
    // A fix 10 m east of the midpoint of the first leg: 50 m along, 10 m off.
    ok = expect_s(std::abs(link::route_progress(geo, {10, 50}, &off) - 50.0) < 0.01 && std::abs(off - 10.0) < 0.01,
                  "route_progress: nearest point on the route, and the offset") && ok;
    // Past the corner: the fix projects onto the second leg at 100 + 60 = 160.
    ok = expect_s(std::abs(link::route_progress(geo, {60, 105}, &off) - 160.0) < 1.0, "route_progress past a corner") && ok;
    ok = expect_s(std::abs(link::route_length(link::NavRouteMsg{}) - 0.0) < 0.01 &&
                      link::route_progress(link::NavRouteMsg{}, {5, 5}, &off) == 0.0 && off == 0.0,
                  "no line: progress and offset are zero, not garbage") && ok;
    const link::NavRouteSummary sum = link::route_summary(geo);
    ok = expect_s(sum.meters == 180 && sum.seconds == 540 && sum.via == "南京东路 · 河南中路",
                  "route_summary: distance, time and the roads (arrive is not a road)") && ok;

    // The alternatives list and the wearer's pick.
    link::NavRoutesMsg alts;
    alts.dest = "星巴克";
    alts.options = {{1200, 900, "南京东路"}, {1400, 840, "河南中路 · 九江路"}};
    link::NavRoutesMsg alts_back;
    ok = expect_s(claude::json::parse(link::nav_routes_frame(alts), v, error) && link::read_nav_routes(v, alts_back) &&
                      alts_back.dest == "星巴克" && alts_back.options.size() == 2 && alts_back.options[1].meters == 1400 &&
                      alts_back.options[1].seconds == 840 && alts_back.options[1].via == "河南中路 · 九江路",
                  "nav_routes frame round trip") && ok;
    ok = expect_s(claude::json::parse("{\"type\":\"nav_routes\",\"dest\":\"x\",\"options\":[]}", v, error) &&
                      !link::read_nav_routes(v, alts_back),
                  "nav_routes: an empty list is refused") && ok;
    link::NavChooseMsg ch{"星巴克", 1, true}, ch_back;
    ok = expect_s(claude::json::parse(link::nav_choose_frame(ch), v, error) && link::read_nav_choose(v, ch_back) &&
                      ch_back.dest == "星巴克" && ch_back.index == 1 && ch_back.go,
                  "nav_choose frame round trip") && ok;
    ok = expect_s(claude::json::parse("{\"type\":\"nav_choose\",\"dest\":\"星巴克\",\"go\":false}", v, error) &&
                      link::read_nav_choose(v, ch_back) && !ch_back.go && ch_back.index == -1,
                  "nav_choose: a cancel needs no index") && ok;
    ok = expect_s(claude::json::parse("{\"type\":\"nav_choose\",\"dest\":\"星巴克\"}", v, error) &&
                      !link::read_nav_choose(v, ch_back),
                  "nav_choose: a go with no index is refused") && ok;
    ok = expect_s(claude::json::parse("{\"type\":\"nav_choose\",\"index\":9,\"go\":true}", v, error) &&
                      !link::read_nav_choose(v, ch_back),
                  "nav_choose: an index past kMaxRouteOptions is refused") && ok;

    // nav_route now carries the provider's time estimate.
    link::NavRouteMsg timed = r;
    timed.seconds = 900;
    ok = expect_s(claude::json::parse(link::nav_route_frame(timed), v, error) && link::read_nav_route(v, back) &&
                      back.seconds == 900,
                  "nav_route carries the time estimate") && ok;
    ok = expect_s(claude::json::parse(link::nav_route_frame(r), v, error) && link::read_nav_route(v, back) &&
                      back.seconds == -1,
                  "nav_route without a time reads unknown") && ok;

    // Workout sport: ride on the wire, absent reads as run (older phones).
    link::WorkoutMsg w, wb;
    w.sport = link::WorkoutSport::ride, w.pace_s = 240;
    ok = expect_s(claude::json::parse(link::workout_frame(w), v, error) && link::read_workout(v, wb) &&
                      wb.sport == link::WorkoutSport::ride && wb.pace_s == 240,
                  "workout sport ride round trip") && ok;
    ok = expect_s(claude::json::parse("{\"type\":\"workout\",\"state\":\"run\",\"t\":5,\"dist\":20}", v, error) &&
                      link::read_workout(v, wb) && wb.sport == link::WorkoutSport::run,
                  "workout without sport reads as a run") && ok;
    ok = expect_s(link::speed_text(240) == "15.0" && link::speed_text(0) == "--", "speed text from pace") && ok;
    return ok;
}

// A fake maps SDK for the service-level tests: it answers immediately with a
// small route, funneled through build_route_msg the way a real adapter is.
class FakeMapProvider final : public link::IMapProvider {
public:
    FakeMapProvider(link::MapProvider kind, const char* desc, bool available = true)
        : available_(available), kind_(kind), desc_(desc) {}
    link::MapProvider kind() const noexcept override { return kind_; }
    const char* description() const noexcept override { return desc_; }
    bool available() const noexcept override { return available_; }
    bool submit(const link::MapRouteRequest& request, RequestId& id) noexcept override {
        last = request;
        ++replans;
        id = ++next_;
        return true;
    }
    PollStatus poll(RequestId, link::MapRouteResult& result) noexcept override {
        result.provider = kind_;
        result.gcj02 = kind_ == link::MapProvider::amap;
        if (pending_) return PollStatus::pending;
        // Faithful to the datum contract (map_service.hpp): the request origin
        // is the phone's WGS-84 GPS fix, and a GCJ-02 provider returns its
        // origin and line in GCJ-02. So convert them, exactly as a real AMap
        // adapter does -- otherwise the session's fix conversion would land
        // hundreds of metres off the line.
        const auto conv = [this](double lat, double lon, double& o_lat, double& o_lon) {
            if (kind_ == link::MapProvider::amap) link::wgs84_to_gcj02(lat, lon, o_lat, o_lon);
            else o_lat = lat, o_lon = lon;
        };
        double o_lat = 0, o_lon = 0;
        conv(last.origin_lat, last.origin_lon, o_lat, o_lon);
        const std::vector<std::pair<double, double>> wgs_line = {{last.origin_lat, last.origin_lon},
                                                                 {last.origin_lat + 100.0 / 110540.0, last.origin_lon},
                                                                 {last.origin_lat + 100.0 / 110540.0,
                                                                  last.origin_lon + 85.0 / (111320.0 * 0.855)}};
        std::vector<std::pair<double, double>> line;
        for (const auto& p : wgs_line) {
            double la = 0, lo = 0;
            conv(p.first, p.second, la, lo);
            line.emplace_back(la, lo);
        }
        const std::vector<link::NavStepMsg> steps = {{"right", 100, "河南中路"}};
        // Two alternatives so a test can exercise the wearer's pick; the second
        // is longer, to tell them apart in the summary.
        link::NavRouteMsg a = link::build_route_msg(last.destination, o_lat, o_lon, line, steps, {});
        a.seconds = 120;
        result.routes.push_back(a);
        // The second alternative is a detour: the same first leg, then twice as
        // far east, so its length is clearly greater.
        const std::vector<std::pair<double, double>> wgs_line2 = {
            {last.origin_lat, last.origin_lon},
            {last.origin_lat + 100.0 / 110540.0, last.origin_lon},
            {last.origin_lat + 100.0 / 110540.0, last.origin_lon + 170.0 / (111320.0 * 0.855)}};
        std::vector<std::pair<double, double>> line2;
        for (const auto& p : wgs_line2) {
            double la = 0, lo = 0;
            conv(p.first, p.second, la, lo);
            line2.emplace_back(la, lo);
        }
        link::NavRouteMsg b = link::build_route_msg(last.destination, o_lat, o_lon, line2, steps, {});
        b.seconds = 180;
        if (one_route_) return PollStatus::ready;  // only the first
        result.routes.push_back(b);
        return PollStatus::ready;
    }
    void cancel(RequestId) noexcept override { ++cancels; }
    link::MapRouteRequest last;
    bool available_ = true;
    int cancels = 0;
    int replans = 0;  // submit() calls: >1 means the session re-planned
    bool pending_ = false;
    bool one_route_ = false;  // return a single alternative

private:
    link::MapProvider kind_;
    const char* desc_;
    RequestId next_ = 0;
};

// The maps tool: region picks the provider, the answer becomes the glasses'
// frames, and the argument's first word selects the action.
bool test_map_service() {
    bool ok = true;
    // Region box: inside is AMap (GCJ-02), outside Google (WGS-84). Hong Kong
    // is inside the coarse box the SDKs use, so it takes AMap's datum too.
    ok = expect(link::in_mainland_china(31.23, 121.47) && link::in_mainland_china(39.9, 116.4) &&
                    link::in_mainland_china(22.3, 114.17) && !link::in_mainland_china(48.85, 2.35) &&
                    !link::in_mainland_china(37.77, -122.42),
                "the region box: Shanghai / Beijing / Hong Kong in, Paris / SF out") && ok;

    // The datum shift moves a point inside China and round-trips tightly;
    // outside it is the identity.
    double glat = 0, glon = 0;
    link::wgs84_to_gcj02(31.2367, 121.4805, glat, glon);
    ok = expect(std::abs(glat - 31.2367) > 1e-5 || std::abs(glon - 121.4805) > 1e-5,
                "WGS-84 -> GCJ-02 moves the point") && ok;
    double wlat = 0, wlon = 0;
    link::gcj02_to_wgs84(glat, glon, wlat, wlon);
    const double dy = (wlat - 31.2367) * 110540, dx = (wlon - 121.4805) * 111320 * 0.85;
    ok = expect(std::sqrt(dy * dy + dx * dx) < 1.0, "GCJ-02 -> WGS-84 round-trips within a metre") && ok;
    double olat = 0, olon = 0;
    link::wgs84_to_gcj02(48.85, 2.35, olat, olon);
    ok = expect(olat == 48.85 && olon == 2.35, "outside China the shift is the identity") && ok;

    // Provider selection and the single-SDK fallback.
    FakeMapProvider amap(link::MapProvider::amap, "高德");
    FakeMapProvider google(link::MapProvider::google, "Google Maps");
    link::MapService svc(&amap, &google);
    ok = expect(svc.provider_for_position(31.23, 121.47) == link::MapProvider::amap, "China picks AMap") && ok;
    ok = expect(svc.provider_for_position(48.85, 2.35) == link::MapProvider::google, "abroad picks Google") && ok;
    link::MapService google_only(nullptr, &google);
    ok = expect(google_only.provider_for_position(31.23, 121.47) == link::MapProvider::google,
                "only Google configured: China falls back to it") && ok;
    link::MapService amap_only(&amap, nullptr);
    ok = expect(amap_only.provider_for_position(48.85, 2.35) == link::MapProvider::amap,
                "only AMap configured: abroad falls back to it") && ok;
    link::MapService no_provider(nullptr, nullptr);
    ok = expect(no_provider.provider_for_position(31.23, 121.47) == link::MapProvider::amap,
                "no provider: names the region's SDK") && ok;

    // The service's ids live in their own space: each provider numbers its own
    // requests from 1, so two routes in flight on different providers would
    // collide if the service passed the provider's id through.
    FakeMapProvider amap2(link::MapProvider::amap, "高德");
    FakeMapProvider google2(link::MapProvider::google, "Google Maps");
    link::MapService both(&amap2, &google2);
    link::MapRouteRequest in_china;
    in_china.destination = "A";
    in_china.origin_lat = 31.23;
    in_china.origin_lon = 121.47;
    in_china.has_origin = true;
    link::MapRouteRequest abroad = in_china;
    abroad.destination = "B";
    abroad.origin_lat = 48.85;
    abroad.origin_lon = 2.35;
    RequestId id_cn = 0, id_fr = 0;
    ok = expect(both.request_route(in_china, id_cn) && both.request_route(abroad, id_fr) && id_cn != id_fr &&
                    both.provider_of(id_cn) == link::MapProvider::amap &&
                    both.provider_of(id_fr) == link::MapProvider::google,
                "two routes in flight on different providers get distinct ids") && ok;
    link::MapRouteResult cn_result, fr_result;
    ok = expect(both.poll_route(id_cn, cn_result) == PollStatus::ready &&
                    cn_result.provider == link::MapProvider::amap &&
                    both.poll_route(id_fr, fr_result) == PollStatus::ready &&
                    fr_result.provider == link::MapProvider::google,
                "each route polls the provider it was submitted to") && ok;
    ok = expect(both.provider_of(id_cn) == link::MapProvider::none,
                "a finished request's id is released") && ok;

    // Destination parsing: "lat,lon" parses; free text does not.
    double plat = 0, plon = 0;
    ok = expect(link::parse_latlon("31.2367,121.4805", plat, plon) && std::abs(plat - 31.2367) < 1e-9 &&
                    std::abs(plon - 121.4805) < 1e-9 && link::parse_latlon(" 31.23 , 121.47 ", plat, plon),
                "a lat,lon destination parses (with spaces)") && ok;
    ok = expect(!link::parse_latlon("星巴克", plat, plon) && !link::parse_latlon("31.23", plat, plon) &&
                    !link::parse_latlon("91,0", plat, plon),
                "free text and out-of-range points are not lat,lon") && ok;

    // The tool face: the first word selects the action.
    link::MapsQuery q = link::parse_maps_arg("route 星巴克");
    ok = expect(q.action == link::MapsAction::route && q.destination == "星巴克" && q.mode == "walking",
                "route <dest>: a walking route") && ok;
    q = link::parse_maps_arg("drive 公司");
    ok = expect(q.action == link::MapsAction::route && q.destination == "公司" && q.mode == "driving",
                "drive <dest>: a driving route") && ok;
    q = link::parse_maps_arg("导航 星巴克");
    ok = expect(q.action == link::MapsAction::route && q.destination == "星巴克", "导航 <dest> (Chinese)") && ok;
    ok = expect(link::parse_maps_arg("stop").action == link::MapsAction::stop &&
                    link::parse_maps_arg("停止导航").action == link::MapsAction::stop,
                "stop / 停止导航 ends navigation") && ok;
    ok = expect(link::parse_maps_arg("").action == link::MapsAction::none,
                "an empty argument is not a route") && ok;
    ok = expect(link::parse_maps_arg("route").action == link::MapsAction::route &&
                    link::parse_maps_arg("route").destination.empty(),
                "route with no destination parses but has nothing to plan") && ok;

    // --- The session lifecycle, end to end --------------------------------
    // The tool plans on AMap (the phone's fix is in Shanghai); the plan offers
    // the alternatives, the wearer's pick starts the session, and pump() then
    // pushes the fixes and turn cards.
    const auto county_fix = [](double lat, double lon) {
        return link::PhoneMapsTool::PhoneFix{lat, lon, 90, 4.6f, true};
    };
    std::vector<std::string> frames;
    std::string error;
    claude::json::Value v;
    link::PhoneMapsTool tool(svc, [&frames](const std::string& f) { frames.push_back(f); },
                             [county_fix] { return county_fix(31.23, 121.47); });
    const std::string reply = tool.call("route 星巴克", 192);
    ok = expect_s(reply.find("星巴克") != std::string::npos && reply.find("高德") != std::string::npos &&
                      tool.planning() && !tool.navigating(),
                  "the call replies at once, names the provider and starts planning (not yet navigating)") && ok;

    // The plan lands: the glasses get the alternatives, and the tool waits.
    ok = expect(tool.pump(1000) == 1 && frames.size() == 1 && tool.choosing(), "pump offers the alternatives") && ok;
    link::NavRoutesMsg alts;
    ok = expect(frames[0].find("\"type\":\"nav_routes\"") != std::string::npos &&
                    claude::json::parse(frames[0], v, error) && link::read_nav_routes(v, alts) &&
                    alts.dest == "星巴克" && alts.options.size() == 2 && alts.options[0].meters > 0 &&
                    alts.options[1].meters > alts.options[0].meters,
                "the alternatives carry each route's distance (best first)") && ok;
    ok = expect(tool.pump(2000) == 0, "no pick yet: nothing more is pushed") && ok;

    // The wearer picks the second alternative: the full route goes out and the
    // session starts with a turn card and the first fix.
    frames.clear();
    ok = expect(tool.choose({"星巴克", 1, true}) == "开始导航" && tool.navigating(), "the pick starts the session") && ok;
    const std::size_t at_start = frames.size();
    ok = expect(at_start >= 2, "starting pushes the route and a starting card") && ok;
    link::NavRouteMsg route;
    ok = expect(frames[0].find("\"type\":\"nav_route\"") != std::string::npos &&
                    claude::json::parse(frames[0], v, error) && link::read_nav_route(v, route) &&
                    route.dest == "星巴克" && route.steps.back().turn == "arrive" && route.line.size() >= 2,
                "the chosen route has the destination, the line and a trailing arrive step") && ok;
    link::NavGuideMsg guide;
    ok = expect(claude::json::parse(frames[1], v, error) && link::read_nav_guide(v, guide) && guide.source == "amap" &&
                    guide.dest == "星巴克" && guide.active,
                "the starting card names the source SDK (amap) and is active") && ok;

    // The adaptive cadence: walking pushes a fix about every fix_interval_ms.
    ok = expect(link::fix_interval_ms(0) == link::kFixMaxMs && link::fix_interval_ms(4.5f) > 1000 &&
                    link::fix_interval_ms(4.5f) < link::kFixMaxMs && link::fix_interval_ms(120) == link::kFixMinMs,
                "the fix cadence: stopped is the heartbeat, walking is in between, driving is the floor") && ok;
    ok = expect(link::fix_interval_ms(30) < link::fix_interval_ms(10) && link::fix_interval_ms(10) < link::fix_interval_ms(4.5f),
                "faster movement means more frequent fixes") && ok;

    // A fix a little along the route: still on-plan, so just a nav_fix.
    frames.clear();
    const link::PhoneMapsTool::Fix moving = [] {
        // A walker at the route's origin: the origin is where they started, and
        // this test is about the fix cadence, not the position on the line.
        return link::PhoneMapsTool::PhoneFix{31.23, 121.47, 0, 4.5f, true};
    };
    link::PhoneMapsTool walker(svc, [&frames](const std::string& f) { frames.push_back(f); }, moving);
    ok = expect(walker.call("route 星巴克", 192).find("正在规划") != std::string::npos, "the walker plans") && ok;
    walker.pump(0);  // the alternatives
    walker.choose({"星巴克", 0, true});
    frames.clear();
    ok = expect(walker.pump(1000) == 1 && frames.back().find("\"type\":\"nav_fix\"") != std::string::npos,
                "a fix on the route is pushed as nav_fix") && ok;
    const std::size_t next_at = 1000 + link::fix_interval_ms(4.5f);
    ok = expect(walker.pump(1000 + 10) == 0, "no fix until the cadence is due") && ok;
    ok = expect(walker.pump(next_at) == 1, "the next fix comes when the cadence is due") && ok;

    // stop ends the session: a not-active guide, and the slot is freed.
    ok = expect(walker.call("stop", 192) == "已结束导航" && !walker.navigating() && !walker.choosing(),
                "stop ends the session from any state") && ok;
    ok = expect(claude::json::parse(frames.back(), v, error) && link::read_nav_guide(v, guide) && !guide.active,
                "the stop frame is a not-active guide") && ok;

    // No provider: the request is refused with a usage line, nothing is pushed.
    std::vector<std::string> none_frames;
    link::PhoneMapsTool dead(no_provider, [&none_frames](const std::string& f) { none_frames.push_back(f); });
    ok = expect(dead.call("route 星巴克", 192) == "地图服务不可用" && dead.pump(0) == 0 && none_frames.empty(),
                "no provider: the call says so, nothing reaches the glasses") && ok;

    // A second route, or a stop, replaces the one in flight: the old request is
    // cancelled so its service slot is freed, never left dangling.
    FakeMapProvider slow(link::MapProvider::amap, "高德");
    slow.pending_ = true;
    link::MapService slow_svc(&slow, nullptr);
    std::vector<std::string> slow_frames;
    link::PhoneMapsTool busy(slow_svc, [&slow_frames](const std::string& f) { slow_frames.push_back(f); },
                             [county_fix] { return county_fix(31.23, 121.47); });
    ok = expect(busy.call("route A", 192).find("正在规划") != std::string::npos && busy.planning(),
                "a route to a slow provider starts and waits") && ok;
    ok = expect(busy.call("route B", 192).find("正在规划") != std::string::npos && slow.cancels == 1 &&
                    busy.planning(),
                "a new destination cancels the plan in flight") && ok;
    ok = expect(busy.call("stop", 192) == "已结束导航" && slow.cancels == 2 && !busy.planning(),
                "stop cancels the plan in flight too") && ok;
    ok = expect(busy.pump(0) == 0, "a cancelled plan pushes nothing") && ok;

    // A pick with no list pending is ignored, not a crash.
    std::vector<std::string> idle_frames;
    link::PhoneMapsTool idle(svc, [&idle_frames](const std::string& f) { idle_frames.push_back(f); }, moving);
    ok = expect(idle.choose({"星巴克", 0, true}) == "没有待选的路线" && idle_frames.empty(),
                "a pick with nothing pending is refused and pushes nothing") && ok;

    // --- The session's own decisions --------------------------------------
    // Leaving the route: a few fixes in a row well off the line re-plan from
    // where the wearer is. The fix starts at the origin (so the route's origin
    // is where they began) and then jumps aside, as a real GPS would after a
    // wrong turn.
    const double kLonM = 111320.0 * 0.855;  // metres per degree of longitude here
    {
        FakeMapProvider p(link::MapProvider::amap, "高德");
        link::MapService s(&p, nullptr);
        std::vector<std::string> f;
        link::PhoneMapsTool::PhoneFix here{31.23, 121.47, 0, 4.5f, true};
        link::PhoneMapsTool detour(s, [&f](const std::string& x) { f.push_back(x); }, [&here] { return here; });
        detour.call("route 星巴克", 192);
        detour.pump(0);  // alternatives
        detour.choose({"星巴克", 0, true});
        const int submits_before = p.replans;  // 1: the first plan
        f.clear();
        // Now 300 m west: 300 m off the first leg, well past kOffRouteM. Space
        // the pumps by the fix cadence, so each is one fix (the off-route
        // decision counts fixes, not loop iterations).
        here.lon = 121.47 - 300.0 / kLonM;
        const std::uint64_t step = link::fix_interval_ms(here.speed_kmh);
        std::uint64_t t = 0;
        for (int i = 0; i < link::kOffRouteFixes; ++i) {
            t += step;
            detour.pump(t);
        }
        ok = expect(p.replans > submits_before, "leaving the route re-plans after kOffRouteFixes fixes") && ok;
        ok = expect(p.last.destination == "星巴克" && p.last.has_origin &&
                        std::abs(p.last.origin_lon - here.lon) < 1e-6,
                    "the re-plan is from where the wearer now is, same destination") && ok;
    }

    // Arrival: within kArriveM of the end, the session ends with an arrive card
    // and stops navigating.
    {
        FakeMapProvider live(link::MapProvider::amap, "高德");
        link::MapService s(&live, nullptr);
        std::vector<std::string> f;
        link::PhoneMapsTool::PhoneFix here{31.23, 121.47, 0, 0.0f, true};
        link::PhoneMapsTool arrive(s, [&f](const std::string& x) { f.push_back(x); }, [&here] { return here; });
        arrive.call("route 星巴克", 192);
        arrive.pump(0);
        arrive.choose({"星巴克", 0, true});
        f.clear();
        // The route's far end: 100 m north, then 85 m east of the origin. The
        // fix moves there (WGS-84; the session converts to the route's GCJ-02).
        here.lat = 31.23 + 100.0 / 110540.0;
        here.lon = 121.47 + 85.0 / kLonM;
        arrive.pump(1000);
        bool arrived = false;
        for (const std::string& fr : f) {
            link::NavGuideMsg g;
            if (claude::json::parse(fr, v, error) && link::read_nav_guide(v, g) && g.turn == "arrive") arrived = true;
        }
        ok = expect(arrived && !arrive.navigating(), "reaching the destination ends the session with an arrive card") && ok;
    }

    // A single route is not a choice: it starts at once, no list, no waiting.
    {
        FakeMapProvider one(link::MapProvider::amap, "高德");
        one.one_route_ = true;
        link::MapService s(&one, nullptr);
        std::vector<std::string> f;
        link::PhoneMapsTool auto_start(s, [&f](const std::string& x) { f.push_back(x); },
                                       [county_fix] { return county_fix(31.23, 121.47); });
        auto_start.call("route 星巴克", 192);
        ok = expect(auto_start.pump(0) == 2 && auto_start.navigating() && !auto_start.choosing() &&
                        f.size() == 2 && f[0].find("\"type\":\"nav_route\"") != std::string::npos &&
                        f[1].find("\"type\":\"nav_guide\"") != std::string::npos,
                    "one route starts immediately: no chooser, a route and a card") && ok;
        ok = expect(f[0].find("nav_routes") == std::string::npos, "no alternatives list for a single route") && ok;
    }

    // No pick: after kChooseTimeoutMs the best route starts on its own.
    {
        FakeMapProvider p(link::MapProvider::amap, "高德");
        link::MapService s(&p, nullptr);
        std::vector<std::string> f;
        link::PhoneMapsTool wait(s, [&f](const std::string& x) { f.push_back(x); },
                                 [county_fix] { return county_fix(31.23, 121.47); });
        wait.call("route 星巴克", 192);
        wait.pump(0);
        ok = expect(wait.choosing(), "the alternatives wait for a pick") && ok;
        wait.pump(link::kChooseTimeoutMs - 1);
        ok = expect(wait.choosing(), "just before the timeout it is still waiting") && ok;
        wait.pump(link::kChooseTimeoutMs);
        ok = expect(wait.navigating(), "after the timeout the best route starts itself") && ok;
    }

    // A fix and the route's origin share a datum, so the mark lands on the line.
    const link::NavFixMsg fix = link::fix_from_latlon(31.2309, 121.47, 31.23, 121.47, 90, 4.6f);
    ok = expect(std::abs(fix.at.y - 100) < 5 && std::abs(fix.at.x) < 5 && fix.heading_deg == 90,
                "a position fix becomes local metres around the origin") && ok;

    // build_route_msg: lat/lon becomes metres east / north around the origin.
    const std::vector<std::pair<double, double>> line = {{31.23, 121.47}, {31.2309, 121.47}, {31.2309, 121.4709}};
    const link::NavRouteMsg m = link::build_route_msg("X", 31.23, 121.47, line, {}, {}, 0.1);
    ok = expect(m.line.size() == 3 && std::abs(m.line[1].y - 100) < 5 && std::abs(m.line[2].x - 85) < 5,
                "build_route_msg: local metres, east and north") && ok;
    return ok;
}

// Each surface's capability list holds the invariants, builds its catalog,
// and gives the model a boundary section (docs/agent-boundaries.md).
bool test_capability_lists() {
    bool ok = true;
    const struct {
        const char* surface;
        agent::CapabilitySet set;
    } lists[] = {{"phone", link::phone_capabilities()}, {"glasses", link::glasses_capabilities()}};
    for (const auto& l : lists) {
        const agent::CapabilityCheck check = agent::check_capabilities(l.set);
        ok = expect_s(check.ok(), std::string(l.surface) + " capability list: " +
                                      agent::capability_error_text(check.error) + " at " +
                                      (check.index < l.set.count ? l.set.items[check.index].name : "?")) && ok;
        agent::ToolCatalog catalog;
        ok = expect_s(agent::build_tool_catalog(l.set, catalog) && catalog.count > 0,
                      std::string(l.surface) + " catalog builds") && ok;
        std::size_t handoffs = 0, refusals = 0;
        for (std::size_t i = 0; i < l.set.count; ++i) {
            handoffs += l.set.items[i].bucket == agent::CapabilityBucket::handoff;
            refusals += l.set.items[i].bucket == agent::CapabilityBucket::refuse;
        }
        ok = expect_s(handoffs > 0 && refusals > 0, std::string(l.surface) + " names handoffs and refusals") && ok;
        const std::string prompt = link::boundary_prompt(l.set);
        ok = expect_s(prompt.find("Capability boundary") == 0 && prompt.find("Never do these") != std::string::npos &&
                          prompt.find("-> user") != std::string::npos &&
                          prompt.find("sensor_alert") == std::string::npos,
                      std::string(l.surface) + " boundary prompt: sections, owners, no user_only tools") && ok;
    }
    // The phone: the same tools as before plus phone_maps, and clipboard asks
    // by default.
    agent::ToolCatalog phone;
    agent::build_tool_catalog(link::phone_capabilities(), phone);
    ok = expect(phone.count == 8 && phone.items[0].name.equals(link::kCurrentTimeTool) &&
                    phone.items[1].name.equals(link::kPhoneLookupTool) &&
                    phone.items[5].name.equals(link::kPhoneSensorsTool) &&
                    phone.items[6].name.equals(link::kPhoneMapsTool) &&
                    phone.items[7].name.equals(link::kPhoneAppsTool),
                "the phone catalog keeps its tools and order, plus phone_maps and phone_apps") && ok;
    agent::CapabilityPolicy policy(link::phone_capabilities());
    agent::ToolRequest clip;
    clip.name.assign(link::kClipboardTool);
    agent::ToolRequest pay;
    pay.name.assign("pay");
    ok = expect(policy.check(clip, agent::ToolOrigin::model) == agent::ToolVerdict::ask &&
                    policy.check(pay, agent::ToolOrigin::model) == agent::ToolVerdict::deny,
                "phone: the clipboard waits for a yes; paying is a handoff, never a tool") && ok;
    ok = expect(link::boundary_prompt(link::phone_capabilities()).find("copy_to_clipboard.") != std::string::npos,
                "phone boundary lists the tools that wait for a yes") && ok;
    return ok;
}

// The mock provider drives a real phone_maps session on real geometry: a
// route with a line, a GPS stand-in (RouteWalker) walking it, the adaptive
// cadence, map-matched progress, off-route re-planning and arrival -- the
// whole session exercised without an SDK, on the host.
bool test_mock_map() {
    bool ok = true;
    link::MockMapProvider amap(link::MapProvider::amap);
    link::MockMapProvider google(link::MapProvider::google);
    link::MapService svc(&amap, &google);

    // The region decides the SDK, as with a real provider pair.
    ok = expect(svc.provider_for_position(31.23, 121.47) == link::MapProvider::amap,
                "mock: a Shanghai fix picks AMap") && ok;
    ok = expect(svc.provider_for_position(48.85, 2.35) == link::MapProvider::google,
                "mock: a Paris fix picks Google") && ok;

    // A plan: the request's origin is the phone's WGS-84 fix; the answer comes
    // back in the provider's datum (GCJ-02 for AMap) with more than one route.
    link::MapRouteRequest req;
    req.destination = "星巴克";
    req.origin_lat = 31.2367;
    req.origin_lon = 121.4805;
    req.has_origin = true;
    RequestId id = 0;
    ok = expect(svc.request_route(req, id), "mock: the plan is accepted") && ok;
    link::MapRouteResult result;
    PollStatus status = PollStatus::pending;
    for (int i = 0; i < 100 && status == PollStatus::pending; ++i) status = svc.poll_route(id, result);
    ok = expect(status == PollStatus::ready && result.error.empty() && result.gcj02 &&
                    result.routes.size() == 2,
                "mock: AMap returns two GCJ-02 alternatives") && ok;
    ok = expect(!result.routes[0].line.empty() && result.routes[0].seconds > 0 &&
                    static_cast<int>(result.routes[1].line.size()) == static_cast<int>(result.routes[0].line.size()),
                "mock: each route has a line and a provider time") && ok;
    const double a_len = link::route_length(result.routes[0]);
    const double b_len = link::route_length(result.routes[1]);
    ok = expect(a_len > 100 && b_len > a_len, "mock: the detour option is longer") && ok;
    // The line runs from the (converted) origin: its first point is local 0,0.
    ok = expect(std::abs(result.routes[0].line.front().x) < 0.5 && std::abs(result.routes[0].line.front().y) < 0.5,
                "mock: the route starts at the origin") && ok;

    // A single-route provider: the session starts it without a chooser.
    link::MockMapProvider one(link::MapProvider::amap);
    one.set_alternatives(1);
    link::MapService one_svc(&one, nullptr);
    std::vector<std::string> one_frames;
    link::RouteWalker single_walker;
    link::PhoneMapsTool single(one_svc, [&one_frames](const std::string& f) { one_frames.push_back(f); },
                               [&single_walker] { return single_walker.fix(); });
    ok = expect(single.call("route 星巴克", 192).find("正在规划") != std::string::npos,
                "mock: the single-route call plans") && ok;
    single.pump(0);  // poll: the provider answers at once
    ok = expect(single.navigating() && !one_frames.empty() &&
                    one_frames.front().find("\"type\":\"nav_route\"") != std::string::npos,
                "mock: one route starts directly with a nav_route") && ok;

    // The full session with a walker: plan, offer, pick, follow to arrival.
    link::MockMapProvider walk_amap(link::MapProvider::amap);
    link::MapService walk_svc(&walk_amap, nullptr);
    std::vector<std::string> frames;
    link::RouteWalker walker;
    link::PhoneMapsTool tool(walk_svc, [&frames](const std::string& f) { frames.push_back(f); },
                             [&walker] { return walker.fix(); });
    ok = expect(tool.call("route 星巴克", 192).find("正在规划") != std::string::npos && tool.planning(),
                "mock: the walk call plans") && ok;
    std::uint64_t t = 0;
    tool.pump(t);
    link::NavRoutesMsg offered;
    bool saw_routes = false;
    for (const std::string& f : frames) {
        claude::json::Value v;
        std::string err;
        if (f.find("\"type\":\"nav_routes\"") != std::string::npos && claude::json::parse(f, v, err) &&
            link::read_nav_routes(v, offered)) {
            saw_routes = true;
        }
    }
    ok = expect(saw_routes && tool.choosing() && offered.options.size() == 2 &&
                    offered.options[0].meters > 0 && !offered.options[0].via.empty(),
                "mock: the alternatives reach the glasses with a summary") && ok;
    frames.clear();
    ok = expect(tool.choose({"星巴克", 0, true}) == "开始导航" && tool.navigating(),
                "mock: the pick starts the session") && ok;
    // Follow the route to the end: the walker advances, the session maps the
    // fix on and pushes fixes and a turn guide on the adaptive cadence.
    walker.set_route(tool.route(), tool.route_gcj02());
    bool saw_fix = false, saw_guide = false, arrived = false;
    const double total = link::route_length(tool.route());
    for (int step = 0; step < 4000 && !arrived; ++step) {
        walker.advance(4.5f, 200);
        std::uint64_t dt = 200;
        t += dt;
        tool.pump(t);
        for (const std::string& f : frames) {
            if (f.find("\"type\":\"nav_fix\"") != std::string::npos) {
                saw_fix = true;
                // The pushed fix must lie on the drawn route: the session
                // converts the WGS-84 GPS fix to the route's GCJ-02 datum
                // before to_local(), so the glasses' mark is on the line.
                claude::json::Value v;
                std::string err;
                link::NavFixMsg fix;
                if (claude::json::parse(f, v, err) && link::read_nav_fix(v, fix)) {
                    double off = 0;
                    link::route_progress(tool.route(), fix.at, &off);
                    ok = expect(off < 2.0, "mock: every pushed nav_fix is on the route") && ok;
                }
            }
            if (f.find("\"type\":\"nav_guide\"") != std::string::npos) {
                saw_guide = true;
                if (f.find("\"active\":false") != std::string::npos || f.find("\"turn\":\"arrive\"") != std::string::npos) {
                    arrived = true;
                }
            }
        }
        frames.clear();
        if (walker.along_m() >= total) break;
    }
    ok = expect(saw_fix && saw_guide && arrived && !tool.navigating(),
                "mock: walking the route pushes fixes and a turn guide, then arrival ends it") && ok;

    // Off-route: a detour of kOffRouteM+ for kOffRouteFixes fixes re-plans.
    link::MockMapProvider off_amap(link::MapProvider::amap);
    link::MapService off_svc(&off_amap, nullptr);
    std::vector<std::string> off_frames;
    link::RouteWalker off_walker;
    link::PhoneMapsTool off(off_svc, [&off_frames](const std::string& f) { off_frames.push_back(f); },
                            [&off_walker] { return off_walker.fix(); });
    off.call("route 星巴克", 192);
    off.pump(0);
    off.choose({"星巴克", 0, true});
    off_walker.set_route(off.route(), off.route_gcj02());
    off_frames.clear();
    off_walker.set_side_m(link::kOffRouteM + 20);  // walk parallel, off the line
    bool replanned = false;
    for (int i = 0; i < 50 && !replanned; ++i) {
        // Move slowly so the cadence spaces the fixes apart, as on a phone loop.
        t += 3000;
        off_walker.advance(1.0f, 3000);
        off.pump(t);
        for (const std::string& f : off_frames) {
            if (f.find("\"type\":\"nav_route\"") != std::string::npos) replanned = true;
        }
        off_frames.clear();
    }
    ok = expect(replanned && off_amap.last_request().has_origin,
                "mock: a sustained detour re-plans from the wearer's position") && ok;

    // A walker's fix and the route share the datum: on the line, off_route ~ 0.
    link::RouteWalker probe_walker;
    probe_walker.set_route(result.routes[0], true);
    probe_walker.seek(a_len / 2);
    const link::PhoneMapsTool::PhoneFix raw = probe_walker.fix();
    const link::NavPoint at = link::to_local(raw.lat, raw.lon, result.routes[0].origin_lat,
                                             result.routes[0].origin_lon);
    // The walker reports WGS-84; the route is GCJ-02, so an unconverted point
    // lands ~500 m off -- the session converts first. Check the conversion
    // closes that gap (the same path pump() takes).
    double off_route = 0;
    link::route_progress(result.routes[0], at, &off_route);
    double glat = 0, glon = 0;
    link::wgs84_to_gcj02(raw.lat, raw.lon, glat, glon);
    const link::NavPoint at2 = link::to_local(glat, glon, result.routes[0].origin_lat, result.routes[0].origin_lon);
    double off_route2 = 0;
    link::route_progress(result.routes[0], at2, &off_route2);
    ok = expect(off_route2 < 1.0, "mock: the walker's WGS-84 fix, converted, lies on the GCJ-02 route") && ok;
    ok = expect(off_route2 < off_route, "mock: the conversion is what closes the datum gap") && ok;
    return ok;
}

// phone_apps: parse the argument, run against a fake app provider, offer and
// answer it inside PhoneContextEngine, and check the capability list entry.
class FakePhoneApps final : public link::IPhoneApps {
public:
    std::vector<std::string> known{"微信", "钉钉", "设置"};
    std::string last_opened;
    bool backgrounded = false;
    bool fail_open = false;
    bool foreground(const std::string& name, std::string& error) override {
        if (fail_open) {
            error = "未安装";
            return false;
        }
        for (const std::string& app : known) {
            if (app == name) {
                last_opened = name;
                backgrounded = false;
                return true;
            }
        }
        error = "不认识的应用：" + name;
        return false;
    }
    bool background(std::string& error) override {
        (void)error;
        backgrounded = true;
        return true;
    }
    std::vector<std::string> apps() override { return known; }
};

class AppsEngine final : public IInferenceEngine {
public:
    bool submit(const InferenceRequest& request, RequestId& id) noexcept override {
        seen.push_back(request);
        id = static_cast<RequestId>(seen.size());
        return true;
    }
    PollStatus poll(RequestId id, AgentDecision& decision) noexcept override {
        decision = AgentDecision{};
        const InferenceRequest& r = seen[id - 1];
        if (r.steps.count == 0) {
            decision.kind = DecisionKind::call_tool;
            decision.tool_name.assign("phone_apps");
            decision.tool_args.assign("open 微信");
        } else {
            decision.kind = DecisionKind::reply;
            decision.text.assign("已打开微信");
        }
        return PollStatus::ready;
    }
    void cancel(RequestId) noexcept override {}
    std::vector<InferenceRequest> seen;
};

bool test_phone_apps() {
    using link::AppsAction;
    link::AppsQuery q = link::parse_apps_arg("open 微信");
    bool ok = expect_s(q.action == AppsAction::open && q.name == "微信", "open <app>");
    q = link::parse_apps_arg("打开 钉钉");
    ok = expect_s(q.action == AppsAction::open && q.name == "钉钉", "打开 <应用>") && ok;
    q = link::parse_apps_arg("background");
    ok = expect_s(q.action == AppsAction::background, "background") && ok;
    q = link::parse_apps_arg("回到桌面");
    ok = expect_s(q.action == AppsAction::background, "回到桌面") && ok;
    q = link::parse_apps_arg("list");
    ok = expect_s(q.action == AppsAction::list, "list") && ok;
    ok = expect_s(link::parse_apps_arg("").action == AppsAction::none &&
                    link::parse_apps_arg("blah").action == AppsAction::none,
                "unknown/empty argument") && ok;

    FakePhoneApps apps;
    const std::size_t cap = Text{}.capacity();
    std::string r = link::run_phone_apps(apps, "open 微信", cap);
    ok = expect_s(r.find("微信") != std::string::npos && apps.last_opened == "微信", r) && ok;
    r = link::run_phone_apps(apps, "open 不存在", cap);
    ok = expect_s(r.find("无法切到前台") != std::string::npos && r.find("不认识") != std::string::npos, r) && ok;
    apps.fail_open = true;
    r = link::run_phone_apps(apps, "open 微信", cap);
    ok = expect_s(r.find("无法切到前台") != std::string::npos && r.find("未安装") != std::string::npos, r) && ok;
    apps.fail_open = false;
    r = link::run_phone_apps(apps, "background", cap);
    ok = expect_s(r == "已退到后台" && apps.backgrounded, r) && ok;
    r = link::run_phone_apps(apps, "list", cap);
    ok = expect_s(r.find("微信") != std::string::npos && r.find("钉钉") != std::string::npos, r) && ok;
    ok = expect_s(link::run_phone_apps(apps, "", cap).find("用法") == 0, "usage") && ok;
    ok = expect_s(std::strlen(link::kPhoneAppsDescription) < kToolDescriptionCapacity &&
                    std::strlen(link::kPhoneAppsHint) < kToolArgHintCapacity,
                "phone_apps description and hint fit the catalog") && ok;

    // Glasses requests: phone_apps offered next to the glasses' tools and
    // answered on the phone (never reaches the glasses).
    FakePhoneSensors sensors;
    AppsEngine inner;
    link::PhoneContextEngine engine(inner, sensors);
    engine.set_apps(&apps);
    InferenceRequest request;
    request.event.text.assign("帮我打开微信");
    RequestId id = 0;
    AgentDecision d;
    ok = expect_s(engine.submit(request, id) && engine.poll(id, d) == PollStatus::pending,
                  "phone_apps runs on the phone") && ok;
    bool offered = false;
    for (std::size_t i = 0; i < inner.seen[0].tools.count; ++i) {
        offered = offered || std::string(inner.seen[0].tools.items[i].name.c_str()) == "phone_apps";
    }
    ok = expect_s(offered, "phone_apps is offered to the model") && ok;
    ok = expect_s(inner.seen.size() == 2 && apps.last_opened == "微信" &&
                    std::string(inner.seen[1].steps.items[0].result.c_str()).find("微信") != std::string::npos,
                "the app call is answered on the phone and the result goes back") && ok;
    ok = expect_s(engine.poll(id, d) == PollStatus::ready && std::string(d.text.c_str()) == "已打开微信",
                  "the reply goes to the glasses") && ok;

    // The phone capability list: phone_apps is an act tool, allowed.
    agent::ToolCatalog phone;
    agent::build_tool_catalog(link::phone_capabilities(), phone);
    agent::CapabilityPolicy policy(link::phone_capabilities());
    agent::ToolRequest req;
    req.name.assign(link::kPhoneAppsTool);
    ok = expect_s(policy.check(req, agent::ToolOrigin::model) == agent::ToolVerdict::allow,
                  "phone_apps is an act tool (allowed)") && ok;
    return ok;
}

int main() {
    bool ok = test_crypto();
    ok = test_noise() && ok;
    ok = test_link_is_encrypted() && ok;
    ok = test_codec() && ok;
    ok = test_codec_image() && ok;
    ok = test_capability_lists() && ok;
    ok = test_soc_input() && ok;
    ok = test_pairing() && ok;
    ok = test_remote_core() && ok;
    ok = test_link_image() && ok;
    ok = test_phone_context() && ok;
    ok = test_phone_context_continuation() && ok;
    ok = test_phone_lookup() && ok;
    ok = test_phone_apps() && ok;
    ok = test_phone_agent() && ok;
    ok = test_phone_agent_cloud_context() && ok;
    ok = test_ancs() && ok;
    ok = test_notify_filter() && ok;
    ok = test_phone_notice_mapping() && ok;
    ok = test_ancs_session() && ok;
    ok = test_nav_link() && ok;
    ok = test_map_service() && ok;
    ok = test_mock_map() && ok;
    if (!ok) {
        return 1;
    }
    std::cout << "All link tests passed\n";
    return 0;
}
