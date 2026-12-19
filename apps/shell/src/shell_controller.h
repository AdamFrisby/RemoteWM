// Input side of the shell (design §12, §13, §28): every key and pointer event goes through
// remotewm::input::InputRouter; the actions it returns are the only things that reach a backend. Also owns the local
// UI state (overview, palette, dialogs) and the single command path shared by Leader bindings, the palette,
// QML buttons and commands forwarded by remotewm-core.
#pragma once
#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QTimer>
#include <QVariantList>
#include <functional>

#include "qt_input.h"
#include "remotewm/input/router.h"
#include "shell_backend.h"
#include "shell_settings.h"
#include "workspace_controller.h"

class QKeyEvent;
class QQuickWindow;

// Desktop mode (ADR 0010) plugs its window manager in here: the DesktopController sees keys before the input
// router does and owns the "desktop.*" commands. ShellController stays the only path to the backend's input.
class DesktopHooks {
public:
    virtual ~DesktopHooks() = default;
    // A key event before routing. True = consumed by the window manager: it never reaches a remote.
    virtual bool desktopKey(const remotewm::input::KeyEvent& ev, int qtKey, int qtModifiers) = 0;
    // Run a "desktop.*" command; false when unknown or not possible.
    virtual bool desktopCommand(const QString& id, const QVariantMap& args) = 0;
    // Palette rows for the window manager: [{id, title, binding}].
    virtual QVariantList desktopCommands() const = 0;
    virtual QVariantList desktopSearchItems() const { return {}; }
    // True when the held modifiers (remotewm::input Mod* bits of Shift / Ctrl / Alt) could still become one of the
    // window manager's shortcuts ("Alt" before "Alt+Tab"). ShellController then holds such a modifier back from
    // the remote until the next key decides, so a remote never sees a bare modifier tap around a shortcut.
    virtual bool desktopChordPrefix(std::uint32_t /*heldMods*/) const { return false; }
    // The endpoint the user is looking at when nothing is focused the tile way: the active window's endpoint, else
    // the endpoint whose remote desktop is the current virtual desktop ("" = none). Commands that act on "this
    // endpoint" (inspect, edit, identity review, connect) use it in desktop mode.
    virtual QString contextEndpointId() const { return {}; }
};

