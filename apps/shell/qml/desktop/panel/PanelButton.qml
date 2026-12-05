import QtQuick

// Flat panel button: hover / pressed / checked wash, keyboard focus ring, Enter or Space activates.
Item {
    id: btn
    property bool checked: false
    property bool flat: true
    property string tooltip: ""
    property string accessibleName: tooltip
    property int inset: 3
    property int radius: Theme.radius
    property alias acceptedButtons: mouse.acceptedButtons
    readonly property bool hovered: mouse.containsMouse
    readonly property bool pressed: mouse.pressed
    default property alias content: holder.data
    signal activated()
    signal contextRequested()
    signal wheelStep(int dir)

    activeFocusOnTab: true
    Accessible.role: Accessible.Button
    Accessible.name: btn.accessibleName
    Accessible.focusable: true
    Accessible.onPressAction: btn.activated()
    Keys.onPressed: (e) => {
        if (e.key === Qt.Key_Return || e.key === Qt.Key_Enter || e.key === Qt.Key_Space) { btn.activated(); e.accepted = true }
        else if (e.key === Qt.Key_Menu || (e.key === Qt.Key_F10 && (e.modifiers & Qt.ShiftModifier))) { btn.contextRequested(); e.accepted = true }
    }
    Rectangle {
        anchors.fill: parent; anchors.margins: btn.inset
        radius: btn.radius
        color: btn.pressed ? Theme.surface3 : btn.checked ? Theme.surface3 : btn.hovered ? Theme.surface2 : "transparent"
        border.width: btn.activeFocus || btn.checked ? 1 : 0
        border.color: btn.activeFocus ? Theme.focusMarker : Theme.lineStrong
        Behavior on color { ColorAnimation { duration: Theme.animFast } }
    }
    Item { id: holder; anchors.fill: parent }
    MouseArea {
        id: mouse
        anchors.fill: parent
        hoverEnabled: true
        acceptedButtons: Qt.LeftButton | Qt.RightButton
        property int wheelAcc: 0
        onClicked: (m) => { if (m.button === Qt.RightButton) btn.contextRequested(); else btn.activated() }
        onWheel: (w) => {
            wheelAcc += w.angleDelta.y
            while (wheelAcc >= 120) { wheelAcc -= 120; btn.wheelStep(-1) }
            while (wheelAcc <= -120) { wheelAcc += 120; btn.wheelStep(1) }
        }
    }
}
