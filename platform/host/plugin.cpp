#include "plugin.hpp"

#include "host_capabilities.hpp"
#include "mini_json.hpp"

#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <poll.h>
#include <signal.h>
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

bool valid_tool_name(const std::string& name) {
    if (name.empty() || name.size() > kToolNameCapacity - 1) return false;
    for (unsigned char c : name) {
        if (!(std::isalnum(c) || c == '_' || c == '-')) return false;
    }
    return true;
}

bool valid_text_fit(const std::string& text, std::size_t capacity) {
    return text.size() < capacity;
}

bool parse_plugin(const std::filesystem::path& file, const std::string& dir, Plugin& out,
                  std::string& error) {
    std::ifstream in(file);
    if (!in) {
        error = "cannot open plugin.json";
        return false;
    }
    std::stringstream buffer;
    buffer << in.rdbuf();
    json::Value root;
    std::string parse_error;
    if (!json::parse(buffer.str(), root, parse_error) ||
        root.kind != json::Value::Kind::object) {
        error = "invalid plugin.json: " + parse_error;
        return false;
    }
    const auto str = [&root](const char* key) {
        const json::Value* v = root.get(key);
        return v != nullptr && v->kind == json::Value::Kind::string ? v->str() : std::string();
    };
    out = Plugin{};
    out.name = str("name");
    if (out.name.empty()) out.name = file.parent_path().filename().string();
    out.description = str("description");
    out.arg_hint = str("arg_hint");
    out.dir = dir;
    if (!valid_tool_name(out.name)) {
        error = "name must be [A-Za-z0-9_-]{1,31}";
        return false;
    }
    if (out.description.empty() || !valid_text_fit(out.description, kToolDescriptionCapacity)) {
        error = "description missing or longer than 127 bytes";
        return false;
    }
    if (out.arg_hint.empty() || !valid_text_fit(out.arg_hint, kToolArgHintCapacity)) {
        error = "arg_hint missing or longer than 63 bytes";
        return false;
    }
    const std::string bucket = str("bucket");
    if (bucket.empty() || bucket == "act") out.bucket = PluginBucket::act;
    else if (bucket == "confirm") out.bucket = PluginBucket::confirm;
    else {
        error = "bucket must be act or confirm";
        return false;
    }
    const std::string effect = str("effect");
    if (effect.empty() || effect == "read") out.effect = PluginEffect::read;
    else if (effect == "local") out.effect = PluginEffect::local;
    else if (effect == "outward") out.effect = PluginEffect::outward;
    else {
        error = "effect must be read, local or outward";
        return false;
    }
    if (out.effect == PluginEffect::outward && out.bucket != PluginBucket::confirm) {
        error = "outward plugins must be bucket confirm";
        return false;
    }
    const json::Value* command = root.get("command");
    if (command == nullptr) {
        error = "command is required";
        return false;
    }
    if (command->kind == json::Value::Kind::string) {
        out.command = command->str();
    } else if (command->kind == json::Value::Kind::array) {
        for (const json::Value& item : command->array) {
            if (item.kind != json::Value::Kind::string || item.str().empty()) {
                error = "command array must hold non-empty strings";
                return false;
            }
            out.argv.push_back(item.str());
        }
    } else {
        error = "command must be a string or string array";
        return false;
    }
    if (out.command.empty() && out.argv.empty()) {
        error = "command is empty";
        return false;
    }
    const json::Value* timeout = root.get("timeout_ms");
    if (timeout != nullptr && timeout->kind == json::Value::Kind::number) {
        const double value = timeout->number;
        out.timeout_ms = value <= 0 ? 1 : static_cast<std::uint32_t>(std::min(value, 60000.0));
    } else if (timeout != nullptr) {
        error = "timeout_ms must be a number";
        return false;
    }
    return true;
}

