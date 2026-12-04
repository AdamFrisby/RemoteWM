#include "qt_input.h"

#include <QGuiApplication>
#include <QHash>

#include "rws/input/keymap.h"

namespace rws::shell {

using namespace rws::input;

namespace {
struct KeyPair {
    int qt;
    Usage usage;
};
const KeyPair kPairs[] = {
    {Qt::Key_Return, key::Enter},
    {Qt::Key_Enter, key::KpEnter},
    {Qt::Key_Escape, key::Escape},
    {Qt::Key_Backspace, key::Backspace},
    {Qt::Key_Tab, key::Tab},
    {Qt::Key_Backtab, key::Tab},
    {Qt::Key_Space, key::Space},
    {Qt::Key_Minus, key::Minus},
    {Qt::Key_Underscore, key::Minus},
    {Qt::Key_Equal, key::Equal},
    {Qt::Key_Plus, key::Equal},
    {Qt::Key_BracketLeft, key::LeftBracket},
    {Qt::Key_BraceLeft, key::LeftBracket},
    {Qt::Key_BracketRight, key::RightBracket},
    {Qt::Key_BraceRight, key::RightBracket},
    {Qt::Key_Backslash, key::Backslash},
    {Qt::Key_Bar, key::Backslash},
    {Qt::Key_Semicolon, key::Semicolon},
    {Qt::Key_Colon, key::Semicolon},
    {Qt::Key_Apostrophe, key::Apostrophe},
    {Qt::Key_QuoteDbl, key::Apostrophe},
    {Qt::Key_QuoteLeft, key::Grave},
    {Qt::Key_AsciiTilde, key::Grave},
    {Qt::Key_Comma, key::Comma},
    {Qt::Key_Less, key::Comma},
    {Qt::Key_Period, key::Period},
    {Qt::Key_Greater, key::Period},
    {Qt::Key_Slash, key::Slash},
    {Qt::Key_Question, key::Slash},
    {Qt::Key_CapsLock, key::CapsLock},
    {Qt::Key_Print, key::PrintScreen},
    {Qt::Key_ScrollLock, key::ScrollLock},
    {Qt::Key_Pause, key::Pause},
    {Qt::Key_Insert, key::Insert},
    {Qt::Key_Home, key::Home},
    {Qt::Key_PageUp, key::PageUp},
    {Qt::Key_Delete, key::Delete},
    {Qt::Key_End, key::End},
    {Qt::Key_PageDown, key::PageDown},
    {Qt::Key_Right, key::Right},
    {Qt::Key_Left, key::Left},
    {Qt::Key_Down, key::Down},
    {Qt::Key_Up, key::Up},
    {Qt::Key_NumLock, key::NumLock},
    {Qt::Key_Menu, key::Menu},
    {Qt::Key_Control, key::LeftCtrl},
    {Qt::Key_Shift, key::LeftShift},
    {Qt::Key_Alt, key::LeftAlt},
    {Qt::Key_Meta, key::LeftGui},
    {Qt::Key_Super_L, key::LeftGui},
    {Qt::Key_Super_R, key::RightGui},
    {Qt::Key_AltGr, key::RightAlt},
    {Qt::Key_Exclam, key::Digit1},
    {Qt::Key_At, key::Digit2},
    {Qt::Key_NumberSign, key::Digit3},
    {Qt::Key_Dollar, key::Digit4},
    {Qt::Key_Percent, key::Digit5},
    {Qt::Key_AsciiCircum, key::Digit6},
    {Qt::Key_Ampersand, key::Digit7},
    {Qt::Key_Asterisk, key::Digit8},
    {Qt::Key_ParenLeft, key::Digit9},
    {Qt::Key_ParenRight, key::Digit0},
    {Qt::Key_VolumeMute, key::Mute},
    {Qt::Key_VolumeUp, key::VolumeUp},
    {Qt::Key_VolumeDown, key::VolumeDown},
};
}  // namespace

Usage qtKeyToUsage(int k) {
    if (k >= Qt::Key_A && k <= Qt::Key_Z)
        return hidKey(static_cast<std::uint16_t>(0x04 + (k - Qt::Key_A)));
    if (k >= Qt::Key_1 && k <= Qt::Key_9)
        return hidKey(static_cast<std::uint16_t>(0x1E + (k - Qt::Key_1)));
    if (k == Qt::Key_0)
        return key::Digit0;
    if (k >= Qt::Key_F1 && k <= Qt::Key_F12)
        return hidKey(static_cast<std::uint16_t>(0x3A + (k - Qt::Key_F1)));
    if (k >= Qt::Key_F13 && k <= Qt::Key_F24)
        return hidKey(static_cast<std::uint16_t>(0x68 + (k - Qt::Key_F13)));
    for (const KeyPair& p : kPairs)
        if (p.qt == k)
            return p.usage;
    return kNoUsage;
}

int usageToQtKey(Usage u) {
    if (u >= key::A && u <= key::Z)
        return Qt::Key_A + static_cast<int>(u - key::A);
    if (u >= key::Digit1 && u <= key::Digit9)
        return Qt::Key_1 + static_cast<int>(u - key::Digit1);
    if (u == key::Digit0)
        return Qt::Key_0;
    if (u >= key::F1 && u <= key::F12)
        return Qt::Key_F1 + static_cast<int>(u - key::F1);
    if (u >= key::F13 && u <= key::F24)
        return Qt::Key_F13 + static_cast<int>(u - key::F13);
    if (u == key::RightCtrl)
        return Qt::Key_Control;
    if (u == key::RightShift)
        return Qt::Key_Shift;
    for (const KeyPair& p : kPairs)
        if (p.usage == u)
            return p.qt;
    return Qt::Key_unknown;
}

Usage usageForEvent(const QKeyEvent& ev) {
#if defined(Q_OS_LINUX)
    if (ev.nativeScanCode() != 0)
        if (const Usage u = qtNativeScancodeLinuxToUsage(ev.nativeScanCode()); u != kNoUsage)
            return u;
#endif
    Usage u = qtKeyToUsage(ev.key());
    if ((ev.modifiers() & Qt::KeypadModifier) && u == key::Enter)
        u = key::KpEnter;
    return u;
}

std::uint32_t toMods(Qt::KeyboardModifiers m) {
    std::uint32_t out = 0;
    if (m & Qt::ShiftModifier)
        out |= ModShift;
    if (m & Qt::ControlModifier)
        out |= ModCtrl;
    if (m & Qt::AltModifier)
        out |= ModAlt;
    if (m & Qt::MetaModifier)
        out |= ModSuper;
    if (m & Qt::GroupSwitchModifier)
        out |= ModAltGr;
    return out;
}

Qt::KeyboardModifiers toQtMods(std::uint32_t mods) {
    Qt::KeyboardModifiers out;
    if (mods & ModShift)
        out |= Qt::ShiftModifier;
    if (mods & ModCtrl)
        out |= Qt::ControlModifier;
    if (mods & ModAlt)
        out |= Qt::AltModifier;
    if (mods & ModSuper)
        out |= Qt::MetaModifier;
    if (mods & ModAltGr)
        out |= Qt::GroupSwitchModifier;
    return out;
}

KeyEvent toKeyEvent(const QKeyEvent& ev, std::uint64_t nowNs) {
    KeyEvent k;
    k.usage = usageForEvent(ev);
    k.platformScancode = ev.nativeScanCode();
    k.pressed = ev.type() == QEvent::KeyPress;
    k.repeat = ev.isAutoRepeat();
    k.timeNs = nowNs;
    k.modifiers = toMods(ev.modifiers());
    // Platforms disagree on whether a modifier key's own bit is part of its event; normalise to "state after".
    if (const std::uint32_t own = modifierBitFor(k.usage)) {
        if (k.pressed)
            k.modifiers |= own;
        else
            k.modifiers &= ~own;
    }
    const QList<uint> ucs = ev.text().toUcs4();
    if (ucs.size() == 1 && ucs.first() >= 0x20 && ucs.first() != 0x7f && ucs.first() <= 0x10FFFF)
        k.unicode = ucs.first();
    k.deadKey = ev.key() >= Qt::Key_Dead_Grave && ev.key() <= Qt::Key_Dead_Longsolidusoverlay;
    return k;
}

PointerButton toButton(Qt::MouseButton b) {
    switch (b) {
        case Qt::LeftButton:
            return PointerButton::Left;
        case Qt::MiddleButton:
            return PointerButton::Middle;
        case Qt::RightButton:
            return PointerButton::Right;
        case Qt::BackButton:
            return PointerButton::Back;
        case Qt::ForwardButton:
            return PointerButton::Forward;
        default:
            return PointerButton::None;
    }
}

KeyChord chordFromQt(int qtKey, Qt::KeyboardModifiers mods) {
    return KeyChord{qtKeyToUsage(qtKey), toMods(mods) & kChordModMask};
}

QString usageLabel(Usage u) {
    static const QHash<Usage, QString> special{
        {key::Backspace, QStringLiteral("⌫")},   {key::Grave, QStringLiteral("`")},
        {key::Minus, QStringLiteral("-")},       {key::Equal, QStringLiteral("=")},
        {key::Left, QStringLiteral("←")},        {key::Right, QStringLiteral("→")},
        {key::Up, QStringLiteral("↑")},          {key::Down, QStringLiteral("↓")},
        {key::Semicolon, QStringLiteral(";")},   {key::Comma, QStringLiteral(",")},
        {key::Period, QStringLiteral(".")},      {key::Slash, QStringLiteral("/")},
        {key::LeftBracket, QStringLiteral("[")}, {key::RightBracket, QStringLiteral("]")},
        {key::Backslash, QStringLiteral("\\")},  {key::Apostrophe, QStringLiteral("'")},
        {key::LeftGui, QStringLiteral("Super")}, {key::RightGui, QStringLiteral("Super")}};
    if (auto it = special.find(u); it != special.end())
        return *it;
    if (const KeyInfo* info = keyInfo(u))
        return QString::fromLatin1(info->name);
    return QStringLiteral("?");
}

QString chordLabel(const KeyChord& c) {
    QString out;
    if (c.mods & ModCtrl)
        out += QStringLiteral("Ctrl+");
    if (c.mods & ModAlt)
        out += QStringLiteral("Alt+");
    if (c.mods & ModShift)
        out += QStringLiteral("Shift+");
    if (c.mods & ModSuper)
        out += QStringLiteral("Super+");
    if (c.mods & ModAltGr)
        out += QStringLiteral("AltGr+");
    return out + usageLabel(c.key);
}

// ---------------- platform adapter ----------------

QtInputPlatformAdapter::QtInputPlatformAdapter(bool fullscreenMode)
    : m_platform(QGuiApplication::platformName()), m_fullscreen(fullscreenMode) {}

void QtInputPlatformAdapter::setWindow(QWindow* w) {
    if (w == m_window)
        return;
    const bool inhibit = m_inhibited, captured = m_captured, relative = m_relative;
    if (m_window) {
        if (inhibit)
            (void)setSystemShortcutsInhibited(false);
        if (captured)
            (void)setPointerCaptured(false, false);
    }
    m_window = w;
    if (w && inhibit)
        (void)setSystemShortcutsInhibited(true);
    if (w && captured)
        (void)setPointerCaptured(true, relative);
}

PlatformInputCapabilities QtInputPlatformAdapter::capabilities() const {
    PlatformInputCapabilities c;
    c.mode = m_fullscreen ? ShortcutMode::FullscreenApplication : ShortcutMode::WindowedApplication;
    const bool xcb = m_platform == QLatin1String("xcb"), wayland = m_platform.startsWith(QLatin1String("wayland"));
    c.globalShortcuts = false;  // XDG GlobalShortcuts portal is not wired
#if defined(Q_OS_LINUX)
    c.physicalScancodes = xcb || wayland;
#endif
    // Only claim inhibition once the platform actually granted it.
    c.systemShortcutInhibit = m_inhibitTried ? m_inhibitWorked : false;
    c.keyboardGrab = xcb && m_inhibitWorked;
    c.inputCapture = xcb;             // pointer confinement + warp; Wayland pointer-constraints are not exposed by Qt
    c.guaranteedEscapeChord = false;  // only shell mode (own compositor session) can guarantee it
    if (wayland) {
        c.reservedShortcuts = {
            "All compositor shortcuts (Super, Alt+Tab, Ctrl+Alt+Fn, …): Qt's Wayland plugin offers no "
            "keyboard-shortcuts-inhibit, so "
            "they stay with the compositor; use shell mode (own compositor session) for full ownership",
            "Secure attention and power keys"};
    } else if (xcb) {
        c.reservedShortcuts = {"Window-manager shortcuts while the keyboard grab is not active",
                               "Ctrl+Alt+Fn VT switching, secure attention and power keys"};
    } else {
        c.reservedShortcuts = {"All host shortcuts: this Qt platform (" + m_platform.toStdString() +
                               ") offers no keyboard grab"};
    }
    return c;
}

QStringList QtInputPlatformAdapter::disclosure() const {
    const PlatformInputCapabilities c = capabilities();
    QStringList out;
    out << QStringLiteral("Platform: %1 · %2")
               .arg(m_platform, c.mode == ShortcutMode::FullscreenApplication
                                    ? QStringLiteral("full-screen application mode")
                                    : QStringLiteral("windowed application mode"));
    out << (c.physicalScancodes ? QStringLiteral("Physical scancodes: yes")
                                : QStringLiteral("Physical scancodes: no (text fallback)"));
    out << (m_inhibitTried ? (m_inhibitWorked ? QStringLiteral("Host shortcut inhibition: granted")
                                              : QStringLiteral("Host shortcut inhibition: refused by the platform"))
                           : QStringLiteral("Host shortcut inhibition: not requested"));
    out << QStringLiteral("Global shortcuts while unfocused: not available");
    out << (c.inputCapture ? QStringLiteral("Pointer capture: available")
                           : QStringLiteral("Pointer capture: not available on this platform"));
    for (const std::string& r : c.reservedShortcuts)
        out << QStringLiteral("Host keeps: ") + QString::fromStdString(r);
    return out;
}

Status QtInputPlatformAdapter::registerGlobalShortcut(const std::string&, KeyChord) {
    return fail(ErrorCode::Unsupported,
                "global shortcuts need the XDG GlobalShortcuts portal, which this build does not use");
}
Status QtInputPlatformAdapter::unregisterGlobalShortcut(const std::string&) {
    return fail(ErrorCode::Unsupported, "no global shortcuts are registered");
}

Status QtInputPlatformAdapter::setSystemShortcutsInhibited(bool inhibited) {
    if (!m_window)
        return fail(ErrorCode::Unavailable, "no window owns the keyboard");
    if (!inhibited) {
        if (m_inhibited)
            m_window->setKeyboardGrabEnabled(false);
        m_inhibited = false;
        return {};
    }
    if (m_platform != QLatin1String("xcb") && !m_platform.startsWith(QLatin1String("wayland")))
        return fail(ErrorCode::Unsupported, "this Qt platform has no keyboard grab or shortcut inhibition");
    m_inhibitTried = true;
    m_inhibitWorked = m_window->setKeyboardGrabEnabled(true);
    m_inhibited = m_inhibitWorked;
    if (!m_inhibitWorked)
        return fail(ErrorCode::Unsupported,
                    m_platform == QLatin1String("xcb")
                        ? "the X server refused the keyboard grab"
                        : "Qt's Wayland platform does not implement keyboard-shortcuts-inhibit");
    return {};
}

Status QtInputPlatformAdapter::setPointerCaptured(bool captured, bool relative) {
    if (!m_window)
        return fail(ErrorCode::Unavailable, "no window owns the pointer");
    if (!captured) {
        if (m_captured)
            m_window->setMouseGrabEnabled(false);
        m_captured = m_relative = false;
        return {};
    }
    if (m_platform != QLatin1String("xcb"))
        return fail(ErrorCode::Unsupported, "pointer capture is only implemented for X11 (xcb)");
    if (!m_window->setMouseGrabEnabled(true))
        return fail(ErrorCode::Unsupported, "the platform refused the pointer grab");
    m_captured = true;
    m_relative = relative;
    return {};
}

}  // namespace rws::shell
