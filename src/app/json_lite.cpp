#include "mnm/app/json_lite.hpp"

#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <system_error>
#include <utility>

namespace mnm::json {
namespace {
constexpr std::size_t kMaxInputBytes = 4u * 1024u * 1024u;
constexpr int kMaxDepth = 32;
// Writer-side recursion guard so a hand-built value can never overflow the
// stack. The parser only accepts 32 levels, so this is far above anything the
// parser can produce.
constexpr int kMaxWriterDepth = 256;

bool is_json_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

bool is_hex_digit(char c) noexcept {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

std::uint32_t hex_value(char c) noexcept {
    if (c >= '0' && c <= '9') return static_cast<std::uint32_t>(c - '0');
    if (c >= 'a' && c <= 'f') return static_cast<std::uint32_t>(c - 'a' + 10);
    return static_cast<std::uint32_t>(c - 'A' + 10);
}

char lower_hex_digit(std::uint32_t value) noexcept {
    value &= 0x0Fu;
    return static_cast<char>(value < 10 ? '0' + value : 'a' + (value - 10));
}

void append_utf8(std::string& out, std::uint32_t codepoint) {
    if (codepoint <= 0x7Fu) {
        out.push_back(static_cast<char>(codepoint));
    } else if (codepoint <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (codepoint >> 6)));
        out.push_back(static_cast<char>(0x80u | (codepoint & 0x3Fu)));
    } else if (codepoint <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (codepoint >> 12)));
        out.push_back(static_cast<char>(0x80u | ((codepoint >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (codepoint & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (codepoint >> 18)));
        out.push_back(static_cast<char>(0x80u | ((codepoint >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((codepoint >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (codepoint & 0x3Fu)));
    }
}

// Byte length of the well-formed UTF-8 sequence starting at `index`, or 0 when
// the bytes there are not a valid UTF-8 sequence (or would encode a surrogate).
std::size_t utf8_sequence_length(std::string_view text, std::size_t index) noexcept {
    const auto byte = [&](std::size_t offset) -> std::uint32_t {
        return static_cast<std::uint32_t>(static_cast<unsigned char>(text[index + offset]));
    };
    const std::uint32_t lead = byte(0);
    if (lead < 0x80u) return 1;
    if (lead >= 0xC2u && lead <= 0xDFu) {
        if (index + 1 >= text.size()) return 0;
        const std::uint32_t second = byte(1);
        return (second & 0xC0u) == 0x80u ? 2 : 0;
    }
    if (lead >= 0xE0u && lead <= 0xEFu) {
        if (index + 2 >= text.size()) return 0;
        const std::uint32_t second = byte(1);
        const std::uint32_t third = byte(2);
        if ((second & 0xC0u) != 0x80u || (third & 0xC0u) != 0x80u) return 0;
        if (lead == 0xE0u && second < 0xA0u) return 0;  // overlong
        if (lead == 0xEDu && second >= 0xA0u) return 0;  // UTF-16 surrogate half
        return 3;
    }
    if (lead >= 0xF0u && lead <= 0xF4u) {
        if (index + 3 >= text.size()) return 0;
        const std::uint32_t second = byte(1);
        const std::uint32_t third = byte(2);
        const std::uint32_t fourth = byte(3);
        if ((second & 0xC0u) != 0x80u || (third & 0xC0u) != 0x80u || (fourth & 0xC0u) != 0x80u) {
            return 0;
        }
        if (lead == 0xF0u && second < 0x90u) return 0;  // overlong
        if (lead == 0xF4u && second > 0x8Fu) return 0;  // above U+10FFFF
        return 4;
    }
    return 0;
}

void append_u_escape(std::string& out, std::uint32_t code_unit) {
    out += "\\u";
    out.push_back(lower_hex_digit(code_unit >> 12));
    out.push_back(lower_hex_digit(code_unit >> 8));
    out.push_back(lower_hex_digit(code_unit >> 4));
    out.push_back(lower_hex_digit(code_unit));
}

// Strict recursive-descent parser. Every failure reports a byte offset, line and
// column so callers can show a clear diagnostic.
class Parser final {
public:
    Parser(std::string_view input, std::string* error) noexcept : input_(input), error_(error) {}

    bool parse_document(Value& out) {
        if (input_.size() > kMaxInputBytes) {
            return fail("input is larger than the 4 MiB limit.");
        }
        // An optional UTF-8 byte order mark is accepted and skipped.
        if (input_.size() >= 3 && static_cast<unsigned char>(input_[0]) == 0xEF &&
            static_cast<unsigned char>(input_[1]) == 0xBB &&
            static_cast<unsigned char>(input_[2]) == 0xBF) {
            pos_ = 3;
        }
        skip_ws();
        if (!parse_value(0, out)) return false;
        skip_ws();
        if (pos_ != input_.size()) return fail("unexpected trailing data after the JSON value.");
        return true;
    }

private:
    bool fail(std::string_view message) {
        if (error_ != nullptr) {
            std::size_t line = 1;
            std::size_t column = 1;
            for (std::size_t i = 0; i < pos_ && i < input_.size(); ++i) {
                if (input_[i] == '\n') {
                    ++line;
                    column = 1;
                } else {
                    ++column;
                }
            }
            *error_ = "Invalid JSON at line " + std::to_string(line) + ", column " +
                      std::to_string(column) + " (byte offset " + std::to_string(pos_) +
                      "): " + std::string(message);
        }
        return false;
    }

    void skip_ws() noexcept {
        while (pos_ < input_.size() && is_json_space(input_[pos_])) ++pos_;
    }

    bool consume(char expected) noexcept {
        if (pos_ >= input_.size() || input_[pos_] != expected) return false;
        ++pos_;
        return true;
    }

    bool consume_literal(std::string_view literal) noexcept {
        if (input_.substr(pos_, literal.size()) != literal) return false;
        pos_ += literal.size();
        return true;
    }

    bool parse_hex_quad(std::uint32_t& value) noexcept {
        if (pos_ + 4 > input_.size()) return false;
        value = 0;
        for (std::size_t i = 0; i < 4; ++i) {
            const char c = input_[pos_ + i];
            if (!is_hex_digit(c)) return false;
            value = (value << 4) | hex_value(c);
        }
        pos_ += 4;
        return true;
    }

    bool parse_string(std::string& out) {
        if (!consume('"')) return fail("expected a string.");
        out.clear();
        while (pos_ < input_.size()) {
            const char c = input_[pos_++];
            if (c == '"') return true;
            const unsigned char byte = static_cast<unsigned char>(c);
            if (byte < 0x20u) {
                --pos_;
                return fail("control character in a string must be escaped.");
            }
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (pos_ >= input_.size()) return fail("unterminated escape sequence in a string.");
            const char escape = input_[pos_++];
            switch (escape) {
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/': out.push_back('/'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'u': {
                std::uint32_t first = 0;
                if (!parse_hex_quad(first)) return fail("invalid \\uXXXX escape in a string.");
                if (first >= 0xD800u && first <= 0xDBFFu) {
                    // High surrogate: a matching low surrogate must follow.
                    if (pos_ + 2 > input_.size() || input_[pos_] != '\\' || input_[pos_ + 1] != 'u') {
                        return fail("high surrogate in a string must be followed by a low surrogate.");
                    }
                    pos_ += 2;
                    std::uint32_t second = 0;
                    if (!parse_hex_quad(second)) return fail("invalid \\uXXXX escape in a string.");
                    if (second < 0xDC00u || second > 0xDFFFu) {
                        return fail("high surrogate in a string must be followed by a low surrogate.");
                    }
                    first = 0x10000u + ((first - 0xD800u) << 10) + (second - 0xDC00u);
                } else if (first >= 0xDC00u && first <= 0xDFFFu) {
                    return fail("unpaired low surrogate in a string.");
                }
                append_utf8(out, first);
                break;
            }
            default:
                return fail("unknown escape sequence in a string.");
            }
        }
        return fail("unterminated string.");
    }

    bool parse_number(Value& out) {
        const std::size_t start = pos_;
        if (pos_ < input_.size() && input_[pos_] == '-') ++pos_;
        if (pos_ >= input_.size()) return fail("invalid number.");
        if (input_[pos_] == '0') {
            ++pos_;
        } else if (input_[pos_] >= '1' && input_[pos_] <= '9') {
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') ++pos_;
        } else {
            return fail("invalid number.");
        }
        if (pos_ < input_.size() && input_[pos_] == '.') {
            ++pos_;
            const std::size_t digits = pos_;
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') ++pos_;
            if (pos_ == digits) return fail("invalid number: missing fraction digits.");
        }
        if (pos_ < input_.size() && (input_[pos_] == 'e' || input_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < input_.size() && (input_[pos_] == '+' || input_[pos_] == '-')) ++pos_;
            const std::size_t digits = pos_;
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') ++pos_;
            if (pos_ == digits) return fail("invalid number: missing exponent digits.");
        }

        const std::string literal(input_.substr(start, pos_ - start));
        char* end = nullptr;
        const double parsed = std::strtod(literal.c_str(), &end);
        if (end != literal.c_str() + literal.size()) {
            return fail("invalid number.");
        }
        if (!std::isfinite(parsed)) {
            return fail("number is out of range; only finite numbers are supported.");
        }
        out = make_number(parsed);
        return true;
    }

    bool parse_array(int depth, Value& out) {
        if (depth + 1 > kMaxDepth) return fail("nesting depth exceeds the limit of 32.");
        if (!consume('[')) return fail("expected '['.");
        out = make_array();
        skip_ws();
        if (consume(']')) return true;
        for (;;) {
            Value element;
            if (!parse_value(depth + 1, element)) return false;
            out.array.push_back(std::move(element));
            skip_ws();
            if (consume(']')) return true;
            if (!consume(',')) return fail("expected ',' or ']' in an array.");
            skip_ws();
        }
    }

    bool parse_object(int depth, Value& out) {
        if (depth + 1 > kMaxDepth) return fail("nesting depth exceeds the limit of 32.");
        if (!consume('{')) return fail("expected '{'.");
        out = make_object();
        skip_ws();
        if (consume('}')) return true;
        for (;;) {
            std::string key;
            if (!parse_string(key)) return false;
            skip_ws();
            if (!consume(':')) return fail("expected ':' after an object key.");
            skip_ws();
            Value value;
            if (!parse_value(depth + 1, value)) return false;
            // Duplicate keys keep the first value; the duplicate value is still
            // fully parsed so malformed input cannot hide behind a repeated key.
            if (out.find(key) == nullptr) out.object.emplace_back(std::move(key), std::move(value));
            skip_ws();
            if (consume('}')) return true;
            if (!consume(',')) return fail("expected ',' or '}' in an object.");
            skip_ws();
        }
    }

    bool parse_value(int depth, Value& out) {
        skip_ws();
        if (pos_ >= input_.size()) return fail("unexpected end of input while expecting a JSON value.");
        const char c = input_[pos_];
        if (c == '{') return parse_object(depth, out);
        if (c == '[') return parse_array(depth, out);
        if (c == '"') {
            out = make_string(std::string{});
            return parse_string(out.string);
        }
        if (c == 't') {
            if (!consume_literal("true")) return fail("invalid literal; expected 'true'.");
            out = make_bool(true);
            return true;
        }
        if (c == 'f') {
            if (!consume_literal("false")) return fail("invalid literal; expected 'false'.");
            out = make_bool(false);
            return true;
        }
        if (c == 'n') {
            if (!consume_literal("null")) return fail("invalid literal; expected 'null'.");
            out = make_null();
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) return parse_number(out);
        return fail("unexpected character while expecting a JSON value.");
    }

    std::string_view input_;
    std::string* error_;
    std::size_t pos_ = 0;
};

std::string format_number(double number) {
    // JSON has no representation for NaN or Infinity; write null rather than
    // producing output that cannot be parsed again.
    if (!std::isfinite(number)) return "null";
    if (number == 0.0) return "0";  // also normalizes -0.0
    double integral = 0.0;
    if (std::modf(number, &integral) == 0.0 && std::fabs(number) < 1e21) {
        char buffer[32];
        const int written = std::snprintf(buffer, sizeof(buffer), "%.0f", number);
        if (written > 0 && static_cast<std::size_t>(written) < sizeof(buffer)) {
            return std::string(buffer, static_cast<std::size_t>(written));
        }
    }
    char buffer[64];
#if defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L
    const auto converted = std::to_chars(buffer, buffer + sizeof(buffer), number);
    if (converted.ec == std::errc{}) return std::string(buffer, converted.ptr);
#endif
    const int written = std::snprintf(buffer, sizeof(buffer), "%.17g", number);
    if (written > 0 && static_cast<std::size_t>(written) < sizeof(buffer)) {
        return std::string(buffer, static_cast<std::size_t>(written));
    }
    return "0";
}

void append_json_string(std::string& out, std::string_view text) {
    out.push_back('"');
    std::size_t i = 0;
    while (i < text.size()) {
        const unsigned char byte = static_cast<unsigned char>(text[i]);
        if (byte < 0x80u) {
            switch (byte) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                // Control characters (including DEL) are escaped; everything else
                // is written verbatim.
                if (byte < 0x20u || byte == 0x7Fu) {
                    append_u_escape(out, byte);
                } else {
                    out.push_back(static_cast<char>(byte));
                }
                break;
            }
            ++i;
            continue;
        }
        const std::size_t length = utf8_sequence_length(text, i);
        if (length == 0) {
            // Invalid UTF-8 cannot be written as-is; escape the raw byte so the
            // result is still valid JSON.
            append_u_escape(out, byte);
            ++i;
            continue;
        }
        out.append(text.substr(i, length));
        i += length;
    }
    out.push_back('"');
}

void append_indent(std::string& out, int level, int indent) {
    const std::size_t width = static_cast<std::size_t>(indent < 0 ? 0 : indent);
    out.append(static_cast<std::size_t>(level) * width, ' ');
}

void write_value(const Value& value, int level, int indent, std::string& out) {
    if (level > kMaxWriterDepth) {
        out += "null";
        return;
    }
    const bool pretty = indent >= 0;
    switch (value.type) {
    case Value::Type::Null:
        out += "null";
        break;
    case Value::Type::Bool:
        out += value.boolean ? "true" : "false";
        break;
    case Value::Type::Number:
        out += format_number(value.number);
        break;
    case Value::Type::String:
        append_json_string(out, value.string);
        break;
    case Value::Type::Array: {
        if (value.array.empty()) {
            out += "[]";
            break;
        }
        out.push_back('[');
        for (std::size_t i = 0; i < value.array.size(); ++i) {
            if (i != 0) out.push_back(',');
            if (pretty) {
                out.push_back('\n');
                append_indent(out, level + 1, indent);
            }
            write_value(value.array[i], level + 1, indent, out);
        }
        if (pretty) {
            out.push_back('\n');
            append_indent(out, level, indent);
        }
        out.push_back(']');
        break;
    }
    case Value::Type::Object: {
        if (value.object.empty()) {
            out += "{}";
            break;
        }
        out.push_back('{');
        for (std::size_t i = 0; i < value.object.size(); ++i) {
            if (i != 0) out.push_back(',');
            if (pretty) {
                out.push_back('\n');
                append_indent(out, level + 1, indent);
            }
            append_json_string(out, value.object[i].first);
            out += pretty ? ": " : ":";
            write_value(value.object[i].second, level + 1, indent, out);
        }
        if (pretty) {
            out.push_back('\n');
            append_indent(out, level, indent);
        }
        out.push_back('}');
        break;
    }
    }
}
}  // namespace

const Value* Value::find(std::string_view key) const noexcept {
    if (type != Type::Object) return nullptr;
    for (const auto& member : object) {
        if (member.first == key) return &member.second;
    }
    return nullptr;
}

std::string Value::string_or(std::string_view key, std::string fallback) const {
    const Value* value = find(key);
    if (value != nullptr && value->type == Type::String) return value->string;
    return fallback;
}

double Value::number_or(std::string_view key, double fallback) const {
    const Value* value = find(key);
    if (value != nullptr && value->type == Type::Number) return value->number;
    return fallback;
}

bool Value::bool_or(std::string_view key, bool fallback) const {
    const Value* value = find(key);
    if (value != nullptr && value->type == Type::Bool) return value->boolean;
    return fallback;
}

std::optional<Value> parse(std::string_view text, std::string* error) {
    if (error != nullptr) error->clear();
    if (text.empty()) {
        if (error != nullptr) *error = "Invalid JSON: input is empty.";
        return std::nullopt;
    }
    Value value;
    Parser parser(text, error);
    if (!parser.parse_document(value)) {
        if (error != nullptr && error->empty()) *error = "Invalid JSON.";
        return std::nullopt;
    }
    return value;
}

std::string stringify(const Value& value, int indent) {
    // indent < 0 selects the compact form; indent >= 0 indents each level with
    // exactly that many spaces.
    std::string out;
    write_value(value, 0, indent < 0 ? -1 : indent, out);
    return out;
}

void set(Value& object, std::string key, Value value) {
    if (object.type != Value::Type::Object) object = make_object();
    for (auto& member : object.object) {
        if (member.first == key) {
            member.second = std::move(value);
            return;
        }
    }
    object.object.emplace_back(std::move(key), std::move(value));
}
}  // namespace mnm::json
