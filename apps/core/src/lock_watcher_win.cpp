// Windows controller lock / sleep signals (ADR 0016), routed like the logind ones (lock_watcher.h):
//   WTSRegisterSessionNotification -> WM_WTSSESSION_CHANGE (WTS_SESSION_LOCK / WTS_SESSION_UNLOCK),
//   RegisterSuspendResumeNotification + WM_POWERBROADCAST (PBT_APMSUSPEND, PBT_APMRESUMEAUTOMATIC / RESUMESUSPEND).
// A hidden top-level window (message-only windows get no broadcasts) on core's thread; Qt's Windows event dispatcher
// pumps its messages.
#include <windows.h>
// after windows.h
#include <wtsapi32.h>

#include "lock_watcher.h"

namespace remotewm::core {

namespace {
constexpr wchar_t kClassName[] = L"RemoteWMCoreLockWatcher";

LRESULT CALLBACK watcherProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* self = reinterpret_cast<LockWatcher*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self) {
        if (msg == WM_WTSSESSION_CHANGE) {
            if (wp == WTS_SESSION_LOCK)
                self->onLock();
            else if (wp == WTS_SESSION_UNLOCK)
                self->onUnlock();
            return 0;
        }
        if (msg == WM_POWERBROADCAST) {
            if (wp == PBT_APMSUSPEND)
                self->onPrepareForSleep(true);
            else if (wp == PBT_APMRESUMEAUTOMATIC || wp == PBT_APMRESUMESUSPEND)
                self->onPrepareForSleep(false);
            return TRUE;
        }
    }
    return ::DefWindowProcW(hwnd, msg, wp, lp);
}
}  // namespace

QString LockWatcher::start() {
    HINSTANCE inst = ::GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = watcherProc;
    wc.hInstance = inst;
    wc.lpszClassName = kClassName;
    ::RegisterClassExW(&wc);  // fails harmlessly when already registered
    HWND hwnd = ::CreateWindowExW(WS_EX_TOOLWINDOW, kClassName, L"RemoteWM core", WS_POPUP, 0, 0, 0, 0, nullptr,
                                  nullptr, inst, nullptr);
    if (!hwnd)
        return {};
    ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    connect(this, &QObject::destroyed, [hwnd] {
        ::WTSUnRegisterSessionNotification(hwnd);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        ::DestroyWindow(hwnd);
    });
    QStringList connected;
    if (::WTSRegisterSessionNotification(hwnd, NOTIFY_FOR_THIS_SESSION))
        connected << QStringLiteral("wts.session_lock");
    if (::RegisterSuspendResumeNotification(hwnd, DEVICE_NOTIFY_WINDOW_HANDLE))
        connected << QStringLiteral("power.suspend_resume");
    return connected.join(QLatin1Char(','));
}

}  // namespace remotewm::core