class ShellController : public QObject {
    Q_OBJECT
    // Display mode: "tiles" (the tile workspace) | "desktop" (window manager for remote windows, ADR 0010).
    Q_PROPERTY(bool fullscreen READ fullscreen WRITE setFullscreen NOTIFY fullscreenChanged)
    Q_PROPERTY(QString mode READ mode NOTIFY modeChanged)
    Q_PROPERTY(bool desktopMode READ desktopMode NOTIFY modeChanged)
    Q_PROPERTY(QString view READ view NOTIFY uiChanged)  // "workspace" | "overview"
    Q_PROPERTY(bool paletteOpen READ paletteOpen NOTIFY uiChanged)
    Q_PROPERTY(QString paletteMode READ paletteMode NOTIFY uiChanged)  // "commands" | "specialKeys"
    Q_PROPERTY(bool inspectorOpen READ inspectorOpen NOTIFY uiChanged)
    Q_PROPERTY(QString inspectorEndpointId READ inspectorEndpointId NOTIFY uiChanged)
    Q_PROPERTY(bool zoneEditOpen READ zoneEditOpen NOTIFY uiChanged)
    Q_PROPERTY(bool workspacesOpen READ workspacesOpen NOTIFY uiChanged)
    Q_PROPERTY(bool addEndpointOpen READ addEndpointOpen NOTIFY uiChanged)
    Q_PROPERTY(bool identityOpen READ identityOpen NOTIFY uiChanged)
    Q_PROPERTY(bool enrolOpen READ enrolOpen NOTIFY uiChanged)
    // First-run setup (onboarding.open) and "Report a problem" (support.report) dialogs.
    Q_PROPERTY(bool onboardingOpen READ onboardingOpen NOTIFY uiChanged)
    Q_PROPERTY(bool reportOpen READ reportOpen NOTIFY uiChanged)
    // The next key press is captured as a Leader candidate (setup's "press the key you want") instead of routed.
    Q_PROPERTY(bool capturingChord READ capturingChord NOTIFY uiChanged)
    // The Leader as a Qt portable sequence ("Ctrl+Space"), for the settings file and the global-shortcut portal.
    Q_PROPERTY(QString leaderSequence READ leaderSequence NOTIFY leaderConfigChanged)
    // Endpoint being edited in the add/edit dialog ("" = adding a new one) and the endpoint the enrol dialog
    // associates the companion with ("" = none: a wake relay).
    Q_PROPERTY(QString editEndpointId READ editEndpointId NOTIFY uiChanged)
    Q_PROPERTY(QString enrolEndpointId READ enrolEndpointId NOTIFY uiChanged)
    Q_PROPERTY(bool localUiActive READ localUiActive NOTIFY uiChanged)
    Q_PROPERTY(bool seamless READ seamless NOTIFY uiChanged)
    // Display whose window hosts the transient local UI (palette, dialogs, HUD).
    Q_PROPERTY(int uiDisplay READ uiDisplay NOTIFY uiChanged)
    Q_PROPERTY(bool leaderPending READ leaderPending NOTIFY leaderChanged)
    Q_PROPERTY(bool hudVisible READ hudVisible NOTIFY leaderChanged)
    Q_PROPERTY(QString leaderLabel READ leaderLabel NOTIFY leaderConfigChanged)
    Q_PROPERTY(QVariantList leaderHints READ leaderHints NOTIFY leaderConfigChanged)
    // LocalCommand | RemoteFocused | RemoteExclusive | NoTarget | Shielded  (§12.4) — straight from the router.
    Q_PROPERTY(QString inputOwner READ inputOwner NOTIFY inputOwnerChanged)
    Q_PROPERTY(QString targetEndpointId READ targetEndpointId NOTIFY inputOwnerChanged)
    Q_PROPERTY(
        QString targetWindowId READ targetWindowId NOTIFY inputOwnerChanged)  // seamless window owning input, or ""
    Q_PROPERTY(bool pointerCaptured READ pointerCaptured NOTIFY inputOwnerChanged)
    Q_PROPERTY(bool pointerRelative READ pointerRelative NOTIFY inputOwnerChanged)
    Q_PROPERTY(QString hoverCandidateTileId READ hoverCandidateTileId NOTIFY hoverChanged)
    // Native text entry (add-endpoint dialog) is active: keys go to the focused QML text field.
    Q_PROPERTY(bool textEntryActive READ textEntryActive WRITE setTextEntryActive NOTIFY uiChanged)
    // What the host platform lets the shell capture, disclosed honestly (INP-015).
    Q_PROPERTY(QStringList inputDisclosure READ inputDisclosure NOTIFY inputOwnerChanged)

public:
    ShellController(ShellBackend* backend, WorkspaceController* workspace, ShellSettings* settings,
                    QObject* parent = nullptr);
    ~ShellController() override;

