#include "shell_controller.h"

#include <QCursor>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QKeySequence>
#include <QMouseEvent>
#include <QQuickWindow>
#include <algorithm>

#include "fuzzy.h"
#include "remotewm/base/log.h"
#include "remotewm/input/modifier_profile.h"

namespace in = remotewm::input;
using remotewm::shell::idFrom;
using remotewm::shell::idString;

namespace {
QString S(const char* s) {
    return QString::fromUtf8(s);
}

const QHash<QString, QString>& aliases() {
    // Earlier shell-local ids and the ids remotewm-core forwards, mapped onto the registry ids (§23.4).
    static const QHash<QString, QString> map{{S("view.overview.toggle"), S("workspace.overview")},
                                             {S("view.palette.open"), S("palette.open")},
                                             {S("palette.show"), S("palette.open")},
                                             {S("view.workspaces.toggle"), S("workspace.switcher")},
                                             {S("view.zoneEdit.toggle"), S("layout.zones.edit")},
                                             {S("view.addEndpoint.open"), S("endpoint.add")},
                                             {S("view.inspector.toggle"), S("session.inspect")},
                                             {S("view.identity.review"), S("identity.review")},
                                             {S("input.escape"), S("security.input.release")},
                                             {S("input.capture.escape"), S("security.input.release")},
                                             {S("focus.clear"), S("input.focus.clear")},
                                             {S("tile.focus.clear"), S("input.focus.clear")},
                                             {S("focus.slot"), S("tile.focus.slot")},
                                             {S("focus.endpoint"), S("tile.focus.endpoint")},
                                             {S("focus.tile"), S("tile.focus.tile")},
                                             {S("focus.direction"), S("tile.focus.direction")},
                                             {S("focus.previous"), S("tile.focus.previous")},
                                             {S("focus.cycleRecent"), S("tile.focus.cycle_recent")},
                                             {S("tile.maximise.toggle"), S("tile.zoom.toggle")},
                                             {S("tile.fit.cycle"), S("tile.fit.toggle")},
                                             {S("tile.swap.direction"), S("tile.swap")},
                                             {S("layout.save"), S("workspace.layout.save")},
                                             {S("workspace.lock.toggle"), S("workspace.edit.toggle")},
                                             {S("endpoint.wake"), S("session.wake")},
                                             {S("endpoint.connect"), S("session.reconnect")},
                                             {S("endpoint.disconnect"), S("session.disconnect")},
                                             {S("output.suppress.toggle"), S("session.output.toggle")},
                                             {S("key.special"), S("session.special_key.send")},
                                             {S("audio.followFocus.toggle"), S("audio.follow_focus")},
                                             {S("audio.muteAll.toggle"), S("audio.mute_all")},
                                             {S("security.shield.toggle"), S("security.shield")}};
    return map;
}

struct SpecialDef {
    const char* id;
    const char* title;
    in::SpecialKey key;
    int arg;
};
const SpecialDef kSpecial[] = {
    {"ctrl_alt_del", "Ctrl+Alt+Delete (secure attention)", in::SpecialKey::CtrlAltDelete, 0},
    {"ctrl_alt_backspace", "Ctrl+Alt+Backspace", in::SpecialKey::CtrlAltBackspace, 0},
    {"super", "Super / Windows / Command key", in::SpecialKey::SuperKey, 0},
    {"alt_tab", "Alt+Tab (switch application)", in::SpecialKey::AltTab, 0},
    {"alt_f4", "Alt+F4 (close application)", in::SpecialKey::AltF4, 0},
    {"ctrl_esc", "Ctrl+Esc", in::SpecialKey::CtrlEsc, 0},
    {"ctrl_shift_esc", "Ctrl+Shift+Esc (Task Manager)", in::SpecialKey::CtrlShiftEsc, 0},
    {"print_screen", "Print Screen", in::SpecialKey::PrintScreen, 0},
    {"alt_print_screen", "Alt+Print Screen", in::SpecialKey::AltPrintScreen, 0},
    {"pause", "Pause", in::SpecialKey::Pause, 0},
    {"break", "Break (Ctrl+Pause)", in::SpecialKey::Break, 0},
    {"lock_screen", "Lock screen", in::SpecialKey::LockScreen, 0},
    {"cmd_space", "Command+Space", in::SpecialKey::CommandSpace, 0},
    {"cmd_tab", "Command+Tab", in::SpecialKey::CommandTab, 0},
    {"cmd_opt_esc", "Command+Option+Esc (Force Quit)", in::SpecialKey::CommandOptionEsc, 0},
    {"f1", "F1", in::SpecialKey::FunctionKey, 1},
    {"f5", "F5", in::SpecialKey::FunctionKey, 5},
    {"f11", "F11", in::SpecialKey::FunctionKey, 11},
    {"f12", "F12", in::SpecialKey::FunctionKey, 12},
    {"ctrl_alt_f1", "Ctrl+Alt+F1 (virtual terminal 1)", in::SpecialKey::CtrlAltFunctionKey, 1},
    {"ctrl_alt_f2", "Ctrl+Alt+F2 (virtual terminal 2)", in::SpecialKey::CtrlAltFunctionKey, 2},
    {"ctrl_alt_f7", "Ctrl+Alt+F7 (virtual terminal 7)", in::SpecialKey::CtrlAltFunctionKey, 7},
};

in::TargetOs targetOs(const QVariantMap& ep) {
    const QString os = ep.value(S("os")).toString();
    return os == S("windows") ? in::TargetOs::Windows : os == S("macos") ? in::TargetOs::MacOs : in::TargetOs::Linux;
}
in::Protocol targetProtocol(const QVariantMap& ep) {
    return ep.value(S("protocol")).toString() == S("RDP") ? in::Protocol::Rdp : in::Protocol::Rfb;
}

in::ModifierPreset presetFromName(const QString& n) {
    if (n == S("native"))
        return in::ModifierPreset::NativeTarget;
    if (n == S("mac-from-pc"))
        return in::ModifierPreset::MacFromPc;
    if (n == S("mac-ctrl-cmd"))
        return in::ModifierPreset::MacFromPcCtrlAsCommand;
    if (n == S("pc-from-mac"))
        return in::ModifierPreset::PcFromMac;
    if (n == S("pc-from-mac-cmd-ctrl"))
        return in::ModifierPreset::PcFromMacCommandAsCtrl;
    return in::ModifierPreset::Physical;
}

// The preset in force for an endpoint: the user's choice, else the Command/Ctrl default (ShellSettings).
QString effectivePreset(const ShellSettings* settings, const QVariantMap& ep) {
    if (!settings)
        return S("physical");
    const QString chosen = settings->modifierPreset(ep.value(S("id")).toString());
    if (!chosen.isEmpty())
        return chosen;
    if (!settings->swapCommandCtrl())
        return S("physical");
#ifdef Q_OS_MACOS
    const bool controllerIsMac = true;
#else
    const bool controllerIsMac = false;
#endif
    const bool targetIsMac = targetOs(ep) == in::TargetOs::MacOs;
    if (targetIsMac && !controllerIsMac)
        return S("mac-ctrl-cmd");
    if (!targetIsMac && controllerIsMac)
        return S("pc-from-mac-cmd-ctrl");
    return S("physical");
}

in::RouterConfig defaultConfig() {
    in::RouterConfig c;
    c.leader.leader = {in::key::Space, in::ModCtrl};
    c.leader.timeoutNs = 3'000'000'000ull;
    c.leader.hudDelayNs = 350'000'000ull;
    c.clickFocusPassesClick = false;  // the click that picks a target is never delivered to it
    // Shell commands that §12.2's default map does not bind.
    c.keymap.bind({in::key::N, 0}, {"workspace.switcher", {}});
    c.keymap.bind({in::key::T, 0}, {"layout.zones.edit", {}});
    c.keymap.bind({in::key::X, 0}, {"view.seamless.toggle", {}});
    c.keymap.bind({in::key::D, in::ModShift}, {"view.mode.toggle", {}});
    c.keymap.bind({in::key::Backspace, 0}, {"security.shield", {{"state", "toggle"}}});
    c.keymap.bind({in::key::B, 0}, {"input.capture.toggle", {}});
    c.keymap.bind({in::key::Enter, in::ModShift}, {"tile.remote_resize", {}});
    c.keymap.bind({in::key::KpEnter, 0}, {in::cmd::TileZoomToggle, {}});
    return c;
}
}  // namespace

ShellController::ShellController(ShellBackend* backend, WorkspaceController* workspace, ShellSettings* settings,
                                 QObject* parent)
    : QObject(parent), m_backend(backend), m_workspace(workspace), m_settings(settings), m_router(defaultConfig()) {
    m_clock.start();
    m_tick.setInterval(40);
    connect(&m_tick, &QTimer::timeout, this, &ShellController::tick);

    connect(workspace, &WorkspaceController::focusChanged, this, &ShellController::syncTarget);
    connect(workspace, &WorkspaceController::inputFocusDropped, this, &ShellController::syncTarget);
    connect(workspace, &WorkspaceController::activeWorkspaceChanged, this, [this] {
        m_haveReport = false;
        reportFocus();
    });
    connect(backend, &ShellBackend::endpointsChanged, this, [this] {
        syncSessions();
        syncTarget();
    });
    connect(backend, &ShellBackend::shieldedChanged, this, [this] {
        if (m_backend->shielded())
            closeAllExcept(nullptr);
        execute(m_router.setShielded(m_backend->shielded(), nowNs()));
        updateLeaderState(nullptr);
    });
    connect(backend, &ShellBackend::coreStateChanged, this, [this] {
        m_haveReport = false;
        syncSessions();
        syncTarget();
    });
    connect(this, &ShellController::uiChanged, this, [this] {
        execute(m_router.setLocalUiActive(localUiActive(), nowNs()));
        m_workspace->setOverview(m_view == S("overview"));
    });
    connect(backend, &ShellBackend::uiCommandRequested, this, [this](const QString& id, const QVariantMap& args) {
        // Only shell-owned commands: anything else would bounce back to core.
        bool handled = false;
        QVariantMap a = args;
        if (a.contains(S("endpoint")) && !a.contains(S("endpointId")))
            a.insert(S("endpointId"), a.value(S("endpoint")));
        runShellCommand(aliases().value(id, id), a, &handled);
    });
    connect(backend, &ShellBackend::focusChangedExternally, this,
            [this](const QString& sessionId, const QString& tileId, quint64) {
                if (sessionId.isEmpty() && tileId.isEmpty()) {
                    m_workspace->clearFocus();
                    return;
                }
                const QString tile = !tileId.isEmpty() && !m_workspace->tile(tileId).isEmpty()
                                         ? tileId
                                         : m_workspace->tileForSession(sessionId);
                if (!tile.isEmpty())
                    m_workspace->focusTile(tile);
                else
                    m_pendingExternalSession = sessionId;  // tiles are not solved yet (startup): applied when they are
            });
    connect(workspace, &WorkspaceController::tilesChanged, this, [this] {
        if (m_pendingExternalSession.isEmpty())
            return;
        const QString tile = m_workspace->tileForSession(m_pendingExternalSession);
        if (tile.isEmpty())
            return;
        m_pendingExternalSession.clear();
        m_workspace->focusTile(tile);
    });
    connect(backend, &ShellBackend::identityPromptChanged, this, [this] {
        // The backend only raises the prompt after an explicit review request.
        if (!m_backend->identityPrompt().value(S("active")).toBool())
            setFlag(m_identity, false);
        else if (!m_backend->shielded()) {
            closeAllExcept(&m_identity);
            setFlag(m_identity, true);
        }
    });
    if (settings)
        connect(settings, &ShellSettings::changed, this, [this] {
            updateShortcutCapture();
            applyHoverSetting();
            m_presets.clear();
            syncSessions();
        });
    if (auto* app = qGuiApp)
        connect(app, &QGuiApplication::applicationStateChanged, this, [this](Qt::ApplicationState s) {
            if (s == Qt::ApplicationActive)
                return;
            // Keys released while another application has focus would otherwise stay down on the remote (§28.3).
            m_hostActive = true;
            updateShortcutCapture();
            releaseHeldInput();
            m_swallowedMods.clear();
            m_reservedKeys.clear();
            m_physMods = m_staleMods = 0;
        });
    applyHoverSetting();
    if (m_backend->shielded())
        execute(m_router.setShielded(true, nowNs()));
    syncSessions();
    syncTarget();
}

