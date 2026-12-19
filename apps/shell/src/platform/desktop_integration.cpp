#include "platform/desktop_integration.h"

#include <QFile>
#include <QKeySequence>
#include <QTimer>

#include "remotewm/base/log.h"

#if REMOTEWM_SHELL_HAVE_DBUS
#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusVariant>
#include <QRandomGenerator>
#endif

namespace {
QString S(const char* s) {
    return QString::fromUtf8(s);
}
}  // namespace

QString DesktopIntegration::portalTrigger(const QString& portableSequence) {
    // shortcuts specification (xdg-desktop-portal GlobalShortcuts "preferred_trigger"): modifiers CTRL, ALT, SHIFT,
    // LOGO joined with '+', then the XKB key name.
    const QKeySequence seq = QKeySequence::fromString(portableSequence, QKeySequence::PortableText);
    if (seq.isEmpty())
        return {};
    const QKeyCombination kc = seq[0];
    QStringList parts;
    const Qt::KeyboardModifiers m = kc.keyboardModifiers();
    if (m & Qt::ControlModifier)
        parts << S("CTRL");
    if (m & Qt::AltModifier)
        parts << S("ALT");
    if (m & Qt::ShiftModifier)
        parts << S("SHIFT");
    if (m & Qt::MetaModifier)
        parts << S("LOGO");
    const int key = kc.key();
    QString name;
    if (key >= Qt::Key_F1 && key <= Qt::Key_F35)
        name = S("F") + QString::number(key - Qt::Key_F1 + 1);
    else if (key >= Qt::Key_A && key <= Qt::Key_Z)
        name = QChar(QLatin1Char(static_cast<char>('a' + (key - Qt::Key_A))));
    else if (key >= Qt::Key_0 && key <= Qt::Key_9)
        name = QChar(QLatin1Char(static_cast<char>('0' + (key - Qt::Key_0))));
    else
        switch (key) {
            case Qt::Key_Space:
                name = S("space");
                break;
            case Qt::Key_CapsLock:
                name = S("Caps_Lock");
                break;
            case Qt::Key_Hyper_L:
                name = S("Hyper_L");
                break;
            case Qt::Key_ScrollLock:
                name = S("Scroll_Lock");
                break;
            case Qt::Key_Pause:
                name = S("Pause");
                break;
            case Qt::Key_Return:
                name = S("Return");
                break;
            case Qt::Key_Escape:
                name = S("Escape");
                break;
            case Qt::Key_Backslash:
                name = S("backslash");
                break;
            case Qt::Key_QuoteLeft:
                name = S("grave");
                break;
            case Qt::Key_Semicolon:
                name = S("semicolon");
                break;
            default:
                return {};
        }
    parts << name;
    return parts.join(QLatin1Char('+'));
}

#if defined(_WIN32)
#include <qt_windows.h>

#include <QAbstractNativeEventFilter>
#include <QCryptographicHash>
#include <QDir>
#include <QGuiApplication>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLockFile>

struct DesktopIntegration::Impl : QAbstractNativeEventFilter {
    DesktopIntegration* owner = nullptr;
    std::unique_ptr<QLockFile> lock;
    QLocalServer server;
    static constexpr int hotkeyId = 0x5257;
    bool registered = false;
    QString trigger;

    bool nativeEventFilter(const QByteArray&, void* event, qintptr*) override {
        const auto* message = static_cast<const MSG*>(event);
        if (!registered || message->message != WM_HOTKEY || message->wParam != hotkeyId)
            return false;
        emit owner->globalLeaderActivated({});
        return true;
    }
};

DesktopIntegration::DesktopIntegration(QObject* parent) : QObject(parent), d(std::make_unique<Impl>()) {
    d->owner = this;
    m_globalState = S("off");
    qApp->installNativeEventFilter(d.get());
}

DesktopIntegration::~DesktopIntegration() {
    if (d->registered)
        ::UnregisterHotKey(nullptr, Impl::hotkeyId);
    if (qApp)
        qApp->removeNativeEventFilter(d.get());
}

