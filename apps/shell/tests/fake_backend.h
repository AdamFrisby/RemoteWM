// Backend double for controller tests: records every effect the shell asks for, in order.
#pragma once
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QStringList>
#include <functional>
#include <ostream>

#include "remotewm/input/keymap.h"
#include "remotewm/layout/topology.h"
#include "shell_backend.h"

class FakeBackend : public ShellBackend {
public:
    struct Ep {
        QString alias, os = QStringLiteral("linux"), protocol = QStringLiteral("VNC");
        int slot = 0;
        bool live = true, hasSession = true, dynamicResolution = true, relativePointer = false;
        QSize remote{1920, 1080};
        // ADR 0011: "agent" | "rail" | "" (agentless: shown as its own remote desktop in desktop mode)
        QString seamlessSource = QStringLiteral("agent");
        QString tier;  // EndpointStatus.tier (ADR 0011): "" unknown | remotewm_host | agentless_rdp[_remoteapp] |
                       // agentless_vnc
        QString displayTransport;  // ADR 0013: remotewm_stream | rdp | vnc | agent_only | ""
        bool hostClipboardReady = false, reconnecting = false, webLinksReady = false;
        QString consoleState;  // ADR 0014: user | locked | logon | secure_desktop | withheld | ""
    };
    FakeBackend() { setCoreState(QStringLiteral("connected")); }

    static QString endpointId(const QString& alias) {
        return remotewm::shell::idString(remotewm::layout::deterministicUuid("fake-endpoint:" + alias.toStdString()));
    }
    static QString sessionIdFor(const QString& alias) {
        return remotewm::shell::idString(remotewm::layout::deterministicUuid("fake-session:" + alias.toStdString()));
    }
    QString aliasOfSession(const remotewm::SessionId& s) const {
        for (const Ep& e : eps)
            if (sessionIdFor(e.alias) == remotewm::shell::idString(s))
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
            rows.push_back(QVariantMap{
                {"id", endpointId(e.alias)},
                {"name", e.alias},
                {"alias", e.alias},
                {"os", e.os},
                {"protocol", e.protocol},
                {"state", e.reconnecting ? "Reconnecting"
                          : e.live       ? "Live"
                                         : "Offline"},
                {"freshness", e.live ? "live" : "cached"},
                {"inputEnabled", e.live && e.hasSession && !shielded()},
                {"canDragOut", e.seamlessSource == "agent"},
                {"remoteLocked", !e.consoleState.isEmpty() && e.consoleState != "user"},
                {"windowInput", e.seamlessSource == "agent"},
                {"acceptsInput", e.live && e.hasSession && !shielded()},
                {"slot", e.slot},
                {"colour", "#4FC3F7"},
                {"sessionId", e.hasSession ? sessionIdFor(e.alias) : QString()},
                {"surfaceId",
                 e.hasSession && e.seamlessSource.isEmpty() ? QStringLiteral("surface:") + e.alias : QString()},
                {"identityState", QString()},
                {"remoteWidth", e.remote.width()},
                {"remoteHeight", e.remote.height()},
                {"dynamicResolution", e.dynamicResolution},
                {"relativePointer", e.relativePointer},
                {"seamlessSource", e.seamlessSource},
                {"tier", e.tier},
                {"hostClipboardReady", e.hostClipboardReady},
                {"webLinksReady", e.webLinksReady},
                {"displayTransport", e.displayTransport},
                {"consoleState", e.consoleState}});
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
        syncRemoteWindows(windows);
    }

