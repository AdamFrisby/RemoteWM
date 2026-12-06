// Internal minimal JSON value (parse/dump) so remotewm::storage has no third-party JSON dependency.
// Hostile input safe: depth-capped, no exceptions, invalid input → discarded value.
#pragma once
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace remotewm::storage::detail {

class Json {
public:
    enum class Type { Null, Bool, Int, Double, String, Array, Object, Discarded };

    Json() = default;
    Json(bool b) : type_(Type::Bool), int_(b ? 1 : 0) {}
    Json(std::int64_t i) : type_(Type::Int), int_(i) {}
    Json(int i) : type_(Type::Int), int_(i) {}
    Json(double d) : type_(Type::Double), dbl_(d) {}
    Json(std::string s) : type_(Type::String), str_(std::move(s)) {}
    Json(const char* s) : type_(Type::String), str_(s) {}
    static Json object() {
        Json j;
        j.type_ = Type::Object;
        return j;
    }
    static Json array() {
        Json j;
        j.type_ = Type::Array;
        return j;
    }

    bool is_null() const { return type_ == Type::Null; }
    bool is_boolean() const { return type_ == Type::Bool; }
    bool is_number_integer() const { return type_ == Type::Int; }
    bool is_number_float() const { return type_ == Type::Double; }
    bool is_string() const { return type_ == Type::String; }
    bool is_array() const { return type_ == Type::Array; }
    bool is_object() const { return type_ == Type::Object; }
    bool is_structured() const { return is_array() || is_object(); }
    bool is_discarded() const { return type_ == Type::Discarded; }

    bool asBool() const { return int_ != 0; }
    std::int64_t asInt() const { return int_; }
    double asDouble() const { return dbl_; }
    const std::string& asString() const { return str_; }
    const std::vector<Json>& items() const { return items_; }
    const std::vector<std::pair<std::string, Json>>& members() const { return members_; }

    void push_back(Json v) { items_.push_back(std::move(v)); }
    Json& operator[](std::string_view key) {  // insertion-ordered
        for (auto& m : members_)
            if (m.first == key)
                return m.second;
        members_.emplace_back(std::string(key), Json());
        return members_.back().second;
    }
    const Json* find(std::string_view key) const {
        for (const auto& m : members_)
            if (m.first == key)
                return &m.second;
        return nullptr;
    }
    bool contains(std::string_view key) const { return find(key) != nullptr; }

    std::string dump(int indent = -1) const {
        std::string out;
        write(out, indent, 0);
        return out;
    }

    static Json parse(std::string_view text) {
        Parser p{text, 0};
        Json v = p.value(0);
        p.ws();
        if (v.is_discarded() || p.pos != text.size())
            return discarded();
        return v;
    }

private:
    Type type_ = Type::Null;
    std::int64_t int_ = 0;
    double dbl_ = 0;
    std::string str_;
    std::vector<Json> items_;
    std::vector<std::pair<std::string, Json>> members_;

    static Json discarded() {
        Json j;
        j.type_ = Type::Discarded;
        return j;
    }

    static void writeString(std::string& out, const std::string& s) {
        out.push_back('"');
        for (unsigned char c : s) {
            switch (c) {
                case '"':
                    out += "\\\"";
                    break;
                case '\\':
                    out += "\\\\";
                    break;
                case '\n':
                    out += "\\n";
                    break;
                case '\r':
                    out += "\\r";
                    break;
                case '\t':
                    out += "\\t";
                    break;
                default:
                    if (c < 0x20) {
                        char buf[8];
                        std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(c));
                        out += buf;
                    } else {
                        out.push_back(static_cast<char>(c));
                    }
            }
        }
        out.push_back('"');
    }
    static void newline(std::string& out, int indent, int level) {
        if (indent < 0)
            return;
        out.push_back('\n');
        out.append(static_cast<std::size_t>(indent * level), ' ');
    }
    void write(std::string& out, int indent, int level) const {
        switch (type_) {
            case Type::Null:
            case Type::Discarded:
                out += "null";
                break;
            case Type::Bool:
                out += int_ ? "true" : "false";
                break;
            case Type::Int:
                out += std::to_string(int_);
                break;
            case Type::Double: {
                if (!std::isfinite(dbl_)) {
                    out += "null";
                    break;
                }
                char buf[40];
                std::snprintf(buf, sizeof buf, "%.17g", dbl_);
                std::string s(buf);
                if (s.find_first_of(".eE") == std::string::npos)
                    s += ".0";
                out += s;
                break;
            }
            case Type::String:
                writeString(out, str_);
                break;
            case Type::Array:
                out.push_back('[');
                for (std::size_t i = 0; i < items_.size(); ++i) {
                    if (i)
                        out.push_back(',');
                    newline(out, indent, level + 1);
                    items_[i].write(out, indent, level + 1);
                }
                if (!items_.empty())
                    newline(out, indent, level);
                out.push_back(']');
                break;
            case Type::Object:
                out.push_back('{');
                for (std::size_t i = 0; i < members_.size(); ++i) {
                    if (i)
                        out.push_back(',');
                    newline(out, indent, level + 1);
                    writeString(out, members_[i].first);
                    out += indent < 0 ? ":" : ": ";
                    members_[i].second.write(out, indent, level + 1);
                }
                if (!members_.empty())
                    newline(out, indent, level);
                out.push_back('}');
                break;
        }
    }

    struct Parser {
        std::string_view s;
        std::size_t pos;
        static constexpr int kMaxDepth = 64;

        void ws() {
            while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\n' || s[pos] == '\r' || s[pos] == '\t'))
                ++pos;
        }
        bool lit(std::string_view w) {
            if (s.substr(pos, w.size()) != w)
                return false;
            pos += w.size();
            return true;
        }
        static void utf8(std::string& out, std::uint32_t cp) {
            if (cp < 0x80)
                out.push_back(static_cast<char>(cp));
            else if (cp < 0x800) {
                out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            } else if (cp < 0x10000) {
                out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            } else {
                out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
        }
        bool hex4(std::uint32_t& out) {
            if (pos + 4 > s.size())
                return false;
            auto r = std::from_chars(s.data() + pos, s.data() + pos + 4, out, 16);
            if (r.ec != std::errc() || r.ptr != s.data() + pos + 4)
                return false;
            pos += 4;
            return true;
        }
        bool string(std::string& out) {
            if (pos >= s.size() || s[pos] != '"')
                return false;
            ++pos;
            while (pos < s.size()) {
                char c = s[pos++];
                if (c == '"')
                    return true;
                if (static_cast<unsigned char>(c) < 0x20)
                    return false;
                if (c != '\\') {
                    out.push_back(c);
                    continue;
                }
                if (pos >= s.size())
                    return false;
                char e = s[pos++];
                switch (e) {
                    case '"':
                        out.push_back('"');
                        break;
                    case '\\':
                        out.push_back('\\');
                        break;
                    case '/':
                        out.push_back('/');
                        break;
                    case 'b':
                        out.push_back('\b');
                        break;
                    case 'f':
                        out.push_back('\f');
                        break;
                    case 'n':
                        out.push_back('\n');
                        break;
                    case 'r':
                        out.push_back('\r');
                        break;
                    case 't':
                        out.push_back('\t');
                        break;
                    case 'u': {
                        std::uint32_t cp = 0;
                        if (!hex4(cp))
                            return false;
                        if (cp >= 0xD800 && cp < 0xDC00) {
                            std::uint32_t lo = 0;
                            if (!lit("\\u") || !hex4(lo) || lo < 0xDC00 || lo > 0xDFFF)
                                return false;
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        } else if (cp >= 0xDC00 && cp < 0xE000) {
                            return false;
                        }
                        utf8(out, cp);
                        break;
                    }
                    default:
                        return false;
                }
            }
            return false;
        }
        Json number() {
            std::size_t start = pos;
            bool isFloat = false;
            if (pos < s.size() && s[pos] == '-')
                ++pos;
            while (pos < s.size() && (std::isdigit(static_cast<unsigned char>(s[pos])) || s[pos] == '.' ||
                                      s[pos] == 'e' || s[pos] == 'E' || s[pos] == '+' || s[pos] == '-')) {
                if (s[pos] == '.' || s[pos] == 'e' || s[pos] == 'E')
                    isFloat = true;
                ++pos;
            }
            const char* b = s.data() + start;
            const char* e = s.data() + pos;
            if (b == e)
                return discarded();
            if (!isFloat) {
                std::int64_t i = 0;
                auto r = std::from_chars(b, e, i);
                if (r.ec == std::errc() && r.ptr == e)
                    return Json(i);
            }
            double d = 0;
            auto r = std::from_chars(b, e, d);
            if (r.ec != std::errc() || r.ptr != e)
                return discarded();
            return Json(d);
        }
        Json value(int depth) {
            if (depth > kMaxDepth)
                return discarded();
            ws();
            if (pos >= s.size())
                return discarded();
            char c = s[pos];
            if (c == '{') {
                ++pos;
                Json o = object();
                ws();
                if (pos < s.size() && s[pos] == '}') {
                    ++pos;
                    return o;
                }
                for (;;) {
                    ws();
                    std::string key;
                    if (!string(key))
                        return discarded();
                    ws();
                    if (pos >= s.size() || s[pos] != ':')
                        return discarded();
                    ++pos;
                    Json v = value(depth + 1);
                    if (v.is_discarded())
                        return v;
                    o[key] = std::move(v);
                    ws();
                    if (pos < s.size() && s[pos] == ',') {
                        ++pos;
                        continue;
                    }
                    if (pos < s.size() && s[pos] == '}') {
                        ++pos;
                        return o;
                    }
                    return discarded();
                }
            }
            if (c == '[') {
                ++pos;
                Json a = array();
                ws();
                if (pos < s.size() && s[pos] == ']') {
                    ++pos;
                    return a;
                }
                for (;;) {
                    Json v = value(depth + 1);
                    if (v.is_discarded())
                        return v;
                    a.push_back(std::move(v));
                    ws();
                    if (pos < s.size() && s[pos] == ',') {
                        ++pos;
                        continue;
                    }
                    if (pos < s.size() && s[pos] == ']') {
                        ++pos;
                        return a;
                    }
                    return discarded();
                }
            }
            if (c == '"') {
                std::string str;
                if (!string(str))
                    return discarded();
                return Json(std::move(str));
            }
            if (lit("true"))
                return Json(true);
            if (lit("false"))
                return Json(false);
            if (lit("null"))
                return Json();
            return number();
        }
    };
};

}  // namespace remotewm::storage::detail
