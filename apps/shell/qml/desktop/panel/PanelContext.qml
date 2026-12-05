pragma Singleton
import QtQuick

// The `desktop` context property (DesktopController), for components that take the object as an injectable
// `property var desktop`. Such a property shadows the context property inside the component — and inside
// everything instantiated from it — so the default is read here: a singleton lives directly under the engine's
// root context, where nothing shadows the name.
QtObject {
    readonly property var value: typeof desktop !== "undefined" ? desktop : null
}
