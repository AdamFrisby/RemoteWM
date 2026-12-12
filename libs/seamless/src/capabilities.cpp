#include "remotewm/seamless/capabilities.h"

#include <algorithm>

namespace remotewm::seamless {

const char* toString(SeamlessMode m) noexcept {
    switch (m) {
        case SeamlessMode::Unsupported:
            return "unsupported";
        case SeamlessMode::RegionCarved:
            return "region_carved";
        case SeamlessMode::PerWindowCapture:
            return "per_window_capture";
        case SeamlessMode::RailNative:
            return "rail_native";
    }
    return "unsupported";
}

SeamlessMode seamlessModeFromString(std::string_view s) noexcept {
    if (s == "region_carved")
        return SeamlessMode::RegionCarved;
    if (s == "per_window_capture")
        return SeamlessMode::PerWindowCapture;
    if (s == "rail_native")
        return SeamlessMode::RailNative;
    return SeamlessMode::Unsupported;
}

const char* toString(Provenance p) noexcept {
    switch (p) {
        case Provenance::None:
            return "none";
        case Provenance::AgentReported:
            return "agent_reported";
        case Provenance::Negotiated:
            return "negotiated";
        case Provenance::Verified:
            return "verified";
        case Provenance::UserForced:
            return "user_forced";
    }
    return "none";
}

const char* toString(SeamlessAction a) noexcept {
    switch (a) {
        case SeamlessAction::Focus:
            return "focus";
        case SeamlessAction::Raise:
            return "raise";
        case SeamlessAction::AppAudio:
            return "app_audio";
        case SeamlessAction::Close:
            return "close";
        case SeamlessAction::MoveResize:
            return "move_resize";
        case SeamlessAction::Minimise:
            return "minimise";
    }
    return "?";
}

bool SeamlessCapabilities::supports(SeamlessAction a) const noexcept {
    if (mode == SeamlessMode::Unsupported)
        return false;
    switch (a) {
        case SeamlessAction::Focus:
            return focus;
        case SeamlessAction::Raise:
            return raise;
        case SeamlessAction::AppAudio:
            return appAudio;
        case SeamlessAction::Close:
            return close;
        case SeamlessAction::MoveResize:
            return moveResize;
        case SeamlessAction::Minimise:
            return minimise;
    }
    return false;
}

Status SeamlessCapabilities::require(SeamlessAction a) const {
    if (supports(a))
        return {};
    return fail(ErrorCode::Unsupported, std::string("seamless action not supported: ") + toString(a));
}

SeamlessCapabilities SeamlessCapabilities::unsupported(std::string reason) {
    SeamlessCapabilities c;
    c.limits.push_back(std::move(reason));
    return c;
}

SeamlessCapabilities SeamlessCapabilities::fromAgent(SeamlessMode claimedMode, const std::vector<std::string>& caps,
                                                     std::string agentName, bool controllerPerWindow) {
    SeamlessCapabilities c;
    c.agent = std::move(agentName);
    c.provenance = Provenance::AgentReported;
    auto has = [&](std::string_view n) { return std::find(caps.begin(), caps.end(), n) != caps.end(); };
    c.windowList = has("window_list");
    if (claimedMode == SeamlessMode::Unsupported || !c.windowList) {
        c.mode = SeamlessMode::Unsupported;
        c.limits.emplace_back("Agent does not provide a window list; only whole-desktop tiles are available.");
        return c;
    }
    c.focus = has("focus");
    c.raise = has("raise");
    c.close = has("close");
    c.appAudio = has("app_audio");
    c.moveResize = has("move_resize");
    c.minimise = has("minimise");
    c.occlusionFlags = has("occlusion");
    c.popupTracking = has("popups");
    c.multiInput = has("multi_input");
    c.presence = has("presence");
    c.windowMeta = has("window_meta");
    c.icons = has("icons");
    c.apps = has("apps");
    c.stats = has("stats");
    c.transfer = has("transfer");
    c.dropInject = has("drop_inject");
    c.dragOut = has("drag_out");
    c.lazyTree = has("lazy_tree");
    c.mode = claimedMode;
    if (claimedMode == SeamlessMode::RailNative) {
        // An agent cannot grant RAIL; that is negotiated by the RDP engine.
        c.mode = SeamlessMode::RegionCarved;
        c.limits.emplace_back("Agent claimed RAIL, which only the RDP engine can negotiate; using region carving.");
    }
    if (claimedMode == SeamlessMode::PerWindowCapture && !(controllerPerWindow && has("per_window_pixels"))) {
        c.mode = SeamlessMode::RegionCarved;
        c.limits.emplace_back("Per-window pixel streams are not available end to end; using region carving.");
    }
    c.perWindowPixels = c.mode == SeamlessMode::PerWindowCapture;
    if (c.mode == SeamlessMode::RegionCarved) {
        c.limits.emplace_back(
            "Windows are cropped from the remote desktop image: a covered part of a window shows whatever is on top "
            "of it remotely. The focused window is raised to keep it fully visible.");
        if (!c.occlusionFlags)
            c.limits.emplace_back("Agent does not flag overlapped windows.");
        if (!c.focus || !c.raise)
            c.limits.emplace_back("Agent cannot focus/raise windows; input is not forwarded to seamless windows.");
    }
    if (c.mode == SeamlessMode::PerWindowCapture) {
        c.limits.emplace_back(
            "Each window's own pixels are streamed by the agent (X11 Composite). Windows the X server cannot read "
            "back (unsupported depth, some GPU-direct surfaces) fall back to a crop of the desktop image.");
        c.limits.emplace_back(
            "Input is injected into the single remote desktop session: the remote window is focused and raised "
            "first, and only one window per host can be interacted with at a time.");
    }
    if (!c.close)
        c.limits.emplace_back("Closing a local window cannot close the remote window.");
    if (!c.moveResize)
        c.limits.emplace_back("Local move/resize is not mirrored to the remote window.");
    return c;
}

}  // namespace remotewm::seamless
