import QtQuick

// Drop target over a remote surface (ADR 0012): local files dropped here go to the endpoint through core. The
// cursor badge (TransferBadge) says what will happen; hovering > 300 ms starts the transfer ahead of the drop.
// `target`: {windowId: remote window row id} for desktop-mode windows, {sessionId, endpointId} for a tile.
DropArea {
    id: zone
    property var target: ({})
    property Item surface: null           // RemoteSurface: maps the drop point to remote pixels
    readonly property var xfer: typeof transfers !== "undefined" ? transfers : null
    readonly property bool hovering: containsDrag
    keys: ["text/uri-list", "application/x-remotewm-transfer"]

    function relayOf(ev) {
        return ev.formats && ev.formats.indexOf("application/x-remotewm-transfer") >= 0 ? ev.getDataAsString("application/x-remotewm-transfer") : ""
    }
    function scene(ev) { return zone.mapToItem(null, ev.x, ev.y) }

    onEntered: (drag) => {
        if (!xfer) { drag.accepted = false; return }
        var p = scene(drag)
        // Always take the drag (so the badge can say why a target refuses); refused drops are declined on release.
        var d = xfer.dragEnter(zone.target, drag.urls, drag.formats, p.x, p.y, relayOf(drag))
        drag.accept(d.kind === "refuse" ? Qt.IgnoreAction : Qt.CopyAction)
    }
    onPositionChanged: (drag) => { if (xfer) { var p = scene(drag); xfer.dragMove(p.x, p.y) } }
    onExited: if (xfer) xfer.dragLeave()
    onDropped: (drop) => {
        if (!xfer || !zone.surface) { drop.accepted = false; return }
        var sp = zone.mapToItem(zone.surface, drop.x, drop.y)
        var rp = zone.surface.mapToRemote(sp.x, sp.y, true)
        if (xfer.drop(zone.target, drop.urls, rp.x, rp.y, drop.x, drop.y, relayOf(drop))) {
            drop.accept(Qt.CopyAction)
        } else {
            drop.accepted = false
        }
    }
}
