#include "memory_file.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>

namespace agent::host {
namespace {

constexpr const char* kCoreTitle = "## Core";
constexpr const char* kInsightsTitle = "## Insights";
constexpr const char* kNotesTitle = "## Notes";
constexpr const char* kWarmTitle = "## Warm";
constexpr const char* kArchiveTitle = "## Archive";
constexpr const char* kCategoriesTitle = "## Categories";

constexpr const char* kUsedPrefix = " [used ";
constexpr const char* kSupersededPrefix = " [superseded ";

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

// A date "YYYY-MM-DD" to days since the epoch (civil algorithm). Returns 0
// when the text is not a date.
long days_from_date(const std::string& date) {
    int y = 0, m = 0, d = 0;
    if (date.size() < 10 || std::sscanf(date.c_str(), "%d-%d-%d", &y, &m, &d) != 3) return 0;
    y -= m <= 2 ? 1 : 0;
    const long era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + static_cast<unsigned>(d) - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097L + static_cast<long>(doe) - 719468L;
}

// Splits trailing tags from the content part of a line. Tags look like
// " [used N last YYYY-MM-DD]" and " [superseded YYYY-MM-DD HH:MM]".
std::string strip_tags(const std::string& text) {
    std::string out = trim_text(text);
    while (true) {
        const std::size_t used = out.rfind(kUsedPrefix);
        const std::size_t sup = out.rfind(kSupersededPrefix);
        const bool used_end = used != std::string::npos && out.back() == ']' &&
                              out.find(']', used) == out.size() - 1;
        const bool sup_end = sup != std::string::npos && out.back() == ']' &&
                             out.find(']', sup) == out.size() - 1;
        if (used_end && sup_end) {
            if (used > sup) out = trim_text(out.substr(0, used));
            else out = trim_text(out.substr(0, sup));
            continue;
        }
        if (used_end) {
            out = trim_text(out.substr(0, used));
            continue;
        }
        if (sup_end) {
            out = trim_text(out.substr(0, sup));
            continue;
        }
        break;
    }
    return out;
}

std::string normalize_category(const std::string& raw);

// Extracts a leading "{category}" block from the body after the metadata.
// Categories are slash-separated levels (e.g. 学习/数学/代数), up to
// kMemoryMaxCategoryDepth levels. Returns the category without braces and
// removes the block from `body`; `found` says whether one was present.
std::string take_category(std::string& body, bool& found) {
    found = false;
    const std::string cleaned = trim_text(body);
    if (cleaned.empty() || cleaned.front() != '{') return {};
    const std::size_t close = cleaned.find('}');
    if (close == std::string::npos || close <= 1) return {};
    const std::string category = cleaned.substr(1, close - 1);
    if (category.find('{') != std::string::npos || category.find('}') != std::string::npos) {
        return {};
    }
    const std::string normalized = normalize_category(category);
    if (normalized.empty() || normalized.size() > kMemoryMaxCategoryBytes * kMemoryMaxCategoryDepth) {
        return {};
    }
    found = true;
    body = trim_text(cleaned.substr(close + 1));
    return normalized;
}

// Normalizes a category argument: trimmed; every level trimmed; empty levels
// dropped ("学习//代数" -> "学习/代数"); empty overall -> empty.
std::string normalize_category(const std::string& raw) {
    std::string text = trim_text(raw);
    if (text.empty()) return {};
    std::string out;
    std::size_t pos = 0;
    std::size_t levels = 0;
    while (pos <= text.size()) {
        std::size_t slash = text.find('/', pos);
        if (slash == std::string::npos) slash = text.size();
        const std::string part = trim_text(text.substr(pos, slash - pos));
        if (!part.empty() && part.size() <= kMemoryMaxCategoryBytes && levels < kMemoryMaxCategoryDepth) {
            if (!out.empty()) out += '/';
            out += part;
            ++levels;
        }
        if (slash == text.size()) break;
        pos = slash + 1;
    }
    return out;
}

// Normalized fact text for near-duplicate detection: lowercase, whitespace
// collapsed to single spaces, ASCII/CJK punctuation dropped.
std::string normalized_fact(const std::string& text) {
    // Lowercase, whitespace collapsed, ASCII and full-width punctuation
    // (。，；：！？、（）「」…—) dropped, and full-width digits/letters folded to
    // ASCII, so duplicates differing only in form compare equal.
    std::string out;
    bool space = false;
    std::size_t i = 0;
    while (i < text.size()) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c < 0x80) {
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                space = true;
                ++i;
                continue;
            }
            if (std::strchr(".,;:!?~`'\"()[]{}<>-_/\\|", c) != nullptr) {
                ++i;
                continue;
            }
            if (space && !out.empty()) out += ' ';
            space = false;
            out += static_cast<char>(std::tolower(c));
            ++i;
            continue;
        }
        // UTF-8 multi-byte: decode the code point for full-width checks.
        std::size_t len = 1;
        if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        if (len > text.size() - i) len = text.size() - i;
        unsigned cp = c;
        if (len == 2) cp = ((cp & 0x1F) << 6) | (static_cast<unsigned char>(text[i + 1]) & 0x3F);
        else if (len == 3) {
            cp = ((cp & 0x0F) << 12) | ((static_cast<unsigned char>(text[i + 1]) & 0x3F) << 6) |
                 (static_cast<unsigned char>(text[i + 2]) & 0x3F);
        } else if (len == 4) {
            cp = ((cp & 0x07) << 18) | ((static_cast<unsigned char>(text[i + 1]) & 0x3F) << 12) |
                 ((static_cast<unsigned char>(text[i + 2]) & 0x3F) << 6) |
                 (static_cast<unsigned char>(text[i + 3]) & 0x3F);
        }
        // Full-width ASCII forms U+FF01..U+FF5E -> ASCII (lowercased).
        if (cp >= 0xFF01 && cp <= 0xFF5E) {
            const char ascii = static_cast<char>(cp - 0xFF01 + 0x21);
            if (std::strchr(".,;:!?~`'\"()[]{}<>-_/\\|", ascii) != nullptr) {
                i += len;
                continue;
            }
            if (ascii == ' ') {
                space = true;
                i += len;
                continue;
            }
            if (space && !out.empty()) out += ' ';
            space = false;
            out += static_cast<char>(std::tolower(static_cast<unsigned char>(ascii)));
            i += len;
            continue;
        }
        // CJK punctuation block U+3000..U+303F: drop (except ideographic space).
        if (cp >= 0x3000 && cp <= 0x303F) {
            if (cp == 0x3000) space = true;
            i += len;
            continue;
        }
        if (space && !out.empty()) out += ' ';
        space = false;
        out.append(text, i, len);
        i += len;
    }
    return out;
}

