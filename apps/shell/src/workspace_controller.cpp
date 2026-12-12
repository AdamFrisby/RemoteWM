#include "workspace_controller.h"

#include <QDir>
#include <QFile>
#include <QRegularExpression>
#include <QStandardPaths>
#include <algorithm>
#include <cmath>

#include "remotewm/base/log.h"
#include "remotewm/layout/json.h"

namespace L = remotewm::layout;
using remotewm::shell::fitName;
using remotewm::shell::idFrom;
using remotewm::shell::idString;

namespace {
QString S(const char* s) {
    return QString::fromUtf8(s);
}
QString Q(const std::string& s) {
    return QString::fromStdString(s);
}
std::string capitalise(std::string s) {
    if (!s.empty() && s[0] >= 'a' && s[0] <= 'z')
        s[0] = static_cast<char>(s[0] - 'a' + 'A');
    return s;
}
L::Rect toRect(const QRectF& r) {
    return {r.x(), r.y(), r.width(), r.height()};
}
QString errorText(const remotewm::Error& e) {
    return Q(e.message);
}
const L::ZoneEditOptions kEditOptions{};
QString aspectLabel(double a) {
    struct Named {
        double v;
        const char* n;
    };
    static const Named named[] = {{16.0 / 9, "16:9"}, {16.0 / 10, "16:10"}, {4.0 / 3, "4:3"},   {21.0 / 9, "21:9"},
                                  {32.0 / 9, "32:9"}, {1.0, "1:1"},         {9.0 / 16, "9:16"}, {3.0 / 2, "3:2"}};
    for (const Named& n : named)
        if (std::fabs(a - n.v) / n.v < 0.03)
            return S(n.n);
    return a >= 1 ? S("%1:1").arg(a, 0, 'f', 2) : S("1:%1").arg(1 / a, 0, 'f', 2);
}
}  // namespace

WorkspaceController::WorkspaceController(ShellBackend* backend, ShellSettings* settings, QObject* parent)
    : QObject(parent), m_backend(backend), m_settings(settings) {
    m_clock.start();
    m_rebuildTimer.setSingleShot(true);
    m_rebuildTimer.setInterval(0);
    connect(&m_rebuildTimer, &QTimer::timeout, this, &WorkspaceController::rebuild);
    m_topologyTimer.setSingleShot(true);
    connect(&m_topologyTimer, &QTimer::timeout, this, [this] {
        handleTopologyActions(m_debouncer.poll(now()));
        armTopologyTimer();
    });
    m_governorTimer.setSingleShot(true);
    connect(&m_governorTimer, &QTimer::timeout, this, &WorkspaceController::pollGovernors);
    m_animationTimer.setSingleShot(true);
    m_animationTimer.setInterval(260);
    connect(&m_animationTimer, &QTimer::timeout, this, [this] { feedGovernors(false); });
    connect(backend, &ShellBackend::endpointsChanged, this, &WorkspaceController::scheduleRebuild);
    connect(backend, &ShellBackend::workspacesChanged, this, [this] {
        // The backend's answer is the truth from here on. It also arrives unasked: remotewm-core activates the
        // variant for the topology it was just told about (dock / undock), or the base when there is none.
        m_optimistic.clear();
        importLegacyVariants();
        scheduleRebuild();
    });
    connect(backend, &ShellBackend::topologyProfilesChanged, this, [this] {
        if (m_topology.displays.empty())
            return;
        selectProfile();
        publishDisplays();
        importLegacyVariants();
        scheduleRebuild();
    });
    connect(backend, &ShellBackend::coreStateChanged, this, [this] {
        m_reportedTier.clear();
        if (!m_topology.displays.empty())
            m_backend->reportTopology(m_topology);
        scheduleRebuild();
    });
    importLegacyVariants();
}

// ---------------- per-topology variants (DISP-005 / DISP-006) ----------------

remotewm::WorkspaceId WorkspaceController::variantIdFor(const QString& baseId, const QString& profileId) {
    return remotewm::WorkspaceId{
        L::deterministicUuid("variant:" + baseId.toStdString() + ":" + profileId.toStdString())};
}

const WorkspaceInfo* WorkspaceController::variantInfo(const QString& baseId,
                                                      const remotewm::TopologyProfileId& profile) const {
    for (const WorkspaceInfo& w : m_backend->workspaceInfos())
        if (w.variantOf == baseId && w.layout.preferredTopology && *w.layout.preferredTopology == profile)
            return &w;
    return nullptr;
}

QString WorkspaceController::effectiveWorkspaceId() const {
    return m_auto || m_layout.id.isNil() ? m_activeId : idString(m_layout.id);
}

// Variants an older shell kept in shell.json are handed to the backend once and leave the file when it has
// stored them. Entries whose workspace or topology the backend does not know (yet) stay in the file untouched.
void WorkspaceController::importLegacyVariants() {
    if (!m_settings || !m_backend->variantsDurable())
        return;
    for (const QString& key : m_settings->legacyVariantKeys()) {
        if (m_importing.contains(key))
            continue;
        const QString base = key.section(QLatin1Char('|'), 0, 0), pid = key.section(QLatin1Char('|'), 1, 1);
        const auto& infos = m_backend->workspaceInfos();
        const auto& profiles = m_backend->topologyProfiles();
        const auto bit = std::find_if(infos.begin(), infos.end(), [&](const WorkspaceInfo& w) {
            return w.variantOf.isEmpty() && idString(w.layout.id) == base;
        });
        const auto pit = std::find_if(profiles.begin(), profiles.end(),
                                      [&](const L::TopologyProfile& p) { return idString(p.id) == pid; });
        if (bit == infos.end() || pit == profiles.end())
            continue;
        if (variantInfo(base, pit->id)) {  // already in the backend (an earlier import, another controller)
            m_settings->removeLegacyVariant(key);
            continue;
        }
        auto layout = m_settings->legacyVariant(key);
        if (!layout) {
            m_settings->removeLegacyVariant(key);
            continue;
        }
        layout->id = variantIdFor(base, pid);
        layout->name.clear();  // the backend names it "<base> @ <topology>"
        layout->directSlot.reset();
        layout->preferredTopology = pit->id;
        for (auto& t : layout->tiles)
            t.id = {};  // tile and zone ids are primary keys: the variant gets its own
        normaliseIds(*layout);
        m_importing.insert(key);
        remotewm::log::info("shell.layout", "variant_import",
                            {{"workspace", base.toStdString()}, {"topology", pid.toStdString()}});
        m_backend->saveWorkspaceVariant(*layout, base, [this, key](bool ok) {
            m_importing.remove(key);
            if (ok && m_settings)
                m_settings->removeLegacyVariant(key);
        });
    }
}

void WorkspaceController::scheduleRebuild() {
    if (!m_rebuildTimer.isActive())
        m_rebuildTimer.start();
}

// ---------------- topology ----------------

void WorkspaceController::setDebounce(L::DebounceConfig cfg) {
    const L::Topology keep = m_topology;
    m_debouncer = L::TopologyDebouncer(cfg);
    if (!keep.displays.empty())
        m_debouncer.setInitial(keep);
}

std::string WorkspaceController::primaryAlias(const L::TopologyProfile& p) const {
    if (&p == &m_profile || p.id == m_profile.id) {
        const int pi = m_topology.primaryIndex();
        for (const auto& a : m_match.assignment)
            if (a.currentIndex == pi)
                return a.alias;
    }
    for (const auto& d : p.displays)
        if (d.saved.primary)
            return d.alias;
    return p.displays.empty() ? std::string("main") : p.displays.front().alias;
}

void WorkspaceController::selectProfile() {
    if (m_topology.displays.empty())
        return;
    const auto& stored = m_backend->topologyProfiles();
    const L::ProfileSelection sel = L::selectProfile(stored, m_topology);
    if (sel.decision == L::MatchDecision::AutoActivate && sel.profileIndex >= 0) {
        m_profile = stored[static_cast<std::size_t>(sel.profileIndex)];
        m_match = sel.match;
        if (!sel.match.exactFingerprint) {  // §11.4: learn the dock's new identifiers once matched
            L::learnMatch(m_profile, m_topology, m_match);
            if (m_profile.savedFingerprint != stored[static_cast<std::size_t>(sel.profileIndex)].savedFingerprint)
                m_backend->saveTopologyProfile(m_profile);
        }
        return;
    }
    L::TopologyProfile derived =
        L::deriveProfile(m_topology);  // id is derived from the fingerprint: stable across restarts
    const bool known =
        std::any_of(stored.begin(), stored.end(), [&](const L::TopologyProfile& p) { return p.id == derived.id; });
    const bool changed = derived.id != m_profile.id;
    m_profile = std::move(derived);
    m_match = L::matchProfile(m_profile, m_topology);  // also pairs displays that report no EDID identity
    if (!known)
        m_backend->saveTopologyProfile(m_profile);
    if (changed && sel.decision == L::MatchDecision::PromptUser && sel.profileIndex >= 0)
        emit notification(S("info"), S("New display arrangement"),
                          S("It resembles \u201c%1\u201d (%2% match) but not closely enough to reuse it. A new "
                            "topology profile \u201c%3\u201d is used.")
                              .arg(Q(stored[static_cast<std::size_t>(sel.profileIndex)].name))
                              .arg(static_cast<int>(sel.match.confidence * 100))
                              .arg(Q(m_profile.name)));
}

