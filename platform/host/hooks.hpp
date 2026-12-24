#pragma once

// Host hooks: small external scripts run on agent lifecycle events, used for
// notifications and integrations without changing the core.
//
// A hook is a file under <hooks-dir>/ (or ~/.wanyi-host/hooks):
//   <event>.sh   e.g. turn_finished.sh, tool_call.sh, approval_request.sh
// Events: turn_started, turn_finished, tool_call, tool_result,
//         approval_request, error, retry.
// The hook receives one JSON line on stdin:
//   {"event":"turn_finished","text":"<response text>","task_id":1,
//    "is_error":false,"tool":"<name when relevant>"}
// and WANYI_EVENT / WANYI_WORKSPACE in the environment. It runs with a short
// timeout (1 s) and its output is ignored: hooks are best-effort and must not
// block the agent. A missing directory means no hooks.
//
// Notification is itself one built-in hook implementation: the platform
// supplies the notify backend (NotifyFn; Linux uses notify-send with a
// terminal-bell fallback) and the runner keeps it as a built-in hook. Moving
// to another platform only swaps the backend, not the hook model or the tools.
//   - turn_finished / approval_request / error: the built-in notify hook
//     fires unless disabled (--no-notify);
//   - the `notify` tool fires the dedicated `notify` hook event, which calls
//     the same backend and any user notify.sh script.

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace agent::host {

enum class HookEvent : std::uint8_t {
    turn_started,
    turn_finished,
    tool_call,
    tool_result,
    approval_request,
    error,
    retry,
    notify,
};

const char* hook_event_name(HookEvent event) noexcept;

struct HookPayload {
    std::string text;
    std::uint32_t task_id = 0;
    bool is_error = false;
    std::string tool;
};

// Platform notification backend: shows a notification and returns a short
// name of the channel used ("desktop", "terminal", ...). The Linux host
// implementation uses notify-send when present, else a terminal bell.
using NotifyFn = std::function<std::string(const std::string& title,
                                           const std::string& text)>;
std::string linux_notify(const std::string& title, const std::string& text) noexcept;

class HookRunner {
public:
    explicit HookRunner(std::string workspace = ".",
                        NotifyFn notify = linux_notify) noexcept
        : workspace_(std::move(workspace)), notify_(std::move(notify)) {}

    // Scans the hooks directory. Missing directory is fine. Returns the
    // number of hook scripts found. Scripts already loaded from an earlier
    // directory are kept (call load() on the user directory first, then the
    // workspace, so the workspace wins per event).
    std::size_t load(const std::string& dir);

    // Enables/disables the built-in notify hook on turn_finished,
    // approval_request and error (on by default).
    void set_system_notify(bool on) noexcept { system_notify_ = on; }
    bool system_notify_enabled() const noexcept { return system_notify_; }

    // The `notify` tool's entry point: fires the built-in notify hook through
    // the platform backend, plus any notify hook script. Returns the channel
    // name ("desktop", "terminal", ...).
    std::string notify(const std::string& text) const noexcept;

    // Runs the configured hooks for the event. Synchronous and bounded (a
    // script has 1 s); failures are ignored.
    void fire(HookEvent event, const HookPayload& payload) noexcept;

private:
    struct Script {
        HookEvent event;
        std::string path;
    };
    std::string workspace_;
    NotifyFn notify_;
    static constexpr std::size_t kEventCount = 8;
    std::array<std::string, kEventCount> scripts_{};  // one script per event
    bool has_script_[kEventCount] = {};
    bool system_notify_ = true;
};

}  // namespace agent::host
