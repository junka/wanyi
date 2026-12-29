#include "host_tools.hpp"

#include "agent/capability.hpp"
#include "host_capabilities.hpp"
#include "hooks.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <signal.h>
#include <unistd.h>

#include <regex.h>

#if defined(AGENT_HOST_HAVE_CURL)
#include <curl/curl.h>
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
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


// --- Local image viewing helpers ------------------------------------------

std::string encode_base64(const std::string& bytes) {
    static constexpr char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    std::size_t i = 0;
    while (i + 2 < bytes.size()) {
        const unsigned v = (static_cast<unsigned char>(bytes[i]) << 16) |
                           (static_cast<unsigned char>(bytes[i + 1]) << 8) |
                           static_cast<unsigned char>(bytes[i + 2]);
        out += kTable[(v >> 18) & 63];
        out += kTable[(v >> 12) & 63];
        out += kTable[(v >> 6) & 63];
        out += kTable[v & 63];
        i += 3;
    }
    if (i + 1 == bytes.size()) {
        const unsigned v = static_cast<unsigned char>(bytes[i]) << 16;
        out += kTable[(v >> 18) & 63];
        out += kTable[(v >> 12) & 63];
        out += "==";
    } else if (i + 2 == bytes.size()) {
        const unsigned v = (static_cast<unsigned char>(bytes[i]) << 16) |
                           (static_cast<unsigned char>(bytes[i + 1]) << 8);
        out += kTable[(v >> 18) & 63];
        out += kTable[(v >> 12) & 63];
        out += kTable[(v >> 6) & 63];
        out += '=';
    }
    return out;
}

