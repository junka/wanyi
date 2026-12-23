// Host agent platform tests: the desktop capability list (invariants, catalog,
// policy, boundary prompt), the workspace-confined tool executor and the
// Claude-settings parser. No network and no API key needed.

#include "boundary_prompt.hpp"
#include "claude_settings.hpp"
#include "host_capabilities.hpp"
#include "host_tools.hpp"
#include "memory_file.hpp"

#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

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
    struct NullMemory final : ITaskMemory {
        bool recall(TaskId, const Text&, MemoryContext&) noexcept override { return true; }
        bool remember(TaskId, const MemoryEntry&) noexcept override { return true; }
        bool archive_before_compression(TaskId) noexcept override { return true; }
        bool search_archive(TaskId, const Text&, ArchiveResults&) noexcept override { return true; }
        bool apply_compression(TaskId, const MemoryText&) noexcept override { return true; }
        bool erase_task(TaskId) noexcept override { return true; }
        FactInvalidation invalidate_fact(TaskId, const Text&, std::uint64_t) noexcept override {
            return FactInvalidation::invalidated;
        }
        bool promote_user_fact(TaskId, const Text&, std::uint64_t) noexcept override {
            return true;
        }
    } inner;
    MemoryFileStore store(&inner, path.string());
    MemoryText facts;
    bool truncated = false;
    bool ok = expect(store.recall_user_facts(facts, truncated) && !truncated &&
                         std::string(facts.c_str()).find("用户偏好：简洁回答") != std::string::npos,
                     "recall_user_facts includes memory.md lines");
    // The decorator never edits the file implicitly; the agent's memory tool
    // is the only writer.
    const Text fact_text = [] {
        Text t;
        t.assign("喜欢喝乌龙茶");
        return t;
    }();
    store.promote_user_fact(1, fact_text, 1);
    store.invalidate_fact(1, fact_text, 1);
    {
        std::ifstream in(path);
        std::stringstream buffer;
        buffer << in.rdbuf();
        ok = expect(buffer.str() == "- 用户偏好：简洁回答\n",
                    "store decorators do not rewrite memory.md behind the agent's back") && ok;
    }
    // The memory tool is the agent's update surface: write, pin, replace,
    // move, delete, search.
    HostToolExecutor tools(root.string());
    bool t = true;
    t = expect(run_tool(tools, kMemoryTool, "write 常用编辑器是 neovim").find("appended") !=
                   std::string::npos,
               "memory write appends a fact") && t;
    t = expect(run_tool(tools, kMemoryTool, "write 常用编辑器是 neovim").find("already") !=
                   std::string::npos,
               "memory write refuses an exact duplicate") && t;
    t = expect(run_tool(tools, kMemoryTool, "replace neovim => Helix").find("replaced") !=
                   std::string::npos &&
                   run_tool(tools, kMemoryTool, "read").find("Helix") != std::string::npos &&
                   run_tool(tools, kMemoryTool, "read").find("neovim") == std::string::npos,
               "memory replace rewrites the matching line in place") && t;
    t = expect(run_tool(tools, kMemoryTool, "delete Helix").find("deleted") != std::string::npos &&
                   run_tool(tools, kMemoryTool, "read").find("Helix") == std::string::npos,
               "memory delete drops the matching line") && t;
    t = expect(run_tool(tools, kMemoryTool, "delete 不存在的事实").find("no matching") !=
                   std::string::npos,
               "memory delete reports a missing line") && t;
    // Tiering: pin moves a note to Core, move archives it, search finds all.
    t = expect(run_tool(tools, kMemoryTool, "write 生日是5月1日").find("appended") !=
                   std::string::npos &&
                   run_tool(tools, kMemoryTool, "pin 生日是5月1日").find("pinned") !=
                       std::string::npos &&
                   run_tool(tools, kMemoryTool, "read").find("## Core\n- 生日是5月1日") !=
                       std::string::npos,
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
    // Overflow: the 21st note pushes the oldest into the archive.
    for (int i = 0; i < 20; ++i) {
        run_tool(tools, kMemoryTool, ("write 普通事实" + std::to_string(i)).c_str());
    }
    const std::string overflow = run_tool(tools, kMemoryTool, "write 第21条事实");
    const std::string read_after = run_tool(tools, kMemoryTool, "read");
    // The 160-byte result cap hides deeper archive lines from `read archive`;
    // `search` gives the exact hit.
    const std::string search_hit = run_tool(tools, kMemoryTool, "search 普通事实0");
    const std::string read_first = run_tool(tools, kMemoryTool, "read");
    t = expect(overflow.find("moved to archive") != std::string::npos &&
                   read_first.find("普通事实0") == std::string::npos &&
                   search_hit.find("archive: 普通事实0") != std::string::npos,
               "notes overflow moves the oldest note to the archive") && t;
    (void)read_after;
    ok = ok && t;
    // Core and Notes are recalled; Archive is not (it is search-only).
    facts.clear();
    truncated = false;
    ok = expect(store.recall_user_facts(facts, truncated) &&
                    std::string(facts.c_str()).find("生日是5月1日") != std::string::npos &&
                    std::string(facts.c_str()).find("用户偏好：简洁回答") == std::string::npos,
                "recall includes Core and Notes and leaves Archive out") &&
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
}  // namespace

int main() {
    bool ok = test_capabilities();
    ok = test_tools() && ok;
    ok = test_settings() && ok;
    ok = test_memory_file() && ok;
    if (!ok) {
        return 1;
    }
    std::cout << "All host agent platform tests passed\n";
    return 0;
}
