#pragma once

// Each surface's capability list (docs/agent-boundaries.md): what the phone
// agent and the glasses SoC agent do now, do after a yes, hand to someone
// else, or never do. The executors build their tool catalogs from these
// lists, the policies come from them (agent::CapabilityPolicy), and the
// handoff and refuse entries become a short section of the model's
// instructions (boundary_prompt).

#include "agent/capability.hpp"

#include <string>

namespace agent::link {

constexpr const char* kCurrentTimeTool = "current_time";
constexpr const char* kClipboardTool = "copy_to_clipboard";
constexpr const char* kEchoTool = "echo";
constexpr const char* kSensorAlertTool = "sensor_alert";

// The phone's own chat (IOSToolExecutor), and the requests it serves for the
// glasses.
CapabilitySet phone_capabilities() noexcept;
// The glasses SoC agent (soc_sim, glasses simulator SoC).
CapabilitySet glasses_capabilities() noexcept;

// The instructions that tell a model where its edge is: what each tool's
// "done" means, which tools wait for a yes, what to hand off and to whom,
// and what to decline. Stable for a given list, so prompt caching holds.
std::string boundary_prompt(CapabilitySet set);

}  // namespace agent::link
