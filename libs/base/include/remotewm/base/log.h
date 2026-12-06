// Structured, redacted logging (design §34.2). One JSON object per line on stderr
// (or a custom sink). NEVER pass credentials, clipboard contents or raw keystrokes.
#pragma once
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>

namespace remotewm::log {

enum class Level { Trace, Debug, Info, Warn, Error };

struct Field {
    std::string key;
    std::string value;
    Field(std::string_view k, std::string_view v) : key(k), value(v) {}
    Field(std::string_view k, const char* v) : key(k), value(v ? v : "") {}
    Field(std::string_view k, const std::string& v) : key(k), value(v) {}
    Field(std::string_view k, bool v) : key(k), value(v ? "true" : "false") {}
    template <typename T>
        requires std::is_arithmetic_v<T>
    Field(std::string_view k, T v) : key(k), value(std::to_string(v)) {}
};

using Sink = std::function<void(Level, std::string_view component, std::string_view event,
                                const std::string& jsonLine)>;

void setLevel(Level) noexcept;
Level level() noexcept;
void setSink(Sink sink);  // empty sink restores stderr
void setProcessName(std::string_view name);

// event is a stable dotted identifier, e.g. "session.state_changed".
void write(Level, std::string_view component, std::string_view event,
           std::initializer_list<Field> fields = {});

inline void trace(std::string_view c, std::string_view e, std::initializer_list<Field> f = {}) { write(Level::Trace, c, e, f); }
inline void debug(std::string_view c, std::string_view e, std::initializer_list<Field> f = {}) { write(Level::Debug, c, e, f); }
inline void info(std::string_view c, std::string_view e, std::initializer_list<Field> f = {}) { write(Level::Info, c, e, f); }
inline void warn(std::string_view c, std::string_view e, std::initializer_list<Field> f = {}) { write(Level::Warn, c, e, f); }
inline void error(std::string_view c, std::string_view e, std::initializer_list<Field> f = {}) { write(Level::Error, c, e, f); }

// Marker for values that must never be logged; renders as "[redacted]".
std::string redacted();
std::string jsonEscape(std::string_view);

}  // namespace remotewm::log
