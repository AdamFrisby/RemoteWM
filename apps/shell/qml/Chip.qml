import QtQuick

Rectangle {
    id: chip
    property string text: ""
    property color fg: Theme.textDim
    property color bg: Theme.surface2
    property color stroke: "transparent"
    property bool mono: false
    property bool bold: false
    property int pad: 6
    implicitHeight: 18
    implicitWidth: label.implicitWidth + pad * 2
    radius: 4
    color: bg
    border.width: stroke.a > 0 ? 1 : 0
    border.color: stroke
    Accessible.role: Accessible.StaticText
    Accessible.name: chip.text
    Text {
        id: label
        anchors.centerIn: parent
        text: chip.text
        color: chip.fg
        font.family: chip.mono ? Theme.mono : Theme.sans
        font.pixelSize: Theme.fXs
        font.bold: chip.bold
        font.letterSpacing: chip.mono ? 0 : 0.4
    }
}
