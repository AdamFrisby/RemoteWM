#include "json_min.h"

#include <algorithm>
#include <cstdlib>

namespace remotewm::seamless::detail {

namespace {
// Length of a valid UTF-8 sequence starting at s[i], or 0 when invalid (overlongs, surrogates, > U+10FFFF).
std::size_t utf8Len(std::string_view s, std::size_t i) {
    const auto b = [&](std::size_t k) { return static_cast<unsigned char>(s[k]); };
    const unsigned char c = b(i);
    if (c < 0x80)
        return 1;
    auto cont = [&](std::size_t k) { return k < s.size() && (b(k) & 0xC0) == 0x80; };
    if (c >= 0xC2 && c <= 0xDF)
        return cont(i + 1) ? 2 : 0;
    if (c >= 0xE0 && c <= 0xEF) {
        if (!cont(i + 1) || !cont(i + 2))
            return 0;
        if (c == 0xE0 && b(i + 1) < 0xA0)
            return 0;
        if (c == 0xED && b(i + 1) > 0x9F)
            return 0;
        return 3;
    }
    if (c >= 0xF0 && c <= 0xF4) {
        if (!cont(i + 1) || !cont(i + 2) || !cont(i + 3))
            return 0;
        if (c == 0xF0 && b(i + 1) < 0x90)
            return 0;
        if (c == 0xF4 && b(i + 1) > 0x8F)
            return 0;
        return 4;
    }
    return 0;
}

void appendUtf8(std::string& out, std::uint32_t cp) {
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
}  // namespace

class Parser {
public:
    Parser(std::string_view s, int maxDepth, std::size_t maxElements)
        : s_(s), maxDepth_(maxDepth), budget_(maxElements) {}

