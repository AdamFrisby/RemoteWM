// RemoteApp (RAIL, MS-RDPERP) logic of the RDP engine, free of FreeRDP and Qt so it is unit-tested with fake
// orders (ADR 0011 decision 2). The engine translates FreeRDP's window orders into RailWindowOrder and feeds them
// to RailWindowTracker; the tracker decides what each server window means for RemoteWM (top-level window, dialog,
// menu / tooltip popup, hidden helper) and keeps everything bounded: the server is hostile input (§32.5).
#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "remotewm/base/result.h"
#include "remotewm/rdp/types.h"

namespace remotewm::rdp {

// ---- limits on what one server may make us track ----
inline constexpr std::size_t kMaxRailWindows = 512;
inline constexpr std::size_t kMaxRailRects = 256;         // window / visibility rects per order
inline constexpr std::size_t kMaxRailTitleBytes = 512;    // UTF-8, after conversion
inline constexpr std::int32_t kRailCoordLimit = 32767;    // |x|, |y|, w, h
inline constexpr std::size_t kMaxRailProgramChars = 259;  // MAX_PATH - 1 (MS-RDPERP 2.2.2.3.1)
inline constexpr std::size_t kMaxRailArgumentsChars = 8000;
inline constexpr std::uint32_t kMaxRailIconDim = 64;

// What the profile asked for (protocol option `seamless`).
enum class RailMode { Off, Rail, Auto };
std::optional<RailMode> parseRailMode(std::string_view option);  // "rail" | "auto" | "off" | "" (= off)
const char* toString(RailMode m) noexcept;

enum class RailState { Off, Negotiating, Active, Refused };
const char* toString(RailState s) noexcept;

// ---- MS-RDPERP field flags / styles we interpret (values from the specification) ----
namespace rail {
inline constexpr std::uint32_t kFieldOwner = 0x00000002;
inline constexpr std::uint32_t kFieldTitle = 0x00000004;
inline constexpr std::uint32_t kFieldStyle = 0x00000008;
inline constexpr std::uint32_t kFieldShow = 0x00000010;
inline constexpr std::uint32_t kFieldWndRects = 0x00000100;
inline constexpr std::uint32_t kFieldVisibility = 0x00000200;
inline constexpr std::uint32_t kFieldWndSize = 0x00000400;
inline constexpr std::uint32_t kFieldWndOffset = 0x00000800;
inline constexpr std::uint32_t kFieldVisOffset = 0x00001000;
inline constexpr std::uint32_t kFieldClientAreaOffset = 0x00004000;
inline constexpr std::uint32_t kFieldClientAreaSize = 0x00010000;
inline constexpr std::uint32_t kFieldTaskbarButton = 0x00800000;
inline constexpr std::uint32_t kStateNew = 0x10000000;

inline constexpr std::uint32_t kShowHide = 0x00, kShowMinimized = 0x02, kShowMaximized = 0x03, kShow = 0x05;

inline constexpr std::uint32_t WS_POPUP_ = 0x80000000, WS_CHILD_ = 0x40000000, WS_MINIMIZE_ = 0x20000000,
                               WS_VISIBLE_ = 0x10000000, WS_DISABLED_ = 0x08000000, WS_MAXIMIZE_ = 0x01000000,
                               WS_CAPTION_ = 0x00C00000, WS_SYSMENU_ = 0x00080000, WS_THICKFRAME_ = 0x00040000,
                               WS_MINIMIZEBOX_ = 0x00020000, WS_MAXIMIZEBOX_ = 0x00010000;
inline constexpr std::uint32_t WS_EX_DLGMODALFRAME_ = 0x00000001, WS_EX_TOPMOST_ = 0x00000008,
                               WS_EX_TOOLWINDOW_ = 0x00000080, WS_EX_APPWINDOW_ = 0x00040000,
                               WS_EX_NOACTIVATE_ = 0x08000000;

// Client System Command PDU (MS-RDPERP 2.2.2.6.1)
inline constexpr std::uint16_t SC_SIZE_ = 0xF000, SC_MOVE_ = 0xF010, SC_MINIMIZE_ = 0xF020, SC_MAXIMIZE_ = 0xF030,
                               SC_CLOSE_ = 0xF060, SC_KEYMENU_ = 0xF100, SC_RESTORE_ = 0xF120, SC_DEFAULT_ = 0xF160;

// Execute Result (MS-RDPERP 2.2.2.8.1)
inline constexpr std::uint16_t kExecOk = 0x0000, kExecHookNotLoaded = 0x0001, kExecDecodeFailed = 0x0002,
                               kExecNotInAllowList = 0x0003, kExecFileNotFound = 0x0005, kExecFail = 0x0006,
                               kExecSessionLocked = 0x0007;
}  // namespace rail

// One Window Information order (create or update), FreeRDP-free. Only the fields named in `fieldFlags` are
// meaningful (an update carries just what changed). Strings are already UTF-8.
struct RailWindowOrder {
    std::uint32_t windowId = 0;
    std::uint32_t fieldFlags = 0;
    bool isNew = false;
    std::uint32_t ownerWindowId = 0;
    std::uint32_t style = 0, extendedStyle = 0;
    std::uint32_t showState = 0;
    std::string title;
    std::int32_t clientOffsetX = 0, clientOffsetY = 0;
    std::uint32_t clientAreaWidth = 0, clientAreaHeight = 0;
    std::int32_t windowOffsetX = 0, windowOffsetY = 0;
    std::uint32_t windowWidth = 0, windowHeight = 0;
    std::vector<Rect> windowRects;  // relative to the window offset
    std::int32_t visibleOffsetX = 0, visibleOffsetY = 0;
    std::vector<Rect> visibilityRects;  // relative to the visible offset
    std::uint8_t taskbarButton = 0;
};

// What RemoteWM makes of a server window.
enum class RailRole {
    TopLevel,  // an application window: a framed RemoteWindow
    Dialog,    // owned window with a caption: a transient of its owner
    Popup,     // menu, tooltip, drop-down, owned borderless window: drawn relative to its owner, never framed
    Hidden,    // not shown (hidden, child window, zero size, never visible yet)
};
const char* toString(RailRole r) noexcept;

struct RailWindow {
    std::uint32_t id = 0;
    std::uint32_t owner = 0;
    std::uint32_t style = 0, exStyle = 0, showState = rail::kShowHide;
    std::string title;
    Rect window;                    // window rectangle in desktop pixels (includes Windows' invisible resize borders)
    Rect client;                    // client area in desktop pixels (0x0 = unknown)
    Rect visible;                   // what is really drawn: bounds of the window / visibility region, inside `window`
    std::vector<Rect> windowRects;  // shape, relative to the window offset
    std::int32_t visibleOffsetX = 0, visibleOffsetY = 0;
    std::vector<Rect> visibilityRects;  // relative to visibleOffset
    // min/max from the Server Min Max Info PDU (0 = unknown)
    std::int32_t minTrackW = 0, minTrackH = 0, maxTrackW = 0, maxTrackH = 0;
    std::uint32_t iconSerial = 0;
    std::string appId;         // Get Application ID response: AppUserModelID or the executable path
    bool seenVisible = false;  // shown at least once
};

// The RemoteWindow RemoteWM reports for a tracked server window (only for roles other than Hidden).
struct RailWindowView {
    std::uint32_t id = 0;
    RailRole role = RailRole::Hidden;
    std::string title;
    Rect rect;                       // visible bounds, desktop pixels: the crop of the session surface
    std::uint32_t parent = 0;        // popups: the owner (0 = none known)
    std::uint32_t transientFor = 0;  // dialogs: the owner
    bool modal = false;              // dialog whose owner is disabled
    bool focused = false, minimized = false, maximized = false, resizable = false, topmost = false;
    std::uint32_t z = 0;                                  // 0 = topmost (server z-order)
    std::int32_t minW = 0, minH = 0, maxW = 0, maxH = 0;  // content (visible) size limits; 0 = unknown
    std::uint32_t iconSerial = 0;
    std::string appId;
    bool operator==(const RailWindowView&) const = default;
};

enum class RailChangeKind { Added, Changed, Removed };
struct RailChange {
    RailChangeKind kind = RailChangeKind::Added;
    RailWindowView view;  // Removed: only view.id is meaningful
};

class RailWindowTracker {
public:
    // Applies a create / update order. Returns what RemoteWM must report (possibly several: an owner's style change can
    // make a dialog modal). Orders for unknown windows without the "new" flag are treated as creates (servers do
    // not always resend NEW after a reconnect); orders beyond kMaxRailWindows are dropped.
    std::vector<RailChange> apply(const RailWindowOrder& order);
    std::vector<RailChange> remove(std::uint32_t windowId);
    // Monitored Desktop order: active window and z-order (topmost first; ids we do not know are ignored).
    std::vector<RailChange> setDesktop(std::optional<std::uint32_t> active, const std::vector<std::uint32_t>* zorder);
    std::vector<RailChange> setMinMax(std::uint32_t windowId, std::int32_t minW, std::int32_t minH, std::int32_t maxW,
                                      std::int32_t maxH);
    std::vector<RailChange> setIconSerial(std::uint32_t windowId, std::uint32_t serial);
    std::vector<RailChange> setAppId(std::uint32_t windowId, std::string_view appId);  // bounded, cleaned
    std::vector<RailChange> clear();  // every reported window goes away (disconnect, RAIL channel closed)

