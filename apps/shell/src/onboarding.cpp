#include "onboarding.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QSaveFile>
#include <QSettings>
#include <QStandardPaths>
#include <QTcpSocket>
#include <algorithm>

#if REMOTEWM_SHELL_HAVE_DBUS
#include <QDBusConnection>
#include <QDBusInterface>
#endif

#include "remotewm/base/log.h"
#include "shell_backend.h"

namespace {
QString S(const char* s) {
    return QString::fromUtf8(s);
}
constexpr int kProbeTimeoutMs = 2500;
constexpr int kTestTimeoutMs = 30000;
}  // namespace

OnboardingController::OnboardingController(ShellBackend* backend, QObject* parent)
    : QObject(parent), m_backend(backend) {
    m_testTimer.setInterval(250);
    connect(&m_testTimer, &QTimer::timeout, this, &OnboardingController::followTest);
}

QString OnboardingController::desktop() const {
    const QString d = qEnvironmentVariable("XDG_CURRENT_DESKTOP").toLower();
    return d.contains(S("kde")) ? S("kde") : d.contains(S("gnome")) ? S("gnome") : S("other");
}

QString OnboardingController::configDir() const {
    return m_configDir.isEmpty() ? QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation)
                                 : m_configDir;
}

// ---------------------------------------------------------------- protocol auto-detection

void OnboardingController::probeHost(const QString& hostIn) {
    const QString host = hostIn.trimmed();
    for (const auto& s : m_sockets)
        if (s)
            s->deleteLater();
    m_sockets.clear();
    const int gen = ++m_probeGen;
    if (host.isEmpty()) {
        m_probe = {};
        emit probeChanged();
        return;
    }
    struct Port {
        const char* protocol;
        quint16 port;
    };
    static const Port ports[] = {{"RDP", 3389}, {"VNC", 5900}, {"RemoteWM host", 47810}};
    QVariantList results;
    for (const Port& p : ports)
        results << QVariantMap{
            {S("protocol"), S(p.protocol)}, {S("port"), p.port}, {S("open"), false}, {S("detail"), S("checking…")}};
    m_probe = {{S("state"), S("probing")}, {S("host"), host}, {S("results"), results}};
    m_pending = static_cast<int>(std::size(ports));
    emit probeChanged();
    for (int i = 0; i < static_cast<int>(std::size(ports)); ++i) {
        auto* sock = new QTcpSocket(this);
        m_sockets << sock;
        auto finishOne = [this, gen, i, sock](bool open, const QString& detail) {
            if (gen != m_probeGen || sock->property("rwDone").toBool())
                return;
            sock->setProperty("rwDone", true);
            QVariantList r = m_probe.value(S("results")).toList();
            QVariantMap row = r[i].toMap();
            row[S("open")] = open;
            row[S("detail")] = detail;
            r[i] = row;
            m_probe[S("results")] = r;
            sock->abort();
            sock->deleteLater();
            if (--m_pending == 0)
                probeDone();
            else
                emit probeChanged();
        };
        const bool vnc = ports[i].port == 5900;
        connect(sock, &QTcpSocket::connected, this, [sock, vnc, finishOne] {
            if (!vnc)
                finishOne(true, S("answers"));
            // VNC: wait for the "RFB 003.00x" greeting to tell a VNC server from anything else on the port.
        });
        connect(sock, &QTcpSocket::readyRead, this, [sock, finishOne] {
            const QByteArray hello = sock->peek(12);
            if (hello.size() >= 4)
                finishOne(true, hello.startsWith("RFB ")
                                    ? S("VNC server (") + QString::fromLatin1(hello.trimmed()) + S(")")
                                    : S("answers, but not with a VNC greeting"));
        });
        connect(sock, &QTcpSocket::errorOccurred, this, [sock, finishOne](QAbstractSocket::SocketError e) {
            finishOne(false, e == QAbstractSocket::ConnectionRefusedError ? S("closed (connection refused)")
                             : e == QAbstractSocket::HostNotFoundError    ? S("host name not found")
                                                                          : sock->errorString());
        });
        QTimer::singleShot(kProbeTimeoutMs, sock, [sock, vnc, finishOne] {
            if (sock->state() == QAbstractSocket::ConnectedState)
                finishOne(true, vnc ? S("answers, but sent no VNC greeting") : S("answers"));
            else
                finishOne(false, S("no answer (filtered or offline)"));
        });
        sock->connectToHost(host, ports[i].port);
    }
}