ShellController::~ShellController() = default;

// ---------------- configuration ----------------

void ShellController::setLeaderChord(in::KeyChord chord) {
    in::LeaderConfig c = m_router.leader().config();
    c.leader = chord;
    m_router.leader().setConfig(c);
    emit leaderConfigChanged();
}

void ShellController::setLeaderTiming(std::uint64_t timeoutMs, std::uint64_t hudDelayMs) {
    in::LeaderConfig c = m_router.leader().config();
    c.timeoutNs = timeoutMs * 1'000'000ull;
    c.hudDelayNs = hudDelayMs * 1'000'000ull;
    m_router.leader().setConfig(c);
}

void ShellController::setFullscreen(bool enabled) {
    if (enabled == m_fullscreen)
        return;
    m_fullscreen = enabled;
    if (m_adapter)
        m_adapter->setFullscreen(enabled);
    emit fullscreenChanged();
    updateShortcutCapture();
    emit inputOwnerChanged();
}

void ShellController::escapeToHost() {
    m_hostActive = true;
    updateShortcutCapture();
    releaseHeldInput();
    emit returnToHost();
}

void ShellController::updateShortcutCapture() {
    if (!m_adapter)
        return;
    m_adapter->setHostAltTab(m_settings && m_settings->hostAltTab());
    const bool remote = m_inputOwner == S("RemoteFocused") || m_inputOwner == S("RemoteExclusive");
    const bool capture = !m_hostActive && !m_disableCapture && (m_fullscreen || m_windowedCapture) &&
                         !(m_settings && m_settings->hostShortcuts()) && (m_desktop || remote);
    if (capture != m_adapter->shortcutsInhibited())
        (void)m_adapter->setSystemShortcutsInhibited(capture);
}

void ShellController::setPlatformAdapter(remotewm::shell::QtInputPlatformAdapter* adapter, bool windowedCapture,
                                         bool disableCapture) {
    m_adapter = adapter;
    m_windowedCapture = windowedCapture;
    m_disableCapture = disableCapture;
    if (m_adapter) {
        // The compositor activates, suspends or ends what was requested on its own schedule (Wayland).
        m_adapter->onStateChanged = [this] { emit inputOwnerChanged(); };
        m_adapter->onPointerCaptureRevoked = [this] {
            if (m_captured)
                execute(m_router.exitExclusive(nowNs()));  // the compositor's escape: never show a stale capture
        };
        updateShortcutCapture();
        m_adapter->onRelativeMotion = [this](double dx, double dy) { nativeRelativeMotion(dx, dy); };
    }
    emit inputOwnerChanged();
}

// Relative motion delivered by the platform while its pointer lock is active (Wayland relative-pointer).
void ShellController::nativeRelativeMotion(double dx, double dy) {
    if (!(m_captured && m_relative) || m_backend->shielded())
        return;
    const auto target = m_router.activeTarget();
    if (!target)
        return;
    m_relAccumX += dx;  // sub-pixel motion is carried over, never dropped
    m_relAccumY += dy;
    const double wholeX = std::trunc(m_relAccumX), wholeY = std::trunc(m_relAccumY);
    if (wholeX == 0.0 && wholeY == 0.0)
        return;
    m_relAccumX -= wholeX;
    m_relAccumY -= wholeY;
    in::PointerEvent pe;
    pe.over = target;
    pe.timeNs = nowNs();
    pe.kind = in::PointerEvent::Kind::Move;
    pe.dx = static_cast<std::int32_t>(std::clamp(wholeX, -32768.0, 32767.0));
    pe.dy = static_cast<std::int32_t>(std::clamp(wholeY, -32768.0, 32767.0));
    execute(m_router.onPointer(pe));
}

QStringList ShellController::inputDisclosure() const {
    if (m_adapter)
        return m_adapter->disclosure();
    return {S("No platform adapter: host shortcuts are not inhibited")};
}

QString ShellController::leaderLabel() const {
    if (leaderChord().key == in::key::LeftGui && !leaderChord().mods)
        return S("Meta (tap)");
    return remotewm::shell::chordLabel(m_router.leader().config().leader);
}

void ShellController::applyHoverSetting() {
    in::HoverFocusConfig h = m_router.hover().config();
    const bool want = m_settings && m_settings->hoverFocus();
    if (h.enabled != want) {
        h.enabled = want;
        m_router.hover().setConfig(h);
    }
    if (want && !m_tick.isActive())
        m_tick.start();
}

int ShellController::uiDisplay() const {
    const int n = m_workspace->displays()->count();
    if (m_uiDisplay >= 0 && m_uiDisplay < n)
        return m_uiDisplay;
    const QVariantMap t = m_workspace->tile(m_workspace->focusedTileId());
    if (!t.isEmpty() && t.value(S("displayIndex")).toInt() >= 0 && t.value(S("displayIndex")).toInt() < n)
        return t.value(S("displayIndex")).toInt();
    for (int i = 0; i < n; ++i)
        if (m_workspace->displays()->get(i).value(S("primary")).toBool())
            return i;
    return 0;
}

void ShellController::setUiDisplay(int displayIndex) {
    if (displayIndex == m_uiDisplay)
        return;
    m_uiDisplay = displayIndex;
    emit uiChanged();
}

// ---------------- commands ----------------

const std::vector<ShellController::CommandDef>& ShellController::commandDefs() const {
    static const std::vector<CommandDef> defs{
        {S("tile.focus.slot"), S("Focus endpoint slot"), S("Navigate"), S("1…9")},
        {S("workspace.activate"), S("Activate workspace slot"), S("Navigate"), S("⇧ 1…9")},
        {S("tile.focus.direction"), S("Focus left / down / up / right"), S("Navigate"), S("H J K L")},
        {S("tile.focus.previous"), S("Previous endpoint"), S("Navigate"), {}},
        {S("tile.focus.cycle_recent"), S("Cycle endpoints"), S("Navigate"), {}},
        {S("workspace.overview"), S("Overview"), S("Navigate"), {}},
        {S("palette.open"), S("Command palette"), S("Navigate"), {}},
        {S("workspace.switcher"), S("Workspace switcher"), S("Navigate"), {}},
        {S("input.focus.clear"), S("Clear input focus"), S("Navigate"), {}},
        {S("security.input.release"), S("Release input / cancel"), S("Navigate"), S("Esc")},
        {S("tile.zoom.toggle"), S("Maximise / restore (temporary)"), S("Tile"), {}},
        {S("tile.peek"), S("Temporary peek"), S("Tile"), {}},
        {S("tile.pip.toggle"), S("Picture-in-picture"), S("Tile"), {}},
        {S("tile.swap"), S("Swap tile toward direction"), S("Tile"), S("⇧ H J K L")},
        {S("tile.resize"), S("Resize toward direction"), S("Tile"), S("Ctrl H J K L")},
        {S("tile.move"), S("Move tile mode"), S("Tile"), {}},
        {S("tile.fit.toggle"), S("Cycle fit mode"), S("Tile"), {}},
        {S("tile.remote_resize"), S("Resize remote desktop to this tile (one-off)"), S("Tile"), {}},
        {S("layout.zones.edit"), S("Edit zones / templates"), S("Tile"), {}},
        {S("view.seamless.toggle"), S("Seamless windows mode"), S("Tile"), {}},
        {S("view.mode.toggle"), S("Desktop mode / tile workspace"), S("Navigate"), {}},
        {S("view.mode.desktop"), S("Desktop mode (window manager)"), S("Navigate"), {}},
        {S("view.mode.tiles"), S("Tile workspace mode"), S("Navigate"), {}},
        {S("workspace.layout.save"), S("Save layout"), S("Tile"), {}},
        {S("workspace.layout.revert"), S("Revert layout / clear temporary geometry"), S("Tile"), {}},
        {S("workspace.layout.export"), S("Export layout as JSON"), S("Tile"), {}},
        {S("workspace.edit.toggle"), S("Lock / unlock workspace editing"), S("Tile"), {}},
        {S("session.wake"), S("Wake endpoint"), S("Session"), {}},
        {S("session.reconnect"), S("Connect / reconnect"), S("Session"), {}},
        {S("session.disconnect"), S("Disconnect transport"), S("Session"), {}},
        {S("session.inspect"), S("Endpoint inspector"), S("Session"), {}},
        {S("session.output.toggle"), S("Suppress / resume output"), S("Session"), {}},
        {S("session.special_key.send"), S("Send special key…"), S("Session"), {}},
        {S("projection.inspect"), S("Virtual desktop projection"), S("Session"), {}},
        {S("security.shield"), S("Shield (hide remote pixels)"), S("Session"), {}},
        {S("endpoint.add"), S("Add endpoint…"), S("Session"), {}},
        {S("endpoint.edit"), S("Edit endpoint (gateway, drive redirection, companion)…"), S("Session"), {}},
        {S("companion.enrol"), S("Enrol a companion or wake relay…"), S("Session"), {}},
        {S("onboarding.open"), S("Set up RemoteWM (Leader key, first machine, clipboard)…"), S("Help"), {}},
        {S("support.report"), S("Report a problem (logs, versions, screenshot)…"), S("Help"), {}},
        {S("projection.stop"), S("Stop projection (focused tile)"), S("Session"), {}},
        {S("identity.review"), S("Review server identity"), S("Session"), {}},
        {S("input.capture.toggle"), S("Capture pointer (exclusive input)"), S("Input"), {}},
        {S("input.hover_focus.toggle"), S("Hover focus (dwell) on / off"), S("Input"), {}},
        {S("input.modifiers.cycle"), S("Cycle modifier profile for this endpoint"), S("Input"), {}},
        {S("input.swap_command_ctrl.toggle"), S("Swap Command and Ctrl with Mac endpoints on / off"), S("Input"), {}},
        {S("view.fullscreen.toggle"), S("Toggle fullscreen (Meta+F11)"), S("View"), {}},
        {S("view.host"), S("Return to host (Ctrl+Alt+Home)"), S("View"), {}},
        {S("input.capabilities"), S("Show what the host lets the shell capture"), S("Input"), {}},
        {S("audio.follow_focus"), S("Audio follows focus"), S("Media & data"), {}},
        {S("audio.pin.toggle"), S("Pin focused audio"), S("Media & data"), {}},
        {S("audio.mute_all"), S("Mute all remote audio"), S("Media & data"), {}},
        {S("clipboard.history"), S("Clipboard history and sources"), S("Media & data"), {}},
        {S("clipboard.paste"), S("Paste into focused endpoint"), S("Media & data"), {}},
        {S("clipboard.copy_to_local"), S("Copy the remote clipboard to this computer"), S("Media & data"), {}},
        {S("clipboard.local_offers.toggle"),
         S("Announce local copies to the clipboard broker on / off"),
         S("Media & data"),
         {}},
        {S("clipboard.clear"), S("Clear clipboard"), S("Media & data"), {}},
        {S("clipboard.offer.accept"), S("Clipboard: allow pending transfer"), S("Media & data"), {}},
        {S("clipboard.offer.reject"), S("Clipboard: block pending transfer"), S("Media & data"), {}},
        {S("view.high_contrast.toggle"), S("High-contrast focus markers on / off"), S("Accessibility"), {}},
        {S("view.reduced_motion.toggle"), S("Reduced motion on / off"), S("Accessibility"), {}},
        {S("view.large_target.toggle"), S("Large input-target overlay on / off"), S("Accessibility"), {}},
        {S("view.text.larger"), S("Larger text"), S("Accessibility"), {}},
        {S("view.text.smaller"), S("Smaller text"), S("Accessibility"), {}},
        {S("seamless.follow_remote.toggle"), S("Seamless windows follow remote geometry on / off"), S("Tile"), {}},
    };
    return defs;
}

