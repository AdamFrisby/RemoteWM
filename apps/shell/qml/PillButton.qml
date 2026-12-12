import QtQuick

Rectangle {
    id: btn
    property string text: ""
    property string keyHint: ""
    property bool enabledLook: true
    property color tone: Theme.text
    signal activated()
    activeFocusOnTab: enabledLook
    Keys.onPressed: event => {
        if (!enabledLook || (event.key !== Qt.Key_Return && event.key !== Qt.Key_Enter && event.key !== Qt.Key_Space))
            return
        event.accepted = true
        if (!event.isAutoRepeat) activated()
    }
    implicitHeight: 28
    implicitWidth: row.implicitWidth + 20
    radius: 14
    color: mouse.containsMouse && enabledLook ? Theme.surface3 : Theme.surface2
    border.width: activeFocus ? 2 : 1
    border.color: activeFocus ? Theme.local : enabledLook ? Theme.lineStrong : Theme.line
    opacity: enabledLook ? 1 : 0.5
    Accessible.role: Accessible.Button
    Accessible.name: btn.text + (btn.keyHint ? ", key " + btn.keyHint : "")
    Accessible.onPressAction: if (enabledLook) btn.activated()
    Row {
        id: row
        anchors.centerIn: parent
        spacing: 6
        KeyCap { visible: btn.keyHint !== ""; text: btn.keyHint; anchors.verticalCenter: parent.verticalCenter; implicitHeight: 18 }
        Text { text: btn.text; color: btn.tone; font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: true; anchors.verticalCenter: parent.verticalCenter }
    }
    MouseArea { id: mouse; anchors.fill: parent; hoverEnabled: true; onClicked: if (btn.enabledLook) btn.activated() }
}
