#include "shell_controller.h"

#include <QGuiApplication>
#include <QKeyEvent>
#include <QQuickWindow>
#include <algorithm>

#include "fuzzy.h"

using rws::shell::LeaderMachine;
using rws::shell::LeaderResult;

namespace {
QString S(const char* s) { return QString::fromUtf8(s); }
}

ShellController::ShellController(ShellBackend* backend, QObject* parent) : QObject(parent), m_backend(backend) {
    m_clock.start();
    m_hudTimer.setSingleShot(true);
    connect(&m_hudTimer, &QTimer::timeout, this, [this] {
        if (m_leader.pending() && !m_hud) { m_hud = true; emit leaderChanged(); }
    });
    m_timeoutTimer.setInterval(100);
    connect(&m_timeoutTimer, &QTimer::timeout, this, [this] {
        if (m_leader.tick(m_clock.elapsed())) { emit leaderCancelled(S("timeout")); leaderStateMaybeChanged(); }
    });
    connect(backend, &ShellBackend::focusChanged, this, &ShellController::updateInputOwner);
    connect(backend, &ShellBackend::shieldedChanged, this, [this] {
        if (m_backend->shielded()) { m_leader.cancel(); closeAllExcept(nullptr); leaderStateMaybeChanged(); }
        updateInputOwner();
    });
    connect(backend, &ShellBackend::endpointsChanged, this, &ShellController::updateInputOwner);
    connect(this, &ShellController::uiChanged, this, &ShellController::updateInputOwner);
    connect(backend, &ShellBackend::uiCommandRequested, this, [this](const QString& id, const QVariantMap& args) {
        static const QHash<QString, QString> alias{{QStringLiteral("workspace.overview"), QStringLiteral("view.overview.toggle")}, {QStringLiteral("palette.show"), QStringLiteral("view.palette.open")}, {QStringLiteral("session.inspect"), QStringLiteral("view.inspector.toggle")}};
        const QString local = alias.value(id, id);
        if (local.startsWith(QStringLiteral("view."))) invoke(local, args);  // only UI commands; never loops back to core
    });
    connect(backend, &ShellBackend::identityPromptChanged, this, [this] {
        const QVariantMap p = m_backend->identityPrompt();
        // Trust-on-first-use asks immediately; a CHANGED identity stays blocked until the user asks to review it.
        // The backend only raises the prompt after an explicit review request.
        if (!p.value(S("active")).toBool()) setFlag(m_identity, false);
        else if (!m_backend->shielded()) { closeAllExcept(&m_identity); setFlag(m_identity, true); }
    });
    updateInputOwner();
}

QVariantList ShellController::leaderHints() const {
    QVariantList out;
    for (const auto& b : m_leader.bindings())
        if (b.showInHud && !b.keyLabel.isEmpty() && !b.title.isEmpty()) {
            const QVariantMap cmd = m_backend->commands()->byId(b.command);
            out.push_back(QVariantMap{{S("keys"), b.keyLabel}, {S("title"), b.title}, {S("group"), b.group}, {S("command"), b.command},
                                      {S("enabled"), cmd.isEmpty() ? true : cmd.value(S("enabled")).toBool()}});
        }
    return out;
}

void ShellController::setLeaderChord(int key, int mods) {
    m_leader.setLeader(key, mods);
    emit leaderConfigChanged();
}

void ShellController::setTextEntryActive(bool a) {
    if (a == m_textEntry) return;
    m_textEntry = a;
    emit uiChanged();
}

void ShellController::setFlag(bool& flag, bool value) {
    if (flag == value) return;
    flag = value;
    emit uiChanged();
}

void ShellController::closeAllExcept(bool* keep) {
    bool changed = false;
    for (bool* f : {&m_palette, &m_inspector, &m_zoneEdit, &m_workspaces, &m_addEndpoint, &m_identity})
        if (f != keep && *f) { *f = false; changed = true; }
    if (!m_addEndpoint && m_textEntry) { m_textEntry = false; changed = true; }
    if (changed) emit uiChanged();
}

void ShellController::closeTransient() {
    const bool any = m_palette || m_inspector || m_zoneEdit || m_workspaces || m_addEndpoint || m_identity;
    closeAllExcept(nullptr);
    if (!any && m_view != S("workspace")) { m_view = S("workspace"); emit uiChanged(); }
}