std::string image_bytes(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

// Sniff the image format from magic bytes; returns the MIME type and image
// dimensions when the header carries them.
bool image_info(const std::string& bytes, std::string& media_type, int& width, int& height) {
    const auto byte = [&bytes](std::size_t i) -> unsigned {
        return i < bytes.size() ? static_cast<unsigned char>(bytes[i]) : 0U;
    };
    if (bytes.size() >= 24 && byte(0) == 0x89 && byte(1) == 'P' && byte(2) == 'N' &&
        byte(3) == 'G') {
        media_type = "image/png";
        width = static_cast<int>((byte(16) << 24) | (byte(17) << 16) | (byte(18) << 8) |
                                 byte(19));
        height = static_cast<int>((byte(20) << 24) | (byte(21) << 16) | (byte(22) << 8) |
                                  byte(23));
        return width > 0 && height > 0;
    }
    if (bytes.size() >= 10 && (bytes.compare(0, 6, "GIF87a") == 0 ||
                               bytes.compare(0, 6, "GIF89a") == 0)) {
        media_type = "image/gif";
        width = static_cast<int>(byte(6) | (byte(7) << 8));
        height = static_cast<int>(byte(8) | (byte(9) << 8));
        return width > 0 && height > 0;
    }
    if (bytes.size() >= 4 && byte(0) == 0xFF && byte(1) == 0xD8) {
        media_type = "image/jpeg";
        for (std::size_t i = 0; i + 9 < bytes.size(); ++i) {
            if (byte(i) != 0xFF) continue;
            const unsigned marker = byte(i + 1);
            if (marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 &&
                marker != 0xCC) {
                height = static_cast<int>((byte(i + 5) << 8) | byte(i + 6));
                width = static_cast<int>((byte(i + 7) << 8) | byte(i + 8));
                return width > 0 && height > 0;
            }
        }
        return false;
    }
    if (bytes.size() >= 30 && bytes.compare(0, 4, "RIFF") == 0 &&
        bytes.compare(8, 4, "WEBP") == 0) {
        media_type = "image/webp";
        const std::string chunk = bytes.substr(12, 4);
        if (chunk == "VP8X") {
            width = 1 + static_cast<int>(byte(24) | (byte(25) << 8) | (byte(26) << 16));
            height = 1 + static_cast<int>(byte(27) | (byte(28) << 8) | (byte(29) << 16));
            return width > 0 && height > 0;
        }
        if (chunk == "VP8 " && bytes.size() >= 30) {
            width = static_cast<int>((byte(26) | (byte(27) << 8)) & 0x3FFF);
            height = static_cast<int>((byte(28) | (byte(29) << 8)) & 0x3FFF);
            return width > 0 && height > 0;
        }
        if (chunk == "VP8L" && bytes.size() >= 25) {
            const unsigned bits = byte(21) | (byte(22) << 8) | (byte(23) << 16) |
                                  (byte(24) << 24);
            width = static_cast<int>((bits & 0x3FFF) + 1);
            height = static_cast<int>(((bits >> 14) & 0x3FFF) + 1);
            return width > 0 && height > 0;
        }
        return false;
    }
    media_type.clear();
    return false;
}

std::string shell_quote_arg(const std::string& text) {
    std::string out = "'";
    for (char c : text) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    out += "'";
    return out;
}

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

std::string HostToolExecutor::run_screenshot(const std::string& args) {
    if (os_ == nullptr) return "screen capture unavailable on this platform";
    const std::string target = trim(args);
    ScreenShot shot;
    if (!os_->capture_screen(target, shot)) {
        return shot.error.empty() ? "screen capture failed" : shot.error;
    }
    last_shot_ = shot;
    ++screenshot_seq_;
    // The image itself goes to the model through the image lookup for the
    // next request; the tool result says what was captured and the mapping so
    // desktop_control coordinates can be read off the image.
    std::string mapping = "";
    if (!shot.window.empty()) {
        mapping = " (window '" + shot.window + "' at screen " +
                  std::to_string(shot.origin_x) + "," + std::to_string(shot.origin_y) + ")";
    } else if (shot.origin_x != 0 || shot.origin_y != 0) {
        mapping = " (region at screen " + std::to_string(shot.origin_x) + "," +
                  std::to_string(shot.origin_y) + ")";
    }
    return "screenshot captured" + mapping + " (" + std::to_string(shot.width) + "x" +
           std::to_string(shot.height) + ", source " + std::to_string(shot.screen_width) +
           "x" + std::to_string(shot.screen_height) +
           "): the image is attached to your next message; use its pixel coordinates with "
           "desktop_control";
}

std::string HostToolExecutor::run_ui_inspect(const std::string& args) {
    if (os_ == nullptr) return "UI inspection unavailable on this platform";
    const std::string target = trim(args);
    UiSnapshot snapshot;
    if (!os_->inspect_ui(target, snapshot)) {
        return snapshot.error.empty() ? "UI inspection failed" : snapshot.error;
    }
    // The capture behind the element rectangles is attached to the next
    // inference request via image lookup (same slot as screenshot) and also
    // becomes the coordinate frame for desktop_control clicks.
    if (snapshot.shot.ok()) {
        last_shot_ = snapshot.shot;
        ++screenshot_seq_;
    }
    for (std::size_t i = 0; i < snapshot.elements.size(); ++i) {
        snapshot.elements[i].id = "e" + std::to_string(i + 1);
    }
    // App knowledge: continue the same app's tree when the window matches;
    // a different app/window starts at its root. A navigation click armed
    // `ui_pending_child_`; tab-like clicks stay siblings (replace the last
    // path segment when the current level itself is a tab), and the level is
    // refreshed whenever its labels changed (tab switch refreshes child UI).
    // Prefer the canonical app label (WM_CLASS) over the window title so the
    // tree does not split when titles change with the open document or its
    // save state; fall back to the title, then the inspect target.
    const std::string app = !snapshot.shot.app.empty()
                                ? snapshot.shot.app
                                : (snapshot.shot.window.empty() ? target : snapshot.shot.window);
    if (!app.empty()) {
        if (ui_app_ != app) {
            ui_app_ = app;
            ui_path_.clear();
            ui_pending_child_.clear();
            ui_last_segment_tab_ = false;
        }
        // Nothing new was clicked: only the root level is refreshed when its
        // content changed; deeper levels are left to their own tab path.
        const bool pending = !ui_pending_child_.empty();
        std::vector<std::string> level_path = ui_path_;
        if (pending) {
            // A tab switch from a level whose last segment is already that
            // tab replaces it (sibling); any other navigation appends a child.
            const bool replaces_tab = ui_last_segment_tab_ && !level_path.empty() &&
                                      level_path.back() != ui_pending_child_;
            if (replaces_tab) level_path.back() = ui_pending_child_;
            else level_path.push_back(ui_pending_child_);
        }
        const std::string dir = app_dir();
        AppNote note;
        load_app_note(dir, app, note);
        std::time_t now = std::time(nullptr);
        std::tm local{};
        localtime_r(&now, &local);
        char when[32];
        std::strftime(when, sizeof(when), "%Y-%m-%d %H:%M", &local);
        char today[16];
        std::strftime(today, sizeof(today), "%Y-%m-%d", &local);
        const AppLevelNote* existing = find_level(note, level_path);
        const bool changed =
            existing == nullptr || existing->elements.empty() ||
            label_similarity(existing->elements, snapshot.elements) < 0.6;
        // On a navigation the child level is created/refreshed only when the
        // view actually changed (same view = the click did nothing or failed).
        // Without a pending navigation only the root is refreshed on change.
        if (pending ? changed : (level_path.empty() && changed)) {
            refresh_level(note, level_path, app, snapshot.elements, snapshot.shot, when, today);
        }
        if (pending) {
            ui_path_ = level_path;
            ui_pending_child_.clear();
        }
        if (note.app.empty()) note.app = app;
        save_app_note(dir, note);
    }
    last_ui_ = snapshot;
    last_ui_fresh_ = true;
    int readable = 0, editable = 0, button = 0;
    for (const UiElement& e : snapshot.elements) {
        if (e.kind == "editable") ++editable;
        else if (e.kind == "button") ++button;
        else ++readable;
    }
    const ScreenShot& shot = snapshot.shot;
    std::string header = "ui_inspect (" + snapshot.source + ", " +
                         std::to_string(snapshot.elements.size()) + " elements: " +
                         std::to_string(editable) + " editable, " +
                         std::to_string(button) + " button, " +
                         std::to_string(readable) + " readable";
    if (!shot.window.empty()) {
        header += ", window '" + shot.window + "' at screen " +
                  std::to_string(shot.origin_x) + "," + std::to_string(shot.origin_y);
    }
    if (!ui_path_.empty()) header += ", level " + path_join(ui_path_);
    header += "): image " + std::to_string(shot.width) + "x" +
              std::to_string(shot.height) + " attached to your next message. Each element has "
              "an id usable with ui_control (e.g. ui_control click e3, ui_control set_text e2 | "
              "text). Coordinates are in that image's pixels; desktop_control clicks map them "
              "back to the screen. F=focused, D=disabled, C=checked.";
    // Upper bound: the tool result is one Text (2 KiB in the host runtime);
    // keep editable/button elements first, then readable text, in reading
    // order, within the capacity.
    std::string out = header;
    const std::size_t cap = Text{}.capacity() > 64 ? Text{}.capacity() - 1 : 1024;
    const char* kMarker = "\n... (more elements omitted)";
    bool truncated = false;
    const auto omit = [&]() {
        if (truncated) return;
        truncated = true;
        if (out.size() + std::strlen(kMarker) <= cap) out += kMarker;
        else {
            const std::size_t keep = cap > std::strlen(kMarker)
                                         ? cap - std::strlen(kMarker)
                                         : 0;
            if (out.size() > keep) out.resize(keep);
            out += kMarker;
        }
    };
    const auto append_group = [&](const char* kind, const char* heading) {
        bool printed_heading = false;
        for (const UiElement& e : snapshot.elements) {
            if (e.kind != kind) continue;
            std::string label = e.label;
            if (label.size() > 80) {
                // Clip on a UTF-8 boundary; for terminal scrollback the most
                // recent lines are at the tail, so keep both ends.
                const auto utf8_back = [](const std::string& s, std::size_t pos) {
                    while (pos > 0 && (static_cast<unsigned char>(s[pos]) & 0xC0) == 0x80) --pos;
                    return pos;
                };
                const std::size_t tail_start = utf8_back(label, label.size() - 56);
                const std::size_t head_end = utf8_back(label, 20);
                label = label.substr(0, head_end) + "..." + label.substr(tail_start);
            }
            const std::string line =
                std::string("\n[") + e.id + " " + kind + "] " + std::to_string(e.x) + "," +
                std::to_string(e.y) + " " + std::to_string(e.width) + "x" +
                std::to_string(e.height) + (e.flags.empty() ? "" : " " + e.flags) + " " +
                e.role + ": " + label;
            if (out.size() + line.size() + std::strlen(kMarker) > cap) {
                omit();
                return false;
            }
            if (!printed_heading) {
                out += "\n";
                out += heading;
                printed_heading = true;
            }
            out += line;
        }
        return true;
    };
    if (append_group("editable", "Editable:")) {
        if (append_group("button", "Buttons:")) append_group("readable", "Readable:");
    }
    return out;
}

std::string HostToolExecutor::run_ui_control(const std::string& args) {
    if (os_ == nullptr) return "UI control unavailable on this platform";
    if (!last_ui_fresh_ || last_ui_.elements.empty()) {
        return "no fresh UI snapshot: call ui_inspect first (ui_control uses the ids it returns)";
    }
    // Syntax: <action> <element id> [| <text>]
    //   click e3 | right_click e3 | double_click e3 | activate e3
    //   focus e2 | set_text e2 | hello | type e2 | more text
    const std::string arg = trim(args);
    const std::size_t sp = arg.find(' ');
    if (sp == std::string::npos) {
        return "usage: ui_control click|right_click|double_click|activate|focus <id> | "
               "set_text|type <id> | <text>";
    }
    const std::string action = arg.substr(0, sp);
    std::string rest = trim(arg.substr(sp + 1));
    if (action != "click" && action != "right_click" && action != "double_click" &&
        action != "activate" && action != "focus" && action != "set_text" &&
        action != "type") {
        return "unknown ui_control action '" + action +
               "' (click, right_click, double_click, activate, focus, set_text, type)";
    }
    std::string id = rest;
    std::string text;
    const std::size_t bar = rest.find('|');
    if (bar != std::string::npos) {
        id = trim(rest.substr(0, bar));
        text = trim(rest.substr(bar + 1));
    }
    if (!id.empty() && id[0] == '@') id.erase(0, 1);
    const UiElement* element = nullptr;
    for (const UiElement& e : last_ui_.elements) {
        if (e.id == id) {
            element = &e;
            break;
        }
    }
    if (element == nullptr) {
        return "unknown element id '" + id + "': call ui_inspect again for fresh ids";
    }
    if ((action == "set_text" || action == "type") && bar == std::string::npos) {
        return "usage: ui_control " + action + " <id> | <text>";
    }
    // Map the image-space rectangle to screen pixels using the snapshot's
    // capture (the same mapping desktop_control uses).
    const ScreenShot& shot = last_ui_.shot;
    const int sx = static_cast<int>(std::llround(element->x * shot.scale_x())) + shot.origin_x;
    const int sy = static_cast<int>(std::llround(element->y * shot.scale_y())) + shot.origin_y;
    const int sw = static_cast<int>(std::llround(element->width * shot.scale_x()));
    const int sh = static_cast<int>(std::llround(element->height * shot.scale_y()));
    UiActionRequest request;
    request.element = *element;
    request.element.x = sx;
    request.element.y = sy;
    request.element.width = sw;
    request.element.height = sh;
    request.window = shot.window;
    request.window_id = shot.window_id;
    request.pid = shot.pid;
    request.x = shot.origin_x;
    request.y = shot.origin_y;
    request.width = shot.screen_width;
    request.height = shot.screen_height;
    request.action = action;
    request.text = text;
    UiActionResult result;
    if (!os_->ui_action(request, result)) {
        return result.error.empty() ? "UI action failed" : result.error;
    }
    // The layout may have changed (menus, navigation): ids from the old
    // snapshot are no longer trustworthy.
    last_ui_fresh_ = false;
    // Learn the click into the app's UI knowledge tree. A navigation-like
    // element (tab/menu/link) arms a child level; the next ui_inspect
    // refreshes it when the view changed (tab switches refresh child UI).
    const bool navigation =
        action == "click" || action == "activate" || action == "double_click"
            ? is_navigation_role(element->kind, element->role)
            : false;
    if (action != "set_text" && action != "type" && action != "focus") {
        learn_after_ui_action(*element, navigation);
        if (navigation) {
            ui_pending_child_ = element->label;
            ui_last_segment_tab_ = is_tab_role(element->kind, element->role);
        }
    }
    const std::string label = element->label.empty() ? element->id : "'" + element->label + "'";
    return "ui_control " + action + " on " + element->id + " " +
           std::string("(") + element->kind + " " + element->role + " " + label + ") via " +
           result.how + ": " + result.detail;
}

std::string HostToolExecutor::app_dir() const {
    if (const char* env = getenv("WANYI_APP_KNOWLEDGE_DIR"); env != nullptr && *env != '\0') {
        return env;
    }
    if (!home_.empty()) return (std::filesystem::path(home_) / ".wanyi-host" / "apps").string();
    return app_knowledge_dir();
}

void HostToolExecutor::learn_after_ui_action(const UiElement& clicked, bool navigation) {
    (void)navigation;
    if (last_ui_.shot.width <= 0 || last_ui_.elements.empty()) return;
    const std::string app = !ui_app_.empty()
                                ? ui_app_
                                : (!last_ui_.shot.app.empty()
                                       ? last_ui_.shot.app
                                       : (last_ui_.shot.window.empty() ? std::string()
                                                                       : last_ui_.shot.window));
    if (app.empty()) return;
    const std::string dir = app_dir();
    AppNote note;
    load_app_note(dir, app, note);
    if (note.app.empty()) note.app = app;
    std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_r(&now, &local);
    char when[32];
    std::strftime(when, sizeof(when), "%Y-%m-%d %H:%M", &local);
    char today[16];
    std::strftime(today, sizeof(today), "%Y-%m-%d", &local);
    // The click belongs to the level currently shown. A navigation click also
    // arms ui_pending_child_; the next ui_inspect creates/refreshes the child
    // level when the view changed (handled there).
    record_click(note, ui_path_, clicked, last_ui_.shot, when, today);
    save_app_note(dir, note);
}

std::string HostToolExecutor::run_app_knowledge(const std::string& args) {
    const std::string arg = trim(args);
    const std::string dir = app_dir();
    if (arg.empty() || arg == "list") {
        const std::string list = list_app_knowledge(dir);
        return list.empty() ? "(no app knowledge yet; use ui_inspect + ui_control first)" : list;
    }
    if (arg.rfind("search ", 0) == 0) {
        const std::string query = trim(arg.substr(7));
        // search <query> or search <app> | <query>
        std::string app;
        std::string term = query;
        const std::size_t bar = query.find('|');
        if (bar != std::string::npos) {
            app = trim(query.substr(0, bar));
            term = trim(query.substr(bar + 1));
        }
        const std::string found = search_app_knowledge(dir, app, term, 20);
        return found.empty() ? "no matching app knowledge" : found;
    }
    if (arg.rfind("show ", 0) == 0) {
        const std::string app = trim(arg.substr(5));
        AppNote note;
        load_app_note(dir, app, note);
        if (note.levels.empty()) return "no app knowledge for '" + app + "'";
        std::string out = note.app + " (" + std::to_string(note.levels.size()) + " levels)";
        for (const AppLevelNote& level : note.levels) {
            out += "\n[" + (level.path.empty() ? "/" : path_join(level.path)) + "] " +
                   std::to_string(level.elements.size()) + " elements";
            for (const AppElementNote& e : level.elements) {
                if (out.size() > Text{}.capacity() - 48) break;
                out += "\n  " + e.kind + " " + e.role + ": " + e.label;
            }
        }
        return out;
    }
    return "usage: app_knowledge [list | show <app> | search [<app> |] <query>]";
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
        return "usage: desktop_control [window <target>;] move x y | "
               "click x y [left|right|middle|double] | drag x1 y1 x2 y2 | "
               "scroll [x y] up|down|left|right [n] | type <text> | key <name> | "
               "keydown|keyup <key>; separate several actions with ';'";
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
            const long origin = x_axis ? last_shot_.origin_x : last_shot_.origin_y;
            t = std::to_string(origin + static_cast<long>(std::llround(value * factor)));
            ++scaled;
        }
        text = action;
        for (const std::string& t : tokens) text += " " + t;
    };
    // Active background window target: when set by a `window <target>`
    // directive, actions go to that window via desktop_input_window (no
    // pointer/focus takeover) instead of the global XTest input.
    std::string window_target;
    // Map image coordinates (from the last screenshot) to screen pixels.
    const auto dispatch = [&](std::string segment) -> std::string {
        if (segment.rfind("move ", 0) == 0 || segment.rfind("click ", 0) == 0) {
            scale_numbers(segment, 2);
        } else if (segment.rfind("drag ", 0) == 0) {
            scale_numbers(segment, 4);
        } else if (segment.rfind("scroll ", 0) == 0) {
            // scroll [x y] direction [n]: only x,y are coordinates; the direction
            // and the repeat count are words/plain numbers and stay untouched.
            std::istringstream is(segment);
            std::string action, first;
            is >> action >> first;
            char* end = nullptr;
            (void)std::strtod(first.c_str(), &end);
            if (!first.empty() && end != first.c_str() && *end == '\0' && last_shot_.ok()) {
                scale_numbers(segment, 2);
            }
        }
        if (!window_target.empty()) return os_->desktop_input_window(window_target, segment);
        return os_->desktop_input(segment);
    };
    // One call can carry several actions separated by ';' (e.g. a keyboard
    // sequence for a modal editor: "key F3; type add cube; key Return"), so a
    // multi-step UI workflow fits the turn's bounded tool steps. A ';' inside
    // `type <text>` stays literal unless the next word is an action keyword.
    static const char* const kActions[] = {"move", "click",       "drag", "scroll", "type",
                                           "key",  "keydown",     "keyup", "window"};
    const auto starts_action = [&](const std::string& text) {
        std::istringstream is(text);
        std::string word;
        is >> word;
        for (const char* action : kActions) {
            if (word == action) return true;
        }
        return false;
    };
    std::vector<std::string> segments;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= command.size(); ++i) {
        const bool at_end = i == command.size();
        if (!at_end && command[i] != ';') continue;
        const std::string piece = trim(command.substr(start, i - start));
        if (at_end) {
            if (!piece.empty()) segments.push_back(piece);
            break;
        }
        const std::string next = trim(command.substr(i + 1));
        // A ';' inside `type <text>` stays literal when the next word is not
        // an action keyword.
        if (piece.rfind("type ", 0) == 0 && !starts_action(next)) continue;
        if (!piece.empty()) segments.push_back(piece);
        start = i + 1;
    }
    if (segments.empty()) return "usage: desktop_control <action>; separate several with ';'";
    // A `window <target>` segment switches to background input for that
    // window (same target matching as screenshot: title, WM_CLASS, window id).
    // It can appear anywhere in the chain; `window;` with no name restores
    // global input.
    std::size_t action_count = 0;
    std::string last_result = "done";
    for (std::size_t i = 0; i < segments.size(); ++i) {
        std::istringstream word_is(segments[i]);
        std::string word;
        word_is >> word;
        if (word == "window") {
            std::string target = trim(segments[i].substr(6));
            if (target.size() >= 2 && target.front() == '"' && target.back() == '"') {
                target = trim(target.substr(1, target.size() - 2));
            }
            window_target = target;
            continue;
        }
        const std::string result = dispatch(segments[i]);
        ++action_count;
        if (result != "done") {
            if (segments.size() == 1) return result;
            return "action " + std::to_string(action_count) + " ('" + segments[i] +
                   "') failed: " + result;
        }
        last_result = result;
    }
    if (action_count == 0) {
        return "usage: desktop_control window <target>; <action>...";
    }
    if (action_count == 1) return last_result;
    return "done (" + std::to_string(action_count) + " actions)";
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
    if (source == "apps") return os_->list_apps(rest);
    if (source == "location" || source == "time") return os_->location();
    return "usage: os_lookup system | calendar [query] | contacts [query] | apps [query] | "
           "location";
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


