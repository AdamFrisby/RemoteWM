import QtQuick

// Hover timing for a non-modal PanelPopup: open after a short dwell, switch immediately between anchors while
// open, close shortly after the pointer has left both the anchor and the card.
QtObject {
    id: intent
    property PanelPopup popup: null
    property int openDelay: 380
    property int closeDelay: 220
    property bool suspended: false       // e.g. while dragging or while a menu is open
    property Item pendingAnchor: null
    property var pendingApply: null
    readonly property bool cardHovered: popup ? popup.hovered : false
    onCardHoveredChanged: {
        if (!popup || !popup.open || popup.modal) return
        if (cardHovered) closeTimer.stop()
        else closeTimer.restart()
    }
    onSuspendedChanged: if (suspended) cancel()

    function enter(anchor, apply) {
        if (suspended || !popup || (popup.open && popup.modal)) return   // a pinned (clicked) popup stays put
        pendingAnchor = anchor; pendingApply = apply
        closeTimer.stop()
        if (popup.open) openNow()
        else openTimer.restart()
    }
    function leave(anchor) {
        if (pendingAnchor !== anchor) return
        openTimer.stop()
        if (popup && popup.open) closeTimer.restart()
    }
    function openNow() {
        openTimer.stop()
        if (!pendingAnchor || !popup) return
        if (pendingApply) pendingApply()
        popup.show(pendingAnchor)
    }
    function cancel() {
        openTimer.stop(); closeTimer.stop()
        if (popup) popup.close()
    }
    readonly property Timer openTimer: Timer { interval: intent.openDelay; onTriggered: intent.openNow() }
    readonly property Timer closeTimer: Timer {
        interval: intent.closeDelay
        onTriggered: if (intent.popup && !intent.popup.hovered && !intent.popup.modal) intent.popup.close()
    }
}
