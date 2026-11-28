#include "agent/tool_selector.hpp"

namespace agent {
namespace {

struct Term {
    const char* data = nullptr;
    std::size_t size = 0;
    bool ascii = false;
};

bool is_word_byte(unsigned char c) noexcept {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

char lower(char c) noexcept {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

// Next term at or after pos; false at the end.
bool next_term(const char* text, std::size_t size, std::size_t& pos, Term& term) noexcept {
    while (pos < size) {
        const unsigned char c = static_cast<unsigned char>(text[pos]);
        if (is_word_byte(c)) {
            const std::size_t start = pos;
            while (pos < size && is_word_byte(static_cast<unsigned char>(text[pos]))) {
                ++pos;
            }
            term = Term{text + start, pos - start, true};
            return true;
        }
        if (c >= 0x80) {
            const std::size_t start = pos++;
            while (pos < size && (static_cast<unsigned char>(text[pos]) & 0xC0) == 0x80) {
                ++pos;
            }
            term = Term{text + start, pos - start, false};
            return true;
        }
        ++pos;  // ASCII punctuation, space or underscore separates terms
    }
    return false;
}

bool same_term(const Term& a, const Term& b) noexcept {
    if (a.ascii != b.ascii || a.size != b.size) {
        return false;
    }
    for (std::size_t i = 0; i < a.size; ++i) {
        if ((a.ascii ? lower(a.data[i]) != lower(b.data[i]) : a.data[i] != b.data[i])) {
            return false;
        }
    }
    return true;
}

template <std::size_t N>
bool contains_term(const FixedText<N>& text, const Term& term) noexcept {
    std::size_t pos = 0;
    Term candidate;
    while (next_term(text.c_str(), text.size(), pos, candidate)) {
        if (same_term(candidate, term)) {
            return true;
        }
    }
    return false;
}

}  // namespace

KeywordToolSelector::KeywordToolSelector(std::size_t max_tools) noexcept
    : max_tools_(max_tools < kToolCatalogCapacity ? max_tools : kToolCatalogCapacity) {}

bool KeywordToolSelector::pin(const char* name) noexcept {
    if (pinned_count_ == pinned_.size()) {
        return false;
    }
    return pinned_[pinned_count_++].assign(name);
}

std::size_t KeywordToolSelector::score(const Text& text, const ToolDescriptor& tool) noexcept {
    std::size_t total = 0;
    std::size_t pos = 0;
    Term term;
    while (next_term(text.c_str(), text.size(), pos, term)) {
        // Count each distinct term once.
        bool seen = false;
        std::size_t earlier_pos = 0;
        Term earlier;
        while (next_term(text.c_str(), text.size(), earlier_pos, earlier) &&
               earlier.data < term.data) {
            if (same_term(earlier, term)) {
                seen = true;
                break;
            }
        }
        if (!seen && (contains_term(tool.name, term) || contains_term(tool.description, term) ||
                      contains_term(tool.arg_hint, term))) {
            ++total;
        }
    }
    return total;
}

bool KeywordToolSelector::select(const AgentEvent& event,
                                 const ToolCatalog& available,
                                 ToolCatalog& offered) noexcept {
    offered = ToolCatalog{};
    const std::size_t count =
        available.count < available.items.size() ? available.count : available.items.size();
    std::array<bool, kToolCatalogCapacity> taken{};
    auto take = [&](std::size_t i) {
        taken[i] = true;
        offered.items[offered.count++] = available.items[i];
    };
    for (std::size_t p = 0; p < pinned_count_; ++p) {
        for (std::size_t i = 0; i < count; ++i) {
            if (!taken[i] && available.items[i].name.equals(pinned_[p].c_str())) {
                take(i);
            }
        }
    }
    std::array<std::size_t, kToolCatalogCapacity> scores{};
    for (std::size_t i = 0; i < count; ++i) {
        scores[i] = score(event.text, available.items[i]);
    }
    while (offered.count < max_tools_) {
        std::size_t best = count;
        for (std::size_t i = 0; i < count; ++i) {
            if (!taken[i] && (best == count || scores[i] > scores[best])) {
                best = i;
            }
        }
        if (best == count) {
            break;
        }
        take(best);
    }
    return true;
}

}  // namespace agent