void WorkspaceController::publishDisplays() {
    QVariantList rows;
    for (std::size_t i = 0; i < m_topology.displays.size(); ++i) {
        const auto& d = m_topology.displays[i];
        QString alias;
        for (const auto& a : m_match.assignment)
            if (a.currentIndex == static_cast<int>(i))
                alias = Q(a.alias);
        rows.push_back(QVariantMap{{S("id"), QString::number(i)},
                                   {S("index"), static_cast<int>(i)},
                                   {S("name"), Q(d.name)},
                                   {S("alias"), alias},
                                   {S("x"), d.logical.x},
                                   {S("y"), d.logical.y},
                                   {S("width"), d.logical.w},
                                   {S("height"), d.logical.h},
                                   {S("scale"), d.scale},
                                   {S("primary"), static_cast<int>(i) == m_topology.primaryIndex()},
                                   {S("internal"), d.internal}});
    }
    m_displays.sync(rows);
}

void WorkspaceController::setInitialTopology(const L::Topology& t) {
    m_topology = t;
    m_debouncer.setInitial(t);
    m_stage.clear();
    selectProfile();
    publishDisplays();
    m_backend->reportTopology(m_topology);
    emit topologyApplied();
    rebuild();
    emit topologyChanged();
}

void WorkspaceController::onDisplayChange(const L::Topology& t) {
    if (m_topology.displays.empty()) {
        setInitialTopology(t);
        return;
    }
    handleTopologyActions(m_debouncer.onDisplayChange(now(), t));
    armTopologyTimer();
}

void WorkspaceController::armTopologyTimer() {
    if (const auto deadline = m_debouncer.nextDeadline()) {
        const auto wait = *deadline - now();
        m_topologyTimer.start(static_cast<int>(std::max<std::int64_t>(0, wait.count())) + 1);
    } else {
        m_topologyTimer.stop();
    }
}

void WorkspaceController::handleTopologyActions(const std::vector<L::TopologyAction>& actions) {
    for (const L::TopologyAction a : actions) {
        switch (a) {
            case L::TopologyAction::FreezeRemoteResize:
                m_resizeFrozen = true;
                for (auto& [id, g] : m_governors)
                    g.gov.freeze();
                emit topologyChanged();
                break;
            case L::TopologyAction::SnapshotEphemeral:
                storeTemp();
                break;
            case L::TopologyAction::TopologyStable: {
                const QString focusBefore = m_focused;
                m_topology = m_debouncer.pending();
                m_stage.clear();
                selectProfile();
                publishDisplays();
                m_backend->reportTopology(m_topology);
                emit topologyApplied();  // windows are reconciled synchronously and report their stages
                rebuild();
                const bool valid = focusBefore.isEmpty() || m_focused == focusBefore;
                remotewm::log::info("shell.layout", "topology_applied",
                                    {{"displays", std::to_string(m_topology.displays.size())},
                                     {"profile", m_profile.name},
                                     {"remapped", m_remapped ? "true" : "false"},
                                     {"focus_kept", valid ? "true" : "false"},
                                     {"transients", std::to_string(m_debouncer.transientCount())}});
                handleTopologyActions(m_debouncer.onLayoutApplied(valid));
                break;
            }
            case L::TopologyAction::TopologyUnchanged:
            case L::TopologyAction::RestoreInput:
                break;
            case L::TopologyAction::DropInputFocus:
                emit inputFocusDropped();
                emit notification(
                    S("info"), S("Display arrangement changed"),
                    S("The focused tile is no longer visible, so nothing receives input. Pick a target."));
                break;
            case L::TopologyAction::UnfreezeRemoteResize:
                m_resizeFrozen = false;
                for (auto& [id, g] : m_governors)
                    g.gov.unfreeze(now());
                emit topologyChanged();
                break;
        }
    }
}

void WorkspaceController::setStageRect(int displayIndex, qreal x, qreal y, qreal w, qreal h) {
    if (displayIndex < 0 || displayIndex >= static_cast<int>(m_topology.displays.size()))
        return;
    if (!(w >= 64) || !(h >= 64) || !std::isfinite(x) || !std::isfinite(y) || w > 32768 || h > 32768)
        return;
    const QRectF r(x, y, w, h);
    if (m_stage.value(displayIndex) == r)
        return;
    m_stage.insert(displayIndex, r);
    scheduleRebuild();
}

QRectF WorkspaceController::stageRect(int displayIndex) const {
    if (m_stage.contains(displayIndex))
        return m_stage.value(displayIndex);
    if (displayIndex < 0 || displayIndex >= static_cast<int>(m_topology.displays.size()))
        return {};
    const auto& l = m_topology.displays[static_cast<std::size_t>(displayIndex)].logical;
    return QRectF(l.x, l.y, l.w, l.h);
}

L::Topology WorkspaceController::stageTopology() const {
    L::Topology t = m_topology;
    for (std::size_t i = 0; i < t.displays.size(); ++i) {
        const auto it = m_stage.find(static_cast<int>(i));
        if (it == m_stage.end())
            continue;
        t.displays[i].logical = toRect(*it);
        t.displays[i].pixels = {static_cast<std::int32_t>(std::lround(it->width() * t.displays[i].scale)),
                                static_cast<std::int32_t>(std::lround(it->height() * t.displays[i].scale))};
    }
    return t;
}

// ---------------- effective layout ----------------

L::WorkspaceLayout WorkspaceController::automaticLayout(const QString& workspaceId, const QString& name) const {
    L::WorkspaceLayout out;
    out.id = workspaceId.isEmpty() ? remotewm::WorkspaceId{L::deterministicUuid("remotewm-shell:automatic-workspace")}
                                   : idFrom<remotewm::WorkspaceId>(workspaceId);
    out.name = name.isEmpty() ? std::string("Workspace 1") : name.toStdString();
    out.directSlot = 1;
    out.policy.layoutLocked = false;
    // Endpoints that have a session and published projections (else every endpoint), in slot order. A projection
    // is an ordinary tile (§11.10); one that is merely defined or was stopped gets none until it is published.
    std::vector<QVariantMap> shown;
    for (const QVariantMap& e : m_backend->endpoints()->rows())
        if (e.contains(S("autoTile")) ? e.value(S("autoTile")).toBool() : !e.value(S("sessionId")).toString().isEmpty())
            shown.push_back(e);
    if (shown.empty())
        for (const QVariantMap& e : m_backend->endpoints()->rows())
            if (e.value(S("kind")).toString() != S("projection"))
                shown.push_back(e);
    if (shown.size() > 12)
        shown.resize(12);
    if (shown.empty() || m_topology.displays.empty())
        return out;

    // Displays in profile order, primary first.
    std::vector<std::pair<std::string, int>> displays;  // alias, current index
    for (const auto& a : m_match.assignment)
        if (a.currentIndex >= 0)
            displays.emplace_back(a.alias, a.currentIndex);
    if (displays.empty())
        return out;
    const int primary = m_topology.primaryIndex();
    std::stable_partition(displays.begin(), displays.end(), [&](const auto& d) { return d.second == primary; });
    const std::size_t n = shown.size(), d = std::min(displays.size(), n);
    const std::size_t per = (n + d - 1) / d;
    std::size_t next = 0;
    for (std::size_t di = 0; di < d && next < n; ++di) {
        const std::size_t k = std::min(per, n - next);
        const auto& disp = m_topology.displays[static_cast<std::size_t>(displays[di].second)];
        const double aspect = disp.logical.h > 0 ? disp.logical.w / disp.logical.h : 16.0 / 9.0;
        const bool ultrawide = aspect >= 2.3;
        const std::string tpl = k == 1                  ? "full"
                                : k == 2                ? (ultrawide ? "66/34" : "50/50")
                                : k == 3                ? (ultrawide ? "33/34/33" : "main+two-stacked-right")
                                : (k == 4 && ultrawide) ? "grid-4x1"
                                                        : "grid-" + std::to_string(k);
        auto zones = L::makeTemplate(tpl, displays[di].first, aspect, capitalise(displays[di].first) + "/");
        if (!zones || zones->size() < k)
            zones = L::makeTemplate("grid-" + std::to_string(k), displays[di].first, aspect,
                                    capitalise(displays[di].first) + "/");
        if (!zones)
            continue;
        for (std::size_t i = 0; i < k; ++i, ++next) {
            const L::Zone& z = (*zones)[std::min(i, zones->size() - 1)];
            L::TilePlacement t;
            const QString ep = shown[next].value(S("id")).toString();
            t.id = remotewm::TileId{L::deterministicUuid("tile:" + out.id.toString() + ":" + ep.toStdString())};
            t.endpoint = idFrom<remotewm::EndpointId>(ep);  // the row key: for a projection, the projection id
            if (shown[next].value(S("kind")).toString() == S("projection")) {
                t.projection = idFrom<remotewm::ProjectionId>(ep);
                t.sourceLabel = shown[next].value(S("sourceName")).toString().toStdString();
            }
            t.endpointAlias = shown[next].value(S("alias")).toString().toStdString();
            t.zone = z.name;
            t.zoneId = z.id;
            if (const int slot = shown[next].value(S("slot")).toInt(); slot > 0)
                t.slot = slot;
            if (m_autoFit.contains(ep))
                t.fit = m_autoFit.value(ep);
            out.tiles.push_back(std::move(t));
        }
        out.zones.insert(out.zones.end(), zones->begin(), zones->end());
    }
    normaliseIds(out);
    return out;
}

