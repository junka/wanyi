#pragma once

#include <array>
#include <cstddef>

namespace agent {

template <std::size_t Capacity>
class FixedText {
    static_assert(Capacity > 0, "FixedText needs room for a null terminator");

public:
    bool assign(const char* text, std::size_t length) noexcept {
        if ((text == nullptr && length != 0) || length >= Capacity) {
            return false;
        }
        for (std::size_t i = 0; i < length; ++i) {
            data_[i] = text[i];
        }
        size_ = length;
        data_[size_] = '\0';
        return true;
    }

    bool assign(const char* text) noexcept {
        if (text == nullptr) {
            return false;
        }
        std::size_t length = 0;
        while (text[length] != '\0') {
            if (length + 1 >= Capacity) {
                return false;
            }
            ++length;
        }
        return assign(text, length);
    }

    bool append(const char* text, std::size_t length) noexcept {
        if ((text == nullptr && length != 0) || size_ + length >= Capacity) {
            return false;
        }
        for (std::size_t i = 0; i < length; ++i) {
            data_[size_ + i] = text[i];
        }
        size_ += length;
        data_[size_] = '\0';
        return true;
    }

    bool append(const char* text) noexcept {
        if (text == nullptr) {
            return false;
        }
        // Bounded scan: stop as soon as the text cannot fit any more instead
        // of measuring an arbitrarily long C string first.
        const std::size_t room = capacity() - size_;
        std::size_t length = 0;
        while (text[length] != '\0') {
            if (length == room) {
                return false;
            }
            ++length;
        }
        return append(text, length);
    }

    void clear() noexcept {
        size_ = 0;
        data_[0] = '\0';
    }

    bool equals(const char* text) const noexcept {
        if (text == nullptr) {
            return false;
        }
        std::size_t i = 0;
        while (i < size_ && text[i] != '\0') {
            if (data_[i] != text[i]) {
                return false;
            }
            ++i;
        }
        return i == size_ && text[i] == '\0';
    }

    bool starts_with(const char* prefix) const noexcept {
        if (prefix == nullptr) {
            return false;
        }
        std::size_t i = 0;
        while (prefix[i] != '\0') {
            if (i >= size_ || data_[i] != prefix[i]) {
                return false;
            }
            ++i;
        }
        return true;
    }

    // Assign as much of text as fits, cut on a UTF-8 character boundary so a
    // multi-byte character is never split. For bounded titles and labels.
    void assign_prefix(const char* text, std::size_t length) noexcept {
        std::size_t cut = length;
        if (cut > capacity()) {
            cut = capacity();
            while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) {
                --cut;
            }
        }
        assign(text, cut);
    }

    // Exact, case-sensitive substring test; an empty needle never matches.
    bool contains(const char* needle, std::size_t length) const noexcept {
        if (needle == nullptr || length == 0 || length > size_) {
            return false;
        }
        for (std::size_t start = 0; start + length <= size_; ++start) {
            std::size_t i = 0;
            while (i < length && data_[start + i] == needle[i]) {
                ++i;
            }
            if (i == length) {
                return true;
            }
        }
        return false;
    }

    const char* c_str() const noexcept { return data_.data(); }
    char* data() noexcept { return data_.data(); }
    const char* data() const noexcept { return data_.data(); }
    std::size_t size() const noexcept { return size_; }
    constexpr std::size_t capacity() const noexcept { return Capacity - 1; }
    bool empty() const noexcept { return size_ == 0; }

private:
    std::array<char, Capacity> data_{};
    std::size_t size_ = 0;
};

}  // namespace agent