    json run() {
        json v;
        ws();
        if (!value(v, 1))
            return {};
        ws();
        if (i_ != s_.size())
            return {};  // trailing junk
        return v;
    }

private:
    void ws() {
        while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\t' || s_[i_] == '\r' || s_[i_] == '\n'))
            ++i_;
    }
    bool lit(std::string_view word) {
        if (s_.substr(i_, word.size()) != word)
            return false;
        i_ += word.size();
        return true;
    }
    bool hex4(std::uint32_t& out) {
        if (i_ + 4 > s_.size())
            return false;
        out = 0;
        for (int k = 0; k < 4; ++k) {
            const char c = s_[i_++];
            out <<= 4;
            if (c >= '0' && c <= '9')
                out |= static_cast<std::uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f')
                out |= static_cast<std::uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F')
                out |= static_cast<std::uint32_t>(c - 'A' + 10);
            else
                return false;
        }
        return true;
    }
    bool string(std::string& out) {
        if (i_ >= s_.size() || s_[i_] != '"')
            return false;
        ++i_;
        while (i_ < s_.size()) {
            const auto c = static_cast<unsigned char>(s_[i_]);
            if (c == '"') {
                ++i_;
                return true;
            }
            if (c < 0x20)
                return false;
            if (c == '\\') {
                if (++i_ >= s_.size())
                    return false;
                const char e = s_[i_++];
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
                        if (cp >= 0xD800 && cp <= 0xDBFF) {
                            std::uint32_t lo = 0;
                            if (!lit("\\u") || !hex4(lo) || lo < 0xDC00 || lo > 0xDFFF)
                                return false;
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                            return false;
                        }
                        appendUtf8(out, cp);
                        break;
                    }
                    default:
                        return false;
                }
                continue;
            }
            const std::size_t n = utf8Len(s_, i_);
            if (n == 0)
                return false;
            out.append(s_.substr(i_, n));
            i_ += n;
        }
        return false;
    }
    bool number(json& v) {
        const std::size_t start = i_;
        bool neg = false, integer = true, overflow = false;
        if (s_[i_] == '-') {
            neg = true;
            ++i_;
        }
        if (i_ >= s_.size())
            return false;
        std::uint64_t mag = 0;
        if (s_[i_] == '0')
            ++i_;
        else if (s_[i_] >= '1' && s_[i_] <= '9') {
            while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9') {
                const auto d = static_cast<std::uint64_t>(s_[i_++] - '0');
                if (mag > (UINT64_MAX - d) / 10)
                    overflow = true;
                else
                    mag = mag * 10 + d;
            }
        } else
            return false;
        if (i_ < s_.size() && s_[i_] == '.') {
            integer = false;
            ++i_;
            if (i_ >= s_.size() || s_[i_] < '0' || s_[i_] > '9')
                return false;
            while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9')
                ++i_;
        }
        if (i_ < s_.size() && (s_[i_] == 'e' || s_[i_] == 'E')) {
            integer = false;
            ++i_;
            if (i_ < s_.size() && (s_[i_] == '+' || s_[i_] == '-'))
                ++i_;
            if (i_ >= s_.size() || s_[i_] < '0' || s_[i_] > '9')
                return false;
            while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9')
                ++i_;
        }
        // Integers are exact; everything else (fractions, exponents, out-of-range integers) is a double. The
        // token is at most a few bytes of validated JSON number syntax, so strtod on a bounded copy is safe.
        if (!integer || overflow || (neg && mag > (1ull << 63))) {
            v.type_ = json::Type::Double;
            const std::string token(s_.substr(start, std::min<std::size_t>(i_ - start, 64)));
            v.double_ = std::strtod(token.c_str(), nullptr);
            return true;
        }
        if (neg && mag != 0) {
            v.type_ = json::Type::Int;
            v.int_ = mag == (1ull << 63) ? INT64_MIN : -static_cast<std::int64_t>(mag);
        } else {
            v.type_ = json::Type::UInt;
            v.uint_ = mag;
        }
        return true;
    }
    bool value(json& v, int depth) {
        if (depth > maxDepth_ || i_ >= s_.size() || budget_ == 0)
            return false;
        --budget_;
        const char c = s_[i_];
        if (c == '{') {
            ++i_;
            v.type_ = json::Type::Object;
            ws();
            if (i_ < s_.size() && s_[i_] == '}') {
                ++i_;
                return true;
            }
            for (;;) {
                ws();
                std::string key;
                if (!string(key))
                    return false;
                ws();
                if (i_ >= s_.size() || s_[i_++] != ':')
                    return false;
                ws();
                json child;
                if (!value(child, depth + 1))
                    return false;
                v.object_.emplace_back(std::move(key), std::move(child));
                ws();
                if (i_ >= s_.size())
                    return false;
                if (s_[i_] == ',') {
                    ++i_;
                    continue;
                }
                if (s_[i_] == '}') {
                    ++i_;
                    return true;
                }
                return false;
            }
        }
        if (c == '[') {
            ++i_;
            v.type_ = json::Type::Array;
            ws();
            if (i_ < s_.size() && s_[i_] == ']') {
                ++i_;
                return true;
            }
            for (;;) {
                ws();
                json child;
                if (!value(child, depth + 1))
                    return false;
                v.array_.push_back(std::move(child));
                ws();
                if (i_ >= s_.size())
                    return false;
                if (s_[i_] == ',') {
                    ++i_;
                    continue;
                }
                if (s_[i_] == ']') {
                    ++i_;
                    return true;
                }
                return false;
            }
        }
        if (c == '"') {
            v.type_ = json::Type::String;
            return string(v.string_);
        }
        if (c == 't') {
            v.type_ = json::Type::Bool;
            v.bool_ = true;
            return lit("true");
        }
        if (c == 'f') {
            v.type_ = json::Type::Bool;
            v.bool_ = false;
            return lit("false");
        }
        if (c == 'n') {
            v.type_ = json::Type::Null;
            return lit("null");
        }
        if (c == '-' || (c >= '0' && c <= '9'))
            return number(v);
        return false;
    }

    std::string_view s_;
    std::size_t i_ = 0;
    int maxDepth_;
    std::size_t budget_;
};

json json::parse(std::string_view text, int maxDepth, std::size_t maxElements) {
    return Parser(text, maxDepth, maxElements).run();
}

const json* json::find(std::string_view key) const noexcept {
    for (auto it = object_.rbegin(); it != object_.rend(); ++it)
        if (it->first == key)
            return &it->second;
    return nullptr;
}

std::string toValidUtf8(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size();) {
        const std::size_t n = utf8Len(s, i);
        if (n == 0) {
            out += "\xEF\xBF\xBD";
            ++i;
            continue;
        }
        out.append(s.substr(i, n));
        i += n;
    }
    return out;
}

std::string quote(std::string_view s) {
    static const char* hex = "0123456789abcdef";
    std::string out = "\"";
    for (const char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        if (c == '"')
            out += "\\\"";
        else if (c == '\\')
            out += "\\\\";
        else if (c < 0x20 || c == 0x7f) {
            out += "\\u00";
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 0xF]);
        } else
            out.push_back(ch);
    }
    out.push_back('"');
    return out;
}

}  // namespace remotewm::seamless::detail
