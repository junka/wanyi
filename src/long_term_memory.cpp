#include "agent/long_term_memory.hpp"

#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>

namespace agent {
namespace {

constexpr std::size_t kNpos = static_cast<std::size_t>(-1);
constexpr const char* kCoreTitle = "## Core";
constexpr const char* kInsightsTitle = "## Insights";
constexpr const char* kNotesTitle = "## Notes";
constexpr const char* kWarmTitle = "## Warm";
constexpr const char* kArchiveTitle = "## Archive";
constexpr const char* kCategoriesTitle = "## Categories";
constexpr const char* kUsedPrefix = " [used ";
constexpr const char* kSupersededPrefix = " [superseded ";

struct Span {
    const char* data = nullptr;
    std::size_t size = 0;
    bool empty() const noexcept { return size == 0; }
};

bool find_sub(const char* hay, std::size_t hsize, const char* needle, std::size_t nsize,
              std::size_t from, std::size_t& at) noexcept {
    if (nsize == 0 || hsize < nsize || from > hsize - nsize) return false;
    for (std::size_t i = from; i + nsize <= hsize; ++i) {
        if (std::memcmp(hay + i, needle, nsize) == 0) {
            at = i;
            return true;
        }
    }
    return false;
}

bool contains(const char* hay, std::size_t hsize, const char* needle, std::size_t nsize) noexcept {
    std::size_t at = 0;
    return find_sub(hay, hsize, needle, nsize, 0, at);
}

Span trim_span(const char* s, std::size_t n) noexcept {
    std::size_t b = 0, e = n;
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\n' || s[b] == '\r')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\n' || s[e - 1] == '\r')) --e;
    return Span{s + b, e - b};
}

bool span_eq(Span a, Span b) noexcept {
    return a.size == b.size && (a.size == 0 || std::memcmp(a.data, b.data, a.size) == 0);
}

bool span_sub(Span hay, Span needle) noexcept {
    if (needle.empty()) return false;
    std::size_t at = 0;
    return find_sub(hay.data, hay.size, needle.data, needle.size, 0, at);
}

long days_from_date(Span date) noexcept {
    if (date.size < 10) return 0;
    int y = 0, m = 0, d = 0;
    char buf[11];
    std::memcpy(buf, date.data, 10);
    buf[10] = '\0';
    if (std::sscanf(buf, "%d-%d-%d", &y, &m, &d) != 3) return 0;
    y -= m <= 2 ? 1 : 0;
    const long era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + static_cast<unsigned>(d) - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097L + static_cast<long>(doe) - 719468L;
}

struct Parts {
    Span meta;
    Span cat;
    Span fact;
    Span tags;
};

Parts parse_parts(const char* line, std::size_t size) noexcept {
    Parts p;
    Span body = trim_span(line, size);
    if (body.size > 0 && body.data[0] == '[') {
        std::size_t close = 0;
        if (find_sub(body.data, body.size, "]", 1, 1, close)) {
            p.meta = Span{body.data, close + 1};
            body = trim_span(body.data + close + 1, body.size - close - 1);
        }
    }
    std::size_t used_at = kNpos, sup_at = kNpos, tmp = 0;
    if (find_sub(body.data, body.size, kUsedPrefix, std::strlen(kUsedPrefix), 0, tmp)) {
        used_at = tmp;
    }
    if (find_sub(body.data, body.size, kSupersededPrefix, std::strlen(kSupersededPrefix), 0, tmp)) {
        sup_at = tmp;
    }
    const std::size_t tag_at = used_at < sup_at ? used_at : sup_at;
    if (tag_at != kNpos) {
        p.tags = Span{body.data + tag_at, body.size - tag_at};
        body = trim_span(body.data, tag_at);
    }
    if (body.size > 0 && body.data[0] == '{') {
        std::size_t close = 0;
        if (find_sub(body.data, body.size, "}", 1, 1, close) && close > 1) {
            p.cat = Span{body.data + 1, close - 1};
            body = trim_span(body.data + close + 1, body.size - close - 1);
        }
    }
    p.fact = body;
    return p;
}

bool normalize_category(Span raw, MemoryCategory& out) noexcept {
    out.clear();
    std::size_t pos = 0;
    std::size_t levels = 0;
    while (pos <= raw.size) {
        std::size_t slash = pos;
        while (slash < raw.size && raw.data[slash] != '/') ++slash;
        const Span part = trim_span(raw.data + pos, slash - pos);
        if (!part.empty() && part.size <= kLongTermMaxCategoryBytes &&
            levels < kLongTermMaxCategoryDepth) {
            if (!out.empty() && !out.append("/")) return false;
            if (!out.append(part.data, part.size)) return false;
            ++levels;
        }
        if (slash >= raw.size) break;
        pos = slash + 1;
    }
    return !out.empty();
}

bool normalized_fact(Span text, FixedText<kMemoryLineCapacity>& out) noexcept {
    out.clear();
    bool space = false;
    std::size_t i = 0;
    const auto drop_ascii = [](char c) {
        return std::strchr(".,;:!?~`'\"()[]{}<>-_/\\|", c) != nullptr;
    };
    while (i < text.size) {
        const unsigned char c = static_cast<unsigned char>(text.data[i]);
        if (c < 0x80) {
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                space = true;
                ++i;
                continue;
            }
            if (drop_ascii(static_cast<char>(c))) {
                ++i;
                continue;
            }
            const char lower = static_cast<char>(std::tolower(c));
            if (space && !out.empty() && !out.append(" ")) return false;
            space = false;
            if (!out.append(&lower, 1)) return false;
            ++i;
            continue;
        }
        std::size_t len = 1;
        if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        if (len > text.size - i) len = text.size - i;
        unsigned cp = c;
        if (len == 2) cp = ((cp & 0x1F) << 6) | (static_cast<unsigned char>(text.data[i + 1]) & 0x3F);
        else if (len == 3) {
            cp = ((cp & 0x0F) << 12) |
                 ((static_cast<unsigned char>(text.data[i + 1]) & 0x3F) << 6) |
                 (static_cast<unsigned char>(text.data[i + 2]) & 0x3F);
        } else if (len == 4) {
            cp = ((cp & 0x07) << 18) |
                 ((static_cast<unsigned char>(text.data[i + 1]) & 0x3F) << 12) |
                 ((static_cast<unsigned char>(text.data[i + 2]) & 0x3F) << 6) |
                 (static_cast<unsigned char>(text.data[i + 3]) & 0x3F);
        }
        if (cp >= 0xFF01 && cp <= 0xFF5E) {
            const char ascii = static_cast<char>(cp - 0xFF01 + 0x21);
            if (ascii == ' ') {
                space = true;
                i += len;
                continue;
            }
            if (drop_ascii(ascii)) {
                i += len;
                continue;
            }
            const char lower = static_cast<char>(std::tolower(static_cast<unsigned char>(ascii)));
            if (space && !out.empty() && !out.append(" ")) return false;
            space = false;
            if (!out.append(&lower, 1)) return false;
            i += len;
            continue;
        }
        if (cp >= 0x3000 && cp <= 0x303F) {
            if (cp == 0x3000) space = true;
            i += len;
            continue;
        }
        if (space && !out.empty() && !out.append(" ")) return false;
        space = false;
        if (!out.append(text.data + i, len)) return false;
        i += len;
    }
    return true;
}

