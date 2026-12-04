// The only thing the QML UI and ShellController talk to. DemoBackend implements it with synthetic data;
// CoreBackend will implement it over rws-core IPC. State is pushed through the protected set*/sync helpers,
// actions are the pure virtuals. No call here may block on the network (design §20.2).
//
// Row shapes (QVariantMap keys) are documented next to each model accessor.
#pragma once
#include <QObject>
#include <QVariantList>
#include <QVariantMap>

#include "variant_list_model.h"

class ShellBackend : public QObject {
    Q_OBJECT
    // endpoint: id, name, alias, os(linux|windows|macos), protocol(RDP|VNC), sessionMode(session|console),
    //   sessionModeLabel("Session"|"Console mirror"), state(§10.4 label), stateDetail, freshness(live|quiet|
    //   suppressed|stale|cached|blocked|none), acceptsInput(bool), trustZone, protectedZone(bool), slot(int, 0=none),
    //   colour("#rrggbb"), latencyMs(int,-1 unknown), health(good|degraded|bad|unknown), frameAgeSec, address,
    //   surfaceId (FrameSourceRegistry key), canWake, capabilities[{key,label,supported,reason}],
    //   virtualDesktops[{id,name,mode,published,note}], audio(bool: currently the audio source)
    Q_PROPERTY(VariantListModel* endpoints READ endpoints CONSTANT)
    Q_PROPERTY(QVariantMap endpointsById READ endpointsById NOTIFY endpointsChanged)
    // workspace: id, name, slot, trustZone, protectedZone, bannerText, active, templateName,
    //   tiles[{endpointId,x,y,w,h}] (normalised, for overview minimaps)
    Q_PROPERTY(VariantListModel* workspaces READ workspaces CONSTANT)
    Q_PROPERTY(QVariantMap activeWorkspace READ activeWorkspace NOTIFY activeWorkspaceChanged)
    // display: id, name, x, y, width, height, primary  (one shell window per local display; MVP shows the primary)
    Q_PROPERTY(VariantListModel* displays READ displays CONSTANT)
    // tile (active workspace, solved geometry): id, endpointId, surfaceId, displayId, zoneIndex,
    //   x,y,w,h (normalised to the display work area), fitMode(contain|cover|oneToOne|stretch)
    Q_PROPERTY(VariantListModel* tiles READ tiles CONSTANT)
    // zone: id, index, x,y,w,h (normalised)
    Q_PROPERTY(VariantListModel* zones READ zones CONSTANT)
    // projection: id, endpointId, endpointName, name, mode, state
    Q_PROPERTY(VariantListModel* projections READ projections CONSTANT)
    // command: id, title, category, binding, enabled, reason (why disabled / unsupported)
    Q_PROPERTY(VariantListModel* commands READ commands CONSTANT)
    // remoteWindow (seamless mode): id, endpointId, surfaceId, title, app, sx,sy,sw,sh (source rect, remote px),
    //   x,y,w,h (requested local geometry), state(normal|minimised)
    Q_PROPERTY(VariantListModel* remoteWindows READ remoteWindows CONSTANT)

    Q_PROPERTY(QString focusedTileId READ focusedTileId NOTIFY focusChanged)
    Q_PROPERTY(QString previousTileId READ previousTileId NOTIFY focusChanged)
    Q_PROPERTY(QString maximisedTileId READ maximisedTileId NOTIFY maximisedTileIdChanged)
    Q_PROPERTY(bool shielded READ shielded NOTIFY shieldedChanged)
    Q_PROPERTY(bool seamless READ seamless NOTIFY seamlessChanged)
    // clipboardOffer: active, id, originName, originZone, targetName, targetZone, kind, sizeLabel (never content)
    Q_PROPERTY(QVariantMap clipboardOffer READ clipboardOffer NOTIFY clipboardOfferChanged)
    // audio: followFocus, pinnedEndpointId, mutedAll, sourceEndpointId, sourceName
    Q_PROPERTY(QVariantMap audio READ audio NOTIFY audioChanged)
    // endpoint rows also carry identityState: "" | "unverified" (first connection) | "changed" (pin mismatch).
    // identityPrompt: active, sessionId, endpointId, endpointName, address, protocol, fingerprint, pinnedFingerprint, subject,
    //   changed (true = differs from the pinned identity: fail closed until explicitly reviewed)
    Q_PROPERTY(QVariantMap identityPrompt READ identityPrompt NOTIFY identityPromptChanged)
    // "demo" | "connecting" | "connected" | "lost"
    Q_PROPERTY(QString coreState READ coreState NOTIFY coreStateChanged)

public:
    explicit ShellBackend(QObject* parent = nullptr);

