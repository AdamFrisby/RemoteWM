import QtQuick

// Appears only after a short delay in prefix mode (§12.1) and lists the available next keys by group.
Rectangle {
    id: hud
    property var groups: {
        var order = [], map = {}
        var hints = shell.leaderHints
        for (var i = 0; i < hints.length; ++i) {
            var h = hints[i]
            if (!map[h.group]) { map[h.group] = []; order.push(h.group) }
            map[h.group].push(h)
        }
        return order.map(function (g) { return { name: g, hints: map[g] } })
    }
    visible: shell.hudVisible
    width: Math.min(parent.width - 48, cols.implicitWidth + 40)
    height: cols.implicitHeight + 64
    radius: Theme.radiusLg
    color: Theme.alpha(Theme.surface1, 0.97)
    border.width: 1; border.color: Theme.alpha(Theme.local, 0.7)
    Accessible.role: Accessible.ToolTip
    Accessible.name: "Leader pending. Press a command key, or Escape to cancel. " + shell.leaderHints.length + " commands listed."

    Row {
        x: 20; y: 14; spacing: 8
        KeyCap { text: "<Leader>"; accent: true }
        Text { text: "pending — next key runs a local command; nothing is sent to the remote"; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm; anchors.verticalCenter: parent.verticalCenter }
    }
    Row {
        id: cols
        x: 20; y: 46
        spacing: 28
        Repeater {
            model: hud.groups
            Column {
                required property var modelData
                spacing: 5
                Text { text: modelData.name.toUpperCase(); color: Theme.local; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true; font.letterSpacing: 1.4 }
                Repeater {
                    model: modelData.hints
                    Row {
                        required property var modelData
                        spacing: 8
                        opacity: modelData.enabled ? 1 : 0.4
                        Item { width: 104; height: 20; KeyCap { anchors.right: parent.right; text: modelData.keys } }
                        Text { text: modelData.title; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm; anchors.verticalCenter: parent.verticalCenter }
                    }
                }
            }
        }
    }
}