Span recency_date(const Parts& p) noexcept {
    if (!p.tags.empty()) {
        std::size_t at = 0;
        if (find_sub(p.tags.data, p.tags.size, " last ", 6, 0, at) && at + 6 + 10 <= p.tags.size) {
            return Span{p.tags.data + at + 6, 10};
        }
    }
    if (p.meta.size >= 12 && p.meta.data[0] == '[' && p.meta.data[1] >= '0' &&
        p.meta.data[1] <= '9') {
        return Span{p.meta.data + 1, 10};
    }
    return Span{};
}

Span meta_date(const Parts& p) noexcept {
    if (p.meta.size >= 12 && p.meta.data[0] == '[' && p.meta.data[1] >= '0' &&
        p.meta.data[1] <= '9') {
        return Span{p.meta.data + 1, 10};
    }
    return Span{};
}

bool lower_copy(Span s, FixedText<kMemoryLineCapacity>& out) noexcept {
    out.clear();
    for (std::size_t i = 0; i < s.size; ++i) {
        const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(s.data[i])));
        if (!out.append(&c, 1)) return false;
    }
    return true;
}

bool is_superseded_span(Span s) noexcept {
    return contains(s.data, s.size, kSupersededPrefix, std::strlen(kSupersededPrefix));
}

bool build_line(const Parts& parts, MemoryLine& out) noexcept {
    // Parts may point into `out`'s own buffer (in-place rewrite): build into a
    // temporary and assign at the end.
    MemoryLine temp;
    if (!parts.meta.empty()) {
        if (!temp.append(parts.meta.data, parts.meta.size) || !temp.append(" ")) return false;
    }
    if (!parts.cat.empty()) {
        if (!temp.append("{") || !temp.append(parts.cat.data, parts.cat.size) || !temp.append("} ")) {
            return false;
        }
    }
    if (!temp.append(parts.fact.data, parts.fact.size)) return false;
    if (!parts.tags.empty() && !temp.append(parts.tags.data, parts.tags.size)) return false;
    out.assign(temp.c_str(), temp.size());
    return true;
}

bool replace_category_in_line(const MemoryLine& line, Span new_cat, MemoryLine& out) noexcept {
    Parts p = parse_parts(line.c_str(), line.size());
    p.cat = new_cat;
    return build_line(p, out);
}

bool bump_used_line(MemoryLine& line, const char* today) noexcept {
    Parts p = parse_parts(line.c_str(), line.size());
    std::size_t used = 0;
    std::size_t sup_at = kNpos;
    if (!p.tags.empty()) {
        std::size_t at = 0;
        if (find_sub(p.tags.data, p.tags.size, kUsedPrefix, std::strlen(kUsedPrefix), 0, at)) {
            std::sscanf(p.tags.data + at + std::strlen(kUsedPrefix), "%zu", &used);
        }
        if (find_sub(p.tags.data, p.tags.size, kSupersededPrefix, std::strlen(kSupersededPrefix), 0,
                     at)) {
            sup_at = at;
        }
    }
    char number[32];
    std::snprintf(number, sizeof(number), "%zu", used + 1);
    MemoryLine tags;
    if (!tags.append(kUsedPrefix) || !tags.append(number) || !tags.append(" last ") ||
        !tags.append(today) || !tags.append("]")) {
        return false;
    }
    if (sup_at != kNpos && !tags.append(p.tags.data + sup_at, p.tags.size - sup_at)) return false;
    p.tags = Span{tags.c_str(), tags.size()};
    return build_line(p, line);
}

bool append_superseded_tag(MemoryLine& line, const char* at) noexcept {
    return line.append(kSupersededPrefix) && line.append(at) && line.append("]");
}

// Removes index `index` from one of the fixed tiers.
void erase_at(MemoryTier tier, std::size_t index,
              std::array<MemoryLine, kLongTermCoreCapacity>& core, std::size_t& core_count,
              std::array<MemoryLine, kLongTermInsightsCapacity>& insights,
              std::size_t& insights_count,
              std::array<MemoryLine, kLongTermNotesCapacity>& notes, std::size_t& notes_count,
              std::array<MemoryLine, kLongTermWarmCapacity>& warm, std::size_t& warm_count,
              std::array<MemoryLine, kLongTermArchiveCapacity>& archive,
              std::size_t& archive_count) noexcept {
    switch (tier) {
        case MemoryTier::core:
            for (std::size_t j = index + 1; j < core_count; ++j) core[j - 1] = core[j];
            --core_count;
            break;
        case MemoryTier::insights:
            for (std::size_t j = index + 1; j < insights_count; ++j) insights[j - 1] = insights[j];
            --insights_count;
            break;
        case MemoryTier::notes:
            for (std::size_t j = index + 1; j < notes_count; ++j) notes[j - 1] = notes[j];
            --notes_count;
            break;
        case MemoryTier::warm:
            for (std::size_t j = index + 1; j < warm_count; ++j) warm[j - 1] = warm[j];
            --warm_count;
            break;
        case MemoryTier::archive:
            for (std::size_t j = index + 1; j < archive_count; ++j) archive[j - 1] = archive[j];
            --archive_count;
            break;
    }
}

}  // namespace

// --- Static helpers ---------------------------------------------------------

bool LongTermMemory::fact_of(const char* line, std::size_t size,
                             FixedText<kMemoryLineCapacity>& out) noexcept {
    const Parts p = parse_parts(line, size);
    out.clear();
    return out.assign(p.fact.data != nullptr ? p.fact.data : "", p.fact.size);
}

bool LongTermMemory::category_of(const char* line, std::size_t size,
                                 FixedText<kMemoryLineCapacity>& out) noexcept {
    const Parts p = parse_parts(line, size);
    out.clear();
    return out.assign(p.cat.data != nullptr ? p.cat.data : "", p.cat.size);
}

bool LongTermMemory::is_superseded(const char* line, std::size_t size) noexcept {
    return is_superseded_span(Span{line, size});
}

const char* LongTermMemory::tier_name(MemoryTier tier) noexcept {
    switch (tier) {
        case MemoryTier::core: return "core";
        case MemoryTier::insights: return "insights";
        case MemoryTier::notes: return "notes";
        case MemoryTier::warm: return "warm";
        case MemoryTier::archive: return "archive";
    }
    return "?";
}

// --- Access -----------------------------------------------------------------

std::size_t LongTermMemory::count(MemoryTier tier) const noexcept {
    switch (tier) {
        case MemoryTier::core: return core_.count;
        case MemoryTier::insights: return insights_.count;
        case MemoryTier::notes: return notes_.count;
        case MemoryTier::warm: return warm_.count;
        case MemoryTier::archive: return archive_.count;
    }
    return 0;
}

const MemoryLine& LongTermMemory::line(MemoryTier tier, std::size_t index) const noexcept {
    static const MemoryLine kEmpty{};
    switch (tier) {
        case MemoryTier::core: return index < core_.count ? core_.items[index] : kEmpty;
        case MemoryTier::insights: return index < insights_.count ? insights_.items[index] : kEmpty;
        case MemoryTier::notes: return index < notes_.count ? notes_.items[index] : kEmpty;
        case MemoryTier::warm: return index < warm_.count ? warm_.items[index] : kEmpty;
        case MemoryTier::archive: return index < archive_.count ? archive_.items[index] : kEmpty;
    }
    return kEmpty;
}

const MemoryCategory& LongTermMemory::category(std::size_t index) const noexcept {
    static const MemoryCategory kEmpty{};
    return index < category_count_ ? categories_[index] : kEmpty;
}

// --- Storage ----------------------------------------------------------------