QString ShellController::bindingFor(const QString& commandId) const {
    for (const CommandDef& d : commandDefs())
        if (d.id == commandId && !d.keys.isEmpty())
            return d.keys;
    const auto chords = m_router.leader().keymap().chordsFor(commandId.toStdString());
    if (chords.empty())
        return {};
    const in::KeyChord c = chords.front();
    QString out;
    if (c.mods & in::ModCtrl)
        out += S("Ctrl ");
    if (c.mods & in::ModAlt)
        out += S("Alt ");
    if (c.mods & in::ModShift)
        out += S("⇧ ");
    if (c.mods & in::ModSuper)
        out += S("Super ");
    return out + remotewm::shell::usageLabel(c.key);
}

QVariantList ShellController::commandList() const {
    QVariantList out;
    for (const CommandDef& d : commandDefs()) {
        QString reason = m_backend->commandUnavailableReason(d.id);
        if (d.id == S("tile.move")) {
            reason.clear();
            if (m_desktop || m_workspace->focusedTileId().isEmpty() || m_workspace->tiles()->count() < 2)
                reason = S("Focus a tile in a workspace with at least two tiles");
            else if (m_workspace->swapped())
                reason = S("Save or revert the existing swap first");
        }
        const QString keys = bindingFor(d.id);
        out.push_back(QVariantMap{{S("id"), d.id},
                                  {S("title"), d.title},
                                  {S("category"), d.category},
                                  {S("keys"), keys},
                                  {S("binding"), keys.isEmpty() ? QString() : S("<Leader> ") + keys},
                                  {S("enabled"), reason.isEmpty()},
                                  {S("reason"), reason}});
    }
    if (m_desktop && m_desktopHooks)
        for (const QVariant& v : m_desktopHooks->desktopCommands()) {
            const QVariantMap c = v.toMap();
            out.push_back(QVariantMap{{S("id"), c.value(S("id"))},
                                      {S("title"), c.value(S("title"))},
                                      {S("category"), S("Desktop")},
                                      {S("keys"), QString()},
                                      {S("binding"), c.value(S("binding"))},
                                      {S("enabled"), true},
                                      {S("reason"), QString()}});
        }
    return out;
}

bool ShellController::setMode(const QString& mode) {
    const bool desktop = mode == S("desktop");
    if (!desktop && mode != S("tiles"))
        return false;
    if (desktop == m_desktop)
        return true;
    closeAllExcept(nullptr);
    if (m_seamless) {  // seamless top-level windows and the desktop surface are alternatives
        m_seamless = false;
    }
    m_desktop = desktop;
    m_desktopUi = false;
    m_activeWindow.clear();
    m_uiDisplay = -1;
    m_backend->setSeamlessActive(desktop);  // per-window streams run while their windows are shown
    syncTarget();
    updateShortcutCapture();
    emit modeChanged();
    emit uiChanged();
    emit inputOwnerChanged();
    emit leaderConfigChanged();
    return true;
}

void ShellController::setDesktopUiActive(bool active) {
    if (active == m_desktopUi)
        return;
    m_desktopUi = active;
    emit uiChanged();
}

void ShellController::releaseHeldInput() {
    m_pendingMeta.reset();
    m_captureMeta = in::kNoUsage;
    // Modifiers still held back were never sent: there is nothing to release for them on the remote.
    for (const DeferredKey& d : m_deferredMods)
        m_swallowedMods.insert(d.ev.usage);
    m_deferredMods.clear();
    execute(m_router.appDeactivated(nowNs()));
    m_staleMods = m_physMods;
    updateLeaderState(nullptr);
}

QVariantList ShellController::leaderHints() const {
    QVariantList out;
    for (const QVariant& v : commandList()) {
        const QVariantMap c = v.toMap();
        if (c.value(S("keys")).toString().isEmpty())
            continue;
        out.push_back(QVariantMap{{S("keys"), c.value(S("keys"))},
                                  {S("title"), c.value(S("title"))},
                                  {S("group"), c.value(S("category"))},
                                  {S("command"), c.value(S("id"))},
                                  {S("enabled"), c.value(S("enabled"))}});
    }
    return out;
}

void ShellController::setTextEntryActive(bool a) {
    if (a == m_textEntry)
        return;
    m_textEntry = a;
    emit uiChanged();
}

void ShellController::setFlag(bool& flag, bool value) {
    if (flag == value)
        return;
    flag = value;
    emit uiChanged();
}

void ShellController::setView(const QString& view) {
    if (m_view == view)
        return;
    m_view = view;
    emit uiChanged();
}

void ShellController::closeAllExcept(bool* keep) {
    bool changed = false;
    for (bool* f : {&m_palette, &m_inspector, &m_zoneEdit, &m_workspaces, &m_addEndpoint, &m_identity, &m_enrol,
                    &m_onboarding, &m_report})
        if (f != keep && *f) {
            *f = false;
            changed = true;
        }
    if (!m_onboarding && m_captureChord) {
        m_captureChord = false;
        changed = true;
    }
    if (!m_addEndpoint && !m_enrol && !m_onboarding && !m_report && m_textEntry) {
        m_textEntry = false;
        changed = true;
    }
    if (!m_zoneEdit)
        m_workspace->editCancel();
    if (!m_palette)
        m_paletteMode = S("commands");
    if (changed)
        emit uiChanged();
}

void ShellController::closeTransient() {
    const bool any = m_palette || m_inspector || m_zoneEdit || m_workspaces || m_addEndpoint || m_identity || m_enrol ||
                     m_onboarding || m_report;
    closeAllExcept(nullptr);
    if (!any)
        setView(S("workspace"));
}

void ShellController::openInspector(const QString& endpointId) {
    closeAllExcept(&m_inspector);
    m_inspectorEndpoint = endpointId;
    m_inspector = true;
    emit uiChanged();
}

QVariantMap ShellController::contextEndpoint() const {
    QVariantMap ep = m_workspace->focusedEndpoint();
    if (ep.isEmpty() && m_desktop && m_desktopHooks)
        if (const QString id = m_desktopHooks->contextEndpointId(); !id.isEmpty())
            ep = m_backend->endpoint(id);
    return ep;
}

QVariantMap ShellController::targetEndpoint() const {
    if (!m_targetEndpoint.isEmpty())
        return m_backend->endpoint(m_targetEndpoint);
    return contextEndpoint();
}

bool ShellController::invoke(const QString& rawId, const QVariantMap& rawArgs) {
    QString id = aliases().value(rawId, rawId);
    QVariantMap args = rawArgs;
    if (rawId == S("security.shield.on")) {
        id = S("security.shield");
        args.insert(S("enabled"), true);
    }
    if (rawId == S("security.shield.off")) {
        id = S("security.shield");
        args.insert(S("enabled"), false);
    }
    if (m_backend->shielded() && !id.startsWith(S("security.")))
        return false;

    bool handled = false;
    const bool ok = runShellCommand(id, args, &handled);
    if (handled)
        return ok;

    // Backend-owned commands: always name the endpoint so "focused" means the shell's focus, not the backend's guess.
    static const QSet<QString> endpointScoped{
        S("session.wake"),          S("session.connect"),  S("session.reconnect"), S("session.disconnect"),
        S("session.output.toggle"), S("audio.pin.toggle"), S("clipboard.paste"),   S("projection.inspect"),
        S("projection.stop"),       S("projection.remove")};
    if (endpointScoped.contains(id) && !args.contains(S("endpointId"))) {
        const QString ep = targetEndpoint().value(S("id")).toString();
        if (!ep.isEmpty())
            args.insert(S("endpointId"), ep);
    }
    if (id == S("session.reconnect")) {
        const QString state = m_backend->endpoint(args.value(S("endpointId")).toString()).value(S("state")).toString();
        if (state != S("Live") && state != S("Reconnecting"))
            id = S("session.connect");
    }
    if (id == S("security.shield") && !args.contains(S("enabled")))
        args.insert(S("enabled"), !m_backend->shielded());
    const bool done = m_backend->invokeCommand(id, args);
    if (done && id == S("workspace.activate")) {
        setView(S("workspace"));
        if (m_workspaces)
            setFlag(m_workspaces, false);
    }
    return done;
}

