#include "qt_input.h"

#include <QGuiApplication>
#include <QHash>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

#include "remotewm/input/keymap.h"

namespace remotewm::shell {

using namespace remotewm::input;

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

QKeyCombination usChordForChar(char32_t c) {
    for (const bool shift : {false, true})
        for (std::uint16_t id = 0x04; id <= 0x38; ++id) {  // letters, digits, Enter..Slash (the US main block)
            const Usage u = hidKey(id);
            if (input::usLayoutChar(u, shift) != c)
                continue;
            const int key = usageToQtKey(u);
            if (key == Qt::Key_unknown)
                continue;
            return QKeyCombination(shift ? Qt::ShiftModifier : Qt::NoModifier, static_cast<Qt::Key>(key));
        }
    return QKeyCombination(Qt::NoModifier, Qt::Key_unknown);
}

quint32 nativeScancodeForUsage(Usage usage) {
#if defined(Q_OS_WIN)
    const auto rdp = input::usageToRdpScancode(usage);
    return rdp ? (quint32{rdp->code} | (rdp->extended ? 0x100u : 0u)) : 0u;
#else
    return input::usageToQtNativeScancodeLinux(usage).value_or(0);
#endif
}

Usage usageForEvent(const QKeyEvent& ev) {
#if defined(Q_OS_LINUX)
    if (ev.nativeScanCode() != 0)
        if (const Usage u = qtNativeScancodeLinuxToUsage(ev.nativeScanCode()); u != kNoUsage)
            return u;
#elif defined(Q_OS_WIN)
    // Programmable buttons can retain the original key's scan code, or supply none at all.
    // Prefer the reported extended function key over that unrelated physical position.
    const auto vk = ev.nativeVirtualKey();
    if (vk >= VK_F13 && vk <= VK_F24)
        return qtKeyToUsage(Qt::Key_F13 + static_cast<int>(vk - VK_F13));
    if (ev.key() >= Qt::Key_F13 && ev.key() <= Qt::Key_F24)
        return qtKeyToUsage(ev.key());
    // Qt on Windows: the set-1 make code in bits 0-7, 0x100 for the E0 (extended) prefix (ADR 0016).
    if (const quint32 sc = ev.nativeScanCode(); sc != 0)
        if (const Usage u = input::rdpScancodeToUsage(static_cast<std::uint8_t>(sc & 0xFF), (sc & 0x100) != 0);
            u != kNoUsage)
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
#if defined(Q_OS_WIN)
    // The wire field is the XKB keycode of the physical key (worker_control.proto); Windows' set-1 scan codes are a
    // different numbering, so send the XKB code of the HID usage instead (ADR 0016).
    k.platformScancode = input::usageToXkbKeycode(k.usage).value_or(0);
#else
    k.platformScancode = ev.nativeScanCode();
#endif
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
    : m_platform(QGuiApplication::platformName()), m_fullscreen(fullscreenMode) {
    if (m_platform.startsWith(QLatin1String("wayland")))
        m_native = platform::createWaylandCaptureBackend();
#ifdef Q_OS_WIN
    if (m_platform == QLatin1String("windows"))
        m_native = platform::createWindowsCaptureBackend();
#endif
    if (!m_native)
        return;
    m_native->onStateChanged = [this] {
        if (onStateChanged)
            onStateChanged();
    };
    m_native->onPointerLockRevoked = [this] {
        m_captured = m_relative = false;
        if (onPointerCaptureRevoked)
            onPointerCaptureRevoked();
    };
    m_native->onRelativeMotion = [this](double dx, double dy) {
        if (m_captured && m_relative && onRelativeMotion)
            onRelativeMotion(dx, dy);
    };
}

QtInputPlatformAdapter::~QtInputPlatformAdapter() = default;

void QtInputPlatformAdapter::setWindow(QWindow* w) {
    if (w == m_window)
        return;
    if (m_native) {  // the backend moves the inhibition itself and revokes a capture bound to the old surface
        m_window = w;
        m_native->setWindow(w);
        return;
    }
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

bool QtInputPlatformAdapter::shortcutsInhibitActive() const {
    if (m_native)
        return m_native->state().shortcutsInhibit == platform::CapturePhase::Active;
    return m_inhibited;
}

PlatformInputCapabilities QtInputPlatformAdapter::capabilities() const {
    PlatformInputCapabilities c;
    c.mode = m_fullscreen ? ShortcutMode::FullscreenApplication : ShortcutMode::WindowedApplication;
    const bool xcb = m_platform == QLatin1String("xcb"), wayland = m_platform.startsWith(QLatin1String("wayland"));
    c.globalShortcuts = m_globalState.startsWith(QLatin1String("bound"));  // XDG GlobalShortcuts portal (main)
#if defined(Q_OS_LINUX)
    c.physicalScancodes = xcb || wayland;
#endif
    c.guaranteedEscapeChord = false;  // only shell mode (own compositor session) can guarantee it
    if (m_native) {
        const platform::NativeCaptureState st = m_native->state();
        // Advertised by this compositor, and not currently asked-for-but-withheld: while a request is pending,
        // suspended or denied the capability is reported as absent, because shortcuts do stay with the compositor.
        c.systemShortcutInhibit =
            st.shortcutsInhibitAvailable && st.shortcutsInhibit != platform::CapturePhase::Requested;
        c.keyboardGrab = false;  // inhibition is a request the compositor may refuse; never full ownership
        c.inputCapture = st.pointerLockAvailable && st.relativePointerAvailable;
        if (!st.shortcutsInhibitAvailable)
            c.reservedShortcuts.push_back("All compositor shortcuts (Super, Alt+Tab, …): " + st.shortcutsInhibitReason);
        else
            c.reservedShortcuts.push_back(
                "Compositor shortcuts whenever the compositor does not honour the inhibition (it may ask the "
                "user first, and can suspend it at any time), and the compositor's own escape shortcut");
        if (!st.pointerLockAvailable)
            c.reservedShortcuts.push_back("Pointer: " + st.pointerLockReason);
        else if (!st.relativePointerAvailable)
            c.reservedShortcuts.push_back("Relative pointer: " + st.relativePointerReason);
        c.reservedShortcuts.push_back("Secure attention, VT switching and power keys");
        return c;
    }
    // Only claim inhibition once the platform actually granted it.
    c.systemShortcutInhibit = m_inhibitTried ? m_inhibitWorked : false;
    c.keyboardGrab = xcb && m_inhibitWorked;
    c.inputCapture = xcb;  // pointer grab + warp
    if (wayland) {
        c.reservedShortcuts = {
            std::string("All compositor shortcuts (Super, Alt+Tab, Ctrl+Alt+Fn, …): ") +
                (platform::waylandCaptureCompiledIn() ? "no Wayland connection is available to this process"
                                                      : "this build has no Wayland capture component (built without "
                                                        "wayland-client / wayland-scanner)"),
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
    if (m_native) {
        using platform::CapturePhase;
        const platform::NativeCaptureState st = m_native->state();
        if (!st.shortcutsInhibitAvailable)
            out << QStringLiteral("Host shortcut inhibition: not available (%1)")
                       .arg(QString::fromStdString(st.shortcutsInhibitReason));
        else if (st.shortcutsInhibit == CapturePhase::Active)
            out << QStringLiteral("Host shortcut inhibition: active (confirmed by the compositor)");
        else if (st.shortcutsInhibit == CapturePhase::Requested)
            out << QStringLiteral(
                "Host shortcut inhibition: requested, not in effect (window not focused, or the "
                "compositor has not granted it)");
        else
            out << QStringLiteral("Host shortcut inhibition: available, not requested");
        out << globalLine();
        if (!st.pointerLockAvailable)
            out << QStringLiteral("Pointer capture: not available (%1)")
                       .arg(QString::fromStdString(st.pointerLockReason));
        else if (st.pointerLock == CapturePhase::Active)
            out << (st.relativeMotion ? QStringLiteral("Pointer capture: locked, relative motion")
                                      : QStringLiteral("Pointer capture: confined to the window"));
        else if (st.pointerLock == CapturePhase::Requested)
            out << QStringLiteral(
                "Pointer capture: requested, waiting for the compositor (the pointer must be "
                "over the focused window)");
        else if (!st.relativePointerAvailable)
            out << QStringLiteral("Pointer capture: confinement only (%1)")
                       .arg(QString::fromStdString(st.relativePointerReason));
        else
            out << QStringLiteral("Pointer capture: available (lock + relative motion)");
    } else {
        out << (m_inhibitTried ? (m_inhibitWorked ? QStringLiteral("Host shortcut inhibition: granted")
                                                  : QStringLiteral("Host shortcut inhibition: refused by the platform"))
                               : QStringLiteral("Host shortcut inhibition: not requested"));
        out << globalLine();
        out << (c.inputCapture ? QStringLiteral("Pointer capture: available")
                               : QStringLiteral("Pointer capture: not available on this platform"));
    }
    for (const std::string& r : c.reservedShortcuts)
        out << QStringLiteral("Host keeps: ") + QString::fromStdString(r);
    return out;
}

QString QtInputPlatformAdapter::globalLine() const {
    return m_globalState.isEmpty()
               ? QStringLiteral("Global Leader while unfocused: not available")
               : QStringLiteral("Global Leader while unfocused (GlobalShortcuts portal): ") + m_globalState;
}

Status QtInputPlatformAdapter::registerGlobalShortcut(const std::string&, KeyChord) {
    return fail(ErrorCode::Unsupported,
                "global shortcuts need the XDG GlobalShortcuts portal, which this build does not use");
}
Status QtInputPlatformAdapter::unregisterGlobalShortcut(const std::string&) {
    return fail(ErrorCode::Unsupported, "no global shortcuts are registered");
}

Status QtInputPlatformAdapter::setSystemShortcutsInhibited(bool inhibited) {
    if (m_native) {
        if (inhibited)
            m_inhibitTried = true;
        const Status st = m_native->setShortcutsInhibited(inhibited);
        m_inhibited = inhibited && st.has_value();
        if (inhibited)
            m_inhibitWorked = st.has_value();
        return st;
    }
    if (!m_window)
        return fail(ErrorCode::Unavailable, "no window owns the keyboard");
    if (!inhibited) {
        if (m_inhibited)
            m_window->setKeyboardGrabEnabled(false);
        m_inhibited = false;
        return {};
    }
    if (m_platform != QLatin1String("xcb"))
        return fail(ErrorCode::Unsupported, m_platform.startsWith(QLatin1String("wayland"))
                                                ? "no Wayland capture component in this build or no Wayland connection"
                                                : "this Qt platform has no keyboard grab or shortcut inhibition");
    m_inhibitTried = true;
    m_inhibitWorked = m_window->setKeyboardGrabEnabled(true);
    m_inhibited = m_inhibitWorked;
    if (!m_inhibitWorked)
        return fail(ErrorCode::Unsupported, "the X server refused the keyboard grab");
    return {};
}

Status QtInputPlatformAdapter::setPointerCaptured(bool captured, bool relative) {
    if (m_native) {
        const Status st = m_native->setPointerLocked(captured, relative);
        m_captured = captured && st.has_value();
        m_relative = m_captured && relative;
        return st;
    }
    if (!m_window)
        return fail(ErrorCode::Unavailable, "no window owns the pointer");
    if (!captured) {
        if (m_captured)
            m_window->setMouseGrabEnabled(false);
        m_captured = m_relative = false;
        return {};
    }
    if (m_platform != QLatin1String("xcb"))
        return fail(ErrorCode::Unsupported, "pointer capture is not available on this platform");
    if (!m_window->setMouseGrabEnabled(true))
        return fail(ErrorCode::Unsupported, "the platform refused the pointer grab");
    m_captured = true;
    m_relative = relative;
    return {};
}

}  // namespace remotewm::shell
