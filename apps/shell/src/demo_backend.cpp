#include "demo_backend.h"

#include <QColor>
#include <QRegularExpression>
#include <QSet>
#include <cmath>

#include "remotewm/base/log.h"
#include "remotewm/input/keymap.h"
#include "remotewm/layout/zones.h"
#include "remotewm/render/frame_source_registry.h"

namespace L = remotewm::layout;
using remotewm::render::FrameSourceRegistry;
using remotewm::render::TestPatternFrameSource;
using remotewm::shell::idFrom;
using remotewm::shell::idString;

namespace {
QString S(const char* s) {
    return QString::fromUtf8(s);
}
QVariantMap cap(const char* key, const char* label, bool ok, const char* reason = "") {
    return {{S("key"), S(key)}, {S("label"), S(label)}, {S("supported"), ok}, {S("reason"), S(reason)}};
}
QVariantMap vd(const char* id, const char* name, const char* mode, const char* note = "") {
    return {{S("id"), S(id)},
            {S("name"), S(name)},
            {S("mode"), S(mode)},
            {S("published"), false},
            {S("note"), S(note)},
            {S("provenance"), S("demo provider · synthetic data")},
            {S("consoleImpact"), S(mode) == S("Active-only")},
            {S("projectionId"), QString()},
            {S("projectionState"), QString()}};
}
const char* kModeReason = "Not supported by this endpoint mode";
std::string cap1(std::string s) {
    if (!s.empty() && s[0] >= 'a' && s[0] <= 'z')
        s[0] = static_cast<char>(s[0] - 'a' + 'A');
    return s;
}
}  // namespace

QString DemoBackend::endpointId(const QString& alias) {
    return idString(L::deterministicUuid("remotewm-demo-endpoint:" + alias.toStdString()));
}

DemoBackend::DemoBackend(const L::Topology& desk, QObject* parent) : ShellBackend(parent) {
    setCoreState(S("demo"));
    auto mk = [](const char* name, const char* alias, const char* os, const char* proto, const char* mode,
                 const char* state, const char* fresh, const char* zone, const char* colour, int slot, QSize size,
                 const char* addr) {
        Endpoint e;
        e.id = endpointId(S(alias));
        e.name = S(name);
        e.alias = S(alias);
        e.os = S(os);
        e.protocol = S(proto);
        e.sessionMode = S(mode);
        e.state = S(state);
        e.freshness = S(fresh);
        e.trustZone = S(zone);
        e.colour = S(colour);
        e.slot = slot;
        e.size = size;
        e.address = S(addr);
        return e;
    };
    Endpoint forge = mk("Main Linux", "forge", "linux", "RDP", "session", "Live", "live", "work", "#4FC3F7", 1,
                        {2240, 1400}, "forge.lan:3389");
    forge.latencyMs = 3;
    forge.desktops = {vd("vd-forge-main", "Main", "Independent"),
                      vd("vd-forge-build", "Build", "Independent", "Separate xrdp session; console unaffected")};
    Endpoint win = mk("Windows Workstation", "winbox", "windows", "RDP", "session", "Live", "live", "work", "#B388FF",
                      2, {1600, 1200}, "winbox.lan:3389");
    win.latencyMs = 6;
    win.canWake = true;
    win.desktops = {vd("vd-win-1", "Desktop 1", "Active-only", "Switching changes what the local console shows"),
                    vd("vd-win-build", "Build", "Dedicated virtual output"),
                    vd("vd-win-3", "Desktop 3", "Permission required", "Companion needs approval on the endpoint")};
    Endpoint mac = mk("Mac Build", "macmini", "macos", "VNC", "console", "Live", "live", "work", "#FFB74D", 3,
                      {1728, 1117}, "macmini.lan:5900");
    mac.latencyMs = 14;
    mac.desktops = {vd("vd-mac-1", "Space 1", "Active-only", "Screen Sharing mirrors the active Space"),
                    vd("vd-mac-2", "Space 2", "Unsupported", "macOS exposes no independent Space capture")};
    Endpoint gpu = mk("GPU Host", "tensor", "linux", "VNC", "console", "Sleeping", "cached", "work", "#81C784", 4,
                      {1920, 1080}, "tensor.lan:5900");
    gpu.canWake = true;
    gpu.detail = S("Last seen 02:14 · Wake-on-LAN armed");
    gpu.frameAgeSec = 6 * 3600 + 420;
    Endpoint xps = mk("Laptop", "xps", "windows", "RDP", "session", "Reconnecting", "stale", "personal", "#F06292", 5,
                      {1920, 1200}, "xps.tail.example:3389");
    xps.detail = S("Attempt 3 · network unreachable");
    xps.frameAgeSec = 47;
    Endpoint prod = mk("prod-db-01", "proddb", "linux", "RDP", "session", "Live", "live", "production", "#FF8A65", 6,
                       {1920, 1080}, "10.20.0.11:3389");
    prod.latencyMs = 38;
    Endpoint bastion = mk("prod-bastion", "bastion", "linux", "VNC", "console", "Identity changed", "blocked",
                          "production", "#FFD54F", 7, {1600, 900}, "10.20.0.2:5901");
    bastion.detail = S("Server key fingerprint differs from the pinned identity. No pixels or input are exchanged.");
    int v = 0;
    for (Endpoint* e : {&forge, &win, &mac, &gpu, &xps, &prod, &bastion})
        addDemoEndpoint(*e, v++);

    buildWorkspaces(desk);

    // Seamless-window demo: crops of the test-pattern windows from three hosts.
    quint64 number = 100;
    auto addWin = [&](const char* id, const char* alias, const char* srcWin, QRect hint) {
        Endpoint* e = ep(S(alias));
        if (!e || !e->source)
            return;
        for (const auto& w : e->source->windows())
            if (w.id == S(srcWin))
                m_wins.push_back({S(id), e->id, w.id, w.title, w.app, S("normal"), ++number, w.rect, hint});
    };
    addWin("w-forge-editor", "forge", "editor", QRect(70, 110, 860, 620));
    addWin("w-forge-term", "forge", "terminal", QRect(980, 90, 640, 380));
    addWin("w-mac-browser", "macmini", "browser", QRect(1500, 520, 700, 400));
    addWin("w-win-shell", "winbox", "terminal", QRect(1020, 520, 440, 400));

    m_unsupported = {{S("clipboard.history"), S("Clipboard provenance history needs remotewm-core")},
                     {S("clipboard.clear"), S("The demo backend holds no clipboard")},
                     {S("projection.inspect"), S("Open the endpoint inspector to publish projections")}};
    publishEndpoints();
    publishWorkspaces();
    publishWindows();
    publishAudio();
    m_projections.sync(m_projectionRows);

    connect(&m_anim, &QTimer::timeout, this, &DemoBackend::tickAnimation);
    m_anim.start(100);
    connect(&m_second, &QTimer::timeout, this, &DemoBackend::tickSecond);
    m_second.start(1000);
}

