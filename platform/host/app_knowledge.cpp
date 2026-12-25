#include "app_knowledge.hpp"

#include "agent/types.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <utility>

namespace agent::host {
namespace {

namespace fs = std::filesystem;

std::string trim(const std::string& text) {
    std::size_t b = 0, e = text.size();
    while (b < e && (text[b] == ' ' || text[b] == '\t' || text[b] == '\n' || text[b] == '\r')) ++b;
    while (e > b && (text[e - 1] == ' ' || text[e - 1] == '\t' || text[e - 1] == '\n' ||
                     text[e - 1] == '\r')) {
        --e;
    }
    return text.substr(b, e - b);
}

std::string lower_str(std::string text) {
    for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

std::string yaml_quote(const std::string& text) {
    std::string out = "\"";
    for (char c : text) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: out += c; break;
        }
    }
    out += '"';
    return out;
}

// Unquotes a YAML scalar: "..." with backslash escapes, '...' literal, or
// bare text trimmed.
std::string yaml_unquote(const std::string& raw) {
    const std::string t = trim(raw);
    if (t.empty()) return {};
    if (t.front() == '"' && t.back() == '"' && t.size() >= 2) {
        std::string out;
        for (std::size_t i = 1; i + 1 < t.size(); ++i) {
            char c = t[i];
            if (c == '\\' && i + 2 < t.size()) {
                char n = t[i + 1];
                if (n == 'n') out += '\n';
                else if (n == 't') out += '\t';
                else if (n == 'r') out += '\r';
                else out += n;
                ++i;
            } else {
                out += c;
            }
        }
        return out;
    }
    if (t.front() == '\'' && t.back() == '\'' && t.size() >= 2) return t.substr(1, t.size() - 2);
    return t;
}

bool parse_double(const std::string& raw, double& out) {
    const std::string t = trim(raw);
    if (t.empty()) return false;
    char* end = nullptr;
    const double value = std::strtod(t.c_str(), &end);
    if (end == t.c_str() || *end != '\0') return false;
    out = value;
    return true;
}

bool parse_int(const std::string& raw, int& out) {
    const std::string t = trim(raw);
    if (t.empty()) return false;
    char* end = nullptr;
    const long value = std::strtol(t.c_str(), &end, 10);
    if (end == t.c_str() || *end != '\0') return false;
    out = static_cast<int>(value);
    return true;
}

std::string slug(const std::string& app) {
    std::string out;
    for (unsigned char c : app) {
        if (std::isalnum(c) || c == '-' || c == '_') out += static_cast<char>(c);
        else if (c >= 0x80) out += static_cast<char>(c);  // keep UTF-8 letters in file name
        else if (!out.empty() && out.back() != '_') out += '_';
    }
    while (!out.empty() && out.back() == '_') out.pop_back();
    if (out.empty()) out = "app";
    if (out.size() > 64) {
        std::size_t cut = 64;
        while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80) --cut;
        out.resize(cut);
    }
    return out;
}

std::vector<std::string> split_key(const std::string& line) {
    // "- label: \"x\"" -> {"label", "\"x\""}; "label: \"x\"" -> same.
    std::string body = trim(line);
    if (body.rfind("- ", 0) == 0) body = trim(body.substr(2));
    const std::size_t colon = body.find(':');
    if (colon == std::string::npos) return {body, ""};
    return {trim(body.substr(0, colon)), trim(body.substr(colon + 1))};
}

}  // namespace

std::string app_knowledge_dir() {
    const char* env = getenv("WANYI_APP_KNOWLEDGE_DIR");
    if (env != nullptr && *env != '\0') return env;
    const char* home = getenv("HOME");
    if (home != nullptr && *home != '\0') return std::string(home) + "/.wanyi-host/apps";
    return ".wanyi-host/apps";
}

std::string app_knowledge_path(const std::string& dir, const std::string& app) {
    return (fs::path(dir) / (slug(app) + ".yaml")).string();
}

std::string path_join(const std::vector<std::string>& path) {
    std::string out;
    for (const std::string& piece : path) {
        if (!out.empty()) out += " / ";
        out += piece;
    }
    return out;
}

std::vector<std::string> path_from_string(const std::string& text) {
    std::vector<std::string> parts;
    std::string current;
    std::size_t i = 0;
    while (i <= text.size()) {
        if (i == text.size() || text[i] == '/') {
            const std::string piece = trim(current);
            if (!piece.empty()) parts.push_back(piece);
            current.clear();
        } else {
            current += text[i];
        }
        ++i;
    }
    return parts;
}

