#pragma once

// The Linux host agent's capability list (docs/agent-boundaries.md): the same
// four buckets as the phone and glasses, with a wider tool set because this
// agent runs on a desktop Linux machine: it can read files and run shell
// commands (the mutating ones only after a yes).
//
// The executor builds its catalog from this list, the policy comes from it
// (agent::CapabilityPolicy), and the handoff/refuse entries become the
// boundary section of the model's instructions (prompt::boundary_prompt).

#include "agent/capability.hpp"

namespace agent::host {

constexpr const char* kCurrentTimeTool = "current_time";
constexpr const char* kReadFileTool = "read_file";
constexpr const char* kCatTool = "cat";
constexpr const char* kListDirTool = "list_dir";
constexpr const char* kFindFilesTool = "find_files";
constexpr const char* kWriteFileTool = "write_file";
constexpr const char* kEditFileTool = "edit_file";
constexpr const char* kGrepTool = "grep";
constexpr const char* kGlobTool = "glob";
constexpr const char* kMemoryTool = "memory";
constexpr const char* kSkillTool = "skill";
constexpr const char* kBashTool = "bash";
constexpr const char* kRunCommandTool = kBashTool;
constexpr const char* kWebSearchTool = "web_search";
constexpr const char* kFetchUrlTool = "fetch_url";
constexpr const char* kNotifyTool = "notify";
constexpr const char* kOsLookupTool = "os_lookup";
constexpr const char* kMessagingTool = "messaging";
constexpr const char* kClipboardTool = "clipboard";
constexpr const char* kOpenUrlTool = "open_url";
constexpr const char* kLaunchAppTool = "launch_app";
constexpr const char* kWindowControlTool = "window_control";
constexpr const char* kSystemActionTool = "system_action";
constexpr const char* kScreenshotTool = "screenshot";
constexpr const char* kUiInspectTool = "ui_inspect";
constexpr const char* kUiControlTool = "ui_control";
constexpr const char* kAppKnowledgeTool = "app_knowledge";
constexpr const char* kCameraTool = "camera";
constexpr const char* kDesktopControlTool = "desktop_control";
constexpr const char* kJobTool = "job";
constexpr const char* kViewImageTool = "view_image";
constexpr const char* kBrowserTool = "browser";
constexpr const char* kEchoTool = "echo";
constexpr const char* kSensorAlertTool = "sensor_alert";

CapabilitySet host_capabilities() noexcept;

}  // namespace agent::host