DemoBackend::~DemoBackend() {
    if (auto* reg = FrameSourceRegistry::instance()) {
        for (const Endpoint& e : m_eps)
            reg->remove(S("surface:") + e.id);
        for (const DeskWin& w : m_desk)
            reg->remove(S("surface:demo-win-") + w.id);
    }
}

void DemoBackend::addDemoEndpoint(Endpoint e, int variant) {
    if (e.freshness != S("blocked") && e.freshness != S("none")) {
        e.source = std::make_shared<TestPatternFrameSource>(
            TestPatternFrameSource::Config{e.name, e.os, QColor(e.colour), e.size, variant});
        FrameSourceRegistry::instance()->add(S("surface:") + e.id, e.source);
    }
    m_eps.push_back(std::move(e));
}

// Three saved workspaces. With a multi-display desk they are bound to that topology (their home profile) and use
// every display; otherwise they have no home and simply fill whatever primary display exists.
void DemoBackend::buildWorkspaces(const L::Topology& desk) {
    L::TopologyProfile profile;
    std::string primary;  // "" = resolved by the shell (primary display of the current topology)
    std::vector<std::string> others;
    double aspect = 21.0 / 9.0;
    const bool bound = desk.displays.size() > 1;
    if (!desk.displays.empty()) {
        profile = L::deriveProfile(desk);
        const int pi = desk.primaryIndex();
        // The derived profile lists the same displays; pair them by connector (anonymous displays have no EDID to
        // score).
        for (const auto& pd : profile.displays) {
            if (pi >= 0 && pd.saved.connector == desk.displays[static_cast<std::size_t>(pi)].connector &&
                primary.empty())
                primary = pd.alias;
            else
                others.push_back(pd.alias);
        }
        const auto& d = desk.displays[static_cast<std::size_t>(std::max(0, pi))].logical;
        aspect = d.h > 0 ? d.w / d.h : aspect;
        if (bound)
            setTopologyProfiles({profile});
        else
            primary.clear();
    }
    const bool ultrawide = aspect >= 2.3;
    auto make = [&](const char* name, int slot, const char* trust, const char* banner,
                    const std::vector<L::Zone>& mainZones, const QStringList& mainEps, const QStringList& sideEps) {
        WorkspaceInfo info;
        L::WorkspaceLayout& w = info.layout;
        w.id = remotewm::WorkspaceId{L::deterministicUuid(std::string("remotewm-demo-workspace:") + name)};
        w.name = name;
        w.directSlot = slot;
        w.policy.layoutLocked = false;
        if (bound)
            w.preferredTopology = profile.id;
        info.trustZone = S(trust);
        info.protectedZone = info.trustZone == S("production");
        info.bannerText = S(banner);
        auto place = [&](const L::Zone& z, const QString& alias) {
            Endpoint* e = ep(alias);
            if (!e)
                return;
            L::TilePlacement t;
            t.endpoint = idFrom<remotewm::EndpointId>(e->id);
            t.endpointAlias = e->alias.toStdString();
            t.zone = z.name;
            t.slot = e->slot;
            w.tiles.push_back(std::move(t));
        };
        for (std::size_t i = 0; i < mainZones.size(); ++i) {
            L::Zone z = mainZones[i];
            z.display = primary;
            w.zones.push_back(z);
            if (static_cast<int>(i) < mainEps.size())
                place(z, mainEps[static_cast<int>(i)]);
        }
        for (std::size_t i = 0; i < others.size() && static_cast<int>(i) < sideEps.size(); ++i) {
            L::Zone z;
            z.display = others[i];
            z.name = cap1(others[i]) + "/Full";
            w.zones.push_back(z);
            place(z, sideEps[static_cast<int>(i)]);
        }
        if (!w.tiles.empty())
            w.policy.focusOnActivate = w.tiles.front().endpointAlias;
        for (auto& z : w.zones)
            z.id = remotewm::ZoneId{L::deterministicUuid("zone:" + w.id.toString() + ":" + z.display + ":" + z.name)};
        for (auto& t : w.tiles) {
            t.id = remotewm::TileId{L::deterministicUuid("tile:" + w.id.toString() + ":" + t.endpoint.toString())};
            for (const auto& z : w.zones)
                if (z.name == t.zone)
                    t.zoneId = z.id;
        }
        m_ws.push_back(std::move(info));
    };
    auto tpl = [&](const char* name) {
        auto z = L::makeTemplate(name, primary, aspect, "Main/");
        return z ? *z : std::vector<L::Zone>{};
    };
    auto zone = [](const char* name, double x, double y, double w, double h) {
        L::Zone z;
        z.name = name;
        z.rect = {x, y, w, h};
        return z;
    };
    make("Code", 1, "work", "", tpl(ultrawide ? "66/34" : "50/50"), {S("forge"), S("winbox")},
         {S("macmini"), S("tensor")});
    make("Cross-platform QA", 2, "work", "", tpl(ultrawide ? "33/34/33" : "main+two-stacked-right"),
         {S("forge"), S("winbox"), S("macmini")}, {S("xps"), S("tensor")});
    make("Production Incident", 3, "production",
         "PRODUCTION · clipboard and file transfer into this zone require confirmation",
         {zone("Main/Primary", 0, 0, 0.5, 1), zone("Main/Bastion", 0.5, 0, 0.25, 1),
          zone("Main/Upper", 0.75, 0, 0.25, 0.5), zone("Main/Lower", 0.75, 0.5, 0.25, 0.5)},
         {S("proddb"), S("bastion"), S("tensor"), S("xps")}, {S("forge"), S("winbox")});
    m_active = idString(m_ws.front().layout.id);
}

