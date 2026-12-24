#include "host_tools.hpp"

#include "agent/capability.hpp"
#include "host_capabilities.hpp"
#include "hooks.hpp"
#include "memory_file.hpp"

#include <sys/wait.h>

#include <regex.h>

#if defined(AGENT_HOST_HAVE_CURL)
#include <curl/curl.h>
#endif

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <ctime>
#include <fnmatch.h>
#include <fstream>
#include <set>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

namespace agent::host {
namespace {

// Copy as many bytes as fit in Text on a UTF-8 character boundary.
void assign_truncated(Text& out, const std::string& text) noexcept {
    std::size_t cut = std::min(text.size(), out.capacity());
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) {
        --cut;
    }
    out.assign(text.c_str(), cut);
}

std::string trim(const std::string& s) {
    std::size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\n' || s[b] == '\r')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\n' || s[e - 1] == '\r')) --e;
    return s.substr(b, e - b);
}

#if defined(AGENT_HOST_HAVE_CURL)
std::size_t on_write(char* data, std::size_t size, std::size_t count, void* user) {
    static_cast<std::string*>(user)->append(data, size * count);
    return size * count;
}

// One blocking HTTP GET with a timeout and a byte cap. Returns false on
// transport error.
bool http_get(const std::string& url, std::string& body, long& status, std::string& error) {
    static const bool initialized = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
    if (!initialized) {
        error = "libcurl unavailable";
        return false;
    }
    CURL* curl = curl_easy_init();
    if (curl == nullptr) {
        error = "curl_easy_init failed";
        return false;
    }
    char errbuf[CURL_ERROR_SIZE] = {};
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 3L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 10000L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Mozilla/5.0 (X11; Linux x86_64)");
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, on_write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    const CURLcode code = curl_easy_perform(curl);
    if (code != CURLE_OK) {
        error = errbuf[0] != '\0' ? errbuf : curl_easy_strerror(code);
        curl_easy_cleanup(curl);
        return false;
    }
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(curl);
    return true;
}

std::string url_encode(const std::string& text) {
    std::string out;
    for (unsigned char c : text) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else if (c == ' ') {
            out += '+';
        } else {
            char hex[4];
            std::snprintf(hex, sizeof(hex), "%%%02X", c);
            out += hex;
        }
    }
    return out;
}

std::string html_unescape(const std::string& in) {
    std::string out;
    for (std::size_t i = 0; i < in.size(); ++i) {
        if (in[i] != '&') {
            out += in[i];
            continue;
        }
        const std::size_t semi = in.find(';', i);
        if (semi == std::string::npos || semi - i > 8) {
            out += in[i];
            continue;
        }
        const std::string entity = in.substr(i + 1, semi - i - 1);
        if (entity == "amp") out += '&';
        else if (entity == "lt") out += '<';
        else if (entity == "gt") out += '>';
        else if (entity == "quot") out += '"';
        else if (entity == "nbsp") out += ' ';
        else if (entity == "ensp" || entity == "emsp") out += ' ';
        else if (entity == "#39" || entity == "apos") out += '\'';
        else if (!entity.empty() && entity[0] == '#') {
            const unsigned long code = std::strtoul(
                entity.c_str() + (entity.size() > 1 && (entity[1] == 'x' || entity[1] == 'X') ? 2 : 1),
                nullptr, (entity.size() > 1 && (entity[1] == 'x' || entity[1] == 'X')) ? 16 : 10);
            if (code > 0 && code < 0x80) out += static_cast<char>(code);
            else if (code >= 0x80 && code <= 0x7FF) {
                out += static_cast<char>(0xC0 | (code >> 6));
                out += static_cast<char>(0x80 | (code & 0x3F));
            } else if (code >= 0x800 && code <= 0xFFFF) {
                out += static_cast<char>(0xE0 | (code >> 12));
                out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                out += static_cast<char>(0x80 | (code & 0x3F));
            }
        } else {
            out += in.substr(i, semi - i + 1);
        }
        i = semi;
    }
    return out;
}

std::string strip_tags(const std::string& html) {
    std::string out;
    bool in_tag = false;
    for (char c : html) {
        if (c == '<') in_tag = true;
        else if (c == '>') in_tag = false;
        else if (!in_tag) out += c;
    }
    std::string collapsed;
    bool space = false;
    for (char c : out) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (u == ' ' || u == '\n' || u == '\r' || u == '\t') {
            if (!space) collapsed += ' ';
            space = true;
        } else {
            collapsed += c;
            space = false;
        }
    }
    return trim(collapsed);
}

std::string extract_attr(const std::string& tag, const char* name) {
    const std::string needle = std::string(name) + "=\"";
    const std::size_t start = tag.find(needle);
    if (start == std::string::npos) return {};
    const std::size_t value_start = start + needle.size();
    const std::size_t end = tag.find('"', value_start);
    if (end == std::string::npos) return {};
    return tag.substr(value_start, end - value_start);
}

