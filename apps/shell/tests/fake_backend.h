// Backend double for controller tests: records every effect the shell asks for, in order.
#pragma once
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QStringList>
#include <ostream>

#include "rws/input/keymap.h"
#include "rws/layout/topology.h"
#include "shell_backend.h"

class FakeBackend : public ShellBackend {
public:
    struct Ep {
        QString alias, os = QStringLiteral("linux"), protocol = QStringLiteral("VNC");
        int slot = 0;
        bool live = true, hasSession = true, dynamicResolution = true, relativePointer = false;
        QSize remote{1920, 1080};
    };
    FakeBackend() { setCoreState(QStringLiteral("connected")); }

    static QString endpointId(const QString& alias) {
        return rws::shell::idString(rws::layout::deterministicUuid("fake-endpoint:" + alias.toStdString()));
    }
    static QString sessionIdFor(const QString& alias) {
        return rws::shell::idString(rws::layout::deterministicUuid("fake-session:" + alias.toStdString()));
    }
    QString aliasOfSession(const rws::SessionId& s) const {
        for (const Ep& e : eps)
            if (sessionIdFor(e.alias) == rws::shell::idString(s))
                return e.alias;
        return QStringLiteral("?");
    }
    Ep* ep(const QString& alias) {
        for (Ep& e : eps)
            if (e.alias == alias)
                return &e;
        return nullptr;
    }
    void add(const QString& alias, int slot, const QString& os = QStringLiteral("linux")) {
        Ep e;
        e.alias = alias;
        e.slot = slot;
        e.os = os;
        eps.push_back(e);
        publish();
    }
    void publish() {
        QVariantList rows;
        for (const Ep& e : eps)
            rows.push_back(QVariantMap{{"id", endpointId(e.alias)},
                                       {"name", e.alias},
                                       {"alias", e.alias},
                                       {"os", e.os},
                                       {"protocol", e.protocol},
                                       {"state", e.live ? "Live" : "Offline"},
                                       {"freshness", e.live ? "live" : "cached"},
                                       {"acceptsInput", e.live && e.hasSession && !shielded()},
                                       {"slot", e.slot},
                                       {"colour", "#4FC3F7"},
                                       {"sessionId", e.hasSession ? sessionIdFor(e.alias) : QString()},
                                       {"surfaceId", QString()},
                                       {"identityState", QString()},
                                       {"remoteWidth", e.remote.width()},
                                       {"remoteHeight", e.remote.height()},
                                       {"dynamicResolution", e.dynamicResolution},
                                       {"relativePointer", e.relativePointer}});
        syncEndpoints(rows);
    }
    void setShield(bool on) {
        setShielded(on);
        publish();
    }
    void setLayouts(std::vector<WorkspaceInfo> infos, const QString& active) {
        stored = std::move(infos);
        activeId = active;
        setWorkspaces(stored, activeId);
    }
    void addWindow(const QString& id, const QString& alias, quint64 number, const QRect& remote,
                   bool ownSurface = false) {
        windows.push_back(QVariantMap{
            {"id", id},
            {"endpointId", endpointId(alias)},
            {"sessionId", sessionIdFor(alias)},
            {"windowId", number},
            {"title", id},
            {"app", "app"},
            {"state", "normal"},
            {"pixelSource", ownSurface ? "surface" : "crop"},
            {"surfaceId", ownSurface ? QStringLiteral("surface:own-") + id : QStringLiteral("surface:") + alias},
            {"sx", ownSurface ? 0 : remote.x()},
            {"sy", ownSurface ? 0 : remote.y()},
            {"sw", remote.width()},
            {"sh", remote.height()},
            {"rx", remote.x()},
            {"ry", remote.y()},
            {"rw", remote.width()},
            {"rh", remote.height()}});
        m_remoteWindows.sync(windows);
    }

