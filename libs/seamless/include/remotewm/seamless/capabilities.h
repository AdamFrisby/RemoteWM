// Honest capability reporting for seamless windows (ADR 0009; pattern of design §9.5-9.7).
#pragma once
#include <string>
#include <string_view>
#include <vector>

#include "remotewm/base/result.h"

namespace remotewm::seamless {

enum class SeamlessMode {
    Unsupported,       // no agent / no native channel: only whole-desktop tiles are available
    RegionCarved,      // agent reports geometry; controller crops the desktop session framebuffer
    PerWindowCapture,  // agent captures each window's own contents (stacking-independent)
    RailNative,        // RDP RemoteApp / RAIL (future)
};
const char* toString(SeamlessMode) noexcept;
SeamlessMode seamlessModeFromString(std::string_view) noexcept;  // Unsupported when unrecognised

// Where the claim comes from. The UI shows this so "the agent says so" is never presented as verified fact.
enum class Provenance {
    None,           // nothing known
    AgentReported,  // claimed by the agent's hello message (remote input)
    Negotiated,     // negotiated by a protocol channel (e.g. RAIL handshake)
    Verified,       // controller observed it working this session
    UserForced,     // user override in the profile
};
const char* toString(Provenance) noexcept;

enum class SeamlessAction { Focus, Raise, Close, MoveResize, Minimise, AppAudio };
const char* toString(SeamlessAction) noexcept;

struct SeamlessCapabilities {
    SeamlessMode mode = SeamlessMode::Unsupported;
    Provenance provenance = Provenance::None;
    bool windowList = false;
    bool focus = false, raise = false, close = false, moveResize = false, minimise = false;
    bool appAudio = false;
    bool desktopChannel = false;
    bool processPlayback = false;
    bool processPlaybackOnly = false;
    bool microphoneSink = false;
    bool webLinks = false;
    bool perWindowPixels = false;  // pixels independent of remote stacking
    bool occlusionFlags = false;   // agent flags overlapped windows
    bool popupTracking = false;    // override-redirect menus/popups are reported
    bool inputInjection = false;   // agent injects pointer/key input per window (protocol v2, acknowledged)
    bool cursorShape = false;      // agent sends the remote cursor image on the frame channel
    // The frame channel was negotiated (the agent offered per-window pixels and acknowledged frames): `mode` is
    // still RegionCarved until a first frame was decoded, but per-window capture is expected (AgentClient).
    bool perWindowNegotiated = false;
    // Protocol v3 (ADR 0010). fromAgent() sets these from the caps the agent OFFERS; AgentClient reports them
    // only once the agent acknowledged version 3 for this connection (protocolVersion == 3).
    int protocolVersion = 0;    // negotiated: 0 unknown / not connected, 1, 2, 3 or 4
    bool multiInput = false;    // every input-capable v3 controller injects (no exclusive owner)
    bool presence = false;      // presence + focus_owner broadcasts, per-window focusClient
    bool windowMeta = false;    // class/instance/role/transient/urgent/size hints/desktop file
    bool icons = false;         // per-window icon serial + requestIcon()
    bool apps = false;          // desktop-entry catalogue + launch by id
    bool stats = false;         // host statistics subscription
    bool windowStates = false;  // maximise / restore / fullscreen / resize requests (implied by v3)
    // Protocol v4 (ADR 0012), reported once the agent acknowledged version 4 for this connection.
    bool transfer = false;            // file transfers on a dedicated transfer connection
    bool dropInject = false;          // native drop injection into remote windows
    bool dragOut = false;             // catching drags that leave a remote window
    bool lazyTree = false;            // a drop may happen before the transfer is complete (lazy file tree)
    std::string agent;                // agent identification string (remote-claimed)
    std::vector<std::string> limits;  // human-readable, shown in the capability panel

    bool supports(SeamlessAction) const noexcept;
    // ErrorCode::Unsupported (never fake success) when the action is not available.
    Status require(SeamlessAction) const;

    static SeamlessCapabilities unsupported(std::string reason);
    // Builds capabilities from an agent hello. A mode the controller cannot honour is downgraded:
    // without controller-side per-window stream support, PerWindowCapture is reported as RegionCarved.
    //
    // PerWindowCapture is only reported when `controllerSupportsPerWindowStreams` is true AND the agent lists
    // "per_window_pixels". AgentClient passes true only after it has decoded a real frame from the agent
    // (provenance is then raised to Verified); an offer or an acknowledgement alone never flips the mode.
    static SeamlessCapabilities fromAgent(SeamlessMode claimedMode, const std::vector<std::string>& caps,
                                          std::string agent, bool controllerSupportsPerWindowStreams = false);
};

}  // namespace remotewm::seamless