// Runs the plugin process with a JSON request on stdin and a timeout.
// stdout and stderr share one pipe (stderr merged into stdout). The child is
// killed on timeout. Returns true with `output`; false on spawn failure,
// timeout or non-zero exit with no output.
bool run_process(const Plugin& plugin, const std::string& request, const std::string& workspace,
                 std::string& output, std::string& error) {
    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    if (pipe(in_pipe) != 0 || pipe(out_pipe) != 0) {
        if (in_pipe[0] >= 0) {
            close(in_pipe[0]);
            close(in_pipe[1]);
        }
        error = "pipe failed";
        return false;
    }
    const pid_t pid = fork();
    if (pid < 0) {
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        error = "fork failed";
        return false;
    }
    if (pid == 0) {
        // Child.
        dup2(in_pipe[0], STDIN_FILENO);
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(out_pipe[1], STDERR_FILENO);
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        if (chdir(plugin.dir.c_str()) != 0) {
            _exit(127);
        }
        setenv("WANYI_WORKSPACE", workspace.c_str(), 1);
        if (!plugin.argv.empty()) {
            std::vector<char*> argv;
            for (const std::string& arg : plugin.argv) argv.push_back(const_cast<char*>(arg.c_str()));
            argv.push_back(nullptr);
            execvp(argv[0], argv.data());
            _exit(127);
        }
        execl("/bin/sh", "sh", "-c", plugin.command.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    // Parent.
    close(in_pipe[0]);
    close(out_pipe[1]);
    // Write the request, then close stdin, without blocking forever if the
    // plugin never reads.
    fcntl(in_pipe[1], F_SETFL, O_NONBLOCK);
    std::size_t written = 0;
    while (written < request.size()) {
        const ssize_t n = write(in_pipe[1], request.data() + written, request.size() - written);
        if (n > 0) {
            written += static_cast<std::size_t>(n);
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
            // Give the reader a moment; a plugin that ignores stdin must not
            // hang the write either.
            usleep(1000);
            continue;
        }
        break;
    }
    close(in_pipe[1]);

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(plugin.timeout_ms);
    bool timed_out = false;
    bool exited = false;
    int status = 0;
    std::string captured;
    std::array<char, 4096> buffer{};
    while (true) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            timed_out = true;
            break;
        }
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        pollfd pfd{};
        pfd.fd = out_pipe[0];
        pfd.events = POLLIN | POLLHUP;
        const int ready = poll(&pfd, 1, static_cast<int>(std::min<long long>(remaining, 100)));
        if (ready > 0) {
            const ssize_t n = read(out_pipe[0], buffer.data(), buffer.size());
            if (n > 0) {
                if (captured.size() < 65536) {
                    captured.append(buffer.data(), static_cast<std::size_t>(n));
                }
            } else if (n == 0) {
                break;  // EOF
            }
        }
        if (!exited) {
            const pid_t done = waitpid(pid, &status, WNOHANG);
            if (done == pid) {
                exited = true;
                // Drain whatever remains once the process is gone.
                while (true) {
                    const ssize_t n = read(out_pipe[0], buffer.data(), buffer.size());
                    if (n <= 0) break;
                    if (captured.size() < 65536) {
                        captured.append(buffer.data(), static_cast<std::size_t>(n));
                    }
                }
                break;
            }
        }
    }
    close(out_pipe[0]);
    if (timed_out) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
        error = "plugin timed out after " + std::to_string(plugin.timeout_ms) + " ms";
        return false;
    }
    if (!exited) {
        waitpid(pid, &status, 0);
    }
    output = trimmed(captured);
    if (WIFEXITED(status) && WEXITSTATUS(status) != 0 && output.empty()) {
        error = "plugin exited with status " + std::to_string(WEXITSTATUS(status));
        return false;
    }
    if (WIFSIGNALED(status)) {
        error = "plugin killed by signal " + std::to_string(WTERMSIG(status));
        return false;
    }
    return true;
}

}  // namespace

