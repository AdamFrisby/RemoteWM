import QtQuick
import RemoteWM.Shell

// Visual harness of the desktop-mode panel: a mock desktop (wallpaper, a few remote-window stand-ins) with the
// real Taskbar and StartMenu on MockDesktop data. `scene` picks what is open; rendered to PNG by
// remotewm-panel-gallery (see capture.sh).
Item {
    id: root
    property string scene: "launcher"
    property bool highContrast: false
    width: 1920; height: 1080

    MockDesktop { id: mock; iconBase: "image://mockicon/" }
    readonly property bool barOnTop: mock.settings.taskbarPosition === "top"

    function find(item, name) {
        if (item === root) item = root.parent || root     // popups live in the scene root
        return findIn(item, name)
    }
    function findIn(item, name) {
        if (!item) return null
        if (item.objectName === name) return item
        for (var i = 0; i < item.children.length; ++i) { var hit = findIn(item.children[i], name); if (hit) return hit }
        return null
    }

    Rectangle {
        anchors.fill: parent
        gradient: Gradient {
            GradientStop { position: 0; color: Theme.surface2 }
            GradientStop { position: 1; color: Theme.bg }
        }
        Hatch { anchors.fill: parent; stripe: Theme.idle; stripeOpacity: 0.03; spacing: 48; thickness: 16 }
    }
    // Stand-ins for remote windows of the current desktop (the real ones belong to the window manager stream).
    Repeater {
        model: mock.windows.rows.filter(function (w) { return !w.minimised && w.desktop === mock.currentDesktop })
        Rectangle {
            required property var modelData
            x: modelData.x; y: modelData.y + (root.barOnTop ? 30 : 0); z: modelData.z
            width: modelData.w; height: modelData.h
            radius: 6
            color: Theme.surface1
            border.width: modelData.active ? 2 : 1; border.color: modelData.hostColor
            Rectangle {
                x: parent.border.width; y: parent.border.width; width: parent.width - 2 * parent.border.width; height: 30
                color: Qt.tint(Theme.surface2, Theme.alpha(modelData.hostColor, modelData.active ? 0.28 : 0.1))
                Rectangle { x: 10; anchors.verticalCenter: parent.verticalCenter; width: 9; height: 9; radius: 2; color: modelData.hostColor }
                Text { x: 28; anchors.verticalCenter: parent.verticalCenter; text: modelData.endpointName + "  ·  " + modelData.title; color: modelData.active ? Theme.text : Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm }
            }
            Column {
                x: 24; y: 56; spacing: 14
                Repeater { model: 7; Rectangle { required property int index; width: [420, 560, 380, 610, 300, 520, 450][index]; height: 10; radius: 5; color: Theme.surface2 } }
            }
        }
    }

    Taskbar {
        id: bar
        z: 1000
        width: root.scene === "overflow" ? 900 : parent.width
        y: root.barOnTop ? 0 : parent.height - height
        desktop: mock
        liveClock: false
        now: new Date(2026, 11, 5, 14, 32)
        calendarFirstDay: 1
        startMenuOpen: start.open
    }
    StartMenu { id: start; z: 900; anchors.fill: parent; desktop: mock; closeOnFocusLoss: false }

    function run() {
        Theme.highContrast = highContrast
        Theme.reducedMotion = true           // screenshots capture end states
        var s = scene
        if (s === "top") { mock.setSetting("taskbarPosition", "top"); start.show() }
        else if (s === "launcher") start.show()
        else if (s === "launcher-host") { start.selectedHost = "forge"; start.show() }
        else if (s === "launcher-search") { start.show(); start.query = "fire" }
        else if (s === "launcher-context") { start.show(); start.query = "firefox"; start.openContext(0, start.cellItem(0)) }
        else if (s === "preview") { var p = find(root, "taskPreview"); p.entryKey = "forge|code"; p.show(find(root, "task-forge|code")) }
        else if (s === "jumplist") bar.openJumpList(find(root, "task-atlas|firefox"))
        else if (s === "calendar") find(root, "calendar").openAt(find(root, "clock"))
        else if (s === "host") { var hp = find(root, "hostPopup"); hp.hostKey = "forge"; hp.show(find(root, "hostChip-forge")) }
        else if (s === "pager-menu") bar.openPagerMenu(1, find(root, "pagerCell-1"))
        else if (s === "overflow") bar.openOverflow()
        else if (s === "compact") mock.setSetting("showHostLabels", false)
    }
    Timer { interval: 120; running: true; onTriggered: root.run() }
}