void OnboardingController::probeDone() {
    const QVariantList r = m_probe.value(S("results")).toList();
    auto open = [&r](int i) { return r[i].toMap().value(S("open")).toBool(); };
    const bool rdp = open(0), vncBanner = r[1].toMap().value(S("detail")).toString().startsWith(S("VNC server")),
               agent = open(2);
    QString suggestion, message;
    if (rdp && vncBanner) {
        suggestion = S("RDP");
        message =
            S("RDP and VNC both answer. RDP is suggested (a session of its own, sound, resizing); choose VNC "
              "to see and control the screen that is physically on.");
    } else if (rdp) {
        suggestion = S("RDP");
        message = S("An RDP server answers on port 3389.");
    } else if (vncBanner) {
        suggestion = S("VNC");
        message = S("A VNC server answers on port 5900.");
    } else if (open(1)) {
        message = S("Something answers on port 5900 but it is not a VNC server.");
    } else {
        message = r[0].toMap().value(S("detail")).toString() == S("host name not found")
                      ? S("That host name does not resolve. Check the spelling, or use the IP address.")
                      : S("Neither RDP (3389) nor VNC (5900) answers. Turn on remote desktop on that machine "
                          "(KDE: System Settings › Remote Desktop; GNOME: Settings › Sharing; Windows: Settings › "
                          "Remote Desktop) or check its firewall, then probe again.");
    }
    if (agent)
        message += S(" A RemoteWM host answers on 47810: pair it below for seamless windows and sign-in.");
    m_probe[S("state")] = S("done");
    m_probe[S("suggestion")] = suggestion;
    m_probe[S("hostAgent")] = agent;
    m_probe[S("message")] = message;
    emit probeChanged();
}

// ---------------------------------------------------------------- connection test

QVariantMap OnboardingController::explainState(const QString& state, const QString& detail) {
    auto out = [](const char* st, const QString& title, const QString& message, const char* action = "") {
        return QVariantMap{{S("state"), S(st)}, {S("title"), title}, {S("message"), message}, {S("action"), S(action)}};
    };
    const QString d = detail.toLower();
    if (state == S("Live") || state == S("Background") || state == S("Output paused"))
        return out("ok", S("Connected"), S("The remote screen is live."));
    if (state == S("Identity not trusted") || state == S("Identity changed"))
        return out("failed", S("Check the machine's identity"),
                   S("The server presented a certificate RemoteWM has not seen before. Compare its fingerprint with "
                     "the one shown on that machine, then trust it."),
                   "identity");
    // Checked before "Authentication required": core reports a refused insecure VNC auth in that state too.
    if (d.contains(S("unencrypted")) || d.contains(S("insecure")))
        return out("failed", S("The connection would not be encrypted"),
                   S("This VNC server only offers unencrypted authentication (typical for x11vnc and desktop "
                     "sharing on a LAN). On a trusted network, edit the machine and allow unencrypted; otherwise use "
                     "RDP, an SSH tunnel or the RemoteWM host."),
                   "edit");
    if (state == S("Authentication required"))
        return out("failed", S("The password was not accepted"),
                   d.contains(S("rejected")) ? S("The server rejected the user name or password. Edit the machine "
                                                 "and enter them again.")
                                             : S("The server needs a password: edit the machine and enter it."),
                   "password");
    if (d.contains(S("h.264")) || d.contains(S("avc420")))
        return out("failed", S("This server needs H.264"),
                   S("The server only sends H.264 video, which this build cannot decode. Use VNC for this machine, or "
                     "the RemoteWM host."));
    if (d.contains(S("refused")) || d.contains(S("unreachable")) || d.contains(S("timed out")) ||
        d.contains(S("timeout")) || state == S("Offline") || state == S("Sleeping"))
        return out("failed", S("Cannot reach the machine"),
                   S("No connection: ") + (detail.isEmpty() ? state : detail) +
                       S(". Check that the machine is on, the address and port are right, and remote access is "
                         "enabled there."));
    if (state == S("Error"))
        return out("failed", S("Connection failed"), detail.isEmpty() ? S("The session ended with an error.") : detail);
    return out("testing", S("Connecting…"), detail.isEmpty() ? state : state + S(": ") + detail);
}

