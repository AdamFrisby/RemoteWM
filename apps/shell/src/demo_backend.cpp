#include "demo_backend.h"

#include <QColor>
#include <QRegularExpression>
#include <QSet>
#include <cmath>

#include "leader_machine.h"
#include "rws/base/log.h"
#include "rws/render/frame_source_registry.h"

using rws::render::FrameSourceRegistry;
using rws::render::TestPatternFrameSource;

namespace {
QString S(const char* s) { return QString::fromUtf8(s); }
QVariantMap cap(const char* key, const char* label, bool ok, const char* reason = "") {
    return {{S("key"), S(key)}, {S("label"), S(label)}, {S("supported"), ok}, {S("reason"), S(reason)}};
}
QVariantMap vd(const char* id, const char* name, const char* mode, const char* note = "") {
    return {{S("id"), S(id)}, {S("name"), S(name)}, {S("mode"), S(mode)}, {S("published"), false}, {S("note"), S(note)}};
}
const char* kModeReason = "Not supported by this endpoint mode";
}  // namespace

DemoBackend::DemoBackend(QObject* parent) : ShellBackend(parent) {
    setCoreState(S("demo"));
    m_displays.sync({QVariantMap{{S("id"), S("display-1")}, {S("name"), S("Ultrawide (demo)")}, {S("x"), 0}, {S("y"), 0}, {S("width"), 3440}, {S("height"), 1440}, {S("primary"), true}}});

    auto mk = [](const char* id, const char* name, const char* alias, const char* os, const char* proto, const char* mode, const char* state,
                 const char* fresh, const char* zone, const char* colour, int slot, QSize size, const char* addr) {
        Endpoint e;
        e.id = S(id); e.name = S(name); e.alias = S(alias); e.os = S(os); e.protocol = S(proto); e.sessionMode = S(mode);
        e.state = S(state); e.freshness = S(fresh); e.trustZone = S(zone); e.colour = S(colour); e.slot = slot; e.size = size; e.address = S(addr);
        return e;
    };
    Endpoint forge = mk("ep-forge", "Main Linux", "forge", "linux", "RDP", "session", "Live", "live", "work", "#4FC3F7", 1, {2240, 1400}, "forge.lan:3389");
    forge.latencyMs = 3;
    forge.desktops = {vd("vd-forge-main", "Main", "Independent"), vd("vd-forge-build", "Build", "Independent", "Separate xrdp session; console unaffected")};
    Endpoint win = mk("ep-winbox", "Windows Workstation", "winbox", "windows", "RDP", "session", "Live", "live", "work", "#B388FF", 2, {1600, 1200}, "winbox.lan:3389");
    win.latencyMs = 6; win.canWake = true;
    win.desktops = {vd("vd-win-1", "Desktop 1", "Active-only", "Switching changes what the local console shows"), vd("vd-win-build", "Build", "Dedicated virtual output"), vd("vd-win-3", "Desktop 3", "Permission required", "Companion needs approval on the endpoint")};
    Endpoint mac = mk("ep-macmini", "Mac Build", "macmini", "macos", "VNC", "console", "Live", "live", "work", "#FFB74D", 3, {1728, 1117}, "macmini.lan:5900");
    mac.latencyMs = 14;
    mac.desktops = {vd("vd-mac-1", "Space 1", "Active-only", "Screen Sharing mirrors the active Space"), vd("vd-mac-2", "Space 2", "Unsupported", "macOS exposes no independent Space capture")};
    Endpoint gpu = mk("ep-tensor", "GPU Host", "tensor", "linux", "VNC", "console", "Sleeping", "cached", "work", "#81C784", 4, {1920, 1080}, "tensor.lan:5900");
    gpu.canWake = true; gpu.detail = S("Last seen 02:14 · Wake-on-LAN armed"); gpu.frameAgeSec = 6 * 3600 + 420;
    Endpoint xps = mk("ep-xps", "Laptop", "xps", "windows", "RDP", "session", "Reconnecting", "stale", "personal", "#F06292", 5, {1920, 1200}, "xps.tail.example:3389");
    xps.detail = S("Attempt 3 · network unreachable"); xps.frameAgeSec = 47;
    Endpoint prod = mk("ep-proddb", "prod-db-01", "proddb", "linux", "RDP", "session", "Live", "live", "production", "#FF8A65", 6, {1920, 1080}, "10.20.0.11:3389");
    prod.latencyMs = 38;
    Endpoint bastion = mk("ep-bastion", "prod-bastion", "bastion", "linux", "VNC", "console", "Identity changed", "blocked", "production", "#FFD54F", 7, {1600, 900}, "10.20.0.2:5901");
    bastion.detail = S("Server key fingerprint differs from the pinned identity. No pixels or input are exchanged.");
    int v = 0;
    for (Endpoint* e : {&forge, &win, &mac, &gpu, &xps, &prod, &bastion}) addDemoEndpoint(*e, v++);

    auto tile = [](const char* id, const char* epId, double x, double y, double w, double h, int zone) {
        TileDef t; t.id = S(id); t.endpointId = S(epId); t.x = x; t.y = y; t.w = w; t.h = h; t.zone = zone; return t;
    };
    Workspace code{S("ws-code"), S("Code"), S("work"), {}, S("65 / 35"), 1, {tile("t-code-1", "ep-forge", 0, 0, 0.65, 1, 0), tile("t-code-2", "ep-winbox", 0.65, 0, 0.35, 1, 1)}, S("t-code-1"), S("t-code-2")};
    Workspace qa{S("ws-qa"), S("Cross-platform QA"), S("work"), {}, S("Thirds"), 2,
                 {tile("t-qa-1", "ep-forge", 0, 0, 1.0 / 3, 1, 0), tile("t-qa-2", "ep-winbox", 1.0 / 3, 0, 1.0 / 3, 1, 1), tile("t-qa-3", "ep-macmini", 2.0 / 3, 0, 1.0 / 3, 1, 2)}, S("t-qa-1"), {}};
    Workspace inc{S("ws-incident"), S("Production Incident"), S("production"), S("PRODUCTION · clipboard and file transfer into this zone require confirmation"), S("50 / 25 / 25"), 3,
                  {tile("t-inc-1", "ep-proddb", 0, 0, 0.5, 1, 0), tile("t-inc-2", "ep-bastion", 0.5, 0, 0.25, 1, 1), tile("t-inc-3", "ep-tensor", 0.75, 0, 0.25, 0.5, 2), tile("t-inc-4", "ep-xps", 0.75, 0.5, 0.25, 0.5, 3)}, S("t-inc-1"), {}};
    m_ws = {code, qa, inc};

    // Seamless-window demo: crops of the test-pattern windows from three hosts.
    auto addWin = [this](const char* id, const char* epId, const char* srcWin, QRect local) {
        Endpoint* e = ep(S(epId));
        if (!e || !e->source) return;
        for (const auto& w : e->source->windows())
            if (w.id == S(srcWin)) m_wins.push_back({S(id), e->id, w.id, w.title, w.app, w.rect, local});
    };
    addWin("w-forge-editor", "ep-forge", "editor", QRect(70, 110, 860, 620));
    addWin("w-forge-term", "ep-forge", "terminal", QRect(980, 90, 640, 380));
    addWin("w-mac-browser", "ep-macmini", "browser", QRect(1500, 520, 700, 400));
    addWin("w-win-shell", "ep-winbox", "terminal", QRect(1020, 520, 440, 400));

    buildCommands();
    publishEndpoints();
    publishWorkspace();
    publishWindows();
    publishAudio();
    publishProjections();

    connect(&m_anim, &QTimer::timeout, this, &DemoBackend::tickAnimation);
    m_anim.start(100);
    connect(&m_second, &QTimer::timeout, this, &DemoBackend::tickSecond);
    m_second.start(1000);
}