bool ShellController::runShellCommand(const QString& id, const QVariantMap& args, bool* handled) {
    *handled = true;
    const QString dir = args.value(S("direction")).toString();
    auto backToWorkspace = [this](bool ok) {
        if (ok) {
            setView(S("workspace"));
            if (m_workspaces)
                setFlag(m_workspaces, false);
        }
        return ok;
    };
    if (id == S("view.fullscreen.toggle")) {
        setFullscreen(!m_fullscreen);
        return true;
    }
    if (id == S("view.host")) {
        escapeToHost();
        return true;
    }
    if (id == S("workspace.overview")) {
        closeAllExcept(nullptr);
        setView(m_view == S("overview") ? S("workspace") : S("overview"));
        return true;
    }
    if (id == S("palette.open")) {
        closeAllExcept(&m_palette);
        m_paletteMode = S("commands");
        setFlag(m_palette, true);
        emit uiChanged();
        return true;
    }
    if (id == S("workspace.switcher")) {
        closeAllExcept(&m_workspaces);
        setFlag(m_workspaces, !m_workspaces);
        return true;
    }
    if (id == S("layout.zones.edit")) {
        if (m_zoneEdit) {
            closeAllExcept(nullptr);
            return true;
        }
        closeAllExcept(nullptr);
        setView(S("workspace"));
        if (!m_workspace->editBegin(args.contains(S("display")) ? args.value(S("display")).toInt() : uiDisplay()))
            return false;
        setFlag(m_zoneEdit, true);
        return true;
    }
    if (id == S("onboarding.open") || id == S("support.report")) {
        bool& flag = id == S("onboarding.open") ? m_onboarding : m_report;
        closeAllExcept(&flag);
        setView(S("workspace"));
        m_textEntry = true;
        flag = true;
        emit uiChanged();
        return true;
    }
    if (id == S("endpoint.add") || id == S("endpoint.edit")) {
        QString ep;
        if (id == S("endpoint.edit")) {
            ep = args.value(S("endpointId")).toString();
            if (ep.isEmpty())
                ep = m_inspector ? m_inspectorEndpoint : contextEndpoint().value(S("id")).toString();
            // A projection is edited where it is published (the source endpoint's inspector), not here.
            if (m_backend->endpoint(ep).value(S("kind")).toString() == S("projection"))
                ep = m_backend->endpoint(ep).value(S("sourceEndpointId")).toString();
            if (m_backend->endpointSpec(ep).isEmpty()) {
                emit m_backend->notification(S("warn"), S("Edit endpoint"), S("Focus or inspect an endpoint first"));
                return false;
            }
        }
        closeAllExcept(&m_addEndpoint);
        m_editEndpoint = ep;
        m_textEntry = true;
        m_addEndpoint = true;
        emit uiChanged();
        return true;
    }
    if (id == S("companion.enrol")) {
        const QString ep = args.value(S("endpointId")).toString();
        m_backend->refreshCompanions();
        closeAllExcept(&m_enrol);
        m_enrolEndpoint = m_backend->endpoint(ep).value(S("kind")).toString() == S("endpoint") ? ep : QString();
        m_textEntry = true;
        m_enrol = true;
        emit uiChanged();
        return true;
    }
    if (id == S("clipboard.history") && m_desktop && m_desktopHooks)
        return m_desktopHooks->desktopCommand(S("desktop.clipboard"), args);
    if (id == S("clipboard.local_offers.toggle") && m_settings) {
        m_settings->setLocalClipboardOffers(!m_settings->localClipboardOffers());
        emit m_backend->notification(
            S("info"), S("Local clipboard"),
            m_settings->localClipboardOffers()
                ? S("Local copies are announced to the clipboard broker (size only). Text leaves this computer "
                    "only when you paste.")
                : S("Local copies are not announced: nothing copied on this computer can be pasted remotely."));
        return true;
    }
    if (id == S("session.inspect")) {
        if (m_inspector && !args.contains(S("endpointId"))) {
            setFlag(m_inspector, false);
            return true;
        }
        // On an identity-blocked endpoint the review is the only useful action.
        if (!args.contains(S("endpointId")) && !contextEndpoint().value(S("identityState")).toString().isEmpty())
            return invoke(S("identity.review"));
        QString ep = args.value(S("endpointId")).toString();
        if (ep.isEmpty())
            ep = contextEndpoint().value(S("id")).toString();
        if (ep.isEmpty() && m_backend->endpoints()->count() > 0)
            ep = m_backend->endpoints()->get(0).value(S("id")).toString();
        if (ep.isEmpty())
            return false;
        openInspector(ep);
        return true;
    }
    if (id == S("identity.review")) {
        QString ep = args.value(S("endpointId")).toString();
        if (ep.isEmpty())
            ep = contextEndpoint().value(S("id")).toString();
        if (ep.isEmpty())
            return false;
        m_backend->reviewIdentity(ep);  // the dialog opens when the backend has an identity to show
        return true;
    }
    if (id == S("security.input.release")) {
        // INP-003: always releases capture and everything held on the remote, and returns control locally.
        closeTransient();
        execute(m_router.exitExclusive(nowNs()));
        execute(m_router.appDeactivated(nowNs()));
        m_workspace->clearTemporary();
        updateLeaderState(nullptr);
        return true;
    }
    if (id == S("input.focus.clear")) {
        m_workspace->clearFocus();
        return true;
    }
    if (id == S("tile.focus.slot"))
        return backToWorkspace(m_workspace->focusSlot(args.value(S("slot")).toInt()));
    if (id == S("tile.focus.endpoint")) {
        QString ep = args.value(S("endpointId")).toString();
        if (ep.isEmpty())
            ep = args.value(S("endpoint")).toString();
        return backToWorkspace(m_workspace->focusEndpoint(ep));
    }
    if (id == S("tile.focus.tile"))
        return backToWorkspace(m_workspace->focusTile(args.value(S("tileId")).toString()));
    if (id == S("tile.focus.direction"))
        return m_workspace->focusDirection(dir);
    if (id == S("tile.focus.previous"))
        return m_workspace->focusPrevious();
    if (id == S("tile.focus.cycle_recent"))
        return m_workspace->focusCycle(1);
    if (id == S("tile.zoom.toggle"))
        return m_workspace->toggleMaximise();
    if (id == S("tile.peek"))
        return m_workspace->togglePeek();
    if (id == S("tile.pip.toggle"))
        return m_workspace->togglePip();
    if (id == S("tile.swap"))
        return m_workspace->swapDirection(dir);
    if (id == S("tile.resize"))
        return m_workspace->resizeDirection(dir);
    if (id == S("tile.fit.toggle"))
        return m_workspace->cycleFit();
    if (id == S("tile.remote_resize"))
        return m_workspace->requestRemoteResize();
    if (id == S("tile.move")) {
        if (m_desktop || m_workspace->focusedTileId().isEmpty() || m_workspace->swapped())
            return false;
        if (args.contains(S("destination")))
            return m_workspace->moveTile(args.value(S("destination")).toString());
        closeAllExcept(&m_palette);
        m_paletteMode = S("moveTile");
        setFlag(m_palette, true);
        emit uiChanged();
        return true;
    }
    if (id == S("workspace.layout.save"))
        return m_workspace->saveLayout();
    if (id == S("workspace.layout.revert"))
        return m_workspace->revertLayout();
    if (id == S("workspace.layout.export"))
        return m_workspace->exportLayout(nullptr);
    if (id == S("workspace.edit.toggle")) {
        const QVariantMap ws = m_workspace->activeWorkspace();
        if (ws.value(S("id")).toString().isEmpty()) {
            emit m_backend->notification(S("warn"), S("Workspace editing"),
                                         S("Save the layout first: the automatic layout has nothing to lock"));
            return false;
        }
        return m_backend->setWorkspaceProtected(ws.value(S("id")).toString(), !ws.value(S("layoutProtected")).toBool());
    }
    if (id == S("view.mode.toggle") || id == S("view.mode.desktop") || id == S("view.mode.tiles"))
        return setMode(id == S("view.mode.toggle")    ? (m_desktop ? S("tiles") : S("desktop"))
                       : id == S("view.mode.desktop") ? S("desktop")
                                                      : S("tiles"));
    if (id.startsWith(S("desktop.")))
        return m_desktop && m_desktopHooks && m_desktopHooks->desktopCommand(id, args);
    if (m_desktop && m_desktopHooks && id == S("workspace.overview"))
        return m_desktopHooks->desktopCommand(S("desktop.overview"), args);
    if (id == S("view.seamless.toggle")) {
        if (m_desktop) {
            emit m_backend->notification(
                S("info"), S("Seamless windows"),
                S("Desktop mode already shows remote windows; switch to the tile workspace first"));
            return false;
        }
        m_seamless = !m_seamless;
        if (!m_seamless)
            m_activeWindow.clear();
        m_backend->setSeamlessActive(m_seamless);  // per-window streams run only while their windows are shown
        emit uiChanged();
        syncTarget();
        emit m_backend->notification(
            S("info"), m_seamless ? S("Seamless windows on") : S("Seamless windows off"),
            m_seamless ? S("Remote application windows are shown as local windows in their host colour")
                       : S("Back to workspace tiles"));
        return true;
    }
    if (id == S("session.special_key.send")) {
        if (args.contains(S("key")))
            return sendSpecialKey(args.value(S("key")).toString());
        closeAllExcept(&m_palette);
        m_paletteMode = S("specialKeys");
        m_palette = true;
        emit uiChanged();
        return true;
    }
    if (id == S("input.capture.toggle"))
        return toggleCapture();
    if (id == S("input.hover_focus.toggle")) {
        if (!m_settings)
            return false;
        m_settings->setHoverFocus(!m_settings->hoverFocus());
        emit m_backend->notification(S("info"), S("Hover focus"),
                                     m_settings->hoverFocus()
                                         ? S("On: resting the pointer on another tile moves keyboard focus after a "
                                             "short dwell, never during a drag")
                                         : S("Off: click or use the keyboard to change focus"));
        return true;
    }
    if (id == S("input.swap_command_ctrl.toggle")) {
        if (!m_settings)
            return false;
        m_settings->setSwapCommandCtrl(!m_settings->swapCommandCtrl());
        syncSessions();
        emit m_backend->notification(S("info"), S("Command / Ctrl"),
                                     m_settings->swapCommandCtrl()
                                         ? S("On: Ctrl on this keyboard is Command on Mac endpoints (the Windows key "
                                             "is Control). An endpoint's own modifier profile still wins.")
                                         : S("Off: modifier keys keep their physical positions"));
        return true;
    }
    if (id == S("input.modifiers.cycle")) {
        static const QStringList order{S("physical"),    S("native"),      S("mac-ctrl-cmd"),
                                       S("mac-from-pc"), S("pc-from-mac"), S("pc-from-mac-cmd-ctrl")};
        const QVariantMap ep = targetEndpoint();
        if (!m_settings || ep.isEmpty())
            return false;
        const QString next = order[(order.indexOf(effectivePreset(m_settings, ep)) + 1) % order.size()];
        m_settings->setModifierPreset(ep.value(S("id")).toString(), next);
        emit m_backend->notification(S("info"), S("Modifier profile"), ep.value(S("name")).toString() + S(": ") + next);
        return true;
    }
    if (id == S("input.capabilities")) {
        emit m_backend->notification(S("info"), S("Input capture on this host"), inputDisclosure().join(S("\n")));
        return true;
    }
    if (id == S("view.high_contrast.toggle") && m_settings) {
        m_settings->setHighContrast(!m_settings->highContrast());
        return true;
    }
    if (id == S("view.reduced_motion.toggle") && m_settings) {
        m_settings->setReducedMotion(!m_settings->reducedMotion());
        return true;
    }
    if (id == S("view.large_target.toggle") && m_settings) {
        m_settings->setLargeTargetOverlay(!m_settings->largeTargetOverlay());
        return true;
    }
    if (id == S("view.text.larger") && m_settings) {
        m_settings->setTextScale(m_settings->textScale() + 0.1);
        return true;
    }
    if (id == S("view.text.smaller") && m_settings) {
        m_settings->setTextScale(m_settings->textScale() - 0.1);
        return true;
    }
    if (id == S("seamless.follow_remote.toggle") && m_settings) {
        m_settings->setFollowRemoteGeometry(!m_settings->followRemoteGeometry());
        emit m_backend->notification(S("info"), S("Seamless windows"),
                                     m_settings->followRemoteGeometry()
                                         ? S("Local windows follow the remote window's position and size")
                                         : S("Local windows keep the position and size you give them"));
        return true;
    }
    *handled = false;
    return false;
}

