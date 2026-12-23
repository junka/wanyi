// Offline tests for the Claude adapter: JSON handling, request building,
// response mapping, and the full libcurl path against a local fake server.
// No API key or network access is needed.

#include "claude_inference.hpp"
#include "claude_router.hpp"
#include "mini_json.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {

using agent::AgentDecision;
using agent::DecisionKind;
using agent::PollStatus;
using agent::RequestId;
namespace claude = agent::claude;
namespace json = agent::claude::json;

bool expect(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

bool valid_utf8(const char* data, std::size_t size) {
    std::size_t i = 0;
    while (i < size) {
        const unsigned char c = static_cast<unsigned char>(data[i]);
        std::size_t extra = 0;
        if (c >= 0x80) {
            if ((c >> 5) == 0x6) {
                extra = 1;
            } else if ((c >> 4) == 0xE) {
                extra = 2;
            } else if ((c >> 3) == 0x1E) {
                extra = 3;
            } else {
                return false;
            }
        }
        for (std::size_t k = 1; k <= extra; ++k) {
            if (i + k >= size ||
                (static_cast<unsigned char>(data[i + k]) & 0xC0) != 0x80) {
                return false;
            }
        }
        i += extra + 1;
    }
    return true;
}

claude::ClaudeConfig test_config() {
    claude::ClaudeConfig config;
    config.api_key = "test-key";
    config.tools.push_back({"echo", "Echo text back to the user.", "Text to echo."});
    return config;
}

agent::InferenceRequest sample_request() {
    agent::InferenceRequest request;
    request.task.title.assign("groceries");
    request.memory.protected_facts.assign("user: allergic to \"peanuts\"\n");
    request.memory.recent.assign("user: buy milk\nagent: noted\n");
    request.memory.user_facts.assign("user: drinks green tea\n");
    request.event.text.assign("what should I avoid?\tthanks");
    return request;
}

bool test_json() {
    json::Value v;
    std::string error;
    bool ok = expect(json::parse(R"({"a":[1,true,null,"x\n\"y\""],"b":{"c":-2.5e1}})", v,
                                 error),
                     "json parses nested document");
    ok = expect(v.get("a") != nullptr && v.get("a")->array.size() == 4 &&
                    v.get("a")->array[3].str() == "x\n\"y\"" &&
                    v.get("b")->get("c")->number == -25.0,
                "json values decode") && ok;
    ok = expect(json::parse(R"("你好 😀")", v, error) &&
                    v.str() == "\xE4\xBD\xA0\xE5\xA5\xBD \xF0\x9F\x98\x80",
                "json decodes BMP and surrogate-pair escapes to UTF-8") && ok;
    ok = expect(!json::parse(R"({"a":1,})", v, error) &&
                    !json::parse(R"("\ud83d")", v, error) &&
                    !json::parse("[1] x", v, error) && !json::parse("", v, error),
                "json rejects malformed input") && ok;
    std::string out;
    json::append_string(out, std::string("a\"b\\c\n\x01", 7));
    ok = expect(out == "\"a\\\"b\\\\c\\n\\u0001\"", "json escapes strings") && ok;
    return ok;
}

bool test_request_body() {
    const std::string body = claude::build_request_body(test_config(), sample_request());
    json::Value v;
    std::string error;
    bool ok = expect(json::parse(body, v, error), "request body is valid JSON");
    ok = expect(v.get("model")->str() == "claude-opus-5-5" &&
                    v.get("max_tokens")->number == 16000 &&
                    v.get("output_config")->get("effort")->str() == "medium" &&
                    v.get("fallbacks")->str() == "default" &&
                    v.get("thinking") == nullptr,
                "request sets model, max_tokens, effort and fallback") && ok;
    const json::Value* tool = &v.get("tools")->array.at(0);
    ok = expect(tool->get("name")->str() == "echo" && tool->get("strict")->boolean &&
                    tool->get("input_schema")->get("required")->array.at(0).str() ==
                        "text",
                "tools are declared strict with a required text argument") && ok;
    const std::string& content = v.get("messages")->array.at(0).get("content")->str();
    ok = expect(content.find("Protected facts:\nuser: allergic to \"peanuts\"") !=
                        std::string::npos &&
                    content.find("About the user:\nuser: drinks green tea\n") !=
                        std::string::npos &&
                    content.find("Recent turns:\nuser: buy milk") != std::string::npos &&
                    content.find("User: what should I avoid?\tthanks") !=
                        std::string::npos,
                "user message carries memory sections, cross-session user facts and the input") && ok;
    ok = expect(body.find("test-key") == std::string::npos,
                "the API key never appears in the body") && ok;
    return ok;
}

