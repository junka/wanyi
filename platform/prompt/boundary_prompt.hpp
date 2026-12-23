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

}  // namespace agent::prompt