bool ShellController::sendSpecialKey(const QString& key) {
    const QVariantMap ep = targetEndpoint();
    for (const SpecialDef& d : kSpecial) {
        if (key != S(d.id))
            continue;
        const auto seq = in::specialKeySequence(d.key, targetOs(ep), targetProtocol(ep), d.arg);
        if (!seq) {
            emit m_backend->notification(S("warn"), S(d.title),
                                         S("Not supported: ") + QString::fromStdString(seq.error().message));
            return false;
        }
        const in::Actions actions = m_router.sendKeyStrokes(seq->strokes, nowNs());
        if (actions.empty()) {
            emit m_backend->notification(S("warn"), S(d.title), S("No endpoint can receive input right now"));
            return false;
        }
        execute(actions);
        if (!seq->note.empty())
            emit m_backend->notification(S("info"), S(d.title), QString::fromStdString(seq->note));
        return true;
    }
    emit m_backend->notification(S("warn"), S("Special key"), S("Unknown key: ") + key.left(40));
    return false;
}

bool ShellController::toggleCapture() {
    if (m_captured) {
        execute(m_router.exitExclusive(nowNs()));
        return true;
    }
    const QVariantMap ep = targetEndpoint();
    const bool remoteRelative = ep.value(S("relativePointer")).toBool();
    const bool platformRelative = m_adapter && m_adapter->capabilities().inputCapture;
    auto r = m_router.enterExclusive(remoteRelative && platformRelative, remoteRelative);
    if (!r) {
        emit m_backend->notification(S("warn"), S("Pointer capture"), QString::fromStdString(r.error().message));
        return false;
    }
    execute(*r);
    return m_captured;
}

// ---------------- palette ----------------

QVariantList ShellController::specialKeyRows(const QString& query) const {
    const QVariantMap ep = targetEndpoint();
    const bool canSend = m_router.activeTarget().has_value();
    QVariantList out;
    for (const SpecialDef& d : kSpecial) {
        if (remotewm::shell::fuzzyScore(query.trimmed(), S(d.title) + QLatin1Char(' ') + S(d.id)) < 0)
            continue;
        const auto seq = in::specialKeySequence(d.key, targetOs(ep), targetProtocol(ep), d.arg);
        QString reason, note;
        if (!canSend)
            reason = S("No endpoint can receive input: focus a live endpoint first");
        else if (!seq)
            reason = S("Not supported: ") + QString::fromStdString(seq.error().message);
        else
            note = QString::fromStdString(seq->note);
        out.push_back(QVariantMap{{S("id"), S("session.special_key.send")},
                                  {S("args"), QVariantMap{{S("key"), S(d.id)}}},
                                  {S("title"), S(d.title)},
                                  {S("subtitle"), note.isEmpty() ? S("to ") + ep.value(S("name")).toString() : note},
                                  {S("binding"), QString()},
                                  {S("enabled"), reason.isEmpty()},
                                  {S("reason"), reason},
                                  {S("kind"), S("command")}});
    }
    return out;
}

QVariantList ShellController::paletteSearch(const QString& query, int limit) const {
    if (m_paletteMode == S("moveTile")) {
        QVariantList rows;
        for (const auto& tile : m_workspace->tiles()->rows()) {
            const auto id = tile.value(S("id")).toString();
            if (id == m_workspace->focusedTileId())
                continue;
            const auto target = m_backend->endpoint(tile.value(S("endpointId")).toString());
            const auto name = target.value(S("name")).toString();
            const auto position = S("Display %1 · %2")
                                      .arg(tile.value(S("displayIndex")).toInt() + 1)
                                      .arg(tile.value(S("zone")).toString());
            if (remotewm::shell::fuzzyScore(query, name + QLatin1Char(' ') + position) < 0)
                continue;
            rows.append(QVariantMap{{S("id"), S("tile.move")},
                                    {S("title"), S("Exchange places with ") + name},
                                    {S("subtitle"), position},
                                    {S("kind"), S("tile")},
                                    {S("enabled"), true},
                                    {S("args"), QVariantMap{{S("destination"), id}}}});
            if (rows.size() >= limit)
                break;
        }
        return rows;
    }
    if (m_paletteMode == S("specialKeys")) {
        QVariantList rows = specialKeyRows(query);
        while (rows.size() > limit)
            rows.removeLast();
        return rows;
    }
    struct Hit {
        int score;
        int order;
        QVariantMap row;
    };
    std::vector<Hit> hits;
    int order = 0;
    // A separate @word narrows results to a Host. Preserve literal @ inside titles and addresses.
    QString term = query.trimmed(), hostFilter;
    const auto words = term.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    for (const auto& word : words) {
        if (!word.startsWith(QLatin1Char('@')) || word.size() < 2)
            continue;
        hostFilter = word.mid(1);
        auto remainder = words;
        remainder.removeOne(word);
        term = remainder.join(QLatin1Char(' '));
        break;
    }
    auto consider = [&](const QString& haystack, QVariantMap row, int bias) {
        if (!hostFilter.isEmpty()) {
            auto ep = row.value(S("endpointId"), row.value(S("args")).toMap().value(S("endpointId"))).toString();
            if (ep.isEmpty())
                return;
            const auto host = m_backend->endpoint(ep);
            if (!host.value(S("name")).toString().contains(hostFilter, Qt::CaseInsensitive) &&
                !host.value(S("alias")).toString().contains(hostFilter, Qt::CaseInsensitive))
                return;
        }
        const int s = remotewm::shell::fuzzyScore(term, haystack);
        if (s < 0)
            return;
        hits.push_back({s + (query.trimmed().isEmpty() ? 0 : bias), order++, std::move(row)});
    };
    for (const QVariantMap& e : m_backend->endpoints()->rows()) {
        const QString name = e.value(S("name")).toString(), alias = e.value(S("alias")).toString();
        const int slot = e.value(S("slot")).toInt();
        consider(name + QLatin1Char(' ') + alias,
                 {{S("id"), S("tile.focus.endpoint")},
                  {S("args"), QVariantMap{{S("endpointId"), e.value(S("id"))}}},
                  {S("title"), S("Focus ") + name},
                  {S("subtitle"),
                   alias + S(" · ") + e.value(S("protocol")).toString() + S(" · ") + e.value(S("state")).toString()},
                  {S("binding"), slot > 0 ? S("<Leader> %1").arg(slot) : QString()},
                  {S("enabled"), true},
                  {S("reason"), QString()},
                  {S("kind"), S("endpoint")},
                  {S("colour"), e.value(S("colour"))}},
                 6);
        if (!query.isEmpty() && e.value(S("state")) != S("Live")) {
            const bool wake = e.value(S("state")) == S("Sleeping") && e.value(S("canWake")).toBool();
            consider(S("Reconnect wake ") + name + QLatin1Char(' ') + alias,
                     {{S("id"), wake ? S("session.wake") : S("session.reconnect")},
                      {S("args"), QVariantMap{{S("endpointId"), e.value(S("id"))}}},
                      {S("title"), (wake ? S("Wake ") : S("Reconnect ")) + name},
                      {S("subtitle"), e.value(S("state"))},
                      {S("enabled"), true},
                      {S("kind"), S("endpoint")},
                      {S("colour"), e.value(S("colour"))}},
                     8);
        }
        consider(S("Inspect ") + name + QLatin1Char(' ') + alias,
                 {{S("id"), S("session.inspect")},
                  {S("args"), QVariantMap{{S("endpointId"), e.value(S("id"))}}},
                  {S("title"), S("Inspect ") + name},
                  {S("subtitle"), S("Endpoint inspector")},
                  {S("binding"), QString()},
                  {S("enabled"), true},
                  {S("reason"), QString()},
                  {S("kind"), S("endpoint")},
                  {S("colour"), e.value(S("colour"))}},
                 -6);
    }
    for (const QVariantMap& w : m_workspace->workspaces()->rows())
        consider(S("Workspace ") + w.value(S("name")).toString(),
                 {{S("id"), S("workspace.activate")},
                  {S("args"), QVariantMap{{S("id"), w.value(S("id"))}}},
                  {S("title"), S("Workspace: ") + w.value(S("name")).toString()},
                  {S("subtitle"), w.value(S("templateName")).toString()},
                  {S("binding"),
                   w.value(S("slot")).toInt() > 0 ? S("<Leader> ⇧ %1").arg(w.value(S("slot")).toInt()) : QString()},
                  {S("enabled"), true},
                  {S("reason"), QString()},
                  {S("kind"), S("workspace")}},
                 4);
    if (m_desktop && m_desktopHooks && !query.trimmed().isEmpty()) {
        for (const auto& item : m_desktopHooks->desktopSearchItems()) {
            const auto row = item.toMap();
            consider(row.value(S("title")).toString() + QLatin1Char(' ') + row.value(S("searchName")).toString() +
                         QLatin1Char(' ') + row.value(S("subtitle")).toString(),
                     row, row.value(S("kind")) == S("window") ? 24 : 2 + row.value(S("recent")).toInt());
        }
    }
    for (const QVariant& v : commandList()) {
        const QVariantMap c = v.toMap();
        consider(c.value(S("title")).toString() + QLatin1Char(' ') + c.value(S("id")).toString(),
                 {{S("id"), c.value(S("id"))},
                  {S("args"), QVariantMap{}},
                  {S("title"), c.value(S("title"))},
                  {S("subtitle"), c.value(S("id"))},
                  {S("binding"), c.value(S("binding"))},
                  {S("enabled"), c.value(S("enabled"))},
                  {S("reason"), c.value(S("reason"))},
                  {S("kind"), S("command")}},
                 0);
    }
    std::stable_sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) {
        return a.score != b.score ? a.score > b.score : a.order < b.order;
    });
    QVariantList out;
    for (const Hit& h : hits) {
        if (out.size() >= limit)
            break;
        out.push_back(h.row);
    }
    return out;
}

// ---------------- router wiring ----------------

QString ShellController::endpointForSession(const QString& sessionId) const {
    if (sessionId.isEmpty())
        return {};
    for (const QVariantMap& e : m_backend->endpoints()->rows())
        if (e.value(S("sessionId")).toString() == sessionId)
            return e.value(S("id")).toString();
    return {};
}

quint64 ShellController::windowNumber(const QString& windowId) const {
    return windowId.isEmpty() ? 0 : m_backend->remoteWindows()->byId(windowId).value(S("windowId")).toULongLong();
}