    VariantListModel* endpoints() { return &m_endpoints; }
    VariantListModel* workspaces() { return &m_workspaces; }
    VariantListModel* displays() { return &m_displays; }
    VariantListModel* tiles() { return &m_tiles; }
    VariantListModel* zones() { return &m_zones; }
    VariantListModel* projections() { return &m_projections; }
    VariantListModel* commands() { return &m_commands; }
    VariantListModel* remoteWindows() { return &m_remoteWindows; }
    QVariantMap endpointsById() const { return m_endpointsById; }
    QVariantMap activeWorkspace() const { return m_activeWorkspace; }
    QString focusedTileId() const { return m_focusedTileId; }
    QString previousTileId() const { return m_previousTileId; }
    QString maximisedTileId() const { return m_maximisedTileId; }
    bool shielded() const { return m_shielded; }
    bool seamless() const { return m_seamless; }
    QVariantMap clipboardOffer() const { return m_clipboardOffer; }
    QVariantMap audio() const { return m_audio; }
    QString coreState() const { return m_coreState; }
    QVariantMap identityPrompt() const { return m_identityPrompt; }
    // Answer to identityPrompt. accept=false keeps the session blocked/disconnected. pin remembers the fingerprint.
    // Ask to review the identity an endpoint presented: fills identityPrompt (reconnecting first when core holds no
    // pending decision). The prompt is only ever raised by this explicit request.
    Q_INVOKABLE virtual void reviewIdentity(const QString& endpointId) { Q_UNUSED(endpointId); }
    Q_INVOKABLE virtual void decideIdentity(const QString& sessionId, bool accept, bool pin) { Q_UNUSED(sessionId); Q_UNUSED(accept); Q_UNUSED(pin); }

    Q_INVOKABLE QVariantMap endpoint(const QString& id) const { return m_endpointsById.value(id).toMap(); }
    // Endpoint shown by the focused tile ({} when none).
    Q_INVOKABLE QVariantMap focusedEndpoint() const;

    // ---- actions (all asynchronous; results arrive as model/property changes or notification()) ----
    // Returns false when the command is unknown/unsupported/disabled; the backend also emits notification().
    Q_INVOKABLE virtual bool invokeCommand(const QString& id, const QVariantMap& args = {}) = 0;
    // target: tile id, or "window:<remoteWindowId>" in seamless mode.
    // unicode: scalar the key produced (0 = none), a fallback for keys without a physical mapping.
    // qtKey: Qt::Key; nativeScanCode: platform scancode (0 if unknown); modifiers: Qt::KeyboardModifiers.
    virtual void sendKey(const QString& target, int qtKey, quint32 nativeScanCode, int modifiers, bool pressed, quint32 unicode = 0) = 0;
    // kind: 0 move, 1 press, 2 release, 3 wheel. x,y in remote framebuffer pixels. buttons: Qt::MouseButtons
    // currently down; button: the Qt::MouseButton that changed (press/release).
    Q_INVOKABLE virtual void sendPointer(const QString& target, int kind, double x, double y, int buttons, int button,
                                         double wheelDx, double wheelDy) = 0;
    // Safe focus transition step 2–4 (§12.5): release every key/button held on the target.
    Q_INVOKABLE virtual void releaseAllInput(const QString& target) = 0;
    // Creates an endpoint from a spec {name,protocol,host,port,username,sessionMode,wolMac,trustZone}. Returns a
    // request id to pair with exactly one submitSecret() (empty on validation failure; notification() explains).
    Q_INVOKABLE virtual QString addEndpoint(const QVariantMap& spec) = 0;
    // One-shot secret delivery straight to the vault path; must not be logged or retained by the backend object.
    Q_INVOKABLE virtual void submitSecret(const QString& requestId, const QString& secret) = 0;
    // Seamless window gestures initiated locally.
    Q_INVOKABLE virtual void windowMoveRequested(const QString& windowId, int x, int y) = 0;
    Q_INVOKABLE virtual void windowResizeRequested(const QString& windowId, int width, int height) = 0;
    Q_INVOKABLE virtual void windowCloseRequested(const QString& windowId) = 0;
    Q_INVOKABLE virtual void windowActivateRequested(const QString& windowId) = 0;

signals:
    void endpointsChanged();
    void activeWorkspaceChanged();
    void focusChanged();
    void maximisedTileIdChanged();
    void shieldedChanged();
    void seamlessChanged();
    void clipboardOfferChanged();
    void audioChanged();
    void coreStateChanged();
    void identityPromptChanged();
    // Core asked the shell to run a UI-only command (view.*); ShellController executes it.
    void uiCommandRequested(const QString& id, const QVariantMap& args);
    // level: info | success | warn | error
    void notification(const QString& level, const QString& title, const QString& body);

protected:
    void syncEndpoints(const QVariantList& rows);
    void syncWorkspaces(const QVariantList& rows, const QString& activeId);
    void setFocus(const QString& tileId, const QString& previousTileId);
    void setMaximisedTileId(const QString& id);
    void setShielded(bool s);
    void setSeamless(bool s);
    void setClipboardOffer(const QVariantMap& o);
    void setAudio(const QVariantMap& a);
    void setCoreState(const QString& s);
    void setIdentityPrompt(const QVariantMap& p);

    VariantListModel m_endpoints, m_workspaces, m_displays, m_tiles, m_zones, m_projections, m_commands, m_remoteWindows;

private:
    QVariantMap m_endpointsById, m_activeWorkspace, m_clipboardOffer, m_audio, m_identityPrompt;
    QString m_focusedTileId, m_previousTileId, m_maximisedTileId, m_coreState;
    bool m_shielded = false, m_seamless = false;
};
