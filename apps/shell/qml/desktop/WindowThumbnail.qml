import QtQuick
import RemoteWM.Render

// Live thumbnail of one desktop-mode window: a second RemoteSurface on the window's own surface (or its crop of
// the session surface), scaled to fit. Works with every scene graph backend, also for minimised windows and
// windows on other desktops (their stream is paused, so the last frame stays).
Item {
    id: thumb
    property string windowId: ""
    property int revision: 0     // bump to re-read the source (the window was resized)
    readonly property var info: { revision; return windowId !== "" ? desktop.thumbnailInfo(windowId) : ({}) }
    readonly property real aspect: info.width > 0 && info.height > 0 ? info.width / info.height : 1.6
    // The rectangle the pixels occupy inside this item.
    readonly property real fitW: Math.min(width, height * aspect)
    readonly property real fitH: Math.min(height, width / aspect)
    readonly property bool hasFrame: surface.hasFrame
    Rectangle {
        anchors.centerIn: parent
        width: Math.round(thumb.fitW); height: Math.round(thumb.fitH)
        color: Theme.surface0
        RemoteSurface {
            id: surface
            anchors.fill: parent
            surfaceId: thumb.info.surfaceId || ""
            sourceRect: thumb.info.sourceRect || Qt.rect(0, 0, 0, 0)
            fitMode: RemoteSurface.Stretch
            smoothSampling: true
            freshness: backend.shielded ? RemoteSurface.Shielded : RemoteSurface.Live
            live: true
            cursorOverlay: false
            Accessible.ignored: true
        }
    }
}
