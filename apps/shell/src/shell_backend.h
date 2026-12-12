// The only thing the shell's controllers and QML talk to for data and side effects. DemoBackend implements it
// with synthetic data, CoreBackend over remotewm-core IPC. The backend owns facts (endpoints, sessions, saved
// workspaces, remote windows) and effects (input envelopes, reports, persistence). Presentation state — solved
// tile geometry, focus, temporary zoom — lives in WorkspaceController; input ownership in ShellController.
// No call here may block on the network (design §20.2).
#pragma once
#include <QObject>
#include <QUdpSocket>
#include <QRect>
#include <QSize>
#include <QVariantList>
#include <QVariantMap>
#include <functional>
#include <optional>
#include <vector>

#include "remotewm/base/ids.h"
#include "remotewm/input/types.h"
#include "remotewm/layout/solver.h"
#include "remotewm/layout/topology.h"
#include "variant_list_model.h"

// One saved workspace as the backend knows it. `layout` is the durable geometry (never mutated by the solver).
struct WorkspaceInfo {
    remotewm::layout::WorkspaceLayout layout;  // id, name, directSlot, preferredTopology (home profile), zones, tiles
    QString trustZone = QStringLiteral("work");
    bool protectedZone = false;
    QString bannerText;
    bool layoutProtected = false;  // edits refused (Workspace.protected_layout)
    // Non-empty: this is the variant of workspace `variantOf` for the topology `layout.preferredTopology`
    // (DISP-005). Variants are never listed on their own: the family is shown as its base workspace.
    QString variantOf;
};

struct FocusReport {
    QString workspaceId, tileId, sessionId;  // uuid strings; empty = none
    quint64 windowId = 0;                    // seamless window, 0 = none
    bool tilePersisted = false;              // tile id is known to the backend's saved workspace
    bool leaderActive = false, inputCaptured = false;
};

struct TileReport {
    QString tileId, endpointId;
    bool tilePersisted = false;
    QSize pixelSize;
    remotewm::layout::VisibilityTier tier = remotewm::layout::VisibilityTier::HiddenPersistent;
    double scale = 1.0;
};