bool HostToolExecutor::job_running(Job& job) {
    if (job.pid <= 0 || job.reaped) return false;
    int status = 0;
    const pid_t done = waitpid(static_cast<pid_t>(job.pid), &status, WNOHANG);
    if (done == 0) return true;
    if (done == static_cast<pid_t>(job.pid)) {
        job.reaped = true;
        job.status = status;
        return false;
    }
    // ECHILD / ESRCH: the process is gone (e.g. reaped elsewhere).
    job.reaped = true;
    job.status = 0;
    return false;
}

HostToolExecutor::Job* HostToolExecutor::find_job(int id) {
    for (Job& job : jobs_) {
        if (job.used && job.id == id) return &job;
    }
    return nullptr;
}

std::string HostToolExecutor::job_state(Job& job) {
    if (job_running(job)) return "running";
    if (job.killed) return "killed";
    if (job.reaped && WIFEXITED(job.status)) {
        return WEXITSTATUS(job.status) == 0 ? "done" : "failed";
    }
    if (job.reaped && WIFSIGNALED(job.status)) return "killed";
    return "done";
}

std::string HostToolExecutor::job_tail(const Job& job, std::size_t max_bytes) const {
    std::ifstream in(job.log_path, std::ios::binary);
    if (!in) return "(no log)";
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    if (size <= 0) return "(no output)";
    const std::size_t want =
        static_cast<std::size_t>(size) > max_bytes ? max_bytes : static_cast<std::size_t>(size);
    in.seekg(size - static_cast<std::streamoff>(want));
    std::string out(want, '\0');
    in.read(out.data(), static_cast<std::streamsize>(want));
    out.resize(static_cast<std::size_t>(in.gcount()));
    // Cut on a UTF-8 boundary when only the tail is shown.
    if (static_cast<std::size_t>(size) > max_bytes) {
        std::size_t skip = 0;
        while (skip < out.size() && (static_cast<unsigned char>(out[skip]) & 0xC0) == 0x80) ++skip;
        out.erase(0, skip);
        out += "\n... (tail only)";
    }
    return out;
}