// Bing's HTML result list: <h2><a href="...">title</a></h2> followed by a
// snippet <p>. Returns "N. title\nurl\nsnippet" lines bounded to cap bytes.
std::string parse_bing(const std::string& html, int limit) {
    std::string out;
    std::size_t pos = 0;
    int count = 0;
    while (count < limit) {
        const std::size_t h2 = html.find("<h2", pos);
        if (h2 == std::string::npos) break;
        const std::size_t a = html.find("<a", h2);
        const std::size_t a_end = a == std::string::npos ? std::string::npos : html.find('>', a);
        if (a == std::string::npos || a_end == std::string::npos) break;
        const std::string tag = html.substr(a, a_end - a + 1);
        const std::string url = extract_attr(tag, "href");
        const std::size_t title_end = html.find("</a>", a_end);
        if (url.empty() || title_end == std::string::npos) {
            pos = h2 + 3;
            continue;
        }
        const std::string title = html_unescape(strip_tags(html.substr(a_end + 1, title_end - a_end - 1)));
        std::string snippet;
        const std::size_t p = html.find("<p", title_end);
        if (p != std::string::npos && p - title_end < 600) {
            const std::size_t p_end = html.find("</p>", p);
            const std::size_t p_open = html.find('>', p);
            if (p_end != std::string::npos && p_open != std::string::npos) {
                snippet = html_unescape(strip_tags(html.substr(p_open + 1, p_end - p_open - 1)));
            }
        }
        if (!title.empty() && url.rfind("http", 0) == 0) {
            ++count;
            out += std::to_string(count) + ". " + title + "\n" + url + "\n";
            if (!snippet.empty()) out += snippet + "\n";
        }
        pos = title_end + 4;
    }
    return out;
}
#endif

}  // namespace

bool HostToolExecutor::describe(ToolCatalog& catalog) noexcept {
    return build_tool_catalog(capabilities_.items != nullptr ? capabilities_ : host_capabilities(),
                              catalog);
}

std::string HostToolExecutor::resolve(const std::string& path) const {
    namespace fs = std::filesystem;
    fs::path p(path);
    fs::path root = fs::weakly_canonical(workspace_);
    fs::path full = p.is_absolute() ? p : root / p;
    std::error_code ec;
    fs::path canon = fs::weakly_canonical(full, ec);
    if (ec) {
        return {};
    }
    const std::string root_s = root.string();
    const std::string canon_s = canon.string();
    if (canon_s.compare(0, root_s.size(), root_s) != 0 ||
        (canon_s.size() > root_s.size() && canon_s[root_s.size()] != '/')) {
        return {};
    }
    return canon_s;
}

bool HostToolExecutor::submit(const ToolRequest& request, RequestId& id) noexcept {
    Slot* slot = nullptr;
    for (Slot& candidate : slots_) {
        if (candidate.id == 0) {
            slot = &candidate;
            break;
        }
    }
    if (slot == nullptr) {
        return false;
    }
    const std::string result = run(request);
    next_id_ = next_id_ == UINT32_MAX ? 1 : next_id_ + 1;
    slot->id = next_id_;
    assign_truncated(slot->result, result);
    id = slot->id;
    return true;
}

PollStatus HostToolExecutor::poll(RequestId id, Text& result) noexcept {
    for (Slot& slot : slots_) {
        if (id != 0 && slot.id == id) {
            result = slot.result;
            slot = Slot{};
            return PollStatus::ready;
        }
    }
    return PollStatus::failed;
}

void HostToolExecutor::cancel(RequestId id) noexcept {
    for (Slot& slot : slots_) {
        if (id != 0 && slot.id == id) {
            slot = Slot{};
        }
    }
}

