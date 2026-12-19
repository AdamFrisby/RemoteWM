import QtQuick

// One task bar entry: a pinned launcher and/or the running windows of one application on one host.
// The host colour is the indicator on the screen edge (short = running, full = active, segments = several windows).
Item {
    id: task
    property var entry: null               // row of desktop.taskbarEntries
    property var windows: []               // rows of desktop.windows for entry.windowIds
    property bool labelled: true           // false: icon only
    property bool showHostLabel: true
    property string edge: "bottom"         // screen edge the bar sits on
    property bool dragging: false
    property bool menuOpen: false
    readonly property bool hovered: mouse.containsMouse
    readonly property bool running: !!entry && !!entry.running
    readonly property bool active: !!entry && !!entry.active
    readonly property bool urgent: !!entry && !!entry.urgent && !active
    readonly property int windowCount: entry && entry.windowIds ? entry.windowIds.length : 0
    readonly property color hostColor: entry && entry.hostColor ? entry.hostColor : Theme.idle
    readonly property bool allMinimised: {
        if (!running || windows.length === 0) return false
        for (var i = 0; i < windows.length; ++i) if (!windows[i].minimised) return false
        return true
    }
    readonly property var otherClient: {
        for (var i = 0; i < windows.length; ++i) if (windows[i].focusedByOther) return windows[i]
        return null
    }
    readonly property string title: {
        if (!entry) return ""
        if (entry.name && entry.name !== "Unknown") return entry.name
        if (windowCount === 1 && windows.length === 1 && windows[0].title) return windows[0].title
        return entry.appKey || ""
    }
    readonly property int iconSize: Math.max(16, Math.min(32, Math.round(height * 0.5 / 2) * 2))
    signal primary()
    signal middle()
    signal contextRequested()
    signal wheelStep(int dir)
    signal dragStarted(real grabX)
    signal dragMoved(real sceneX, real sceneY)
    signal dragFinished(real sceneX, real sceneY)
    signal dragCancelled()

    activeFocusOnTab: true
    Accessible.role: Accessible.Button
    Accessible.focusable: true
    Accessible.name: (entry ? (entry.name || "") : "") + " on " + (entry ? (entry.endpointName || "") : "")
                     + (running ? ", " + PanelFormat.count(windowCount, "window") : ", pinned")
                     + (active ? ", active" : "") + (urgent ? ", needs attention" : "")
    Accessible.onPressAction: task.primary()
    Keys.onPressed: (e) => {
        if (e.key === Qt.Key_Return || e.key === Qt.Key_Enter || e.key === Qt.Key_Space) { task.primary(); e.accepted = true }
        else if (e.key === Qt.Key_Menu || (e.key === Qt.Key_F10 && (e.modifiers & Qt.ShiftModifier))) { task.contextRequested(); e.accepted = true }
    }

    Rectangle {
        id: plate
        anchors.fill: parent
        anchors.topMargin: 3; anchors.bottomMargin: 3
        radius: Theme.radius
        color: task.dragging ? Theme.surface3
             : task.active ? Theme.surface3
             : mouse.pressed ? Theme.surface3
             : task.hovered || task.menuOpen ? Theme.surface2
             : task.running ? Theme.alpha(Theme.surface2, 0.55) : "transparent"
        border.width: task.activeFocus || task.active || task.dragging ? 1 : 0
        border.color: task.activeFocus ? Theme.focusMarker : Theme.lineStrong
        Behavior on color { ColorAnimation { duration: Theme.animFast } }
        // Urgent: a pulsing wash; with reduced motion a steady one.
        Rectangle {
            id: wash
            anchors.fill: parent; radius: parent.radius
            color: Theme.warn
            visible: task.urgent
            opacity: 0.22
            SequentialAnimation on opacity {
                running: task.urgent && Theme.motion
                loops: Animation.Infinite
                NumberAnimation { from: 0.08; to: 0.38; duration: 620; easing.type: Easing.InOutSine }
                NumberAnimation { from: 0.38; to: 0.08; duration: 620; easing.type: Easing.InOutSine }
            }
        }
    }

    // Host indicator on the screen edge.
    Item {
        id: indicator
        anchors.horizontalCenter: parent.horizontalCenter
        y: task.edge === "top" ? 0 : parent.height - height
        height: 3
        readonly property int pips: task.active || !task.running ? 1 : Math.min(3, Math.max(1, task.windowCount))
        readonly property int pipW: task.active ? Math.max(14, task.width - 16) : pips > 1 ? 6 : 14
        width: pips * pipW + (pips - 1) * 3
        visible: task.running
        opacity: task.allMinimised && !task.active ? 0.55 : 1
        Row {
            spacing: 3
            Repeater {
                model: indicator.pips
                Rectangle {
                    width: indicator.pipW; height: indicator.height; radius: 1.5
                    color: task.urgent ? Theme.warn : task.hostColor
                    Behavior on width { NumberAnimation { duration: Theme.animMed; easing.type: Easing.OutCubic } }
                }
            }
        }
    }

    Item {
        id: iconBox
        x: task.labelled ? 9 : Math.round((task.width - task.iconSize) / 2)
        anchors.verticalCenter: parent.verticalCenter
        width: task.iconSize; height: task.iconSize
        opacity: task.allMinimised && !task.active ? 0.7 : 1
        // Stack hint behind the icon for groups.
        Rectangle {
            visible: task.windowCount > 1
            x: 3; y: -3; width: parent.width; height: parent.height
            radius: Math.round(parent.width * 0.24)
            color: "transparent"; border.width: 1; border.color: Theme.alpha(task.hostColor, 0.7)
        }
        PanelIcon {
            size: task.iconSize
            source: task.entry && task.entry.iconUrl ? task.entry.iconUrl : ""
            name: task.entry ? (task.entry.name || task.entry.appKey || "") : ""
            tint: task.hostColor
        }
        // Host dot: attribution when there is no host label to read.
        Rectangle {
            visible: !task.labelled || !task.showHostLabel
            x: parent.width - 6; y: parent.height - 6
            width: 9; height: 9; radius: 3
            color: task.hostColor
            border.width: 1; border.color: Theme.surface0
        }
        // Window count in icon-only mode.
        Rectangle {
            visible: !task.labelled && task.windowCount > 1
            x: parent.width - 7; y: -6
            width: Math.max(14, countSmall.implicitWidth + 6); height: 14; radius: 7
            color: Theme.surface3; border.width: 1; border.color: Theme.lineStrong
            Text { id: countSmall; anchors.centerIn: parent; text: task.windowCount; color: Theme.text; font.family: Theme.mono; font.pixelSize: Theme.fXs; font.bold: true }
        }
        // Another client's keyboard focus is on one of these windows (ADR 0010 §4).
        Rectangle {
            visible: !!task.otherClient
            x: -4; y: -4; width: 9; height: 9; radius: 5
            color: task.otherClient && task.otherClient.focusClientColor ? task.otherClient.focusClientColor : Theme.info
            border.width: 1; border.color: Theme.surface0
        }
    }

    Item {
        id: labelBox
        visible: task.labelled
        anchors.left: iconBox.right; anchors.leftMargin: 8
        anchors.right: parent.right; anchors.rightMargin: countBadge.visible ? countBadge.width + 12 : 9
        anchors.verticalCenter: parent.verticalCenter
        readonly property bool twoLine: task.showHostLabel && task.height >= 38
        height: twoLine ? titleText.height + hostText.height + 1 : titleText.height
        Text {
            id: titleText
            width: parent.width
            text: task.title; textFormat: Text.PlainText; elide: Text.ElideRight
            color: task.active ? Theme.text : task.allMinimised ? Theme.textDim : Theme.text
            font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: task.active
        }
        Text {
            id: hostText
            visible: labelBox.twoLine
            y: titleText.height + 1
            width: parent.width
            text: task.entry ? (task.entry.endpointName || "") : ""; elide: Text.ElideRight
            color: Theme.highContrast ? Theme.textDim : Qt.tint(task.hostColor, Theme.alpha(Theme.text, 0.25))
            font.family: Theme.sans; font.pixelSize: Theme.fXs; font.letterSpacing: 0.3
        }
    }
    Rectangle {
        id: countBadge
        visible: task.labelled && task.windowCount > 1
        anchors.right: parent.right; anchors.rightMargin: 8
        anchors.verticalCenter: parent.verticalCenter
        width: Math.max(18, countText.implicitWidth + 8); height: 16; radius: 8
        color: Theme.surface3; border.width: 1; border.color: Theme.lineStrong
        Text { id: countText; anchors.centerIn: parent; text: task.windowCount; color: Theme.text; font.family: Theme.mono; font.pixelSize: Theme.fXs; font.bold: true }
    }

    MouseArea {
        id: mouse
        anchors.fill: parent
        hoverEnabled: true
        acceptedButtons: Qt.LeftButton | Qt.MiddleButton | Qt.RightButton
        property real pressX: 0
        property int wheelAcc: 0
        property bool moved: false
        onPressed: (m) => { pressX = m.x; moved = false }
        onPositionChanged: (m) => {
            if (!(pressedButtons & Qt.LeftButton)) return
            if (!moved && Math.abs(m.x - pressX) > 8) { moved = true; task.dragStarted(pressX) }
            if (moved) { var p = mapToItem(null, m.x, m.y); task.dragMoved(p.x, p.y) }
        }
        onReleased: (m) => {
            if (moved) { moved = false; var p = mapToItem(null, m.x, m.y); task.dragFinished(p.x, p.y); return }
            if (!containsMouse) return
            if (m.button === Qt.LeftButton) task.primary()
            else if (m.button === Qt.MiddleButton) task.middle()
            else if (m.button === Qt.RightButton) task.contextRequested()
        }
        onCanceled: if (moved) { moved = false; task.dragCancelled() }
        onWheel: (w) => {
            wheelAcc += w.angleDelta.y
            while (wheelAcc >= 120) { wheelAcc -= 120; task.wheelStep(-1) }
            while (wheelAcc <= -120) { wheelAcc += 120; task.wheelStep(1) }
        }
    }
}