DemoBackend::Endpoint* DemoBackend::ep(const QString& idOrAlias) {
    for (Endpoint& e : m_eps)
        if (e.id == idOrAlias || e.alias == idOrAlias)
            return &e;
    return nullptr;
}
QString DemoBackend::sessionId(const Endpoint& e) const {
    // A session exists whenever the endpoint has (or had) a transport; it accepts input only while live.
    if (e.state == S("Sleeping") || e.state == S("Offline") || e.state == S("Authentication required"))
        return {};
    return idString(L::deterministicUuid("remotewm-demo-session:" + e.alias.toStdString()));
}
DemoBackend::Endpoint* DemoBackend::epForSession(const QString& sid) {
    for (Endpoint& e : m_eps)
        if (!sid.isEmpty() && sessionId(e) == sid)
            return &e;
    return nullptr;
}
DemoBackend::Win* DemoBackend::win(const QString& id) {
    for (Win& w : m_wins)
        if (w.id == id)
            return &w;
    return nullptr;
}

QVariantMap DemoBackend::endpointRow(const Endpoint& e) const {
    const bool vnc = e.protocol == S("VNC");
    const bool console = e.sessionMode == S("console");
    QVariantList caps{
        cap("input", "Keyboard and pointer", true),
        cap("clipboard.text", "Text clipboard", true),
        cap("display.resize", "Dynamic remote resolution", !console,
            "Not supported by this endpoint mode: a console mirror shows the physical display at its own resolution"),
        cap("audio.out", "Remote audio playback", !vnc,
            "Not supported by this endpoint mode: RFB carries no audio channel"),
        cap("session.persist", "Session survives disconnect", !console,
            "Not supported by this endpoint mode: a console mirror follows the physical console"),
        cap("clipboard.files", "File transfer", false, vnc ? kModeReason : "Not implemented yet (P1)"),
        cap("power.wake", "Wake-on-LAN", e.canWake, "No MAC address or relay configured for this endpoint"),
        cap("projection", "Virtual desktop projection", !e.desktops.isEmpty(),
            "Not supported by this endpoint mode: no companion or native adapter reports desktops"),
        cap("pointer.relative", "Relative pointer capture", !vnc, kModeReason),
    };
    const QString health = e.latencyMs < 0    ? S("unknown")
                           : e.latencyMs < 20 ? S("good")
                           : e.latencyMs < 60 ? S("degraded")
                                              : S("bad");
    const QString fresh = e.suppressed && e.freshness == S("live") ? S("suppressed") : e.freshness;
    return {
        {S("id"), e.id},
        {S("kind"), S("endpoint")},
        {S("desktopsStatus"), QVariantMap{{S("queried"), true}, {S("provider"), S("demo")}, {S("observed"), S("now")}}},
        {S("audioSupport"), vnc ? S("unsupported") : S("protocol_audio")},
        {S("audioAction"), vnc                                           ? S("unavailable")
                           : (m_muted || sessionId(e) != m_focusSession) ? S("mute")
                                                                         : S("play")},
        {S("audioReason"), vnc                              ? S("unsupported")
                           : m_muted                        ? S("mute_all")
                           : sessionId(e) == m_focusSession ? S("focused")
                                                            : S("background")},
        {S("audioPinned"), m_pinnedAudio == e.id},
        {S("audioDetail"), vnc ? S("Audio unavailable in this connection mode.") : QString()},
        {S("name"), e.name},
        {S("alias"), e.alias},
        {S("os"), e.os},
        {S("protocol"), e.protocol},
        {S("sessionMode"), e.sessionMode},
        {S("sessionModeLabel"), console ? S("Console mirror") : S("Session")},
        {S("state"), e.suppressed && e.state == S("Live") ? S("Output paused") : e.state},
        {S("stateDetail"), e.detail},
        {S("freshness"), fresh},
        {S("acceptsInput"), e.state == S("Live") && !shielded()},
        {S("trustZone"), e.trustZone},
        {S("protectedZone"), e.trustZone == S("production")},
        {S("slot"), e.slot},
        {S("colour"), e.colour},
        {S("latencyMs"), e.latencyMs},
        {S("health"), health},
        {S("frameAgeSec"), e.frameAgeSec},
        {S("address"), e.address},
        {S("surfaceId"), e.source ? S("surface:") + e.id : QString()},
        {S("sessionId"), sessionId(e)},
        {S("inputEnabled"), !sessionId(e).isEmpty()},
        {S("windowInput"), true},
        {S("relativePointer"), !vnc},
        {S("dynamicResolution"), !console},
        {S("identityState"), QString()},
        {S("canWake"), e.canWake},
        {S("capabilities"), caps},
        {S("virtualDesktops"), e.desktops},
        {S("remoteWidth"), e.size.width()},
        {S("remoteHeight"), e.size.height()},
        // ADR 0011: the three demo hosts with seamless windows run remotewm-host; the rest are agentless.
        {S("tier"), seamlessHost(e.alias) ? S("remotewm_host")
                    : vnc                 ? S("agentless_vnc")
                                          : S("agentless_rdp")},
        {S("tierLabel"), seamlessHost(e.alias) ? S("RemoteWM Host")
                         : vnc                 ? S("Agentless (VNC)")
                                               : S("Agentless (RDP)")},
        {S("seamlessSource"), seamlessHost(e.alias) ? S("agent") : QString()}};
}