// All categories to register when `category` is declared, ancestors first.
std::vector<std::string> category_ancestors(const std::string& category) {
    std::vector<std::string> out;
    std::string prefix;
    std::size_t pos = 0;
    while (pos <= category.size()) {
        std::size_t slash = category.find('/', pos);
        if (slash == std::string::npos) slash = category.size();
        const std::string part = category.substr(pos, slash - pos);
        if (!part.empty()) {
            if (!prefix.empty()) prefix += '/';
            prefix += part;
            out.push_back(prefix);
        }
        if (slash == category.size()) break;
        pos = slash + 1;
    }
    return out;
}

}  // namespace

std::string MemoryFile::trim(std::string text) { return trim_text(std::move(text)); }

std::string MemoryFile::category_of(const std::string& line) {
    std::string cleaned = trim_text(line);
    // Skip the metadata block first.
    if (!cleaned.empty() && cleaned.front() == '[') {
        const std::size_t close = cleaned.find(']');
        if (close != std::string::npos && close > 1) cleaned = trim_text(cleaned.substr(close + 1));
    }
    std::string body = cleaned;
    bool found = false;
    return take_category(body, found);
}

std::string MemoryFile::fact_of(const std::string& line) {
    std::string meta, fact;
    split_meta(line, meta, fact);
    return fact;
}

