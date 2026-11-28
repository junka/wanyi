#pragma once

#include "agent/platform.hpp"

#include <array>
#include <cstddef>

namespace agent {

// Dependency-free IToolSelector: offers the max_tools tools whose name,
// description and argument hint share the most terms with the event text.
// A term is an ASCII word (letters/digits, case-insensitive) or a single
// non-ASCII character, so Chinese matches character by character. Pinned
// tools are always offered first; ties keep catalog order, and remaining
// slots are filled in catalog order so the model is never left without tools.
//
// A lexical baseline for small on-device models (Tool RAG in TinyAgent uses a
// learned retriever); swap in an embedding selector behind the same interface.
class KeywordToolSelector final : public IToolSelector {
public:
    static constexpr std::size_t kMaxPinned = 4;

    explicit KeywordToolSelector(std::size_t max_tools) noexcept;

    // Always offer this tool when it is available; false when full.
    bool pin(const char* name) noexcept;

    bool select(const AgentEvent& event,
                const ToolCatalog& available,
                ToolCatalog& offered) noexcept override;

    // Shared-term score of one tool for a text (exposed for tests).
    static std::size_t score(const Text& text, const ToolDescriptor& tool) noexcept;

private:
    std::size_t max_tools_;
    std::array<ToolName, kMaxPinned> pinned_{};
    std::size_t pinned_count_ = 0;
};

}  // namespace agent
