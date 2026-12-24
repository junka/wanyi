#pragma once

// Workspace skills: markdown workflow instructions the model can load on
// demand with the `skill` tool (the "Skill" half of host extension: knowledge
// as files, tools stay unchanged).
//
// Layout:
//   <skills-dir>/<name>/SKILL.md     frontmatter + instructions
//   <skills-dir>/<name>/scripts/...  optional helper scripts (run via bash)
//
// SKILL.md frontmatter (between the first two `---` lines):
//   name: short-id          (defaults to the directory name)
//   description: one line
//   when: when the model should use it
// The body after the frontmatter is what the `skill` tool returns, together
// with a listing of the skill's scripts. The system prompt only carries a
// short index (name + description + when), not the full instructions.

#include <string>
#include <vector>

namespace agent::host {

struct Skill {
    std::string name;
    std::string description;
    std::string when;
    std::string body;  // SKILL.md without the frontmatter
    std::string dir;   // absolute or given directory of this skill
    std::string display_path;  // <skills-dir>/<name>/SKILL.md for read_file hints
    std::vector<std::string> scripts;
};

class SkillCatalog {
public:
    // Scans `dir` for */SKILL.md. A missing directory is an empty catalog.
    // Returns the number of skills loaded.
    std::size_t load(const std::string& dir);

    // Adds skills from another directory (later duplicates by name are
    // ignored). Returns the number of newly added skills.
    std::size_t add(const std::string& dir);

    const std::vector<Skill>& skills() const noexcept { return skills_; }
    const Skill* find(const std::string& name) const noexcept;

    // Short index for the system prompt; empty when there are no skills.
    std::string index_prompt() const;

    // The `skill` tool's answer for one skill: body plus script listing.
    std::string view(const Skill& skill) const;

private:
    std::vector<Skill> skills_;
};

}  // namespace agent::host