std::size_t PluginCatalog::add(const std::string& dir) {
    if (dir.empty()) return 0;
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return 0;
    std::size_t added = 0;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (!entry.is_directory()) continue;
        const fs::path file = entry.path() / "plugin.json";
        if (!fs::is_regular_file(file, ec)) continue;
        Plugin plugin;
        std::string error;
        if (!parse_plugin(file, entry.path().string(), plugin, error)) {
            errors_.push_back(file.filename().string() + " in " + entry.path().string() + ": " +
                              error);
            continue;
        }
        if (find(plugin.name) != nullptr) {
            errors_.push_back(plugin.name + ": duplicate tool name (skipped)");
            continue;
        }
        plugins_.push_back(std::move(plugin));
        ++added;
    }
    std::sort(plugins_.begin(), plugins_.end(),
              [](const Plugin& a, const Plugin& b) { return a.name < b.name; });
    return added;
}

std::size_t PluginCatalog::load(const std::string& dir) {
    plugins_.clear();
    errors_.clear();
    return add(dir);
}

const Plugin* PluginCatalog::find(const std::string& name) const noexcept {
    for (const Plugin& plugin : plugins_) {
        if (plugin.name == name) return &plugin;
    }
    return nullptr;
}

std::string PluginCatalog::last_error() const {
    std::string out;
    for (const std::string& error : errors_) {
        if (!out.empty()) out += "; ";
        out += error;
    }
    return out;
}

std::string PluginCatalog::run(const Plugin& plugin, const std::string& args,
                               const std::string& workspace) const {
    std::string request = "{\"name\":";
    json::append_string(request, plugin.name);
    request += ",\"args\":";
    json::append_string(request, args);
    request += "}\n";
    std::string output;
    std::string error;
    if (!run_process(plugin, request, workspace, output, error)) {
        return "plugin failed: " + error;
    }
    return output.empty() ? "(no output)" : output;
}

// --- CombinedCapabilities ---------------------------------------------------

CombinedCapabilities::CombinedCapabilities() noexcept {
    const CapabilitySet host = host_capabilities();
    for (std::size_t i = 0; i < host.count; ++i) {
        items_.push_back(host.items[i]);
    }
}

const char* CombinedCapabilities::intern(const std::string& text) {
    strings_.push_back(text);
    return strings_.back().c_str();
}

bool CombinedCapabilities::add_plugins(const PluginCatalog& plugins, std::string& error) {
    std::size_t tools = 0;
    for (const Capability& c : items_) {
        if (c.bucket == CapabilityBucket::act || c.bucket == CapabilityBucket::confirm) ++tools;
    }
    for (const Plugin& plugin : plugins.plugins()) {
        if (plugin.name.empty()) continue;
        for (const Capability& existing : items_) {
            if (existing.name != nullptr && plugin.name == existing.name) {
                error = "plugin " + plugin.name + " collides with an existing tool of that name";
                return false;
            }
        }
        Capability c{};
        c.name = intern(plugin.name);
        c.bucket = plugin.bucket == PluginBucket::confirm ? CapabilityBucket::confirm
                                                          : CapabilityBucket::act;
        c.effect = plugin.effect == PluginEffect::outward
                       ? CapabilityEffect::outward
                       : plugin.effect == PluginEffect::local ? CapabilityEffect::local
                                                              : CapabilityEffect::read;
        c.user_only = false;
        c.builtin = false;
        c.what = intern(plugin.description);
        c.arg_hint = intern(plugin.arg_hint);
        c.done = intern("the reply uses the plugin's output");
        c.owner = nullptr;
        items_.push_back(c);
        ++tools;
    }
    const CapabilitySet all{items_.data(), items_.size()};
    const CapabilityCheck check = check_capabilities(all);
    if (!check.ok()) {
        error = std::string("capability check failed: ") + capability_error_text(check.error) +
                (check.index < items_.size() ? std::string(" (") + items_[check.index].name + ")"
                                             : std::string());
        return false;
    }
    (void)tools;
    return true;
}

}  // namespace agent::host