    const RailWindow* find(std::uint32_t id) const;
    std::optional<RailWindowView> view(std::uint32_t id) const;  // nullopt for unknown or Hidden windows
    std::size_t size() const { return windows_.size(); }
    std::uint32_t active() const { return active_; }
    std::size_t droppedOrders() const { return dropped_; }

    static RailRole roleOf(const RailWindow& w, const RailWindow* owner);

    // The window rectangle to send in a Client Window Move PDU so the VISIBLE part ends up at `visibleRect`
    // (desktop pixels): Windows' invisible borders are added back. nullopt for unknown windows.
    std::optional<Rect> windowRectForVisible(std::uint32_t id, const Rect& visibleRect) const;

private:
    std::vector<RailChange> diff(const std::map<std::uint32_t, std::optional<RailWindowView>>& before) const;
    std::map<std::uint32_t, std::optional<RailWindowView>> snapshot() const;
    RailWindowView makeView(const RailWindow& w) const;
    static void recompute(RailWindow& w);

    std::map<std::uint32_t, RailWindow> windows_;
    std::vector<std::uint32_t> zorder_;  // topmost first
    std::uint32_t active_ = 0;
    std::size_t dropped_ = 0;
};

// ---- Client Execute (MS-RDPERP 2.2.2.3.1) ----
struct RailExec {
    std::string program;  // "||alias" or a path
    std::string workingDir;
    std::string arguments;  // one Windows command line
};
// Rejects what the server would mis-parse or what could smuggle more than one program: empty / too long fields,
// control characters, NUL; an alias must be "||" + [A-Za-z0-9 _.-]{1,64}.
Status validateRailExec(const RailExec& exec);
// Quotes arguments into ONE Windows command line exactly as CommandLineToArgvW / the MSVC runtime split it back
// (backslash doubling before quotes, quotes escaped, arguments with spaces / tabs / quotes or empty ones quoted).
std::string windowsCommandLine(std::span<const std::string> args);
// "notepad" for "C:\\Windows\\System32\\notepad.exe", "Microsoft.WindowsCalculator" for an AppUserModelID
// "Microsoft.WindowsCalculator_8wekyb3d8bbwe!App": a short, stable application key ("" when nothing usable).
std::string railAppKey(std::string_view appIdOrPath);
// Human-readable reason for an Execute Result code.
std::string railExecResultText(std::uint16_t execResult, std::uint32_t rawResult);

// ---- icons (MS-RDPERP 2.2.1.2.3 TS_ICON_INFO) ----
// Converts an icon (bpp 1/4/8/16/24/32 colour bitmap, bottom-up rows, optional AND mask, optional colour table) to
// straight-alpha BGRA rows top to bottom. Every length is checked against the dimensions; nothing larger than
// kMaxRailIconDim per side is accepted.
struct RailIconBits {
    std::uint32_t bpp = 0, width = 0, height = 0;
    std::span<const std::uint8_t> colorTable, bitsMask, bitsColor;
};
Result<std::vector<std::uint8_t>> railIconToBgra(const RailIconBits& icon);

}  // namespace remotewm::rdp
