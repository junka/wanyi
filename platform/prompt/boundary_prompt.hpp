#pragma once

// Capability-boundary instructions for a model, built from one surface's
// capability list (docs/agent-boundaries.md): what each tool's "done" means,
// which tools wait for a user's yes, what to hand off and to whom, and what to
// decline. Host/adapters own this text (std::string); the core value types
// stay fixed-capacity.

#include "agent/capability.hpp"

#include <string>

namespace agent::prompt {

std::string boundary_prompt(CapabilitySet set);

// The host agent's system prompt, assembled in the layered shape of a coding
// agent: identity and way of working, reply style, tool & trust rules, the
// meaning of the context sections, an optional environment block, the
// capability boundary, and (when non-empty) a skill index telling the model
// which workspace skills exist and the `skill` tool to load them.
std::string host_system_prompt(const std::string& boundaries,
                               const std::string& skill_index,
                               const std::string& environment = {});

}  // namespace agent::prompt
