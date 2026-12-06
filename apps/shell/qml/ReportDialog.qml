import QtQuick

// "Report a problem" (support.report): what goes into the archive, two choices, and where it was written.
Item {
    id: dlg
    visible: shell.reportOpen
    property bool includeNames: false
    property bool includeScreenshot: true
    readonly property bool active: shell.reportOpen
    onActiveChanged: if (active) { reporter.reset(); includeNames = false; includeScreenshot = true; noteInput.text = "" }
    onVisibleChanged: if (visible) Qt.callLater(function() { noteInput.forceActiveFocus() })

    component Check: Rectangle {
        id: ck
        property string label: ""
        property string hint: ""
        property bool on: false
        signal toggled()
        width: parent ? parent.width : 400; height: ckCol.implicitHeight + 14; radius: Theme.radius
        color: Theme.surface0; border.width: activeFocus ? 2 : 1; border.color: activeFocus ? Theme.local : Theme.line
        activeFocusOnTab: true
        Accessible.role: Accessible.CheckBox; Accessible.name: label; Accessible.checked: on
        Keys.onSpacePressed: ck.toggled()
        Column {
            id: ckCol; x: 10; y: 7; width: parent.width - 20; spacing: 2
            Row {
                spacing: 8
                Text { text: ck.on ? "☑" : "☐"; color: ck.on ? Theme.live : Theme.textDim; font.pixelSize: Theme.fMd }
                Text { text: ck.label; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm }
            }
            Text { visible: ck.hint !== ""; width: parent.width; leftPadding: 22; wrapMode: Text.WordWrap; text: ck.hint; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs }
        }
        MouseArea { anchors.fill: parent; onClicked: { ck.forceActiveFocus(); ck.toggled() } }
    }

    Rectangle { anchors.fill: parent; color: Theme.scrim; MouseArea { anchors.fill: parent } }
    Rectangle {
        anchors.centerIn: parent
        width: Math.min(parent.width - 40, 680); height: col.implicitHeight + 130
        radius: Theme.radiusLg; color: Theme.surface1; border.width: 1; border.color: Theme.lineStrong
        Accessible.role: Accessible.Dialog; Accessible.name: "Report a problem"
        Keys.onReturnPressed: if (reporter.state !== "collecting") reporter.collect(dlg.includeNames, dlg.includeScreenshot, noteInput.text)
        Text { x: 28; y: 22; text: "Report a problem"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fXl; font.bold: true }
        Column {
            id: col
            x: 28; y: 66; width: parent.width - 56; spacing: 12
            Text {
                width: parent.width; wrapMode: Text.WordWrap
                text: "Collects recent logs of RemoteWM (the shell, its background service and the protocol workers), versions, what each machine's connection is doing, and optionally a screenshot, into one archive you can attach to a bug report. Passwords, keys, pairing codes, clipboard contents and keystrokes are never in it."
                color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm
            }
            Column {
                width: parent.width; spacing: 4
                Text { text: "WHAT HAPPENED? (OPTIONAL)"; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.letterSpacing: 0.6 }
                Rectangle {
                    width: parent.width; height: 64; radius: Theme.radius; color: Theme.surface0
                    border.width: noteInput.activeFocus ? 2 : 1; border.color: noteInput.activeFocus ? Theme.local : Theme.line
                    TextEdit {
                        id: noteInput
                        anchors.fill: parent; anchors.margins: 8
                        color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm; wrapMode: TextEdit.Wrap
                        activeFocusOnTab: true
                        Keys.onReturnPressed: function(ev) { if (ev.modifiers & Qt.ControlModifier) reporter.collect(dlg.includeNames, dlg.includeScreenshot, noteInput.text); else ev.accepted = false }
                        Accessible.role: Accessible.EditableText; Accessible.name: "What happened"
                    }
                }
            }
            Check {
                label: "Include machine names"
                hint: "Off: machines appear as endpoint-1, endpoint-2… Host names, addresses and user names are always replaced."
                on: dlg.includeNames; onToggled: dlg.includeNames = !dlg.includeNames
            }
            Check {
                label: "Include a screenshot of RemoteWM's windows"
                hint: "Shows what is on your remote screens right now."
                on: dlg.includeScreenshot; onToggled: dlg.includeScreenshot = !dlg.includeScreenshot
            }
            Rectangle {
                visible: reporter.state !== ""
                width: parent.width; height: resCol.implicitHeight + 16; radius: Theme.radius; color: Theme.surface0; border.width: 1
                border.color: reporter.state === "done" ? Theme.live : reporter.state === "failed" ? Theme.danger : Theme.line
                Accessible.role: Accessible.AlertMessage; Accessible.name: resText.text
                Column {
                    id: resCol; x: 10; y: 8; width: parent.width - 20; spacing: 4
                    Text {
                        id: resText; width: parent.width; wrapMode: Text.WrapAnywhere
                        text: reporter.state === "collecting" ? "… Collecting" : reporter.state === "done" ? "✓ Written to " + reporter.archivePath : "✕ " + reporter.detail
                        color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm
                    }
                    Text { visible: reporter.state === "done" && reporter.detail !== ""; width: parent.width; wrapMode: Text.WordWrap; text: reporter.detail; color: Theme.warn; font.family: Theme.sans; font.pixelSize: Theme.fXs }
                    Text { visible: reporter.state === "done"; width: parent.width; wrapMode: Text.WordWrap; text: "Contains: " + reporter.contents.join(", ") + ". Look through it before you share it."; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs }
                }
            }
        }
        Row {
            anchors.right: parent.right; anchors.rightMargin: 28; anchors.bottom: parent.bottom; anchors.bottomMargin: 20; spacing: 8
            PillButton { text: "Close"; keyHint: "Esc"; onActivated: shell.closeTransient() }
            PillButton { visible: reporter.state === "done"; text: "Open folder"; onActivated: reporter.openFolder() }
            PillButton { text: reporter.state === "done" ? "Collect again" : "Collect"; keyHint: "Ctrl Enter"; tone: Theme.local; enabledLook: reporter.state !== "collecting"
                onActivated: reporter.collect(dlg.includeNames, dlg.includeScreenshot, noteInput.text) }
        }
    }
}
