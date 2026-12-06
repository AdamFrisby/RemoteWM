import QtQuick
import QtTest
import RemoteWM.Shell

Item {
    id: root
    width: 1400; height: 800

    Component { id: mockComponent; MockDesktop {} }
    Component { id: menuComponent; StartMenu { anchors.fill: parent } }
    Component { id: spyComponent; SignalSpy {} }
    Item { id: elsewhere; objectName: "elsewhere"; width: 10; height: 10; activeFocusOnTab: true }

    PanelTestCase {
        name: "StartMenu"
        when: windowShown
        property var mock: null
        property var menu: null

        function init() {
            mock = createTemporaryObject(mockComponent, root)
            menu = createTemporaryObject(menuComponent, root, { desktop: mock })
            verify(menu !== null)
            mock.clearCalls()
        }
        function openMenu() {
            menu.show()
            tryCompare(need(root, "searchField"), "activeFocus", true)
            wait(40)                                           // let the positioners lay the new delegates out
        }
        function type(text) { for (var i = 0; i < text.length; ++i) keyClick(text.charAt(i)) }
        function lastSection() { return menu.sections[menu.sections.length - 1] }
        function indexOfApp(appId) {
            for (var i = 0; i < menu.flat.length; ++i) if (menu.flat[i].appId === appId) return i
            return -1
        }

        function test_opens_on_launcher_request_with_search_focused() {
            var opened = createTemporaryObject(spyComponent, root, { target: menu, signalName: "opened" })
            verify(!menu.open)
            verify(!menu.visible)
            mock.launcherRequested()
            verify(menu.open)
            compare(opened.count, 1)
            tryCompare(need(root, "searchField"), "activeFocus", true)
            verify(menu.flat.length > 0)
            mock.launcherRequested()                          // the start button toggles
            verify(!menu.open)
        }
        function test_every_launcher_request_toggles_once() {
            // desktop.launcherRequested is the only path (the desktop surface does not forward it): no debounce.
            mock.launcherRequested()
            verify(menu.open)
            mock.launcherRequested()
            verify(!menu.open)
            menu.toggle()
            verify(menu.open)
            menu.toggle()
            verify(!menu.open)
            menu.show(); menu.show()
            verify(menu.open)
            menu.close()
            verify(!menu.open)
        }
        function test_hosts_listed_launchable_first_with_reasons() {
            openMenu()
            compare(menu.hostList.map(function (h) { return h.endpointId }), ["atlas", "forge", "pixel", "vault", "kiosk"])
            var y = -1
            ;["atlas", "forge", "pixel", "vault", "kiosk"].forEach(function (id) {
                var row = need(root, "hostRow-" + id)
                verify(row.y > y, id + " is below the previous row"); y = row.y
            })
            verify(need(root, "hostRow-atlas").usable)
            verify(!need(root, "hostRow-vault").usable)
            verify(!need(root, "hostRow-kiosk").usable)
            verify(need(root, "hostRow-vault").Accessible.name.indexOf("unavailable: Offline") >= 0)
            verify(need(root, "hostRow-kiosk").Accessible.name.indexOf("Agent too old to launch applications") >= 0)
            verify(need(root, "hostRow-atlas").Accessible.name.indexOf("21.3 GB free") >= 0)
            // Disabled hosts cannot be chosen.
            click(need(root, "hostRow-vault"))
            compare(menu.selectedHost, "")
            click(need(root, "hostRow-kiosk"))
            compare(menu.selectedHost, "")
            click(need(root, "hostRow-forge"))
            compare(menu.selectedHost, "forge")
            click(need(root, "hostRow-all"))
            compare(menu.selectedHost, "")
        }
        function test_least_loaded_badge() {
            openMenu()
            compare(menu.rank, ["atlas", "pixel", "forge"])   // 0.42/16, 0.35/8, 26.8/32
            compare(menu.leastId, "atlas")
            verify(need(root, "leastBadge-atlas").visible)
            verify(!need(root, "leastBadge-pixel").visible)
            verify(!need(root, "leastBadge-forge").visible)
            verify(!need(root, "leastBadge-kiosk").visible)   // idle, but it cannot launch
            // A small wobble does not move the badge; a real change does.
            mock.setHost("atlas", { load1: 0.9 })             // 0.056 vs pixel 0.044
            compare(menu.leastId, "atlas")
            mock.setHost("atlas", { load1: 9.5 })
            compare(menu.leastId, "pixel")
            verify(need(root, "leastBadge-pixel").visible)
            verify(!need(root, "leastBadge-atlas").visible)
            // Only one launchable machine left: no suggestion to make.
            mock.setHost("atlas", { online: false }); mock.setHost("forge", { canLaunch: false })
            compare(menu.leastId, "")
            verify(!need(root, "leastBadge-pixel").visible)
        }
        function test_search_all_machines_launches_on_least_loaded() {
            openMenu()
            type("fire")
            compare(menu.query, "fire")
            verify(menu.listMode)
            // Firefox on the three launchable machines, least loaded first. ("fire" is also a scattered subsequence
            // of "LibreOffice Writer"; such weak matches are dropped next to a strong one.)
            compare(menu.flat.map(function (i) { return i.appId + "@" + i.endpointId }),
                    ["firefox.desktop@atlas", "firefox.desktop@pixel", "firefox.desktop@forge"])
            compare(menu.sel, 0)
            keyClick(Qt.Key_Return)
            compare(args(mock, "launch"), [["atlas", "firefox.desktop"]])
            verify(!menu.open)
        }
        function test_search_pick_another_result() {
            var launched = createTemporaryObject(spyComponent, root, { target: menu, signalName: "launched" })
            openMenu()
            type("fire")
            for (var i = 0; i < 12; ++i) keyClick(Qt.Key_Down)                    // clamps at the last row
            compare(menu.sel, menu.flat.length - 1)
            for (i = 0; i < 12; ++i) keyClick(Qt.Key_Up)
            compare(menu.sel, 0)
            keyClick(Qt.Key_Down); keyClick(Qt.Key_Down)
            compare(menu.sel, 2)
            keyClick(Qt.Key_Up)
            compare(menu.sel, 1)
            keyClick(Qt.Key_Enter)
            compare(args(mock, "launch"), [["pixel", "firefox.desktop"]])
            compare(launched.count, 1)
            compare(launched.signalArguments[0][0], "pixel")
        }
        function test_search_selected_machine_only() {
            openMenu()
            click(need(root, "hostRow-forge"))
            type("term")                                      // generic name of Konsole
            verify(menu.flat.length >= 1)
            verify(menu.flat.every(function (i) { return i.endpointId === "forge" }))
            compare(menu.flat[0].appId, "org.kde.konsole.desktop")
            keyClick(Qt.Key_Return)
            compare(args(mock, "launch"), [["forge", "org.kde.konsole.desktop"]])
            // An application that is not installed there is not offered there.
            openMenu()
            compare(menu.selectedHost, "forge")               // the machine choice is remembered
            type("krita")
            compare(menu.flat.length, 0)
            keyClick(Qt.Key_Return)
            compare(args(mock, "launch").length, 1)
            verify(menu.open)
        }
        function test_search_by_comment_and_fuzzy() {
            openMenu()
            type("reverse eng")                               // only in Ghidra's comment
            compare(menu.flat.length, 1)
            compare(menu.flat[0].appId, "ghidra.desktop")
            compare(menu.flat[0].endpointId, "forge")
            keyClick(Qt.Key_Escape)
            type("lowr")                                      // LibreOffice WRiter, fuzzy
            verify(menu.flat.length >= 2)
            compare(menu.flat[0].appId, "libreoffice-writer.desktop")
        }
        function test_tab_switches_machine() {
            openMenu()
            compare(menu.selectedHost, "")
            keyClick(Qt.Key_Tab); compare(menu.selectedHost, "atlas")
            keyClick(Qt.Key_Tab); compare(menu.selectedHost, "forge")
            keyClick(Qt.Key_Tab); compare(menu.selectedHost, "pixel")      // skips offline vault
            keyClick(Qt.Key_Tab); compare(menu.selectedHost, "")           // and launch-less kiosk
            keyClick(Qt.Key_Backtab); compare(menu.selectedHost, "pixel")
            keyClick(Qt.Key_Tab, Qt.ShiftModifier); compare(menu.selectedHost, "forge")
            verify(need(root, "searchField").activeFocus)
            verify(menu.open)
            // The query survives a machine switch and is re-run there.
            type("code")
            compare(menu.flat[0].endpointId, "forge")
            keyClick(Qt.Key_Tab)
            verify(menu.flat.every(function (i) { return i.endpointId === "pixel" }))
        }
        function test_browse_all_machines_merges_and_targets_least_loaded() {
            openMenu()
            compare(menu.sections.map(function (s) { return s.title }), ["Pinned", "Recent", "All applications"])
            var all = lastSection().items
            var ff = all.filter(function (i) { return i.appId === "firefox.desktop" })
            compare(ff.length, 1)
            compare(ff[0].hostIds.slice().sort(), ["atlas", "forge", "pixel"])
            compare(menu.targetOf(ff[0]), "atlas")
            var names = all.map(function (i) { return i.name.toLowerCase() })
            compare(names, names.slice().sort(function (a, b) { return a.localeCompare(b) }))   // alphabetical
            verify(all.every(function (i) { return i.hostIds.indexOf("vault") < 0 && i.hostIds.indexOf("kiosk") < 0 }))
            // Blender exists on pixel only.
            compare(menu.targetOf(all.filter(function (i) { return i.appId === "blender.desktop" })[0]), "pixel")
            // The target follows the load.
            mock.setHost("atlas", { load1: 15 })
            compare(menu.targetOf(ff[0]), "pixel")
            menu.sel = indexOfApp("blender.desktop")
            keyClick(Qt.Key_Return)
            compare(args(mock, "launch"), [["pixel", "blender.desktop"]])
        }
        function test_pinned_and_recent_sections_follow_the_machine() {
            openMenu()
            compare(menu.sections[0].items.map(function (i) { return i.appId + "@" + i.endpointId }),
                    ["firefox.desktop@atlas", "org.kde.konsole.desktop@atlas", "code.desktop@forge", "gimp.desktop@pixel", "thunderbird.desktop@atlas"])
            compare(menu.sections[1].items.map(function (i) { return i.appId + "@" + i.endpointId }),
                    ["qtcreator.desktop@forge", "org.kde.okular.desktop@atlas", "krita.desktop@pixel", "keepassxc.desktop@atlas"])
            click(need(root, "hostRow-pixel"))
            compare(menu.sections[0].items.map(function (i) { return i.appId }), ["gimp.desktop"])
            compare(menu.sections[1].items.map(function (i) { return i.appId }), ["krita.desktop"])
            verify(lastSection().items.every(function (i) { return i.endpointId === "pixel" }))
            compare(lastSection().items.length, mock.installed["pixel"].length)
        }
        function test_grid_keyboard_navigation() {
            openMenu()
            verify(!menu.listMode)
            verify(menu.cols >= 3)
            compare(menu.sel, 0)
            keyClick(Qt.Key_Right)
            compare(menu.sel, 1)
            keyClick(Qt.Key_Left); keyClick(Qt.Key_Left)
            compare(menu.sel, 0)
            keyClick(Qt.Key_Right)
            keyClick(Qt.Key_Down)                              // into the next visual row, same column
            compare(menu.sel, menu.rows[1][1])
            var expected = menu.flat[menu.sel]
            keyClick(Qt.Key_Down); keyClick(Qt.Key_Up)
            compare(menu.sel, menu.rows[1][1])
            keyClick(Qt.Key_End)
            compare(menu.sel, menu.flat.length - 1)
            var flick = need(root, "appList")
            tryVerify(function () { return flick.contentY > 0 })   // scrolled to keep the selection visible
            keyClick(Qt.Key_Home)
            compare(menu.sel, 0)
            tryCompare(flick, "contentY", 0)
            keyClick(Qt.Key_Right); keyClick(Qt.Key_Down)
            keyClick(Qt.Key_Return)
            compare(args(mock, "launch"), [[menu.targetOf(expected), expected.appId]])
        }
        function test_click_launches() {
            openMenu()
            click(need(root, "hostRow-pixel"))
            var i = indexOfApp("steam.desktop")
            verify(i >= 0)
            menu.sel = i
            var cell = need(root, "app-" + i)
            tryVerify(function () { var f = need(root, "appList"); var p = cell.mapToItem(f, 0, 0); return p.y >= 0 && p.y + cell.height <= f.height })
            click(cell)
            compare(args(mock, "launch"), [["pixel", "steam.desktop"]])
            verify(!menu.open)
        }
        function test_context_menu_pin_and_other_machine() {
            var ctx = need(root, "startContextMenu")
            openMenu()
            type("krita")
            mouseClick(need(root, "app-0"), 30, 20, Qt.RightButton)
            verify(ctx.open)
            verify(menu.open)                                   // the context menu does not count as focus loss
            verify(isEnabledAction(ctx, "Launch on pixel"))
            verify(menuTexts(ctx).indexOf("Launch on another machine") < 0)   // Krita is on pixel only
            runMenu(ctx, "Pin to task bar")
            compare(args(mock, "pin"), [["pixel", "krita.desktop"]])
            verify(!ctx.open)
            verify(menu.open)
            tryCompare(need(root, "searchField"), "activeFocus", true)

            keyClick(Qt.Key_Escape)
            type("firefox")
            keyClick(Qt.Key_Menu)                               // keyboard route, first result = Firefox on atlas
            verify(ctx.open)
            verify(menuTexts(ctx).indexOf("Unpin from task bar") >= 0)   // it is pinned on atlas
            verify(menuTexts(ctx).indexOf("Launch on another machine") >= 0)
            verify(isEnabledAction(ctx, "forge"))
            verify(isEnabledAction(ctx, "pixel"))
            verify(!isEnabledAction(ctx, "vault"))
            compare(menuItem(ctx, "vault").detail, "Offline")
            verify(!isEnabledAction(ctx, "kiosk"))
            runMenu(ctx, "forge")
            compare(args(mock, "launch"), [["forge", "firefox.desktop"]])
            verify(!menu.open)

            openMenu()
            type("firefox")
            keyClick(Qt.Key_Menu)
            runMenu(ctx, "Unpin from task bar")
            compare(args(mock, "unpin"), [["atlas", "firefox.desktop"]])
        }
        function test_escape_clears_then_closes() {
            var closed = createTemporaryObject(spyComponent, root, { target: menu, signalName: "closed" })
            openMenu()
            type("fi")
            keyClick(Qt.Key_Escape)
            compare(menu.query, "")
            verify(menu.open)
            keyClick(Qt.Key_Escape)
            verify(!menu.open)
            compare(closed.count, 1)
        }
        function test_categories() {
            openMenu()
            verify(menu.categories.indexOf("Development") >= 0)
            verify(menu.categories.indexOf("Games") >= 0)
            click(need(root, "category-Development"))
            wait(40)
            compare(menu.category, "Development")
            compare(menu.sections.length, 1)
            compare(menu.sections[0].title, "Development")
            verify(menu.flat.length > 3)
            verify(menu.flat.every(function (i) { return i.category === "Development" }))
            keyClick(Qt.Key_Right, Qt.ControlModifier)
            compare(menu.category, menu.categories[menu.categories.indexOf("Development") + 1])
            click(need(root, "category-all"))
            compare(menu.category, "")
            // A machine without that category falls back to everything.
            menu.category = "Games"
            click(need(root, "hostRow-forge"))
            compare(menu.category, "")
            verify(menu.flat.length > 0)
        }
        function test_outside_click_closes() {
            openMenu()
            mouseClick(root, root.width - 20, 20)
            verify(!menu.open)
            tryCompare(menu, "visible", false)
        }
        function test_focus_loss_closes() {
            openMenu()
            elsewhere.forceActiveFocus()
            tryCompare(menu, "open", false)
        }
        function test_handle_key_routing_without_qt_focus() {
            menu.closeOnFocusLoss = false
            menu.show()
            elsewhere.forceActiveFocus()
            verify(menu.open)
            verify(menu.handleKey(Qt.Key_K, 0, "k"))
            verify(menu.handleKey(Qt.Key_R, 0, "r"))
            verify(menu.handleKey(Qt.Key_X, 0, "x"))
            verify(menu.handleKey(Qt.Key_Backspace, 0, ""))
            compare(menu.query, "kr")
            compare(menu.flat[0].appId, "krita.desktop")
            verify(!menu.handleKey(Qt.Key_F5, 0, ""))
            verify(menu.handleKey(Qt.Key_Return, 0, "\r"))
            compare(args(mock, "launch"), [["pixel", "krita.desktop"]])
            verify(!menu.handleKey(Qt.Key_A, 0, "a"))          // closed: nothing is consumed
        }
        function test_catalogue_arrives_late() {
            var saved = mock.installed["pixel"]
            mock.installed["pixel"] = []
            openMenu()
            click(need(root, "hostRow-pixel"))
            compare(lastSection().items.length, 0)
            mock.installed["pixel"] = saved
            mock.appsChanged("pixel")
            compare(lastSection().items.length, saved.length)
        }
        function test_no_machines() {
            mock.hosts = []
            openMenu()
            compare(menu.flat.length, 0)
            compare(menu.leastId, "")
            keyClick(Qt.Key_Return); keyClick(Qt.Key_Down); keyClick(Qt.Key_Right); keyClick(Qt.Key_Menu)
            compare(mock.calls.length, 0)
            verify(menu.open)
        }
        function test_selected_machine_going_offline_falls_back() {
            menu.selectedHost = "pixel"
            mock.setHost("pixel", { online: false })
            openMenu()
            compare(menu.selectedHost, "")
        }
        function test_card_sits_next_to_the_task_bar() {
            openMenu()
            var card = need(root, "startMenuCard")
            compare(card.y + card.height, root.height - 44 - 8)
            mock.setSetting("taskbarPosition", "top")
            compare(card.y, 44 + 8)
            menu.barInset = 0
            compare(card.y, 8)
        }
    }
}