DemoBackend::~DemoBackend() {
    if (auto* reg = FrameSourceRegistry::instance())
        for (const Endpoint& e : m_eps) reg->remove(S("surface:") + e.id);
}

void DemoBackend::addDemoEndpoint(Endpoint e, int variant) {
    if (e.freshness != S("blocked") && e.freshness != S("none")) {
        e.source = std::make_shared<TestPatternFrameSource>(TestPatternFrameSource::Config{e.name, e.os, QColor(e.colour), e.size, variant});
        FrameSourceRegistry::instance()->add(S("surface:") + e.id, e.source);
    }
    m_eps.push_back(std::move(e));
}

DemoBackend::Endpoint* DemoBackend::ep(const QString& id) {
    for (Endpoint& e : m_eps)
        if (e.id == id) return &e;
    return nullptr;
}
DemoBackend::Endpoint* DemoBackend::focusedEp() {
    for (const TileDef& t : ws().tiles)
        if (t.id == ws().focused) return ep(t.endpointId);
    return nullptr;
}
DemoBackend::Win* DemoBackend::win(const QString& id) {
    for (Win& w : m_wins)
        if (w.id == id) return &w;
    return nullptr;
}

QVariantMap DemoBackend::endpointRow(const Endpoint& e) const {
    const bool vnc = e.protocol == S("VNC");
    const bool console = e.sessionMode == S("console");
    QVariantList caps{
        cap("input", "Keyboard and pointer", true),
        cap("clipboard.text", "Text clipboard", true),
        cap("display.resize", "Dynamic remote resolution", !console, "Not supported by this endpoint mode: a console mirror shows the physical display at its own resolution"),
        cap("audio.out", "Remote audio playback", !vnc, "Not supported by this endpoint mode: RFB carries no audio channel"),
        cap("session.persist", "Session survives disconnect", !console, "Not supported by this endpoint mode: a console mirror follows the physical console"),
        cap("clipboard.files", "File transfer", false, vnc ? kModeReason : "Not implemented yet (P1)"),
        cap("power.wake", "Wake-on-LAN", e.canWake, "No MAC address or relay configured for this endpoint"),
        cap("projection", "Virtual desktop projection", !e.desktops.isEmpty(), "Not supported by this endpoint mode: no companion or native adapter reports desktops"),
        cap("pointer.relative", "Relative pointer capture", !vnc, kModeReason),
    };
    const QString health = e.latencyMs < 0 ? S("unknown") : e.latencyMs < 20 ? S("good") : e.latencyMs < 60 ? S("degraded") : S("bad");
    const QString fresh = e.suppressed && e.freshness == S("live") ? S("suppressed") : e.freshness;
    return {{S("id"), e.id}, {S("name"), e.name}, {S("alias"), e.alias}, {S("os"), e.os}, {S("protocol"), e.protocol},
            {S("sessionMode"), e.sessionMode}, {S("sessionModeLabel"), console ? S("Console mirror") : S("Session")},
            {S("state"), e.suppressed && e.state == S("Live") ? S("Output paused") : e.state}, {S("stateDetail"), e.detail}, {S("freshness"), fresh},
            {S("acceptsInput"), e.state == S("Live")}, {S("trustZone"), e.trustZone}, {S("protectedZone"), e.trustZone == S("production")},
            {S("slot"), e.slot}, {S("colour"), e.colour}, {S("latencyMs"), e.latencyMs}, {S("health"), health},
            {S("frameAgeSec"), e.frameAgeSec}, {S("address"), e.address}, {S("surfaceId"), e.source ? S("surface:") + e.id : QString()},
            {S("canWake"), e.canWake}, {S("capabilities"), caps}, {S("virtualDesktops"), e.desktops},
            {S("remoteWidth"), e.size.width()}, {S("remoteHeight"), e.size.height()}};
}

