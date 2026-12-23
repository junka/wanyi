#include "claude_router.hpp"

#include "mini_json.hpp"

#include <cmath>
#include <cstring>

namespace agent::claude {
namespace {

constexpr const char* kRouterSystemPrompt =
    "You route each message a user sends to a personal assistant into one of "
    "their tasks. A task is a thread of work with a title and a summary; one is "
    "active and others may be suspended.\n"
    "Choose exactly one action:\n"
    "- continue: the message follows from the active task (a follow-up, an "
    "answer to the assistant, a reference such as \"that\" or \"it\", or a "
    "short reply). Prefer this when in doubt.\n"
    "- resume: the message clearly returns to the subject of a suspended task. "
    "Set task_id to that task's id.\n"
    "- new_task: the message starts a subject unrelated to every task. Set "
    "title to a short name for it (at most 20 characters) in the user's "
    "language.\n"
    "- clarify: the message plausibly belongs to two or more tasks and a wrong "
    "guess would matter. Set clarification to one short question in the "
    "user's language.\n"
    "Use task_id 0 and empty strings for fields the action does not use.";

// Extra instruction appended for providers whose structured-output support is
// limited: some Anthropic-compatible endpoints ignore output_config.format and
// then answer in prose ("resume task_id 2") unless asked for JSON explicitly.
constexpr const char* kRouteJsonHint =
    "\nRespond with only a JSON object (no prose, no code fences) with exactly "
    "these keys: action (one of \"continue\", \"resume\", \"new_task\", "
    "\"clarify\"), task_id (integer), title (string) and clarification (string).";

// The schema the response must follow (structured output).
constexpr const char* kRouteSchema =
    "{\"type\":\"object\",\"properties\":{"
    "\"action\":{\"type\":\"string\",\"enum\":[\"continue\",\"resume\",\"new_task\",\"clarify\"]},"
    "\"task_id\":{\"type\":\"integer\"},"
    "\"title\":{\"type\":\"string\"},"
    "\"clarification\":{\"type\":\"string\"}},"
    "\"required\":[\"action\",\"task_id\",\"title\",\"clarification\"],"
    "\"additionalProperties\":false}";

// Archive search follows the user's request, as with every router.
void apply_archive_request(const TaskRouteRequest& request, TaskRouteDecision& decision) {
    decision.search_archive = request.event.search_archive;
    decision.archive_query =
        request.event.archive_query.empty() ? request.event.text : request.event.archive_query;
}

void make_new_task(const TaskRouteRequest& request, TaskRouteDecision& decision,
                   const std::string& title) {
    decision.action = TaskRouteAction::new_task;
    decision.task_id = 0;
    if (!title.empty()) {
        decision.new_task_title.assign_prefix(title.data(), title.size());
    }
    if (decision.new_task_title.empty()) {
        decision.new_task_title.assign_prefix(request.event.text.c_str(), request.event.text.size());
    }
}

bool is_suspended(const TaskRouteRequest& request, TaskId id) {
    const TaskSnapshotList& list = request.suspended_tasks;
    for (std::size_t i = 0; i < list.count && i < list.items.size(); ++i) {
        if (list.items[i].id == id) {
            return true;
        }
    }
    return false;
}

void append_task(std::string& out, const TaskSnapshot& task) {
    out += '#';
    out += std::to_string(task.id);
    out += ' ';
    out.append(task.title.c_str(), task.title.size());
    if (!task.summary.empty()) {
        out += " | ";
        out.append(task.summary.c_str(), task.summary.size());
    }
    out += '\n';
}

}  // namespace

bool route_without_model(const TaskRouteRequest& request, TaskRouteDecision& decision) {
    decision = TaskRouteDecision{};
    apply_archive_request(request, decision);
    switch (request.event.task_route_hint) {
        case TaskRouteHint::new_task:
            make_new_task(request, decision, {});
            return true;
        case TaskRouteHint::resume_task:
            decision.action = TaskRouteAction::resume_task;
            decision.task_id = request.event.requested_task_id;
            return true;
        case TaskRouteHint::automatic:
            break;
    }
    if (!request.has_active_task && request.suspended_tasks.count == 0) {
        make_new_task(request, decision, {});
        return true;
    }
    return false;
}

void fallback_route(const TaskRouteRequest& request, TaskRouteDecision& decision) {
    decision = TaskRouteDecision{};
    apply_archive_request(request, decision);
    if (request.has_active_task) {
        decision.action = TaskRouteAction::continue_active;
    } else {
        make_new_task(request, decision, {});
    }
}

const char* route_system_prompt() { return kRouterSystemPrompt; }

const char* route_schema() { return kRouteSchema; }

std::string build_route_user_content(const TaskRouteRequest& request) {
    std::string content;
    if (request.has_active_task) {
        content += "Active task:\n";
        append_task(content, request.active_task);
    } else {
        content += "Active task: none\n";
    }
    const TaskSnapshotList& list = request.suspended_tasks;
    if (list.count > 0) {
        content += "\nSuspended tasks:\n";
        for (std::size_t i = 0; i < list.count && i < list.items.size(); ++i) {
            append_task(content, list.items[i]);
        }
    }
    content += "\nMessage:\n";
    content.append(request.event.text.c_str(), request.event.text.size());
    return content;
}

std::string build_route_request_body(const RouterConfig& config, const TaskRouteRequest& request) {
    std::string body = "{\"model\":";
    json::append_string(body, config.model);
    body += ",\"max_tokens\":" + std::to_string(config.max_tokens);
    body += ",\"output_config\":{\"effort\":";
    json::append_string(body, config.effort);
    body += ",\"format\":{\"type\":\"json_schema\",\"schema\":";
    body += kRouteSchema;
    body += "}},\"system\":";
    json::append_string(body, std::string(kRouterSystemPrompt) + kRouteJsonHint);
    // Tasks and the message are volatile, so they go in the user turn and the
    // system prompt and schema stay a stable prefix.
    body += ",\"messages\":[{\"role\":\"user\",\"content\":";
    json::append_string(body, build_route_user_content(request));
    body += "}]}";
    return body;
}

bool parse_route_response(long http_status, const std::string& body,
                          const TaskRouteRequest& request, TaskRouteDecision& decision,
                          std::string& error) {
    json::Value root;
    std::string parse_error;
    const bool parsed = json::parse(body, root, parse_error);
    if (http_status != 200) {
        error = "HTTP " + std::to_string(http_status);
        const json::Value* err = parsed ? root.get("error") : nullptr;
        if (err != nullptr && err->get("type") != nullptr) {
            error += " " + err->get("type")->str();
        }
        return false;
    }
    if (!parsed) {
        error = "malformed response: " + parse_error;
        return false;
    }
    const json::Value* stop = root.get("stop_reason");
    const std::string stop_reason = stop != nullptr ? stop->str() : std::string();
    if (stop_reason == "refusal" || stop_reason == "max_tokens") {
        error = "router stopped: " + stop_reason;
        return false;
    }
    const json::Value* content = root.get("content");
    if (content == nullptr || content->kind != json::Value::Kind::array) {
        error = "response has no content array";
        return false;
    }
    std::string text;
    for (const json::Value& block : content->array) {
        if (block.get("type") != nullptr && block.get("type")->str() == "text") {
            text += block.get("text") != nullptr ? block.get("text")->str() : std::string();
        }
    }
    return decision_from_route_text(text, request, decision, error);
}

bool decision_from_route_text(const std::string& text, const TaskRouteRequest& request,
                              TaskRouteDecision& decision, std::string& error) {
    json::Value out;
    std::string parse_error;
    bool parsed = !text.empty() && json::parse(text, out, parse_error) &&
                  out.kind == json::Value::Kind::object;
    if (!parsed) {
        // Tolerate a code fence or a sentence around the JSON object.
        const std::size_t begin = text.find('{');
        const std::size_t end = text.rfind('}');
        if (begin != std::string::npos && end != std::string::npos && end > begin) {
            parsed = json::parse(text.substr(begin, end - begin + 1), out, parse_error) &&
                     out.kind == json::Value::Kind::object;
        }
    }
    if (!parsed) {
        error = "router output is not a JSON object";
        return false;
    }
    const std::string action = out.get("action") != nullptr ? out.get("action")->str() : "";
    const json::Value* id_value = out.get("task_id");
    const double raw_id =
        id_value != nullptr && id_value->kind == json::Value::Kind::number ? id_value->number : 0;
    const TaskId task_id =
        raw_id >= 1 && raw_id <= 4294967295.0 && std::floor(raw_id) == raw_id
            ? static_cast<TaskId>(raw_id)
            : 0;
    const std::string title = out.get("title") != nullptr ? out.get("title")->str() : "";
    const std::string question =
        out.get("clarification") != nullptr ? out.get("clarification")->str() : "";

    decision = TaskRouteDecision{};
    apply_archive_request(request, decision);
    if (action == "continue") {
        if (!request.has_active_task) {
            make_new_task(request, decision, title);
            return true;
        }
        decision.action = TaskRouteAction::continue_active;
        return true;
    }
    if (action == "resume") {
        if (request.has_active_task && task_id == request.active_task.id) {
            decision.action = TaskRouteAction::continue_active;
            return true;
        }
        if (!is_suspended(request, task_id)) {
            error = "router resumed an unknown task";
            return false;
        }
        decision.action = TaskRouteAction::resume_task;
        decision.task_id = task_id;
        return true;
    }
    if (action == "new_task") {
        make_new_task(request, decision, title);
        return true;
    }
    if (action == "clarify") {
        if (question.empty()) {
            error = "router asked to clarify without a question";
            return false;
        }
        decision.action = TaskRouteAction::clarify;
        decision.clarification.assign_prefix(question.data(), question.size());
        return true;
    }
    error = "router returned an unknown action";
    return false;
}

}  // namespace agent::claude