bool LongTermMemory::load() noexcept {
    core_.count = insights_.count = notes_.count = warm_.count = archive_.count = 0;
    category_count_ = 0;
    if (!io_.rewind()) return false;
    MemoryTier section = MemoryTier::notes;
    bool in_categories = false;
    for (;;) {
        MemoryLine raw;
        bool eof = false;
        if (!io_.next(raw, eof)) return false;
        if (eof) break;
        Span s = trim_span(raw.c_str(), raw.size());
        if (s.empty()) continue;
        if (s.data[0] == '#') {
            in_categories = false;
            if (span_sub(s, Span{"Core", 4})) section = MemoryTier::core;
            else if (span_sub(s, Span{"Insights", 8})) section = MemoryTier::insights;
            else if (span_sub(s, Span{"Warm", 4})) section = MemoryTier::warm;
            else if (span_sub(s, Span{"Archive", 7})) section = MemoryTier::archive;
            else if (span_sub(s, Span{"Categories", 10})) in_categories = true;
            else section = MemoryTier::notes;
            continue;
        }
        if (s.size >= 2 && s.data[0] == '-' && s.data[1] == ' ') {
            s = trim_span(s.data + 2, s.size - 2);
        }
        if (s.empty()) continue;
        MemoryLine stored;
        if (!stored.assign(s.data, s.size)) return false;
        if (in_categories) {
            if (category_count_ < kLongTermCategoryCapacity && !has_category(stored.c_str())) {
                categories_[category_count_].assign(stored.c_str());
                ++category_count_;
            }
            continue;
        }
        switch (section) {
            case MemoryTier::core:
                if (core_.count < kLongTermCoreCapacity) core_.items[core_.count++] = stored;
                break;
            case MemoryTier::insights:
                if (insights_.count < kLongTermInsightsCapacity) insights_.items[insights_.count++] = stored;
                break;
            case MemoryTier::warm:
                if (warm_.count < kLongTermWarmCapacity) warm_.items[warm_.count++] = stored;
                break;
            case MemoryTier::archive:
                if (archive_.count < kLongTermArchiveCapacity) archive_.items[archive_.count++] = stored;
                break;
            case MemoryTier::notes:
                if (notes_.count < kLongTermNotesCapacity) notes_.items[notes_.count++] = stored;
                break;
        }
        if (section != MemoryTier::core && section != MemoryTier::insights &&
            section != MemoryTier::archive) {
            MemoryLine cat;
            if (category_of(stored.c_str(), stored.size(), cat) && !cat.empty()) {
                (void)remember_category(cat.c_str());
            }
        }
    }
    return true;
}

bool LongTermMemory::save() noexcept {
    if (!io_.begin_write()) return false;
    const auto write_tier = [this](const char* title, MemoryTier tier) -> bool {
        MemoryLine line;
        if (!line.assign(title) || !io_.write(line)) return false;
        const std::size_t n = count(tier);
        for (std::size_t i = 0; i < n; ++i) {
            line.clear();
            if (!line.append("- ") || !line.append(this->line(tier, i).c_str()) ||
                !io_.write(line)) {
                return false;
            }
        }
        line.clear();
        return io_.write(line);
    };
    if (!write_tier(kCoreTitle, MemoryTier::core)) return false;
    if (!write_tier(kInsightsTitle, MemoryTier::insights)) return false;
    if (!write_tier(kNotesTitle, MemoryTier::notes)) return false;
    if (!write_tier(kWarmTitle, MemoryTier::warm)) return false;
    if (archive_.count > 0 && !write_tier(kArchiveTitle, MemoryTier::archive)) return false;
    if (category_count_ > 0) {
        MemoryLine line;
        if (!line.assign(kCategoriesTitle) || !io_.write(line)) return false;
        for (std::size_t i = 0; i < category_count_; ++i) {
            line.clear();
            if (!line.append("- ") || !line.append(categories_[i].c_str()) ||
                !io_.write(line)) {
                return false;
            }
        }
        line.clear();
        if (!io_.write(line)) return false;
    }
    return io_.commit();
}

bool LongTermMemory::has_category(const char* category) const noexcept {
    if (category == nullptr) return false;
    for (std::size_t i = 0; i < category_count_; ++i) {
        if (categories_[i].equals(category)) return true;
    }
    return false;
}

bool LongTermMemory::remember_category(const char* category) noexcept {
    if (category == nullptr || *category == '\0') return false;
    MemoryCategory prefix;
    std::size_t pos = 0;
    const std::size_t size = std::strlen(category);
    while (pos <= size) {
        std::size_t slash = pos;
        while (slash < size && category[slash] != '/') ++slash;
        if (slash > pos) {
            if (!prefix.empty() && !prefix.append("/")) return false;
            if (!prefix.append(category + pos, slash - pos)) return false;
            if (!has_category(prefix.c_str())) {
                if (category_count_ >= kLongTermCategoryCapacity) return false;
                if (!categories_[category_count_].assign(prefix.c_str())) return false;
                ++category_count_;
            }
        }
        if (slash >= size) break;
        pos = slash + 1;
    }
    return true;
}

void LongTermMemory::enforce_limits() noexcept {
    const auto lru_index = [this](MemoryTier tier, std::size_t n) {
        std::size_t best = 0;
        long best_day = 0;
        bool best_set = false;
        for (std::size_t i = 0; i < n; ++i) {
            const MemoryLine& item = line(tier, i);
            const Parts p = parse_parts(item.c_str(), item.size());
            const Span ref = recency_date(p);
            const long day = ref.empty() ? 0 : days_from_date(ref);
            const long key = day == 0 ? -1 : day;
            if (!best_set || key < best_day) {
                best_set = true;
                best_day = key;
                best = i;
            }
        }
        return best;
    };
    while (notes_.count > kLongTermNotesCapacity) {
        const std::size_t index = lru_index(MemoryTier::notes, notes_.count);
        if (warm_.count < kLongTermWarmCapacity) warm_.items[warm_.count++] = notes_.items[index];
        erase_at(MemoryTier::notes, index, core_.items, core_.count, insights_.items,
                 insights_.count, notes_.items, notes_.count, warm_.items, warm_.count,
                 archive_.items, archive_.count);
    }
    while (warm_.count > kLongTermWarmCapacity) {
        const std::size_t index = lru_index(MemoryTier::warm, warm_.count);
        if (archive_.count < kLongTermArchiveCapacity) archive_.items[archive_.count++] = warm_.items[index];
        erase_at(MemoryTier::warm, index, core_.items, core_.count, insights_.items,
                 insights_.count, notes_.items, notes_.count, warm_.items, warm_.count,
                 archive_.items, archive_.count);
    }
    while (insights_.count > kLongTermInsightsCapacity) {
        if (notes_.count < kLongTermNotesCapacity) notes_.items[notes_.count++] = insights_.items[0];
        erase_at(MemoryTier::insights, 0, core_.items, core_.count, insights_.items,
                 insights_.count, notes_.items, notes_.count, warm_.items, warm_.count,
                 archive_.items, archive_.count);
    }
    if (archive_.count > kLongTermArchiveCapacity) {
        const std::size_t drop = archive_.count - kLongTermArchiveCapacity;
        for (std::size_t j = drop; j < archive_.count; ++j) archive_.items[j - drop] = archive_.items[j];
        archive_.count = kLongTermArchiveCapacity;
    }
}

// --- Mutations --------------------------------------------------------------