class ShellBackend : public QObject {
    Q_OBJECT
    // endpoint: id (uuid), name, alias, os(linux|windows|macos|other), protocol(RDP|VNC|FAKE),
    // sessionMode(session|console),
    //   sessionModeLabel, state(§10.4 label), stateDetail, freshness(live|quiet|suppressed|stale|cached|blocked|none),
    //   acceptsInput(bool), trustZone, protectedZone(bool), slot(int, 0=none), colour("#rrggbb"), latencyMs(int,-1
    //   unknown), health(good|degraded|bad|unknown), frameAgeSec, address, surfaceId (FrameSourceRegistry key),
    //   sessionId (uuid or ""), remoteWidth, remoteHeight, relativePointer(bool), dynamicResolution(bool), canWake,
    //   identityState("" | unverified | changed), capabilities[{key,label,supported,reason}],
    //   virtualDesktops[{id,name,mode(§5.15 label),published,note,provenance,permission,consoleImpact,
    //     projectionId,projectionState}], desktopsStatus{queried,provider,error,unsupportedReason,fromCache,observed},
    //   stale(bool: cached pixels must not look live), audioAction(play|mute|unavailable), audioReason,
    //   audioSupport(unsupported|protocol_audio|companion_audio), audioPinned, audioDetail,
    //   seamlessMode, seamlessDetail, driveDirectory, driveReadOnly, monitors[{x,y,w,h,primary,scale}],
    //   displayResult (last resize outcome, "" = none), companionName, companionScopes[],
    //   autoTile(bool: gets a tile in the automatic layout).
    // A published Desktop Projection (UC-113) is a row of the same model, so it tiles, takes a slot and shows in
    // the overview like any endpoint: kind="projection" (else "endpoint"), id = projection id, sourceEndpointId,
    //   sourceEndpointName, sourceName, projectionState(Ready|Starting|Live|Suspended|Stale|Unbound|
    //   Permission required|Stopped|Unavailable|Error), consoleImpact(bool), viewOnly(bool), provider.
    Q_PROPERTY(VariantListModel* endpoints READ endpoints CONSTANT)
    Q_PROPERTY(QVariantMap endpointsById READ endpointsById NOTIFY endpointsChanged)
    // projection: id, endpointId, endpointName, name, mode, state, stateDetail, consoleImpact, sessionId
    Q_PROPERTY(VariantListModel* projections READ projections CONSTANT)
    // remoteWindow (seamless mode): id, endpointId, sessionId, windowId, title, app, state(normal|minimised),
    //   pixelSource("crop" = sx,sy,sw,sh of the session surface | "surface" = its own surface), surfaceId,
    //   sx,sy,sw,sh (source rect in pixelSource coordinates), rx,ry,rw,rh (remote desktop rect),
    //   popup(bool: menu / tooltip / attached child), parentId ("" = top level; else the remoteWindow row it is
    //   positioned relative to), z (0 = topmost)
    Q_PROPERTY(VariantListModel* remoteWindows READ remoteWindows CONSTANT)
    Q_PROPERTY(QString microphoneEndpoint READ microphoneEndpoint NOTIFY microphoneChanged)
    Q_PROPERTY(bool shielded READ shielded NOTIFY shieldedChanged)
    // clipboardOffer (a cross-zone transfer waiting for the user's decision): active, id, originName, originZone,
    //   targetName, targetZone, kind, sizeLabel, reason, toController(bool) — never content
    Q_PROPERTY(QVariantList clipboardHistory READ clipboardHistory NOTIFY clipboardHistoryChanged)
    Q_PROPERTY(QVariantMap clipboardOffer READ clipboardOffer NOTIFY clipboardOfferChanged)
    // audio: mode(follow_focus|mix|mute_all), followFocus, pinnedEndpointId, mutedAll, sourceEndpointId, sourceName
    Q_PROPERTY(QVariantMap audio READ audio NOTIFY audioChanged)
    // identityPrompt: active, sessionId, endpointId, endpointName, address, protocol, fingerprint, pinnedFingerprint,
    // subject,
    //   changed (true = differs from the pinned identity: fail closed until explicitly reviewed)
    Q_PROPERTY(QVariantMap identityPrompt READ identityPrompt NOTIFY identityPromptChanged)
    // "demo" | "connecting" | "connected" | "lost"
    Q_PROPERTY(QString coreState READ coreState NOTIFY coreStateChanged)
    // companion / relay (enrolled with a one-time code): id, name, address, fingerprint, scopes[], companionName
    Q_PROPERTY(QVariantList nearbyHosts READ nearbyHosts NOTIFY nearbyHostsChanged)
    Q_PROPERTY(bool listeningForHosts READ listeningForHosts NOTIFY nearbyHostsChanged)
    Q_PROPERTY(QVariantList companions READ companions NOTIFY companionsChanged)
    // enrolState: state("" | busy | ok | failed), message, missingScopes[] — never the code
    Q_PROPERTY(QVariantMap enrolState READ enrolState NOTIFY enrolStateChanged)

public:
    explicit ShellBackend(QObject* parent = nullptr);

    VariantListModel* endpoints() { return &m_endpoints; }
    VariantListModel* projections() { return &m_projections; }
    VariantListModel* remoteWindows() { return &m_remoteWindows; }
    QVariantMap endpointsById() const { return m_endpointsById; }
    bool shielded() const { return m_shielded; }
    QVariantList clipboardHistory() const { return m_clipboardHistory; }
    QVariantMap clipboardOffer() const { return m_clipboardOffer; }
    QVariantMap audio() const { return m_audio; }
    QString coreState() const { return m_coreState; }
    QVariantMap identityPrompt() const { return m_identityPrompt; }
    QVariantList nearbyHosts() const { return m_nearbyHosts; }
    bool listeningForHosts() const { return m_discovery != nullptr; }
    Q_INVOKABLE bool listenForHosts(bool enabled);
    QVariantList companions() const { return m_companions; }
    QVariantMap enrolState() const { return m_enrolState; }
    Q_INVOKABLE QVariantMap endpoint(const QString& id) const { return m_endpointsById.value(id).toMap(); }