bool DesktopIntegration::claimInstance(const QString& command) {
    const auto user = QCryptographicHash::hash(QDir::homePath().toUtf8(), QCryptographicHash::Sha256).toHex();
    DWORD session = 0;
    ::ProcessIdToSessionId(::GetCurrentProcessId(), &session);
    const auto name = S("RemoteWM-Shell-") + QString::fromLatin1(user) + QLatin1Char('-') + QString::number(session);
    d->server.setSocketOptions(QLocalServer::UserAccessOption);
    // Windows permits several pipe servers with the same name. A lock elects exactly one listener.
    d->lock = std::make_unique<QLockFile>(QDir::temp().filePath(name + S(".lock")));
    d->lock->setStaleLockTime(0);
    if (!d->lock->tryLock()) {
        if (d->lock->error() != QLockFile::LockFailedError)
            return true;
        // The first process may still be starting its pipe listener.
        QLocalSocket socket;
        for (int attempt = 0; attempt < 20; ++attempt) {
            socket.connectToServer(name);
            if (socket.waitForConnected(50))
                break;
            socket.abort();
            ::Sleep(50);
        }
        if (socket.state() != QLocalSocket::ConnectedState)
            return false;
        socket.write(command.toUtf8() + '\n');
        socket.flush();
        if (socket.bytesToWrite())
            socket.waitForBytesWritten(1000);
        return false;
    }
    connect(&d->server, &QLocalServer::newConnection, this, [this] {
        while (auto* peer = d->server.nextPendingConnection()) {
            peer->setReadBufferSize(5501);
            connect(peer, &QLocalSocket::disconnected, peer, &QObject::deleteLater);
            QTimer::singleShot(1500, peer, &QObject::deleteLater);
            const auto read = [this, peer] {
                if (!peer->canReadLine())
                    return;
                const auto action = QString::fromUtf8(peer->readLine()).trimmed();
                peer->disconnectFromServer();
                if (action.isEmpty() || action == S("onboarding.open") || action == S("support.report") ||
                    action.startsWith(S("open:")))
                    emit commandRequested(action);
            };
            connect(peer, &QLocalSocket::readyRead, this, read);
            read();
        }
    });
    if (!d->server.listen(name))
        d->lock.reset();
    return true;
}

void DesktopIntegration::bindGlobalLeader(const QString& trigger, const QString&) {
    if (d->registered && d->trigger == trigger)
        return;
    unbindGlobalLeader();
    const auto sequence = QKeySequence::fromString(trigger, QKeySequence::PortableText);
    if (sequence.count() != 1)
        return setGlobalState(S("unavailable: choose one chord"));
    const auto chord = sequence[0];
    const int key = chord.key();
    UINT vk = 0;
    if (key >= Qt::Key_F1 && key <= Qt::Key_F24)
        vk = VK_F1 + static_cast<UINT>(key - Qt::Key_F1);
    else if ((key >= Qt::Key_A && key <= Qt::Key_Z) || (key >= Qt::Key_0 && key <= Qt::Key_9) || key == Qt::Key_Space)
        vk = static_cast<UINT>(key);
    else if (key == Qt::Key_CapsLock)
        vk = VK_CAPITAL;
    else if (key == Qt::Key_ScrollLock)
        vk = VK_SCROLL;
    else if (key == Qt::Key_Pause)
        vk = VK_PAUSE;
    if (!vk)
        return setGlobalState(S("unavailable: unsupported global key"));
    const auto modifiers = chord.keyboardModifiers();
    UINT flags = MOD_NOREPEAT;
    if (modifiers & Qt::ControlModifier)
        flags |= MOD_CONTROL;
    if (modifiers & Qt::ShiftModifier)
        flags |= MOD_SHIFT;
    if (modifiers & Qt::AltModifier)
        flags |= MOD_ALT;
    if (modifiers & Qt::MetaModifier)
        flags |= MOD_WIN;
    if (flags == MOD_NOREPEAT && vk <= 'Z')
        return setGlobalState(S("unavailable: add a modifier"));
    d->registered = ::RegisterHotKey(nullptr, Impl::hotkeyId, flags, vk);
    d->trigger = trigger;
    setGlobalState(d->registered ? S("bound: ") + trigger : S("refused: shortcut already in use"));
}

void DesktopIntegration::unbindGlobalLeader() {
    if (d->registered)
        ::UnregisterHotKey(nullptr, Impl::hotkeyId);
    d->registered = false;
    setGlobalState(S("off"));
}

