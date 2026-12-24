#include "skill.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace agent::host {
namespace {

std::string trimmed(std::string text) {
    std::size_t b = 0, e = text.size();
    while (b < e && (text[b] == ' ' || text[b] == '\t' || text[b] == '\n' || text[b] == '\r')) ++b;
    while (e > b && (text[e - 1] == ' ' || text[e - 1] == '\t' || text[e - 1] == '\n' ||
                     text[e - 1] == '\r')) {
        --e;
    }
    return text.substr(b, e - b);
}

std::string unquote(std::string text) {
    text = trimmed(std::move(text));
    if (text.size() >= 2 &&
        ((text.front() == '"' && text.back() == '"') ||
         (text.front() == '\'' && text.back() == '\''))) {
        text = text.substr(1, text.size() - 2);
    }
    return text;
}

std::string lower_ascii(std::string text) {
    for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

// Parses one SKILL.md: frontmatter keys and body.
bool parse_skill(const std::filesystem::path& file, const std::string& dir,
                 const std::string& display, Skill& out) {
    std::ifstream in(file);
    if (!in) return false;
    std::stringstream buffer;
    buffer << in.rdbuf();
    const std::string raw = buffer.str();
    std::string body = raw;
    const auto parse_front = [&]() {
        std::istringstream lines(raw);
        std::string line;
        if (!std::getline(lines, line) || trimmed(line) != "---") return false;
        while (std::getline(lines, line)) {
            const std::string t = trimmed(line);
            if (t == "---") {
                // Body is everything after this line.
                const std::size_t pos = raw.find(line, raw.find(line) + line.size());
                body = pos == std::string::npos ? std::string() : raw.substr(pos + line.size());
                return true;
            }
            const std::size_t colon = line.find(':');
            if (colon == std::string::npos) continue;
            const std::string key = lower_ascii(trimmed(line.substr(0, colon)));
            const std::string value = unquote(line.substr(colon + 1));
            if (key == "name") out.name = value;
            else if (key == "description") out.description = value;
            else if (key == "when") out.when = value;
        }
        return false;
    };
    if (!parse_front()) {
        // No frontmatter: first heading or the directory name names it.
        body = raw;
        out.name = file.parent_path().filename().string();
        std::istringstream lines(raw);
        std::string line;
        while (std::getline(lines, line) && trimmed(line).empty()) {
        }
        if (!trimmed(line).empty()) {
            out.description = trimmed(line).substr(0, 120);
        }
    }
    if (out.name.empty()) out.name = file.parent_path().filename().string();
    if (out.name.size() > 31) out.name.resize(31);
    if (out.description.size() > 120) out.description.resize(120);
    if (out.when.size() > 120) out.when.resize(120);
    out.body = trimmed(std::move(body));
    out.dir = dir;
    out.display_path = display;
    std::error_code ec;
    const std::filesystem::path scripts = file.parent_path() / "scripts";
    if (std::filesystem::is_directory(scripts, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(scripts, ec)) {
            if (entry.is_regular_file()) out.scripts.push_back(entry.path().filename().string());
        }
        std::sort(out.scripts.begin(), out.scripts.end());
    }
    return !out.body.empty() || !out.description.empty();
}

}  // namespace

std::size_t SkillCatalog::add(const std::string& dir) {
    if (dir.empty()) return 0;
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return 0;
    std::size_t added = 0;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (!entry.is_directory()) continue;
        const fs::path file = entry.path() / "SKILL.md";
        if (!fs::is_regular_file(file, ec)) continue;
        Skill skill;
        if (!parse_skill(file, entry.path().string(), file.string(), skill)) continue;
        if (find(skill.name) != nullptr) continue;
        skills_.push_back(std::move(skill));
        ++added;
    }
    std::sort(skills_.begin(), skills_.end(),
              [](const Skill& a, const Skill& b) { return a.name < b.name; });
    return added;
}

std::size_t SkillCatalog::load(const std::string& dir) {
    skills_.clear();
    return add(dir);
}

const Skill* SkillCatalog::find(const std::string& name) const noexcept {
    const std::string needle = lower_ascii(trimmed(name));
    if (needle.empty()) return nullptr;
    for (const Skill& skill : skills_) {
        if (lower_ascii(skill.name) == needle) return &skill;
    }
    return nullptr;
}

std::string SkillCatalog::index_prompt() const {
    if (skills_.empty()) return {};
    std::string out;
    for (const Skill& skill : skills_) {
        out += "- ";
        out += skill.name;
        if (!skill.description.empty()) {
            out += ": ";
            out += skill.description;
        }
        if (!skill.when.empty()) {
            out += " (use when: ";
            out += skill.when;
            out += ")";
        }
        out += '\n';
    }
    return out;
}

std::string SkillCatalog::view(const Skill& skill) const {
    std::string out = "# Skill: " + skill.name + "\n";
    if (!skill.description.empty()) out += skill.description + "\n";
    if (!skill.when.empty()) out += "Use when: " + skill.when + "\n";
    out += "\n" + skill.body + "\n";
    if (!skill.scripts.empty()) {
        out += "\nScripts (run with bash from the workspace root):\n";
        for (const std::string& script : skill.scripts) {
            out += "- " + skill.dir + "/scripts/" + script + "\n";
        }
    }
    out += "\nIf this is truncated, read " + skill.display_path + " with read_file.\n";
    return out;
}

}  // namespace agent::host
