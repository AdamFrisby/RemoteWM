import QtQuick
import QtQuick.Window
import QtQml.Models

Window {
    id: root
    width: initialWidth
    height: initialHeight
    visible: true
    color: Theme.bg
    title: "Remote Workspace Shell" + (backend.coreState === "demo" ? " — demo" : "")

    // Keys for local UI arrive from the shell controller (never through QML focus), in strict priority order.
    Connections {
        target: shell
        function onLocalKey(key, mods, text) {
            if (backend.shielded) curtain.handleKey(key, mods, text)
            else if (shell.identityOpen) identityDialog.handleKey(key, mods, text)
            else if (shell.paletteOpen) palette.handleKey(key, mods, text)
            else if (shell.addEndpointOpen) { if (key === Qt.Key_Escape) shell.closeTransient() }
            else if (shell.workspacesOpen) switcher.handleKey(key, mods, text)
            else if (shell.zoneEditOpen) zoneEditor.handleKey(key, mods, text)
            else if (shell.inspectorOpen) inspector.handleKey(key, mods, text)
            else if (shell.view === "overview") overview.handleKey(key, mods, text)
            else if (key === Qt.Key_Escape) shell.closeTransient()
        }
    }

    TopRail { id: rail; width: parent.width; height: Theme.railH; z: 5 }

    // Trust-zone banner for protected workspaces (§5.8): pattern + text, persistent.
    Item {
        id: banner
        y: rail.height
        width: parent.width
        height: backend.activeWorkspace.protectedZone ? 24 : 0
        visible: height > 0
        Accessible.role: Accessible.AlertMessage
        Accessible.name: backend.activeWorkspace.bannerText || ""
        Rectangle { anchors.fill: parent; color: "#2A1208" }
        Hatch { anchors.fill: parent; stripe: Theme.protectedZone; stripeOpacity: 0.5; spacing: 18; thickness: 6 }
        Rectangle {
            anchors.centerIn: parent; height: parent.height; width: bannerText.implicitWidth + 28; color: "#2A1208"
            Text { id: bannerText; anchors.centerIn: parent; text: "▲  " + (backend.activeWorkspace.bannerText || ""); color: Theme.protectedZone; font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: true; font.letterSpacing: 0.8 }
        }
    }

    Item {
        id: stage
        y: rail.height + banner.height
        width: parent.width - (inspector.visible ? inspector.width : 0)
        height: parent.height - y

        // Workspace view: tiles in their solved zones.
        Item {
            id: tilesLayer
            anchors.fill: parent
            anchors.margins: Theme.gap / 2
            visible: shell.view === "workspace" && !backend.seamless
            Repeater {
                model: backend.tiles
                Tile {
                    id: t
                    readonly property bool maxed: backend.maximisedTileId === item.id
                    visible: backend.maximisedTileId === "" || maxed
                    z: maxed ? 2 : focused ? 1 : 0
                    x: (maxed ? 0 : item.x * tilesLayer.width) + Theme.gap / 2
                    y: (maxed ? 0 : item.y * tilesLayer.height) + Theme.gap / 2
                    width: (maxed ? 1 : item.w) * tilesLayer.width - Theme.gap
                    height: (maxed ? 1 : item.h) * tilesLayer.height - Theme.gap
                    Behavior on x { enabled: !headless; NumberAnimation { duration: Theme.animMed; easing.type: Easing.OutCubic } }
                    Behavior on y { enabled: !headless; NumberAnimation { duration: Theme.animMed; easing.type: Easing.OutCubic } }
                    Behavior on width { enabled: !headless; NumberAnimation { duration: Theme.animMed; easing.type: Easing.OutCubic } }
                    Behavior on height { enabled: !headless; NumberAnimation { duration: Theme.animMed; easing.type: Easing.OutCubic } }
                }
            }
            Text {
                visible: backend.tiles.count === 0
                anchors.centerIn: parent
                text: backend.coreState === "connecting" ? "Waiting for rws-core\u2026 (start it, or run rws-shell --demo)" : backend.coreState === "lost" ? "Connection to rws-core lost \u00b7 reconnecting" : "This workspace has no tiles yet"
                color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fLg
            }
        }

        SeamlessDock { anchors.fill: parent; visible: backend.seamless && shell.view === "workspace" }
        OverviewView { id: overview; anchors.fill: parent }
        ZoneEditor { id: zoneEditor; anchors.fill: parent }
    }

    InspectorPanel { id: inspector; y: rail.height; height: parent.height - rail.height; anchors.right: parent.right; z: 4 }

    LeaderHud { id: hud; anchors.horizontalCenter: parent.horizontalCenter; anchors.bottom: parent.bottom; anchors.bottomMargin: Theme.s5; z: 8 }
    WorkspaceSwitcher { id: switcher; anchors.fill: parent; z: 9 }
    CommandPalette { id: palette; anchors.fill: parent; z: 10 }
    AddEndpointDialog { id: addEndpoint; anchors.fill: parent; z: 10 }
    IdentityDialog { id: identityDialog; anchors.fill: parent; z: 12 }
    Toasts { id: toastHost; anchors.right: parent.right; anchors.rightMargin: Theme.s4 + (inspector.visible ? inspector.width : 0); y: rail.height + banner.height + Theme.s4; z: 11; visible: !backend.shielded }
    ShieldCurtain { id: curtain; anchors.fill: parent; z: 20 }

    // Seamless application windows: one local frameless top-level per remote window, removed while shielded.
    Instantiator {
        model: backend.seamless && !backend.shielded ? backend.remoteWindows : null
        delegate: SeamlessWindow {}
    }
}
