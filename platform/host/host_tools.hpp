#pragma once

// Host tool executor: the Linux desktop tools from host_capabilities(), run
// synchronously and bounded (a tool result is one Text = 191 bytes). File
// paths are confined to a workspace root; mutating tools (write_file,
// run_command) only reach here after CapabilityPolicy says allow or the user
// approved an ask.

#include "agent/platform.hpp"
#include "agent/long_term_memory.hpp"
#include "app_knowledge.hpp"
#include "hooks.hpp"
#include "os_primitives.hpp"
#include "plugin.hpp"
#include "skill.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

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
    // OS primitive backend (LinuxOs on the desktop; an iOS/macOS port plugs
    // the same interface for notifications, clipboard, calendar, contacts...).
    void set_os(const IOsPrimitives* os) noexcept { os_ = os; }
    void set_home(const std::string& home) noexcept { home_ = home; }
    // Core long-term memory (the memory tool operates on it; the platform
    // adapter behind it is MarkdownMemoryIo over memory.md).
    void set_long_term_memory(agent::LongTermMemory* memory) noexcept {
        long_term_memory_ = memory;
    }
    const agent::LongTermMemory* long_term_memory() const noexcept { return long_term_memory_; }

    // Last screenshot, kept so the model's next request can attach it (image
    // lookup) and so desktop_control can map image coordinates to screen
    // pixels. screenshot_seq changes on every capture.
    const ScreenShot& last_screenshot() const noexcept { return last_shot_; }
    std::uint64_t screenshot_seq() const noexcept { return screenshot_seq_; }
    // The same for a camera frame: attached to the next request's image block
    // once after a `camera` call.
    const CameraFrame& last_camera_frame() const noexcept { return last_cam_; }
    std::uint64_t camera_seq() const noexcept { return camera_seq_; }
    // A local image opened with the view_image tool: attached to the next
    // request's image block once after the call (same mechanism as screenshot
    // and camera, kept separate so it never becomes the desktop coordinate
    // frame).
    const ScreenShot& last_local_image() const noexcept { return last_view_; }
    std::uint64_t local_image_seq() const noexcept { return view_seq_; }

    bool describe(ToolCatalog& catalog) noexcept override;
    bool submit(const ToolRequest& request, RequestId& id) noexcept override;
    PollStatus poll(RequestId id, Text& result) noexcept override;
    void cancel(RequestId id) noexcept override;

private:
    struct Slot {
        RequestId id = 0;
        Text result;
    };
    std::string run(const ToolRequest& request);
    std::string resolve(const std::string& path) const;
    std::string run_screenshot(const std::string& args);
    std::string run_ui_inspect(const std::string& args);
    std::string run_ui_control(const std::string& args);
    std::string run_app_knowledge(const std::string& args);
    // Persists what ui_control learned: increments the clicked element in the
    // current level, and for a navigation element arms `ui_pending_child_`
    // so the next ui_inspect at a changed view creates/refreshes the child.
    void learn_after_ui_action(const UiElement& clicked, bool navigation);
    std::string app_dir() const;
    std::string run_camera();
    std::string run_desktop_control(const std::string& args) const;
    std::string run_grep(const std::string& args) const;
    std::string run_glob(const std::string& args) const;
    std::string run_edit(const std::string& args) const;
    std::string run_notify(const std::string& args) const;
    std::string run_os_lookup(const std::string& args) const;
    std::string run_clipboard(const std::string& args) const;
    std::string run_job(const std::string& args);
    std::string run_view_image(const std::string& args);
    std::string run_browser(const std::string& args);

    // Background jobs started with the `job` tool (bounded table; the child
    // runs in its own session and writes to a log file under the workspace).
    struct Job {
        int id = 0;
        int pid = -1;
        bool used = false;
        bool reaped = false;
        bool killed = false;
        int status = 0;
        std::string command;
        std::string log_path;
    };
    bool job_running(Job& job);
    Job* find_job(int id);
    std::string job_state(Job& job);
    std::string job_tail(const Job& job, std::size_t max_bytes) const;

    std::array<Slot, 4> slots_{};
    RequestId next_id_ = 0;
    std::string workspace_;
    const SkillCatalog* skills_ = nullptr;
    const PluginCatalog* plugins_ = nullptr;
    const HookRunner* hooks_ = nullptr;
    const IOsPrimitives* os_ = nullptr;
    agent::LongTermMemory* long_term_memory_ = nullptr;
    std::string home_;
    CapabilitySet capabilities_{};
    // Last screenshot, kept so the model's next request can attach it (image
    // lookup) and so desktop_control can map image coordinates to screen
    // pixels. screenshot_seq changes on every capture.
    ScreenShot last_shot_;
    std::uint64_t screenshot_seq_ = 0;
    // Last ui_inspect result: element ids for ui_control and the window
    // metadata needed to map/window-activate the action. `fresh` is cleared
    // once ui_control runs, because the layout may have changed.
    UiSnapshot last_ui_;
    bool last_ui_fresh_ = false;
    // App UI knowledge path: the click path of the currently inspected level
    // (empty = app root). A navigation click arms `ui_pending_child_` (the
    // label becomes the next path segment); tab switches replace the last
    // segment instead of nesting deeper, and refresh that tab's child level.
    std::vector<std::string> ui_path_;
    std::string ui_app_;
    std::string ui_pending_child_;
    bool ui_last_segment_tab_ = false;
    CameraFrame last_cam_;
    std::uint64_t camera_seq_ = 0;
    ScreenShot last_view_;
    std::uint64_t view_seq_ = 0;
    std::array<Job, 8> jobs_{};
    int next_job_id_ = 1;
};

}  // namespace agent::host