    QString persistenceLabel() const override { return QStringLiteral("fake"); }
    void saveWorkspace(const rws::layout::WorkspaceLayout& layout, bool activate) override {
        log << QStringLiteral("save_workspace:%1:%2 zones:%3 tiles")
                   .arg(QString::fromStdString(layout.name))
                   .arg(layout.zones.size())
                   .arg(layout.tiles.size());
        saved.push_back(layout);
        bool found = false;
        for (auto& w : stored)
            if (w.layout.id == layout.id) {
                w.layout = layout;
                found = true;
            }
        if (!found) {
            WorkspaceInfo i;
            i.layout = layout;
            stored.push_back(i);
        }
        if (activate)
            activeId = rws::shell::idString(layout.id);
        setWorkspaces(stored, activeId);
    }
    void saveTopologyProfile(const rws::layout::TopologyProfile& p) override {
        log << QStringLiteral("save_topology:") + QString::fromStdString(p.name);
        auto all = m_profiles;
        bool found = false;
        for (auto& q : all)
            if (q.id == p.id) {
                q = p;
                found = true;
            }
        if (!found)
            all.push_back(p);
        setTopologyProfiles(all);
    }
    bool invokeCommand(const QString& id, const QVariantMap& args = {}) override {
        log << QStringLiteral("cmd:") + id;
        if (id == QLatin1String("workspace.activate")) {
            for (const auto& w : stored)
                if (rws::shell::idString(w.layout.id) == args.value("id").toString() ||
                    (args.contains("slot") && w.layout.directSlot == args.value("slot").toInt()))
                    activeId = rws::shell::idString(w.layout.id);
            setWorkspaces(stored, activeId);
        }
        if (id == QLatin1String("security.shield"))
            setShield(args.value("enabled").toBool());
        return true;
    }
    void sendKey(const rws::SessionId& s, const rws::input::KeyEvent& ev, quint64 windowId) override {
        const rws::input::KeyInfo* k = rws::input::keyInfo(ev.usage);
        log << QStringLiteral("key:%1:%2:%3%4%5")
                   .arg(aliasOfSession(s), ev.pressed ? "down" : "up",
                        k ? QString::fromLatin1(k->name) : QStringLiteral("text"))
                   .arg(ev.pressed && ev.modifiers ? QStringLiteral(":mods=%1").arg(ev.modifiers) : QString(),
                        windowId ? QStringLiteral(":win=%1").arg(windowId) : QString());
    }
    void sendPointer(const rws::SessionId& s, const rws::input::PointerEvent& ev, quint32 buttons, quint64 windowId,
                     const QString& surfaceId) override {
        using K = rws::input::PointerEvent::Kind;
        log << QStringLiteral("ptr:%1:%2:%3,%4:buttons=%5%6%7")
                   .arg(aliasOfSession(s), ev.kind == K::Move    ? "move"
                                           : ev.kind == K::Wheel ? "wheel"
                                           : ev.pressed          ? "press"
                                                                 : "release")
                   .arg(ev.x)
                   .arg(ev.y)
                   .arg(buttons)
                   .arg(windowId ? QStringLiteral(":win=%1").arg(windowId) : QString(),
                        surfaceId.isEmpty() ? QString() : QStringLiteral(":") + surfaceId);
    }
    void releaseAllInput(const rws::SessionId& s) override {
        log << QStringLiteral("release_all:") + aliasOfSession(s);
    }
    void reportFocus(const FocusReport& f) override {
        QString alias = QStringLiteral("none");
        for (const Ep& e : eps)
            if (sessionIdFor(e.alias) == f.sessionId)
                alias = e.alias;
        log << QStringLiteral("focus:%1%2%3%4")
                   .arg(alias, f.windowId ? QStringLiteral(":win=%1").arg(f.windowId) : QString(),
                        f.leaderActive ? ":leader" : "", f.inputCaptured ? ":captured" : "");
        lastFocus = f;
    }
    void reportTileGeometry(const TileReport& t) override { tileReports.push_back(t); }
    void reportTopology(const rws::layout::Topology& t) override {
        log << QStringLiteral("topology:%1 displays").arg(t.displays.size());
    }
    bool requestRemoteResize(const rws::SessionId& s, const QSize& px) override {
        log << QStringLiteral("resize:%1:%2x%3").arg(aliasOfSession(s)).arg(px.width()).arg(px.height());
        return true;
    }
    QString addEndpoint(const QVariantMap&) override { return {}; }
    void submitSecret(const QString&, const QString&) override {}
    void windowCommand(const QString& windowId, const QString& action, const QRect&) override {
        log << QStringLiteral("window:%1:%2").arg(windowId, action);
    }

    // Entries with the given prefix, in order.
    QStringList only(const QString& prefix) const {
        QStringList out;
        for (const QString& l : log)
            if (l.startsWith(prefix))
                out << l;
        return out;
    }

    std::vector<Ep> eps;
    std::vector<WorkspaceInfo> stored;
    std::vector<rws::layout::WorkspaceLayout> saved;
    std::vector<TileReport> tileReports;
    QVariantList windows;
    QString activeId;
    QStringList log;
    FocusReport lastFocus;
};

// Readable gtest output for Qt strings.
inline void PrintTo(const QString& s, std::ostream* os) {
    *os << '"' << s.toStdString() << '"';
}

// Minimal signal recorder (QtTest is not part of the toolchain image).
class Spy : public QObject {
public:
    template <typename O, typename... A>
    Spy(O* object, void (O::*signal)(A...)) {
        connect(object, signal, this, [this](A... a) {
            ++m_count;
            m_last = QVariantList{QVariant::fromValue(std::decay_t<A>(a))...};
        });
    }
    int count() const { return m_count; }
    bool isEmpty() const { return m_count == 0; }
    const QVariantList& last() const { return m_last; }

private:
    int m_count = 0;
    QVariantList m_last;
};

inline void spin(int ms) {
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
}
