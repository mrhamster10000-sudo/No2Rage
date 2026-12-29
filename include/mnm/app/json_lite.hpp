#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mnm::json {
// Minimal strict JSON value/parser/writer used by the DNS catalog, DNS
// rollback files, and the narrowly scoped elevated DNS operation protocol.
// Supported: null, true/false, finite numbers, UTF-8 strings (with \uXXXX and
// surrogate pairs), arrays and objects. Duplicate object keys keep the first
// value. Maximum nesting depth is 32; input is treated as UTF-8.
struct Value {
    enum class Type { Null, Bool, Number, String, Array, Object };

    Type type = Type::Null;
    bool boolean = false;
    double number = 0.0;
    std::string string;
    std::vector<Value> array;
    std::vector<std::pair<std::string, Value>> object;

    [[nodiscard]] const Value* find(std::string_view key) const noexcept;
    [[nodiscard]] std::string string_or(std::string_view key, std::string fallback = {}) const;
    [[nodiscard]] double number_or(std::string_view key, double fallback = 0.0) const;
    [[nodiscard]] bool bool_or(std::string_view key, bool fallback = false) const;
    [[nodiscard]] bool has(std::string_view key) const noexcept { return find(key) != nullptr; }
};

[[nodiscard]] std::optional<Value> parse(std::string_view text, std::string* error = nullptr);
[[nodiscard]] std::string stringify(const Value& value, int indent = -1);

[[nodiscard]] inline Value make_null() { return Value{}; }
[[nodiscard]] inline Value make_bool(bool value) {
    Value result;
    result.type = Value::Type::Bool;
    result.boolean = value;
    return result;
}
[[nodiscard]] inline Value make_number(double value) {
    Value result;
    result.type = Value::Type::Number;
    result.number = value;
    return result;
}
[[nodiscard]] inline Value make_string(std::string value) {
    Value result;
    result.type = Value::Type::String;
    result.string = std::move(value);
    return result;
}
[[nodiscard]] inline Value make_array() {
    Value result;
    result.type = Value::Type::Array;
    return result;
}
[[nodiscard]] inline Value make_object() {
    Value result;
    result.type = Value::Type::Object;
    return result;
}

// Inserts or replaces `key` in an object value.
void set(Value& object, std::string key, Value value);
}  // namespace mnm::json