L::WorkspaceLayout WorkspaceController::effectiveFor(const WorkspaceInfo& info, L::TopologyProfile* solveProfile,
                                                     L::MatchResult* match, bool* variant) const {
    const QString ws = idString(info.layout.id), pid = idString(m_profile.id);
    L::WorkspaceLayout base = m_optimistic.contains(ws) ? m_optimistic.value(ws) : info.layout;
    *variant = false;
    *solveProfile = m_profile;
    *match = m_match;
    auto fill = [](L::WorkspaceLayout& l, const std::string& alias) {
        for (auto& z : l.zones)
            if (z.display.empty())
                z.display = alias;
    };
    if (base.preferredTopology && *base.preferredTopology != m_profile.id) {
        // DISP-005: an independent layout for this topology, stored by the backend as a workspace of its own
        // (`variantOf`). Chosen by the topology the shell is on, which is also the rule remotewm-core activates by.
        const WorkspaceInfo* stored = variantInfo(ws, m_profile.id);
        const QString vid = stored ? idString(stored->layout.id) : idString(variantIdFor(ws, pid));
        std::optional<L::WorkspaceLayout> v;
        if (m_optimistic.contains(vid))
            v = m_optimistic.value(vid);
        else if (stored)
            v = stored->layout;
        if (v) {
            *variant = true;
            v->name = base.name;  // shown as its family; the stored name is restored on save
            v->directSlot = base.directSlot;
            fill(*v, primaryAlias(m_profile));
            return *v;
        }
        for (const auto& p : m_backend->topologyProfiles())
            if (p.id == *base.preferredTopology) {  // show the home (desk) layout remapped onto what is connected
                *solveProfile = p;
                *match = L::matchProfile(p, m_topology);
                fill(base, primaryAlias(p));
                return base;
            }
    }
    fill(base, primaryAlias(m_profile));
    return base;
}

void WorkspaceController::resolveActive() {
    m_activeInfo = nullptr;
    const auto& infos = m_backend->workspaceInfos();
    for (const auto& w : infos)
        if (idString(w.layout.id) == m_backend->activeWorkspaceId())
            m_activeInfo = &w;
    if (m_activeInfo && !m_activeInfo->variantOf.isEmpty()) {  // the backend activated a variant: show its family
        const QString base = m_activeInfo->variantOf;
        m_activeInfo = nullptr;
        for (const auto& w : infos)
            if (w.variantOf.isEmpty() && idString(w.layout.id) == base)
                m_activeInfo = &w;
    }
    for (auto it = infos.begin(); !m_activeInfo && it != infos.end(); ++it)
        if (it->variantOf.isEmpty())
            m_activeInfo = &*it;
    m_activeId = m_activeInfo ? idString(m_activeInfo->layout.id) : QString();
}

QString WorkspaceController::tempKey() const {
    return m_activeId + QLatin1Char('|') + idString(m_profile.id);
}

void WorkspaceController::storeTemp() {
    if (m_tempLoadedKey.isEmpty())
        return;
    m_tempByKey.insert(m_tempLoadedKey, Temp{m_focused, m_previous, m_maximised, m_peek, m_pip, m_swap});
}

void WorkspaceController::applyTemp(L::TemporaryState& t) const {
    if (!m_focused.isEmpty())
        t.focused = idFrom<remotewm::TileId>(m_focused);
    if (!m_maximised.isEmpty())
        t.maximised = idFrom<remotewm::TileId>(m_maximised);
    if (!m_peek.isEmpty())
        t.peek = idFrom<remotewm::TileId>(m_peek);
    for (const QString& p : m_pip)
        t.pip.push_back(idFrom<remotewm::TileId>(p));
    if (m_swap)
        t.swap = std::make_pair(idFrom<remotewm::TileId>(m_swap->first), idFrom<remotewm::TileId>(m_swap->second));
    t.overview = m_overview;
}

void WorkspaceController::rebuild() {
    m_rebuildTimer.stop();
    if (m_topology.displays.empty())
        return;
    resolveActive();

    // Ephemeral state is remembered per (workspace, topology): §11.5 step 5.
    const QString key = tempKey();
    const bool keyChanged = key != m_tempLoadedKey;
    const bool workspaceChanged = keyChanged && m_tempLoadedKey.section(QLatin1Char('|'), 0, 0) != m_activeId;
    QStringList focusCandidates{m_focused};
    const QString focusBefore = m_focused, maxBefore = m_maximised, peekBefore = m_peek;
    const QStringList pipBefore = m_pip;
    const bool swapBefore = m_swap.has_value();
    // remotewm-core activates a workspace with the input focus at none (§11.1) and never moves it on its own: with
    // that backend the shell neither restores a remembered focus nor picks the primary tile.
    const bool autoFocus = m_backend->focusOnActivate();
    if (keyChanged) {
        storeTemp();
        const Temp t = m_tempByKey.value(key);
        m_tempLoadedKey = key;
        m_maximised = t.maximised;
        m_peek = t.peek;
        m_pip = t.pip;
        m_swap = t.swap;
        m_previous = t.previous;
        if (workspaceChanged)
            focusCandidates = autoFocus ? QStringList{t.focused} : QStringList{};
        else if (focusBefore.isEmpty())
            focusCandidates = autoFocus ? QStringList{t.focused} : QStringList{};
    }

    const bool hasSaved = m_activeInfo && (!m_activeInfo->layout.tiles.empty() || m_optimistic.contains(m_activeId));
    if (hasSaved) {
        m_layout = effectiveFor(*m_activeInfo, &m_solveProfile, &m_solveMatch, &m_variant);
        m_auto = false;
        // UC-113 step 6: a published projection appears at once. In a saved workspace that has no tile for it
        // yet it gets a floating tile on the primary display; "Save layout" (or the zone editor) makes it part
        // of the workspace like any other tile. Nothing is written to the saved layout by this.
        int extra = 0;
        for (const QVariantMap& e : m_backend->endpoints()->rows()) {
            if (e.value(S("kind")).toString() != S("projection") || !e.value(S("autoTile")).toBool() || extra >= 4)
                continue;
            const QString pid = e.value(S("id")).toString();
            if (std::any_of(m_layout.tiles.begin(), m_layout.tiles.end(),
                            [&](const L::TilePlacement& t) { return idString(t.endpoint) == pid; }))
                continue;
            L::Zone z;
            z.name = "Projection/" + pid.left(8).toStdString();
            z.id = remotewm::ZoneId{L::deterministicUuid("zone:" + m_layout.id.toString() + "::" + z.name)};
            z.display = primaryAlias(m_solveProfile);
            z.rect = L::NormRect{0.56 - 0.04 * extra, 0.50 - 0.05 * extra, 0.42, 0.46};
            z.floating = true;
            L::TilePlacement t;
            t.id = remotewm::TileId{L::deterministicUuid("tile:" + m_layout.id.toString() + ":" + pid.toStdString())};
            t.endpoint = idFrom<remotewm::EndpointId>(pid);
            t.projection = idFrom<remotewm::ProjectionId>(pid);
            t.sourceLabel = e.value(S("sourceName")).toString().toStdString();
            t.zone = z.name;
            t.zoneId = z.id;
            t.zOrder = 100 + extra;
            if (const int slot = e.value(S("slot")).toInt(); slot > 0)
                t.slot = slot;
            m_layout.zones.push_back(std::move(z));
            m_layout.tiles.push_back(std::move(t));
            ++extra;
        }
    } else {
        m_layout = automaticLayout(m_activeId, m_activeInfo ? Q(m_activeInfo->layout.name) : QString());
        m_solveProfile = m_profile;
        m_solveMatch = m_match;
        m_auto = true;
        m_variant = false;
    }
    auto exists = [&](const QString& id) {
        return !id.isEmpty() && std::any_of(m_layout.tiles.begin(), m_layout.tiles.end(),
                                            [&](const L::TilePlacement& t) { return idString(t.id) == id; });
    };
    if (!exists(m_maximised))
        m_maximised.clear();
    if (!exists(m_peek))
        m_peek.clear();
    m_pip.erase(std::remove_if(m_pip.begin(), m_pip.end(),
                               [&](const QString& p) { return !exists(p) || m_maximised.isEmpty(); }),
                m_pip.end());
    if (m_swap && (!exists(m_swap->first) || !exists(m_swap->second)))
        m_swap.reset();
    if (!exists(m_previous))
        m_previous.clear();

    const L::Topology stage = stageTopology();
    auto runSolve = [&](const QString& focus) -> bool {
        L::SolveInput in;
        in.workspace = &m_layout;
        in.profile = &m_solveProfile;
        in.current = &stage;
        in.match = m_solveMatch;
        const QString keep = m_focused;
        m_focused = focus;
        applyTemp(in.temp);
        m_focused = keep;
        auto r = L::solve(in);
        if (!r) {
            remotewm::log::warn("shell.layout", "solve_failed", {{"reason", r.error().message}});
            m_solved = {};
            return false;
        }
        m_solved = std::move(*r);
        return true;
    };
    auto visible = [&](const QString& id) {
        if (id.isEmpty())
            return false;
        const auto* t = m_solved.find(idFrom<remotewm::TileId>(id));
        return t && t->visible;
    };
    // Focus survives only on a tile that is still drawn (§27.4 step 8). A fresh workspace focuses its primary tile.
    QString focus;
    for (const QString& c : focusCandidates) {
        if (!exists(c))
            continue;
        if (runSolve(c) && visible(c)) {
            focus = c;
            break;
        }
    }
    if (focus.isEmpty()) {
        runSolve({});
        const bool wantHint = (workspaceChanged || m_initialFocusPending) && autoFocus;
        if (!m_pendingFocusEndpoint.isEmpty()) {
            for (const auto& t : m_layout.tiles)
                if (idString(t.endpoint) == m_pendingFocusEndpoint && visible(idString(t.id)))
                    focus = idString(t.id);
            if (!focus.isEmpty() || workspaceChanged)
                m_pendingFocusEndpoint.clear();
        }
        if (focus.isEmpty() && wantHint && m_solved.focusHint)
            focus = idString(*m_solved.focusHint);
        if (!focus.isEmpty())
            runSolve(focus);
    } else {
        m_pendingFocusEndpoint.clear();
    }

    if (std::any_of(m_solved.tiles.begin(), m_solved.tiles.end(), [](const L::SolvedTile& t) { return t.visible; }))
        m_initialFocusPending = false;

    QVariantList rows;
    int strip = 0, overviewOnly = 0;
    for (std::size_t i = 0; i < m_solved.tiles.size() && i < m_layout.tiles.size(); ++i) {
        const L::SolvedTile& s = m_solved.tiles[i];
        const L::TilePlacement& p = m_layout.tiles[i];
        const QString ep = idString(p.endpoint);
        if (s.compact && !s.pip)
            ++strip;
        if (s.overviewOnly)
            ++overviewOnly;
        rows.push_back(
            QVariantMap{{S("id"), idString(s.id)},
                        {S("endpointId"), ep},
                        {S("surfaceId"), m_backend->endpoint(ep).value(S("surfaceId"))},
                        {S("displayIndex"), s.displayIndex},
                        {S("x"), s.displayLocal.x},
                        {S("y"), s.displayLocal.y},
                        {S("w"), s.displayLocal.w},
                        {S("h"), s.displayLocal.h},
                        {S("fitMode"), fitName(s.fit)},
                        {S("visible"), s.visible},
                        {S("z"), s.z},
                        {S("compact"), s.compact},
                        {S("pip"), s.pip},
                        {S("temporary"), s.temporary},
                        {S("overviewOnly"), s.overviewOnly},
                        {S("tabbed"), s.tabbed},
                        {S("zone"), Q(p.zone)},
                        {S("reason"), s.reason == L::RemapReason::None ? QString() : S(L::toString(s.reason))},
                        {S("reasonDetail"), Q(s.reasonDetail)},
                        {S("stability"), S(L::toString(p.stability))}});
    }
    m_tiles.sync(rows);
    m_remapped = m_solved.remapped;
    m_remapSummary =
        !m_remapped ? QString()
                    : S("%1 layout shown on %2: %3 in the strip, %4 in overview only. The saved layout is unchanged.")
                          .arg(Q(m_solveProfile.name), Q(m_profile.name))
                          .arg(strip)
                          .arg(overviewOnly);

    publishWorkspaces();
    if (focus != focusBefore)
        setFocusInternal(focus);
    ++m_tilesRevision;
    emit tilesChanged();
    if (m_maximised != maxBefore || m_peek != peekBefore || m_pip != pipBefore || swapBefore != m_swap.has_value())
        emit temporaryChanged();
    feedGovernors(true);
    m_animationTimer.start();
    reportTiers();
}

