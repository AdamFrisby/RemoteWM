// The only thing the shell's controllers and QML talk to for data and side effects. DemoBackend implements it
// with synthetic data, CoreBackend over rws-core IPC. The backend owns facts (endpoints, sessions, saved
// workspaces, remote windows) and effects (input envelopes, reports, persistence). Presentation state — solved
// tile geometry, focus, temporary zoom — lives in WorkspaceController; input ownership in ShellController.
// No call here may block on the network (design §20.2).
#pragma once
#include <QObject>
#include <QRect>
#include <QSize>
#include <QVariantList>
#include <QVariantMap>
#include <optional>
#include <vector>

#include "rws/base/ids.h"
#include "rws/input/types.h"
#include "rws/layout/solver.h"
#include "rws/layout/topology.h"
#include "variant_list_model.h"

// One saved workspace as the backend knows it. `layout` is the durable geometry (never mutated by the solver).
struct WorkspaceInfo {
    rws::layout::WorkspaceLayout layout;  // id, name, directSlot, preferredTopology (home profile), zones, tiles
    QString trustZone = QStringLiteral("work");
    bool protectedZone = false;
    QString bannerText;
    bool layoutProtected = false;  // edits refused (Workspace.protected_layout)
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
    rws::layout::VisibilityTier tier = rws::layout::VisibilityTier::HiddenPersistent;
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
    //   virtualDesktops[{id,name,mode,published,note}]
    Q_PROPERTY(VariantListModel* endpoints READ endpoints CONSTANT)
    Q_PROPERTY(QVariantMap endpointsById READ endpointsById NOTIFY endpointsChanged)
    // projection: id, endpointId, endpointName, name, mode, state
    Q_PROPERTY(VariantListModel* projections READ projections CONSTANT)
    // remoteWindow (seamless mode): id, endpointId, sessionId, windowId, title, app, state(normal|minimised),
    //   pixelSource("crop" = sx,sy,sw,sh of the session surface | "surface" = its own surface), surfaceId,
    //   sx,sy,sw,sh (source rect in pixelSource coordinates), rx,ry,rw,rh (remote desktop rect)
    Q_PROPERTY(VariantListModel* remoteWindows READ remoteWindows CONSTANT)
    Q_PROPERTY(bool shielded READ shielded NOTIFY shieldedChanged)
    // clipboardOffer: active, id, originName, originZone, targetName, targetZone, kind, sizeLabel (never content)
    Q_PROPERTY(QVariantMap clipboardOffer READ clipboardOffer NOTIFY clipboardOfferChanged)
    // audio: followFocus, pinnedEndpointId, mutedAll, sourceEndpointId, sourceName
    Q_PROPERTY(QVariantMap audio READ audio NOTIFY audioChanged)
    // identityPrompt: active, sessionId, endpointId, endpointName, address, protocol, fingerprint, pinnedFingerprint,
    // subject,
    //   changed (true = differs from the pinned identity: fail closed until explicitly reviewed)
    Q_PROPERTY(QVariantMap identityPrompt READ identityPrompt NOTIFY identityPromptChanged)
    // "demo" | "connecting" | "connected" | "lost"
    Q_PROPERTY(QString coreState READ coreState NOTIFY coreStateChanged)

public:
    explicit ShellBackend(QObject* parent = nullptr);

    VariantListModel* endpoints() { return &m_endpoints; }
    VariantListModel* projections() { return &m_projections; }
    VariantListModel* remoteWindows() { return &m_remoteWindows; }
    QVariantMap endpointsById() const { return m_endpointsById; }
    bool shielded() const { return m_shielded; }
    QVariantMap clipboardOffer() const { return m_clipboardOffer; }
    QVariantMap audio() const { return m_audio; }
    QString coreState() const { return m_coreState; }
    QVariantMap identityPrompt() const { return m_identityPrompt; }
    Q_INVOKABLE QVariantMap endpoint(const QString& id) const { return m_endpointsById.value(id).toMap(); }

