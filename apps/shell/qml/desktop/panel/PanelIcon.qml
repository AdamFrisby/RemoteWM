import QtQuick

// Application / window icon. Falls back to a lettered tile tinted with the host colour while there is no image.
Item {
    id: icon
    property string source: ""
    property string name: ""
    property color tint: Theme.idle
    property int size: 24
    readonly property bool hasImage: img.status === Image.Ready
    implicitWidth: size; implicitHeight: size
    width: size; height: size
    Image {
        id: img
        anchors.fill: parent
        source: icon.source
        visible: icon.hasImage
        fillMode: Image.PreserveAspectFit
        smooth: true; mipmap: true
        sourceSize: Qt.size(Math.ceil(icon.size * Screen.devicePixelRatio), Math.ceil(icon.size * Screen.devicePixelRatio))
    }
    Rectangle {
        anchors.fill: parent
        visible: !icon.hasImage
        radius: Math.round(icon.size * 0.24)
        color: Qt.tint(Theme.surface3, Theme.alpha(icon.tint, 0.28))
        border.width: 1; border.color: Theme.alpha(icon.tint, 0.55)
        Text {
            anchors.centerIn: parent
            text: PanelFormat.initial(icon.name)
            color: Theme.text
            font.family: Theme.sans; font.bold: true
            font.pixelSize: Math.max(8, Math.round(icon.size * 0.5))
        }
    }
}
