pragma Singleton
import QtQuick

// Pure decision logic of the desktop-mode panel, kept out of the views so it can be tested directly.
QtObject {
    function isSpace(ch) { return ch === " " || ch === "\t" || ch === "\n" }
    function isWordChar(ch) { return (ch >= "0" && ch <= "9") || ch.toLowerCase() !== ch.toUpperCase() }

    // Same contract and scoring as remotewm::shell::fuzzyScore (apps/shell/src/fuzzy.cpp): case-insensitive
    // subsequence match, <0 = no match, consecutive and word-start matches rank higher.
    function fuzzyScore(query, text) {
        query = String(query || ""); text = String(text || "")
        if (query.length === 0) return 0
        var q = query.toLowerCase(), t = text.toLowerCase()
        var qi = 0, score = 0, streak = 0
        for (var ti = 0; ti < t.length && qi < q.length; ++ti) {
            var c = q.charAt(qi)
            if (isSpace(c)) { ++qi; --ti; streak = 0; continue }
            if (t.charAt(ti) === c) {
                var wordStart = ti === 0 || !isWordChar(text.charAt(ti - 1))
                score += 10 + streak * 6 + (wordStart ? 14 : 0) + (ti === qi ? 4 : 0)
                ++streak; ++qi
            } else {
                streak = 0
            }
        }
        while (qi < q.length && isSpace(q.charAt(qi))) ++qi
        if (qi < q.length) return -1
        return score - Math.floor(text.length / 8)
    }

    // Launcher ranking: the name dominates, the generic name helps, the comment only matches whole query words
    // (a subsequence match over a sentence is noise).
    function appScore(query, app) {
        query = String(query || "").trim()
        if (query === "") return 0
        var name = String(app.name || ""), best = -1
        var a = fuzzyScore(query, name)
        if (a >= 0) best = a + 40 + (name.toLowerCase().indexOf(query.toLowerCase()) === 0 ? 30 : 0)
        var b = fuzzyScore(query, app.generic || "")
        if (b >= 0) best = Math.max(best, b + 12)
        if (best < 0 && app.comment) {
            var hay = String(app.comment).toLowerCase(), words = query.toLowerCase().split(/\s+/), all = true
            for (var i = 0; i < words.length; ++i) if (words[i] !== "" && hay.indexOf(words[i]) < 0) { all = false; break }
            if (all) best = 1
        }
        return best
    }
    // entries: [{name, generic, comment, endpointId, ...}]; hostRank: {endpointId: position} breaks ties so the
    // least loaded host's copy of an application comes first.
    function searchApps(query, entries, limit, hostRank) {
        var scored = [], host = ""
        query = query.replace(/(^|\s)@(\S+)/, function (_, space, name) {
            host = name.toLowerCase()
            return space
        }).trim()
        for (var i = 0; i < entries.length; ++i) {
            if (host && String(entries[i].endpointName || "").toLowerCase().indexOf(host) < 0) continue
            var s = query === "" ? 100 : appScore(query, entries[i])
            if (s >= 0) scored.push({ s: s + (entries[i].boost || 0), e: entries[i], i: i })
        }
        hostRank = hostRank || ({})
        function rank(e) { var r = hostRank[e.endpointId]; return r === undefined ? 9999 : r }
        scored.sort(function (x, y) {
            if (x.s !== y.s) return y.s - x.s
            var n = String(x.e.name || "").localeCompare(String(y.e.name || ""))
            if (n !== 0) return n
            var r = rank(x.e) - rank(y.e)
            return r !== 0 ? r : x.i - y.i
        })
        // Scattered-letter matches far below the best hit are noise ("fire" inside "LibreOffice Writer").
        if (scored.length > 1) {
            var floor = scored[0].s * 0.5
            scored = scored.filter(function (x) { return x.s >= floor })
        }
        if (limit > 0 && scored.length > limit) scored.length = limit
        return scored.map(function (x) { return x.e })
    }

    readonly property var categoryOrder: ["Development", "Internet", "Office", "Graphics", "Multimedia", "Games",
                                          "Education", "System", "Settings", "Utilities", "Other"]
    readonly property var categoryMap: ({
        "Development": "Development", "Network": "Internet", "Office": "Office", "Graphics": "Graphics",
        "AudioVideo": "Multimedia", "Audio": "Multimedia", "Video": "Multimedia", "Game": "Games",
        "Education": "Education", "Science": "Education", "System": "System", "Settings": "Settings",
        "Utility": "Utilities"
    })
    // Display bucket of a desktop entry from its freedesktop main categories.
    function categoryOf(app) {
        var cats = (app && app.categories) || []
        for (var i = 0; i < cats.length; ++i) {
            var c = categoryMap[cats[i]]
            if (c) return c
        }
        return "Other"
    }

    // ---- Hosts ----
    function hostEligible(h) { return !!h && !!h.online && !!h.canLaunch }
    function hostReason(h) {
        if (!h) return ""
        if (h.reason) return String(h.reason)
        if (!h.online) return "Offline"
        if (!h.canLaunch) return "Cannot launch applications"
        return ""
    }
    function loadRatio(h) {
        if (!h) return 0
        var c = h.cpus > 0 ? h.cpus : 1
        return Math.max(0, (Number(h.load1) || 0) / c)
    }
    function memUsedRatio(h) {
        if (!h || !(h.memTotal > 0)) return 0
        return Math.max(0, Math.min(1, 1 - (Number(h.memAvailable) || 0) / h.memTotal))
    }
    // Launchable hosts first, in the order given (stable: rows never move because a load value ticked).
    function orderedHosts(hosts) {
        var ok = [], off = []
        for (var i = 0; i < (hosts || []).length; ++i) (hostEligible(hosts[i]) ? ok : off).push(hosts[i])
        return ok.concat(off)
    }
    // Launchable hosts by 1-minute load per CPU, least loaded first. `previous` (an earlier result) gives
    // hysteresis: two hosts only swap places when the difference exceeds `margin`, so the suggestion does not
    // flicker between machines that are equally idle. Ties without history go to the host with more free memory.
    function rankHosts(hosts, previous, margin) {
        margin = margin === undefined ? 0.05 : margin
        var byId = {}, ids = [], i
        for (i = 0; i < (hosts || []).length; ++i)
            if (hostEligible(hosts[i])) { byId[hosts[i].endpointId] = hosts[i]; ids.push(hosts[i].endpointId) }
        var order = [], seen = {}
        for (i = 0; i < (previous || []).length; ++i)
            if (byId[previous[i]] && !seen[previous[i]]) { order.push(previous[i]); seen[previous[i]] = true }
        var fresh = ids.filter(function (id) { return !seen[id] })
        fresh.sort(function (a, b) {
            var d = loadRatio(byId[a]) - loadRatio(byId[b])
            if (Math.abs(d) > 1e-9) return d
            return (Number(byId[b].memAvailable) || 0) - (Number(byId[a].memAvailable) || 0)
        })
        var hadHistory = order.length > 0
        for (i = 0; i < fresh.length; ++i) {
            if (!hadHistory) { order.push(fresh[i]); continue }
            // Insert a new host where it belongs among the settled ones.
            var at = order.length
            for (var k = 0; k < order.length; ++k)
                if (loadRatio(byId[fresh[i]]) < loadRatio(byId[order[k]])) { at = k; break }
            order.splice(at, 0, fresh[i])
        }
        if (hadHistory) {
            var swapped = true
            for (var pass = 0; swapped && pass < order.length; ++pass) {
                swapped = false
                for (var j = 0; j + 1 < order.length; ++j) {
                    if (loadRatio(byId[order[j]]) > loadRatio(byId[order[j + 1]]) + margin) {
                        var tmp = order[j]; order[j] = order[j + 1]; order[j + 1] = tmp; swapped = true
                    }
                }
            }
        }
        return order
    }
    // The suggestion badge: only meaningful when there is a choice.
    function leastLoadedId(rank) { return rank && rank.length >= 2 ? rank[0] : "" }
    // First host of `rank` that is in `endpointIds` ("" when none can launch).
    function bestHost(rank, endpointIds) {
        for (var i = 0; i < (rank || []).length; ++i)
            if (endpointIds.indexOf(rank[i]) >= 0) return rank[i]
        return ""
    }

    // ---- Windows / task bar ----
    // Rows of a window model: a JS array, a VariantListModel (toList / count + get) or a QML ListModel.
    function modelRows(model) {
        if (!model) return []
        if (Array.isArray(model)) return model
        if (typeof model.toList === "function") return model.toList()
        var out = []
        if (typeof model.get === "function") {
            var n = model.count || 0
            for (var i = 0; i < n; ++i) out.push(model.get(i))
        }
        return out
    }
    function isModelObject(model) { return !!model && typeof model === "object" && !Array.isArray(model) && typeof model.get === "function" }
    function cycle(ids, currentId, dir) {
        var n = ids ? ids.length : 0
        if (n === 0) return ""
        var i = ids.indexOf(currentId)
        if (i < 0) return dir >= 0 ? ids[0] : ids[n - 1]
        return ids[((i + (dir >= 0 ? 1 : -1)) % n + n) % n]
    }
    // The window of a group to raise first: top-most visible one, else the top-most minimised one.
    function mostRecent(windows) {
        var best = null
        for (var i = 0; i < (windows || []).length; ++i) {
            var w = windows[i]
            if (!best || (!!best.minimised && !w.minimised) || (!!best.minimised === !!w.minimised && (w.z || 0) > (best.z || 0))) best = w
        }
        return best ? best.id : ""
    }
    // Width plan for the task entries. running[i] says whether entry i shows a label (pinned launchers never do).
    // Returns {labelW: width of a labelled entry (0 = everything icon-only), visible: how many entries fit,
    // overflow: whether the overflow button is needed}.
    function taskLayout(running, avail, compactW, maxW, minW, gap, overflowW) {
        var n = running.length, nR = 0
        for (var i = 0; i < n; ++i) if (running[i]) ++nR
        var gaps = Math.max(0, n - 1) * gap, nP = n - nR
        if (n === 0) return { labelW: maxW, visible: 0, overflow: false }
        if (nR * maxW + nP * compactW + gaps <= avail) return { labelW: maxW, visible: n, overflow: false }
        if (nR > 0) {
            var w = Math.floor((avail - nP * compactW - gaps) / nR)
            if (w >= minW) return { labelW: w, visible: n, overflow: false }
        }
        if (n * compactW + gaps <= avail) return { labelW: 0, visible: n, overflow: false }
        var fit = Math.floor((avail - overflowW) / (compactW + gap))
        return { labelW: 0, visible: Math.max(0, Math.min(n, fit)), overflow: true }
    }
    // Final index of a dragged entry: it passes a neighbour once its centre crosses that neighbour's centre.
    function dropIndex(widths, gap, draggedIndex, draggedLeft) {
        var n = widths.length
        if (n === 0 || draggedIndex < 0 || draggedIndex >= n) return draggedIndex
        var centres = [], x = 0, i
        for (i = 0; i < n; ++i) { centres.push(x + widths[i] / 2); x += widths[i] + gap }
        var c = draggedLeft + widths[draggedIndex] / 2, at = draggedIndex
        for (i = 0; i < draggedIndex; ++i) if (c <= centres[i]) --at
        for (i = draggedIndex + 1; i < n; ++i) if (c >= centres[i]) ++at
        return at
    }
    function moved(list, from, to) {
        var out = list.slice()
        if (from < 0 || from >= out.length) return out
        var v = out.splice(from, 1)[0]
        out.splice(Math.max(0, Math.min(out.length, to)), 0, v)
        return out
    }

    // ---- Calendar ----
    // Six weeks containing the month. firstDay: 0 = Sunday .. 6 = Saturday.
    function monthGrid(year, month, firstDay, today) {
        var first = new Date(year, month, 1)
        var lead = ((first.getDay() - firstDay) % 7 + 7) % 7
        var cells = []
        for (var i = 0; i < 42; ++i) {
            var d = new Date(year, month, 1 - lead + i)
            cells.push({
                year: d.getFullYear(), month: d.getMonth(), day: d.getDate(), inMonth: d.getMonth() === month,
                weekend: d.getDay() === 0 || d.getDay() === 6,
                today: !!today && d.getFullYear() === today.getFullYear() && d.getMonth() === today.getMonth() && d.getDate() === today.getDate()
            })
        }
        return cells
    }
    function isoWeek(year, month, day) {
        var d = new Date(Date.UTC(year, month, day))
        var dow = d.getUTCDay() || 7
        d.setUTCDate(d.getUTCDate() + 4 - dow)
        var yearStart = new Date(Date.UTC(d.getUTCFullYear(), 0, 1))
        return Math.ceil(((d - yearStart) / 86400000 + 1) / 7)
    }
    function weekdayNames(firstDay) {
        var names = ["Su", "Mo", "Tu", "We", "Th", "Fr", "Sa"], out = []
        for (var i = 0; i < 7; ++i) out.push(names[(firstDay + i) % 7])
        return out
    }
}
