import QtQuick

// Minimal task bar of the desktop surface, used when the panel components (qml/desktop/panel) are not built in:
// launcher button, virtual desktop pager, one button per (host, application) entry, host load and a clock.
// It only uses the DesktopController contract, like the full panel.
Rectangle {
    id: bar
    signal startClicked()
    readonly property bool popupOpen: false
    function closePopups() {}
    color: Theme.alpha(Theme.chrome("taskbar", Theme.surface1), 0.98)
    Rectangle { width: parent.width; height: 1; color: Theme.line; y: desktop.settings.taskbarPosition === "top" ? parent.height - 1 : 0 }
    Accessible.role: Accessible.ToolBar
    Accessible.name: "Task bar"

    Row {
        id: left
        x: 8; height: parent.height; spacing: 8
        Rectangle {
            objectName: "startButton"
            anchors.verticalCenter: parent.verticalCenter
            width: 38; height: parent.height - 10; radius: Theme.radius
            color: startArea.containsMouse ? Theme.surface3 : Theme.surface2
            border.width: 1; border.color: Theme.alpha(Theme.local, 0.6)
            Grid { anchors.centerIn: parent; columns: 2; spacing: 3; Repeater { model: 4; Rectangle { width: 7; height: 7; radius: 2; color: Theme.local } } }
            MouseArea { id: startArea; anchors.fill: parent; hoverEnabled: true; onClicked: { bar.startClicked(); desktop.launcherRequested() } }
            Accessible.role: Accessible.Button
            Accessible.name: "Application launcher"
        }
        Row {
            anchors.verticalCenter: parent.verticalCenter; spacing: 3
            Repeater {
                model: desktop.desktops
                Rectangle {
                    id: pg
                    required property var modelData
                    readonly property bool current: modelData.index === desktop.currentDesktop
                    width: 30; height: bar.height - 16; radius: 4
                    color: current ? Theme.alpha(Theme.local, 0.22) : pgArea.containsMouse ? Theme.surface3 : Theme.surface2
                    border.width: 1; border.color: current ? Theme.local : Theme.line
                    Text { anchors.centerIn: parent; text: pg.modelData.index + 1; color: pg.current ? Theme.local : Theme.textDim; font.family: Theme.mono; font.pixelSize: Theme.fSm; font.bold: true }
                    MouseArea { id: pgArea; anchors.fill: parent; hoverEnabled: true; onClicked: desktop.switchDesktop(pg.modelData.index) }
                    Accessible.role: Accessible.Button
                    Accessible.name: pg.modelData.name + ", " + pg.modelData.windowCount + " windows"
                }
            }
        }
        Rectangle { anchors.verticalCenter: parent.verticalCenter; width: 1; height: parent.height - 18; color: Theme.line }
    }

    Row {
        id: tasks
        anchors.left: left.right; anchors.leftMargin: 8
        height: parent.height; spacing: 4
        width: Math.max(0, right.x - x - 8); clip: true
        Repeater {
            model: desktop.taskbarEntries
            Rectangle {
                id: task
                required property var modelData
                readonly property color host: modelData.hostColor || Theme.idle
                objectName: "taskEntry"
                anchors.verticalCenter: parent.verticalCenter
                width: Math.min(200, Math.max(44, label.implicitWidth + 50)); height: bar.height - 10; radius: Theme.radius
                color: modelData.active ? Qt.tint(Theme.surface3, Theme.alpha(host, 0.25)) : taskArea.containsMouse ? Theme.surface3 : modelData.running ? Theme.surface2 : "transparent"
                border.width: 1; border.color: modelData.urgent ? Theme.warn : modelData.active ? Theme.alpha(host, 0.9) : modelData.running ? Theme.line : "transparent"
                AppIcon { x: 8; anchors.verticalCenter: parent.verticalCenter; size: 20; source: task.modelData.iconUrl || ""; name: task.modelData.name; tint: task.host }
                Text {
                    id: label
                    x: 36; width: parent.width - 44; elide: Text.ElideRight; anchors.verticalCenter: parent.verticalCenter
                    text: task.modelData.name + (task.modelData.windowIds.length > 1 ? "  ·" + task.modelData.windowIds.length : "")
                    color: task.modelData.running ? Theme.text : Theme.textDim
                    font.family: Theme.sans; font.pixelSize: Theme.fSm
                }
                // Host colour underline: which machine this entry's windows live on.
                Rectangle { visible: task.modelData.running; x: 8; y: parent.height - 4; width: parent.width - 16; height: 2; radius: 1; color: task.host }
                MouseArea {
                    id: taskArea
                    anchors.fill: parent; hoverEnabled: true
                    onClicked: {
                        var ids = task.modelData.windowIds
                        if (ids.length === 0) { desktop.launch(task.modelData.endpointId, task.modelData.appId); return }
                        // One window: toggle it. Several: walk through them.
                        if (ids.length === 1) { desktop.toggleMinimise(ids[0]); return }
                        var at = ids.indexOf(desktop.activeWindowId)
                        desktop.activate(ids[(at + 1) % ids.length])
                    }
                }
                Accessible.role: Accessible.Button
                Accessible.name: task.modelData.name + " on " + task.modelData.endpointName
            }
        }
    }

    Row {
        id: right
        anchors.right: parent.right; anchors.rightMargin: 10
        height: parent.height; spacing: 8
        Repeater {
            model: desktop.hosts
            Rectangle {
                id: hostChip
                required property var modelData
                visible: modelData.online === true
                anchors.verticalCenter: parent.verticalCenter
                height: 22; width: hostText.implicitWidth + 22; radius: 11
                color: Theme.surface2; border.width: 1; border.color: Theme.alpha(modelData.hostColor || Theme.idle, 0.7)
                Rectangle { x: 7; anchors.verticalCenter: parent.verticalCenter; width: 7; height: 7; radius: 4; color: hostChip.modelData.hostColor || Theme.idle }
                Text { id: hostText; x: 18; anchors.verticalCenter: parent.verticalCenter; text: (hostChip.modelData.hostname || hostChip.modelData.endpointName) + " " + Math.round(hostChip.modelData.cpuPct || 0) + "%"; color: Theme.textDim; font.family: Theme.mono; font.pixelSize: Theme.fXs }
                Accessible.name: hostChip.modelData.endpointName + ", CPU " + Math.round(hostChip.modelData.cpuPct || 0) + " percent"
            }
        }
        Text {
            id: clock
            property date now: new Date()
            anchors.verticalCenter: parent.verticalCenter
            text: Qt.formatTime(now, "HH:mm")
            color: Theme.text; font.family: Theme.mono; font.pixelSize: Theme.fMd
            Timer { interval: 10000; running: !headless; repeat: true; onTriggered: clock.now = new Date() }
        }
    }
}