void ShellController::execute(const in::Actions& actions) {
    bool ownerChanged = false;
    for (const in::Action& action : actions) {
        if (const auto* k = std::get_if<in::SendKey>(&action)) {
            const QString session = idString(k->target);
            const bool toWindow =
                !m_activeWindow.isEmpty() &&
                m_backend->remoteWindows()->byId(m_activeWindow).value(S("sessionId")).toString() == session;
            if (toWindow && m_desktop && k->event.pressed)
                emit windowKeySent(m_activeWindow);  // before sending: the notice is about who held the focus
            m_backend->sendKey(k->target, k->event, toWindow ? windowNumber(m_activeWindow) : 0);
        } else if (const auto* p = std::get_if<in::SendPointer>(&action)) {
            const QString session = idString(p->target);
            // The window under the pointer (a popup of the active window, or the active window itself).
            const QString windowId = !m_pointerWindow.isEmpty() ? m_pointerWindow : m_activeWindow;
            const QVariantMap win = windowId.isEmpty() ? QVariantMap{} : m_backend->remoteWindows()->byId(windowId);
            const bool toWindow = win.value(S("sessionId")).toString() == session;
            m_backend->sendPointer(p->target, p->event, m_router.tracker().buttons(p->target),
                                   toWindow ? win.value(S("windowId")).toULongLong() : 0,
                                   toWindow && win.value(S("pixelSource")).toString() == S("surface")
                                       ? win.value(S("surfaceId")).toString()
                                       : QString());
        } else if (const auto* r = std::get_if<in::ReleaseAll>(&action)) {
            m_backend->releaseAllInput(r->target);
            m_staleMods = m_physMods;  // whatever is still physically held is no longer down on the remote
        } else if (const auto* c = std::get_if<in::InvokeCommand>(&action)) {
            QVariantMap args;
            for (const auto& [name, value] : c->command.args) {
                bool isInt = false;
                const int n = QString::fromStdString(value).toInt(&isInt);
                args.insert(QString::fromStdString(name),
                            isInt ? QVariant(n) : QVariant(QString::fromStdString(value)));
            }
            invoke(QString::fromStdString(c->command.id), args);
        } else if (const auto* t = std::get_if<in::TargetChanged>(&action)) {
            if (m_pendingMeta)
                m_reservedKeys.insert(m_pendingMeta->ev.usage);
            m_pendingMeta.reset();
            const QString session = t->current ? idString(*t->current) : QString();
            m_targetEndpoint = endpointForSession(session);
            m_staleMods = m_physMods;  // the new target never saw these go down
            ownerChanged = true;
            // Click-to-focus / hover focus chose the session: make the tile focus follow it.
            if (!session.isEmpty() && m_activeWindow.isEmpty()) {
                QString tile = m_workspace->sessionForTile(m_pointerTile) == session
                                   ? m_pointerTile
                                   : m_workspace->tileForSession(session);
                if (!tile.isEmpty() && tile != m_workspace->focusedTileId())
                    m_workspace->focusTile(tile);
            }
            reportFocus();
            emit targetConfirmed(m_workspace->focusedTileId());
        } else if (std::holds_alternative<in::OwnershipChanged>(action)) {
            // The router's current state, not the action's: a capture the platform refused is undone by a nested
            // execute() above, after which the queued action describes a state that no longer exists.
            const in::Ownership owner = m_router.ownership().state;
            m_inputOwner = S(in::toString(owner));
            ownerChanged = true;
            updateShortcutCapture();
        } else if (const auto* pc = std::get_if<in::PointerCaptureChanged>(&action)) {
            bool captured = pc->captured, relative = pc->captured && pc->mode == in::PointerMode::Relative;
            if (m_adapter) {
                const auto st = m_adapter->setPointerCaptured(captured, relative);
                if (captured && !st) {
                    emit m_backend->notification(S("warn"), S("Pointer capture"),
                                                 S("Not supported: ") + QString::fromStdString(st.error().message));
                    m_captured = m_relative = false;
                    execute(m_router.exitExclusive(nowNs()));  // never claim a capture the platform did not grant
                    continue;
                }
            }
            m_captured = captured;
            m_relative = relative;
            m_relAccumX = m_relAccumY = 0;
            ownerChanged = true;
            reportFocus();
        }
    }
    if (ownerChanged)
        emit inputOwnerChanged();
}

void ShellController::syncSessions() {
    QSet<QString> seen;
    const std::uint64_t now = nowNs();
    for (const QVariantMap& e : m_backend->endpoints()->rows()) {
        const QString sid = e.value(S("sessionId")).toString();
        if (sid.isEmpty())
            continue;
        seen.insert(sid);
        const remotewm::SessionId session = idFrom<remotewm::SessionId>(sid);
        const QString preset = effectivePreset(m_settings, e);
        if (m_presets.value(sid) != preset) {
            m_presets.insert(sid, preset);
            m_router.setModifierProfile(session, in::makeModifierProfile(presetFromName(preset), targetOs(e)));
        }
        const bool eligible = e.value(S("acceptsInput")).toBool();
        const auto it = m_eligible.find(sid);
        if (it == m_eligible.end() || *it != eligible) {
            m_eligible.insert(sid, eligible);
            execute(m_router.setSessionEligible(session, eligible, now));
        }
    }
    for (auto it = m_eligible.begin(); it != m_eligible.end();) {
        if (seen.contains(it.key())) {
            ++it;
            continue;
        }
        // The session is gone (worker crash, endpoint removed): nothing is deliverable any more.
        execute(m_router.sessionLost(idFrom<remotewm::SessionId>(it.key())));
        m_presets.remove(it.key());
        it = m_eligible.erase(it);
    }
    const QString target = m_router.requestedTarget() ? idString(*m_router.requestedTarget()) : QString();
    if (endpointForSession(target) != m_targetEndpoint) {
        m_targetEndpoint = endpointForSession(target);
        emit inputOwnerChanged();
    }
}

void ShellController::syncTarget() {
    QString session;
    if (windowInput() && !m_activeWindow.isEmpty())
        session = m_backend->remoteWindows()->byId(m_activeWindow).value(S("sessionId")).toString();
    else if (!m_desktop)  // desktop mode has no tiles: without an active window nothing owns input
        session = m_workspace->sessionForTile(m_workspace->focusedTileId());
    std::optional<remotewm::SessionId> desired;
    if (!session.isEmpty())
        desired = idFrom<remotewm::SessionId>(session);
    if (m_router.requestedTarget() != desired)
        execute(m_router.requestTarget(desired, nowNs()));  // §12.5: releases the old target first
    else
        reportFocus();  // same session, different tile/window
    emit uiChanged();   // uiDisplay follows the focused tile
}

void ShellController::reportFocus() {
    FocusReport r;
    r.workspaceId = m_workspace->effectiveWorkspaceId();
    r.tileId = m_activeWindow.isEmpty() ? m_workspace->focusedTileId() : QString();
    r.tilePersisted = m_workspace->tilePersisted(r.tileId);
    r.sessionId = m_router.requestedTarget() ? idString(*m_router.requestedTarget()) : QString();
    r.windowId = windowNumber(m_activeWindow);
    r.leaderActive = m_router.leader().pending();
    r.inputCaptured = m_captured;
    if (m_haveReport && r.workspaceId == m_lastReport.workspaceId && r.tileId == m_lastReport.tileId &&
        r.sessionId == m_lastReport.sessionId && r.windowId == m_lastReport.windowId &&
        r.leaderActive == m_lastReport.leaderActive && r.inputCaptured == m_lastReport.inputCaptured)
        return;
    m_lastReport = r;
    m_haveReport = true;
    m_backend->reportFocus(r);
}

void ShellController::updateLeaderState(const char* endReason) {
    const bool pending = m_router.leader().pending();
    const bool hud = m_router.leaderHudVisible(nowNs());
    if (pending == m_leaderPending && hud == m_hud)
        return;
    const bool ended = m_leaderPending && !pending;
    m_leaderPending = pending;
    m_hud = hud;
    if (pending && !m_tick.isActive())
        m_tick.start();
    if (ended && endReason)
        emit leaderCancelled(S(endReason));
    emit leaderChanged();
    reportFocus();
}

void ShellController::tick() {
    execute(m_router.tick(nowNs()));
    updateLeaderState("timeout");
    QString hover;
    if (const auto c = m_router.hoverCandidate())
        hover = m_workspace->tileForSession(idString(*c));
    if (hover != m_hoverTile) {
        m_hoverTile = hover;
        emit hoverChanged();
    }
    if (!m_router.leader().pending() && !m_router.hover().config().enabled)
        m_tick.stop();
}

QString ShellController::leaderSequence() const {
    const in::KeyChord chord = m_router.leader().config().leader;
    if (chord.key == in::key::LeftGui && !chord.mods)
        return S("Meta");
    const int key = remotewm::shell::usageToQtKey(chord.key);
    if (key == Qt::Key_unknown)
        return {};
    return QKeySequence(QKeyCombination(remotewm::shell::toQtMods(chord.mods), static_cast<Qt::Key>(key)))
        .toString(QKeySequence::PortableText);
}

bool ShellController::reservedChord(in::KeyChord chord) {
    return chord == in::KeyChord{in::key::F11, in::ModSuper} ||
           chord == in::KeyChord{in::key::Home, in::ModCtrl | in::ModAlt};
}

bool ShellController::setLeaderSequence(const QString& sequence) {
    if (sequence == S("Meta")) {
        setLeaderChord({in::key::LeftGui, 0});
        return true;
    }
    const QKeySequence seq = QKeySequence::fromString(sequence, QKeySequence::PortableText);
    if (seq.count() != 1)
        return false;
    const in::KeyChord chord = remotewm::shell::chordFromQt(seq[0].key(), seq[0].keyboardModifiers());
    if (chord.key == in::kNoUsage || reservedChord(chord))
        return false;
    setLeaderChord(chord);
    return true;
}

void ShellController::beginChordCapture() {
    if (m_captureChord)
        return;
    m_captureChord = true;
    m_captureMeta = in::kNoUsage;
    emit uiChanged();
}

void ShellController::cancelChordCapture() {
    if (!m_captureChord)
        return;
    m_captureChord = false;
    emit uiChanged();
    emit chordCaptured(QString(), QString());
}

void ShellController::globalLeaderPressed() {
    if (m_backend->shielded() || m_captureChord || leaderSequence() == S("Meta"))
        return;
    // The compositor kept the chord's key events (it delivered the shortcut instead): replay the chord the way a
    // keyboard presses it, modifiers down, key down / up, modifiers up, so the Leader state machine sees the
    // modifiers released and the next key is read on its own.
    const in::KeyChord chord = m_router.leader().config().leader;
    static const std::pair<std::uint32_t, in::Usage> modKeys[] = {{in::ModCtrl, in::key::LeftCtrl},
                                                                  {in::ModAlt, in::key::LeftAlt},
                                                                  {in::ModShift, in::key::LeftShift},
                                                                  {in::ModSuper, in::key::LeftGui}};
    auto send = [this](in::Usage usage, bool pressed, std::uint32_t mods) {
        in::KeyEvent k;
        k.usage = usage;
        k.modifiers = mods;
        k.pressed = pressed;
        k.timeNs = nowNs();
        processKey(k, remotewm::shell::usageToQtKey(usage), static_cast<int>(remotewm::shell::toQtMods(mods).toInt()),
                   QString());
    };
    std::uint32_t held = 0;
    for (const auto& [bit, usage] : modKeys)
        if (chord.mods & bit) {
            held |= bit;
            send(usage, true, held);
        }
    send(chord.key, true, held);
    send(chord.key, false, held);
    for (auto it = std::rbegin(modKeys); it != std::rend(modKeys); ++it)
        if (chord.mods & it->first) {
            held &= ~it->first;
            send(it->second, false, held);
        }
}

