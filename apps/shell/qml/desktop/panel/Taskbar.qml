import QtQuick

// Desktop-mode task bar (ADR 0010): start button, overview, virtual desktop pager, task entries grouped per
// (host, application), host status tray, clock with calendar, show-desktop corner. Everything it shows and does
// goes through the injected `desktop` object (DesktopController); the bar keeps no window state of its own.
FocusScope {
    id: bar
    property var desktop: PanelContext.value
    property Item overlay: null                  // layer for popups; default: the scene root
    property date now: new Date()
    property bool liveClock: true                // false: `now` is driven from outside (tests, screenshots)
    property bool startMenuOpen: false           // bind to StartMenu.open for the pressed look
    property bool announceLauncher: true         // start button emits desktop.launcherRequested()
    property real screenX: 0                     // this display's rectangle in desktop coordinates, for the pager
    property real screenY: 0                     // miniatures (window rows are in desktop coordinates);
    property real screenWidth: 0                 // size 0 = the scene size
    property real screenHeight: 0
    property int calendarFirstDay: Qt.locale().firstDayOfWeek
    signal startClicked()

    readonly property var settings: desktop && desktop.settings ? desktop.settings : ({})
    readonly property string position: settings.taskbarPosition === "top" ? "top" : "bottom"
    readonly property int barHeight: Math.max(32, Math.min(72, Math.round(settings.taskbarHeight || 44)))
    readonly property bool showHostLabels: settings.showHostLabels !== false
    readonly property string popupEdge: position === "top" ? "below" : "above"
    // A popup that takes the keyboard is open (menus, calendar, rename, a pinned host card). Hover popups — window
    // previews, host cards, tooltips — do not count: they must not take keys away from the remote window.
    readonly property bool popupOpen: jumpList.open || barMenu.open || calendar.open || renamePopup.open || (hostPopup.open && hostPopup.modal)
    readonly property bool hoverPopupOpen: preview.open || (hostPopup.open && !hostPopup.modal)
    readonly property Item sceneRoot: { var p = bar; while (p.parent) p = p.parent; return p }
    readonly property real pagerScreenW: screenWidth > 0 ? screenWidth : sceneRoot.width
    readonly property real pagerScreenH: screenHeight > 0 ? screenHeight : sceneRoot.height

    implicitHeight: barHeight
    implicitWidth: 1280
    Accessible.role: Accessible.ToolBar
    Accessible.name: "Task bar"

    // ---- Windows (rows of desktop.windows by id) ----
    property int winRev: 0
    readonly property var winModel: desktop ? desktop.windows : null
    Connections {
        target: PanelLogic.isModelObject(bar.winModel) ? bar.winModel : null
        ignoreUnknownSignals: true
        function onDataChanged() { bar.winRev++ }
        function onRowsInserted() { bar.winRev++ }
        function onRowsRemoved() { bar.winRev++ }
        function onRowsMoved() { bar.winRev++ }
        function onModelReset() { bar.winRev++ }
    }
    readonly property var windowRows: { winRev; return PanelLogic.modelRows(winModel) }
    readonly property var windowsById: {
        var m = {}
        for (var i = 0; i < windowRows.length; ++i) m[String(windowRows[i].id)] = windowRows[i]
        return m
    }
    readonly property string activeWindowId: {
        for (var i = 0; i < windowRows.length; ++i) if (windowRows[i].active) return String(windowRows[i].id)
        return ""
    }
    function windowsFor(entry) {
        var out = [], ids = entry && entry.windowIds ? entry.windowIds : []
        for (var i = 0; i < ids.length; ++i) { var w = windowsById[String(ids[i])]; if (w) out.push(w) }
        return out
    }

    // ---- Task entries and their layout ----
    KeyedModel { id: entries; rows: bar.desktop && bar.desktop.taskbarEntries ? bar.desktop.taskbarEntries : []; keyField: "key" }
    KeyedModel { id: hostRows; rows: bar.desktop && bar.desktop.hosts ? bar.desktop.hosts : []; keyField: "endpointId" }
    readonly property int taskGap: 2
    readonly property int compactW: Math.max(40, barHeight)
    readonly property var plan: {
        var flags = []
        for (var i = 0; i < entries.keys.length; ++i) { var e = entries.byKey[entries.keys[i]]; flags.push(!!(e && e.running)) }
        return PanelLogic.taskLayout(flags, tasks.width, compactW, 188, 96, taskGap, overflowBtn.width + taskGap)
    }
    readonly property var visibleOrder: entries.keys.slice(0, plan.visible)
    readonly property var hiddenOrder: entries.keys.slice(plan.visible)
    property string dragKey: ""
    property real dragGrab: 0
    property real dragLeft: 0
    property int dragTo: -1
    readonly property var displayOrder: dragKey !== "" && dragTo >= 0 ? PanelLogic.moved(visibleOrder, visibleOrder.indexOf(dragKey), dragTo) : visibleOrder
    function widthOf(key) {
        var e = entries.byKey[key]
        return plan.labelW > 0 && e && e.running ? plan.labelW : compactW
    }
    readonly property var slotX: {
        var m = {}, x = 0
        for (var i = 0; i < displayOrder.length; ++i) { m[displayOrder[i]] = x; x += widthOf(displayOrder[i]) + taskGap }
        m["\u0001end"] = Math.max(0, x)
        return m
    }

    // ---- Actions ----
    function primary(entry) {
        if (!entry || !desktop) return
        var ids = entry.windowIds || []
        if (!entry.running || ids.length === 0) {
            if (entry.appId) desktop.launch(entry.endpointId, entry.appId)
            return
        }
        var wins = windowsFor(entry), activeId = ""
        for (var i = 0; i < wins.length; ++i) if (wins[i].active) activeId = String(wins[i].id)
        if (ids.length === 1) {
            if (entry.active || activeId !== "") desktop.toggleMinimise(ids[0])
            else desktop.activate(ids[0])
            return
        }
        // A group: raise its most recent window, then cycle through the others on further clicks.
        if (activeId !== "") desktop.activate(PanelLogic.cycle(ids.map(String), activeId, 1))
        else desktop.activate(PanelLogic.mostRecent(wins) || ids[0])
    }
    // Middle click: a new instance (settings.middleClickAction === "close" closes the entry's windows instead).
    function middle(entry) {
        if (!entry || !desktop) return
        if (settings.middleClickAction === "close") { (entry.windowIds || []).forEach(function (id) { desktop.close(id) }); return }
        if (entry.appId) desktop.launch(entry.endpointId, entry.appId)
    }
    // Wheel: through the windows of a group, or through every window in task bar order.
    function wheel(entry, dir) {
        if (!desktop) return
        var ids = []
        if (entry && entry.windowIds && entry.windowIds.length > 1) ids = entry.windowIds.map(String)
        else for (var i = 0; i < entries.keys.length; ++i) {
            var e = entries.byKey[entries.keys[i]]
            if (e && e.windowIds) ids = ids.concat(e.windowIds.map(String))
        }
        var next = PanelLogic.cycle(ids, activeWindowId, dir)
        if (next !== "" && next !== activeWindowId) desktop.activate(next)
    }
    function closePopups() {
        previewIntent.cancel(); hostIntent.cancel(); tipIntent.cancel()
        jumpList.close(); barMenu.close(); calendar.close(); renamePopup.close()
    }
    function openJumpList(item) {
        closePopups()
        jumpList.ownerKey = item.key
        jumpList.openFor(item, item.entry, item.windows, bar.activeFocus ? item : null)
    }
    function openOverflow() {
        closePopups()
        barMenu.popup(overflowBtn, hiddenOrder.map(function (k) {
            var e = entries.byKey[k]
            return { text: e.name || e.appKey || "", dot: e.hostColor, detail: e.endpointName || "", glyph: "",
                     run: function () { bar.primary(entries.byKey[k]) } }
        }), bar.activeFocus ? overflowBtn : null)
    }
    function openBarMenu(anchor) {
        closePopups()
        var d = desktop, s = settings
        barMenu.popup(anchor, [
            { type: "header", text: "Task bar" },
            { text: "Group windows by application", checked: s.groupTaskbar !== false, run: function () { d.setSetting("groupTaskbar", !(s.groupTaskbar !== false)) } },
            { text: "Show host labels", checked: s.showHostLabels !== false, run: function () { d.setSetting("showHostLabels", !(s.showHostLabels !== false)) } },
            { text: position === "top" ? "Move to the bottom" : "Move to the top", glyph: position === "top" ? "↓" : "↑", run: function () { d.setSetting("taskbarPosition", s.taskbarPosition === "top" ? "bottom" : "top") } },
            { type: "separator" },
            { text: "Settings", run: function () { d.runCommand("desktop.settings", {}) } },
            { text: "Notifications", run: function () { d.runCommand("desktop.notifications", {}) } },
            { text: "Overview", glyph: "▦", run: function () { d.showOverview() } },
            { text: "Show desktop", glyph: "▁", run: function () { d.showDesktop() } }
        ], null)
    }
    function openPagerMenu(index, item) {
        closePopups()
        var d = desktop, list = d.desktops || [], row = null
        for (var i = 0; i < list.length; ++i) if (list[i].index === index) row = list[i]
        barMenu.popup(item, [
            { type: "header", text: "Desktop " + (index + 1) + (row && row.name ? " · " + row.name : "") },
            { text: "Switch to this desktop", glyph: "→", enabled: index !== d.currentDesktop, run: function () { d.switchDesktop(index) } },
            { text: "Automatically tile windows", checked: !!row.tiled, enabled: !row.remote, run: function () { d.setDesktopTiled(index, !row.tiled) } },
            { text: "Rename…", glyph: "✎", run: function () { renamePopup.openFor(item, index, row ? row.name || "" : "") } },
            { text: "Add desktop", glyph: "+", run: function () { d.addDesktop() } },
            { type: "separator" },
            { text: "Remove desktop", glyph: "✕", danger: true, enabled: list.length > 1, run: function () { d.removeDesktop(index) } }
        ], bar.activeFocus ? item : null)
    }
    function tip(item, text, on, detail) {
        if (!on) { tipIntent.leave(item); return }
        if (text === "" || bar.popupOpen && !tooltip.open) return
        tipIntent.enter(item, function () { tooltip.text = text; tooltip.detail = detail || "" })
    }
    function taskHover(item, on) {
        if (!on) { previewIntent.leave(item); tipIntent.leave(item); return }
        if (jumpList.open || barMenu.open || calendar.open || dragKey !== "") return
        if (item.running) {
            tipIntent.cancel()
            previewIntent.enter(item, function () { preview.entryKey = item.key })
        } else if (item.entry) {
            previewIntent.cancel()
            tip(item, "Launch " + (item.entry.name || ""), true, "on " + (item.entry.endpointName || ""))
        }
    }

    // ---- Keyboard: arrows walk every control of the bar, Tab does too (activeFocusOnTab) ----
    function focusChain() {
        var chain = [startBtn, overviewBtn].concat(pager.focusables()), i, tasksShown = []
        for (i = 0; i < taskRepeater.count; ++i) { var t = taskRepeater.itemAt(i); if (t && t.visible) tasksShown.push(t) }
        tasksShown.sort(function (a, b) { return a.x - b.x })
        chain = chain.concat(tasksShown)
        if (overflowBtn.visible) chain.push(overflowBtn)
        for (i = 0; i < hostRepeater.count; ++i) if (hostRepeater.itemAt(i)) chain.push(hostRepeater.itemAt(i))
        chain.push(clockBtn); chain.push(cornerBtn)
        return chain
    }
    function moveFocus(dir) {
        var chain = focusChain(), at = -1
        for (var i = 0; i < chain.length; ++i) if (chain[i].activeFocus) at = i
        var next = dir === "home" ? 0 : dir === "end" ? chain.length - 1 : at < 0 ? 0 : ((at + dir) % chain.length + chain.length) % chain.length
        chain[next].forceActiveFocus(Qt.TabFocusReason)
    }
    Keys.onPressed: (e) => {
        e.accepted = true
        if (e.key === Qt.Key_Left) moveFocus(-1)
        else if (e.key === Qt.Key_Right) moveFocus(1)
        else if (e.key === Qt.Key_Home) moveFocus("home")
        else if (e.key === Qt.Key_End) moveFocus("end")
        else if (e.key === Qt.Key_Escape && bar.popupOpen) closePopups()
        else e.accepted = false
    }

    Timer {
        interval: 1000; repeat: true
        running: bar.liveClock && bar.visible
        onTriggered: { var d = new Date(); if (d.getMinutes() !== bar.now.getMinutes() || d.getHours() !== bar.now.getHours() || d.getDate() !== bar.now.getDate()) bar.now = d }
    }

    // ---- Visuals ----
    Rectangle { anchors.fill: parent; color: Theme.alpha(Theme.chrome("taskbar", Theme.surface0), 0.97) }
    Rectangle { width: parent.width; height: 1; y: bar.position === "top" ? parent.height - 1 : 0; color: Theme.line }
    Item { id: menuAnchor; width: 1; height: bar.height }
    MouseArea {
        anchors.fill: parent
        acceptedButtons: Qt.RightButton
        property int wheelAcc: 0
        onClicked: (m) => { menuAnchor.x = Math.round(m.x); bar.openBarMenu(menuAnchor) }
        onWheel: (w) => {
            wheelAcc += w.angleDelta.y
            while (wheelAcc >= 120) { wheelAcc -= 120; bar.wheel(null, -1) }
            while (wheelAcc <= -120) { wheelAcc += 120; bar.wheel(null, 1) }
        }
    }

    Row {
        id: leftCluster
        x: 3; height: parent.height
        spacing: 2
        PanelButton {
            id: startBtn
            objectName: "startButton"
            width: bar.barHeight + 4; height: parent.height
            checked: bar.startMenuOpen
            tooltip: "Launcher"
            accessibleName: "Launcher: start an application on a machine"
            onActivated: { bar.closePopups(); bar.startClicked(); if (bar.announceLauncher && bar.desktop && typeof bar.desktop.launcherRequested === "function") bar.desktop.launcherRequested() }
            onHoveredChanged: bar.tip(startBtn, tooltip, hovered && !bar.startMenuOpen, "Choose a machine, then an application")
            Grid {
                anchors.centerIn: parent
                columns: 2; spacing: 3
                Repeater {
                    model: 4
                    Rectangle {
                        required property int index
                        width: 7; height: 7; radius: 2
                        color: index === 1 ? Theme.local : startBtn.hovered || startBtn.checked ? Theme.text : Theme.textDim
                    }
                }
            }
        }
        PanelButton {
            id: overviewBtn
            objectName: "overviewButton"
            width: 34; height: parent.height
            tooltip: "Overview"
            onActivated: { bar.closePopups(); if (bar.desktop) bar.desktop.showOverview() }
            onHoveredChanged: bar.tip(overviewBtn, tooltip, hovered, "All windows of this desktop")
            Item {
                anchors.centerIn: parent; width: 16; height: 14
                Rectangle { x: 4; y: 0; width: 12; height: 9; radius: 2; color: "transparent"; border.width: 1; border.color: Theme.textFaint }
                Rectangle { x: 0; y: 4; width: 12; height: 10; radius: 2; color: Theme.surface0; border.width: 1; border.color: overviewBtn.hovered ? Theme.text : Theme.textDim }
            }
        }
        Item { width: 4; height: 1 }
        PagerWidget {
            id: pager
            objectName: "pager"
            height: parent.height
            desktop: bar.desktop
            windowRows: bar.windowRows
            screenX: bar.screenX; screenY: bar.screenY; screenWidth: bar.pagerScreenW; screenHeight: bar.pagerScreenH
            barHeight: bar.barHeight
            onContextRequested: (index, item) => bar.openPagerMenu(index, item)
            onTipRequested: (item, text, on) => bar.tip(item, text, on)
        }
    }

    Item {
        id: tasks
        objectName: "tasks"
        anchors.left: leftCluster.right; anchors.leftMargin: 8
        anchors.right: rightCluster.left; anchors.rightMargin: 8
        height: parent.height
        Accessible.role: Accessible.List
        Accessible.name: "Tasks"
        Repeater {
            id: taskRepeater
            model: entries.model
            TaskButton {
                id: task
                required property string key
                required property int index
                property bool ready: false
                objectName: "task-" + key
                entry: entries.byKey[key] || null
                windows: bar.windowsFor(entry)
                visible: index < bar.plan.visible
                width: bar.widthOf(key); height: tasks.height
                labelled: bar.plan.labelW > 0 && running
                showHostLabel: bar.showHostLabels
                edge: bar.position
                dragging: bar.dragKey === key
                menuOpen: jumpList.open && jumpList.ownerKey === key
                x: dragging ? Math.round(bar.dragLeft) : (bar.slotX[key] || 0)
                z: dragging ? 10 : 0
                Behavior on x { enabled: task.ready && !task.dragging; NumberAnimation { duration: Theme.animMed; easing.type: Easing.OutCubic } }
                opacity: ready ? 1 : 0
                Behavior on opacity { NumberAnimation { duration: Theme.animMed } }
                Component.onCompleted: ready = true
                onPrimary: { bar.closePopups(); bar.primary(entry) }
                onMiddle: { bar.closePopups(); bar.middle(entry) }
                onContextRequested: bar.openJumpList(task)
                onWheelStep: (dir) => bar.wheel(entry, dir)
                onHoveredChanged: bar.taskHover(task, hovered)
                onDragStarted: (grabX) => { bar.closePopups(); bar.dragGrab = grabX; bar.dragLeft = x; bar.dragTo = index; bar.dragKey = key }
                onDragMoved: (sx, sy) => {
                    var p = tasks.mapFromItem(null, sx, sy)
                    bar.dragLeft = Math.max(0, Math.min(tasks.width - width, p.x - bar.dragGrab))
                    var order = bar.visibleOrder, widths = order.map(function (k) { return bar.widthOf(k) })
                    bar.dragTo = PanelLogic.dropIndex(widths, bar.taskGap, order.indexOf(key), bar.dragLeft)
                    pager.dropIndex = running ? pager.cellAt(sx, sy) : -1
                }
                onDragFinished: (sx, sy) => {
                    var to = bar.dragTo, from = bar.visibleOrder.indexOf(key), onDesktop = pager.dropIndex
                    bar.dragKey = ""; bar.dragTo = -1; pager.dropIndex = -1
                    if (!bar.desktop) return
                    if (onDesktop >= 0) (entry.windowIds || []).forEach(function (id) { bar.desktop.moveWindowToDesktop(id, onDesktop) })
                    else if (to >= 0 && to !== from) bar.desktop.reorderTaskbar(key, to)
                }
                onDragCancelled: { bar.dragKey = ""; bar.dragTo = -1; pager.dropIndex = -1 }
            }
        }
        PanelButton {
            id: overflowBtn
            objectName: "overflowButton"
            visible: bar.plan.overflow
            x: bar.slotX["\u0001end"] || 0
            width: 36; height: parent.height
            checked: barMenu.open && barMenu.anchorItem === overflowBtn
            tooltip: PanelFormat.count(bar.hiddenOrder.length, "more task")
            readonly property bool attention: {
                for (var i = 0; i < bar.hiddenOrder.length; ++i) { var e = entries.byKey[bar.hiddenOrder[i]]; if (e && (e.active || e.urgent)) return true }
                return false
            }
            onActivated: bar.openOverflow()
            onHoveredChanged: bar.tip(overflowBtn, tooltip, hovered)
            Text { anchors.centerIn: parent; anchors.verticalCenterOffset: -1; text: "»"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fMd; font.bold: true }
            Rectangle { visible: overflowBtn.attention; x: parent.width - 12; y: 8; width: 6; height: 6; radius: 3; color: Theme.local }
        }
    }

    Row {
        id: rightCluster
        anchors.right: parent.right
        height: parent.height
        spacing: 0
        // File drag and drop (ADR 0012): transfers tray (hidden while there are none).
        TransfersTray { objectName: "transfersTray"; height: parent.height; edge: bar.popupEdge; overlay: bar.overlay }
        Row {
            id: tray
            height: parent.height
            // Names are dropped when the tray would take more than about a third of the bar.
            readonly property bool compact: hostRows.count * 112 > bar.width * 0.32
            Accessible.role: Accessible.List
            Accessible.name: "Hosts"
            Repeater {
                id: hostRepeater
                model: hostRows.model
                HostChip {
                    id: chip
                    required property string key
                    objectName: "hostChip-" + key
                    height: tray.height
                    host: hostRows.byKey[key] || null
                    compact: tray.compact
                    checked: hostPopup.open && hostPopup.hostKey === key
                    onHoveredChanged: {
                        if (hovered) { tipIntent.cancel(); hostIntent.enter(chip, function () { hostPopup.hostKey = chip.key }) }
                        else hostIntent.leave(chip)
                    }
                    onActivated: {
                        var wasPinned = hostPopup.open && hostPopup.modal && hostPopup.hostKey === key
                        bar.closePopups()
                        if (wasPinned) return
                        hostPopup.hostKey = key; hostPopup.modal = true; hostPopup.show(chip)
                    }
                }
            }
        }
        Item { width: 9; height: parent.height; Rectangle { anchors.centerIn: parent; width: 1; height: parent.height - 18; color: Theme.line } }
        PanelButton {
            id: clockBtn
            objectName: "clock"
            height: parent.height
            width: Math.ceil(Math.max(timeMetrics.width, dateMetrics.width)) + 20
            checked: calendar.open
            accessibleName: PanelFormat.time(bar.now) + ", " + PanelFormat.longDate(bar.now)
            onActivated: { var was = calendar.open; bar.closePopups(); var hadFocus = bar.activeFocus; if (!was) calendar.openAt(clockBtn, hadFocus ? clockBtn : null) }
            TextMetrics { id: timeMetrics; font: timeText.font; text: "00:00" }
            TextMetrics { id: dateMetrics; font: dateText.font; text: "Wed 30 Sep" }
            Column {
                anchors.centerIn: parent
                spacing: 1
                Text { id: timeText; anchors.right: parent.right; text: PanelFormat.time(bar.now); color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fMd; font.bold: true }
                Text { id: dateText; anchors.right: parent.right; visible: bar.barHeight >= 38; text: PanelFormat.shortDate(bar.now); color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs }
            }
        }
        PanelButton {
            id: cornerBtn
            objectName: "showDesktop"
            width: 12; height: parent.height
            inset: 0; radius: 0
            tooltip: "Show desktop"
            onActivated: { bar.closePopups(); if (bar.desktop) bar.desktop.showDesktop() }
            onHoveredChanged: bar.tip(cornerBtn, tooltip, hovered)
            Rectangle { width: 1; height: parent.height; color: Theme.lineStrong }
        }
    }

    // ---- Popups (reparented to the overlay when shown) ----
    HoverIntent { id: previewIntent; popup: preview; suspended: bar.dragKey !== "" }
    HoverIntent { id: hostIntent; popup: hostPopup; openDelay: 320 }
    HoverIntent { id: tipIntent; popup: tooltip; openDelay: 650; closeDelay: 60 }
    TaskPreview {
        id: preview
        objectName: "taskPreview"
        property string entryKey: ""
        overlay: bar.overlay; edge: bar.popupEdge
        desktop: bar.desktop
        entry: entries.byKey[entryKey] || null
        windows: bar.windowsFor(entry)
        showHostLabel: bar.showHostLabels
        onActivated: (id) => { previewIntent.cancel(); bar.desktop.activate(id) }
        onCloseRequested: (id) => bar.desktop.close(id)
    }
    JumpList {
        id: jumpList
        objectName: "jumpList"
        property string ownerKey: ""
        overlay: bar.overlay; edge: bar.popupEdge; align: "start"
        desktop: bar.desktop
    }
    PanelMenu { id: barMenu; objectName: "barMenu"; overlay: bar.overlay; edge: bar.popupEdge; align: "start" }
    HostPopup {
        id: hostPopup
        objectName: "hostPopup"
        property string hostKey: ""
        overlay: bar.overlay; edge: bar.popupEdge; align: "end"
        desktop: bar.desktop
        host: hostRows.byKey[hostKey] || null
        onClosed: modal = false
    }
    CalendarPopup { id: calendar; objectName: "calendar"; overlay: bar.overlay; edge: bar.popupEdge; align: "end"; now: bar.now; firstDay: bar.calendarFirstDay }
    PanelTooltip { id: tooltip; objectName: "tooltip"; overlay: bar.overlay; edge: bar.popupEdge }
    PanelPopup {
        id: renamePopup
        objectName: "renamePopup"
        property int desktopIndex: -1
        overlay: bar.overlay; edge: bar.popupEdge; align: "start"
        modal: true
        cardWidth: 236; cardHeight: 70
        function openFor(anchor, index, name) { desktopIndex = index; renameInput.text = name; show(anchor); renameInput.forceActiveFocus(); renameInput.selectAll() }
        function commit() { var t = renameInput.text.trim(); close(); if (bar.desktop) bar.desktop.renameDesktop(desktopIndex, t) }
        Text { x: 12; y: 10; text: "RENAME DESKTOP " + (renamePopup.desktopIndex + 1); color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true; font.letterSpacing: 1.1 }
        Rectangle {
            x: 12; y: 30; width: parent.width - 24; height: 28; radius: 5
            color: Theme.surface0; border.width: 1; border.color: renameInput.activeFocus ? Theme.focusMarker : Theme.lineStrong
            TextInput {
                id: renameInput
                objectName: "renameInput"
                anchors.fill: parent; anchors.leftMargin: 8; anchors.rightMargin: 8
                verticalAlignment: TextInput.AlignVCenter
                color: Theme.text; selectionColor: Theme.alpha(Theme.local, 0.5); selectedTextColor: Theme.text
                font.family: Theme.sans; font.pixelSize: Theme.fMd
                maximumLength: 40; clip: true
                Accessible.role: Accessible.EditableText
                Accessible.name: "Desktop name"
                Keys.onReturnPressed: renamePopup.commit()
                Keys.onEnterPressed: renamePopup.commit()
                Keys.onEscapePressed: renamePopup.close()
            }
        }
    }
}
