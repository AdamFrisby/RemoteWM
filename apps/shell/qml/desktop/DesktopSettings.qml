import QtQuick
import QtQuick.Window

FocusScope {
    id: panel
    objectName: "desktopSettings"
    property string page: ""
    property string message: ""
    property string pendingAction: ""
    function dismiss() {
        if (pendingAction) {
            pendingAction = ""
            filter.input.forceActiveFocus()
        } else close()
    }
    visible: page !== ""
    function goTo(section) { filter.text = ""; page = section }
    function close() { page = ""; filter.text = ""; search.text = "" }
    function containsItem(root, item) {
        for (let p = item; p; p = p.parent) if (p === root) return true
        return false
    }
    onVisibleChanged: if (visible) Qt.callLater(function() {
        if (panel.visible) filter.input.forceActiveFocus()
    })
    Connections {
        target: panel.Window.window
        enabled: panel.visible
        function onActiveFocusItemChanged() {
            const item = panel.Window.window.activeFocusItem
            if (!item || !panel.containsItem(body, item)) return
            const y = item.mapToItem(body, 0, 0).y
            if (y < list.contentY) list.contentY = Math.max(0, y - 8)
            else if (y + item.height > list.contentY + list.height)
                list.contentY = Math.min(list.contentHeight - list.height, y + item.height - list.height + 8)
        }
    }
    // Keep delegates alive while status and volume reports change under the pointer.
    readonly property string machineIds: page === "machines" || page === "audio"
        ? Object.keys(backend.endpointsById).sort().join("|") : ""
    readonly property var pages: [
        ["settings", "General", "startup login fullscreen immersive host leader focus performance scaling snap tile tiling virtual desktop setup open with files links browser associations clipboard paste connection"],
        ["machines", "Machines", "connection troubleshoot retry sign in wake host identity add edit"],
        ["appearance", "Appearance", "theme wallpaper background picture image fit fill light dark system accent colour color guest gtk motion contrast labels native controls taskbar position auto-hide text size larger smaller font"],
        ["shortcuts", "Shortcuts", "keyboard bindings keys guest target host remote meta routing"],
        ["sessions", "Sessions and rules", "save restore windows startup launch layout"],
        ["notifications", "Notifications", "history notices"],
        ["clipboard", "Clipboard", "copy paste history sharing"],
        ["audio", "App volume", "playback sound mute mix pin focus microphone recording voice cable speaker listen"],
        ["help", "Help", "support report problem troubleshoot connection clipboard sound missing window"]
    ]
    readonly property var results: {
        const terms = filter.text.toLowerCase().trim().split(/\s+/)
        return pages.filter(p => terms.every(term => p.join(" ").toLowerCase().includes(term)))
    }
    readonly property string pageTitle: (pages.find(p => p[0] === page) || ["", ""])[1]
    onResultsChanged: if (visible && filter.text.trim() && results.length &&
                          !results.some(p => p[0] === page)) page = results[0][0]
    onPageChanged: {
        pendingAction = ""
        message = ""
        list.contentY = 0
        if (page === "sessions")
            for (const host of desktop.hosts)
                if (host.canLaunch) desktop.apps(host.endpointId)
    }

    component Label: Text {
        color: Theme.text
        font.family: Theme.sans
        font.pixelSize: Theme.fMd
        textFormat: Text.PlainText
        elide: Text.ElideRight
    }
    component ConfirmAction: Column {
        id: action
        required property string label
        required property string confirmLabel
        required property string prompt
        readonly property bool pending: panel.pendingAction === label
        signal confirmed()
        width: body.width; spacing: 8
        Flow {
            width: parent.width; spacing: 8
            PillButton {
                id: start
                objectName: action.label
                text: action.pending ? "Cancel" : action.label
                onActivated: {
                    panel.pendingAction = action.pending ? "" : action.label
                    panel.message = ""
                    forceActiveFocus()
                }
            }
            PillButton {
                objectName: action.confirmLabel
                visible: action.pending
                text: action.confirmLabel
                tone: Theme.danger
                onActivated: {
                    panel.pendingAction = ""
                    start.forceActiveFocus()
                    action.confirmed()
                }
            }
        }
        Label { visible: action.pending; text: action.prompt; width: parent.width; wrapMode: Text.Wrap }
    }
    component Toggle: Item {
        required property string label
        required property bool checked
        signal toggled()
        width: body.width
        objectName: "settingsToggle"
        height: Math.max(40, caption.implicitHeight + 14)
        Label {
            id: caption
            text: parent.label; width: parent.width - 90; anchors.verticalCenter: parent.verticalCenter
            wrapMode: Text.Wrap
        }
        MouseArea { anchors.fill: parent; onClicked: parent.toggled() }
        PillButton {
            text: parent.checked ? "On" : "Off"
            tone: parent.checked ? Theme.local : Theme.textDim
            anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
            Accessible.name: parent.label
            Accessible.role: Accessible.CheckBox
            Accessible.checked: parent.checked
            onActivated: parent.toggled()
        }
    }
    Rectangle { anchors.fill: parent; color: Theme.scrim; MouseArea { anchors.fill: parent; onClicked: panel.close() } }
    Rectangle {
        id: card
        readonly property bool enlarged: settings.textScale > 1.3
        readonly property real sideWidth: Math.min(width * 0.36, Math.max(176, Theme.fMd * 9))
        width: Math.min(enlarged ? 1080 : 840, parent.width - 32)
        height: Math.min(enlarged ? 800 : 610, parent.height - 40)
        anchors.centerIn: parent
        color: Theme.surface1; radius: Theme.radiusLg; border.color: Theme.lineStrong
        Accessible.role: Accessible.Dialog
        Accessible.name: "RemoteWM settings"
        MouseArea { anchors.fill: parent; acceptedButtons: Qt.AllButtons; onWheel: (event) => event.accepted = true }
        // The two ends of the tab chain wrap inside the dialog, including dynamic rows.
        Item {
            id: beforeControls
            activeFocusOnTab: true
            onActiveFocusChanged: if (activeFocus)
                afterControls.nextItemInFocusChain(false).forceActiveFocus(Qt.BacktabFocusReason)
        }
        Label {
            x: 24; y: (62 - height) / 2; width: parent.width - done.width - 60
            text: (card.enlarged ? "" : "Settings  /  ") + panel.pageTitle
            font.pixelSize: Math.min(Theme.fXl, 32); font.bold: true
        }
        PillButton { id: done; anchors.right: parent.right; anchors.margins: 20; y: 18; text: "Done"; keyHint: "Esc"; onActivated: panel.close() }
        Rectangle { x: 1; y: 62; width: parent.width - 2; height: 1; color: Theme.line }
        Flickable {
            id: sections
            x: 12; y: 78; width: card.sideWidth; height: card.height - y - 12
            contentWidth: width; contentHeight: sectionList.implicitHeight
            clip: true; boundsBehavior: Flickable.StopAtBounds
            Column {
                id: sectionList
                width: sections.width; spacing: card.height < 490 ? 1 : 4
                Field {
                    id: filter; width: sections.width; label: "Find settings"; placeholder: "Search…"
                    input.onActiveFocusChanged: if (input.activeFocus) sections.contentY = 0
                    input.objectName: "settingsSearch"
                    onAccepted: if (panel.results.length) {
                        panel.page = panel.results[0][0]
                        const first = body.nextItemInFocusChain(true)
                        if (panel.containsItem(body, first)) first.forceActiveFocus()
                    }
                }
                Label { visible: !panel.results.length; text: "No matches"; color: Theme.textDim }
                Repeater {
                    model: panel.results
                    Rectangle {
                        required property var modelData
                        width: sections.width
                        height: Math.max(sectionName.implicitHeight + 8, Math.min(38, (card.height - 155) / panel.pages.length - parent.spacing))
                        radius: Theme.radius
                        onActiveFocusChanged: {
                            if (!activeFocus) return
                            if (y < sections.contentY) sections.contentY = y
                            else if (y + height > sections.contentY + sections.height)
                                sections.contentY = y + height - sections.height
                        }
                        activeFocusOnTab: true
                        border.width: activeFocus ? 2 : 0
                        border.color: Theme.local
                        Keys.onReturnPressed: panel.page = modelData[0]
                        Keys.onEnterPressed: panel.page = modelData[0]
                        Keys.onSpacePressed: panel.page = modelData[0]
                        color: panel.page === modelData[0] ? Theme.surface3 : nav.containsMouse ? Theme.surface2 : "transparent"
                        Label {
                            id: sectionName
                            x: 12; width: parent.width - 24; anchors.verticalCenter: parent.verticalCenter
                            text: modelData[1]; wrapMode: Text.Wrap
                            color: panel.page === modelData[0] ? Theme.local : Theme.text
                        }
                        Accessible.role: Accessible.Button
                        Accessible.name: modelData[1]
                        Accessible.onPressAction: panel.page = modelData[0]
                        MouseArea { id: nav; anchors.fill: parent; hoverEnabled: true; onClicked: panel.page = modelData[0] }
                    }
                }
            }
        }
        Rectangle {
            x: sections.x + sections.width + 4
            y: sections.y + sections.visibleArea.yPosition * sections.height
            width: 3; height: sections.visibleArea.heightRatio * sections.height; radius: 2
            visible: sections.contentHeight > sections.height
            color: Theme.textDim
        }
        Label {
            x: list.x; y: list.y; width: list.width
            visible: panel.results.length === 0
            text: "No matching settings. Try a shorter search or clear the search field."
            wrapMode: Text.Wrap
        }
        Rectangle {
            x: list.x + list.width + 8
            y: list.y + list.visibleArea.yPosition * list.height
            width: 4; height: Math.max(12, list.visibleArea.heightRatio * list.height); radius: 2
            color: Theme.textDim
            visible: list.visible && list.contentHeight > list.height
        }
        Flickable {
            id: list
            visible: panel.results.length > 0
            x: sections.x + sections.width + 22; y: 78; width: parent.width - x - 24
            height: parent.height - y - Math.max(48, feedback.height + 16, undo.visible ? undo.height + 20 : 0)
            clip: true; contentWidth: width; contentHeight: body.implicitHeight
            boundsBehavior: Flickable.StopAtBounds
            Column {
                id: body
                width: list.width; spacing: 8
                Column {
                    visible: panel.page === "settings"
                    Toggle {
                        label: "Offer RemoteWM in Open With for files and web links"
                        visible: typeof openWith !== "undefined"
                        checked: visible && openWith.registered
                        onToggled: panel.message = openWith.setRegistered(!checked)
                            ? "Updated Open With. Your default apps are unchanged." : "Could not update Open With."
                    }
                    Toggle { label: "Start shell at login"; visible: typeof onboarding !== "undefined"; checked: visible && onboarding.startAtLogin; onToggled: if (!onboarding.setStartAtLogin(!checked)) panel.message = "Could not update startup preferences." }
                    Toggle { label: "Fullscreen on all participating displays  ·  Meta+F11"; checked: shell.fullscreen; onToggled: shell.fullscreen = !checked }
                    Toggle {
                        label: "Immersive startup  ·  always open in fullscreen Desktop"
                        checked: settings.immersive
                        onToggled: {
                            settings.immersive = !checked
                            if (settings.immersive) shell.fullscreen = true
                        }
                    }
                    Toggle { label: "Give the host first choice of system shortcuts"; checked: settings.hostShortcuts; onToggled: settings.hostShortcuts = !checked }
                    Label { text: "Ctrl+Alt+Home releases input and minimises RemoteWM. F11 goes to the focused app."; width: body.width; wrapMode: Text.Wrap; color: Theme.textDim }
                    Toggle { label: "Global Leader shortcut"; checked: settings.globalLeader; onToggled: settings.globalLeader = !checked }
                    Toggle { label: "Focus tiles on hover"; checked: settings.hoverFocus; onToggled: settings.hoverFocus = !checked }
                    Toggle { label: "Switch windows across desktops"; checked: !!desktop.settings.switcherAllDesktops; onToggled: desktop.setSetting("switcherAllDesktops", !checked) }
                    Toggle {
                        readonly property var current: desktop.desktops[desktop.currentDesktop] || ({})
                        label: "Automatically tile windows on this desktop"
                        enabled: !current.remote
                        checked: !!current.tiled
                        onToggled: desktop.setDesktopTiled(desktop.currentDesktop, !checked)
                    }
                    Toggle { label: "Allow pasting this computer’s clipboard into remote apps"; checked: settings.localClipboardOffers; onToggled: settings.localClipboardOffers = !checked }
                    Toggle { label: "Performance overlay"; checked: !!desktop.settings.performance; onToggled: desktop.setSetting("performance", !checked) }
                    Toggle { label: "Use nearest-neighbour scaling"; checked: !!desktop.settings.nearestSampling; onToggled: desktop.setSetting("nearestSampling", !checked) }
                    Toggle { label: "Suggest a second window after snapping"; checked: !!desktop.settings.snapAssist; onToggled: desktop.setSetting("snapAssist", !checked) }
                    Flow {
                        width: body.width
                        spacing: 8
                        PillButton { text: "Add connection"; onActivated: { panel.close(); shell.invoke("endpoint.add", {}) } }
                        PillButton { text: "First-run setup"; onActivated: { panel.close(); shell.invoke("onboarding.open", {}) } }
                    }
                }
                Column {
                    visible: panel.page === "machines"
                    width: parent.width; spacing: 14
                    Label {
                        width: parent.width; wrapMode: Text.Wrap; visible: !panel.machineIds
                        text: "No machines yet. Add a connection to see its status and controls here."
                    }
                    PillButton { text: "Add machine"; onActivated: { panel.close(); shell.invoke("endpoint.add", {}) } }
                    Repeater {
                        model: panel.page === "machines" && panel.machineIds ? panel.machineIds.split("|") : []
                        Column {
                            required property string modelData
                            readonly property var ep: backend.endpointsById[modelData] || ({})
                            readonly property bool review: !!ep.identityState || ep.state === "Identity changed"
                            readonly property bool connecting: ["Waking", "Probing", "Connecting", "Authenticating",
                                "Waiting for approval", "Reconnecting"].includes(ep.state)
                            readonly property bool paused: ep.state === "Output paused"
                            readonly property bool wake: ep.state === "Sleeping" && !!ep.canWake
                            width: body.width; spacing: 6
                            function act(action, close) {
                                const id = modelData
                                if (close) panel.close()
                                shell.invoke(action, {endpointId: id})
                            }
                            Rectangle { width: parent.width; height: 1; color: Theme.line }
                            Label { width: parent.width; text: (ep.name || "") + "   ·   " + (ep.disconnecting ? "Disconnecting…" : ep.state || "Offline"); font.bold: true }
                            Label {
                                width: parent.width; wrapMode: Text.Wrap
                                text: ep.disconnecting ? "" : ep.stateDetail || (ep.state === "Offline" ? "Check that the machine is awake and reachable, then reconnect." : "")
                                visible: text.length > 0; color: Theme.textDim
                            }
                            Label {
                                visible: !!ep.desktopChannel && ep.state === "Live"
                                width: parent.width; wrapMode: Text.Wrap
                                text: "Clipboard " + (ep.hostClipboardReady ? "shared" : "off") + "   ·   Desktop sound " +
                                      (ep.hostSoundReady ? "shared" : "off") +
                                      (ep.hostClipboardReady && ep.hostSoundReady ? "" :
                                      "\nCheck the Host tray menu on Windows. Sharing requires one controller. Clipboard policy and audio focus also apply.")
                                color: Theme.textDim
                            }
                            Flow {
                                width: parent.width; spacing: 8
                                PillButton {
                                    visible: ep.kind !== "projection" && ep.state !== "Live" && !ep.disconnecting &&
                                             !paused && (!connecting || review)
                                    text: review ? "Review identity" : wake ? "Wake" : ep.state === "Offline" ? "Connect" : "Retry"
                                    onActivated: act(review ? "identity.review" : wake ? "session.wake" : "session.reconnect", review)
                                }
                                PillButton {
                                    visible: ep.displayTransport === "remotewm_stream" &&
                                             ["locked", "logon", "secure_desktop"].includes(ep.consoleState)
                                    text: "Open sign-in screen"
                                    onActivated: { const id = modelData; panel.close(); desktop.goToEndpoint(id) }
                                }
                                PillButton { text: "Details"; onActivated: act("session.inspect", true) }
                                PillButton { visible: ep.kind !== "projection"; text: "Edit"; onActivated: act("endpoint.edit", true) }
                                PillButton {
                                    visible: paused && ep.kind !== "projection"
                                    objectName: "resume-" + (ep.alias || modelData)
                                    text: "Resume display"; onActivated: act("session.output.toggle", false)
                                }
                                PillButton {
                                    visible: ep.kind !== "projection" && !ep.disconnecting && (ep.state === "Live" || paused || connecting)
                                    objectName: "disconnect-" + (ep.alias || modelData)
                                    text: connecting ? "Cancel connection" : "Disconnect"
                                    Accessible.name: text + " · " + (ep.name || "")
                                    onActivated: act("session.disconnect", false)
                                }
                            }
                        }
                    }
                }
                Column {
                    id: mixer
                    visible: panel.page === "audio"
                    width: parent.width; spacing: 12
                    property int revision: 0
                    // Replacing a repeater's model during a drag destroys the grabbed delegate.
                    property bool adjusting: false
                    onAdjustingChanged: if (!adjusting) Qt.callLater(refresh)
                    function refresh() { revision++ }
                    Connections {
                        target: desktop.windows
                        enabled: mixer.visible && !mixer.adjusting
                        function onDataChanged() { mixer.revision++ }
                        function onRowsInserted() { mixer.revision++ }
                        function onRowsRemoved() { mixer.revision++ }
                        function onModelReset() { mixer.revision++ }
                    }
                    readonly property var channels: {
                        if (!visible || backend.shielded) return []
                        revision
                        const rows = [], seen = new Set()
                        for (let i = 0; i < desktop.windows.count; ++i) {
                            const w = desktop.windows.get(i)
                            if (w.popup || !w.audioProcess || !(w.volumePercent >= 0)) continue
                            const key = w.endpointId + "/" + w.audioProcess
                            if (seen.has(key)) continue
                            seen.add(key)
                            rows.push(w)
                        }
                        return rows
                    }
                    Label { text: "Playback on this computer"; font.bold: true }
                    Flow {
                        width: parent.width; spacing: 8
                        PillButton { text: "Follow focus"; onActivated: shell.invoke("audio.follow_focus", {}) }
                        PillButton { text: backend.audio.mutedAll ? "Unmute all" : "Mute all"; onActivated: shell.invoke("audio.mute_all", {}) }
                    }
                    Repeater {
                        model: mixer.visible && panel.machineIds ? panel.machineIds.split("|") : []
                        Column {
                            required property string modelData
                            readonly property var ep: backend.endpointsById[modelData] || ({})
                            readonly property int level: ep.playbackPercent ?? 100
                            width: mixer.width; spacing: 4
                            visible: ep.state === "Live" && !!ep.audioAction && ep.audioAction !== "unavailable"
                            function adjust(step) {
                                backend.invokeCommand("audio.volume", {endpointId: modelData, percent: Math.max(0, Math.min(100, level + step))})
                            }
                            Label {
                                width: parent.width
                                text: ep.name + "   ·   " + (ep.desktopChannel && ep.audioAction === "play" && !ep.hostSoundReady
                                    ? "Allow audio sharing on the Host" : ep.audioReason || ep.audioAction)
                            }
                            Label {
                                width: parent.width; visible: !!ep.playbackWindow || !!ep.playbackSourceFailed
                                text: ep.playbackSourceFailed ? "Selected app unavailable · playback paused" : "Single app selected"
                                color: Theme.textDim
                            }
                            Flow {
                                width: parent.width; spacing: 8
                                PillButton {
                                    visible: !!ep.playbackWindow || !!ep.playbackSourceFailed
                                    text: ep.processPlaybackOnly ? "Clear selection" : "All desktop sound"
                                    onActivated: backend.invokeCommand("audio.source", {endpointId: modelData, window: "desktop"})
                                }
                                PillButton { text: "−"; Accessible.name: "Lower playback volume"; onActivated: adjust(-5) }
                                Label { text: level + "%"; width: 52; height: 32; verticalAlignment: Text.AlignVCenter }
                                PillButton { text: "+"; Accessible.name: "Raise playback volume"; onActivated: adjust(5) }
                                PillButton {
                                    text: ep.audioPinned ? "Unpin" : "Pin audio"
                                    onActivated: shell.invoke("audio.pin.toggle", {endpointId: modelData})
                                }
                                PillButton {
                                    text: ep.inAudioMix ? "Remove from mix" : "Add to mix"
                                    onActivated: backend.invokeCommand("audio.mix.toggle", {endpointId: modelData})
                                }
                            }
                            Column {
                                width: parent.width; spacing: 4
                                visible: !!ep.processPlaybackOnly && !!ep.hostSoundReady
                                Label { text: "Choose an app to hear"; font.bold: true }
                                Repeater {
                                    model: {
                                        if (!parent.visible || backend.shielded) return []
                                        mixer.revision
                                        const rows = []
                                        for (let i = 0; i < desktop.windows.count; ++i) {
                                            const w = desktop.windows.get(i)
                                            if (w.endpointId === modelData && !w.popup) rows.push(w)
                                        }
                                        return rows
                                    }
                                    Row {
                                        required property var modelData
                                        width: parent.width; spacing: 8
                                        Label {
                                            width: parent.width - choose.width - 8
                                            anchors.verticalCenter: parent.verticalCenter
                                            text: modelData.title || modelData.appName
                                            elide: Text.ElideRight
                                        }
                                        PillButton {
                                            id: choose
                                            text: ep.playbackWindow === modelData.id.split(":").pop() && !ep.playbackSourceFailed ? "Selected" : "Listen"
                                            onActivated: backend.invokeCommand("audio.source", {endpointId: modelData.endpointId, window: modelData.id})
                                        }
                                    }
                                }
                            }
                        }
                    }
                    Rectangle { width: parent.width; height: 1; color: Theme.line }
                    Label { text: "Controller microphone"; font.bold: true }
                    Label {
                        width: parent.width; wrapMode: Text.Wrap; color: Theme.textDim
                        text: "On the Windows Host, allow a virtual cable in the tray menu. Choose the cable output as the microphone in the remote app. Sharing stops when this desktop is hidden or locked."
                    }
                    Repeater {
                        model: mixer.visible && panel.machineIds ? panel.machineIds.split("|") : []
                        Column {
                            required property string modelData
                            readonly property var machine: backend.endpointsById[modelData] || ({})
                            property bool asking: false
                            visible: !!machine.canReceiveMicrophone && machine.state === "Live"
                            onVisibleChanged: asking = false
                            width: mixer.width; spacing: 6
                            Label {
                                width: parent.width; wrapMode: Text.Wrap
                                text: (machine.name || "") + (!machine.microphoneReady ? " · Host permission required" :
                                    asking ? " · Send your default microphone to apps using this cable?" : "")
                            }
                            Row {
                                visible: !!machine.microphoneReady && !backend.microphoneEndpoint
                                spacing: 8
                                PillButton {
                                    text: asking ? "Start sharing microphone" : "Share microphone…"
                                    onActivated: {
                                        if (asking) backend.startMicrophone(modelData, panel.Window.window)
                                        asking = !asking
                                    }
                                }
                                PillButton { visible: asking; text: "Cancel"; onActivated: asking = false }
                            }
                        }
                    }
                    Rectangle { width: parent.width; height: 1; color: Theme.line }
                    Label { text: "Playback on remote Hosts"; font.bold: true }
                    Label {
                        width: parent.width; wrapMode: Text.WordWrap; color: Theme.textDim
                        text: mixer.channels.length
                            ? "Changes affect everyone listening on the Host. Windows from the same process share a level."
                            : "Start playback in an app on a connected Windows Host. Only apps with a playback session on the default device appear here."
                    }
                    Repeater {
                        model: mixer.channels
                        Column {
                            id: channel
                            required property var modelData
                            width: mixer.width
                            readonly property var host: backend.endpointsById[modelData.endpointId] || ({})
                            Label { text: channel.modelData.appName + "  ·  " + channel.modelData.endpointName; width: parent.width; elide: Text.ElideRight }
                            Row {
                                width: parent.width; spacing: 10
                                Item {
                                    id: slider
                                    width: Math.max(40, parent.width - 155); height: 38
                                    readonly property int level: mouse.pressed
                                        ? Math.max(0, Math.min(100, Math.round(100 * mouse.mouseX / width)))
                                        : channel.modelData.volumePercent
                                    Accessible.role: Accessible.Slider
                                    Accessible.name: channel.modelData.appName + " volume, " + level + "%"
                                    Accessible.onIncreaseAction: backend.setAppVolume(channel.modelData.id, Math.min(100, level + 5))
                                    Accessible.onDecreaseAction: backend.setAppVolume(channel.modelData.id, Math.max(0, level - 5))
                                    Rectangle { width: parent.width; height: 5; anchors.verticalCenter: parent.verticalCenter; radius: 3; color: Theme.lineStrong }
                                    Rectangle { width: parent.width * slider.level / 100; height: 5; anchors.verticalCenter: parent.verticalCenter; radius: 3; color: Theme.local }
                                    Rectangle { x: (parent.width - width) * slider.level / 100; anchors.verticalCenter: parent.verticalCenter; width: 14; height: 14; radius: 7; color: Theme.text }
                                    MouseArea {
                                        id: mouse
                                        anchors.fill: parent
                                        preventStealing: true
                                        onPressed: mixer.adjusting = true
                                        onCanceled: mixer.adjusting = false
                                        onReleased: (event) => {
                                            backend.setAppVolume(channel.modelData.id,
                                                Math.max(0, Math.min(100, Math.round(100 * event.x / width))))
                                            mixer.adjusting = false
                                        }
                                    }
                                }
                                Label { text: slider.level + "%"; width: 44; anchors.verticalCenter: parent.verticalCenter }
                                PillButton {
                                    text: channel.modelData.audioMuted ? "Unmute" : "Mute"
                                    anchors.verticalCenter: parent.verticalCenter
                                    onActivated: desktop.windowAction(channel.modelData.id, channel.modelData.audioMuted ? "unmuteApp" : "muteApp")
                                }
                            }
                            PillButton {
                                visible: !!channel.host.processPlayback && !!channel.host.hostSoundReady
                                text: channel.host.playbackWindow === channel.modelData.id.split(":").pop() && !channel.host.playbackSourceFailed
                                    ? "Listening to this app only" : "Listen to this app only"
                                onActivated: backend.invokeCommand("audio.source", {endpointId: channel.modelData.endpointId, window: channel.modelData.id})
                            }
                        }
                    }
                }
                Column {
                    visible: panel.page === "appearance"
                    Label { text: "Colour scheme"; font.bold: true }
                    Flow {
                        width: body.width; spacing: 6
                        Repeater {
                            model: ["Dark", "Light", "System"]
                            PillButton {
                                required property string modelData
                                readonly property bool selected: settings.colourScheme === modelData.toLowerCase()
                                text: (selected ? "✓  " : "") + modelData
                                tone: selected ? Theme.local : Theme.text
                                onActivated: settings.colourScheme = modelData.toLowerCase()
                            }
                        }
                    }
                    Label { text: "Accent"; font.bold: true; topPadding: 10 }
                    Flow {
                        width: body.width; spacing: 6
                        Repeater {
                            model: ["Amber", "Blue", "Teal", "Violet", "System"]
                            PillButton {
                                required property string modelData
                                readonly property string name: modelData.toLowerCase()
                                text: (settings.accent === name ? "✓  " : "") + modelData
                                tone: Theme.accentColour(name)
                                onActivated: settings.accent = name
                            }
                        }
                    }
                    Label { text: "Window and panel colours"; font.bold: true; topPadding: 10 }
                    Label {
                        text: settings.highContrast ? "High contrast temporarily overrides custom tints."
                            : "Pick a palette or change individual tints. Brightness adjusts to your light or dark scheme."
                        color: Theme.textDim; width: body.width; wrapMode: Text.Wrap
                    }
                    Flow {
                        width: body.width; spacing: 6
                        Repeater {
                            model: [
                                ["Ocean", "#2270bc", "#61748e", "#14547c", "#168783"],
                                ["Forest", "#439463", "#5f776a", "#25553d", "#648244"],
                                ["Dusk", "#a257da", "#776289", "#563482", "#c65572"],
                                ["Graphite", "#929292", "#444444", "#222222", "#555555"]
                            ]
                            PillButton {
                                required property var modelData
                                text: modelData[0]
                                onActivated: settings.chromeColours = ({ activeTitle: modelData[1], inactiveTitle: modelData[2],
                                                                        taskbar: modelData[3], launcher: modelData[4] })
                            }
                        }
                        PillButton { text: "Reset tints"; onActivated: settings.chromeColours = ({}) }
                    }
                    Repeater {
                        model: [["activeTitle", "Active title bar"], ["inactiveTitle", "Inactive title bar"],
                                ["taskbar", "Taskbar"], ["launcher", "Start menu"]]
                        Flow {
                            id: part
                            required property var modelData
                            readonly property string area: modelData[0]
                            readonly property string tint: settings.chromeColours[area] || ""
                            width: body.width; spacing: 8
                            Rectangle {
                                width: 28; height: 28; radius: 5
                                color: part.tint || Theme.surface1
                                border.width: 1; border.color: Theme.lineStrong
                            }
                            PillButton { text: part.modelData[1] + "…"; onActivated: settings.chooseChromeColour(part.area) }
                            PillButton { visible: part.tint !== ""; text: "Reset"; onActivated: settings.resetChromeColour(part.area) }
                        }
                    }
                    Label { text: "Desktop wallpaper"; font.bold: true; topPadding: 10 }
                    Flow {
                        width: body.width; spacing: 6
                        readonly property bool custom: settings.wallpaper.toString() !== ""
                        PillButton {
                            text: "Choose image…"
                            onActivated: panel.message = settings.chooseWallpaper() ? "" : "Choose a local PNG, JPEG or BMP image up to 64 megapixels."
                        }
                        PillButton { visible: parent.custom; text: (settings.wallpaperFit ? "" : "✓  ") + "Fill"; onActivated: settings.wallpaperFit = false }
                        PillButton { visible: parent.custom; text: (settings.wallpaperFit ? "✓  " : "") + "Fit"; onActivated: settings.wallpaperFit = true }
                        PillButton { visible: parent.custom; text: "Restore default"; onActivated: { settings.clearWallpaper(); panel.message = "" } }
                    }
                    Label {
                        text: "Applies to all RemoteWM desktops on this computer. Fill crops the edges. Fit shows the whole image."
                        color: Theme.textDim; width: body.width; wrapMode: Text.Wrap; bottomPadding: 8
                    }
                    Toggle {
                        label: "Match new Linux apps to the shell’s light or dark mode"
                        checked: settings.matchAppTheme
                        onToggled: settings.matchAppTheme = !checked
                    }
                    Label {
                        text: "Applies to compatible GTK apps launched through the seamless agent. Existing windows and the remote desktop keep their settings."
                        color: Theme.textDim; width: body.width; wrapMode: Text.Wrap; bottomPadding: 8
                    }
                    Toggle { label: "High contrast"; checked: settings.highContrast; onToggled: settings.highContrast = !checked }
                    Toggle { label: "Reduce motion"; checked: settings.reducedMotion; onToggled: settings.reducedMotion = !checked }
                    Toggle {
                        label: "Use native controls in supported Windows apps"
                        checked: !!desktop.settings.preferNativeControls
                        onToggled: desktop.setSetting("preferNativeControls", !checked)
                    }
                    Toggle { label: "Compact window controls"; checked: !!desktop.settings.compactChrome; onToggled: desktop.setSetting("compactChrome", !checked) }
                    Flow {
                        width: body.width
                        spacing: 8
                        PillButton { text: "Compact frames"; onActivated: { desktop.setSetting("titleHeight", 24); desktop.setSetting("borderWidth", 1) } }
                        PillButton { text: "Standard"; onActivated: { desktop.setSetting("titleHeight", 30); desktop.setSetting("borderWidth", 2) } }
                        PillButton { text: "Large"; onActivated: { desktop.setSetting("titleHeight", 38); desktop.setSetting("borderWidth", 4) } }
                    }
                    Toggle { label: "Square corners"; checked: !!desktop.settings.squareCorners; onToggled: desktop.setSetting("squareCorners", !checked) }
                    Toggle { label: "Group taskbar buttons"; checked: !!desktop.settings.groupTaskbar; onToggled: desktop.setSetting("groupTaskbar", !checked) }
                    Toggle { label: "Show machine names on the taskbar"; checked: !!desktop.settings.showHostLabels; onToggled: desktop.setSetting("showHostLabels", !checked) }
                    Toggle { label: "Auto-hide the taskbar"; checked: !!desktop.settings.autoHideTaskbar; onToggled: desktop.setSetting("autoHideTaskbar", !checked) }
                    Toggle { label: "Taskbar at top"; checked: desktop.settings.taskbarPosition === "top"; onToggled: desktop.setSetting("taskbarPosition", checked ? "bottom" : "top") }
                    Flow {
                        width: body.width
                        spacing: 8
                        PillButton { text: "Smaller text"; onActivated: settings.textScale -= 0.1 }
                        Label { text: Math.round(settings.textScale * 100) + "%" }
                        PillButton { text: "Larger text"; onActivated: settings.textScale += 0.1 }
                    }
                }
                Column {
                    visible: panel.page === "shortcuts"; spacing: 10
                    Label {
                        text: "Meta+F11 toggles fullscreen. Ctrl+Alt+Home returns to the host. Choose where Desktop shortcuts go or edit a binding and press Enter."
                        wrapMode: Text.Wrap; color: Theme.textDim; width: body.width
                    }
                    Label { visible: shell.leaderSequence === "Meta"; text: "A Meta tap is the Leader. Choose another Leader to restore launcher or guest taps." }
                    Toggle { visible: shell.leaderSequence !== "Meta"; label: "Send a tap of Meta to the guest"; checked: !!desktop.settings.remoteMetaTap; onToggled: desktop.setSetting("remoteMetaTap", !checked) }
                    Toggle {
                        visible: Qt.platform.os === "windows" && !settings.hostShortcuts
                        label: "Keep Alt+Tab and Alt+Shift+Tab on Windows"
                        checked: settings.hostAltTab
                        onToggled: settings.hostAltTab = !checked
                    }
                    Toggle { label: "Let the host handle system shortcuts first (all modes)"; checked: settings.hostShortcuts; onToggled: settings.hostShortcuts = !checked }
                    ConfirmAction {
                        label: "Restore defaults"
                        confirmLabel: "Reset shortcuts"
                        prompt: "Replace all custom keyboard shortcuts with the defaults?"
                        onConfirmed: { desktop.resetBindings(); panel.message = "Default shortcuts restored." }
                    }
                    Repeater {
                        model: panel.page === "shortcuts" ? desktop.keymap : []
                        Column {
                            id: bindingRow
                            required property var modelData
                            required property int index
                            width: body.width
                            Label { width: parent.width; text: modelData.title; wrapMode: Text.Wrap }
                            Row {
                                spacing: 8
                                Field {
                                    width: Math.max(96, body.width - destination.width - 8)
                                    text: bindingRow.modelData.keys
                                    label: bindingRow.modelData.title
                                    showLabel: false
                                    onAccepted: {
                                        const problem = desktop.rebind(bindingRow.index, text)
                                        panel.message = problem || "Shortcut saved."
                                    }
                                }
                                PillButton {
                                    id: destination
                                    anchors.verticalCenter: parent.verticalCenter
                                    text: bindingRow.modelData.remote ? "Guest" : "RemoteWM"
                                    tone: bindingRow.modelData.remote ? Theme.info : Theme.local
                                    Accessible.name: bindingRow.modelData.title + " goes to " + text + ". Change destination"
                                    onActivated: desktop.setRemoteBinding(bindingRow.index, !bindingRow.modelData.remote)
                                }
                            }
                        }
                    }
                }
                Column {
                    visible: panel.page === "sessions"; spacing: 12
                    Label { text: "Save up to 32 windows. Restore reconnects Hosts and launches missing apps. Documents are omitted."; color: Theme.textDim; width: body.width; wrapMode: Text.Wrap }
                    Row {
                        spacing: 8
                        Field {
                            id: nameField; width: body.width - saveButton.width - 8
                            label: "Session name"; input.maximumLength: 48
                            input.objectName: "sessionName"
                            onAccepted: saveButton.activated()
                        }
                        PillButton {
                            id: saveButton
                            text: "Save session"; anchors.bottom: parent.bottom
                            onActivated: {
                                const problem = desktop.saveSessionWithFeedback(nameField.text)
                                if (problem) {
                                    panel.message = problem
                                    nameField.input.forceActiveFocus()
                                    return
                                }
                                nameField.text = ""
                                panel.message = "Session saved."
                            }
                        }
                    }
                    Repeater {
                        model: Object.keys(desktop.sessions)
                        Flow {
                            required property string modelData
                            width: body.width; spacing: 8
                            Label {
                                readonly property real space: body.width - startup.width - restoreButton.width - removeButton.width - 24
                                width: space < 150 ? body.width : space
                                text: modelData
                                wrapMode: Text.WrapAnywhere
                            }
                            PillButton {
                                id: startup
                                text: desktop.startupSession === modelData ? "At startup ✓" : "Use at startup"
                                onActivated: desktop.setStartupSession(desktop.startupSession === modelData ? "" : modelData)
                            }
                            PillButton {
                                id: restoreButton
                                text: "Restore"
                                onActivated: {
                                    if (desktop.restoreStatus) {
                                        panel.message = "Finish or cancel the current restore first."
                                        return
                                    }
                                    desktop.restoreSession(modelData)
                                    panel.close()
                                }
                            }
                            PillButton {
                                id: removeButton
                                text: "Remove"; Accessible.name: "Remove session " + modelData
                                onActivated: { panel.message = "Session removed."; desktop.removeSession(modelData) }
                            }
                        }
                    }
                    Label { text: "Window rules"; font.bold: true }
                    Label { width: body.width; text: "Right-click a title bar and choose “Always open this app here”."; color: Theme.textDim; wrapMode: Text.Wrap }
                    Repeater {
                        model: Object.keys(desktop.rules)
                        Row {
                            required property string modelData
                            readonly property var rule: desktop.rules[modelData] || ({})
                            Label { width: body.width - removeRuleButton.width - 12; wrapMode: Text.Wrap; text: rule.app + " · " + rule.host + " · Desktop " + (rule.desktop + 1) + " · Display " + (rule.display + 1) }
                            PillButton {
                                id: removeRuleButton
                                text: "Remove"; Accessible.name: "Remove rule for " + parent.rule.app
                                onActivated: { panel.message = "Rule removed."; desktop.removeRule(modelData) }
                            }
                        }
                    }
                }
                Column {
                    visible: panel.page === "clipboard"; spacing: 12
                    Field { id: search; width: body.width; label: "Search clipboard"; placeholder: "Machine, format, zone or time" }
                    Label {
                        width: body.width; wrapMode: Text.Wrap; color: Theme.textDim
                        text: "Choose Copy here to put an item on this computer’s clipboard. Older items may expire."
                    }
                    ConfirmAction {
                        label: "Clear clipboard history"
                        confirmLabel: "Clear history"
                        prompt: "Remove all shared clipboard offers? This computer’s clipboard will stay unchanged."
                        onConfirmed: if (!backend.invokeCommand("clipboard.clear", {}))
                            panel.message = "Could not clear history. Check the connection to RemoteWM."
                    }
                    Label { visible: !backend.clipboardHistory.length; text: "No recent remote clipboard offers"; color: Theme.textDim }
                    Label {
                        width: body.width; wrapMode: Text.Wrap
                        visible: backend.clipboardHistory.length > 0 && clipboardResults.count === 0
                        text: "No matching copies. Try a machine name or clear the search."
                    }
                    Repeater {
                        id: clipboardResults
                        model: {
                            const term = search.text.trim().toLowerCase()
                            const rows = []
                            for (const item of backend.clipboardHistory) {
                                const summary = [item.time, item.format, item.source, item.zone,
                                    item.bytes ? item.bytes + " B" : ""].filter(Boolean).join("  ·  ")
                                if (summary.toLowerCase().includes(term)) rows.push({summary, id: item.id})
                            }
                            return rows
                        }
                        Row {
                            required property var modelData
                            readonly property string summary: modelData.summary
                            Label { width: body.width - copyButton.width - 10; wrapMode: Text.Wrap; text: parent.summary }
                            PillButton {
                                id: copyButton
                                text: "Copy here"
                                onActivated: {
                                    if (backend.invokeCommand("clipboard.copy_to_local", {offer: modelData.id}))
                                        panel.close()
                                }
                            }
                        }
                    }
                }
                Column {
                    visible: panel.page === "help"
                    width: body.width; spacing: 10
                    Label { text: "Machine offline or stuck connecting"; font.bold: true; width: parent.width; wrapMode: Text.Wrap }
                    Label {
                        width: parent.width; wrapMode: Text.Wrap; color: Theme.textDim
                        text: "Check that the machine is awake and reachable. In Machines, open Details to see the last error. Cancel a connection in progress before trying again."
                    }
                    PillButton { text: "Open Machines"; onActivated: panel.goTo("machines") }
                    Label { text: "Missing a window?"; font.bold: true }
                    Label {
                        width: parent.width; wrapMode: Text.Wrap; color: Theme.textDim
                        text: "Open Overview and type part of the title. Check other desktops and displays before launching another copy."
                    }
                    PillButton { text: "Open Overview"; onActivated: { panel.close(); desktop.showOverview() } }
                    Label { text: "Clipboard or sound unavailable"; font.bold: true; width: parent.width; wrapMode: Text.Wrap }
                    Label {
                        width: parent.width; wrapMode: Text.Wrap; color: Theme.textDim
                        text: "On a Windows Host, allow sharing in its tray after connecting. Copy the item again after enabling sharing. For sound, check the selected app and the playback level."
                    }
                    Flow {
                        width: parent.width; spacing: 8
                        PillButton { text: "Clipboard"; onActivated: panel.goTo("clipboard") }
                        PillButton { text: "App volume"; onActivated: panel.goTo("audio") }
                    }
                    Label { text: "Still stuck?"; font.bold: true }
                    Label {
                        width: parent.width; wrapMode: Text.Wrap; color: Theme.textDim
                        text: "Review recent messages or prepare a local report. You choose what to include."
                    }
                    Flow {
                        width: parent.width; spacing: 8
                        PillButton { text: "Notifications"; onActivated: panel.goTo("notifications") }
                        PillButton { text: "Report a problem…"; onActivated: { panel.close(); shell.invoke("support.report", {}) } }
                    }
                }
                Column {
                    visible: panel.page === "notifications"; spacing: 12
                    ConfirmAction {
                        visible: desktop.notices.length > 0
                        label: "Clear notifications"
                        confirmLabel: "Clear all"
                        prompt: "Remove all recent notifications?"
                        onConfirmed: { desktop.clearNotices(); panel.message = "Notifications cleared." }
                    }
                    Label { visible: desktop.notices.length === 0; text: "No recent notifications"; color: Theme.textDim }
                    Repeater {
                        model: desktop.notices
                        Column {
                            required property var modelData
                            spacing: 4
                            Label { width: body.width; text: modelData.time + "   " + modelData.title; font.bold: true; color: modelData.level === "error" ? Theme.danger : Theme.text }
                            Label { width: body.width; text: modelData.body; wrapMode: Text.Wrap; color: Theme.textDim }
                        }
                    }
                }
            }
        }
        PillButton {
            id: undo
            visible: panel.page === "sessions" && text.length > 0
            text: desktop.undoRemovalLabel
            anchors.right: list.right; y: parent.height - 38
            onActivated: panel.message = desktop.undoRemoval()
        }
        Item {
            id: afterControls
            activeFocusOnTab: true
            onActiveFocusChanged: if (activeFocus) done.forceActiveFocus(Qt.TabFocusReason)
        }
        Label {
            id: feedback
            objectName: "settingsFeedback"
            x: list.x; width: list.width - (undo.visible ? undo.width + 8 : 0)
            y: parent.height - Math.max(24 + height / 2, height + 8); text: panel.message; color: Theme.local
            wrapMode: Text.Wrap; maximumLineCount: 2
        }
    }
}
