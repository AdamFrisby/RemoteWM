import QtQuick

// Stand-in for the C++ DesktopController (`desktop` context property) with the API the panel is written against.
// Every call is recorded in `calls`; a few calls also update the mock state so the views can be exercised live.
QtObject {
    id: mock
    property string peekId: ""
    property string iconBase: ""                 // e.g. "image://mockicon/" in the gallery; "" = no icons
    property var calls: []
    function record(name, args) { calls.push({ name: name, args: args }) }
    function clearCalls() { calls = [] }
    function callsNamed(name) { return calls.filter(function (c) { return c.name === name }) }
    function lastCall() { return calls.length ? calls[calls.length - 1] : null }
    function icon(appId) { return iconBase === "" ? "" : iconBase + appId }

    readonly property string cAtlas: "#4FA3FF"
    readonly property string cForge: "#B58CFF"
    readonly property string cPixel: "#3DD6B0"
    readonly property string cVault: "#FF8A5C"
    readonly property string cKiosk: "#E6C84F"
    readonly property real gib: 1073741824

    signal launcherRequested()
    signal appsChanged(string endpointId)

    property var settings: ({ taskbarPosition: "bottom", taskbarHeight: 44, groupTaskbar: true, showHostLabels: true })
    function setSetting(key, value) {
        record("setSetting", [key, value])
        var s = {}
        for (var k in settings) s[k] = settings[k]
        s[key] = value
        settings = s
    }

    // ---- Hosts ----
    property var hosts: [
        { endpointId: "atlas", endpointName: "atlas", hostColor: cAtlas, hostname: "atlas.lan", load1: 0.42, load5: 0.30, load15: 0.25, cpus: 16, cpuPct: 7.5,
          memTotal: 32 * gib, memAvailable: 21.3 * gib, swapTotal: 8 * gib, swapFree: 8 * gib, uptimeS: 273600, windows: 4, online: true, canLaunch: true,
          clients: [{ id: "c1", name: "laptop", color: "#F5B83D", input: true, self: true }, { id: "c2", name: "home-desktop", color: "#FF6FB5", input: true, self: false }] },
        { endpointId: "forge", endpointName: "forge", hostColor: cForge, hostname: "forge.build.example", load1: 26.8, load5: 22.1, load15: 14.9, cpus: 32, cpuPct: 81,
          memTotal: 64 * gib, memAvailable: 12.4 * gib, swapTotal: 16 * gib, swapFree: 11.2 * gib, uptimeS: 3888000, windows: 5, online: true, canLaunch: true,
          clients: [{ id: "c1", name: "laptop", color: "#F5B83D", input: true, self: true }] },
        { endpointId: "vault", endpointName: "vault", hostColor: cVault, hostname: "vault.lan", load1: 0, load5: 0, load15: 0, cpus: 4, cpuPct: 0,
          memTotal: 8 * gib, memAvailable: 0, swapTotal: 0, swapFree: 0, uptimeS: 0, windows: 0, online: false, canLaunch: false, clients: [] },
        { endpointId: "pixel", endpointName: "pixel", hostColor: cPixel, hostname: "pixel.studio.example", load1: 0.35, load5: 0.5, load15: 0.61, cpus: 8, cpuPct: 4,
          memTotal: 16 * gib, memAvailable: 5.2 * gib, swapTotal: 4 * gib, swapFree: 3.1 * gib, uptimeS: 18360, windows: 1, online: true, canLaunch: true,
          clients: [{ id: "c1", name: "laptop", color: "#F5B83D", input: true, self: true }] },
        { endpointId: "kiosk", endpointName: "kiosk", hostColor: cKiosk, hostname: "kiosk-2", load1: 0.08, load5: 0.05, load15: 0.01, cpus: 2, cpuPct: 1,
          memTotal: 4 * gib, memAvailable: 2.9 * gib, swapTotal: 0, swapFree: 0, uptimeS: 950000, windows: 0, online: true, canLaunch: false,
          reason: "Agent too old to launch applications", clients: [] }
    ]
    function setHost(endpointId, patch) {
        hosts = hosts.map(function (h) {
            if (h.endpointId !== endpointId) return h
            var c = {}
            for (var k in h) c[k] = h[k]
            for (var p in patch) c[p] = patch[p]
            return c
        })
    }
    function presence(endpointId) {
        for (var i = 0; i < hosts.length; ++i) if (hosts[i].endpointId === endpointId) return hosts[i].clients || []
        return []
    }

    // ---- Application catalogues ----
    readonly property var pool: ({
        "firefox.desktop": ["Firefox", "Web Browser", "Browse the World Wide Web", ["Network", "WebBrowser"]],
        "org.kde.konsole.desktop": ["Konsole", "Terminal", "Command line access", ["System", "TerminalEmulator"]],
        "code.desktop": ["Visual Studio Code", "Text Editor", "Code editing. Redefined.", ["Development", "IDE"]],
        "org.kde.dolphin.desktop": ["Dolphin", "File Manager", "Manage your files", ["System", "FileManager"]],
        "gimp.desktop": ["GNU Image Manipulation Program", "Image Editor", "Create images and edit photographs", ["Graphics"]],
        "thunderbird.desktop": ["Thunderbird", "Mail Client", "Send and receive mail", ["Network", "Email"]],
        "libreoffice-writer.desktop": ["LibreOffice Writer", "Word Processor", "Create and edit text documents", ["Office"]],
        "libreoffice-calc.desktop": ["LibreOffice Calc", "Spreadsheet", "Perform calculations and analyse information", ["Office"]],
        "org.kde.kate.desktop": ["Kate", "Advanced Text Editor", "", ["Utility", "TextEditor"]],
        "vlc.desktop": ["VLC media player", "Media Player", "Read, capture, broadcast your multimedia streams", ["AudioVideo"]],
        "org.inkscape.Inkscape.desktop": ["Inkscape", "Vector Graphics Editor", "Create and edit Scalable Vector Graphics images", ["Graphics"]],
        "blender.desktop": ["Blender", "3D Modeler", "3D modeling, animation, rendering and post-production", ["Graphics"]],
        "qtcreator.desktop": ["Qt Creator", "IDE", "Provides a cross-platform, complete integrated development environment", ["Development"]],
        "org.kde.okular.desktop": ["Okular", "Document Viewer", "", ["Office", "Viewer"]],
        "systemsettings.desktop": ["System Settings", "", "Configuration tools for your computer", ["Settings"]],
        "org.kde.plasma-systemmonitor.desktop": ["System Monitor", "", "Monitor system sensors, process information and other system resources", ["System"]],
        "org.kde.kcalc.desktop": ["KCalc", "Scientific Calculator", "", ["Utility"]],
        "org.kde.spectacle.desktop": ["Spectacle", "Screenshot Capture Utility", "", ["Utility"]],
        "wireshark.desktop": ["Wireshark", "Network Analyzer", "Capture and analyse network traffic", ["Network"]],
        "virt-manager.desktop": ["Virtual Machine Manager", "", "Manage virtual machines", ["System"]],
        "obs.desktop": ["OBS Studio", "Streaming/Recording Software", "", ["AudioVideo"]],
        "audacity.desktop": ["Audacity", "Sound Editor", "Record and edit audio files", ["AudioVideo"]],
        "krita.desktop": ["Krita", "Digital Painting", "", ["Graphics"]],
        "steam.desktop": ["Steam", "", "Application for managing and playing games", ["Game"]],
        "org.kde.kdenlive.desktop": ["Kdenlive", "Video Editor", "", ["AudioVideo"]],
        "ghidra.desktop": ["Ghidra", "", "Software reverse engineering suite", ["Development"]],
        "git-cola.desktop": ["Git Cola", "Git GUI", "", ["Development"]],
        "chromium.desktop": ["Chromium", "Web Browser", "Access the Internet", ["Network"]],
        "element.desktop": ["Element", "Matrix Client", "", ["Network"]],
        "jupyterlab.desktop": ["JupyterLab", "Notebook", "", ["Development", "Science"]],
        "meld.desktop": ["Meld", "Diff Viewer", "Compare and merge your files", ["Development"]],
        "filezilla.desktop": ["FileZilla", "FTP Client", "Download and upload files via FTP, FTPS and SFTP", ["Network"]],
        "keepassxc.desktop": ["KeePassXC", "Password Manager", "", ["Utility"]],
        "org.kde.gwenview.desktop": ["Gwenview", "Image Viewer", "", ["Graphics"]],
        "gparted.desktop": ["GParted", "Partition Editor", "Create, reorganise and delete partitions", ["System"]],
        "org.kde.kmines.desktop": ["KMines", "Minesweeper-like Game", "", ["Game"]],
        "octave.desktop": ["GNU Octave", "Scientific Computing", "", ["Education", "Science"]]
    })
    readonly property var installed: ({
        "atlas": ["firefox.desktop", "org.kde.konsole.desktop", "code.desktop", "org.kde.dolphin.desktop", "gimp.desktop", "thunderbird.desktop",
                  "libreoffice-writer.desktop", "libreoffice-calc.desktop", "org.kde.kate.desktop", "vlc.desktop", "org.inkscape.Inkscape.desktop",
                  "org.kde.okular.desktop", "systemsettings.desktop", "org.kde.plasma-systemmonitor.desktop", "org.kde.kcalc.desktop",
                  "org.kde.spectacle.desktop", "wireshark.desktop", "element.desktop", "meld.desktop", "filezilla.desktop", "keepassxc.desktop",
                  "org.kde.gwenview.desktop", "gparted.desktop", "chromium.desktop", "octave.desktop", "qtcreator.desktop"],
        "forge": ["firefox.desktop", "org.kde.konsole.desktop", "code.desktop", "org.kde.dolphin.desktop", "org.kde.kate.desktop", "qtcreator.desktop",
                  "ghidra.desktop", "git-cola.desktop", "meld.desktop", "jupyterlab.desktop", "wireshark.desktop", "virt-manager.desktop",
                  "systemsettings.desktop", "org.kde.plasma-systemmonitor.desktop", "org.kde.okular.desktop", "octave.desktop", "chromium.desktop"],
        "pixel": ["firefox.desktop", "org.kde.konsole.desktop", "org.kde.dolphin.desktop", "gimp.desktop", "org.inkscape.Inkscape.desktop", "blender.desktop",
                  "krita.desktop", "vlc.desktop", "obs.desktop", "audacity.desktop", "org.kde.kdenlive.desktop", "org.kde.gwenview.desktop",
                  "libreoffice-writer.desktop", "libreoffice-calc.desktop", "steam.desktop", "org.kde.kmines.desktop", "org.kde.spectacle.desktop",
                  "org.kde.kcalc.desktop", "systemsettings.desktop", "thunderbird.desktop"],
        "vault": ["firefox.desktop", "org.kde.konsole.desktop"],
        "kiosk": ["firefox.desktop", "vlc.desktop"]
    })
    function apps(endpointId) {
        var ids = installed[endpointId] || []
        return ids.map(function (id) {
            var p = pool[id]
            return { id: id, name: p[0], generic: p[1], comment: p[2], categories: p[3], iconUrl: mock.icon(id) }
        })
    }
    property var recentApps: [
        { endpointId: "forge", appId: "qtcreator.desktop", name: "Qt Creator", iconUrl: icon("qtcreator.desktop") },
        { endpointId: "atlas", appId: "org.kde.okular.desktop", name: "Okular", iconUrl: icon("org.kde.okular.desktop") },
        { endpointId: "pixel", appId: "krita.desktop", name: "Krita", iconUrl: icon("krita.desktop") },
        { endpointId: "atlas", appId: "keepassxc.desktop", name: "KeePassXC", iconUrl: icon("keepassxc.desktop") }
    ]

    // ---- Windows ----
    readonly property QtObject windows: QtObject {
        property var rows: []
        readonly property int count: rows.length
        function get(i) { return i >= 0 && i < rows.length ? rows[i] : ({}) }
        signal dataChanged()
        signal rowsInserted()
        signal rowsRemoved()
        signal modelReset()
    }
    function win(id, ep, color, title, appKey, appId, desk, x, y, w, h, z, extra) {
        var r = { id: id, endpointId: ep, endpointName: ep, hostColor: color, title: title, appKey: appKey, iconUrl: icon(appId), desktop: desk,
                  minimised: false, maximised: false, active: false, urgent: false, focusedByOther: false, focusClientName: "", focusClientColor: "",
                  surfaceId: "s-" + id, x: x, y: y, w: w, h: h, z: z, sticky: false, alwaysOnTop: false }
        for (var k in (extra || {})) r[k] = extra[k]
        return r
    }
    function defaultWindows() {
        return [
            win("w1", "atlas", cAtlas, "RemoteWM — desktop mode ADR · Mozilla Firefox", "firefox", "firefox.desktop", 0, 80, 60, 1180, 760, 9, { active: true }),
            win("w2", "atlas", cAtlas, "Qt Quick input handling · Mozilla Firefox", "firefox", "firefox.desktop", 1, 240, 120, 1100, 700, 3),
            win("w3", "atlas", cAtlas, "adam@atlas: ~/Projects/RemoteWM", "konsole", "org.kde.konsole.desktop", 0, 1020, 420, 820, 520, 8),
            win("w4", "forge", cForge, "taskbar.qml — RemoteWM — Visual Studio Code", "code", "code.desktop", 0, 420, 180, 1240, 780, 7),
            win("w5", "forge", cForge, "desktop_controller.cpp — RemoteWM — Visual Studio Code", "code", "code.desktop", 1, 60, 60, 1300, 820, 5),
            win("w6", "forge", cForge, "CMakeLists.txt — remotewm-agent — Visual Studio Code", "code", "code.desktop", 2, 200, 100, 1200, 800, 2, { minimised: true }),
            win("w7", "forge", cForge, "ninja: build stopped — forge", "konsole", "org.kde.konsole.desktop", 1, 1380, 520, 500, 420, 4, { urgent: true }),
            win("w8", "pixel", cPixel, "release-notes.odt — LibreOffice Writer", "libreoffice-writer", "libreoffice-writer.desktop", 0, 300, 200, 900, 700, 1, { minimised: true }),
            win("w9", "forge", cForge, "build — Dolphin", "dolphin", "org.kde.dolphin.desktop", 2, 900, 240, 860, 560, 6, { focusedByOther: true, focusClientName: "home-desktop", focusClientColor: "#FF6FB5" })
        ]
    }
    function setWindows(rows) { windows.rows = rows; windows.modelReset() }
    function patchWindow(id, patch) {
        windows.rows = windows.rows.map(function (w) {
            if (w.id !== id) return w
            var c = {}
            for (var k in w) c[k] = w[k]
            for (var p in patch) c[p] = patch[p]
            return c
        })
        windows.dataChanged()
    }

    // ---- Task bar entries ----
    function entry(ep, color, appKey, appId, name, pinned, ids, extra) {
        var e = { key: ep + "|" + appKey, endpointId: ep, endpointName: ep, hostColor: color, appKey: appKey, appId: appId, name: name, iconUrl: icon(appId),
                  pinned: pinned, running: ids.length > 0, active: false, urgent: false, windowIds: ids }
        for (var k in (extra || {})) e[k] = extra[k]
        return e
    }
    function defaultEntries() {
        return [
            entry("atlas", cAtlas, "firefox", "firefox.desktop", "Firefox", true, ["w1", "w2"], { active: true }),
            entry("atlas", cAtlas, "konsole", "org.kde.konsole.desktop", "Konsole", true, ["w3"]),
            entry("forge", cForge, "code", "code.desktop", "Visual Studio Code", true, ["w4", "w5", "w6"]),
            entry("pixel", cPixel, "gimp", "gimp.desktop", "GNU Image Manipulation Program", true, []),
            entry("atlas", cAtlas, "thunderbird", "thunderbird.desktop", "Thunderbird", true, []),
            entry("forge", cForge, "konsole", "org.kde.konsole.desktop", "Konsole", false, ["w7"], { urgent: true }),
            entry("pixel", cPixel, "libreoffice-writer", "libreoffice-writer.desktop", "LibreOffice Writer", false, ["w8"]),
            entry("forge", cForge, "dolphin", "org.kde.dolphin.desktop", "Dolphin", false, ["w9"])
        ]
    }
    property var taskbarEntries: []
    function setActive(id) {
        windows.rows = windows.rows.map(function (w) {
            var c = {}
            for (var k in w) c[k] = w[k]
            c.active = w.id === id
            if (c.active) c.minimised = false
            return c
        })
        windows.dataChanged()
        taskbarEntries = taskbarEntries.map(function (e) {
            var c = {}
            for (var k in e) c[k] = e[k]
            c.active = e.windowIds.indexOf(id) >= 0
            return c
        })
    }

    property var desktops: [{ index: 0, name: "Main", windowCount: 4 }, { index: 1, name: "Build", windowCount: 3 }, { index: 2, name: "", windowCount: 2 }]
    property int currentDesktop: 0
    function switchDesktop(i) { record("switchDesktop", [i]); currentDesktop = i }
    function addDesktop() { record("addDesktop", []); desktops = desktops.concat([{ index: desktops.length, name: "", windowCount: 0 }]) }
    function removeDesktop(i) { record("removeDesktop", [i]) }
    function renameDesktop(i, name) { record("renameDesktop", [i, name]) }
    function setDesktopTiled(i, enabled) { record("setDesktopTiled", [i, enabled]) }
    function moveWindowToDesktop(id, i) { record("moveWindowToDesktop", [id, i]) }

    property bool followActivation: true
    function activate(id) { record("activate", [id]); if (followActivation) setActive(id) }
    function toggleMinimise(id) { record("toggleMinimise", [id]) }
    function minimise(id) { record("minimise", [id]) }
    function close(id) { record("close", [id]) }
    function toggleMaximise(id) { record("toggleMaximise", [id]) }
    function showDesktop() { record("showDesktop", []) }
    function showOverview() { record("showOverview", []) }
    function pin(endpointId, appId) { record("pin", [endpointId, appId]) }
    function unpin(endpointId, appId) { record("unpin", [endpointId, appId]) }
    function launch(endpointId, appId) { record("launch", [endpointId, appId]) }
    function reorderTaskbar(key, toIndex) {
        record("reorderTaskbar", [key, toIndex])
        var from = -1
        for (var i = 0; i < taskbarEntries.length; ++i) if (taskbarEntries[i].key === key) from = i
        if (from < 0) return
        var list = taskbarEntries.slice(), e = list.splice(from, 1)[0]
        list.splice(toIndex, 0, e)
        taskbarEntries = list
    }

    Component.onCompleted: { windows.rows = defaultWindows(); taskbarEntries = defaultEntries() }
}