void WorkspaceController::publishWorkspaces() {
    QVariantList rows;
    const L::Topology stage = stageTopology();
    const L::Rect bounds = stage.bounds();
    auto minis = [&](const L::WorkspaceLayout& layout, const L::SolvedLayout& solved) {
        QVariantList out;
        for (std::size_t i = 0; i < solved.tiles.size() && i < layout.tiles.size(); ++i) {
            const auto& s = solved.tiles[i];
            if (!s.visible || bounds.empty())
                continue;
            const L::NormRect n = L::normalise(s.logical, bounds);
            out.push_back(QVariantMap{{S("endpointId"), idString(layout.tiles[i].endpoint)},
                                      {S("x"), n.x},
                                      {S("y"), n.y},
                                      {S("w"), n.w},
                                      {S("h"), n.h}});
        }
        return out;
    };
    const QVariantMap before = m_activeRow;
    m_activeRow.clear();
    for (const WorkspaceInfo& info : m_backend->workspaceInfos()) {
        if (!info.variantOf.isEmpty())
            continue;  // a family is one row: its base
        const QString id = idString(info.layout.id);
        const bool active = id == m_activeId;
        QVariantList tiles;
        std::size_t zones = 0;
        bool variant = false;
        if (active) {
            tiles = minis(m_layout, m_solved);
            zones = m_layout.zones.size();
            variant = m_variant;
        } else if (!info.layout.tiles.empty()) {
            L::TopologyProfile p;
            L::MatchResult m;
            const L::WorkspaceLayout eff = effectiveFor(info, &p, &m, &variant);
            L::SolveInput in;
            in.workspace = &eff;
            in.profile = &p;
            in.current = &stage;
            in.match = m;
            if (auto r = L::solve(in))
                tiles = minis(eff, *r);
            zones = eff.zones.size();
        }
        QVariantMap row{
            {S("id"), id},
            {S("name"), Q(info.layout.name).left(64)},
            {S("slot"), info.layout.directSlot.value_or(0)},
            {S("trustZone"), info.trustZone},
            {S("protectedZone"), info.protectedZone},
            {S("bannerText"), info.bannerText},
            {S("active"), active},
            {S("layoutProtected"), info.layoutProtected},
            {S("templateName"),
             (active && m_auto)
                 ? S("automatic layout")
                 : S("%1 zones%2").arg(zones).arg(variant ? S(" · variant for ") + Q(m_profile.name) : QString())},
            {S("tiles"), tiles}};
        if (active)
            m_activeRow = row;
        rows.push_back(row);
    }
    if (rows.isEmpty()) {
        m_activeRow = QVariantMap{{S("id"), QString()},
                                  {S("name"), S("All endpoints")},
                                  {S("slot"), 1},
                                  {S("trustZone"), S("work")},
                                  {S("protectedZone"), false},
                                  {S("bannerText"), QString()},
                                  {S("active"), true},
                                  {S("layoutProtected"), false},
                                  {S("templateName"), S("automatic layout")},
                                  {S("tiles"), minis(m_layout, m_solved)}};
        rows.push_back(m_activeRow);
    }
    m_workspaces.sync(rows);
    if (m_activeRow != before)
        emit activeWorkspaceChanged();
}

// ---------------- focus ----------------

void WorkspaceController::setFocusInternal(const QString& tileId) {
    if (tileId == m_focused)
        return;
    if (!m_focused.isEmpty() && !tileId.isEmpty())
        m_previous = m_focused;
    m_focused = tileId;
    if (!tileId.isEmpty())
        m_history.touch(idFrom<remotewm::TileId>(tileId));
    emit focusChanged();
}

bool WorkspaceController::focusTile(const QString& tileId) {
    if (tileId == m_focused)
        return !tileId.isEmpty();
    const QVariantMap row = m_tiles.byId(tileId);
    if (row.isEmpty())
        return false;
    const bool hadMax = !m_maximised.isEmpty();
    setFocusInternal(tileId);
    if (hadMax && m_maximised != tileId && !m_pip.contains(tileId)) {  // temporary maximise follows the focus
        m_maximised = tileId;
        emit temporaryChanged();
    }
    rebuild();  // tiers, primary and (if maximised) geometry depend on focus
    return m_focused == tileId;
}

bool WorkspaceController::focusEndpoint(const QString& endpointId) {
    for (const auto& t : m_layout.tiles)
        if (idString(t.endpoint) == endpointId)
            return focusTile(idString(t.id));
    for (const WorkspaceInfo& info : m_backend->workspaceInfos()) {  // §12.3: focus it in its home workspace
        if (idString(info.layout.id) == m_activeId)
            continue;
        for (const auto& t : info.layout.tiles)
            if (idString(t.endpoint) == endpointId) {
                m_pendingFocusEndpoint = endpointId;
                return m_backend->invokeCommand(S("workspace.activate"), {{S("id"), idString(info.layout.id)}});
            }
    }
    const QString name = m_backend->endpoint(endpointId).value(S("name")).toString();
    emit notification(S("warn"), S("Not in any workspace"),
                      (name.isEmpty() ? endpointId : name) + S(" is not placed in a workspace yet"));
    return false;
}

bool WorkspaceController::focusSlot(int slot) {
    for (const QVariantMap& e : m_backend->endpoints()->rows())
        if (e.value(S("slot")).toInt() == slot)
            return focusEndpoint(e.value(S("id")).toString());
    emit notification(S("warn"), S("Empty slot"), S("No endpoint is assigned to slot %1").arg(slot));
    return false;
}

