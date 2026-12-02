#pragma once

// OpenAI-compatible Chat Completions mapping (POST {base_url}/chat/completions),
// the dialect most other model providers speak: OpenAI, DeepSeek, Qwen
// (DashScope compatible mode), Kimi (Moonshot), Zhipu GLM, and local servers
// such as Ollama or vLLM. Transport-free, like claude_messages: the Apple
// adapters send the bodies over NSURLSession.
//
// The instructions and per-turn context are the same as the Claude
// adapter's (claude::agent_system_prompt, claude::build_user_content), so
// switching providers does not change what the model is told.

#include "claude_messages.hpp"
#include "claude_router.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace agent::openai {

struct ChatConfig {
    // Sent as "Authorization: Bearer"; may be empty for local servers.
    std::string api_key;
    // Up to and including the version path, e.g. https://api.openai.com/v1.
    std::string base_url = "https://api.openai.com/v1";
    std::string model;
    std::uint32_t http_timeout_ms = 120000;
    // The model accepts image_url parts. Images are refused otherwise.
    bool vision = false;
    std::vector<claude::ToolSpec> tools;
    // Declare InferenceRequest::tools instead of the fixed list above.
    bool per_request_tools = false;
    // Sent when set: an output cap (0 omits it) and the sampling
    // temperature (negative omits it; 0 is greedy, matching on-device builds).
    //
    // max_tokens means different things per model family, so the cap belongs
    // to the engine, not to a shared default:
    //   - a reasoning model (cloud: DeepSeek-V4, o-series, ...) spends
    //     max_tokens on its reasoning first. A cap sized for the answer cuts
    //     the reasoning off and the reply arrives empty
    //     ("empty reply (finish_reason length)"). Leave it 0 (omitted) or
    //     large for these.
    //   - a small on-device model that answers directly (InternVL3.5-1B on
    //     the SoC) finishes in a handful of tokens (measured 2-12, and the
    //     same at caps from 32 to 512). There the cap only stops a runaway,
    //     so a small value is safe and bounds a bad prompt's cost.
    std::uint32_t max_tokens = 0;
    double temperature = -1;
    // Sent as "stop". A small on-device model can fall into exact repetition
    // when the prompt invites it (a repeated question, a long OCR line); a
    // sentence terminator plus a newline ends the turn before the loop
    // starts. Measured on InternVL3.5-1B: without it, "这是汽车？" x12 loops
    // for 14 passes; with it the answer is 3 tokens. Do not combine with a
    // repeat penalty: it changed a loop from period 6 to period 12.
    std::vector<std::string> stop;
    // Replaces the shared agent system prompt when set.
    std::string system_prompt;
    // Appended to the shared agent system prompt (not to system_prompt): the
    // capability boundary, as in claude::ClaudeConfig::boundaries.
    std::string boundaries;
    // Send only the event text, without memory or task context. Small
    // on-device models copy earlier answers from "Recent turns" instead of
    // looking at the image, so the SoC VLM tier runs without them.
    bool event_only = false;
    // Builds the user turn as [before][images...][after] instead: fixed text
    // first and the varying question last, so a server with a prefix cache
    // (llama.cpp, an on-device runtime) reuses the template and the image
    // across questions. Returning false falls back to the default content.
    std::function<bool(const InferenceRequest&, std::string& before, std::string& after)> user_parts;
    // A JSON value sent as "response_format" for this request (e.g. a
    // json_schema the server enforces with constrained decoding); empty omits it.
    std::function<std::string(const InferenceRequest&)> response_format;
};

struct RouterChatConfig {
    std::string api_key;
    std::string base_url = "https://api.openai.com/v1";
    std::string model;
    std::uint32_t http_timeout_ms = 20000;
};

// {base_url}/chat/completions, without a doubled slash.
std::string chat_completions_url(const std::string& base_url);

// Tool steps of the turn are rebuilt from the steps themselves (no recorded
// state is needed): an assistant message with one tool call per step, whose
// id is derived from the step index, followed by the tool result.
std::string build_chat_body(const ChatConfig& config, const InferenceRequest& request,
                            const std::vector<claude::ImageInput>& images = {});
// The first tool call becomes call_tool (its "text" argument, or the raw
// arguments string when they are not a JSON object); otherwise the message
// content becomes a reply, cut like the Claude adapter's. Returns false with
// a diagnostic (no secrets) on HTTP errors, content filtering, truncation
// without text and malformed output.
bool parse_chat_response(long http_status, const std::string& body, AgentDecision& decision,
                         std::string& error);

// Task routing in JSON mode (response_format json_object), which the
// compatible providers support more widely than json_schema.
std::string build_route_chat_body(const RouterChatConfig& config,
                                  const TaskRouteRequest& request);
bool parse_route_chat_response(long http_status, const std::string& body,
                               const TaskRouteRequest& request, TaskRouteDecision& decision,
                               std::string& error);

}  // namespace agent::openai