void DesktopIntegration::setGlobalState(const QString& state) {
    if (state == m_globalState)
        return;
    m_globalState = state;
    emit changed();
}
void DesktopIntegration::registerAppId() {}
void DesktopIntegration::notify(const QString&, const QString&, const QString&) {}
bool DesktopIntegration::startCoreService() {
    return false;
}
bool DesktopIntegration::activateOwnWindowOnKWin() {
    return false;
}

#elif !REMOTEWM_SHELL_HAVE_DBUS

struct DesktopIntegration::Impl {};
DesktopIntegration::DesktopIntegration(QObject* parent) : QObject(parent), d(std::make_unique<Impl>()) {
    m_globalState = S("unavailable: built without D-Bus");
}
DesktopIntegration::~DesktopIntegration() = default;
bool DesktopIntegration::claimInstance(const QString&) {
    return true;
}
void DesktopIntegration::registerAppId() {}
void DesktopIntegration::bindGlobalLeader(const QString&, const QString&) {}
void DesktopIntegration::unbindGlobalLeader() {}
void DesktopIntegration::notify(const QString&, const QString&, const QString&) {}
bool DesktopIntegration::startCoreService() {
    return false;
}
bool DesktopIntegration::activateOwnWindowOnKWin() {
    return false;
}
void DesktopIntegration::setGlobalState(const QString& s) {
    m_globalState = s;
}

#else

// a(sa{sv}) element of GlobalShortcuts.BindShortcuts / ListShortcuts.
struct PortalShortcut {
    QString id;
    QVariantMap props;
};
Q_DECLARE_METATYPE(PortalShortcut)
QDBusArgument& operator<<(QDBusArgument& a, const PortalShortcut& s) {
    a.beginStructure();
    a << s.id << s.props;
    a.endStructure();
    return a;
}
const QDBusArgument& operator>>(const QDBusArgument& a, PortalShortcut& s) {
    a.beginStructure();
    a >> s.id >> s.props;
    a.endStructure();
    return a;
}
using PortalShortcuts = QList<PortalShortcut>;
Q_DECLARE_METATYPE(PortalShortcuts)

namespace {
const QString kPortalService = S("org.freedesktop.portal.Desktop");
const QString kPortalPath = S("/org/freedesktop/portal/desktop");
const QString kShortcutsIface = S("org.freedesktop.portal.GlobalShortcuts");
}  // namespace

// The object other instances call: io.remotewm.Shell at /io/remotewm/Shell.
class ShellBusObject : public QObject {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "io.remotewm.Shell")
public:
    explicit ShellBusObject(DesktopIntegration* owner) : QObject(owner), m_owner(owner) {}
public slots:
    Q_SCRIPTABLE void Activate() { emit m_owner->commandRequested(QString()); }
    Q_SCRIPTABLE void Invoke(const QString& command) {
        // Only the shell's own entry points; anything else from the bus is ignored.
        if (command == S("onboarding.open") || command == S("support.report") || command.isEmpty() ||
            (command.size() <= 5500 && command.startsWith(S("open:"))))
            emit m_owner->commandRequested(command);
    }

private:
    DesktopIntegration* m_owner;
};

// Receives portal Request.Response and GlobalShortcuts signals (old-style slots: QDBusConnection::connect).
class PortalReceiver : public QObject {
    Q_OBJECT
public:
    std::function<void(uint, const QVariantMap&)> onSession, onBound;
    std::function<void(const QString&, const QVariantMap&)> onActivated;
public slots:
    void sessionResponse(uint code, const QVariantMap& results) {
        if (onSession)
            onSession(code, results);
    }
    void bindResponse(uint code, const QVariantMap& results) {
        if (onBound)
            onBound(code, results);
    }
    void activated(const QDBusObjectPath& session, const QString& id, qulonglong timestamp, const QVariantMap& opts) {
        Q_UNUSED(timestamp);
        if (onActivated && session.path() == m_session)
            onActivated(id, opts);
    }

public:
    QString m_session;
};

struct DesktopIntegration::Impl {
    QDBusConnection bus = QDBusConnection::sessionBus();
    PortalReceiver receiver;
    QString trigger, description;
    QString session;  // portal session object path
    int generation = 0;
    bool activatedConnected = false;
    bool registered = false;