    // ---- saved workspaces and topology profiles ----
    const std::vector<WorkspaceInfo>& workspaceInfos() const { return m_workspaceInfos; }
    QString activeWorkspaceId() const { return m_activeWorkspaceId; }
    const std::vector<remotewm::layout::TopologyProfile>& topologyProfiles() const { return m_profiles; }
    // Where profiles/workspaces are stored, for the user ("remotewm-core", "memory only (demo)").
    virtual QString persistenceLabel() const = 0;
    // Persist a workspace layout (create when the id is unknown to the backend). Asynchronous; failures arrive as
    // notification(). `activate` makes it the active workspace once stored.
    virtual void saveWorkspace(const remotewm::layout::WorkspaceLayout& layout, bool activate = false) = 0;
    virtual void saveTopologyProfile(const remotewm::layout::TopologyProfile& profile) = 0;
    // Upsert the variant of workspace `baseId` for the topology `layout.preferredTopology` (one per base and
    // topology; `layout.id` is the variant's own id). `done(ok)` runs once the backend has answered. The default
    // keeps variants in memory beside whatever the backend publishes (demo, tests).
    virtual void saveWorkspaceVariant(const remotewm::layout::WorkspaceLayout& layout, const QString& baseId,
                                      std::function<void(bool)> done = {});
    // Delete a stored workspace (used for variants: the base layout is shown again).
    virtual void deleteWorkspace(const QString& workspaceId);
    // True when variants given to saveWorkspaceVariant() survive a restart (remotewm-core's store).
    virtual bool variantsDurable() const { return false; }
    // Lock / unlock a saved workspace's layout against edits. Returns false when it cannot be changed.
    virtual bool setWorkspaceProtected(const QString& workspaceId, bool protect) {
        Q_UNUSED(workspaceId);
        Q_UNUSED(protect);
        return false;
    }

