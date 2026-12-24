#pragma once

// Platform adapter for the core long-term memory: ILongTermMemoryIo over a
// plain markdown file (memory.md) beside the workspace. The adapter only
// stores and returns raw lines; all parsing, tiers, categories and
// consolidation rules live in the core (agent/long_term_memory.hpp).
//
// A missing file reads as empty; a write goes to a temporary file and is
// renamed over the original on commit (atomic replace). Lines longer than
// MemoryLine are truncated at a UTF-8 boundary on read.

#include "agent/platform.hpp"

#include <string>
#include <vector>

namespace agent::host {

class MarkdownMemoryIo final : public ILongTermMemoryIo {
public:
    explicit MarkdownMemoryIo(std::string path) noexcept : path_(std::move(path)) {}

    const std::string& path() const noexcept { return path_; }

    bool rewind() noexcept override;
    bool next(MemoryLine& line, bool& eof) noexcept override;
    bool begin_write() noexcept override;
    bool write(const MemoryLine& line) noexcept override;
    bool commit() noexcept override;

private:
    std::string path_;
    std::vector<std::string> read_lines_;
    std::size_t read_index_ = 0;
    std::vector<std::string> write_lines_;
    bool writing_ = false;
};

}  // namespace agent::host
