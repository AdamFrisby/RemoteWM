import QtQuick
import QtQml.Models

// Seamless application windows: one local top-level window per remote window, shared by all displays and
// removed while shielded. Created once by the window manager. Popups (menus, tooltips) that have their own
// surface are borderless children placed relative to the local window of their parent, which they find here.
QtObject {
    id: host
    property var registry: ({})       // remoteWindow row id -> its local SeamlessWindow
    property int rev: 0
    function register(id, win) { registry[id] = win; rev++ }
    function unregister(id, win) { if (registry[id] === win) { delete registry[id]; rev++ } }
    function windowFor(id) { return rev >= 0 && id ? (registry[id] || null) : null }
    property Instantiator windows: Instantiator {
        model: shell.seamless && !backend.shielded ? backend.remoteWindows : null
        delegate: SeamlessWindow { seamlessHost: host }
    }
}