void DemoBackend::publishEndpoints() {
    QVariantList rows;
    for (const Endpoint& e : m_eps) rows.push_back(endpointRow(e));
    syncEndpoints(rows);
}

void DemoBackend::publishWorkspace() {
    QVariantList wsRows;
    for (int i = 0; i < m_ws.size(); ++i) {
        const Workspace& w = m_ws[i];
        QVariantList minis;
        for (const TileDef& t : w.tiles) minis.push_back(QVariantMap{{S("endpointId"), t.endpointId}, {S("x"), t.x}, {S("y"), t.y}, {S("w"), t.w}, {S("h"), t.h}});
        wsRows.push_back(QVariantMap{{S("id"), w.id}, {S("name"), w.name}, {S("slot"), w.slot}, {S("trustZone"), w.trustZone},
                                     {S("protectedZone"), w.trustZone == S("production")}, {S("bannerText"), w.banner}, {S("active"), i == m_active},
                                     {S("templateName"), w.templateName}, {S("tiles"), minis}});
    }
    QVariantList tiles, zones;
    for (const TileDef& t : ws().tiles) {
        Endpoint* e = ep(t.endpointId);
        tiles.push_back(QVariantMap{{S("id"), t.id}, {S("endpointId"), t.endpointId}, {S("surfaceId"), e && e->source ? S("surface:") + e->id : QString()},
                                    {S("displayId"), S("display-1")}, {S("zoneIndex"), t.zone}, {S("x"), t.x}, {S("y"), t.y}, {S("w"), t.w}, {S("h"), t.h}, {S("fitMode"), t.fit}});
        zones.push_back(QVariantMap{{S("id"), S("zone-%1").arg(t.zone)}, {S("index"), t.zone}, {S("x"), t.x}, {S("y"), t.y}, {S("w"), t.w}, {S("h"), t.h}});
    }
    m_tiles.sync(tiles);
    m_zones.sync(zones);
    syncWorkspaces(wsRows, ws().id);
    setFocus(ws().focused, ws().previous);
}

void DemoBackend::publishWindows() {
    QVariantList rows;
    for (const Win& w : m_wins)
        rows.push_back(QVariantMap{{S("id"), w.id}, {S("endpointId"), w.endpointId}, {S("surfaceId"), S("surface:") + w.endpointId}, {S("title"), w.title}, {S("app"), w.app},
                                   {S("sx"), w.src.x()}, {S("sy"), w.src.y()}, {S("sw"), w.src.width()}, {S("sh"), w.src.height()},
                                   {S("x"), w.local.x()}, {S("y"), w.local.y()}, {S("w"), w.local.width()}, {S("h"), w.local.height()}, {S("state"), S("normal")}});
    m_remoteWindows.sync(rows);
}

void DemoBackend::publishAudio() {
    Endpoint* src = m_pinnedAudio.isEmpty() ? (m_followFocus ? focusedEp() : nullptr) : ep(m_pinnedAudio);
    const bool capable = src && src->protocol != S("VNC") && src->state == S("Live");
    setAudio({{S("followFocus"), m_followFocus}, {S("pinnedEndpointId"), m_pinnedAudio}, {S("mutedAll"), m_muted},
              {S("sourceEndpointId"), capable ? src->id : QString()}, {S("sourceName"), capable ? src->name : QString()}});
}

void DemoBackend::publishProjections() { m_projections.sync(m_projectionRows); }

