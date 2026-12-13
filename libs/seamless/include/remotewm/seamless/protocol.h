// Seamless agent wire protocol (ADR 0009): newline-delimited JSON, one object per line, UTF-8; protocol v2
// adds a negotiated binary frame channel (frame_codec.h), stream tiers and input injection; protocol v3
// (ADR 0010, specified in full further down) adds client identity, multi-client input, presence and focus
// ownership, extended window metadata, icons, window-state requests, an app catalogue and host statistics.
//
//   agent -> controller
//     {"type":"hello","version":1,"max_version":3,"agent":"remotewm-seamless-agent/0.4","mode":"region_carved",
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
// ---------------------------------------------------------------------------------------------------------
// PROTOCOL v3 (ADR 0010, desktop mode) - additive over v2. This comment is the wire spec of record.
//
// Negotiation. A v3 agent's hello line still says "version":1 and carries "max_version":3 plus the caps
// "multi_input","presence","window_meta","icons","apps","stats". A controller asks for v3 with
//     {"type":"hello","req":1,"version":3,"frames":true,"input":true,"encodings":["zlib","raw"],
//      "client":{"id":"<1..64 chars of [A-Za-z0-9._-]>","name":"laptop","color":"#rrggbb"}}
//   "client" is REQUIRED for version >= 3 (a v3 hello without a valid one is a bad request) and ignored for
//   version 2. The agent answers {"type":"hello_ack","req":1,"version":3,...} ("version" = min(asked, 3)) and
//   then, in this order: a `presence` line, a full `snapshot` in v3 form (the snapshot that preceded the hello
//   was in v2 form), and a `focus_owner` line. Nothing of v3 is sent to, or accepted from, a connection whose
//   hello_ack said version < 3: v1/v2 controllers see exactly the v2 wire.
//   v3 requests answer "hello_required" before the hello, "unsupported_version" on a v2 connection.
//
// Input (v3). Input is not exclusive for v3 controllers: every v3 controller that asked for input gets
//   hello_ack "input":true and may send pointer/key. `input_owner` and exclusive ownership remain only among
//   v2 controllers (a v2 owner and v3 controllers inject side by side). The agent serialises all injection
//   into the one X session: it focuses/raises the addressed window first, and when the injecting client
//   changes it first releases every key (modifiers last) and button the previous client still holds, so no
//   modifier leaks from one client's typing into another's. A key-up from a client that is no longer the
//   injecting client is answered ok and ignored. A pointer move/wheel while ANOTHER client holds a button down
//   is refused with "pointer_busy" (the drag in progress wins); a button-down takes the pointer over.
//
//   agent -> controller (v3 connections only)
//     {"type":"presence","clients":[{"id":"..","name":"..","color":"#rrggbb","input":true,"self":true},...]}
//       Every v3 controller connected right now (at most kMaxControllers), sent to all of them whenever one
//       joins or leaves. "self" marks the receiving connection. v1/v2 controllers are not listed.
//     {"type":"focus_owner","id":123,"client":"<client id>"}
//       Sent whenever the remote keyboard focus moves to another window or its owning client changes.
//       "id":0 = no window has the focus. "client" is the client whose focus / pointer button-down / key-down
//       request caused the window to be focused (also when it re-asserts focus on the already focused
//       window), "" when the focus changed on the endpoint itself or through a v1/v2 controller.
//     <window> gains (each key is OMITTED when it has its default: "" / 0 / false / [0,0]):
//       "class":"firefox","instance":"Navigator"   WM_CLASS ("app" stays and equals "class")
//       "role":"browser"                           WM_WINDOW_ROLE
//       "transient_for":123                        WM_TRANSIENT_FOR window (0 / absent = none)
//       "modal":true,"urgent":true                 also present as "modal" / "urgent" in "state"
//       "min":[w,h],"max":[w,h],"inc":[w,h],"base":[w,h]   WM_NORMAL_HINTS, client-area px ("base" is an
//                                                  addition to the ADR sketch: resize increments count from it)
//       "icon":17                                  icon serial: changes when the icon changes, 0 = no icon
//       "desktop_file":"firefox.desktop"           best effort
//       "focus_client":"<client id>"               client that last focused this window (see focus_owner);
//                                                  kept while the window is unfocused, "" once the endpoint
//                                                  itself focuses it or that client disconnects
//       "state" may contain "maximised" for a window the AGENT maximised without the WM (see maximise).
//     {"type":"icon","req":7,"id":123,"serial":17,"w":48,"h":48,"format":"argb32","data":"<base64>"}
//       Answer to get_icon, followed by the usual {"type":"result","req":7,"ok":true}. The image is the
//       _NET_WM_ICON entry nearest to 48 px (smallest one >= 48, else the largest), box-filtered down to at most
//       64x64. "data" is w*h*4 bytes, rows top to bottom, each pixel B,G,R,A (little-endian 0xAARRGGBB,
//       NOT premultiplied). A window without an icon answers result "no_icon" and no icon line.
//     {"type":"apps","req":9,"more":true,"apps":[{"id":"firefox.desktop","name":"Firefox",
//        "generic":"Web Browser","comment":"..","categories":["Network"],
//        "icon":"<base64>","icon_format":"png"|"argb32","icon_w":48,"icon_h":48}]}
//       Answer to list_apps. DEVIATION from the ADR sketch: the catalogue is PAGED - several `apps` lines with
//       the same req, every one but the last carrying "more":true, each line well under the message size cap;
//       the {"type":"result"} line follows the last page. "icon" is optional. For "png" it is a complete PNG
//       file no larger than 64x64 px (icon_w/icon_h repeat its IHDR size); for "argb32" it is icon_w*icon_h*4
//       bytes in the pixel format of `icon`. At most Limits::maxApps entries in total.
//     {"type":"stats","load":[0.42,0.30,0.25],"cpus":16,"cpu_pct":7.5,"mem_total":..,"mem_available":..,
//      "swap_total":..,"swap_free":..,"uptime_s":..,"hostname":"..","windows":12}
//       Memory in bytes; cpu_pct is the busy share (0..100) of all CPUs since the previous stats line of this
//       connection (since the subscription for the first one); "windows" counts managed top-level windows.
//   controller -> agent (v3 connections only)
//     {"type":"maximise","req":5,"id":123,"w":2560,"h":1380}
//       w,h = the requesting client's work area (optional; absent/0 = "as large as the endpoint allows").
//       When the WM implements _NET_WM_STATE maximisation AND the size the WM would give the window fits the
//       work area (or none was given) the WM maximises it. Otherwise the agent itself resizes the window to
//       min(work area, endpoint work area) (size hints honoured), moves it to the endpoint work area's origin
//       so that all of it stays clickable, and reports "maximised" in the window state until a restore, a
//       resize / move_resize request, or the window's size changing by other means.
//     {"type":"restore","req":5,"id":123}        undo maximise: back to the pre-maximise size. No-op (ok) otherwise.
//     {"type":"fullscreen"|"unfullscreen","req":5,"id":123}      _NET_WM_STATE_FULLSCREEN; "unsupported" without it
//     {"type":"resize","req":6,"id":123,"w":800,"h":600}
//       Client-area size only; the agent applies the size hints (constrainSize) and never moves the window,
//       except to pull it back inside the desktop when it would otherwise hang off-screen (where pointer
//       input cannot reach). Clears a maximised state. The effect shows up as window_changed for everybody.
//     {"type":"get_icon","req":7,"id":123}
//     {"type":"list_apps","req":9}
//     {"type":"launch","req":10,"app":"firefox.desktop"}
//       Starts a catalogue entry BY ID ONLY: the id must be one the catalogue lists ("unknown_app" otherwise;
//       ids are never turned into paths). The entry's Exec line is split per the Desktop Entry spec, field
//       codes are stripped, and the program is exec'd directly (no shell) as the agent's user in its own
//       session (setsid). Errors: "unknown_app", "exec_failed". The agent logs the app id only.
//     {"type":"subscribe_stats","req":11,"interval_ms":2000}
//       Periodic `stats` lines for this connection; one is sent right away. 0 = stop; otherwise clamped to
//       [1000, 3600000].
//
// ---------------------------------------------------------------------------------------------------------
// PROTOCOL v4 (ADR 0012, file drag and drop) - additive over v3. This comment is the wire spec of record.
//
// Negotiation. A v4 agent's hello still says "version":1 and carries "max_version":4 plus the caps
//   "transfer"     transfers (binary sub-protocol below) on a connection that asks for them
//   "drop_inject"  `drop`: inject a native drop of a transfer into a window
//   "drag_out"     `drag_out` / `drag_out_end`: catch a drag that leaves a remote window
//   "lazy_tree"    the agent can expose a NOT yet complete incoming transfer as a lazy read-only tree (Linux:
//                  FUSE), so `drop` works before hydration finished. Absent: a drop waits until staged.
// A controller asks for v4 with a v3 hello ("client" REQUIRED) whose "version" is 4, plus optionally
//     "transfer":true           this connection will carry transfer messages
//     "role":"transfer"         a DEDICATED TRANSFER CONNECTION (see below); implies "transfer":true
//   The agent answers hello_ack "version":4 and, when granted, "transfer":true and "lazy":true (lazy tree
//   available). Everything else of v3 is unchanged; v1-v3 controllers see exactly the v3 wire.
//
// TRANSPORT CHOICE (ADR 0012 "never starve frames or input"). Transfer bytes do NOT share the controller's
//   window connection. The controller opens a second connection to the same agent endpoint and sends, as its
//   FIRST line and without waiting for the agent's hello, a hello with "role":"transfer". That connection then
//   carries only transfer traffic: the agent never sends it window diffs, frames, presence or stats, and it does
//   not occupy one of the kMaxControllers controller slots (it is greeted even when they are all taken; at most
//   kMaxTransferConnections exist). The two TCP/unix streams are flow-controlled independently by the kernel, and
//   inside the transfer connection the receiver bounds the outstanding bytes (window) and serves on-demand reads
//   before background prefetch. An agent reached over stdio (one stream only) also accepts "transfer":true on
//   the main v4 connection; it then interleaves transfer messages with frames, sending a transfer message only
//   while that connection's output buffer is empty (frames and control lines go first).
//
// Transfer messages are binary messages on the connection's byte stream (frame_codec.h header, both
//   directions once hello_ack said "transfer":true):
//     0xF5 'W' type=3 0x00 payloadLength:u32le payload
//   payload = one remotewm::transfer message (remotewm/transfer/messages.h: Offer, Accept, ReadRequest, Data,
//   ReadFailed, DigestRequest, DigestReply, Complete, Cancel, Pull), capped at remotewm::transfer::maxMessageBytes().
//   The model is RECEIVER-DRIVEN: the side that has the files sends Offer (manifest); the receiver requests byte
//   ranges (priority demand | background); demand reads (a lazy-tree read blocked in an application) jump the
//   queue; background hydration always runs to completion; each complete file is verified by SHA-256 (Digest);
//   Complete tells the sender it may close its file descriptors; Cancel ends a transfer from either side (the
//   receiver deletes the staged data). Transfer ids are 128-bit random (32 hex digits) and global to the agent:
//   a transfer outlives the connection it started on (reconnect: the controller re-sends its Offer and the
//   receiver re-requests what was lost; while no transfer connection is up, blocked lazy reads fail with EIO,
//   never wrong bytes).
//   controller -> agent transfer (drop INTO a remote window): controller = sender, agent = receiver; the agent
//     stages into ~/.cache/remotewm-host/drops/<id>/files (0700 root; names sanitised; exec bits cleared).
//     An Offer with the speculative flag (hover before a drop) only prefetches small files up to a budget; a
//     `drop` of that transfer commits it, a Cancel deletes it.
//   agent -> controller transfer (drag OUT of a remote window): agent = sender (serving only the files the
//     drag source listed, from descriptors opened when the drag was caught), controller = receiver; the
//     controller starts it with Pull{id} after `drag_source` and receives the agent's Offer.
//
//   controller -> agent (main v4 connection)
//     {"type":"drop","req":5,"id":123,"x":10,"y":20,"transfer":"<32 hex>","actions":["copy","move","link"]}
//       Injects a native drop of the transfer's top-level items into window `id` at window-local x,y. "actions"
//       are what the local drag source allows; the agent always performs (and asks the target for) a COPY.
//       X11: the agent becomes an XDND source (XdndAware check on the deepest window under the point, XDND
//       versions 3-5, synthetic pointer via XTEST, XdndSelection answering text/uri-list, x-special/gnome-copied-
//       files, text/plain and UTF8_STRING with file:// URIs / paths). With lazy_tree the drop happens at once on
//       the lazily hydrated tree; otherwise the result is sent when the transfer is staged and the drop done.
//       The transfer's Offer travels on the transfer connection and may arrive after this request: the agent
//       waits up to 5 s for it before answering "unknown_transfer".
//       Result errors: "unknown_transfer", "not_found" (window), "not_viewable", "no_drop_target" (nothing
//       XdndAware there), "refused" (target declined), "timeout", "busy" (another drag/drop in progress),
//       "transfer_failed", "unsupported".
//     {"type":"drag_out","req":6,"id":123,"x":-3,"y":40,"buttons":1}
//       The controller's pointer left window `id` at window-local x,y (may be outside the window) while
//       `buttons` (bit0 = left, bit1 = middle, bit2 = right) were held - i.e. a remote drag may be in progress.
//       The agent places an invisible XdndAware window under the remote pointer, accepts the drag (copy),
//       reads text/uri-list, keeps only local file:// URIs (others are refused), builds a manifest (symlinks
//       skipped) and answers with `drag_source` + result ok, or result "no_drag" (no drag arrived within
//       ~1 s), "not_files" (the drag carries no local files), "busy", "too_large" (limits).
//     {"type":"drag_out_end","req":7,"transfer":"<32 hex>","drop":true}
//       Ends the remote drag: drop=true releases the button over the invisible window (the source sees a
//       successful COPY: it must not delete anything), false makes the target decline first (the source sees a
//       cancelled drag). The transfer itself goes on until the controller cancels or completes it.
//   agent -> controller (main v4 connection)
//     {"type":"drag_source","req":6,"transfer":"<32 hex>","files":3,"bytes":12345}
//       Answer to drag_out (followed by the result). Pull the content on the transfer connection.
//
// There is deliberately NO kill/terminate request. Everything the agent sends is remote input: parsing is
// strict and bounded (Limits); any violation is ErrorCode::ProtocolError / ResourceExhausted and the
// caller should drop the agent connection.
#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "remotewm/base/result.h"
#include "remotewm/seamless/capabilities.h"
#include "remotewm/seamless/frame_codec.h"
#include "remotewm/seamless/types.h"

