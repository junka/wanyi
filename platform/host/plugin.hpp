#pragma once

// Process-based tool plugins: the host agent's "plug-in" extension point.
//
// A plugin is a directory under <plugins-dir>/<name>/ with a plugin.json:
//
//   {
//     "name": "jira",                     // tool name (<= 31 chars, [a-z0-9_-])
//     "description": "Query Jira issues", // <= 127 bytes for the model
//     "arg_hint": "issue KEY | search <q>", // <= 63 bytes
//     "bucket": "act",                    // act (runs at once) | confirm (asks)
//     "effect": "read",                   // read | local | outward (outward
//                                         // requires confirm)
//     "command": "./run.sh",              // string (via sh -c in the plugin
//                                         // dir) or array of argv
//     "timeout_ms": 5000                  // default 5000, capped 60000
//   }
//
// Execution protocol: the host starts the command with stdin = one JSON line
// {"name":"<tool>","args":"<args>"}\n (closed after), stdout+stderr captured
// (stderr is merged into stdout), working directory = the plugin directory,
// and WANYI_WORKSPACE set to the agent workspace. stdout becomes the tool
// result (bounded to Text capacity, UTF-8 safe). A non-zero exit with empty
// output reports the exit status; a timeout kills the process and reports it.
//
// The model sees the plugin's description/arg_hint as a normal tool through
// the combined capability list (catalog, policy and boundary prompt all come
// from the same list).

#include "agent/capability.hpp"
#include "agent/platform.hpp"

#include <deque>
#include <string>
#include <vector>

namespace agent::host {

enum class PluginBucket : std::uint8_t { act, confirm };
enum class PluginEffect : std::uint8_t { read, local, outward };

struct Plugin {
    std::string name;
    std::string description;
    std::string arg_hint;
    PluginBucket bucket = PluginBucket::act;
    PluginEffect effect = PluginEffect::read;
    std::string command;            // shell command (when argv is empty)
    std::vector<std::string> argv;  // exact argv (when command is empty)
    std::uint32_t timeout_ms = 5000;
    std::string dir;                // plugin directory (working directory)
};

class PluginCatalog {
public:
    // Scans `dir` for */plugin.json. Missing directory is an empty catalog.
    // Invalid plugin.json files are skipped and recorded in `errors` (when
    // given) and in last_errors().
    std::size_t load(const std::string& dir);
    std::size_t add(const std::string& dir);

    const std::vector<Plugin>& plugins() const noexcept { return plugins_; }
    const Plugin* find(const std::string& name) const noexcept;
    const std::vector<std::string>& errors() const noexcept { return errors_; }
    // Longest error text (for diagnostics).
    std::string last_error() const;

    // Runs one plugin: JSON request on stdin, merged output on stdout.
    std::string run(const Plugin& plugin, const std::string& args,
                    const std::string& workspace) const;

private:
    std::vector<Plugin> plugins_;
    std::vector<std::string> errors_;
};

// The built-in host capability list plus plugin tools, in one contiguous
// Capability array with stable string storage (needed because Capability
// holds const char*). Built once at startup; the policy, executor catalog and
// boundary prompt all use set().
class CombinedCapabilities {
public:
    CombinedCapabilities() noexcept;

    // Appends the plugin tools. False with a diagnostic when a name collides
    // with an existing entry, the combined tool count exceeds the catalog
    // capacity, or a plugin violates the capability invariants.
    bool add_plugins(const PluginCatalog& plugins, std::string& error);

    CapabilitySet set() const noexcept { return CapabilitySet{items_.data(), items_.size()}; }

private:
    const char* intern(const std::string& text);
    std::deque<std::string> strings_;
    std::vector<Capability> items_;
};

}  // namespace agent::host