    QString requestPath(const QString& token) const {
        QString sender = bus.baseService().mid(1);
        sender.replace(QLatin1Char('.'), QLatin1Char('_'));
        return S("/org/freedesktop/portal/desktop/request/") + sender + QLatin1Char('/') + token;
    }
    static QString token() { return S("remotewm_") + QString::number(QRandomGenerator::global()->generate(), 16); }
};

DesktopIntegration::DesktopIntegration(QObject* parent) : QObject(parent), d(std::make_unique<Impl>()) {
    qDBusRegisterMetaType<PortalShortcut>();
    qDBusRegisterMetaType<PortalShortcuts>();
    m_globalState = d->bus.isConnected() ? S("off") : S("unavailable: no D-Bus session bus");
}

DesktopIntegration::~DesktopIntegration() {
    unbindGlobalLeader();
}

void DesktopIntegration::setGlobalState(const QString& s) {
    if (s == m_globalState)
        return;
    m_globalState = s;
    remotewm::log::info("shell.desktop", "global_leader", {{"state", s.toStdString()}});
    emit changed();
}

bool DesktopIntegration::claimInstance(const QString& command) {
    if (!d->bus.isConnected())
        return true;
    if (d->bus.registerService(S(kServiceName))) {
        d->bus.registerObject(S(kObjectPath), new ShellBusObject(this), QDBusConnection::ExportScriptableSlots);
        return true;
    }
    QDBusMessage call = QDBusMessage::createMethodCall(S(kServiceName), S(kObjectPath), S(kServiceName),
                                                       command.isEmpty() ? S("Activate") : S("Invoke"));
    if (!command.isEmpty())
        call << command;
    const QDBusMessage reply = d->bus.call(call, QDBus::Block, 3000);
    if (reply.type() == QDBusMessage::ErrorMessage) {
        // The owner does not answer (hung, or not a remotewm-shell): run anyway rather than do nothing.
        remotewm::log::warn("shell.desktop", "instance_unreachable", {{"error", reply.errorMessage().toStdString()}});
        return true;
    }
    return false;
}

void DesktopIntegration::registerAppId() {
    if (!d->bus.isConnected() || d->registered)
        return;
    d->registered = true;
    // org.freedesktop.host.portal.Registry (xdg-desktop-portal 1.19+) attributes this unsandboxed process's portal
    // requests to io.remotewm.Shell. It must come before this connection's first portal request: verified on Plasma
    // 6.6, where GlobalShortcuts refuses a connection without an app id ("An app id is required") and Qt registers
    // only later, on its own first portal use (it then logs that the connection already has an id; harmless).
    // Older portals answer UnknownInterface, which is fine (they derive the id from the systemd scope).
    QDBusMessage call = QDBusMessage::createMethodCall(kPortalService, kPortalPath,
                                                       S("org.freedesktop.host.portal.Registry"), S("Register"));
    call << S(kAppId) << QVariantMap{};
    const QDBusMessage reply = d->bus.call(call, QDBus::Block, 2000);
    remotewm::log::info("shell.desktop", "portal_registry",
                        {{"result", reply.type() == QDBusMessage::ErrorMessage ? reply.errorName().toStdString()
                                                                               : std::string("registered")}});
}

