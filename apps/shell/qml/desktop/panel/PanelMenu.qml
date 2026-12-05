import QtQuick

// Context menu / jump list. items: [{type: "item"|"header"|"separator"|"choices", text, detail, glyph, dot (colour),
// checked, enabled, danger, run: function, choices: [{text, current, enabled, run}]}]. Mouse and keyboard
// (Up/Down/Left/Right, Home/End, Enter, Esc) operate the same flat list of actions.
PanelPopup {
    id: menu
    property var items: []
    property int menuWidth: 272
    property int sel: -1
    property Item restoreFocusTo: null
    signal triggered(var item)
    modal: true
    cardWidth: menuWidth
    cardHeight: col.implicitHeight + 12
    card.radius: Theme.radius + 2

    // Flat list of what can be activated: {item: index into items, choice: index into its choices or -1}.
    readonly property var actions: {
        var out = []
        for (var i = 0; i < items.length; ++i) {
            var it = items[i], kind = it.type || "item"
            if (kind === "item" && it.enabled !== false) out.push({ item: i, choice: -1 })
            else if (kind === "choices")
                for (var c = 0; c < (it.choices || []).length; ++c)
                    if (it.choices[c].enabled !== false) out.push({ item: i, choice: c })
        }
        return out
    }
    function actionIndex(item, choice) {
        for (var i = 0; i < actions.length; ++i) if (actions[i].item === item && actions[i].choice === choice) return i
        return -1
    }
    function popup(anchor, list, focusBack) {
        items = list || []
        sel = -1
        restoreFocusTo = focusBack || null
        show(anchor)
        scope.forceActiveFocus()
    }
    function runAction(a) {
        if (a < 0 || a >= actions.length) return
        var it = items[actions[a].item]
        var target = actions[a].choice >= 0 ? it.choices[actions[a].choice] : it
        close()
        if (typeof target.run === "function") target.run()
        triggered(target)
    }
    function move(d) {
        var n = actions.length
        if (n === 0) return
        sel = sel < 0 ? (d > 0 ? 0 : n - 1) : ((sel + d) % n + n) % n
    }
    onClosed: {
        var back = restoreFocusTo
        restoreFocusTo = null
        if (back && scope.activeFocus) back.forceActiveFocus()
    }

    FocusScope {
        id: scope
        anchors.fill: parent
        Accessible.role: Accessible.PopupMenu
        Keys.onPressed: (e) => {
            e.accepted = true
            if (e.key === Qt.Key_Escape) menu.close()
            else if (e.key === Qt.Key_Down || e.key === Qt.Key_Right || e.key === Qt.Key_Tab) menu.move(1)
            else if (e.key === Qt.Key_Up || e.key === Qt.Key_Left || e.key === Qt.Key_Backtab) menu.move(-1)
            else if (e.key === Qt.Key_Home) menu.sel = menu.actions.length ? 0 : -1
            else if (e.key === Qt.Key_End) menu.sel = menu.actions.length - 1
            else if (e.key === Qt.Key_Return || e.key === Qt.Key_Enter || e.key === Qt.Key_Space) menu.runAction(menu.sel)
            else e.accepted = false
        }
        Column {
            id: col
            x: 6; y: 6; width: parent.width - 12
            Repeater {
                model: menu.items
                Item {
                    id: row
                    required property var modelData
                    required property int index
                    readonly property string kind: modelData.type || "item"
                    readonly property bool usable: modelData.enabled !== false
                    readonly property int action: kind === "item" ? menu.actionIndex(index, -1) : -1
                    readonly property bool current: action >= 0 && action === menu.sel
                    width: col.width
                    height: kind === "separator" ? 9 : kind === "header" ? 26 : kind === "choices" ? 36 : 30

                    Rectangle { visible: row.kind === "separator"; anchors.verticalCenter: parent.verticalCenter; x: 4; width: parent.width - 8; height: 1; color: Theme.line }

                    Row {
                        visible: row.kind === "header"
                        x: 8; anchors.verticalCenter: parent.verticalCenter; spacing: 6
                        Rectangle { visible: row.modelData.dot !== undefined; width: 8; height: 8; radius: 2; color: row.modelData.dot || "transparent"; anchors.verticalCenter: parent.verticalCenter }
                        Text {
                            text: row.modelData.text || ""; color: Theme.textFaint
                            font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true; font.letterSpacing: 1.1
                            font.capitalization: Font.AllUppercase
                            width: Math.min(implicitWidth, row.width - 30); elide: Text.ElideRight
                        }
                    }

                    Rectangle {
                        visible: row.kind === "item"
                        anchors.fill: parent
                        radius: 5
                        color: row.current ? Theme.surface3 : "transparent"
                        opacity: row.usable ? 1 : 0.45
                        Accessible.role: Accessible.MenuItem
                        Accessible.name: (row.modelData.text || "") + (row.modelData.detail ? ", " + row.modelData.detail : "") + (row.usable ? "" : ", unavailable")
                        Accessible.onPressAction: menu.runAction(row.action)
                        Item {
                            id: lead
                            x: 8; width: 14; height: parent.height
                            Rectangle { visible: row.modelData.dot !== undefined; anchors.centerIn: parent; width: 8; height: 8; radius: 2; color: row.modelData.dot || "transparent" }
                            Text {
                                visible: row.modelData.dot === undefined
                                anchors.centerIn: parent
                                text: row.modelData.checked ? "✓" : (row.modelData.glyph || "")
                                color: row.modelData.checked ? Theme.local : row.modelData.danger ? Theme.danger : Theme.textDim
                                font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: true
                            }
                        }
                        Text {
                            id: detail
                            anchors.right: parent.right; anchors.rightMargin: 8; anchors.verticalCenter: parent.verticalCenter
                            text: row.modelData.detail || ""
                            width: Math.min(implicitWidth, Math.round(row.width * 0.5)); elide: Text.ElideRight
                            horizontalAlignment: Text.AlignRight
                            color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs
                        }
                        Text {
                            anchors.left: lead.right; anchors.leftMargin: 8
                            anchors.right: detail.left; anchors.rightMargin: 8
                            anchors.verticalCenter: parent.verticalCenter
                            text: row.modelData.text || ""
                            elide: Text.ElideRight
                            color: row.modelData.danger ? Theme.danger : Theme.text
                            font.family: Theme.sans; font.pixelSize: Theme.fSm
                        }
                        MouseArea {
                            anchors.fill: parent; hoverEnabled: true
                            onEntered: if (row.action >= 0) menu.sel = row.action
                            onClicked: menu.runAction(row.action)
                        }
                    }

                    Item {
                        visible: row.kind === "choices"
                        anchors.fill: parent
                        Text {
                            id: choiceLabel
                            x: 30; anchors.verticalCenter: parent.verticalCenter
                            text: row.modelData.text || ""; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm
                        }
                        Row {
                            anchors.right: parent.right; anchors.rightMargin: 6; anchors.verticalCenter: parent.verticalCenter
                            spacing: 4
                            Repeater {
                                model: row.kind === "choices" ? (row.modelData.choices || []) : []
                                Rectangle {
                                    id: pill
                                    required property var modelData
                                    required property int index
                                    readonly property int action: menu.actionIndex(row.index, index)
                                    readonly property bool usable: modelData.enabled !== false
                                    width: Math.max(24, pillText.implicitWidth + 12); height: 24; radius: 5
                                    color: action >= 0 && action === menu.sel ? Theme.surface3 : Theme.surface2
                                    border.width: 1
                                    border.color: modelData.current ? Theme.local : action >= 0 && action === menu.sel ? Theme.lineStrong : Theme.line
                                    opacity: usable ? 1 : 0.45
                                    Accessible.role: Accessible.MenuItem
                                    Accessible.name: (row.modelData.text || "") + " " + (modelData.name || modelData.text || "")
                                    Accessible.onPressAction: menu.runAction(pill.action)
                                    Text { id: pillText; anchors.centerIn: parent; text: pill.modelData.text || ""; color: pill.modelData.current ? Theme.local : Theme.text; font.family: Theme.mono; font.pixelSize: Theme.fSm; font.bold: true }
                                    MouseArea {
                                        anchors.fill: parent; hoverEnabled: true
                                        onEntered: if (pill.action >= 0) menu.sel = pill.action
                                        onClicked: menu.runAction(pill.action)
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}