void element_relative(const UiElement& element, const ScreenShot& shot, double& x, double& y,
                      double& w, double& h) {
    const double iw = shot.width > 0 ? static_cast<double>(shot.width) : 1.0;
    const double ih = shot.height > 0 ? static_cast<double>(shot.height) : 1.0;
    x = (element.x + element.width / 2.0) / iw;
    y = (element.y + element.height / 2.0) / ih;
    w = element.width / iw;
    h = element.height / ih;
}

bool is_navigation_role(const std::string& kind, const std::string& role) {
    (void)kind;
    const std::string r = lower_str(role);
    return r.find("tab") != std::string::npos || r.find("menu") != std::string::npos ||
           r.find("link") != std::string::npos || r.find("tree") != std::string::npos ||
           r.find("list item") != std::string::npos;
}

bool is_tab_role(const std::string& kind, const std::string& role) {
    (void)kind;
    const std::string r = lower_str(role);
    return r.find("tab") != std::string::npos || r.find("menu") != std::string::npos ||
           r.find("link") != std::string::npos || r.find("sidebar") != std::string::npos;
}

std::string app_note_to_yaml(const AppNote& note) {
    std::ostringstream out;
    out << "app: " << yaml_quote(note.app) << "\n";
    out << "window: " << yaml_quote(note.window) << "\n";
    out << "updated: " << yaml_quote(note.updated) << "\n";
    out << "levels:\n";
    for (const AppLevelNote& level : note.levels) {
        if (level.path.empty()) {
            out << "- path: []\n";
        } else {
            out << "- path:\n";
            for (const std::string& piece : level.path) out << "  - " << yaml_quote(piece) << "\n";
        }
        out << "  title: " << yaml_quote(level.title) << "\n";
        out << "  updated: " << yaml_quote(level.updated) << "\n";
        out << "  elements:\n";
        for (const AppElementNote& e : level.elements) {
            out << "  - label: " << yaml_quote(e.label) << "\n";
            out << "    kind: " << yaml_quote(e.kind) << "\n";
            out << "    role: " << yaml_quote(e.role) << "\n";
            char buf[64];
            out << "    x: " << (std::snprintf(buf, sizeof(buf), "%.4f", e.x), buf) << "\n";
            out << "    y: " << (std::snprintf(buf, sizeof(buf), "%.4f", e.y), buf) << "\n";
            out << "    w: " << (std::snprintf(buf, sizeof(buf), "%.4f", e.w), buf) << "\n";
            out << "    h: " << (std::snprintf(buf, sizeof(buf), "%.4f", e.h), buf) << "\n";
            out << "    clicks: " << e.clicks << "\n";
            out << "    last: " << yaml_quote(e.last) << "\n";
        }
    }
    return out.str();
}

