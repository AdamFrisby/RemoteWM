#include "leader_machine.h"

#include <QKeySequence>

namespace rws::shell {

namespace {
constexpr int kModMask = Qt::ShiftModifier | Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier;
int modifierFor(int key) {
    switch (key) {
        case Qt::Key_Shift: return Qt::ShiftModifier;
        case Qt::Key_Control: return Qt::ControlModifier;
        case Qt::Key_Alt: case Qt::Key_AltGr: return Qt::AltModifier;
        case Qt::Key_Meta: case Qt::Key_Super_L: case Qt::Key_Super_R: return Qt::MetaModifier;
        default: return 0;
    }
}
}  // namespace

LeaderMachine::LeaderMachine() : m_leaderKey(Qt::Key_Space), m_leaderMods(Qt::ControlModifier), m_bindings(defaultBindings()) {}

bool LeaderMachine::isModifierKey(int key) {
    return modifierFor(key) != 0 || key == Qt::Key_CapsLock || key == Qt::Key_NumLock || key == Qt::Key_Hyper_L || key == Qt::Key_Hyper_R;
}

QString LeaderMachine::leaderLabel() const {
    return QKeySequence(QKeyCombination(Qt::KeyboardModifiers(m_leaderMods), static_cast<Qt::Key>(m_leaderKey))).toString(QKeySequence::PortableText);
}

void LeaderMachine::enter(qint64 nowMs) {
    m_pending = true;
    m_enteredAt = nowMs;
    m_swallowed.unite(m_forwardedDown);  // their releases must not reach the (already released) remote
    m_forwardedDown.clear();
}

void LeaderMachine::cancel() {
    m_pending = false;
    m_staleMods = 0;
}

bool LeaderMachine::tick(qint64 nowMs) {
    if (m_pending && m_timeoutMs > 0 && nowMs - m_enteredAt >= m_timeoutMs) {
        cancel();
        return true;
    }
    return false;
}

LeaderResult LeaderMachine::onKey(int key, int rawMods, bool pressed, bool autoRepeat, qint64 nowMs) {
    const int mods = rawMods & kModMask;
    if (!pressed) {
        m_staleMods &= ~modifierFor(key);
        if (m_swallowed.remove(key)) return {LeaderResult::Consumed, {}, {}};
        m_forwardedDown.remove(key);
        if (m_pending) return {LeaderResult::Consumed, {}, {}};
        return {LeaderResult::Forward, {}, {}};
    }

    if (!m_pending) {
        if (key == m_leaderKey && mods == m_leaderMods) {
            if (autoRepeat) return {LeaderResult::Consumed, {}, {}};
            enter(nowMs);
            m_staleMods = m_leaderMods;
            m_swallowed.insert(key);
            return {LeaderResult::EnteredLeader, {}, {}};
        }
        if (m_swallowed.contains(key)) return {LeaderResult::Consumed, {}, {}};  // auto-repeat of a swallowed key
        m_forwardedDown.insert(key);
        return {LeaderResult::Forward, {}, {}};
    }

    // Prefix mode: everything is consumed locally.
    m_swallowed.insert(key);
    if (isModifierKey(key)) {
        m_staleMods &= ~modifierFor(key);  // a fresh press of the modifier makes it intentional
        return {LeaderResult::Consumed, {}, {}};
    }
    if (autoRepeat) return {LeaderResult::Consumed, {}, {}};
    if (tick(nowMs)) return {LeaderResult::Cancelled, {}, {}};
    const int effective = mods & ~m_staleMods;
    if (key == m_leaderKey && mods == m_leaderMods && m_staleMods == 0) {
        cancel();
        return {LeaderResult::SendLeaderToRemote, {}, {}};
    }
    if (key == Qt::Key_Escape) {  // §12.1: <Leader> Esc always returns control locally
        cancel();
        return {LeaderResult::Command, QStringLiteral("input.escape"), {}};
    }
    for (const LeaderBinding& b : m_bindings) {
        if (b.key == key && b.mods == effective) {
            cancel();
            return {LeaderResult::Command, b.command, b.args};
        }
    }
    cancel();
    return {LeaderResult::Cancelled, {}, {}};
}

QVector<LeaderBinding> LeaderMachine::defaultBindings() {
    QVector<LeaderBinding> b;
    const int S = Qt::ShiftModifier, C = Qt::ControlModifier;
    auto add = [&](int key, int mods, const char* cmd, const char* label, const char* title, const char* group, QVariantMap args = {}, bool hud = true) {
        b.push_back({key, mods, QString::fromLatin1(cmd), std::move(args), QString::fromUtf8(label), QString::fromUtf8(title), QString::fromLatin1(group), hud});
    };
    // Navigation
    static const int shifted[9] = {Qt::Key_Exclam, Qt::Key_At, Qt::Key_NumberSign, Qt::Key_Dollar, Qt::Key_Percent, Qt::Key_AsciiCircum, Qt::Key_Ampersand, Qt::Key_Asterisk, Qt::Key_ParenLeft};
    for (int i = 1; i <= 9; ++i) {
        add(Qt::Key_0 + i, 0, "focus.slot", i == 1 ? "1…9" : "", "Focus endpoint slot", "Navigate", {{QStringLiteral("slot"), i}}, i == 1);
        add(Qt::Key_0 + i, S, "workspace.activate", i == 1 ? "⇧ 1…9" : "", "Activate workspace slot", "Navigate", {{QStringLiteral("slot"), i}}, i == 1);
        add(shifted[i - 1], S, "workspace.activate", "", "", "Navigate", {{QStringLiteral("slot"), i}}, false);  // US-layout shifted digits
    }
    struct Dir { int key; int arrow; const char* name; const char* label; };
    static const Dir dirs[4] = {{Qt::Key_H, Qt::Key_Left, "left", "H"}, {Qt::Key_J, Qt::Key_Down, "down", "J"}, {Qt::Key_K, Qt::Key_Up, "up", "K"}, {Qt::Key_L, Qt::Key_Right, "right", "L"}};
    for (const Dir& d : dirs) {
        const QVariantMap a{{QStringLiteral("direction"), QString::fromLatin1(d.name)}};
        const bool first = d.key == Qt::Key_H;
        add(d.key, 0, "focus.direction", first ? "H J K L" : "", "Focus left / down / up / right", "Navigate", a, first);
        add(d.arrow, 0, "focus.direction", "", "", "Navigate", a, false);
        add(d.key, S, "tile.swap", first ? "⇧ H J K L" : "", "Swap tile toward direction", "Tile", a, first);
        add(d.key, C, "tile.resize", first ? "Ctrl H J K L" : "", "Resize toward direction", "Tile", a, first);
    }
    add(Qt::Key_QuoteLeft, 0, "focus.previous", "`", "Previous endpoint", "Navigate");
    add(Qt::Key_Tab, 0, "focus.cycleRecent", "Tab", "Cycle recent endpoints", "Navigate");
    add(Qt::Key_Space, 0, "view.overview.toggle", "Space", "Overview", "Navigate");
    add(Qt::Key_P, 0, "view.palette.open", "P", "Command palette", "Navigate");
    add(Qt::Key_N, 0, "view.workspaces.toggle", "N", "Workspace switcher", "Navigate");
    add(Qt::Key_0, 0, "focus.clear", "0", "Clear input focus", "Navigate");
    add(Qt::Key_Escape, 0, "input.escape", "Esc", "Release capture / cancel", "Navigate");
    // Tile control
    add(Qt::Key_Return, 0, "tile.maximise.toggle", "Enter", "Maximise / restore", "Tile");
    add(Qt::Key_Enter, 0, "tile.maximise.toggle", "", "", "Tile", {}, false);
    add(Qt::Key_Z, 0, "tile.peek", "Z", "Temporary peek", "Tile");
    add(Qt::Key_M, 0, "tile.move", "M", "Move tile mode", "Tile");
    add(Qt::Key_I, 0, "tile.pip.toggle", "I", "Picture-in-picture", "Tile");
    add(Qt::Key_F, 0, "tile.fit.cycle", "F", "Cycle fit mode", "Tile");
    add(Qt::Key_T, 0, "view.zoneEdit.toggle", "T", "Edit zones / templates", "Tile");
    add(Qt::Key_X, 0, "view.seamless.toggle", "X", "Seamless windows mode", "Tile");
    add(Qt::Key_L, S | C, "workspace.lock.toggle", "", "Lock workspace editing", "Tile", {}, false);
    // Session control
    add(Qt::Key_W, 0, "endpoint.wake", "W", "Wake endpoint", "Session");
    add(Qt::Key_R, 0, "endpoint.connect", "R", "Connect / reconnect", "Session");
    add(Qt::Key_D, 0, "endpoint.disconnect", "D", "Disconnect transport", "Session");
    add(Qt::Key_E, 0, "view.inspector.toggle", "E", "Endpoint inspector", "Session");
    add(Qt::Key_Q, 0, "output.suppress.toggle", "Q", "Suppress / resume output", "Session");
    add(Qt::Key_S, 0, "key.special", "S", "Send special key", "Session");
    add(Qt::Key_G, 0, "projection.inspect", "G", "Virtual desktop projection", "Session");
    add(Qt::Key_Backspace, 0, "security.shield.toggle", "⌫", "Shield (hide remote pixels)", "Session");
    // Media and data
    add(Qt::Key_A, 0, "audio.followFocus.toggle", "A", "Audio follows focus", "Media & data");
    add(Qt::Key_A, S, "audio.pin.toggle", "⇧ A", "Pin focused audio", "Media & data");
    add(Qt::Key_U, 0, "audio.muteAll.toggle", "U", "Mute all remote audio", "Media & data");
    add(Qt::Key_C, 0, "clipboard.history", "C", "Clipboard provenance", "Media & data");
    add(Qt::Key_V, 0, "clipboard.paste", "V", "Paste into focused endpoint", "Media & data");
    return b;
}

}  // namespace rws::shell
