pragma Singleton
import QtQuick

// Text formatting for the desktop-mode panel (task bar, launcher). Pure functions, no state.
QtObject {
    // 1024-based, labelled the way task managers do ("GB"). One decimal below 100 GB/TB, none for smaller units.
    function bytes(n) {
        n = Number(n)
        if (!isFinite(n) || n < 0) return "–"
        var units = ["B", "KB", "MB", "GB", "TB", "PB"], u = 0
        while (n >= 1024 && u < units.length - 1) { n /= 1024; ++u }
        var decimals = u >= 3 && n < 100 ? 1 : 0
        // Rounding can carry into the next unit (1023.97 MB -> "1 GB").
        if (Number(n.toFixed(decimals)) >= 1024 && u < units.length - 1) { n /= 1024; ++u; decimals = u >= 3 ? 1 : 0 }
        var s = n.toFixed(decimals)
        if (s.slice(-2) === ".0") s = s.slice(0, -2)
        return s + " " + units[u]
    }
    function freeMemory(n) { return bytes(n) + " free" }
    // "10.8 / 16 GB" style usage; both numbers in the unit of the total.
    function memoryUsage(total, available) {
        total = Number(total); available = Number(available)
        if (!isFinite(total) || total <= 0) return "–"
        var units = ["B", "KB", "MB", "GB", "TB", "PB"], u = 0, t = total
        while (t >= 1024 && u < units.length - 1) { t /= 1024; ++u }
        var used = Math.max(0, total - (isFinite(available) ? available : 0)) / Math.pow(1024, u)
        function f(v) { var s = v.toFixed(u >= 3 && v < 100 ? 1 : 0); return s.slice(-2) === ".0" ? s.slice(0, -2) : s }
        return f(used) + " / " + f(t) + " " + units[u]
    }
    // Load average: always the same width class ("0.42", "12.3", "128") so a ticking value does not jitter.
    function load(x) {
        x = Number(x)
        if (!isFinite(x) || x < 0) return "–"
        return x < 10 ? x.toFixed(2) : x < 100 ? x.toFixed(1) : String(Math.round(x))
    }
    function percent(ratio) {
        ratio = Number(ratio)
        if (!isFinite(ratio)) return "–"
        return Math.round(Math.max(0, ratio) * 100) + "%"
    }
    function cpus(n) { n = Number(n) || 0; return n === 1 ? "1 CPU" : n + " CPUs" }
    function uptime(sec) {
        sec = Math.floor(Number(sec))
        if (!isFinite(sec) || sec < 0) return "–"
        var d = Math.floor(sec / 86400), h = Math.floor((sec % 86400) / 3600), m = Math.floor((sec % 3600) / 60)
        if (d > 0) return d + " d " + h + " h"
        if (h > 0) return h + " h " + m + " min"
        if (m > 0) return m + " min"
        return sec + " s"
    }
    function count(n, singular, plural) { return n + " " + (n === 1 ? singular : (plural || singular + "s")) }
    function initial(name) {
        name = String(name || "").trim()
        return name.length ? name.charAt(0).toUpperCase() : "?"
    }
    function time(d) { return Qt.formatTime(d, "HH:mm") }
    function shortDate(d) { return Qt.formatDate(d, "ddd d MMM") }
    function longDate(d) { return Qt.formatDate(d, "dddd, d MMMM yyyy") }
    function monthTitle(year, month) { return Qt.formatDate(new Date(year, month, 1), "MMMM yyyy") }
}