void MemoryFile::split_meta(const std::string& line, std::string& meta, std::string& fact) {
    // Stored lines are "[2026-12-24 15:30 @wifi:GWM-TECH] {cat} fact [used ...]",
    // "[...] fact [superseded ...]" or a bare fact. Metadata is the leading
    // "[...]" block; an optional "{cat}" block follows; tags trail; fact is
    // between them.
    const std::string cleaned = trim_text(line);
    std::string body = cleaned;
    if (!cleaned.empty() && cleaned.front() == '[') {
        const std::size_t close = cleaned.find(']');
        if (close != std::string::npos && close > 1) {
            meta = cleaned.substr(0, close + 1);
            body = trim_text(cleaned.substr(close + 1));
        }
    } else {
        meta.clear();
    }
    body = strip_tags(body);
    bool found = false;
    (void)take_category(body, found);
    fact = trim_text(body);
}

std::string MemoryFile::created_date(const std::string& line) {
    std::string meta, fact;
    split_meta(line, meta, fact);
    if (meta.size() >= 12 && meta.front() == '[' && meta[1] >= '0' && meta[1] <= '9') {
        return meta.substr(1, 10);
    }
    return {};
}

bool MemoryFile::is_superseded(const std::string& line) noexcept {
    return line.rfind(kSupersededPrefix) != std::string::npos;
}

void MemoryFile::load() {
    core_.clear();
    insights_.clear();
    notes_.clear();
    warm_.clear();
    archive_.clear();
    categories_.clear();
    std::ifstream in(path_);
    if (!in) return;
    std::string line;
    std::vector<std::string>* section = &notes_;
    bool in_categories = false;
    while (std::getline(in, line)) {
        const std::string cleaned = trim(line);
        if (cleaned.empty()) continue;
        if (cleaned.rfind("#", 0) == 0) {
            in_categories = false;
            if (cleaned.find("Core") != std::string::npos) section = &core_;
            else if (cleaned.find("Insights") != std::string::npos) section = &insights_;
            else if (cleaned.find("Warm") != std::string::npos) section = &warm_;
            else if (cleaned.find("Archive") != std::string::npos) section = &archive_;
            else if (cleaned.find("Categories") != std::string::npos) in_categories = true;
            else section = &notes_;
            continue;
        }
        std::string fact = cleaned;
        if (fact.rfind("- ", 0) == 0) fact = trim(fact.substr(2));
        if (fact.empty()) continue;
        if (in_categories) {
            if (categories_.size() < kMemoryMaxCategories &&
                std::find(categories_.begin(), categories_.end(), fact) == categories_.end()) {
                categories_.push_back(fact);
            }
            continue;
        }
        section->push_back(fact);
        // Collect categories that already appear in lines (legacy files or
        // hand-edited lines) so the taxonomy stays complete.
        if (section != &core_ && section != &insights_ && section != &archive_) {
            const std::string cat = category_of(fact);
            if (!cat.empty() && categories_.size() < kMemoryMaxCategories &&
                std::find(categories_.begin(), categories_.end(), cat) == categories_.end()) {
                categories_.push_back(cat);
            }
        }
    }
}

bool MemoryFile::save() const {
    std::ofstream out(path_, std::ios::trunc);
    if (!out) return false;
    const auto write = [&out](const char* title, const std::vector<std::string>& lines) {
        out << title << "\n";
        for (const std::string& line : lines) out << "- " << line << "\n";
        out << "\n";
    };
    write(kCoreTitle, core_);
    write(kInsightsTitle, insights_);
    write(kNotesTitle, notes_);
    write(kWarmTitle, warm_);
    if (!archive_.empty()) write(kArchiveTitle, archive_);
    if (!categories_.empty()) {
        out << kCategoriesTitle << "\n";
        for (const std::string& cat : categories_) out << "- " << cat << "\n";
        out << "\n";
    }
    return out.good();
}

void MemoryFile::remember_category(const std::string& category) {
    if (category.empty()) return;
    for (const std::string& node : category_ancestors(category)) {
        if (std::find(categories_.begin(), categories_.end(), node) != categories_.end()) continue;
        if (categories_.size() >= kMemoryMaxCategories) return;
        categories_.push_back(node);
    }
}

