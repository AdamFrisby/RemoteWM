import QtQuick

// First-run setup (design §12.1 Leader onboarding, §14.5, setup wizard notes). Keyboard first: Enter = next,
// Alt+← = back, Tab between controls, ← → / Space change an option, Esc closes (it can be reopened from the palette:
// "Set up RemoteWM"). Nothing is stored until a page says so; the password field follows AddEndpointDialog's rules
// (one submitSecret() call, then cleared; never in a property or the settings file).
Item {
    id: dlg
    visible: shell.onboardingOpen
    readonly property var pages: ["welcome", "leader", "mode", "clipboard", "machine", "test", "done"]
    readonly property int page: onboarding.page
    readonly property string pageId: pages[page]

    // Leader page
    property string leaderStyle: settings.leaderStyle || "chord"
    property string leaderSeq: shell.leaderSequence || "Ctrl+Space"
    property string capsResult: ""
    readonly property var styles: [
        { id: "hyper", title: "Caps Lock as Hyper", key: "CapsLock", label: "⇪ Caps Lock",
          text: "Recommended on a desktop keyboard. Caps Lock stops toggling capitals and becomes a key of its own that no application uses." },
        { id: "chord", title: "A chord", key: "Ctrl+Space", label: "Ctrl Space",
          text: "Works on any keyboard. Ctrl+Space itself still reaches the remote: press the Leader twice." },
        { id: "fkey", title: "A function key", key: "F13", label: "F13",
          text: "A key nothing else uses (F13–F24 on extended keyboards, or a remapped macro key)." },
        { id: "prefix", title: "A two-key prefix", key: "Ctrl+B", label: "Ctrl B",
          text: "Like tmux or screen: the prefix, then a command key. Familiar if your fingers already know it." } ]
    // Mode page
    property string modeChoice: shell.mode
    // Clipboard page
    property string clipChoice: settings.newEndpointClipboard
    // Machine page
    property string protocol: "RDP"
    property string sessionMode: "session"
    property string trustZone: "work"
    property bool allowUnencrypted: false
    property string addedName: ""
    property string addedId: ""
    property bool pairPending: false
    readonly property var probe: onboarding.probe
    readonly property var test: onboarding.test

    function open() {
        onboarding.resetDraft()
        leaderStyle = settings.leaderStyle || "chord"
        leaderSeq = shell.leaderSequence || "Ctrl+Space"
        modeChoice = shell.mode
        clipChoice = settings.newEndpointClipboard
        addedName = ""; addedId = ""; pairPending = false; capsResult = ""
        onboarding.cancelTest()
        focusPage()
    }
    // Choices survive a recreated window (display hot-plug): written to onboarding.draft, read back on creation.
    readonly property var draftKeys: ["leaderStyle", "leaderSeq", "modeChoice", "clipChoice", "protocol", "sessionMode",
                                      "trustZone", "allowUnencrypted", "addedName", "addedId"]
    onLeaderStyleChanged: onboarding.setDraftValue("leaderStyle", leaderStyle)
    onLeaderSeqChanged: onboarding.setDraftValue("leaderSeq", leaderSeq)
    onModeChoiceChanged: onboarding.setDraftValue("modeChoice", modeChoice)
    onClipChoiceChanged: onboarding.setDraftValue("clipChoice", clipChoice)
    onProtocolChanged: onboarding.setDraftValue("protocol", protocol)
    onSessionModeChanged: onboarding.setDraftValue("sessionMode", sessionMode)
    onTrustZoneChanged: onboarding.setDraftValue("trustZone", trustZone)
    onAllowUnencryptedChanged: onboarding.setDraftValue("allowUnencrypted", allowUnencrypted)
    onAddedNameChanged: onboarding.setDraftValue("addedName", addedName)
    onAddedIdChanged: onboarding.setDraftValue("addedId", addedId)
    Component.onCompleted: {
        created = true
        if (!shell.onboardingOpen) return
        var d = onboarding.draft
        for (var i = 0; i < draftKeys.length; ++i)
            if (d[draftKeys[i]] !== undefined) dlg[draftKeys[i]] = d[draftKeys[i]]
        if (d.host !== undefined) hostField.text = d.host
        if (d.name !== undefined) nameField.text = d.name
        if (d.port !== undefined) portField.text = d.port
        if (d.user !== undefined) userField.text = d.user
    }
    // Reset on open / close of the setup itself (not when the UI moves to another display's window).
    readonly property bool active: shell.onboardingOpen
    // A dialog created while the setup is open (its window was recreated) resumes from the draft instead.
    property bool created: false
    onActiveChanged: {
        if (!created) return
        if (active) { open(); return }
        secretField.input.clear(); codeField.input.clear(); shell.cancelChordCapture()
        // Closed after the first page: do not open it by itself again (the palette and the launcher still can).
        if (page > 0 && settings.onboardingDone < 1) settings.onboardingDone = 1
    }
    onVisibleChanged: if (visible) focusPage()

    function focusPage() {
        Qt.callLater(function() {
            if (pageId === "machine") hostField.input.forceActiveFocus()
            else keyScope.forceActiveFocus()
        })
    }
    function go(delta) {
        var next = page + delta
        if (pageId === "machine" && delta > 0) { submitMachine(); return }
        // The test page waits for a result (the Enter that added the machine must not also skip past it).
        if (pageId === "test" && delta > 0 && test.state !== "ok" && test.state !== "failed") return
        if (next < 0 || next >= pages.length) return
        if (pageId === "leader" && delta > 0) applyLeader()
        if (pageId === "mode" && delta > 0) shell.setMode(modeChoice)
        if (pageId === "clipboard" && delta > 0) settings.newEndpointClipboard = clipChoice
        onboarding.page = next
        if (pageId === "machine") backend.prepareVault()   // the wallet's dialog, if any, shows up now
        focusPage()
    }
    function finish() {
        settings.onboardingDone = 1
        shell.closeTransient()
    }
    function applyLeader() {
        if (shell.setLeaderSequence(leaderSeq)) settings.setLeader(leaderSeq, leaderStyle)
    }
    function pickStyle(id) {
        leaderStyle = id
        for (var i = 0; i < styles.length; ++i) if (styles[i].id === id) leaderSeq = styles[i].key
    }
    function styleIndex() { for (var i = 0; i < styles.length; ++i) if (styles[i].id === leaderStyle) return i; return 1 }

    function submitMachine() {
        if (addedId !== "") { onboarding.page = pages.indexOf("test"); onboarding.testEndpoint(addedId); focusPage(); return }
        if (hostField.text.trim() === "") { onboarding.page = pages.indexOf("done"); focusPage(); return }   // skip: no machine
        var name = nameField.text.trim() !== "" ? nameField.text.trim() : hostField.text.trim()
        var spec = { name: name, protocol: protocol, host: hostField.text.trim(),
                     port: parseInt(portField.text) || (protocol === "RDP" ? 3389 : 5900), username: userField.text,
                     sessionMode: sessionMode, trustZone: trustZone, allowUnencrypted: protocol === "VNC" && allowUnencrypted,
                     driveRedirection: "off", wolMac: "", companionId: "" }
        var requestId = backend.addEndpoint(spec)
        if (requestId === "") return                       // the toast says why; the page stays
        backend.submitSecret(requestId, secretField.input.text)
        secretField.input.clear()
        addedName = name
        pairPending = probe.hostAgent === true && codeField.input.text !== ""
        onboarding.page = pages.indexOf("test")
        focusPage()
    }
    // The new endpoint shows up in the model once core stored it: then pair (optional) and test.
    Connections {
        target: backend
        enabled: dlg.visible && dlg.addedName !== "" && dlg.addedId === ""
        function onEndpointsChanged() {
            var rows = backend.endpointsById
            for (var id in rows) {
                if (rows[id].name !== dlg.addedName) continue
                dlg.addedId = id
                if (dlg.pairPending) {
                    backend.enrolCompanion({ name: dlg.addedName, address: hostField.text.trim() + ":47810",
                                             scopes: ["health", "projection", "seamless"], endpointId: id }, codeField.input.text)
                    codeField.input.clear()
                    dlg.pairPending = false
                }
                onboarding.testEndpoint(id)
                return
            }
        }
    }
    Connections {
        target: shell
        function onChordCaptured(sequence, label) {
            if (sequence !== "") {
                dlg.leaderSeq = sequence
                dlg.leaderStyle = sequence === "Meta" ? "meta" : sequence === "CapsLock" ? "hyper" : sequence.indexOf("+") < 0 ? "fkey" : "chord"
            }
            keyScope.forceActiveFocus()
        }
    }

    function keyLabel(seq) {
        if (seq === "Meta") return Qt.platform.os === "windows" ? "Tap Win" : "Tap Meta"
        if (seq === "CapsLock") return "⇪ Caps Lock"
        return seq.split("+").join(" ")
    }

    // ---- components ----
    component Choice: Rectangle {
        id: ch
        property string title: ""
        property string body: ""
        property string badge: ""
        property bool selected: false
        signal picked()
        width: parent ? parent.width : 300
        height: chCol.implicitHeight + 20
        radius: Theme.radius
        color: selected ? Theme.alpha(Theme.local, 0.08) : Theme.surface0
        border.width: activeFocus ? 2 : 1
        border.color: selected ? Theme.local : activeFocus ? Theme.lineStrong : Theme.line
        activeFocusOnTab: true
        Accessible.role: Accessible.RadioButton
        Accessible.name: title
        Accessible.description: body
        Accessible.checked: selected
        Accessible.onPressAction: ch.picked()
        Keys.onSpacePressed: ch.picked()
        Column {
            id: chCol
            x: 14; y: 10; width: parent.width - 28; spacing: 4
            Row {
                spacing: 10
                Text { text: ch.selected ? "◉" : "○"; color: ch.selected ? Theme.local : Theme.textDim; font.pixelSize: Theme.fMd; anchors.verticalCenter: parent.verticalCenter }
                Text { text: ch.title; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fMd; font.bold: true; anchors.verticalCenter: parent.verticalCenter }
                KeyCap { visible: ch.badge !== ""; text: ch.badge; accent: ch.selected; anchors.verticalCenter: parent.verticalCenter }
            }
            Text { visible: ch.body !== ""; width: parent.width; wrapMode: Text.WordWrap; text: ch.body; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm; leftPadding: 24 }
        }
        MouseArea { anchors.fill: parent; onClicked: { ch.forceActiveFocus(); ch.picked() } }
    }
    component Seg: Row {
        id: seg
        property string label: ""
        property var options: []
        property string value: ""
        signal picked(string v)
        spacing: 8
        Text { text: seg.label; width: 120; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.letterSpacing: 0.6; font.capitalization: Font.AllUppercase; anchors.verticalCenter: parent.verticalCenter }
        Rectangle {
            id: box
            width: segRow.implicitWidth + 6; height: 30; radius: Theme.radius
            color: Theme.surface0; border.width: activeFocus ? 2 : 1; border.color: activeFocus ? Theme.local : Theme.line
            activeFocusOnTab: true
            Accessible.role: Accessible.ComboBox; Accessible.name: seg.label + ": " + seg.value
            function step(d) {
                for (var i = 0; i < seg.options.length; ++i)
                    if (seg.options[i][0] === seg.value) { seg.picked(seg.options[(i + d + seg.options.length) % seg.options.length][0]); return }
                if (seg.options.length) seg.picked(seg.options[0][0])
            }
            Keys.onLeftPressed: step(-1)
            Keys.onRightPressed: step(1)
            Keys.onSpacePressed: step(1)
            Row {
                id: segRow
                x: 3; anchors.verticalCenter: parent.verticalCenter; spacing: 2
                Repeater {
                    model: seg.options
                    Rectangle {
                        required property var modelData
                        readonly property bool on: modelData[0] === seg.value
                        height: 24; width: st.implicitWidth + 18; radius: 4
                        color: on ? Theme.surface3 : "transparent"; border.width: on ? 1 : 0; border.color: Theme.lineStrong
                        Accessible.role: Accessible.RadioButton; Accessible.name: modelData[1]; Accessible.checked: on
                        Text { id: st; anchors.centerIn: parent; text: modelData[1]; color: parent.on ? Theme.text : Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: parent.on }
                        MouseArea { anchors.fill: parent; onClicked: { box.forceActiveFocus(); seg.picked(modelData[0]) } }
                    }
                }
            }
        }
    }
    component Para: Text {
        width: parent ? parent.width : 400
        wrapMode: Text.WordWrap
        color: Theme.textDim
        font.family: Theme.sans
        font.pixelSize: Theme.fSm
        lineHeight: 1.15
    }

    // ---- frame ----
    Rectangle { anchors.fill: parent; color: Theme.scrim; MouseArea { anchors.fill: parent } }
    Rectangle {
        id: card
        anchors.centerIn: parent
        width: Math.min(parent.width - 40, 800)
        height: Math.min(parent.height - 40, 640)
        radius: Theme.radiusLg; color: Theme.surface1; border.width: 1; border.color: Theme.lineStrong
        Accessible.role: Accessible.Dialog
        Accessible.name: "Set up RemoteWM"

        // Keys that are not taken by a focused control.
        FocusScope {
            id: keyScope
            anchors.fill: parent
            activeFocusOnTab: false
            Keys.onPressed: function(ev) {
                if (ev.key === Qt.Key_Left && (ev.modifiers & Qt.AltModifier)) { dlg.go(-1); ev.accepted = true }
                else if (ev.key === Qt.Key_Right && (ev.modifiers & Qt.AltModifier)) { dlg.go(1); ev.accepted = true }
                // On the machine page Enter belongs to the fields (host: probe; others: add and test), never to the page.
                else if ((ev.key === Qt.Key_Return || ev.key === Qt.Key_Enter) && dlg.pageId === "machine") ev.accepted = true
                else if (ev.key === Qt.Key_Return || ev.key === Qt.Key_Enter) { if (dlg.pageId === "done") dlg.finish(); else dlg.go(1); ev.accepted = true }
                else if (dlg.pageId === "leader" && ev.key >= Qt.Key_1 && ev.key <= Qt.Key_4) { dlg.pickStyle(dlg.styles[ev.key - Qt.Key_1].id); ev.accepted = true }
                else if (dlg.pageId === "leader" && ev.key === Qt.Key_C) { shell.beginChordCapture(); ev.accepted = true }
                else if (dlg.pageId === "leader" && (ev.key === Qt.Key_Down || ev.key === Qt.Key_Up)) {
                    dlg.pickStyle(dlg.styles[(dlg.styleIndex() + (ev.key === Qt.Key_Down ? 1 : 3)) % 4].id); ev.accepted = true }
                else if (dlg.pageId === "mode" && (ev.key === Qt.Key_Down || ev.key === Qt.Key_Up || ev.key === Qt.Key_1 || ev.key === Qt.Key_2)) {
                    dlg.modeChoice = ev.key === Qt.Key_1 ? "desktop" : ev.key === Qt.Key_2 ? "tiles" : (dlg.modeChoice === "desktop" ? "tiles" : "desktop"); ev.accepted = true }
                else if (dlg.pageId === "clipboard" && (ev.key === Qt.Key_Down || ev.key === Qt.Key_Up || (ev.key >= Qt.Key_1 && ev.key <= Qt.Key_3))) {
                    var opts = ["zone", "off", "on"], i = opts.indexOf(dlg.clipChoice)
                    dlg.clipChoice = ev.key >= Qt.Key_1 && ev.key <= Qt.Key_3 ? opts[ev.key - Qt.Key_1] : opts[(i + (ev.key === Qt.Key_Down ? 1 : 2)) % 3]; ev.accepted = true }
            }

            // Header: title and step dots.
            Text { x: 28; y: 20; text: "Set up RemoteWM"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fXl; font.bold: true }
            Row {
                anchors.right: parent.right; anchors.rightMargin: 28; y: 30; spacing: 6
                Repeater {
                    model: dlg.pages.length
                    Rectangle {
                        required property int index
                        width: index === dlg.page ? 22 : 8; height: 8; radius: 4
                        color: index === dlg.page ? Theme.local : index < dlg.page ? Theme.lineStrong : Theme.surface3
                        Behavior on width { NumberAnimation { duration: Theme.animFast } }
                    }
                }
            }
            Rectangle { x: 28; y: 64; width: parent.width - 56; height: 1; color: Theme.line }

            Flickable {
                id: body
                x: 28; y: 78; width: parent.width - 56; height: parent.height - 78 - 70
                contentHeight: pageCol.implicitHeight
                clip: true
                boundsBehavior: Flickable.StopAtBounds
                Column {
                    id: pageCol
                    width: body.width
                    spacing: 12

                    // ---------------- welcome
                    Column {
                        visible: dlg.pageId === "welcome"; width: parent.width; spacing: 12
                        Text { text: "A workspace for your remote computers"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fLg; font.bold: true }
                        Para { text: "RemoteWM shows your machines side by side and lets you work in them from the keyboard. This takes a minute: a <b>Leader</b> key for RemoteWM's own commands, how remote screens are shown, what the clipboard may do, and your first machine." ; textFormat: Text.StyledText }
                        Para { text: "Everything here can be changed later: open the command palette (Leader, then P) and choose “Set up RemoteWM”." }
                        Rectangle {
                            width: parent.width; height: coreLine.implicitHeight + 16; radius: Theme.radius; color: Theme.surface0
                            border.width: 1; border.color: backend.coreState === "connected" ? Theme.line : Theme.warn
                            Text {
                                id: coreLine; x: 10; y: 8; width: parent.width - 20; wrapMode: Text.WordWrap
                                text: backend.coreState === "connected" ? "✓ RemoteWM's background service (remotewm-core) is running."
                                      : "… Waiting for RemoteWM's background service (remotewm-core). It starts with your login; if this does not change, run: systemctl --user start remotewm-core"
                                color: backend.coreState === "connected" ? Theme.live : Theme.warn; font.family: Theme.sans; font.pixelSize: Theme.fSm
                            }
                        }
                    }

                    // ---------------- leader
                    Column {
                        visible: dlg.pageId === "leader"; width: parent.width; spacing: 10
                        Text { text: "Choose your Leader key"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fLg; font.bold: true }
                        Para { text: "Every key goes to the remote machine you are working in, except the Leader. Press the Leader, then a command key: Leader P opens the command palette, Leader 1–9 jumps to a machine, Leader Esc always takes the keyboard back." }
                        Repeater {
                            model: dlg.styles
                            Choice {
                                required property var modelData
                                required property int index
                                title: (index + 1) + "  " + modelData.title
                                badge: dlg.leaderStyle === modelData.id ? dlg.keyLabel(dlg.leaderSeq) : modelData.label
                                body: modelData.text
                                selected: dlg.leaderStyle === modelData.id
                                onPicked: dlg.pickStyle(modelData.id)
                            }
                        }
                        Row {
                            spacing: 10
                            PillButton { text: shell.capturingChord ? "Press the key you want… (Esc cancels)" : "Use another key…"; keyHint: "C"; tone: shell.capturingChord ? Theme.local : Theme.text; onActivated: shell.beginChordCapture() }
                            PillButton {
                                visible: Qt.platform.os === "windows"
                                text: "Tap Windows key"
                                tone: dlg.leaderSeq === "Meta" ? Theme.local : Theme.text
                                onActivated: { shell.cancelChordCapture(); dlg.leaderSeq = "Meta"; dlg.leaderStyle = "meta" }
                            }
                            PillButton {
                                visible: dlg.leaderStyle === "hyper" && onboarding.desktop === "kde"
                                text: "Make Caps Lock a Hyper key (KDE keyboard settings)"
                                onActivated: { var r = onboarding.applyCapsAsHyper(); dlg.capsResult = r === "" ? "ok" : r }
                            }
                        }
                        Para {
                            visible: dlg.leaderStyle === "hyper"
                            text: dlg.capsResult === "ok" ? "✓ Caps Lock is now a Hyper key (System Settings › Keyboard › Key Bindings shows it; undo it there). Both Shift keys together switch capitals on, one Shift switches them off."
                                : dlg.capsResult !== "" ? "✕ " + dlg.capsResult
                                : onboarding.desktop === "kde" ? "Caps Lock keeps toggling capitals until it is remapped: use the button, or System Settings › Keyboard › Key Bindings › Caps Lock behavior › “Make Caps Lock an additional Hyper”. If capitals are on when it takes effect, one Shift press turns them off; both Shift keys together switch Caps Lock on."
                                : onboarding.desktop === "gnome" ? "GNOME: Tweaks › Keyboard › Additional Layout Options › Caps Lock behavior › “Caps Lock is also a Hyper”."
                                : "Remap Caps Lock to Hyper in your desktop's keyboard settings (XKB option caps:hyper)."
                            color: dlg.capsResult === "ok" ? Theme.live : dlg.capsResult !== "" ? Theme.danger : Theme.textDim
                        }
                        Rectangle {
                            width: parent.width; height: glCol.implicitHeight + 16; radius: Theme.radius; color: Theme.surface0; border.width: 1; border.color: Theme.line
                            Column {
                                id: glCol; x: 10; y: 8; width: parent.width - 20; spacing: 4
                                Para {
                                    visible: dlg.leaderSeq === "Meta"
                                    text: "With RemoteWM focused, tap and release Meta (Windows) for Leader. This replaces the launcher or guest tap. Shortcuts still use Meta as a modifier. System keys must reach RemoteWM."
                                }
                                Row {
                                    visible: dlg.leaderSeq !== "Meta"
                                    spacing: 8
                                    Text { text: settings.globalLeader ? "☑" : "☐"; color: settings.globalLeader ? Theme.live : Theme.textDim; font.pixelSize: Theme.fMd
                                        MouseArea { anchors.fill: parent; onClicked: settings.globalLeader = !settings.globalLeader } }
                                    Text { text: "Leader also works while RemoteWM is in the background"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm
                                        MouseArea { anchors.fill: parent; onClicked: settings.globalLeader = !settings.globalLeader } }
                                }
                                Para { visible: dlg.leaderSeq !== "Meta"; text: "Registered with the desktop as a global shortcut (" + desktopIntegration.globalLeaderState + "). Your desktop may ask you to confirm it." }
                            }
                        }
                    }

                    // ---------------- mode
                    Column {
                        visible: dlg.pageId === "mode"; width: parent.width; spacing: 10
                        Text { text: "How should remote machines look?"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fLg; font.bold: true }
                        Choice {
                            title: "1  Desktop (recommended)"
                            body: "Remote applications appear as windows next to each other, with a task bar, Alt+Tab and snapping, as if they were local. Machines without the RemoteWM host show as whole desktops you can switch to."
                            selected: dlg.modeChoice === "desktop"; onPicked: dlg.modeChoice = "desktop"
                        }
                        Choice {
                            title: "2  Tiles"
                            body: "Each machine's whole screen is a tile of a spatial layout across your monitors: good for watching many machines at once (Leader Space: overview)."
                            selected: dlg.modeChoice === "tiles"; onPicked: dlg.modeChoice = "tiles"
                        }
                        Para { text: "Switch any time with Leader Shift+D." }
                    }

                    // ---------------- clipboard
                    Column {
                        visible: dlg.pageId === "clipboard"; width: parent.width; spacing: 10
                        Text { text: "Clipboard for new machines"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fLg; font.bold: true }
                        Para { text: "Each machine has a trust zone (Personal, Work, Production). Copying still never happens by itself: you paste into a machine with Leader V and copy from it with “Copy the remote clipboard to this computer”, and moving text between zones asks first (Work → Personal is refused)." }
                        Choice { title: "1  By trust zone (recommended)"; body: "On for Personal and Work machines, off for Production machines until you turn it on for one."; selected: dlg.clipChoice === "zone"; onPicked: dlg.clipChoice = "zone" }
                        Choice { title: "2  Off"; body: "No clipboard channel for new machines. Turn it on per machine when you need it."; selected: dlg.clipChoice === "off"; onPicked: dlg.clipChoice = "off" }
                        Choice { title: "3  On everywhere"; body: "Production machines too (the zone rules above still ask before text crosses zones)."; selected: dlg.clipChoice === "on"; onPicked: dlg.clipChoice = "on" }
                    }

                    // ---------------- machine
                    Column {
                        visible: dlg.pageId === "machine"; width: parent.width; spacing: 10
                        Text { text: "Add your first machine"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fLg; font.bold: true }
                        Row {
                            spacing: 12
                            Field { id: hostField; width: 300; label: "Host name or address"; placeholder: "mini-pc-1.lan or 192.0.2.10"
                                onTextChanged: onboarding.setDraftValue("host", text)
                                onAccepted: { if (text.trim() !== "" && text.trim() === (dlg.probe.host || "") && dlg.probe.state === "done") dlg.go(1); else onboarding.probeHost(text) }
                                input.onActiveFocusChanged: if (!input.activeFocus && text.trim() !== "" && text.trim() !== (dlg.probe.host || "")) onboarding.probeHost(text) }
                            Field { id: nameField; width: 200; label: "Name"; placeholder: "optional"; onAccepted: dlg.go(1)
                                onTextChanged: onboarding.setDraftValue("name", text) }
                            Field { id: portField; width: 80; label: "Port"; text: dlg.protocol === "RDP" ? "3389" : "5900"; validator: IntValidator { bottom: 1; top: 65535 }
                                onTextChanged: onboarding.setDraftValue("port", text) }
                        }
                        // Probe results
                        Rectangle {
                            visible: (dlg.probe.state || "") !== ""
                            width: parent.width; height: probeCol.implicitHeight + 14; radius: Theme.radius; color: Theme.surface0; border.width: 1; border.color: Theme.line
                            Column {
                                id: probeCol; x: 10; y: 7; width: parent.width - 20; spacing: 3
                                Repeater {
                                    model: dlg.probe.results || []
                                    Row {
                                        required property var modelData
                                        spacing: 8
                                        Text { text: dlg.probe.state === "probing" && modelData.detail === "checking…" ? "…" : modelData.open ? "●" : "○"; color: modelData.open ? Theme.live : Theme.textFaint; font.pixelSize: Theme.fSm }
                                        Text { width: 130; text: modelData.protocol + " " + modelData.port; color: Theme.text; font.family: Theme.mono; font.pixelSize: Theme.fSm }
                                        Text { text: modelData.detail; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm }
                                    }
                                }
                                Para { visible: (dlg.probe.message || "") !== ""; text: dlg.probe.message || ""; color: Theme.text }
                            }
                        }
                        Connections {
                            target: onboarding
                            function onProbeChanged() {
                                if (dlg.probe.state === "done" && dlg.probe.suggestion) dlg.protocol = dlg.probe.suggestion
                                if (dlg.probe.state === "done" && dlg.protocol === "VNC" && !dlg.probe.hostAgent) dlg.sessionMode = "console"
                            }
                        }
                        Seg { label: "Protocol"; options: [["RDP", "RDP"], ["VNC", "VNC"]]; value: dlg.protocol; onPicked: (v) => dlg.protocol = v }
                        Row {
                            spacing: 12
                            Field { id: userField; width: 220; label: "User name"; placeholder: dlg.protocol === "RDP" ? "the account on that machine" : "optional"; onAccepted: dlg.go(1)
                                onTextChanged: onboarding.setDraftValue("user", text) }
                            Field { id: secretField; width: 300; label: "Password (kept in the encrypted vault)"; secret: true; onAccepted: dlg.go(1) }
                        }
                        Seg { label: "Show"; options: [["session", "Its own session"], ["console", "The physical screen"]]; value: dlg.sessionMode; onPicked: (v) => dlg.sessionMode = v }
                        Para {
                            text: dlg.sessionMode === "console"
                                  ? "Console: you see and control the screen that is physically on that machine, as someone sitting there would. They see everything you do. VNC servers built into desktops (KDE, GNOME) work this way."
                                  : "Session: a private desktop session of its own that keeps running when you disconnect. Windows: an RDP sign-in may lock the physical screen; choose the physical screen (VNC) if someone works at that machine."
                            color: dlg.sessionMode === "console" ? Theme.warn : Theme.textDim
                        }
                        Seg { label: "Trust zone"; options: [["personal", "Personal"], ["work", "Work"], ["production", "▲ Production"]]; value: dlg.trustZone; onPicked: (v) => dlg.trustZone = v }
                        Para { text: "Clipboard for this machine: " + (dlg.clipChoice === "off" || (dlg.clipChoice === "zone" && dlg.trustZone === "production") ? "off (turn it on later in the machine's settings)" : "on, by explicit paste / copy only") }
                        Seg { visible: dlg.protocol === "VNC"; label: "Encryption"; options: [["no", "Required"], ["yes", "Allow unencrypted (trusted LAN)"]]; value: dlg.allowUnencrypted ? "yes" : "no"; onPicked: (v) => dlg.allowUnencrypted = v === "yes" }
                        // Pairing with a RemoteWM host on that machine (companion port 47810).
                        Column {
                            visible: dlg.probe.hostAgent === true
                            width: parent.width; spacing: 6
                            Text { text: "PAIR THE REMOTEWM HOST ON THIS MACHINE"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true; font.letterSpacing: 1.4 }
                            Field { id: codeField; width: 300; label: "Pairing code"; secret: true; placeholder: "from remotewm-companion enrol-code"; onAccepted: dlg.go(1) }
                            Para { text: "Run `remotewm-companion enrol-code` on that machine and type the code it shows. It is used once to prove this computer and is not stored. Pairing adds seamless windows, the lock screen and sign-in." }
                        }
                        Para { text: "Your desktop's wallet (KWallet / GNOME Keyring) may ask to be created or unlocked now: RemoteWM keeps the key of its password vault there. Leave the host empty and press Enter to skip this step."; color: Theme.textFaint }
                    }

                    // ---------------- test
                    Column {
                        visible: dlg.pageId === "test"; width: parent.width; spacing: 12
                        Text { text: "Testing the connection to " + (dlg.addedName || "your machine"); color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fLg; font.bold: true }
                        Rectangle {
                            width: parent.width; height: testCol.implicitHeight + 20; radius: Theme.radius; color: Theme.surface0; border.width: 1
                            border.color: dlg.test.state === "ok" ? Theme.live : dlg.test.state === "failed" ? Theme.danger : Theme.line
                            Accessible.role: Accessible.AlertMessage; Accessible.name: (dlg.test.title || "") + ". " + (dlg.test.message || "")
                            Column {
                                id: testCol; x: 12; y: 10; width: parent.width - 24; spacing: 6
                                Text {
                                    text: (dlg.test.state === "ok" ? "✓ " : dlg.test.state === "failed" ? "✕ " : "… ") + (dlg.addedId === "" ? "Saving the machine…" : (dlg.test.title || "Connecting…"))
                                    color: dlg.test.state === "ok" ? Theme.live : dlg.test.state === "failed" ? Theme.danger : Theme.text
                                    font.family: Theme.sans; font.pixelSize: Theme.fMd; font.bold: true
                                }
                                Para { visible: (dlg.test.message || "") !== ""; text: dlg.test.message || ""; color: Theme.text }
                            }
                        }
                        Row {
                            spacing: 8
                            PillButton { visible: dlg.test.action === "identity"; text: "Review the certificate…"; tone: Theme.local
                                onActivated: { var id = dlg.addedId; shell.closeTransient(); shell.invoke("identity.review", { endpointId: id }) } }
                            PillButton { visible: dlg.test.state === "failed" && dlg.test.action !== "identity"; text: "Edit the machine…"
                                onActivated: { var id = dlg.addedId; shell.closeTransient(); shell.invoke("endpoint.edit", { endpointId: id }) } }
                            PillButton { visible: dlg.test.state === "failed"; text: "Test again"; onActivated: onboarding.testEndpoint(dlg.addedId) }
                        }
                        Para { visible: (backend.enrolState.state || "") !== ""; text: "Pairing: " + (backend.enrolState.state === "ok" ? "✓ " : backend.enrolState.state === "failed" ? "✕ " : "… ") + (backend.enrolState.message || "") }
                        Para { text: "Lock screens: RemoteWM signs in to the remote connection with the saved password, but it does not unlock a locked desktop on the other side; you type that password into the remote lock screen yourself (the RemoteWM host can show sign-in and lock screens)." }
                    }

                    // ---------------- done
                    Column {
                        visible: dlg.pageId === "done"; width: parent.width; spacing: 12
                        Text { text: "You're set"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fLg; font.bold: true }
                        Grid {
                            columns: 2; columnSpacing: 14; rowSpacing: 8
                            KeyCap { text: dlg.keyLabel(dlg.leaderSeq) + "  P"; accent: true }
                            Text { text: "Command palette: every command, searchable"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm }
                            KeyCap { text: dlg.keyLabel(dlg.leaderSeq) + "  1…9"; accent: true }
                            Text { text: "Jump to a machine"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm }
                            KeyCap { text: dlg.keyLabel(dlg.leaderSeq) + "  Esc"; accent: true }
                            Text { text: "Take the keyboard and pointer back, always"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm }
                            KeyCap { text: dlg.keyLabel(dlg.leaderSeq) + "  V"; accent: true }
                            Text { text: "Paste this computer's clipboard into the machine"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm }
                        }
                        Rectangle {
                            width: parent.width; height: 40; radius: Theme.radius; color: Theme.surface0; border.width: activeFocus ? 2 : 1; border.color: activeFocus ? Theme.local : Theme.line
                            activeFocusOnTab: true
                            Keys.onSpacePressed: onboarding.setStartAtLogin(!onboarding.startAtLogin)
                            Accessible.role: Accessible.CheckBox; Accessible.name: "Start RemoteWM when I log in"; Accessible.checked: onboarding.startAtLogin
                            Row {
                                x: 10; anchors.verticalCenter: parent.verticalCenter; spacing: 8
                                Text { text: onboarding.startAtLogin ? "☑" : "☐"; color: onboarding.startAtLogin ? Theme.live : Theme.textDim; font.pixelSize: Theme.fMd }
                                Text { text: "Start RemoteWM when I log in"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm }
                            }
                            MouseArea { anchors.fill: parent; onClicked: onboarding.setStartAtLogin(!onboarding.startAtLogin) }
                        }
                        Para { text: "Something wrong? Command palette › “Report a problem” collects logs (without passwords or machine names) into one file." }
                    }
                }
            }

            // Footer
            Row {
                x: 28; anchors.bottom: parent.bottom; anchors.bottomMargin: 26; spacing: 5
                KeyCap { text: "Enter"; implicitHeight: 18 }
                Text { text: dlg.pageId === "done" ? "finish" : "next"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter }
                KeyCap { text: "Alt ←"; implicitHeight: 18 }
                Text { text: "back"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter }
                KeyCap { text: "Tab"; implicitHeight: 18 }
                Text { text: "next control"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter }
            }
            Row {
                anchors.right: parent.right; anchors.rightMargin: 28; anchors.bottom: parent.bottom; anchors.bottomMargin: 20; spacing: 8
                PillButton { text: "Close"; keyHint: "Esc"; onActivated: shell.closeTransient() }
                PillButton { visible: dlg.page > 0; text: "Back"; onActivated: dlg.go(-1) }
                PillButton {
                    text: dlg.pageId === "done" ? "Finish" : dlg.pageId === "machine" ? (hostField.text.trim() === "" ? "Skip" : "Add and test") : "Next"
                    keyHint: "Enter"; tone: Theme.local
                    enabledLook: !(dlg.pageId === "test" && dlg.test.state !== "ok" && dlg.test.state !== "failed")
                    onActivated: dlg.pageId === "done" ? dlg.finish() : dlg.go(1)
                }
            }
        }
    }
}