void DemoBackend::buildCommands() {
    QVariantList rows;
    QSet<QString> seen;
    m_unsupported = {{S("tile.peek"), S("Temporary peek is not implemented in the demo backend")},
                     {S("tile.move"), S("Move mode is not implemented in the demo backend")},
                     {S("tile.resize"), S("Keyboard resize is not implemented in the demo backend; use zone templates")},
                     {S("tile.pip.toggle"), S("Picture-in-picture is not implemented in the demo backend")},
                     {S("key.special"), S("Special key injection needs a real session")},
                     {S("clipboard.history"), S("Clipboard provenance history needs rws-core")},
                     {S("workspace.lock.toggle"), S("Workspace edit lock is not implemented in the demo backend")},
                     {S("projection.inspect"), S("Open the endpoint inspector to publish projections")}};
    auto add = [&](const QString& id, const QString& title, const QString& cat, const QString& binding) {
        if (id.isEmpty() || title.isEmpty() || seen.contains(id)) return;
        seen.insert(id);
        rows.push_back(QVariantMap{{S("id"), id}, {S("title"), title}, {S("category"), cat}, {S("binding"), binding},
                                   {S("enabled"), !m_unsupported.contains(id)}, {S("reason"), m_unsupported.value(id)}});
    };
    for (const auto& b : rws::shell::LeaderMachine::defaultBindings())
        if (!b.title.isEmpty()) add(b.command, b.title, b.group, b.keyLabel.isEmpty() ? QString() : S("<Leader> ") + b.keyLabel);
    add(S("layout.save"), S("Save layout"), S("Tile"), {});
    add(S("view.addEndpoint.open"), S("Add endpoint…"), S("Session"), {});
    add(S("security.shield.on"), S("Lock: shield all remote pixels"), S("Session"), {});
    add(S("clipboard.offer.accept"), S("Clipboard: allow pending transfer"), S("Media & data"), {});
    add(S("clipboard.offer.reject"), S("Clipboard: block pending transfer"), S("Media & data"), {});
    add(S("layout.template.apply:66-34"), S("Layout template: 66 / 34"), S("Tile"), {});
    add(S("layout.template.apply:thirds"), S("Layout template: Thirds"), S("Tile"), {});
    add(S("layout.template.apply:25-50-25"), S("Layout template: 25 / 50 / 25"), S("Tile"), {});
    add(S("diagnostics.open"), S("Diagnostics"), S("Session"), {});
    m_unsupported.insert(S("diagnostics.open"), S("Diagnostics view arrives with rws-core integration"));
    m_commands.sync(rows);
}

bool DemoBackend::unsupported(const QString& title, const QString& reason) {
    emit notification(S("warn"), title, reason);
    return false;
}

void DemoBackend::setState(Endpoint& e, const QString& state, const QString& freshness, const QString& detail) {
    e.state = state;
    e.freshness = freshness;
    e.detail = detail;
    if (state == S("Live")) { e.frameAgeSec = 0; if (e.latencyMs < 0) e.latencyMs = 9; }
    else e.latencyMs = -1;
    publishEndpoints();
    publishAudio();
}

void DemoBackend::focusTile(const QString& tileId) {
    Workspace& w = ws();
    if (w.focused == tileId) return;
    if (!w.focused.isEmpty()) releaseAllInput(w.focused);
    if (!tileId.isEmpty() && !w.focused.isEmpty()) w.previous = w.focused;
    w.focused = tileId;
    if (!maximisedTileId().isEmpty() && !tileId.isEmpty()) setMaximisedTileId(tileId);
    setFocus(w.focused, w.previous);
    publishAudio();
}

bool DemoBackend::focusEndpoint(const QString& endpointId) {
    for (const TileDef& t : ws().tiles)
        if (t.endpointId == endpointId) { focusTile(t.id); return true; }
    for (int i = 0; i < m_ws.size(); ++i)  // §12.3: focus it in its home workspace
        for (const TileDef& t : m_ws[i].tiles)
            if (t.endpointId == endpointId) {
                activateWorkspace(i);
                focusTile(t.id);
                return true;
            }
    Endpoint* e = ep(endpointId);
    return unsupported(S("Not in any workspace"), (e ? e->name : endpointId) + S(" is not placed in a workspace yet"));
}

bool DemoBackend::focusDirection(const QString& dir, bool swap) {
    Workspace& w = ws();
    const TileDef* cur = nullptr;
    for (const TileDef& t : w.tiles)
        if (t.id == w.focused) cur = &t;
    if (!cur) {
        if (!w.tiles.isEmpty() && !swap) focusTile(w.tiles.first().id);
        return !w.tiles.isEmpty();
    }
    const double cx = cur->x + cur->w / 2, cy = cur->y + cur->h / 2;
    const double dx = dir == S("left") ? -1 : dir == S("right") ? 1 : 0, dy = dir == S("up") ? -1 : dir == S("down") ? 1 : 0;
    int best = -1;
    double bestScore = 1e9;
    for (int i = 0; i < w.tiles.size(); ++i) {
        const TileDef& t = w.tiles[i];
        if (t.id == cur->id) continue;
        const double ox = t.x + t.w / 2 - cx, oy = t.y + t.h / 2 - cy;
        const double along = ox * dx + oy * dy, across = std::abs(ox * dy) + std::abs(oy * dx);
        if (along <= 1e-6) continue;
        // Prefer tiles whose perpendicular extent overlaps the current tile.
        const bool overlap = dx != 0 ? (t.y < cur->y + cur->h - 1e-6 && t.y + t.h > cur->y + 1e-6) : (t.x < cur->x + cur->w - 1e-6 && t.x + t.w > cur->x + 1e-6);
        const double score = along + across * 2 + (overlap ? 0 : 10);
        if (score < bestScore) { bestScore = score; best = i; }
    }
    if (best < 0) return false;
    if (swap) {
        const QString curId = cur->id;
        for (TileDef& t : w.tiles)
            if (t.id == curId) { std::swap(t.endpointId, w.tiles[best].endpointId); break; }
        w.focused = w.tiles[best].id;
        publishWorkspace();
        emit notification(S("info"), S("Tiles swapped"), S("Temporary until you run Save layout"));
    } else {
        focusTile(w.tiles[best].id);
    }
    return true;
}

