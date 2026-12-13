// Qt platform input adapter (design §12.11, §28.1): QKeyEvent/QMouseEvent -> remotewm::input values, chord labels,
// and the IInputPlatformAdapter implementation that reports what the running Qt platform can really do.
#pragma once
#include <QKeyEvent>
#include <QPointer>
#include <QString>
#include <QWindow>
#include <functional>
#include <memory>

#include "platform/native_capture.h"
#include "remotewm/input/leader.h"
#include "remotewm/input/platform_adapter.h"
#include "remotewm/input/types.h"

namespace remotewm::shell {

// Physical key for an event. Linux platforms deliver the XKB keycode as nativeScanCode (layout independent);
// events without one (synthetic events, input methods) fall back to the Qt key's US-layout position.
input::Usage usageForEvent(const QKeyEvent& ev);
// The QKeyEvent::nativeScanCode() this platform's Qt plugin delivers for a physical key (synthetic events in scripts
// and tests): the XKB keycode on Linux, the set-1 make code | 0x100 for E0 keys on Windows (ADR 0016). 0 if none.
quint32 nativeScancodeForUsage(input::Usage usage);
input::Usage qtKeyToUsage(int qtKey);
int usageToQtKey(input::Usage usage);  // Qt::Key_unknown when there is no equivalent
// The key that types `c` on a US layout, with Shift when needed ('!' -> Shift+1, '>' -> Shift+Period, 'A' -> Shift+A).
// Key_unknown when no key of the main block types it. Used by the --script `text` verb.
QKeyCombination usChordForChar(char32_t c);
std::uint32_t toMods(Qt::KeyboardModifiers mods);
Qt::KeyboardModifiers toQtMods(std::uint32_t mods);
// Full conversion. Text without a physical key becomes committed text (usage 0 + unicode scalar).
input::KeyEvent toKeyEvent(const QKeyEvent& ev, std::uint64_t nowNs);
input::PointerButton toButton(Qt::MouseButton b);

input::KeyChord chordFromQt(int qtKey, Qt::KeyboardModifiers mods);
QString usageLabel(input::Usage usage);            // "H", "Space", "⌫"
QString chordLabel(const input::KeyChord& chord);  // "Ctrl+Space", "⇧ H"

// Qt-backed adapter; selects the implementation for the running Qt platform when it is constructed.
//  - xcb: QWindow::setKeyboardGrabEnabled / setMouseGrabEnabled (XGrabKeyboard / XGrabPointer), which really keep
//    window-manager shortcuts away from the WM.
//  - wayland: a native backend (platform/wayland_capture*) speaks keyboard-shortcuts-inhibit, pointer-constraints
//    and relative-pointer on Qt's own connection, because Qt 6.10 has no API for them. Each is reported per
//    compositor: not advertised -> unavailable with the reason; advertised -> the request is made and what the
//    compositor actually put into effect is reported (it may ask the user, grant later, or suspend it).
//    Built without wayland-client / wayland-scanner the backend is absent and everything is reported unavailable.
//  - anything else: no capture.
// The global Leader (XDG GlobalShortcuts portal) is bound by DesktopIntegration; its state is reported here.
class QtInputPlatformAdapter final : public input::IInputPlatformAdapter {
public:
    explicit QtInputPlatformAdapter(bool fullscreenMode);
    ~QtInputPlatformAdapter() override;
    void setWindow(QWindow* w);  // window that owns keyboard/pointer when a grab is requested
    QWindow* window() const { return m_window; }

    input::PlatformInputCapabilities capabilities() const override;
    Status registerGlobalShortcut(const std::string& commandId, input::KeyChord chord) override;
    Status unregisterGlobalShortcut(const std::string& commandId) override;
    Status setSystemShortcutsInhibited(bool inhibited) override;
    Status setPointerCaptured(bool captured, bool relative) override;

    void setHostAltTab(bool enabled) {
        if (m_native)
            m_native->setHostAltTab(enabled);
    }
    void setFullscreen(bool enabled) { m_fullscreen = enabled; }
    bool shortcutsInhibited() const { return m_inhibited; }  // requested and accepted by the platform
    // In effect right now. X11: same as shortcutsInhibited(); Wayland: the compositor sent `active`.
    bool shortcutsInhibitActive() const;
    bool pointerCaptured() const { return m_captured; }
    bool relativePointer() const { return m_captured && m_relative; }
    // Relative motion arrives through onRelativeMotion (Wayland pointer lock) instead of pointer-move events.
    bool nativeRelativeMotion() const { return m_native && m_captured && m_relative; }
    bool hasNativeBackend() const { return m_native != nullptr; }

    // Capability state changed asynchronously (compositor activated / suspended the inhibition or the lock).
    std::function<void()> onStateChanged;
    // The platform ended an active pointer capture on its own; the capture is already gone.
    std::function<void()> onPointerCaptureRevoked;
    // Relative motion in device pixels while nativeRelativeMotion().
    std::function<void(double dx, double dy)> onRelativeMotion;
    QString platformName() const { return m_platform; }
    // Human-readable disclosure of what the host keeps (INP-015).
    QStringList disclosure() const;
    // DesktopIntegration::globalLeaderState() ("bound: Ctrl+Space", "unavailable: …"); "" = not attempted.
    void setGlobalShortcutState(const QString& state) { m_globalState = state; }

private:
    QString globalLine() const;
    QString m_platform, m_globalState;
    bool m_fullscreen = false;
    QPointer<QWindow> m_window;
    bool m_inhibited = false, m_inhibitTried = false, m_inhibitWorked = false;
    bool m_captured = false, m_relative = false;
    std::unique_ptr<platform::NativeCaptureBackend> m_native;  // Wayland; nullptr elsewhere
};

}  // namespace remotewm::shell
