import QtQuick

// Details of one host: load, CPU, memory, swap, uptime, windows and the clients attached to it.
PanelPopup {
    id: pop
    property var desktop: null
    property var host: null
    readonly property bool online: !!host && !!host.online
    readonly property color hostColor: host && host.hostColor ? host.hostColor : Theme.idle
    // Attached controllers: rows may carry `clients`, else the controller's presence(endpointId) is asked.
    readonly property var clients: {
        if (!host) return []
        if (host.clients) return host.clients
        if (desktop && typeof desktop.presence === "function") return desktop.presence(host.endpointId) || []
        return []
    }
    cardWidth: 304
    cardHeight: body.implicitHeight + 24

    component StatRow: Item {
        id: stat
        property string label: ""
        property string value: ""
        property string note: ""
        property real ratio: -1               // < 0: no meter
        property real warnAt: 0.75
        width: parent ? parent.width : 0
        height: ratio >= 0 ? 34 : 20
        Text { id: statLabel; text: stat.label; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm }
        Text {
            anchors.right: parent.right
            text: stat.value; color: Theme.text; font.family: Theme.mono; font.pixelSize: Theme.fSm
        }
        Text {
            visible: stat.note !== ""
            x: 64; text: stat.note; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs
            anchors.baseline: statLabel.baseline
        }
        LoadMeter { visible: stat.ratio >= 0; y: 22; width: parent.width; height: 4; value: Math.max(0, stat.ratio); warnAt: stat.warnAt; active: pop.online }
    }

    Column {
        id: body
        x: 14; y: 12; width: parent.width - 28
        spacing: 8
        Item {
            width: parent.width; height: 34
            Rectangle {
                id: badge
                width: 30; height: 30; radius: 7; y: 2
                color: pop.online ? pop.hostColor : "transparent"
                border.width: pop.online ? 0 : 2; border.color: pop.hostColor
                Text { anchors.centerIn: parent; text: PanelFormat.initial(pop.host ? pop.host.endpointName : ""); color: pop.online ? Theme.inkOn(parent.color) : pop.hostColor; font.family: Theme.sans; font.pixelSize: Theme.fMd; font.bold: true }
            }
            Column {
                anchors.left: badge.right; anchors.leftMargin: 10; anchors.verticalCenter: parent.verticalCenter
                width: parent.width - 40 - stateChip.width - 8
                Text { width: parent.width; elide: Text.ElideRight; text: pop.host ? (pop.host.endpointName || "") : ""; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fMd; font.bold: true }
                Text { width: parent.width; elide: Text.ElideRight; text: pop.host ? (pop.host.hostname || "") : ""; color: Theme.textFaint; font.family: Theme.mono; font.pixelSize: Theme.fXs }
            }
            Chip {
                id: stateChip
                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                text: pop.online ? "ONLINE" : "OFFLINE"; bold: true
                fg: pop.online ? Theme.live : Theme.idle
                bg: Theme.alpha(pop.online ? Theme.live : Theme.idle, 0.14)
            }
        }
        Rectangle { width: parent.width; height: 1; color: Theme.line }
        Text {
            visible: !pop.online || (pop.host && !pop.host.canLaunch)
            width: parent.width; wrapMode: Text.Wrap
            text: PanelLogic.hostReason(pop.host)
            color: Theme.warn; font.family: Theme.sans; font.pixelSize: Theme.fSm
        }
        Column {
            visible: pop.online
            width: parent.width; spacing: 6
            StatRow {
                label: "Load"; ratio: PanelLogic.loadRatio(pop.host)
                value: pop.host ? PanelFormat.load(pop.host.load1) + "  " + PanelFormat.load(pop.host.load5) + "  " + PanelFormat.load(pop.host.load15) : ""
                note: pop.host ? PanelFormat.cpus(pop.host.cpus) : ""
            }
            StatRow { label: "CPU"; ratio: pop.host ? (pop.host.cpuPct || 0) / 100 : 0; warnAt: 0.85; value: pop.host ? Math.round(pop.host.cpuPct || 0) + "%" : "" }
            StatRow {
                label: "Memory"; ratio: PanelLogic.memUsedRatio(pop.host); warnAt: 0.85
                value: pop.host ? PanelFormat.memoryUsage(pop.host.memTotal, pop.host.memAvailable) : ""
                note: pop.host ? PanelFormat.freeMemory(pop.host.memAvailable) : ""
            }
            StatRow {
                visible: !!pop.host && pop.host.swapTotal > 0
                label: "Swap"; warnAt: 0.5
                ratio: pop.host && pop.host.swapTotal > 0 ? 1 - (pop.host.swapFree || 0) / pop.host.swapTotal : 0
                value: pop.host ? PanelFormat.memoryUsage(pop.host.swapTotal, pop.host.swapFree) : ""
            }
            StatRow { label: "Uptime"; value: pop.host ? PanelFormat.uptime(pop.host.uptimeS) : "" }
            StatRow { label: "Windows"; value: pop.host ? String(pop.host.windows || 0) : "" }
        }
        Rectangle { visible: pop.clients.length > 0; width: parent.width; height: 1; color: Theme.line }
        Text { visible: pop.clients.length > 0; text: "ATTACHED CLIENTS"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true; font.letterSpacing: 1.1 }
        Column {
            visible: pop.clients.length > 0
            width: parent.width; spacing: 5
            Repeater {
                model: pop.clients
                Item {
                    required property var modelData
                    width: parent.width; height: 18
                    Rectangle { id: cdot; width: 9; height: 9; radius: 5; anchors.verticalCenter: parent.verticalCenter; color: modelData.color || Theme.info }
                    Text {
                        anchors.left: cdot.right; anchors.leftMargin: 8; anchors.verticalCenter: parent.verticalCenter
                        text: (modelData.name || "client") + (modelData.self ? "  (this client)" : "")
                        color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm
                    }
                    Text {
                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                        text: modelData.input ? "input" : "view only"
                        color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs
                    }
                }
            }
        }
    }
}
