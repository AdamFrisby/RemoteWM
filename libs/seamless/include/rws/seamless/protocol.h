// Seamless agent wire protocol v1 (ADR 0009): newline-delimited JSON, one object per line, UTF-8.
//
//   agent -> controller
//     {"type":"hello","version":1,"agent":"rws-seamless-agent/0.1","mode":"region_carved",
//      "caps":["window_list","focus",...],"desktop":{"w":1920,"h":1080}}
//     {"type":"snapshot","seq":7,"desktop":{"w":..,"h":..},"windows":[<window>...]}
//     {"type":"window_added","seq":8,"window":<window>}   {"type":"window_changed","seq":9,"window":<window>}
//     {"type":"window_removed","seq":10,"id":123}
//     {"type":"result","req":5,"ok":true}                 {"type":"result","req":6,"ok":false,"error":"not_found"}
//   controller -> agent
//     {"type":"focus"|"raise"|"close"|"minimise","req":5,"id":123}
//     {"type":"move_resize","req":6,"id":123,"x":10,"y":20,"w":800,"h":600}     {"type":"snapshot","req":7}
//   <window> = {"id":123,"title":"..","app":"XTerm","pid":42,"x":0,"y":0,"w":640,"h":480,
//               "frame":[l,r,t,b],"state":["mapped","focused",...],"stack":3,"parent":0,"type":"normal"}
//
// There is deliberately NO kill/terminate request. Everything the agent sends is remote input: parsing is
// strict and bounded (Limits); any violation is ErrorCode::ProtocolError / ResourceExhausted and the
// caller should drop the agent connection.
#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "rws/base/result.h"
#include "rws/seamless/capabilities.h"
#include "rws/seamless/types.h"

namespace rws::seamless {

inline constexpr int kProtocolVersion = 1;

struct Limits {
    std::size_t maxMessageBytes = 1u << 20;
    std::size_t maxWindows = 512;
    std::size_t maxTitleBytes = 512;
    std::size_t maxAppIdBytes = 128;
    std::size_t maxAgentBytes = 128;
    std::size_t maxCaps = 32;
    std::size_t maxCapBytes = 48;
    int maxDepth = 5;
    std::int32_t maxCoordinate = 65535;   // |x|,|y| bound
    std::int32_t maxDimension = 32767;    // w,h bound (also desktop size)
    std::int32_t maxFrameExtent = 1024;
};

struct Hello {
    int version = kProtocolVersion;
    std::string agent;
    SeamlessMode mode = SeamlessMode::Unsupported;
    std::vector<std::string> caps;
    std::int32_t desktopWidth = 0, desktopHeight = 0;
};
struct WindowAdded { std::uint64_t seq = 0; RemoteWindow window; };
struct WindowChanged { std::uint64_t seq = 0; RemoteWindow window; };
struct WindowRemoved { std::uint64_t seq = 0; RemoteWindowId id = 0; };
struct RequestResult { std::uint64_t req = 0; bool ok = false; std::string error; };

using AgentMessage = std::variant<Hello, DesktopSnapshot, WindowAdded, WindowChanged, WindowRemoved, RequestResult>;

struct Request {
    enum class Kind { Focus, Raise, Close, MoveResize, Minimise, Snapshot } kind = Kind::Focus;
    std::uint64_t req = 0;
    RemoteWindowId window = 0;
    Rect rect;  // MoveResize only: requested client rect in remote px
    bool operator==(const Request&) const = default;
};
const char* toString(Request::Kind) noexcept;

// `line` is one message without the trailing newline.
Result<AgentMessage> parseAgentMessage(std::string_view line, const Limits& limits = {});
Result<Request> parseRequest(std::string_view line, const Limits& limits = {});

// Encoders return one line INCLUDING the trailing '\n'. Strings are truncated to the default caps on a
// UTF-8 boundary and invalid UTF-8 is replaced, so a well-behaved agent never trips the parser.
std::string encode(const Hello&);
std::string encode(const DesktopSnapshot&);
std::string encode(const WindowAdded&);
std::string encode(const WindowChanged&);
std::string encode(const WindowRemoved&);
std::string encode(const RequestResult&);
std::string encode(const Request&);

// Removes C0/C1-style control bytes and Unicode bidi override/isolate controls from text that will be
// rendered in local chrome (title spoofing defence). Exposed for tests.
std::string sanitizeDisplayText(std::string_view utf8);

// Splits a byte stream into lines with a hard cap. After an error the framer stays failed.
class LineFramer {
public:
    explicit LineFramer(std::size_t maxLineBytes = Limits{}.maxMessageBytes) : max_(maxLineBytes) {}
    Status feed(std::string_view bytes);     // ResourceExhausted when a line exceeds the cap
    std::optional<std::string> next();       // next complete line (without '\n' / '\r\n'); empty lines skipped
    bool failed() const noexcept { return failed_; }

private:
    std::size_t max_;
    std::string buf_;
    std::size_t scanned_ = 0;
    bool failed_ = false;
};

}  // namespace rws::seamless
