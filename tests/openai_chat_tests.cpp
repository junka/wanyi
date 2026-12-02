// Offline tests for the OpenAI-compatible Chat Completions mapping: request
// bodies (context, images, tool steps), response mapping and JSON-mode task
// routing. No network.

#include "mini_json.hpp"
#include "openai_chat.hpp"

#include <iostream>
#include <string>

namespace {

namespace json = agent::claude::json;
namespace openai = agent::openai;

bool expect(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

agent::InferenceRequest sample_request() {
    agent::InferenceRequest request;
    request.task.title.assign("groceries");
    request.memory.protected_facts.assign("user: allergic to peanuts\n");
    request.event.text.assign("what should I avoid?");
    return request;
}

openai::ChatConfig sample_config() {
    openai::ChatConfig config;
    config.api_key = "k";
    config.model = "deepseek-chat";
    config.tools.push_back({"echo", "Echo text.", "Text to echo."});
    return config;
}

std::string chat_reply(const std::string& message, const char* finish = "stop") {
    return std::string(R"({"id":"x","choices":[{"index":0,"finish_reason":")") + finish +
           R"(","message":)" + message + "}]}";
}

bool test_url() {
    return expect(openai::chat_completions_url("https://api.deepseek.com/v1/") ==
                          "https://api.deepseek.com/v1/chat/completions" &&
                      openai::chat_completions_url("http://10.0.0.2:11434/v1") ==
                          "http://10.0.0.2:11434/v1/chat/completions",
                  "the endpoint is appended without a doubled slash");
}

bool test_body() {
    const std::string body = openai::build_chat_body(sample_config(), sample_request());
    json::Value v;
    std::string error;
    bool ok = expect(json::parse(body, v, error), "chat body is valid JSON");
    const auto& messages = v.get("messages")->array;
    ok = expect(v.get("model")->str() == "deepseek-chat" && messages.size() == 2 &&
                    messages[0].get("role")->str() == "system" &&
                    messages[0].get("content")->str() == agent::claude::agent_system_prompt(),
                "the system prompt is the shared agent prompt") && ok;
    const std::string& content = messages[1].get("content")->str();
    ok = expect(content.find("Protected facts:\nuser: allergic to peanuts") != std::string::npos &&
                    content.find("User: what should I avoid?") != std::string::npos,
                "the user message carries the task context") && ok;
    const json::Value& tool = v.get("tools")->array.at(0);
    ok = expect(tool.get("type")->str() == "function" &&
                    tool.get("function")->get("name")->str() == "echo" &&
                    tool.get("function")->get("parameters")->get("required")->array.at(0).str() ==
                        "text",
                "tools are declared as functions with one text argument") && ok;
    return ok;
}

bool test_custom_prompt() {
    openai::ChatConfig config = sample_config();
    config.system_prompt = "Look at the image.";
    config.event_only = true;
    config.max_tokens = 64;
    config.temperature = 0;
    json::Value v;
    std::string error;
    bool ok = expect(json::parse(openai::build_chat_body(config, sample_request()), v, error),
                     "custom-prompt body is valid JSON");
    const auto& messages = v.get("messages")->array;
    ok = expect(messages[0].get("content")->str() == "Look at the image." &&
                    messages[1].get("content")->str() == "what should I avoid?",
                "a custom system prompt and only the event text are sent") && ok;
    ok = expect(v.get("max_tokens") != nullptr && v.get("temperature") != nullptr,
                "the output cap and temperature are sent when set") && ok;
    return ok;
}

bool test_stop_and_cap() {
    // The cap is per model family (ChatConfig::max_tokens): omitted at 0,
    // sent when set. Stop sequences are sent only when configured.
    openai::ChatConfig config = sample_config();
    json::Value v;
    std::string error;
    bool ok = expect(json::parse(openai::build_chat_body(config, sample_request()), v, error),
                     "default body is valid JSON");
    ok = expect(v.get("max_tokens") == nullptr && v.get("stop") == nullptr,
                "no cap and no stop are sent by default") && ok;

    config.max_tokens = 64;
    config.stop = {"。", "\n"};
    ok = expect(json::parse(openai::build_chat_body(config, sample_request()), v, error),
                "stop body is valid JSON") && ok;
    const json::Value* stop = v.get("stop");
    ok = expect(v.get("max_tokens") != nullptr && stop != nullptr &&
                    stop->kind == json::Value::Kind::array && stop->array.size() == 2 &&
                    stop->array.at(0).str() == "。" && stop->array.at(1).str() == "\n",
                "the cap and both stop sequences are sent when set") && ok;
    return ok;
}

