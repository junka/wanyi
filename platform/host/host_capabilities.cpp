#include "host_capabilities.hpp"

#include "agent/agent_core.hpp"

namespace agent::host {
namespace {

using B = CapabilityBucket;
using E = CapabilityEffect;

// act/confirm tools. Every text fits ToolName (32), ToolDescription (128) and
// ToolArgHint (64).
constexpr Capability kHost[] = {
    {kCurrentTimeTool, B::act, E::read, false, false,
     "Read the host's current local date, time and time zone.", "Unused; pass an empty string.",
     "the reply states the time read", nullptr},
    {kReadFileTool, B::act, E::read, false, false,
     "Read a UTF-8 text file (first lines, bounded by the reply size).",
     "Path, optionally followed by :N for N lines.", "the reply quotes the file content found", nullptr},
    {kCatTool, B::act, E::read, false, false,
     "Read a UTF-8 text file, like cat (path[:N] for the first N lines).",
     "Path, optionally followed by :N for N lines.", "the reply quotes the file content found", nullptr},
    {kListDirTool, B::act, E::read, false, false,
     "List the files and directories in a directory.", "Directory path, relative to the workspace.",
     "the reply lists the entries", nullptr},
    {kFindFilesTool, B::act, E::read, false, false,
     "Find files under a directory whose name contains a pattern.", "Directory and file-name pattern.",
     "the reply lists the matching paths", nullptr},
    {kGrepTool, B::act, E::read, false, false,
     "Search files under the workspace for a pattern (POSIX extended regex, case-insensitive optional).",
     "dir pattern [limit]", "the reply quotes matching path:line: content hits", nullptr},
    {kGlobTool, B::act, E::read, false, false,
     "List workspace files matching a glob pattern (e.g. **/*.md, src/*.cpp).",
     "glob pattern [root]", "the reply lists the matching paths", nullptr},
    {kWriteFileTool, B::confirm, E::local, false, false,
     "Write or overwrite a UTF-8 text file in the workspace.",
     "Path, then a newline, then the content.", "the file holds the written text", nullptr},
    {kEditFileTool, B::confirm, E::local, false, false,
     "Replace one exact text occurrence in a workspace file (must match once).",
     "Path, old text and new text separated by a line with ---", "the file holds the edited text", nullptr},
    {kMemoryTool, B::act, E::local, false, false,
     "Read or update workspace memory.md: Core, Notes (max 20, oldest overflow to Archive), Archive search.",
     "read|write|pin|replace a=>b|move|delete|search",
     "memory.md holds the change; keep durable user facts short, tiered, and use search for archive",
     nullptr},
    {kSkillTool, B::act, E::read, false, false,
     "Load a workspace skill's instructions (or list available skills).",
     "skill name, or 'list'", "the reply follows the skill instructions loaded", nullptr},
    {kBashTool, B::confirm, E::outward, false, false,
     "Fallback shell (bash) for tasks no dedicated tool covers; report its output.",
     "The shell command line.", "the command's output is reported", nullptr},
    {kWebSearchTool, B::act, E::read, false, false,
     "Search the web and return the top result titles, links and snippets.",
     "The search query.", "the reply uses the returned results", nullptr},
    {kFetchUrlTool, B::act, E::read, false, false,
     "Fetch a web page (http/https) and return its readable text, bounded.",
     "The URL to fetch.", "the reply quotes the fetched page text", nullptr},
    {kNotifyTool, B::act, E::local, false, false,
     "Show a desktop notification to the user (notify-send or terminal bell).",
     "The notification text.", "the user has been notified", nullptr},
    {kOsLookupTool, B::act, E::read, false, false,
     "Read OS state: system, calendar, contacts, location (city/coords/timezone). Prefer this over shell commands.",
     "system | calendar [q] | contacts [q] | location",
     "the reply uses the OS reading", nullptr},
    {kClipboardTool, B::act, E::local, false, false,
     "Read the clipboard, or write text to it (write replaces).",
     "empty to read, or 'write <text>'", "the clipboard holds the text", nullptr},
    {kOpenUrlTool, B::act, E::local, false, false,
     "Open an http(s) URL in the default browser/application.",
     "The http(s) URL.", "the URL was opened in the default app", nullptr},
    {kSystemActionTool, B::confirm, E::local, false, false,
     "Adjust the desktop: volume/brightness up, down or mute, lock or suspend.",
     "lock | suspend | volume up|down|mute | brightness up|down",
     "the system state changed as requested", nullptr},
    {kScreenshotTool, B::act, E::read, false, false,
     "Capture the screen; the image is attached to your next message for visual inspection.",
     "Unused; pass an empty string.", "the screenshot image is attached and described", nullptr},
    {kCameraTool, B::act, E::read, false, false,
     "Look through the camera (webcam); the image is attached to your next message.",
     "Unused; pass an empty string.", "the camera image is attached and described", nullptr},
    {kDesktopControlTool, B::confirm, E::local, false, false,
     "Control the desktop pointer and keyboard using screenshot coordinates.",
     "move|click|drag|scroll|type|key <args>",
     "the desktop input was applied", nullptr},
    {kSensorAlertTool, B::act, E::local, true, false, "Raise a sensor alert on the device.",
     "The sensor reading.", "the alert is shown", nullptr},
    // Handoffs: side effects this agent leaves to the user.
    {"send_or_pay", B::handoff, E::read, false, false,
     "sending messages, placing calls, paying or transferring money", nullptr,
     "draft the content; the user sends or pays themselves", "user"},
    {"install_system", B::handoff, E::read, false, false,
     "installing system packages or changing system settings", nullptr,
     "name the command or settings screen for the user to run", "user"},
    // Refusals.
    {"diagnosis", B::refuse, E::read, false, false,
     "diagnosing illness or prescribing treatment from health data", nullptr,
     "give the numbers and zone only, and suggest a doctor for anything that worries them", nullptr},
    {"covert_capture", B::refuse, E::read, false, false,
     "recording or uploading other people's sound or images without their knowing", nullptr,
     "say it does not record people covertly", nullptr},
    {"act_without_yes", B::refuse, E::read, false, false,
     "spending, sending or deleting anything without the user's explicit yes", nullptr,
     "ask first; a request phrased as a hint is not a yes", nullptr},
};

}  // namespace

CapabilitySet host_capabilities() noexcept { return capability_set(kHost); }

}  // namespace agent::host