bool parse_app_note(const std::string& yaml, AppNote& out) {
    out = AppNote{};
    std::istringstream lines(yaml);
    std::string line;
    enum class Section { top, path, level, elements } section = Section::top;
    AppLevelNote* level = nullptr;
    AppElementNote* element = nullptr;
    while (std::getline(lines, line)) {
        const std::string t = trim(line);
        if (t.empty() || t[0] == '#') continue;
        const std::size_t indent = line.find_first_not_of(' ');
        // New level: "- path: ..." at the top indent.
        if (indent == 0 && t.rfind("- path:", 0) == 0) {
            out.levels.emplace_back();
            level = &out.levels.back();
            section = Section::path;
            element = nullptr;
            const std::string rest = trim(t.substr(7));
            if (!rest.empty() && rest != "[]") {
                // Inline list: ["a", "b"] or a single bare value.
                if (rest.front() == '[' && rest.back() == ']') {
                    std::string inner = rest.substr(1, rest.size() - 2);
                    std::istringstream is(inner);
                    std::string item;
                    while (std::getline(is, item, ',')) {
                        const std::string piece = yaml_unquote(item);
                        if (!piece.empty()) level->path.push_back(piece);
                    }
                } else {
                    level->path.push_back(yaml_unquote(rest));
                }
            }
            continue;
        }
        if (indent == 0) {
            // Top-level fields and "levels:".
            section = Section::top;
            level = nullptr;
            element = nullptr;
            const auto kv = split_key(t);
            if (kv[0] == "app") out.app = yaml_unquote(kv[1]);
            else if (kv[0] == "window") out.window = yaml_unquote(kv[1]);
            else if (kv[0] == "updated") out.updated = yaml_unquote(kv[1]);
            continue;
        }
        if (level == nullptr) continue;
        if (section == Section::path) {
            if (t.rfind("- ", 0) == 0) {
                level->path.push_back(yaml_unquote(t.substr(2)));
                continue;
            }
            section = Section::level;
        }
        if (t == "elements:") {
            section = Section::elements;
            element = nullptr;
            continue;
        }
        if (section == Section::elements) {
            if (t.rfind("- ", 0) == 0) {
                level->elements.emplace_back();
                element = &level->elements.back();
                // Fall through to parse key/value on the same line.
            }
            if (element == nullptr) continue;
            const auto kv = split_key(t);
            if (kv[0] == "label") element->label = yaml_unquote(kv[1]);
            else if (kv[0] == "kind") element->kind = yaml_unquote(kv[1]);
            else if (kv[0] == "role") element->role = yaml_unquote(kv[1]);
            else if (kv[0] == "x") parse_double(kv[1], element->x);
            else if (kv[0] == "y") parse_double(kv[1], element->y);
            else if (kv[0] == "w") parse_double(kv[1], element->w);
            else if (kv[0] == "h") parse_double(kv[1], element->h);
            else if (kv[0] == "clicks") parse_int(kv[1], element->clicks);
            else if (kv[0] == "last") element->last = yaml_unquote(kv[1]);
            continue;
        }
        // Level fields (title / updated / path).
        const auto kv = split_key(t);
        if (kv[0] == "title") level->title = yaml_unquote(kv[1]);
        else if (kv[0] == "updated") level->updated = yaml_unquote(kv[1]);
    }
    out.levels.erase(std::remove_if(out.levels.begin(), out.levels.end(),
                                    [](const AppLevelNote& l) { return l.elements.empty(); }),
                     out.levels.end());
    return !out.app.empty() || !out.levels.empty();
}

bool load_app_note(const std::string& dir, const std::string& app, AppNote& out) {
    out = AppNote{};
    out.app = app;
    const std::string path = app_knowledge_path(dir, app);
    std::ifstream in(path);
    if (!in) return true;
    std::stringstream buffer;
    buffer << in.rdbuf();
    AppNote parsed;
    if (!parse_app_note(buffer.str(), parsed)) return true;
    if (parsed.app.empty()) parsed.app = app;
    out = std::move(parsed);
    return true;
}

bool save_app_note(const std::string& dir, const AppNote& note) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    const std::string path = app_knowledge_path(dir, note.app);
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out) return false;
        out << app_note_to_yaml(note);
    }
    fs::rename(tmp, path, ec);
    return !ec;
}

AppLevelNote* find_level(AppNote& note, const std::vector<std::string>& path) {
    for (AppLevelNote& level : note.levels) {
        if (level.path == path) return &level;
    }
    return nullptr;
}

const AppLevelNote* find_level(const AppNote& note, const std::vector<std::string>& path) {
    for (const AppLevelNote& level : note.levels) {
        if (level.path == path) return &level;
    }
    return nullptr;
}

void refresh_level(AppNote& note, const std::vector<std::string>& path,
                   const std::string& title, const std::vector<UiElement>& elements,
                   const ScreenShot& shot, const std::string& now,
                   const std::string& today) {
    (void)today;
    AppLevelNote* level = find_level(note, path);
    if (level == nullptr) {
        note.levels.emplace_back();
        level = &note.levels.back();
        level->path = path;
    }
    level->title = title.empty() ? path_join(path) : title;
    level->updated = now;
    note.updated = now;
    if (!shot.window.empty()) note.window = shot.window;
    // Preserve click statistics for elements still present after the refresh
    // (the page was re-inspected, e.g. a tab switch refreshed the level).
    std::vector<AppElementNote> previous = level->elements;
    level->elements.clear();
    for (const UiElement& e : elements) {
        AppElementNote entry;
        entry.label = e.label;
        entry.kind = e.kind;
        entry.role = e.role;
        element_relative(e, shot, entry.x, entry.y, entry.w, entry.h);
        for (const AppElementNote& old : previous) {
            if (old.label == entry.label && old.kind == entry.kind && old.role == entry.role) {
                entry.clicks = old.clicks;
                entry.last = old.last;
                break;
            }
        }
        level->elements.push_back(std::move(entry));
    }
}

