pragma Singleton
import QtQuick

// Design tokens for the shell's local chrome. Local UI is deliberately cool graphite with a single amber
// "local command" accent so it can never be confused with remote pixels or with a host colour.
QtObject {
    // Surfaces
    readonly property color bg: "#07090D"
    readonly property color surface0: "#0D1016"
    readonly property color surface1: "#131722"
    readonly property color surface2: "#1A2030"
    readonly property color surface3: "#232B3D"
    readonly property color line: "#2A3245"
    readonly property color lineStrong: "#3B4660"
    readonly property color scrim: "#C8050709"
    // Text
    readonly property color text: "#E8ECF4"
    readonly property color textDim: "#9AA5BA"
    readonly property color textFaint: "#657089"
    readonly property color textOnAccent: "#10131A"
    // Semantic
    readonly property color local: "#F5B83D"      // Leader / local command state
    readonly property color live: "#42D9A0"
    readonly property color warn: "#F5B83D"
    readonly property color danger: "#FF6170"
    readonly property color idle: "#7C89A6"
    readonly property color info: "#6FB3FF"
    readonly property color protectedZone: "#FF8A5C"

    // Spacing (4px grid)
    readonly property int s1: 4
    readonly property int s2: 8
    readonly property int s3: 12
    readonly property int s4: 16
    readonly property int s5: 24
    readonly property int s6: 32
    readonly property int gap: 6           // gutter between tiles
    readonly property int railH: 32
    readonly property int radius: 6
    readonly property int radiusLg: 10

    // Type scale
    readonly property string sans: "DejaVu Sans"
    readonly property string mono: "DejaVu Sans Mono"
    readonly property int fXs: 10
    readonly property int fSm: 11
    readonly property int fMd: 13
    readonly property int fLg: 16
    readonly property int fXl: 22
    readonly property int fXxl: 34

    readonly property int animFast: 110
    readonly property int animMed: 180

    function stateColor(state) {
        switch (state) {
        case "Live": return live
        case "Background": case "Output paused": return info
        case "Waking": case "Probing": case "Authenticating": case "Connecting": case "Reconnecting": case "Authentication required": case "Identity not trusted": return warn
        case "Identity changed": case "Error": return danger
        default: return idle   // Sleeping, Offline
        }
    }
    function osLabel(os) { return os === "windows" ? "WIN" : os === "macos" ? "macOS" : os === "linux" ? "LINUX" : "?" }
    function zoneLabel(zone) { return zone === "production" ? "PRODUCTION" : zone === "personal" ? "Personal" : zone === "work" ? "Work" : zone }
    function ageLabel(sec) {
        if (sec < 60) return sec + " s"
        if (sec < 3600) return Math.floor(sec / 60) + " min"
        return Math.floor(sec / 3600) + " h " + Math.floor((sec % 3600) / 60) + " min"
    }
    function alpha(c, a) { return Qt.rgba(c.r, c.g, c.b, a) }
}
