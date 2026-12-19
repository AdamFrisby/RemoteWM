pragma Singleton
import QtQuick

// Shared shell chrome. Host identity colours and remote pixels stay independent.
QtObject {
    property bool light: false
    property string accent: "amber"
    property var chromeColours: ({})
    // Keep the selected hue within the current scheme's surface range for readable controls.
    function chrome(area: string, fallback: color): color {
        if (highContrast || !chromeColours[area]) return fallback
        return surfaceTint(chromeColours[area])
    }
    function surfaceTint(c: color): color {
        const level = light ? 0.87 + 0.12 * c.hslLightness : 0.045 + 0.135 * c.hslLightness
        return Qt.hsla(Math.max(0, c.hslHue), Math.min(0.82, c.hslSaturation), level, 1)
    }
    readonly property SystemPalette systemColours: SystemPalette {}
    // Endpoint colours are chosen independently of this palette. Use the higher-contrast foreground.
    function linear(channel) {
        return channel <= 0.04045 ? channel / 12.92 : Math.pow((channel + 0.055) / 1.055, 2.4)
    }
    function inkOn(background: color): color {
        const luminance = 0.2126 * linear(background.r) + 0.7152 * linear(background.g) + 0.0722 * linear(background.b)
        return luminance > 0.179 ? "#000000" : "#FFFFFF"
    }
    function accentColour(name) {
        switch (name) {
        case "blue": return light ? "#124E99" : "#84C3FF"
        case "teal": return light ? "#006052" : "#62DBC4"
        case "violet": return light ? "#613392" : "#CEACFF"
        case "system": {
            // Preserve the system hue but keep the accent legible on shell surfaces.
            const highlight = systemColours.highlight
            return Qt.hsla(Math.max(0, highlight.hslHue), highlight.hslSaturation, light ? 0.26 : 0.78, 1)
        }
        default: return light ? "#824600" : "#F5B83D"
        }
    }
    // Accessibility options (§36), written by the shell from its settings.
    property bool highContrast: false     // focus markers and text no longer depend on host colour or low contrast
    property bool reducedMotion: false    // no geometry animation, no flash; state changes are instant
    property real textScale: 1.0
    property bool largeTargetOverlay: false
    readonly property bool motion: !reducedMotion
    readonly property color focusMarker: highContrast ? (light ? "#000000" : "#FFFFFF") : local
    readonly property color focusMarkerInk: light ? "#FFFFFF" : "#000000"

    // Surfaces
    readonly property color bg: light ? "#E6EBF2" : "#07090D"
    readonly property color surface0: light ? "#F5F7FA" : "#0D1016"
    readonly property color surface1: light ? "#FFFFFF" : "#131722"
    readonly property color surface2: light ? "#EBF0F6" : "#1A2030"
    readonly property color surface3: light ? "#DCE4F0" : "#232B3D"
    readonly property color line: light ? (highContrast ? "#536580" : "#C2CDDC") : (highContrast ? "#8C98B3" : "#2A3245")
    readonly property color lineStrong: light ? (highContrast ? "#24324A" : "#99A9BE") : (highContrast ? "#C9D2E6" : "#3B4660")
    readonly property color scrim: light ? "#800A1628" : "#C8050709"
    // Text
    readonly property color text: light ? "#16243A" : "#E8ECF4"
    readonly property color textDim: light ? (highContrast ? "#1C293F" : "#41516B") : (highContrast ? "#D5DBE8" : "#9AA5BA")
    readonly property color textFaint: light ? (highContrast ? "#2D394A" : "#55657C") : (highContrast ? "#B4BDCF" : "#657089")
    readonly property color textOnAccent: light ? "#FFFFFF" : "#10131A"
    // Semantic colours stay independent of the accent selection.
    readonly property color local: accentColour(accent)
    readonly property color live: light ? "#006747" : "#42D9A0"
    readonly property color warn: light ? "#844600" : "#F5B83D"
    readonly property color danger: light ? "#AB1838" : "#FF6170"
    readonly property color idle: light ? "#475770" : "#7C89A6"
    readonly property color info: light ? "#124E99" : "#6FB3FF"
    readonly property color protectedZone: light ? "#A93206" : "#FF8A5C"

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
    readonly property int fXs: Math.round(10 * textScale)
    readonly property int fSm: Math.round(11 * textScale)
    readonly property int fMd: Math.round(13 * textScale)
    readonly property int fLg: Math.round(16 * textScale)
    readonly property int fXl: Math.round(22 * textScale)
    readonly property int fXxl: Math.round(34 * textScale)

    readonly property int animFast: reducedMotion ? 0 : 110
    readonly property int animMed: reducedMotion ? 0 : 180

    function stateColor(state) {
        switch (state) {
        case "Live": return live
        case "Background": case "Output paused": return info
        case "Waking": case "Probing": case "Authenticating": case "Connecting": case "Reconnecting": case "Authentication required": case "Identity not trusted": return warn
        case "Starting": case "Stale": case "Suspended": case "Permission required": case "Unbound": case "Needs confirmation": return warn   // projection lifecycle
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
