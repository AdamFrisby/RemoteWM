import QtQuick

// Resolves the `desktop` context property (DesktopController). Components declare `property var desktop` so the
// object can be injected; that property would shadow the context property inside the component itself, so the
// default is read here, where nothing shadows it.
QtObject {
    readonly property var value: typeof desktop !== "undefined" ? desktop : null
}