bool DemoBackend::seamlessHost(const QString& alias) {
    return alias == S("forge") || alias == S("winbox") || alias == S("macmini");
}

void DemoBackend::publishEndpoints() {
    QVariantList rows;
    for (const Endpoint& e : m_eps)
        rows.push_back(endpointRow(e));
    syncEndpoints(rows);
}

void DemoBackend::publishWorkspaces() {
    setWorkspaces(m_ws, m_active);
}

void DemoBackend::publishWindows() {
    if (m_desktopDemo) {
        publishDeskWindows();
        return;
    }
    QVariantList rows;
    for (const Win& w : m_wins) {
        const Endpoint* e = ep(w.endpointId);
        rows.push_back(QVariantMap{{S("id"), w.id},
                                   {S("endpointId"), w.endpointId},
                                   {S("sessionId"), e ? sessionId(*e) : QString()},
                                   {S("windowId"), w.number},
                                   {S("title"), w.title},
                                   {S("app"), w.app},
                                   {S("state"), w.state},
                                   {S("pixelSource"), S("crop")},
                                   {S("surfaceId"), S("surface:") + w.endpointId},
                                   {S("sx"), w.src.x()},
                                   {S("sy"), w.src.y()},
                                   {S("sw"), w.src.width()},
                                   {S("sh"), w.src.height()},
                                   {S("rx"), w.src.x()},
                                   {S("ry"), w.src.y()},
                                   {S("rw"), w.src.width()},
                                   {S("rh"), w.src.height()},
                                   {S("hintX"), w.hint.x()},
                                   {S("hintY"), w.hint.y()},
                                   {S("hintW"), w.hint.width()},
                                   {S("hintH"), w.hint.height()}});
    }
    syncRemoteWindows(rows);
}

