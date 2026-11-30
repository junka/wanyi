// Offline tests for the shared libcurl transport (platform/http) and the
// model-backed task router on top of it: endpoint headers, the request/
// response round trip against a local fake server, the tool-free routing
// decisions, and that a failed request falls back instead of failing the
// turn. No API key or network access is needed.

#include "claude_router.hpp"
#include "http_client.hpp"
#include "http_router.hpp"
#include "mini_json.hpp"
#include "openai_chat.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace http = agent::http;
namespace json = agent::claude::json;

bool expect(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

// HTTP server on 127.0.0.1 that answers one connection per canned response,
// in order, and records each request.
class FakeServer {
public:
    explicit FakeServer(std::vector<std::string> responses)
        : responses_(std::move(responses)) {
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        ::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        socklen_t len = sizeof(addr);
        ::getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len);
        port_ = ntohs(addr.sin_port);
        ::listen(fd_, 1);
        thread_ = std::thread([this] { serve(); });
    }
    explicit FakeServer(std::string response)
        : FakeServer(std::vector<std::string>{std::move(response)}) {}
    ~FakeServer() {
        ::shutdown(fd_, SHUT_RDWR);
        ::close(fd_);
        thread_.join();
    }
    std::string url() const { return "http://127.0.0.1:" + std::to_string(port_); }
    const std::vector<std::string>& requests() const { return requests_; }

private:
    void serve() {
        for (const std::string& response : responses_) {
            requests_.emplace_back();
            if (!serve_one(response, requests_.back())) {
                return;
            }
        }
    }

    bool serve_one(const std::string& response_, std::string& request_) {
        const int client = ::accept(fd_, nullptr, nullptr);
        if (client < 0) {
            return false;
        }
        char buffer[8192];
        std::size_t expected = std::string::npos;
        while (request_.size() < expected) {
            const ssize_t n = ::recv(client, buffer, sizeof(buffer), 0);
            if (n <= 0) {
                break;
            }
            request_.append(buffer, static_cast<std::size_t>(n));
            const std::size_t header_end = request_.find("\r\n\r\n");
            if (header_end != std::string::npos && expected == std::string::npos) {
                const std::size_t cl = request_.find("Content-Length: ");
                const std::size_t length =
                    cl == std::string::npos ? 0 : std::stoul(request_.substr(cl + 16));
                expected = header_end + 4 + length;
            }
        }
        const std::string reply = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                                  "Content-Length: " +
                                  std::to_string(response_.size()) +
                                  "\r\nConnection: close\r\n\r\n" + response_;
        ::send(client, reply.data(), reply.size(), 0);
        ::close(client);
        return true;
    }

    std::vector<std::string> responses_;
    int fd_ = -1;
    unsigned short port_ = 0;
    std::thread thread_;
    std::vector<std::string> requests_;
};

agent::TaskRouteRequest sample_route_request() {
    agent::TaskRouteRequest request;
    request.event.text.assign("book a table for friday");
    request.has_active_task = true;
    request.active_task.id = 7;
    request.active_task.title.assign("groceries");
    request.suspended_tasks.count = 1;
    request.suspended_tasks.items[0].id = 3;
    request.suspended_tasks.items[0].title.assign("trip to kyoto");
    return request;
}

// An Anthropic Messages response whose text is the routing decision JSON.
std::string route_reply(const std::string& decision_json) {
    std::string body = R"({"stop_reason":"end_turn","content":[{"type":"text","text":)";
    json::append_string(body, decision_json);
    body += "}]}";
    return body;
}

// An OpenAI-compatible Chat Completions response carrying the same decision.
std::string chat_route_reply(const std::string& decision_json) {
    std::string body = R"({"choices":[{"index":0,"finish_reason":"stop","message":)"
                       R"({"role":"assistant","content":)";
    json::append_string(body, decision_json);
    body += "}}]}";
    return body;
}

agent::PollStatus wait_for(http::CurlModelTaskRouter& router, agent::RequestId id,
                           agent::TaskRouteDecision& decision) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    agent::PollStatus status = agent::PollStatus::pending;
    while (status == agent::PollStatus::pending &&
           std::chrono::steady_clock::now() < deadline) {
        status = router.poll(id, decision);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return status;
}

