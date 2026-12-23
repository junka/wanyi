#pragma once

// Host tool executor: the Linux desktop tools from host_capabilities(), run
// synchronously and bounded (a tool result is one Text = 191 bytes). File
// paths are confined to a workspace root; mutating tools (write_file,
// run_command) only reach here after CapabilityPolicy says allow or the user
// approved an ask.

#include "agent/platform.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace agent::host {

class HostToolExecutor final : public ISystemToolExecutor {
public:
    explicit HostToolExecutor(std::string workspace = ".") noexcept
        : workspace_(std::move(workspace)) {}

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

    std::array<Slot, 4> slots_{};
    RequestId next_id_ = 0;
    std::string workspace_;
};

}  // namespace agent::host