bool MemoryFile::declare_category(const std::string& category) {
    const std::string cat = normalize_category(category);
    if (cat.empty()) return false;
    if (cat.size() > kMemoryMaxCategoryBytes * kMemoryMaxCategoryDepth) return false;
    remember_category(cat);
    return true;
}

void MemoryFile::enforce_limits() {
    // Over the soft cap, the least-recently-used note folds into Warm (ties:
    // oldest first). Warm overflow moves the least-recently-used to Archive.
    const auto lru_index = [](const std::vector<std::string>& lines) {
        std::size_t best = 0;
        long best_day = 0;
        bool best_set = false;
        for (std::size_t i = 0; i < lines.size(); ++i) {
            // Reference date: last used, else created.
            std::string ref;
            const std::size_t last_pos = lines[i].rfind(" last ");
            if (last_pos != std::string::npos && lines[i].back() == ']') {
                ref = lines[i].substr(last_pos + 6, 10);
            }
            if (ref.empty()) ref = created_date(lines[i]);
            const long day = days_from_date(ref);
            const long key = day == 0 ? -1 : day;
            if (!best_set || key < best_day) {
                best_set = true;
                best_day = key;
                best = i;
            }
        }
        return best;
    };
    while (notes_.size() > kMemoryMaxNotes) {
        const std::size_t index = lru_index(notes_);
        warm_.push_back(notes_[index]);
        notes_.erase(notes_.begin() + static_cast<std::ptrdiff_t>(index));
    }
    while (warm_.size() > kMemoryMaxWarm) {
        const std::size_t index = lru_index(warm_);
        archive_.push_back(warm_[index]);
        warm_.erase(warm_.begin() + static_cast<std::ptrdiff_t>(index));
    }
    while (insights_.size() > kMemoryMaxInsights) {
        notes_.push_back(insights_.front());
        insights_.erase(insights_.begin());
    }
    if (archive_.size() > kMemoryMaxArchive) {
        archive_.erase(archive_.begin(),
                       archive_.begin() + static_cast<std::ptrdiff_t>(archive_.size() - kMemoryMaxArchive));
    }
}

bool MemoryFile::add(const std::string& text, bool& duplicate, bool& overflowed,
                     const std::string& meta, const std::string& category) {
    duplicate = false;
    overflowed = false;
    const std::string fact = trim(text);
    if (fact.empty() || fact.size() > kMemoryMaxLineBytes) return false;
    for (const std::vector<std::string>* section :
         {&core_, &insights_, &notes_, &warm_}) {
        for (const std::string& existing : *section) {
            if (is_superseded(existing)) continue;
            if (fact_of(existing) == fact) {
                duplicate = true;
                return false;
            }
        }
    }
    const std::string cat = normalize_category(category);
    if (!category.empty() && cat.empty()) return false;
    if (cat.size() > kMemoryMaxCategoryBytes * kMemoryMaxCategoryDepth) return false;
    std::string line = meta.empty() ? fact : meta + " " + fact;
    if (!cat.empty()) {
        // "{cat} fact" goes after the metadata block.
        if (meta.empty()) line = "{" + cat + "} " + fact;
        else line = meta + " {" + cat + "} " + fact;
        remember_category(cat);
    }
    notes_.push_back(line);
    overflowed = notes_.size() > kMemoryMaxNotes;
    enforce_limits();
    return true;
}

bool MemoryFile::insight(const std::string& text, const std::string& meta, bool& duplicate,
                         bool& overflowed) {
    duplicate = false;
    overflowed = false;
    const std::string fact = trim(text);
    if (fact.empty() || fact.size() > kMemoryMaxLineBytes) return false;
    for (const std::string& existing : insights_) {
        if (fact_of(existing) == fact) {
            duplicate = true;
            return false;
        }
    }
    const std::string line = meta.empty() ? fact : meta + " " + fact;
    insights_.push_back(line);
    overflowed = insights_.size() > kMemoryMaxInsights;
    enforce_limits();
    return true;
}