namespace remotewm::seamless {

inline constexpr int kProtocolVersion = 1;     // version of the agent's hello line (always 1, see above)
inline constexpr int kProtocolVersionMax = 4;  // highest version this library speaks (controller hello)

struct Limits {
    std::size_t maxMessageBytes = 1u << 20;
    std::size_t maxWindows = 512;
    std::size_t maxTitleBytes = 512;
    std::size_t maxAppIdBytes = 128;
    std::size_t maxAgentBytes = 128;
    std::size_t maxCaps = 32;
    std::size_t maxCapBytes = 48;
    int maxDepth = 5;
    std::int32_t maxCoordinate = 65535;  // |x|,|y| bound
    std::int32_t maxDimension = 32767;   // w,h bound (also desktop size)
    std::int32_t maxFrameExtent = 1024;
    std::int32_t maxWheelSteps = 32;
    // --- protocol v3 ---
    std::size_t maxClients = 16;        // presence entries
    std::size_t maxClientIdBytes = 64;  // [A-Za-z0-9._-]+
    std::size_t maxClientNameBytes = 64;
    std::size_t maxRoleBytes = 128;
    std::size_t maxDesktopIdBytes = 255;  // desktop entry id ("org.foo.Bar.desktop")
    std::int32_t maxIconExtent = 64;      // icon width / height
    std::size_t maxPngIconBytes = 48 * 1024;
    std::size_t maxApps = 1024;  // whole catalogue (all pages)
    std::size_t maxAppsPerMessage = 256;
    std::size_t maxAppNameBytes = 128;  // name, generic name
    std::size_t maxAppCommentBytes = 256;
    std::size_t maxAppCategories = 16;
    std::size_t maxAppCategoryBytes = 48;
    std::size_t maxHostnameBytes = 255;
    // --- protocol v4 ---
    std::uint64_t maxDragFiles = 10000;  // drag_source "files"
};

struct Hello {
    int version = kProtocolVersion;
    std::string agent;
    SeamlessMode mode = SeamlessMode::Unsupported;
    std::vector<std::string> caps;
    std::int32_t desktopWidth = 0, desktopHeight = 0;
    int maxVersion = kProtocolVersion;  // "max_version"; >= 2 offers the v2 controller hello, >= 3 the v3 one
    // Refusal (see above): non-empty `error` token ("busy") + human-readable reason; the agent then hangs up.
    std::string error{}, reason{};
};
// The agent serves at most this many controllers at once (independent streams; one of them owns input).
inline constexpr std::size_t kMaxControllers = 4;
// Protocol v4: dedicated transfer connections ("role":"transfer") do not count against kMaxControllers.
inline constexpr std::size_t kMaxTransferConnections = 4;
// Unsolicited: this connection gained (or lost) the exclusive right to inject input.
struct InputOwner {
    bool input = false;
    std::string reason{};
};
// Agent's answer to the controller's v2 hello: what is actually switched on for this connection.
struct HelloAck {
    std::uint64_t req = 0;
    int version = 2;      // 2 or 3: what this connection speaks from now on (min of asked and supported)
    bool frames = false;  // binary frame channel is on from the next byte
    PixelEncoding encoding = PixelEncoding::Raw;
    bool input = false;   // pointer / key requests are honoured
    bool cursor = false;  // cursor shape messages are sent on the frame channel
    std::string reason;   // human-readable, when something that was asked for is not available
    // v4
    bool transfer = false;  // transfer binary messages may be sent on this connection (both directions)
    bool lazy = false;      // the agent can drop a not yet complete transfer (lazy tree)
};
struct Sync {
    std::uint64_t seq = 0;
};
inline constexpr std::uint64_t kMaxUnackedSyncs = 3;
struct WindowAdded {
    std::uint64_t seq = 0;
    RemoteWindow window;
};
struct WindowChanged {
    std::uint64_t seq = 0;
    RemoteWindow window;
};
struct WindowRemoved {
    std::uint64_t seq = 0;
    RemoteWindowId id = 0;
};
struct RequestResult {
    std::uint64_t req = 0;
    bool ok = false;
    std::string error;
};

// ---- Protocol v3 (see the spec above) ----------------------------------------------------------------------
// A controller's identity. id: 1..Limits::maxClientIdBytes of [A-Za-z0-9._-] (e.g. a UUID), stable per client
// installation; name: display name; color: "#rrggbb" (lower or upper case hex).
struct ClientIdentity {
    std::string id, name, color;
    bool operator==(const ClientIdentity&) const = default;
};
bool validClientId(std::string_view id, const Limits& limits = {}) noexcept;
bool validClientColor(std::string_view color) noexcept;  // exactly "#rrggbb"
// A desktop entry id as `launch` accepts it: 9..Limits::maxDesktopIdBytes printable ASCII characters without
// space, '/', '\\' or '"', not starting with '.', ending in ".desktop".
bool validDesktopId(std::string_view id, const Limits& limits = {}) noexcept;
struct ClientInfo {
    std::string id, name, color;
    bool input = false;  // this client may inject input
    bool self = false;   // this entry is the receiving connection
    bool operator==(const ClientInfo&) const = default;
};
struct Presence {
    std::vector<ClientInfo> clients;
};
// Remote keyboard focus: window (0 = none) and the client that caused it ("" = endpoint / unknown).
struct FocusOwner {
    RemoteWindowId id = 0;
    std::string client;
    bool operator==(const FocusOwner&) const = default;
};
// A window icon: w*h*4 bytes, rows top to bottom, pixels B,G,R,A (little-endian 0xAARRGGBB), not premultiplied.
struct WindowIcon {
    std::uint64_t req = 0;
    RemoteWindowId id = 0;
    std::uint32_t serial = 0;
    std::int32_t width = 0, height = 0;
    std::vector<std::uint8_t> argb;
    bool operator==(const WindowIcon&) const = default;
};
enum class IconFormat : std::uint8_t { None, Png, Argb32 };
struct AppEntry {
    std::string id;  // desktop entry id; the only thing `launch` accepts
    std::string name, genericName{}, comment{};
    std::vector<std::string> categories{};
    IconFormat iconFormat = IconFormat::None;
    std::int32_t iconWidth = 0, iconHeight = 0;
    std::vector<std::uint8_t> icon{};  // Png: a PNG file (<= 64x64); Argb32: iconWidth*iconHeight*4 bytes as WindowIcon
    bool operator==(const AppEntry&) const = default;
};
struct AppList {
    std::uint64_t req = 0;
    std::vector<AppEntry> apps;
    bool more = false;  // further pages with the same req follow
};
struct HostStats {
    double load1 = 0, load5 = 0, load15 = 0;
    std::uint32_t cpus = 0;
    double cpuPercent = 0;                                                      // 0..100, all CPUs
    std::uint64_t memTotal = 0, memAvailable = 0, swapTotal = 0, swapFree = 0;  // bytes
    std::uint64_t uptimeSeconds = 0;
    std::string hostname;
    std::uint32_t windows = 0;
    bool operator==(const HostStats&) const = default;
};
inline constexpr std::uint32_t kMinStatsIntervalMs = 1000, kMaxStatsIntervalMs = 3600 * 1000;

// ---- Protocol v4 (see the spec above) ----------------------------------------------------------------------
// Source actions of a drop (bitmask); the agent always performs a copy.
enum DropAction : std::uint8_t { kDropCopy = 1u << 0, kDropMove = 1u << 1, kDropLink = 1u << 2 };
// Transfer ids on the JSON wire: exactly 32 lowercase hex digits, not all zero.
bool validTransferId(std::string_view id) noexcept;
// Answer to drag_out: the remote drag carries these files; pull them on the transfer connection.
struct DragSource {
    std::uint64_t req = 0;
    std::string transfer;
    std::uint64_t files = 0, bytes = 0;
    bool operator==(const DragSource&) const = default;
};

using AgentMessage =
    std::variant<Hello, DesktopSnapshot, WindowAdded, WindowChanged, WindowRemoved, RequestResult, HelloAck, Sync,
                 InputOwner, Presence, FocusOwner, WindowIcon, AppList, HostStats, DragSource>;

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
    std::uint32_t keysym = 0;  // X11 keysym (Latin-1 code points, 0xffXX function keys, 0x01000000+U for Unicode)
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
    int version = 2;  // 3 requires `client` (see the v3 spec above)
    bool frames = false;
    bool input = false;
    std::vector<PixelEncoding> encodings;  // accepted, in order of preference
    ClientIdentity client{};               // version >= 3 only
    bool transfer = false;                 // version >= 4: carry transfer messages on this connection
    bool transferOnly = false;             // version >= 4: "role":"transfer" (dedicated transfer connection)
    bool operator==(const ControllerHello&) const = default;
};