bool LongTermMemory::add(const char* text, std::size_t text_size, const char* meta,
                         const char* category, bool& duplicate, bool& overflowed) noexcept {
    duplicate = false;
    overflowed = false;
    const Span trimmed = trim_span(text, text_size);
    if (trimmed.empty() || trimmed.size > kLongTermMaxLineBytes) return false;
    MemoryCategory cat;
    const Span raw_cat{category != nullptr ? category : "",
                       category != nullptr ? std::strlen(category) : 0};
    if (!raw_cat.empty() && !normalize_category(raw_cat, cat)) return false;
    const MemoryTier tiers[] = {MemoryTier::core, MemoryTier::insights, MemoryTier::notes,
                                MemoryTier::warm};
    for (MemoryTier tier : tiers) {
        const std::size_t n = count(tier);
        for (std::size_t i = 0; i < n; ++i) {
            const MemoryLine& item = line(tier, i);
            if (is_superseded_span(Span{item.c_str(), item.size()})) continue;
            const Parts p = parse_parts(item.c_str(), item.size());
            if (span_eq(p.fact, trimmed)) {
                duplicate = true;
                return false;
            }
        }
    }
    MemoryLine line;
    if (meta != nullptr && *meta != '\0') {
        if (!line.append(meta) || !line.append(" ")) return false;
    }
    if (!cat.empty()) {
        if (!line.append("{") || !line.append(cat.c_str()) || !line.append("} ")) return false;
    }
    if (!line.append(trimmed.data, trimmed.size)) return false;
    overflowed = notes_.count >= kLongTermNotesCapacity;
    if (notes_.count >= kLongTermNotesCapacity) {
        // Fold the least-recently-used note into warm before appending.
        std::size_t lru = 0;
        long best_day = 0;
        bool best_set = false;
        for (std::size_t i = 0; i < notes_.count; ++i) {
            const Parts p = parse_parts(notes_.items[i].c_str(), notes_.items[i].size());
            const Span ref = recency_date(p);
            const long day = ref.empty() ? 0 : days_from_date(ref);
            const long key = day == 0 ? -1 : day;
            if (!best_set || key < best_day) {
                best_set = true;
                best_day = key;
                lru = i;
            }
        }
        if (warm_.count < kLongTermWarmCapacity) {
            warm_.items[warm_.count++] = notes_.items[lru];
        } else if (archive_.count < kLongTermArchiveCapacity) {
            archive_.items[archive_.count++] = notes_.items[lru];
        } else {
            return false;
        }
        erase_at(MemoryTier::notes, lru, core_.items, core_.count, insights_.items,
                 insights_.count, notes_.items, notes_.count, warm_.items, warm_.count,
                 archive_.items, archive_.count);
    }
    notes_.items[notes_.count++] = line;
    if (!cat.empty()) (void)remember_category(cat.c_str());
    enforce_limits();
    return true;
}

bool LongTermMemory::insight(const char* text, std::size_t text_size, const char* meta,
                             bool& duplicate, bool& overflowed) noexcept {
    duplicate = false;
    overflowed = false;
    const Span trimmed = trim_span(text, text_size);
    if (trimmed.empty() || trimmed.size > kLongTermMaxLineBytes) return false;
    for (std::size_t i = 0; i < insights_.count; ++i) {
        const Parts p = parse_parts(insights_.items[i].c_str(), insights_.items[i].size());
        if (span_eq(p.fact, trimmed)) {
            duplicate = true;
            return false;
        }
    }
    MemoryLine line;
    if (meta != nullptr && *meta != '\0') {
        if (!line.append(meta) || !line.append(" ")) return false;
    }
    if (!line.append(trimmed.data, trimmed.size)) return false;
    overflowed = insights_.count >= kLongTermInsightsCapacity;
    if (insights_.count >= kLongTermInsightsCapacity) return false;
    insights_.items[insights_.count++] = line;
    return true;
}

bool LongTermMemory::pin(const char* text, std::size_t text_size, const char* meta) noexcept {
    const Span trimmed = trim_span(text, text_size);
    if (trimmed.empty() || trimmed.size > kLongTermMaxLineBytes) return false;
    for (std::size_t i = 0; i < core_.count; ++i) {
        const Parts p = parse_parts(core_.items[i].c_str(), core_.items[i].size());
        if (span_eq(p.fact, trimmed)) return true;
    }
    const MemoryTier search[] = {MemoryTier::notes, MemoryTier::insights, MemoryTier::warm,
                                 MemoryTier::archive};
    MemoryLine line;
    bool found = false;
    for (MemoryTier tier : search) {
        if (found) break;
        const std::size_t n = const_cast<LongTermMemory*>(this)->count(tier);
        for (std::size_t i = 0; i < n; ++i) {
            const MemoryLine item = this->line(tier, i);
            const Parts p = parse_parts(item.c_str(), item.size());
            if (!span_eq(p.fact, trimmed)) continue;
            line = item;
            found = true;
            erase_at(tier, i, core_.items, core_.count, insights_.items, insights_.count,
                     notes_.items, notes_.count, warm_.items, warm_.count, archive_.items,
                     archive_.count);
            break;
        }
    }
    if (!found) {
        if (meta != nullptr && *meta != '\0') {
            if (!line.append(meta) || !line.append(" ")) return false;
        }
        if (!line.append(trimmed.data, trimmed.size)) return false;
    }
    if (core_.count >= kLongTermCoreCapacity) return false;
    for (std::size_t j = core_.count; j > 0; --j) core_.items[j] = core_.items[j - 1];
    core_.items[0] = line;
    ++core_.count;
    return true;
}

bool LongTermMemory::remove(const MemoryLine& match, bool allow_core) noexcept {
    if (match.empty()) return false;
    const Span needle{match.c_str(), match.size()};
    const MemoryTier tiers[] = {MemoryTier::notes, MemoryTier::warm, MemoryTier::insights,
                                MemoryTier::core};
    for (MemoryTier tier : tiers) {
        if (tier == MemoryTier::core && !allow_core) continue;
        const std::size_t n = const_cast<LongTermMemory*>(this)->count(tier);
        for (std::size_t i = 0; i < n; ++i) {
            const MemoryLine item = this->line(tier, i);
            if (is_superseded_span(Span{item.c_str(), item.size()})) continue;
            const Parts p = parse_parts(item.c_str(), item.size());
            if (!span_sub(p.fact, needle) &&
                !span_sub(Span{item.c_str(), item.size()}, needle)) {
                continue;
            }
            erase_at(tier, i, core_.items, core_.count, insights_.items, insights_.count,
                     notes_.items, notes_.count, warm_.items, warm_.count, archive_.items,
                     archive_.count);
            return true;
        }
    }
    return false;
}

bool LongTermMemory::supersede(const MemoryLine& match, const char* at,
                               MemoryLine* retired) noexcept {
    if (match.empty() || at == nullptr) return false;
    const Span needle{match.c_str(), match.size()};
    const MemoryTier tiers[] = {MemoryTier::notes, MemoryTier::warm, MemoryTier::insights,
                                MemoryTier::core};
    for (MemoryTier tier : tiers) {
        const std::size_t n = const_cast<LongTermMemory*>(this)->count(tier);
        for (std::size_t i = 0; i < n; ++i) {
            MemoryLine item = this->line(tier, i);
            const Parts p = parse_parts(item.c_str(), item.size());
            if (!span_sub(p.fact, needle) &&
                !span_sub(Span{item.c_str(), item.size()}, needle)) {
                continue;
            }
            if (archive_.count >= kLongTermArchiveCapacity) return false;
            if (!append_superseded_tag(item, at)) return false;
            archive_.items[archive_.count++] = item;
            erase_at(tier, i, core_.items, core_.count, insights_.items, insights_.count,
                     notes_.items, notes_.count, warm_.items, warm_.count, archive_.items,
                     archive_.count);
            if (retired != nullptr) *retired = item;
            return true;
        }
    }
    return false;
}

