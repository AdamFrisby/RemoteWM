import QtQuick

// Shown over (or instead of) the cached frame whenever the surface is not live (§10.3).
// Combines dimming, a stripe pattern, a text label and the frame age so it cannot be mistaken for live pixels.
Item {
    id: overlay
    property var ep: ({})
    property bool compact: width < 300 || height < 200
    readonly property string freshness: ep.freshness || "none"
    readonly property bool blocked: freshness === "blocked"
    readonly property color tone: Theme.stateColor(ep.state || "")
    visible: freshness !== "live" && freshness !== "quiet"
    // Age of the last frame: counted here from the instant core reported, so a stale tile visibly ages (§10.3).
    property double nowMs: Date.now()
    readonly property int ageSec: ep.lastFrameAt > 0 ? Math.max(0, Math.round((nowMs - ep.lastFrameAt) / 1000)) : (ep.frameAgeSec || 0)
    Timer { interval: 1000; repeat: true; running: overlay.visible && !headless && overlay.ep.lastFrameAt > 0; onTriggered: overlay.nowMs = Date.now() }

    Rectangle { anchors.fill: parent; color: overlay.blocked || overlay.freshness === "none" ? Theme.surface0 : "#000000"; opacity: overlay.blocked || overlay.freshness === "none" ? 1 : 0.62 }
    Hatch { anchors.fill: parent; stripe: overlay.tone; stripeOpacity: 0.10; spacing: 22; thickness: 7 }

    Rectangle {
        id: card
        anchors.centerIn: parent
        width: Math.min(parent.width - 24, overlay.compact ? 220 : 380)
        height: col.implicitHeight + (overlay.compact ? 16 : 28)
        radius: Theme.radiusLg
        color: Theme.alpha(Theme.surface1, 0.96)
        border.width: 1
        border.color: Theme.alpha(overlay.tone, 0.65)
        Accessible.role: Accessible.StaticText
        Accessible.name: (overlay.ep.name || "") + ": " + (overlay.ep.state || "") + ". " + notLive.text
        Column {
            id: col
            anchors.centerIn: parent
            width: parent.width - (overlay.compact ? 16 : 32)
            spacing: overlay.compact ? 4 : 8
            Row {
                spacing: 8
                anchors.horizontalCenter: parent.horizontalCenter
                Rectangle { width: 10; height: 10; radius: overlay.ep.state === "Sleeping" || overlay.ep.state === "Offline" ? 2 : 5; color: "transparent"; border.width: 2; border.color: overlay.tone; anchors.verticalCenter: parent.verticalCenter }
                Text { text: (overlay.ep.identityState === "unverified" ? "Identity not yet trusted" : (overlay.ep.state || "No signal")).toUpperCase(); color: overlay.tone; font.family: Theme.sans; font.pixelSize: overlay.compact ? Theme.fMd : Theme.fLg; font.bold: true; font.letterSpacing: 1.5 }
            }
            Text {
                id: notLive
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.WordWrap
                color: Theme.text
                font.family: Theme.sans
                font.pixelSize: overlay.compact ? Theme.fSm : Theme.fMd
                text: overlay.ep.identityState === "unverified" ? "Review to connect \u00b7 no remote image is shown"
                    : (overlay.ep.overlayText || "") !== "" ? overlay.ep.overlayText     // projection lifecycle (§11.10)
                    : overlay.blocked ? "No remote image is shown"
                    : overlay.freshness === "suppressed" ? "Output paused · image is not updating"
                    : overlay.freshness === "none" ? "No image received yet"
                    : "NOT LIVE · last frame " + Theme.ageLabel(overlay.ageSec) + " ago"
            }
            Text {
                width: parent.width
                visible: !overlay.compact && (overlay.ep.stateDetail || "") !== ""
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.WordWrap
                color: Theme.textDim
                font.family: Theme.sans
                font.pixelSize: Theme.fSm
                text: overlay.ep.stateDetail || ""
            }
            // Automatic re-attach round of a stale projection: one pip per attempt, the running one outlined.
            Row {
                id: reattach
                objectName: "reattachProgress"
                readonly property int attempt: overlay.ep.reattachAttempt || 0
                readonly property int max: overlay.ep.reattachMax || 0
                visible: overlay.ep.kind === "projection" && attempt > 0 && max > 0 && max <= 12
                spacing: 5
                anchors.horizontalCenter: parent.horizontalCenter
                Accessible.role: Accessible.ProgressBar
                Accessible.name: "Re-attach attempt " + attempt + " of " + max
                Repeater {
                    model: reattach.visible ? reattach.max : 0
                    Rectangle {
                        required property int index
                        width: overlay.compact ? 10 : 16; height: 4; radius: 2
                        color: index < reattach.attempt - 1 ? overlay.tone : "transparent"
                        border.width: 1
                        border.color: index < reattach.attempt ? overlay.tone : Theme.line
                    }
                }
            }
            Row {
                anchors.horizontalCenter: parent.horizontalCenter
                spacing: 8
                visible: !overlay.compact && !!overlay.ep.id && overlay.ep.kind !== "projection" &&
                         ["Offline", "Sleeping", "Reconnecting", "Identity changed", "Failed", "Locked"].includes(overlay.ep.state)
                PillButton {
                    readonly property bool review: !!overlay.ep.identityState || overlay.ep.state === "Identity changed"
                    readonly property bool wake: overlay.ep.state === "Sleeping" && !!overlay.ep.canWake
                    visible: overlay.ep.state !== "Locked"
                    text: review ? "Review identity" : wake ? "Wake" : "Retry"
                    onActivated: shell.invoke(review ? "identity.review" : wake ? "session.wake" : "session.reconnect", {endpointId: overlay.ep.id})
                }
                PillButton { text: "Details"; onActivated: shell.invoke("session.inspect", {endpointId: overlay.ep.id}) }
            }
            // macOS Screen Sharing: the worker waits (vnc.approval_timeout_s) for someone at the Mac to allow it.
            PillButton {
                visible: overlay.ep.state === "Waiting for approval"
                anchors.horizontalCenter: parent.horizontalCenter
                text: "Cancel"
                onActivated: backend.invokeCommand("session.disconnect", { endpointId: overlay.ep.id })
            }
            Row {
                visible: !overlay.compact && hint.text !== ""
                spacing: 6
                anchors.horizontalCenter: parent.horizontalCenter
                KeyCap { text: "<Leader>"; accent: true }
                KeyCap { text: overlay.ep.state === "Sleeping" ? "W" : (overlay.ep.identityState || "") !== "" || overlay.ep.state === "Identity changed" ? "E" : overlay.freshness === "suppressed" ? "Q" : overlay.ep.kind === "projection" && overlay.ep.state !== "Stale" && overlay.ep.state !== "Stopped" ? "E" : "R" }
                Text {
                    id: hint
                    anchors.verticalCenter: parent.verticalCenter
                    color: Theme.textDim
                    font.family: Theme.sans
                    font.pixelSize: Theme.fSm
                    text: overlay.ep.state === "Sleeping" ? (overlay.ep.canWake ? "wake" : "")
                        : (overlay.ep.identityState || "") !== "" || overlay.ep.state === "Identity changed" ? "or click: review identity"
                        : overlay.freshness === "suppressed" ? "resume output"
                        : overlay.ep.kind === "projection" ? (overlay.ep.needsConfirmation === true ? "inspect and confirm" : overlay.ep.state === "Stale" && overlay.ep.reattachAttempt > 0 ? "publish again now" : overlay.ep.state === "Stale" || overlay.ep.state === "Stopped" ? "publish again" : overlay.ep.state === "Starting" ? "" : "inspect " + (overlay.ep.sourceEndpointName || ""))
                        : overlay.ep.state === "Offline" ? "connect"
                        : overlay.ep.state === "Reconnecting" ? "retry now" : ""
                }
            }
        }
    }
}
