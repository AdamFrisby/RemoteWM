// remotewm-fake-login1: a tiny stand-in for systemd-logind and a desktop screensaver on a private
// D-Bus daemon, so the core's lock / sleep watcher is exercised over a real bus.
// Owns org.freedesktop.login1 and org.freedesktop.ScreenSaver on the bus named by
// DBUS_SESSION_BUS_ADDRESS, answers Manager.GetSessionByPID / GetSession with one session path,
// and emits a signal per stdin line: lock | unlock | sleep | resume | saver-on | saver-off | quit.
#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusVirtualObject>
#include <QSocketNotifier>
#include <cstdio>
#include <iostream>
#include <string>

namespace {
const char* kSessionPath = "/org/freedesktop/login1/session/_31";

class Manager : public QDBusVirtualObject {
public:
    QString introspect(const QString&) const override {
        return QStringLiteral(
            "<interface name=\"org.freedesktop.login1.Manager\">"
            "<method name=\"GetSessionByPID\"><arg type=\"u\" direction=\"in\"/><arg type=\"o\" "
            "direction=\"out\"/></method>"
            "<method name=\"GetSession\"><arg type=\"s\" direction=\"in\"/><arg type=\"o\" direction=\"out\"/></method>"
            "<signal name=\"PrepareForSleep\"><arg type=\"b\"/></signal>"
            "</interface>");
    }
    bool handleMessage(const QDBusMessage& message, const QDBusConnection& connection) override {
        if (message.interface() != QLatin1String("org.freedesktop.login1.Manager"))
            return false;
        if (message.member() != QLatin1String("GetSessionByPID") && message.member() != QLatin1String("GetSession"))
            return false;
        connection.send(message.createReply(QVariant::fromValue(QDBusObjectPath(QString::fromLatin1(kSessionPath)))));
        return true;
    }
};
}  // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) {
        std::fprintf(stderr, "remotewm-fake-login1: no bus\n");
        return 2;
    }
    Manager manager;
    if (!bus.registerService(QStringLiteral("org.freedesktop.login1")) ||
        !bus.registerService(QStringLiteral("org.freedesktop.ScreenSaver")) ||
        !bus.registerVirtualObject(QStringLiteral("/org/freedesktop/login1"), &manager)) {
        std::fprintf(stderr, "remotewm-fake-login1: cannot own the names\n");
        return 3;
    }
    auto emitSignal = [&](const char* path, const char* iface, const char* name, const QVariantList& args) {
        auto m = QDBusMessage::createSignal(QString::fromLatin1(path), QString::fromLatin1(iface),
                                            QString::fromLatin1(name));
        m.setArguments(args);
        bus.send(m);
    };
    QSocketNotifier in(0, QSocketNotifier::Read);
    QObject::connect(&in, &QSocketNotifier::activated, &app, [&] {
        std::string line;
        if (!std::getline(std::cin, line) || line == "quit") {
            app.quit();
            return;
        }
        const char* session = "org.freedesktop.login1.Session";
        const char* mgr = "org.freedesktop.login1.Manager";
        if (line == "lock")
            emitSignal(kSessionPath, session, "Lock", {});
        else if (line == "unlock")
            emitSignal(kSessionPath, session, "Unlock", {});
        else if (line == "sleep")
            emitSignal("/org/freedesktop/login1", mgr, "PrepareForSleep", {true});
        else if (line == "resume")
            emitSignal("/org/freedesktop/login1", mgr, "PrepareForSleep", {false});
        else if (line == "saver-on")
            emitSignal("/org/freedesktop/ScreenSaver", "org.freedesktop.ScreenSaver", "ActiveChanged", {true});
        else if (line == "saver-off")
            emitSignal("/org/freedesktop/ScreenSaver", "org.freedesktop.ScreenSaver", "ActiveChanged", {false});
        std::printf("sent %s\n", line.c_str());
        std::fflush(stdout);
    });
    std::printf("ready\n");
    std::fflush(stdout);
    return app.exec();
}