void DesktopIntegration::bindGlobalLeader(const QString& trigger, const QString& description) {
    if (!d->bus.isConnected())
        return;
    registerAppId();
    if (!d->session.isEmpty() && trigger == d->trigger && globalLeaderBound())
        return;
    unbindGlobalLeader();
    d->trigger = trigger;
    d->description = description;
    const int gen = ++d->generation;
    // Is there a GlobalShortcuts portal at all?
    QDBusMessage ver =
        QDBusMessage::createMethodCall(kPortalService, kPortalPath, S("org.freedesktop.DBus.Properties"), S("Get"));
    ver << kShortcutsIface << S("version");
    const QDBusMessage vr = d->bus.call(ver, QDBus::Block, 2000);
    if (vr.type() == QDBusMessage::ErrorMessage) {
        setGlobalState(S("unavailable: the desktop has no GlobalShortcuts portal (") + vr.errorName() + S(")"));
        return;
    }
    setGlobalState(S("binding"));
    if (!d->activatedConnected) {
        d->activatedConnected =
            d->bus.connect(kPortalService, kPortalPath, kShortcutsIface, S("Activated"), &d->receiver,
                           SLOT(activated(QDBusObjectPath, QString, qulonglong, QVariantMap)));
        d->receiver.onActivated = [this](const QString& id, const QVariantMap& opts) {
            if (id == S("leader"))
                emit globalLeaderActivated(opts.value(S("activation_token")).toString());
        };
    }
    // CreateSession -> Response(session_handle) -> BindShortcuts -> Response(shortcuts).
    const QString sessionToken = Impl::token(), requestToken = Impl::token();
    const QString reqPath = d->requestPath(requestToken);
    d->bus.connect(kPortalService, reqPath, S("org.freedesktop.portal.Request"), S("Response"), &d->receiver,
                   SLOT(sessionResponse(uint, QVariantMap)));
    d->receiver.onSession = [this, gen, reqPath](uint code, const QVariantMap& results) {
        d->bus.disconnect(kPortalService, reqPath, S("org.freedesktop.portal.Request"), S("Response"), &d->receiver,
                          SLOT(sessionResponse(uint, QVariantMap)));
        if (gen != d->generation)
            return;
        if (code != 0) {
            setGlobalState(S("refused: the portal did not create a shortcut session (code ") + QString::number(code) +
                           S(")"));
            return;
        }
        d->session = results.value(S("session_handle")).toString();
        d->receiver.m_session = d->session;
        PortalShortcuts shortcuts{{S("leader"), QVariantMap{{S("description"), d->description},
                                                            {S("preferred_trigger"), portalTrigger(d->trigger)}}}};
        const QString bindToken = Impl::token();
        const QString bindPath = d->requestPath(bindToken);
        d->bus.connect(kPortalService, bindPath, S("org.freedesktop.portal.Request"), S("Response"), &d->receiver,
                       SLOT(bindResponse(uint, QVariantMap)));
        d->receiver.onBound = [this, gen, bindPath](uint bcode, const QVariantMap& bres) {
            d->bus.disconnect(kPortalService, bindPath, S("org.freedesktop.portal.Request"), S("Response"),
                              &d->receiver, SLOT(bindResponse(uint, QVariantMap)));
            if (gen != d->generation)
                return;
            if (bcode != 0) {
                setGlobalState(bcode == 1 ? S("refused: cancelled in the desktop's shortcut dialog")
                                          : S("refused: the portal did not bind the shortcut"));
                return;
            }
            PortalShortcuts bound;
            const QVariant v = bres.value(S("shortcuts"));
            if (v.canConvert<QDBusArgument>())
                v.value<QDBusArgument>() >> bound;
            QString triggerText;
            for (const PortalShortcut& s : bound)
                if (s.id == S("leader"))
                    triggerText = s.props.value(S("trigger_description")).toString();
            setGlobalState(bound.isEmpty() ? S("refused: the desktop bound no shortcut")
                                           : S("bound: ") + (triggerText.isEmpty() ? S("(no key assigned yet: set "
                                                                                       "one in the desktop's "
                                                                                       "shortcut settings)")
                                                                                   : triggerText));
        };
        QDBusMessage bind =
            QDBusMessage::createMethodCall(kPortalService, kPortalPath, kShortcutsIface, S("BindShortcuts"));
        bind << QVariant::fromValue(QDBusObjectPath(d->session)) << QVariant::fromValue(shortcuts) << QString()
             << QVariantMap{{S("handle_token"), bindToken}};
        auto* w = new QDBusPendingCallWatcher(d->bus.asyncCall(bind), this);
        connect(w, &QDBusPendingCallWatcher::finished, this, [this, gen](QDBusPendingCallWatcher* call) {
            call->deleteLater();
            if (call->isError() && gen == d->generation)
                setGlobalState(S("refused: ") + call->error().message());
        });
    };
    QDBusMessage create =
        QDBusMessage::createMethodCall(kPortalService, kPortalPath, kShortcutsIface, S("CreateSession"));
    create << QVariantMap{{S("handle_token"), requestToken}, {S("session_handle_token"), sessionToken}};
    auto* w = new QDBusPendingCallWatcher(d->bus.asyncCall(create), this);
    connect(w, &QDBusPendingCallWatcher::finished, this, [this, gen](QDBusPendingCallWatcher* call) {
        call->deleteLater();
        if (call->isError() && gen == d->generation)
            setGlobalState(S("refused: ") + call->error().message());
    });
}