void ShellController::openInspector(const QString& endpointId) {
    closeAllExcept(&m_inspector);
    m_inspectorEndpoint = endpointId;
    m_inspector = true;
    emit uiChanged();
}

bool ShellController::invoke(const QString& id, const QVariantMap& args) {
    if (m_backend->shielded() && id.startsWith(S("view."))) return false;
    if (id == S("view.overview.toggle")) {
        closeAllExcept(nullptr);
        m_view = m_view == S("overview") ? S("workspace") : S("overview");
        emit uiChanged();
        return true;
    }
    if (id == S("view.palette.open")) { closeAllExcept(&m_palette); setFlag(m_palette, true); return true; }
    if (id == S("view.workspaces.toggle")) { closeAllExcept(&m_workspaces); setFlag(m_workspaces, !m_workspaces); return true; }
    if (id == S("view.zoneEdit.toggle")) {
        closeAllExcept(&m_zoneEdit);
        if (m_view != S("workspace")) { m_view = S("workspace"); emit uiChanged(); }
        setFlag(m_zoneEdit, !m_zoneEdit);
        return true;
    }
    if (id == S("view.addEndpoint.open")) { closeAllExcept(&m_addEndpoint); m_textEntry = true; m_addEndpoint = true; emit uiChanged(); return true; }
    if (id == S("view.inspector.toggle")) {
        if (m_inspector && !args.contains(S("endpointId"))) { setFlag(m_inspector, false); return true; }
        // <Leader> E on an identity-blocked endpoint goes straight to the review (the only useful action there).
        if (!args.contains(S("endpointId")) && !m_backend->focusedEndpoint().value(S("identityState")).toString().isEmpty())
            return invoke(S("view.identity.review"));
        QString epId = args.value(S("endpointId")).toString();
        if (epId.isEmpty()) epId = m_backend->focusedEndpoint().value(S("id")).toString();
        if (epId.isEmpty() && m_backend->endpoints()->count() > 0) epId = m_backend->endpoints()->get(0).value(S("id")).toString();
        if (epId.isEmpty()) return false;
        openInspector(epId);
        return true;
    }
    if (id == S("view.identity.review")) {
        QString ep = args.value(S("endpointId")).toString();
        if (ep.isEmpty()) ep = m_backend->focusedEndpoint().value(S("id")).toString();
        if (ep.isEmpty()) return false;
        m_backend->reviewIdentity(ep);  // the dialog opens when the backend has an identity to show
        return true;
    }
    if (id == S("input.escape")) {
        closeTransient();
        return m_backend->invokeCommand(id, args);
    }
    const bool ok = m_backend->invokeCommand(id, args);
    // Navigation commands issued from overview / palette land the user back in the workspace.
    if (ok && (id.startsWith(S("focus.")) || id == S("workspace.activate")) && id != S("focus.clear")) {
        if (m_view != S("workspace")) { m_view = S("workspace"); emit uiChanged(); }
        if (m_workspaces) setFlag(m_workspaces, false);
    }
    return ok;
}

