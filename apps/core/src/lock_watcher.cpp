#include "lock_watcher.h"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusObjectPath>
#include <QDBusReply>
#include <QStringList>

namespace remotewm::core {

QString LockWatcher::start() {
    QStringList connected;
    const QString login1 = QStringLiteral("org.freedesktop.login1");
    auto system = QDBusConnection::systemBus();
    if (system.isConnected()) {
        QDBusInterface manager(login1, QStringLiteral("/org/freedesktop/login1"),
                               QStringLiteral("org.freedesktop.login1.Manager"), system);
        manager.setTimeout(2000);
        QString sessionPath;
        if (manager.isValid()) {
            QDBusReply<QDBusObjectPath> byPid =
                manager.call(QStringLiteral("GetSessionByPID"), static_cast<uint>(QCoreApplication::applicationPid()));
            if (byPid.isValid())
                sessionPath = byPid.value().path();
            const QByteArray sid = qgetenv("XDG_SESSION_ID");
            if (sessionPath.isEmpty() && !sid.isEmpty()) {
                QDBusReply<QDBusObjectPath> byId =
                    manager.call(QStringLiteral("GetSession"), QString::fromLocal8Bit(sid));
                if (byId.isValid())
                    sessionPath = byId.value().path();
            }
        }
        // Only the caller's own session: another user's Unlock must never lift our shield.
        if (!sessionPath.isEmpty()) {
            const QString iface = QStringLiteral("org.freedesktop.login1.Session");
            const bool a = system.connect(login1, sessionPath, iface, QStringLiteral("Lock"), this, SLOT(onLock()));
            const bool b = system.connect(login1, sessionPath, iface, QStringLiteral("Unlock"), this, SLOT(onUnlock()));
            if (a && b)
                connected << QStringLiteral("login1.Session");
        }
        if (system.connect(login1, QStringLiteral("/org/freedesktop/login1"),
                           QStringLiteral("org.freedesktop.login1.Manager"), QStringLiteral("PrepareForSleep"), this,
                           SLOT(onPrepareForSleep(bool))))
            connected << QStringLiteral("login1.PrepareForSleep");
    }
    auto session = QDBusConnection::sessionBus();
    if (session.isConnected()) {
        bool any = false;
        for (const char* path : {"/org/freedesktop/ScreenSaver", "/ScreenSaver"})
            any = session.connect(QStringLiteral("org.freedesktop.ScreenSaver"), QString::fromLatin1(path),
                                  QStringLiteral("org.freedesktop.ScreenSaver"), QStringLiteral("ActiveChanged"), this,
                                  SLOT(onScreenSaverActive(bool))) ||
                  any;
        if (any)
            connected << QStringLiteral("ScreenSaver");
    }
    return connected.join(QLatin1Char(','));
}

}  // namespace remotewm::core
