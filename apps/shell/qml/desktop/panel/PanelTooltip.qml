import QtQuick

// One-line tooltip shared by the panel's buttons.
PanelPopup {
    id: tip
    property string text: ""
    property string detail: ""
    cardWidth: Math.ceil(Math.max(label.implicitWidth, sub.visible ? sub.implicitWidth : 0)) + 20
    cardHeight: sub.visible ? 46 : 28
    gap: 8
    card.radius: Theme.radius
    card.color: Theme.surface2
    Column {
        x: 10; anchors.verticalCenter: parent.verticalCenter; spacing: 2
        Text { id: label; text: tip.text; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: true }
        Text { id: sub; visible: tip.detail !== ""; text: tip.detail; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs }
    }
}