QVariantList ShellController::paletteSearch(const QString& query, int limit) const {
    struct Hit { int score; int order; QVariantMap row; };
    std::vector<Hit> hits;
    int order = 0;
    auto consider = [&](const QString& haystack, QVariantMap row, int bias) {
        const int s = rws::shell::fuzzyScore(query.trimmed(), haystack);
        if (s < 0) return;
        hits.push_back({s + (query.trimmed().isEmpty() ? 0 : bias), order++, std::move(row)});
    };
    for (const QVariantMap& e : m_backend->endpoints()->rows()) {
        const QString name = e.value(S("name")).toString(), alias = e.value(S("alias")).toString();
        const int slot = e.value(S("slot")).toInt();
        consider(name + QLatin1Char(' ') + alias, {{S("id"), S("focus.endpoint")}, {S("args"), QVariantMap{{S("endpointId"), e.value(S("id"))}}}, {S("title"), S("Focus ") + name},
                 {S("subtitle"), alias + S(" · ") + e.value(S("protocol")).toString() + S(" · ") + e.value(S("state")).toString()},
                 {S("binding"), slot > 0 ? S("<Leader> %1").arg(slot) : QString()}, {S("enabled"), true}, {S("reason"), QString()}, {S("kind"), S("endpoint")}, {S("colour"), e.value(S("colour"))}}, 6);
        consider(S("Inspect ") + name + QLatin1Char(' ') + alias, {{S("id"), S("view.inspector.toggle")}, {S("args"), QVariantMap{{S("endpointId"), e.value(S("id"))}}}, {S("title"), S("Inspect ") + name},
                 {S("subtitle"), S("Endpoint inspector")}, {S("binding"), QString()}, {S("enabled"), true}, {S("reason"), QString()}, {S("kind"), S("endpoint")}, {S("colour"), e.value(S("colour"))}}, -6);
    }
    for (const QVariantMap& w : m_backend->workspaces()->rows())
        consider(S("Workspace ") + w.value(S("name")).toString(), {{S("id"), S("workspace.activate")}, {S("args"), QVariantMap{{S("id"), w.value(S("id"))}}}, {S("title"), S("Workspace: ") + w.value(S("name")).toString()},
                 {S("subtitle"), w.value(S("templateName")).toString()}, {S("binding"), S("<Leader> ⇧ %1").arg(w.value(S("slot")).toInt())}, {S("enabled"), true}, {S("reason"), QString()}, {S("kind"), S("workspace")}}, 4);
    for (const QVariantMap& c : m_backend->commands()->rows())
        consider(c.value(S("title")).toString() + QLatin1Char(' ') + c.value(S("id")).toString(),
                 {{S("id"), c.value(S("id"))}, {S("args"), QVariantMap{}}, {S("title"), c.value(S("title"))}, {S("subtitle"), c.value(S("id"))}, {S("binding"), c.value(S("binding"))},
                  {S("enabled"), c.value(S("enabled"))}, {S("reason"), c.value(S("reason"))}, {S("kind"), S("command")}}, 0);
    std::stable_sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.score != b.score ? a.score > b.score : a.order < b.order; });
    QVariantList out;
    for (const Hit& h : hits) {
        if (out.size() >= limit) break;
        out.push_back(h.row);
    }
    return out;
}

void ShellController::updateInputOwner() {
    QString owner;
    QString tile;
    if (m_backend->shielded()) owner = S("Shielded");
    else if (m_leader.pending() || localUiActive()) owner = S("LocalCommand");
    else if (!m_backend->focusedTileId().isEmpty() && m_backend->focusedEndpoint().value(S("acceptsInput")).toBool()) {
        owner = S("RemoteFocused");
        tile = m_backend->focusedTileId();
    } else owner = S("NoTarget");
    if (owner == m_inputOwner && tile == m_ownerTile) return;
    // Safe focus transition (§12.5): the old target gets key-ups before anything else is routed.
    if (m_inputOwner == S("RemoteFocused") && !m_ownerTile.isEmpty()) m_backend->releaseAllInput(m_ownerTile);
    m_inputOwner = owner;
    m_ownerTile = tile;
    emit inputOwnerChanged();
}

void ShellController::leaderStateMaybeChanged() {
    const bool pending = m_leader.pending();
    if (pending == m_wasPending) return;
    m_wasPending = pending;
    if (pending) {
        m_hudTimer.start(m_hudDelayMs);
        m_timeoutTimer.start();
    } else {
        m_hudTimer.stop();
        m_timeoutTimer.stop();
        m_hud = false;
    }
    emit leaderChanged();
    updateInputOwner();
}

void ShellController::enterLeader() {
    if (m_backend->shielded()) return;
    m_leader.enter(m_clock.elapsed());
    leaderStateMaybeChanged();
}

void ShellController::runLeaderResult(const LeaderResult& r) {
    switch (r.kind) {
        case LeaderResult::Command: leaderStateMaybeChanged(); invoke(r.command, r.args); break;
        case LeaderResult::SendLeaderToRemote: {
            leaderStateMaybeChanged();
            if (m_inputOwner == S("RemoteFocused")) {
                m_backend->sendKey(m_ownerTile, m_leader.leaderKey(), 0, m_leader.leaderMods(), true);
                m_backend->sendKey(m_ownerTile, m_leader.leaderKey(), 0, m_leader.leaderMods(), false);
            }
            break;
        }
        case LeaderResult::Cancelled: emit leaderCancelled(S("unbound")); leaderStateMaybeChanged(); break;
        default: leaderStateMaybeChanged(); break;
    }
}