void DemoBackend::activateWorkspace(int index) {
    if (index < 0 || index >= m_ws.size() || index == m_active) return;
    if (!ws().focused.isEmpty()) releaseAllInput(ws().focused);
    m_active = index;
    setMaximisedTileId({});
    publishWorkspace();
    publishAudio();
}

void DemoBackend::applyTemplate(const QVariantList& columns, const QString& name) {
    Workspace& w = ws();
    QVector<double> cols;
    double total = 0;
    for (const QVariant& c : columns) {
        const double f = c.toDouble();
        if (!(f > 0.02) || cols.size() >= 6) continue;
        cols.push_back(f);
        total += f;
    }
    if (cols.isEmpty() || w.tiles.isEmpty()) return;
    const int n = static_cast<int>(cols.size());
    const int tileCount = static_cast<int>(w.tiles.size());
    // Tiles fill columns left to right; surplus tiles stack as rows in the last column.
    const int inLast = std::max(1, tileCount - (n - 1));
    double x = 0;
    for (int i = 0; i < tileCount; ++i) {
        TileDef& t = w.tiles[i];
        const int col = std::min(i, n - 1);
        if (i < n) x = 0;
        double cx = 0;
        for (int c = 0; c < col; ++c) cx += cols[c] / total;
        t.x = cx;
        t.w = cols[col] / total;
        if (col == n - 1 && tileCount >= n) {
            const int row = i - (n - 1);
            t.y = static_cast<double>(row) / inLast;
            t.h = 1.0 / inLast;
        } else {
            t.y = 0;
            t.h = 1;
        }
        t.zone = i;
    }
    Q_UNUSED(x);
    w.templateName = name;
    setMaximisedTileId({});
    publishWorkspace();
    emit notification(S("success"), S("Layout applied"), name + S(" · not saved until you run Save layout"));
}

