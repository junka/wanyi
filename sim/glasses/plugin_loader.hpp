#pragma once

// Loads glasses app plugins (.so) into the simulator (docs/glasses-sim.md).
//
// A plugin is a shared library built against the glasses SDK (include/glasses/
// app.hpp). It exports one C symbol, wanyi_app_descriptor(), which returns a
// descriptor holding the app's name and creator functions for its SocApp and
// McuSkill. The loader dlopen's the .so, reads the descriptor, checks the ABI
// version, and hands the created objects to the simulator's add_app / add_skill.
//
// The plugin and the host share a toolchain and libstdc++ (the development
// model: build the app on Linux, run the same .so on the glasses), so returning
// the host's SocApp / McuSkill across the dlopen boundary is sound. The ABI
// version guard is what stops a plugin built against a different interface from
// being misread.
//
// This is the simulator's host side. The firmware's app host (when there is one)
// would do the same with the same descriptor.

#include "glasses/plugin.hpp"

#include <string>
#include <vector>

namespace agent::glasses {

class GlassesSimulator;

// One loaded plugin: the .so handle (kept open for the process lifetime, so the
// app's objects stay valid) and what it registered.
struct LoadedPlugin {
    std::string path;          // the .so that was loaded
    std::string name;          // the app's name from the descriptor
    void* handle = nullptr;    // the dlopen handle (RTLD_LOCAL; closed at exit)
    SocApp* app = nullptr;     // created app (null when the plugin has none)
    McuSkill* skill = nullptr; // created skill (null when the plugin has none)
};

// Loads one plugin .so and registers its app / skill with sim. Returns the
// loaded record on success; on failure, error says why and nothing is
// registered. The .so stays open until the process exits (the app's objects
// live as long as the simulator does).
bool load_plugin(const std::string& path, GlassesSimulator& sim, std::vector<LoadedPlugin>& into,
                 std::string& error);

// Loads every *.so in dir (sorted, so the order is deterministic) and registers
// each. A plugin that fails to load is reported in error and skipped; the rest
// still load. Returns the number loaded.
std::size_t load_plugins_dir(const std::string& dir, GlassesSimulator& sim,
                             std::vector<LoadedPlugin>& into, std::string& error);

}  // namespace agent::glasses