bool LongTermMemory::move_to_archive(const MemoryLine& match, bool& found) noexcept {
    found = false;
    if (match.empty()) return false;
    const Span needle{match.c_str(), match.size()};
    const MemoryTier tiers[] = {MemoryTier::notes, MemoryTier::warm, MemoryTier::insights,
                                MemoryTier::core};
    for (MemoryTier tier : tiers) {
        const std::size_t n = const_cast<LongTermMemory*>(this)->count(tier);
        for (std::size_t i = 0; i < n; ++i) {
            const MemoryLine item = this->line(tier, i);
            if (is_superseded_span(Span{item.c_str(), item.size()})) continue;
            const Parts p = parse_parts(item.c_str(), item.size());
            if (!span_sub(p.fact, needle) &&
                !span_sub(Span{item.c_str(), item.size()}, needle)) {
                continue;
            }
            if (archive_.count >= kLongTermArchiveCapacity) return false;
            archive_.items[archive_.count++] = item;
            erase_at(tier, i, core_.items, core_.count, insights_.items, insights_.count,
                     notes_.items, notes_.count, warm_.items, warm_.count, archive_.items,
                     archive_.count);
            found = true;
            return true;
        }
    }
    return false;
}

std::size_t LongTermMemory::fold(const char* today, std::size_t idle_days) noexcept {
    const Span today_span{today, today != nullptr ? std::strlen(today) : 0};
    const long now_days = days_from_date(today_span);
    if (now_days == 0) return 0;
    std::size_t moved = 0;
    std::size_t i = 0;
    while (i < notes_.count) {
        const MemoryLine item = notes_.items[i];
        const Parts p = parse_parts(item.c_str(), item.size());
        const Span ref = recency_date(p);
        const long ref_days = ref.empty() ? 0 : days_from_date(ref);
        if (ref_days != 0 && now_days - ref_days > static_cast<long>(idle_days)) {
            if (warm_.count < kLongTermWarmCapacity) warm_.items[warm_.count++] = item;
            else if (archive_.count < kLongTermArchiveCapacity) archive_.items[archive_.count++] = item;
            erase_at(MemoryTier::notes, i, core_.items, core_.count, insights_.items,
                     insights_.count, notes_.items, notes_.count, warm_.items, warm_.count,
                     archive_.items, archive_.count);
            ++moved;
        } else {
            ++i;
        }
    }
    enforce_limits();
    return moved;
}

bool LongTermMemory::recall_query(const char* query, const char* today, std::size_t limit,
                                  MemoryText& out) noexcept {
    out.clear();
    FixedText<kMemoryLineCapacity> needle;
    if (!lower_copy(Span{query, query != nullptr ? std::strlen(query) : 0}, needle)) return false;
    if (needle.empty()) return true;
    const MemoryTier tiers[] = {MemoryTier::core, MemoryTier::insights, MemoryTier::notes,
                                MemoryTier::warm, MemoryTier::archive};
    for (MemoryTier tier : tiers) {
        std::size_t i = 0;
        while (i < count(tier) && limit > 0) {
            MemoryLine item = line(tier, i);
            FixedText<kMemoryLineCapacity> lower;
            if (!lower_copy(Span{item.c_str(), item.size()}, lower) ||
                !lower.contains(needle.c_str(), needle.size())) {
                ++i;
                continue;
            }
            const bool promote = tier == MemoryTier::warm || tier == MemoryTier::archive;
            if (today != nullptr && !is_superseded_span(Span{item.c_str(), item.size()})) {
                if (!bump_used_line(item, today)) return false;
            }
            if (!out.empty() && !out.append("\n")) return false;
            if (!out.append(tier_name(tier)) || !out.append(promote ? " (remembered): " : ": ") ||
                !out.append(item.c_str(), item.size())) {
                return false;
            }
            --limit;
            if (promote && notes_.count < kLongTermNotesCapacity) {
                notes_.items[notes_.count++] = item;
                erase_at(tier, i, core_.items, core_.count, insights_.items, insights_.count,
                         notes_.items, notes_.count, warm_.items, warm_.count, archive_.items,
                         archive_.count);
                // i stays: the next item shifted into this slot.
                continue;
            }
            if (tier == MemoryTier::core) core_.items[i] = item;
            else if (tier == MemoryTier::insights) insights_.items[i] = item;
            else if (tier == MemoryTier::notes) notes_.items[i] = item;
            else if (tier == MemoryTier::warm) warm_.items[i] = item;
            else archive_.items[i] = item;
            ++i;
        }
    }
    enforce_limits();
    return true;
}

bool LongTermMemory::search(const char* query, std::size_t limit,
                            MemoryText& out) const noexcept {
    out.clear();
    FixedText<kMemoryLineCapacity> needle;
    if (!lower_copy(Span{query, query != nullptr ? std::strlen(query) : 0}, needle)) return false;
    if (needle.empty()) return true;
    const MemoryTier tiers[] = {MemoryTier::core, MemoryTier::insights, MemoryTier::notes,
                                MemoryTier::warm, MemoryTier::archive};
    for (MemoryTier tier : tiers) {
        const std::size_t n = count(tier);
        for (std::size_t i = 0; i < n && limit > 0; ++i) {
            const MemoryLine& item = line(tier, i);
            FixedText<kMemoryLineCapacity> lower;
            if (!lower_copy(Span{item.c_str(), item.size()}, lower) ||
                !lower.contains(needle.c_str(), needle.size())) {
                continue;
            }
            if (!out.empty() && !out.append("\n")) return false;
            if (!out.append(tier_name(tier)) || !out.append(": ") ||
                !out.append(item.c_str(), item.size())) {
                return false;
            }
            --limit;
        }
    }
    return true;
}

bool LongTermMemory::history(const char* query, std::size_t limit,
                             MemoryText& out) const noexcept {
    out.clear();
    FixedText<kMemoryLineCapacity> needle;
    const bool has_query =
        lower_copy(Span{query, query != nullptr ? std::strlen(query) : 0}, needle) && !needle.empty();
    struct Item {
        long day;
        MemoryTier tier;
        MemoryLine line;
    };
    std::array<Item, kLongTermCoreCapacity + kLongTermInsightsCapacity + kLongTermNotesCapacity +
                         kLongTermWarmCapacity + kLongTermArchiveCapacity>
        items{};
    std::size_t n = 0;
    const MemoryTier tiers[] = {MemoryTier::core, MemoryTier::insights, MemoryTier::notes,
                                MemoryTier::warm, MemoryTier::archive};
    for (MemoryTier tier : tiers) {
        const std::size_t count_tier = count(tier);
        for (std::size_t i = 0; i < count_tier; ++i) {
            const MemoryLine& item = line(tier, i);
            if (has_query) {
                FixedText<kMemoryLineCapacity> lower;
                if (!lower_copy(Span{item.c_str(), item.size()}, lower) ||
                    !lower.contains(needle.c_str(), needle.size())) {
                    continue;
                }
            }
            const Parts p = parse_parts(item.c_str(), item.size());
            const Span date = meta_date(p);
            if (n < items.size()) {
                items[n].day = date.empty() ? 0 : days_from_date(date);
                items[n].tier = tier;
                items[n].line = item;
                ++n;
            }
        }
    }
    for (std::size_t i = 1; i < n; ++i) {
        const Item key = items[i];
        std::size_t j = i;
        while (j > 0 && items[j - 1].day > key.day) {
            items[j] = items[j - 1];
            --j;
        }
        items[j] = key;
    }
    for (std::size_t i = 0; i < n && i < limit; ++i) {
        if (!out.empty() && !out.append("\n")) return false;
        if (!out.append(tier_name(items[i].tier)) || !out.append(": ") ||
            !out.append(items[i].line.c_str(), items[i].line.size())) {
            return false;
        }
    }
    return true;
}

