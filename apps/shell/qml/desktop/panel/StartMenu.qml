import QtQuick

// Desktop-mode launcher (ADR 0010 §6). The first choice is the machine: the left column lists the hosts with
// their live load and free memory (or why they cannot launch), the right side lists that host's applications.
// Typing searches name / generic name / comment on the selected host or on all of them.
// Keyboard: type to search, arrows select, Enter launches, Tab / Shift+Tab switch machine, Ctrl+Left/Right switch
// category, Menu opens the context menu, Esc clears the query and then closes.
// The item is meant to fill the desktop surface (it catches outside clicks); the card sits next to the task bar.
FocusScope {
    id: menu
    property var desktop: PanelContext.value
    property bool open: false
    property bool closeOnFocusLoss: true
    property int barInset: -1                 // gap to keep for the task bar; -1 = its height from the settings
    property string selectedHost: ""          // endpointId, "" = all machines
    property string category: ""              // "" = all categories
    property int sel: 0                       // index into `flat`
    property alias query: search.text
    readonly property bool wantsKeyboard: open
    signal opened()
    signal closed()
    signal launched(string endpointId, string appId)

    readonly property var settings: desktop && desktop.settings ? desktop.settings : ({})
    readonly property string position: settings.taskbarPosition === "top" ? "top" : "bottom"
    readonly property int barH: barInset >= 0 ? barInset : Math.max(32, Math.min(72, Math.round(settings.taskbarHeight || 44)))
    readonly property bool listMode: search.text.trim() !== ""
    readonly property bool allMachines: selectedHost === ""

    implicitWidth: 904
    implicitHeight: 640
    visible: open || card.opacity > 0.01

    // ---- Hosts ----
    readonly property var hosts: desktop && desktop.hosts ? desktop.hosts : []
    readonly property var hostList: PanelLogic.orderedHosts(hosts)
    property var rank: []                                  // launchable hosts, least loaded first (with hysteresis)
    readonly property string leastId: PanelLogic.leastLoadedId(rank)
    readonly property int onlineCount: { var n = 0; for (var i = 0; i < hosts.length; ++i) if (hosts[i].online) ++n; return n }
    // Changes only when the set of hosts, their names/colours or their availability change — not on a stats tick.
    readonly property string hostSig: hostList.map(function (h) { return h.endpointId + "\u0001" + h.endpointName + "\u0001" + h.hostColor + "\u0001" + (PanelLogic.hostEligible(h) ? 1 : 0) }).join("\u0002")
    KeyedModel { id: hostRows; rows: menu.hostList; keyField: "endpointId" }
    onHostsChanged: updateRank()
    function updateRank() {
        var r = PanelLogic.rankHosts(hosts, rank)
        if (r.join("\u0001") !== rank.join("\u0001")) rank = r
    }
    function hostInfo(endpointId) { return hostRows.byKey[endpointId] || null }
    function selectable(endpointId) { return endpointId === "" || PanelLogic.hostEligible(hostInfo(endpointId)) }
    function selectHost(endpointId) {
        if (!selectable(endpointId)) return
        selectedHost = endpointId
    }
    function cycleHost(dir) {
        var ids = [""]
        for (var i = 0; i < hostList.length; ++i) if (PanelLogic.hostEligible(hostList[i])) ids.push(hostList[i].endpointId)
        selectedHost = PanelLogic.cycle(ids, selectedHost, dir)
    }

    // ---- Catalogue ----
    property int appsRev: 0
    property var sections: []          // [{title, offset, items}]
    property var flat: []              // every selectable item, in visual order
    property var rows: []              // visual rows of flat indices (for Up/Down)
    property var cellRow: []           // flat index -> row
    property var rowY: []              // row -> y inside the scrolling content
    property int rowH: 96              // height of a row as laid out by rebuild()
    property var appHosts: ({})        // appId -> [endpointId] of every host whose catalogue has it
    property var categories: []        // categories present in the current scope
    readonly property int headerH: 30
    readonly property int cols: Math.max(1, Math.floor(flick.width / 116))
    readonly property int cellW: listMode ? flick.width : Math.floor(flick.width / cols)
    readonly property int cellH: listMode ? 46 : allMachines ? 112 : 96
    readonly property string pinSig: {
        var list = desktop && desktop.taskbarEntries ? desktop.taskbarEntries : [], out = []
        for (var i = 0; i < list.length; ++i) if (list[i].pinned && list[i].appId) out.push(list[i].endpointId + "\u0001" + list[i].appId)
        return out.join("\u0002")
    }
    readonly property var recent: desktop && desktop.recentApps ? desktop.recentApps : []
    Connections {
        target: menu.desktop
        ignoreUnknownSignals: true
        function onAppsChanged(endpointId) { menu.appsRev++ }
        function onLauncherRequested() { menu.toggle() }
    }
    onHostSigChanged: rebuild()
    onAppsRevChanged: rebuild()
    onSelectedHostChanged: { sel = 0; rebuild(); flick.contentY = 0 }
    onCategoryChanged: { sel = 0; rebuild(); flick.contentY = 0 }
    onPinSigChanged: rebuild()
    onRecentChanged: rebuild()
    onColsChanged: rebuild()
    onSelChanged: ensureVisible()

    function isPinned(endpointId, appId) { return ("\u0002" + pinSig + "\u0002").indexOf("\u0002" + endpointId + "\u0001" + appId + "\u0002") >= 0 }
    function targetOf(item) {
        if (!item) return ""
        return item.endpointId !== "" ? item.endpointId : PanelLogic.bestHost(rank, item.hostIds)
    }
    function rebuild() {
        if (!open || !desktop) return
        var d = desktop, i, k
        // Read the sources, not the derived properties: this runs from change handlers, before bindings such as
        // allMachines / listMode / cellH have caught up.
        var everywhere = selectedHost === "", scope = {}
        for (i = 0; i < hostList.length; ++i)
            if (PanelLogic.hostEligible(hostList[i]) && (everywhere || hostList[i].endpointId === selectedHost)) scope[hostList[i].endpointId] = hostList[i]
        var index = {}, perHost = [], byRef = {}
        for (i = 0; i < hostList.length; ++i) {
            var h = hostList[i], apps = (typeof d.apps === "function" ? d.apps(h.endpointId) : null) || []
            for (k = 0; k < apps.length; ++k) {
                var a = apps[k]
                if (!index[a.id]) index[a.id] = []
                index[a.id].push(h.endpointId)
                if (!scope[h.endpointId]) continue
                var it = { endpointId: h.endpointId, endpointName: h.endpointName, hostColor: h.hostColor, hostIds: [h.endpointId],
                           appId: a.id, name: a.name || a.id, generic: a.generic || "", comment: a.comment || "",
                           iconUrl: a.iconUrl || "", category: PanelLogic.categoryOf(a) }
                perHost.push(it); byRef[h.endpointId + "\u0001" + a.id] = it
            }
        }
        appHosts = index
        var out = [], q = search.text.trim()
        if (q !== "") {
            var hostRank = {}
            for (i = 0; i < rank.length; ++i) hostRank[rank[i]] = i
            for (i = 0; i < recent.length; ++i) {
                var ref = byRef[recent[i].endpointId + "\u0001" + recent[i].appId]
                if (ref) ref.boost = 12 - i + Math.min(8, recent[i].uses || 1)
            }
            for (i = 0; i < perHost.length; ++i) {
                if (isPinned(perHost[i].endpointId, perHost[i].appId))
                    perHost[i].boost = (perHost[i].boost || 0) + 8
            }
            out.push({ title: "Results", items: PanelLogic.searchApps(q, perHost, 60, hostRank) })
        } else {
            var present = {}
            for (i = 0; i < perHost.length; ++i) present[perHost[i].category] = true
            categories = PanelLogic.categoryOrder.filter(function (c) { return present[c] })
            if (category !== "" && !present[category]) { category = ""; return }   // re-enters through onCategoryChanged
            var list = category === "" ? perHost : perHost.filter(function (x) { return x.category === category })
            if (everywhere) {
                // One tile per application; it launches on the least loaded machine that has it.
                var seen = {}, merged = []
                for (i = 0; i < list.length; ++i) {
                    var m = seen[list[i].appId]
                    if (m) { m.hostIds.push(list[i].endpointId); continue }
                    m = { endpointId: "", endpointName: "", hostColor: "", hostIds: [list[i].endpointId], appId: list[i].appId, name: list[i].name,
                          generic: list[i].generic, comment: list[i].comment, iconUrl: list[i].iconUrl, category: list[i].category }
                    seen[list[i].appId] = m; merged.push(m)
                }
                list = merged
            } else {
                list = list.slice()
            }
            list.sort(function (x, y) { return x.name.toLowerCase().localeCompare(y.name.toLowerCase()) || x.appId.localeCompare(y.appId) })
            if (category === "") {
                var entries = d.taskbarEntries || [], pinned = [], seenPin = {}
                for (i = 0; i < entries.length; ++i) {
                    var e = entries[i], ref = e.endpointId + "\u0001" + e.appId
                    if (!e.pinned || !e.appId || !scope[e.endpointId] || seenPin[ref]) continue
                    seenPin[ref] = true
                    pinned.push(byRef[ref] || { endpointId: e.endpointId, endpointName: e.endpointName, hostColor: e.hostColor, hostIds: [e.endpointId],
                                               appId: e.appId, name: e.name || e.appId, generic: "", comment: "", iconUrl: e.iconUrl || "", category: "Other" })
                }
                if (pinned.length) out.push({ title: "Pinned", items: pinned })
                var rec = [], seenRec = {}
                for (i = 0; i < recent.length && rec.length < cols; ++i) {
                    var r = recent[i], rref = r.endpointId + "\u0001" + r.appId
                    if (!scope[r.endpointId] || seenRec[rref]) continue
                    seenRec[rref] = true
                    rec.push(byRef[rref] || { endpointId: r.endpointId, endpointName: scope[r.endpointId].endpointName, hostColor: scope[r.endpointId].hostColor,
                                             hostIds: [r.endpointId], appId: r.appId, name: r.name || r.appId, generic: "", comment: "", iconUrl: r.iconUrl || "", category: "Other" })
                }
                if (rec.length) out.push({ title: "Recent", items: rec })
            }
            out.push({ title: category === "" ? "All applications" : category, items: list })
        }
        // Geometry of the result for keyboard movement and scrolling.
        var all = [], rowList = [], cr = [], ry = [], y = 0, perRow = q !== "" ? 1 : cols, ch = q !== "" ? 46 : (everywhere ? 112 : 96)
        for (i = 0; i < out.length; ++i) {
            out[i].offset = all.length
            y += headerH
            for (k = 0; k < out[i].items.length; ++k) {
                if (k % perRow === 0) { rowList.push([]); ry.push(y + Math.floor(k / perRow) * ch) }
                rowList[rowList.length - 1].push(all.length); cr.push(rowList.length - 1)
                all.push(out[i].items[k])
            }
            y += Math.ceil(out[i].items.length / perRow) * ch + 6
        }
        flat = all; rows = rowList; cellRow = cr; rowY = ry; rowH = ch
        sections = out
        if (sel >= all.length) sel = Math.max(0, all.length - 1)
        ensureVisible()
    }
    function ensureVisible() {
        if (sel < 0 || sel >= cellRow.length) return
        var y = rowY[cellRow[sel]]
        if (y - headerH < flick.contentY) flick.contentY = Math.max(0, cellRow[sel] === 0 ? 0 : y - headerH)
        else if (y + rowH > flick.contentY + flick.height) flick.contentY = y + rowH - flick.height
    }

    // ---- Open / close / launch ----
    property bool hadFocus: false
    function show() {
        if (open) return
        hadFocus = false
        search.text = ""; category = ""; sel = 0
        if (!selectable(selectedHost)) selectedHost = ""
        open = true
        updateRank(); rebuild()
        flick.contentY = 0
        search.forceActiveFocus()
        opened()
    }
    function close() {
        if (!open) return
        ctxMenu.close()
        open = false
        closed()
    }
    // The menu listens to desktop.launcherRequested itself (see the Connections above): that signal is the one
    // way it is toggled; the desktop surface does not forward it.
    function toggle() { if (open) close(); else show() }
    function launchItem(item, endpointId) {
        if (!item || !desktop) return
        var ep = endpointId || targetOf(item)
        if (ep === "" || !PanelLogic.hostEligible(hostInfo(ep))) return
        desktop.launch(ep, item.appId)
        launched(ep, item.appId)
        close()
    }
    // px, py: pointer position inside `anchor` (the cell); without them the menu opens beside the cell's icon.
    function openContext(index, anchor, px, py) {
        var item = flat[index]
        if (!item || !anchor) return
        sel = index
        var at = anchor.mapToItem(menu, px !== undefined ? px : Math.min(54, anchor.width / 2), py !== undefined ? py : anchor.height / 2)
        ctxAnchor.x = Math.round(at.x); ctxAnchor.y = Math.round(at.y)
        var d = desktop, target = targetOf(item), th = hostInfo(target), items = []
        items.push({ type: "header", text: item.name })
        items.push({ text: "Launch on " + (th ? th.endpointName : ""), dot: th ? th.hostColor : undefined, enabled: !!th, run: function () { menu.launchItem(item, target) } })
        var pinned = isPinned(target, item.appId)
        items.push({ text: pinned ? "Unpin from task bar" : "Pin to task bar", glyph: pinned ? "−" : "⊙", detail: th ? th.endpointName : "", enabled: !!th,
                     run: function () { if (pinned) d.unpin(target, item.appId); else d.pin(target, item.appId) } })
        if (typeof d.createShortcut === "function" && (Qt.platform.os === "windows" || Qt.platform.os === "linux"))
            items.push({ text: "Create local desktop shortcut", detail: th ? th.endpointName : "", enabled: !!th,
                         run: function () { d.createShortcut(target, item.appId); menu.close() } })
        var others = (appHosts[item.appId] || []).filter(function (id) { return id !== target })
        if (others.length) {
            items.push({ type: "separator" })
            items.push({ type: "header", text: "Launch on another machine" })
            others.forEach(function (id) {
                var h = menu.hostInfo(id), ok = PanelLogic.hostEligible(h)
                if (!h) return
                items.push({ text: h.endpointName, dot: h.hostColor, enabled: ok,
                             detail: ok ? "load " + PanelFormat.load(h.load1) + " · " + PanelFormat.freeMemory(h.memAvailable) : PanelLogic.hostReason(h),
                             run: function () { menu.launchItem(item, id) } })
            })
        }
        ctxMenu.popup(ctxAnchor, items, search)
    }
    function cellItem(index) {
        for (var s = 0; s < sectionRepeater.count; ++s) {
            var sec = sectionRepeater.itemAt(s)
            if (!sec) continue
            var local = index - sec.modelData.offset
            if (local >= 0 && local < sec.cells.count) return sec.cells.itemAt(local)
        }
        return null
    }

    // ---- Keyboard ----
    function moveVert(d) {
        if (flat.length === 0) return
        var r = cellRow[sel], col = rows[r].indexOf(sel), t = Math.max(0, Math.min(rows.length - 1, r + d))
        if (t === r) return
        sel = rows[t][Math.min(col, rows[t].length - 1)]
    }
    function cycleCategory(dir) {
        var list = [""].concat(categories)
        category = PanelLogic.cycle(list, category, dir)
    }
    // Navigation keys; returns true when consumed. Text editing keys are left to the search field.
    function navKey(key, mods) {
        var ctrl = !!(mods & Qt.ControlModifier)
        switch (key) {
        case Qt.Key_Escape: if (search.text !== "") search.text = ""; else close(); return true
        case Qt.Key_Return: case Qt.Key_Enter: launchItem(flat[sel]); return true
        case Qt.Key_Tab: cycleHost((mods & Qt.ShiftModifier) ? -1 : 1); return true
        case Qt.Key_Backtab: cycleHost(-1); return true
        case Qt.Key_Down: moveVert(1); return true
        case Qt.Key_Up: moveVert(-1); return true
        case Qt.Key_PageDown: moveVert(Math.max(1, Math.floor(flick.height / rowH) - 1)); return true
        case Qt.Key_PageUp: moveVert(-Math.max(1, Math.floor(flick.height / rowH) - 1)); return true
        case Qt.Key_Left: case Qt.Key_Right:
            if (ctrl && !listMode) { cycleCategory(key === Qt.Key_Right ? 1 : -1); return true }
            if (listMode) return false
            sel = Math.max(0, Math.min(flat.length - 1, sel + (key === Qt.Key_Right ? 1 : -1)))
            return true
        case Qt.Key_Home: case Qt.Key_End:
            if (listMode) return false
            sel = key === Qt.Key_Home ? 0 : Math.max(0, flat.length - 1)
            return true
        case Qt.Key_Menu: openContext(sel, cellItem(sel)); return true
        case Qt.Key_F10: if (mods & Qt.ShiftModifier) { openContext(sel, cellItem(sel)); return true } return false
        }
        return false
    }
    // For a window manager that routes keys itself instead of giving the menu Qt focus.
    function handleKey(key, mods, text) {
        if (!open) return false
        if (navKey(key, mods)) return true
        if (key === Qt.Key_Backspace) { search.text = (mods & Qt.ControlModifier) ? "" : search.text.slice(0, -1); return true }
        if (text && text.length === 1 && text.charCodeAt(0) >= 32 && !(mods & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier)) && search.text.length < 80) { search.text += text; return true }
        return false
    }
    onActiveFocusChanged: {
        if (activeFocus) hadFocus = true
        else if (open && hadFocus && closeOnFocusLoss) close()
    }

    component HostTag: Row {
        property var host: null
        property int extra: 0
        property int maxWidth: 96
        spacing: 4
        Rectangle { width: 7; height: 7; radius: 2; color: host && host.hostColor ? host.hostColor : Theme.idle; anchors.verticalCenter: parent.verticalCenter }
        Text {
            text: host ? (host.endpointName || "") : ""
            width: Math.min(implicitWidth, parent.maxWidth - 12 - (more.visible ? more.implicitWidth + 4 : 0)); elide: Text.ElideRight
            color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs
        }
        Text { id: more; visible: parent.extra > 0; text: "+" + parent.extra; color: Theme.textFaint; font.family: Theme.mono; font.pixelSize: Theme.fXs }
    }

    // Outside press closes.
    MouseArea {
        anchors.fill: parent
        enabled: menu.open
        acceptedButtons: Qt.AllButtons
        onPressed: menu.close()
        onWheel: (w) => { w.accepted = true }
    }

    Rectangle {
        id: card
        objectName: "startMenuCard"
        width: Math.min(menu.implicitWidth, menu.width - 16)
        height: Math.min(menu.implicitHeight, menu.height - menu.barH - 16)
        x: 8
        y: menu.position === "top" ? menu.barH + 8 : menu.height - menu.barH - 8 - height
        radius: Theme.radiusLg
        color: Theme.chrome("launcher", Theme.surface1)
        border.width: 1; border.color: Theme.lineStrong
        opacity: menu.open ? 1 : 0
        Behavior on opacity { NumberAnimation { duration: Theme.animFast } }
        transform: Translate {
            y: menu.open || !Theme.motion ? 0 : menu.position === "top" ? -8 : 8
            Behavior on y { NumberAnimation { duration: Theme.animMed; easing.type: Easing.OutCubic } }
        }
        Accessible.role: Accessible.Dialog
        Accessible.name: "Launcher"
        Rectangle { z: -1; anchors.fill: parent; anchors.margins: -2; radius: card.radius + 2; color: "transparent"; border.width: 2; border.color: Theme.alpha(Theme.bg, 0.55) }
        MouseArea { anchors.fill: parent; acceptedButtons: Qt.AllButtons; onWheel: (w) => { w.accepted = true } }

        // ---- Machines ----
        Rectangle {
            id: side
            width: 264; height: parent.height - 2; x: 1; y: 1
            radius: card.radius - 1
            color: Theme.surface0
            Rectangle { anchors.right: parent.right; width: card.radius; height: parent.height; color: parent.color }   // square inner corners
            Rectangle { anchors.right: parent.right; width: 1; height: parent.height; color: Theme.line }
            Text { x: 16; y: 16; text: "MACHINES"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true; font.letterSpacing: 1.4 }
            Text {
                anchors.right: parent.right; anchors.rightMargin: 16; y: 16
                text: menu.onlineCount + " of " + menu.hosts.length + " online"
                color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs
            }
            Flickable {
                id: hostFlick
                x: 8; y: 40; width: parent.width - 17; height: parent.height - 40 - 8
                contentHeight: hostCol.implicitHeight
                clip: true; boundsBehavior: Flickable.StopAtBounds
                Column {
                    id: hostCol
                    width: parent.width; spacing: 2
                    Accessible.role: Accessible.List
                    Accessible.name: "Machines"
                    Rectangle {
                        id: allRow
                        objectName: "hostRow-all"
                        readonly property bool current: menu.allMachines
                        width: parent.width; height: 52; radius: Theme.radius
                        color: current ? Theme.surface3 : allMouse.containsMouse ? Theme.surface2 : "transparent"
                        border.width: current ? 1 : 0; border.color: Theme.lineStrong
                        Accessible.role: Accessible.ListItem
                        Accessible.name: "All machines, launches on the least loaded machine"
                        Accessible.selected: current
                        Accessible.onPressAction: menu.selectHost("")
                        MouseArea { id: allMouse; anchors.fill: parent; hoverEnabled: true; onClicked: menu.selectHost("") }
                        Item {
                            x: 12; anchors.verticalCenter: parent.verticalCenter; width: 22; height: 22
                            Repeater {
                                model: Math.min(4, hostRows.count)
                                Rectangle {
                                    required property int index
                                    readonly property var h: hostRows.byKey[hostRows.keys[index]] || null
                                    x: (index % 2) * 12; y: Math.floor(index / 2) * 12
                                    width: 10; height: 10; radius: 3
                                    color: h && h.online ? h.hostColor : "transparent"
                                    border.width: h && h.online ? 0 : 1; border.color: h ? h.hostColor : Theme.idle
                                }
                            }
                        }
                        Column {
                            x: 46; anchors.verticalCenter: parent.verticalCenter; spacing: 2
                            Text { text: "All machines"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fMd; font.bold: true }
                            Text { text: "launches on the least loaded"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs }
                        }
                    }
                    Repeater {
                        id: hostRepeater
                        model: hostRows.model
                        Rectangle {
                            id: hostRow
                            required property string key
                            readonly property var host: hostRows.byKey[key] || null
                            readonly property bool usable: PanelLogic.hostEligible(host)
                            readonly property bool current: menu.selectedHost === key
                            readonly property color hostColor: host && host.hostColor ? host.hostColor : Theme.idle
                            objectName: "hostRow-" + key
                            width: hostCol.width; height: usable ? 82 : 60; radius: Theme.radius
                            color: current ? Theme.surface3 : hostMouse.containsMouse && usable ? Theme.surface2 : "transparent"
                            border.width: current ? 1 : 0; border.color: Theme.lineStrong
                            Accessible.role: Accessible.ListItem
                            Accessible.name: host ? (host.endpointName || "") + (usable
                                ? ", load " + PanelFormat.load(host.load1) + " on " + PanelFormat.cpus(host.cpus) + ", " + PanelFormat.freeMemory(host.memAvailable) + (menu.leastId === key ? ", least loaded" : "")
                                : ", unavailable: " + PanelLogic.hostReason(host)) : ""
                            Accessible.selected: current
                            Accessible.onPressAction: menu.selectHost(key)
                            // ADR 0011: a machine shown as a remote desktop is "launched" by switching to its desktop.
                            MouseArea {
                                id: hostMouse; anchors.fill: parent; hoverEnabled: true
                                onClicked: {
                                    if (!hostRow.usable && hostRow.host && hostRow.host.remoteDesktop && menu.desktop && typeof menu.desktop.goToEndpoint === "function") {
                                        menu.desktop.goToEndpoint(hostRow.key)
                                        menu.close()
                                    } else menu.selectHost(hostRow.key)
                                }
                            }
                            Rectangle {
                                x: 12; y: 12; width: 22; height: 22; radius: 6
                                color: hostRow.host && hostRow.host.online ? hostRow.hostColor : "transparent"
                                border.width: hostRow.host && hostRow.host.online ? 0 : 2; border.color: hostRow.hostColor
                                opacity: hostRow.usable ? 1 : 0.6
                                Text {
                                    anchors.centerIn: parent
                                    text: PanelFormat.initial(hostRow.host ? hostRow.host.endpointName : "")
                                    color: hostRow.host && hostRow.host.online ? Theme.inkOn(parent.color) : hostRow.hostColor
                                    font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: true
                                }
                            }
                            Text {
                                x: 46; y: 10; width: parent.width - 46 - 10
                                text: hostRow.host ? (hostRow.host.endpointName || "") : ""; elide: Text.ElideRight
                                color: hostRow.usable ? Theme.text : Theme.textDim
                                font.family: Theme.sans; font.pixelSize: Theme.fMd; font.bold: true
                            }
                            // Live load (1-minute load per CPU) and free memory; fixed slots so ticking values do not shift.
                            Item {
                                visible: hostRow.usable
                                x: 46; y: 34; width: parent.width - 46 - 10; height: 16
                                LoadMeter { id: loadMeter; anchors.verticalCenter: parent.verticalCenter; width: 56; height: 4; value: PanelLogic.loadRatio(hostRow.host) }
                                Text {
                                    anchors.left: loadMeter.right; anchors.leftMargin: 7; anchors.verticalCenter: parent.verticalCenter
                                    text: hostRow.host ? "load " + PanelFormat.load(hostRow.host.load1) : ""
                                    color: Theme.textDim; font.family: Theme.mono; font.pixelSize: Theme.fXs
                                }
                                Text {
                                    anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                    text: hostRow.host ? PanelFormat.freeMemory(hostRow.host.memAvailable) : ""
                                    color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs
                                }
                            }
                            Item {
                                visible: hostRow.usable
                                x: 46; y: 54; width: parent.width - 46 - 10; height: 18
                                Text {
                                    anchors.verticalCenter: parent.verticalCenter
                                    width: parent.width - (badge.visible ? badge.width + 6 : 0); elide: Text.ElideRight
                                    text: hostRow.host ? PanelFormat.cpus(hostRow.host.cpus) + (badge.visible ? "" : " · " + PanelFormat.count(hostRow.host.windows || 0, "window")) : ""
                                    color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs
                                }
                                Chip {
                                    id: badge
                                    objectName: "leastBadge-" + hostRow.key
                                    visible: menu.leastId === hostRow.key
                                    anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                    text: "LEAST LOADED"; bold: true
                                    fg: Theme.live; bg: Theme.alpha(Theme.live, 0.14)
                                }
                            }
                            Text {
                                visible: !hostRow.usable
                                x: 46; y: 33; width: parent.width - 46 - 10; elide: Text.ElideRight
                                text: PanelLogic.hostReason(hostRow.host)
                                color: Theme.warn; font.family: Theme.sans; font.pixelSize: Theme.fXs
                            }
                        }
                    }
                }
            }
        }

        // ---- Applications ----
        Item {
            id: pane
            anchors.left: side.right; anchors.right: parent.right
            anchors.top: parent.top; anchors.bottom: parent.bottom
            anchors.leftMargin: 16; anchors.rightMargin: 16; anchors.topMargin: 14; anchors.bottomMargin: 0

            Rectangle {
                id: searchBox
                width: parent.width; height: 40; radius: 8
                color: Theme.surface0
                border.width: 1; border.color: search.activeFocus ? Theme.focusMarker : Theme.lineStrong
                Item {
                    id: glass
                    x: 13; anchors.verticalCenter: parent.verticalCenter; width: 16; height: 16
                    Rectangle { width: 11; height: 11; radius: 6; color: "transparent"; border.width: 2; border.color: Theme.textDim }
                    Rectangle { x: 8; y: 10; width: 7; height: 2; radius: 1; rotation: 45; color: Theme.textDim; antialiasing: true }
                }
                TextInput {
                    id: search
                    objectName: "searchField"
                    anchors.left: glass.right; anchors.leftMargin: 10
                    anchors.right: scopeTag.left; anchors.rightMargin: 10
                    height: parent.height
                    verticalAlignment: TextInput.AlignVCenter
                    color: Theme.text; selectionColor: Theme.alpha(Theme.local, 0.5); selectedTextColor: Theme.text
                    font.family: Theme.sans; font.pixelSize: Theme.fLg
                    maximumLength: 80; clip: true
                    focus: true
                    Accessible.role: Accessible.EditableText
                    Accessible.name: "Search applications"
                    onTextChanged: { menu.sel = 0; menu.rebuild(); flick.contentY = 0 }
                    Keys.onPressed: (e) => { if (menu.navKey(e.key, e.modifiers)) e.accepted = true }
                    Text {
                        visible: search.text === ""
                        anchors.verticalCenter: parent.verticalCenter
                        text: menu.allMachines ? "Search apps or type @machine…" : "Search applications on " + (menu.hostInfo(menu.selectedHost) ? menu.hostInfo(menu.selectedHost).endpointName : "") + "…"
                        color: Theme.textFaint; font: search.font
                    }
                }
                Row {
                    id: scopeTag
                    anchors.right: parent.right; anchors.rightMargin: 12; anchors.verticalCenter: parent.verticalCenter
                    spacing: 5
                    Rectangle {
                        visible: !menu.allMachines
                        width: 8; height: 8; radius: 2; anchors.verticalCenter: parent.verticalCenter
                        color: menu.hostInfo(menu.selectedHost) ? menu.hostInfo(menu.selectedHost).hostColor : Theme.idle
                    }
                    Text {
                        text: menu.allMachines ? "all machines" : (menu.hostInfo(menu.selectedHost) ? menu.hostInfo(menu.selectedHost).endpointName : "")
                        color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm
                    }
                }
            }

            // Categories (browse mode)
            Flow {
                id: catBar
                visible: !menu.listMode && menu.categories.length > 1
                y: searchBox.height + 10; width: parent.width
                height: visible ? implicitHeight : 0
                spacing: 6
                Repeater {
                    model: [""].concat(menu.categories)
                    Rectangle {
                        id: cat
                        required property string modelData
                        readonly property bool current: menu.category === modelData
                        objectName: "category-" + (modelData === "" ? "all" : modelData)
                        width: catText.implicitWidth + 18; height: 22; radius: 11
                        color: current ? Theme.alpha(Theme.local, 0.16) : catMouse.containsMouse ? Theme.surface3 : Theme.surface2
                        border.width: 1; border.color: current ? Theme.alpha(Theme.local, 0.7) : Theme.line
                        Accessible.role: Accessible.PageTab
                        Accessible.name: modelData === "" ? "All categories" : modelData
                        Accessible.selected: current
                        Accessible.onPressAction: menu.category = modelData
                        Text { id: catText; anchors.centerIn: parent; text: cat.modelData === "" ? "All" : cat.modelData; color: cat.current ? Theme.local : Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: cat.current }
                        MouseArea { id: catMouse; anchors.fill: parent; hoverEnabled: true; onClicked: menu.category = cat.modelData }
                    }
                }
            }

            Flickable {
                id: flick
                objectName: "appList"
                anchors.top: catBar.visible ? catBar.bottom : searchBox.bottom; anchors.topMargin: 6
                anchors.bottom: footer.top
                width: parent.width
                contentHeight: content.implicitHeight
                clip: true; boundsBehavior: Flickable.StopAtBounds
                Behavior on contentY { enabled: Theme.motion && !flick.moving; NumberAnimation { duration: Theme.animFast } }
                Column {
                    id: content
                    width: flick.width
                    Repeater {
                        id: sectionRepeater
                        model: menu.sections
                        Column {
                            id: section
                            required property var modelData
                            property alias cells: cellRepeater
                            width: content.width
                            bottomPadding: 6
                            Item {
                                width: parent.width; height: menu.headerH
                                Text {
                                    x: 4; anchors.bottom: parent.bottom; anchors.bottomMargin: 7
                                    text: section.modelData.title.toUpperCase(); color: Theme.textFaint
                                    font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true; font.letterSpacing: 1.4
                                }
                                Text {
                                    anchors.right: parent.right; anchors.rightMargin: 4; anchors.bottom: parent.bottom; anchors.bottomMargin: 7
                                    text: section.modelData.items.length
                                    color: Theme.textFaint; font.family: Theme.mono; font.pixelSize: Theme.fXs
                                }
                            }
                            Text {
                                visible: section.modelData.items.length === 0
                                x: 4; height: 40; verticalAlignment: Text.AlignVCenter
                                width: parent.width - 8; elide: Text.ElideRight
                                text: menu.listMode ? "No application matches “" + search.text.trim() + "”" + (menu.allMachines ? "" : " on " + (menu.hostInfo(menu.selectedHost) ? menu.hostInfo(menu.selectedHost).endpointName : ""))
                                    : menu.hosts.length === 0 ? "No machines are connected"
                                    : menu.rank.length === 0 ? "No machine can launch applications right now"
                                    : "No applications reported yet"
                                color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fMd
                            }
                            Grid {
                                columns: menu.listMode ? 1 : menu.cols
                                Repeater {
                                    id: cellRepeater
                                    model: section.modelData.items
                                    Item {
                                        id: cell
                                        required property var modelData
                                        required property int index
                                        readonly property int flatIndex: section.modelData.offset + index
                                        readonly property bool current: menu.sel === flatIndex
                                        readonly property string targetId: menu.targetOf(modelData)
                                        readonly property var target: menu.hostInfo(targetId)
                                        objectName: "app-" + flatIndex
                                        width: menu.cellW; height: menu.cellH
                                        Accessible.role: Accessible.ListItem
                                        Accessible.name: modelData.name + (modelData.generic ? ", " + modelData.generic : "") + (target ? ", on " + target.endpointName : "")
                                        Accessible.selected: current
                                        Accessible.onPressAction: menu.launchItem(modelData)
                                        Rectangle {
                                            anchors.fill: parent; anchors.margins: 2
                                            radius: Theme.radius
                                            color: cell.current ? Theme.surface3 : cellMouse.containsMouse ? Theme.surface2 : "transparent"
                                            border.width: cell.current ? 1 : 0; border.color: Theme.lineStrong
                                        }
                                        Rectangle { visible: cell.current && menu.listMode; x: 2; y: 8; width: 3; height: parent.height - 16; radius: 1.5; color: Theme.local }
                                        MouseArea {
                                            id: cellMouse
                                            anchors.fill: parent; hoverEnabled: true
                                            acceptedButtons: Qt.LeftButton | Qt.RightButton
                                            onPositionChanged: menu.sel = cell.flatIndex
                                            onClicked: (m) => { if (m.button === Qt.RightButton) menu.openContext(cell.flatIndex, cell, m.x, m.y); else menu.launchItem(cell.modelData) }
                                        }
                                        // Grid tile
                                        Column {
                                            visible: !menu.listMode
                                            y: 12; width: parent.width; spacing: 6
                                            PanelIcon {
                                                anchors.horizontalCenter: parent.horizontalCenter
                                                size: 40; source: cell.modelData.iconUrl; name: cell.modelData.name
                                                tint: cell.target && cell.target.hostColor ? cell.target.hostColor : Theme.idle
                                            }
                                            Text {
                                                x: 6; width: parent.width - 12
                                                horizontalAlignment: Text.AlignHCenter
                                                text: cell.modelData.name
                                                wrapMode: Text.Wrap; maximumLineCount: 2; elide: Text.ElideRight; lineHeight: 0.95
                                                color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm
                                            }
                                        }
                                        HostTag {
                                            visible: !menu.listMode && menu.allMachines
                                            anchors.horizontalCenter: parent.horizontalCenter
                                            y: parent.height - 22
                                            host: cell.target; extra: cell.modelData.hostIds.length - 1; maxWidth: cell.width - 12
                                        }
                                        // Search result row
                                        PanelIcon {
                                            visible: menu.listMode
                                            x: 14; anchors.verticalCenter: parent.verticalCenter
                                            size: 28; source: cell.modelData.iconUrl; name: cell.modelData.name
                                            tint: cell.target && cell.target.hostColor ? cell.target.hostColor : Theme.idle
                                        }
                                        Column {
                                            visible: menu.listMode
                                            x: 54; anchors.verticalCenter: parent.verticalCenter; spacing: 2
                                            width: parent.width - 54 - resultTag.width - 24
                                            Text { width: parent.width; elide: Text.ElideRight; text: cell.modelData.name; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fMd; font.bold: cell.current }
                                            Text {
                                                width: parent.width; elide: Text.ElideRight
                                                visible: text !== ""
                                                text: cell.modelData.generic !== "" && cell.modelData.comment !== "" ? cell.modelData.generic + " · " + cell.modelData.comment : cell.modelData.generic + cell.modelData.comment
                                                color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs
                                            }
                                        }
                                        Rectangle {
                                            id: resultTag
                                            visible: menu.listMode
                                            anchors.right: parent.right; anchors.rightMargin: 12; anchors.verticalCenter: parent.verticalCenter
                                            width: tagRow.implicitWidth + 16; height: 22; radius: 11
                                            color: Theme.alpha(cell.target && cell.target.hostColor ? cell.target.hostColor : Theme.idle, 0.14)
                                            border.width: 1; border.color: Theme.alpha(cell.target && cell.target.hostColor ? cell.target.hostColor : Theme.idle, 0.6)
                                            HostTag { id: tagRow; anchors.centerIn: parent; host: cell.target; maxWidth: 120 }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
            Rectangle {
                visible: flick.contentHeight > flick.height
                anchors.right: parent.right; anchors.rightMargin: -9
                y: flick.y + Math.round(flick.contentY / Math.max(1, flick.contentHeight) * flick.height)
                width: 3; radius: 1.5
                height: Math.max(24, Math.round(flick.height * flick.height / Math.max(1, flick.contentHeight)))
                color: Theme.lineStrong
            }

            Item {
                id: footer
                anchors.bottom: parent.bottom
                width: parent.width; height: 40
                Rectangle { width: parent.width; height: 1; color: Theme.line }
                Text {
                    anchors.left: parent.left; anchors.right: hints.left; anchors.rightMargin: 12; anchors.verticalCenter: parent.verticalCenter
                    readonly property var item: menu.flat[menu.sel] || null
                    readonly property var target: menu.hostInfo(menu.targetOf(item))
                    elide: Text.ElideRight
                    text: item ? (item.comment !== "" ? item.comment : item.generic !== "" ? item.generic : item.name) + (target ? "  ·  launches on " + target.endpointName : "") : ""
                    color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs
                }
                Row {
                    id: hints
                    anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 10
                    Repeater {
                        model: [["Enter", "launch"], ["Tab", "machine"], ["Esc", "close"]]
                        Row {
                            required property var modelData
                            spacing: 5
                            KeyCap { text: modelData[0]; implicitHeight: 18 }
                            Text { text: modelData[1]; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter }
                        }
                    }
                }
            }
        }
    }

    Item { id: ctxAnchor; width: 1; height: 1 }
    PanelMenu { id: ctxMenu; objectName: "startContextMenu"; overlay: menu; edge: "below"; align: "start"; gap: 2; menuWidth: 300 }
}
