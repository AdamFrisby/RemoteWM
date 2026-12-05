import QtQuick

// Popup card attached to an item of the panel. It reparents itself to an overlay layer (the scene root unless
// `overlay` is given) so it can extend beyond the bar, positions itself above or below its anchor and stays
// inside the overlay. `modal` adds an outside-press catcher; non-modal popups are driven by hover (HoverIntent).
Item {
    id: popup
    property Item overlay: null
    property Item anchorItem: null
    property string edge: "above"      // side of the anchor the card opens on: "above" | "below"
    property string align: "center"    // "start" | "center" | "end" along the bar
    property bool open: false
    property bool modal: false
    property int gap: 6
    property int margin: 8
    property int cardWidth: 200
    property int cardHeight: 100
    property alias card: card
    readonly property bool hovered: hover.hovered
    default property alias content: card.data
    signal closed()

    visible: open || card.opacity > 0.01
    z: 100000
    anchors.fill: parent

    function resolveOverlay() {
        if (overlay) return overlay
        var p = anchorItem || popup.parent
        while (p && p.parent) p = p.parent
        return p
    }
    function show(anchor) {
        if (anchor) anchorItem = anchor
        var o = resolveOverlay()
        if (o && popup.parent !== o) popup.parent = o
        place()
        open = true
    }
    function close() {
        if (!open) return
        open = false
        closed()
    }
    function place() {
        if (!anchorItem || !popup.parent) return
        var p = anchorItem.mapToItem(popup, 0, 0)
        var x = align === "start" ? p.x : align === "end" ? p.x + anchorItem.width - cardWidth : p.x + (anchorItem.width - cardWidth) / 2
        var y = edge === "above" ? p.y - gap - cardHeight : p.y + anchorItem.height + gap
        card.x = Math.round(Math.max(margin, Math.min(popup.width - cardWidth - margin, x)))
        card.y = Math.round(Math.max(margin, Math.min(popup.height - cardHeight - margin, y)))
    }
    onCardWidthChanged: place()
    onCardHeightChanged: place()
    onWidthChanged: place()
    onHeightChanged: place()
    onEdgeChanged: place()

    MouseArea {
        anchors.fill: parent
        enabled: popup.modal && popup.open
        acceptedButtons: Qt.AllButtons
        onPressed: popup.close()
        onWheel: (w) => { w.accepted = true }
    }
    Rectangle {
        id: card
        width: popup.cardWidth; height: popup.cardHeight
        radius: Theme.radiusLg
        color: Theme.surface1
        border.width: 1; border.color: Theme.lineStrong
        opacity: popup.open ? 1 : 0
        Behavior on opacity { NumberAnimation { duration: Theme.animFast } }
        transform: Translate {
            y: popup.open || !Theme.motion ? 0 : popup.edge === "above" ? 6 : -6
            Behavior on y { NumberAnimation { duration: Theme.animMed; easing.type: Easing.OutCubic } }
        }
        Accessible.role: Accessible.PopupMenu
        // Dark halo so the card separates from bright remote windows without a shader.
        Rectangle {
            z: -1
            anchors.fill: parent; anchors.margins: -2
            radius: card.radius + 2
            color: "transparent"
            border.width: 2; border.color: Theme.alpha(Theme.bg, 0.55)
        }
        MouseArea { anchors.fill: parent; acceptedButtons: Qt.AllButtons; onWheel: (w) => { w.accepted = true } }
        HoverHandler { id: hover }
    }
}
