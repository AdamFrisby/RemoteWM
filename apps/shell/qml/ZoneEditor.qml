import QtQuick

// Keyboard zone editor for one display (§11.3). Every operation — templates, split, edge nudging with snap lines,
// merge, rename, percentage entry, minimum size — is remotewm::layout's; this file only draws the working copy held by
// WorkspaceController and forwards keys. Nothing is saved until Enter (editApply → UpsertWorkspace).
Item {
    id: editor
    visible: shell.zoneEditOpen
    property string prompt: ""        // "" | "rename" | "percent"
    property string buffer: ""
    readonly property var zones: workspace.editZones
    readonly property var templates: workspace.editTemplates
    onVisibleChanged: { prompt = ""; buffer = "" }

    function selectedZone() { for (var i = 0; i < zones.length; ++i) if (zones[i].selected) return zones[i]; return null }
    function handleKey(key, mods, text) {
        var shift = (mods & Qt.ShiftModifier) !== 0
        if (prompt !== "") {
            if (key === Qt.Key_Escape) { prompt = ""; buffer = "" }
            else if (key === Qt.Key_Return || key === Qt.Key_Enter) {
                var ok = prompt === "rename" ? workspace.editRename(buffer) : workspace.editSetPercent(buffer)
                if (ok) { prompt = ""; buffer = "" }
            }
            else if (key === Qt.Key_Backspace) buffer = buffer.slice(0, -1)
            else if (text.length === 1 && text.charCodeAt(0) >= 32 && buffer.length < 64) buffer += text
            return
        }
        var step = shift ? 0.05 : 0.01
        if (key === Qt.Key_Escape) shell.closeTransient()
        else if (key >= Qt.Key_1 && key < Qt.Key_1 + Math.min(9, templates.length) && !shift) workspace.editApplyTemplate(templates[key - Qt.Key_1].name)
        else if (key === Qt.Key_Tab) workspace.editSelect(1)
        else if (key === Qt.Key_Backtab) workspace.editSelect(-1)
        else if (key === Qt.Key_H || key === Qt.Key_Left) workspace.editResize("auto-x", -step)
        else if (key === Qt.Key_L || key === Qt.Key_Right) workspace.editResize("auto-x", step)
        else if (key === Qt.Key_K || key === Qt.Key_Up) workspace.editResize("auto-y", -step)
        else if (key === Qt.Key_J || key === Qt.Key_Down) workspace.editResize("auto-y", step)
        else if (key === Qt.Key_S) workspace.editSplit(!shift, 0.5)
        else if (key === Qt.Key_M) workspace.editMerge()
        else if (key === Qt.Key_R) { var z = selectedZone(); prompt = "rename"; buffer = z ? z.name : "" }
        else if (key === Qt.Key_P || key === Qt.Key_Percent) {
            var s = selectedZone(); prompt = "percent"
            buffer = s ? Math.round(s.x * 100) + " " + Math.round(s.y * 100) + " " + Math.round(s.w * 100) + " " + Math.round(s.h * 100) : ""
        }
        else if (key === Qt.Key_Return || key === Qt.Key_Enter) { if (workspace.editApply()) shell.closeTransient() }
    }

    Rectangle { anchors.fill: parent; color: Theme.alpha(Theme.bg, 0.9) }
    Accessible.role: Accessible.Dialog
    Accessible.name: "Zone editor for this display. " + zones.length + " zones." + (workspace.editMessage !== "" ? " " + workspace.editMessage : "")

    Item {
        id: preview
        anchors.fill: parent
        anchors.margins: Theme.gap
        anchors.bottomMargin: 150
        // Snap lines the edges will catch on (other zone edges, quarters, thirds, halves).
        Repeater {
            model: workspace.editSnapLinesX
            Rectangle { required property var modelData; x: modelData * preview.width; width: 1; height: preview.height; color: Theme.alpha(Theme.local, 0.22) }
        }
        Repeater {
            model: workspace.editSnapLinesY
            Rectangle { required property var modelData; y: modelData * preview.height; height: 1; width: preview.width; color: Theme.alpha(Theme.local, 0.22) }
        }
        Repeater {
            model: editor.zones
            Rectangle {
                id: zoneRect
                required property var modelData
                required property int index
                readonly property color tint: modelData.colour || Theme.idle
                x: modelData.x * preview.width + 3
                y: modelData.y * preview.height + 3
                width: modelData.w * preview.width - 6
                height: modelData.h * preview.height - 6
                radius: Theme.radius
                color: Theme.alpha(tint, modelData.selected ? 0.18 : 0.08)
                border.width: modelData.selected ? 3 : 2
                border.color: modelData.selected ? Theme.focusMarker : (modelData.colour || Theme.lineStrong)
                Accessible.role: Accessible.ListItem
                Accessible.name: "Zone " + modelData.name + ", " + modelData.percent + ", aspect " + modelData.aspect + (modelData.endpointName ? ", shows " + modelData.endpointName : ", empty") + (modelData.selected ? ", selected" : "")
                Accessible.selected: modelData.selected
                Accessible.onPressAction: workspace.editSelectId(modelData.id)
                Hatch { anchors.fill: parent; anchors.margins: 3; stripe: zoneRect.tint; stripeOpacity: 0.06; spacing: 26; thickness: 8 }
                Column {
                    anchors.centerIn: parent; spacing: 5
                    width: parent.width - 16
                    Text { width: parent.width; horizontalAlignment: Text.AlignHCenter; elide: Text.ElideRight; text: modelData.percent; color: Theme.text; font.family: Theme.mono; font.pixelSize: zoneRect.width > 260 ? Theme.fXxl : Theme.fLg; font.bold: true }
                    Text { width: parent.width; horizontalAlignment: Text.AlignHCenter; elide: Text.ElideRight; text: modelData.name + " · " + modelData.aspect; color: Theme.textDim; font.family: Theme.mono; font.pixelSize: Theme.fSm }
                    Text { width: parent.width; horizontalAlignment: Text.AlignHCenter; elide: Text.ElideRight; text: modelData.endpointName ? modelData.endpointName : "empty"; color: modelData.endpointName ? Theme.text : Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fMd }
                }
                Rectangle {
                    visible: modelData.selected
                    anchors.horizontalCenter: parent.horizontalCenter; y: 8
                    width: selLabel.implicitWidth + 16; height: 20; radius: 10; color: Theme.focusMarker
                    Text { id: selLabel; anchors.centerIn: parent; text: "SELECTED · H J K L move its edges"; color: Theme.highContrast ? Theme.focusMarkerInk : Theme.textOnAccent; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true }
                }
                MouseArea { anchors.fill: parent; onClicked: workspace.editSelectId(modelData.id) }
            }
        }
    }

    Rectangle {
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom; anchors.bottomMargin: Theme.s4
        width: Math.min(parent.width - 32, Math.max(bar.implicitWidth + 40, 520)); height: 124
        radius: Theme.radiusLg; color: Theme.surface1; border.width: 1; border.color: Theme.alpha(Theme.local, 0.7)
        Column {
            id: bar
            anchors.centerIn: parent; spacing: 10
            Row {
                spacing: 8
                Text { text: "ZONE TEMPLATES"; color: Theme.local; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true; font.letterSpacing: 1.6; anchors.verticalCenter: parent.verticalCenter }
                Repeater {
                    model: editor.templates
                    Rectangle {
                        id: tplChip
                        required property var modelData
                        required property int index
                        readonly property bool on: workspace.editTemplate === modelData.name
                        height: 34; width: tRow.implicitWidth + 14; radius: Theme.radius
                        color: on ? Theme.surface3 : Theme.surface0; border.width: on ? 2 : 1; border.color: on ? Theme.local : Theme.line
                        Accessible.role: Accessible.RadioButton
                        Accessible.name: "Template " + modelData.name + ", key " + (index + 1)
                        Accessible.checked: on
                        Accessible.onPressAction: workspace.editApplyTemplate(modelData.name)
                        Row {
                            id: tRow
                            anchors.centerIn: parent; spacing: 6
                            KeyCap { text: tplChip.index + 1; accent: tplChip.on; implicitHeight: 18; anchors.verticalCenter: parent.verticalCenter }
                            Item {
                                width: 34; height: 16; anchors.verticalCenter: parent.verticalCenter
                                Repeater {
                                    model: tplChip.modelData.rects
                                    Rectangle { required property var modelData; x: modelData.x * 34; y: modelData.y * 16; width: Math.max(2, modelData.w * 34 - 1); height: Math.max(2, modelData.h * 16 - 1); radius: 1; color: Theme.textDim }
                                }
                            }
                            Text { text: tplChip.modelData.name; color: Theme.text; font.family: Theme.mono; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter }
                        }
                        MouseArea { anchors.fill: parent; onClicked: workspace.editApplyTemplate(tplChip.modelData.name) }
                    }
                }
            }
            Row {
                spacing: 12
                Repeater {
                    model: [["Tab", "next zone"], ["H J K L", "move edge 1% (snaps)"], ["⇧", "5%"], ["S / ⇧S", "split ↔ / ↕"], ["M", "merge"], ["R", "rename"], ["P", "percent"], ["Enter", "apply + save"], ["Esc", "cancel"]]
                    Row { required property var modelData; spacing: 5; KeyCap { text: modelData[0]; implicitHeight: 18 } Text { text: modelData[1]; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter } }
                }
            }
            Row {
                spacing: 10
                height: 22
                Rectangle {
                    visible: editor.prompt !== ""
                    width: promptRow.implicitWidth + 20; height: 22; radius: 4; color: Theme.surface0; border.width: 2; border.color: Theme.local
                    Accessible.role: Accessible.EditableText
                    Accessible.name: editor.prompt === "rename" ? "Zone name" : "Zone rectangle in percent: x y width height"
                    Accessible.description: editor.buffer
                    Row {
                        id: promptRow
                        anchors.centerIn: parent; spacing: 8
                        Text { text: editor.prompt === "rename" ? "Name:" : "x y w h (%):"; color: Theme.local; font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: true }
                        Text { text: editor.buffer + "▏"; color: Theme.text; font.family: Theme.mono; font.pixelSize: Theme.fSm }
                        Text { text: "Enter to set"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter }
                    }
                }
                Text {
                    visible: workspace.editMessage !== ""
                    text: "▲ " + workspace.editMessage
                    color: Theme.warn; font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: true; anchors.verticalCenter: parent.verticalCenter
                    Accessible.role: Accessible.AlertMessage; Accessible.name: workspace.editMessage
                }
                Text {
                    visible: editor.prompt === "" && workspace.editMessage === ""
                    text: editor.zones.length + " zones · minimum 10% · saved to " + (workspace.remapped ? "a variant for this display arrangement" : "this workspace")
                    color: Theme.textDim; font.family: Theme.mono; font.pixelSize: Theme.fSm; anchors.verticalCenter: parent.verticalCenter
                }
            }
        }
    }
}