bool test_user_parts_order() {
    openai::ChatConfig config = sample_config();
    config.vision = true;
    config.user_parts = [](const agent::InferenceRequest& request, std::string& before,
                           std::string& after) {
        before = "[task]";
        after = std::string("Q: ") + request.event.text.c_str();
        return true;
    };
    const std::vector<agent::claude::ImageInput> images = {{"image/jpeg", "AAAA"}, {"image/jpeg", "BBBB"}};
    json::Value v;
    std::string error;
    bool ok = expect(json::parse(openai::build_chat_body(config, sample_request(), images), v, error),
                     "user-parts body is valid JSON");
    const auto& parts = v.get("messages")->array[1].get("content")->array;
    ok = expect(parts.size() == 4 && parts[0].get("text")->str() == "[task]" &&
                    parts[1].get("type")->str() == "image_url" &&
                    parts[2].get("image_url")->get("url")->str() == "data:image/jpeg;base64,BBBB" &&
                    parts[3].get("text")->str() == "Q: what should I avoid?",
                "the template, then the images oldest first, then the question") && ok;
    return ok;
}

bool test_images() {
    std::vector<agent::claude::ImageInput> images{{"image/png", "iVBO"}};
    openai::ChatConfig config = sample_config();
    json::Value v;
    std::string error;
    json::parse(openai::build_chat_body(config, sample_request(), images), v, error);
    bool ok = expect(v.get("messages")->array[1].get("content")->kind == json::Value::Kind::string,
                     "images are left out for a model without vision");
    config.vision = true;
    json::parse(openai::build_chat_body(config, sample_request(), images), v, error);
    const json::Value* parts = v.get("messages")->array[1].get("content");
    ok = expect(parts->kind == json::Value::Kind::array && parts->array.size() == 2 &&
                    parts->array[1].get("image_url")->get("url")->str() ==
                        "data:image/png;base64,iVBO",
                "a vision model gets the image as a data URL") && ok;
    return ok;
}

bool test_tool_steps() {
    agent::InferenceRequest request = sample_request();
    request.steps.count = 2;
    request.steps.items[0].name.assign("echo");
    request.steps.items[0].args.assign("hi \"there\"");
    request.steps.items[0].result.assign("tool: hi");
    request.steps.items[1].name.assign("echo");
    request.steps.items[1].result.assign("tool timed out");
    request.steps.items[1].failed = true;
    json::Value v;
    std::string error;
    bool ok = expect(json::parse(openai::build_chat_body(sample_config(), request), v, error),
                     "tool loop body is valid JSON");
    const auto& m = v.get("messages")->array;
    ok = expect(m.size() == 6, "each step adds an assistant call and a tool result") && ok;
    const json::Value& call = m[2].get("tool_calls")->array.at(0);
    json::Value args;
    json::parse(call.get("function")->get("arguments")->str(), args, error);
    ok = expect(call.get("id")->str() == "call_1" &&
                    m[3].get("tool_call_id")->str() == "call_1" &&
                    args.get("text")->str() == "hi \"there\"" &&
                    m[3].get("content")->str() == "tool: hi",
                "the call and its result share an id; arguments are a JSON string") && ok;
    ok = expect(m[5].get("content")->str() == "error: tool timed out",
                "a failed step is marked as an error") && ok;
    return ok;
}

