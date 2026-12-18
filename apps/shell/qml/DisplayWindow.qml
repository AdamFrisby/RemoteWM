import QtQuick
import QtQuick.Window

// One shell window per local display (design §20.2, DISP-001). Every window shares the same backend, workspace
// and shell objects; it draws the tiles the layout solver assigned to its display. Transient local UI (palette,
// dialogs, HUD) lives in the window of shell.uiDisplay; the status rail and the shield are on every display.
Window {
    id: root
    required property int displayIndex
    property string displayName: ""
    property bool fullscreenMode: false
    readonly property bool isUi: shell.uiDisplay === displayIndex
    property int remotewmDisplayIndex: displayIndex   // read by the shell's event filter
    visible: false   // shown by the window manager once placed on its display
    color: Theme.bg
    title: "RemoteWM" + (displayName !== "" ? " — " + displayName : "") + (backend.coreState === "demo" ? " — demo" : "")
    AgentBadge { anchors.right: parent.right; anchors.rightMargin: 8; y: 44; z: 8900 }
    InputComposition { anchors.horizontalCenter: parent.horizontalCenter; y: parent.height - 92; z: 6600 }
    flags: fullscreenMode ? (Qt.Window | Qt.FramelessWindowHint) : Qt.Window

    // The stage (window minus rail/banner/inspector) is where this display's zones resolve.
    function reportStage() {
        if (stage.width > 0 && stage.height > 0) workspace.setStageRect(displayIndex, root.x + stage.x, root.y + stage.y, stage.width, stage.height)
    }
    onXChanged: reportStage()
    onYChanged: reportStage()
    onDisplayIndexChanged: reportStage()
    Component.onCompleted: reportStage()

    // Keys for local UI arrive from the shell controller (never through QML focus), in strict priority order.
    Connections {
        target: shell
        enabled: root.isUi
        function onLocalKey(key, mods, text) {
            if (backend.shielded) curtain.handleKey(key, mods, text)
            else if (shell.identityOpen) identityDialog.handleKey(key, mods, text)
            else if (shell.paletteOpen) palette.handleKey(key, mods, text)
            else if (shell.addEndpointOpen || shell.enrolOpen || shell.onboardingOpen || shell.reportOpen) { if (key === Qt.Key_Escape) shell.closeTransient() }
            else if (shell.workspacesOpen) switcher.handleKey(key, mods, text)
            else if (shell.zoneEditOpen) zoneEditor.handleKey(key, mods, text)
            else if (shell.inspectorOpen) inspector.handleKey(key, mods, text)
            else if (shell.view === "overview") overview.handleKey(key, mods, text)
            else if (key === Qt.Key_Escape) shell.closeTransient()
        }
    }

    TopRail { id: rail; width: parent.width; height: Theme.railH; z: 5; displayName: root.displayName; isUi: root.isUi }

    // Trust-zone banner for protected workspaces (§5.8): pattern + text, persistent.
    Item {
        id: banner
        y: rail.height
        width: parent.width
        height: workspace.activeWorkspace.protectedZone ? 24 : 0
        visible: height > 0
        Accessible.role: Accessible.AlertMessage
        Accessible.name: workspace.activeWorkspace.bannerText || ""
        Rectangle { anchors.fill: parent; color: "#2A1208" }
        Hatch { anchors.fill: parent; stripe: Theme.protectedZone; stripeOpacity: 0.5; spacing: 18; thickness: 6 }
        Rectangle {
            anchors.centerIn: parent; height: parent.height; width: bannerText.implicitWidth + 28; color: "#2A1208"
            Text { id: bannerText; anchors.centerIn: parent; text: "▲  " + (workspace.activeWorkspace.bannerText || ""); color: Theme.protectedZone; font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: true; font.letterSpacing: 0.8 }
        }
    }

    Item {
        id: stage
        y: rail.height + banner.height
        width: parent.width - (inspector.visible ? inspector.width : 0)
        height: parent.height - y
        onWidthChanged: root.reportStage()
        onHeightChanged: root.reportStage()
        onYChanged: root.reportStage()

        // Workspace view: this display's tiles at the geometry remotewm::layout::solve produced (DIP inside the stage).
        Item {
            id: tilesLayer
            anchors.fill: parent
            visible: (shell.view === "workspace" || !root.isUi) && !(shell.seamless && root.isUi)
            readonly property int shown: {
                var n = 0, rev = workspace.tilesRevision
                for (var i = 0; i < workspace.tiles.count; ++i) {
                    var t = workspace.tiles.get(i)
                    if (t.displayIndex === root.displayIndex && t.visible) ++n
                }
                return n
            }
            Repeater {
                model: workspace.tiles
                Loader {
                    id: slot
                    required property var item
                    readonly property bool mine: item.displayIndex === root.displayIndex && item.visible === true
                    active: mine
                    z: item.z + (workspace.focusedTileId === item.id ? 1 : 0)
                    x: item.x + Theme.gap / 2
                    y: item.y + Theme.gap / 2
                    width: Math.max(1, item.w - Theme.gap)
                    height: Math.max(1, item.h - Theme.gap)
                    Behavior on x { enabled: Theme.motion && !headless; NumberAnimation { duration: Theme.animMed; easing.type: Easing.OutCubic } }
                    Behavior on y { enabled: Theme.motion && !headless; NumberAnimation { duration: Theme.animMed; easing.type: Easing.OutCubic } }
                    Behavior on width { enabled: Theme.motion && !headless; NumberAnimation { duration: Theme.animMed; easing.type: Easing.OutCubic } }
                    Behavior on height { enabled: Theme.motion && !headless; NumberAnimation { duration: Theme.animMed; easing.type: Easing.OutCubic } }
                    sourceComponent: Tile { item: slot.item; anchors.fill: parent }
                }
            }
            Text {
                visible: tilesLayer.shown <= 0
                anchors.centerIn: parent
                horizontalAlignment: Text.AlignHCenter
                text: backend.coreState === "connecting" ? "Waiting for remotewm-core… (start it, or run remotewm-shell --demo)"
                    : backend.coreState === "lost" ? "Connection to remotewm-core lost · reconnecting"
                    : workspace.tiles.count === 0 ? "This workspace has no tiles yet"
                    : "No tile is assigned to this display\n<Leader> T edits its zones"
                color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fLg
            }
        }

        SeamlessDock { anchors.fill: parent; visible: shell.seamless && shell.view === "workspace" && root.isUi }
        OverviewView { id: overview; anchors.fill: parent; visible: shell.view === "overview" && root.isUi }
        ZoneEditor { id: zoneEditor; anchors.fill: parent; visible: shell.zoneEditOpen && workspace.editing && workspace.editDisplay === root.displayIndex }
    }

    InspectorPanel { id: inspector; y: rail.height; height: parent.height - rail.height; anchors.right: parent.right; z: 4; visible: shell.inspectorOpen && root.isUi }

    LeaderHud { id: hud; anchors.horizontalCenter: parent.horizontalCenter; anchors.bottom: parent.bottom; anchors.bottomMargin: Theme.s5; z: 8; visible: shell.hudVisible && root.isUi }
    WorkspaceSwitcher { id: switcher; anchors.fill: parent; z: 9; visible: shell.workspacesOpen && root.isUi }
    CommandPalette { id: palette; anchors.fill: parent; z: 10; visible: shell.paletteOpen && root.isUi }
    AddEndpointDialog { id: addEndpoint; anchors.fill: parent; z: 10; visible: shell.addEndpointOpen && root.isUi }
    EnrolDialog { id: enrolDialog; anchors.fill: parent; z: 10; visible: shell.enrolOpen && root.isUi }
    IdentityDialog { id: identityDialog; anchors.fill: parent; z: 12; visible: shell.identityOpen && root.isUi }
    OnboardingDialog { anchors.fill: parent; z: 11; visible: shell.onboardingOpen && root.isUi }
    ReportDialog { anchors.fill: parent; z: 11; visible: shell.reportOpen && root.isUi }
    Toasts { id: toastHost; anchors.right: parent.right; anchors.rightMargin: Theme.s4 + (inspector.visible ? inspector.width : 0); y: rail.height + banner.height + Theme.s4; z: 11; visible: !backend.shielded && root.isUi }
    TransferBadge { anchors.fill: parent; z: 13; visible: root.isUi }                 // file drag and drop (ADR 0012)
    TransferConfirmDialog { anchors.fill: parent; z: 14; visible: !!(typeof transfers !== "undefined" && transfers.confirmation.id) && root.isUi }
    ShieldCurtain { id: curtain; anchors.fill: parent; z: 20 }
}
