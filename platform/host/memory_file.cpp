#include "memory_file.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <fstream>
#include <sstream>

namespace agent::host {
namespace {

constexpr const char* kCoreTitle = "## Core";
constexpr const char* kNotesTitle = "## Notes";
constexpr const char* kArchiveTitle = "## Archive";

std::string lower_ascii(std::string text) {
    for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

std::string trim_text(std::string text) {
    std::size_t b = 0, e = text.size();
    while (b < e && (text[b] == ' ' || text[b] == '\t' || text[b] == '\n' || text[b] == '\r')) ++b;
    while (e > b && (text[e - 1] == ' ' || text[e - 1] == '\t' || text[e - 1] == '\n' ||
                     text[e - 1] == '\r')) {
        --e;
    }
    return text.substr(b, e - b);
}

}  // namespace

std::string MemoryFile::trim(std::string text) { return trim_text(std::move(text)); }

void MemoryFile::split_meta(const std::string& line, std::string& meta, std::string& fact) {
    // Stored lines are "[2026-12-24 15:30 @wifi:GWM-TECH] fact text" or a bare
    // fact. Metadata is a leading "[...]" block; the fact is what follows.
    const std::string cleaned = trim_text(line);
    if (!cleaned.empty() && cleaned.front() == '[') {
        const std::size_t close = cleaned.find(']');
        if (close != std::string::npos && close > 1) {
            meta = cleaned.substr(0, close + 1);
            fact = trim_text(cleaned.substr(close + 1));
            return;
        }
    }
    meta.clear();
    fact = cleaned;
}

void MemoryFile::load() {
    core_.clear();
    notes_.clear();
    archive_.clear();
    std::ifstream in(path_);
    if (!in) return;
    std::string line;
    int section = 1;  // 0 core, 1 notes, 2 archive
    while (std::getline(in, line)) {
        const std::string cleaned = trim(line);
        if (cleaned.empty()) continue;
        if (cleaned.rfind("#", 0) == 0) {
            if (cleaned.find("Core") != std::string::npos) section = 0;
            else if (cleaned.find("Archive") != std::string::npos) section = 2;
            else section = 1;
            continue;
        }
        std::string fact = cleaned;
        if (fact.rfind("- ", 0) == 0) fact = trim(fact.substr(2));
        if (fact.empty()) continue;
        (section == 0 ? core_ : section == 2 ? archive_ : notes_).push_back(fact);
    }
}

bool MemoryFile::save() const {
    std::ofstream out(path_, std::ios::trunc);
    if (!out) return false;
    out << kCoreTitle << "\n";
    for (const std::string& line : core_) out << "- " << line << "\n";
    out << "\n" << kNotesTitle << "\n";
    for (const std::string& line : notes_) out << "- " << line << "\n";
    if (!archive_.empty()) {
        out << "\n" << kArchiveTitle << "\n";
        for (const std::string& line : archive_) out << "- " << line << "\n";
    }
    return out.good();
}

void MemoryFile::enforce_limits() {
    // Overflow policy: the oldest notes move to Archive (kept), and the
    // oldest archive lines drop once the archive is full.
    while (notes_.size() > kMemoryMaxNotes) {
        archive_.push_back(notes_.front());
        notes_.erase(notes_.begin());
    }
    if (archive_.size() > kMemoryMaxArchive) {
        archive_.erase(archive_.begin(),
                       archive_.begin() + static_cast<std::ptrdiff_t>(archive_.size() - kMemoryMaxArchive));
    }
}

bool MemoryFile::add(const std::string& text, bool& duplicate, bool& overflowed,
                     const std::string& meta) {
    duplicate = false;
    overflowed = false;
    const std::string fact = trim(text);
    if (fact.empty() || fact.size() > kMemoryMaxLineBytes) return false;
    const std::string line = meta.empty() ? fact : meta + " " + fact;
    const auto fact_of = [](const std::string& stored) {
        std::string m, f;
        split_meta(stored, m, f);
        return f;
    };
    for (const std::vector<std::string>* section : {&core_, &notes_}) {
        for (const std::string& existing : *section) {
            if (fact_of(existing) == fact) {
                duplicate = true;
                return false;
            }
        }
    }
    for (auto it = archive_.begin(); it != archive_.end(); ++it) {
        if (fact_of(*it) == fact) {
            // Already archived: bring it back with fresh metadata.
            archive_.erase(it);
            notes_.push_back(line);
            overflowed = notes_.size() > kMemoryMaxNotes;
            enforce_limits();
            return true;
        }
    }
    notes_.push_back(line);
    overflowed = notes_.size() > kMemoryMaxNotes;
    enforce_limits();
    return true;
}

bool MemoryFile::pin(const std::string& text, const std::string& meta) {
    const std::string fact = trim(text);
    if (fact.empty() || fact.size() > kMemoryMaxLineBytes) return false;
    const auto match_fact = [&fact](const std::string& line) {
        std::string m, f;
        split_meta(line, m, f);
        return f == fact;
    };
    if (std::any_of(core_.begin(), core_.end(), match_fact)) return true;
    auto note = std::find_if(notes_.begin(), notes_.end(), match_fact);
    std::string moved = note != notes_.end() ? *note
                                             : (meta.empty() ? fact : meta + " " + fact);
    if (note != notes_.end()) notes_.erase(note);
    archive_.erase(std::remove_if(archive_.begin(), archive_.end(), match_fact), archive_.end());
    core_.insert(core_.begin(), moved);
    return true;
}

std::string MemoryFile::remove(const std::string& match, bool allow_core) {
    const std::string needle = trim(match);
    if (needle.empty()) return {};
    const auto take = [&needle](std::vector<std::string>& lines) -> std::string {
        for (auto it = lines.begin(); it != lines.end(); ++it) {
            std::string m, f;
            MemoryFile::split_meta(*it, m, f);
            if (f == needle || f.find(needle) != std::string::npos ||
                it->find(needle) != std::string::npos) {
                const std::string removed = *it;
                lines.erase(it);
                return removed;
            }
        }
        return {};
    };
    std::string removed = take(notes_);
    if (removed.empty() && allow_core) removed = take(core_);
    return removed;
}

bool MemoryFile::replace(const std::string& match, const std::string& replacement,
                         const std::string& meta) {
    const std::string needle = trim(match);
    const std::string fact = trim(replacement);
    if (needle.empty() || fact.empty() || fact.size() > kMemoryMaxLineBytes) return false;
    for (std::vector<std::string>* section : {&core_, &notes_}) {
        for (std::string& line : *section) {
            std::string old_meta, old_fact;
            split_meta(line, old_meta, old_fact);
            if (old_fact == needle || old_fact.find(needle) != std::string::npos ||
                line.find(needle) != std::string::npos) {
                const std::string use_meta = meta.empty() ? old_meta : meta;
                line = use_meta.empty() ? fact : use_meta + " " + fact;
                return true;
            }
        }
    }
    return false;
}

bool MemoryFile::update_fact(const std::string& exact, const std::string& replacement,
                             const std::string& meta) {
    const std::string needle = trim(exact);
    const std::string fact = trim(replacement);
    if (needle.empty() || fact.empty() || fact.size() > kMemoryMaxLineBytes) return false;
    for (std::vector<std::string>* section : {&core_, &notes_}) {
        for (std::string& line : *section) {
            std::string old_meta, old_fact;
            split_meta(line, old_meta, old_fact);
            if (old_fact != needle) continue;
            const std::string use_meta = meta.empty() ? old_meta : meta;
            line = use_meta.empty() ? fact : use_meta + " " + fact;
            return true;
        }
    }
    return false;
}

bool MemoryFile::move_to_archive(const std::string& match, bool& found) {
    found = false;
    const std::string removed = remove(match, true);
    if (removed.empty()) return false;
    found = true;
    archive_.push_back(removed);
    enforce_limits();
    return true;
}

bool MemoryFile::delete_from_archive(const std::string& match) {
    const std::string needle = trim(match);
    if (needle.empty()) return false;
    for (auto it = archive_.begin(); it != archive_.end(); ++it) {
        std::string m, f;
        split_meta(*it, m, f);
        if (f == needle || f.find(needle) != std::string::npos ||
            it->find(needle) != std::string::npos) {
            archive_.erase(it);
            return true;
        }
    }
    return false;
}

std::vector<std::string> MemoryFile::search(const std::string& query, std::size_t limit) const {
    const std::string needle = lower_ascii(trim(query));
    std::vector<std::string> hits;
    if (needle.empty()) return hits;
    const auto scan = [&](const char* name, const std::vector<std::string>& lines) {
        for (const std::string& line : lines) {
            if (hits.size() >= limit) return;
            if (lower_ascii(line).find(needle) != std::string::npos) {
                hits.push_back(std::string(name) + ": " + line);
            }
        }
    };
    scan("core", core_);
    scan("notes", notes_);
    scan("archive", archive_);
    return hits;
}

std::string MemoryFile::recall_text(std::size_t capacity, bool& truncated) const {
    truncated = false;
    std::string out;
    const auto append_lines = [&](const std::vector<std::string>& lines) {
        for (const std::string& line : lines) {
            const std::string rendered = "- " + line + "\n";
            if (out.size() + rendered.size() > capacity) {
                truncated = true;
                return;
            }
            out += rendered;
        }
    };
    append_lines(core_);
    append_lines(notes_);
    return out;
}

bool MemoryFileStore::recall_user_facts(MemoryText& user_facts, bool& truncated) noexcept {
    const bool ok = inner_->recall_user_facts(user_facts, truncated);
    file_.load();
    if (!user_facts.empty() && user_facts.data()[user_facts.size() - 1] != '\n') {
        if (!user_facts.append("\n")) {
            truncated = true;
            return ok;
        }
    }
    // Skip lines the inner store already recalled (a fact may be in both).
    const std::string inner(user_facts.c_str(), user_facts.size());
    for (const std::vector<std::string>* section : {&file_.core(), &file_.notes()}) {
        for (const std::string& line : *section) {
            std::string meta, fact;
            MemoryFile::split_meta(line, meta, fact);
            if (inner.find(fact) != std::string::npos) continue;
            const std::string rendered_line = "- " + line + "\n";
            if (user_facts.size() + rendered_line.size() > user_facts.capacity()) {
                truncated = true;
                return ok;
            }
            user_facts.append(rendered_line.c_str(), rendered_line.size());
        }
    }
    return ok;
}

}  // namespace agent::host