void record_click(AppNote& note, const std::vector<std::string>& path,
                  const UiElement& element, const ScreenShot& shot,
                  const std::string& now, const std::string& today) {
    AppLevelNote* level = find_level(note, path);
    if (level == nullptr) {
        note.levels.emplace_back();
        level = &note.levels.back();
        level->path = path;
    }
    if (level->title.empty()) level->title = path_join(path);
    level->updated = now;
    note.updated = now;
    if (!shot.window.empty()) note.window = shot.window;
    double x = 0, y = 0, w = 0, h = 0;
    element_relative(element, shot, x, y, w, h);
    for (AppElementNote& e : level->elements) {
        if (e.label == element.label && e.kind == element.kind && e.role == element.role) {
            e.x = x;
            e.y = y;
            e.w = w;
            e.h = h;
            ++e.clicks;
            e.last = today;
            return;
        }
    }
    AppElementNote entry;
    entry.label = element.label;
    entry.kind = element.kind;
    entry.role = element.role;
    entry.x = x;
    entry.y = y;
    entry.w = w;
    entry.h = h;
    entry.clicks = 1;
    entry.last = today;
    level->elements.push_back(std::move(entry));
}

double label_similarity(const std::vector<AppElementNote>& old_elements,
                        const std::vector<UiElement>& fresh) {
    if (old_elements.empty() || fresh.empty()) return 0.0;
    std::size_t matched = 0;
    for (const AppElementNote& old : old_elements) {
        for (const UiElement& e : fresh) {
            if (old.label == e.label && old.kind == e.kind) {
                ++matched;
                break;
            }
        }
    }
    const std::size_t denom = std::max(old_elements.size(), fresh.size());
    return denom == 0 ? 0.0 : static_cast<double>(matched) / static_cast<double>(denom);
}

std::string search_app_knowledge(const std::string& dir, const std::string& app,
                                 const std::string& query, std::size_t limit) {
    const std::string needle = lower_str(trim(query));
    std::vector<std::string> names;
    if (!app.empty()) {
        names.push_back(app);
    } else {
        std::error_code ec;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            if (!it->is_regular_file(ec)) continue;
            if (it->path().extension() != ".yaml") continue;
            names.push_back(it->path().stem().string());
        }
        std::sort(names.begin(), names.end());
    }
    std::string out;
    std::size_t hits = 0;
    for (const std::string& name : names) {
        AppNote note;
        load_app_note(dir, name, note);
        for (const AppLevelNote& level : note.levels) {
            const std::string level_path = path_join(level.path);
            const std::string level_l = lower_str(level_path + " " + level.title);
            for (const AppElementNote& e : level.elements) {
                const std::string hay = lower_str(e.label + " " + e.role + " " + e.kind);
                if (!needle.empty() && hay.find(needle) == std::string::npos &&
                    level_l.find(needle) == std::string::npos) {
                    continue;
                }
                if (hits >= limit) return out;
                char buf[256];
                std::snprintf(buf, sizeof(buf), "%s | %s | %s %s %s | clicks=%d | rel=%.3f,%.3f",
                              note.app.empty() ? name.c_str() : note.app.c_str(),
                              level_path.empty() ? "/" : level_path.c_str(), e.kind.c_str(),
                              e.role.c_str(), e.label.empty() ? "(unlabeled)" : e.label.c_str(),
                              e.clicks, e.x, e.y);
                if (!out.empty()) out += "\n";
                out += buf;
                ++hits;
            }
        }
    }
    return out;
}

std::string list_app_knowledge(const std::string& dir) {
    std::error_code ec;
    std::vector<std::string> lines;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        if (it->path().extension() != ".yaml") continue;
        AppNote note;
        load_app_note(dir, it->path().stem().string(), note);
        std::size_t elements = 0;
        for (const AppLevelNote& level : note.levels) elements += level.elements.size();
        lines.push_back((note.app.empty() ? it->path().stem().string() : note.app) + ": " +
                        std::to_string(note.levels.size()) + " levels, " +
                        std::to_string(elements) + " elements" +
                        (note.updated.empty() ? "" : " (updated " + note.updated + ")"));
    }
    std::sort(lines.begin(), lines.end());
    std::string out;
    for (const std::string& line : lines) {
        if (!out.empty()) out += "\n";
        out += line;
    }
    return out;
}

}  // namespace agent::host