std::optional<L::Direction> WorkspaceController::parseDirection(const QString& d) const {
    if (d == S("left"))
        return L::Direction::Left;
    if (d == S("right"))
        return L::Direction::Right;
    if (d == S("up"))
        return L::Direction::Up;
    if (d == S("down"))
        return L::Direction::Down;
    return std::nullopt;
}

namespace {
std::vector<L::FocusCandidate> focusCandidates(const L::SolvedLayout& solved, const L::WorkspaceLayout& layout,
                                               const L::FocusHistory& history) {
    std::vector<L::FocusCandidate> out;
    for (std::size_t i = 0; i < solved.tiles.size() && i < layout.tiles.size(); ++i) {
        const auto& s = solved.tiles[i];
        if (!s.visible)
            continue;
        out.push_back(L::FocusCandidate{s.id, s.logical, history.seq(s.id), layout.tiles[i].slot});
    }
    return out;
}
}  // namespace

QString WorkspaceController::neighbour(const QString& tileId, L::Direction d) const {
    const auto candidates = focusCandidates(m_solved, m_layout, m_history);
    if (const auto hit = L::directionalFocus(candidates, idFrom<remotewm::TileId>(tileId), d))
        return idString(*hit);
    return {};
}

bool WorkspaceController::focusDirection(const QString& direction) {
    const auto d = parseDirection(direction);
    if (!d)
        return false;
    if (m_focused.isEmpty())
        return focusCycle(1);
    const QString next = neighbour(m_focused, *d);
    return !next.isEmpty() && focusTile(next);
}

bool WorkspaceController::focusPrevious() {
    return !m_previous.isEmpty() && focusTile(QString(m_previous));
}

bool WorkspaceController::focusCycle(int step) {
    const auto candidates = focusCandidates(m_solved, m_layout, m_history);
    if (candidates.empty())
        return false;
    if (m_focused.isEmpty()) {
        const auto order = L::slotOrder(candidates);
        return !order.empty() && focusTile(idString(order.front()));
    }
    if (const auto next = L::cycleFocus(candidates, idFrom<remotewm::TileId>(m_focused), step))
        return focusTile(idString(*next));
    return false;
}

void WorkspaceController::clearFocus() {
    if (m_focused.isEmpty() && m_maximised.isEmpty())
        return;
    const bool temp = !m_maximised.isEmpty() || !m_pip.isEmpty();
    m_maximised.clear();
    m_pip.clear();
    setFocusInternal({});
    if (temp)
        emit temporaryChanged();
    rebuild();
}

QVariantMap WorkspaceController::focusedEndpoint() const {
    return m_backend->endpoint(m_tiles.byId(m_focused).value(S("endpointId")).toString());
}

QString WorkspaceController::tileForSession(const QString& sessionId) const {
    if (sessionId.isEmpty())
        return {};
    QString first;
    bool firstVisible = false;
    for (const QVariantMap& t : m_tiles.rows()) {
        if (m_backend->endpoint(t.value(S("endpointId")).toString()).value(S("sessionId")).toString() != sessionId)
            continue;
        const QString id = t.value(S("id")).toString();
        if (id == m_focused)
            return id;  // keep the user's tile when several show the same session
        if (t.value(S("visible")).toBool() && (first.isEmpty() || !firstVisible)) {
            first = id;
            firstVisible = true;
        } else if (first.isEmpty())
            first = id;  // hidden behind a maximised tile: focusing it brings it forward
    }
    return first;
}

QString WorkspaceController::sessionForTile(const QString& tileId) const {
    return m_backend->endpoint(m_tiles.byId(tileId).value(S("endpointId")).toString()).value(S("sessionId")).toString();
}

// ---------------- temporary geometry ----------------

bool WorkspaceController::toggleMaximise() {
    if (!m_maximised.isEmpty()) {
        m_maximised.clear();
        m_pip.clear();
    } else if (!m_focused.isEmpty()) {
        m_maximised = m_focused;
    } else {
        emit notification(S("warn"), S("No target"), S("Focus a tile to maximise it"));
        return false;
    }
    emit temporaryChanged();
    rebuild();
    return true;
}

bool WorkspaceController::togglePeek() {
    if (!m_peek.isEmpty())
        m_peek.clear();
    else if (!m_focused.isEmpty())
        m_peek = m_focused;
    else {
        emit notification(S("warn"), S("No target"), S("Focus a tile to peek at it"));
        return false;
    }
    emit temporaryChanged();
    rebuild();
    return true;
}

bool WorkspaceController::togglePip() {
    if (!m_pip.isEmpty()) {
        m_pip.clear();
    } else {
        if (m_focused.isEmpty()) {
            emit notification(S("warn"), S("No target"), S("Focus a tile first"));
            return false;
        }
        QString other = m_previous;
        if (other.isEmpty() || other == m_focused)
            for (const auto& t : m_layout.tiles)
                if (idString(t.id) != m_focused && other.isEmpty())
                    other = idString(t.id);
        if (other.isEmpty() || other == m_focused) {
            emit notification(S("warn"), S("Picture-in-picture"), S("There is no second tile to show"));
            return false;
        }
        if (m_maximised.isEmpty())
            m_maximised = m_focused;
        m_pip = QStringList{other};
    }
    emit temporaryChanged();
    rebuild();
    return true;
}

bool WorkspaceController::moveTile(const QString& destination) {
    if (destination.isEmpty() || m_focused.isEmpty() || m_focused == destination || m_swap ||
        m_tiles.indexOfId(destination) < 0 || m_tiles.indexOfId(m_focused) < 0)
        return false;
    m_swap = std::make_pair(m_focused, destination);
    emit temporaryChanged();
    rebuild();
    emit notification(S("info"), S("Tile moved"), S("Save layout to keep this position or revert to undo."));
    return true;
}

bool WorkspaceController::swapDirection(const QString& direction) {
    const auto d = parseDirection(direction);
    if (!d || m_focused.isEmpty())
        return false;
    const QString other = neighbour(m_focused, *d);
    if (other.isEmpty())
        return false;
    if (m_swap && ((m_swap->first == m_focused && m_swap->second == other) ||
                   (m_swap->first == other && m_swap->second == m_focused)))
        m_swap.reset();
    else if (m_swap) {
        emit notification(S("warn"), S("Swap"),
                          S("One temporary swap is already active. Save the layout or swap back first."));
        return false;
    } else
        m_swap = std::make_pair(m_focused, other);
    emit temporaryChanged();
    rebuild();
    if (m_swap)
        emit notification(S("info"), S("Tiles swapped"), S("Temporary until you run Save layout"));
    return true;
}

void WorkspaceController::clearTemporary() {
    if (m_maximised.isEmpty() && m_peek.isEmpty() && m_pip.isEmpty() && !m_swap)
        return;
    m_maximised.clear();
    m_peek.clear();
    m_pip.clear();
    m_swap.reset();
    emit temporaryChanged();
    rebuild();
}

void WorkspaceController::setOverview(bool on) {
    if (on == m_overview)
        return;
    m_overview = on;
    rebuild();
}

// ---------------- saved geometry ----------------

void WorkspaceController::normaliseIds(L::WorkspaceLayout& layout) {
    // Zone and tile ids are primary keys in remotewm-core's store, so they must be unique per workspace.
    const std::string ws = layout.id.toString();
    for (auto& z : layout.zones)
        z.id = remotewm::ZoneId{L::deterministicUuid("zone:" + ws + ":" + z.display + ":" + z.name)};
    for (auto& t : layout.tiles) {
        if (t.id.isNil())
            t.id = remotewm::TileId{L::deterministicUuid("tile:" + ws + ":" + t.endpoint.toString() + ":" + t.zone)};
        for (const auto& z : layout.zones)
            if (z.name == t.zone)
                t.zoneId = z.id;
    }
}

const L::Zone* WorkspaceController::zoneOfTile(const L::WorkspaceLayout& l, const L::TilePlacement& t) const {
    for (const auto& z : l.zones)
        if ((!t.zoneId.isNil() && z.id == t.zoneId) || z.name == t.zone)
            return &z;
    for (const auto& z : m_solveProfile.zones)
        if ((!t.zoneId.isNil() && z.id == t.zoneId) || z.name == t.zone)
            return &z;
    return nullptr;
}

void WorkspaceController::materialiseZones(L::WorkspaceLayout& layout) const {
    for (const auto& t : layout.tiles) {
        const bool own =
            std::any_of(layout.zones.begin(), layout.zones.end(), [&](const L::Zone& z) { return z.name == t.zone; });
        if (own)
            continue;
        for (const auto& z : m_solveProfile.zones)
            if (z.name == t.zone)
                layout.zones.push_back(z);
    }
}

