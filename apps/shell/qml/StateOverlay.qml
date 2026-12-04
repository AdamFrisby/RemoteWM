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
                text: overlay.ep.identityState === "unverified" ? "Review to connect \u00b7 no remote image is shown" : overlay.blocked ? "No remote image is shown"
                    : overlay.freshness === "suppressed" ? "Output paused · image is not updating"
                    : overlay.freshness === "none" ? "No image received yet"
                    : "NOT LIVE · last frame " + Theme.ageLabel(overlay.ep.frameAgeSec || 0) + " ago"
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
            Row {
                visible: !overlay.compact && hint.text !== ""
                spacing: 6
                anchors.horizontalCenter: parent.horizontalCenter
                KeyCap { text: "<Leader>"; accent: true }
                KeyCap { text: overlay.ep.state === "Sleeping" ? "W" : (overlay.ep.identityState || "") !== "" || overlay.ep.state === "Identity changed" ? "E" : overlay.freshness === "suppressed" ? "Q" : "R" }
                Text {
                    id: hint
                    anchors.verticalCenter: parent.verticalCenter
                    color: Theme.textDim
                    font.family: Theme.sans
                    font.pixelSize: Theme.fSm
                    text: overlay.ep.state === "Sleeping" ? (overlay.ep.canWake ? "wake" : "")
                        : (overlay.ep.identityState || "") !== "" || overlay.ep.state === "Identity changed" ? "or click: review identity"
                        : overlay.freshness === "suppressed" ? "resume output"
                        : overlay.ep.state === "Offline" ? "connect"
                        : overlay.ep.state === "Reconnecting" ? "retry now" : ""
                }
            }
        }
    }
}
