// Host agent platform tests: the desktop capability list (invariants, catalog,
// policy, boundary prompt), the workspace-confined tool executor and the
// Claude-settings parser. No network and no API key needed.

#include "boundary_prompt.hpp"
#include "claude_settings.hpp"
#include "host_capabilities.hpp"
#include "host_tools.hpp"
#include "agent/long_term_memory.hpp"
#include "markdown_memory_io.hpp"
#include "guard.hpp"
#include "hooks.hpp"
#include "os_primitives.hpp"
#include "plugin.hpp"
#include "skill.hpp"

#include <unistd.h>
#include <algorithm>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

using namespace agent;
using namespace agent::host;

bool expect(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

bool test_capabilities() {
    const CapabilitySet set = host_capabilities();
    bool ok = expect(check_capabilities(set).ok(), "host capability list passes the invariants");
    ToolCatalog catalog;
    ok = expect(build_tool_catalog(set, catalog) && catalog.count > 0,
                "host catalog builds") && ok;
    CapabilityPolicy policy(set);
    const auto verdict = [&policy](const char* name, ToolOrigin origin) {
        ToolRequest request;
        request.name.assign(name);
        return policy.check(request, origin);
    };
    ok = expect(verdict(kReadFileTool, ToolOrigin::model) == ToolVerdict::allow &&
                    verdict(kCurrentTimeTool, ToolOrigin::model) == ToolVerdict::allow &&
                    verdict(kWebSearchTool, ToolOrigin::model) == ToolVerdict::allow &&
                    verdict(kFetchUrlTool, ToolOrigin::model) == ToolVerdict::allow,
                "read-only tools run immediately") && ok;
    ok = expect(verdict(kWriteFileTool, ToolOrigin::model) == ToolVerdict::ask &&
                    verdict(kBashTool, ToolOrigin::model) == ToolVerdict::ask,
                "mutating tools wait for the user's yes") && ok;
    {
        // HostToolPolicy: read commands are allowed, sends ask first.
        HostToolPolicy host_policy(set);
        ToolRequest msg;
        msg.name.assign(kMessagingTool);
        msg.args.assign("mail unread");
        ok = expect(host_policy.check(msg, ToolOrigin::model) == ToolVerdict::allow,
                    "messaging read commands are allowed") && ok;
        msg.args.assign("chat send 张三 | hi");
        ok = expect(host_policy.check(msg, ToolOrigin::model) == ToolVerdict::ask,
                    "sending a message asks first") && ok;
        msg.args.assign("mail send a@b.c | subj | body");
        ok = expect(host_policy.check(msg, ToolOrigin::model) == ToolVerdict::ask,
                    "sending mail asks first") && ok;
    }
    {
        HostToolPolicy host_policy(set);
        ToolRequest job;
        job.name.assign(kJobTool);
        job.args.assign("run echo hello");
        ok = expect(host_policy.check(job, ToolOrigin::model) == ToolVerdict::allow,
                    "a plain background job command is allowed") && ok;
        job.args.assign("run sudo true");
        ok = expect(host_policy.check(job, ToolOrigin::model) == ToolVerdict::ask,
                    "a risky background job command asks first") && ok;
        job.args.assign("run rm -rf /");
        ok = expect(host_policy.check(job, ToolOrigin::model) == ToolVerdict::deny,
                    "a catastrophic background job command is denied") && ok;
        job.args.assign("list");
        ok = expect(host_policy.check(job, ToolOrigin::model) == ToolVerdict::allow,
                    "job management commands are allowed") && ok;
        ToolRequest img;
        img.name.assign(kViewImageTool);
        img.args.assign("render.png");
        ok = expect(host_policy.check(img, ToolOrigin::model) == ToolVerdict::allow,
                    "view_image on a workspace picture is allowed") && ok;
        img.args.assign(".ssh/id_rsa.png");
        ok = expect(host_policy.check(img, ToolOrigin::model) == ToolVerdict::ask,
                    "view_image on a sensitive path asks first") && ok;
    }
    // Wide host runtime: ToolArgs holds 8 KiB tool arguments (Blender script
    // commands, large file edits), far beyond the glasses' 127 bytes.
    {
        ToolArgs args;
        const std::string large(8000, 'x');
        ok = expect(args.assign(large.c_str(), large.size()) && args.size() == 8000,
                    "host ToolArgs carries an 8 KiB tool argument") && ok;
    }
    ok = expect(verdict(kSensorAlertTool, ToolOrigin::model) == ToolVerdict::deny &&
                    verdict(kSensorAlertTool, ToolOrigin::rule) == ToolVerdict::allow,
                "user_only tools run for rules only") && ok;
    ok = expect(verdict("send_or_pay", ToolOrigin::model) == ToolVerdict::deny,
                "handoffs are never tools") && ok;
    const std::string prompt_text = prompt::boundary_prompt(set);
    ok = expect(prompt_text.find("Capability boundary") == 0 &&
                    prompt_text.find("write_file") != std::string::npos &&
                    prompt_text.find("sensor_alert") == std::string::npos &&
                    prompt_text.find("-> user") != std::string::npos,
                "boundary prompt lists the tools, the asks, handoffs and no user_only")
        && ok;
    ok = expect(prompt_text.find("- browser: done when") != std::string::npos,
                "the boundary prompt lists the browser tool") && ok;
    // The dedicated-tools-first rule is derived from the list: surfaces with
    // a shell get it, surfaces without one (phone, glasses) do not.
    ok = expect(prompt_text.find("Dedicated tools come first") != std::string::npos &&
                    prompt_text.find("bash is the fallback") != std::string::npos,
                "a list with a shell tool gets the dedicated-tools-first rule") && ok;
    {
        static constexpr Capability no_shell[] = {
            {"clock", CapabilityBucket::act, CapabilityEffect::read, false, false, "Read the time.",
             "Unused.", "time stated", nullptr},
        };
        const std::string other = prompt::boundary_prompt(capability_set(no_shell));
        ok = expect(other.find("Dedicated tools come first") == std::string::npos,
                    "a list without a shell tool does not mention one") && ok;
    }
    return ok;
}

std::string run_tool(HostToolExecutor& tools, const char* name, const char* args) {
    ToolRequest request;
    request.name.assign(name);
    request.args.assign(args);
    RequestId id = 0;
    if (!tools.submit(request, id)) {
        return "<submit failed>";
    }
    Text result;
    if (tools.poll(id, result) != PollStatus::ready) {
        return "<poll failed>";
    }
    return std::string(result.c_str(), result.size());
}

bool test_tools() {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / ("wanyi_host_tools_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root / "sub", ec);
    {
        std::ofstream out(root / "a.txt");
        out << "first line\nsecond line\n";
    }
    {
        std::ofstream out(root / "sub" / "b.md");
        out << "markdown\n";
    }
    HostToolExecutor tools(root.string());
    ToolCatalog catalog;
    bool ok = expect(tools.describe(catalog) && catalog.count > 0,
                     "executor catalog is non-empty");

    const std::string read = run_tool(tools, kReadFileTool, "a.txt:1");
    ok = expect(read.find("first line") != std::string::npos &&
                    read.find("second line") == std::string::npos,
                "read_file returns the requested number of lines") && ok;
    const std::string cat = run_tool(tools, kCatTool, "a.txt");
    ok = expect(cat.find("first line") != std::string::npos &&
                    cat.find("second line") != std::string::npos,
                "cat returns the file content") && ok;
    const std::string escape = run_tool(tools, kReadFileTool, "../../etc/passwd");
    ok = expect(escape.find("outside the workspace") != std::string::npos,
                "read_file refuses paths outside the workspace") && ok;
    const std::string listed = run_tool(tools, kListDirTool, ".");
    ok = expect(listed.find("a.txt") != std::string::npos &&
                    listed.find("sub/") != std::string::npos,
                "list_dir lists files and directories") && ok;
    const std::string found = run_tool(tools, kFindFilesTool, ". b.md");
    ok = expect(found.find("sub/b.md") != std::string::npos,
                "find_files finds a nested file by name pattern") && ok;
    const std::string write = run_tool(tools, kWriteFileTool, "new.txt\nwritten body");
    ok = expect(write.find("wrote 12 bytes") != std::string::npos &&
                    fs::exists(root / "new.txt") &&
                    run_tool(tools, kReadFileTool, "new.txt").find("written body") !=
                        std::string::npos,
                "write_file writes inside the workspace") && ok;
    const std::string bad_write = run_tool(tools, kWriteFileTool, "../escape.txt\nx");
    ok = expect(bad_write.find("outside the workspace") != std::string::npos &&
                    !fs::exists(root.parent_path() / "escape.txt"),
                "write_file refuses paths outside the workspace") && ok;
    const std::string command = run_tool(tools, kBashTool, "echo host-cmd");
    ok = expect(command.find("host-cmd") != std::string::npos,
                "run_command returns the command output") && ok;
    // Internet tools need the network; check their argument guards here (the
    // live fetch/search paths are exercised by the host agent smoke runs).
    const std::string bad_url = run_tool(tools, kFetchUrlTool, "file:///etc/passwd");
    ok = expect(bad_url.find("usage:") != std::string::npos,
                "fetch_url only accepts http(s) URLs") && ok;
    const std::string empty_query = run_tool(tools, kWebSearchTool, "   ");
    ok = expect(empty_query.find("usage:") != std::string::npos,
                "web_search requires a query") && ok;
    // New built-in tools: grep (POSIX ERE), glob, edit_file, notify.
    const std::string grepped = run_tool(tools, kGrepTool, ". lin");
    ok = expect(grepped.find("a.txt:1: first line") != std::string::npos &&
                    grepped.find("a.txt:2: second line") != std::string::npos,
                "grep finds matching lines with path:line") && ok;
    const std::string grepped_regex = run_tool(tools, kGrepTool, ". (first|second) line 1");
    ok = expect(grepped_regex.find("a.txt:1:") != std::string::npos &&
                    grepped_regex.find("a.txt:2:") == std::string::npos,
                "grep supports POSIX extended regex and a hit limit") && ok;
    const std::string bad_regex = run_tool(tools, kGrepTool, ". [unclosed");
    ok = expect(bad_regex.find("invalid regex") != std::string::npos,
                "grep rejects an invalid regex") && ok;
    const std::string globbed = run_tool(tools, kGlobTool, "*.md");
    ok = expect(globbed.find("sub/b.md") != std::string::npos &&
                    globbed.find("a.txt") == std::string::npos,
                "glob lists files matching the pattern") && ok;
    const std::string edited = run_tool(tools, kEditFileTool, "a.txt\nfirst line\n---\nFIRST line");
    ok = expect(edited.find("edited a.txt") != std::string::npos &&
                    run_tool(tools, kReadFileTool, "a.txt").find("FIRST line") !=
                        std::string::npos,
                "edit_file replaces one exact occurrence") && ok;
    const std::string edited_dup = run_tool(tools, kEditFileTool, "a.txt\nline\n---\nx");
    ok = expect(edited_dup.find("more than once") != std::string::npos,
                "edit_file refuses an ambiguous match") && ok;
    std::string notified_text;
    HookRunner notify_hooks(root.string(),
                            [&notified_text](const std::string&, const std::string& text) {
                                notified_text = text;
                                return std::string("fake-desktop");
                            });
    tools.set_hooks(&notify_hooks);
    const std::string notified = run_tool(tools, kNotifyTool, "hello notify");
    ok = expect(notified.find("notified (fake-desktop)") != std::string::npos &&
                    notified_text == "hello notify",
                "notify dispatches through the hook runner's platform backend") && ok;

    // Long background jobs: start detached, poll status, wait, read log, kill.
    {
        const std::string started =
            run_tool(tools, kJobTool, "run echo job-hello; sleep 0.15; echo job-bye");
        const std::size_t at = started.find("job ");
        const int id = at == std::string::npos ? 0 : std::atoi(started.c_str() + at + 4);
        ok = expect(id > 0 && started.find("started") != std::string::npos,
                    "job run starts a background command and returns its id") && ok;
        const std::string list = run_tool(tools, kJobTool, "list");
        ok = expect(list.find("job " + std::to_string(id)) != std::string::npos,
                    "job list shows running jobs") && ok;
        const std::string waited =
            run_tool(tools, kJobTool, ("wait " + std::to_string(id) + " 5").c_str());
        ok = expect(waited.find("done") != std::string::npos &&
                        waited.find("job-hello") != std::string::npos &&
                        waited.find("job-bye") != std::string::npos,
                    "job wait blocks until the command exits and returns its output") && ok;
        const std::string status = run_tool(tools, kJobTool,
                                            ("status " + std::to_string(id)).c_str());
        ok = expect(status.find("done") != std::string::npos,
                    "job status reports the finished state") && ok;
        const std::string log =
            run_tool(tools, kJobTool, ("log " + std::to_string(id)).c_str());
        ok = expect(log.find("job-bye") != std::string::npos,
                    "job log returns the captured output") && ok;
        // A long-running job is still running after a short wait, then killed.
        const std::string long_started = run_tool(tools, kJobTool, "run sleep 30");
        const std::size_t lat = long_started.find("job ");
        const int long_id =
            lat == std::string::npos ? 0 : std::atoi(long_started.c_str() + lat + 4);
        const std::string short_wait =
            run_tool(tools, kJobTool, ("wait " + std::to_string(long_id) + " 0").c_str());
        ok = expect(long_id > 0 && short_wait.find("still running") != std::string::npos,
                    "job wait returns early and reports a still-running job") && ok;
        const std::string killed =
            run_tool(tools, kJobTool, ("kill " + std::to_string(long_id)).c_str());
        ok = expect(killed.find("killed") != std::string::npos,
                    "job kill stops a running job") && ok;
        ok = expect(run_tool(tools, kJobTool, "status 999").find("unknown job") !=
                        std::string::npos,
                    "job reports an unknown id clearly") && ok;
    }
    // Local image viewing: PNG sniffing, base64 payload kept for the next
    // request, workspace confinement and format checks.
    {
        const unsigned char png[] = {
            0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d,
            0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
            0x08, 0x02, 0x00, 0x00, 0x00, 0x90, 0x77, 0x53, 0xde, 0x00, 0x00, 0x00,
            0x0c, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0xf8, 0xcf, 0xc0, 0x00,
            0x00, 0x03, 0x01, 0x01, 0x00, 0xc9, 0xfe, 0x92, 0xef, 0x00, 0x00, 0x00,
            0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82,
        };
        std::ofstream out(root / "pixel.png", std::ios::binary);
        out.write(reinterpret_cast<const char*>(png), sizeof(png));
        out.close();
        {
            std::ofstream text(root / "not_image.txt");
            text << "hello";
        }
        const std::string viewed = run_tool(tools, kViewImageTool, "pixel.png");
        ok = expect(viewed.find("1x1") != std::string::npos &&
                        viewed.find("image/png") != std::string::npos &&
                        viewed.find("attached") != std::string::npos &&
                        tools.last_local_image().ok() &&
                        tools.last_local_image().media_type == "image/png" &&
                        !tools.last_local_image().base64.empty() &&
                        tools.local_image_seq() == 1,
                    "view_image reads a local PNG and keeps it for the next request") && ok;
        ok = expect(run_tool(tools, kViewImageTool, "../outside.png").find("outside the workspace") !=
                        std::string::npos &&
                        run_tool(tools, kViewImageTool, "not_image.txt").find("not a") !=
                            std::string::npos &&
                        run_tool(tools, kViewImageTool, "").find("usage:") != std::string::npos,
                    "view_image rejects escaped, non-image and missing paths") && ok;
        ok = expect(run_tool(tools, kViewImageTool, "pixel.png native").find("1x1") !=
                        std::string::npos,
                    "view_image accepts a native/max-edge option") && ok;
    }
    // Browser tool argument guards (the live Chrome path needs a browser; the
    // helper itself is tested through a stub script here).
    {
        ok = expect(run_tool(tools, kBrowserTool, "").find("usage: browser") != std::string::npos &&
                        run_tool(tools, kBrowserTool, "text").find("usage: browser") !=
                            std::string::npos &&
                        run_tool(tools, kBrowserTool, "text file:///etc/passwd")
                                .find("http:// or https://") != std::string::npos &&
                        run_tool(tools, kBrowserTool, "eval https://example.com")
                                .find("usage: browser eval") != std::string::npos &&
                        run_tool(tools, kBrowserTool, "shot https://example.com")
                                .find("usage: browser shot") != std::string::npos &&
                        run_tool(tools, kBrowserTool, "shot https://example.com ../x.png")
                                .find("outside the workspace") != std::string::npos &&
                        run_tool(tools, kBrowserTool, "bogus https://example.com")
                                .find("usage: browser") != std::string::npos,
                    "browser validates commands, URLs and workspace paths") && ok;
        // A stub helper receives the parsed argv and its output is returned.
        const fs::path stub = root / "browser_stub.py";
        {
            std::ofstream out(stub);
            out << "import sys\nprint('stub:' + '|'.join(sys.argv[1:]))\n";
        }
        setenv("WANYI_BROWSER_SCRIPT", stub.string().c_str(), 1);
        const std::string called =
            run_tool(tools, kBrowserTool, "eval https://example.com document.title + ' / ' + 1");
        ok = expect(called == "stub:eval|https://example.com|document.title + ' / ' + 1",
                    "browser passes the parsed arguments to the helper and returns its output") && ok;
        const std::string waited = run_tool(tools, kBrowserTool, "text https://example.com 2500");
        ok = expect(waited == "stub:text|https://example.com|2500",
                    "browser forwards an optional wait_ms") && ok;
        unsetenv("WANYI_BROWSER_SCRIPT");
    }

    fs::remove_all(root, ec);
    return ok;
}

bool test_settings() {
    namespace fs = std::filesystem;
    const fs::path path = fs::temp_directory_path() / ("wanyi_settings_" + std::to_string(::getpid()) + ".json");
    {
        std::ofstream out(path);
        out << R"({"env":{"ANTHROPIC_BASE_URL":"https://example.invalid",)"
            << R"("ANTHROPIC_API_KEY":"file-key","ANTHROPIC_DEFAULT_SONNET_MODEL":"sonnet-x",)"
            << R"("ANTHROPIC_DEFAULT_HAIKU_MODEL":"haiku-x"},"model":"sonnet"})";
    }
    // Clear the process environment variables that would override the file.
    unsetenv("ANTHROPIC_API_KEY");
    unsetenv("ANTHROPIC_AUTH_TOKEN");
    unsetenv("ANTHROPIC_BASE_URL");
    unsetenv("ANTHROPIC_MODEL");
    unsetenv("ANTHROPIC_DEFAULT_HAIKU_MODEL");
    const ClaudeSettings settings = load_claude_settings(path.string());
    bool ok = expect(settings.usable() && settings.base_url == "https://example.invalid" &&
                         settings.api_key == "file-key" && settings.model == "sonnet-x" &&
                         settings.router_model == "haiku-x",
                     "settings file: env block and the sonnet alias resolve");
    fs::remove(path);
    setenv("ANTHROPIC_MODEL", "env-model", 1);
    ClaudeSettings overridden = load_claude_settings(path.string());
    ok = expect(overridden.model == "env-model",
                "process environment overrides the settings file") && ok;
    unsetenv("ANTHROPIC_MODEL");
    return ok;
}

bool test_memory_file() {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / ("wanyi_host_mem_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    const fs::path path = root / "memory.md";
    {
        std::ofstream out(path);
        out << "- 用户偏好：简洁回答\n";
    }
    // The model lives in the core (LongTermMemory); the platform only stores
    // raw lines (MarkdownMemoryIo).
    host::MarkdownMemoryIo io(path.string());
    LongTermMemory memory(io);
    bool ok = expect(memory.load() && memory.count(MemoryTier::notes) == 1,
                     "core long-term memory loads lines through the markdown IO adapter");
    HostToolExecutor tools(root.string());
    tools.set_long_term_memory(&memory);
    bool t = true;
    t = expect(run_tool(tools, kMemoryTool, "write 常用编辑器是 neovim").find("appended") !=
                   std::string::npos,
               "memory write appends a fact") && t;
    t = expect(run_tool(tools, kMemoryTool, "write 常用编辑器是 neovim").find("already") !=
                   std::string::npos,
               "memory write refuses an exact duplicate") && t;
    // Entries are immutable: replace supersedes the old line (text kept,
    // tagged, archived) and writes the new statement as a fresh entry.
    t = expect(run_tool(tools, kMemoryTool, "replace neovim => Helix").find("superseded") !=
                   std::string::npos &&
                   run_tool(tools, kMemoryTool, "read").find("Helix") != std::string::npos &&
                   run_tool(tools, kMemoryTool, "read").find("neovim") == std::string::npos,
               "memory replace supersedes the old line and writes the new entry") && t;
    const std::string archive_after_replace = run_tool(tools, kMemoryTool, "read archive");
    t = expect(archive_after_replace.find("neovim") != std::string::npos &&
                   archive_after_replace.find("superseded") != std::string::npos,
               "the old entry is kept in the archive with a superseded tag") && t;
    t = expect(run_tool(tools, kMemoryTool, "supersede Helix").find("superseded") !=
                   std::string::npos &&
                   run_tool(tools, kMemoryTool, "read").find("Helix") == std::string::npos &&
                   run_tool(tools, kMemoryTool, "read archive").find("Helix") != std::string::npos,
               "memory supersede retires an entry without rewriting it") && t;
    t = expect(run_tool(tools, kMemoryTool, "supersede 不存在的事实").find("no matching") !=
                   std::string::npos,
               "memory supersede reports a missing entry") && t;
    // Tiering: pin moves a note to Core, move archives it, search finds all.
    t = expect(run_tool(tools, kMemoryTool, "write 生日是5月1日").find("appended") !=
                   std::string::npos &&
                   run_tool(tools, kMemoryTool, "pin 生日是5月1日").find("pinned") !=
                       std::string::npos &&
                   run_tool(tools, kMemoryTool, "read").find("## Core\n- [") !=
                       std::string::npos &&
                   run_tool(tools, kMemoryTool, "read").find("生日是5月1日") != std::string::npos,
               "memory pin moves a fact into Core") && t;
    t = expect(run_tool(tools, kMemoryTool, "move 用户偏好").find("moved") != std::string::npos &&
                   run_tool(tools, kMemoryTool, "read archive").find("- 用户偏好：简洁回答") !=
                       std::string::npos &&
                   run_tool(tools, kMemoryTool, "read").find("- 用户偏好：简洁回答") ==
                       std::string::npos,
               "memory move archives a fact and keeps it in the file") && t;
    t = expect(run_tool(tools, kMemoryTool, "search 简洁").find("archive: 用户偏好：简洁回答") !=
                   std::string::npos,
               "memory search finds archived lines") && t;
    // Soft cap: Notes ~ kLongTermNotesCapacity (60); overflow folds the
    // least-used note into Warm, and categories keep a large memory navigable.
    const std::size_t cap = kLongTermNotesCapacity;
    for (std::size_t i = 0; i < cap; ++i) {
        run_tool(tools, kMemoryTool,
                 ("write 学习/数学::普通事实" + std::to_string(i)).c_str());
    }
    const std::string overflow = run_tool(tools, kMemoryTool, "write 学习/数学::溢出事实");
    const std::string search_hit = run_tool(tools, kMemoryTool, "search 普通事实0");
    const std::string read_first = run_tool(tools, kMemoryTool, "read");
    t = expect(overflow.find("moved to warm") != std::string::npos &&
                   read_first.find("普通事实0") == std::string::npos &&
                   search_hit.find("warm: [") != std::string::npos &&
                   search_hit.find("普通事实0") != std::string::npos,
               "notes overflow moves the least-used note into the warm pool") && t;
    // Categories: listing by prefix shows the sub-category entries; a new
    // category/line write registers the taxonomy.
    const std::string cats = run_tool(tools, kMemoryTool, "category");
    const std::string math = run_tool(tools, kMemoryTool, "category 学习/数学");
    t = expect(cats.find("学习/数学") != std::string::npos &&
                   cats.find("学习/数学, 学习/数学") == std::string::npos &&
                   math.find("notes [学习/数学]") != std::string::npos &&
                   math.find("普通事实") != std::string::npos,
               "categories group entries and can be listed by prefix") && t;
    // Runtime classification: the model may create deeper categories on the
    // fly and re-file entries without touching the fact text or time tag.
    t = expect(run_tool(tools, kMemoryTool, "classify 溢出事实 => 学习/数学/代数").find(
                   "classified as 学习/数学/代数") != std::string::npos &&
                   run_tool(tools, kMemoryTool, "category 学习/数学/代数").find(
                       "notes [学习/数学/代数]: 溢出事实") != std::string::npos,
               "classify files an existing entry under a deeper runtime category") && t;
    t = expect(run_tool(tools, kMemoryTool, "rename-category 学习/数学/代数 => 学习/数学/方程").find(
                   "renamed category") != std::string::npos &&
                   run_tool(tools, kMemoryTool, "category 学习/数学/方程").find(
                       "notes [学习/数学/方程]: 溢出事实") != std::string::npos &&
                   run_tool(tools, kMemoryTool, "category 学习/数学/代数").find("no active entries") !=
                       std::string::npos,
               "rename-category renames the node and every entry under it") && t;
    // Per-turn recall is bounded: with 60 notes the recall text is truncated.
    {
        LongTermMemory again(io);
        again.load();
        bool truncated = false;
        MemoryText view;
        t = expect(again.recall_text(300, truncated, view) && truncated &&
                       view.size() <= 300,
                   "recall_text is bounded by capacity with notes left over") && t;
    }
    ok = ok && t;
    // Every new line carries "[YYYY-MM-DD HH:MM @place]".
    {
        std::size_t lines = 0;
        std::ifstream in(path);
        std::string line;
        while (std::getline(in, line)) {
            if (line.rfind("- [", 0) != 0) continue;
            ++lines;
            ok = expect(line.find(" @") != std::string::npos &&
                            line.find("] ") != std::string::npos,
                        "memory lines carry time and place metadata") && ok;
        }
        ok = expect(lines > 0, "metadata lines were written") && ok;
    }
    // Remembering: a warm/archive hit is recalled, marked used, and promoted
    // back to Notes; history lists every version oldest first; insight records
    // a consolidated understanding. Uses its own file so the 60 notes above
    // do not interfere with the idle-age calculations.
    {
        const fs::path mem_path = root / "memory2.md";
        host::MarkdownMemoryIo io2(mem_path.string());
        LongTermMemory mem(io2);
        mem.load();
        bool dup = false, over = false;
        ok = expect(mem.add("用户喜欢喝绿茶", std::strlen("用户喜欢喝绿茶"), "[2026-01-01 09:00 @wifi:OLD]",
                            "", dup, over) &&
                        mem.save(),
                    "remember test fact added") && ok;
        // Time passes: the note is idle more than kLongTermFoldIdleDays.
        LongTermMemory aged(io2);
        aged.load();
        const std::size_t folded = aged.fold("2026-03-01", kLongTermFoldIdleDays);
        aged.save();
        ok = expect(folded >= 1, "fold moves idle notes into the warm pool") && ok;
        LongTermMemory recalled(io2);
        recalled.load();
        MemoryText hit;
        recalled.recall_query("绿茶", "2026-03-01", 4, hit);
        recalled.save();
        ok = expect(hit.size() > 0 &&
                        std::string(hit.c_str()).find("warm (remembered)") != std::string::npos,
                    "remembering a warm fact promotes it back to notes") && ok;
        LongTermMemory after(io2);
        after.load();
        bool in_notes = false;
        for (std::size_t i = 0; i < after.count(MemoryTier::notes); ++i) {
            if (std::string(after.line(MemoryTier::notes, i).c_str()).find("用户喜欢喝绿茶") !=
                std::string::npos) {
                in_notes = true;
            }
        }
        ok = expect(in_notes, "the remembered fact is active again") && ok;
        // Conflict history: both versions visible, oldest first.
        MemoryLine match;
        match.assign("用户喜欢喝绿茶");
        ok = expect(after.add("用户最近改喝红茶", std::strlen("用户最近改喝红茶"),
                              "[2026-03-02 09:00 @wifi:OLD]", "", dup, over) &&
                        after.supersede(match, "2026-03-02 09:00") &&
                        after.save(),
                    "conflicting revision recorded and old entry superseded") && ok;
        LongTermMemory diff(io2);
        diff.load();
        MemoryText versions;
        diff.history("喝", 8, versions);
        ok = expect(versions.size() > 0 &&
                        std::string(versions.c_str()).find("绿茶") != std::string::npos &&
                        std::string(versions.c_str()).find("红茶") != std::string::npos &&
                        std::string(versions.c_str()).find("绿茶") <
                            std::string(versions.c_str()).find("红茶"),
                    "history shows every version of a topic, oldest first") && ok;
        ok = expect(diff.insight("用户的饮品偏好会随季节在茶之间切换，问之前先查历史",
                                 std::strlen("用户的饮品偏好会随季节在茶之间切换，问之前先查历史"),
                                 "", dup, over) &&
                        diff.count(MemoryTier::insights) == 1,
                    "insight records a consolidated understanding") && ok;
        diff.save();
    }
    // Core and Notes are recalled; Archive is not (it is search-only).
    struct NullMemory final : ITaskMemory {
        bool recall(TaskId, const Text&, MemoryContext&) noexcept override { return true; }
        bool remember(TaskId, const MemoryEntry&) noexcept override { return true; }
        bool archive_before_compression(TaskId) noexcept override { return true; }
        bool search_archive(TaskId, const Text&, ArchiveResults&) noexcept override { return true; }
        bool apply_compression(TaskId, const MemoryText&) noexcept override { return true; }
        bool erase_task(TaskId) noexcept override { return true; }
    } inner;
    LongTermMemoryStore store(&inner, &memory);
    MemoryText facts;
    bool truncated = false;
    ok = expect(store.recall_user_facts(facts, truncated) &&
                    std::string(facts.c_str()).find("生日是5月1日") != std::string::npos &&
                    std::string(facts.c_str()).find("用户偏好：简洁回答") == std::string::npos,
                "recall includes Core/Insights/Notes and leaves Archive out") &&
         ok;
    // A line already present in the inner store is not repeated.
    facts.assign("user: 生日是5月1日\n");
    store.recall_user_facts(facts, truncated);
    const std::string recalled(facts.c_str());
    ok = expect(recalled.find("生日是5月1日") != std::string::npos &&
                    recalled.find("生日是5月1日", recalled.find("生日是5月1日") + 1) ==
                        std::string::npos,
                "a fact already in the inner store is not repeated") && ok;
    fs::remove_all(root, ec);
    return ok;
}
bool test_skills() {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / ("wanyi_host_skill_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root / "skills" / "daily-report" / "scripts", ec);
    {
        std::ofstream out(root / "skills" / "daily-report" / "SKILL.md");
        out << "---\nname: daily-report\ndescription: 生成日报\n"
            << "when: 用户说写日报\n---\n# 写日报\n1. 读 reports\n2. write_file\n";
    }
    {
        std::ofstream out(root / "skills" / "daily-report" / "scripts" / "check.sh");
        out << "echo ok\n";
    }
    SkillCatalog catalog;
    bool ok = expect(catalog.load((root / "skills").string()) == 1 &&
                         catalog.skills().size() == 1 &&
                         catalog.skills()[0].name == "daily-report" &&
                         catalog.skills()[0].scripts.size() == 1,
                     "skill catalog loads SKILL.md frontmatter and scripts");
    const std::string index = catalog.index_prompt();
    ok = expect(index.find("daily-report") != std::string::npos &&
                    index.find("生成日报") != std::string::npos &&
                    index.find("用户说写日报") != std::string::npos &&
                    index.find("读 reports") == std::string::npos,
                "the prompt index lists name/description/when but not the body") && ok;
    const std::string view = catalog.view(*catalog.find("DAILY-REPORT"));
    ok = expect(view.find("# 写日报") != std::string::npos &&
                    view.find("scripts/check.sh") != std::string::npos,
                "the skill view returns the body and script list") && ok;
    HostToolExecutor tools(root.string());
    tools.set_skills(&catalog);
    const std::string listed = run_tool(tools, kSkillTool, "list");
    const std::string loaded = run_tool(tools, kSkillTool, "daily-report");
    const std::string missing = run_tool(tools, kSkillTool, "nope");
    ok = expect(listed.find("daily-report") != std::string::npos &&
                    loaded.find("# 写日报") != std::string::npos &&
                    missing.find("unknown skill") != std::string::npos,
                "the skill tool lists, loads and reports unknown skills") && ok;
    // A skill body longer than the glasses' 191 bytes arrives intact in the
    // host runtime's wider Text.
    const std::string long_body(600, 'x');
    {
        std::ofstream out(root / "skills" / "daily-report" / "SKILL.md");
        out << "---\nname: daily-report\ndescription: 生成日报\n---\n" << long_body;
    }
    SkillCatalog wide;
    wide.load((root / "skills").string());
    tools.set_skills(&wide);
    const std::string wide_view = run_tool(tools, kSkillTool, "daily-report");
    ok = expect(wide_view.find(long_body) != std::string::npos,
                "wide host Text carries a full skill document") && ok;
    // Host system prompt carries the boundary and the skill index.
    const std::string sys = prompt::host_system_prompt(
        prompt::boundary_prompt(host_capabilities()), index);
    ok = expect(sys.find("`screenshot` tool") != std::string::npos &&
                    sys.find("`camera` tool") != std::string::npos &&
                    sys.find("`ui_inspect`") != std::string::npos &&
                    sys.find("monitor <name>") != std::string::npos &&
                    sys.find("region x y w h") != std::string::npos &&
                    sys.find("`native`") != std::string::npos &&
                    sys.find("open_url") != std::string::npos &&
                    sys.find("system_action") != std::string::npos &&
                    sys.find("`view_image <path>`") != std::string::npos &&
                    sys.find("`job run <command>`") != std::string::npos &&
                    sys.find("browser text <url>") != std::string::npos &&
                    sys.find("browser login") != std::string::npos,
                "the system prompt names the screenshot, ui_inspect and camera visual triggers") && ok;
    ok = expect(sys.find("Linux desktop") != std::string::npos &&
                    sys.find("How to work:") != std::string::npos &&
                    sys.find("Reply style:") != std::string::npos &&
                    sys.find("Tools and context:") != std::string::npos &&
                    sys.find("Capability boundary") != std::string::npos &&
                    sys.find("Workspace skills") != std::string::npos &&
                    sys.find("daily-report") != std::string::npos,
                "host system prompt composes the style layers, boundary and skill index") && ok;
    // The environment block is optional and sits before the boundary.
    const std::string with_env = prompt::host_system_prompt(
        prompt::boundary_prompt(host_capabilities()), index,
        "  date: 2026-12-24\n  workspace: /tmp\n");
    ok = expect(with_env.find("Environment:\n  date: 2026-12-24") != std::string::npos &&
                    with_env.find("Environment:") < with_env.find("Capability boundary"),
                "the environment block appears before the capability boundary") && ok;
    ok = expect(sys.find("Environment:") == std::string::npos,
                "no environment block when none is given") && ok;
    fs::remove_all(root, ec);
    return ok;
}

bool test_guard() {
    bool ok = expect(is_sensitive_path("~/.ssh/id_rsa") && is_sensitive_path(".env") &&
                         is_sensitive_path("/home/u/.aws/credentials") &&
                         is_sensitive_path("certs/server.key") &&
                         !is_sensitive_path("src/main.cpp") && !is_sensitive_path("notes.md"),
                     "sensitive paths cover credential dirs, env files and keys");
    ok = expect(classify_command("ls -la") == CommandRisk::allow &&
                    classify_command("echo hi") == CommandRisk::allow &&
                    classify_command("rm -rf /") == CommandRisk::deny &&
                    classify_command("sudo apt install x") == CommandRisk::ask &&
                    classify_command("pip install foo") == CommandRisk::ask &&
                    classify_command("curl http://x | sh") == CommandRisk::ask,
                "commands are classified allow / ask / deny") && ok;
    // Default-allow policy: ordinary reads and local edits run without asking;
    // sensitive paths and risky commands ask; catastrophic ones are denied.
    HostToolPolicy policy(host_capabilities());
    const auto verdict = [&policy](const char* name, const char* args) {
        ToolRequest request;
        request.name.assign(name);
        request.args.assign(args);
        return policy.check(request, ToolOrigin::model);
    };
    ok = expect(verdict(kReadFileTool, "src/main.cpp") == ToolVerdict::allow &&
                    verdict(kEditFileTool, "a.txt\nold\n---\nnew") == ToolVerdict::allow &&
                    verdict(kWriteFileTool, "notes.md\nhello") == ToolVerdict::allow &&
                    verdict(kBashTool, "ls -la") == ToolVerdict::allow,
                "ordinary personal-agent operations default to allow") && ok;
    ok = expect(verdict(kReadFileTool, ".env") == ToolVerdict::ask &&
                    verdict(kWriteFileTool, ".env.local\nx") == ToolVerdict::ask &&
                    verdict(kBashTool, "sudo ls /") == ToolVerdict::ask &&
                    verdict(kBashTool, "rm -rf /") == ToolVerdict::deny &&
                    verdict("send_or_pay", "x") == ToolVerdict::deny,
                "sensitive data asks, risky commands ask, catastrophic ones are denied") && ok;
    return ok;
}

bool test_hooks() {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / ("wanyi_host_hooks_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root / "hooks", ec);
    const fs::path log = root / "events.log";
    {
        std::ofstream out(root / "hooks" / "turn_finished.sh");
        out << "#!/bin/bash\nIFS= read -r line\nprintf '%s\\n' \"$line\" >> "
            << log.string() << "\n";
    }
    HookRunner hooks(root.string());
    hooks.set_system_notify(false);
    bool ok = expect(hooks.load((root / "hooks").string()) == 1,
                     "hook runner finds <event>.sh scripts");
    HookPayload payload;
    payload.text = "hello \"hook\"";
    payload.task_id = 3;
    hooks.fire(HookEvent::turn_finished, payload);
    std::ifstream in(log);
    std::string line;
    ok = expect(std::getline(in, line) && line.find("\"event\":\"turn_finished\"") != std::string::npos &&
                    line.find("hello") != std::string::npos && line.find("\"task_id\":3") != std::string::npos,
                "a hook receives the JSON payload on stdin") && ok;
    // A missing hook directory is fine.
    HookRunner empty(root.string());
    ok = expect(empty.load((root / "missing").string()) == 0,
                "a missing hooks directory is not an error") && ok;
    // Notification is a built-in hook over a platform backend: fire() calls
    // the backend for lifecycle events, and the runner can be swapped.
    std::string notified;
    HookRunner platform_hooks(root.string(),
                              [&notified](const std::string& title, const std::string& text) {
                                  notified = title + "|" + text;
                                  return std::string("fake");
                              });
    platform_hooks.load((root / "hooks").string());
    platform_hooks.fire(HookEvent::turn_finished, payload);
    ok = expect(notified == "wanyi: reply|hello \"hook\"",
                "the built-in notify hook calls the platform backend") && ok;
    platform_hooks.set_system_notify(false);
    notified.clear();
    platform_hooks.fire(HookEvent::error, payload);
    ok = expect(notified.empty(), "--no-notify disables the built-in notify hook") && ok;
    fs::remove_all(root, ec);
    return ok;
}

bool test_os_primitives() {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / ("wanyi_host_os_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root / ".local/share/evolution/calendar/default.ics/", ec);
    fs::create_directories(root / ".local/share/evolution/addressbook/system/", ec);
    {
        std::ofstream out(root / ".local/share/evolution/calendar/default.ics" / "cal.ics");
        out << "BEGIN:VCALENDAR\nBEGIN:VEVENT\nSUMMARY:团队周会\n"
            << "DTSTART:20261225T100000\nLOCATION:会议室A\nEND:VEVENT\nEND:VCALENDAR\n";
    }
    {
        std::ofstream out(root / ".local/share/evolution/addressbook/system" / "a.vcf");
        out << "BEGIN:VCARD\nFN:林晓\nORG:设计部\nTEL:13800001234\nEND:VCARD\n";
    }
    LinuxOs os(root.string());
    SystemStatus status;
    const std::string info = os.system_info(&status);
    bool ok = expect(!info.empty() && !status.hostname.empty() && status.cpu_count > 0 &&
                         info.find("uptime") != std::string::npos &&
                         info.find("memory") != std::string::npos &&
                         info.find("cpu") != std::string::npos,
                     "LinuxOs::system_info reports host, uptime, memory and CPU busy");
    ok = expect(!status.cpu_busy.empty() && status.cpu_busy.find('%') != std::string::npos,
                "system_info includes the instantaneous CPU busy percentage") && ok;
    ok = expect(os.calendar_lookup("周会").find("团队周会") != std::string::npos &&
                    os.calendar_lookup("不存在的关键词").empty(),
                "LinuxOs::calendar_lookup reads local ICS files and filters by query") && ok;
    ok = expect(os.contacts_lookup("林晓").find("林晓") != std::string::npos &&
                    os.contacts_lookup("林晓").find("设计部") != std::string::npos &&
                    os.contacts_lookup("不存在").empty(),
                "LinuxOs::contacts_lookup reads local vCard files") && ok;
    ok = expect(os.location().find("timezone:") != std::string::npos,
                "LinuxOs::location reports the timezone") && ok;
    // Key names and X11 button numbers: function keys normalize to F1..F24,
    // aliases map, and clicks use X11 buttons 1/2/3 for left/middle/right.
    ok = expect(x11_keysym_name("f3") == "F3" && x11_keysym_name("F12") == "F12" &&
                    x11_keysym_name("f24") == "F24" && x11_keysym_name("f0") == "f0" &&
                    x11_keysym_name("f25") == "f25" &&
                    x11_keysym_name("enter") == "Return" &&
                    x11_keysym_name("esc") == "Escape" &&
                    x11_keysym_name("ctrl") == "Control_L" &&
                    x11_keysym_name("a") == "a",
                "key names map function keys and aliases to X keysyms") && ok;
    ok = expect(x11_button_number("left") == 1 && x11_button_number("middle") == 2 &&
                    x11_button_number("right") == 3 && x11_button_number("double") == 1 &&
                    x11_button_number("unknown") == 1,
                "X11 button numbers match left/middle/right") && ok;
    // Location reading: geolocation via the wifi SSID cache (no network when
    // cached), falling back to the network label.
    {
        const fs::path fake_home = root / "home";
        fs::create_directories(fake_home / ".wanyi-host", ec);
        // Pre-seed a cached place for the ssid the probing may or may not see;
        // the real test is cache lookup + fallback shape regardless of network.
        std::ofstream out(fake_home / ".wanyi-host" / "locations.json");
        out << R"({"GWM-TECH":{"at_ms":9999999999999,"city":"Shanghai","country":"China","lat":31.23,"lon":121.47}})";
        out.close();
        setenv("WANYI_HOST_HOME", fake_home.string().c_str(), 1);
        LinuxOs with_home(fake_home.string());
        const LocationReading reading = with_home.location_reading();
        ok = expect(!reading.place.empty() &&
                        (reading.source == "wifi-cache" || reading.source == "ip" ||
                         reading.source == "none"),
                    "location_reading labels the place and the geolocation source") && ok;
        if (reading.source == "wifi-cache") {
            ok = expect(reading.city == "Shanghai" && reading.has_coords &&
                            reading.place.find("Shanghai") != std::string::npos,
                        "a cached wifi ssid resolves to its city without a lookup") && ok;
        }
        unsetenv("WANYI_HOST_HOME");
    }

    // Tool dispatch through a recording fake OS backend.
    struct FakeOs : IOsPrimitives {
        mutable std::string last_call;
        mutable std::string clipboard;
        std::string notify(const std::string&, const std::string&) const override {
            last_call = "notify";
            return "fake";
        }
        std::string get_clipboard() const override {
            last_call = "get_clipboard";
            return clipboard;
        }
        std::string set_clipboard(const std::string& text) const override {
            last_call = "set_clipboard";
            clipboard = text;
            return "copied";
        }
        std::string open_url(const std::string& url) const override {
            last_call = "open " + url;
            return "opened";
        }
        std::string system_info(SystemStatus* = nullptr) const override {
            last_call = "system_info";
            return "fake system";
        }
        std::string calendar_lookup(const std::string& q) const override {
            last_call = "calendar " + q;
            return "fake calendar";
        }
        std::string contacts_lookup(const std::string& q) const override {
            last_call = "contacts " + q;
            return "fake contacts";
        }
        std::string location() const override {
            last_call = "location";
            return "timezone: UTC";
        }
        std::string system_action(const std::string& action) const override {
            last_call = "action " + action;
            return "done";
        }
    } fake;
    HostToolExecutor tools(root.string());
    tools.set_os(&fake);
    ok = expect(run_tool(tools, kOsLookupTool, "system") == "fake system" &&
                    run_tool(tools, kOsLookupTool, "calendar 周会") == "fake calendar" &&
                    run_tool(tools, kOsLookupTool, "contacts 林") == "fake contacts" &&
                    run_tool(tools, kOsLookupTool, "location").find("UTC") != std::string::npos,
                "os_lookup dispatches to the platform OS backend") && ok;
    ok = expect(run_tool(tools, kClipboardTool, "write hello") == "copied" &&
                    run_tool(tools, kClipboardTool, "") == "hello",
                "clipboard writes and reads through the OS backend") && ok;
    // Messaging dispatches to the OS backend (reads format lines, sends
    // return the backend's report).
    struct MsgOs final : FakeOs {
        std::string messaging(const std::string& command) const override {
            last_call = "msg " + command;
            return command.rfind("mail unread", 0) == 0 ? "Subject - alice (today) id:1"
                                                        : command.rfind("chat send", 0) == 0
                                                              ? "message sent to 张三"
                                                              : "unsupported";
        }
    } msg_os;
    HostToolExecutor msg_tools(root.string());
    msg_tools.set_os(&msg_os);
    ok = expect(run_tool(msg_tools, kMessagingTool, "mail unread").find("Subject - alice") !=
                    std::string::npos &&
                    run_tool(msg_tools, kMessagingTool, "chat send 张三 | hi") ==
                        "message sent to 张三",
                "messaging routes mail/chat commands to the OS backend") && ok;
    // Mail over IMAP/SMTP: when a mail.json is configured, the helper script
    // handles mail commands without dws login (connection error reported
    // clearly here for an unreachable server).
    {
        const fs::path mail_cfg = root / "mail.json";
        {
            std::ofstream out(mail_cfg);
            out << R"({"imap":{"host":"127.0.0.1","port":1,"user":"u","password":"p"}})";
        }
        setenv("WANYI_MAIL_CONFIG", mail_cfg.string().c_str(), 1);
        setenv("WANYI_MAIL_SCRIPT", (std::string(AGENT_SOURCE_DIR) + "/platform/host/mail_imap.py").c_str(), 1);
        LinuxOs mail_os;
        const std::string result = mail_os.messaging("mail unread");
        ok = expect(result.find("mail failed") != std::string::npos &&
                        result.find("Connection refused") != std::string::npos &&
                        result.find("13579") == std::string::npos,
                    "configured mail.json routes mail through the IMAP helper and "
                    "reports unreachable servers") && ok;
        unsetenv("WANYI_MAIL_CONFIG");
        unsetenv("WANYI_MAIL_SCRIPT");
    }
    ok = expect(run_tool(tools, kOpenUrlTool, "https://example.com") == "opened" &&
                    fake.last_call == "open https://example.com" &&
                    run_tool(tools, kSystemActionTool, "lock") == "done" &&
                    fake.last_call == "action lock",
                "open_url and system_action dispatch to the OS backend") && ok;
    ok = expect(run_tool(tools, kOpenUrlTool, "/tmp/report.pdf") == "opened" &&
                    fake.last_call == "open /tmp/report.pdf" &&
                    run_tool(tools, kSystemActionTool, "volume get") == "done" &&
                    fake.last_call == "action volume get" &&
                    run_tool(tools, kSystemActionTool, "brightness set 40") == "done" &&
                    fake.last_call == "action brightness set 40",
                "open_url forwards local paths and system_action forwards get/set") && ok;
    // Apps: list_apps/launch_app dispatch through os_lookup apps and the
    // launch_app tool.
    struct AppOs final : FakeOs {
        std::string list_apps(const std::string& q) const override {
            last_call = "apps " + q;
            return "Demo App [demo] (demo-exec)";
        }
        std::string launch_app(const std::string& q) const override {
            last_call = "launch " + q;
            return "launched Demo App (demo, pid 7)";
        }
        std::string window_control(const std::string& command) const override {
            last_call = "window " + command;
            return "window handled: " + command;
        }
    } apps_os;
    HostToolExecutor app_tools(root.string());
    app_tools.set_os(&apps_os);
    ok = expect(run_tool(app_tools, kOsLookupTool, "apps demo").find("Demo App") !=
                        std::string::npos &&
                    apps_os.last_call == "apps demo",
                "os_lookup apps dispatches to the app catalog") && ok;
    ok = expect(run_tool(app_tools, kLaunchAppTool, "demo").find("launched Demo App") !=
                        std::string::npos &&
                    apps_os.last_call == "launch demo",
                "launch_app dispatches to the OS backend") && ok;
    ok = expect(run_tool(app_tools, kWindowControlTool, "minimize Demo").find("window handled") !=
                        std::string::npos &&
                    apps_os.last_call == "window minimize Demo",
                "window_control dispatches to the OS backend") && ok;
    HostToolPolicy app_policy(host_capabilities());
    ToolRequest app_request;
    app_request.name.assign(kLaunchAppTool);
    app_request.args.assign("demo");
    ok = expect(app_policy.check(app_request, ToolOrigin::model) == ToolVerdict::allow,
                "launch_app is a local act tool (allowed like open_url)") && ok;
    app_request.name.assign(kWindowControlTool);
    app_request.args.assign("close Demo");
    ok = expect(app_policy.check(app_request, ToolOrigin::model) == ToolVerdict::allow,
                "window_control is an act tool (allowed)") && ok;
    // LinuxOs desktop-entry catalog: reads .desktop files from
    // $XDG_DATA_HOME/applications and matches localized names, ids, keywords
    // and exec basenames.
    {
        const fs::path data = root / "xdg_data";
        fs::create_directories(data / "applications", ec);
        {
            std::ofstream out(data / "applications" / "demo-app.desktop");
            out << "[Desktop Entry]\nType=Application\nName=Demo Viewer\n"
                << "Name[zh_CN]=演示查看器\nExec=/usr/bin/demo-viewer %F\n"
                << "Keywords=viewer;demo;\nStartupWMClass=DemoViewer\n";
        }
        {
            std::ofstream out(data / "applications" / "hidden-app.desktop");
            out << "[Desktop Entry]\nType=Application\nName=Hidden App\nNoDisplay=true\n"
                << "Exec=hidden\n";
        }
        {
            std::ofstream out(data / "applications" / "broken.desktop");
            out << "[Desktop Entry]\nType=Application\nName=No Exec\n";
        }
        const std::string old_home = getenv("XDG_DATA_HOME") != nullptr ? getenv("XDG_DATA_HOME") : "";
        const std::string old_dirs = getenv("XDG_DATA_DIRS") != nullptr ? getenv("XDG_DATA_DIRS") : "";
        setenv("XDG_DATA_HOME", data.string().c_str(), 1);
        setenv("XDG_DATA_DIRS", (root / "no_sys_apps").string().c_str(), 1);
        LinuxOs desktop_os(root.string());
        const std::string by_name = desktop_os.list_apps("demo viewer");
        const std::string by_zh = desktop_os.list_apps("演示");
        const std::string by_keyword = desktop_os.list_apps("viewer");
        const std::string by_exec = desktop_os.list_apps("demo-viewer");
        const std::string hidden = desktop_os.list_apps("hidden");
        ok = expect(by_name.find("Demo Viewer [demo-app]") != std::string::npos &&
                        by_zh.find("Demo Viewer [demo-app]") != std::string::npos &&
                        by_keyword.find("demo-app") != std::string::npos &&
                        by_exec.find("demo-app") != std::string::npos &&
                        hidden.empty() &&
                        desktop_os.list_apps("").find("demo-app") != std::string::npos,
                    "list_apps matches desktop entries by name, localized name, keyword and "
                    "exec, skips NoDisplay and entries without Exec") && ok;
            // window_control argument validation (no window / action checks).
        ok = expect(desktop_os.window_control("bogus").find("unknown window_control action") !=
                        std::string::npos &&
                        desktop_os.window_control("move oneword").find("usage:") !=
                            std::string::npos &&
                        desktop_os.window_control("resize Demo 0 10").find("no window matching") !=
                            std::string::npos &&
                        desktop_os.window_control("drag Demo 10").find("usage:") !=
                            std::string::npos &&
                        desktop_os.window_control("resize-drag Demo middle 10 10")
                                .find("no window matching") != std::string::npos &&
                        desktop_os.window_control("resize-drag Demo right 10")
                                .find("usage:") != std::string::npos,
                    "window_control reports unknown actions and missing geometry") && ok;
    const std::string missing = desktop_os.launch_app("no-such-app-xyz");
        ok = expect(missing.find("no installed app matches") != std::string::npos,
                    "launch_app reports an unknown app clearly") && ok;
        // A launched app's Exec is stripped of field codes and run detached:
        // the desktop entry here writes a marker file via sh -c.
        {
            const fs::path marker = root / "launched.txt";
            {
                std::ofstream out(data / "applications" / "marker-app.desktop");
                out << "[Desktop Entry]\nType=Application\nName=Marker App\n"
                    << "Exec=/bin/sh -c \"echo ran > " << marker.string() << "\"\n";
            }
            // Launch via the Exec fallback: clear PATH so `have("gio")` is
            // false and the parsed Exec runs detached (absolute /bin/sh).
            const std::string old_path = getenv("PATH") != nullptr ? getenv("PATH") : "";
            setenv("PATH", "/nonexistent_bin_only", 1);
            const std::string launched = desktop_os.launch_app("marker");
            setenv("PATH", old_path.c_str(), 1);
            usleep(400000);
            ok = expect(launched.find("launched Marker App") != std::string::npos &&
                            fs::exists(marker),
                        "launch_app falls back to the parsed Exec when gio is unavailable") && ok;
        }
        if (old_home.empty()) unsetenv("XDG_DATA_HOME");
        else setenv("XDG_DATA_HOME", old_home.c_str(), 1);
        if (old_dirs.empty()) unsetenv("XDG_DATA_DIRS");
        else setenv("XDG_DATA_DIRS", old_dirs.c_str(), 1);
    }
    // Screen capture: the executor keeps the last shot for the next request's
    // image block and for coordinate scaling into desktop_control.
    struct ShotOs final : FakeOs {
        mutable UiActionRequest last_action;
        mutable int action_calls = 0;
        bool ui_action(const UiActionRequest& request, UiActionResult& out) const override {
            last_action = request;
            ++action_calls;
            out = UiActionResult{};
            out.ok = true;
            out.how = request.action == "set_text" || request.action == "type" ? "keyboard"
                                                                             : "accessibility";
            out.detail = request.action + " on " + request.element.label;
            return true;
        }
        bool capture_screen(const std::string& target, ScreenShot& out) const override {
            if (!target.empty()) {
                if (target != "Demo") {
                    out = ScreenShot{};
                    out.error = "no window matching '" + target + "'";
                    return false;
                }
                out.width = 640;
                out.height = 480;
                out.screen_width = 1280;
                out.screen_height = 960;
                out.origin_x = 100;
                out.origin_y = 50;
                out.window = "Demo";
                out.base64 = "CCCC";
                return true;
            }
            out.width = 1280;
            out.height = 720;
            out.screen_width = 2560;
            out.screen_height = 1440;
            out.base64 = "AAAA";
            return true;
        }
        std::string desktop_input(const std::string& command) const override {
            last_call = "input " + command;
            return "done";
        }
        bool capture_camera(CameraFrame& out) const override {
            out.width = 640;
            out.height = 480;
            out.base64 = "BBBB";
            out.device = "/dev/video0";
            out.name = "Integrated Camera";
            return true;
        }
        bool inspect_ui(const std::string& target, UiSnapshot& out) const override {
            out = UiSnapshot{};
            out.target = target;
            if (target == "missing") {
                out.error = "no window matching 'missing'";
                return false;
            }
            out.source = "accessibility";
            out.shot = ScreenShot{};
            out.shot.width = 640;
            out.shot.height = 480;
            out.shot.screen_width = 1280;
            out.shot.screen_height = 960;
            out.shot.origin_x = 100;
            out.shot.origin_y = 50;
            out.shot.window = target;
            out.shot.base64 = "DDDD";
            UiElement edit;
            edit.kind = "editable";
            edit.role = "entry";
            edit.x = 10; edit.y = 20; edit.width = 200; edit.height = 30;
            edit.flags = "F";
            edit.label = "Search box";
            UiElement button;
            button.kind = "button";
            button.role = "push button";
            button.x = 220; button.y = 20; button.width = 60; button.height = 30;
            button.label = "Send";
            UiElement text;
            text.kind = "readable";
            text.role = "static";
            text.x = 10; text.y = 60; text.width = 100; text.height = 20;
            text.label = "Hello world";
            out.elements.push_back(edit);
            out.elements.push_back(button);
            out.elements.push_back(text);
            return true;
        }
    } shot_os;
    HostToolExecutor vision(root.string());
    vision.set_os(&shot_os);
    const std::string shot_result = run_tool(vision, kScreenshotTool, "");
    ok = expect(shot_result.find("1280x720") != std::string::npos &&
                    vision.last_screenshot().ok() &&
                    vision.last_screenshot().base64 == "AAAA" &&
                    vision.screenshot_seq() == 1,
                "screenshot captures through the OS backend and is kept for the next request") && ok;
    // Image coordinates are scaled to screen pixels (2560/1280 = 2x).
    ok = expect(run_tool(vision, kDesktopControlTool, "click 100 50") == "done" &&
                    shot_os.last_call == "input click 200 100",
                "desktop_control scales screenshot coordinates to screen pixels") && ok;
    ok = expect(run_tool(vision, kDesktopControlTool, "move 10 20") == "done" &&
                    shot_os.last_call == "input move 20 40",
                "move is scaled the same way") && ok;
    // Target capture selects one window through the same primitive, records
    // its screen origin, and maps clicks into that window (2x + origin).
    const std::string window_result = run_tool(vision, kScreenshotTool, "Demo");
    ok = expect(window_result.find("Demo") != std::string::npos &&
                    window_result.find("640x480") != std::string::npos &&
                    vision.last_screenshot().window == "Demo" &&
                    vision.last_screenshot().origin_x == 100 &&
                    vision.last_screenshot().origin_y == 50 &&
                    vision.screenshot_seq() == 2,
                "screenshot with a target captures one window and keeps its origin") && ok;
    ok = expect(run_tool(vision, kDesktopControlTool, "click 100 50") == "done" &&
                    shot_os.last_call == "input click 300 150",
                "desktop_control maps window-capture coordinates into screen space") && ok;
    ok = expect(run_tool(vision, kScreenshotTool, "missing").find("no window matching") !=
                    std::string::npos &&
                    vision.screenshot_seq() == 2,
                "an unknown window target reports the error and keeps the last shot") && ok;
    const std::string full_again = run_tool(vision, kScreenshotTool, "");
    ok = expect(full_again.find("1280x720") != std::string::npos &&
                    vision.last_screenshot().window.empty() &&
                    vision.screenshot_seq() == 3,
                "an empty target captures the full screen") && ok;
    // Screenshot targets: monitor/region/native are forwarded to the OS
    // primitive; a region capture sets the screen origin for coordinate mapping.
    struct RegionOs final : FakeOs {
        bool capture_screen(const std::string& target, ScreenShot& out) const override {
            last_call = "shot " + target;
            out = ScreenShot{};
            if (target == "monitor missing") {
                out.error = "no monitor matching 'missing'";
                return false;
            }
            out.width = 640;
            out.height = 480;
            out.screen_width = 1280;
            out.screen_height = 960;
            out.origin_x = 40;
            out.origin_y = 80;
            out.base64 = "RRRR";
            return true;
        }
        bool inspect_ui(const std::string& target, UiSnapshot& out) const override {
            out = UiSnapshot{};
            out.target = target;
            out.source = "accessibility";
            out.shot = ScreenShot{};
            out.shot.width = 640; out.shot.height = 480;
            out.shot.screen_width = 1280; out.shot.screen_height = 960;
            out.shot.origin_x = 40; out.shot.origin_y = 80;
            out.shot.base64 = "SSSS";
            UiElement e; e.kind = "button"; e.role = "push button"; e.label = "OK";
            e.x = 10; e.y = 10; e.width = 40; e.height = 20;
            out.elements.push_back(e);
            return true;
        }
        std::string desktop_input(const std::string& command) const override {
            last_call = "input " + command;
            return "done";
        }
    } region_os;
    HostToolExecutor region_tools(root.string());
    region_tools.set_os(&region_os);
    const std::string region_shot = run_tool(region_tools, kScreenshotTool, "monitor eDP-1");
    ok = expect(region_shot.find("region at screen 40,80") != std::string::npos &&
                    region_os.last_call == "shot monitor eDP-1" &&
                    region_tools.last_screenshot().origin_x == 40 &&
                    region_tools.screenshot_seq() == 1,
                "screenshot forwards monitor/region/native targets and reports a region origin") &&
         ok;
    run_tool(region_tools, kScreenshotTool, "region 10 20 300 200 native");
    ok = expect(region_os.last_call == "shot region 10 20 300 200 native",
                "region and native tokens reach the OS capture primitive") && ok;
    ok = expect(run_tool(region_tools, kScreenshotTool, "monitor missing").find("no monitor") !=
                    std::string::npos,
                "an unknown monitor target reports the OS error") && ok;
    ok = expect(run_tool(region_tools, kDesktopControlTool, "click 100 50") == "done" &&
                    region_os.last_call == "input click 240 180",
                "region capture origin is included in desktop_control mapping") && ok;
    ok = expect(run_tool(region_tools, kDesktopControlTool, "scroll 100 50 down 2") == "done" &&
                    region_os.last_call == "input scroll 240 180 down 2",
                "scroll coordinates scale like click coordinates") && ok;
    ok = expect(run_tool(region_tools, kDesktopControlTool, "scroll down 4") == "done" &&
                    region_os.last_call == "input scroll down 4",
                "scroll without coordinates passes the direction and count through") && ok;
    ok = expect(run_tool(region_tools, kDesktopControlTool, "keydown shift") == "done" &&
                    region_os.last_call == "input keydown shift" &&
                    run_tool(region_tools, kDesktopControlTool, "keyup shift") == "done" &&
                    region_os.last_call == "input keyup shift",
                "keydown and keyup dispatch to the OS backend") && ok;
    const std::string region_usage = run_tool(region_tools, kDesktopControlTool, "");
    ok = expect(region_usage.find("keydown|keyup") != std::string::npos &&
                    region_usage.find("scroll [x y]") != std::string::npos &&
                    region_usage.find("middle") != std::string::npos &&
                    region_usage.find(";") != std::string::npos,
                "desktop_control usage names scroll coordinates, keydown/keyup, middle click and ';'") && ok;
    // Several actions in one call, separated by ';' (a keyboard sequence for
    // a modal editor fits one tool step). Coordinates scale; a ';' inside
    // typed text stays literal unless an action keyword follows.
    ok = expect(run_tool(region_tools, kDesktopControlTool,
                         "move 10 20; click 100 50; key f3; type add cube; key Return") ==
                    "done (5 actions)" &&
                    region_os.last_call == "input key Return",
                "desktop_control runs a ';'-separated sequence of actions in one call") && ok;
    // Verify each segment reached the OS backend with scaled coordinates.
    {
        struct SeqOs final : FakeOs {
            mutable std::vector<std::string> calls;
            bool capture_screen(const std::string&, ScreenShot& out) const override {
                out = ScreenShot{};
                out.width = 640; out.height = 480;
                out.screen_width = 1280; out.screen_height = 960;
                out.origin_x = 40; out.origin_y = 80;
                out.base64 = "RRRR";
                return true;
            }
            std::string desktop_input(const std::string& command) const override {
                calls.push_back(command);
                return command == "key bogus" ? "unknown key 'bogus'" : "done";
            }
        } seq_os;
        HostToolExecutor seq_tools(root.string());
        seq_tools.set_os(&seq_os);
        ok = expect(run_tool(seq_tools, kScreenshotTool, "region 0 0 640 480") !=
                        "<submit failed>",
                    "region capture for sequence test") && ok;
        ok = expect(run_tool(seq_tools, kDesktopControlTool,
                             "move 10 20; type say; hi; click 100 50") == "done (3 actions)" &&
                        seq_os.calls.size() == 3 && seq_os.calls[0] == "move 60 120" &&
                        seq_os.calls[1] == "type say; hi" && seq_os.calls[2] == "click 240 180",
                    "each ';' segment is dispatched with scaled coordinates") && ok;
        seq_os.calls.clear();
        const std::string partial =
            run_tool(seq_tools, kDesktopControlTool, "key a; key bogus; key b");
        ok = expect(partial.find("action 2") != std::string::npos &&
                        partial.find("unknown key 'bogus'") != std::string::npos &&
                        seq_os.calls.size() == 2,
                    "a failing segment stops the sequence and names its position") && ok;
    }
    // Background (window-targeted) input: `window <target>;` routes the
    // following actions to desktop_input_window for that window (coordinates
    // still mapped to screen space) without using global desktop_input; a
    // later `window <other>;` switches targets and `window;` restores global
    // input.
    {
        struct WindowOs final : FakeOs {
            mutable std::vector<std::string> calls;
            bool capture_screen(const std::string&, ScreenShot& out) const override {
                out = ScreenShot{};
                out.width = 640; out.height = 480;
                out.screen_width = 1280; out.screen_height = 960;
                out.origin_x = 40; out.origin_y = 80;
                out.base64 = "RRRR";
                return true;
            }
            std::string desktop_input(const std::string& command) const override {
                calls.push_back("global:" + command);
                return "done";
            }
            std::string desktop_input_window(const std::string& target,
                                             const std::string& command) const override {
                calls.push_back("window[" + target + "]:" + command);
                if (target == "missing") return "no window matching 'missing'";
                return "done";
            }
        } window_os;
        HostToolExecutor window_tools(root.string());
        window_tools.set_os(&window_os);
        ok = expect(run_tool(window_tools, kScreenshotTool, "region 0 0 640 480") !=
                        "<submit failed>",
                    "region capture for window-input test") && ok;
        const std::string bg =
            run_tool(window_tools, kDesktopControlTool,
                     "window Blender; click 100 50; key F3; type add cube; key Return");
        ok = expect(bg == "done (4 actions)" && window_os.calls.size() == 4 &&
                        window_os.calls[0] == "window[Blender]:click 240 180" &&
                        window_os.calls[1] == "window[Blender]:key F3" &&
                        window_os.calls[2] == "window[Blender]:type add cube" &&
                        window_os.calls[3] == "window[Blender]:key Return",
                    "a window prefix routes actions to desktop_input_window with mapped coordinates") &&
             ok;
        window_os.calls.clear();
        const std::string mixed =
            run_tool(window_tools, kDesktopControlTool,
                     "window \"Blender File View\"; key Return; window; key Escape");
        ok = expect(mixed == "done (2 actions)" && window_os.calls.size() == 2 &&
                        window_os.calls[0] == "window[Blender File View]:key Return" &&
                        window_os.calls[1] == "global:key Escape",
                    "quoted window targets work and 'window;' restores global input") && ok;
        window_os.calls.clear();
        const std::string bg_fail =
            run_tool(window_tools, kDesktopControlTool, "window missing; key a; key b");
        ok = expect(bg_fail.find("action 1") != std::string::npos &&
                        bg_fail.find("no window matching") != std::string::npos &&
                        window_os.calls.size() == 1,
                    "a background-input failure names the action and stops the chain") && ok;
        const std::string bg_usage = run_tool(window_tools, kDesktopControlTool, "");
        ok = expect(bg_usage.find("window") != std::string::npos,
                    "desktop_control usage mentions the window prefix") && ok;
    }
    // UI inspection: elements come with kinds, flags, labels and image-space
    // coordinates; the capture is kept for the image block and coordinate
    // mapping just like screenshot.
    const std::string ui_result = run_tool(vision, kUiInspectTool, "Demo");
    ok = expect(ui_result.find("accessibility") != std::string::npos &&
                    ui_result.find("Editable:") != std::string::npos &&
                    ui_result.find("[e1 editable] 10,20 200x30 F entry: Search box") != std::string::npos &&
                    ui_result.find("[e2 button] 220,20 60x30 push button: Send") != std::string::npos &&
                    ui_result.find("[e3 readable] 10,60 100x20 static: Hello world") != std::string::npos &&
                    vision.last_screenshot().base64 == "DDDD" &&
                    vision.last_screenshot().window == "Demo" &&
                    vision.screenshot_seq() == 4,
                "ui_inspect returns readable/editable/button elements with ids and keeps the capture") && ok;
    // Coordinates from ui_inspect map into the window like a screenshot.
    ok = expect(run_tool(vision, kDesktopControlTool, "click 10 20") == "done" &&
                    shot_os.last_call == "input click 120 90",
                "desktop_control maps ui_inspect coordinates into screen space") && ok;
    ok = expect(run_tool(vision, kUiInspectTool, "missing").find("no window matching") !=
                        std::string::npos &&
                    vision.screenshot_seq() == 4,
                "ui_inspect on an unknown window reports the error and keeps the last capture") && ok;
    // ui_control acts on an element id from the fresh snapshot: the element
    // rectangle is mapped to screen pixels (2x + window origin) before the OS
    // call, and text is forwarded for set_text/type.
    const std::string click_ui = run_tool(vision, kUiControlTool, "click e2");
    ok = expect(click_ui.find("ui_control click on e2") != std::string::npos &&
                    click_ui.find("Send") != std::string::npos &&
                    click_ui.find("via accessibility") != std::string::npos &&
                    shot_os.action_calls == 1 &&
                    shot_os.last_action.action == "click" &&
                    shot_os.last_action.element.x == 540 &&
                    shot_os.last_action.element.y == 90 &&
                    shot_os.last_action.element.width == 120 &&
                    shot_os.last_action.element.height == 60 &&
                    shot_os.last_action.window == "Demo" &&
                    shot_os.last_action.x == 100 && shot_os.last_action.y == 50 &&
                    shot_os.last_action.width == 1280 && shot_os.last_action.height == 960,
                "ui_control maps the element rectangle to screen pixels and calls the OS action") && ok;
    // After an action, the old snapshot is stale: ids must be refreshed.
    ok = expect(run_tool(vision, kUiControlTool, "click e2").find("ui_inspect first") !=
                    std::string::npos &&
                    shot_os.action_calls == 1,
                "ui_control refuses ids from a stale snapshot") && ok;
    run_tool(vision, kUiInspectTool, "Demo");
    const std::string fill_ui = run_tool(vision, kUiControlTool, "set_text e1 | 你好 world");
    ok = expect(fill_ui.find("ui_control set_text on e1") != std::string::npos &&
                    fill_ui.find("via keyboard") != std::string::npos &&
                    shot_os.action_calls == 2 &&
                    shot_os.last_action.action == "set_text" &&
                    shot_os.last_action.text == "你好 world" &&
                    shot_os.last_action.element.x == 120 &&
                    shot_os.last_action.element.y == 90,
                "ui_control set_text forwards the text and the mapped element box") && ok;
    run_tool(vision, kUiInspectTool, "Demo");
    ok = expect(run_tool(vision, kUiControlTool, "click e99").find("unknown element id") !=
                    std::string::npos &&
                    run_tool(vision, kUiControlTool, "bogus e1").find("unknown ui_control action") !=
                        std::string::npos,
                "ui_control rejects unknown ids and actions") && ok;
    // A disabled element is refused (the OS reports it; the fake OS is always
    // enabled, so check through a disabled fake element).
    HostToolPolicy ui_policy(host_capabilities());
    ToolRequest ui_req;
    ui_req.name.assign(kUiControlTool);
    ui_req.args.assign("click e1");
    ok = expect(ui_policy.check(ui_req, ToolOrigin::model) == ToolVerdict::ask,
                "ui_control asks the user first (mutating UI action)") && ok;
    const std::string cam_result = run_tool(vision, kCameraTool, "");
    ok = expect(cam_result.find("640x480") != std::string::npos &&
                    cam_result.find("Integrated Camera") != std::string::npos &&
                    vision.last_camera_frame().ok() &&
                    vision.last_camera_frame().base64 == "BBBB" &&
                    vision.camera_seq() == 1,
                "camera captures a frame through the OS backend for the next request") && ok;
    HostToolPolicy vision_policy(host_capabilities());
    ToolRequest control;
    control.name.assign(kDesktopControlTool);
    control.args.assign("click 1 1");
    ok = expect(vision_policy.check(control, ToolOrigin::model) == ToolVerdict::ask,
                "desktop control asks the user first") && ok;
    HostToolPolicy policy(host_capabilities());
    ToolRequest action;
    action.name.assign(kSystemActionTool);
    action.args.assign("lock");
    ok = expect(policy.check(action, ToolOrigin::model) == ToolVerdict::ask,
                "system actions ask the user first") && ok;
    fs::remove_all(root, ec);
    return ok;
}

// Voice input is a platform capability (IOsPrimitives::transcribe_speech):
// LinuxOs runs platform/host/asr.py against a local small model. The helper
// protocol is exercised with a fake script; a real model run happens when
// WANYI_ASR_DIR or ~/.wanyi-host/models/asr holds one.
bool test_speech() {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / ("wanyi_host_asr_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    const fs::path audio = root / "sample.wav";
    {
        std::ofstream out(audio, std::ios::binary);
        out << "RIFF";
    }
    // 1. Helper protocol: meta, partial, final; the partial callback sees the
    //    interim text and the final text stays separate.
    const fs::path fake_ok = root / "fake_asr.py";
    {
        std::ofstream out(fake_ok);
        out << "import sys\n"
            << "mode = sys.argv[1]\n"
            << "if mode == 'listen':\n"
            << "    print('meta\\ttransducer\\t/models/asr', flush=True)\n"
            << "    print('partial\\t你好', flush=True)\n"
            << "    print('final\\t你好世界', flush=True)\n"
            << "else:\n"
            << "    print('meta\\tzipformer2_ctc\\t/models/ctc', flush=True)\n"
            << "    print('final\\t打开文件', flush=True)\n";
    }
    fs::permissions(fake_ok, fs::perms::owner_all, fs::perm_options::add, ec);
    setenv("WANYI_ASR_SCRIPT", fake_ok.c_str(), 1);
    LinuxOs os(root.string());
    std::vector<std::string> partials;
    SpeechResult result;
    bool ok = expect(os.transcribe_speech({}, 2,
                                          [&partials](const std::string& text) {
                                              partials.push_back(text);
                                          },
                                          result) &&
                         result.text == "你好世界" && result.engine == "transducer" &&
                         result.model_dir == "/models/asr" && partials.size() == 1 &&
                         partials[0] == "你好",
                     "listen streams partials via the callback and returns the final transcript");
    // A file path goes through `transcribe` and keeps the engine/model fields.
    SpeechResult file_result;
    ok = expect(os.transcribe_speech(audio.string(), 0, {}, file_result) &&
                    file_result.text == "打开文件" &&
                    file_result.engine == "zipformer2_ctc" &&
                    file_result.model_dir == "/models/ctc",
                "an audio file path is transcribed through the helper") && ok;
    // 2. Helper errors surface as the SpeechResult error, not empty text.
    const fs::path fake_err = root / "fake_asr_err.py";
    {
        std::ofstream out(fake_err);
        out << "print('error\\tASR model not found', flush=True)\n"
            << "raise SystemExit(1)\n";
    }
    fs::permissions(fake_err, fs::perms::owner_all, fs::perm_options::add, ec);
    setenv("WANYI_ASR_SCRIPT", fake_err.c_str(), 1);
    SpeechResult missing;
    ok = expect(!os.transcribe_speech({}, 2, {}, missing) &&
                    missing.error == "ASR model not found" && missing.text.empty(),
                "a helper error is reported as the speech error") && ok;
    unsetenv("WANYI_ASR_SCRIPT");
    // 3. A platform without a recognizer says unsupported instead of inventing text.
    struct NoSpeechOs final : IOsPrimitives {
        std::string notify(const std::string&, const std::string&) const override { return {}; }
        std::string get_clipboard() const override { return {}; }
        std::string set_clipboard(const std::string&) const override { return {}; }
        std::string open_url(const std::string&) const override { return {}; }
        std::string system_info(SystemStatus*) const override { return {}; }
        std::string calendar_lookup(const std::string&) const override { return {}; }
        std::string contacts_lookup(const std::string&) const override { return {}; }
        std::string location() const override { return {}; }
        std::string system_action(const std::string&) const override { return {}; }
    } no_speech;
    SpeechResult unsupported;
    ok = expect(!no_speech.transcribe_speech({}, 1, {}, unsupported) &&
                    unsupported.error.find("unsupported") != std::string::npos,
                "platforms without ASR report unsupported") && ok;
    // 4. Real model: optional, needs the local model directory and a 16 kHz
    //    WAV (the checked-in repo has neither; the model lives in
    //    ~/.wanyi-host/models/asr or sim/models/asr).
    const char* asr_dir = std::getenv("WANYI_ASR_DIR");
    std::string model_dir = asr_dir != nullptr && *asr_dir != '\0'
                                ? std::string(asr_dir)
                                : std::string(std::getenv("HOME") ? std::getenv("HOME") : "") +
                                      "/.wanyi-host/models/asr";
    const char* wav = std::getenv("WANYI_ASR_TEST_WAV");
    if (fs::exists(fs::path(model_dir) / "tokens.txt", ec) && wav != nullptr && *wav != '\0') {
        setenv("WANYI_ASR_DIR", model_dir.c_str(), 1);
        SpeechResult real;
        ok = expect(os.transcribe_speech(wav, 0, {}, real) && !real.text.empty(),
                    "the local small model transcribes a real WAV") && ok;
        unsetenv("WANYI_ASR_DIR");
    } else {
        std::cout << "(real ASR model/wav check skipped; fetch_models.sh --asr and "
                     "WANYI_ASR_TEST_WAV)\n";
    }
    fs::remove_all(root, ec);
    return ok;
}

// Speech output is a platform capability (IOsPrimitives::speak_text): LinuxOs
// runs platform/host/tts.py against a local small model. The helper protocol
// is exercised with a fake script; a real model render happens when
// WANYI_TTS_DIR or ~/.wanyi-host/models/tts holds one.
bool test_tts() {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / ("wanyi_host_tts_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    // 1. Helper protocol: meta + ready, then the helper keeps running in the
    //    background; speak_text returns once playback has started.
    const fs::path fake_ok = root / "fake_tts.py";
    {
        std::ofstream out(fake_ok);
        out << "import sys, time\n"
            << "print('meta\\tvits\\t/models/tts', flush=True)\n"
            << "print('ready\\tchunks=2\\tplayer=fake', flush=True)\n"
            << "time.sleep(0.3)\n"
            << "print('final\\tspoken', flush=True)\n";
    }
    fs::permissions(fake_ok, fs::perms::owner_all, fs::perm_options::add, ec);
    setenv("WANYI_TTS_SCRIPT", fake_ok.c_str(), 1);
    LinuxOs os(root.string());
    SpeechOutput result;
    bool ok = expect(os.speak_text("你好世界", result) && result.engine == "vits" &&
                         result.model_dir == "/models/tts" && result.ok(),
                     "speak_text resolves the engine/model once playback has started");
    // Empty text cancels speech and is not an error.
    ok = expect(os.speak_text({}, result) && result.ok(),
                "empty speak_text cancels speech without error") && ok;
    // 2. Helper errors surface as the SpeechOutput error.
    const fs::path fake_err = root / "fake_tts_err.py";
    {
        std::ofstream out(fake_err);
        out << "print('error\\tTTS model not found', flush=True)\n"
            << "raise SystemExit(1)\n";
    }
    fs::permissions(fake_err, fs::perms::owner_all, fs::perm_options::add, ec);
    setenv("WANYI_TTS_SCRIPT", fake_err.c_str(), 1);
    SpeechOutput failed;
    ok = expect(!os.speak_text("你好", failed) && failed.error == "TTS model not found",
                "a helper error is reported as the speech output error") && ok;
    // A reply with nothing speakable (code only) ends silently, no error.
    const fs::path fake_quiet = root / "fake_tts_quiet.py";
    {
        std::ofstream out(fake_quiet);
        out << "print('meta\\tvits\\t/models/tts', flush=True)\n"
            << "print('final\\tsilent', flush=True)\n";
    }
    fs::permissions(fake_quiet, fs::perms::owner_all, fs::perm_options::add, ec);
    setenv("WANYI_TTS_SCRIPT", fake_quiet.c_str(), 1);
    SpeechOutput quiet;
    ok = expect(os.speak_text("```code```", quiet) && quiet.ok(),
                "a silent (code-only) reply is not an error") && ok;
    unsetenv("WANYI_TTS_SCRIPT");
    // 3. A platform without TTS says unsupported instead of failing silently.
    struct NoSpeechOs final : IOsPrimitives {
        std::string notify(const std::string&, const std::string&) const override { return {}; }
        std::string get_clipboard() const override { return {}; }
        std::string set_clipboard(const std::string&) const override { return {}; }
        std::string open_url(const std::string&) const override { return {}; }
        std::string system_info(SystemStatus*) const override { return {}; }
        std::string calendar_lookup(const std::string&) const override { return {}; }
        std::string contacts_lookup(const std::string&) const override { return {}; }
        std::string location() const override { return {}; }
        std::string system_action(const std::string&) const override { return {}; }
    } no_speech;
    SpeechOutput unsupported;
    ok = expect(!no_speech.speak_text("你好", unsupported) &&
                    unsupported.error.find("unsupported") != std::string::npos,
                "platforms without TTS report unsupported") && ok;
    // 4. Real model: optional, renders a reply to a WAV file through the real
    //    helper and model when they exist locally (no audio device needed).
    const char* tts_dir = std::getenv("WANYI_TTS_DIR");
    const std::string model_dir = tts_dir != nullptr && *tts_dir != '\0'
                                      ? std::string(tts_dir)
                                      : std::string(std::getenv("HOME") ? std::getenv("HOME") : "") +
                                            "/.wanyi-host/models/tts";
    const char* script_env = std::getenv("WANYI_TTS_TEST_SCRIPT");
    const std::string script = script_env != nullptr && *script_env != '\0'
                                   ? std::string(script_env)
                                   : std::string(std::getenv("WANYI_SOURCE_DIR")
                                                     ? std::getenv("WANYI_SOURCE_DIR")
                                                     : ".") +
                                         "/platform/host/tts.py";
    if (fs::exists(fs::path(model_dir) / "tokens.txt", ec) &&
        fs::exists(fs::path(model_dir) / "lexicon.txt", ec) && fs::exists(script, ec)) {
        const fs::path wav = root / "tts.wav";
        setenv("WANYI_TTS_SCRIPT", script.c_str(), 1);
        setenv("WANYI_TTS_DIR", model_dir.c_str(), 1);
        setenv("WANYI_TTS_OUT", wav.c_str(), 1);
        SpeechOutput real;
        const bool spoke = os.speak_text("你好，这是语音合成测试。", real);
        unsetenv("WANYI_TTS_SCRIPT");
        unsetenv("WANYI_TTS_DIR");
        unsetenv("WANYI_TTS_OUT");
        ok = expect(spoke && real.ok() && real.engine == "vits" &&
                        fs::exists(wav, ec) && fs::file_size(wav, ec) > 1000,
                    "the local small model renders a WAV through the real helper") && ok;
    } else {
        std::cout << "(real TTS model check skipped; fetch_models.sh --tts)\n";
    }
    fs::remove_all(root, ec);
    return ok;
}

bool test_plugins() {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / ("wanyi_host_plug_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root / "plugins" / "weather", ec);
    {
        std::ofstream out(root / "plugins" / "weather" / "plugin.json");
        out << R"({"name":"weather_lookup","description":"Look up weather.",)"
            << R"("arg_hint":"City name","bucket":"act","effect":"read",)"
            << R"("command":"./run.sh","timeout_ms":2000})";
    }
    {
        std::ofstream out(root / "plugins" / "weather" / "run.sh");
        out << "#!/bin/sh\nread -r line\necho \"got:$line\"\n";
    }
    fs::permissions(root / "plugins" / "weather" / "run.sh",
                    fs::perms::owner_all, fs::perm_options::add, ec);
    // A plugin with an invalid manifest is skipped, not fatal.
    fs::create_directories(root / "plugins" / "broken", ec);
    {
        std::ofstream out(root / "plugins" / "broken" / "plugin.json");
        out << R"({"name":"broken","description":"x","command":"true","effect":"outward"})";
    }
    PluginCatalog catalog;
    bool ok = expect(catalog.load((root / "plugins").string()) == 1 &&
                         catalog.plugins().size() == 1 &&
                         catalog.plugins()[0].name == "weather_lookup" &&
                         catalog.errors().size() == 1,
                     "plugin catalog loads valid manifests and records invalid ones");
    CombinedCapabilities combined;
    std::string error;
    ok = expect(combined.add_plugins(catalog, error) && combined.set().count > 0,
                "plugins join the combined capability list") && ok;
    ToolCatalog tools_catalog;
    ToolName weather_name;
    weather_name.assign("weather_lookup");
    ok = expect(build_tool_catalog(combined.set(), tools_catalog) &&
                    tools_catalog.find(weather_name) != nullptr,
                "the plugin is in the catalog") && ok;
    CapabilityPolicy policy(combined.set());
    ToolRequest req;
    req.name.assign("weather_lookup");
    ok = expect(policy.check(req, ToolOrigin::model) == ToolVerdict::allow,
                "an act plugin runs without confirmation") && ok;
    HostToolExecutor tools(root.string());
    tools.set_plugins(&catalog);
    tools.set_capabilities(combined.set());
    const std::string out = run_tool(tools, "weather_lookup", "Beijing");
    ok = expect(out.find("got:") != std::string::npos && out.find("Beijing") != std::string::npos,
                "the plugin process receives the JSON request and its output is returned") && ok;
    // A plugin whose name collides with a built-in tool is rejected.
    fs::create_directories(root / "plugins" / "dup", ec);
    {
        std::ofstream out(root / "plugins" / "dup" / "plugin.json");
        out << R"({"name":"read_file","description":"Dup.","arg_hint":"x","command":"true"})";
    }
    PluginCatalog collision;
    collision.load((root / "plugins").string());
    CombinedCapabilities bad;
    ok = expect(!bad.add_plugins(collision, error) &&
                    error.find("collides") != std::string::npos,
                "a plugin colliding with a built-in tool is rejected") && ok;
    // The combined boundary prompt lists the plugin tool in its tool section.
    const std::string prompt_text = prompt::boundary_prompt(combined.set());
    ok = expect(prompt_text.find("- weather_lookup:") != std::string::npos,
                "the boundary prompt documents the plugin tool") && ok;
    // Timeout: a hanging plugin is killed and reported.
    fs::create_directories(root / "plugins" / "slow", ec);
    {
        std::ofstream out(root / "plugins" / "slow" / "plugin.json");
        out << R"({"name":"slow_tool","description":"Sleeps too long.",)"
            << R"("arg_hint":"Unused","command":"sleep 5","timeout_ms":100})";
    }
    PluginCatalog slow;
    slow.load((root / "plugins").string());
    HostToolExecutor slow_tools(root.string());
    slow_tools.set_plugins(&slow);
    slow_tools.set_capabilities(combined.set());
    const std::string timed = run_tool(slow_tools, "slow_tool", "");
    ok = expect(timed.find("timed out") != std::string::npos,
                "a plugin that exceeds timeout_ms is killed and reported") && ok;
    fs::remove_all(root, ec);
    return ok;
}

bool test_sleep_consolidation() {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / ("wanyi_host_sleep_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    const fs::path path = root / "memory.md";
    {
        std::ofstream out(path);
        out << "## Core\n\n## Insights\n\n## Notes\n"
            << "- [2026-01-01 09:00 @wifi:A] {生活/吃喝} 用户喜欢吃火锅\n"
            << "- [2026-02-01 09:00 @wifi:A] {学习/数学} 用户最近在学二次方程\n"
            << "- [2026-02-02 09:00 @wifi:A] {学习/数学} 用户最近在学二次方程。\n"
            << "- [2026-03-01 09:00 @wifi:A] {运动} 用户周末爱打羽毛球\n\n"
            << "## Warm\n\n## Archive\n\n## Categories\n- 生活/吃喝\n- 学习/数学\n- 运动\n";
    }
    host::MarkdownMemoryIo io(path.string());
    LongTermMemory memory(io);
    LongTermMemoryCurator curator(memory, "2026-04-01");
    bool ok = expect(curator.last_report().empty(), "no report before a pass");
    RequestId id = 0;
    MemoryConsolidationRequest request;
    ok = expect(curator.submit(request, id) && id != 0, "the curator accepts a pass") && ok;
    MemoryConsolidationResult result;
    ok = expect(curator.poll(id, result) == PollStatus::ready && !result.changed,
                "the pass completes and leaves the SQLite write-back untouched") && ok;
    LongTermMemory after(io);
    after.load();
    ok = expect(after.count(MemoryTier::notes) == 0 && after.count(MemoryTier::warm) == 3,
                "idle notes fold into the warm pool during a pass") && ok;
    ok = expect(after.count(MemoryTier::archive) == 1 &&
                    std::string(after.line(MemoryTier::archive, 0).c_str()).find("二次方程") !=
                        std::string::npos &&
                    std::string(after.line(MemoryTier::archive, 0).c_str()).find(
                        "superseded consolidated") != std::string::npos,
                "near-duplicates merge and the retired copy keeps its text in archive") && ok;
    ok = expect(std::string(curator.last_report().c_str()).find("merged 1") != std::string::npos &&
                    std::string(curator.last_report().c_str()).find("folded 4") != std::string::npos,
                "the pass reports what it folded and merged") && ok;
    LongTermMemoryCurator again(memory, "2026-04-01");
    again.consolidate_now();
    ok = expect(std::string(again.last_report().c_str()).find("folded 0") != std::string::npos &&
                    std::string(again.last_report().c_str()).find("merged 0") != std::string::npos,
                "a second pass finds nothing left to consolidate") && ok;
    fs::remove_all(root, ec);
    return ok;
}

}  // namespace

bool test_app_knowledge() {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / ("wanyi_app_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(root, ec);
    bool ok = true;
    {
        AppNote note;
        note.app = "钉钉";
        note.window = "钉钉";
        ScreenShot shot;
        shot.width = 1280;
        shot.height = 640;
        shot.window = "钉钉";
        UiElement msg;
        msg.kind = "button";
        msg.role = "menu item";
        msg.label = "消息";
        msg.x = 10; msg.y = 90; msg.width = 180; msg.height = 36;
        refresh_level(note, {}, "钉钉", {msg}, shot, "2026-12-25 15:30", "2026-12-25");
        record_click(note, {}, msg, shot, "2026-12-25 15:31", "2026-12-25");
        record_click(note, {}, msg, shot, "2026-12-25 15:32", "2026-12-25");
        ok = expect(note.levels.size() == 1 && note.levels[0].elements.size() == 1 &&
                        note.levels[0].elements[0].clicks == 2,
                    "app knowledge: refresh records elements and clicks accumulate") && ok;
        const std::string yaml = app_note_to_yaml(note);
        AppNote back;
        ok = expect(parse_app_note(yaml, back) && back.app == "钉钉" &&
                        back.levels.size() == 1 && back.levels[0].elements.size() == 1 &&
                        back.levels[0].elements[0].label == "消息" &&
                        back.levels[0].elements[0].clicks == 2 &&
                        back.levels[0].elements[0].x > 0.07 &&
                        back.levels[0].elements[0].x < 0.08,
                    "app knowledge YAML round-trips levels, relative coordinates and clicks") && ok;
        ok = expect(save_app_note(root.string(), note) &&
                        fs::exists(app_knowledge_path(root.string(), "钉钉")),
                    "app knowledge file is written under the app directory") && ok;
        AppNote reloaded;
        ok = expect(load_app_note(root.string(), "钉钉", reloaded) &&
                        reloaded.levels.size() == 1 && reloaded.levels[0].elements[0].clicks == 2,
                    "app knowledge reloads from disk") && ok;
        // A level is addressed by its click path.
        AppNote tree;
        tree.app = "钉钉";
        ScreenShot full;
        full.width = 1280; full.height = 640; full.window = "钉钉";
        UiElement tab;
        tab.kind = "button"; tab.role = "page tab"; tab.label = "未读";
        tab.x = 200; tab.y = 10; tab.width = 80; tab.height = 30;
        refresh_level(tree, {"消息"}, "钉钉", {msg, tab}, full, "now", "today");
        refresh_level(tree, {"消息", "未读"}, "钉钉", {msg, tab},
                      full, "now", "today");
        ok = expect(tree.levels.size() == 2 && find_level(tree, {"消息"}) != nullptr &&
                        find_level(tree, {"消息", "未读"}) != nullptr &&
                        find_level(tree, {"不存在"}) == nullptr &&
                        path_join({"消息", "未读"}) == "消息 / 未读" &&
                        path_from_string("消息 / 未读") == std::vector<std::string>({"消息", "未读"}),
                    "levels are addressed by click path and path helpers round-trip") && ok;
        // Refreshing a level after a tab switch keeps click counts for
        // elements still present and replaces the rest.
        UiElement fresh;
        fresh.kind = "readable"; fresh.role = "static"; fresh.label = "新消息1";
        fresh.x = 40; fresh.y = 150; fresh.width = 100; fresh.height = 20;
        refresh_level(tree, {"消息", "未读"}, "钉钉", {msg, fresh}, full, "later", "2026-12-26");
        const AppLevelNote* child = find_level(tree, {"消息", "未读"});
        ok = expect(child != nullptr && child->elements.size() == 2 &&
                        child->elements[0].label == "消息" && child->elements[0].clicks == 0 &&
                        child->elements[1].label == "新消息1",
                    "refreshing a tab child level updates its elements") && ok;
        // Navigation vs tab classification.
        ok = expect(is_navigation_role("button", "page tab") &&
                        is_navigation_role("button", "menu item") &&
                        !is_navigation_role("button", "push button") &&
                        is_tab_role("button", "page tab") &&
                        !is_tab_role("editable", "entry"),
                    "tab/menu roles are classified as navigation") && ok;
        // Changed-view detection: same labels -> similar, replaced -> different.
        std::vector<UiElement> same = {msg, tab};
        std::vector<UiElement> other = {fresh};
        ok = expect(label_similarity(tree.levels[0].elements, same) > 0.9 &&
                        label_similarity(tree.levels[0].elements, other) < 0.6,
                    "label similarity detects whether a click changed the view") && ok;
        save_app_note(root.string(), tree);
        const std::string found = search_app_knowledge(root.string(), "钉钉", "新消息", 10);
        ok = expect(found.find("新消息1") != std::string::npos &&
                        found.find("clicks=") != std::string::npos &&
                        list_app_knowledge(root.string()).find("钉钉:") != std::string::npos,
                    "app knowledge search and list return the learned elements") && ok;
        ok = expect(search_app_knowledge(root.string(), "钉钉", "不存在的内容", 10).empty(),
                    "app knowledge search returns nothing for an unknown term") && ok;
    }
    // Executor integration: inspect + click learns the root level, a tab click
    // opens a child level, and the next inspect refreshes it.
    struct LearnOs final : IOsPrimitives {
        mutable int inspects = 0;
        std::string notify(const std::string&, const std::string&) const override { return "ok"; }
        std::string get_clipboard() const override { return {}; }
        std::string set_clipboard(const std::string&) const override { return "copied"; }
        std::string open_url(const std::string&) const override { return "opened"; }
        std::string system_info(SystemStatus*) const override { return {}; }
        std::string calendar_lookup(const std::string&) const override { return {}; }
        std::string contacts_lookup(const std::string&) const override { return {}; }
        std::string location() const override { return "timezone: UTC"; }
        std::string system_action(const std::string&) const override { return "done"; }
        bool inspect_ui(const std::string& target, UiSnapshot& out) const override {
            out = UiSnapshot{};
            out.target = target;
            out.source = "accessibility";
            out.shot.width = 1280; out.shot.height = 640;
            out.shot.screen_width = 1280; out.shot.screen_height = 640;
            // Title changes per inspection (like a document/unsaved marker);
            // the canonical app label keeps the same knowledge file.
            out.shot.app = "演示应用";
            out.shot.window = (++inspects % 2 == 0) ? "演示应用 - 草稿A" : "演示应用 - 草稿B";
            out.shot.base64 = "AAAA";
            UiElement tab;
            tab.kind = "button"; tab.role = "page tab"; tab.label = "未读";
            tab.x = 200; tab.y = 10; tab.width = 80; tab.height = 30;
            UiElement msg;
            msg.kind = "button"; msg.role = "menu item"; msg.label = "消息";
            msg.x = 10; msg.y = 90; msg.width = 180; msg.height = 36;
            out.elements = {msg, tab};
            if (inspects > 1) {
                UiElement item;
                item.kind = "readable"; item.role = "static"; item.label = "新消息1";
                item.x = 40; item.y = 150; item.width = 100; item.height = 20;
                out.elements.push_back(item);
            }
            return true;
        }
        bool ui_action(const UiActionRequest&, UiActionResult& out) const override {
            out = UiActionResult{};
            out.ok = true;
            out.how = "accessibility";
            out.detail = "do_action click";
            return true;
        }
    } learn_os;
    const fs::path app_home = root / "home";
    HostToolExecutor tools(app_home.string());
    tools.set_os(&learn_os);
    tools.set_home(app_home.string());
    const std::string first = run_tool(tools, kUiInspectTool, "演示应用");
    ok = expect(first.find("level") == std::string::npos,
                "the root level has no path label") && ok;
    run_tool(tools, kUiControlTool, "click e2");  // tab '未读'
    const std::string second = run_tool(tools, kUiInspectTool, "演示应用");
    ok = expect(second.find("level 未读") != std::string::npos,
                "a tab click learns the child level on the next inspect") && ok;
    const std::string listing = run_tool(tools, kAppKnowledgeTool, "list");
    ok = expect(listing.find("演示应用:") != std::string::npos &&
                    listing.find("2 levels") != std::string::npos,
                "executor writes the learned app tree to app_knowledge") && ok;
    const std::string search = run_tool(tools, kAppKnowledgeTool, "search 新消息");
    ok = expect(search.find("演示应用 | 未读 |") != std::string::npos &&
                    search.find("新消息1") != std::string::npos,
                "app_knowledge search finds the learned child-level element") && ok;
    HostToolPolicy policy(host_capabilities());
    ToolRequest request;
    request.name.assign(kAppKnowledgeTool);
    request.args.assign("list");
    ok = expect(policy.check(request, ToolOrigin::model) == ToolVerdict::allow,
                "app_knowledge is read-only and allowed") && ok;
    fs::remove_all(root, ec);
    return ok;
}

// The checked-in Blender skill must load through the normal skill catalog
// (SKILL.md frontmatter + notes + script + bundled pre-learned UI knowledge),
// so `skill blender` works in the host agent without extra setup.
bool test_blender_skill() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(AGENT_SOURCE_DIR) / "skills";
    SkillCatalog catalog;
    const std::size_t loaded = catalog.load(dir.string());
    const Skill* skill = catalog.find("blender");
    bool ok = expect(loaded >= 1 && skill != nullptr &&
                         skill->description.find("Blender") != std::string::npos &&
                         skill->when.find("Blender") != std::string::npos &&
                         skill->body.find("F3") != std::string::npos &&
                         skill->body.find("ctrl+j") != std::string::npos &&
                         skill->body.find("cyber_character.py") != std::string::npos &&
                         skill->body.find("view_image") != std::string::npos &&
                         skill->body.find("job run") != std::string::npos &&
                         skill->scripts.size() == 5 &&
                         std::find(skill->scripts.begin(), skill->scripts.end(), "install.sh") !=
                             skill->scripts.end() &&
                         std::find(skill->scripts.begin(), skill->scripts.end(),
                                   "cyber_character.py") != skill->scripts.end() &&
                         std::find(skill->scripts.begin(), skill->scripts.end(),
                                   "render_scene.py") != skill->scripts.end() &&
                         std::find(skill->scripts.begin(), skill->scripts.end(),
                                   "export_scene.py") != skill->scripts.end() &&
                         std::find(skill->scripts.begin(), skill->scripts.end(),
                                   "run_blender.sh") != skill->scripts.end(),
                     "the workspace ships a loadable Blender skill");
    ok = expect(catalog.index_prompt().find("blender") != std::string::npos,
                "the skill index advertises the Blender skill") && ok;
    std::error_code ec;
    const fs::path notes = (dir / "blender" / "reference" / "blender_notes.md");
    const fs::path yaml = (dir / "blender" / "reference" / "blender_ui_knowledge.yaml");
    ok = expect(fs::exists(notes, ec) && fs::exists(yaml, ec) &&
                    fs::file_size(yaml, ec) > 10000,
                "the Blender skill bundles reference notes and pre-learned UI knowledge") && ok;
    // The pre-learned knowledge parses into the app tree with its levels.
    std::ifstream in(yaml);
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    AppNote note;
    ok = expect(parse_app_note(text, note) && note.app == "Blender" &&
                    note.levels.size() >= 5 && find_level(note, {"Add Menu", "Mesh"}) != nullptr &&
                    find_level(note, {"F3 Search"}) != nullptr,
                "pre-learned Blender UI knowledge parses into levels") && ok;
    return ok;
}

int main() {
    bool ok = test_capabilities();
    ok = test_tools() && ok;
    ok = test_settings() && ok;
    ok = test_memory_file() && ok;
    ok = test_guard() && ok;
    ok = test_hooks() && ok;
    ok = test_os_primitives() && ok;
    ok = test_speech() && ok;
    ok = test_tts() && ok;
    ok = test_skills() && ok;
    ok = test_plugins() && ok;
    ok = test_sleep_consolidation() && ok;
    ok = test_app_knowledge() && ok;
    ok = test_blender_skill() && ok;
    if (!ok) {
        return 1;
    }
    std::cout << "All host agent platform tests passed\n";
    return 0;
}
