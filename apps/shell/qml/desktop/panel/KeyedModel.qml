import QtQuick

// A ListModel of stable keys synced by diff from an array of rows, so delegates survive updates of the rows
// (task entries change on every focus change, host rows on every stats tick). Delegates read the live row
// through byKey[key].
QtObject {
    id: keyed
    property var rows: []
    property string keyField: "key"
    property var byKey: ({})
    property var keys: []
    readonly property ListModel model: ListModel {}
    readonly property int count: keys.length
    onRowsChanged: sync()
    onKeyFieldChanged: sync()
    function sync() {
        var want = [], map = {}, i
        var list = rows || []
        for (i = 0; i < list.length; ++i) {
            var k = String(list[i][keyField])
            if (map[k] !== undefined) continue   // duplicate keys: first wins
            map[k] = list[i]; want.push(k)
        }
        for (i = model.count - 1; i >= 0; --i)
            if (map[model.get(i).key] === undefined) model.remove(i)
        for (i = 0; i < want.length; ++i) {
            if (i < model.count && model.get(i).key === want[i]) continue
            var at = -1
            for (var j = i + 1; j < model.count; ++j) if (model.get(j).key === want[i]) { at = j; break }
            if (at >= 0) model.move(at, i, 1)
            else model.insert(i, { key: want[i] })
        }
        byKey = map
        if (keys.length !== want.length || keys.join("\u0001") !== want.join("\u0001")) keys = want
    }
}
