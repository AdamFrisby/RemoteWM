// RdpEngine: RAII wrapper around one FreeRDP 3 client context running on its own thread
// (design §21.4, §25). One engine == one RDP connection; create a new engine to reconnect.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "rws/base/result.h"
#include "rws/rdp/frame_sink.h"
#include "rws/rdp/types.h"

namespace rws::rdp {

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
    std::function<void(PointerMode)> onPointerMode;              // Hidden / SystemDefault
    std::function<void(std::uint32_t x, std::uint32_t y)> onPointerPosition;  // server warp
    std::function<void(bool hasText)> onRemoteClipboardFormats;
    std::function<void(std::string utf8)> onRemoteClipboardText;  // never log
};

class RdpEngine {
public:
    RdpEngine(IFrameSink& sink, RdpCallbacks callbacks);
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
    Status sendUnicode(char16_t codeUnit, bool down);         // Unsupported if not negotiated
    Status sendMouseMove(std::uint16_t x, std::uint16_t y);
    Status sendMouseButton(MouseButton b, bool down, std::uint16_t x, std::uint16_t y);
    Status sendWheel(std::int32_t delta, bool horizontal, std::uint16_t x, std::uint16_t y);  // 120/notch
    Status sendRelativeMouse(std::int16_t dx, std::int16_t dy);  // Unsupported if not negotiated
    Status releaseAllKeys();   // key-up for every tracked pressed scancode
    Status sendCtrlAltDel();
    std::size_t pressedKeyCount() const;

    // ---- display ----
    // Display Control resize. Guarded by ResizeDebouncer unless force. Unsupported if the
    // channel was not negotiated.
    Status requestResize(std::uint32_t width, std::uint32_t height, std::uint32_t scalePercent = 100,
                         bool force = false);
    // §25.5 stub: more than one monitor => Unsupported; one monitor == requestResize.
    Status requestMonitorLayout(const std::vector<MonitorRequest>& monitors);
    Status setOutputSuppressed(bool suppressed);  // Unsupported if not negotiated
    Status requestRefresh();

    // ---- clipboard (text only) ----
    Status setClipboardText(std::string_view utf8);  // announces CF_UNICODETEXT to the server
    Status clearClipboard();

    static std::string freerdpVersion();        // runtime library version
    static std::string freerdpBuildVersion();   // headers this engine was compiled against

    struct Impl;
private:
    std::unique_ptr<Impl> impl_;
};

}  // namespace rws::rdp