void DesktopIntegration::unbindGlobalLeader() {
    ++d->generation;
    if (!d->session.isEmpty() && d->bus.isConnected()) {
        QDBusMessage close =
            QDBusMessage::createMethodCall(kPortalService, d->session, S("org.freedesktop.portal.Session"), S("Close"));
        d->bus.asyncCall(close);
    }
    d->session.clear();
    d->receiver.m_session.clear();
    setGlobalState(d->bus.isConnected() ? S("off") : S("unavailable: no D-Bus session bus"));
}

void DesktopIntegration::notify(const QString& level, const QString& title, const QString& body) {
    if (!d->bus.isConnected())
        return;
    QDBusMessage call =
        QDBusMessage::createMethodCall(S("org.freedesktop.Notifications"), S("/org/freedesktop/Notifications"),
                                       S("org.freedesktop.Notifications"), S("Notify"));
    const uchar urgency = level == S("error") ? 2 : level == S("warn") ? 1 : 0;
    QVariantMap hints{{S("desktop-entry"), S(kAppId)}, {S("urgency"), QVariant::fromValue(urgency)}};
    call << S("RemoteWM") << uint(0) << S(kAppId) << title.left(200) << body.left(1000) << QStringList{} << hints
         << int(-1);
    d->bus.asyncCall(call);
}

bool DesktopIntegration::activateOwnWindowOnKWin() {
    if (!d->bus.isConnected() || !d->bus.interface()->isServiceRegistered(S("org.kde.KWin")))
        return false;
    const QString dir = qEnvironmentVariable("XDG_RUNTIME_DIR");
    if (dir.isEmpty())
        return false;
    // Private file in the runtime dir (0700); removed once KWin read it.
    const QString path = dir + S("/remotewm-activate.js");
    {
        QFile f(path);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return false;
        f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        f.write(
            "for (const w of workspace.windowList()) {\n"
            "    if (w.desktopFileName === \"io.remotewm.Shell\" && w.normalWindow) {\n"
            "        if (w.minimized) w.minimized = false;\n"
            "        workspace.activeWindow = w;\n"
            "        break;\n"
            "    }\n"
            "}\n");
    }
    const QString plugin = S("remotewm-activate");
    auto call = [this](const QString& method, const QVariantList& args) {
        QDBusMessage m =
            QDBusMessage::createMethodCall(S("org.kde.KWin"), S("/Scripting"), S("org.kde.kwin.Scripting"), method);
        m.setArguments(args);
        return d->bus.call(m, QDBus::Block, 2000);
    };
    call(S("unloadScript"), {plugin});
    const QDBusMessage loaded = call(S("loadScript"), {path, plugin});
    const bool ok = loaded.type() == QDBusMessage::ReplyMessage;
    if (ok)
        call(S("start"), {});
    QTimer::singleShot(1500, this, [call, plugin, path] {
        call(S("unloadScript"), {plugin});
        QFile::remove(path);
    });
    return ok;
}

bool DesktopIntegration::startCoreService() {
    if (!d->bus.isConnected() || !d->bus.interface()->isServiceRegistered(S("org.freedesktop.systemd1")))
        return false;
    QDBusMessage call = QDBusMessage::createMethodCall(S("org.freedesktop.systemd1"), S("/org/freedesktop/systemd1"),
                                                       S("org.freedesktop.systemd1.Manager"), S("StartUnit"));
    call << S("remotewm-core.service") << S("replace");
    auto* w = new QDBusPendingCallWatcher(d->bus.asyncCall(call), this);
    connect(w, &QDBusPendingCallWatcher::finished, this, [](QDBusPendingCallWatcher* c) {
        c->deleteLater();
        remotewm::log::info("shell.desktop", "core_service_start",
                            {{"result", c->isError() ? c->error().message().toStdString() : std::string("started")}});
    });
    return true;
}

#include "desktop_integration.moc"

#endif
