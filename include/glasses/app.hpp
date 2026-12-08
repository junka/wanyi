#pragma once

// The one header a glasses app includes (docs/glasses-sim.md "开发应用",
// docs/ui-boundaries.md). It pulls in the app API (SocApp / McuSkill /
// SocContext / McuContext), the UI library (Widget / HudCard / the layout
// engine / the templates) and the plugin entry point (WANYI_APP).
//
//   #include <glasses/app.hpp>
//
// Everything here is dependency-free at the header level: the app API and the
// UI library use only the standard library and each other (the UI's bounded
// elements are documented in docs/ui-boundaries.md). The agent core's value
// types (agent::AgentResponse) come along for on_reply; they are fixed-capacity
// and dependency-free too.
//
// Build a plugin against the glasses SDK CMake package (glasses_sdk::sdk), which
// exports this include directory and links glasses_ui.

#include "glasses/plugin.hpp"
#include "hud_ui.hpp"
#include "hud_layout.hpp"