bool test_request_body_with_images() {
    const std::vector<claude::ImageInput> images = {{"image/jpeg", "/9j/AA=="},
                                                    {"image/png", "iVBORw=="}};
    const std::string body =
        claude::build_request_body(test_config(), sample_request(), {}, images);
    json::Value v;
    std::string error;
    bool ok = expect(json::parse(body, v, error), "image request body is valid JSON");
    const json::Value& content = *v.get("messages")->array.at(0).get("content");
    ok = expect(content.array.size() == 3, "images and text are content blocks") && ok;
    const json::Value& first = content.array.at(0);
    ok = expect(first.get("type")->str() == "image" &&
                    first.get("source")->get("type")->str() == "base64" &&
                    first.get("source")->get("media_type")->str() == "image/jpeg" &&
                    first.get("source")->get("data")->str() == "/9j/AA==" &&
                    content.array.at(1).get("source")->get("media_type")->str() ==
                        "image/png",
                "images come first, in order, as base64 sources") && ok;
    const json::Value& text = content.array.at(2);
    ok = expect(text.get("type")->str() == "text" &&
                    text.get("text")->str().find("User: what should I avoid?") !=
                        std::string::npos,
                "the text block carries memory and the input") && ok;
    return ok;
}

agent::TaskRouteRequest sample_route_request() {
    agent::TaskRouteRequest request;
    request.event.text.assign("book a table for friday");
    request.has_active_task = true;
    request.active_task.id = 7;
    request.active_task.title.assign("groceries");
    request.active_task.summary.assign("weekly shopping list");
    request.suspended_tasks.count = 1;
    request.suspended_tasks.items[0].id = 3;
    request.suspended_tasks.items[0].title.assign("trip to kyoto");
    return request;
}

std::string route_reply(const std::string& decision_json) {
    std::string body = R"({"stop_reason":"end_turn","content":[{"type":"thinking","thinking":""},)"
                       R"({"type":"text","text":)";
    json::append_string(body, decision_json);
    body += "}]}";
    return body;
}

bool test_route_request_body() {
    claude::RouterConfig config;
    const std::string body = claude::build_route_request_body(config, sample_route_request());
    json::Value v;
    std::string error;
    bool ok = expect(json::parse(body, v, error), "route body is valid JSON");
    const json::Value* format = v.get("output_config")->get("format");
    ok = expect(v.get("model")->str() == "claude-haiku-5-5" &&
                    v.get("output_config")->get("effort")->str() == "low" &&
                    format->get("type")->str() == "json_schema" &&
                    format->get("schema")->get("properties")->get("action")->get("enum")->array.size() == 4 &&
                    v.get("tools") == nullptr && v.get("thinking") == nullptr,
                "route body asks a small model for schema-bound JSON") && ok;
    const std::string& content = v.get("messages")->array.at(0).get("content")->str();
    ok = expect(content.find("#7 groceries | weekly shopping list") != std::string::npos &&
                    content.find("Suspended tasks:\n#3 trip to kyoto") != std::string::npos &&
                    content.find("Message:\nbook a table for friday") != std::string::npos,
                "route body lists the active and suspended tasks and the message") && ok;
    return ok;
}

