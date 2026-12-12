import QtQuick

Rectangle {
    id: panel
    property var previous: null
    property string summary: ""
    onVisibleChanged: { previous = null; summary = "" }
    width: output.implicitWidth + 24; height: output.implicitHeight + 16
    color: Theme.alpha(Theme.surface0, 0.94); radius: Theme.radius
    border.color: Theme.lineStrong
    Text {
        id: output
        anchors.centerIn: parent
        text: panel.summary
        textFormat: Text.PlainText
        color: Theme.text; font.family: Theme.mono; font.pixelSize: Theme.fSm
    }
    Timer {
        interval: 1000; running: panel.visible; repeat: true; triggeredOnStart: true
        onTriggered: {
            const id = desktop.activeWindowId
            const row = desktop.windows.byId(id)
            const ep = backend.endpointsById[row.endpointId] || ({})
            const m = ep.metrics || ({})
            const stats = desktop.performance()
            const last = panel.previous
            const time = Date.now()
            const elapsed = last && last.id === id ? (time - last.time) / 1000 : 0
            function rate(value, old, scale) {
                return elapsed > 0 && value >= old ? ((value - old) * scale / elapsed).toFixed(1) : "—"
            }
            const lines = [id ? (ep.name + " · " + (ep.displayTransport || ep.protocol) + " · " + stats.tier) : "No active window"]
            if (id && last) {
                lines.push("Window updates/s " + rate(stats.received, last.stats.received, 1) +
                           "   Age " + (stats.ageMs >= 0 ? Math.round(stats.ageMs) + " ms" : "—"))
                if (stats.presented > 0)
                    lines.push("All surfaces/s " + rate(stats.presented, last.stats.presented, 1) +
                               "   Render p95 " + stats.renderMs.toFixed(1) + " ms")
                if (m.codec) {
                    const ms = us => us ? (us / 1000).toFixed(1) + " ms" : "—"
                    lines.push(m.codec + "   Damage to capture " + ms(m.captureUs) + "   Encode " + ms(m.encodeUs))
                    lines.push("Receive span " + ms(m.receiveUs) + "   Input ACK " + ms(m.inputUs))
                }
                if (m.decoded !== undefined) {
                    lines.push("Decoded/s " + rate(m.decoded, last.metrics.decoded, 1) + "   Published/s " +
                               rate(m.published, last.metrics.published, 1) + "   Dropped " + m.dropped)
                    lines.push("Down " + rate(m.receivedBytes, last.metrics.receivedBytes, 0.000008) +
                               " Mbit/s   Decode " + (m.decodeUs / 1000).toFixed(1) + " ms")
                }
                if (ep.latencyMs >= 0) lines.push("Latency " + ep.latencyMs + " ms")
            }
            panel.summary = lines.join("\n")
            panel.previous = { id: id, time: time, metrics: m, stats: stats }
        }
    }
}