void ShellController::enterLeader() {
    if (m_backend->shielded() || (m_router.leader().pending() && leaderSequence() != S("Meta")))
        return;
    const in::KeyChord chord = m_router.leader().config().leader;
    in::KeyEvent k;
    k.usage = chord.key;
    k.modifiers = chord.mods;
    k.pressed = true;
    k.timeNs = nowNs();
    execute(m_router.onKey(k));
    k.pressed = false;
    execute(m_router.onKey(k));
    updateLeaderState(nullptr);
}

// ---------------- keys ----------------

bool ShellController::processKey(const in::KeyEvent& rawEv, int qtKey, int qtModifiers, const QString& text) {
    // These two actions work even during pointer capture or while a local panel owns the keyboard.
    // Consume the complete keystroke, including repeats and releases after the modifier has gone up.
    if (m_reservedKeys.contains(rawEv.usage)) {
        if (!rawEv.pressed)
            m_physMods &= ~in::modifierBitFor(rawEv.usage);
        if (!rawEv.pressed && !rawEv.repeat)
            m_reservedKeys.remove(rawEv.usage);
        return true;
    }
    const in::KeyChord shortcut{rawEv.usage, (rawEv.modifiers | (m_physMods & in::ModSuper)) & in::kChordModMask};
    if (rawEv.pressed && reservedChord(shortcut)) {
        if (m_captureChord)
            cancelChordCapture();
        if (!rawEv.repeat) {
            m_reservedKeys.insert(rawEv.usage);
            if (rawEv.usage == in::key::Home) {
                escapeToHost();
            } else if (!m_backend->shielded()) {
                if (m_pendingMeta) {
                    m_reservedKeys.insert(m_pendingMeta->ev.usage);
                    m_pendingMeta.reset();
                    m_physMods &= ~in::ModSuper;
                }
                setFullscreen(!m_fullscreen);
            }
        }
        return true;
    }
    if (qtKey == Qt::Key_V && m_pasteShortcut && (!rawEv.pressed || rawEv.repeat)) {
        if (!rawEv.pressed)
            m_pasteShortcut = false;
        return true;
    }
    if (m_backend->shielded()) {  // no Leader, no forwarding; only the curtain sees keys
        const in::KeyEvent& ev = rawEv;
        if (ev.pressed && !ev.repeat)
            emit localKey(qtKey, qtModifiers, QString());
        return true;
    }
    if (m_captureChord) {
        // Setup: the next non-modifier press is the Leader candidate. A lone modifier press waits (it may start a
        // chord); CapsLock / Hyper count as keys of their own (Caps-as-Hyper). Esc cancels.
        static const QSet<int> modifierKeys{Qt::Key_Control, Qt::Key_Shift,   Qt::Key_Alt,    Qt::Key_Meta,
                                            Qt::Key_AltGr,   Qt::Key_Super_L, Qt::Key_Super_R};
        if (rawEv.repeat)
            return true;
        if (!rawEv.pressed) {
            if (m_captureMeta != in::kNoUsage && m_captureMeta == rawEv.usage) {
                m_captureMeta = in::kNoUsage;
                m_captureChord = false;
                emit uiChanged();
                emit chordCaptured(S("Meta"), S("Meta (tap)"));
            }
            return true;
        }
        m_captureMeta =
            in::modifierBitFor(rawEv.usage) == in::ModSuper && (rawEv.modifiers & in::kChordModMask) == in::ModSuper
                ? rawEv.usage
                : in::kNoUsage;
        if (modifierKeys.contains(qtKey) || in::modifierBitFor(rawEv.usage))
            return true;
        m_captureChord = false;
        emit uiChanged();
        if (qtKey == Qt::Key_Escape) {
            emit chordCaptured(QString(), QString());
            return true;
        }
        const bool hyper = qtKey == Qt::Key_Hyper_L || qtKey == Qt::Key_Hyper_R || qtKey == Qt::Key_CapsLock;
        int key = remotewm::shell::usageToQtKey(rawEv.usage);
        if (key == Qt::Key_unknown)
            key = qtKey;
        // A Hyper / Caps key carries its own modifier bit on some platforms: the chord is the key alone.
        const Qt::KeyboardModifiers mods =
            hyper ? Qt::NoModifier
                  : (Qt::KeyboardModifiers(qtModifiers) &
                     (Qt::ControlModifier | Qt::AltModifier | Qt::ShiftModifier | Qt::MetaModifier));
        const QString seq =
            QKeySequence(QKeyCombination(mods, static_cast<Qt::Key>(key))).toString(QKeySequence::PortableText);
        const in::KeyChord chord = remotewm::shell::chordFromQt(key, mods);
        emit chordCaptured(chord.key == in::kNoUsage ? QString() : seq,
                           chord.key == in::kNoUsage ? QString() : remotewm::shell::chordLabel(chord));
        return true;
    }
    // Physical modifier state, and which of those modifiers the current target never saw go down (held across a
    // focus switch or a release-all). Such "stale" modifiers must not colour what the new target receives (§38.2).
    const std::uint32_t ownBit = in::modifierBitFor(rawEv.usage);
    if (ownBit) {
        if (rawEv.pressed)
            m_physMods |= ownBit;
        else
            m_physMods &= ~ownBit;
        m_staleMods &= ~ownBit;  // released, or freshly pressed (the router forwards this press to the target)
    }
    // Desktop mode: the window manager sees keys first. Its shortcuts never reach a remote; the Leader, native text
    // entry, the shell's own dialogs and exclusive capture take precedence over it.
    const bool wm = m_desktop && m_desktopHooks && !m_router.leader().pending() && !shellUiActive() && !m_captured;
    // Delay Meta until the next key distinguishes a shell toggle from a tap or a remote chord.
    if (ownBit == in::ModSuper && rawEv.pressed && !rawEv.repeat) {
        m_metaTapCandidate = !m_pendingMeta && (rawEv.modifiers & in::kChordModMask) == in::ModSuper &&
                             leaderChord().key == in::key::LeftGui && !leaderChord().mods;
        m_pendingMeta = DeferredKey{rawEv, qtKey, qtModifiers};
        return true;
    }
    if (m_pendingMeta && ownBit == in::ModSuper && rawEv.repeat)
        return true;
    if (m_pendingMeta) {
        const auto meta = *m_pendingMeta;
        m_pendingMeta.reset();
        if (m_metaTapCandidate && !rawEv.pressed && rawEv.usage == meta.ev.usage &&
            !(rawEv.modifiers & in::kChordModMask)) {
            enterLeader();
            return true;
        }
        if (!wm || !m_desktopHooks->desktopKey(meta.ev, meta.qtKey, meta.qtModifiers))
            routeKey(meta.ev, meta.qtKey, meta.qtModifiers, {});
    }
    if (!wm) {
        flushDeferredModifiers();
        m_swallowedMods.clear();
        return routeKey(rawEv, qtKey, qtModifiers, text);
    }
    // A modifier that may begin a window-manager shortcut (Alt before Alt+Tab) is held back until the next key
    // decides: the shortcut uses it up (the remote never sees it), anything else sends it first, in order. A
    // click or the wheel sends it too (pointerEvent), and released on its own it reaches the remote as the tap
    // it was. Without this the remote would see Alt go down and up around every Alt+Tab, which opens menus.
    const std::uint32_t deferrable = ownBit & (in::ModShift | in::ModCtrl | in::ModAlt);
    const auto deferredAt = [this](in::Usage usage) {
        return std::find_if(m_deferredMods.begin(), m_deferredMods.end(),
                            [usage](const DeferredKey& d) { return d.ev.usage == usage; });
    };
    if (deferrable && rawEv.pressed) {
        if (deferredAt(rawEv.usage) != m_deferredMods.end())
            return true;  // auto-repeat of a modifier that is held back
        m_swallowedMods.remove(rawEv.usage);
        if (!rawEv.repeat && m_deferredMods.size() < 8 &&
            m_desktopHooks->desktopChordPrefix(m_physMods & (in::ModShift | in::ModCtrl | in::ModAlt))) {
            if (!m_desktopHooks->desktopKey(rawEv, qtKey, qtModifiers))  // the WM tracks modifiers itself
                m_deferredMods.push_back({rawEv, qtKey, qtModifiers});
            return true;
        }
        flushDeferredModifiers();
    } else if (deferrable) {
        if (m_swallowedMods.remove(rawEv.usage)) {
            m_desktopHooks->desktopKey(rawEv, qtKey, qtModifiers);  // e.g. Alt released: the switcher commits
            return true;
        }
        flushDeferredModifiers();  // pressed and released on its own: the remote gets the tap
    } else if (!ownBit && rawEv.pressed && !m_deferredMods.empty()) {
        if (m_desktopHooks->desktopKey(rawEv, qtKey, qtModifiers)) {
            for (const DeferredKey& d : m_deferredMods) {
                m_swallowedMods.insert(d.ev.usage);
                m_staleMods |= in::modifierBitFor(d.ev.usage);  // held, and no target ever saw it go down
            }
            m_deferredMods.clear();
            return true;
        }
        flushDeferredModifiers();
        return routeKey(rawEv, qtKey, qtModifiers, text);
    }
    if (m_desktopHooks->desktopKey(rawEv, qtKey, qtModifiers))
        return true;
    return routeKey(rawEv, qtKey, qtModifiers, text);
}

void ShellController::forwardMeta(const in::KeyEvent& press) {
    if (!localUiActive() && !m_backend->shielded())
        routeKey(press, Qt::Key_Meta, 0, {});
}

void ShellController::flushDeferredModifiers() {
    if (m_pendingMeta && (!m_desktop || m_captured)) {
        const auto meta = *m_pendingMeta;
        m_pendingMeta.reset();
        routeKey(meta.ev, meta.qtKey, meta.qtModifiers, {});
    }
    if (m_deferredMods.empty())
        return;
    const std::vector<DeferredKey> held = std::move(m_deferredMods);
    m_deferredMods.clear();
    for (const DeferredKey& d : held) {
        m_staleMods &= ~in::modifierBitFor(d.ev.usage);
        routeKey(d.ev, d.qtKey, d.qtModifiers, QString());
    }
}

bool ShellController::routeKey(const in::KeyEvent& rawEv, int qtKey, int qtModifiers, const QString& text) {
    const std::uint32_t ownBit = in::modifierBitFor(rawEv.usage);
    in::KeyEvent ev = rawEv;
    const in::KeyChord leader = m_router.leader().config().leader;
    const bool leaderChord = ev.pressed && ev.usage == leader.key &&
                             ((ev.modifiers & in::kChordModMask) & ~ownBit) == (leader.mods & ~ownBit);
    if (m_staleMods != 0 && !ownBit && !m_router.leader().pending() && !leaderChord &&
        (ev.modifiers & m_staleMods) != 0) {
        ev.modifiers &= ~m_staleMods;
        ev.unicode = 0;  // the text Qt produced assumed the stale modifier; let the encoder derive it from the key
    }
    if (ev.pressed && !ev.repeat && qtKey == Qt::Key_V && qtModifiers == int(Qt::ControlModifier) && !leaderChord &&
        !m_router.leader().pending() && !m_activeWindow.isEmpty() && !localUiActive() && !m_textEntry &&
        m_backend->endpoint(m_targetEndpoint).value(S("hostClipboardReady")).toBool() &&
        ((m_desktop && m_settings && m_settings->localClipboardOffers() && m_filePaste &&
          m_filePaste(m_activeWindow)) ||
         m_backend->pasteLocalOffer(m_activeWindow))) {
        m_pasteShortcut = true;
        return true;
    }
    // remotewm::input resolves a binding on the Leader's own key (<Leader> Space with a Ctrl+Space Leader) and says
    // explicitly whether the event was consumed locally.
    const in::KeyOutcome outcome = m_router.routeKey(ev);
    const in::Actions& actions = outcome.actions;
    bool acted = false;  // a command ran or the Leader chord was passed through: not a cancellation
    for (const in::Action& a : actions)
        acted = acted || std::holds_alternative<in::InvokeCommand>(a) || std::holds_alternative<in::SendKey>(a);
    const bool consumed = outcome.consumedLocally();
    execute(actions);
    updateLeaderState(acted ? nullptr : "unbound");
    if (consumed)
        return true;
    if (m_textEntry && !(ev.pressed && qtKey == Qt::Key_Escape))
        return false;  // a native text field handles it
    if (localUiActive()) {
        if (ev.pressed)
            emit localKey(qtKey, qtModifiers, text);
        return true;
    }
    return true;  // forwarded by the router, or NoTarget: keys go nowhere, never to "the tile under the pointer"
                  // (§12.4)
}