bool WorkspaceController::commit(L::WorkspaceLayout layout, const QString& what) {
    if (m_activeInfo && m_activeInfo->layoutProtected) {
        emit notification(S("warn"), what, S("This workspace's layout is protected. Unlock it before editing."));
        return false;
    }
    if (layout.id.isNil() || (m_auto && m_activeId.isEmpty()))
        layout.id = remotewm::WorkspaceId::generate();
    const bool home =
        m_auto || (!m_variant && (!layout.preferredTopology || *layout.preferredTopology == m_profile.id));
    const bool newVariant = !home && !m_variant;
    if (newVariant)  // tile and zone ids are primary keys in the store: a variant never shares the base's
        layout.id = variantIdFor(m_activeId, idString(m_profile.id));
    if (m_auto || newVariant) {
        for (auto& t : layout.tiles)
            t.id = {};
        if (m_focused.isEmpty())
            m_pendingFocusEndpoint.clear();
        else
            m_pendingFocusEndpoint =
                m_tiles.byId(m_focused).value(S("endpointId")).toString();  // tile ids change once saved
    }
    normaliseIds(layout);
    const QString ws = idString(layout.id);
    if (!home) {
        // DISP-006: a layout edited on another topology (laptop) never overwrites the home (desk) layout. It is
        // the family's variant for this topology, stored by the backend beside the base.
        const WorkspaceInfo* stored = variantInfo(m_activeId, m_profile.id);
        layout.name = stored ? stored->layout.name : std::string();  // empty: named "<base> @ <topology>"
        layout.directSlot.reset();
        layout.preferredTopology = m_profile.id;
        m_optimistic.insert(ws, layout);
        m_backend->saveWorkspaceVariant(layout, m_activeId, [this, what](bool ok) {
            if (!ok)
                emit notification(S("error"), what, S("The variant for this display arrangement was not saved."));
        });
        emit notification(S("success"), what,
                          S("Saved to %2 for “%1” only. The home layout is unchanged.")
                              .arg(Q(m_profile.name), m_backend->persistenceLabel()));
    } else {
        layout.preferredTopology = m_profile.id;
        m_optimistic.insert(ws, layout);
        const bool create = m_auto;
        m_backend->saveWorkspace(layout, create);
        emit notification(S("success"), what, S("Saved to %1").arg(m_backend->persistenceLabel()));
    }
    rebuild();
    return true;
}

bool WorkspaceController::cycleFit() {
    static const L::FitMode order[] = {L::FitMode::Contain, L::FitMode::Cover, L::FitMode::OneToOne,
                                       L::FitMode::Stretch};
    L::WorkspaceLayout layout = m_layout;
    for (auto& t : layout.tiles) {
        if (idString(t.id) != m_focused)
            continue;
        std::size_t i = 0;
        while (i < 4 && order[i] != t.fit)
            ++i;
        t.fit = order[(i + 1) % 4];
        const QString label = t.fit == L::FitMode::OneToOne  ? S("1:1 pixels")
                              : t.fit == L::FitMode::Contain ? S("Contain")
                              : t.fit == L::FitMode::Cover   ? S("Cover")
                                                             : S("Stretch");
        if (m_auto) {  // nothing is saved yet: remember the choice for the automatic layout only
            m_autoFit.insert(idString(t.endpoint), t.fit);
            rebuild();
            emit notification(S("info"), S("Fit mode"), label + S(" · run Save layout to keep it"));
            return true;
        }
        return commit(layout, S("Fit mode: ") + label);
    }
    emit notification(S("warn"), S("No target"), S("Focus a tile first"));
    return false;
}

bool WorkspaceController::resizeDirection(const QString& direction) {
    const auto d = parseDirection(direction);
    if (!d || m_focused.isEmpty())
        return false;
    if (m_remapped && !m_variant) {
        emit notification(S("warn"), S("Resize"),
                          S("This layout belongs to another display arrangement. Open the zone editor to make a "
                            "variant for this one."));
        return false;
    }
    L::WorkspaceLayout layout = m_layout;
    materialiseZones(layout);
    const L::TilePlacement* tile = nullptr;
    for (const auto& t : layout.tiles)
        if (idString(t.id) == m_focused)
            tile = &t;
    const L::Zone* zone = tile ? zoneOfTile(layout, *tile) : nullptr;
    if (!zone)
        return false;
    const bool horizontal = *d == L::Direction::Left || *d == L::Direction::Right;
    const double delta = (*d == L::Direction::Left || *d == L::Direction::Up) ? -0.02 : 0.02;
    const L::Edge edge = horizontal ? (zone->rect.right() < 1 - 1e-6 ? L::Edge::Right : L::Edge::Left)
                                    : (zone->rect.bottom() < 1 - 1e-6 ? L::Edge::Bottom : L::Edge::Top);
    std::vector<L::Zone> same, others;
    for (const auto& z : layout.zones)
        (z.display == zone->display ? same : others).push_back(z);
    remotewm::ZoneId id;
    for (const auto& z : same)
        if (z.name == zone->name)
            id = z.id;
    auto moved = L::resizeZoneEdge(same, id, edge, delta, kEditOptions);
    if (!moved) {
        emit notification(S("warn"), S("Resize"), errorText(moved.error()));
        return false;
    }
    layout.zones = others;
    layout.zones.insert(layout.zones.end(), moved->begin(), moved->end());
    return commit(layout, S("Zone resized"));
}

bool WorkspaceController::saveLayout() {
    L::WorkspaceLayout layout = m_layout;
    if (m_swap) {
        L::TilePlacement *a = nullptr, *b = nullptr;
        for (auto& t : layout.tiles) {
            if (idString(t.id) == m_swap->first)
                a = &t;
            if (idString(t.id) == m_swap->second)
                b = &t;
        }
        if (a && b) {
            std::swap(a->zone, b->zone);
            std::swap(a->zoneId, b->zoneId);
            std::swap(a->rectWithinZone, b->rectWithinZone);
        }
        m_swap.reset();
        emit temporaryChanged();
        materialiseZones(layout);
        return commit(layout, S("Layout saved"));
    }
    if (m_auto) {
        if (m_layout.tiles.empty())
            return false;
        return commit(layout, S("Layout saved"));
    }
    emit notification(S("info"), S("Layout"),
                      S("Nothing to save: temporary maximise, peek and picture-in-picture are never stored."));
    return true;
}

bool WorkspaceController::revertLayout() {
    const bool hadVariant = m_variant;
    m_maximised.clear();
    m_peek.clear();
    m_pip.clear();
    m_swap.reset();
    emit temporaryChanged();
    if (hadVariant) {
        m_optimistic.remove(idString(m_layout.id));
        m_backend->deleteWorkspace(idString(m_layout.id));  // the backend activates the base
    }
    rebuild();
    emit notification(S("info"), S("Layout reverted"),
                      hadVariant
                          ? S("The variant for “%1” was removed; the home layout is shown.").arg(Q(m_profile.name))
                          : S("Temporary geometry cleared."));
    return true;
}

bool WorkspaceController::exportLayout(QString* pathOut) {
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + S("/remotewm/exports");
    QDir().mkpath(dir);
    QString name = Q(m_layout.name).toLower();
    name.replace(QRegularExpression(S("[^a-z0-9_-]+")), S("-"));
    const QString path = dir + QLatin1Char('/') + (name.isEmpty() ? S("workspace") : name) + S(".json");
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        emit notification(S("error"), S("Export failed"), f.errorString());
        return false;
    }
    f.write(QByteArray::fromStdString(L::workspaceToJson(m_layout)));
    if (pathOut)
        *pathOut = path;
    emit notification(S("success"), S("Layout exported"), path);
    return true;
}

// ---------------- remote resolution (§11.7) ----------------

void WorkspaceController::feedGovernors(bool animating) {
    const auto t = now();
    for (std::size_t i = 0; i < m_solved.tiles.size() && i < m_layout.tiles.size(); ++i) {
        const L::SolvedTile& s = m_solved.tiles[i];
        if (!s.visible)
            continue;
        const QVariantMap ep = m_backend->endpoint(idString(m_layout.tiles[i].endpoint));
        const QString session = ep.value(S("sessionId")).toString();
        const L::PixelSize remote{ep.value(S("remoteWidth")).toInt(), ep.value(S("remoteHeight")).toInt()};
        if (session.isEmpty() || remote.w <= 0 || remote.h <= 0)
            continue;
        auto it = m_governors.find(session);
        if (it == m_governors.end() || it->second.gov.policy() != m_layout.tiles[i].stability) {
            m_governors.erase(session);
            it = m_governors.emplace(session, Governor{L::ResizeGovernor(m_layout.tiles[i].stability, remote), {}})
                     .first;
            if (m_resizeFrozen)
                it->second.gov.freeze();
        }
        it->second.gov.onRemoteResized(remote);
        it->second.lastTile = L::PixelSize{s.physical.w, s.physical.h};
        // DISP-011: geometry observed while a local animation runs (or a dock is settling) never starts a resize.
        it->second.gov.onTileGeometry(t, it->second.lastTile, idString(s.id) == m_focused, animating || m_resizeFrozen);
    }
    for (auto it = m_governors.begin(); it != m_governors.end();) {
        bool alive = false;
        for (const QVariantMap& e : m_backend->endpoints()->rows())
            alive = alive || e.value(S("sessionId")).toString() == it->first;
        it = alive ? std::next(it) : m_governors.erase(it);
    }
    pollGovernors();
}

void WorkspaceController::pollGovernors() {
    const auto t = now();
    std::optional<std::chrono::milliseconds> next;
    for (auto& [session, g] : m_governors) {
        if (const auto req = g.gov.poll(t)) {
            ++m_resizeRequests;
            remotewm::log::info("shell.layout", "remote_resize_requested",
                                {{"width", std::to_string(req->size.w)},
                                 {"height", std::to_string(req->size.h)},
                                 {"cause", std::to_string(static_cast<int>(req->cause))}});
            m_backend->requestRemoteResize(idFrom<remotewm::SessionId>(session), QSize(req->size.w, req->size.h));
        }
        if (const auto d = g.gov.nextDeadline(); d && (!next || *d < *next))
            next = *d;
    }
    if (next)
        m_governorTimer.start(static_cast<int>(std::max<std::int64_t>(10, (*next - t).count() + 5)));
}