void DemoBackend::publishAudio() {
    Endpoint* src =
        m_pinnedAudio.isEmpty() ? (m_followFocus ? epForSession(m_focusSession) : nullptr) : ep(m_pinnedAudio);
    const bool capable = src && src->protocol != S("VNC") && src->state == S("Live");
    setAudio({{S("followFocus"), m_followFocus},
              {S("pinnedEndpointId"), m_pinnedAudio},
              {S("mutedAll"), m_muted},
              {S("sourceEndpointId"), capable ? src->id : QString()},
              {S("sourceName"), capable ? src->name : QString()}});
}

bool DemoBackend::unsupported(const QString& title, const QString& reason) {
    emit notification(S("warn"), title, reason);
    return false;
}

void DemoBackend::setState(Endpoint& e, const QString& state, const QString& freshness, const QString& detail) {
    e.state = state;
    e.freshness = freshness;
    e.detail = detail;
    if (state == S("Live")) {
        e.frameAgeSec = 0;
        if (e.latencyMs < 0)
            e.latencyMs = 9;
    } else
        e.latencyMs = -1;
    publishEndpoints();
    publishWindows();
    publishAudio();
}

void DemoBackend::saveWorkspace(const L::WorkspaceLayout& layout, bool activate) {
    bool found = false;
    for (WorkspaceInfo& w : m_ws)
        if (w.layout.id == layout.id) {
            w.layout = layout;
            found = true;
        }
    if (!found) {
        WorkspaceInfo info;
        info.layout = layout;
        m_ws.push_back(std::move(info));
    }
    if (activate)
        m_active = idString(layout.id);
    publishWorkspaces();
}

void DemoBackend::saveTopologyProfile(const L::TopologyProfile& profile) {
    std::vector<L::TopologyProfile> all = m_profiles;
    bool found = false;
    for (auto& p : all)
        if (p.id == profile.id) {
            p = profile;
            found = true;
        }
    if (!found)
        all.push_back(profile);
    setTopologyProfiles(std::move(all));
}

bool DemoBackend::setWorkspaceProtected(const QString& workspaceId, bool protect) {
    for (WorkspaceInfo& w : m_ws)
        if (idString(w.layout.id) == workspaceId) {
            w.layoutProtected = protect;
            publishWorkspaces();
            emit notification(S("info"), protect ? S("Workspace locked") : S("Workspace unlocked"),
                              QString::fromStdString(w.layout.name));
            return true;
        }
    return false;
}

void DemoBackend::reportFocus(const FocusReport& focus) {
    m_focusSession = focus.sessionId;
    publishAudio();
}

bool DemoBackend::requestRemoteResize(const remotewm::SessionId& session, const QSize& pixels) {
    Endpoint* e = epForSession(idString(session));
    if (!e)
        return false;
    m_lastResize = pixels;
    emit notification(S("info"), S("Remote resize requested"),
                      S("%1 → %2 × %3 (demo backend: test surfaces keep their size)")
                          .arg(e->name)
                          .arg(pixels.width())
                          .arg(pixels.height()));
    return true;
}

