// First-run setup (design §12.1 Leader onboarding, §14.5, setup wizard notes): the non-UI half of
// OnboardingDialog.qml. Port probing for protocol auto-detection, the connection test with plain-language results,
// "start at login" (an XDG autostart entry) and the KDE "Caps Lock as Hyper" keyboard option.
#pragma once
#include <QElapsedTimer>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>

class ShellBackend;
class QTcpSocket;

class OnboardingController : public QObject {
    Q_OBJECT
    // {state: "" | "probing" | "done", host, results: [{protocol, port, open(bool), detail}], suggestion:
    //  "RDP" | "VNC" | "", hostAgent(bool: a RemoteWM host / companion answers on 47810), message}
    Q_PROPERTY(QVariantMap probe READ probe NOTIFY probeChanged)
    // {state: "" | "testing" | "ok" | "failed", endpointId, title, message, action: "" | "identity" | "password"}
    Q_PROPERTY(QVariantMap test READ test NOTIFY testChanged)
    Q_PROPERTY(bool startAtLogin READ startAtLogin NOTIFY changed)
    // "kde" | "gnome" | "other" (XDG_CURRENT_DESKTOP), for desktop-specific advice.
    Q_PROPERTY(QString desktop READ desktop CONSTANT)
    // The setup's page and its non-secret choices, kept here rather than in the dialog: a display hot-plug recreates
    // the shell's windows (and their dialogs), and the setup must continue where it was. Never a password or code.
    Q_PROPERTY(int page MEMBER m_page NOTIFY draftChanged)
    Q_PROPERTY(QVariantMap draft MEMBER m_draft NOTIFY draftChanged)

public:
    explicit OnboardingController(ShellBackend* backend, QObject* parent = nullptr);

    QVariantMap probe() const { return m_probe; }
    QVariantMap test() const { return m_test; }
    QString desktop() const;

    // Probes RDP 3389, VNC 5900 (reads the RFB banner) and the RemoteWM host port 47810 on `host`.
    Q_INVOKABLE void probeHost(const QString& host);
    // Connects the endpoint and follows its state until it is live, needs something, fails, or 30 s pass.
    Q_INVOKABLE void testEndpoint(const QString& endpointId);
    Q_INVOKABLE void cancelTest();
    Q_INVOKABLE void resetDraft() {
        m_page = 0;
        m_draft.clear();
        emit draftChanged();
    }
    Q_INVOKABLE void setDraftValue(const QString& key, const QVariant& value) {
        if (m_draft.value(key) == value)
            return;
        m_draft.insert(key, value);
        emit draftChanged();
    }

    // XDG autostart entry for remotewm-shell ($XDG_CONFIG_HOME/autostart/io.remotewm.Shell.desktop).
    bool startAtLogin() const;
    Q_INVOKABLE bool setStartAtLogin(bool on);

    // KDE Plasma: sets the keyboard option "Caps Lock is an additional Hyper" in kxkbrc (keeping the user's layouts)
    // with KConfig's change notification, which KWin applies at once. Returns "" on success, else what went wrong.
    Q_INVOKABLE QString applyCapsAsHyper();

    // Plain-language explanation for an endpoint state + detail (used by the test and by tests of this class).
    static QVariantMap explainState(const QString& state, const QString& detail);

    // For tests: where the autostart entry and the KDE keyboard config live.
    void setConfigDir(const QString& dir) { m_configDir = dir; }

signals:
    void probeChanged();
    void draftChanged();
    void testChanged();
    void changed();

private:
    void probeDone();
    void followTest();
    QString configDir() const;

    ShellBackend* m_backend;
    QVariantMap m_probe, m_test;
    QList<QPointer<QTcpSocket>> m_sockets;
    int m_pending = 0, m_probeGen = 0;
    QTimer m_testTimer;
    QElapsedTimer m_testClock;
    QString m_configDir;
    int m_page = 0;
    QVariantMap m_draft;
};
