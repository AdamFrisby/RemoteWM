import QtQuick
import QtTest

// Helpers shared by the panel tests.
TestCase {
    // Depth-first search over the visual tree (popups reparent themselves to the scene root).
    function find(item, name) {
        if (!item) return null
        if (item.objectName === name) return item
        var kids = item.children || []
        for (var i = 0; i < kids.length; ++i) {
            var hit = find(kids[i], name)
            if (hit) return hit
        }
        return null
    }
    function sceneOf(item) { while (item && item.parent) item = item.parent; return item }
    function need(root, name) {
        var it = find(sceneOf(root), name)
        verify(it !== null, "item '" + name + "' exists")
        return it
    }
    function click(item, button) { mouseClick(item, item.width / 2, item.height / 2, button === undefined ? Qt.LeftButton : button) }
    function args(mock, name) { return mock.callsNamed(name).map(function (c) { return c.args }) }
    function menuTexts(menu) { return menu.items.map(function (i) { return i.text || "" }) }
    function menuItem(menu, text) {
        for (var i = 0; i < menu.items.length; ++i) if (menu.items[i].text === text) return menu.items[i]
        return null
    }
    function runMenu(menu, text) {
        for (var a = 0; a < menu.actions.length; ++a) {
            var act = menu.actions[a]
            if (act.choice < 0 && menu.items[act.item].text === text) { menu.runAction(a); return }
        }
        fail("no enabled menu item '" + text + "' in [" + menuTexts(menu).join(", ") + "]")
    }
    function runChoice(menu, label, choiceText) {
        for (var a = 0; a < menu.actions.length; ++a) {
            var act = menu.actions[a]
            if (act.choice >= 0 && menu.items[act.item].text === label && menu.items[act.item].choices[act.choice].text === choiceText) { menu.runAction(a); return }
        }
        fail("no choice '" + choiceText + "' under '" + label + "'")
    }
    function isEnabledAction(menu, text) {
        for (var a = 0; a < menu.actions.length; ++a)
            if (menu.actions[a].choice < 0 && menu.items[menu.actions[a].item].text === text) return true
        return false
    }
}
