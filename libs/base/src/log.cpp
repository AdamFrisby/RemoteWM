#include "remotewm/base/log.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>

namespace remotewm::log {
namespace {
std::atomic<Level> g_level{Level::Info};
std::mutex g_mutex;
Sink g_sink;
std::string g_process = "remotewm";

const char* levelName(Level l) {
    switch (l) {
        case Level::Trace:
            return "trace";
        case Level::Debug:
            return "debug";
        case Level::Info:
            return "info";
        case Level::Warn:
            return "warn";
        case Level::Error:
            return "error";
    }
    return "info";
}
}  // namespace

void setLevel(Level l) noexcept {
    g_level.store(l);
}
Level level() noexcept {
    return g_level.load();
}
void setSink(Sink sink) {
    std::lock_guard lock(g_mutex);
    g_sink = std::move(sink);
}
void setProcessName(std::string_view name) {
    std::lock_guard lock(g_mutex);
    g_process = std::string(name);
}
std::string redacted() {
    return "[redacted]";
}

std::string jsonEscape(std::string_view in) {
    std::string out;
    out.reserve(in.size() + 2);
    for (unsigned char c : in) {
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
                    std::snprintf(buf, sizeof buf, "\\u%04x", c);
                    out += buf;
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    return out;
}

void write(Level lvl, std::string_view component, std::string_view event, std::initializer_list<Field> fields) {
    if (lvl < g_level.load())
        return;
    const auto now =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count();
    std::lock_guard lock(g_mutex);
    std::string line = "{\"ts_ms\":" + std::to_string(now) + ",\"level\":\"" + levelName(lvl) + "\",\"proc\":\"" +
                       jsonEscape(g_process) + "\",\"component\":\"" + jsonEscape(component) + "\",\"event\":\"" +
                       jsonEscape(event) + "\"";
    for (const auto& f : fields)
        line += ",\"" + jsonEscape(f.key) + "\":\"" + jsonEscape(f.value) + "\"";
    line += "}";
    if (g_sink) {
        g_sink(lvl, component, event, line);
    } else {
        std::fprintf(stderr, "%s\n", line.c_str());
    }
}

}  // namespace remotewm::log