bool LongTermMemory::declare_category(const char* category) noexcept {
    if (category == nullptr) return false;
    MemoryCategory cat;
    if (!normalize_category(Span{category, std::strlen(category)}, cat)) return false;
    return remember_category(cat.c_str());
}

bool LongTermMemory::classify(const MemoryLine& match, const char* category) noexcept {
    if (match.empty() || category == nullptr) return false;
    MemoryCategory cat;
    if (!normalize_category(Span{category, std::strlen(category)}, cat)) return false;
    const Span needle{match.c_str(), match.size()};
    const MemoryTier tiers[] = {MemoryTier::notes, MemoryTier::warm, MemoryTier::core,
                                MemoryTier::insights};
    for (MemoryTier tier : tiers) {
        const std::size_t n = count(tier);
        for (std::size_t i = 0; i < n; ++i) {
            const MemoryLine& item = line(tier, i);
            if (is_superseded_span(Span{item.c_str(), item.size()})) continue;
            const Parts p = parse_parts(item.c_str(), item.size());
            if (!span_sub(p.fact, needle) && !span_eq(p.fact, needle)) continue;
            MemoryLine rewritten;
            if (!replace_category_in_line(item, Span{cat.c_str(), cat.size()}, rewritten)) {
                return false;
            }
            if (tier == MemoryTier::notes) notes_.items[i] = rewritten;
            else if (tier == MemoryTier::warm) warm_.items[i] = rewritten;
            else if (tier == MemoryTier::core) core_.items[i] = rewritten;
            else insights_.items[i] = rewritten;
            (void)remember_category(cat.c_str());
            return true;
        }
    }
    return false;
}

std::size_t LongTermMemory::rename_category(const char* from, const char* to) noexcept {
    if (from == nullptr || to == nullptr) return 0;
    MemoryCategory old_cat, new_cat;
    if (!normalize_category(Span{from, std::strlen(from)}, old_cat) ||
        !normalize_category(Span{to, std::strlen(to)}, new_cat) ||
        old_cat.equals(new_cat.c_str())) {
        return 0;
    }
    std::size_t moved = 0;
    const auto rewrite_one = [&](MemoryLine& item) {
        if (is_superseded_span(Span{item.c_str(), item.size()})) return;
        MemoryLine cat_line;
        if (!category_of(item.c_str(), item.size(), cat_line)) return;
        MemoryLine replacement;
        const char* c = cat_line.c_str();
        const char* old_s = old_cat.c_str();
        const std::size_t old_len = old_cat.size();
        if (cat_line.equals(old_s)) {
            replacement.assign(new_cat.c_str());
        } else if (std::strncmp(c, old_s, old_len) == 0 && c[old_len] == '/') {
            replacement.assign(new_cat.c_str());
            replacement.append(c + old_len);
        } else {
            return;
        }
        MemoryLine rewritten;
        if (!replace_category_in_line(item, Span{replacement.c_str(), replacement.size()},
                                      rewritten)) {
            return;
        }
        item = rewritten;
        ++moved;
    };
    for (std::size_t i = 0; i < notes_.count; ++i) rewrite_one(notes_.items[i]);
    for (std::size_t i = 0; i < warm_.count; ++i) rewrite_one(warm_.items[i]);
    for (std::size_t i = 0; i < core_.count; ++i) rewrite_one(core_.items[i]);
    for (std::size_t i = 0; i < insights_.count; ++i) rewrite_one(insights_.items[i]);
    // Rewrite the taxonomy: drop old nodes, add new names (and ancestors).
    std::array<MemoryCategory, kLongTermCategoryCapacity> old_nodes{};
    std::size_t old_count = category_count_;
    for (std::size_t i = 0; i < old_count; ++i) old_nodes[i] = categories_[i];
    category_count_ = 0;
    const auto rewrite_node = [&](const MemoryCategory& node, MemoryCategory& out) -> bool {
        const char* c = node.c_str();
        const char* old_s = old_cat.c_str();
        const std::size_t old_len = old_cat.size();
        if (node.equals(old_s)) {
            return out.assign(new_cat.c_str());
        }
        if (std::strncmp(c, old_s, old_len) == 0 && c[old_len] == '/') {
            if (!out.assign(new_cat.c_str())) return false;
            return out.append(c + old_len);
        }
        out = node;
        return true;
    };
    for (std::size_t i = 0; i < old_count; ++i) {
        MemoryCategory rewritten;
        if (!rewrite_node(old_nodes[i], rewritten)) continue;
        const bool is_changed = !rewritten.equals(old_nodes[i].c_str());
        (void)remember_category(rewritten.c_str());
        if (!is_changed) {
            // remember_category registered ancestors of the kept node; also
            // keep the node itself when it has no ancestor path difference.
        }
    }
    (void)remember_category(new_cat.c_str());
    return moved;
}

bool LongTermMemory::category_tree(MemoryText& out) const noexcept {
    out.clear();
    struct Node {
        MemoryCategory name;
        std::size_t count = 0;
    };
    std::array<Node, kLongTermCategoryCapacity> nodes{};
    std::size_t node_count = 0;
    const auto find_node = [&](const char* name) -> std::size_t {
        for (std::size_t i = 0; i < node_count; ++i) {
            if (nodes[i].name.equals(name)) return i;
        }
        return kNpos;
    };
    const auto add_node = [&](const char* name) -> std::size_t {
        const std::size_t existing = find_node(name);
        if (existing != kNpos) return existing;
        if (node_count >= kLongTermCategoryCapacity) return kNpos;
        nodes[node_count].name.assign(name);
        nodes[node_count].count = 0;
        return node_count++;
    };
    for (std::size_t i = 0; i < category_count_; ++i) (void)add_node(categories_[i].c_str());
    const auto count_line = [&](const MemoryLine& item) {
        if (is_superseded_span(Span{item.c_str(), item.size()})) return;
        MemoryLine cat;
        if (!category_of(item.c_str(), item.size(), cat) || cat.empty()) return;
        const char* c = cat.c_str();
        const std::size_t size = std::strlen(c);
        MemoryLine prefix;
        std::size_t pos = 0;
        while (pos <= size) {
            std::size_t slash = pos;
            while (slash < size && c[slash] != '/') ++slash;
            if (slash > pos) {
                if (!prefix.empty() && !prefix.append("/")) return;
                if (!prefix.append(c + pos, slash - pos)) return;
                const std::size_t index = add_node(prefix.c_str());
                if (index != kNpos) ++nodes[index].count;
            }
            if (slash >= size) break;
            pos = slash + 1;
        }
    };
    const MemoryTier tiers[] = {MemoryTier::core, MemoryTier::insights, MemoryTier::notes,
                                MemoryTier::warm};
    for (MemoryTier tier : tiers) {
        const std::size_t n = count(tier);
        for (std::size_t i = 0; i < n; ++i) count_line(line(tier, i));
    }
    for (std::size_t i = 1; i < node_count; ++i) {
        const Node key = nodes[i];
        std::size_t j = i;
        while (j > 0 && std::strcmp(nodes[j - 1].name.c_str(), key.name.c_str()) > 0) {
            nodes[j] = nodes[j - 1];
            --j;
        }
        nodes[j] = key;
    }
    MemoryLine row;
    for (std::size_t i = 0; i < node_count; ++i) {
        row.clear();
        const char* name = nodes[i].name.c_str();
        int depth = 0;
        for (const char* p = name; *p != '\0'; ++p) if (*p == '/') ++depth;
        for (int d = 0; d < depth * 2; ++d) (void)row.append(" ");
        if (!row.append(name)) return false;
        char count_text[32];
        std::snprintf(count_text, sizeof(count_text), "  [%zu]", nodes[i].count);
        if (!row.append(count_text)) return false;
        if (!out.empty() && !out.append("\n")) return false;
        if (!out.append(row.c_str(), row.size())) return false;
    }
    return true;
}