bool test_route_decisions() {
    const agent::TaskRouteRequest request = sample_route_request();
    agent::TaskRouteDecision d;
    std::string error;
    bool ok = expect(claude::parse_route_response(
                         200, route_reply(R"({"action":"continue","task_id":0,"title":"","clarification":""})"),
                         request, d, error) &&
                         d.action == agent::TaskRouteAction::continue_active,
                     "continue maps to continue_active");
    ok = expect(claude::parse_route_response(
                    200, route_reply(R"({"action":"resume","task_id":3,"title":"","clarification":""})"),
                    request, d, error) &&
                    d.action == agent::TaskRouteAction::resume_task && d.task_id == 3,
                "resume names a suspended task") && ok;
    ok = expect(claude::parse_route_response(
                    200, route_reply(R"({"action":"new_task","task_id":0,"title":"dinner","clarification":""})"),
                    request, d, error) &&
                    d.action == agent::TaskRouteAction::new_task &&
                    std::string(d.new_task_title.c_str()) == "dinner",
                "new_task carries the model's title") && ok;
    ok = expect(claude::parse_route_response(
                    200, route_reply(R"({"action":"new_task","task_id":0,"title":"","clarification":""})"),
                    request, d, error) &&
                    std::string(d.new_task_title.c_str()) == "book a table for friday",
                "an untitled new task is named after the message") && ok;
    ok = expect(claude::parse_route_response(
                    200, route_reply(R"({"action":"clarify","task_id":0,"title":"","clarification":"Which trip?"})"),
                    request, d, error) &&
                    d.action == agent::TaskRouteAction::clarify &&
                    std::string(d.clarification.c_str()) == "Which trip?",
                "clarify carries the question") && ok;
    ok = expect(claude::parse_route_response(
                    200, route_reply(R"({"action":"resume","task_id":7,"title":"","clarification":""})"),
                    request, d, error) &&
                    d.action == agent::TaskRouteAction::continue_active,
                "resuming the active task is a continue") && ok;
    ok = expect(!claude::parse_route_response(
                    200, route_reply(R"({"action":"resume","task_id":99,"title":"","clarification":""})"),
                    request, d, error),
                "resuming an unknown task is rejected") && ok;
    ok = expect(claude::parse_route_response(
                    200, route_reply("```json\n{\"action\":\"resume\",\"task_id\":3,"
                                     "\"title\":\"\",\"clarification\":\"\"}\n```"),
                    request, d, error) &&
                    d.action == agent::TaskRouteAction::resume_task && d.task_id == 3,
                "a fenced JSON decision is accepted") && ok;
    ok = expect(!claude::parse_route_response(
                    200, route_reply(R"({"action":"clarify","task_id":0,"title":"","clarification":""})"),
                    request, d, error),
                "clarify without a question is rejected") && ok;
    ok = expect(!claude::parse_route_response(200, R"({"stop_reason":"refusal","content":[]})",
                                              request, d, error) &&
                    !claude::parse_route_response(529, R"({"error":{"type":"overloaded_error"}})",
                                                  request, d, error) &&
                    error.find("529") != std::string::npos,
                "refusals and HTTP errors fail") && ok;

    // Hints and the first message need no model; failures fall back.
    agent::TaskRouteRequest hinted = request;
    hinted.event.task_route_hint = agent::TaskRouteHint::resume_task;
    hinted.event.requested_task_id = 3;
    ok = expect(claude::route_without_model(hinted, d) &&
                    d.action == agent::TaskRouteAction::resume_task && d.task_id == 3,
                "a resume hint is honored without the model") && ok;
    agent::TaskRouteRequest first;
    first.event.text.assign("hello");
    ok = expect(claude::route_without_model(first, d) &&
                    d.action == agent::TaskRouteAction::new_task,
                "the first message starts a task without the model") && ok;
    ok = expect(!claude::route_without_model(request, d), "other messages ask the model") && ok;
    claude::fallback_route(request, d);
    ok = expect(d.action == agent::TaskRouteAction::continue_active,
                "the fallback continues the active task") && ok;
    return ok;
}

