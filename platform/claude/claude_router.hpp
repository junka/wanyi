#pragma once

// Model-backed task routing for the Claude adapters: the transport-free
// request/response mapping behind ITaskRouter implementations (NSURLSession
// on Apple platforms). The core asks the router, for every user message,
// whether it continues the active task, resumes a suspended one, starts a
// new one, or needs a clarifying question.

#include "agent/platform.hpp"

#include <string>

namespace agent::claude {

struct RouterConfig {
    std::string api_key;
    std::string base_url = "https://api.anthropic.com";
    // A small, fast model: routing runs before every turn.
    std::string model = "claude-haiku-5-5";
    std::string effort = "low";
    int max_tokens = 2048;
    std::uint32_t http_timeout_ms = 20000;
};

// Decides without the model when it can: explicit route hints (the user's
// correction) and the first message, when there is no task at all. Returns
// false when the model should decide.
bool route_without_model(const TaskRouteRequest& request, TaskRouteDecision& decision);

// The decision to use when the model call fails, so a network error never
// blocks the conversation: continue the active task, or start one.
void fallback_route(const TaskRouteRequest& request, TaskRouteDecision& decision);

// Shared with the other dialects: the routing instructions, the JSON schema
// of a decision and the user turn listing the tasks and the message.
const char* route_system_prompt();
const char* route_schema();
std::string build_route_user_content(const TaskRouteRequest& request);
// Checks a model's JSON decision ({action, task_id, title, clarification})
// against the request; see parse_route_response.
bool decision_from_route_text(const std::string& text, const TaskRouteRequest& request,
                              TaskRouteDecision& decision, std::string& error);

// Messages API body asking for a JSON routing decision (structured output).
std::string build_route_request_body(const RouterConfig& config, const TaskRouteRequest& request);

// Maps the response to a decision, checked against the request: a resumed
// task must be one of the suspended tasks, a new task gets a title (the
// message itself when the model gave none), a clarification must have text.
// Returns false with a diagnostic on HTTP errors, refusals and malformed or
// inconsistent output; callers then use fallback_route().
bool parse_route_response(long http_status, const std::string& body,
                          const TaskRouteRequest& request, TaskRouteDecision& decision,
                          std::string& error);

}  // namespace agent::claude
