#include "openai_chat.hpp"

#include "mini_json.hpp"

#include <cstdio>

namespace agent::openai {
namespace {

namespace json = claude::json;

constexpr const char* kRouteFormatHint =
    "\nRespond with only a JSON object with exactly these keys: action (one of "
    "\"continue\", \"resume\", \"new_task\", \"clarify\"), task_id (integer), "
    "title (string) and clarification (string).";

// The error envelope most compatible servers use: {"error":{"message",...}}.
std::string http_error(long http_status, const json::Value* root) {
    std::string error = "HTTP " + std::to_string(http_status);
    const json::Value* err = root != nullptr ? root->get("error") : nullptr;
    if (err == nullptr) {
        return error;
    }
    if (err->kind == json::Value::Kind::string) {
        return error + ": " + err->str();
    }
    const json::Value* type = err->get("type");
    const json::Value* code = err->get("code");
    const json::Value* message = err->get("message");
    if (type != nullptr && !type->str().empty()) {
        error += " " + type->str();
    } else if (code != nullptr && !code->str().empty()) {
        error += " " + code->str();
    }
    if (message != nullptr && !message->str().empty()) {
        error += ": " + message->str();
    }
    return error;
}

// choices[0], or nullptr with error set.
const json::Value* first_choice(long http_status, const std::string& body, json::Value& root,
                                std::string& error) {
    std::string parse_error;
    const bool parsed = json::parse(body, root, parse_error);
    if (http_status != 200) {
        error = http_error(http_status, parsed ? &root : nullptr);
        return nullptr;
    }
    if (!parsed) {
        error = "malformed response: " + parse_error;
        return nullptr;
    }
    const json::Value* choices = root.get("choices");
    if (choices == nullptr || choices->kind != json::Value::Kind::array ||
        choices->array.empty()) {
        error = root.get("error") != nullptr ? http_error(http_status, &root)
                                             : "response has no choices";
        return nullptr;
    }
    return &choices->array.front();
}

// Message content is a string, or an array of {type:"text", text} parts.
std::string content_text(const json::Value* content) {
    if (content == nullptr) {
        return {};
    }
    if (content->kind == json::Value::Kind::string) {
        return content->str();
    }
    std::string text;
    if (content->kind == json::Value::Kind::array) {
        for (const json::Value& part : content->array) {
            const json::Value* t = part.get("text");
            if (t != nullptr) {
                text += t->str();
            }
        }
    }
    return text;
}

void append_tools(std::string& body, const std::vector<claude::ToolSpec>& tools) {
    body += ",\"tools\":[";
    for (std::size_t i = 0; i < tools.size(); ++i) {
        const claude::ToolSpec& tool = tools[i];
        if (i != 0) {
            body += ',';
        }
        body += "{\"type\":\"function\",\"function\":{\"name\":";
        json::append_string(body, tool.name);
        body += ",\"description\":";
        json::append_string(body, tool.description);
        body += ",\"parameters\":{\"type\":\"object\",\"properties\":{\"text\":"
                "{\"type\":\"string\",\"description\":";
        json::append_string(body, tool.text_description);
        body += "}},\"required\":[\"text\"]}}}";
    }
    body += ']';
}

void append_tool_steps(std::string& body, const ToolSteps& steps) {
    for (std::size_t i = 0; i < steps.count && i < steps.items.size(); ++i) {
        const ToolStep& step = steps.items[i];
        const std::string call_id = "call_" + std::to_string(i + 1);
        std::string arguments = "{\"text\":";
        json::append_string(arguments, step.args.c_str(), step.args.size());
        arguments += '}';
        body += ",{\"role\":\"assistant\",\"content\":\"\",\"tool_calls\":[{\"id\":";
        json::append_string(body, call_id);
        body += ",\"type\":\"function\",\"function\":{\"name\":";
        json::append_string(body, step.name.c_str(), step.name.size());
        body += ",\"arguments\":";
        json::append_string(body, arguments);
        body += "}}]},{\"role\":\"tool\",\"tool_call_id\":";
        json::append_string(body, call_id);
        body += ",\"content\":";
        std::string result = step.failed ? "error: " : "";
        result.append(step.result.c_str(), step.result.size());
        json::append_string(body, result);
        body += '}';
    }
}

std::string strip_code_fence(const std::string& text) {
    std::size_t begin = text.find('{');
    std::size_t end = text.rfind('}');
    if (begin == std::string::npos || end == std::string::npos || end < begin) {
        return text;
    }
    return text.substr(begin, end - begin + 1);
}

}  // namespace

std::string chat_completions_url(const std::string& base_url) {
    std::string url = base_url;
    while (!url.empty() && url.back() == '/') {
        url.pop_back();
    }
    return url + "/chat/completions";
}

std::string build_chat_body(const ChatConfig& config, const InferenceRequest& request,
                            const std::vector<claude::ImageInput>& images) {
    std::string body = "{\"model\":";
    json::append_string(body, config.model);
    if (config.max_tokens > 0) {
        body += ",\"max_tokens\":" + std::to_string(config.max_tokens);
    }
    if (config.temperature >= 0) {
        char t[32];
        std::snprintf(t, sizeof(t), ",\"temperature\":%.2f", config.temperature);
        body += t;
    }
    if (!config.stop.empty()) {
        body += ",\"stop\":[";
        for (std::size_t i = 0; i < config.stop.size(); ++i) {
            if (i != 0) {
                body += ',';
            }
            json::append_string(body, config.stop[i]);
        }
        body += ']';
    }
    if (config.response_format) {
        const std::string format = config.response_format(request);
        if (!format.empty()) {
            body += ",\"response_format\":" + format;
        }
    }
    const std::vector<claude::ToolSpec> tools =
        config.per_request_tools ? claude::tools_from_catalog(request.tools) : config.tools;
    if (!tools.empty()) {
        append_tools(body, tools);
    }
    body += ",\"messages\":[{\"role\":\"system\",\"content\":";
    json::append_string(body, config.system_prompt.empty() ? claude::agent_system_prompt(config.boundaries)
                                                           : config.system_prompt);
    body += "},{\"role\":\"user\",\"content\":";
    std::string before;
    std::string after;
    if (config.user_parts && config.user_parts(request, before, after)) {
        if (images.empty() || !config.vision) {
            json::append_string(body, after.empty() ? before : before + "\n" + after);
        } else {
            body += '[';
            bool first = true;
            const auto text_part = [&](const std::string& text) {
                if (text.empty()) return;
                body += first ? "" : ",";
                body += "{\"type\":\"text\",\"text\":";
                json::append_string(body, text);
                body += '}';
                first = false;
            };
            text_part(before);
            for (const claude::ImageInput& image : images) {
                body += first ? "" : ",";
                body += "{\"type\":\"image_url\",\"image_url\":{\"url\":";
                json::append_string(body, "data:" + image.media_type + ";base64," + image.base64);
                body += "}}";
                first = false;
            }
            text_part(after);
            body += ']';
        }
        body += '}';
        append_tool_steps(body, request.steps);
        body += "]}";
        return body;
    }
    const std::string content =
        config.event_only ? std::string(request.event.text.c_str(), request.event.text.size())
                          : claude::build_user_content(request);
    if (images.empty() || !config.vision) {
        json::append_string(body, content);
    } else {
        body += "[{\"type\":\"text\",\"text\":";
        json::append_string(body, content);
        body += '}';
        for (const claude::ImageInput& image : images) {
            body += ",{\"type\":\"image_url\",\"image_url\":{\"url\":";
            json::append_string(body, "data:" + image.media_type + ";base64," + image.base64);
            body += "}}";
        }
        body += ']';
    }
    body += '}';
    append_tool_steps(body, request.steps);
    body += "]}";
    return body;
}


bool parse_chat_response(long http_status, const std::string& body, AgentDecision& decision,
                         std::string& error) {
    json::Value root;
    const json::Value* choice = first_choice(http_status, body, root, error);
    if (choice == nullptr) {
        return false;
    }
    const json::Value* finish = choice->get("finish_reason");
    const std::string finish_reason = finish != nullptr ? finish->str() : std::string();
    if (finish_reason == "content_filter" || finish_reason == "sensitive") {
        error = "refusal (" + finish_reason + ")";
        return false;
    }
    const json::Value* message = choice->get("message");
    if (message == nullptr) {
        error = "choice has no message";
        return false;
    }
    const json::Value* calls = message->get("tool_calls");
    if (calls != nullptr && calls->kind == json::Value::Kind::array && !calls->array.empty()) {
        const json::Value* function = calls->array.front().get("function");
        const json::Value* name = function != nullptr ? function->get("name") : nullptr;
        const json::Value* arguments = function != nullptr ? function->get("arguments") : nullptr;
        decision = AgentDecision{};
        decision.kind = DecisionKind::call_tool;
        if (name == nullptr || name->str().empty() ||
            !decision.tool_name.assign(name->str().c_str())) {
            error = "tool name missing or too long";
            return false;
        }
        std::string args;
        if (arguments != nullptr) {
            // Usually a JSON string holding an object; some servers send the
            // object itself.
            json::Value parsed;
            std::string parse_error;
            const json::Value* object = nullptr;
            if (arguments->kind == json::Value::Kind::object) {
                object = arguments;
            } else if (json::parse(arguments->str(), parsed, parse_error) &&
                       parsed.kind == json::Value::Kind::object) {
                object = &parsed;
            }
            if (object != nullptr) {
                const json::Value* text = object->get("text");
                args = text != nullptr ? text->str() : std::string();
            } else {
                args = arguments->str();
            }
        }
        if (!decision.tool_args.assign(args.c_str(), args.size())) {
            error = "tool arguments exceed ToolArgs capacity";
            return false;
        }
        return true;
    }
    const std::string text = content_text(message->get("content"));
    if (text.empty()) {
        error = "empty reply (finish_reason " + finish_reason + ")";
        return false;
    }
    return claude::assign_reply(text, decision, error);
}

std::string build_route_chat_body(const RouterChatConfig& config,
                                  const TaskRouteRequest& request) {
    std::string body = "{\"model\":";
    json::append_string(body, config.model);
    body += ",\"response_format\":{\"type\":\"json_object\"}";
    body += ",\"messages\":[{\"role\":\"system\",\"content\":";
    json::append_string(body, std::string(claude::route_system_prompt()) + kRouteFormatHint);
    body += "},{\"role\":\"user\",\"content\":";
    json::append_string(body, claude::build_route_user_content(request));
    body += "}]}";
    return body;
}

bool parse_route_chat_response(long http_status, const std::string& body,
                               const TaskRouteRequest& request, TaskRouteDecision& decision,
                               std::string& error) {
    json::Value root;
    const json::Value* choice = first_choice(http_status, body, root, error);
    if (choice == nullptr) {
        return false;
    }
    const json::Value* finish = choice->get("finish_reason");
    if (finish != nullptr && finish->str() == "length") {
        error = "router stopped: length";
        return false;
    }
    const json::Value* message = choice->get("message");
    const std::string text = content_text(message != nullptr ? message->get("content") : nullptr);
    return claude::decision_from_route_text(strip_code_fence(text), request, decision, error);
}

}  // namespace agent::openai