std::size_t LongTermMemory::consolidate_duplicates() noexcept {
    struct Group {
        FixedText<kMemoryLineCapacity> key;
        MemoryLine best;
        long best_day = 0;
    };
    std::array<Group, kLongTermNotesCapacity + kLongTermWarmCapacity> groups{};
    std::size_t group_count = 0;
    const auto day_of = [](const MemoryLine& item) {
        const Parts p = parse_parts(item.c_str(), item.size());
        const Span ref = recency_date(p);
        return ref.empty() ? 0 : days_from_date(ref);
    };
    const MemoryTier tiers[] = {MemoryTier::notes, MemoryTier::warm};
    for (MemoryTier tier : tiers) {
        const std::size_t n = count(tier);
        for (std::size_t i = 0; i < n; ++i) {
            const MemoryLine& item = line(tier, i);
            if (is_superseded_span(Span{item.c_str(), item.size()})) continue;
            const Parts p = parse_parts(item.c_str(), item.size());
            FixedText<kMemoryLineCapacity> key;
            if (!normalized_fact(p.fact, key) || key.empty()) continue;
            const long day = day_of(item);
            std::size_t found = kNpos;
            for (std::size_t g = 0; g < group_count; ++g) {
                if (groups[g].key.equals(key.c_str())) {
                    found = g;
                    break;
                }
            }
            if (found == kNpos) {
                if (group_count >= groups.size()) continue;
                groups[group_count].key = key;
                groups[group_count].best = item;
                groups[group_count].best_day = day;
                ++group_count;
            } else if (day > groups[found].best_day ||
                       (day == groups[found].best_day &&
                        groups[found].best.size() < item.size())) {
                groups[found].best = item;
                groups[found].best_day = day;
            }
        }
    }
    std::size_t retired = 0;
    const auto prune = [&](MemoryTier tier) {
        std::size_t i = 0;
        while (i < count(tier)) {
            const MemoryLine item = line(tier, i);
            if (is_superseded_span(Span{item.c_str(), item.size()})) {
                ++i;
                continue;
            }
            const Parts p = parse_parts(item.c_str(), item.size());
            FixedText<kMemoryLineCapacity> key;
            bool is_best = true;
            if (normalized_fact(p.fact, key)) {
                for (std::size_t g = 0; g < group_count; ++g) {
                    if (groups[g].key.equals(key.c_str()) &&
                        !groups[g].best.equals(item.c_str())) {
                        is_best = false;
                        break;
                    }
                }
            }
            if (is_best) {
                ++i;
                continue;
            }
            MemoryLine archived = item;
            if (archive_.count >= kLongTermArchiveCapacity) return;
            if (!append_superseded_tag(archived, "consolidated")) return;
            archive_.items[archive_.count++] = archived;
            erase_at(tier, i, core_.items, core_.count, insights_.items, insights_.count,
                     notes_.items, notes_.count, warm_.items, warm_.count, archive_.items,
                     archive_.count);
            ++retired;
        }
    };
    prune(MemoryTier::notes);
    prune(MemoryTier::warm);
    if (retired > 0) enforce_limits();
    return retired;
}

bool LongTermMemory::list_category(const char* prefix, MemoryText& out) const noexcept {
    out.clear();
    MemoryCategory needle;
    if (prefix != nullptr && *prefix != '\0' &&
        !normalize_category(Span{prefix, std::strlen(prefix)}, needle)) {
        return false;
    }
    const MemoryTier tiers[] = {MemoryTier::core, MemoryTier::notes, MemoryTier::warm};
    for (MemoryTier tier : tiers) {
        const std::size_t n = count(tier);
        for (std::size_t i = 0; i < n; ++i) {
            const MemoryLine& item = line(tier, i);
            if (is_superseded_span(Span{item.c_str(), item.size()})) continue;
            MemoryLine cat;
            category_of(item.c_str(), item.size(), cat);
            if (!needle.empty()) {
                const char* want = needle.c_str();
                const std::size_t want_len = needle.size();
                const bool equal = cat.equals(want);
                const bool under = std::strncmp(cat.c_str(), want, want_len) == 0 &&
                                   cat.c_str()[want_len] == '/';
                if (!equal && !under) continue;
            }
            MemoryLine fact;
            fact_of(item.c_str(), item.size(), fact);
            MemoryLine row;
            row.assign(tier_name(tier));
            row.append(" [");
            row.append(cat.empty() ? "(uncategorized)" : cat.c_str());
            row.append("]: ");
            row.append(fact.c_str(), fact.size());
            if (!out.empty() && !out.append("\n")) return false;
            if (!out.append(row.c_str(), row.size())) return false;
        }
    }
    return true;
}

bool LongTermMemory::recall_text(std::size_t capacity, bool& truncated,
                                 MemoryText& out) const noexcept {
    out.clear();
    truncated = false;
    const std::size_t limit = capacity < out.capacity() ? capacity : out.capacity();
    const auto append_line = [&](const MemoryLine& item) -> bool {
        if (is_superseded_span(Span{item.c_str(), item.size()})) return true;
        if (out.size() + item.size() + 2 > limit) {
            truncated = true;
            return false;
        }
        return out.append("- ") && out.append(item.c_str(), item.size()) && out.append("\n");
    };
    for (std::size_t i = 0; i < core_.count; ++i) {
        if (!append_line(core_.items[i])) break;
    }
    if (!truncated) {
        for (std::size_t i = 0; i < insights_.count; ++i) {
            if (!append_line(insights_.items[i])) break;
        }
    }
    if (!truncated) {
        // Group notes by category name (sorted); within a group emit newest
        // first (reverse insertion order).
        struct CatGroup {
            MemoryLine cat;
        };
        std::array<CatGroup, kLongTermNotesCapacity> groups{};
        std::size_t group_count = 0;
        for (std::size_t i = 0; i < notes_.count; ++i) {
            MemoryLine cat;
            category_of(notes_.items[i].c_str(), notes_.items[i].size(), cat);
            if (cat.empty()) cat.assign("~");
            bool seen = false;
            for (std::size_t g = 0; g < group_count; ++g) {
                if (groups[g].cat.equals(cat.c_str())) {
                    seen = true;
                    break;
                }
            }
            if (!seen && group_count < groups.size()) groups[group_count++].cat = cat;
        }
        for (std::size_t i = 1; i < group_count; ++i) {
            const CatGroup key = groups[i];
            std::size_t j = i;
            while (j > 0 && std::strcmp(groups[j - 1].cat.c_str(), key.cat.c_str()) > 0) {
                groups[j] = groups[j - 1];
                --j;
            }
            groups[j] = key;
        }
        for (std::size_t g = 0; g < group_count && !truncated; ++g) {
            for (std::size_t k = notes_.count; k > 0; --k) {
                const MemoryLine& item = notes_.items[k - 1];
                MemoryLine cat;
                category_of(item.c_str(), item.size(), cat);
                if (cat.empty()) cat.assign("~");
                if (!groups[g].cat.equals(cat.c_str())) continue;
                if (!append_line(item)) break;
            }
        }
    }
    return true;
}

