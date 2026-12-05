import QtQuick

// Month calendar opened from the clock. PageUp/PageDown or the arrows change month, Home returns to today.
PanelPopup {
    id: cal
    property date now: new Date()
    property int firstDay: Qt.locale().firstDayOfWeek      // 0 = Sunday
    property int viewYear: now.getFullYear()
    property int viewMonth: now.getMonth()
    readonly property var cells: PanelLogic.monthGrid(viewYear, viewMonth, firstDay, now)
    readonly property int cellW: 34
    readonly property int cellH: 28
    modal: true
    cardWidth: 14 * 2 + 26 + 7 * cellW
    cardHeight: 14 + 44 + 34 + 22 + 6 * cellH + 12

    function shift(months) {
        var d = new Date(viewYear, viewMonth + months, 1)
        viewYear = d.getFullYear(); viewMonth = d.getMonth()
    }
    function goToday() { viewYear = now.getFullYear(); viewMonth = now.getMonth() }
    property Item restoreFocusTo: null
    function openAt(anchor, focusBack) { goToday(); restoreFocusTo = focusBack || null; show(anchor); keys.forceActiveFocus() }
    onClosed: { var back = restoreFocusTo; restoreFocusTo = null; if (back && keys.activeFocus) back.forceActiveFocus() }

    FocusScope {
        id: keys
        anchors.fill: parent
        Keys.onPressed: (e) => {
            e.accepted = true
            if (e.key === Qt.Key_Escape) cal.close()
            else if (e.key === Qt.Key_PageUp || e.key === Qt.Key_Left) cal.shift(-1)
            else if (e.key === Qt.Key_PageDown || e.key === Qt.Key_Right) cal.shift(1)
            else if (e.key === Qt.Key_Up) cal.shift(-12)
            else if (e.key === Qt.Key_Down) cal.shift(12)
            else if (e.key === Qt.Key_Home) cal.goToday()
            else e.accepted = false
        }
        Column {
            x: 14; y: 14; spacing: 2
            Text { text: PanelFormat.time(cal.now); color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fXl; font.bold: true }
            Text { text: PanelFormat.longDate(cal.now); color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm }
        }
        Rectangle { x: 14; y: 14 + 44 + 4; width: parent.width - 28; height: 1; color: Theme.line }
        Item {
            x: 14; y: 14 + 44 + 8; width: parent.width - 28; height: 28
            Text {
                objectName: "calendarTitle"
                anchors.verticalCenter: parent.verticalCenter
                text: PanelFormat.monthTitle(cal.viewYear, cal.viewMonth)
                color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fMd; font.bold: true
            }
            Row {
                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 2
                PanelButton {
                    width: 52; height: 24; inset: 0; activeFocusOnTab: false
                    accessibleName: "Today"
                    onActivated: cal.goToday()
                    Text { anchors.centerIn: parent; text: "Today"; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true }
                }
                PanelButton {
                    objectName: "calendarPrev"
                    width: 24; height: 24; inset: 0; activeFocusOnTab: false
                    accessibleName: "Previous month"
                    onActivated: cal.shift(-1)
                    Text { anchors.centerIn: parent; text: "‹"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fLg; font.bold: true }
                }
                PanelButton {
                    objectName: "calendarNext"
                    width: 24; height: 24; inset: 0; activeFocusOnTab: false
                    accessibleName: "Next month"
                    onActivated: cal.shift(1)
                    Text { anchors.centerIn: parent; text: "›"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fLg; font.bold: true }
                }
            }
        }
        // Weekday header
        Row {
            x: 14 + 26; y: 14 + 44 + 34 + 4
            Repeater {
                model: PanelLogic.weekdayNames(cal.firstDay)
                Text {
                    required property string modelData
                    width: cal.cellW; horizontalAlignment: Text.AlignHCenter
                    text: modelData; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true
                }
            }
        }
        // ISO week numbers
        Column {
            x: 14; y: 14 + 44 + 34 + 22
            Repeater {
                model: 6
                Text {
                    required property int index
                    // The Thursday of a row decides its ISO week.
                    readonly property var c: cal.cells[index * 7 + ((4 - cal.firstDay) % 7 + 7) % 7]
                    width: 22; height: cal.cellH
                    horizontalAlignment: Text.AlignRight; verticalAlignment: Text.AlignVCenter
                    text: PanelLogic.isoWeek(c.year, c.month, c.day)
                    color: Theme.textFaint; font.family: Theme.mono; font.pixelSize: Theme.fXs
                }
            }
        }
        Grid {
            x: 14 + 26; y: 14 + 44 + 34 + 22
            columns: 7
            Repeater {
                model: cal.cells
                Item {
                    required property var modelData
                    width: cal.cellW; height: cal.cellH
                    Rectangle {
                        anchors.centerIn: parent
                        width: 26; height: 24; radius: 6
                        visible: modelData.today
                        color: Theme.local
                    }
                    Text {
                        anchors.centerIn: parent
                        text: modelData.day
                        color: modelData.today ? Theme.textOnAccent : !modelData.inMonth ? Theme.textFaint : modelData.weekend ? Theme.textDim : Theme.text
                        opacity: modelData.inMonth || modelData.today ? 1 : 0.6
                        font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: modelData.today
                    }
                }
            }
        }
    }
}