    QString view() const { return m_view; }
    bool paletteOpen() const { return m_palette; }
    QString paletteMode() const { return m_paletteMode; }
    bool inspectorOpen() const { return m_inspector; }
    QString inspectorEndpointId() const { return m_inspectorEndpoint; }
    bool zoneEditOpen() const { return m_zoneEdit; }
    bool workspacesOpen() const { return m_workspaces; }
    bool addEndpointOpen() const { return m_addEndpoint; }
    bool identityOpen() const { return m_identity; }
    bool enrolOpen() const { return m_enrol; }
    bool onboardingOpen() const { return m_onboarding; }
    bool reportOpen() const { return m_report; }
    bool capturingChord() const { return m_captureChord; }
    QString leaderSequence() const;
    // Sets the Leader from a Qt portable sequence ("Ctrl+Space", "F13", "CapsLock"); false when it is not a usable
    // chord (no key, or a key the input layer cannot name).
    Q_INVOKABLE bool setLeaderSequence(const QString& sequence);
    // Setup: capture the next key press (with its modifiers) as chordCaptured(); Esc cancels.
    Q_INVOKABLE void beginChordCapture();
    Q_INVOKABLE void cancelChordCapture();
    // The global Leader (desktop shortcut portal) fired: the same as pressing the Leader chord here, including
    // <Leader><Leader> while the prefix is pending.
    void globalLeaderPressed();
    QString editEndpointId() const { return m_editEndpoint; }
    QString enrolEndpointId() const { return m_enrolEndpoint; }
    bool seamless() const { return m_seamless; }
    QString mode() const { return m_desktop ? QStringLiteral("desktop") : QStringLiteral("tiles"); }
    bool desktopMode() const { return m_desktop; }
    bool fullscreen() const { return m_fullscreen; }
    void setFullscreen(bool enabled);
    static bool reservedChord(remotewm::input::KeyChord chord);
    // Switches the display mode and rebuilds the per-display windows.
    Q_INVOKABLE bool setMode(const QString& mode);
    void setFilePasteHandler(std::function<bool(const QString&)> handler) { m_filePaste = std::move(handler); }
    void setDesktopHooks(DesktopHooks* hooks) { m_desktopHooks = hooks; }
    // Releases whatever the current target holds (a window-manager chord used modifiers the remote saw go down).
    void releaseHeldInput();
    // Send the deferred Meta press through the usual router once a guest binding has been identified.
    void forwardMeta(const remotewm::input::KeyEvent& press);
    int uiDisplay() const;
    // The shell's own transient UI (palette, dialogs, overview of the tile workspace).
    bool shellUiActive() const {
        return m_view != QLatin1String("workspace") || m_palette || m_inspector || m_zoneEdit || m_workspaces ||
               m_addEndpoint || m_identity || m_enrol || m_onboarding || m_report;
    }
    bool localUiActive() const { return shellUiActive() || m_desktopUi; }
    // Desktop mode: one of the window manager's overlays (switcher, overview, launcher, a panel popup) holds the
    // keyboard, so nothing is forwarded to a remote while it is up.
    Q_INVOKABLE void setDesktopUiActive(bool active);
    bool leaderPending() const { return m_leaderPending; }
    bool hudVisible() const { return m_hud; }
    QString leaderLabel() const;
    QVariantList leaderHints() const;
    QString inputOwner() const { return m_inputOwner; }
    QString targetEndpointId() const { return m_targetEndpoint; }
    QString targetWindowId() const { return m_activeWindow; }
    bool pointerCaptured() const { return m_captured; }
    bool pointerRelative() const { return m_captured && m_relative; }
    QString hoverCandidateTileId() const { return m_hoverTile; }
    bool textEntryActive() const { return m_textEntry; }
    void setTextEntryActive(bool a);
    QStringList inputDisclosure() const;

    void setLeaderChord(remotewm::input::KeyChord chord);
    remotewm::input::KeyChord leaderChord() const { return m_router.leader().config().leader; }
    void setLeaderTiming(std::uint64_t timeoutMs, std::uint64_t hudDelayMs);
    // Platform adapter for grabs/capture (nullptr in tests: grabs are then logical only).
    void setPlatformAdapter(remotewm::shell::QtInputPlatformAdapter* adapter, bool windowedCapture,
                            bool disableCapture);
    void nativeRelativeMotion(double dx, double dy);  // relative motion from the platform's pointer lock
    void setFollowWindowActivation(bool follow) { m_followActivation = follow; }
    Q_INVOKABLE void setUiDisplay(int displayIndex);
    remotewm::input::InputRouter& router() { return m_router; }
    ShellBackend* backend() const { return m_backend; }

