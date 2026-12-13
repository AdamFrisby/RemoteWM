// Windows capture backend (ADR 0016) behind QtInputPlatformAdapter:
//  * Shortcut inhibition: a WH_KEYBOARD_LL hook, installed while inhibition is requested. While the captured window is
//    the foreground window, the system combinations Windows would act on itself (Win keys, Alt+Tab, Alt+Esc,
//    Ctrl+Esc, Alt+Space, Alt+F4, the Apps key) are swallowed and delivered to that window as ordinary key events,
//    carrying the real scan code, so they reach the remote and the shell's own Leader handling sees them too.
//    Ctrl+Alt+Del and Win+L are the secure attention sequence / lock: no user-mode program can intercept them; they
//    are sent with `session.special_key.send` instead.
//  * Pointer lock: ClipCursor to the window, relative motion from Raw Input (WM_INPUT, unaccelerated mouse deltas).
#include <windows.h>

#include <QAbstractNativeEventFilter>
#include <QCoreApplication>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QPointer>
#include <QWindow>
#include <memory>

#include "platform/native_capture.h"

namespace remotewm::shell::platform {

namespace {

class WindowsCaptureBackend;
WindowsCaptureBackend* g_active = nullptr;  // the backend whose hook is installed (one per process)

HWND topLevel(QWindow* w) {
    return w ? ::GetAncestor(reinterpret_cast<HWND>(w->winId()), GA_ROOT) : nullptr;
}

bool down(int vk) {
    return (::GetAsyncKeyState(vk) & 0x8000) != 0;
}

class WindowsCaptureBackend final : public NativeCaptureBackend, public QAbstractNativeEventFilter {
public:
    WindowsCaptureBackend() {
        m_state.shortcutsInhibitAvailable = true;
        m_state.pointerLockAvailable = true;
        m_state.relativePointerAvailable = true;
        QCoreApplication::instance()->installNativeEventFilter(this);
    }
    ~WindowsCaptureBackend() override {
        if (auto* app = QCoreApplication::instance())
            app->removeNativeEventFilter(this);
        unhook();
        releasePointer();
    }

    std::string name() const override { return "windows"; }

    void setWindow(QWindow* window) override {
        const bool locked = m_state.pointerLock != CapturePhase::Off;
        if (locked)
            releasePointer();
        m_window = window;
        if (locked && window)
            (void)setPointerLocked(true, m_wantRelative);
        changed();
    }

    void setHostAltTab(bool enabled) override { m_hostAltTab = enabled; }

    Status setShortcutsInhibited(bool inhibited) override {
        if (!inhibited) {
            unhook();
            m_state.shortcutsInhibit = CapturePhase::Off;
            changed();
            return {};
        }
        if (!m_hook) {
            if (g_active && g_active != this)
                return fail(ErrorCode::Unavailable, "another capture backend holds the keyboard hook");
            m_hook =
                ::SetWindowsHookExW(WH_KEYBOARD_LL, &WindowsCaptureBackend::hookProc, ::GetModuleHandleW(nullptr), 0);
            if (!m_hook)
                return fail(ErrorCode::Unavailable,
                            "SetWindowsHookEx(WH_KEYBOARD_LL) failed: " + std::to_string(::GetLastError()));
            g_active = this;
        }
        m_state.shortcutsInhibit = CapturePhase::Active;
        changed();
        return {};
    }

    Status setPointerLocked(bool locked, bool relative) override {
        if (!locked) {
            releasePointer();
            changed();
            return {};
        }
        HWND hwnd = topLevel(m_window);
        if (!hwnd)
            return fail(ErrorCode::Unavailable, "no window owns the pointer");
        RECT r{};
        if (!::GetClientRect(hwnd, &r))
            return fail(ErrorCode::Unavailable, "window has no client area");
        POINT tl{r.left, r.top}, br{r.right, r.bottom};
        ::ClientToScreen(hwnd, &tl);
        ::ClientToScreen(hwnd, &br);
        const RECT clip{tl.x, tl.y, br.x, br.y};
        if (!::ClipCursor(&clip))
            return fail(ErrorCode::Unavailable, "ClipCursor failed");
        m_wantRelative = relative;
        if (relative) {
            RAWINPUTDEVICE dev{};
            dev.usUsagePage = 0x01;  // generic desktop
            dev.usUsage = 0x02;      // mouse
            dev.dwFlags = 0;
            dev.hwndTarget = hwnd;
            m_state.relativeMotion = ::RegisterRawInputDevices(&dev, 1, sizeof dev) != FALSE;
            m_rawHwnd = m_state.relativeMotion ? hwnd : nullptr;
        }
        m_state.pointerLock = CapturePhase::Active;
        changed();
        return {};
    }

    NativeCaptureState state() const override { return m_state; }

    // Raw mouse deltas, and the end of a pointer lock when the window stops being active.
    bool nativeEventFilter(const QByteArray& type, void* message, qintptr*) override {
        if (type != "windows_generic_MSG")
            return false;
        const MSG* msg = static_cast<const MSG*>(message);
        if (msg->message == WM_INPUT && m_rawHwnd && msg->hwnd == m_rawHwnd) {
            RAWINPUT raw{};
            UINT size = sizeof raw;
            if (::GetRawInputData(reinterpret_cast<HRAWINPUT>(msg->lParam), RID_INPUT, &raw, &size,
                                  sizeof(RAWINPUTHEADER)) != static_cast<UINT>(-1) &&
                raw.header.dwType == RIM_TYPEMOUSE && !(raw.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) &&
                (raw.data.mouse.lLastX || raw.data.mouse.lLastY) && onRelativeMotion)
                onRelativeMotion(raw.data.mouse.lLastX, raw.data.mouse.lLastY);
            return false;
        }
        if (msg->message == WM_ACTIVATE && LOWORD(msg->wParam) == WA_INACTIVE &&
            m_state.pointerLock != CapturePhase::Off && msg->hwnd == topLevel(m_window)) {
            releasePointer();  // Windows drops ClipCursor on activation changes anyway: say so
            changed();
            if (onPointerLockRevoked)
                onPointerLockRevoked();
        }
        return false;
    }

private:
    bool m_hostAltTab = false;