bool DemoBackend::invokeCommand(const QString& id, const QVariantMap& args) {
    remotewm::log::debug("shell.demo", "command", {{"id", id.toStdString()}});
    if (shielded() && id != S("security.shield"))
        return unsupported(S("Shielded"), S("Unlock the controller before running commands"));
    if (m_unsupported.contains(id))
        return unsupported(S("Not available"), m_unsupported.value(id));

    Endpoint* target = ep(args.value(S("endpointId")).toString());
    auto needTarget = [&]() { return target ? true : unsupported(S("No target"), S("Focus an endpoint first")); };

    if (id == S("workspace.activate")) {
        QString next;
        for (const WorkspaceInfo& w : m_ws)
            if (idString(w.layout.id) == args.value(S("id")).toString() ||
                (args.contains(S("slot")) && w.layout.directSlot == args.value(S("slot")).toInt()))
                next = idString(w.layout.id);
        if (next.isEmpty())
            return unsupported(S("Empty slot"), S("No workspace in that slot"));
        if (next != m_active) {
            m_active = next;
            publishWorkspaces();
            publishAudio();
        }
        return true;
    }
    if (id == S("session.wake")) {
        if (!needTarget())
            return false;
        if (!target->canWake)
            return unsupported(S("Wake unavailable"), S("No MAC address or relay configured for ") + target->name);
        if (target->state != S("Sleeping") && target->state != S("Offline"))
            return unsupported(S("Already awake"), target->name + S(" is ") + target->state.toLower());
        const QString tid = target->id;
        setState(*target, S("Waking"), S("cached"), S("Magic packet sent · waiting for the host to answer"));
        QTimer::singleShot(2500, this, [this, tid] {
            if (auto* e = ep(tid); e && e->state == S("Waking"))
                setState(*e, S("Connecting"), S("cached"), S("Negotiating session"));
        });
        QTimer::singleShot(4000, this, [this, tid] {
            if (auto* e = ep(tid); e && e->state == S("Connecting")) {
                setState(*e, S("Live"), S("live"));
                emit notification(S("success"), e->name, S("Awake and connected"));
            }
        });
        return true;
    }
    if (id == S("session.connect") || id == S("session.reconnect")) {
        if (!needTarget())
            return false;
        if (target->state == S("Identity changed"))
            return unsupported(
                S("Identity changed"),
                S("Review the new server identity in the inspector before connecting. Nothing was sent."));
        if (target->state == S("Live") && id == S("session.connect"))
            return unsupported(S("Already connected"), target->name + S(" is live"));
        if (target->state == S("Sleeping"))
            return unsupported(S("Endpoint is asleep"), S("Wake it first (<Leader> W)"));
        const QString tid = target->id;
        setState(*target, S("Connecting"), S("stale"), S("Negotiating session"));
        QTimer::singleShot(1800, this, [this, tid] {
            if (auto* e = ep(tid); e && e->state == S("Connecting"))
                setState(*e, S("Live"), S("live"));
        });
        return true;
    }
    if (id == S("session.disconnect")) {
        if (!needTarget())
            return false;
        if (target->state != S("Live") && target->state != S("Reconnecting") && target->state != S("Connecting"))
            return unsupported(S("Not connected"), target->name + S(" has no transport to close"));
        target->frameAgeSec = 0;
        setState(*target, S("Offline"), S("cached"), S("Transport closed by you · remote session keeps running"));
        return true;
    }
    if (id == S("session.output.toggle")) {
        if (!needTarget())
            return false;
        target->suppressed = !target->suppressed;
        publishEndpoints();
        return true;
    }
    if (id == S("audio.follow_focus")) {
        m_followFocus = !m_followFocus;
        publishAudio();
        return true;
    }
    if (id == S("audio.mute_all")) {
        m_muted = !m_muted;
        publishAudio();
        return true;
    }
    if (id == S("audio.pin.toggle")) {
        if (!m_pinnedAudio.isEmpty())
            m_pinnedAudio.clear();
        else if (needTarget()) {
            if (target->protocol == S("VNC"))
                return unsupported(S("No audio"),
                                   S("Not supported by this endpoint mode: RFB carries no audio channel"));
            m_pinnedAudio = target->id;
        } else
            return false;
        publishAudio();
        return true;
    }
    if (id == S("clipboard.paste")) {
        if (!needTarget())
            return false;
        if (target->state != S("Live"))
            return unsupported(S("Cannot paste"), target->name + S(" is not live"));
        const Endpoint* origin = ep(S("forge"));
        if (target->trustZone != origin->trustZone) {
            setClipboardOffer({{S("active"), true},
                               {S("id"), S("offer-%1").arg(++m_requestCounter)},
                               {S("originName"), origin->name},
                               {S("originZone"), origin->trustZone},
                               {S("targetName"), target->name},
                               {S("targetZone"), target->trustZone},
                               {S("kind"), S("Text")},
                               {S("sizeLabel"), S("412 characters")}});
        } else {
            emit notification(S("info"), S("Pasted"), S("Text from ") + origin->name + S(" → ") + target->name);
        }
        return true;
    }
    if (id == S("clipboard.offer.accept") || id == S("clipboard.offer.reject")) {
        const QVariantMap o = clipboardOffer();
        if (!o.value(S("active")).toBool())
            return false;
        setClipboardOffer({});
        emit notification(id.endsWith(S("accept")) ? S("success") : S("info"),
                          id.endsWith(S("accept")) ? S("Clipboard transferred") : S("Clipboard transfer blocked"),
                          o.value(S("originName")).toString() + S(" → ") + o.value(S("targetName")).toString());
        return true;
    }
    if (id == S("security.shield")) {
        setShielded(args.value(S("enabled"), !shielded()).toBool());
        publishEndpoints();  // acceptsInput follows the shield
        return true;
    }
    if (id == S("projection.publish")) {
        if (!target)
            return false;
        const QString did = args.value(S("desktopId")).toString();
        for (int i = 0; i < target->desktops.size(); ++i) {
            QVariantMap d = target->desktops[i].toMap();
            if (d.value(S("id")).toString() != did)
                continue;
            const QString mode = d.value(S("mode")).toString();
            if (mode == S("Unsupported") || mode == S("Permission required"))
                return unsupported(S("Cannot publish"), d.value(S("name")).toString() + S(": ") + mode +
                                                            (d.value(S("note")).toString().isEmpty()
                                                                 ? QString()
                                                                 : S(" — ") + d.value(S("note")).toString()));
            if (mode == S("Active-only") && !args.value(S("confirmed")).toBool())
                return unsupported(S("Confirmation required"),
                                   S("Publishing an active-only desktop changes what the endpoint's local console "
                                     "shows. Confirm in the inspector."));
            d[S("published")] = true;
            d[S("projectionId")] = S("proj-") + did;
            d[S("projectionState")] = S("Live");
            target->desktops[i] = d;
            m_projectionRows.push_back(QVariantMap{{S("id"), S("proj-") + did},
                                                   {S("endpointId"), target->id},
                                                   {S("endpointName"), target->name},
                                                   {S("name"), target->name + S(" / ") + d.value(S("name")).toString()},
                                                   {S("mode"), mode},
                                                   {S("state"), S("Published (demo: no surface)")}});
            m_projections.sync(m_projectionRows);
            publishEndpoints();
            return true;
        }
        return false;
    }
    if (id == S("projection.stop")) {
        const QString pid = args.contains(S("projectionId")) ? args.value(S("projectionId")).toString()
                                                             : args.value(S("id")).toString();
        for (int i = 0; i < m_projectionRows.size(); ++i)
            if (m_projectionRows[i].toMap().value(S("id")).toString() == pid) {
                const QString epId = m_projectionRows[i].toMap().value(S("endpointId")).toString();
                m_projectionRows.removeAt(i);
                if (Endpoint* e = ep(epId))
                    for (int k = 0; k < e->desktops.size(); ++k) {
                        QVariantMap d = e->desktops[k].toMap();
                        if (S("proj-") + d.value(S("id")).toString() == pid) {
                            d[S("published")] = false;
                            d[S("projectionId")] = QString();
                            d[S("projectionState")] = QString();
                            e->desktops[k] = d;
                        }
                    }
                m_projections.sync(m_projectionRows);
                publishEndpoints();
                return true;
            }
        return false;
    }
    return unsupported(S("Unknown command"), id);
}

