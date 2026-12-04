// Qt platform input adapter (design §12.11, §28.1): QKeyEvent/QMouseEvent -> rws::input values, chord labels,
// and the IInputPlatformAdapter implementation that reports what the running Qt platform can really do.
#pragma once
#include <QKeyEvent>
#include <QPointer>
#include <QString>
#include <QWindow>

#include "rws/input/leader.h"
#include "rws/input/platform_adapter.h"
#include "rws/input/types.h"

namespace rws::shell {

// Physical key for an event. Linux platforms deliver the XKB keycode as nativeScanCode (layout independent);
// events without one (synthetic events, input methods) fall back to the Qt key's US-layout position.
input::Usage usageForEvent(const QKeyEvent& ev);
input::Usage qtKeyToUsage(int qtKey);
int usageToQtKey(input::Usage usage);  // Qt::Key_unknown when there is no equivalent
std::uint32_t toMods(Qt::KeyboardModifiers mods);
Qt::KeyboardModifiers toQtMods(std::uint32_t mods);
// Full conversion. Text without a physical key becomes committed text (usage 0 + unicode scalar).
input::KeyEvent toKeyEvent(const QKeyEvent& ev, std::uint64_t nowNs);
input::PointerButton toButton(Qt::MouseButton b);

input::KeyChord chordFromQt(int qtKey, Qt::KeyboardModifiers mods);
QString usageLabel(input::Usage usage);            // "H", "Space", "⌫"
QString chordLabel(const input::KeyChord& chord);  // "Ctrl+Space", "⇧ H"

// Qt-backed adapter. Host-shortcut inhibition uses QWindow::setKeyboardGrabEnabled: on X11 (xcb) that is
// XGrabKeyboard and really keeps window-manager shortcuts away from the WM. Qt's Wayland platform plugin (6.10)
// does not implement the keyboard-shortcuts-inhibit protocol, so there the request is refused and the capability
// is reported as unavailable; nothing is claimed that was not granted. Global shortcuts (XDG GlobalShortcuts
// portal) and Wayland pointer constraints are not wired either and are reported as unsupported.
class QtInputPlatformAdapter final : public input::IInputPlatformAdapter {
public:
    explicit QtInputPlatformAdapter(bool fullscreenMode);
    void setWindow(QWindow* w);  // window that owns keyboard/pointer when a grab is requested
    QWindow* window() const { return m_window; }

    input::PlatformInputCapabilities capabilities() const override;
    Status registerGlobalShortcut(const std::string& commandId, input::KeyChord chord) override;
    Status unregisterGlobalShortcut(const std::string& commandId) override;
    Status setSystemShortcutsInhibited(bool inhibited) override;
    Status setPointerCaptured(bool captured, bool relative) override;

    bool shortcutsInhibited() const { return m_inhibited; }
    bool pointerCaptured() const { return m_captured; }
    bool relativePointer() const { return m_captured && m_relative; }
    QString platformName() const { return m_platform; }
    // Human-readable disclosure of what the host keeps (INP-015).
    QStringList disclosure() const;

private:
    QString m_platform;
    bool m_fullscreen = false;
    QPointer<QWindow> m_window;
    bool m_inhibited = false, m_inhibitTried = false, m_inhibitWorked = false;
    bool m_captured = false, m_relative = false;
};

}  // namespace rws::shell