bool test_parse_response() {
    AgentDecision d;
    std::string error;
    bool ok = expect(claude::parse_response(200,
                         R"({"stop_reason":"end_turn","content":[)"
                         R"({"type":"thinking","thinking":"","signature":"s"},)"
                         R"({"type":"text","text":"Avoid "},{"type":"text","text":"peanuts."}]})",
                         d, error) &&
                         d.kind == DecisionKind::reply && d.text.equals("Avoid peanuts."),
                     "text blocks become a reply; thinking blocks are skipped");
    std::string reasoning;
    ok = expect(claude::parse_response(200,
                    R"({"stop_reason":"end_turn","content":[{"type":"thinking","thinking":"first"},)"
                    R"({"type":"thinking","thinking":"second"},{"type":"text","text":"answer"}]})",
                    d, error, nullptr, &reasoning) &&
                    d.kind == DecisionKind::reply && d.text.equals("answer") &&
                    reasoning == "first\nsecond",
                "thinking text is surfaced to the caller when asked, never in the reply") && ok;
    ok = expect(claude::parse_response(200,
                    R"({"stop_reason":"tool_use","content":[{"type":"text","text":"ok"},)"
                    R"({"type":"tool_use","id":"t1","name":"echo","input":{"text":"hi"}}]})",
                    d, error) &&
                    d.kind == DecisionKind::call_tool && d.tool_name.equals("echo") &&
                    d.tool_args.equals("hi"),
                "tool_use becomes call_tool") && ok;
    ok = expect(!claude::parse_response(200,
                    R"({"stop_reason":"refusal","stop_details":{"type":"refusal",)"
                    R"("category":"cyber"},"content":[]})",
                    d, error) &&
                    error == "refusal (cyber)",
                "refusal fails with its category") && ok;
    ok = expect(!claude::parse_response(401,
                    R"({"type":"error","error":{"type":"authentication_error",)"
                    R"("message":"invalid x-api-key"}})",
                    d, error) &&
                    error == "HTTP 401 authentication_error: invalid x-api-key",
                "HTTP errors report status, type and message") && ok;
    ok = expect(!claude::parse_response(502, "<html>bad gateway</html>", d, error) &&
                    error == "HTTP 502",
                "non-JSON error bodies still report the status") && ok;
    ok = expect(!claude::parse_response(200, R"({"stop_reason":"end_turn","content":[]})",
                                        d, error),
                "an empty reply fails") && ok;

    std::string long_args(200, 'a');
    ok = expect(!claude::parse_response(200,
                    R"({"stop_reason":"tool_use","content":[{"type":"tool_use",)"
                    R"("name":"echo","input":{"text":")" + long_args + R"("}}]})",
                    d, error),
                "tool arguments longer than ToolArgs fail instead of truncating") && ok;

    std::string long_reply;
    for (int i = 0; i < 100; ++i) {
        long_reply += "\xE4\xBD\xA0";  // 3-byte character
    }
    ok = expect(claude::parse_response(200,
                    R"({"stop_reason":"end_turn","content":[{"type":"text","text":")" +
                        long_reply + R"("}]})",
                    d, error) &&
                    d.text.size() <= d.text.capacity() &&
                    valid_utf8(d.text.c_str(), d.text.size()) &&
                    std::strcmp(d.text.c_str() + d.text.size() - 3, "\xE2\x80\xA6") == 0,
                "over-long replies are cut on a UTF-8 boundary and end with an "
                "ellipsis") && ok;
    return ok;
}