void DemoBackend::sendKey(const remotewm::SessionId& session, const remotewm::input::KeyEvent& ev, quint64 windowId) {
    ++m_keyEvents;  // contents intentionally not recorded
    m_lastSession = idString(session);
    if (!m_desktopDemo || !windowId)
        return;
    // Desktop demo: the addressed window takes the remote focus for this client, and printable keys show up in
    // its (synthetic) content so that typing is visible.
    for (DeskWin& w : m_desk) {
        if (w.number != windowId)
            continue;
        m_lastKeyWindow = w.id;
        const bool refocus = w.focusClient != S("demo-self");
        w.focusClient = S("demo-self");
        if (ev.pressed && ev.unicode >= 0x20 && ev.unicode != 0x7f && w.typed.size() < 200) {
            const char32_t c = ev.unicode;
            w.typed += QString::fromUcs4(&c, 1);
            renderDeskWin(w);
        } else if (ev.pressed && ev.usage == remotewm::input::key::Backspace && !w.typed.isEmpty()) {
            w.typed.chop(1);
            renderDeskWin(w);
        }
        if (refocus)
            publishDeskWindows();
    }
}

void DemoBackend::sendPointer(const remotewm::SessionId& session, const remotewm::input::PointerEvent& ev, quint32,
                              quint64, const QString&) {
    ++m_pointerEvents;
    m_lastPointer = QPointF(ev.x, ev.y);
    m_lastSession = idString(session);
    if (Endpoint* e = epForSession(m_lastSession); e && e->source && e->state == S("Live"))
        e->source->setCursorPosition(ev.x, ev.y);
}

void DemoBackend::releaseAllInput(const remotewm::SessionId&) {
    ++m_releaseAll;
}