std::string HostToolExecutor::run_grep(const std::string& args) const {
    // Syntax: <dir> <pattern> [limit] ; pattern is POSIX ERE (case-sensitive).
    // Simplified grep: files under the dir (skipping .git and binary files),
    // bounded to `limit` hits (default 20) and to the result capacity.
    namespace fs = std::filesystem;
    std::string dir = ".";
    std::string pattern;
    std::size_t limit = 20;
    const std::size_t first = args.find(' ');
    if (first == std::string::npos) {
        return "usage: grep <dir> <pattern> [limit]";
    }
    dir = trim(args.substr(0, first));
    const std::string rest = trim(args.substr(first + 1));
    if (rest.empty()) return "usage: grep <dir> <pattern> [limit]";
    // Optional trailing numeric limit.
    const std::size_t sp = rest.rfind(' ');
    if (sp != std::string::npos) {
        const std::string tail = rest.substr(sp + 1);
        bool digits = !tail.empty();
        for (char c : tail) if (c < '0' || c > '9') { digits = false; break; }
        if (digits) {
            limit = static_cast<std::size_t>(std::max(1, std::atoi(tail.c_str())));
            pattern = trim(rest.substr(0, sp));
        } else {
            pattern = rest;
        }
    } else {
        pattern = rest;
    }
    if (pattern.empty()) return "usage: grep <dir> <pattern> [limit]";
    const std::string full = resolve(dir);
    if (full.empty()) return "path is outside the workspace or invalid";
    regex_t regex{};
    if (regcomp(&regex, pattern.c_str(), REG_EXTENDED | REG_NOSUB) != 0) {
        return "invalid regex: " + pattern;
    }
    std::string out;
    std::size_t hits = 0;
    std::error_code ec;
    const fs::path root = fs::weakly_canonical(workspace_);
    for (fs::recursive_directory_iterator it(full, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end && hits < limit; it.increment(ec)) {
        if (it->is_directory(ec)) {
            if (it->path().filename() == ".git") it.disable_recursion_pending();
            continue;
        }
        if (!it->is_regular_file(ec)) continue;
        std::ifstream in(it->path());
        if (!in) continue;
        std::string line;
        int line_no = 0;
        const std::string rel = fs::relative(it->path(), root, ec).string();
        while (std::getline(in, line)) {
            ++line_no;
            // Skip binary-ish lines (NUL bytes).
            if (line.find('\0') != std::string::npos) continue;
            if (regexec(&regex, line.c_str(), 0, nullptr, 0) != 0) continue;
            ++hits;
            out += rel + ":" + std::to_string(line_no) + ": " + trim(line) + "\n";
            if (hits >= limit || out.size() >= Text{}.capacity()) break;
        }
    }
    regfree(&regex);
    if (out.empty()) return "(no matches for " + pattern + " under " + dir + ")";
    if (out.size() > Text{}.capacity()) {
        std::size_t cut = Text{}.capacity();
        while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80) --cut;
        out.resize(cut);
        out += "\n...truncated";
    }
    if (hits >= limit) out += "\n...hit limit " + std::to_string(limit) + " reached";
    return trim(out);
}

std::string HostToolExecutor::run_glob(const std::string& args) const {
    namespace fs = std::filesystem;
    std::string pattern = trim(args);
    std::string root_arg = ".";
    const std::size_t sp = pattern.find(' ');
    if (sp != std::string::npos) {
        root_arg = pattern.substr(0, sp);
        pattern = trim(pattern.substr(sp + 1));
    }
    if (pattern.empty()) return "usage: glob <pattern> [root]";
    const std::string full = resolve(root_arg.empty() ? "." : root_arg);
    if (full.empty()) return "path is outside the workspace or invalid";
    const fs::path root = fs::weakly_canonical(workspace_);
    std::string out;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(full, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        if (it->is_directory(ec) && it->path().filename() == ".git") {
            it.disable_recursion_pending();
            continue;
        }
        if (!it->is_regular_file(ec)) continue;
        const std::string rel = fs::relative(it->path(), root, ec).string();
        // Match the full relative path and the filename; ** is approximated by
        // matching the suffix after the first "*" part.
        const std::string name = it->path().filename().string();
        bool match = fnmatch(pattern.c_str(), rel.c_str(), FNM_PATHNAME) == 0 ||
                     fnmatch(pattern.c_str(), name.c_str(), 0) == 0;
        if (!match && pattern.rfind("**/", 0) == 0) {
            match = fnmatch(pattern.c_str() + 3, name.c_str(), 0) == 0 ||
                    fnmatch(pattern.c_str() + 3, rel.c_str(), 0) == 0;
        }
        if (!match) continue;
        if (out.size() + rel.size() + 1 > Text{}.capacity()) {
            out += "...truncated";
            break;
        }
        out += rel;
        out += '\n';
    }
    return out.empty() ? "(no matches)" : trim(out);
}

std::string HostToolExecutor::run_edit(const std::string& args) const {
    // Syntax: <path>\n<old text>\n---\n<new text>
    const std::size_t nl = args.find('\n');
    if (nl == std::string::npos) return "usage: edit_file <path>\\n<old>\\n---\\n<new>";
    const std::string path = trim(args.substr(0, nl));
    const std::string rest = args.substr(nl + 1);
    const std::size_t sep = rest.find("\n---\n");
    if (sep == std::string::npos) return "usage: edit_file <path>\\n<old>\\n---\\n<new>";
    const std::string old_text = rest.substr(0, sep);
    const std::string new_text = rest.substr(sep + 5);
    if (old_text.empty()) return "old text is empty";
    const std::string full = resolve(path);
    if (full.empty()) return "path is outside the workspace or invalid";
    std::ifstream in(full);
    if (!in) return "cannot read file: " + path;
    std::stringstream buffer;
    buffer << in.rdbuf();
    const std::string content = buffer.str();
    in.close();
    const std::size_t first = content.find(old_text);
    if (first == std::string::npos) return "old text not found in " + path;
    if (content.find(old_text, first + 1) != std::string::npos) {
        return "old text matches more than once in " + path + "; provide more context";
    }
    const std::string updated = content.substr(0, first) + new_text + content.substr(first + old_text.size());
    std::ofstream out(full, std::ios::trunc);
    if (!out) return "cannot write file: " + path;
    out << updated;
    return "edited " + path + " (" + std::to_string(old_text.size()) + " -> " +
           std::to_string(new_text.size()) + " bytes)";
}