enum class LaunchAppearance { Default, Light, Dark };

struct Request {
    enum class Kind {
        Focus,
        Raise,
        Close,
        MuteApp,
        UnmuteApp,
        SetAppVolume,
        MoveResize,
        Minimise,
        Snapshot,
        Hello,
        SetTier,
        Pointer,
        Key,
        Refresh,
        SyncAck,
        // v3
        Maximise,
        Restore,
        Fullscreen,
        Unfullscreen,
        Resize,
        GetIcon,
        ListApps,
        Launch,
        SubscribeStats,
        // v4
        Drop,
        DragOut,
        DragOutEnd,
    } kind = Kind::Focus;
    std::uint64_t req = 0;  // SyncAck: the acknowledged sync seq
    RemoteWindowId window = 0;
    // MoveResize: requested client rect in remote px. Resize: rect.w/h = size. Maximise: rect.w/h = the
    // requesting client's work area (0,0 = not given). x,y are unused (0) for Resize / Maximise.
    Rect rect;
    StreamTier tier = StreamTier::Auto;  // SetTier
    PointerInput pointer{};              // Pointer
    KeyInput key{};                      // Key
    ControllerHello hello{};             // Hello
    std::string app{};                   // Launch: desktop entry id
    LaunchAppearance appearance = LaunchAppearance::Default;
    std::uint32_t intervalMs = 0;        // SubscribeStats (0 = stop)
    // v4
    Point point{};                 // Drop / DragOut: window-local position
    std::string transfer{};        // Drop / DragOutEnd: transfer id (validTransferId)
    std::uint8_t dropActions = 0;  // Drop: DropAction bits the source allows (0 = copy)
    std::uint32_t buttons = 0;     // DragOut: held buttons, bit0 left, bit1 middle, bit2 right
    bool dropped = false;          // DragOutEnd: true = drop, false = cancel
    int volumePercent = -1;
    bool operator==(const Request&) const = default;
};
const char* toString(Request::Kind) noexcept;

