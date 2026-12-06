// Input ownership state machine (§12.4), safe focus transition (§12.5, Appendix B.2) and the input pipeline
// (§28.2): Leader -> command | target manager -> modifier profile -> actions for protocol workers.
// Pure logic: every entry point returns the list of actions to perform, in order.
#pragma once
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

#include "remotewm/base/result.h"
#include "remotewm/input/key_state.h"
#include "remotewm/input/leader.h"
#include "remotewm/input/modifier_profile.h"
#include "remotewm/input/pointer.h"
#include "remotewm/input/types.h"

namespace remotewm::input {

enum class Ownership : std::uint8_t { LocalCommand, RemoteFocused, RemoteExclusive, NoTarget, Shielded };
const char* toString(Ownership) noexcept;

struct OwnershipState {
    Ownership state = Ownership::NoTarget;
    std::optional<SessionId> session;  // set for RemoteFocused / RemoteExclusive
    bool operator==(const OwnershipState&) const = default;
};

struct SendKey {
    SessionId target;
    KeyEvent event;
    bool synthesized = false;
};
struct SendPointer {
    SessionId target;
    PointerEvent event;
    bool synthesized = false;
};
// Emitted after the individual synthesized releases; an idempotent "release everything" backstop for the worker.
struct ReleaseAll {
    SessionId target;
    std::uint64_t generation = 0;
};
struct InvokeCommand {
    Command command;
};
struct TargetChanged {
    std::optional<SessionId> previous, current;
};  // show target confirmation (§12.5 step 6)
struct OwnershipChanged {
    OwnershipState state;
};
struct PointerCaptureChanged {
    bool captured = false;
    PointerMode mode = PointerMode::Absolute;
    std::optional<SessionId> session;
};
using Action = std::variant<SendKey, SendPointer, ReleaseAll, InvokeCommand, TargetChanged, OwnershipChanged,
                            PointerCaptureChanged>;
using Actions = std::vector<Action>;

// What happened to one key event (§12.1, §12.4). Exactly one disposition per event.
enum class KeyDisposition : std::uint8_t {
    ConsumedLocally,  // Leader chord, a key of the prefix, or the repeat/release of such a key: never forwarded,
                      // and not to be handed to local UI either
    Forwarded,        // the remote target owns the keyboard; the event belonged to it (a release without a matching
                      // press, or a repeat of a key it never saw, is still "its" event and produces no SendKey)
    NotRouted,        // no remote could receive it: NoTarget, local UI active, or shielded. The caller decides
                      // whether local UI gets it
};
const char* toString(KeyDisposition) noexcept;

struct KeyOutcome {
    Actions actions;
    KeyDisposition disposition = KeyDisposition::NotRouted;
    bool leaderActivated = false;     // this event started the Leader prefix
    bool leaderCancelled = false;     // the prefix ended without a command (unbound key or timeout seen here)
    bool leaderSentToRemote = false;  // <Leader><Leader> pass-through was delivered to the target
    bool consumedLocally() const { return disposition == KeyDisposition::ConsumedLocally; }
};

struct RouterConfig {
    LeaderConfig leader;
    Keymap keymap = Keymap::defaults();
    HoverFocusConfig hover;             // disabled by default: click-to-focus (INP-012)
    bool clickFocusPassesClick = true;  // the click that focuses a tile is also delivered to it
};

class InputRouter {
public:
    explicit InputRouter(RouterConfig config = {});

    // --- event entry points (event.timeNs is the injected clock) ---
    // Routes one key event and says explicitly whether it was consumed locally (Leader / prefix), belonged to the
    // remote target, or was not routed at all.
    KeyOutcome routeKey(const KeyEvent& ev);
    Actions onKey(const KeyEvent& ev) { return routeKey(ev).actions; }  // actions only
    Actions onPointer(const PointerEvent& ev);
    Actions tick(std::uint64_t nowNs);  // leader timeout, hover dwell

    // --- target management ---
    // Safe focus transition: releases everything held on the old target BEFORE switching. Input to the new
    // target is blocked until it is eligible (setSessionEligible). nullopt = NoTarget.
    Actions requestTarget(std::optional<SessionId> target, std::uint64_t nowNs = 0);
    Actions setSessionEligible(const SessionId& session, bool eligible, std::uint64_t nowNs = 0);
    void setModifierProfile(const SessionId& session, ModifierProfile profile);
    // Graceful disconnect: releases are still deliverable. Then the session is forgotten.
    Actions sessionDisconnecting(const SessionId& session, std::uint64_t nowNs = 0);
    // Worker crash / transport gone: nothing deliverable; state is cleared, generation bumped.
    Actions sessionLost(const SessionId& session);

    // --- ownership overlays ---
    Actions setLocalUiActive(bool active, std::uint64_t nowNs = 0);  // overview / palette / settings
    Actions setShielded(bool shielded, std::uint64_t nowNs = 0);     // controller lock / security overlay
    Actions appDeactivated(std::uint64_t nowNs = 0);                 // strict setting: release everything
    Result<Actions> enterExclusive(bool relativePointer, bool targetSupportsRelative);
    Actions exitExclusive(std::uint64_t nowNs = 0);  // also done by <Leader> Esc
    // Send a balanced special-key sequence (§12.10) to the current target; empty if no target can receive.
    Actions sendKeyStrokes(const std::vector<KeyStroke>& strokes, std::uint64_t nowNs = 0);

    // --- queries ---
    OwnershipState ownership() const;
    std::optional<SessionId> requestedTarget() const { return target_; }
    std::optional<SessionId> activeTarget() const;  // target that can receive input right now
    bool leaderHudVisible(std::uint64_t nowNs) const { return leader_.hudVisible(nowNs); }
    std::optional<SessionId> hoverCandidate() const { return hover_.candidate(); }
    const PressedStateTracker& tracker() const { return tracker_; }
    const PointerModeState& pointerMode() const { return pointerMode_; }
    LeaderStateMachine& leader() { return leader_; }
    HoverFocusPolicy& hover() { return hover_; }

private:
    bool canSend() const;
    void releaseTarget(Actions& out, std::uint64_t nowNs);
    void doExitExclusive(Actions& out);
    void switchTarget(Actions& out, std::optional<SessionId> target, std::uint64_t nowNs);
    void syncOwnership(Actions& out);
    void pollHover(Actions& out, std::uint64_t nowNs);
    const ModifierProfile& profileFor(const SessionId& s) const;

    RouterConfig config_;
    LeaderStateMachine leader_;
    HoverFocusPolicy hover_;
    PointerModeState pointerMode_;
    PressedStateTracker tracker_;
    std::optional<SessionId> target_;
    std::unordered_set<SessionId> eligible_;
    std::unordered_map<SessionId, ModifierProfile> profiles_;
    bool exclusive_ = false;
    bool localUi_ = false;
    bool shielded_ = false;
    std::int32_t lastX_ = 0, lastY_ = 0;
    OwnershipState reported_;
};

}  // namespace remotewm::input
