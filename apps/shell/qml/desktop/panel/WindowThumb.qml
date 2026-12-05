import QtQuick

// Thumbnail of one remote window. THE one place live thumbnails plug in: when the desktop object offers
// `thumbnailSource(windowId)` (DesktopController does), its result is shown instead of the placeholder —
//   * an Item         -> mirrored with a ShaderEffectSource (the window's live content item), or
//   * a string / url  -> drawn with an Image (software scene graph: an image:// snapshot of the latest frame,
//                        re-requested every `refreshMs` while the thumbnail is visible).
// When it returns nothing the placeholder is the window's icon and title on its host colour.
Item {
    id: thumb
    property var desktop: null
    property var win: null                 // row of desktop.windows
    property color hostColor: win && win.hostColor ? win.hostColor : Theme.idle
    property int revision: 0               // bump to re-query the source
    property int refreshMs: 500
    readonly property string windowId: win && win.id !== undefined ? String(win.id) : ""
    // Depends on the window id and the revision only: a row update (title, geometry) must not take a new snapshot.
    readonly property var live: {
        revision
        if (!desktop || windowId === "" || typeof desktop.thumbnailSource !== "function") return null
        var s = desktop.thumbnailSource(windowId)
        return s ? s : null
    }
    Timer { interval: Math.max(100, thumb.refreshMs); repeat: true; running: thumb.visible && thumb.liveIsUrl; onTriggered: thumb.revision++ }
    readonly property bool liveIsItem: !!live && typeof live === "object" && live.width !== undefined
    readonly property bool liveIsUrl: !!live && !liveIsItem && String(live) !== ""
    readonly property bool showingLive: (liveIsUrl && image.status === Image.Ready) || liveIsItem
    // Fit the window's aspect ratio into the box.
    readonly property real aspect: win && win.w > 0 && win.h > 0 ? win.w / win.h : 16 / 10
    readonly property int fitW: Math.round(Math.min(width, height * aspect))
    readonly property int fitH: Math.round(Math.min(height, width / aspect))

    Rectangle {
        id: frame
        anchors.centerIn: parent
        width: thumb.fitW; height: thumb.fitH
        radius: 4
        color: Qt.tint(Theme.surface2, Theme.alpha(thumb.hostColor, 0.22))
        border.width: 1; border.color: Theme.alpha(thumb.hostColor, 0.6)
        opacity: thumb.win && thumb.win.minimised ? 0.55 : 1
        clip: true
        // Placeholder: a title strip in the host colour, the icon and the title.
        Rectangle { visible: !thumb.showingLive; width: parent.width; height: Math.max(3, Math.round(parent.height * 0.06)); color: Theme.alpha(thumb.hostColor, 0.85) }
        Column {
            visible: !thumb.showingLive
            anchors.centerIn: parent; spacing: 6
            width: parent.width - 16
            PanelIcon {
                anchors.horizontalCenter: parent.horizontalCenter
                size: Math.max(16, Math.min(40, Math.round(frame.height * 0.36)))
                source: thumb.win && thumb.win.iconUrl ? thumb.win.iconUrl : ""
                name: thumb.win ? (thumb.win.title || thumb.win.appKey || "") : ""
                tint: thumb.hostColor
            }
            Text {
                width: parent.width
                visible: frame.height >= 70
                horizontalAlignment: Text.AlignHCenter
                text: thumb.win ? (thumb.win.title || "") : ""
                elide: Text.ElideRight; maximumLineCount: 2; wrapMode: Text.Wrap
                color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs
            }
        }
        Image {
            id: image
            anchors.fill: parent; anchors.margins: 1
            visible: thumb.liveIsUrl && status === Image.Ready
            source: thumb.liveIsUrl ? thumb.live : ""
            fillMode: Image.PreserveAspectFit
            cache: false; smooth: true; mipmap: true   // synchronous: no flash between snapshots
        }
        ShaderEffectSource {
            anchors.fill: parent; anchors.margins: 1
            visible: thumb.liveIsItem
            sourceItem: thumb.liveIsItem ? thumb.live : null
            live: visible; smooth: true; mipmap: true
        }
    }
}