bool DemoBackend::invokeCommand(const QString& rawId, const QVariantMap& rawArgs) {
    QString id = rawId;
    QVariantMap args = rawArgs;
    if (id.startsWith(S("layout.template.apply:"))) {
        const QString t = id.section(QLatin1Char(':'), 1);
        id = S("layout.template.apply");
        if (t == S("66-34")) args = {{S("name"), S("66 / 34")}, {S("columns"), QVariantList{66, 34}}};
        else if (t == S("thirds")) args = {{S("name"), S("Thirds")}, {S("columns"), QVariantList{1, 1, 1}}};
        else args = {{S("name"), S("25 / 50 / 25")}, {S("columns"), QVariantList{25, 50, 25}}};
    }
    rws::log::debug("shell.demo", "command", {{"id", id.toStdString()}});
    if (shielded() && id != S("security.shield.toggle") && id != S("security.shield.off"))
        return unsupported(S("Shielded"), S("Unlock the controller before running commands"));
    if (m_unsupported.contains(id)) return unsupported(S("Not available"), m_unsupported.value(id));

    Endpoint* target = args.contains(S("endpointId")) ? ep(args.value(S("endpointId")).toString()) : focusedEp();
    auto needTarget = [&]() { return target ? true : unsupported(S("No target"), S("Focus an endpoint first")); };

    if (id == S("focus.slot")) {
        const int slot = args.value(S("slot")).toInt();
        for (const Endpoint& e : m_eps)
            if (e.slot == slot) return focusEndpoint(e.id);
        return unsupported(S("Empty slot"), S("No endpoint is assigned to slot %1").arg(slot));
    }
    if (id == S("focus.endpoint")) return target ? focusEndpoint(target->id) : false;
    if (id == S("focus.tile")) { focusTile(args.value(S("tileId")).toString()); return true; }
    if (id == S("focus.direction")) return focusDirection(args.value(S("direction")).toString(), false);
    if (id == S("tile.swap")) return focusDirection(args.value(S("direction")).toString(), true);
    if (id == S("focus.previous")) {
        if (ws().previous.isEmpty()) return false;
        focusTile(QString(ws().previous));
        return true;
    }
    if (id == S("focus.cycleRecent")) {
        const auto& t = ws().tiles;
        if (t.isEmpty()) return false;
        int i = 0;
        for (int k = 0; k < t.size(); ++k) if (t[k].id == ws().focused) i = k + 1;
        focusTile(t[i % t.size()].id);
        return true;
    }
    if (id == S("focus.clear")) { focusTile({}); setMaximisedTileId({}); return true; }
    if (id == S("input.escape")) { if (!ws().focused.isEmpty()) releaseAllInput(ws().focused); return true; }
    if (id == S("tile.maximise.toggle")) {
        // Temporary geometry (§11.2): the saved tile rects are not touched.
        if (!maximisedTileId().isEmpty()) setMaximisedTileId({});
        else if (!ws().focused.isEmpty()) setMaximisedTileId(ws().focused);
        else return unsupported(S("No target"), S("Focus a tile to maximise it"));
        return true;
    }
    if (id == S("tile.fit.cycle")) {
        static const QStringList modes{S("contain"), S("cover"), S("oneToOne"), S("stretch")};
        for (TileDef& t : ws().tiles)
            if (t.id == ws().focused) {
                t.fit = modes[(modes.indexOf(t.fit) + 1) % modes.size()];
                publishWorkspace();
                emit notification(S("info"), S("Fit mode"), t.fit == S("oneToOne") ? S("1:1 pixels") : t.fit.left(1).toUpper() + t.fit.mid(1));
                return true;
            }
        return unsupported(S("No target"), S("Focus a tile first"));
    }
    if (id == S("workspace.activate")) {
        int idx = -1;
        for (int i = 0; i < m_ws.size(); ++i)
            if (m_ws[i].id == args.value(S("id")).toString() || (args.contains(S("slot")) && m_ws[i].slot == args.value(S("slot")).toInt())) idx = i;
        if (idx < 0) return unsupported(S("Empty slot"), S("No workspace in that slot"));
        activateWorkspace(idx);
        return true;
    }
    if (id == S("layout.template.apply")) { applyTemplate(args.value(S("columns")).toList(), args.value(S("name")).toString()); return true; }
    if (id == S("layout.save")) { emit notification(S("success"), S("Layout saved"), ws().name + S(" (demo: kept in memory only)")); return true; }
    if (id == S("endpoint.wake")) {
        if (!needTarget()) return false;
        if (!target->canWake) return unsupported(S("Wake unavailable"), S("No MAC address or relay configured for ") + target->name);
        if (target->state != S("Sleeping") && target->state != S("Offline")) return unsupported(S("Already awake"), target->name + S(" is ") + target->state.toLower());
        const QString tid = target->id;
        setState(*target, S("Waking"), S("cached"), S("Magic packet sent · waiting for the host to answer"));
        QTimer::singleShot(2500, this, [this, tid] { if (auto* e = ep(tid); e && e->state == S("Waking")) setState(*e, S("Connecting"), S("cached"), S("Negotiating session")); });
        QTimer::singleShot(4000, this, [this, tid] { if (auto* e = ep(tid); e && e->state == S("Connecting")) { setState(*e, S("Live"), S("live")); emit notification(S("success"), e->name, S("Awake and connected")); } });
        return true;
    }
    if (id == S("endpoint.connect")) {
        if (!needTarget()) return false;
        if (target->state == S("Identity changed"))
            return unsupported(S("Identity changed"), S("Review the new server identity in the inspector before connecting. Nothing was sent."));
        if (target->state == S("Live")) return unsupported(S("Already connected"), target->name + S(" is live"));
        if (target->state == S("Sleeping")) return unsupported(S("Endpoint is asleep"), S("Wake it first (<Leader> W)"));
        const QString tid = target->id;
        setState(*target, S("Connecting"), S("stale"), S("Negotiating session"));
        QTimer::singleShot(1800, this, [this, tid] { if (auto* e = ep(tid); e && e->state == S("Connecting")) setState(*e, S("Live"), S("live")); });
        return true;
    }
    if (id == S("endpoint.disconnect")) {
        if (!needTarget()) return false;
        if (target->state != S("Live") && target->state != S("Reconnecting") && target->state != S("Connecting")) return unsupported(S("Not connected"), target->name + S(" has no transport to close"));
        target->frameAgeSec = 0;
        setState(*target, S("Offline"), S("cached"), S("Transport closed by you · remote session keeps running"));
        return true;
    }
    if (id == S("output.suppress.toggle")) {
        if (!needTarget()) return false;
        target->suppressed = !target->suppressed;
        publishEndpoints();
        return true;
    }
    if (id == S("audio.followFocus.toggle")) { m_followFocus = !m_followFocus; publishAudio(); return true; }
    if (id == S("audio.muteAll.toggle")) { m_muted = !m_muted; publishAudio(); return true; }
    if (id == S("audio.pin.toggle")) {
        if (!m_pinnedAudio.isEmpty()) m_pinnedAudio.clear();
        else if (needTarget()) {
            if (target->protocol == S("VNC")) return unsupported(S("No audio"), S("Not supported by this endpoint mode: RFB carries no audio channel"));
            m_pinnedAudio = target->id;
        } else return false;
        publishAudio();
        return true;
    }
    if (id == S("clipboard.paste")) {
        if (!needTarget()) return false;
        if (target->state != S("Live")) return unsupported(S("Cannot paste"), target->name + S(" is not live"));
        const Endpoint* origin = ep(S("ep-forge"));
        if (target->trustZone != origin->trustZone) {
            setClipboardOffer({{S("active"), true}, {S("id"), S("offer-%1").arg(++m_requestCounter)}, {S("originName"), origin->name}, {S("originZone"), origin->trustZone},
                               {S("targetName"), target->name}, {S("targetZone"), target->trustZone}, {S("kind"), S("Text")}, {S("sizeLabel"), S("412 characters")}});
        } else {
            emit notification(S("info"), S("Pasted"), S("Text from ") + origin->name + S(" → ") + target->name);
        }
        return true;
    }
    if (id == S("clipboard.offer.accept") || id == S("clipboard.offer.reject")) {
        const QVariantMap o = clipboardOffer();
        if (!o.value(S("active")).toBool()) return false;
        setClipboardOffer({});
        emit notification(id.endsWith(S("accept")) ? S("success") : S("info"), id.endsWith(S("accept")) ? S("Clipboard transferred") : S("Clipboard transfer blocked"),
                          o.value(S("originName")).toString() + S(" → ") + o.value(S("targetName")).toString());
        return true;
    }
    if (id == S("security.shield.toggle") || id == S("security.shield.on") || id == S("security.shield.off")) {
        const bool on = id.endsWith(S("on")) ? true : id.endsWith(S("off")) ? false : !shielded();
        if (on) for (const TileDef& t : ws().tiles) releaseAllInput(t.id);
        setShielded(on);
        return true;
    }
    if (id == S("view.seamless.toggle")) {
        setSeamless(!seamless());
        emit notification(S("info"), seamless() ? S("Seamless windows on") : S("Seamless windows off"),
                          seamless() ? S("Remote application windows are shown as local windows in their host colour") : S("Back to workspace tiles"));
        return true;
    }
    if (id == S("projection.publish")) {
        if (!target) return false;
        const QString did = args.value(S("desktopId")).toString();
        for (int i = 0; i < target->desktops.size(); ++i) {
            QVariantMap d = target->desktops[i].toMap();
            if (d.value(S("id")).toString() != did) continue;
            const QString mode = d.value(S("mode")).toString();
            if (mode == S("Unsupported") || mode == S("Permission required"))
                return unsupported(S("Cannot publish"), d.value(S("name")).toString() + S(": ") + mode + (d.value(S("note")).toString().isEmpty() ? QString() : S(" — ") + d.value(S("note")).toString()));
            if (mode == S("Active-only") && !args.value(S("confirmed")).toBool())
                return unsupported(S("Confirmation required"), S("Publishing an active-only desktop changes what the endpoint's local console shows. Confirm in the inspector."));
            d[S("published")] = true;
            target->desktops[i] = d;
            m_projectionRows.push_back(QVariantMap{{S("id"), S("proj-") + did}, {S("endpointId"), target->id}, {S("endpointName"), target->name},
                                                   {S("name"), target->name + S(" / ") + d.value(S("name")).toString()}, {S("mode"), mode}, {S("state"), S("Published (demo: no surface)")}});
            publishProjections();
            publishEndpoints();
            return true;
        }
        return false;
    }
    if (id == S("projection.stop")) {
        const QString pid = args.value(S("id")).toString();
        for (int i = 0; i < m_projectionRows.size(); ++i)
            if (m_projectionRows[i].toMap().value(S("id")).toString() == pid) {
                const QString epId = m_projectionRows[i].toMap().value(S("endpointId")).toString();
                m_projectionRows.removeAt(i);
                if (Endpoint* e = ep(epId))
                    for (int k = 0; k < e->desktops.size(); ++k) {
                        QVariantMap d = e->desktops[k].toMap();
                        if (S("proj-") + d.value(S("id")).toString() == pid) { d[S("published")] = false; e->desktops[k] = d; }
                    }
                publishProjections();
                publishEndpoints();
                return true;
            }
        return false;
    }
    return unsupported(S("Unknown command"), id);
}