    // ---- desktop mode (ADR 0010) ----
    // A window with its own surface and the v3 metadata. `extra` overrides / adds row fields (wmClass,
    // desktopFile, parentId, popup, modal, minW, incW, maximised, …).
    void addDesktopWindow(const QString& id, const QString& alias, quint64 number, QSize size,
                          const QVariantMap& extra = {}) {
        QVariantMap row{{"id", id},
                        {"endpointId", endpointId(alias)},
                        {"endpointName", alias},
                        {"hostColor", alias == QLatin1String("mac") ? "#FFB74D" : "#4FC3F7"},
                        {"sessionId", sessionIdFor(alias)},
                        {"windowId", number},
                        {"title", id},
                        {"app", "App"},
                        {"wmClass", "app"},
                        {"state", "normal"},
                        {"pixelSource", "surface"},
                        {"surfaceId", QStringLiteral("surface:own-") + id},
                        {"sx", 0},
                        {"sy", 0},
                        {"sw", size.width()},
                        {"sh", size.height()},
                        {"rx", 0},
                        {"ry", 0},
                        {"rw", size.width()},
                        {"rh", size.height()},
                        {"popup", false},
                        {"parentId", QString()},
                        {"maximised", false},
                        {"focusedByOther", false}};
        for (auto it = extra.constBegin(); it != extra.constEnd(); ++it)
            row.insert(it.key(), it.value());
        windows.push_back(row);
        syncRemoteWindows(windows);
    }
    QVariantMap windowRow(const QString& id) const {
        for (const QVariant& v : windows)
            if (v.toMap().value("id").toString() == id)
                return v.toMap();
        return {};
    }
    void updateWindow(const QString& id, const QVariantMap& fields) {
        for (QVariant& v : windows) {
            QVariantMap row = v.toMap();
            if (row.value("id").toString() != id)
                continue;
            for (auto it = fields.constBegin(); it != fields.constEnd(); ++it)
                row.insert(it.key(), it.value());
            v = row;
        }
        syncRemoteWindows(windows);
    }
    void removeWindow(const QString& id) {
        windows.removeIf([&](const QVariant& v) { return v.toMap().value("id").toString() == id; });
        syncRemoteWindows(windows);
    }
    // Another client attaches to / leaves an endpoint, and takes the remote focus of a window.
    void setOtherClient(const QString& alias, bool attached) {
        QVariantList list{
            QVariantMap{{"id", "me"}, {"name", "laptop"}, {"color", "#F5B83D"}, {"input", true}, {"self", true}}};
        if (attached)
            list.push_back(QVariantMap{
                {"id", "other"}, {"name", "home-desktop"}, {"color", "#FF7AC6"}, {"input", true}, {"self", false}});
        presenceByEndpoint.insert(endpointId(alias), list);
        emit presenceChanged(endpointId(alias));
    }
    void otherClientFocus(const QString& id, bool focused = true) {
        updateWindow(id, {{"focusedByOther", focused},
                          {"focusClientId", focused ? "other" : ""},
                          {"focusClientName", focused ? "home-desktop" : ""},
                          {"focusClientColor", focused ? "#FF7AC6" : ""}});
    }
    QVariantMap clientIdentity() const override { return {{"id", "me"}, {"name", "laptop"}, {"color", "#F5B83D"}}; }
    QVariantList hostStats() const override { return stats; }
    QVariantList presence(const QString& endpoint) const override { return presenceByEndpoint.value(endpoint); }
    QVariantList apps(const QString& endpoint) const override { return catalogue.value(endpoint); }
    void requestApps(const QString& endpoint) override { log << QStringLiteral("request_apps:") + endpoint; }
    void launchApp(const QString& endpoint, const QString& appId) override {
        QString alias = QStringLiteral("?");
        for (const Ep& e : eps)
            if (endpointId(e.alias) == endpoint)
                alias = e.alias;
        log << QStringLiteral("launch:%1:%2").arg(alias, appId);
    }
    QVariantList windowPlacements(const QString& topology) const override {
        QVariantList out;
        for (const QVariant& v : placements)
            if (topology.isEmpty() || v.toMap().value("topology").toString() == topology)
                out.push_back(v);
        return out;
    }
    void saveWindowPlacement(const QVariantMap& p) override {
        log << QStringLiteral("placement:%1#%2:%3,%4 %5x%6:d%7%8%9")
                   .arg(p.value("appKey").toString())
                   .arg(p.value("ordinal").toInt())
                   .arg(p.value("x").toInt())
                   .arg(p.value("y").toInt())
                   .arg(p.value("w").toInt())
                   .arg(p.value("h").toInt())
                   .arg(p.value("desktop").toInt())
                   .arg(p.value("minimised").toBool() ? ":min" : "",
                        p.value("snap").toString().isEmpty() ? QString()
                                                             : QStringLiteral(":") + p.value("snap").toString());
        placements.removeIf([&](const QVariant& v) { return v.toMap().value("id") == p.value("id"); });
        placements.push_back(p);
    }
    void deleteWindowPlacement(const QString& id) override {
        placements.removeIf([&](const QVariant& v) { return v.toMap().value("id").toString() == id; });
    }
    QVariantMap desktopState(const QString& topology) const override { return desktopStates.value(topology); }
    void saveDesktopState(const QString& topology, const QVariantMap& state) override {
        log << QStringLiteral("desktop_state");
        desktopStates.insert(topology, state);
    }
    void reportWindowVisibility(const QString& windowId, const QString& tier) override {
        log << QStringLiteral("tier:%1:%2").arg(windowId, tier);
        tiers.insert(windowId, tier);
    }
    // Shared-size commands are recorded; with applySizeCommands the "endpoint" carries them out at once.
    void windowSizeCommand(const QString& windowId, const QString& action, const QSize& size) override {
        log << QStringLiteral("size:%1:%2:%3x%4").arg(windowId, action).arg(size.width()).arg(size.height());
        if (!applySizeCommands)
            return;
        const QVariantMap row = windowRow(windowId);
        if (action == QLatin1String("resize"))
            updateWindow(windowId,
                         {{"rw", size.width()}, {"rh", size.height()}, {"sw", size.width()}, {"sh", size.height()}});
        else if (action == QLatin1String("maximise"))
            updateWindow(windowId,
                         {{"maximised", true},
                          {"restoreW", row.value("maximised").toBool() ? row.value("restoreW") : row.value("rw")},
                          {"restoreH", row.value("maximised").toBool() ? row.value("restoreH") : row.value("rh")},
                          {"rw", size.width()},
                          {"rh", size.height()}});
        else if (action == QLatin1String("restore"))
            updateWindow(windowId, {{"maximised", false},
                                    {"rw", row.contains("restoreW") ? row.value("restoreW") : row.value("rw")},
                                    {"rh", row.contains("restoreH") ? row.value("restoreH") : row.value("rh")}});
    }