bool ShellController::handleKey(QKeyEvent* ev) {
    return processKey(remotewm::shell::toKeyEvent(*ev, nowNs()), ev->key(), static_cast<int>(ev->modifiers().toInt()),
                      ev->text());
}

void ShellController::commitInputMethod(const QString& text) {
    if (localUiActive() || m_textEntry || m_backend->shielded() || m_router.leader().pending() ||
        m_targetEndpoint.isEmpty() || text.size() > 4096)
        return;
    // Only the final commit crosses the wire. kNoUsage is a stateless Unicode tap in the input router.
    for (const auto cp : text.toUcs4()) {
        if (cp < 0x20 || cp == 0x7f)
            continue;
        in::KeyEvent key{};
        key.usage = in::kNoUsage;
        key.unicode = cp;
        key.pressed = true;
        execute(m_router.routeKey(key).actions);
    }
}

bool ShellController::eventFilter(QObject* watched, QEvent* event) {
    auto* window = qobject_cast<QQuickWindow*>(watched);
    if (!window)
        return false;
    switch (event->type()) {
        case QEvent::KeyPress:
        case QEvent::KeyRelease:
            return handleKey(static_cast<QKeyEvent*>(event));
        case QEvent::ShortcutOverride:
            // Qt asks before treating a key as a shortcut; keys bound for the remote must never trigger local
            // shortcuts.
            if (!m_textEntry)
                event->accept();
            return false;
        case QEvent::WindowActivate: {
            const QVariant display = window->property("remotewmDisplayIndex");
            if (display.isValid()) {
                if (m_adapter)
                    m_adapter->setWindow(window);
                if (!m_activeWindow.isEmpty() && !m_desktop) {
                    m_activeWindow.clear();
                    syncTarget();
                }
                if (m_followActivation)
                    setUiDisplay(display.toInt());
            } else if (m_adapter && window->property("remotewmWindowId").isValid()) {
                m_adapter->setWindow(window);
            }
            if (display.isValid() || window->property("remotewmWindowId").isValid()) {
                m_hostActive = false;
                updateShortcutCapture();
            }
            return false;
        }
        case QEvent::Enter:
            // Desktop mode: the transient UI (launcher, switcher, palette) follows the pointer's display.
            if (m_desktop && window->property("remotewmDisplayIndex").isValid())
                setUiDisplay(window->property("remotewmDisplayIndex").toInt());
            return false;
        case QEvent::MouseMove:
        case QEvent::MouseButtonPress:
        case QEvent::MouseButtonRelease:
        case QEvent::Wheel: {
            if (event->type() != QEvent::MouseMove) {
                m_metaTapCandidate = false;
                m_captureMeta = in::kNoUsage;
            }
            if (m_desktop && event->type() == QEvent::MouseButtonPress &&
                window->property("remotewmDisplayIndex").isValid())
                setUiDisplay(window->property("remotewmDisplayIndex").toInt());
            if (!(m_captured && m_relative))
                return false;
            // Relative (raw) pointer: deltas only, pointer pinned to the window centre; nothing reaches local chrome.
            const auto target = m_router.activeTarget();
            if (!target)
                return true;
            in::PointerEvent pe;
            pe.over = target;
            pe.timeNs = nowNs();
            if (event->type() == QEvent::Wheel) {
                auto* w = static_cast<QWheelEvent*>(event);
                pe.kind = in::PointerEvent::Kind::Wheel;
                pe.wheelX = w->angleDelta().x();
                pe.wheelY = w->angleDelta().y();
            } else {
                auto* m = static_cast<QMouseEvent*>(event);
                const QPoint centre = window->mapToGlobal(QPoint(window->width() / 2, window->height() / 2));
                if (event->type() == QEvent::MouseMove) {
                    if (m_adapter && m_adapter->nativeRelativeMotion())
                        return true;  // deltas come from the platform's relative-pointer events instead
                    const QPointF d = m->globalPosition() - QPointF(centre);
                    if (qAbs(d.x()) < 0.5 && qAbs(d.y()) < 0.5)
                        return true;  // our own warp
                    pe.kind = in::PointerEvent::Kind::Move;
                    pe.dx = static_cast<int>(std::lround(d.x() * window->devicePixelRatio()));
                    pe.dy = static_cast<int>(std::lround(d.y() * window->devicePixelRatio()));
                    QCursor::setPos(centre);
                } else {
                    pe.kind = in::PointerEvent::Kind::Button;
                    pe.button = remotewm::shell::toButton(m->button());
                    pe.pressed = event->type() == QEvent::MouseButtonPress;
                }
            }
            execute(m_router.onPointer(pe));
            return true;
        }
        default:
            return false;
    }
}

// ---------------- pointer ----------------

void ShellController::pointerEvent(const QString& session, const QString& tileId, quint64, const QString&, int kind,
                                   double rx, double ry, int button, double wheelDx, double wheelDy) {
    in::PointerEvent pe;
    pe.timeNs = nowNs();
    pe.insideContent = rx >= 0 && ry >= 0;
    pe.x = static_cast<std::int32_t>(std::clamp(rx, 0.0, 65535.0));
    pe.y = static_cast<std::int32_t>(std::clamp(ry, 0.0, 65535.0));
    if (!session.isEmpty())
        pe.over = idFrom<remotewm::SessionId>(session);
    switch (kind) {
        case 1:
        case 2:
            pe.kind = in::PointerEvent::Kind::Button;
            pe.button = remotewm::shell::toButton(static_cast<Qt::MouseButton>(button));
            pe.pressed = kind == 1;
            if (pe.button == in::PointerButton::None)
                return;
            break;
        case 3:
            pe.kind = in::PointerEvent::Kind::Wheel;
            pe.wheelX = static_cast<std::int32_t>(std::clamp(wheelDx, -12000.0, 12000.0));
            pe.wheelY = static_cast<std::int32_t>(std::clamp(wheelDy, -12000.0, 12000.0));
            break;
        default:
            pe.kind = in::PointerEvent::Kind::Move;
            break;
    }
    m_pointerTile = tileId;
    if (m_router.hover().config().enabled && !m_tick.isActive())
        m_tick.start();
    execute(m_router.onPointer(pe));
    m_pointerTile.clear();
}

void ShellController::tilePointer(const QString& tileId, int kind, double rx, double ry, int, int button,
                                  double wheelDx, double wheelDy) {
    if (m_backend->shielded() || (m_captured && m_relative))
        return;
    const QVariantMap tile = m_workspace->tile(tileId);
    const QVariantMap ep = m_backend->endpoint(tile.value(S("endpointId")).toString());
    const QString session = ep.value(S("sessionId")).toString();
    if (m_router.leader().pending() || localUiActive())
        return;
    if (kind == 1 && !ep.value(S("identityState")).toString().isEmpty()) {  // clicking the blocking overlay = review
        m_workspace->focusTile(tileId);
        invoke(S("identity.review"), {{S("endpointId"), ep.value(S("id"))}});
        return;
    }
    // A tile whose endpoint cannot take input can still be focused (to wake / connect / inspect it).
    if (kind == 1 && tileId != m_workspace->focusedTileId() && (session.isEmpty() || !m_eligible.value(session))) {
        m_workspace->focusTile(tileId);
        return;
    }
    // Exclusive capture: only the captured tile's own coordinates mean anything.
    if (m_captured && tileId != m_workspace->focusedTileId())
        return;
    // Several tiles may show one session; only the focused tile's pointer is routed.
    if (kind != 1 && tileId != m_workspace->focusedTileId() && !m_router.hover().config().enabled)
        return;
    if (kind == 1 && tileId != m_workspace->focusedTileId() &&
        session == (m_router.requestedTarget() ? idString(*m_router.requestedTarget()) : QString())) {
        m_workspace->focusTile(tileId);
        return;
    }
    pointerEvent(session, tileId, 0, {}, kind, rx, ry, button, wheelDx, wheelDy);
}

void ShellController::windowPointer(const QString& windowId, int kind, double rx, double ry, int, int button,
                                    double wheelDx, double wheelDy) {
    if (m_backend->shielded() || !windowInput())
        return;
    if (m_desktop && (m_router.leader().pending() || localUiActive()))
        return;
    const QVariantMap win = m_backend->remoteWindows()->byId(windowId);
    if (win.isEmpty())
        return;
    if (win.value(S("popup")).toBool()) {
        // A menu / popup belongs to the window that owns input: its events carry the popup's own window id and
        // surface-local coordinates, but it never becomes the input target itself.
        const QVariantMap active = m_backend->remoteWindows()->byId(m_activeWindow);
        if (active.isEmpty() || active.value(S("sessionId")) != win.value(S("sessionId")))
            return;
    } else {
        if (kind == 1 && windowId != m_activeWindow) {
            windowActivated(windowId);
            if (!m_desktop || windowId != m_activeWindow)
                return;  // seamless: the activating click is not forwarded; desktop mode passes it on like a WM
        }
        if (windowId != m_activeWindow)
            return;
    }
    if (kind != 0)
        flushDeferredModifiers();  // Shift+click, Ctrl+wheel: the remote must see the modifier first
    m_pointerWindow = windowId;
    pointerEvent(win.value(S("sessionId")).toString(), {}, win.value(S("windowId")).toULongLong(),
                 win.value(S("surfaceId")).toString(), kind, rx, ry, button, wheelDx, wheelDy);
    m_pointerWindow.clear();
}

void ShellController::windowActivated(const QString& windowId) {
    const QVariantMap row = m_backend->remoteWindows()->byId(windowId);
    if (!windowInput() || windowId == m_activeWindow || row.isEmpty() || row.value(S("popup")).toBool())
        return;
    m_activeWindow = windowId;
    m_backend->windowCommand(windowId, S("focus"));
    syncTarget();
    emit inputOwnerChanged();
}

void ShellController::windowDeactivated(const QString& windowId) {
    if (windowId != m_activeWindow)
        return;
    m_activeWindow.clear();
    syncTarget();
    emit inputOwnerChanged();
}