bool WorkspaceController::requestRemoteResize() {
    const QVariantMap ep = focusedEndpoint();
    const QString session = ep.value(S("sessionId")).toString();
    if (session.isEmpty()) {
        emit notification(S("warn"), S("Remote resize"), S("Focus a connected endpoint first"));
        return false;
    }
    if (!ep.value(S("dynamicResolution")).toBool()) {
        emit notification(S("warn"), S("Remote resize"),
                          S("Not supported by this endpoint mode: %1 cannot change its resolution on request")
                              .arg(ep.value(S("name")).toString()));
        return false;
    }
    if (m_resizeFrozen) {
        emit notification(S("warn"), S("Remote resize"), S("Displays are still settling; try again in a moment"));
        return false;
    }
    feedGovernors(false);
    const auto it = m_governors.find(session);
    if (it == m_governors.end())
        return false;
    if (!it->second.gov.requestOneOff(it->second.gov.sanitise(it->second.lastTile))) {
        emit notification(S("warn"), S("Remote resize"),
                          S("The tile's resolution policy (%1) does not allow one-off resizes")
                              .arg(S(L::toString(it->second.gov.policy()))));
        return false;
    }
    const int before = m_resizeRequests;
    pollGovernors();
    return m_resizeRequests > before;
}

void WorkspaceController::reportTiers() {
    QHash<QString, quint64> seen;
    for (std::size_t i = 0; i < m_solved.tiles.size() && i < m_layout.tiles.size(); ++i) {
        const L::SolvedTile& s = m_solved.tiles[i];
        const QString id = idString(s.id);
        // Hash tier and pixel size so a resized tile is reported again.
        const quint64 stamp = 1 + static_cast<quint64>(s.tier) +
                              (static_cast<quint64>(static_cast<quint32>(s.physical.w)) << 8) +
                              (static_cast<quint64>(static_cast<quint32>(s.physical.h)) << 36);
        seen.insert(id, stamp);
        if (m_reportedTier.value(id, 0) == stamp)
            continue;
        m_reportedTier.insert(id, stamp);
        const int di = s.displayIndex;
        m_backend->reportTileGeometry(TileReport{id, idString(m_layout.tiles[i].endpoint), !m_auto,
                                                 QSize(s.physical.w, s.physical.h), s.tier,
                                                 di >= 0 && di < static_cast<int>(m_topology.displays.size())
                                                     ? m_topology.displays[static_cast<std::size_t>(di)].scale
                                                     : 1.0});
    }
    for (auto it = m_reportedTier.begin(); it != m_reportedTier.end();)
        it = seen.contains(it.key()) ? std::next(it) : m_reportedTier.erase(it);
}

// ---------------- zone editor ----------------

void WorkspaceController::editTouched(const QString& message) {
    m_edit.message = message;
    emit editChanged();
}

QVariantList WorkspaceController::editTemplates() const {
    static const char* wide[] = {
        "66/34",          "34/66", "50/50", "33/34/33", "25/50/25", "main+two-stacked-right", "centre-16:9+rails",
        "four-quadrants", "full"};
    static const char* normal[] = {
        "full",           "50/50",          "66/34",          "34/66",   "main+two-stacked-right",
        "four-quadrants", "halves-stacked", "top-strip+main", "33/34/33"};
    QVariantList out;
    for (const char* n : (m_edit.aspect >= 2.3 ? wide : normal)) {
        QVariantList rects;
        if (auto z = L::makeTemplate(n, "preview", m_edit.aspect))
            for (const auto& zone : *z)
                rects.push_back(QVariantMap{
                    {S("x"), zone.rect.x}, {S("y"), zone.rect.y}, {S("w"), zone.rect.w}, {S("h"), zone.rect.h}});
        out.push_back(QVariantMap{{S("name"), S(n)}, {S("rects"), rects}});
    }
    return out;
}

namespace {
// Tiles fill zones in reading order; surplus tiles share the last zone as a vertical stack.
std::vector<std::vector<int>> assignTiles(const std::vector<L::Zone>& zones, const std::vector<int>& tiles) {
    std::vector<int> order;
    for (std::size_t i = 0; i < zones.size(); ++i)
        if (!zones[i].floating)
            order.push_back(static_cast<int>(i));
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
        const auto& ra = zones[static_cast<std::size_t>(a)].rect;
        const auto& rb = zones[static_cast<std::size_t>(b)].rect;
        return std::make_pair(std::round(ra.x * 1000), ra.y) < std::make_pair(std::round(rb.x * 1000), rb.y);
    });
    std::vector<std::vector<int>> out(zones.size());
    if (order.empty())
        return out;
    for (std::size_t i = 0; i < tiles.size(); ++i)
        out[static_cast<std::size_t>(order[std::min(i, order.size() - 1)])].push_back(tiles[i]);
    return out;
}
}  // namespace

bool WorkspaceController::editBegin(int displayIndex) {
    if (displayIndex < 0 || displayIndex >= static_cast<int>(m_topology.displays.size()))
        displayIndex = std::max(0, m_topology.primaryIndex());
    if (m_topology.displays.empty())
        return false;
    if (m_activeInfo && m_activeInfo->layoutProtected) {
        emit notification(S("warn"), S("Zone editor"),
                          S("This workspace's layout is protected. Unlock it before editing."));
        return false;
    }
    Edit e;
    e.active = true;
    e.display = displayIndex;
    for (const auto& a : m_match.assignment)
        if (a.currentIndex == displayIndex)
            e.alias = a.alias;
    if (e.alias.empty())
        return false;
    const QRectF stage = stageRect(displayIndex);
    e.aspect = stage.height() > 0 ? stage.width() / stage.height() : 16.0 / 9.0;
    const bool native =
        m_solveProfile.id == m_profile.id;  // zones of the shown layout refer to this topology's aliases
    if (native) {
        L::WorkspaceLayout layout = m_layout;
        materialiseZones(layout);
        for (const auto& z : layout.zones)
            if (z.display == e.alias)
                e.zones.push_back(z);
    }
    if (e.zones.empty()) {  // remapped layout (or empty display): start from what is on screen now
        int n = 0;
        for (const auto& s : m_solved.tiles) {
            if (!s.visible || s.displayIndex != displayIndex || s.pip)
                continue;
            L::Zone z;
            z.display = e.alias;
            z.name = capitalise(e.alias) + "/" + std::to_string(++n);
            z.rect = L::normalise(s.logical, toRect(stage));
            z.id = L::zoneIdFor(z.display, z.name);
            e.zones.push_back(z);
        }
        if (e.zones.empty())
            if (auto z = L::makeTemplate("full", e.alias, e.aspect, capitalise(e.alias) + "/"))
                e.zones = *z;
    }
    if (!e.zones.empty())
        e.selected = e.zones.front().id;
    m_edit = std::move(e);
    editTouched();
    return true;
}

void WorkspaceController::editCancel() {
    if (!m_edit.active)
        return;
    m_edit = Edit{};
    emit editChanged();
}

QVariantList WorkspaceController::editZones() const {
    QVariantList out;
    if (!m_edit.active)
        return out;
    std::vector<int> tiles;
    for (std::size_t i = 0; i < m_solved.tiles.size(); ++i)
        if (m_solved.tiles[i].displayIndex == m_edit.display &&
            (m_solved.tiles[i].visible || m_solved.tiles[i].compact))
            tiles.push_back(static_cast<int>(i));
    std::stable_sort(tiles.begin(), tiles.end(), [&](int a, int b) {
        const auto& ra = m_solved.tiles[static_cast<std::size_t>(a)].logical;
        const auto& rb = m_solved.tiles[static_cast<std::size_t>(b)].logical;
        return std::make_pair(std::round(ra.x), ra.y) < std::make_pair(std::round(rb.x), rb.y);
    });
    const auto assigned = assignTiles(m_edit.zones, tiles);
    for (std::size_t i = 0; i < m_edit.zones.size(); ++i) {
        const L::Zone& z = m_edit.zones[i];
        QStringList names;
        QString colour;
        for (int ti : assigned[i]) {
            const QVariantMap ep = m_backend->endpoint(idString(m_layout.tiles[static_cast<std::size_t>(ti)].endpoint));
            names << ep.value(S("name")).toString();
            if (colour.isEmpty())
                colour = ep.value(S("colour")).toString();
        }
        out.push_back(QVariantMap{
            {S("id"), idString(z.id)},
            {S("name"), Q(z.name)},
            {S("x"), z.rect.x},
            {S("y"), z.rect.y},
            {S("w"), z.rect.w},
            {S("h"), z.rect.h},
            {S("selected"), z.id == m_edit.selected},
            {S("floating"), z.floating},
            {S("percent"), S("%1 × %2 %").arg(std::lround(z.rect.w * 100)).arg(std::lround(z.rect.h * 100))},
            {S("aspect"), aspectLabel(L::zoneAspect(z, m_edit.aspect))},
            {S("endpointName"), names.join(S(" + "))},
            {S("colour"), colour}});
    }
    return out;
}

