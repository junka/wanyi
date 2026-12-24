#include "hooks.hpp"

#include "mini_json.hpp"

#include <sys/wait.h>
#include <unistd.h>

#include <fcntl.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace agent::host {
namespace {

namespace json = agent::claude::json;

std::string trimmed(std::string text) {
    std::size_t b = 0, e = text.size();
    while (b < e && (text[b] == ' ' || text[b] == '\t' || text[b] == '\n' || text[b] == '\r')) ++b;
    while (e > b && (text[e - 1] == ' ' || text[e - 1] == '\t' || text[e - 1] == '\n' ||
                     text[e - 1] == '\r')) {
        --e;
    }
    return text.substr(b, e - b);
}

bool parse_event(const std::string& name, HookEvent& out) {
    if (name == "turn_started") { out = HookEvent::turn_started; return true; }
    if (name == "turn_finished") { out = HookEvent::turn_finished; return true; }
    if (name == "tool_call") { out = HookEvent::tool_call; return true; }
    if (name == "tool_result") { out = HookEvent::tool_result; return true; }
    if (name == "approval_request") { out = HookEvent::approval_request; return true; }
    if (name == "error") { out = HookEvent::error; return true; }
    if (name == "retry") { out = HookEvent::retry; return true; }
    if (name == "notify") { out = HookEvent::notify; return true; }
    return false;
}

std::string shell_quote(const std::string& text) {
    std::string out = "'";
    for (char c : text) {
        if (c == '\'') out += "'\\''";
        else if (c == '\n' || c == '\r') out += ' ';
        else out += c;
    }
    out += "'";
    return out;
}

// Runs one script with the JSON payload on stdin, 1 s timeout, output
// ignored. The script runs in the workspace directory.
void run_script(const std::string& script, const std::string& workspace,
                const std::string& event_name, const std::string& payload) noexcept {
    int in_pipe[2] = {-1, -1};
    if (pipe(in_pipe) != 0) return;
    const pid_t pid = fork();
    if (pid < 0) {
        close(in_pipe[0]);
        close(in_pipe[1]);
        return;
    }
    if (pid == 0) {
        dup2(in_pipe[0], STDIN_FILENO);
        close(in_pipe[0]);
        close(in_pipe[1]);
        // Hooks must never hold the terminal open or pollute it.
        const int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        if (!workspace.empty() && chdir(workspace.c_str()) != 0) _exit(127);
        setenv("WANYI_EVENT", event_name.c_str(), 1);
        setenv("WANYI_WORKSPACE", workspace.c_str(), 1);
        execlp("timeout", "timeout", "1", "bash", "-c", script.c_str(),
               static_cast<char*>(nullptr));
        _exit(127);
    }
    close(in_pipe[0]);
    (void)!write(in_pipe[1], payload.data(), payload.size());
    close(in_pipe[1]);
    int status = 0;
    waitpid(pid, &status, 0);
}

}  // namespace

const char* hook_event_name(HookEvent event) noexcept {
    switch (event) {
        case HookEvent::turn_started: return "turn_started";
        case HookEvent::turn_finished: return "turn_finished";
        case HookEvent::tool_call: return "tool_call";
        case HookEvent::tool_result: return "tool_result";
        case HookEvent::approval_request: return "approval_request";
        case HookEvent::error: return "error";
        case HookEvent::retry: return "retry";
        case HookEvent::notify: return "notify";
    }
    return "unknown";
}

std::string linux_notify(const std::string& title, const std::string& text) noexcept {
    const std::string cmd =
        "if command -v notify-send >/dev/null 2>&1; then "
        "notify-send " + shell_quote(title) + " " + shell_quote(text) +
        " >/dev/null 2>&1 && echo desktop; "
        "else printf '\\a' >/dev/null 2>&1; echo terminal; fi";
    FILE* pipe = popen(cmd.c_str(), "r");
    std::string how = "terminal";
    if (pipe != nullptr) {
        char buffer[32];
        if (std::fgets(buffer, sizeof(buffer), pipe) != nullptr) {
            const std::string line = trimmed(buffer);
            if (!line.empty()) how = line;
        }
        pclose(pipe);
    }
    return how;
}

std::size_t HookRunner::load(const std::string& dir) {
    if (dir.empty()) return 0;
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return 0;
    std::size_t count = 0;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const std::string filename = entry.path().filename().string();
        std::string stem = filename;
        if (stem.size() > 3 && stem.substr(stem.size() - 3) == ".sh") {
            stem.resize(stem.size() - 3);
        }
        HookEvent event;
        if (!parse_event(stem, event)) continue;
        const std::size_t index = static_cast<std::size_t>(event);
        if (has_script_[index]) continue;  // later loads do not override
        scripts_[index] = entry.path().string();
        has_script_[index] = true;
        ++count;
    }
    return count;
}

std::string HookRunner::notify(const std::string& text) const noexcept {
    // Built-in notify hook: the platform backend does the delivery; a notify
    // hook script (if installed) receives the same event.
    std::string how = "terminal";
    if (notify_) {
        how = notify_("wanyi", text);
    }
    const std::size_t index = static_cast<std::size_t>(HookEvent::notify);
    if (has_script_[index] && !scripts_[index].empty()) {
        HookPayload payload;
        payload.text = text;
        const_cast<HookRunner*>(this)->fire(HookEvent::notify, payload);
    }
    return how;
}

void HookRunner::fire(HookEvent event, const HookPayload& payload) noexcept {
    const std::string name = hook_event_name(event);
    // Built-in notify hook: retained as one hook implementation over the
    // platform's notify backend. Only these lifecycle events notify.
    const bool notify_event = event == HookEvent::turn_finished ||
                              event == HookEvent::approval_request ||
                              event == HookEvent::error;
    if (system_notify_ && notify_event) {
        std::string title = "wanyi";
        if (event == HookEvent::turn_finished) title = "wanyi: reply";
        else if (event == HookEvent::approval_request) title = "wanyi: approval needed";
        else if (event == HookEvent::error) title = "wanyi: error";
        if (notify_) (void)notify_(title, payload.text);
    }
    const std::size_t index = static_cast<std::size_t>(event);
    if (!has_script_[index] || scripts_[index].empty()) return;
    std::string line = "{\"event\":";
    json::append_string(line, name);
    line += ",\"text\":";
    json::append_string(line, payload.text);
    line += ",\"task_id\":" + std::to_string(payload.task_id);
    line += ",\"is_error\":";
    line += payload.is_error ? "true" : "false";
    line += ",\"tool\":";
    json::append_string(line, payload.tool);
    line += "}\n";
    // The hook script may be executable or a plain script; run it with bash.
    const std::string command = "bash " + shell_quote(scripts_[index]);
    run_script(command, workspace_, name, line);
}

}  // namespace agent::host