std::string HostToolExecutor::run_job(const std::string& args) {
    const std::string arg = trim(args);
    if (arg.empty() || arg == "list") {
        std::size_t active = 0;
        for (Job& job : jobs_) {
            if (job.used && job_running(job)) ++active;
        }
        if (active == 0) {
            bool any = false;
            for (Job& job : jobs_) {
                if (job.used && job_state(job) == "running") {
                    any = true;
                    break;
                }
            }
            if (!any) return "(no running jobs)";
        }
        std::string out;
        for (Job& job : jobs_) {
            if (!job.used) continue;
            const std::string state = job_state(job);
            std::string line = "job " + std::to_string(job.id) + " " + state + " pid " +
                               std::to_string(job.pid) + " (log " + job.log_path + "): " +
                               job.command.substr(0, 80);
            if (out.size() + line.size() + 1 > Text{}.capacity()) break;
            out += line + "\n";
        }
        return out.empty() ? "(no jobs)" : trim(out);
    }
    if (arg.rfind("run ", 0) == 0) {
        const std::string command = trim(arg.substr(4));
        if (command.empty()) return "usage: job run <command>";
        Job* slot = nullptr;
        for (Job& candidate : jobs_) {
            if (!candidate.used) {
                slot = &candidate;
                break;
            }
        }
        if (slot == nullptr) {
            // Reuse the oldest finished slot so the 8-entry table never wedges.
            for (Job& candidate : jobs_) {
                if (candidate.used && !job_running(candidate)) {
                    slot = &candidate;
                    break;
                }
            }
        }
        if (slot == nullptr) {
            return "job table is full; wait for or kill a job first (job list)";
        }
        const int id = next_job_id_++;
        const std::filesystem::path dir = std::filesystem::path(workspace_) / ".wanyi_jobs";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        const std::string log = (dir / ("job-" + std::to_string(id) + ".log")).string();
        // Detach into its own session so it survives the tool call, with stdin
        // /dev/null and stdout+stderr appended to the log file.
        const std::string shell = "cd " + shell_quote_arg(workspace_) + " && exec bash -c " +
                                  shell_quote_arg(command) + " > " + shell_quote_arg(log) +
                                  " 2>&1";
        const pid_t pid = fork();
        if (pid < 0) return "cannot start job: fork failed";
        if (pid == 0) {
            setsid();
            const int devnull = open("/dev/null", O_RDONLY);
            if (devnull >= 0) {
                dup2(devnull, STDIN_FILENO);
                if (devnull > 2) close(devnull);
            }
            execl("/bin/sh", "sh", "-c", shell.c_str(), static_cast<char*>(nullptr));
            _exit(127);
        }
        *slot = Job{};
        slot->id = id;
        slot->pid = static_cast<int>(pid);
        slot->used = true;
        slot->command = command;
        slot->log_path = log;
        return "job " + std::to_string(id) + " started (pid " + std::to_string(pid) +
               "); log " + log + "; poll with job status " + std::to_string(id) +
               " or job wait " + std::to_string(id) + " [seconds]";
    }
    std::istringstream is(arg);
    std::string action;
    is >> action;
    if (action == "status" || action == "wait" || action == "log" || action == "kill") {
        int id = 0;
        is >> id;
        Job* job = id > 0 ? find_job(id) : nullptr;
        if (job == nullptr) return "unknown job id: use job list";
        if (action == "status") {
            const std::string state = job_state(*job);
            const std::string tail = job_running(*job) ? job_tail(*job, 600) : job_tail(*job, 1200);
            return "job " + std::to_string(job->id) + " " + state + " (pid " +
                   std::to_string(job->pid) + "): " + job->command + "\n" + tail;
        }
        if (action == "wait") {
            int seconds = 10;
            is >> seconds;
            seconds = std::max(0, std::min(120, seconds));
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::seconds(seconds);
            while (job_running(*job)) {
                if (std::chrono::steady_clock::now() >= deadline) {
                    return "job " + std::to_string(job->id) + " still running after " +
                           std::to_string(seconds) + "s (pid " + std::to_string(job->pid) +
                           ")\n" + job_tail(*job, 600);
                }
                usleep(100000);
            }
            const std::string state = job_state(*job);
            return "job " + std::to_string(job->id) + " " + state + " (pid " +
                   std::to_string(job->pid) + "): " + job->command + "\n" +
                   job_tail(*job, 1200);
        }
        if (action == "log") {
            return job_tail(*job, 1500);
        }
        // kill
        if (job_running(*job)) {
            // The job runs as a session leader: signal the whole process group.
            if (kill(-static_cast<pid_t>(job->pid), SIGTERM) != 0) {
                kill(static_cast<pid_t>(job->pid), SIGTERM);
            }
            job->killed = true;
            for (int i = 0; i < 10 && job_running(*job); ++i) usleep(50000);
            if (job_running(*job)) {
                if (kill(-static_cast<pid_t>(job->pid), SIGKILL) != 0) {
                    kill(static_cast<pid_t>(job->pid), SIGKILL);
                }
                (void)job_running(*job);
            }
        }
        return "job " + std::to_string(job->id) + " " + job_state(*job);
    }
    return "usage: job run <command> | list | status <id> | wait <id> [seconds] | log <id> | "
           "kill <id>";
}

