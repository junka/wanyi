// Live end-to-end test: AgentCore + Linux task/memory adapters + the real
// Claude Messages API. It spends API credits, so it runs only when both
//   ANTHROPIC_API_KEY is set and AGENT_E2E=1
// and otherwise exits with 77, which CTest reports as skipped.
//
//   AGENT_E2E=1 ctest --test-dir build -L e2e --output-on-failure

#include "agent/agent_core.hpp"
#include "agent/basic_rules.hpp"
#include "claude_inference.hpp"
#include "linux_adapters.hpp"

#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>

namespace {

constexpr int kSkip = 77;

class RecordingOutput final : public agent::IAgentOutput {
public:
    bool publish(const agent::AgentResponse& response) noexcept override {
        last = response;
        ++count;
        std::cout << (response.is_error ? "  error" : "  agent") << "[task:"
                  << response.task_id << "]: " << response.text.c_str() << '\n';
        return true;
    }
    agent::AgentResponse last;
    std::size_t count = 0;
};

bool expect(bool condition, const char* message) {
    std::cout << (condition ? "PASS: " : "FAIL: ") << message << '\n';
    return condition;
}

}  // namespace

int main() {
    using namespace agent;
    using namespace agent::linux_port;

    const char* key = std::getenv("ANTHROPIC_API_KEY");
    const char* enabled = std::getenv("AGENT_E2E");
    if (key == nullptr || *key == '\0' || enabled == nullptr ||
        std::strcmp(enabled, "1") != 0) {
        std::cout << "skipped: set ANTHROPIC_API_KEY and AGENT_E2E=1 to run\n";
        return kSkip;
    }

    claude::ClaudeConfig config;
    config.api_key = key;
    if (const char* model = std::getenv("AGENT_CLAUDE_MODEL")) {
        config.model = model;
    }

    FixedEventQueue events;
    LinuxAgentStore store;
    StubTaskRouter router;
    ApproxTokenCounter counter;
    BoundedExtractiveCompressor compressor;
    BasicSensorRules rules;
    LoopbackNetworkClient network;
    // Delegates to the demo executor and remembers what the model asked for.
    struct RecordingTools final : ISystemToolExecutor {
        bool submit(const ToolRequest& request, RequestId& id) noexcept override {
            ++calls;
            last_args = request.args;
            return inner.submit(request, id);
        }
        PollStatus poll(RequestId id, Text& result) noexcept override {
            return inner.poll(id, result);
        }
        void cancel(RequestId id) noexcept override { inner.cancel(id); }
        bool describe(ToolCatalog& catalog) noexcept override {
            return inner.describe(catalog);
        }
        DemoToolExecutor inner;
        int calls = 0;
        ToolArgs last_args;
    } tools;
    claude::ClaudeInferenceEngine inference(config);
    RecordingOutput output;
    ContextBudget budget;
    budget.max_tokens = 1024;
    AgentCore core(events, store, router, store, counter, &compressor, rules, output,
                   &inference, &network, &tools, budget, AgentTimeouts{90000});
    core.set_memory_tools(true);
    ToolCatalog catalog;
    if (!core.model_tool_catalog(catalog)) {
        std::cerr << "cannot read the tool catalog\n";
        return 1;
    }
    inference.set_tools(claude::tools_from_catalog(catalog));

    const auto start = std::chrono::steady_clock::now();
    auto run_turn = [&](AgentEvent event) {
        static std::uint32_t next_id = 1;
        event.id = next_id++;
        event.timestamp_ms = event.id * 1000U;
        std::cout << "user: " << event.text.c_str() << '\n';
        const std::size_t before = output.count;
        if (!events.try_push(event)) {
            return false;
        }
        while (output.count == before) {
            const auto now = static_cast<std::uint32_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - start)
                    .count());
            core.tick(now);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (output.last.is_error) {
            std::cout << "  backend: " << inference.last_error() << '\n';
        }
        return !output.last.is_error;
    };

    AgentEvent fact;
    fact.text.assign("Please remember: my locker code is 4721.");
    fact.importance = 2;
    fact.protected_fact = true;
    fact.retention = RetentionPolicy::archive_allowed;
    bool ok = expect(run_turn(fact), "a protected fact gets a model reply");

    AgentEvent recall;
    recall.text.assign("What is my locker code? Answer with just the number.");
    ok = expect(run_turn(recall) && output.last.text.size() > 0 &&
                    std::strstr(output.last.text.c_str(), "4721") != nullptr,
                "task memory reaches the model: it recalls the locker code") &&
         ok;

    AgentEvent tool;
    tool.text.assign("Use the echo tool to echo exactly: hello e2e");
    // The tool result goes back to the model, which then answers the user.
    ok = expect(run_turn(tool) && tools.calls >= 1 &&
                    std::strstr(tools.last_args.c_str(), "hello e2e") != nullptr &&
                    output.last.text.size() > 0,
                "a model tool call runs the local executor and the model replies") &&
         ok;
    std::cout << "  tool calls: " << tools.calls << '\n';

    AgentEvent chinese;
    chinese.text.assign("用一句中文说你好");
    ok = expect(run_turn(chinese) && output.last.text.size() > 0,
                "a non-ASCII turn round-trips") &&
         ok;

    std::cout << (ok ? "Claude e2e passed\n" : "Claude e2e FAILED\n");
    return ok ? 0 : 1;
}
