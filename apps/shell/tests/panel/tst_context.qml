import QtQuick
import QtTest
import RemoteWM.Shell

// The components default to the `desktop` context property (set by panel_test_main.cpp here, by remotewm-shell in the
// application) and an injected object replaces it.
Item {
    id: root
    width: 1200; height: 600
    Component { id: barComponent; Taskbar { width: parent.width; liveClock: false } }
    Component { id: menuComponent; StartMenu { anchors.fill: parent } }
    Component { id: mockComponent; MockDesktop {} }

    PanelTestCase {
        name: "PanelContext"
        when: windowShown

        function test_context_property_is_the_default() {
            compare(PanelContext.value.contextMarker, "from-context")
            var bar = createTemporaryObject(barComponent, root)
            verify(bar.desktop !== null)
            compare(bar.desktop.contextMarker, "from-context")
            compare(bar.height, 58)                     // settings of the context object
            compare(bar.position, "top")
            verify(!bar.showHostLabels)
            compare(find(bar, "pager").desktops.length, 1)
            var menu = createTemporaryObject(menuComponent, root)
            compare(menu.desktop.contextMarker, "from-context")
            compare(menu.position, "top")
            compare(menu.barH, 58)
        }
        function test_injected_object_wins() {
            var mock = createTemporaryObject(mockComponent, root)
            var bar = createTemporaryObject(barComponent, root, { desktop: mock })
            compare(bar.desktop, mock)
            compare(bar.height, 44)
            compare(bar.position, "bottom")
            var menu = createTemporaryObject(menuComponent, root, { desktop: mock })
            compare(menu.desktop, mock)
            compare(menu.hosts.length, 5)
            // Bound later, as a Loader's onLoaded or a Binding would.
            var late = createTemporaryObject(barComponent, root)
            compare(late.height, 58)
            late.desktop = mock
            compare(late.height, 44)
            compare(find(late, "pager").desktops.length, 3)
        }
    }
}
