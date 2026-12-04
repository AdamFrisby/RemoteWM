import QtQuick

Rectangle {
    id: cap
    property string text: ""
    property bool accent: false
    implicitHeight: 20
    implicitWidth: Math.max(22, label.implicitWidth + 10)
    radius: 4
    color: accent ? Theme.alpha(Theme.local, 0.16) : Theme.surface3
    border.width: 1
    border.color: accent ? Theme.alpha(Theme.local, 0.7) : Theme.lineStrong
    Accessible.role: Accessible.StaticText
    Accessible.name: "key " + cap.text
    Text {
        id: label
        anchors.centerIn: parent
        text: cap.text
        color: cap.accent ? Theme.local : Theme.text
        font.family: Theme.mono
        font.pixelSize: Theme.fSm
        font.bold: true
    }
}
