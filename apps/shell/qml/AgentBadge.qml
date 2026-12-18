import QtQuick

PillButton {
    visible: typeof agentServer !== "undefined" && agentServer.enabled
    text: visible ? agentServer.description + "  ·  Stop" : ""
    tone: Theme.warn
    Accessible.name: "Stop all agent access"
    onActivated: agentServer.stop()
}
