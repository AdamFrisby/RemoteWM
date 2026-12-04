// Seamless agent wire protocol (ADR 0009): newline-delimited JSON, one object per line, UTF-8; protocol v2
// adds a negotiated binary frame channel (frame_codec.h), stream tiers and input injection.
//
//   agent -> controller
//     {"type":"hello","version":1,"max_version":2,"agent":"rws-seamless-agent/0.2","mode":"region_carved",
//      "caps":["window_list","focus",...,"per_window_pixels","input","cursor"],"desktop":{"w":1920,"h":1080}}
//       The hello line is always sent in v1 form ("version":1) so v1 controllers keep working; "max_version"
//       and the extra caps OFFER v2. Nothing of v2 happens until the controller asks for it (below).
//     {"type":"hello_ack","req":1,"version":2,"frames":true,"encoding":"zlib","input":true,"cursor":true}
//       After this line (and only if "frames" is true) binary messages may appear between JSON lines.
//     {"type":"hello",...,"mode":"unsupported","caps":[],"error":"busy","reason":"too many controllers (4)"}
//       REFUSAL: a hello that carries "error" means the agent will not serve this connection and closes it
//       right after this line (e.g. all kMaxControllers controller slots are taken). Never a silent hang.
//     {"type":"input_owner","input":true}
//       Input injection is exclusive: one controller owns it (hello_ack "input":true), further controllers are
//       observers ("input":false plus a "reason"). When the owner disconnects the oldest observer that asked
//       for input is promoted and told so with this line (v1 clients skip unknown types).
//     {"type":"sync","seq":4}
//       Flow control of the frame channel: sent after each batch of frames. The controller answers
//       {"type":"sync_ack","req":4} once everything before it has been processed; the agent keeps at most
//       kMaxUnackedSyncs batches in flight, so a slow link delays frames instead of queueing them.
//     {"type":"snapshot","seq":7,"desktop":{"w":..,"h":..},"windows":[<window>...]}
//     {"type":"window_added","seq":8,"window":<window>}   {"type":"window_changed","seq":9,"window":<window>}
//     {"type":"window_removed","seq":10,"id":123}
//     {"type":"result","req":5,"ok":true}                 {"type":"result","req":6,"ok":false,"error":"not_found"}
//   controller -> agent
//     {"type":"focus"|"raise"|"close"|"minimise","req":5,"id":123}
//     {"type":"move_resize","req":6,"id":123,"x":10,"y":20,"w":800,"h":600}     {"type":"snapshot","req":7}
//   controller -> agent, v2 (an agent that does not know them answers "bad_request" and stays in v1)
//     {"type":"hello","req":1,"version":2,"frames":true,"input":true,"encodings":["zlib","raw"]}
//     {"type":"set_tier","req":8,"id":123,"tier":"auto"|"interactive"|"visible"|"background"|"paused"}
//     {"type":"refresh","req":0,"id":123}      resend the whole window (keyframe) on its next update
//     {"type":"pointer","req":0,"id":123,"action":"move"|"down"|"up"|"wheel","x":10,"y":20,"button":1,
//      "dx":0,"dy":-1}         x,y are WINDOW-LOCAL client-area pixels; "req":0 = no result wanted
//     {"type":"key","req":9,"id":123,"keysym":97,"down":true,"mods":0,"code":38}
//       X11 keysym of the character/key the user produced (keysym is authoritative for character keys: the agent
//       synthesizes Shift/AltGr itself). mods = KeyModifier bits the controller reports as held; "code" (optional)
//       is the controller's physical key identity and pairs a release with its press even when the keysym
//       differs (Shift released before the key).
//       set_tier / refresh / pointer / key are refused with "hello_required" before the controller's hello and with
//       "unsupported" when the agent lacks the extension. The agent logs input requests as metadata only
//       (window id, counts), never keysyms.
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
#include "rws/seamless/frame_codec.h"
#include "rws/seamless/types.h"

namespace rws::seamless {

inline constexpr int kProtocolVersion = 1;     // version of the agent's hello line (always 1, see above)
inline constexpr int kProtocolVersionMax = 2;  // highest version this library speaks (controller hello)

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
    std::int32_t maxWheelSteps = 32;
};