    static LRESULT CALLBACK hookProc(int code, WPARAM wp, LPARAM lp) {
        if (code == HC_ACTION && g_active && g_active->handle(wp, *reinterpret_cast<KBDLLHOOKSTRUCT*>(lp)))
            return 1;  // swallowed: delivered to the captured window instead
        return ::CallNextHookEx(nullptr, code, wp, lp);
    }

    // True when the key must not reach Windows' own shell handling.
    bool handle(WPARAM wp, const KBDLLHOOKSTRUCT& k) {
        if (k.flags & LLKHF_INJECTED)
            return false;  // our own SendInput users, accessibility tools
        HWND hwnd = topLevel(m_window);
        if (!hwnd || ::GetForegroundWindow() != hwnd)
            return false;
        const bool press = wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN;
        const bool alt = (k.flags & LLKHF_ALTDOWN) != 0;
        const bool ctrl = down(VK_CONTROL);
        bool system = false;
        switch (k.vkCode) {
            case VK_LWIN:
            case VK_RWIN:
                m_winDown = press;
                system = true;
                break;
            case VK_APPS:
                system = true;
                break;
            case VK_TAB:
                system = m_winDown || (alt && !m_hostAltTab);
                break;
            case VK_SPACE:
            case VK_F4:
                system = alt || m_winDown;
                break;
            case VK_ESCAPE:
                system = alt || ctrl || m_winDown;
                break;
            default:
                system = m_winDown;  // Win+<anything>: Windows would act on it (Win+E, Win+D, ...)
                break;
        }
        if (!system)
            return false;
        deliver(press, k);
        return true;
    }

    void deliver(bool press, const KBDLLHOOKSTRUCT& k) {
        if (!m_window)
            return;
        Qt::KeyboardModifiers mods;
        if (down(VK_SHIFT))
            mods |= Qt::ShiftModifier;
        if (down(VK_CONTROL))
            mods |= Qt::ControlModifier;
        if (down(VK_MENU))
            mods |= Qt::AltModifier;
        if (m_winDown)
            mods |= Qt::MetaModifier;
        int key = Qt::Key_unknown;
        switch (k.vkCode) {
            case VK_LWIN:
            case VK_RWIN:
                key = Qt::Key_Meta;
                break;
            case VK_APPS:
                key = Qt::Key_Menu;
                break;
            case VK_TAB:
                key = Qt::Key_Tab;
                break;
            case VK_SPACE:
                key = Qt::Key_Space;
                break;
            case VK_ESCAPE:
                key = Qt::Key_Escape;
                break;
            case VK_F4:
                key = Qt::Key_F4;
                break;
            default:
                if (k.vkCode >= 'A' && k.vkCode <= 'Z')
                    key = Qt::Key_A + static_cast<int>(k.vkCode - 'A');
                else if (k.vkCode >= '0' && k.vkCode <= '9')
                    key = Qt::Key_0 + static_cast<int>(k.vkCode - '0');
                break;
        }
        // Qt's Windows scan code convention: bits 0-7 the make code, 0x100 the extended (E0) flag.
        const quint32 scan = (k.scanCode & 0xFF) | ((k.flags & LLKHF_EXTENDED) ? 0x100u : 0u);
        QCoreApplication::postEvent(
            m_window, new QKeyEvent(press ? QEvent::KeyPress : QEvent::KeyRelease, key, mods, scan, k.vkCode, 0));
    }

    void unhook() {
        if (m_hook) {
            ::UnhookWindowsHookEx(m_hook);
            m_hook = nullptr;
        }
        if (g_active == this)
            g_active = nullptr;
        m_winDown = false;
    }

    void releasePointer() {
        if (m_state.pointerLock != CapturePhase::Off)
            ::ClipCursor(nullptr);
        if (m_rawHwnd) {
            RAWINPUTDEVICE dev{};
            dev.usUsagePage = 0x01;
            dev.usUsage = 0x02;
            dev.dwFlags = RIDEV_REMOVE;
            dev.hwndTarget = nullptr;
            ::RegisterRawInputDevices(&dev, 1, sizeof dev);
            m_rawHwnd = nullptr;
        }
        m_state.pointerLock = CapturePhase::Off;
        m_state.relativeMotion = false;
    }

    void changed() {
        if (onStateChanged)
            onStateChanged();
    }

    QPointer<QWindow> m_window;
    NativeCaptureState m_state;
    HHOOK m_hook = nullptr;
    HWND m_rawHwnd = nullptr;
    bool m_winDown = false;
    bool m_wantRelative = false;
};

}  // namespace

std::unique_ptr<NativeCaptureBackend> createWindowsCaptureBackend() {
    if (QGuiApplication::platformName() != QLatin1String("windows"))
        return nullptr;
    return std::make_unique<WindowsCaptureBackend>();
}

}  // namespace remotewm::shell::platform