std::string HostToolExecutor::run_notify(const std::string& args) const {
    const std::string text = trim(args);
    if (text.empty()) return "usage: notify <text>";
    if (hooks_ == nullptr) return "notify unavailable (no hook runner)";
    const std::string how = hooks_->notify(text);
    return "notified (" + how + "): " + text;
}

std::string HostToolExecutor::run_screenshot() {
    if (os_ == nullptr) return "screen capture unavailable on this platform";
    ScreenShot shot;
    if (!os_->capture_screen(shot)) {
        return shot.error.empty() ? "screen capture failed" : shot.error;
    }
    last_shot_ = shot;
    ++screenshot_seq_;
    // The image itself goes to the model through the image lookup for the
    // next request; the tool result says what was captured and the mapping so
    // desktop_control coordinates can be read off the image.
    return "screenshot captured (" + std::to_string(shot.width) + "x" +
           std::to_string(shot.height) + ", screen " + std::to_string(shot.screen_width) +
           "x" + std::to_string(shot.screen_height) +
           "): the image is attached to your next message; use its pixel coordinates with "
           "desktop_control";
}

std::string HostToolExecutor::run_camera() {
    if (os_ == nullptr) return "camera unavailable on this platform";
    CameraFrame frame;
    if (!os_->capture_camera(frame)) {
        return frame.error.empty() ? "camera capture failed" : frame.error;
    }
    last_cam_ = frame;
    ++camera_seq_;
    return "camera frame captured (" + std::to_string(frame.width) + "x" +
           std::to_string(frame.height) + " from " + frame.name + "): the image is attached to "
           "your next message; describe what the camera sees";
}

std::string HostToolExecutor::run_desktop_control(const std::string& args) const {
    if (os_ == nullptr) return "desktop control unavailable on this platform";
    std::string command = trim(args);
    if (command.empty()) {
        return "usage: desktop_control move x y | click x y [right|double] | drag x1 y1 x2 y2 | "
               "scroll up|down [n] | type <text> | key <name>";
    }
    const auto scale_numbers = [this](std::string& text, std::size_t count) {
        if (!last_shot_.ok()) return;
        std::istringstream is(text);
        std::string action;
        is >> action;
        std::string rest;
        std::getline(is, rest);
        std::istringstream numbers(rest);
        std::vector<std::string> tokens;
        std::string token;
        while (numbers >> token) tokens.push_back(token);
        std::size_t scaled = 0;
        for (std::string& t : tokens) {
            if (scaled >= count) break;
            char* end = nullptr;
            const double value = std::strtod(t.c_str(), &end);
            if (end == t.c_str() || *end != '\0') continue;  // keyword like right/double
            const bool x_axis = (scaled % 2) == 0;
            const double factor = x_axis ? last_shot_.scale_x() : last_shot_.scale_y();
            t = std::to_string(static_cast<long>(std::llround(value * factor)));
            ++scaled;
        }
        text = action;
        for (const std::string& t : tokens) text += " " + t;
    };
    // Map image coordinates (from the last screenshot) to screen pixels.
    if (command.rfind("move ", 0) == 0 || command.rfind("click ", 0) == 0) {
        scale_numbers(command, 2);
    } else if (command.rfind("drag ", 0) == 0) {
        scale_numbers(command, 4);
    }
    return os_->desktop_input(command);
}

std::string HostToolExecutor::run_os_lookup(const std::string& args) const {
    if (os_ == nullptr) return "OS primitives unavailable on this platform";
    const std::string arg = trim(args);
    std::string source = arg;
    std::string rest;
    const std::size_t sp = arg.find(' ');
    if (sp != std::string::npos) {
        source = arg.substr(0, sp);
        rest = trim(arg.substr(sp + 1));
    }
    if (source.empty() || source == "system") return os_->system_info();
    if (source == "calendar") return os_->calendar_lookup(rest);
    if (source == "contacts") return os_->contacts_lookup(rest);
    if (source == "location" || source == "time") return os_->location();
    return "usage: os_lookup system | calendar [query] | contacts [query] | location";
}

std::string HostToolExecutor::run_clipboard(const std::string& args) const {
    if (os_ == nullptr) return "OS primitives unavailable on this platform";
    const std::string arg = trim(args);
    if (arg.rfind("write ", 0) == 0) {
        const std::string text = trim(arg.substr(6));
        if (text.empty()) return "usage: clipboard [write <text>]";
        return os_->set_clipboard(text);
    }
    const std::string current = os_->get_clipboard();
    return current.empty() ? "(clipboard is empty or unavailable)" : current;
}