std::string HostToolExecutor::run_view_image(const std::string& args) {
    // Syntax: <path> [max_edge|native]. The image is kept in last_view_ with
    // its base64 payload and attached to the next inference request; a large
    // image is downscaled through ffmpeg to max_edge (default 1280).
    std::istringstream is(trim(args));
    std::string path;
    std::string option;
    is >> path;
    is >> option;
    if (path.empty()) return "usage: view_image <path> [max_edge|native]";
    const std::string full = resolve(path);
    if (full.empty()) return "path is outside the workspace or invalid";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(full, ec)) {
        return "cannot read image: " + path;
    }
    std::string bytes = image_bytes(full);
    if (bytes.empty()) return "cannot read image: " + path;
    int max_edge = option == "native" ? 0 : 1280;
    if (!option.empty() && option != "native") {
        const bool digits = std::all_of(option.begin(), option.end(),
                                        [](unsigned char c) { return c >= '0' && c <= '9'; });
        if (digits) max_edge = std::max(64, std::min(4096, std::atoi(option.c_str())));
    }
    std::string media_type;
    int width = 0, height = 0;
    if (!image_info(bytes, media_type, width, height)) {
        return "not a png/jpeg/webp/gif image: " + path;
    }
    // Downscale through ffmpeg when requested and the image is larger than
    // max_edge (the model needs a readable, bounded payload).
    if (max_edge > 0 && std::max(width, height) > max_edge) {
        const std::string in = shell_quote_arg(full);
        const std::string out = "/tmp/wanyi_host_view_" + std::to_string(getpid()) + ".png";
        const std::string scale = std::to_string(max_edge) + ":-2";
        const std::string cmd = "timeout 10 ffmpeg -hide_banner -loglevel error -i " + in +
                                " -vf 'scale=" + scale + ":force_original_aspect_ratio=decrease' "
                                "-frames:v 1 -y " + shell_quote_arg(out);
        if (std::system(cmd.c_str()) == 0) {
            std::string scaled = image_bytes(out);
            std::string scaled_type;
            int sw = 0, sh = 0;
            if (image_info(scaled, scaled_type, sw, sh)) {
                bytes = std::move(scaled);
                media_type = scaled_type;
                width = sw;
                height = sh;
            }
        }
        std::remove(out.c_str());
    }
    constexpr std::size_t kMaxBytes = 6 * 1024 * 1024;
    if (bytes.size() > kMaxBytes) {
        return "image is too large (" + std::to_string(bytes.size()) +
               " bytes); pass a max edge like view_image " + path + " 1280";
    }
    ScreenShot view;
    view.base64 = encode_base64(bytes);
    view.media_type = media_type;
    view.width = width;
    view.height = height;
    view.screen_width = width;
    view.screen_height = height;
    view.image_path = full;
    view.window = path;
    last_view_ = std::move(view);
    ++view_seq_;
    return "image " + path + " (" + std::to_string(width) + "x" + std::to_string(height) + ", " +
           media_type + ", " + std::to_string(bytes.size()) +
           " bytes) attached to your next message";
}