    // ---- saved workspaces and topology profiles ----
    const std::vector<WorkspaceInfo>& workspaceInfos() const { return m_workspaceInfos; }
    QString activeWorkspaceId() const { return m_activeWorkspaceId; }
    const std::vector<rws::layout::TopologyProfile>& topologyProfiles() const { return m_profiles; }
    // Where profiles/workspaces are stored, for the user ("rws-core", "memory only (demo)").
    virtual QString persistenceLabel() const = 0;
    // Persist a workspace layout (create when the id is unknown to the backend). Asynchronous; failures arrive as
    // notification(). `activate` makes it the active workspace once stored.
    virtual void saveWorkspace(const rws::layout::WorkspaceLayout& layout, bool activate = false) = 0;
    virtual void saveTopologyProfile(const rws::layout::TopologyProfile& profile) = 0;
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
    // Input envelopes addressed to a session (already routed by rws::input::InputRouter). windowId: seamless target.
    virtual void sendKey(const rws::SessionId& session, const rws::input::KeyEvent& ev, quint64 windowId) = 0;
    // buttons: rws::input::buttonBit() mask held after this event. surfaceId: surface the coordinates refer to ("" =
    // desktop).
    virtual void sendPointer(const rws::SessionId& session, const rws::input::PointerEvent& ev, quint32 buttons,
                             quint64 windowId, const QString& surfaceId) = 0;
    virtual void releaseAllInput(const rws::SessionId& session) = 0;
    virtual void reportFocus(const FocusReport& focus) { Q_UNUSED(focus); }
    virtual void reportTileGeometry(const TileReport& tile) { Q_UNUSED(tile); }
    virtual void reportTopology(const rws::layout::Topology& topology) { Q_UNUSED(topology); }
    virtual void reportLockState(bool locked) { Q_UNUSED(locked); }
    // Explicit one-off remote resize (Stable Canvas, §11.7). Returns false when it cannot even be requested.
    virtual bool requestRemoteResize(const rws::SessionId& session, const QSize& pixels) {
        Q_UNUSED(session);
        Q_UNUSED(pixels);
        return false;
    }
    // Creates an endpoint from a spec {name,protocol,host,port,username,sessionMode,wolMac,trustZone}. Returns a
    // request id to pair with exactly one submitSecret() (empty on validation failure; notification() explains).
    Q_INVOKABLE virtual QString addEndpoint(const QVariantMap& spec) = 0;
    // One-shot secret delivery straight to the vault path; must not be logged or retained by the backend object.
    Q_INVOKABLE virtual void submitSecret(const QString& requestId, const QString& secret) = 0;
    // Seamless window commands. action: focus | close | minimise | maximise | restore | move | resize | moveResize
    // (rect in remote desktop pixels for the last three).
    Q_INVOKABLE virtual void windowCommand(const QString& windowId, const QString& action, const QRect& rect = {}) = 0;
    // Ask to review the identity an endpoint presented: fills identityPrompt (reconnecting first when the backend
    // holds no pending decision). The prompt is only ever raised by this explicit request.
    Q_INVOKABLE virtual void reviewIdentity(const QString& endpointId) { Q_UNUSED(endpointId); }
    Q_INVOKABLE virtual void decideIdentity(const QString& sessionId, bool accept, bool pin) {
        Q_UNUSED(sessionId);
        Q_UNUSED(accept);
        Q_UNUSED(pin);
    }

signals:
    void endpointsChanged();
    void workspacesChanged();  // workspaceInfos() or activeWorkspaceId() changed
    void topologyProfilesChanged();
    void shieldedChanged();
    void clipboardOfferChanged();
    void audioChanged();
    void coreStateChanged();
    void identityPromptChanged();
    // The backend's notion of the input focus changed without the shell asking (CLI, another client, reconnect).
    void focusChangedExternally(const QString& sessionId, const QString& tileId, quint64 windowId);
    // Core asked the shell to run a UI-only command; ShellController executes it.
    void uiCommandRequested(const QString& id, const QVariantMap& args);
    // level: info | success | warn | error
    void notification(const QString& level, const QString& title, const QString& body);

protected:
    void syncEndpoints(const QVariantList& rows);
    void setWorkspaces(std::vector<WorkspaceInfo> infos, const QString& activeId);
    void setTopologyProfiles(std::vector<rws::layout::TopologyProfile> profiles);
    void setShielded(bool s);
    void setClipboardOffer(const QVariantMap& o);
    void setAudio(const QVariantMap& a);
    void setCoreState(const QString& s);
    void setIdentityPrompt(const QVariantMap& p);

    VariantListModel m_endpoints, m_projections, m_remoteWindows;
    std::vector<WorkspaceInfo> m_workspaceInfos;
    std::vector<rws::layout::TopologyProfile> m_profiles;
    QString m_activeWorkspaceId;

private:
    QVariantMap m_endpointsById, m_clipboardOffer, m_audio, m_identityPrompt;
    QString m_coreState;
    bool m_shielded = false;
};

// Shared helpers.
namespace rws::shell {
QString idString(const rws::Uuid& u);
std::optional<rws::Uuid> parseUuid(const QString& s);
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
QString fitName(rws::layout::FitMode f);  // contain | cover | oneToOne | stretch
rws::layout::FitMode fitFromName(const QString& name);
}  // namespace rws::shell