// `line` is one message without the trailing newline.
Result<AgentMessage> parseAgentMessage(std::string_view line, const Limits& limits = {});
Result<Request> parseRequest(std::string_view line, const Limits& limits = {});

// Encoders return one line INCLUDING the trailing '\n'. Strings are truncated to the default caps on a
// UTF-8 boundary and invalid UTF-8 is replaced, so a well-behaved agent never trips the parser.
std::string encode(const Hello&);
// Window-carrying messages take the wire version of the receiving connection: with `version` < 3 the v3 window
// keys are left out (exactly the v2 wire). v3 keys with default values are always omitted.
std::string encode(const DesktopSnapshot&, int version = kProtocolVersionMax);
std::string encode(const WindowAdded&, int version = kProtocolVersionMax);
std::string encode(const WindowChanged&, int version = kProtocolVersionMax);
std::string encode(const WindowRemoved&);
std::string encode(const RequestResult&);
std::string encode(const HelloAck&);
std::string encode(const Sync&);
std::string encode(const InputOwner&);
std::string encode(const Presence&);
std::string encode(const FocusOwner&);
std::string encode(const WindowIcon&);
// One page. Entries are dropped from the end when the line would exceed Limits{}.maxMessageBytes; callers that
// page (the agent) keep lines far smaller than that.
std::string encode(const AppList&);
std::string encode(const HostStats&);
std::string encode(const DragSource&);
std::string encode(const Request&);
// v4: a transfer message (remotewm::transfer::encode output) as a complete binary message (header + payload).
std::string encodeTransferMessage(std::span<const std::uint8_t> payload);

