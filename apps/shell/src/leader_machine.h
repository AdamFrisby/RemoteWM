// Interim local Leader state machine (design §12.1–12.2). Will be replaced by libs/input; the surface is
// deliberately small: feed key events, get back what to do with them.
#pragma once
#include <QSet>
#include <QString>
#include <QVariantMap>
#include <QVector>

namespace rws::shell {

struct LeaderBinding {
    int key = 0;        // Qt::Key
    int mods = 0;       // Qt::KeyboardModifiers subset of Shift|Ctrl|Alt|Meta
    QString command;
    QVariantMap args;
    QString keyLabel;   // e.g. "H", "Shift+1"
    QString title;
    QString group;
    bool showInHud = true;
};

struct LeaderResult {
    enum Kind {
        Forward,             // not ours: deliver to the remote target / local UI
        Consumed,            // swallowed locally, nothing else to do
        EnteredLeader,       // swallowed; prefix mode started (release remote keys now)
        Command,             // swallowed; run `command` with `args`
        SendLeaderToRemote,  // double-Leader: send the physical leader chord to the remote
        Cancelled,           // swallowed; prefix mode ended by an unbound key
    };
    Kind kind = Forward;
    QString command;
    QVariantMap args;
};

class LeaderMachine {
public:
    LeaderMachine();
    void setLeader(int key, int mods) { m_leaderKey = key; m_leaderMods = mods; }
    int leaderKey() const { return m_leaderKey; }
    int leaderMods() const { return m_leaderMods; }
    QString leaderLabel() const;
    void setTimeoutMs(int ms) { m_timeoutMs = ms; }
    int timeoutMs() const { return m_timeoutMs; }
    void setBindings(QVector<LeaderBinding> b) { m_bindings = std::move(b); }
    const QVector<LeaderBinding>& bindings() const { return m_bindings; }

    LeaderResult onKey(int key, int mods, bool pressed, bool autoRepeat, qint64 nowMs);
    bool pending() const { return m_pending; }
    // Returns true when prefix mode just timed out.
    bool tick(qint64 nowMs);
    void cancel();
    // Programmatic entry (scripts / tests / `leader` CLI token).
    void enter(qint64 nowMs);

    static QVector<LeaderBinding> defaultBindings();
    static bool isModifierKey(int key);

private:
    int m_leaderKey;
    int m_leaderMods;
    int m_timeoutMs = 3000;
    bool m_pending = false;
    qint64 m_enteredAt = 0;
    int m_staleMods = 0;      // modifiers still held from the leader chord itself
    QSet<int> m_forwardedDown;  // keys whose press was forwarded
    QSet<int> m_swallowed;      // keys whose release must be swallowed
    QVector<LeaderBinding> m_bindings;
};

}  // namespace rws::shell
