// RdpEngine: RAII wrapper around one FreeRDP 3 client context running on its own thread
// (design §21.4, §25). One engine == one RDP connection; create a new engine to reconnect.
#pragma once
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "remotewm/base/result.h"
#include "remotewm/rdp/audio.h"
#include "remotewm/rdp/file_clip.h"
#include "remotewm/rdp/frame_sink.h"
#include "remotewm/rdp/rail.h"
#include "remotewm/rdp/types.h"

namespace remotewm::rdp {

// Clipboard files (ADR 0012), what happened to an offer made with setClipboardFiles().
enum class ClipFilesEvent {
    Announced,       // the server took the format list (paste may follow)
    AnnounceFailed,  // the server refused the format list
    ListRequested,   // a paste started: the server asked for the FileGroupDescriptorW
    Progress,        // FileContents served (bytes / reads / files read to their end)
    Replaced,        // the offer left the remote clipboard (new remote copy, another local offer, channel closed)
};

// Every callback is invoked on the engine thread (never concurrently, never after stop()
// returned). They must not throw and must not call RdpEngine::stop(). onCredentials and
// onCertificate may block (e.g. waiting for an IPC answer); stop() from another thread does
// not interrupt them, so implement your own cancellation there.
struct RdpCallbacks {
    std::function<void(ConnectionState, const std::optional<RdpError>&)> onState;
    // Called when FreeRDP asks for credentials. nullopt => cancel (ErrorCode::Cancelled).
    std::function<std::optional<Credentials>(const CredentialRequest&)> onCredentials;
    // Called for EVERY presented server certificate. The return value is only honoured when
    // info.pin == NoPin (trust-on-first-use). Match is always accepted, Mismatch is always
    // rejected (ErrorCode::IdentityMismatch). NoPin + Reject / no callback => PermissionDenied
    // ("unverified"), never IdentityMismatch.
    std::function<CertDecision(const CertificateInfo&)> onCertificate;
    std::function<void(const RdpCapabilities&)> onCapabilities;  // after connect and on change
    std::function<void(const PointerShape&)> onPointerShape;
    std::function<void(PointerMode)> onPointerMode;                           // Hidden / SystemDefault
    std::function<void(std::uint32_t x, std::uint32_t y)> onPointerPosition;  // server warp
    // ---- display ----
    std::function<void(const MonitorLayout&)> onMonitorLayout;  // after connect and whenever it changes
    // Once per display request that was actually sent to the server: applied, or timed out.
    std::function<void(const DisplayRequestResult&)> onDisplayRequestResult;
    // ---- clipboard: lazy in both directions; payloads must never be logged ----
    // The remote clipboard changed and offers these formats (empty set = cleared). Nothing is
    // fetched until requestRemoteClipboard().
    std::function<void(const ClipFormatSet&)> onRemoteClipboardFormats;
    // Answer to requestRemoteClipboard(): UTF-8 text, UTF-8 HTML fragment or PNG bytes.
    std::function<void(std::uint64_t requestId, ClipFormat, Result<std::vector<std::uint8_t>>)> onRemoteClipboardData;
    // The remote is pasting a format announced with setClipboardOffer(): answer with
    // provideClipboardData(requestId, ...) within kLocalClipboardAnswerTimeout or it fails.
    std::function<void(std::uint64_t requestId, ClipFormat)> onLocalClipboardRequest;
    // ---- RemoteApp (RAIL, ADR 0011); only with RdpConnectParams::remoteApp ----
    // Negotiating (connected, waiting for the RAIL handshake) -> Active, or Refused (no RemoteApp channel, no
    // handshake in time, or the initial program was refused). serverBuild from the handshake.
    std::function<void(RailState, const std::string& detail, std::uint32_t serverBuild)> onRailState;
    std::function<void(const std::vector<RailChange>&)> onRailWindows;
    // Server Execute Result for railExecute(requestId) (requestId 0 = the initial program of the connect params).
    std::function<void(std::uint64_t requestId, std::uint16_t result, std::uint32_t rawResult)> onRailExecResult;
    // A window icon (straight-alpha BGRA, rows top to bottom, <= 64x64); its serial is the view's iconSerial.
    std::function<void(std::uint32_t windowId, std::uint32_t serial, std::uint32_t width, std::uint32_t height,
                       const std::vector<std::uint8_t>& bgra)>
        onRailIcon;
    // RemoteApp over RDPGFX: the pixels of one window's VISIBLE part (the RemoteWindow rect), BGRX rows of
    // `stride` bytes, with the damaged rects (window-local). Called on the engine thread while the pointer is valid;
    // width == 0 means the window's pixels are gone (window removed / channel closed).
    std::function<void(std::uint32_t windowId, std::uint32_t width, std::uint32_t height,
                       const std::vector<Rect>& damage, const std::uint8_t* bgrx, std::uint32_t stride)>
        onRailWindowPixels;
    // ---- clipboard files (ADR 0012) ----
    std::function<void(std::uint64_t offerId, ClipFilesEvent, std::uint64_t bytesServed, std::uint64_t reads,
                       std::uint32_t filesTouched)>
        onClipboardFilesEvent;
    // The server's clipboard holds files (FileGroupDescriptorW, decoded and validated), or no longer does (empty
    // list, error ""). error != "": a list was announced but could not be used. listSerial names the list for
    // requestRemoteFile().
    std::function<void(std::uint64_t listSerial, std::vector<ClipFileEntry> entries, std::string error)>
        onRemoteClipboardFiles;
    // Answer to requestRemoteFile(): exactly the requested bytes (fewer only at the end of the file).
    std::function<void(std::uint64_t requestId, Result<std::vector<std::uint8_t>>)> onRemoteFileData;
};

inline constexpr std::chrono::milliseconds kLocalClipboardAnswerTimeout{8000};
inline constexpr std::chrono::milliseconds kRemoteClipboardAnswerTimeout{10000};

class RdpEngine {
public:
    // `audio` (optional, must outlive the engine) receives rdpsnd PCM; without it audio playback is
    // never negotiated.
    RdpEngine(IFrameSink& sink, RdpCallbacks callbacks, IAudioSink* audio = nullptr);
    ~RdpEngine();  // stop()
    RdpEngine(const RdpEngine&) = delete;
    RdpEngine& operator=(const RdpEngine&) = delete;

