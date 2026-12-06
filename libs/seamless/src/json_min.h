// Minimal strict JSON reader/writer for the seamless agent protocol (private header).
// Deliberately small and bounded: the input is remote. Strict RFC 8259 subset: no comments, no trailing
// commas, no raw control characters, strings must be valid UTF-8, nesting depth and element counts capped.
#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace remotewm::seamless::detail {

class json {
public:
    enum class Type { Discarded, Null, Bool, Int, UInt, Double, String, Array, Object };

    static json parse(std::string_view text, int maxDepth = 8, std::size_t maxElements = 16384);

    bool is_discarded() const noexcept { return type_ == Type::Discarded; }
    bool is_object() const noexcept { return type_ == Type::Object; }
    bool is_array() const noexcept { return type_ == Type::Array; }
    bool is_string() const noexcept { return type_ == Type::String; }
    bool is_boolean() const noexcept { return type_ == Type::Bool; }
    bool is_number_unsigned() const noexcept { return type_ == Type::UInt; }
    bool is_number_integer() const noexcept { return type_ == Type::UInt || type_ == Type::Int; }
    bool is_number() const noexcept { return type_ == Type::UInt || type_ == Type::Int || type_ == Type::Double; }

    bool boolean() const noexcept { return bool_; }
    std::uint64_t u64() const noexcept { return uint_; }  // valid for UInt
    std::int64_t i64() const noexcept { return int_; }    // valid for Int (negative values)
    // Any number as a double (may be +-inf for an out-of-range literal; callers range-check).
    double number() const noexcept {
        return type_ == Type::UInt  ? static_cast<double>(uint_)
               : type_ == Type::Int ? static_cast<double>(int_)
                                    : double_;
    }
    const std::string& str() const noexcept { return string_; }
    const std::vector<json>& items() const noexcept { return array_; }
    std::size_t size() const noexcept { return type_ == Type::Array ? array_.size() : object_.size(); }
    const json& operator[](std::size_t i) const { return array_[i]; }
    const json* find(std::string_view key) const noexcept;  // last duplicate wins

private:
    friend class Parser;
    Type type_ = Type::Discarded;
    bool bool_ = false;
    std::uint64_t uint_ = 0;
    std::int64_t int_ = 0;
    double double_ = 0;
    std::string string_;
    std::vector<json> array_;
    std::vector<std::pair<std::string, json>> object_;
};

// Replaces invalid UTF-8 sequences with U+FFFD.
std::string toValidUtf8(std::string_view s);
// Quoted, escaped JSON string. Input must be valid UTF-8 (use toValidUtf8 first).
std::string quote(std::string_view validUtf8);

}  // namespace remotewm::seamless::detail