    // ---- actions (all asynchronous; results arrive as model/property changes or notification()) ----
    // Backend-owned commands only (session.*, endpoint.*, audio.*, clipboard.*, security.shield, workspace.activate,
    // projection.*). Shell-owned commands never reach this. Returns false when unknown/unsupported/disabled.
    Q_INVOKABLE virtual bool invokeCommand(const QString& id, const QVariantMap& args = {}) = 0;
    // Non-empty when the command cannot work with this backend; shown as the disabled reason in the palette.
    virtual QString commandUnavailableReason(const QString& id) const {
        Q_UNUSED(id);
        return {};
    }
    // Input envelopes addressed to a session (already routed by remotewm::input::InputRouter). windowId: seamless
    // target.
    virtual void sendKey(const remotewm::SessionId& session, const remotewm::input::KeyEvent& ev, quint64 windowId) = 0;
    // buttons: remotewm::input::buttonBit() mask held after this event. surfaceId: surface the coordinates refer to (""
    // = desktop).
    virtual void sendPointer(const remotewm::SessionId& session, const remotewm::input::PointerEvent& ev,
                             quint32 buttons, quint64 windowId, const QString& surfaceId) = 0;
    virtual void releaseAllInput(const remotewm::SessionId& session) = 0;
    virtual void reportFocus(const FocusReport& focus) { Q_UNUSED(focus); }
    virtual void reportTileGeometry(const TileReport& tile) { Q_UNUSED(tile); }
    virtual void reportTopology(const remotewm::layout::Topology& topology) { Q_UNUSED(topology); }
    virtual void reportLockState(bool locked) { Q_UNUSED(locked); }
    // Explicit one-off remote resize (Stable Canvas, §11.7). Returns false when it cannot even be requested.
    virtual bool requestRemoteResize(const remotewm::SessionId& session, const QSize& pixels) {
        Q_UNUSED(session);
        Q_UNUSED(pixels);
        return false;
    }
    // Creates an endpoint from a spec {name,protocol,host,port,username,sessionMode,wolMac,trustZone,
    // driveRedirection(off|ro|rw), gatewayHost, gatewayPort, gatewayUsername, gatewayDomain, companionId}, or edits
    // the endpoint named by spec.id (an empty secret then keeps the stored credential). Returns a request id to
    // pair with exactly one submitSecret() (empty on validation failure; notification() explains).
    Q_INVOKABLE virtual QString addEndpoint(const QVariantMap& spec) = 0;
    // The editable spec of an existing endpoint (same keys as addEndpoint, plus id); empty when unknown.
    Q_INVOKABLE virtual QVariantMap endpointSpec(const QString& endpointId) const {
        Q_UNUSED(endpointId);
        return {};
    }
    // Virtual desktops of an endpoint (UC-113): fills the endpoint row's virtualDesktops / desktopsStatus.
    // refresh=false answers from the backend's cache when it has one.
    Q_INVOKABLE virtual void refreshVirtualDesktops(const QString& endpointId, bool refresh) {
        Q_UNUSED(endpointId);
        Q_UNUSED(refresh);
    }
    // Enrol a companion / wake relay: spec {name, address, scopes[] (health|projection|seamless|stream|relay.wake),
    // endpointId (optional: the endpoint this companion runs on)}. `code` is the one-time enrolment code: passed
    // through once, wiped, never stored or logged. Progress and outcome arrive in enrolState.
    Q_INVOKABLE virtual void enrolCompanion(const QVariantMap& spec, const QString& code) {
        Q_UNUSED(spec);
        Q_UNUSED(code);
    }
    Q_INVOKABLE virtual void refreshCompanions() {}
    // Ask core to open (or create) its credential vault now: with the Secret Service sealer the desktop wallet may
    // show its create / unlock dialog, which the setup wants to happen while the user expects it.
    Q_INVOKABLE virtual void prepareVault() {}
    // Seamless mode is showing remote windows as local windows (per-window streams are paused otherwise).
    virtual void setSeamlessActive(bool active) { Q_UNUSED(active); }
    // Whether activating a workspace (or starting) focuses its primary tile. remotewm-core leaves focus at none on
    // activation (§11.1), so its backend answers false and focus only ever follows an explicit choice.
    virtual bool focusOnActivate() const { return true; }
    // Per-window visibility of a seamless window that has its own surface. tier: focused | visible | hidden.
    Q_INVOKABLE virtual void reportWindowVisibility(const QString& windowId, const QString& tier) {
        Q_UNUSED(windowId);
        Q_UNUSED(tier);
    }
    // One-shot secret delivery straight to the vault path; must not be logged or retained by the backend object.
    Q_INVOKABLE virtual void submitSecret(const QString& requestId, const QString& secret) = 0;
    // Seamless window commands. action: focus | close | minimise | maximise | restore | move | resize | moveResize
    // (rect in remote desktop pixels for the last three).
    virtual bool openWebLink(const QString&, const QByteArray&) { return false; }
    virtual QString microphoneEndpoint() const { return {}; }
    Q_INVOKABLE virtual void startMicrophone(const QString&, QObject*) {}
    Q_INVOKABLE virtual void stopMicrophone() {}
    virtual bool pasteLocalOffer(const QString&) { return false; }
    Q_INVOKABLE virtual void setAppVolume(const QString&, int) {}
    Q_INVOKABLE virtual void windowCommand(const QString& windowId, const QString& action, const QRect& rect = {}) = 0;
    // ---- Desktop mode (ADR 0010). Defaults are inert so backends adopt these independently. ----
    // This controller's identity as other clients see it: {id, name, color("#rrggbb")}.
    Q_INVOKABLE virtual QVariantMap clientIdentity() const { return {}; }
    // Host status rows, one per endpoint with a v3 agent: {endpointId, endpointName, hostColor, hostname,
    //   load1, load5, load15, cpus, cpuPct, memTotal, memAvailable (bytes), swapTotal, swapFree, uptimeS,
    //   windows, online(bool), canLaunch(bool)}. Changes are announced with hostStatsChanged().
    Q_INVOKABLE virtual QVariantList hostStats() const { return {}; }
    // Other controllers attached to an endpoint: [{id, name, color, input(bool), self(bool)}].
    Q_INVOKABLE virtual QVariantList presence(const QString& endpointId) const {
        Q_UNUSED(endpointId);
        return {};
    }
    // Application catalogue of an endpoint (cached; requestApps() refreshes and fires appsChanged(endpointId)):
    //   [{id, name, generic, comment, categories[], iconUrl ("" = none; an image:// or data: URL)}].
    Q_INVOKABLE virtual QVariantList apps(const QString& endpointId) const {
        Q_UNUSED(endpointId);
        return {};
    }
    Q_INVOKABLE virtual void requestApps(const QString& endpointId) { Q_UNUSED(endpointId); }
    // Launch a catalogue entry on an endpoint. Outcome arrives as a notification on failure.
    Q_INVOKABLE virtual void launchApp(const QString& endpointId, const QString& appId) {
        Q_UNUSED(endpointId);
        Q_UNUSED(appId);
    }
    // Icon of a remote window as an image URL ("" = none yet; windowIconChanged(windowId) fires when it arrives).
    Q_INVOKABLE virtual QString windowIconUrl(const QString& windowId) const {
        Q_UNUSED(windowId);
        return {};
    }
    // Local placement history for a display-topology fingerprint ("" = all). Row: {id, endpointId, appKey,
    //   titleKey, ordinal, topology, displayId, x, y, w, h, desktop, snap, minimised, maximised, lastUsedMs}.
    Q_INVOKABLE virtual QVariantList windowPlacements(const QString& topology) const {
        Q_UNUSED(topology);
        return {};
    }
    // False while windowPlacements() / desktopState() are still being loaded (a backend that fetches them
    // asynchronously); windowPlacementsChanged() fires when they are there. The window manager places no window
    // and saves nothing before that: it would cascade windows that have history and overwrite stored state.
    virtual bool desktopStoreReady() const { return true; }
    Q_INVOKABLE virtual void saveWindowPlacement(const QVariantMap& placement) { Q_UNUSED(placement); }
    Q_INVOKABLE virtual void deleteWindowPlacement(const QString& id) { Q_UNUSED(id); }
    // One JSON-able document per topology: virtual desktops, pinned apps, taskbar settings.
    Q_INVOKABLE virtual QVariantMap desktopState(const QString& topology) const {
        Q_UNUSED(topology);
        return {};
    }
    Q_INVOKABLE virtual void saveDesktopState(const QString& topology, const QVariantMap& state) {
        Q_UNUSED(topology);
        Q_UNUSED(state);
    }
    // Shared-size window commands (ADR 0010): action maximise | restore | resize | fullscreen | unfullscreen;
    // size = the requesting client's work area (maximise) or the wanted size (resize).
    Q_INVOKABLE virtual void windowSizeCommand(const QString& windowId, const QString& action, const QSize& size = {}) {
        Q_UNUSED(windowId);
        Q_UNUSED(action);
        Q_UNUSED(size);
    }
    // Ask to review the identity an endpoint presented: fills identityPrompt (reconnecting first when the backend
    // holds no pending decision). The prompt is only ever raised by this explicit request.
    Q_INVOKABLE virtual void reviewIdentity(const QString& endpointId) { Q_UNUSED(endpointId); }
    Q_INVOKABLE virtual void decideIdentity(const QString& sessionId, bool accept, bool pin) {
        Q_UNUSED(sessionId);
        Q_UNUSED(accept);
        Q_UNUSED(pin);
    }

