#include "guard.hpp"

#include "host_capabilities.hpp"

#include <algorithm>
#include <cctype>

namespace agent::host {
namespace {

std::string lower_ascii(std::string text) {
    for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

bool contains_word(const std::string& haystack, const char* needle) {
    return haystack.find(needle) != std::string::npos;
}

// The first argument of a file tool: read_file/cat take "path[:N]"; write_file
// and edit_file take "path\nrest".
std::string file_arg(const agent::ToolRequest& request) {
    const std::string args(request.args.c_str(), request.args.size());
    if (request.name.equals(kWriteFileTool) || request.name.equals(kEditFileTool)) {
        const std::size_t nl = args.find('\n');
        return nl == std::string::npos ? args : args.substr(0, nl);
    }
    // read_file / cat / find_files: first whitespace token, minus a :N suffix.
    std::size_t end = 0;
    while (end < args.size() && args[end] != ' ' && args[end] != '\t') ++end;
    std::string first = args.substr(0, end);
    const std::size_t colon = first.rfind(':');
    if (colon != std::string::npos) {
        const std::string tail = first.substr(colon + 1);
        bool digits = !tail.empty();
        for (char c : tail) {
            if (c < '0' || c > '9') {
                digits = false;
                break;
            }
        }
        if (digits) first = first.substr(0, colon);
    }
    return first;
}

}  // namespace

bool is_sensitive_path(const std::string& path) noexcept {
    if (path.empty()) return false;
    const std::string lower = lower_ascii(path);
    // Directory components that hold credentials.
    static constexpr const char* kSensitiveDirs[] = {"/.ssh", "/.gnupg", "/.aws", "/.kube",
                                                     "/.docker", "/.config/gcloud",
                                                     "ssh/", "gnupg/"};
    for (const char* dir : kSensitiveDirs) {
        if (contains_word(lower, dir) || lower.rfind(std::string(dir).substr(1), 0) == 0) {
            return true;
        }
    }
    // File names / tokens that usually hold secrets.
    static constexpr const char* kSensitiveNames[] = {
        ".env", "credentials", "secret", "password", "passwd", "id_rsa", "id_ed25519",
        "id_dsa", "id_ecdsa", ".pem", ".key", ".p12", ".pfx", "token", ".netrc",
        ".git-credentials", ".npmrc", ".pypirc", "shadow", "private.key"};
    for (const char* name : kSensitiveNames) {
        if (contains_word(lower, name)) return true;
    }
    return false;
}

CommandRisk classify_command(const std::string& command) noexcept {
    const std::string lower = lower_ascii(command);
    static constexpr const char* kCatastrophic[] = {
        "rm -rf /", "rm -fr /", "rm -rf ~", "rm -fr ~", "rm -rf --no-preserve-root",
        "mkfs", "dd if=", "of=/dev/", "> /dev/sd", ">/dev/sd", ":(){", "shutdown",
        "reboot", "poweroff", "halt", "init 0", "init 6", "kill -9 1", "chmod -r 777 /",
        "chmod 777 /", ":(){ :|:& };:"};
    for (const char* pattern : kCatastrophic) {
        if (contains_word(lower, pattern)) {
            if (std::string(pattern) == "dd if=" || std::string(pattern) == "of=/dev/" ||
                std::string(pattern) == ">/dev/sd" || std::string(pattern) == "> /dev/sd") {
                // dd/mkfs are only catastrophic when writing to a device or disk.
                if (lower.find("of=/dev/") != std::string::npos || lower.find("mkfs") != std::string::npos ||
                    lower.find(">/dev/sd") != std::string::npos || lower.find("> /dev/sd") != std::string::npos) {
                    return CommandRisk::deny;
                }
                continue;
            }
            return CommandRisk::deny;
        }
    }
    // Risky operations: ask first.
    static constexpr const char* kRisky[] = {
        "sudo ", "rm -rf", "rm -r ", "rm -f ", "chmod -r", "chown -r", "apt ", "apt-get ",
        "dpkg ", "pip install", "pip3 install", "npm install -g", "curl ", "wget ",
        "| sh", "| bash", "|sh", "|bash", "eval ", "git push", "git reset --hard",
        "git clean", "dd ", "killall", "pkill", "systemctl ", "service ", "useradd",
        "usermod", "passwd", "crontab", "mv /", "cp /", "ln -s /"};
    for (const char* pattern : kRisky) {
        if (contains_word(lower, pattern)) {
            // Plain read-only downloads from curl/wget without a pipe are still
            // network egress to an unknown destination: ask.
            return CommandRisk::ask;
        }
    }
    return CommandRisk::allow;
}

ToolVerdict HostToolPolicy::check(const ToolRequest& request, ToolOrigin origin) noexcept {
    using agent::CapabilityBucket;
    using agent::CapabilityEffect;
    using agent::Capability;
    using agent::ToolVerdict;
    const Capability* c = set_.find(request.name.c_str());
    if (c == nullptr || (c->bucket != CapabilityBucket::act &&
                         c->bucket != CapabilityBucket::confirm)) {
        return ToolVerdict::deny;
    }
    if (c->user_only) {
        return origin == ToolOrigin::rule ? ToolVerdict::allow : ToolVerdict::deny;
    }
    if (origin == ToolOrigin::rule) {
        return ToolVerdict::allow;
    }
    // Host defaults: personal agent, allow local/read tools; ask only for
    // sensitive data or dangerous operations.
    if (request.name.equals(kReadFileTool) || request.name.equals(kCatTool) ||
        request.name.equals(kWriteFileTool) || request.name.equals(kEditFileTool) ||
        request.name.equals(kViewImageTool)) {
        return is_sensitive_path(file_arg(request)) ? ToolVerdict::ask : ToolVerdict::allow;
    }
    if (request.name.equals(kBashTool)) {
        switch (classify_command(std::string(request.args.c_str(), request.args.size()))) {
            case CommandRisk::allow: return ToolVerdict::allow;
            case CommandRisk::ask: return ToolVerdict::ask;
            case CommandRisk::deny: return ToolVerdict::deny;
        }
    }
    // Background jobs run shell commands too: the `run <command>` payload is
    // classified exactly like bash; managing jobs (list/status/wait/log/kill)
    // only touches processes this agent started and runs without asking.
    if (request.name.equals(kJobTool)) {
        const std::string text(request.args.c_str(), request.args.size());
        std::size_t i = 0;
        while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) ++i;
        if (text.compare(i, 4, "run ") == 0) {
            switch (classify_command(text.substr(i + 4))) {
                case CommandRisk::allow: return ToolVerdict::allow;
                case CommandRisk::ask: return ToolVerdict::ask;
                case CommandRisk::deny: return ToolVerdict::deny;
            }
        }
        return ToolVerdict::allow;
    }
    // OS primitives that change the desktop ask first (locking/suspending a
    // session, changing system volume or brightness, driving pointer and
    // keyboard); read-only OS lookups, screenshots and opening a URL run
    // without asking.
    if (request.name.equals(kSystemActionTool) || request.name.equals(kDesktopControlTool)) {
        return ToolVerdict::ask;
    }
    // Messaging: reading mail/chat is read-only (allow); sending anything
    // (mail send / chat send) leaves the device and always asks first.
    if (request.name.equals(kMessagingTool)) {
        const std::string text(request.args.c_str(), request.args.size());
        const bool sending = text.find(" send ") != std::string::npos ||
                             text.find("send ") == 0;
        return sending ? ToolVerdict::ask : ToolVerdict::allow;
    }
    if (c->bucket == CapabilityBucket::confirm || c->effect == CapabilityEffect::outward) {
        // Plugins declared confirm/outward still ask.
        return ToolVerdict::ask;
    }
    return ToolVerdict::allow;
}

}  // namespace agent::host