QVariantList WorkspaceController::editSnapLinesX() const {
    QVariantList out;
    if (m_edit.active)
        for (double l : L::snapLines(m_edit.zones, m_edit.alias, L::Axis::Vertical, kEditOptions))
            out.push_back(l);
    return out;
}
QVariantList WorkspaceController::editSnapLinesY() const {
    QVariantList out;
    if (m_edit.active)
        for (double l : L::snapLines(m_edit.zones, m_edit.alias, L::Axis::Horizontal, kEditOptions))
            out.push_back(l);
    return out;
}

bool WorkspaceController::editApplyTemplate(const QString& templateName) {
    if (!m_edit.active)
        return false;
    auto z = L::makeTemplate(templateName.toStdString(), m_edit.alias, m_edit.aspect, capitalise(m_edit.alias) + "/");
    if (!z) {
        editTouched(errorText(z.error()));
        return false;
    }
    m_edit.zones = std::move(*z);
    m_edit.selected = m_edit.zones.empty() ? remotewm::ZoneId{} : m_edit.zones.front().id;
    m_edit.templateName = templateName;
    editTouched();
    return true;
}

void WorkspaceController::editSelect(int step) {
    if (!m_edit.active || m_edit.zones.empty())
        return;
    int cur = 0;
    for (std::size_t i = 0; i < m_edit.zones.size(); ++i)
        if (m_edit.zones[i].id == m_edit.selected)
            cur = static_cast<int>(i);
    const int n = static_cast<int>(m_edit.zones.size());
    m_edit.selected = m_edit.zones[static_cast<std::size_t>(((cur + step) % n + n) % n)].id;
    editTouched();
}

void WorkspaceController::editSelectId(const QString& zoneId) {
    if (!m_edit.active)
        return;
    for (const auto& z : m_edit.zones)
        if (idString(z.id) == zoneId) {
            m_edit.selected = z.id;
            editTouched();
        }
}

bool WorkspaceController::editSplit(bool verticalDivider, double ratio) {
    if (!m_edit.active)
        return false;
    std::string name;
    for (int n = 2; n < 64 && name.empty(); ++n) {
        const std::string candidate =
            capitalise(m_edit.alias) + "/Zone " + std::to_string(static_cast<int>(m_edit.zones.size()) + n - 1);
        if (std::none_of(m_edit.zones.begin(), m_edit.zones.end(),
                         [&](const L::Zone& z) { return z.name == candidate; }))
            name = candidate;
    }
    auto r = L::splitZone(m_edit.zones, m_edit.selected, verticalDivider ? L::Axis::Vertical : L::Axis::Horizontal,
                          ratio, kEditOptions, name);
    if (!r) {
        editTouched(errorText(r.error()));
        return false;
    }
    m_edit.zones = std::move(*r);
    m_edit.templateName.clear();
    editTouched();
    return true;
}

bool WorkspaceController::editResize(const QString& edgeName, double delta) {
    if (!m_edit.active)
        return false;
    const L::Zone* sel = nullptr;
    for (const auto& z : m_edit.zones)
        if (z.id == m_edit.selected)
            sel = &z;
    if (!sel)
        return false;
    L::Edge edge = L::Edge::Right;
    if (edgeName == S("left"))
        edge = L::Edge::Left;
    else if (edgeName == S("right"))
        edge = L::Edge::Right;
    else if (edgeName == S("top"))
        edge = L::Edge::Top;
    else if (edgeName == S("bottom"))
        edge = L::Edge::Bottom;
    else if (edgeName == S("auto-x"))
        edge = sel->rect.right() < 1 - 1e-6 ? L::Edge::Right : L::Edge::Left;
    else if (edgeName == S("auto-y"))
        edge = sel->rect.bottom() < 1 - 1e-6 ? L::Edge::Bottom : L::Edge::Top;
    auto r = L::resizeZoneEdge(m_edit.zones, m_edit.selected, edge, delta, kEditOptions);
    if (!r) {
        editTouched(errorText(r.error()));
        return false;
    }
    m_edit.zones = std::move(*r);
    m_edit.templateName.clear();
    editTouched();
    return true;
}

bool WorkspaceController::editMerge() {
    if (!m_edit.active)
        return false;
    QString last = S("no neighbouring zone forms a rectangle with the selected one");
    for (const auto& other : m_edit.zones) {
        if (other.id == m_edit.selected)
            continue;
        if (auto r = L::mergeZones(m_edit.zones, m_edit.selected, other.id)) {
            m_edit.zones = std::move(*r);
            m_edit.templateName.clear();
            editTouched();
            return true;
        }
    }
    editTouched(S("Cannot merge: ") + last);
    return false;
}

bool WorkspaceController::editRename(const QString& name) {
    if (!m_edit.active)
        return false;
    const QString trimmed = name.trimmed().left(64);
    auto r = L::renameZone(m_edit.zones, m_edit.selected, trimmed.toStdString());
    if (!r) {
        editTouched(errorText(r.error()));
        return false;
    }
    m_edit.zones = std::move(*r);
    editTouched();
    return true;
}

bool WorkspaceController::editSetPercent(const QString& text) {
    if (!m_edit.active)
        return false;
    static const QRegularExpression sep(S("[\\s,;x%]+"));
    const QStringList parts = text.split(sep, Qt::SkipEmptyParts);
    if (parts.size() != 4) {
        editTouched(S("Enter four percentages: x y width height"));
        return false;
    }
    double v[4];
    for (int i = 0; i < 4; ++i) {
        bool ok = false;
        v[i] = parts[i].toDouble(&ok) / 100.0;
        if (!ok || !std::isfinite(v[i])) {
            editTouched(S("Enter four percentages: x y width height"));
            return false;
        }
    }
    auto r = L::setZoneRect(m_edit.zones, m_edit.selected, L::NormRect{v[0], v[1], v[2], v[3]}, kEditOptions);
    if (!r) {
        editTouched(errorText(r.error()));
        return false;
    }
    m_edit.zones = std::move(*r);
    m_edit.templateName.clear();
    editTouched();
    return true;
}

bool WorkspaceController::editApply() {
    if (!m_edit.active)
        return false;
    const auto issues = L::validateZones(m_edit.zones, kEditOptions);
    if (!issues.empty()) {
        static const char* kinds[] = {"overlaps", "is too small", "is out of bounds", "has a duplicate name",
                                      "has no name"};
        const auto& i = issues.front();
        editTouched(S("Zone “%1” %2%3")
                        .arg(Q(i.zone), S(kinds[static_cast<int>(i.kind)]),
                             i.other.empty() ? QString() : S(" (") + Q(i.other) + S(")")));
        return false;
    }
    const bool native = m_solveProfile.id == m_profile.id;
    L::WorkspaceLayout layout = m_layout;
    if (native)
        materialiseZones(layout);
    for (const auto& z : layout.zones)
        if (z.display != m_edit.alias)
            for (const auto& mine : m_edit.zones)
                if (mine.name == z.name) {
                    editTouched(S("Zone name “%1” is already used on another display").arg(Q(z.name)));
                    return false;
                }
    // Tiles currently shown on this display, left-to-right, move into the new zones.
    std::vector<int> tiles;
    for (std::size_t i = 0; i < m_solved.tiles.size() && i < layout.tiles.size(); ++i)
        if (m_solved.tiles[i].displayIndex == m_edit.display &&
            (m_solved.tiles[i].visible || m_solved.tiles[i].compact))
            tiles.push_back(static_cast<int>(i));
    std::stable_sort(tiles.begin(), tiles.end(), [&](int a, int b) {
        const auto& ra = m_solved.tiles[static_cast<std::size_t>(a)].logical;
        const auto& rb = m_solved.tiles[static_cast<std::size_t>(b)].logical;
        return std::make_pair(std::round(ra.x), ra.y) < std::make_pair(std::round(rb.x), rb.y);
    });
    std::erase_if(layout.zones, [&](const L::Zone& z) { return z.display == m_edit.alias; });
    const auto assigned = assignTiles(m_edit.zones, tiles);
    for (std::size_t zi = 0; zi < m_edit.zones.size(); ++zi) {
        const auto& members = assigned[zi];
        for (std::size_t k = 0; k < members.size(); ++k) {
            L::TilePlacement& t = layout.tiles[static_cast<std::size_t>(members[k])];
            t.zone = m_edit.zones[zi].name;
            t.zoneId = m_edit.zones[zi].id;
            t.rectWithinZone = L::NormRect{0, static_cast<double>(k) / static_cast<double>(members.size()), 1,
                                           1.0 / static_cast<double>(members.size())};
            t.visible = true;
        }
    }
    layout.zones.insert(layout.zones.end(), m_edit.zones.begin(), m_edit.zones.end());
    if (!native && layout.preferredTopology && *layout.preferredTopology == m_profile.id)
        layout.preferredTopology = m_solveProfile.id;
    const QString label = m_edit.templateName.isEmpty() ? S("Zones") : S("Zones: ") + m_edit.templateName;
    m_swap.reset();
    m_maximised.clear();
    m_pip.clear();
    m_peek.clear();
    emit temporaryChanged();
    m_edit = Edit{};
    emit editChanged();
    return commit(std::move(layout), label);
}