bool test_parse() {
    agent::AgentDecision d;
    std::string error;
    bool ok = expect(openai::parse_chat_response(
                         200, chat_reply(R"({"role":"assistant","content":"避开花生"})"), d,
                         error) &&
                         d.kind == agent::DecisionKind::reply &&
                         std::string(d.text.c_str()) == "避开花生",
                     "content becomes a reply");
    ok = expect(openai::parse_chat_response(
                    200,
                    chat_reply(R"({"role":"assistant","content":null,"tool_calls":[{"id":"c9","type":"function","function":{"name":"echo","arguments":"{\"text\":\"hey\"}"}}]})",
                               "tool_calls"),
                    d, error) &&
                    d.kind == agent::DecisionKind::call_tool &&
                    std::string(d.tool_name.c_str()) == "echo" &&
                    std::string(d.tool_args.c_str()) == "hey",
                "a tool call becomes call_tool with its text argument") && ok;
    const std::string long_text(400, 'a');
    ok = expect(openai::parse_chat_response(
                    200, chat_reply("{\"role\":\"assistant\",\"content\":\"" + long_text + "\"}"),
                    d, error) &&
                    d.text.size() <= d.text.capacity() &&
                    std::string(d.text.c_str()).find("\xE2\x80\xA6") != std::string::npos,
                "a long reply is cut with an ellipsis") && ok;
    ok = expect(!openai::parse_chat_response(
                    401, R"({"error":{"message":"Incorrect API key","type":"invalid_request_error"}})",
                    d, error) &&
                    error == "HTTP 401 invalid_request_error: Incorrect API key",
                "HTTP errors carry the provider's message") && ok;
    ok = expect(!openai::parse_chat_response(
                    200, chat_reply(R"({"role":"assistant","content":""})", "content_filter"), d,
                    error) &&
                    error.find("refusal") == 0,
                "content filtering fails the turn") && ok;
    ok = expect(!openai::parse_chat_response(200, R"({"choices":[]})", d, error),
                "no choices fails") && ok;
    return ok;
}

bool test_route() {
    agent::TaskRouteRequest request;
    request.has_active_task = true;
    request.active_task.id = 7;
    request.active_task.title.assign("groceries");
    request.suspended_tasks.count = 1;
    request.suspended_tasks.items[0].id = 3;
    request.suspended_tasks.items[0].title.assign("trip");
    request.event.text.assign("back to the trip");

    openai::RouterChatConfig config;
    config.model = "qwen-plus";
    json::Value v;
    std::string error;
    bool ok = expect(json::parse(openai::build_route_chat_body(config, request), v, error) &&
                         v.get("response_format")->get("type")->str() == "json_object" &&
                         v.get("messages")->array[0].get("content")->str().find("JSON object") !=
                             std::string::npos &&
                         v.get("messages")->array[1].get("content")->str().find("#3 trip") !=
                             std::string::npos,
                     "the route body asks for a JSON object and lists the tasks");
    agent::TaskRouteDecision d;
    std::string reply = chat_reply(
        R"({"role":"assistant","content":"```json\n{\"action\":\"resume\",\"task_id\":3,\"title\":\"\",\"clarification\":\"\"}\n```"})");
    ok = expect(openai::parse_route_chat_response(200, reply, request, d, error) &&
                    d.action == agent::TaskRouteAction::resume_task && d.task_id == 3,
                "a fenced JSON decision is accepted and checked") && ok;
    reply = chat_reply(
        R"({"role":"assistant","content":"{\"action\":\"resume\",\"task_id\":42,\"title\":\"\",\"clarification\":\"\"}"})");
    ok = expect(!openai::parse_route_chat_response(200, reply, request, d, error),
                "resuming an unknown task is rejected") && ok;
    return ok;
}

}  // namespace

int main() {
    bool ok = test_url();
    ok = test_body() && ok;
    ok = test_custom_prompt() && ok;
    ok = test_stop_and_cap() && ok;
    ok = test_user_parts_order() && ok;
    ok = test_images() && ok;
    ok = test_tool_steps() && ok;
    ok = test_parse() && ok;
    ok = test_route() && ok;
    if (!ok) {
        return 1;
    }
    std::cout << "All OpenAI-compatible adapter tests passed\n";
    return 0;
}