    // Run a command by stable id — the one path for Leader bindings, the palette, buttons and remotewm-core.
    Q_INVOKABLE bool invoke(const QString& id, const QVariantMap& args = {});
    // Ranked palette entries {id,args,title,subtitle,binding,enabled,reason,kind}.
    Q_INVOKABLE QVariantList paletteSearch(const QString& query, int limit = 12) const;
    // command: id, title, category, binding, enabled, reason
    Q_INVOKABLE QVariantList commandList() const;
    Q_INVOKABLE void closeTransient();  // close palette/switcher/zone editor/dialog/inspector/overview
    Q_INVOKABLE void openInspector(const QString& endpointId);
    // Pointer over a tile's surface, already mapped to remote framebuffer pixels through remotewm::layout::tileToRemote
    // (x<0 => outside the content rectangle). kind: 0 move, 1 press, 2 release, 3 wheel.
    Q_INVOKABLE void tilePointer(const QString& tileId, int kind, double rx, double ry, int buttons, int button,
                                 double wheelDx, double wheelDy);
    // Same for a seamless window; coordinates are in the window row's pixel source space.
    Q_INVOKABLE void windowPointer(const QString& windowId, int kind, double rx, double ry, int buttons, int button,
                                   double wheelDx, double wheelDy);
    Q_INVOKABLE void windowActivated(const QString& windowId);  // a seamless window became the active local window
    Q_INVOKABLE void windowDeactivated(const QString& windowId);
    Q_INVOKABLE void commitInputMethod(const QString& text);
    Q_INVOKABLE void enterLeader();  // programmatic leader (on-screen affordance)

    // Returns true when the event was consumed (not to be delivered to QML).
    bool handleKey(QKeyEvent* ev);
    // Same, from already-normalised values (tests and the Qt path share this).
    bool processKey(const remotewm::input::KeyEvent& rawEv, int qtKey, int qtModifiers, const QString& text);
    // Desktop mode: modifier presses held back from the remote (see DesktopHooks::desktopChordPrefix) are sent
    // now, in order. Called before anything else the remote must see them for (a key, a click, the wheel).
    void flushDeferredModifiers();
    int deferredModifierCount() const { return static_cast<int>(m_deferredMods.size()); }
    bool eventFilter(QObject* watched, QEvent* event) override;

signals:
    void fullscreenChanged();
    void returnToHost();
    void modeChanged();
    // A key press was forwarded to this remote window (desktop mode: "shared with <name>" notice).
    void windowKeySent(const QString& windowId);
    void uiChanged();
    void leaderChanged();
    void leaderConfigChanged();
    void inputOwnerChanged();
    void hoverChanged();
    // Key for local UI (palette, overview, zone editor, switcher, shield) — delivered regardless of QML focus.
    void localKey(int key, int modifiers, const QString& text);
    void leaderCancelled(const QString& reason);
    // Brief confirmation when the input target changes (§12.5 step 6).
    void targetConfirmed(const QString& tileId);
    // beginChordCapture(): the key pressed. `sequence` is a Qt portable sequence ("" = cancelled / not usable).
    void chordCaptured(const QString& sequence, const QString& label);

private:
    struct CommandDef {
        QString id, title, category, keys;
    };
    void setFlag(bool& flag, bool value);
    void closeAllExcept(bool* keep);
    void execute(const remotewm::input::Actions& actions);
    void syncSessions();
    void syncTarget();
    void reportFocus();
    void updateLeaderState(
        const char* endReason);  // endReason: why prefix mode ended without a command (nullptr = it ran one)
    void applyHoverSetting();
    void tick();
    void setView(const QString& view);
    bool runShellCommand(const QString& id, const QVariantMap& args, bool* handled);
    bool sendSpecialKey(const QString& key);
    bool toggleCapture();
    void pointerEvent(const QString& session, const QString& tileId, quint64 windowId, const QString& surfaceId,
                      int kind, double rx, double ry, int button, double wheelDx, double wheelDy);
    QString endpointForSession(const QString& sessionId) const;
    QVariantMap targetEndpoint() const;
    // The tile focus, else (desktop mode) DesktopHooks::contextEndpointId().
    QVariantMap contextEndpoint() const;
    quint64 windowNumber(const QString& windowId) const;
    std::uint64_t nowNs() const { return static_cast<std::uint64_t>(m_clock.nsecsElapsed()); }
    const std::vector<CommandDef>& commandDefs() const;
    QString bindingFor(const QString& commandId) const;
    QVariantList specialKeyRows(const QString& query) const;

