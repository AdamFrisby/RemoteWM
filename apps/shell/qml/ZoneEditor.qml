import QtQuick

// Keyboard zone editor for ultrawide layouts (§11.3, Epic 2.2). Number keys pick a template, H/L move the
// selected divider, Enter applies. Nothing is saved until "Save layout" is run.
Item {
    id: editor
    visible: shell.zoneEditOpen
    readonly property var templates: [
        { name: "66 / 34", cols: [66, 34] }, { name: "65 / 35", cols: [65, 35] }, { name: "50 / 50", cols: [50, 50] },
        { name: "Thirds", cols: [33.34, 33.33, 33.33] }, { name: "25 / 50 / 25", cols: [25, 50, 25] },
        { name: "50 / 25 / 25", cols: [50, 25, 25] }, { name: "Quarters", cols: [25, 25, 25, 25] }]
    property var cols: [66, 34]
    property string name: "66 / 34"
    property int divider: 0
    property bool custom: false
    onVisibleChanged: if (visible) pick(0)
    function pick(i) { cols = templates[i].cols.slice(); name = templates[i].name; divider = 0; custom = false }
    function nudge(delta) {
        if (cols.length < 2) return
        var c = cols.slice(), a = c[divider] + delta, b = c[divider + 1] - delta
        if (a < 10 || b < 10) return
        c[divider] = a; c[divider + 1] = b
        cols = c; custom = true
        name = c.map(function (v) { return Math.round(v) }).join(" / ")
    }
    function handleKey(key, mods, text) {
        var step = (mods & Qt.ShiftModifier) ? 5 : 1
        if (key === Qt.Key_Escape) shell.closeTransient()
        else if (key >= Qt.Key_1 && key < Qt.Key_1 + templates.length) pick(key - Qt.Key_1)
        else if (key === Qt.Key_H || key === Qt.Key_Left || key === Qt.Key_Minus) nudge(-step)
        else if (key === Qt.Key_L || key === Qt.Key_Right || key === Qt.Key_Plus || key === Qt.Key_Equal) nudge(step)
        else if (key === Qt.Key_Tab || key === Qt.Key_J || key === Qt.Key_Down) divider = (divider + 1) % Math.max(1, cols.length - 1)
        else if (key === Qt.Key_Backtab || key === Qt.Key_K || key === Qt.Key_Up) divider = (divider + Math.max(1, cols.length - 1) - 1) % Math.max(1, cols.length - 1)
        else if (key === Qt.Key_Return || key === Qt.Key_Enter) { var n = name, c = cols; shell.closeTransient(); shell.invoke("layout.template.apply", { name: n, columns: c }) }
    }
    function colX(i) { var x = 0; for (var k = 0; k < i; ++k) x += cols[k]; return x / 100 }

    Rectangle { anchors.fill: parent; color: Theme.alpha(Theme.bg, 0.86) }
    Accessible.role: Accessible.Dialog
    Accessible.name: "Zone editor. Layout " + name

    Item {
        id: preview
        anchors.fill: parent
        anchors.margins: Theme.gap
        anchors.bottomMargin: 132
        Repeater {
            model: editor.cols.length
            Rectangle {
                required property int index
                property var t: backend.tiles.count > index ? backend.tiles.get(index) : ({})
                property var ep: backend.endpointsById[t.endpointId || ""] || ({})
                x: editor.colX(index) * preview.width + 3
                width: editor.cols[index] / 100 * preview.width - 6
                height: preview.height
                radius: Theme.radius
                color: Theme.alpha(ep.colour || Theme.idle, 0.10)
                border.width: 2; border.color: ep.colour || Theme.lineStrong
                Hatch { anchors.fill: parent; anchors.margins: 2; stripe: ep.colour || Theme.idle; stripeOpacity: 0.06; spacing: 26; thickness: 8 }
                Column {
                    anchors.centerIn: parent; spacing: 6
                    Text { anchors.horizontalCenter: parent.horizontalCenter; text: Math.round(editor.cols[index]) + "%"; color: Theme.text; font.family: Theme.mono; font.pixelSize: Theme.fXxl; font.bold: true }
                    Text { anchors.horizontalCenter: parent.horizontalCenter; text: "Zone " + (index + 1) + (ep.name ? " · " + ep.name : " · empty") + (index === editor.cols.length - 1 && backend.tiles.count > editor.cols.length ? " + " + (backend.tiles.count - editor.cols.length) + " stacked" : ""); color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fMd }
                }
            }
        }
        Repeater {
            model: Math.max(0, editor.cols.length - 1)
            Rectangle {
                required property int index
                x: editor.colX(index + 1) * preview.width - width / 2
                width: index === editor.divider ? 8 : 4; height: preview.height
                radius: 2
                color: index === editor.divider ? Theme.local : Theme.lineStrong
                Rectangle {
                    visible: index === editor.divider
                    anchors.centerIn: parent; width: 84; height: 28; radius: 14; color: Theme.local
                    Text { anchors.centerIn: parent; text: "◀ H  L ▶"; color: Theme.textOnAccent; font.family: Theme.mono; font.pixelSize: Theme.fSm; font.bold: true }
                }
            }
        }
    }

    Rectangle {
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom; anchors.bottomMargin: Theme.s4
        width: Math.min(parent.width - 32, bar.implicitWidth + 40); height: 104
        radius: Theme.radiusLg; color: Theme.surface1; border.width: 1; border.color: Theme.alpha(Theme.local, 0.7)
        Column {
            id: bar
            anchors.centerIn: parent; spacing: 12
            Row {
                spacing: 10
                Text { text: "ZONE TEMPLATES"; color: Theme.local; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true; font.letterSpacing: 1.6; anchors.verticalCenter: parent.verticalCenter }
                Repeater {
                    model: editor.templates
                    Rectangle {
                        required property var modelData
                        required property int index
                        readonly property bool on: !editor.custom && editor.name === modelData.name
                        height: 34; width: tRow.implicitWidth + 16; radius: Theme.radius
                        color: on ? Theme.surface3 : Theme.surface0; border.width: on ? 2 : 1; border.color: on ? Theme.local : Theme.line
                        Accessible.role: Accessible.RadioButton
                        Accessible.name: "Template " + modelData.name
                        Accessible.checked: on
                        Row {
                            id: tRow
                            anchors.centerIn: parent; spacing: 7
                            KeyCap { text: index + 1; accent: parent.parent.on; implicitHeight: 18; anchors.verticalCenter: parent.verticalCenter }
                            Row {
                                spacing: 2; anchors.verticalCenter: parent.verticalCenter
                                Repeater { model: modelData.cols; Rectangle { required property var modelData; width: Math.max(4, modelData * 0.42); height: 14; radius: 1; color: Theme.textDim } }
                            }
                            Text { text: modelData.name; color: Theme.text; font.family: Theme.mono; font.pixelSize: Theme.fSm; anchors.verticalCenter: parent.verticalCenter }
                        }
                        MouseArea { anchors.fill: parent; onClicked: editor.pick(index) }
                    }
                }
            }
            Row {
                spacing: 14
                Text { text: "Current: " + editor.name + (editor.custom ? " (custom)" : ""); color: Theme.text; font.family: Theme.mono; font.pixelSize: Theme.fSm; font.bold: true; anchors.verticalCenter: parent.verticalCenter }
                Repeater {
                    model: [["1…7", "template"], ["H / L", "move divider 1%"], ["⇧ H / L", "5%"], ["Tab", "next divider"], ["Enter", "apply"], ["Esc", "cancel"]]
                    Row { required property var modelData; spacing: 5; KeyCap { text: modelData[0]; implicitHeight: 18 } Text { text: modelData[1]; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter } }
                }
            }
        }
    }
}
