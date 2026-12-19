import QtQuick
import QtTest
import RemoteWM.Shell

Item {
    id: root
    width: 1500; height: 700

    Component { id: mockComponent; MockDesktop {} }
    Component {
        id: barComponent
        Taskbar { anchors.left: parent.left; anchors.bottom: parent.bottom; width: parent.width; liveClock: false; now: new Date(2026, 11, 5, 14, 32); calendarFirstDay: 1 }
    }

    PanelTestCase {
        id: tc
        name: "Taskbar"
        when: windowShown
        property var mock: null
        property var bar: null

        function init() {
            mock = createTemporaryObject(mockComponent, root)
            bar = createTemporaryObject(barComponent, root, { desktop: mock })
            verify(bar !== null)
            tryCompare(task("atlas|konsole"), "opacity", 1)
            mock.clearCalls()
        }
        function task(key) { return need(root, "task-" + key) }

        function test_entries_are_rendered_per_host_and_app() {
            compare(mock.taskbarEntries.length, 8)
            for (var i = 0; i < mock.taskbarEntries.length; ++i) verify(task(mock.taskbarEntries[i].key).visible)
            var code = task("forge|code")
            compare(code.windowCount, 3)
            compare(code.windows.length, 3)
            compare(String(code.hostColor).toLowerCase(), mock.cForge.toLowerCase())
            verify(task("atlas|firefox").active)
            verify(task("forge|konsole").urgent)
            verify(!task("pixel|gimp").running)
            verify(task("pixel|libreoffice-writer").allMinimised)
            verify(task("forge|dolphin").otherClient !== null)
            // Two Konsole entries on different hosts stay separate.
            verify(task("atlas|konsole") !== task("forge|konsole"))
        }
        function test_click_inactive_window_activates() {
            click(task("atlas|konsole"))
            compare(args(mock, "activate"), [["w3"]])
            compare(mock.calls.length, 1)
        }
        function test_click_active_window_minimises() {
            mock.setActive("w3")
            mock.clearCalls()
            click(task("atlas|konsole"))
            compare(args(mock, "toggleMinimise"), [["w3"]])
            compare(args(mock, "activate"), [])
        }
        function test_click_pinned_launcher_launches_on_its_host() {
            click(task("pixel|gimp"))
            compare(args(mock, "launch"), [["pixel", "gimp.desktop"]])
        }
        function test_click_group_cycles() {
            click(task("atlas|firefox"))                    // w1 is active: go to the next window of the group
            compare(args(mock, "activate"), [["w2"]])
            click(task("atlas|firefox"))
            compare(args(mock, "activate"), [["w2"], ["w1"]])
            compare(args(mock, "toggleMinimise"), [])
        }
        function test_click_inactive_group_raises_most_recent() {
            click(task("forge|code"))
            compare(args(mock, "activate"), [["w4"]])       // highest z among the non-minimised
        }
        function test_middle_click_new_instance_or_close() {
            click(task("forge|code"), Qt.MiddleButton)
            compare(args(mock, "launch"), [["forge", "code.desktop"]])
            mock.setSetting("middleClickAction", "close")
            mock.clearCalls()
            click(task("forge|code"), Qt.MiddleButton)
            compare(args(mock, "close"), [["w4"], ["w5"], ["w6"]])
            compare(args(mock, "launch"), [])
        }
        function test_wheel_cycles() {
            var ff = task("atlas|firefox")
            mouseWheel(ff, ff.width / 2, ff.height / 2, 0, -120)          // down: next window of the group
            compare(args(mock, "activate"), [["w2"]])
            mock.clearCalls()
            var dolphin = task("forge|dolphin")                           // single window: cycles all windows
            mouseWheel(dolphin, dolphin.width / 2, dolphin.height / 2, 0, -120)
            compare(args(mock, "activate"), [["w3"]])
            mock.clearCalls()
            mouseWheel(dolphin, dolphin.width / 2, dolphin.height / 2, 0, 120)
            compare(args(mock, "activate"), [["w2"]])
        }
        function test_jump_list_actions() {
            var jump = need(root, "jumpList")
            verify(!bar.popupOpen)
            click(task("atlas|firefox"), Qt.RightButton)
            verify(jump.open)
            verify(bar.popupOpen)
            var texts = menuTexts(jump)
            verify(texts.indexOf("New window") >= 0)
            verify(texts.indexOf("Unpin from task bar") >= 0)
            verify(texts.indexOf("Close all 2 windows") >= 0)
            verify(texts.indexOf("Move to desktop") >= 0)
            // Same application id on other machines; offline / launch-less ones are listed but disabled with the reason.
            verify(isEnabledAction(jump, "Launch on forge"))
            verify(isEnabledAction(jump, "Launch on pixel"))
            verify(!isEnabledAction(jump, "Launch on vault"))
            compare(menuItem(jump, "Launch on vault").detail, "Offline")
            compare(menuItem(jump, "Launch on kiosk").detail, "Agent too old to launch applications")
            runMenu(jump, "Unpin from task bar")
            verify(!jump.open)
            compare(args(mock, "unpin"), [["atlas", "firefox.desktop"]])

            click(task("atlas|firefox"), Qt.RightButton)
            runChoice(jump, "Move to desktop", "3")
            compare(args(mock, "moveWindowToDesktop"), [["w1", 2], ["w2", 2]])

            click(task("atlas|firefox"), Qt.RightButton)
            runMenu(jump, "Launch on pixel")
            compare(args(mock, "launch"), [["pixel", "firefox.desktop"]])

            click(task("atlas|firefox"), Qt.RightButton)
            runMenu(jump, "Close all 2 windows")
            compare(args(mock, "close"), [["w1"], ["w2"]])

            mock.clearCalls()
            click(task("forge|konsole"), Qt.RightButton)        // not pinned, one window
            verify(menuTexts(jump).indexOf("Pin to task bar") >= 0)
            runMenu(jump, "Pin to task bar")
            compare(args(mock, "pin"), [["forge", "org.kde.konsole.desktop"]])
            click(task("forge|konsole"), Qt.RightButton)
            runMenu(jump, "Maximise")
            compare(args(mock, "toggleMaximise"), [["w7"]])
            click(task("forge|konsole"), Qt.RightButton)
            runMenu(jump, "Close")
            compare(args(mock, "close"), [["w7"]])

            mock.clearCalls()
            click(task("pixel|gimp"), Qt.RightButton)           // pinned, not running
            verify(menuTexts(jump).indexOf("Launch") >= 0)
            verify(menuTexts(jump).indexOf("Close") < 0)
            runMenu(jump, "Launch")
            compare(args(mock, "launch"), [["pixel", "gimp.desktop"]])
        }
        function test_jump_list_keyboard() {
            var jump = need(root, "jumpList"), t = task("forge|code")
            t.forceActiveFocus()
            tryCompare(t, "activeFocus", true)
            keyClick(Qt.Key_Menu)
            verify(jump.open)
            keyClick(Qt.Key_Down); keyClick(Qt.Key_Down)
            compare(jump.sel, 1)
            keyClick(Qt.Key_Return)                              // second window of the group
            compare(args(mock, "activate"), [["w5"]])
            verify(!jump.open)
            verify(t.activeFocus)                                // focus returns to the entry
            keyClick(Qt.Key_Menu)
            verify(jump.open)
            keyClick(Qt.Key_Escape)
            verify(!jump.open)
            compare(mock.calls.length, 1)
        }
        function test_pager_switches_and_adds() {
            var pager = need(root, "pager")
            compare(pager.desktops.length, 3)
            verify(need(root, "pagerCell-0").isCurrent)
            compare(need(root, "pagerCell-0").wins.length, 3)    // w1, w3, w4 (w8 is minimised)
            click(need(root, "pagerCell-1"))
            compare(args(mock, "switchDesktop"), [[1]])
            verify(need(root, "pagerCell-1").isCurrent)
            var cell = need(root, "pagerCell-1")
            mouseWheel(cell, cell.width / 2, cell.height / 2, 0, -120)
            compare(args(mock, "switchDesktop"), [[1], [2]])
            click(need(root, "pagerAdd"))
            compare(args(mock, "addDesktop"), [[]])
            verify(need(root, "pagerCell-3") !== null)
        }
        function test_pager_menu_rename_and_remove() {
            var menu = need(root, "barMenu")
            click(need(root, "pagerCell-1"), Qt.RightButton)
            runMenu(menu, "Automatically tile windows")
            compare(args(mock, "setDesktopTiled"), [[1, true]])
            click(need(root, "pagerCell-2"), Qt.RightButton)
            verify(menu.open)
            runMenu(menu, "Remove desktop")
            compare(args(mock, "removeDesktop"), [[2]])
            click(need(root, "pagerCell-1"), Qt.RightButton)
            runMenu(menu, "Rename…")
            var rename = need(root, "renamePopup"), input = need(root, "renameInput")
            verify(rename.open)
            tryCompare(input, "activeFocus", true)
            compare(input.text, "Build")
            keyClick(Qt.Key_A, Qt.ControlModifier)
            keyClick("D"); keyClick("o"); keyClick("c"); keyClick("s")
            keyClick(Qt.Key_Return)
            compare(args(mock, "renameDesktop"), [[1, "Docs"]])
            verify(!rename.open)
        }
        function test_drag_reorders() {
            var t = task("atlas|konsole"), tasks = need(root, "tasks")
            mousePress(t, 12, t.height / 2)
            mouseMove(t, 30, t.height / 2)
            verify(t.dragging)
            mouseMove(tasks, tasks.width - 5, tasks.height / 2)
            mouseMove(tasks, tasks.width - 4, tasks.height / 2)
            compare(bar.dragTo, 7)
            mouseRelease(tasks, tasks.width - 4, tasks.height / 2)
            compare(args(mock, "reorderTaskbar"), [["atlas|konsole", 7]])
            compare(args(mock, "activate"), [])                  // a drag is not a click
            compare(bar.dragKey, "")
            compare(mock.taskbarEntries[7].key, "atlas|konsole")
            // The same delegate moved; it was not recreated.
            compare(task("atlas|konsole"), t)
        }
        function test_drag_onto_pager_moves_windows() {
            var t = task("forge|code"), cell = need(root, "pagerCell-2"), pager = need(root, "pager")
            mousePress(t, 12, t.height / 2)
            mouseMove(t, 0, t.height / 2)
            mouseMove(cell, cell.width / 2, cell.height / 2)
            mouseMove(cell, cell.width / 2 + 1, cell.height / 2)
            compare(pager.dropIndex, 2)
            verify(cell.isDrop)
            mouseRelease(cell, cell.width / 2 + 1, cell.height / 2)
            compare(args(mock, "moveWindowToDesktop"), [["w4", 2], ["w5", 2], ["w6", 2]])
            compare(args(mock, "reorderTaskbar"), [])
            compare(pager.dropIndex, -1)
        }
        function test_overflow() {
            var overflow = need(root, "overflowButton")
            verify(!overflow.visible)
            verify(bar.plan.labelW > 0)                          // labels fit at 1500 px
            bar.width = 900
            tryCompare(overflow, "visible", true)
            compare(bar.plan.labelW, 0)
            verify(bar.plan.visible < 8)
            compare(bar.hiddenOrder.length, 8 - bar.plan.visible)
            for (var i = 0; i < 8; ++i) compare(task(mock.taskbarEntries[i].key).visible, i < bar.plan.visible)
            click(overflow)
            var menu = need(root, "barMenu")
            verify(menu.open)
            compare(menu.items.length, bar.hiddenOrder.length)
            compare(menu.items[menu.items.length - 1].text, "Dolphin")
            menu.runAction(menu.actions.length - 1)
            compare(args(mock, "activate"), [["w9"]])
        }
        function test_host_tray() {
            for (var i = 0; i < mock.hosts.length; ++i) verify(need(root, "hostChip-" + mock.hosts[i].endpointId).visible)
            var chip = need(root, "hostChip-forge"), pop = need(root, "hostPopup")
            var widthBefore = chip.width
            click(chip)
            verify(pop.open)
            compare(pop.host.endpointId, "forge")
            compare(pop.clients.length, 1)
            // Statistics tick: same chip object, same width, the popup follows the new row.
            mock.setHost("forge", { load1: 31.5, memAvailable: 3 * mock.gib })
            compare(need(root, "hostChip-forge"), chip)
            compare(chip.width, widthBefore)
            compare(pop.host.load1, 31.5)
            verify(pop.open)
            click(chip)
            verify(!pop.open)
            verify(!need(root, "hostChip-vault").online)
        }
        function test_clock_and_calendar() {
            var clock = need(root, "clock"), cal = need(root, "calendar")
            compare(clock.accessibleName, "14:32, Saturday, 5 December 2026")
            click(clock)
            verify(cal.open)
            compare(need(root, "calendarTitle").text, "December 2026")
            compare(cal.cells.filter(function (c) { return c.today }).length, 1)
            click(need(root, "calendarNext"))
            compare(need(root, "calendarTitle").text, "January 2027")
            verify(cal.cells.every(function (c) { return !c.today }))
            click(need(root, "calendarPrev")); click(need(root, "calendarPrev"))
            compare(need(root, "calendarTitle").text, "November 2026")
            keyClick(Qt.Key_Home)
            compare(need(root, "calendarTitle").text, "December 2026")
            keyClick(Qt.Key_Escape)
            verify(!cal.open)
            // Opened from the keyboard, focus goes back to the clock.
            clock.forceActiveFocus()
            keyClick(Qt.Key_Return)
            verify(cal.open)
            verify(bar.popupOpen)
            keyClick(Qt.Key_PageDown)
            compare(need(root, "calendarTitle").text, "January 2027")
            keyClick(Qt.Key_Escape)
            verify(!cal.open)
            verify(clock.activeFocus)
        }
        function test_start_overview_show_desktop() {
            var spy = createTemporaryObject(spyComponent, root, { target: mock, signalName: "launcherRequested" })
            var started = createTemporaryObject(spyComponent, root, { target: bar, signalName: "startClicked" })
            click(need(root, "startButton"))
            compare(spy.count, 1)
            compare(started.count, 1)
            click(need(root, "overviewButton"))
            compare(args(mock, "showOverview"), [[]])
            click(need(root, "showDesktop"))
            compare(args(mock, "showDesktop"), [[]])
        }
        function test_keyboard_navigation() {
            var start = need(root, "startButton"), overview = need(root, "overviewButton")
            start.forceActiveFocus()
            tryCompare(start, "activeFocus", true)
            keyClick(Qt.Key_Right)
            verify(overview.activeFocus)
            keyClick(Qt.Key_Return)
            compare(args(mock, "showOverview"), [[]])
            keyClick(Qt.Key_Right)
            verify(need(root, "pagerCell-0").activeFocus)
            keyClick(Qt.Key_Right); keyClick(Qt.Key_Space)
            compare(args(mock, "switchDesktop"), [[1]])
            keyClick(Qt.Key_Right); keyClick(Qt.Key_Right); keyClick(Qt.Key_Right)       // cell 2, add, first task
            verify(task("atlas|firefox").activeFocus)
            keyClick(Qt.Key_Right)
            verify(task("atlas|konsole").activeFocus)
            keyClick(Qt.Key_Space)
            compare(args(mock, "activate"), [["w3"]])
            keyClick(Qt.Key_End)
            verify(need(root, "showDesktop").activeFocus)
            keyClick(Qt.Key_Left)
            verify(need(root, "clock").activeFocus)
            keyClick(Qt.Key_Right); keyClick(Qt.Key_Right)                               // wraps
            verify(start.activeFocus)
            keyClick(Qt.Key_Tab)
            verify(overview.activeFocus)
            keyClick(Qt.Key_Home)
            verify(start.activeFocus)
        }
        function test_hover_preview() {
            var preview = need(root, "taskPreview"), t = task("forge|code")
            mouseMove(t, t.width / 2 - 1, t.height / 2)
            mouseMove(t, t.width / 2, t.height / 2)
            tryCompare(preview, "open", true, 3000)
            verify(!bar.popupOpen)                                // a hover preview does not claim the keyboard
            verify(bar.hoverPopupOpen)
            compare(preview.entry.key, "forge|code")
            compare(preview.windows.map(function (w) { return w.id }), ["w4", "w5", "w6"])
            var first = need(root, "previewTile-w4"), next = need(root, "previewTile-w5")
            mouseMove(first, 50, 60)
            tryCompare(mock, "peekId", "w4")
            mouseMove(next, 50, 60)
            tryCompare(mock, "peekId", "w5")
            compare(args(mock, "activate"), [])
            mouseMove(t, t.width / 2, t.height / 2)
            tryCompare(mock, "peekId", "")
            click(need(root, "previewClose-w5"))
            compare(args(mock, "close"), [["w5"]])
            verify(preview.open)                                  // stays open for the other windows
            click(need(root, "previewTile-w6"), Qt.MiddleButton)
            compare(args(mock, "close"), [["w5"], ["w6"]])
            click(need(root, "previewTile-w5"))
            compare(args(mock, "activate"), [["w5"]])
            verify(!preview.open)
            compare(mock.peekId, "")
        }
        function test_no_preview_for_idle_launcher() {
            var preview = need(root, "taskPreview"), tip = need(root, "tooltip"), t = task("pixel|gimp")
            mouseMove(t, t.width / 2 - 1, t.height / 2)
            mouseMove(t, t.width / 2, t.height / 2)
            tryCompare(tip, "open", true, 3000)
            compare(tip.text, "Launch GNU Image Manipulation Program")
            compare(tip.detail, "on pixel")
            verify(!preview.open)
        }
        function test_top_position_and_settings_menu() {
            compare(bar.position, "bottom")
            compare(need(root, "jumpList").edge, "above")
            var tasks = need(root, "tasks"), menu = need(root, "barMenu")
            var emptyX = tasks.x + tasks.width + 4                                      // gap between tasks and tray
            mouseClick(bar, emptyX, bar.height / 2, Qt.RightButton)
            verify(menu.open)
            runMenu(menu, "Move to the top")
            compare(args(mock, "setSetting"), [["taskbarPosition", "top"]])
            compare(bar.position, "top")
            compare(need(root, "jumpList").edge, "below")
            compare(task("atlas|konsole").edge, "top")
            mouseClick(bar, emptyX, bar.height / 2, Qt.RightButton)
            runMenu(menu, "Show host labels")
            compare(mock.settings.showHostLabels, false)
            verify(!task("atlas|konsole").showHostLabel)
            mouseClick(bar, emptyX, bar.height / 2, Qt.RightButton)
            runMenu(menu, "Group windows by application")
            compare(mock.settings.groupTaskbar, false)
        }
        function test_bar_height_follows_setting() {
            compare(bar.height, 44)
            mock.setSetting("taskbarHeight", 56)
            compare(bar.height, 56)
            mock.setSetting("taskbarHeight", 500)
            compare(bar.height, 72)
        }
        function test_entries_update_in_place() {
            var konsole = task("atlas|konsole"), ff = task("atlas|firefox")
            verify(!konsole.active)
            mock.setActive("w3")
            compare(task("atlas|konsole"), konsole)               // the delegate survived the update
            verify(konsole.active)
            verify(!ff.active)
            mock.patchWindow("w3", { title: "vim panel.qml" })
            compare(konsole.title, "Konsole")
            compare(konsole.windows[0].title, "vim panel.qml")
            mock.taskbarEntries = mock.taskbarEntries.map(function (entry) {
                return entry.key === "atlas|konsole" ? Object.assign({}, entry, { name: "Terminal Emulator" }) : entry
            })
            compare(task("atlas|konsole"), konsole)
            compare(konsole.title, "Terminal Emulator")
            // A new entry appears, an old one goes.
            var list = mock.taskbarEntries.filter(function (e) { return e.key !== "forge|dolphin" })
            list.push(mock.entry("pixel", mock.cPixel, "krita", "krita.desktop", "Krita", false, []))
            mock.taskbarEntries = list
            verify(find(root, "task-forge|dolphin") === null)
            verify(find(root, "task-pixel|krita") !== null)
            compare(task("atlas|konsole"), konsole)
        }
        function test_without_desktop_object() {
            var lone = createTemporaryObject(barComponent, root, { desktop: null })
            verify(lone !== null)
            compare(lone.plan.visible, 0)
            click(find(lone, "showDesktop"))                      // must not throw
            click(find(lone, "startButton"))
        }
    }
    Component { id: spyComponent; SignalSpy {} }
}