bool MemoryFile::pin(const std::string& text, const std::string& meta) {
    const std::string fact = trim(text);
    if (fact.empty() || fact.size() > kMemoryMaxLineBytes) return false;
    const auto match_fact = [&fact](const std::string& line) {
        return fact_of(line) == fact;
    };
    if (std::any_of(core_.begin(), core_.end(), match_fact)) return true;
    std::string moved = meta.empty() ? fact : meta + " " + fact;
    for (std::vector<std::string>* section : {&notes_, &warm_, &insights_}) {
        auto it = std::find_if(section->begin(), section->end(), match_fact);
        if (it != section->end()) {
            if (meta.empty()) moved = *it;
            section->erase(it);
            break;
        }
    }
    auto archived = std::find_if(archive_.begin(), archive_.end(), match_fact);
    if (archived != archive_.end()) {
        if (meta.empty()) moved = *archived;
        archive_.erase(archived);
    }
    core_.insert(core_.begin(), moved);
    return true;
}

std::string MemoryFile::remove(const std::string& match, bool allow_core) {
    const std::string needle = trim(match);
    if (needle.empty()) return {};
    const auto take = [&needle](std::vector<std::string>& lines) -> std::string {
        for (auto it = lines.begin(); it != lines.end(); ++it) {
            if (MemoryFile::is_superseded(*it)) continue;
            const std::string fact = MemoryFile::fact_of(*it);
            if (fact == needle || fact.find(needle) != std::string::npos ||
                it->find(needle) != std::string::npos) {
                const std::string removed = *it;
                lines.erase(it);
                return removed;
            }
        }
        return {};
    };
    for (std::vector<std::string>* section : {&notes_, &warm_, &insights_}) {
        std::string removed = take(*section);
        if (!removed.empty()) return removed;
    }
    if (allow_core) return take(core_);
    return {};
}