    // ---- Agentless endpoints (ADR 0011) ----
    // Window rows the desktop-mode window manager adds itself: an endpoint's whole remote desktop shown as a window
    // (id "rd:<endpoint id>", windowId 0, pixelSource "crop" of the session surface, remoteDesktop true). They are
    // merged into remoteWindows so input, focus and thumbnails take the one path every window takes.
    void setExtraWindowRows(const QVariantList& rows);

    // ---- File drag and drop (ADR 0012) ----
    // Transfer rows (TransferController documents the fields; `id` = 32 hex digits). A backend without transfers
    // returns none and transfersSupported() false: drops on remote windows are then refused with a reason.
    virtual bool transfersSupported() const { return false; }
    virtual QVariantList transferRows() const { return {}; }
    // request: paths (QStringList, local files), sessionId, windowId (remote window number, 0 = the desktop),
    // x, y (window-local pixels; desktop pixels when windowId is 0), speculative, drop, transferId (commit /
    // accept an existing transfer), sourceTransferId (relay), autoPaste ("" | on | off). The answer arrives as
    // transferAnswer(tag, row, error).
    virtual void startTransfer(const QVariantMap& request, const QString& tag) {
        Q_UNUSED(request);
        emit transferAnswer(tag, {}, QStringLiteral("File transfer is not available"));
    }
    virtual void cancelTransfer(const QString& id) { Q_UNUSED(id); }
    virtual void confirmTransfer(const QString& id, bool allow) {
        Q_UNUSED(id);
        Q_UNUSED(allow);
    }
    // The pointer left remote window `windowId` of `sessionId` at window-local x,y with `buttons` held.
    virtual void dragOut(const QString& sessionId, quint64 windowId, int x, int y, int buttons, const QString& tag) {
        Q_UNUSED(sessionId);
        Q_UNUSED(windowId);
        Q_UNUSED(x);
        Q_UNUSED(y);
        Q_UNUSED(buttons);
        emit transferAnswer(tag, {}, QStringLiteral("Drag out is not available"));
    }
    virtual void endDragOut(const QString& id, bool dropped) {
        Q_UNUSED(id);
        Q_UNUSED(dropped);
    }

signals:
    void endpointsChanged();
    void workspacesChanged();  // workspaceInfos() or activeWorkspaceId() changed
    void topologyProfilesChanged();
    void microphoneChanged();
    void shieldedChanged();
    void clipboardHistoryChanged();
    void clipboardOfferChanged();
    void audioChanged();
    void coreStateChanged();
    void identityPromptChanged();
    void nearbyHostsChanged();
    void companionsChanged();
    void enrolStateChanged();
    void hostStatsChanged();
    void presenceChanged(const QString& endpointId);
    void appsChanged(const QString& endpointId);
    void windowIconChanged(const QString& windowId);
    void windowPlacementsChanged();
    // The backend's notion of the input focus changed without the shell asking (CLI, another client, reconnect).
    void focusChangedExternally(const QString& sessionId, const QString& tileId, quint64 windowId);
    // Core asked the shell to run a UI-only command; ShellController executes it.
    void uiCommandRequested(const QString& id, const QVariantMap& args);
    // level: info | success | warn | error
    void notification(const QString& level, const QString& title, const QString& body);
    // ---- File drag and drop (ADR 0012) ----
    void transfersChanged();  // transferRows() changed
    void transferAnswer(const QString& tag, const QVariantMap& row, const QString& error);
    void transferConfirmationRequested(const QVariantMap& row);  // cross-zone: ask the user

protected:
    void syncEndpoints(const QVariantList& rows);
    void setWorkspaces(std::vector<WorkspaceInfo> infos, const QString& activeId);
    void setTopologyProfiles(std::vector<remotewm::layout::TopologyProfile> profiles);
    void setShielded(bool s);
    void clearClipboardHistory();
    QVariantList m_clipboardHistory;
    void setClipboardOffer(const QVariantMap& o);
    void setAudio(const QVariantMap& a);
    void setCoreState(const QString& s);
    void setIdentityPrompt(const QVariantMap& p);
    void setCompanions(const QVariantList& c);
    void setEnrolState(const QVariantMap& s);
    // Subclasses publish their remote windows through this (never m_remoteWindows.sync directly).
    void syncRemoteWindows(const QVariantList& rows);