bool test_endpoints() {
    const http::HttpEndpoint claude =
        http::HttpEndpoint::claude("sk-ant-x", "https://api.anthropic.com/",
                                   agent::claude::kRefusalFallbackBeta);
    bool ok = expect(claude.url == "https://api.anthropic.com/v1/messages" &&
                         claude.unusable.empty(),
                     "claude endpoint appends one /v1/messages");
    bool has_key = false;
    bool has_version = false;
    bool has_beta = false;
    for (const auto& header : claude.headers) {
        has_key = has_key || (header.first == "x-api-key" && header.second == "sk-ant-x");
        has_version = has_version || (header.first == "anthropic-version" &&
                                      header.second == agent::claude::kAnthropicVersion);
        has_beta = has_beta || (header.first == "anthropic-beta" &&
                                header.second == agent::claude::kRefusalFallbackBeta);
    }
    ok = expect(has_key && has_version && has_beta,
                "claude endpoint carries key, version and fallback beta") && ok;

    const http::HttpEndpoint keyless = http::HttpEndpoint::claude("", "https://x");
    ok = expect(keyless.unusable == "missing API key",
                "an empty key makes the endpoint unusable") && ok;

    const http::HttpEndpoint local = http::HttpEndpoint::openai("", "http://10.0.0.2:11434/v1");
    ok = expect(local.url == "http://10.0.0.2:11434/v1/chat/completions" &&
                    local.unusable.empty() && local.headers.empty(),
                "a keyless local server is usable without an authorization header") && ok;
    return ok;
}