bool MemoryFile::supersede(const std::string& match, const std::string& at,
                           std::string* retired) {
    const std::string needle = trim(match);
    if (needle.empty()) return false;
    // Active entries are Core, Insights, Notes and Warm. The content is never
    // rewritten: a trailing "[superseded <stamp>]" tag is added as the entry
    // moves to Archive, so its history stays inspectable.
    const auto take = [&needle, &at](std::vector<std::string>& lines) -> std::string {
        for (auto it = lines.begin(); it != lines.end(); ++it) {
            const std::string fact = MemoryFile::fact_of(*it);
            if (fact == needle || fact.find(needle) != std::string::npos ||
                it->find(needle) != std::string::npos) {
                std::string archived = *it;
                archived += " [superseded " + at + "]";
                lines.erase(it);
                return archived;
            }
        }
        return {};
    };
    std::string archived;
    for (std::vector<std::string>* section : {&notes_, &warm_, &insights_}) {
        archived = take(*section);
        if (!archived.empty()) break;
    }
    if (archived.empty()) archived = take(core_);
    if (archived.empty()) return false;
    archive_.push_back(archived);
    if (retired != nullptr) *retired = archived;
    enforce_limits();
    return true;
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

void MemoryFile::bump_used(std::string& line, const std::string& today) {
    // Usage tag "[used N last YYYY-MM-DD]" sits before any superseded tag.
    // Recall increments the count and updates the date without touching the
    // content or category.
    const std::string cat = category_of(line);
    std::string meta, fact;
    split_meta(line, meta, fact);
    std::size_t used = 0;
    const std::size_t pos = line.rfind(kUsedPrefix);
    if (pos != std::string::npos) {
        std::sscanf(line.c_str() + pos + std::strlen(kUsedPrefix), "%zu", &used);
    }
    std::string tail;
    const std::size_t sup = line.rfind(kSupersededPrefix);
    if (sup != std::string::npos && line.back() == ']') tail = line.substr(sup);
    std::string rebuilt = meta;
    if (!cat.empty()) rebuilt += (rebuilt.empty() ? "{" : " {") + cat + "}";
    if (!rebuilt.empty()) rebuilt += " ";
    rebuilt += fact;
    rebuilt += std::string(kUsedPrefix) + std::to_string(used + 1) + " last " + today + "]";
    rebuilt += tail;
    line = rebuilt;
}

std::size_t MemoryFile::fold(const std::string& today, std::size_t idle_days) {
    const long now_days = days_from_date(today);
    if (now_days == 0) return 0;
    std::size_t moved = 0;
    std::vector<std::string> kept;
    for (std::string& line : notes_) {
        // The reference date is the last use if recorded, else creation.
        std::string ref;
        const std::size_t used_pos = line.rfind(kUsedPrefix);
        const std::size_t last_pos = line.rfind(" last ");
        if (used_pos != std::string::npos && last_pos != std::string::npos && line.back() == ']') {
            ref = line.substr(last_pos + 6, 10);
        }
        if (ref.empty()) ref = created_date(line);
        const long ref_days = days_from_date(ref);
        if (ref_days != 0 && now_days - ref_days > static_cast<long>(idle_days)) {
            warm_.push_back(line);
            ++moved;
        } else {
            kept.push_back(line);
        }
    }
    notes_.swap(kept);
    enforce_limits();
    return moved;
}

std::vector<std::string> MemoryFile::recall_query(const std::string& query, std::size_t limit,
                                                  const std::string& today) {
    const std::string needle = lower_ascii(trim(query));
    std::vector<std::string> hits;
    if (needle.empty()) return hits;
    // Tier order: active first, then semi-active, then cold history. A hit
    // from Warm or Archive is remembered back into Notes (promotion), so a
    // recalled memory becomes active again, like human recall.
    auto scan_promote = [&](const char* name, std::vector<std::string>& lines, bool promote) {
        for (auto it = lines.begin(); it != lines.end() && hits.size() < limit;) {
            if (lower_ascii(*it).find(needle) == std::string::npos) {
                ++it;
                continue;
            }
            std::string line = *it;
            bump_used(line, today);
            *it = line;
            hits.push_back(std::string(name) + (promote ? " (remembered): " : ": ") + line);
            if (promote) {
                notes_.push_back(line);
                it = lines.erase(it);
            } else {
                ++it;
            }
        }
    };
    scan_promote("core", core_, false);
    scan_promote("insights", insights_, false);
    scan_promote("notes", notes_, false);
    scan_promote("warm", warm_, true);
    scan_promote("archive", archive_, true);
    enforce_limits();
    return hits;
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
    scan("insights", insights_);
    scan("notes", notes_);
    scan("warm", warm_);
    scan("archive", archive_);
    return hits;
}

std::vector<std::string> MemoryFile::history(const std::string& query, std::size_t limit) const {
    const std::string needle = lower_ascii(trim(query));
    std::vector<std::pair<long, std::string>> entries;
    const auto scan = [&](const char* name, const std::vector<std::string>& lines) {
        for (const std::string& line : lines) {
            if (!needle.empty() && lower_ascii(line).find(needle) == std::string::npos) continue;
            entries.emplace_back(days_from_date(created_date(line)),
                                 std::string(name) + ": " + line);
        }
    };
    scan("core", core_);
    scan("insights", insights_);
    scan("notes", notes_);
    scan("warm", warm_);
    scan("archive", archive_);
    std::stable_sort(entries.begin(), entries.end(),
                     [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<std::string> out;
    for (const auto& entry : entries) {
        if (out.size() >= limit) break;
        out.push_back(entry.second);
    }
    return out;
}

bool MemoryFile::classify(const std::string& match, const std::string& category) {
    const std::string needle = trim_text(match);
    const std::string cat = normalize_category(category);
    if (needle.empty() || cat.empty()) return false;
    // Re-encode the line: metadata + "{cat} fact" + trailing tags. Content
    // and creation time stay intact; only the category changes.
    const auto rewrite = [&cat, &needle](std::string& line) -> bool {
        std::string meta, fact;
        split_meta(line, meta, fact);
        if (fact != needle && fact.find(needle) == std::string::npos) return false;
        std::string prefix = meta;
        if (!prefix.empty()) prefix += " ";
        prefix += "{" + cat + "} " + fact;
        // Preserve trailing tags (used / superseded) in their original order.
        std::size_t tags_start = line.find(" [used ");
        const std::size_t sup = line.find(" [superseded ");
        if (tags_start == std::string::npos || (sup != std::string::npos && sup < tags_start)) {
            tags_start = sup;
        }
        if (tags_start != std::string::npos) prefix += line.substr(tags_start);
        line = prefix;
        return true;
    };
    bool found = false;
    for (std::vector<std::string>* section : {&notes_, &warm_, &core_, &insights_}) {
        for (std::string& line : *section) {
            if (is_superseded(line)) continue;
            if (rewrite(line)) {
                found = true;
                break;
            }
        }
        if (found) break;
    }
    if (!found) return false;
    remember_category(cat);
    return true;
}

std::size_t MemoryFile::rename_category(const std::string& from, const std::string& to) {
    const std::string old_cat = normalize_category(from);
    const std::string new_cat = normalize_category(to);
    if (old_cat.empty() || new_cat.empty() || old_cat == new_cat) return 0;
    std::size_t moved = 0;
    const auto rewrite_cat = [&](const std::string& cat) -> std::string {
        if (cat == old_cat) return new_cat;
        if (cat.rfind(old_cat + "/", 0) == 0) return new_cat + cat.substr(old_cat.size());
        return cat;
    };
    const auto rewrite = [&](std::vector<std::string>& lines) {
        for (std::string& line : lines) {
            const std::string cat = category_of(line);
            if (cat != old_cat && cat.rfind(old_cat + "/", 0) != 0) continue;
            const std::string replacement = rewrite_cat(cat);
            std::string meta, fact;
            split_meta(line, meta, fact);
            std::string rebuilt = meta;
            if (!rebuilt.empty()) rebuilt += " ";
            rebuilt += "{" + replacement + "} " + fact;
            std::size_t tags_start = line.find(" [used ");
            const std::size_t sup = line.find(" [superseded ");
            if (tags_start == std::string::npos || (sup != std::string::npos && sup < tags_start)) {
                tags_start = sup;
            }
            if (tags_start != std::string::npos) rebuilt += line.substr(tags_start);
            line = rebuilt;
            ++moved;
        }
    };
    rewrite(notes_);
    rewrite(warm_);
    rewrite(core_);
    rewrite(insights_);
    // Taxonomy: drop old nodes, add new names (and their ancestors).
    std::vector<std::string> kept;
    for (const std::string& node : categories_) {
        if (node == old_cat || node.rfind(old_cat + "/", 0) == 0) {
            remember_category(rewrite_cat(node));
            continue;
        }
        kept.push_back(node);
    }
    categories_.swap(kept);
    remember_category(new_cat);
    return moved;
}

std::vector<std::string> MemoryFile::category_tree() const {
    // Count active entries per category (and roll up to ancestors).
    std::map<std::string, std::size_t> counts;
    const auto scan = [&counts](const std::vector<std::string>& lines) {
        for (const std::string& line : lines) {
            if (is_superseded(line)) continue;
            const std::string cat = category_of(line);
            if (cat.empty()) continue;
            for (const std::string& node : category_ancestors(cat)) ++counts[node];
        }
    };
    scan(core_);
    scan(insights_);
    scan(notes_);
    scan(warm_);
    // Collect every node: declared categories plus any appearing in lines.
    std::vector<std::string> nodes = categories_;
    for (const auto& entry : counts) {
        if (std::find(nodes.begin(), nodes.end(), entry.first) == nodes.end()) {
            nodes.push_back(entry.first);
        }
    }
    std::sort(nodes.begin(), nodes.end());
    std::vector<std::string> out;
    for (const std::string& node : nodes) {
        const int depth = static_cast<int>(std::count(node.begin(), node.end(), '/'));
        std::string line(static_cast<std::size_t>(depth) * 2, ' ');
        line += node;
        const auto it = counts.find(node);
        if (it != counts.end()) {
            line += "  [" + std::to_string(it->second) + "]";
        }
        out.push_back(line);
    }
    return out;
}

std::size_t MemoryFile::consolidate_duplicates() {
    // Group active notes + warm by normalized text; within a group keep the
    // one with the newest "last used" (or creation) and supersede the rest
    // (tagged and moved to Archive, history intact).
    const auto recency = [](const std::string& line) -> long {
        std::string ref;
        const std::size_t last_pos = line.rfind(" last ");
        if (last_pos != std::string::npos && line.back() == ']') ref = line.substr(last_pos + 6, 10);
        if (ref.empty()) ref = created_date(line);
        return days_from_date(ref);
    };
    std::map<std::string, std::string> best;  // normalized -> chosen line
    for (const std::vector<std::string>* section : {&notes_, &warm_}) {
        for (const std::string& line : *section) {
            if (is_superseded(line)) continue;
            const std::string key = normalized_fact(fact_of(line));
            if (key.empty()) continue;
            auto it = best.find(key);
            if (it == best.end() || recency(line) > recency(it->second)) best[key] = line;
        }
    }
    std::size_t retired = 0;
    const auto prune = [&](std::vector<std::string>& lines) {
        std::vector<std::string> kept;
        for (const std::string& line : lines) {
            if (is_superseded(line)) continue;
            const std::string key = normalized_fact(fact_of(line));
            const auto it = best.find(key);
            if (it != best.end() && it->second != line) {
                std::string archived = line;
                archived += " [superseded consolidated]";
                archive_.push_back(archived);
                ++retired;
                continue;
            }
            kept.push_back(line);
        }
        lines.swap(kept);
    };
    prune(notes_);
    prune(warm_);
    if (retired > 0) enforce_limits();
    return retired;
}

std::vector<std::string> MemoryFile::list_category(const std::string& prefix) const {
    const std::string needle = normalize_category(prefix);
    std::vector<std::string> out;
    const auto scan = [&](const char* name, const std::vector<std::string>& lines) {
        for (const std::string& line : lines) {
            const std::string cat = category_of(line);
            if (!needle.empty()) {
                if (cat != needle && cat.rfind(needle + "/", 0) != 0) continue;
            } else if (cat.empty() && name != std::string("core")) {
                // uncategorized lines still list when no prefix is asked
            }
            const std::string label = cat.empty() ? "(uncategorized)" : cat;
            out.push_back(std::string(name) + " [" + label + "]: " + fact_of(line));
        }
    };
    scan("core", core_);
    scan("notes", notes_);
    scan("warm", warm_);
    return out;
}

std::string MemoryFile::recall_text(std::size_t capacity, bool& truncated) const {
    truncated = false;
    std::string out;
    const auto append_line = [&](const std::string& line) -> bool {
        if (is_superseded(line)) return true;
        const std::string rendered = "- " + line + "\n";
        if (out.size() + rendered.size() > capacity) {
            truncated = true;
            return false;
        }
        out += rendered;
        return true;
    };
    // Core, then Insights, then Notes grouped by category (alphabetical), and
    // within a category the newest (last appended) first, until the budget is
    // full. Notes left out stay reachable through remember/search.
    for (const std::string& line : core_) {
        if (!append_line(line)) break;
    }
    if (!truncated) {
        for (const std::string& line : insights_) {
            if (!append_line(line)) break;
        }
    }
    if (!truncated) {
        std::map<std::string, std::vector<const std::string*>> grouped;
        for (const std::string& line : notes_) {
            const std::string cat = category_of(line);
            grouped[cat.empty() ? std::string("~") : cat].push_back(&line);
        }
        for (auto& entry : grouped) {
            for (auto it = entry.second.rbegin(); it != entry.second.rend(); ++it) {
                if (!append_line(**it)) break;
            }
            if (truncated) break;
        }
    }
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
    const std::string rendered = file_.recall_text(user_facts.capacity() - user_facts.size(),
                                                   truncated);
    std::size_t pos = 0;
    while (pos < rendered.size()) {
        std::size_t end = rendered.find('\n', pos);
        if (end == std::string::npos) end = rendered.size();
        const std::string line = rendered.substr(pos, end - pos);  // "- <line>"
        pos = end + 1;
        if (line.size() < 2) continue;
        const std::string stored = line.substr(2);
        const std::string fact = MemoryFile::fact_of(stored);
        if (inner.find(fact) != std::string::npos) continue;
        if (!user_facts.append(line.c_str(), line.size()) ||
            !user_facts.append("\n")) {
            truncated = true;
            return ok;
        }
    }
    return ok;
}

}  // namespace agent::host