struct Hello {
    int version = kProtocolVersion;
    std::string agent;
    SeamlessMode mode = SeamlessMode::Unsupported;
    std::vector<std::string> caps;
    std::int32_t desktopWidth = 0, desktopHeight = 0;
    int maxVersion = kProtocolVersion;  // "max_version"; >= 2 offers the v2 controller hello
    // Refusal (see above): non-empty `error` token ("busy") + human-readable reason; the agent then hangs up.
    std::string error{}, reason{};
};
// The agent serves at most this many controllers at once (independent streams; one of them owns input).
inline constexpr std::size_t kMaxControllers = 4;
// Unsolicited: this connection gained (or lost) the exclusive right to inject input.
struct InputOwner { bool input = false; std::string reason{}; };
// Agent's answer to the controller's v2 hello: what is actually switched on for this connection.
struct HelloAck {
    std::uint64_t req = 0;
    int version = kProtocolVersionMax;
    bool frames = false;  // binary frame channel is on from the next byte
    PixelEncoding encoding = PixelEncoding::Raw;
    bool input = false;   // pointer / key requests are honoured
    bool cursor = false;  // cursor shape messages are sent on the frame channel
    std::string reason;   // human-readable, when something that was asked for is not available
};
struct Sync { std::uint64_t seq = 0; };
inline constexpr std::uint64_t kMaxUnackedSyncs = 3;
struct WindowAdded { std::uint64_t seq = 0; RemoteWindow window; };
struct WindowChanged { std::uint64_t seq = 0; RemoteWindow window; };
struct WindowRemoved { std::uint64_t seq = 0; RemoteWindowId id = 0; };
struct RequestResult { std::uint64_t req = 0; bool ok = false; std::string error; };

using AgentMessage = std::variant<Hello, DesktopSnapshot, WindowAdded, WindowChanged, WindowRemoved, RequestResult, HelloAck, Sync, InputOwner>;

// Per-window update-rate tier of the frame stream. The agent never exceeds the tier's rate and always sends
// the latest contents (damage accumulates while a window waits; nothing is queued).
enum class StreamTier : std::uint8_t {
    Auto,         // agent decides: focused window and popups 30 fps, everything else 5 fps
    Interactive,  // up to 60 fps
    Visible,      // up to 15 fps
    Background,   // up to 2 fps
    Paused,       // no updates until the tier changes
};
// Raising a window from Paused to any streaming tier makes the agent send a full keyframe next (so a window
// that produces no damage is never left blank); so does a controller hello and every new generation.
const char* toString(StreamTier) noexcept;
std::optional<StreamTier> streamTierFromString(std::string_view) noexcept;
std::uint32_t maxFramesPerSecond(StreamTier tier, bool focusedOrPopup) noexcept;

enum KeyModifier : std::uint32_t { kModShift = 1u << 0, kModControl = 1u << 1, kModAlt = 1u << 2, kModSuper = 1u << 3 };

struct PointerInput {
    enum class Action : std::uint8_t { Move, ButtonDown, ButtonUp, Wheel } action = Action::Move;
    std::int32_t x = 0, y = 0;            // window-local client-area pixels
    std::uint8_t button = 0;              // ButtonDown/Up: 1 left, 2 middle, 3 right, 8 back, 9 forward
    std::int32_t wheelX = 0, wheelY = 0;  // Wheel: steps, positive = right / down
    bool operator==(const PointerInput&) const = default;
};
struct KeyInput {
    constexpr KeyInput() = default;
    constexpr KeyInput(std::uint32_t keysym_, bool down_, std::uint32_t modifiers_ = 0, std::uint32_t code_ = 0)
        : keysym(keysym_), down(down_), modifiers(modifiers_), code(code_) {}
    std::uint32_t keysym = 0;     // X11 keysym (Latin-1 code points, 0xffXX function keys, 0x01000000+U for Unicode)
    bool down = true;
    // KeyModifier bits the controller reports as held for this key-down. Control/Alt/Super are held around the
    // press when not already down. Shift is decided by the keysym for character keys ('>' gets Shift, 'a' does
    // not, whatever this says) and honoured for other keys (Shift+Tab, Shift+Left).
    std::uint32_t modifiers = 0;
    // Optional physical key identity chosen by the controller (scancode / native keycode, 0 = none). A key-up
    // with the same code releases what the key-down with that code pressed, whatever its keysym is by then.
    std::uint32_t code = 0;
    bool operator==(const KeyInput&) const = default;
};
struct ControllerHello {
    int version = kProtocolVersionMax;
    bool frames = false;
    bool input = false;
    std::vector<PixelEncoding> encodings;  // accepted, in order of preference
    bool operator==(const ControllerHello&) const = default;
};

struct Request {
    enum class Kind { Focus, Raise, Close, MoveResize, Minimise, Snapshot, Hello, SetTier, Pointer, Key, Refresh, SyncAck } kind = Kind::Focus;
    std::uint64_t req = 0;  // SyncAck: the acknowledged sync seq
    RemoteWindowId window = 0;
    Rect rect;  // MoveResize only: requested client rect in remote px
    StreamTier tier = StreamTier::Auto;  // SetTier
    PointerInput pointer{};              // Pointer
    KeyInput key{};                      // Key
    ControllerHello hello{};             // Hello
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
std::string encode(const HelloAck&);
std::string encode(const Sync&);
std::string encode(const InputOwner&);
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
