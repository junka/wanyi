#include "claude_settings.hpp"

#include "mini_json.hpp"

#include <cstdlib>
#include <fstream>
#include <sstream>

namespace agent::host {
namespace {

std::string env_or_empty(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr ? std::string(value) : std::string();
}

std::string json_string(const claude::json::Value* object, const char* key) {
    if (object == nullptr) return {};
    const claude::json::Value* value = object->get(key);
    return value != nullptr && value->kind == claude::json::Value::Kind::string ? value->str()
                                                                                : std::string();
}

}  // namespace

ClaudeSettings load_claude_settings(const std::string& path) {
    ClaudeSettings settings;
    std::string file = path;
    if (file.empty()) {
        const std::string home = env_or_empty("HOME");
        if (!home.empty()) file = home + "/.claude/settings.json";
    }
    claude::json::Value root;
    if (!file.empty()) {
        std::ifstream in(file);
        if (in) {
            std::stringstream buffer;
            buffer << in.rdbuf();
            std::string error;
            if (!claude::json::parse(buffer.str(), root, error)) {
                settings.error = "cannot parse " + file + ": " + error;
                return settings;
            }
        }
    }
    const claude::json::Value* env = root.get("env");
    settings.base_url = env_or_empty("ANTHROPIC_BASE_URL");
    if (settings.base_url.empty()) settings.base_url = json_string(env, "ANTHROPIC_BASE_URL");
    if (settings.base_url.empty()) settings.base_url = "https://api.anthropic.com";

    settings.api_key = env_or_empty("ANTHROPIC_API_KEY");
    if (settings.api_key.empty()) settings.api_key = env_or_empty("ANTHROPIC_AUTH_TOKEN");
    if (settings.api_key.empty()) settings.api_key = json_string(env, "ANTHROPIC_API_KEY");
    if (settings.api_key.empty()) settings.api_key = json_string(env, "ANTHROPIC_AUTH_TOKEN");

    settings.model = env_or_empty("ANTHROPIC_MODEL");
    if (settings.model.empty()) {
        // The top-level "model" is an alias (opus/sonnet/haiku) or a full id.
        std::string alias = json_string(&root, "model");
        if (alias == "opus" || alias == "sonnet" || alias == "haiku") {
            std::string upper;
            for (char c : alias) upper.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
            settings.model = json_string(env, ("ANTHROPIC_DEFAULT_" + upper + "_MODEL").c_str());
        } else if (!alias.empty()) {
            settings.model = alias;
        }
    }
    if (settings.model.empty()) settings.model = json_string(env, "ANTHROPIC_DEFAULT_SONNET_MODEL");
    if (settings.model.empty()) settings.model = json_string(env, "ANTHROPIC_MODEL");

    settings.router_model = env_or_empty("ANTHROPIC_DEFAULT_HAIKU_MODEL");
    if (settings.router_model.empty()) settings.router_model = json_string(env, "ANTHROPIC_DEFAULT_HAIKU_MODEL");
    if (settings.router_model.empty()) settings.router_model = settings.model;

    if (settings.api_key.empty()) settings.error = "no ANTHROPIC_API_KEY / ANTHROPIC_AUTH_TOKEN";
    else if (settings.model.empty()) settings.error = "no model configured";
    return settings;
}

}  // namespace agent::host