// Standard base64 (RFC 4648, with padding). The decoder is strict: no whitespace, canonical padding, and
// ResourceExhausted when the decoded size would exceed `maxBytes`.
std::string base64Encode(std::span<const std::uint8_t> bytes);
Result<std::vector<std::uint8_t>> base64Decode(std::string_view text, std::size_t maxBytes);
// Width/height from the IHDR of a PNG file; nullopt when `bytes` does not start like a PNG.
std::optional<Size> pngDimensions(std::span<const std::uint8_t> bytes) noexcept;

// Removes C0/C1-style control bytes and Unicode bidi override/isolate controls from text that will be
// rendered in local chrome (title spoofing defence). Exposed for tests.
std::string sanitizeDisplayText(std::string_view utf8);

// Splits a byte stream into lines with a hard cap. After an error the framer stays failed.
class LineFramer {
public:
    explicit LineFramer(std::size_t maxLineBytes = Limits{}.maxMessageBytes) : max_(maxLineBytes) {}
    Status feed(std::string_view bytes);  // ResourceExhausted when a line exceeds the cap
    std::optional<std::string> next();    // next complete line (without '\n' / '\r\n'); empty lines skipped
    bool failed() const noexcept { return failed_; }

private:
    std::size_t max_;
    std::string buf_;
    std::size_t scanned_ = 0;
    bool failed_ = false;
};

}  // namespace remotewm::seamless