    ShellBackend* m_backend;
    WorkspaceController* m_workspace;
    ShellSettings* m_settings;
    mutable remotewm::input::InputRouter m_router;  // leader()/hover() accessors are non-const in the library
    remotewm::shell::QtInputPlatformAdapter* m_adapter = nullptr;
    void updateShortcutCapture();
    void escapeToHost();
    bool m_fullscreen = false, m_windowedCapture = false, m_disableCapture = false, m_hostActive = false;
    QElapsedTimer m_clock;
    QTimer m_tick;
    bool m_hud = false, m_leaderPending = false;
    struct DeferredKey {
        remotewm::input::KeyEvent ev;
        int qtKey = 0, qtModifiers = 0;
    };
    std::optional<DeferredKey> m_pendingMeta;
    remotewm::input::Usage m_captureMeta = remotewm::input::kNoUsage;
    bool m_metaTapCandidate = false;
    QSet<quint32> m_reservedKeys;
    bool routeKey(const remotewm::input::KeyEvent& rawEv, int qtKey, int qtModifiers, const QString& text);
    std::vector<DeferredKey> m_deferredMods;  // modifier presses not yet sent: they may start a WM shortcut
    QSet<quint32> m_swallowedMods;            // modifier usages whose press a WM shortcut used up (release too)
    std::uint32_t m_physMods = 0,
                  m_staleMods = 0;  // modifier bits physically held / held but never sent to the current target
    QString m_view = QStringLiteral("workspace"), m_paletteMode = QStringLiteral("commands");
    bool m_palette = false, m_inspector = false, m_zoneEdit = false, m_workspaces = false, m_addEndpoint = false,
         m_textEntry = false, m_identity = false, m_enrol = false, m_onboarding = false, m_report = false,
         m_captureChord = false;
    QString m_editEndpoint, m_enrolEndpoint;
    QString m_pointerWindow;  // seamless window (or popup) the pointer event being routed came from
    bool m_seamless = false, m_followActivation = true;
    bool m_desktopUi = false;
    bool m_desktop = false;  // desktop mode: remote windows are items of the per-display desktop surfaces
    std::function<bool(const QString&)> m_filePaste;
    DesktopHooks* m_desktopHooks = nullptr;
    bool windowInput() const { return m_seamless || m_desktop; }  // remote windows can own input
    int m_uiDisplay = -1;
    QString m_inspectorEndpoint;
    QString m_inputOwner = QStringLiteral("NoTarget"), m_targetEndpoint;
    bool m_pasteShortcut = false;
    QString m_activeWindow;            // seamless window that currently owns local keyboard focus
    QString m_pendingExternalSession;  // focus core reported before its tile existed
    QString m_pointerTile;             // tile the pointer event being routed came from
    QString m_hoverTile;
    bool m_captured = false, m_relative = false;
    double m_relAccumX = 0, m_relAccumY = 0;  // fractional relative motion not yet sent
    QHash<QString, bool> m_eligible;          // session id -> can receive input
    QHash<QString, QString> m_presets;        // session id -> modifier preset applied
    FocusReport m_lastReport;
    bool m_haveReport = false;
    QPointF m_lastGlobalPos;
};