void OnboardingController::testEndpoint(const QString& endpointId) {
    if (endpointId.isEmpty())
        return;
    m_test = {{S("state"), S("testing")},
              {S("endpointId"), endpointId},
              {S("title"), S("Connecting…")},
              {S("message"), QString()},
              {S("action"), QString()}};
    emit testChanged();
    m_backend->invokeCommand(S("session.reconnect"), {{S("endpointId"), endpointId}});
    m_testClock.start();
    m_testTimer.start();
}

void OnboardingController::cancelTest() {
    m_testTimer.stop();
    m_test = {};
    emit testChanged();
}

void OnboardingController::followTest() {
    const QString id = m_test.value(S("endpointId")).toString();
    const QVariantMap ep = m_backend->endpoint(id);
    if (ep.isEmpty()) {
        m_testTimer.stop();
        m_test[S("state")] = S("failed");
        m_test[S("title")] = S("The machine was removed");
        emit testChanged();
        return;
    }
    QVariantMap e = explainState(ep.value(S("state")).toString(), ep.value(S("stateDetail")).toString());
    // Give a fresh connection a moment before calling "Offline" a failure: the first seconds go through it.
    if (e.value(S("state")) == S("failed") && e.value(S("action")).toString().isEmpty() && m_testClock.elapsed() < 4000)
        e[S("state")] = S("testing");
    if (e.value(S("state")) == S("testing") && m_testClock.elapsed() > kTestTimeoutMs) {
        e = QVariantMap{{S("state"), S("failed")},
                        {S("title"), S("No answer after 30 seconds")},
                        {S("message"), S("Last state: ") + ep.value(S("state")).toString() +
                                           (ep.value(S("stateDetail")).toString().isEmpty()
                                                ? QString()
                                                : S(" — ") + ep.value(S("stateDetail")).toString())},
                        {S("action"), QString()}};
    }
    e[S("endpointId")] = id;
    if (e != m_test) {
        m_test = e;
        emit testChanged();
    }
    if (e.value(S("state")) != S("testing"))
        m_testTimer.stop();
}

// ---------------------------------------------------------------- start at login

#ifdef _WIN32
static const auto runKey = QStringLiteral("HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Run");
#endif

bool OnboardingController::startAtLogin() const {
#ifdef _WIN32
    if (m_configDir.isEmpty())
        return QSettings(runKey, QSettings::NativeFormat).contains(S("RemoteWM Shell"));
#endif
    return QFileInfo::exists(configDir() + S("/autostart/io.remotewm.Shell.desktop"));
}

bool OnboardingController::setStartAtLogin(bool on) {
#ifdef _WIN32
    if (m_configDir.isEmpty()) {
        QSettings startup(runKey, QSettings::NativeFormat);
        if (on)
            startup.setValue(S("RemoteWM Shell"),
                             QLatin1Char('"') + QDir::toNativeSeparators(QCoreApplication::applicationFilePath()) +
                                 QLatin1Char('"'));
        else
            startup.remove(S("RemoteWM Shell"));
        startup.sync();
        emit changed();
        return startup.status() == QSettings::NoError;
    }
#endif
    const QString path = configDir() + S("/autostart/io.remotewm.Shell.desktop");
    bool ok = true;
    if (!on) {
        ok = !QFileInfo::exists(path) || QFile::remove(path);
    } else {
        // The packaged template when installed, else a minimal entry (development builds run from the build tree).
        QByteArray entry;
        for (const QString& dir : QStandardPaths::standardLocations(QStandardPaths::GenericDataLocation)) {
            QFile t(dir + S("/remotewm/autostart/io.remotewm.Shell.desktop"));
            if (t.open(QIODevice::ReadOnly) && t.size() < 8192) {
                entry = t.readAll();
                break;
            }
        }
        if (entry.isEmpty())
            entry = "[Desktop Entry]\nType=Application\nName=RemoteWM\nExec=" +
                    QFile::encodeName(QCoreApplication::applicationFilePath()) +
                    "\nIcon=io.remotewm.Shell\nTerminal=false\nX-GNOME-Autostart-enabled=true\n";
        QDir().mkpath(QFileInfo(path).absolutePath());
        QSaveFile f(path);
        ok = f.open(QIODevice::WriteOnly) && f.write(entry) == entry.size() && f.commit();
    }
    remotewm::log::info("shell.onboarding", "start_at_login", {{"on", on}, {"ok", ok}});
    emit changed();
    return ok;
}

