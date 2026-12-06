// Controller lock / sleep signals from the desktop (UC-014), optional (needs Qt6DBus):
//   org.freedesktop.login1.Session Lock/Unlock for the caller's session (system bus),
//   org.freedesktop.login1.Manager PrepareForSleep(bool) (system bus),
//   org.freedesktop.ScreenSaver ActiveChanged(bool) as a fallback (session bus, e.g. KDE).
// Events are routed to the same path as ReportLockState.
#pragma once
#include <QObject>
#include <QString>
#include <functional>

namespace remotewm::core {

class LockWatcher : public QObject {
    Q_OBJECT
public:
    struct Handlers {
        std::function<void(bool locked)> lockChanged;
        std::function<void(bool sleeping)> prepareForSleep;
    };
    explicit LockWatcher(Handlers handlers, QObject* parent = nullptr)
        : QObject(parent), handlers_(std::move(handlers)) {}
    // Subscribes; returns a short description of what was connected ("" = nothing available).
    QString start();

public Q_SLOTS:
    void onLock() {
        if (handlers_.lockChanged)
            handlers_.lockChanged(true);
    }
    void onUnlock() {
        if (handlers_.lockChanged)
            handlers_.lockChanged(false);
    }
    void onScreenSaverActive(bool active) {
        if (handlers_.lockChanged)
            handlers_.lockChanged(active);
    }
    void onPrepareForSleep(bool sleeping) {
        if (handlers_.prepareForSleep)
            handlers_.prepareForSleep(sleeping);
    }

private:
    Handlers handlers_;
};

}  // namespace remotewm::core
