import QtQuick
import QtTest
import RemoteWM.Shell

TestCase {
    name: "PanelLogic"
    readonly property real gib: 1073741824
    function host(id, load1, cpus, availGib, online, canLaunch) {
        return { endpointId: id, endpointName: id, hostColor: "#888888", load1: load1, cpus: cpus, memTotal: 32 * gib, memAvailable: availGib * gib,
                 online: online !== false, canLaunch: canLaunch !== false }
    }

    // Values computed by hand from apps/shell/src/fuzzy.cpp: the port must score identically.
    function test_fuzzy_matches_cpp() {
        compare(PanelLogic.fuzzyScore("", "anything"), 0)
        compare(PanelLogic.fuzzyScore("fire", "Firefox"), 106)          // 28 + 20 + 26 + 32 - 7/8
        compare(PanelLogic.fuzzyScore("FIRE", "firefox"), 106)
        compare(PanelLogic.fuzzyScore("xyz", "Firefox"), -1)
        compare(PanelLogic.fuzzyScore("ff", "Firefox"), 38)             // F: 10+14+4, f(4): 10
        compare(PanelLogic.fuzzyScore("vs c", "Visual Studio Code"), 60) // V 28, s(2) 10, C(14) 24, minus 18/8
    }
    function test_fuzzy_properties() {
        verify(PanelLogic.fuzzyScore("term", "Terminal") > PanelLogic.fuzzyScore("term", "Advanced Text Editor Remote"))
        verify(PanelLogic.fuzzyScore("writer", "LibreOffice Writer") > 0)
        verify(PanelLogic.fuzzyScore("lw", "LibreOffice Writer") > PanelLogic.fuzzyScore("lw", "Bowling Now"))
        compare(PanelLogic.fuzzyScore("a  ", "abc") >= 0, true)          // trailing spaces are ignored
    }
    function test_appScore_fields() {
        var app = { name: "Konsole", generic: "Terminal", comment: "Command line access" }
        verify(PanelLogic.appScore("kons", app) > PanelLogic.appScore("term", app))   // name beats generic
        verify(PanelLogic.appScore("term", app) > PanelLogic.appScore("command", app)) // generic beats comment
        verify(PanelLogic.appScore("command line", app) >= 0)
        compare(PanelLogic.appScore("cmdln", app), -1)                                 // no subsequence match in comments
        compare(PanelLogic.appScore("zzz", app), -1)
        compare(PanelLogic.appScore("  ", app), 0)
    }
    function test_searchApps_orders_and_limits() {
        var entries = [
            { name: "Firefox", generic: "Web Browser", comment: "", endpointId: "b" },
            { name: "Fire Alarm", generic: "", comment: "", endpointId: "a" },
            { name: "Firefox", generic: "Web Browser", comment: "", endpointId: "a" },
            { name: "Campfire", generic: "", comment: "", endpointId: "a" },
            { name: "Konsole", generic: "Terminal", comment: "", endpointId: "a" }
        ]
        var r = PanelLogic.searchApps("fire", entries, 0, { a: 0, b: 1 })
        compare(r.length, 4)
        compare(r[0].name, "Firefox"); compare(r[0].endpointId, "a")   // same score: least loaded host first
        compare(r[1].name, "Firefox"); compare(r[1].endpointId, "b")
        compare(r[2].name, "Fire Alarm")
        compare(r[3].name, "Campfire")
        compare(PanelLogic.searchApps("fire", entries, 2, {}).length, 2)
        compare(PanelLogic.searchApps("web", entries, 0, {}).length, 2)  // generic name
        // Weak scattered matches are dropped when there is a strong one, kept when they are all there is.
        var noisy = [{ name: "Firefox", generic: "", comment: "", endpointId: "a" }, { name: "LibreOffice Writer", generic: "", comment: "", endpointId: "a" }]
        compare(PanelLogic.searchApps("fire", noisy, 0, {}).map(function (e) { return e.name }), ["Firefox"])
        compare(PanelLogic.searchApps("fire", [noisy[1]], 0, {}).map(function (e) { return e.name }), ["LibreOffice Writer"])
    }
    function test_categoryOf() {
        compare(PanelLogic.categoryOf({ categories: ["Network", "WebBrowser"] }), "Internet")
        compare(PanelLogic.categoryOf({ categories: ["Qt", "KDE", "AudioVideo"] }), "Multimedia")
        compare(PanelLogic.categoryOf({ categories: ["X-Whatever"] }), "Other")
        compare(PanelLogic.categoryOf({}), "Other")
    }

    function test_host_eligibility_and_reason() {
        verify(PanelLogic.hostEligible(host("a", 1, 4, 8)))
        verify(!PanelLogic.hostEligible(host("a", 1, 4, 8, false)))
        verify(!PanelLogic.hostEligible(host("a", 1, 4, 8, true, false)))
        verify(!PanelLogic.hostEligible(null))
        compare(PanelLogic.hostReason(host("a", 1, 4, 8)), "")
        compare(PanelLogic.hostReason(host("a", 1, 4, 8, false)), "Offline")
        compare(PanelLogic.hostReason(host("a", 1, 4, 8, true, false)), "Cannot launch applications")
        var custom = host("a", 1, 4, 8, true, false); custom.reason = "Agent too old"
        compare(PanelLogic.hostReason(custom), "Agent too old")
    }
    function test_ratios() {
        compare(PanelLogic.loadRatio(host("a", 4, 16, 8)), 0.25)
        compare(PanelLogic.loadRatio({ load1: 2, cpus: 0 }), 2)
        fuzzyCompare(PanelLogic.memUsedRatio(host("a", 0, 1, 8)), 0.75, 1e-9)
        compare(PanelLogic.memUsedRatio({ memTotal: 0 }), 0)
    }
    function test_orderedHosts_is_stable() {
        var hosts = [host("off", 0, 4, 8, false), host("b", 9, 4, 8), host("nolaunch", 0, 4, 8, true, false), host("a", 0.1, 4, 8)]
        compare(PanelLogic.orderedHosts(hosts).map(function (h) { return h.endpointId }), ["b", "a", "off", "nolaunch"])
    }
    function test_rank_least_loaded() {
        // Per-CPU load decides, not the raw load: 6.0 on 32 CPUs is lighter than 1.0 on 2.
        var hosts = [host("small", 1.0, 2, 8), host("big", 6.0, 32, 8), host("off", 0, 4, 8, false), host("mid", 1.0, 4, 8)]
        var rank = PanelLogic.rankHosts(hosts, [])
        compare(rank, ["big", "mid", "small"])
        compare(PanelLogic.leastLoadedId(rank), "big")
        compare(PanelLogic.leastLoadedId(["only"]), "")     // no badge without a choice
        compare(PanelLogic.leastLoadedId([]), "")
        compare(PanelLogic.bestHost(rank, ["small", "mid"]), "mid")
        compare(PanelLogic.bestHost(rank, ["off"]), "")
    }
    function test_rank_tie_prefers_free_memory() {
        compare(PanelLogic.rankHosts([host("a", 1, 4, 2), host("b", 1, 4, 9)], []), ["b", "a"])
    }
    function test_rank_hysteresis() {
        var a = host("a", 0.40, 4, 8), b = host("b", 0.48, 4, 8)      // ratios 0.10 and 0.12
        var rank = PanelLogic.rankHosts([a, b], [])
        compare(rank, ["a", "b"])
        a.load1 = 0.56                                                  // 0.14 vs 0.12: within the margin, no flip
        compare(PanelLogic.rankHosts([a, b], rank), ["a", "b"])
        a.load1 = 1.2                                                   // 0.30 vs 0.12: clearly worse now
        compare(PanelLogic.rankHosts([a, b], rank), ["b", "a"])
        // Hosts that went away drop out, new ones are inserted by load.
        var c = host("c", 0.0, 8, 8)
        compare(PanelLogic.rankHosts([b, c], ["a", "b"]), ["c", "b"])
        b.online = false
        compare(PanelLogic.rankHosts([a, b, c], ["b", "a"]), ["c", "a"])
    }

    function test_cycle() {
        compare(PanelLogic.cycle(["a", "b", "c"], "a", 1), "b")
        compare(PanelLogic.cycle(["a", "b", "c"], "c", 1), "a")
        compare(PanelLogic.cycle(["a", "b", "c"], "a", -1), "c")
        compare(PanelLogic.cycle(["a", "b", "c"], "zz", 1), "a")
        compare(PanelLogic.cycle(["a", "b", "c"], "zz", -1), "c")
        compare(PanelLogic.cycle([], "a", 1), "")
    }
    function test_mostRecent() {
        compare(PanelLogic.mostRecent([{ id: "a", z: 1 }, { id: "b", z: 5 }, { id: "c", z: 3 }]), "b")
        compare(PanelLogic.mostRecent([{ id: "a", z: 1 }, { id: "b", z: 5, minimised: true }]), "a")
        compare(PanelLogic.mostRecent([{ id: "a", z: 1, minimised: true }, { id: "b", z: 5, minimised: true }]), "b")
        compare(PanelLogic.mostRecent([]), "")
    }
    function test_modelRows() {
        compare(PanelLogic.modelRows(null), [])
        compare(PanelLogic.modelRows([{ id: 1 }]).length, 1)
        var m = { count: 2, get: function (i) { return { id: "r" + i } } }
        compare(PanelLogic.modelRows(m).map(function (r) { return r.id }), ["r0", "r1"])
        compare(PanelLogic.modelRows({ toList: function () { return [{ id: "x" }] } })[0].id, "x")
    }
    function test_taskLayout() {
        var run = [true, true, false, true]
        // Plenty of room: full-width labels.
        var p = PanelLogic.taskLayout(run, 1000, 44, 188, 96, 2, 38)
        compare(p.labelW, 188); compare(p.visible, 4); compare(p.overflow, false)
        // Tighter: labels shrink evenly. (500 - 44 - 6) / 3 = 150
        p = PanelLogic.taskLayout(run, 500, 44, 188, 96, 2, 38)
        compare(p.labelW, 150); compare(p.visible, 4)
        // Below the minimum label width everything becomes icon-only.
        p = PanelLogic.taskLayout(run, 300, 44, 188, 96, 2, 38)
        compare(p.labelW, 0); compare(p.visible, 4); compare(p.overflow, false)
        // Not even the icons fit: overflow. (150 - 38) / 46 = 2
        p = PanelLogic.taskLayout(run, 150, 44, 188, 96, 2, 38)
        compare(p.labelW, 0); compare(p.visible, 2); compare(p.overflow, true)
        p = PanelLogic.taskLayout([], 150, 44, 188, 96, 2, 38)
        compare(p.visible, 0); compare(p.overflow, false)
        p = PanelLogic.taskLayout(run, 10, 44, 188, 96, 2, 38)
        compare(p.visible, 0); compare(p.overflow, true)
    }
    function test_dropIndex_and_moved() {
        var w = [100, 100, 100, 100]
        compare(PanelLogic.dropIndex(w, 0, 0, 0), 0)
        compare(PanelLogic.dropIndex(w, 0, 0, 120), 1)      // centre 170 is past the middle of the next slot
        compare(PanelLogic.dropIndex(w, 0, 0, 300), 3)
        compare(PanelLogic.dropIndex(w, 0, 3, 0), 0)
        compare(PanelLogic.dropIndex(w, 0, 2, 190), 2)
        compare(PanelLogic.moved(["a", "b", "c", "d"], 0, 2), ["b", "c", "a", "d"])
        compare(PanelLogic.moved(["a", "b", "c", "d"], 3, 0), ["d", "a", "b", "c"])
        compare(PanelLogic.moved(["a"], 5, 0), ["a"])
    }
    function test_monthGrid() {
        var today = new Date(2026, 11, 5)
        var g = PanelLogic.monthGrid(2026, 11, 1, today)      // December 2026, weeks start on Monday
        compare(g.length, 42)
        compare(g[0].day, 30); compare(g[0].month, 10); compare(g[0].inMonth, false)   // Mon 30 Nov
        compare(g[1].day, 1); compare(g[1].inMonth, true)                               // Tue 1 Dec
        compare(g[5].day, 5); compare(g[5].today, true); compare(g[5].weekend, true)    // Sat 5 Dec
        compare(g.filter(function (c) { return c.today }).length, 1)
        compare(g.filter(function (c) { return c.inMonth }).length, 31)
        var s = PanelLogic.monthGrid(2026, 11, 0, today)      // weeks start on Sunday
        compare(s[0].day, 29); compare(s[2].day, 1)
        compare(PanelLogic.weekdayNames(1), ["Mo", "Tu", "We", "Th", "Fr", "Sa", "Su"])
        compare(PanelLogic.weekdayNames(0)[0], "Su")
    }
    function test_isoWeek() {
        compare(PanelLogic.isoWeek(2026, 11, 5), 49)
        compare(PanelLogic.isoWeek(2026, 0, 1), 1)
        compare(PanelLogic.isoWeek(2027, 0, 1), 53)       // Friday 1 Jan 2027 belongs to week 53 of 2026
        compare(PanelLogic.isoWeek(2024, 11, 30), 1)
    }
}
