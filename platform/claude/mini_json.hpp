#pragma once

// Minimal JSON reader/writer for the Claude adapter. It parses a complete
// document into a small tree; enough for Messages API responses. Not a
// general-purpose library: no streaming, numbers are kept as doubles.

#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace agent::claude::json {

struct Value {
    enum class Kind { null, boolean, number, string, array, object };
    Kind kind = Kind::null;
    bool boolean = false;
    double number = 0.0;
    std::string string;
    std::vector<Value> array;
    std::map<std::string, Value> object;

    // Returns nullptr when this is not an object or the key is absent.
    const Value* get(const char* key) const;
    // Returns the string value, or an empty string for non-strings.
    const std::string& str() const;
};

// Parses a whole document; trailing non-whitespace is an error.
bool parse(const std::string& text, Value& out, std::string& error);

// Appends text as a quoted, escaped JSON string.
void append_string(std::string& out, const char* data, std::size_t size);
inline void append_string(std::string& out, const std::string& text) {
    append_string(out, text.data(), text.size());
}

// Serializes a value. Object keys come out sorted and numbers as integers
// when exact; the result is semantically equal to the parsed input, which is
// what replaying a response's content blocks needs.
void write(std::string& out, const Value& value);

}  // namespace agent::claude::json
