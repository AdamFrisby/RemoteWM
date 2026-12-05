import QtQuick

// Right-click menu of a task entry: its windows, new instance (here or on another machine that has the same
// application), pin/unpin, move to desktop, minimise, close.
PanelMenu {
    id: jump
    property var desktop: null
    menuWidth: 288

    // Other hosts whose catalogue has the same application id.
    function hostsWithApp(appId, exceptEndpointId) {
        var out = []
        if (!desktop || !appId || typeof desktop.apps !== "function") return out
        var hosts = desktop.hosts || []
        for (var i = 0; i < hosts.length; ++i) {
            if (hosts[i].endpointId === exceptEndpointId) continue
            var apps = desktop.apps(hosts[i].endpointId) || []
            for (var k = 0; k < apps.length; ++k) if (apps[k].id === appId) { out.push(hosts[i]); break }
        }
        return out
    }
    function hostOf(endpointId) {
        var hosts = desktop && desktop.hosts ? desktop.hosts : []
        for (var i = 0; i < hosts.length; ++i) if (hosts[i].endpointId === endpointId) return hosts[i]
        return null
    }
    function build(entry, windows) {
        var d = desktop, items = [], ids = (entry.windowIds || []).slice(), n = ids.length
        var host = hostOf(entry.endpointId)
        // Without a host row (no statistics yet) launching is still offered; the controller reports failures.
        var canLaunch = !!entry.appId && (!host || PanelLogic.hostEligible(host))
        items.push({ type: "header", text: (entry.name || entry.appKey || "") + " · " + (entry.endpointName || ""), dot: entry.hostColor })
        if (n > 0) {
            windows.forEach(function (w) {
                items.push({ text: w.title || entry.name || "", glyph: w.active ? "●" : w.minimised ? "▁" : "▫",
                             detail: w.minimised ? "minimised" : "", run: function () { d.activate(w.id) } })
            })
            items.push({ type: "separator" })
        }
        items.push({ text: n > 0 ? "New window" : "Launch", glyph: "+", detail: "on " + (entry.endpointName || ""), enabled: canLaunch,
                     run: function () { d.launch(entry.endpointId, entry.appId) } })
        hostsWithApp(entry.appId, entry.endpointId).forEach(function (h) {
            var ok = PanelLogic.hostEligible(h)
            items.push({ text: "Launch on " + h.endpointName, dot: h.hostColor, enabled: ok,
                         detail: ok ? "load " + PanelFormat.load(h.load1) : PanelLogic.hostReason(h),
                         run: function () { d.launch(h.endpointId, entry.appId) } })
        })
        items.push({ text: entry.pinned ? "Unpin from task bar" : "Pin to task bar", glyph: entry.pinned ? "−" : "⊙", enabled: !!entry.appId,
                     run: function () { if (entry.pinned) d.unpin(entry.endpointId, entry.appId); else d.pin(entry.endpointId, entry.appId) } })
        if (n > 0) {
            items.push({ type: "separator" })
            var desktops = d.desktops || []
            if (desktops.length > 1) {
                items.push({ type: "choices", text: "Move to desktop", choices: desktops.map(function (v) {
                    var all = windows.length > 0 && windows.every(function (w) { return w.desktop === v.index })
                    return { text: String(v.index + 1), name: v.name || "", current: all,
                             run: function () { ids.forEach(function (id) { d.moveWindowToDesktop(id, v.index) }) } }
                }) })
            }
            var allMin = windows.length > 0 && windows.every(function (w) { return !!w.minimised })
            if (n === 1) {
                items.push({ text: allMin ? "Restore" : "Minimise", glyph: "▁", run: function () { d.toggleMinimise(ids[0]) } })
                var maxed = windows.length === 1 && !!windows[0].maximised
                items.push({ text: maxed ? "Restore size" : "Maximise", glyph: "□", run: function () { d.toggleMaximise(ids[0]) } })
            } else if (!allMin) {
                items.push({ text: "Minimise all", glyph: "▁", run: function () { windows.forEach(function (w) { if (!w.minimised) d.minimise(w.id) }) } })
            }
            items.push({ text: n > 1 ? "Close all " + n + " windows" : "Close", glyph: "✕", danger: true,
                         run: function () { ids.forEach(function (id) { d.close(id) }) } })
        }
        return items
    }
    function openFor(anchor, entry, windows, focusBack) {
        if (!entry || !desktop) return
        popup(anchor, build(entry, windows || []), focusBack)
    }
}
