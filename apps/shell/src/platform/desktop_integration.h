// Desktop integration of remotewm-shell on Linux (session D-Bus): one instance per user, the global Leader through
// the XDG GlobalShortcuts portal, freedesktop notifications, and starting the remotewm-core user service.
// Every piece reports what it could do as a plain state string; nothing here is required for the shell to work.
// Portal requests are attributed to io.remotewm.Shell (registered with org.freedesktop.host.portal.Registry before
// the first one; the Wayland app id is the same, through QGuiApplication::desktopFileName()).
// Built without Qt6DBus (or off Linux) all of it reports "unavailable".
#pragma once
#include <QObject>
#include <QString>
#include <QVariantMap>
#include <memory>

class DesktopIntegration : public QObject {
    Q_OBJECT
    // "off" | "unavailable: <why>" | "binding" | "bound: <trigger>" | "refused: <why>"
    Q_PROPERTY(QString globalLeaderState READ globalLeaderState NOTIFY changed)
    Q_PROPERTY(bool globalLeaderBound READ globalLeaderBound NOTIFY changed)

public:
    static constexpr const char* kAppId = "io.remotewm.Shell";
    static constexpr const char* kServiceName = "io.remotewm.Shell";
    static constexpr const char* kObjectPath = "/io/remotewm/Shell";

    explicit DesktopIntegration(QObject* parent = nullptr);
    ~DesktopIntegration() override;

    // Windows uses a per-session lock and local pipe. On Linux the shell owns io.remotewm.Shell on the session bus and
    // exports Activate() / Invoke(command). False when another remotewm-shell already owns it: `command` ("" = just
    // raise it) was handed to that one instead. True also when there is no session bus (nothing to coordinate with).
    bool claimInstance(const QString& command);

    // Windows uses RegisterHotKey. On Linux, binds the Leader as a global shortcut ("leader") through the
    // GlobalShortcuts portal. `trigger` is a Qt portable sequence ("Ctrl+Space"); the portal gets it as a preferred
    // trigger in the shortcuts-spec form ("CTRL+space"). Re-binding with another trigger re-creates the session. The
    // compositor / user may pick another trigger or none.
    void bindGlobalLeader(const QString& trigger, const QString& description);
    void unbindGlobalLeader();
    QString globalLeaderState() const { return m_globalState; }
    bool globalLeaderBound() const { return m_globalState.startsWith(QStringLiteral("bound")); }

    // freedesktop notification (org.freedesktop.Notifications). level: info | success | warn | error.
    void notify(const QString& level, const QString& title, const QString& body);

    // Plasma: asks KWin (a one-shot KWin script over D-Bus) to activate RemoteWM's window. For a global Leader
    // pressed while another application has the focus: Plasma's portal gives no xdg-activation token, and KWin's
    // focus stealing prevention keeps the other window active otherwise. False when KWin's scripting is not there.
    bool activateOwnWindowOnKWin();

    // systemd --user: start remotewm-core.service when it is installed (packaged layout). Asynchronous; false when
    // there is no user manager or no such unit.
    bool startCoreService();

    // "Qt portable sequence" -> shortcuts-spec trigger ("Ctrl+Alt+Space" -> "CTRL+ALT+space"); "" when it has none.
    static QString portalTrigger(const QString& portableSequence);

signals:
    void changed();
    // Another `remotewm-shell [--onboarding|--report-problem]` asked this instance to act ("" = raise the window).
    void commandRequested(const QString& command);
    // The global Leader fired while the shell did not have the keyboard. `activationToken` (xdg-activation, may be
    // empty) lets the shell raise its window on Wayland.
    void globalLeaderActivated(const QString& activationToken);

public:
    struct Impl;

private:
    void registerAppId();
    void setGlobalState(const QString& s);
    QString m_globalState;
    std::unique_ptr<Impl> d;
};