std::string HostToolExecutor::run_browser(const std::string& args) {
    // Syntax: text|links|html <http(s) URL> [wait_ms]
    //         eval <http(s) URL> <js expression>
    //         shot <http(s) URL> <out.png> [width height [wait_ms]]
    //         login [url] | status
    // Chrome runs headless through browser_cdp.py (CDP over stdlib WebSocket)
    // on a persistent profile so signed-in sessions survive between calls;
    // `login` opens a visible Chrome on that same profile for the user.
    std::istringstream is(trim(args));
    std::string command;
    is >> command;
    if (command.empty()) {
        return "usage: browser text|links|html|eval|shot|login|status ...";
    }
    const auto allowed_url = [](const std::string& url) {
        return url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0;
    };
    // Locate the helper script beside the binary, in the source tree, or in
    // the user's host dir (same lookup order as ui_inspect.py / mail_imap.py).
    const auto script_path = [this]() {
        const char* env = getenv("WANYI_BROWSER_SCRIPT");
        if (env != nullptr && *env != '\0') return std::string(env);
#ifdef WANYI_HOST_BROWSER_SCRIPT_PATH
        if (access(WANYI_HOST_BROWSER_SCRIPT_PATH, R_OK) == 0) {
            return std::string(WANYI_HOST_BROWSER_SCRIPT_PATH);
        }
#endif
        const char* source = getenv("WANYI_SOURCE_DIR");
        if (source != nullptr && *source != '\0') {
            const std::string candidate = std::string(source) + "/platform/host/browser_cdp.py";
            if (access(candidate.c_str(), R_OK) == 0) return candidate;
        }
        if (!home_.empty()) {
            const std::string candidate = home_ + "/.wanyi-host/browser_cdp.py";
            if (access(candidate.c_str(), R_OK) == 0) return candidate;
        }
        return std::string("platform/host/browser_cdp.py");
    };
    const char* py_env = getenv("WANYI_UI_PYTHON");
    const std::string python = py_env != nullptr && *py_env != '\0' ? py_env : "python3";
    const std::string script = script_path();
    if (access(script.c_str(), R_OK) != 0) {
        return "browser helper missing: " + script;
    }
    // Build the helper argv with every argument shell-quoted; the helper
    // itself launches Chrome (headless, persistent profile) and prints one
    // result bounded to 200 KB, which the executor then cuts to Text.
    std::vector<std::string> argv{python, script, command};
    if (command == "status") {
        // no arguments
    } else if (command == "login") {
        std::string url;
        is >> url;
        if (!url.empty()) {
            if (!allowed_url(url)) return "browser login only accepts http(s) URLs";
            argv.push_back(url);
        }
    } else if (command == "text" || command == "links" || command == "html") {
        std::string url;
        std::string wait;
        is >> url >> wait;
        if (url.empty()) return "usage: browser " + command + " <http(s) URL> [wait_ms]";
        if (!allowed_url(url)) return "browser URL must start with http:// or https://";
        argv.push_back(url);
        if (!wait.empty()) {
            const bool digits = std::all_of(wait.begin(), wait.end(), [](unsigned char c) {
                return c >= '0' && c <= '9';
            });
            if (!digits) return "wait_ms must be a number of milliseconds";
            argv.push_back(wait);
        }
    } else if (command == "eval") {
        std::string url;
        is >> url;
        if (url.empty() || !allowed_url(url)) return "usage: browser eval <http(s) URL> <js>";
        std::string rest;
        std::getline(is, rest);
        const std::string js = trim(rest);
        if (js.empty()) return "usage: browser eval <http(s) URL> <js>";
        argv.push_back(url);
        argv.push_back(js);
    } else if (command == "shot") {
        std::string url;
        std::string out;
        std::string width;
        std::string height;
        std::string wait;
        is >> url >> out >> width >> height >> wait;
        if (url.empty() || out.empty()) {
            return "usage: browser shot <http(s) URL> <out.png> [width height [wait_ms]]";
        }
        if (!allowed_url(url)) return "browser URL must start with http:// or https://";
        const std::string full = resolve(out);
        if (full.empty()) return "path is outside the workspace or invalid";
        argv.push_back(url);
        argv.push_back(full);
        if (!width.empty() || !height.empty()) {
            if (width.empty() || height.empty()) {
                return "usage: browser shot <http(s) URL> <out.png> [width height [wait_ms]]";
            }
            argv.push_back(width);
            argv.push_back(height);
            if (!wait.empty()) argv.push_back(wait);
        }
    } else {
        return "usage: browser text|links|html|eval|shot|login|status ...";
    }
    std::string command_line = "PATH=" + shell_quote_arg(getenv("PATH") != nullptr ? getenv("PATH") : "/usr/bin:/bin") + " ";
    command_line += "timeout 45 " + shell_quote_arg(python) + " " + shell_quote_arg(script);
    for (std::size_t i = 2; i < argv.size(); ++i) {
        command_line += " " + shell_quote_arg(argv[i]);
    }
    command_line += " 2>&1";
    FILE* pipe = popen(command_line.c_str(), "r");
    if (pipe == nullptr) return "cannot start browser helper";
    std::string output;
    char buffer[4096];
    while (output.size() < 256 * 1024) {
        const std::size_t got = std::fread(buffer, 1, sizeof(buffer), pipe);
        if (got == 0) break;
        output.append(buffer, got);
    }
    const int status = pclose(pipe);
    output = trim(output);
    if (output.empty()) {
        return "browser command returned no output (status " + std::to_string(status) + ")";
    }
    if (status == 124) {
        return "browser command timed out after 45s: " + output;
    }
    if (command == "shot" && output.rfind("shot ", 0) == 0) {
        // Attach the captured page image to the next request, like view_image.
        std::string out_path;
        {
            std::istringstream in(args);
            std::string cmd, url, rel, w, h, wait;
            in >> cmd >> url >> rel;
            out_path = rel;
        }
        if (!out_path.empty()) {
            const std::string attached = run_view_image(out_path);
            if (attached.find("attached") != std::string::npos) {
                output += "; " + attached;
            }
        }
    }
    return output;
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
    if (request.name.equals(kLaunchAppTool)) {
        if (os_ == nullptr) return "OS primitives unavailable on this platform";
        return os_->launch_app(trim(args));
    }
    if (request.name.equals(kWindowControlTool)) {
        if (os_ == nullptr) return "OS primitives unavailable on this platform";
        return os_->window_control(trim(args));
    }
    if (request.name.equals(kSystemActionTool)) {
        if (os_ == nullptr) return "OS primitives unavailable on this platform";
        return os_->system_action(trim(args));
    }
    if (request.name.equals(kMessagingTool)) {
        if (os_ == nullptr) return "messaging unavailable on this platform";
        return os_->messaging(trim(args));
    }
    if (request.name.equals(kScreenshotTool)) {
        return run_screenshot(args);
    }
    if (request.name.equals(kUiInspectTool)) {
        return run_ui_inspect(args);
    }
    if (request.name.equals(kUiControlTool)) {
        return run_ui_control(args);
    }
    if (request.name.equals(kAppKnowledgeTool)) {
        return run_app_knowledge(args);
    }
    if (request.name.equals(kCameraTool)) {
        return run_camera();
    }
    if (request.name.equals(kDesktopControlTool)) {
        return run_desktop_control(args);
    }
    if (request.name.equals(kMemoryTool)) {
        agent::LongTermMemory* mem = long_term_memory_;
        if (mem == nullptr) return "memory unavailable";
        if (!mem->load()) return "cannot load memory.md";
        const std::string arg = trim(args);
        // Every recorded line carries when and where: "[YYYY-MM-DD HH:MM @place]".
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
        const std::size_t folded = mem->fold(today, kLongTermFoldIdleDays);
        if (folded > 0) (void)mem->save();
        MemoryText summary_text;
        mem->summary(summary_text);
        const auto summary = [&summary_text]() {
            return std::string(summary_text.c_str(), summary_text.size());
        };
        const auto first_word = [](const std::string& text, std::string& rest) {
            const std::size_t sp = text.find(' ');
            if (sp == std::string::npos) return text;
            rest = trim(text.substr(sp + 1));
            return text.substr(0, sp);
        };
        if (arg.empty() || arg.rfind("read", 0) == 0) {
            std::string rest;
            const std::string sub = first_word(arg, rest);
            MemoryText out;
            if (sub == "read" && rest.find("warm") != std::string::npos) {
                if (mem->count(MemoryTier::warm) == 0) return "(warm pool is empty)";
                if (!mem->read_tier(MemoryTier::warm, out)) return "memory.md read failed";
                return std::string(out.c_str(), out.size());
            }
            if (sub == "read" && rest.find("archive") != std::string::npos) {
                if (mem->count(MemoryTier::archive) == 0) return "(archive is empty)";
                if (!mem->read_tier(MemoryTier::archive, out)) return "memory.md read failed";
                return std::string(out.c_str(), out.size());
            }
            if (mem->count(MemoryTier::core) == 0 && mem->count(MemoryTier::insights) == 0 &&
                mem->count(MemoryTier::notes) == 0 && mem->count(MemoryTier::warm) == 0 &&
                mem->count(MemoryTier::archive) == 0) {
                return "(memory.md is empty)";
            }
            if (!mem->read_view(out)) return "memory.md read failed";
            return std::string(out.c_str(), out.size());
        }
        if (arg.rfind("write ", 0) == 0) {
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
            if (!mem->add(text.c_str(), text.size(), meta.c_str(), category.c_str(), duplicate,
                          overflowed)) {
                return duplicate ? "already in memory.md (active; to change it use supersede, then write the new statement)"
                                 : "invalid memory text (empty, longer than 160 bytes, or bad category)";
            }
            if (!mem->save()) return "cannot write memory.md";
            return std::string(overflowed ? "appended; least-recently-used note moved to warm; "
                                          : "appended to memory.md; ") +
                   summary();
        }
        if (arg.rfind("insight ", 0) == 0) {
            const std::string text = trim(arg.substr(8));
            if (text.empty()) return "usage: memory insight <text>";
            bool duplicate = false, overflowed = false;
            if (!mem->insight(text.c_str(), text.size(), meta.c_str(), duplicate, overflowed)) {
                return duplicate ? "already in insights"
                                 : "invalid insight (empty or longer than 160 bytes)";
            }
            if (!mem->save()) return "cannot write memory.md";
            return std::string(overflowed ? "oldest insight moved to notes; " : "") +
                   "insight recorded; " + summary();
        }
        if (arg.rfind("pin ", 0) == 0) {
            const std::string text = trim(arg.substr(4));
            if (!mem->pin(text.c_str(), text.size(), meta.c_str()) || !mem->save()) {
                return "usage: memory pin <text> (non-empty, <= 160 bytes)";
            }
            return "pinned to core; " + summary();
        }
        if (arg.rfind("supersede ", 0) == 0 || arg.rfind("replace ", 0) == 0) {
            const bool replace = arg.rfind("replace ", 0) == 0;
            const std::string rest = trim(arg.substr(replace ? 8 : 10));
            std::string old_text = rest;
            std::string new_text;
            if (replace) {
                const std::size_t arrow = rest.find("=>");
                if (arrow == std::string::npos) return "usage: memory replace <old> => <new>";
                old_text = trim(rest.substr(0, arrow));
                new_text = trim(rest.substr(arrow + 2));
                if (old_text.empty() || new_text.empty()) {
                    return "usage: memory replace <old> => <new>";
                }
            }
            if (old_text.empty()) return "usage: memory supersede <old>";
            MemoryLine match;
            if (!match.assign(old_text.c_str(), old_text.size())) return "fact text too long";
            MemoryLine retired;
            if (!mem->supersede(match, at.c_str(), &retired)) {
                return "no matching active entry in memory.md";
            }
            std::string result = "superseded (kept in archive); ";
            if (replace) {
                bool duplicate = false, overflowed = false;
                if (!mem->add(new_text.c_str(), new_text.size(), meta.c_str(), "", duplicate,
                              overflowed)) {
                    return duplicate ? "old entry superseded; new text already active"
                                     : "old entry superseded; invalid new text";
                }
                result += std::string(overflowed ? "oldest note moved to warm; " : "") +
                          "new entry written; ";
            }
            if (!mem->save()) return "cannot write memory.md";
            return result + summary();
        }
        if (arg.rfind("move ", 0) == 0) {
            const std::string needle = trim(arg.substr(5));
            MemoryLine match;
            bool found = false;
            if (needle.empty() || !match.assign(needle.c_str(), needle.size()) ||
                !mem->move_to_archive(match, found) || !found || !mem->save()) {
                return "no matching note to move";
            }
            return "moved to archive; " + summary();
        }
        if (arg.rfind("remember ", 0) == 0) {
            const std::string query = trim(arg.substr(9));
            if (query.empty()) return "usage: memory remember <query>";
            MemoryText out;
            if (!mem->recall_query(query.c_str(), today, 8, out)) return "remember failed";
            if (out.empty()) return "nothing remembered for: " + query + "; " + summary();
            if (!mem->save()) return "cannot write memory.md";
            return std::string(out.c_str(), out.size());
        }
        if (arg.rfind("history ", 0) == 0) {
            MemoryText out;
            if (!mem->history(arg.substr(8).c_str(), 12, out)) return "history failed";
            if (out.empty()) return "no history for: " + trim(arg.substr(8));
            return std::string(out.c_str(), out.size());
        }
        if (arg == "category" || arg.rfind("category ", 0) == 0) {
            const std::string rest = arg.size() > 9 ? trim(arg.substr(9)) : std::string();
            MemoryText out;
            if (rest.empty() || rest == "tree") {
                if (!mem->category_tree(out) || out.empty()) {
                    return "(no categories yet; pass category::text or declare one)";
                }
                return std::string(out.c_str(), out.size()) + "; " + summary();
            }
            if (!mem->list_category(rest.c_str(), out) || out.empty()) {
                return "no active entries under " + rest + "; " + summary();
            }
            return std::string(out.c_str(), out.size());
        }
        if (arg.rfind("classify ", 0) == 0 || arg.rfind("reclassify ", 0) == 0) {
            const bool reclassify = arg.rfind("reclassify ", 0) == 0;
            const std::string rest = trim(arg.substr(reclassify ? 11 : 9));
            const std::size_t arrow = rest.find("=>");
            if (arrow == std::string::npos) return "usage: memory classify <fact> => <category>";
            const std::string match_text = trim(rest.substr(0, arrow));
            const std::string category = trim(rest.substr(arrow + 2));
            MemoryLine match;
            if (match_text.empty() || category.empty() ||
                !match.assign(match_text.c_str(), match_text.size())) {
                return "usage: memory classify <fact> => <category>";
            }
            if (!mem->classify(match, category.c_str())) {
                return "no matching active entry for: " + match_text;
            }
            if (!mem->save()) return "cannot write memory.md";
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
            const std::size_t moved = mem->rename_category(from.c_str(), to.c_str());
            if (moved == 0) return "no category or entries named " + from;
            if (!mem->save()) return "cannot write memory.md";
            return "renamed category (" + std::to_string(moved) + " entries); " + summary();
        }
        if (arg.rfind("fold", 0) == 0) {
            if (!folded && mem->count(MemoryTier::notes) == 0) return "nothing to fold";
            if (!mem->save()) return "cannot write memory.md";
            return "folded " + std::to_string(folded) + " idle note(s) into warm; " + summary();
        }
        if (arg.rfind("delete ", 0) == 0) {
            const std::string needle = trim(arg.substr(7));
            MemoryLine match;
            if (needle.empty() || !match.assign(needle.c_str(), needle.size())) {
                return "usage: memory delete <text>";
            }
            if (!mem->remove(match, true)) {
                return "no matching active entry in memory.md (use supersede to retire it)";
            }
            if (!mem->save()) return "cannot write memory.md";
            return "deleted from memory.md; " + summary();
        }
        if (arg.rfind("search ", 0) == 0) {
            MemoryText out;
            if (!mem->search(arg.substr(7).c_str(), 8, out) || out.empty()) {
                return "no matching memory; " + summary();
            }
            return std::string(out.c_str(), out.size());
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
    if (request.name.equals(kJobTool)) {
        return run_job(args);
    }
    if (request.name.equals(kViewImageTool)) {
        return run_view_image(args);
    }
    if (request.name.equals(kBrowserTool)) {
        return run_browser(args);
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