QString DemoBackend::addEndpoint(const QVariantMap& spec) {
    const QString name = spec.value(S("name")).toString().trimmed().left(64);
    const QString host = spec.value(S("host")).toString().trimmed();
    const QString proto = spec.value(S("protocol")).toString();
    const int port = spec.value(S("port")).toInt();
    static const QRegularExpression hostRe(S("^[A-Za-z0-9_.:\\-\\[\\]]{1,253}$"));
    static const QRegularExpression macRe(S("^([0-9A-Fa-f]{2}[:-]){5}[0-9A-Fa-f]{2}$"));
    const QString mac = spec.value(S("wolMac")).toString().trimmed();
    QString problem;
    if (name.isEmpty())
        problem = S("Name is required");
    else if (!hostRe.match(host).hasMatch())
        problem = S("Host must be a DNS name or IP address");
    else if (proto != S("RDP") && proto != S("VNC"))
        problem = S("Protocol must be RDP or VNC");
    else if (port < 1 || port > 65535)
        problem = S("Port must be 1–65535");
    else if (!mac.isEmpty() && !macRe.match(mac).hasMatch())
        problem = S("Wake-on-LAN MAC must look like 00:11:22:33:44:55");
    if (!problem.isEmpty()) {
        emit notification(S("error"), S("Cannot add endpoint"), problem);
        return {};
    }
    Endpoint e;
    e.id = endpointId(S("user-%1").arg(++m_requestCounter));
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
    if (!m_pendingSecrets.remove(requestId))
        return;
    const QString epId = requestId.mid(11);
    if (Endpoint* e = ep(epId)) {
        e->state = S("Offline");
        e->detail = secret.isEmpty() ? S("No credential stored · demo endpoint")
                                     : S("Credential accepted and discarded · demo endpoint");
        publishEndpoints();
    }
}

void DemoBackend::windowCommand(const QString& id, const QString& action, const QRect& rect) {
    if (m_desktopDemo) {
        DeskWin* d = deskWin(id);
        if (!d)
            return;
        if (action == S("close"))
            removeDeskWin(id);
        else if (action == S("focus")) {
            for (DeskWin& o : m_desk)  // one remote focus per endpoint and client
                if (o.endpointId == d->endpointId && o.focusClient == S("demo-self"))
                    o.focusClient.clear();
            d->focusClient = S("demo-self");
            d->urgent = false;
        } else if (action == S("resize") || action == S("moveResize"))
            applySize(id, S("resize"), rect.size());
        else if (action == S("maximise") || action == S("restore"))
            applySize(id, action, {});
        else
            return;
        publishDeskWindows();
        return;
    }
    Win* w = win(id);
    if (!w)
        return;
    if (action == S("close")) {
        emit notification(S("info"), S("Close requested"), w->title);
        m_wins.removeIf([&](const Win& x) { return x.id == id; });
    } else if (action == S("minimise"))
        w->state = S("minimised");
    else if (action == S("restore") || action == S("focus"))
        w->state = S("normal");
    else if (action == S("move") || action == S("resize") || action == S("moveResize")) {
        // The test pattern cannot really move its windows; say so instead of pretending.
        Q_UNUSED(rect);
        emit notification(S("warn"), S("Remote window"),
                          S("Not supported by the demo backend: test-pattern windows have fixed geometry"));
        return;
    } else
        return;
    publishWindows();
}

void DemoBackend::tickAnimation() {
    if (shielded())
        return;
    for (Endpoint& e : m_eps)
        if (e.source && e.state == S("Live") && !e.suppressed)
            e.source->advance();
}

void DemoBackend::tickSecond() {
    ++m_seconds;
    bool changed = false;
    for (Endpoint& e : m_eps) {
        if (e.state == S("Reconnecting") || e.state == S("Offline") || e.state == S("Sleeping")) {
            ++e.frameAgeSec;
            changed = changed || e.frameAgeSec < 3600;
        } else if (e.state == S("Live") && m_seconds % 3 == 0) {
            const int base = e.alias == S("proddb") ? 38 : e.protocol == S("VNC") ? 14 : 4;
            const int next = base + (m_seconds * 7 + e.slot * 3) % 5;
            changed = changed || next != e.latencyMs;
            e.latencyMs = next;
        }
    }
    if (changed)
        publishEndpoints();
    if (m_desktopDemo) {
        tickDesktop();
        return;
    }
    // A window that appears and closes on its own (remote-initiated lifecycle).
    if (m_seconds % 8 == 3 && !win(S("w-win-browser"))) {
        if (Endpoint* e = ep(S("winbox")); e && e->source)
            for (const auto& w : e->source->windows())
                if (w.id == S("browser")) {
                    m_wins.push_back({S("w-win-browser"), e->id, w.id, w.title, w.app, S("normal"), 199, w.rect,
                                      QRect(1660, 120, 620, 360)});
                    publishWindows();
                }
    } else if (m_seconds % 8 == 0 && win(S("w-win-browser"))) {
        m_wins.removeIf([](const Win& x) { return x.id == S("w-win-browser"); });
        publishWindows();
    }
}