// HTTP server on 127.0.0.1 that answers one connection per canned response,
// in order, and records each request.
class FakeServer {
public:
    explicit FakeServer(std::string response)
        : FakeServer(std::vector<std::string>{std::move(response)}) {}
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
    ~FakeServer() {
        ::shutdown(fd_, SHUT_RDWR);
        ::close(fd_);
        thread_.join();
    }
    std::string url() const { return "http://127.0.0.1:" + std::to_string(port_); }
    const std::string& request() const { return requests_.front(); }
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

std::string http_body(const std::string& raw) {
    const std::size_t end = raw.find("\r\n\r\n");
    return end == std::string::npos ? std::string() : raw.substr(end + 4);
}

PollStatus wait_for(claude::ClaudeInferenceEngine& engine, RequestId id,
                    AgentDecision& decision) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    PollStatus status = PollStatus::pending;
    while (status == PollStatus::pending && std::chrono::steady_clock::now() < deadline) {
        status = engine.poll(id, decision);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return status;
}

bool test_engine_over_local_http() {
    FakeServer server(R"({"stop_reason":"end_turn","content":[{"type":"text","text":"hello"}]})");
    claude::ClaudeConfig config = test_config();
    config.base_url = server.url();
    claude::ClaudeInferenceEngine engine(config);

    RequestId id = 0;
    AgentDecision decision;
    bool ok = expect(engine.submit(sample_request(), id), "submit enqueues a request");
    ok = expect(wait_for(engine, id, decision) == PollStatus::ready &&
                    decision.text.equals("hello"),
                "the response from the server becomes the decision") && ok;
    const std::string& raw = server.request();
    ok = expect(raw.rfind("POST /v1/messages HTTP/1.1", 0) == 0 &&
                    raw.find("x-api-key: test-key") != std::string::npos &&
                    raw.find("anthropic-version: 2026-10-21") != std::string::npos &&
                    raw.find("anthropic-beta: server-side-fallback-2026-07-01") !=
                        std::string::npos,
                "request carries the endpoint and required headers") && ok;
    ok = expect(engine.poll(id, decision) == PollStatus::failed,
                "a resolved id is released") && ok;
    return ok;
}

bool test_engine_failures() {
    claude::ClaudeConfig no_key = test_config();
    no_key.api_key.clear();
    claude::ClaudeInferenceEngine keyless(no_key);
    RequestId id = 0;
    AgentDecision decision;
    bool ok = expect(!keyless.submit(sample_request(), id) &&
                         keyless.last_error() == "missing API key",
                     "submit refuses to run without an API key");

    // Port 1 on loopback is closed: the transfer fails without blocking.
    claude::ClaudeConfig closed = test_config();
    closed.base_url = "http://127.0.0.1:1";
    claude::ClaudeInferenceEngine engine(closed);
    ok = expect(engine.submit(sample_request(), id), "submit to a closed port enqueues") &&
         ok;
    ok = expect(wait_for(engine, id, decision) == PollStatus::failed &&
                    engine.last_error().rfind("transport: ", 0) == 0 &&
                    engine.last_error().find("test-key") == std::string::npos,
                "transport failures are reported without leaking the key") && ok;

    // Cancel frees the slot: kMaxInFlight submissions fit again afterwards.
    RequestId ids[claude::ClaudeInferenceEngine::kMaxInFlight] = {};
    bool filled = true;
    for (RequestId& slot_id : ids) {
        filled = engine.submit(sample_request(), slot_id) && filled;
    }
    RequestId extra = 0;
    ok = expect(filled && !engine.submit(sample_request(), extra),
                "capacity is bounded") && ok;
    engine.cancel(ids[0]);
    engine.cancel(ids[0]);
    ok = expect(engine.poll(ids[0], decision) == PollStatus::failed &&
                    engine.submit(sample_request(), extra),
                "cancel is idempotent and frees the slot") && ok;
    return ok;
}


bool test_tools_from_catalog() {
    agent::ToolCatalog catalog;
    catalog.items[0].name.assign("echo");
    catalog.items[0].description.assign("Echo text.");
    catalog.items[0].arg_hint.assign("Text to echo.");
    catalog.items[1].name.assign("unlock_door");
    catalog.items[1].user_only = true;
    catalog.count = 2;
    const std::vector<claude::ToolSpec> tools = claude::tools_from_catalog(catalog);
    return expect(tools.size() == 1 && tools[0].name == "echo" &&
                      tools[0].description == "Echo text." &&
                      tools[0].text_description == "Text to echo.",
                  "tools_from_catalog offers model-callable tools and hides user_only ones");
}

bool test_per_request_tools() {
    agent::InferenceRequest request = sample_request();
    request.tools.items[0].name.assign("lamp");
    request.tools.items[0].description.assign("Switch the lamp.");
    request.tools.items[0].arg_hint.assign("on or off");
    request.tools.count = 1;
    claude::ClaudeConfig config = test_config();
    json::Value v;
    std::string error;
    bool ok = expect(json::parse(claude::build_request_body(config, request), v, error) &&
                         v.get("tools")->array.size() == 1 &&
                         v.get("tools")->array[0].get("name")->str() == "echo",
                     "by default the fixed tool list is declared");
    config.per_request_tools = true;
    ok = expect(json::parse(claude::build_request_body(config, request), v, error) &&
                    v.get("tools")->array.size() == 1 &&
                    v.get("tools")->array[0].get("name")->str() == "lamp",
                "per_request_tools declares the turn's selected tools") && ok;
    request.tools.count = 0;
    ok = expect(json::parse(claude::build_request_body(config, request), v, error) &&
                    v.get("tools") == nullptr && v.get("tool_choice") == nullptr,
                "no selected tools means no tools block") && ok;
    return ok;
}

bool test_json_write() {
    json::Value v;
    std::string error;
    const char* doc = R"({"z":[1,-2.5,true,null,"a\"\n"],"a":{"n":12345678901}})";
    bool ok = expect(json::parse(doc, v, error), "json write: input parses");
    std::string out;
    json::write(out, v);
    ok = expect(out == R"({"a":{"n":12345678901},"z":[1,-2.5,true,null,"a\"\n"]})",
                "json write sorts keys, keeps integers exact and escapes strings") && ok;
    json::Value again;
    ok = expect(json::parse(out, again, error), "written json parses again") && ok;
    return ok;
}