std::string HostToolExecutor::run(const ToolRequest& request) {
    const std::string args(request.args.c_str(), request.args.size());
    if (request.name.equals(kEchoTool)) {
        return "tool: " + args;
    }
    if (request.name.equals(kSensorAlertTool)) {
        return "alert: " + args;
    }
    if (request.name.equals(kCurrentTimeTool)) {
        const std::time_t now = std::time(nullptr);
        std::tm local{};
        localtime_r(&now, &local);
        char text[64];
        std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S %Z", &local);
        return text;
    }
    if (request.name.equals(kReadFileTool) || request.name.equals(kCatTool)) {
        std::string path = args;
        int lines = 40;
        const std::size_t colon = args.rfind(':');
        if (colon != std::string::npos && colon + 1 < args.size()) {
            const std::string tail = args.substr(colon + 1);
            if (std::all_of(tail.begin(), tail.end(), [](unsigned char c) { return c >= '0' && c <= '9'; })) {
                lines = std::max(1, std::min(200, std::atoi(tail.c_str())));
                path = args.substr(0, colon);
            }
        }
        const std::string full = resolve(trim(path));
        if (full.empty()) {
            return "path is outside the workspace or invalid";
        }
        std::ifstream in(full);
        if (!in) {
            return "cannot read file: " + trim(path);
        }
        std::string out, line;
        int read = 0;
        while (read < lines && std::getline(in, line) && out.size() < Text{}.capacity()) {
            out += line;
            out += '\n';
            ++read;
        }
        if (out.empty()) {
            return "(empty file)";
        }
        return out;
    }
    if (request.name.equals(kListDirTool)) {
        namespace fs = std::filesystem;
        const std::string full = resolve(trim(args.empty() ? "." : args));
        if (full.empty()) {
            return "path is outside the workspace or invalid";
        }
        std::error_code ec;
        std::vector<std::string> names;
        for (const fs::directory_entry& entry : fs::directory_iterator(full, ec)) {
            names.push_back(entry.path().filename().string() + (entry.is_directory() ? "/" : ""));
        }
        if (ec) {
            return "cannot list directory";
        }
        std::sort(names.begin(), names.end());
        std::string out;
        for (const std::string& name : names) {
            if (out.size() + name.size() + 2 > Text{}.capacity()) break;
            out += name;
            out += "  ";
        }
        return out.empty() ? "(empty directory)" : out;
    }
    if (request.name.equals(kFindFilesTool)) {
        namespace fs = std::filesystem;
        std::string dir = ".";
        std::string pattern = trim(args);
        const std::size_t space = pattern.find(' ');
        if (space != std::string::npos) {
            dir = pattern.substr(0, space);
            pattern = trim(pattern.substr(space + 1));
        }
        const std::string full = resolve(dir);
        if (full.empty() || pattern.empty()) {
            return "usage: <dir> <pattern>";
        }
        std::error_code ec;
        std::string out;
        for (fs::recursive_directory_iterator it(full, fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end && out.size() < Text{}.capacity(); it.increment(ec)) {
            const std::string name = it->path().filename().string();
            if (name.find(pattern) == std::string::npos) continue;
            std::string rel = fs::relative(it->path(), fs::weakly_canonical(workspace_)).string();
            if (out.size() + rel.size() + 1 > Text{}.capacity()) break;
            out += rel;
            out += '\n';
        }
        return out.empty() ? "(no matches)" : out;
    }
    if (request.name.equals(kWriteFileTool)) {
        const std::size_t nl = args.find('\n');
        const std::string path = trim(args.substr(0, nl == std::string::npos ? args.size() : nl));
        const std::string body = nl == std::string::npos ? std::string() : args.substr(nl + 1);
        const std::string full = resolve(path);
        if (full.empty()) {
            return "path is outside the workspace or invalid";
        }
        std::ofstream out(full, std::ios::trunc);
        if (!out) {
            return "cannot write file: " + path;
        }
        out << body;
        return "wrote " + std::to_string(body.size()) + " bytes to " + path;
    }
    if (request.name.equals(kGrepTool)) {
        return run_grep(args);
    }
    if (request.name.equals(kGlobTool)) {
        return run_glob(args);
    }
    if (request.name.equals(kEditFileTool)) {
        return run_edit(args);
    }
    if (request.name.equals(kNotifyTool)) {
        return run_notify(args);
    }
    if (request.name.equals(kOsLookupTool)) {
        return run_os_lookup(args);
    }
    if (request.name.equals(kClipboardTool)) {
        return run_clipboard(args);
    }
    if (request.name.equals(kOpenUrlTool)) {
        if (os_ == nullptr) return "OS primitives unavailable on this platform";
        return os_->open_url(trim(args));
    }
    if (request.name.equals(kSystemActionTool)) {
        if (os_ == nullptr) return "OS primitives unavailable on this platform";
        return os_->system_action(trim(args));
    }
    if (request.name.equals(kScreenshotTool)) {
        return run_screenshot();
    }
    if (request.name.equals(kCameraTool)) {
        return run_camera();
    }
    if (request.name.equals(kDesktopControlTool)) {
        return run_desktop_control(args);
    }
    if (request.name.equals(kMemoryTool)) {
        namespace fs = std::filesystem;
        const std::string path = (fs::path(workspace_) / kMemoryFileName).string();
        const std::string arg = trim(args);
        MemoryFile file(path);
        file.load();
        // Every recorded line carries when and where: "[YYYY-MM-DD HH:MM @place]".
        // The memory tool adds it automatically; older bare lines keep none.
        const std::time_t now = std::time(nullptr);
        std::tm local{};
        localtime_r(&now, &local);
        char when[32];
        std::strftime(when, sizeof(when), "%Y-%m-%d %H:%M", &local);
        char today[16];
        std::strftime(today, sizeof(today), "%Y-%m-%d", &local);
        std::string place = "unknown";
        if (os_ != nullptr) {
            const LocationReading reading = os_->location_reading();
            if (!reading.place.empty()) place = reading.place;
        }
        const std::string meta = std::string("[") + when + " @" + place + "]";
        const std::string at = when;
        // Fold idle notes into the semi-active pool before answering, so the
        // tiers match how long ago things were last used.
        const std::size_t folded = file.fold(today, kMemoryFoldIdleDays);
        if (folded > 0) (void)file.save();  // persist tier changes from folding
        const auto summary = [&file]() {
            std::string out = std::to_string(file.core().size()) + " core, " +
                              std::to_string(file.insights().size()) + " insights, " +
                              std::to_string(file.notes().size()) + " notes, " +
                              std::to_string(file.warm().size()) + " warm, " +
                              std::to_string(file.archive().size()) + " archive";
            if (!file.categories().empty()) {
                out += ", " + std::to_string(file.categories().size()) + " categories";
            }
            return out;
        };
        const auto joined = [](const std::vector<std::string>& lines) {
            std::string out;
            for (const std::string& line : lines) {
                out += "- " + line + "\n";
            }
            return trim(out);
        };
        if (arg.empty() || arg == "read" || arg.rfind("read ", 0) == 0) {
            const bool want_archive = arg.find("archive") != std::string::npos;
            const bool want_warm = arg.find("warm") != std::string::npos;
            if (want_archive) {
                if (file.archive().empty()) return "(archive is empty)";
                return trim("## Archive\n" + joined(file.archive()));
            }
            if (want_warm) {
                if (file.warm().empty()) return "(warm pool is empty)";
                return trim("## Warm\n" + joined(file.warm()));
            }
            if (file.core().empty() && file.insights().empty() && file.notes().empty() &&
                file.warm().empty() && file.archive().empty()) {
                return "(memory.md is empty)";
            }
            std::string out = "## Core\n" + joined(file.core()) + "\n## Insights\n" +
                              joined(file.insights()) + "\n## Notes\n" + joined(file.notes());
            if (!file.warm().empty()) {
                out += "\n## Warm (" + std::to_string(file.warm().size()) +
                       " semi-active; recalled by search/history)\n";
            }
            if (!file.archive().empty()) {
                out += "\n## Archive (search only): " + std::to_string(file.archive().size()) +
                       " lines";
            }
            if (!file.categories().empty()) {
                std::string cats;
                for (const std::string& c : file.categories()) {
                    if (!cats.empty()) cats += ", ";
                    cats += c;
                }
                out += "\n## Categories: " + cats;
            }
            return trim(out);
        }
        if (arg.rfind("write ", 0) == 0) {
            // "memory write [category::]<text>"; category is "top" or "top/sub"
            // (e.g. 学习/数学) and becomes part of the taxonomy.
            const std::string raw = trim(arg.substr(6));
            std::string category;
            std::string text = raw;
            const std::size_t sep = raw.find("::");
            if (sep != std::string::npos) {
                category = trim(raw.substr(0, sep));
                text = trim(raw.substr(sep + 2));
            }
            if (text.empty()) {
                return "usage: memory write [category::]<text> (e.g. 学习/数学::二次方程有求根公式)";
            }
            bool duplicate = false, overflowed = false;
            if (!file.add(text, duplicate, overflowed, meta, category)) {
                return duplicate ? "already in memory.md (active; to change it use supersede, then write the new statement)"
                                 : "invalid memory text (empty, longer than 160 bytes, or bad category)";
            }
            if (!file.save()) return "cannot write memory.md";
            return std::string(overflowed ? "appended; least-recently-used note moved to warm; "
                                          : "appended to memory.md; ") +
                   summary();
        }
        if (arg.rfind("insight ", 0) == 0) {
            const std::string text = trim(arg.substr(8));
            if (text.empty()) return "usage: memory insight <text>";
            bool duplicate = false, overflowed = false;
            if (!file.insight(text, meta, duplicate, overflowed)) {
                return duplicate ? "already in insights"
                                 : "invalid insight (empty or longer than 160 bytes)";
            }
            if (!file.save()) return "cannot write memory.md";
            return std::string(overflowed ? "oldest insight moved to notes; " : "") +
                   "insight recorded; " + summary();
        }
        if (arg.rfind("pin ", 0) == 0) {
            const std::string text = trim(arg.substr(4));
            if (!file.pin(text, meta) || !file.save()) {
                return "usage: memory pin <text> (non-empty, <= 160 bytes)";
            }
            return "pinned to core; " + summary();
        }
        if (arg.rfind("supersede ", 0) == 0 || arg.rfind("replace ", 0) == 0) {
            // Entries are immutable history: "supersede <old>" marks the
            // matching entry retired (content untouched, tagged and moved to
            // Archive). "replace <old> => <new>" is a shorthand: supersede the
            // old entry, then write the new statement as a fresh entry.
            const bool replace = arg.rfind("replace ", 0) == 0;
            const std::string rest = trim(arg.substr(replace ? 8 : 10));
            std::string old_text = rest;
            std::string new_text;
            if (replace) {
                const std::size_t arrow = rest.find("=>");
                if (arrow == std::string::npos) {
                    return "usage: memory replace <old> => <new>";
                }
                old_text = trim(rest.substr(0, arrow));
                new_text = trim(rest.substr(arrow + 2));
                if (old_text.empty() || new_text.empty()) {
                    return "usage: memory replace <old> => <new>";
                }
            }
            if (old_text.empty()) return "usage: memory supersede <old>";
            std::string retired;
            if (!file.supersede(old_text, at, &retired)) {
                return "no matching active entry in memory.md";
            }
            std::string result = "superseded (kept in archive); ";
            if (replace) {
                bool duplicate = false, overflowed = false;
                if (!file.add(new_text, duplicate, overflowed, meta)) {
                    return duplicate ? "old entry superseded; new text already active"
                                     : "old entry superseded; invalid new text";
                }
                result += std::string(overflowed ? "oldest note moved to warm; " : "") +
                          "new entry written; ";
            }
            if (!file.save()) return "cannot write memory.md";
            return result + summary();
        }
        if (arg.rfind("move ", 0) == 0) {
            const std::string needle = trim(arg.substr(5));
            bool found = false;
            if (needle.empty() || !file.move_to_archive(needle, found) || !found ||
                !file.save()) {
                return "no matching note to move";
            }
            return "moved to archive; " + summary();
        }
        if (arg.rfind("remember ", 0) == 0) {
            // Remembering: recall across tiers, mark hits used, and bring
            // warm/archive hits back to Notes.
            const std::string query = trim(arg.substr(9));
            if (query.empty()) return "usage: memory remember <query>";
            const std::vector<std::string> hits = file.recall_query(query, 8, today);
            if (hits.empty()) return "nothing remembered for: " + query + "; " + summary();
            if (!file.save()) return "cannot write memory.md";
            std::string out;
            for (const std::string& hit : hits) out += hit + "\n";
            return trim(out);
        }
        if (arg.rfind("history ", 0) == 0) {
            const std::vector<std::string> lines = file.history(arg.substr(8), 12);
            if (lines.empty()) return "no history for: " + trim(arg.substr(8));
            std::string out;
            for (const std::string& line : lines) out += line + "\n";
            return trim(out);
        }
        if (arg.rfind("fold", 0) == 0) {
            if (!folded) return "nothing folded (no idle notes)";
            if (!file.save()) return "cannot write memory.md";
            return "folded " + std::to_string(folded) + " idle note(s) into warm; " + summary();
        }
        if (arg.rfind("delete ", 0) == 0) {
            // Hard delete: only for explicit user requests (prefer supersede).
            const std::string needle = trim(arg.substr(7));
            if (needle.empty()) {
                return "usage: memory delete <text>";
            }
            const std::string active = file.remove(needle, true);
            if (active.empty()) {
                return "no matching active entry in memory.md (use supersede to retire it)";
            }
            if (!file.save()) return "cannot write memory.md";
            return "deleted from memory.md; " + summary();
        }
        if (arg == "category" || arg.rfind("category ", 0) == 0) {
            const std::string rest = arg.size() > 9 ? trim(arg.substr(9)) : std::string();
            // "category" -> the taxonomy tree with active counts;
            // "category <prefix>" -> entries under a category;
            // "category <prefix> tree" -> tree; "category <prefix> <new>" is
            // not used here (use "reclassify"/"rename").
            if (rest.empty() || rest == "tree") {
                const std::vector<std::string> tree = file.category_tree();
                if (tree.empty()) return "(no categories yet; pass category::text or declare one)";
                std::string out;
                for (const std::string& line : tree) out += line + "\n";
                return trim(out) + "; " + summary();
            }
            const std::vector<std::string> lines = file.list_category(rest);
            if (lines.empty()) return "no active entries under " + rest + "; " + summary();
            std::string out;
            for (const std::string& line : lines) out += line + "\n";
            return trim(out);
        }
        if (arg.rfind("classify ", 0) == 0 || arg.rfind("reclassify ", 0) == 0) {
            // Runtime (re)classification by the model: the model may create
            // fine-grained categories as it sees fit, e.g.
            // "classify 二次方程 => 学习/数学/代数".
            const bool rename_entries = arg.rfind("reclassify ", 0) == 0;
            const std::string rest = trim(arg.substr(rename_entries ? 11 : 9));
            if (rest.find("=>") == std::string::npos) {
                return "usage: memory classify <fact> => <category>";
            }
            const std::size_t arrow = rest.find("=>");
            const std::string match = trim(rest.substr(0, arrow));
            const std::string category = trim(rest.substr(arrow + 2));
            if (match.empty() || category.empty()) {
                return "usage: memory classify <fact> => <category>";
            }
            if (!file.classify(match, category)) {
                return "no matching active entry for: " + match;
            }
            if (!file.save()) return "cannot write memory.md";
            return "classified as " + category + "; " + summary();
        }
        if (arg.rfind("rename-category ", 0) == 0) {
            const std::string rest = trim(arg.substr(16));
            const std::size_t arrow = rest.find("=>");
            if (arrow == std::string::npos) {
                return "usage: memory rename-category <old> => <new>";
            }
            const std::string from = trim(rest.substr(0, arrow));
            const std::string to = trim(rest.substr(arrow + 2));
            if (from.empty() || to.empty()) {
                return "usage: memory rename-category <old> => <new>";
            }
            const std::size_t moved = file.rename_category(from, to);
            if (moved == 0) return "no category or entries named " + from;
            if (!file.save()) return "cannot write memory.md";
            return "renamed category (" + std::to_string(moved) + " entries); " + summary();
        }
        if (arg.rfind("search ", 0) == 0) {
            const std::vector<std::string> hits = file.search(arg.substr(7), 8);
            if (hits.empty()) {
                return "no matching memory; " + summary();
            }
            std::string out;
            for (const std::string& hit : hits) out += hit + "\n";
            return trim(out);
        }
        return "usage: memory read [warm|archive] | write [category::]<text> | insight <text> | "
               "pin <text> | supersede <old> | replace <old> => <new> | move <text> | "
               "remember <query> | history <query> | category [prefix] | "
               "classify <fact> => <category> | rename-category <a> => <b> | fold | search <query>";
    }
    if (plugins_ != nullptr) {
        const std::string name(request.name.c_str(), request.name.size());
        if (const Plugin* plugin = plugins_->find(name)) {
            return plugins_->run(*plugin, args, workspace_);
        }
    }
    if (request.name.equals(kSkillTool)) {
        if (skills_ == nullptr || skills_->skills().empty()) {
            return "no skills installed (put SKILL.md under <workspace>/skills/<name>/)";
        }
        const std::string name = trim(args);
        if (name.empty() || name == "list") {
            return skills_->index_prompt();
        }
        const Skill* skill = skills_->find(name);
        if (skill == nullptr) {
            return "unknown skill: " + name + "\navailable:\n" + skills_->index_prompt();
        }
        return skills_->view(*skill);
    }
    if (request.name.equals(kBashTool)) {
        // Bounded: 10 s timeout, output capped to fit the result.
        const std::string command = "cd '" + workspace_ + "' && timeout 10 bash -c " + "'" +
                                    std::string(args) + "' 2>&1";
        FILE* pipe = popen(command.c_str(), "r");
        if (pipe == nullptr) {
            return "cannot start command";
        }
        std::string out;
        char buffer[256];
        while (out.size() < Text{}.capacity() && std::fgets(buffer, sizeof(buffer), pipe) != nullptr) {
            out += buffer;
        }
        const int status = pclose(pipe);
        out = trim(out);
        if (out.empty()) {
            return status == 0 ? "(no output)" : "command exited with status " + std::to_string(WEXITSTATUS(status));
        }
        return out;
    }
    if (request.name.equals(kWebSearchTool)) {
#if defined(AGENT_HOST_HAVE_CURL)
        const std::string query = trim(args);
        if (query.empty()) {
            return "usage: web_search <query>";
        }
        const std::string url = "https://www.bing.com/search?q=" + url_encode(query);
        std::string body, error;
        long status = 0;
        if (!http_get(url, body, status, error)) {
            return "web search failed: " + error;
        }
        if (status != 200) {
            return "web search HTTP " + std::to_string(status);
        }
        std::string results = parse_bing(body, 4);
        if (results.empty()) {
            return "no results";
        }
        return results;
#else
        return "web_search unavailable (built without libcurl)";
#endif
    }
    if (request.name.equals(kFetchUrlTool)) {
#if defined(AGENT_HOST_HAVE_CURL)
        const std::string url = trim(args);
        if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) {
            return "usage: fetch_url <http(s) URL>";
        }
        std::string body, error;
        long status = 0;
        if (!http_get(url, body, status, error)) {
            return "fetch failed: " + error;
        }
        if (status != 200) {
            return "fetch HTTP " + std::to_string(status);
        }
        // Drop scripts/styles, then strip tags and return readable text.
        std::string cleaned = body;
        for (const char* tag : {"script", "style"}) {
            const std::string open = std::string("<") + tag;
            const std::string close = std::string("</") + tag + ">";
            std::size_t start = 0;
            while ((start = cleaned.find(open, start)) != std::string::npos) {
                const std::size_t end = cleaned.find(close, start);
                if (end == std::string::npos) break;
                cleaned.erase(start, end + close.size() - start);
            }
        }
        const std::string text = html_unescape(strip_tags(cleaned));
        return text.empty() ? "(no readable text)" : text;
#else
        return "fetch_url unavailable (built without libcurl)";
#endif
    }
    return "unknown tool";
}

}  // namespace agent::host