void DemoBackend::sendKey(const QString& target, int, quint32, int, bool, quint32) {
    ++m_keyEvents;  // contents intentionally not recorded
    m_lastTarget = target;
}

void DemoBackend::sendPointer(const QString& target, int, double x, double y, int, int, double, double) {
    ++m_pointerEvents;
    m_lastPointer = QPointF(x, y);
    m_lastTarget = target;
    QString epId;
    if (target.startsWith(S("window:"))) {
        if (Win* w = win(target.mid(7))) epId = w->endpointId;
    } else {
        for (const TileDef& t : ws().tiles)
            if (t.id == target) epId = t.endpointId;
    }
    if (Endpoint* e = ep(epId); e && e->source && e->state == S("Live")) e->source->setCursorPosition(static_cast<int>(x), static_cast<int>(y));
}

void DemoBackend::releaseAllInput(const QString&) { ++m_releaseAll; }

QString DemoBackend::addEndpoint(const QVariantMap& spec) {
    const QString name = spec.value(S("name")).toString().trimmed().left(64);
    const QString host = spec.value(S("host")).toString().trimmed();
    const QString proto = spec.value(S("protocol")).toString();
    const int port = spec.value(S("port")).toInt();
    static const QRegularExpression hostRe(S("^[A-Za-z0-9_.:\\-\\[\\]]{1,253}$"));
    static const QRegularExpression macRe(S("^([0-9A-Fa-f]{2}[:-]){5}[0-9A-Fa-f]{2}$"));
    const QString mac = spec.value(S("wolMac")).toString().trimmed();
    QString problem;
    if (name.isEmpty()) problem = S("Name is required");
    else if (!hostRe.match(host).hasMatch()) problem = S("Host must be a DNS name or IP address");
    else if (proto != S("RDP") && proto != S("VNC")) problem = S("Protocol must be RDP or VNC");
    else if (port < 1 || port > 65535) problem = S("Port must be 1–65535");
    else if (!mac.isEmpty() && !macRe.match(mac).hasMatch()) problem = S("Wake-on-LAN MAC must look like 00:11:22:33:44:55");
    if (!problem.isEmpty()) {
        emit notification(S("error"), S("Cannot add endpoint"), problem);
        return {};
    }
    Endpoint e;
    e.id = S("ep-user-%1").arg(++m_requestCounter);
    e.name = name;
    e.alias = name.toLower().remove(QLatin1Char(' '));
    e.os = spec.value(S("os"), S("linux")).toString();
    e.protocol = proto;
    e.sessionMode = spec.value(S("sessionMode")).toString() == S("console") ? S("console") : S("session");
    e.state = S("Authentication required");
    e.freshness = S("none");
    e.detail = S("Waiting for credential");
    e.trustZone = spec.value(S("trustZone"), S("work")).toString();
    static const QStringList palette{S("#4DD0E1"), S("#AED581"), S("#9FA8DA"), S("#F48FB1")};
    e.colour = palette[m_requestCounter % palette.size()];
    e.address = host + QLatin1Char(':') + QString::number(port);
    e.canWake = !mac.isEmpty();
    e.size = QSize(1920, 1080);
    const QString requestId = S("secret-req-") + e.id;
    m_pendingSecrets.insert(requestId);
    m_eps.push_back(e);
    publishEndpoints();
    emit notification(S("success"), S("Endpoint added"), name + S(" · demo backend will not actually connect"));
    return requestId;
}

