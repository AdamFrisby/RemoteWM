import QtQuick
import QtQml.Models

// Seamless application windows: one local top-level window per remote window, shared by all displays and
// removed while shielded. Created once by the window manager.
QtObject {
    id: host
    property Instantiator windows: Instantiator {
        model: shell.seamless && !backend.shielded ? backend.remoteWindows : null
        delegate: SeamlessWindow {}
    }
}