// A tool_use response with a thinking block, as Claude Opus 5.5 returns it.
const char* kToolUseResponse =
    R"({"stop_reason":"tool_use","content":[)"
    R"({"type":"thinking","thinking":"","signature":"sig-abc"},)"
    R"({"type":"tool_use","id":"toolu_01","name":"echo","input":{"text":"lamp on"}}]})";

bool test_tool_loop_request_body() {
    AgentDecision d;
    std::string error;
    claude::RecordedToolTurn turn;
    bool ok = expect(claude::parse_response(200, kToolUseResponse, d, error, &turn) &&
                         d.kind == DecisionKind::call_tool && d.tool_args.equals("lamp on"),
                     "tool_use response parses");
    ok = expect(turn.tool_use_id == "toolu_01" &&
                    turn.content_json.find("\"signature\":\"sig-abc\"") != std::string::npos,
                "the recorded turn keeps the tool_use id and the thinking block") && ok;
    ok = expect(!claude::parse_response(200,
                    R"({"stop_reason":"tool_use","content":[{"type":"tool_use",)"
                    R"("name":"echo","input":{"text":"x"}}]})",
                    d, error) && error == "tool_use block has no id",
                "a tool_use block without an id is rejected") && ok;

    agent::InferenceRequest request = sample_request();
    const std::string first = claude::build_request_body(test_config(), request);
    request.steps.count = 2;
    request.steps.items[0].result.assign("tool: lamp on");
    request.steps.items[1].result.assign("tool failed");
    request.steps.items[1].failed = true;
    claude::RecordedToolTurn second = turn;
    second.tool_use_id = "toolu_02";
    const std::string body =
        claude::build_request_body(test_config(), request, {turn, second});

    json::Value v;
    json::Value original;
    ok = expect(json::parse(body, v, error) && json::parse(kToolUseResponse, original, error),
                "tool loop body is valid JSON") && ok;
    const json::Value* choice = v.get("tool_choice");
    ok = expect(choice != nullptr && choice->get("type")->str() == "auto" &&
                    choice->get("disable_parallel_tool_use")->boolean,
                "tools are offered one call at a time") && ok;
    const auto& messages = v.get("messages")->array;
    ok = expect(messages.size() == 5, "user, then assistant/tool_result per step") && ok;
    if (messages.size() != 5) {
        return false;
    }
    json::Value first_v;
    json::parse(first, first_v, error);
    ok = expect(messages[0].get("content")->str() ==
                    first_v.get("messages")->array[0].get("content")->str(),
                "the first user message is identical on every step") && ok;
    std::string replayed;
    std::string expected;
    json::write(replayed, *messages[1].get("content"));
    json::write(expected, *original.get("content"));
    ok = expect(messages[1].get("role")->str() == "assistant" && replayed == expected,
                "the assistant turn is replayed unchanged, thinking included") && ok;
    const json::Value& result = messages[2].get("content")->array.at(0);
    ok = expect(messages[2].get("role")->str() == "user" &&
                    result.get("type")->str() == "tool_result" &&
                    result.get("tool_use_id")->str() == "toolu_01" &&
                    result.get("content")->str() == "tool: lamp on" &&
                    result.get("is_error") == nullptr,
                "a successful step answers its tool_use id") && ok;
    const json::Value& failed = messages[4].get("content")->array.at(0);
    ok = expect(failed.get("tool_use_id")->str() == "toolu_02" &&
                    failed.get("is_error") != nullptr && failed.get("is_error")->boolean,
                "a failed step is sent with is_error") && ok;
    return ok;
}

