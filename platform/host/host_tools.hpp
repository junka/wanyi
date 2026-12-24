#pragma once

// Host tool executor: the Linux desktop tools from host_capabilities(), run
// synchronously and bounded (a tool result is one Text = 191 bytes). File
// paths are confined to a workspace root; mutating tools (write_file,
// run_command) only reach here after CapabilityPolicy says allow or the user
// approved an ask.

#include "agent/platform.hpp"
#include "hooks.hpp"
#include "plugin.hpp"
#include "skill.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace agent::host {

class HostToolExecutor final : public ISystemToolExecutor {
public:
    explicit HostToolExecutor(std::string workspace = ".") noexcept
        : workspace_(std::move(workspace)) {}

    // Skills loaded on demand by the `skill` tool.
    void set_skills(const SkillCatalog* skills) noexcept { skills_ = skills; }
    // Process plugins; plugin tool names are dispatched here and the
    // executor catalog is built from the combined capability set.
    void set_plugins(const PluginCatalog* plugins) noexcept { plugins_ = plugins; }
    void set_capabilities(CapabilitySet capabilities) noexcept { capabilities_ = capabilities; }
    // The notify tool dispatches through the runner's notify hook (the
    // platform notify backend plus an optional notify hook script).
    void set_hooks(const HookRunner* hooks) noexcept { hooks_ = hooks; }

    bool describe(ToolCatalog& catalog) noexcept override;
    bool submit(const ToolRequest& request, RequestId& id) noexcept override;
    PollStatus poll(RequestId id, Text& result) noexcept override;
    void cancel(RequestId id) noexcept override;

private:
    struct Slot {
        RequestId id = 0;
        Text result;
    };
    std::string run(const ToolRequest& request) const;
    std::string resolve(const std::string& path) const;
    std::string run_grep(const std::string& args) const;
    std::string run_glob(const std::string& args) const;
    std::string run_edit(const std::string& args) const;
    std::string run_notify(const std::string& args) const;

    std::array<Slot, 4> slots_{};
    RequestId next_id_ = 0;
    std::string workspace_;
    const SkillCatalog* skills_ = nullptr;
    const PluginCatalog* plugins_ = nullptr;
    const HookRunner* hooks_ = nullptr;
    CapabilitySet capabilities_{};
};

}  // namespace agent::host
