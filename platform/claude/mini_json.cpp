#include "mini_json.hpp"

#include <cstdio>
#include <cstdlib>

namespace agent::claude::json {
namespace {

constexpr int kMaxDepth = 64;

struct Parser {
    const std::string& text;
    std::size_t pos = 0;
    std::string error;

    void skip_ws() {
        while (pos < text.size() &&
               (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\n' ||
                text[pos] == '\r')) {
            ++pos;
        }
    }

    bool fail(const char* message) {
        if (error.empty()) {
            error = message;
            error += " at offset ";
            error += std::to_string(pos);
        }
        return false;
    }

    bool literal(const char* word) {
        std::size_t i = 0;
        while (word[i] != '\0') {
            if (pos + i >= text.size() || text[pos + i] != word[i]) {
                return fail("invalid literal");
            }
            ++i;
        }
        pos += i;
        return true;
    }

    static void append_utf8(std::string& out, unsigned long cp) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    bool hex4(unsigned long& value) {
        if (pos + 4 > text.size()) {
            return fail("truncated \\u escape");
        }
        value = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = text[pos++];
            value <<= 4;
            if (c >= '0' && c <= '9') {
                value |= static_cast<unsigned long>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                value |= static_cast<unsigned long>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                value |= static_cast<unsigned long>(c - 'A' + 10);
            } else {
                return fail("invalid \\u escape");
            }
        }
        return true;
    }

    bool parse_string(std::string& out) {
        if (pos >= text.size() || text[pos] != '"') {
            return fail("expected string");
        }
        ++pos;
        while (pos < text.size()) {
            const char c = text[pos++];
            if (c == '"') {
                return true;
            }
            if (static_cast<unsigned char>(c) < 0x20) {
                return fail("control character in string");
            }
            if (c != '\\') {
                out += c;
                continue;
            }
            if (pos >= text.size()) {
                break;
            }
            const char e = text[pos++];
            switch (e) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    unsigned long cp = 0;
                    if (!hex4(cp)) {
                        return false;
                    }
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        unsigned long low = 0;
                        if (pos + 2 > text.size() || text[pos] != '\\' ||
                            text[pos + 1] != 'u') {
                            return fail("unpaired surrogate");
                        }
                        pos += 2;
                        if (!hex4(low) || low < 0xDC00 || low > 0xDFFF) {
                            return fail("invalid low surrogate");
                        }
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        return fail("unpaired surrogate");
                    }
                    append_utf8(out, cp);
                    break;
                }
                default:
                    return fail("invalid escape");
            }
        }
        return fail("unterminated string");
    }

    bool parse_number(Value& out) {
        const char* start = text.c_str() + pos;
        char* end = nullptr;
        out.number = std::strtod(start, &end);
        if (end == start) {
            return fail("invalid number");
        }
        pos += static_cast<std::size_t>(end - start);
        out.kind = Value::Kind::number;
        return true;
    }

    bool parse_value(Value& out, int depth) {
        if (depth > kMaxDepth) {
            return fail("nesting too deep");
        }
        skip_ws();
        if (pos >= text.size()) {
            return fail("unexpected end");
        }
        const char c = text[pos];
        if (c == '{') {
            ++pos;
            out.kind = Value::Kind::object;
            skip_ws();
            if (pos < text.size() && text[pos] == '}') {
                ++pos;
                return true;
            }
            for (;;) {
                skip_ws();
                std::string key;
                if (!parse_string(key)) {
                    return false;
                }
                skip_ws();
                if (pos >= text.size() || text[pos] != ':') {
                    return fail("expected ':'");
                }
                ++pos;
                Value member;
                if (!parse_value(member, depth + 1)) {
                    return false;
                }
                out.object[key] = std::move(member);
                skip_ws();
                if (pos < text.size() && text[pos] == ',') {
                    ++pos;
                    continue;
                }
                if (pos < text.size() && text[pos] == '}') {
                    ++pos;
                    return true;
                }
                return fail("expected ',' or '}'");
            }
        }
        if (c == '[') {
            ++pos;
            out.kind = Value::Kind::array;
            skip_ws();
            if (pos < text.size() && text[pos] == ']') {
                ++pos;
                return true;
            }
            for (;;) {
                Value item;
                if (!parse_value(item, depth + 1)) {
                    return false;
                }
                out.array.push_back(std::move(item));
                skip_ws();
                if (pos < text.size() && text[pos] == ',') {
                    ++pos;
                    continue;
                }
                if (pos < text.size() && text[pos] == ']') {
                    ++pos;
                    return true;
                }
                return fail("expected ',' or ']'");
            }
        }
        if (c == '"') {
            out.kind = Value::Kind::string;
            return parse_string(out.string);
        }
        if (c == 't') {
            out.kind = Value::Kind::boolean;
            out.boolean = true;
            return literal("true");
        }
        if (c == 'f') {
            out.kind = Value::Kind::boolean;
            return literal("false");
        }
        if (c == 'n') {
            out.kind = Value::Kind::null;
            return literal("null");
        }
        return parse_number(out);
    }
};

}  // namespace

const Value* Value::get(const char* key) const {
    if (kind != Kind::object) {
        return nullptr;
    }
    const auto it = object.find(key);
    return it == object.end() ? nullptr : &it->second;
}

const std::string& Value::str() const {
    static const std::string empty;
    return kind == Kind::string ? string : empty;
}

bool parse(const std::string& text, Value& out, std::string& error) {
    Parser parser{text, 0, {}};
    out = Value{};
    if (!parser.parse_value(out, 0)) {
        error = parser.error;
        return false;
    }
    parser.skip_ws();
    if (parser.pos != text.size()) {
        error = "trailing characters";
        return false;
    }
    return true;
}

void append_string(std::string& out, const char* data, std::size_t size) {
    static const char kHex[] = "0123456789abcdef";
    out += '"';
    for (std::size_t i = 0; i < size; ++i) {
        const unsigned char c = static_cast<unsigned char>(data[i]);
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    out += "\\u00";
                    out += kHex[c >> 4];
                    out += kHex[c & 0xF];
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    out += '"';
}

void write(std::string& out, const Value& value) {
    switch (value.kind) {
        case Value::Kind::null:
            out += "null";
            break;
        case Value::Kind::boolean:
            out += value.boolean ? "true" : "false";
            break;
        case Value::Kind::number: {
            char buffer[32];
            const double n = value.number;
            if (n == static_cast<double>(static_cast<long long>(n)) &&
                n > -9.0e15 && n < 9.0e15) {
                std::snprintf(buffer, sizeof(buffer), "%lld", static_cast<long long>(n));
            } else {
                std::snprintf(buffer, sizeof(buffer), "%.17g", n);
            }
            out += buffer;
            break;
        }
        case Value::Kind::string:
            append_string(out, value.string);
            break;
        case Value::Kind::array:
            out += '[';
            for (std::size_t i = 0; i < value.array.size(); ++i) {
                if (i != 0) {
                    out += ',';
                }
                write(out, value.array[i]);
            }
            out += ']';
            break;
        case Value::Kind::object: {
            out += '{';
            bool first = true;
            for (const auto& entry : value.object) {
                if (!first) {
                    out += ',';
                }
                first = false;
                append_string(out, entry.first);
                out += ':';
                write(out, entry.second);
            }
            out += '}';
            break;
        }
    }
}

}  // namespace agent::claude::json