    VariantListModel m_endpoints, m_projections, m_remoteWindows;
    std::vector<WorkspaceInfo> m_workspaceInfos;
    std::vector<remotewm::layout::TopologyProfile> m_profiles;
    QString m_activeWorkspaceId;

private:
    std::vector<WorkspaceInfo> m_memoryVariants;  // default saveWorkspaceVariant() storage
    QVariantList m_backendWindowRows, m_extraWindowRows;
    QVariantMap m_endpointsById, m_clipboardOffer, m_audio, m_identityPrompt, m_enrolState;
    QUdpSocket* m_discovery = nullptr;
    QVariantList m_nearbyHosts;
    QVariantList m_companions;
    QString m_coreState;
    bool m_shielded = false;
};

// Shared helpers.
namespace remotewm::shell {
QString idString(const remotewm::Uuid& u);
std::optional<remotewm::Uuid> parseUuid(const QString& s);
template <typename Id>
Id idFrom(const QString& s) {
    if (auto u = parseUuid(s))
        return Id{*u};
    return Id{};
}
template <typename Id>
QString idString(const Id& id) {
    return idString(id.value);
}
QString fitName(remotewm::layout::FitMode f);  // contain | cover | oneToOne | stretch
remotewm::layout::FitMode fitFromName(const QString& name);
}  // namespace remotewm::shell
