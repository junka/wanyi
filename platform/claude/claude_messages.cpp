#include "claude_messages.hpp"

#include "mini_json.hpp"

#include <cstring>

namespace agent::claude {
namespace {

// Text holds kTextCapacity - 1 bytes; the prompt asks for well under that.
constexpr const char* kAgentSystemPrompt =
    "You are the assistant of an on-device agent. The device shows your reply "
    "verbatim on a small screen with a hard limit of 180 bytes of UTF-8, so "
    "answer in one or two short plain-text sentences (at most about 50 Chinese "
    "characters or 150 English characters), with no Markdown. Reply in the "
    "user's language. Facts listed under 'Protected facts' and 'Recent turns' "
    "come from earlier in this task; 'About the user' holds durable facts "
    "recalled across tasks; use them to answer. When the user asks for "
    "something one of the tools does, call that tool instead of replying.";

constexpr const char* kEllipsis = "\xE2\x80\xA6";  // U+2026, 3 bytes

void append_section(std::string& out, const char* title, const char* data,
                    std::size_t size) {
    if (size == 0) {
        return;
    }
    out += title;
    out += ":\n";
    out.append(data, size);
    if (out.back() != '\n') {
        out += '\n';
    }
    out += '\n';
}

// Largest prefix of text no longer than limit that ends on a UTF-8 boundary.
std::size_t utf8_prefix(const std::string& text, std::size_t limit) {
    if (text.size() <= limit) {
        return text.size();
    }
    std::size_t cut = limit;
    while (cut > 0 &&
           (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) {
        --cut;
    }
    return cut;
}

}  // namespace

const char* agent_system_prompt() { return kAgentSystemPrompt; }

std::string agent_system_prompt(const std::string& boundaries) {
    std::string prompt = kAgentSystemPrompt;
    if (!boundaries.empty()) {
        prompt += "\n\n";
        prompt += boundaries;
    }
    return prompt;
}

std::string build_user_content(const InferenceRequest& request) {
    std::string content;
    const TaskSnapshot& task = request.task;
    append_section(content, "Task", task.title.c_str(), task.title.size());
    const MemoryContext& memory = request.memory;
    append_section(content, "Task summary", memory.summary.c_str(),
                   memory.summary.size());
    append_section(content, "Protected facts", memory.protected_facts.c_str(),
                   memory.protected_facts.size());
    append_section(content, "About the user", memory.user_facts.c_str(),
                   memory.user_facts.size());
    append_section(content, "Recent turns", memory.recent.c_str(),
                   memory.recent.size());
    append_section(content, "Retrieved archive", memory.archive.c_str(),
                   memory.archive.size());
    append_section(content, "Device context", request.device_context.c_str(),
                   request.device_context.size());
    content += "User: ";
    content.append(request.event.text.c_str(), request.event.text.size());
    return content;
}

bool assign_reply(const std::string& reply, AgentDecision& decision, std::string& error) {
    std::string text = reply;
    decision = AgentDecision{};
    decision.kind = DecisionKind::reply;
    const std::size_t limit = decision.text.capacity();
    if (text.size() > limit) {
        const std::size_t keep = utf8_prefix(text, limit - std::strlen(kEllipsis));
        text.resize(keep);
        text += kEllipsis;
    }
    if (!decision.text.assign(text.c_str(), text.size())) {
        error = "reply does not fit Text";
        return false;
    }
    return true;
}

std::vector<ToolSpec> tools_from_catalog(const ToolCatalog& catalog) {
    std::vector<ToolSpec> tools;
    for (std::size_t i = 0; i < catalog.count && i < catalog.items.size(); ++i) {
        const ToolDescriptor& tool = catalog.items[i];
        if (tool.user_only) {
            continue;
        }
        tools.push_back({tool.name.c_str(), tool.description.c_str(), tool.arg_hint.c_str()});
    }
    return tools;
}

std::string build_request_body(const ClaudeConfig& config,
                               const InferenceRequest& request,
                               const std::vector<RecordedToolTurn>& turns,
                               const std::vector<ImageInput>& images) {
    std::string body = "{\"model\":";
    json::append_string(body, config.model);
    body += ",\"max_tokens\":" + std::to_string(config.max_tokens);
    if (config.stream) {
        body += ",\"stream\":true";
    }
    body += ",\"output_config\":{\"effort\":";
    json::append_string(body, config.effort);
    body += "}";
    if (config.refusal_fallback) {
        body += ",\"fallbacks\":\"default\"";
    }
    body += ",\"system\":";
    json::append_string(body, config.system_prompt.empty()
                                   ? agent_system_prompt(config.boundaries)
                                   : config.system_prompt);

    const std::vector<ToolSpec> tools =
        config.per_request_tools ? tools_from_catalog(request.tools) : config.tools;
    if (!tools.empty()) {
        body += ",\"tools\":[";
        for (std::size_t i = 0; i < tools.size(); ++i) {
            const ToolSpec& tool = tools[i];
            if (i != 0) {
                body += ',';
            }
            body += "{\"name\":";
            json::append_string(body, tool.name);
            body += ",\"description\":";
            json::append_string(body, tool.description);
            body += ",\"strict\":true,\"input_schema\":{\"type\":\"object\","
                    "\"properties\":{\"text\":{\"type\":\"string\",\"description\":";
            json::append_string(body, tool.text_description);
            body += "}},\"required\":[\"text\"],\"additionalProperties\":false}}";
        }
        body += ']';
        // The core runs one tool per step, so ask for at most one call.
        body += ",\"tool_choice\":{\"type\":\"auto\",\"disable_parallel_tool_use\":true}";
    }

    // Volatile per-turn context goes in the user message so the system prompt
    // and tools stay a stable prefix.
    const std::string content = build_user_content(request);

    // The first user message is rebuilt identically on every step of a turn,
    // so the history only ever grows by appending.
    body += ",\"messages\":[{\"role\":\"user\",\"content\":";
    if (images.empty()) {
        json::append_string(body, content);
    } else {
        body += '[';
        for (const ImageInput& image : images) {
            body += "{\"type\":\"image\",\"source\":{\"type\":\"base64\",\"media_type\":";
            json::append_string(body, image.media_type);
            body += ",\"data\":";
            json::append_string(body, image.base64);
            body += "}},";
        }
        body += "{\"type\":\"text\",\"text\":";
        json::append_string(body, content);
        body += "}]";
    }
    body += '}';
    const ToolSteps& steps = request.steps;
    for (std::size_t i = 0; i < steps.count && i < turns.size(); ++i) {
        const ToolStep& step = steps.items[i];
        body += ",{\"role\":\"assistant\",\"content\":";
        body += turns[i].content_json;
        body += "},{\"role\":\"user\",\"content\":[{\"type\":\"tool_result\","
                "\"tool_use_id\":";
        json::append_string(body, turns[i].tool_use_id);
        body += ",\"content\":";
        json::append_string(body, step.result.c_str(), step.result.size());
        if (step.failed) {
            body += ",\"is_error\":true";
        }
        body += "}]}";
    }
    body += "]}";
    return body;
}

bool parse_response(long http_status,
                    const std::string& body,
                    AgentDecision& decision,
                    std::string& error,
                    RecordedToolTurn* turn,
                    std::string* reasoning) {
    json::Value root;
    std::string parse_error;
    const bool parsed = json::parse(body, root, parse_error);
    if (http_status != 200) {
        error = "HTTP " + std::to_string(http_status);
        const json::Value* err = parsed ? root.get("error") : nullptr;
        if (err != nullptr) {
            const json::Value* type = err->get("type");
            const json::Value* message = err->get("message");
            if (type != nullptr) {
                error += " " + type->str();
            }
            if (message != nullptr) {
                error += ": " + message->str();
            }
        }
        return false;
    }
    if (!parsed) {
        error = "malformed response: " + parse_error;
        return false;
    }

    const json::Value* stop = root.get("stop_reason");
    const std::string stop_reason = stop != nullptr ? stop->str() : std::string();
    if (stop_reason == "refusal") {
        error = "refusal";
        const json::Value* details = root.get("stop_details");
        const json::Value* category =
            details != nullptr ? details->get("category") : nullptr;
        if (category != nullptr && !category->str().empty()) {
            error += " (" + category->str() + ")";
        }
        return false;
    }

    const json::Value* content = root.get("content");
    if (content == nullptr || content->kind != json::Value::Kind::array) {
        error = "response has no content array";
        return false;
    }

    std::string text;
    for (const json::Value& block : content->array) {
        const std::string& type =
            block.get("type") != nullptr ? block.get("type")->str() : std::string();
        if (type == "thinking") {
            // Chain of thought: surfaced to the caller when asked, never part
            // of the reply. (Some endpoints return a thinking block whose
            // text is empty or missing; skip it.)
            if (reasoning != nullptr) {
                const json::Value* thinking = block.get("thinking");
                if (thinking != nullptr && !thinking->str().empty()) {
                    if (!reasoning->empty()) *reasoning += "\n";
                    *reasoning += thinking->str();
                }
            }
            continue;
        }
        if (type == "tool_use" && stop_reason == "tool_use") {
            const json::Value* name = block.get("name");
            const json::Value* input = block.get("input");
            const json::Value* arg = input != nullptr ? input->get("text") : nullptr;
            decision = AgentDecision{};
            decision.kind = DecisionKind::call_tool;
            if (name == nullptr ||
                !decision.tool_name.assign(name->str().c_str())) {
                error = "tool name missing or too long";
                return false;
            }
            const std::string args = arg != nullptr ? arg->str() : std::string();
            if (!decision.tool_args.assign(args.c_str(), args.size())) {
                error = "tool arguments exceed ToolArgs capacity";
                return false;
            }
            const json::Value* id = block.get("id");
            if (id == nullptr || id->str().empty()) {
                error = "tool_use block has no id";
                return false;
            }
            if (turn != nullptr) {
                turn->content_json.clear();
                json::write(turn->content_json, *content);
                turn->tool_use_id = id->str();
            }
            return true;
        }
        if (type == "text") {
            text += block.get("text") != nullptr ? block.get("text")->str()
                                                 : std::string();
        }
    }

    if (text.empty()) {
        error = "empty reply (stop_reason " + stop_reason + ")";
        return false;
    }
    return assign_reply(text, decision, error);
}

std::uint32_t RecordedTurnStore::put(RecordedToolTurn turn) {
    next_handle_ = next_handle_ == UINT32_MAX ? 1 : next_handle_ + 1;
    Entry& entry = entries_[next_handle_ % kCapacity];
    entry.handle = next_handle_;
    entry.turn = std::move(turn);
    return next_handle_;
}

const RecordedToolTurn* RecordedTurnStore::get(std::uint32_t handle) const noexcept {
    if (handle == 0) {
        return nullptr;
    }
    const Entry& entry = entries_[handle % kCapacity];
    return entry.handle == handle ? &entry.turn : nullptr;
}

bool RecordedTurnStore::collect(const ToolSteps& steps,
                                std::vector<RecordedToolTurn>& turns) const {
    turns.clear();
    turns.reserve(steps.count);
    for (std::size_t i = 0; i < steps.count && i < steps.items.size(); ++i) {
        const RecordedToolTurn* turn = get(steps.items[i].continuation);
        if (turn == nullptr) {
            return false;
        }
        turns.push_back(*turn);
    }
    return true;
}

}  // namespace agent::claude
