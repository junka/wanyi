#include "markdown_memory_io.hpp"

#include <filesystem>
#include <fstream>

namespace agent::host {
namespace {

void assign_truncated(MemoryLine& out, const std::string& text) noexcept {
    std::size_t cut = text.size();
    if (cut > out.capacity()) {
        cut = out.capacity();
        while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut;
    }
    out.assign(text.c_str(), cut);
}

}  // namespace

bool MarkdownMemoryIo::rewind() noexcept {
    read_lines_.clear();
    read_index_ = 0;
    std::ifstream in(path_);
    if (!in) return true;  // missing file is an empty memory
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        read_lines_.push_back(std::move(line));
    }
    return !in.bad();
}

bool MarkdownMemoryIo::next(MemoryLine& line, bool& eof) noexcept {
    eof = false;
    line.clear();
    if (read_index_ >= read_lines_.size()) {
        eof = true;
        return true;
    }
    assign_truncated(line, read_lines_[read_index_++]);
    return true;
}

bool MarkdownMemoryIo::begin_write() noexcept {
    write_lines_.clear();
    writing_ = true;
    return true;
}

bool MarkdownMemoryIo::write(const MemoryLine& line) noexcept {
    if (!writing_) return false;
    write_lines_.emplace_back(line.c_str(), line.size());
    return true;
}

bool MarkdownMemoryIo::commit() noexcept {
    if (!writing_) return false;
    writing_ = false;
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path target(path_);
    const fs::path parent = target.parent_path();
    if (!parent.empty()) fs::create_directories(parent, ec);
    const std::string temp = path_ + ".tmp";
    {
        std::ofstream out(temp, std::ios::trunc);
        if (!out) return false;
        for (const std::string& line : write_lines_) out << line << "\n";
        out.flush();
        if (!out.good()) return false;
    }
    fs::rename(temp, target, ec);
    if (ec) {
        fs::remove(temp, ec);
        return false;
    }
    write_lines_.clear();
    return true;
}

}  // namespace agent::host
