import QtQuick
import QtTest
import RemoteWM.Shell

TestCase {
    name: "PanelFormat"
    readonly property real gib: 1073741824

    function test_bytes_data() {
        return [
            { n: 0, s: "0 B" }, { n: 512, s: "512 B" }, { n: 1024, s: "1 KB" }, { n: 1536, s: "2 KB" },
            { n: 5 * 1048576, s: "5 MB" }, { n: 5.2 * gib, s: "5.2 GB" }, { n: 16 * gib, s: "16 GB" },
            { n: 21.34 * gib, s: "21.3 GB" }, { n: 128 * gib, s: "128 GB" }, { n: 1023.99 * 1048576, s: "1 GB" },
            { n: 2.5 * 1024 * gib, s: "2.5 TB" }, { n: -1, s: "–" }, { n: NaN, s: "–" }
        ]
    }
    function test_bytes(d) { compare(PanelFormat.bytes(d.n), d.s) }
    function test_freeMemory() {
        compare(PanelFormat.freeMemory(5.2 * gib), "5.2 GB free")
        compare(PanelFormat.freeMemory(900 * 1048576), "900 MB free")
    }
    function test_memoryUsage() {
        compare(PanelFormat.memoryUsage(16 * gib, 5.2 * gib), "10.8 / 16 GB")
        compare(PanelFormat.memoryUsage(64 * gib, 12.4 * gib), "51.6 / 64 GB")
        compare(PanelFormat.memoryUsage(8 * gib, 8 * gib), "0 / 8 GB")
        compare(PanelFormat.memoryUsage(0, 0), "–")
    }
    function test_load() {
        compare(PanelFormat.load(0), "0.00")
        compare(PanelFormat.load(0.416), "0.42")
        compare(PanelFormat.load(9.994), "9.99")
        compare(PanelFormat.load(12.34), "12.3")
        compare(PanelFormat.load(128.4), "128")
        compare(PanelFormat.load(undefined), "–")
    }
    function test_percent_cpus_count() {
        compare(PanelFormat.percent(0.374), "37%")
        compare(PanelFormat.percent(1.2), "120%")
        compare(PanelFormat.cpus(1), "1 CPU")
        compare(PanelFormat.cpus(16), "16 CPUs")
        compare(PanelFormat.count(1, "window"), "1 window")
        compare(PanelFormat.count(3, "window"), "3 windows")
    }
    function test_uptime() {
        compare(PanelFormat.uptime(42), "42 s")
        compare(PanelFormat.uptime(18 * 60), "18 min")
        compare(PanelFormat.uptime(5 * 3600 + 6 * 60), "5 h 6 min")
        compare(PanelFormat.uptime(3 * 86400 + 4 * 3600), "3 d 4 h")
        compare(PanelFormat.uptime(-5), "–")
    }
    function test_clock() {
        var d = new Date(2026, 11, 5, 9, 7)
        compare(PanelFormat.time(d), "09:07")
        compare(PanelFormat.shortDate(d), "Sat 5 Dec")
        compare(PanelFormat.longDate(d), "Saturday, 5 December 2026")
        compare(PanelFormat.monthTitle(2027, 0), "January 2027")
        compare(PanelFormat.initial("  atlas"), "A")
        compare(PanelFormat.initial(""), "?")
    }
}
