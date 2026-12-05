import QtQuick

// Application / window icon for the desktop surface: the image when the backend has one, otherwise a lettered
// tile tinted with the host colour (so two hosts' copies of one application still look different).
Item {
    id: icon
    property string source: ""
    property string name: ""
    property color tint: Theme.idle
    property int size: 18
    width: size; height: size
    Image {
        id: img
        anchors.fill: parent
        source: icon.source
        visible: status === Image.Ready
        fillMode: Image.PreserveAspectFit
        smooth: true
        sourceSize: Qt.size(icon.size * 2, icon.size * 2)
    }
    Rectangle {
        anchors.fill: parent
        visible: img.status !== Image.Ready
        radius: Math.round(icon.size * 0.26)
        color: Qt.tint(Theme.surface3, Theme.alpha(icon.tint, 0.35))
        border.width: 1; border.color: Theme.alpha(icon.tint, 0.7)
        Text {
            anchors.centerIn: parent
            text: (icon.name || "?").trim().charAt(0).toUpperCase()
            color: Theme.text
            font.family: Theme.sans; font.bold: true
            font.pixelSize: Math.max(8, Math.round(icon.size * 0.56))
        }
    }
}