    // Validates params (InvalidArgument / Unsupported) and starts the engine thread.
    // Connection progress is reported through onState. May be called once per engine.
    Status start(const RdpConnectParams& params);
    // Aborts/disconnects and joins the thread. Idempotent, any thread except the engine thread.
    void stop();

    ConnectionState state() const;
    std::optional<RdpError> lastError() const;
    RdpCapabilities capabilities() const;
    RdpMetrics metrics() const;

    // ---- input (thread-safe; queued to the engine thread). Unavailable unless Connected. ----
    Status sendKey(std::uint8_t scancode, bool extended, bool down);
    Status sendUnicode(char16_t codeUnit, bool down);  // Unsupported if not negotiated
    Status sendMouseMove(std::uint16_t x, std::uint16_t y);
    Status sendMouseButton(MouseButton b, bool down, std::uint16_t x, std::uint16_t y);
    Status sendWheel(std::int32_t delta, bool horizontal, std::uint16_t x, std::uint16_t y);  // 120/notch
    Status sendRelativeMouse(std::int16_t dx, std::int16_t dy);  // Unsupported if not negotiated
    Status releaseAllKeys();                                     // key-up for every tracked pressed scancode
    Status sendCtrlAltDel();
    std::size_t pressedKeyCount() const;

    // ---- display ----
    // Display Control resize. Guarded by ResizeDebouncer unless force. Unsupported if the
    // channel was not negotiated.
    Status requestResize(std::uint32_t width, std::uint32_t height, std::uint32_t scalePercent = 100,
                         bool force = false);
    // §25.5: sends a DISPLAYCONTROL monitor layout (1..n monitors, validated by planMonitorLayout
    // against the server's limits). Unsupported if the channel was not negotiated or the server
    // allows fewer monitors.
    Status requestMonitorLayout(const std::vector<MonitorRequest>& monitors, bool force = true);
    MonitorLayout monitorLayout() const;          // layout currently in effect
    Status setOutputSuppressed(bool suppressed);  // Unsupported if not negotiated
    Status requestRefresh();

    // ---- clipboard (text, HTML, images; §16.5) ----
    // Announces which formats the controller side can provide; data is requested lazily through
    // onLocalClipboardRequest only when the remote pastes. Replaces any previous offer.
    Status setClipboardOffer(const ClipFormatSet& formats);
    Status provideClipboardData(std::uint64_t requestId, Result<std::vector<std::uint8_t>> data);
    // Asks the remote for one of the formats it announced. The answer arrives through
    // onRemoteClipboardData with the returned id. NotFound if the format is not on offer.
    Result<std::uint64_t> requestRemoteClipboard(ClipFormat format);
    // Eager convenience: offers text only and answers requests from this copy.
    Status setClipboardText(std::string_view utf8);
    Status clearClipboard();
    // ---- clipboard files (ADR 0012) ----
    // Puts files on the remote clipboard (replaces any other offer): FileGroupDescriptorW + Preferred DropEffect
    // (copy). The server reads them with FileContentsRequest, served from `source` on the engine thread, clamped to
    // the declared sizes. Unsupported unless capabilities().clipboardFiles. Events: onClipboardFilesEvent.
    Status setClipboardFiles(std::uint64_t offerId, std::vector<ClipFileEntry> entries,
                             std::shared_ptr<ClipFileSource> source);
    Status clearClipboardFiles(std::uint64_t offerId);  // takes it off the remote clipboard if it is still there
    // Reads a range of a file of the server's current list (onRemoteClipboardFiles); the answer arrives through
    // onRemoteFileData. length <= kMaxFileContentsChunk.
    Result<std::uint64_t> requestRemoteFile(std::uint64_t listSerial, std::uint32_t index, std::uint64_t offset,
                                            std::uint32_t length);

    // ---- RemoteApp (RAIL, ADR 0011). Unavailable until the RAIL handshake completed. ----
    Status railExecute(std::uint64_t requestId, const RailExec& exec);  // validated with validateRailExec
    Status railActivate(std::uint32_t windowId);
    Status railSysCommand(std::uint32_t windowId, std::uint16_t command);  // rail::SC_*
    // Moves / resizes so that the window's VISIBLE part covers visibleRect (desktop pixels).
    Status railMoveWindow(std::uint32_t windowId, const Rect& visibleRect);

    static std::string freerdpVersion();       // runtime library version
    static std::string freerdpBuildVersion();  // headers this engine was compiled against
    // Whether the linked FreeRDP can decode RDPGFX H.264 (probed once per process, thread-safe).
    static H264Support h264Support();

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

}  // namespace remotewm::rdp