    QString persistenceLabel() const override { return QStringLiteral("fake"); }
    void saveWorkspace(const remotewm::layout::WorkspaceLayout& layout, bool activate) override {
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
            activeId = remotewm::shell::idString(layout.id);
        setWorkspaces(stored, activeId);
    }
    void saveTopologyProfile(const remotewm::layout::TopologyProfile& p) override {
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
                if (remotewm::shell::idString(w.layout.id) == args.value("id").toString() ||
                    (args.contains("slot") && w.layout.directSlot == args.value("slot").toInt()))
                    activeId = remotewm::shell::idString(w.layout.id);
            setWorkspaces(stored, activeId);
        }
        if (id == QLatin1String("security.shield"))
            setShield(args.value("enabled").toBool());
        return true;
    }
    void sendKey(const remotewm::SessionId& s, const remotewm::input::KeyEvent& ev, quint64 windowId) override {
        const remotewm::input::KeyInfo* k = remotewm::input::keyInfo(ev.usage);
        log << QStringLiteral("key:%1:%2:%3%4%5")
                   .arg(aliasOfSession(s), ev.pressed ? "down" : "up",
                        k ? QString::fromLatin1(k->name) : QStringLiteral("text"))
                   .arg(ev.pressed && ev.modifiers ? QStringLiteral(":mods=%1").arg(ev.modifiers) : QString(),
                        windowId ? QStringLiteral(":win=%1").arg(windowId) : QString());
    }
    void sendPointer(const remotewm::SessionId& s, const remotewm::input::PointerEvent& ev, quint32 buttons,
                     quint64 windowId, const QString& surfaceId) override {
        using K = remotewm::input::PointerEvent::Kind;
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
    void releaseAllInput(const remotewm::SessionId& s) override {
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
    void reportTopology(const remotewm::layout::Topology& t) override {
        log << QStringLiteral("topology:%1 displays").arg(t.displays.size());
    }
    bool requestRemoteResize(const remotewm::SessionId& s, const QSize& px) override {
        log << QStringLiteral("resize:%1:%2x%3").arg(aliasOfSession(s)).arg(px.width()).arg(px.height());
        return true;
    }
    // ---- file drag and drop (ADR 0012): requests are logged; answers come from `transferResponder` (default: a
    // row named after the request) or are held back when `holdTransferAnswers` (answer with answerTransfer()).
    bool transfersSupported() const override { return transfersOn; }
    QVariantList transferRows() const override { return transferList; }
    void startTransfer(const QVariantMap& req, const QString& tag) override {
        transferRequests.push_back(req);
        log << QStringLiteral("transfer:%1").arg(tag);
        if (holdTransferAnswers) {
            heldTags.push_back(tag);
            return;
        }
        answerTransfer(
            tag, transferResponder
                     ? transferResponder(req)
                     : QVariantMap{{"id", nextTransferId()},
                                   {"state", req.value("speculative").toBool() ? "speculative" : "transferring"}});
    }
    void answerTransfer(const QString& tag, const QVariantMap& row, const QString& error = {}) {
        emit transferAnswer(tag, row, error);
    }
    void cancelTransfer(const QString& id) override { log << QStringLiteral("transfer_cancel:") + id; }
    void confirmTransfer(const QString& id, bool allow) override {
        log << QStringLiteral("transfer_confirm:%1:%2").arg(id).arg(allow);
    }
    void dragOut(const QString& sessionId, quint64 windowId, int x, int y, int buttons, const QString& tag) override {
        log << QStringLiteral("drag_out:%1:%2:%3,%4:%5").arg(sessionId).arg(windowId).arg(x).arg(y).arg(buttons);
        heldTags.push_back(tag);
    }
    void endDragOut(const QString& id, bool dropped) override {
        log << QStringLiteral("end_drag_out:%1:%2").arg(id).arg(dropped);
    }
    void setTransfers(const QVariantList& rows) {
        transferList = rows;
        emit transfersChanged();
    }
    void requestConfirmation(const QVariantMap& row) { emit transferConfirmationRequested(row); }
    QString nextTransferId() { return QStringLiteral("%1").arg(++transferSeq, 32, 16, QLatin1Char('0')); }
    bool transfersOn = true, holdTransferAnswers = false;
    std::function<QVariantMap(const QVariantMap&)> transferResponder;
    QVariantList transferRequests, transferList;
    QStringList heldTags;
    int transferSeq = 0;

    QString addEndpoint(const QVariantMap&) override { return {}; }
    void submitSecret(const QString&, const QString&) override {}
    void windowCommand(const QString& windowId, const QString& action, const QRect&) override {
        log << QStringLiteral("window:%1:%2").arg(windowId, action);
        if (!applyWindowCommands)
            return;
        if (action == QLatin1String("close"))
            removeWindow(windowId);
        else if (action == QLatin1String("focus"))  // this client now holds the window's focus on the endpoint
            updateWindow(windowId, {{"focusedByOther", false}, {"focusClientId", "me"}, {"focusClientName", "laptop"}});
    }

    // Entries with the given prefix, in order.
    QStringList only(const QString& prefix) const {
        QStringList out;
        for (const QString& l : log)
            if (l.startsWith(prefix))
                out << l;
        return out;
    }

    QVariantList placements, stats;
    QHash<QString, QVariantList> presenceByEndpoint, catalogue;
    QHash<QString, QVariantMap> desktopStates;
    QHash<QString, QString> tiers;
    bool applySizeCommands = false, applyWindowCommands = false;
    std::vector<Ep> eps;
    std::vector<WorkspaceInfo> stored;
    std::vector<remotewm::layout::WorkspaceLayout> saved;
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