bool test_engine_tool_loop() {
    FakeServer server(std::vector<std::string>{
        kToolUseResponse,
        R"({"stop_reason":"end_turn","content":[{"type":"text","text":"done"}]})"});
    claude::ClaudeConfig config = test_config();
    config.base_url = server.url();
    claude::ClaudeInferenceEngine engine(config);

    agent::InferenceRequest request = sample_request();
    RequestId id = 0;
    AgentDecision decision;
    bool ok = expect(engine.submit(request, id) &&
                         wait_for(engine, id, decision) == PollStatus::ready &&
                         decision.kind == DecisionKind::call_tool &&
                         decision.continuation != 0,
                     "a tool call carries a continuation handle");

    request.steps.count = 1;
    request.steps.items[0].name = decision.tool_name;
    request.steps.items[0].args = decision.tool_args;
    request.steps.items[0].result.assign("tool: lamp on");
    request.steps.items[0].continuation = decision.continuation;
    ok = expect(engine.submit(request, id) &&
                    wait_for(engine, id, decision) == PollStatus::ready &&
                    decision.text.equals("done"),
                "the next step replays the recorded turn and gets the reply") && ok;
    ok = expect(server.requests().size() == 2, "two requests reached the server") && ok;
    if (server.requests().size() == 2) {
        const std::string body = http_body(server.requests()[1]);
        ok = expect(body.find("\"signature\":\"sig-abc\"") != std::string::npos &&
                        body.find("\"tool_use_id\":\"toolu_01\"") != std::string::npos,
                    "the second request carries the thinking block and tool_result") && ok;
    }

    request.steps.items[0].continuation = 999;
    ok = expect(!engine.submit(request, id) &&
                    engine.last_error() == "tool step has no recorded assistant turn",
                "a step without a recorded turn is refused, not replayed edited") && ok;
    return ok;
}

}  // namespace

int main() {
    bool ok = test_json();
    ok = test_request_body() && ok;
    ok = test_request_body_with_images() && ok;
    ok = test_route_request_body() && ok;
    ok = test_route_decisions() && ok;
    ok = test_parse_response() && ok;
    ok = test_engine_over_local_http() && ok;
    ok = test_engine_failures() && ok;
    ok = test_json_write() && ok;
    ok = test_tools_from_catalog() && ok;
    ok = test_per_request_tools() && ok;
    ok = test_tool_loop_request_body() && ok;
    ok = test_engine_tool_loop() && ok;
    if (!ok) {
        return 1;
    }
    std::cout << "All Claude adapter tests passed\n";
    return 0;
}
