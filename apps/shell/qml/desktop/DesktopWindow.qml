import QtQuick
import QtQuick.Window

// Desktop mode (ADR 0010): one borderless desktop surface per local display. Remote application windows from
// every host are items inside it (WindowFrame) — the shell is the window manager: it owns stacking, geometry,
// virtual desktops, Alt+Tab and the task bar. Everything goes through the `desktop` object (DesktopController);
// keyboard and pointer input reach remote windows through the same ShellController path as everywhere else.
// The task bar and the launcher come from qml/desktop/panel when those components are built in; otherwise a
// minimal task bar and launcher of this file's own are used.
Window {
    id: root
    required property int displayIndex
    property string displayName: ""
    property bool fullscreenMode: false
    property bool usePanel: true                 // false: always use the built-in fallback task bar / launcher
    readonly property bool isUi: shell.uiDisplay === displayIndex
    property int remotewmDisplayIndex: displayIndex   // read by the shell's event filter
    visible: false   // shown by the window manager once placed on its display
    color: Theme.bg
    title: "RemoteWM — desktop" + (displayName !== "" ? " — " + displayName : "") + (backend.coreState === "demo" ? " — demo" : "")
    Rectangle {
        visible: !!backend.microphoneEndpoint && !backend.shielded
        anchors.horizontalCenter: parent.horizontalCenter
        y: root.barOnTop ? root.barHeight + 6 : 6
        width: Math.min(parent.width - 12, 420); height: 40; radius: 8; z: 8800
        color: Theme.surface1; border.color: Theme.danger
        Text {
            x: 12; anchors.verticalCenter: parent.verticalCenter
            width: parent.width - stopMic.width - 32; elide: Text.ElideRight; textFormat: Text.PlainText
            color: Theme.danger; font.bold: true; font.family: Theme.sans
            text: "Microphone on · " + (backend.endpointsById[backend.microphoneEndpoint]?.name || "")
        }
        PillButton {
            id: stopMic; text: "Stop microphone"; tone: Theme.danger
            anchors.right: parent.right; anchors.rightMargin: 6; anchors.verticalCenter: parent.verticalCenter
            onActivated: backend.stopMicrophone()
        }
    }
    AgentBadge { anchors.right: parent.right; anchors.rightMargin: 8; y: 44; z: 8900 }
    InputComposition { anchors.horizontalCenter: parent.horizontalCenter; y: parent.height - 92; z: 6600 }
    flags: fullscreenMode ? (Qt.Window | Qt.FramelessWindowHint) : Qt.Window

    readonly property rect displayRect: { desktop.displayRevision; return desktop.displayRect(displayIndex) }
    readonly property rect workRect: { desktop.displayRevision; return desktop.workArea(displayIndex) }
    readonly property int barHeight: desktop.settings.taskbarHeight || 44
    readonly property bool barOnTop: desktop.settings.taskbarPosition === "top"
    readonly property Item barItem: panelBar.status === Loader.Ready ? panelBar.item : fallbackBar.item
    readonly property Item startItem: startMenu.status === Loader.Ready ? startMenu.item : null
    readonly property bool launcherOpen: (startItem !== null && startItem.open === true) || fallbackLauncher.open
    readonly property bool barPopupOpen: barItem !== null && barItem.popupOpen === true
    readonly property bool anyPopupOpen: transferPrompt.visible || preferences.visible || launcherOpen || barPopupOpen || windowMenu.open

    // The window manager calls this after placing the window; the surface tells the controller how large it is.
    function reportStage() {
        if (width <= 0 || height <= 0) return
        workspace.setStageRect(displayIndex, root.x, root.y, width, height)
        desktop.setSurfaceSize(displayIndex, width, height)
    }
    onWidthChanged: reportStage()
    onHeightChanged: reportStage()
    onDisplayIndexChanged: reportStage()
    Component.onCompleted: reportStage()

    function closePopups() {
        preferences.close()
        if (startItem && startItem.open) startItem.close()
        fallbackLauncher.open = false
        windowMenu.close()
        if (barItem && typeof barItem.closePopups === "function") barItem.closePopups()
    }
    onIsUiChanged: if (!isUi) closePopups()

    // While a popup of this surface holds the keyboard nothing is forwarded to a remote window.
    Binding { target: desktop; property: "panelActive"; value: root.anyPopupOpen; when: root.isUi; restoreMode: Binding.RestoreNone }
    // Popups of the task bar that own native text fields (rename a desktop, the calendar) get real key events.
    Binding { target: shell; property: "textEntryActive"; value: true; when: root.isUi && (preferences.visible || root.barPopupOpen) && !root.launcherOpen && !windowMenu.open }

    // Keys for local UI arrive from the shell controller (never through QML focus), in strict priority order.
    Connections {
        target: shell
        enabled: root.isUi
        function onLocalKey(key, mods, text) {
            if (backend.shielded) curtain.handleKey(key, mods, text)
            else if (transferPrompt.visible) { if (key === Qt.Key_Escape) transferPrompt.answer(false) }
            else if (shell.identityOpen) identityDialog.handleKey(key, mods, text)
            else if (shell.paletteOpen) palette.handleKey(key, mods, text)
            else if (shell.addEndpointOpen || shell.enrolOpen || shell.onboardingOpen || shell.reportOpen) { if (key === Qt.Key_Escape) shell.closeTransient() }
            else if (shell.inspectorOpen) inspector.handleKey(key, mods, text)
            else if (preferences.visible) { if (key === Qt.Key_Escape) preferences.dismiss() }
            else if (windowMenu.open) windowMenu.handleKey(key)
            else if (root.startItem && root.startItem.open) { if (!root.startItem.handleKey(key, mods, text) && key === Qt.Key_Escape) root.startItem.close() }
            else if (fallbackLauncher.open) { if (key === Qt.Key_Escape) fallbackLauncher.open = false }
            else if (root.barPopupOpen) { if (key === Qt.Key_Escape) root.closePopups() }
            else if (key === Qt.Key_Escape) shell.closeTransient()
        }
    }
    Connections {
        target: desktop
        function onPreferencesRequested(page) {
            if (!root.isUi) return
            root.closePopups()
            preferences.page = page
        }
        function onLauncherRequested() {
            if (!root.isUi) return
            // The panel's StartMenu listens to this signal itself; only the built-in fallback is driven from here.
            if (!root.startItem) fallbackLauncher.open = !fallbackLauncher.open
        }
        function onWindowMenuRequested(id) {
            var w = desktop.windows.byId(id)
            if (root.isUi && w.id) windowMenu.openAt(id, w.x - root.displayRect.x + 8, w.y - root.displayRect.y + desktop.frameMetrics.title)
        }
        function onCurrentDesktopChanged() {
            if (!Theme.motion || headless) return
            slide.from = desktop.switchDirection * 140
            switchAnim.restart()
        }
    }

    // ---- wallpaper follows the local palette ----
    Rectangle {
        anchors.fill: parent
        gradient: Gradient {
            GradientStop { position: 0.0; color: Theme.light ? "#EDF3FB" : "#0B1220" }
            GradientStop { position: 0.55; color: Theme.light ? "#DBE6F6" : "#0C1626" }
            GradientStop { position: 1.0; color: Theme.light ? "#C7D7EC" : "#101B2E" }
        }
        // Soft diagonal bands give the surface depth without competing with windows.
        Repeater {
            model: 5
            Rectangle {
                required property int index
                x: root.width * (0.12 + index * 0.19) - width / 2; y: -root.height * 0.3
                width: root.width * 0.11; height: root.height * 1.6
                rotation: 24; color: "#FFFFFF"; opacity: 0.012 + (index % 2) * 0.008
            }
        }
        Image {
            id: wallpaper
            objectName: "desktopWallpaper"
            anchors.fill: parent
            source: backend.shielded ? "" : settings.wallpaper
            asynchronous: true
            autoTransform: true
            cache: false
            clip: true
            fillMode: settings.wallpaperFit ? Image.PreserveAspectFit : Image.PreserveAspectCrop
        }
        Text {
            visible: wallpaper.status !== Image.Ready
            anchors.right: parent.right; anchors.rightMargin: 22
            y: root.barOnTop ? parent.height - height - 18 : parent.height - root.barHeight - height - 18
            horizontalAlignment: Text.AlignRight
            text: "RemoteWM\n" + ((desktop.desktops[desktop.currentDesktop] || {}).name || "") + (root.displayName !== "" ? "  ·  " + root.displayName : "")
            color: Theme.alpha(Theme.text, 0.16); font.family: Theme.sans; font.pixelSize: Theme.fSm; font.letterSpacing: 0.6; lineHeight: 1.3
        }
        MouseArea { anchors.fill: parent; acceptedButtons: Qt.AllButtons; onPressed: root.closePopups() }
    }

    // ---- windows ----
    Item {
        id: windowsLayer
        objectName: "windowsLayer"
        anchors.fill: parent
        transform: Translate { id: slideX }
        Repeater {
            model: backend.shielded ? null : desktop.windows
            WindowFrame {
                origin: Qt.point(root.displayRect.x, root.displayRect.y)
                surfaceSize: Qt.size(root.width, root.height)
                onMenuRequested: (id, sx, sy) => windowMenu.openAt(id, sx, sy)
            }
        }
        Column {
            visible: desktop.windows.count === 0 && !backend.shielded
            anchors.centerIn: parent
            spacing: 16
            Text {
                anchors.horizontalCenter: parent.horizontalCenter
                horizontalAlignment: Text.AlignHCenter
                text: backend.coreState === "connecting" ? "Waiting for remotewm-core…"
                    : backend.coreState === "lost" ? "Connection to remotewm-core lost · reconnecting"
                    : desktop.hosts.length ? "Start an application with Meta or open the launcher" : "Connect your first machine"
                color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fLg
            }
            Row {
                visible: root.isUi && backend.coreState !== "connecting" && backend.coreState !== "lost"
                anchors.horizontalCenter: parent.horizontalCenter
                spacing: 10
                PillButton { text: "Add machine"; onActivated: shell.invoke("endpoint.add", {}) }
                PillButton { text: "Machines"; onActivated: preferences.page = "machines" }
                PillButton { visible: desktop.hosts.length > 0; text: "Launcher"; onActivated: desktop.runCommand("desktop.launcher", {}) }
            }
        }
    }
    Rectangle {
        visible: root.isUi && !backend.shielded && desktop.restoreStatus.length > 0
        anchors.horizontalCenter: parent.horizontalCenter
        y: root.barOnTop ? root.barHeight + 12 : 12
        width: Math.min(parent.width - 30, 600); height: 46; radius: Theme.radius
        color: Theme.surface2; border.color: Theme.lineStrong
        Text {
            x: 14; anchors.verticalCenter: parent.verticalCenter
            width: parent.width - stopRestore.width - 38
            color: Theme.text; elide: Text.ElideRight; font.family: Theme.sans; font.pixelSize: Theme.fMd
            text: desktop.restoreStatus; textFormat: Text.PlainText
        }
        PillButton {
            id: stopRestore; text: "Stop"
            anchors.right: parent.right; anchors.rightMargin: 10; anchors.verticalCenter: parent.verticalCenter
            onActivated: desktop.cancelRestore()
        }
    }
    ParallelAnimation {
        id: switchAnim
        NumberAnimation { id: slide; target: slideX; property: "x"; from: 140; to: 0; duration: Theme.animMed + 60; easing.type: Easing.OutCubic }
        NumberAnimation { target: windowsLayer; property: "opacity"; from: 0.15; to: 1; duration: Theme.animMed + 40; easing.type: Easing.OutCubic }
    }

    // ---- snap preview while a title bar is dragged against an edge ----
    Rectangle {
        id: snapPreview
        objectName: "snapPreview"
        readonly property var p: desktop.snapPreview
        visible: p.visible === true && p.displayId === root.displayIndex
        x: (p.x || 0) - root.displayRect.x + 6; y: (p.y || 0) - root.displayRect.y + 6
        width: Math.max(0, (p.w || 0) - 12); height: Math.max(0, (p.h || 0) - 12)
        z: 3000
        radius: Theme.radiusLg
        color: Theme.alpha(Theme.local, 0.14)
        border.width: 2; border.color: Theme.alpha(Theme.local, 0.85)
    }

    // ---- hints: keyboard move / resize, layout not applied ----
    Rectangle {
        objectName: "keyboardModeHint"
        visible: desktop.keyboardMode !== "" && root.isUi
        z: 3500
        anchors.horizontalCenter: parent.horizontalCenter
        y: root.workRect.y - root.displayRect.y + 18
        height: 34; width: kmRow.implicitWidth + 28; radius: 17
        color: Theme.surface1; border.width: 1; border.color: Theme.local
        Row {
            id: kmRow
            anchors.centerIn: parent; spacing: 8
            Text { text: desktop.keyboardMode === "move" ? "Move window" : "Resize window"; color: Theme.local; font.family: Theme.sans; font.pixelSize: Theme.fMd; font.bold: true; anchors.verticalCenter: parent.verticalCenter }
            KeyCap { text: "←↑↓→" }
            KeyCap { text: "⇧ fine" }
            KeyCap { text: "Enter" }
        }
    }
    Rectangle {
        id: layoutChip
        objectName: "applyLayoutButton"
        visible: desktop.layoutPending && root.isUi
        z: 3500
        // Bottom-right of the work area: clear of title bars (also a maximised window's) and of the toasts.
        anchors.right: parent.right; anchors.rightMargin: 16
        y: root.workRect.y - root.displayRect.y + root.workRect.height - height - 14
        height: 34; width: layoutRow.implicitWidth + 28; radius: 17
        color: layoutArea.containsMouse ? Theme.surface3 : Theme.surface1; border.width: 1; border.color: Theme.local
        Row {
            id: layoutRow
            anchors.centerIn: parent; spacing: 8
            Text { text: "Another client is attached — sizes kept"; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm; anchors.verticalCenter: parent.verticalCenter }
            Text { text: "Apply my layout"; color: Theme.local; font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: true; anchors.verticalCenter: parent.verticalCenter }
        }
        MouseArea { id: layoutArea; anchors.fill: parent; hoverEnabled: true; onClicked: desktop.applyMyLayout() }
        Accessible.role: Accessible.Button
        Accessible.name: "Apply my layout: send my stored window sizes to the endpoints for every client"
    }

    // ---- overview, switcher ----
    DesktopOverview {
        id: overview
        z: 4000
        x: 0; y: root.barOnTop ? root.barHeight : 0
        width: parent.width; height: parent.height - root.barHeight
        visible: desktop.overviewOpen && root.isUi
    }

    // ---- task bar ----
    Item {
        id: barSlot
        objectName: "taskbarSlot"
        z: 5000
        width: parent.width; height: root.barHeight
        readonly property bool tucked: desktop.settings.autoHideTaskbar === true && !edge.hovered &&
            !root.launcherOpen && !root.barPopupOpen && !activeFocus && !desktop.overviewOpen &&
            !(panelBar.item && panelBar.item.hoverPopupOpen)
        y: root.barOnTop ? (tucked ? 3 - height : 0) : parent.height - (tucked ? 3 : height)
        Behavior on y { enabled: Theme.motion && !headless; NumberAnimation { duration: 120; easing.type: Easing.OutCubic } }
        HoverHandler { id: edge }
        Loader {
            id: panelBar
            anchors.fill: parent
            readonly property string url: root.usePanel ? desktop.panelUrl("Taskbar") : ""
            active: url !== ""
            source: url
            // The panel reads the `desktop` context property itself (PanelContext): nothing is injected here.
            onLoaded: item.overlay = popupLayer
        }
        Loader {
            id: fallbackBar
            anchors.fill: parent
            active: panelBar.status !== Loader.Ready && panelBar.status !== Loader.Loading
            sourceComponent: Component { FallbackTaskbar {} }
        }
        Binding { target: panelBar.item; property: "startMenuOpen"; value: root.launcherOpen; when: panelBar.status === Loader.Ready }
        // The pager draws window rows (desktop coordinates) relative to this display's rectangle.
        Binding { target: panelBar.item; property: "screenX"; value: root.displayRect.x; when: panelBar.status === Loader.Ready }
        Binding { target: panelBar.item; property: "screenY"; value: root.displayRect.y; when: panelBar.status === Loader.Ready }
        Binding { target: panelBar.item; property: "screenWidth"; value: root.width; when: panelBar.status === Loader.Ready }
        Binding { target: panelBar.item; property: "screenHeight"; value: root.height; when: panelBar.status === Loader.Ready }
    }
    // Popups of the task bar live here, above the windows.
    Item { id: popupLayer; objectName: "popupLayer"; anchors.fill: parent; z: 5500 }

    // ---- launcher ----
    Loader {
        id: startMenu
        z: 6000
        anchors.fill: parent
        readonly property string url: root.usePanel ? desktop.panelUrl("StartMenu") : ""
        active: url !== "" && root.isUi
        source: url
    }
    Item {
        id: fallbackLauncher
        objectName: "fallbackLauncher"
        property bool open: false
        visible: open
        z: 6000
        anchors.fill: parent
        MouseArea { anchors.fill: parent; acceptedButtons: Qt.AllButtons; onPressed: fallbackLauncher.open = false }
        Rectangle {
            x: 10; y: root.barOnTop ? root.barHeight + 8 : parent.height - root.barHeight - height - 8
            width: 420; height: Math.min(parent.height - root.barHeight - 40, launcherCol.implicitHeight + 28)
            radius: Theme.radiusLg; color: Theme.chrome("launcher", Theme.surface1); border.width: 1; border.color: Theme.lineStrong
            clip: true
            MouseArea { anchors.fill: parent; acceptedButtons: Qt.AllButtons }
            Flickable {
                anchors.fill: parent; anchors.margins: 14
                contentHeight: launcherCol.implicitHeight
                Column {
                    id: launcherCol
                    width: parent.width; spacing: 10
                    Text { text: "Start an application"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fLg; font.bold: true }
                    Repeater {
                        model: fallbackLauncher.open ? desktop.hosts : []
                        Column {
                            id: hostBlock
                            required property var modelData
                            property int rev: 0
                            readonly property var list: { rev; return modelData.canLaunch ? desktop.apps(modelData.endpointId) : [] }
                            width: launcherCol.width; spacing: 4
                            visible: modelData.online === true
                            Connections { target: desktop; function onAppsChanged(id) { if (id === hostBlock.modelData.endpointId) hostBlock.rev++ } }
                            Row {
                                spacing: 8
                                Rectangle { width: 10; height: 10; radius: 5; color: hostBlock.modelData.hostColor || Theme.idle; anchors.verticalCenter: parent.verticalCenter }
                                Text { text: hostBlock.modelData.endpointName + "  ·  CPU " + Math.round(hostBlock.modelData.cpuPct || 0) + " %"; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: true }
                            }
                            Flow {
                                width: parent.width; spacing: 6
                                Repeater {
                                    model: hostBlock.list
                                    Rectangle {
                                        id: appCell
                                        required property var modelData
                                        width: 190; height: 30; radius: 6
                                        color: appArea.containsMouse ? Theme.surface3 : Theme.surface2
                                        AppIcon { x: 6; anchors.verticalCenter: parent.verticalCenter; size: 18; source: appCell.modelData.iconUrl || ""; name: appCell.modelData.name; tint: hostBlock.modelData.hostColor || Theme.idle }
                                        Text { x: 32; width: parent.width - 38; elide: Text.ElideRight; anchors.verticalCenter: parent.verticalCenter; text: appCell.modelData.name; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm }
                                        MouseArea { id: appArea; anchors.fill: parent; hoverEnabled: true; onClicked: { fallbackLauncher.open = false; desktop.launch(hostBlock.modelData.endpointId, appCell.modelData.id) } }
                                        Accessible.role: Accessible.Button
                                        Accessible.name: "Start " + appCell.modelData.name + " on " + hostBlock.modelData.endpointName
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    Connections {
        target: backend
        function onShieldedChanged() { if (backend.shielded) root.closePopups() }
    }
    DesktopSettings { id: preferences; anchors.fill: parent; z: 7300 }
    PerformanceOverlay {
        anchors.right: parent.right; anchors.rightMargin: 12
        y: root.barOnTop ? root.barHeight + 12 : 12
        visible: desktop.settings.performance === true && !backend.shielded && root.isUi && !shell.localUiActive
        z: 5800
    }
    WindowMenu { id: windowMenu; anchors.fill: parent; z: 6500 }
    AltTabSwitcher { id: switcher; anchors.fill: parent; z: 7000; visible: desktop.switcher.open === true && root.isUi }

    // ---- the shell's own transient UI, as in the tile workspace ----
    InspectorPanel { id: inspector; y: root.barOnTop ? root.barHeight : 0; height: parent.height - root.barHeight; anchors.right: parent.right; z: 7400; visible: shell.inspectorOpen && root.isUi }
    LeaderHud { id: hud; anchors.horizontalCenter: parent.horizontalCenter; anchors.bottom: parent.bottom; anchors.bottomMargin: Theme.s5 + (root.barOnTop ? 0 : root.barHeight); z: 7500; visible: shell.hudVisible && root.isUi }
    CommandPalette { id: palette; anchors.fill: parent; z: 8000; visible: shell.paletteOpen && root.isUi }
    AddEndpointDialog { id: addEndpoint; anchors.fill: parent; z: 8000; visible: shell.addEndpointOpen && root.isUi }
    EnrolDialog { id: enrolDialog; anchors.fill: parent; z: 8000; visible: shell.enrolOpen && root.isUi }
    IdentityDialog { id: identityDialog; anchors.fill: parent; z: 8200; visible: shell.identityOpen && root.isUi }
    OnboardingDialog { anchors.fill: parent; z: 8100; visible: shell.onboardingOpen && root.isUi }
    ReportDialog { anchors.fill: parent; z: 8100; visible: shell.reportOpen && root.isUi }
    Toasts { id: toastHost; anchors.right: parent.right; anchors.rightMargin: Theme.s4 + (inspector.visible ? inspector.width : 0); y: (root.barOnTop ? root.barHeight : 0) + Theme.s4; z: 8100; visible: !backend.shielded && root.isUi }
    TransferBadge { anchors.fill: parent; z: 7600; visible: root.isUi }               // file drag and drop (ADR 0012)
    TransferConfirmDialog { id: transferPrompt; anchors.fill: parent; z: 8300; visible: !!(typeof transfers !== "undefined" && transfers.confirmation.id) && root.isUi }
    ShieldCurtain { id: curtain; anchors.fill: parent; z: 9000 }
}