void DemoBackend::submitSecret(const QString& requestId, const QString& secret) {
    // Demo: the secret is dropped immediately. CoreBackend hands it to the vault over IPC and wipes its copy.
    if (!m_pendingSecrets.remove(requestId)) return;
    const QString epId = requestId.mid(11);
    if (Endpoint* e = ep(epId)) {
        e->state = S("Offline");
        e->detail = secret.isEmpty() ? S("No credential stored · demo endpoint") : S("Credential accepted and discarded · demo endpoint");
        publishEndpoints();
    }
}

void DemoBackend::windowMoveRequested(const QString& id, int x, int y) {
    if (Win* w = win(id)) { w->local.moveTo(x, y); publishWindows(); }
}
void DemoBackend::windowResizeRequested(const QString& id, int width, int height) {
    if (Win* w = win(id)) { w->local.setSize(QSize(qBound(160, width, 8192), qBound(120, height, 8192))); publishWindows(); }
}
void DemoBackend::windowCloseRequested(const QString& id) {
    for (int i = 0; i < m_wins.size(); ++i)
        if (m_wins[i].id == id) {
            emit notification(S("info"), S("Close requested"), m_wins[i].title);
            m_wins.removeAt(i);
            publishWindows();
            return;
        }
}
void DemoBackend::windowActivateRequested(const QString& id) { m_lastTarget = S("window:") + id; }

void DemoBackend::tickAnimation() {
    if (shielded()) return;
    for (Endpoint& e : m_eps)
        if (e.source && e.state == S("Live") && !e.suppressed) e.source->advance();
}

void DemoBackend::tickSecond() {
    ++m_seconds;
    bool changed = false;
    for (Endpoint& e : m_eps) {
        if (e.state == S("Reconnecting") || e.state == S("Offline") || e.state == S("Sleeping")) {
            ++e.frameAgeSec;
            changed = changed || e.frameAgeSec < 3600;
        } else if (e.state == S("Live") && m_seconds % 3 == 0) {
            const int base = e.id == S("ep-proddb") ? 38 : e.protocol == S("VNC") ? 14 : 4;
            const int next = base + (m_seconds * 7 + e.slot * 3) % 5;
            changed = changed || next != e.latencyMs;
            e.latencyMs = next;
        }
    }
    if (changed) publishEndpoints();
    // A window that appears and closes on its own (remote-initiated lifecycle).
    if (m_seconds % 8 == 3 && !win(S("w-win-browser"))) {
        if (Endpoint* e = ep(S("ep-winbox")); e && e->source)
            for (const auto& w : e->source->windows())
                if (w.id == S("browser")) {
                    m_wins.push_back({S("w-win-browser"), e->id, w.id, w.title, w.app, w.rect, QRect(1660, 120, 620, 360)});
                    publishWindows();
                }
    } else if (m_seconds % 8 == 0 && win(S("w-win-browser"))) {
        for (int i = 0; i < m_wins.size(); ++i)
            if (m_wins[i].id == S("w-win-browser")) m_wins.removeAt(i);
        publishWindows();
    }
}