// ---------------------------------------------------------------- Caps Lock as Hyper (KDE)

namespace {
// systemd-localed's keyboard (what KWin follows while kxkbrc has no Use=true): layout, model, variant, options.
QStringList locale1Keyboard() {
#if REMOTEWM_SHELL_HAVE_DBUS
    QDBusInterface l1(S("org.freedesktop.locale1"), S("/org/freedesktop/locale1"), S("org.freedesktop.locale1"),
                      QDBusConnection::systemBus());
    if (l1.isValid())
        return {l1.property("X11Layout").toString(), l1.property("X11Model").toString(),
                l1.property("X11Variant").toString(), l1.property("X11Options").toString()};
#endif
    return {S("us"), QString(), QString(), QString()};
}
}  // namespace

QString OnboardingController::applyCapsAsHyper() {
    // Plasma 6 (verified on 6.6): KWin reads kxkbrc [Layout] only with Use=true (else it follows systemd-localed),
    // and reloads it on KConfig's change notification (kwriteconfig6 --notify), not on a bare write. So: keep the
    // keyboard the user has (layouts from kxkbrc when Use=true, else from localed), replace any caps:* behaviour by
    // caps:hyper, and add shift:both_capslock_cancel so a Caps Lock that was on when the option took effect (the key
    // can no longer switch it off) goes off with one Shift press.
    const QString path = configDir() + S("/kxkbrc");
    const QString tool = QStandardPaths::findExecutable(S("kwriteconfig6"));
    const QString reader = QStandardPaths::findExecutable(S("kreadconfig6"));
    if (tool.isEmpty() || reader.isEmpty())
        return S(
            "kwriteconfig6 / kreadconfig6 not found: set it in System Settings › Keyboard › Key Bindings › "
            "Caps Lock behavior › \"Make Caps Lock an additional Hyper\"");
    auto read = [&](const QString& key) {
        QProcess rd;
        rd.start(reader, {S("--file"), path, S("--group"), S("Layout"), S("--key"), key});
        rd.waitForFinished(3000);
        return QString::fromUtf8(rd.readAllStandardOutput()).trimmed();
    };
    const bool used = read(S("Use")) == S("true");
    QStringList writes;  // key, value pairs
    QString options;
    if (used) {
        options = read(S("Options"));
    } else {
        const QStringList kb = locale1Keyboard();
        writes << S("LayoutList") << (kb.value(0).isEmpty() ? S("us") : kb.value(0));
        writes << S("VariantList") << kb.value(2);
        if (!kb.value(1).isEmpty())
            writes << S("Model") << kb.value(1);
        options = kb.value(3);
    }
    QStringList opts = options.split(QLatin1Char(','), Qt::SkipEmptyParts);
    opts.erase(
        std::remove_if(opts.begin(), opts.end(),
                       [](const QString& o) { return o.startsWith(S("caps:")) || o.startsWith(S("shift:both")); }),
        opts.end());
    opts << S("caps:hyper") << S("shift:both_capslock_cancel");
    writes << S("ResetOldOptions") << S("true") << S("Options") << opts.join(QLatin1Char(',')) << S("Use") << S("true");
    for (int i = 0; i + 1 < writes.size(); i += 2) {
        // The last write carries the notification KWin reloads on; notifying on each is harmless.
        if (QProcess::execute(tool, {S("--notify"), S("--file"), path, S("--group"), S("Layout"), S("--key"), writes[i],
                                     writes[i + 1]}) != 0)
            return S("kwriteconfig6 failed");
    }
    remotewm::log::info("shell.onboarding", "caps_as_hyper", {{"applied", true}, {"kept_layouts", used}});
    return {};
}