bool LongTermMemory::read_tier(MemoryTier tier, MemoryText& out) const noexcept {
    out.clear();
    const std::size_t n = count(tier);
    for (std::size_t i = 0; i < n; ++i) {
        const MemoryLine& item = line(tier, i);
        if (out.size() + item.size() + 2 > out.capacity()) return false;
        if (!out.append("- ") || !out.append(item.c_str(), item.size()) || !out.append("\n")) {
            return false;
        }
    }
    return true;
}

bool LongTermMemory::read_view(MemoryText& out) const noexcept {
    out.clear();
    const auto section = [&](const char* title, const MemoryLine* items, std::size_t n) {
        if (!out.append(title) || !out.append("\n")) return false;
        for (std::size_t i = 0; i < n; ++i) {
            const std::size_t row_size = items[i].size() + 2;
            if (out.size() + row_size + 1 > out.capacity()) return false;
            if (!out.append("- ") || !out.append(items[i].c_str(), items[i].size()) ||
                !out.append("\n")) {
                return false;
            }
        }
        return out.append("\n");
    };
    if (!section(kCoreTitle, core_.items.data(), core_.count)) return false;
    if (!section(kInsightsTitle, insights_.items.data(), insights_.count)) return false;
    if (!section(kNotesTitle, notes_.items.data(), notes_.count)) return false;
    if (warm_.count > 0) {
        MemoryLine head;
        head.assign(kWarmTitle);
        char suffix[48];
        std::snprintf(suffix, sizeof(suffix), " (%zu semi-active)", warm_.count);
        if (!head.append(suffix) || !out.append(head.c_str(), head.size()) || !out.append("\n")) {
            return false;
        }
        for (std::size_t i = 0; i < warm_.count && i < 8; ++i) {
            if (out.size() + warm_.items[i].size() + 3 > out.capacity()) return false;
            if (!out.append("- ") || !out.append(warm_.items[i].c_str(), warm_.items[i].size()) ||
                !out.append("\n")) {
                return false;
            }
        }
    }
    if (archive_.count > 0) {
        MemoryLine line;
        line.assign(kArchiveTitle);
        char suffix[64];
        std::snprintf(suffix, sizeof(suffix), " (search only): %zu lines", archive_.count);
        if (!line.append(suffix) || !out.append(line.c_str(), line.size()) || !out.append("\n")) {
            return false;
        }
    }
    if (category_count_ > 0) {
        if (!out.append(kCategoriesTitle) || !out.append(": ")) return false;
        for (std::size_t i = 0; i < category_count_; ++i) {
            if (i != 0 && !out.append(", ")) return false;
            if (!out.append(categories_[i].c_str())) return false;
        }
        if (!out.append("\n")) return false;
    }
    return true;
}

bool LongTermMemory::summary(MemoryText& out) const noexcept {
    out.clear();
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%zu core, %zu insights, %zu notes, %zu warm, %zu archive",
                  core_.count, insights_.count, notes_.count, warm_.count, archive_.count);
    if (!out.assign(buf)) return false;
    if (category_count_ > 0) {
        std::snprintf(buf, sizeof(buf), ", %zu categories", category_count_);
        if (!out.append(buf)) return false;
    }
    return true;
}

// --- LongTermMemoryStore ----------------------------------------------------

bool LongTermMemoryStore::recall_user_facts(MemoryText& user_facts, bool& truncated) noexcept {
    const bool ok = inner_->recall_user_facts(user_facts, truncated);
    if (memory_ == nullptr) return ok;
    if (!memory_->load()) {
        truncated = true;
        return ok;
    }
    if (!user_facts.empty() && user_facts.data()[user_facts.size() - 1] != '\n') {
        if (!user_facts.append("\n")) {
            truncated = true;
            return ok;
        }
    }
    const std::size_t room = user_facts.capacity() - user_facts.size();
    MemoryText view;
    bool view_truncated = false;
    if (!memory_->recall_text(room, view_truncated, view)) {
        truncated = true;
        return ok;
    }
    std::size_t pos = 0;
    while (pos < view.size()) {
        std::size_t end = pos;
        while (end < view.size() && view.c_str()[end] != '\n') ++end;
        const char* line = view.c_str() + pos;
        const std::size_t line_size = end - pos;
        pos = end + 1;
        if (line_size < 2 || line[0] != '-' || line[1] != ' ') continue;
        MemoryLine fact;
        LongTermMemory::fact_of(line + 2, line_size - 2, fact);
        if (!fact.empty() &&
            user_facts.contains(fact.c_str(), fact.size())) {
            continue;
        }
        if (!user_facts.append(line, line_size) || !user_facts.append("\n")) {
            truncated = true;
            return ok;
        }
    }
    if (view_truncated) truncated = true;
    return ok;
}

// --- LongTermMemoryCurator --------------------------------------------------

LongTermMemoryCurator::LongTermMemoryCurator(LongTermMemory& memory, const char* today) noexcept
    : memory_(memory) {
    if (today != nullptr && *today != '\0') {
        today_.assign(today);
    } else {
        const std::time_t now = std::time(nullptr);
        std::tm local{};
        localtime_r(&now, &local);
        char text[16];
        std::strftime(text, sizeof(text), "%Y-%m-%d", &local);
        today_.assign(text);
    }
}

void LongTermMemoryCurator::consolidate_now() noexcept {
    if (!memory_.load()) {
        last_report_.assign("load failed");
        return;
    }
    bool truncated = false;
    MemoryText view;
    (void)memory_.recall_text(MemoryText{}.capacity(), truncated, view);
    const std::size_t folded = memory_.fold(today_.c_str(), kLongTermFoldIdleDays);
    const std::size_t merged = memory_.consolidate_duplicates();
    if (folded > 0 || merged > 0) (void)memory_.save();
    MemoryConsolidationResult result;
    result.user_facts.assign(view.c_str(), view.size());
    result.changed = false;
    pending_result_ = result;
    char report[128];
    std::snprintf(report, sizeof(report), "folded %zu, merged %zu, profile %zuB%s", folded,
                  merged, view.size(), truncated ? " (truncated)" : "");
    last_report_.assign(report);
}

bool LongTermMemoryCurator::submit(const MemoryConsolidationRequest&, RequestId& id) noexcept {
    consolidate_now();
    next_id_ = next_id_ == UINT32_MAX ? 1 : next_id_ + 1;
    active_id_ = next_id_;
    pending_ = true;
    id = active_id_;
    return true;
}

PollStatus LongTermMemoryCurator::poll(RequestId id, MemoryConsolidationResult& result) noexcept {
    if (!pending_ || id != active_id_) return PollStatus::failed;
    pending_ = false;
    result = pending_result_;
    return PollStatus::ready;
}

void LongTermMemoryCurator::cancel(RequestId id) noexcept {
    if (id == active_id_) pending_ = false;
}

}  // namespace agent
