#pragma once

// Host guard rules: sensitive path detection and shell command risk
// classification, shared by the executor (reads/writes) and the policy
// (default-allow with exceptions for sensitive data and dangerous commands).
//
// Policy for a personal agent: read-only and local reversible tools run
// without asking. Three exceptions:
//   - sensitive paths (.ssh, .gnupg, .aws, .env*, credentials, private keys)
//     are an explicit ask for read_file/cat/write_file/edit_file and denied
//     to bash unless the user approves the command;
//   - dangerous shell commands are classified: catastrophic ones (rm -rf /,
//     mkfs, dd to a device, fork bomb, shutdown/reboot) are denied outright;
//     risky ones (sudo, recursive delete/chmod, package installs, piped
//     remote scripts, force push) ask first; ordinary commands run.

#include "agent/capability.hpp"
#include "agent/platform.hpp"

#include <string>

namespace agent::host {

// True when `path` (relative or absolute) names a sensitive location: a
// hidden credential directory, an environment/credentials file, a private
// key, or a path component that looks like a secret. Bounded substring scan.
bool is_sensitive_path(const std::string& path) noexcept;

enum class CommandRisk : std::uint8_t {
    allow,  // ordinary command: run without asking
    ask,    // risky: confirm with the user
    deny,   // catastrophic: never run
};

CommandRisk classify_command(const std::string& command) noexcept;

// Default-allow tool policy for the host agent: built-in and plugin tools run
// without asking unless the guard above flags the call (see docs/host-agent.md).
class HostToolPolicy final : public agent::IToolPolicy {
public:
    explicit HostToolPolicy(agent::CapabilitySet set) noexcept : set_(set) {}
    agent::ToolVerdict check(const agent::ToolRequest& request,
                             agent::ToolOrigin origin) noexcept override;

private:
    agent::CapabilitySet set_;
};

}  // namespace agent::host
