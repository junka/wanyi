#pragma once

// Reads model connection settings from the user's Claude Code settings
// (~/.claude/settings.json), as the host agent's default configuration:
//
//   env.ANTHROPIC_BASE_URL / ANTHROPIC_API_KEY / ANTHROPIC_AUTH_TOKEN
//   env.ANTHROPIC_MODEL (or env.ANTHROPIC_DEFAULT_SONNET_MODEL)
//   env.ANTHROPIC_DEFAULT_HAIKU_MODEL (the small routing model)
//   top-level "model" (opus/sonnet/haiku aliases -> DEFAULT_<ALIAS>_MODEL)
//
// Process environment variables override the file when set. The API key is
// never printed; the settings file is only read.

#include <string>

namespace agent::host {

struct ClaudeSettings {
    std::string base_url;
    std::string api_key;
    std::string model;
    std::string router_model;
    // Non-empty when no usable key/base URL was found.
    std::string error;

    bool usable() const noexcept { return error.empty() && !api_key.empty() && !model.empty(); }
};

// Parses the settings file at `path` (empty: $HOME/.claude/settings.json) and
// applies environment overrides. Never throws.
ClaudeSettings load_claude_settings(const std::string& path = {});

}  // namespace agent::host
