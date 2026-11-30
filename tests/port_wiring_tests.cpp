// Host verification that the shared port source list (cmake/port_library.cmake)
// compiles and links as one library, with every optional layer on. This is the
// source list android/CMakeLists.txt uses, minus the NDK; the Android build
// differs only in toolchain, the sqlite3 amalgamation and libcurl.
//
// It is not a second implementation of the bridge: ios/AgentBridge/AGTAgent.mm
// remains the reference facade, and the Apple transport stays platform/apple.
// What this checks is that the portable pieces -- core, protocol mappings,
// link, libcurl transport, router, engines, SQLite store -- build and link
// together from that one list, so a port cannot silently miss a source.

#include "agent/agent_core.hpp"
#include "agent/basic_rules.hpp"

#include "capabilities.hpp"
#include "claude_inference.hpp"
#include "http_client.hpp"
#include "http_router.hpp"
#include "link_endpoint.hpp"
#include "linux_adapters.hpp"
#include "openai_inference.hpp"
#include "sqlite_store.hpp"

#include <cstdio>
#include <iostream>
#include <string>
#include <vector>

namespace {

using namespace agent;

// Exercises that every optional capability is compiled in and can be
// constructed, without opening a socket, database file, or network request.
bool check_wiring() {
    bool ok = true;

    // The verification adapters every port ships (iOS uses these too).
    linux_port::FixedEventQueue events;
    linux_port::StubTaskRouter router;
    linux_port::ApproxTokenCounter tokens;
    linux_port::BoundedExtractiveCompressor compressor;
    linux_port::StubInferenceEngine stub;
    linux_port::LoopbackNetworkClient network;
    linux_port::LinuxAgentStore store;
    BasicSensorRules rules;
    linux_port::StreamOutput output(std::cout);
    linux_port::StreamTracer tracer(std::cerr);
    (void)events;
    (void)router;
    (void)tokens;
    (void)compressor;
    (void)stub;
    (void)network;
    (void)store;
    (void)rules;
    (void)output;
    (void)tracer;

    // The phone capability list is the single source of tools, policy and
    // the model's boundary (docs/agent-boundaries.md).
    const CapabilitySet phone = link::phone_capabilities();
    ToolCatalog catalog;
    if (!build_tool_catalog(phone, catalog) || catalog.count == 0) {
        std::fprintf(stderr, "FAIL: phone capability catalog is empty\n");
        ok = false;
    }
    if (link::boundary_prompt(phone).empty()) {
        std::fprintf(stderr, "FAIL: capability boundary prompt is empty\n");
        ok = false;
    }
    CapabilityPolicy policy(phone);

    // Both libcurl engines and the model router construct (no request is sent).
    claude::ClaudeConfig claude_config;
    claude_config.api_key = "test-key";
    claude::ClaudeInferenceEngine claude_engine(claude_config);
    claude_engine.set_tools(claude::tools_from_catalog(catalog));
    claude_engine.set_per_request_tools(true);
    claude_engine.set_image_lookup([](std::uint32_t) { return std::vector<claude::ImageInput>{}; });
    if (claude_engine.last_error() != std::string()) {
        std::fprintf(stderr, "FAIL: claude engine constructed with an error: %s\n",
                     claude_engine.last_error().c_str());
        ok = false;
    }

    openai::ChatConfig chat_config;
    chat_config.api_key = "k";
    chat_config.model = "deepseek-chat";
    openai::CurlChatInferenceEngine chat_engine(chat_config);
    chat_engine.set_tools(claude::tools_from_catalog(catalog));

    http::CurlModelTaskRouter router_claude(claude::RouterConfig{});
    http::CurlModelTaskRouter router_chat(openai::RouterChatConfig{});

    // The link endpoint configures without connecting (role + id only).
    link::LinkConfig link_config;
    link_config.role = link::LinkRole::phone;
    link_config.device_id = "port-check";
    link_config.device_name = "port-check";
    link::LinkEndpoint endpoint(link_config);
    if (endpoint.status().state != link::LinkState::stopped) {
        std::fprintf(stderr, "FAIL: link endpoint starts connected\n");
        ok = false;
    }

    // The store constructs without a path; opening real files is the app's job.
    sqlite::SqliteAgentStore sqlite_store;
    if (sqlite_store.is_open()) {
        std::fprintf(stderr, "FAIL: sqlite store open before open()\n");
        ok = false;
    }
    return ok;
}

}  // namespace

int main() {
    if (!check_wiring()) {
        return 1;
    }
    std::cout << "All port wiring checks passed\n";
    return 0;
}