bool test_client_round_trip() {
    FakeServer server(R"({"ok":true})");
    http::HttpClient client(http::HttpEndpoint::openai("k", server.url()), 5000);
    bool ok = expect(client.usable(), "the client is usable against a local server");
    agent::RequestId id = 0;
    std::string error;
    ok = expect(client.submit(R"({"hello":"world"})", id, error),
                "submit starts a request") && ok;
    ok = expect(client.busy(), "an in-flight request reports busy") && ok;

    http::HttpClient::Result result;
    agent::PollStatus status = agent::PollStatus::pending;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (status == agent::PollStatus::pending &&
           std::chrono::steady_clock::now() < deadline) {
        status = client.poll(id, result);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ok = expect(status == agent::PollStatus::ready && result.http_status == 200 &&
                    result.body == R"({"ok":true})" && result.transport_error.empty(),
                "the server's body and status come back") && ok;
    ok = expect(!client.busy(), "the slot is released after a response") && ok;

    const std::string& raw = server.requests().front();
    ok = expect(raw.rfind("POST /chat/completions HTTP/1.1", 0) == 0 &&
                    raw.find("authorization: Bearer k") != std::string::npos &&
                    raw.find("content-type: application/json") != std::string::npos &&
                    raw.find(R"({"hello":"world"})") != std::string::npos,
                "the request carries the endpoint, auth and the body") && ok;
    return ok;
}

bool test_client_failures() {
    http::HttpClient unusable(http::HttpEndpoint::claude("", "https://x"), 5000);
    agent::RequestId id = 0;
    std::string error;
    bool ok = expect(!unusable.submit("{}", id, error) && error == "missing API key",
                     "submit refuses an unusable endpoint with its reason");

    // Port 1 on loopback is closed: the transfer fails without blocking.
    http::HttpClient closed(http::HttpEndpoint::openai("k", "http://127.0.0.1:1"), 5000);
    ok = expect(closed.submit("{}", id, error), "submit to a closed port enqueues") && ok;
    http::HttpClient::Result result;
    agent::PollStatus status = agent::PollStatus::pending;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (status == agent::PollStatus::pending &&
           std::chrono::steady_clock::now() < deadline) {
        status = closed.poll(id, result);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ok = expect(status == agent::PollStatus::failed && !result.transport_error.empty() &&
                    result.transport_error.find("k") == std::string::npos,
                "transport failures surface without leaking the key") && ok;

    // Cancel frees the slot and is idempotent.
    agent::RequestId ids[http::HttpClient::kMaxInFlight] = {};
    bool filled = true;
    for (agent::RequestId& slot_id : ids) {
        filled = closed.submit("{}", slot_id, error) && filled;
    }
    agent::RequestId extra = 0;
    ok = expect(filled && !closed.submit("{}", extra, error) &&
                    error == "all request slots busy",
                "capacity is bounded") && ok;
    closed.cancel(ids[0]);
    closed.cancel(ids[0]);
    ok = expect(closed.poll(ids[0], result) == agent::PollStatus::failed &&
                    closed.submit("{}", extra, error),
                "cancel is idempotent and frees the slot") && ok;
    return ok;
}

bool test_router_over_claude() {
    FakeServer server(route_reply(
        R"({"action":"resume","task_id":3,"title":"","clarification":""})"));
    agent::claude::RouterConfig config;
    config.api_key = "test-key";
    config.base_url = server.url();
    http::CurlModelTaskRouter router(config);

    const agent::TaskRouteRequest request = sample_route_request();
    agent::RequestId id = 0;
    bool ok = expect(router.submit(request, id), "the router accepts a request");
    agent::TaskRouteDecision decision;
    ok = expect(wait_for(router, id, decision) == agent::PollStatus::ready &&
                    decision.action == agent::TaskRouteAction::resume_task &&
                    decision.task_id == 3 && router.fallbacks() == 0,
                "the model's resume decision comes back") && ok;
    const std::string& raw = server.requests().front();
    ok = expect(raw.rfind("POST /v1/messages HTTP/1.1", 0) == 0 &&
                    raw.find("x-api-key: test-key") != std::string::npos,
                "routing goes to the Messages endpoint with the key") && ok;
    ok = expect(router.poll(id, decision) == agent::PollStatus::failed,
                "a resolved routing id is released") && ok;
    return ok;
}

bool test_router_over_openai() {
    FakeServer server(chat_route_reply(
        R"({"action":"new_task","task_id":0,"title":"dinner","clarification":""})"));
    agent::openai::RouterChatConfig config;
    config.api_key = "k";
    config.base_url = server.url();
    config.model = "deepseek-chat";
    http::CurlModelTaskRouter router(config);

    agent::RequestId id = 0;
    bool ok = expect(router.submit(sample_route_request(), id),
                     "the OpenAI-compatible router accepts a request");
    agent::TaskRouteDecision decision;
    ok = expect(wait_for(router, id, decision) == agent::PollStatus::ready &&
                    decision.action == agent::TaskRouteAction::new_task &&
                    std::string(decision.new_task_title.c_str()) == "dinner",
                "the chat-format decision comes back") && ok;
    const std::string& raw = server.requests().front();
    ok = expect(raw.rfind("POST /chat/completions HTTP/1.1", 0) == 0 &&
                    raw.find("authorization: Bearer k") != std::string::npos,
                "routing goes to the chat completions endpoint") && ok;
    return ok;
}

bool test_router_fallbacks() {
    // A server that answers with an unusable decision: the router must fall
    // back to continuing the active task rather than failing the turn.
    FakeServer server(route_reply(R"({"action":"resume","task_id":99,"title":"","clarification":""})"));
    agent::claude::RouterConfig config;
    config.api_key = "test-key";
    config.base_url = server.url();
    http::CurlModelTaskRouter router(config);
    const agent::TaskRouteRequest request = sample_route_request();
    agent::RequestId id = 0;
    bool ok = expect(router.submit(request, id), "submit with a bad decision");
    agent::TaskRouteDecision decision;
    ok = expect(wait_for(router, id, decision) == agent::PollStatus::ready &&
                    decision.action == agent::TaskRouteAction::continue_active &&
                    router.fallbacks() == 1 && !router.last_error().empty(),
                "an inconsistent decision falls back to continuing the task") && ok;

    // No model at all: decided locally without a request and without a fallback.
    http::CurlModelTaskRouter offline(agent::claude::RouterConfig{});
    agent::TaskRouteRequest first;
    first.event.text.assign("hello");
    ok = expect(offline.submit(first, id) && wait_for(offline, id, decision) == agent::PollStatus::ready &&
                    decision.action == agent::TaskRouteAction::new_task &&
                    offline.fallbacks() == 0,
                "the first message starts a task without calling a model") && ok;
    return ok;
}

}  // namespace

int main() {
    bool ok = test_endpoints();
    ok = test_client_round_trip() && ok;
    ok = test_client_failures() && ok;
    ok = test_router_over_claude() && ok;
    ok = test_router_over_openai() && ok;
    ok = test_router_fallbacks() && ok;
    if (!ok) {
        return 1;
    }
    std::cout << "All HTTP transport and router tests passed\n";
    return 0;
}