bool ShellController::handleKey(QKeyEvent* ev, const QString& windowId) {
    const bool pressed = ev->type() == QEvent::KeyPress;
    const int mods = static_cast<int>(ev->modifiers().toInt());
    if (m_backend->shielded()) {  // no Leader, no forwarding; only the curtain sees keys
        if (pressed && !ev->isAutoRepeat()) emit localKey(ev->key(), mods, QString());
        return true;
    }
    const LeaderResult r = m_leader.onKey(ev->key(), mods, pressed, ev->isAutoRepeat(), m_clock.elapsed());
    if (r.kind != LeaderResult::Forward) {
        runLeaderResult(r);
        return true;
    }
    if (m_textEntry && !(pressed && ev->key() == Qt::Key_Escape)) return false;  // native text field handles it
    if (localUiActive()) {
        if (pressed) emit localKey(ev->key(), mods, ev->text());
        return true;
    }
    const QList<uint> ucs = ev->text().toUcs4();
    const quint32 unicode = ucs.size() == 1 ? ucs.first() : 0;
    if (!windowId.isEmpty()) {
        m_backend->sendKey(S("window:") + windowId, ev->key(), ev->nativeScanCode(), mods, pressed, unicode);
        return true;
    }
    if (m_inputOwner == S("RemoteFocused") && !ev->isAutoRepeat())
        m_backend->sendKey(m_ownerTile, ev->key(), ev->nativeScanCode(), mods, pressed, unicode);
    return true;  // NoTarget: keys go nowhere, never to "the tile under the pointer" (§12.4)
}

bool ShellController::eventFilter(QObject* watched, QEvent* event) {
    if (event->type() == QEvent::WindowDeactivate && qobject_cast<QQuickWindow*>(watched)) {
        // Keys released while another application has focus would otherwise stay down on the remote (§12.5).
        if (m_inputOwner == S("RemoteFocused") && !m_ownerTile.isEmpty()) m_backend->releaseAllInput(m_ownerTile);
        if (m_leader.pending()) { m_leader.cancel(); leaderStateMaybeChanged(); }
        return false;
    }
    if (event->type() != QEvent::KeyPress && event->type() != QEvent::KeyRelease) return false;
    auto* window = qobject_cast<QQuickWindow*>(watched);
    if (!window) return false;
    return handleKey(static_cast<QKeyEvent*>(event), window->property("rwsWindowId").toString());
}

void ShellController::tilePointer(const QString& tileId, int kind, double rx, double ry, int buttons, int button, double wheelDx, double wheelDy) {
    if (m_backend->shielded() || m_leader.pending() || localUiActive()) return;
    const QVariantMap tileEp = m_backend->endpoint(m_backend->tiles()->byId(tileId).value(S("endpointId")).toString());
    if (kind == 1 && !tileEp.value(S("identityState")).toString().isEmpty()) {  // clicking the blocking overlay = review
        if (tileId != m_backend->focusedTileId()) m_backend->invokeCommand(S("focus.tile"), {{S("tileId"), tileId}});
        invoke(S("view.identity.review"), {{S("endpointId"), tileEp.value(S("id"))}});
        return;
    }
    if (tileId != m_backend->focusedTileId()) {
        // Click-to-focus; the focusing click itself is not forwarded. Hover never moves keyboard focus (§12.7 default).
        if (kind == 1) m_backend->invokeCommand(S("focus.tile"), {{S("tileId"), tileId}});
        return;
    }
    if (m_inputOwner != S("RemoteFocused") || rx < 0 || ry < 0) return;
    m_backend->sendPointer(tileId, kind, rx, ry, buttons, button, wheelDx, wheelDy);
}

void ShellController::windowPointer(const QString& windowId, int kind, double rx, double ry, int buttons, int button, double wheelDx, double wheelDy) {
    if (m_backend->shielded() || rx < 0 || ry < 0) return;
    m_backend->sendPointer(S("window:") + windowId, kind, rx, ry, buttons, button, wheelDx, wheelDy);
}
