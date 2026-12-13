import QtQuick

Column {
    id: field
    property string label: ""
    property bool showLabel: true
    property alias text: input.text
    property alias input: input
    property alias validator: input.validator
    property string placeholder: ""
    property bool secret: false
    signal accepted()
    spacing: 4
    Text { visible: field.showLabel; text: field.label; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.letterSpacing: 0.6; font.capitalization: Font.AllUppercase }
    Rectangle {
        width: field.width
        height: 32
        radius: Theme.radius
        color: Theme.surface0
        border.width: input.activeFocus ? 2 : 1
        border.color: input.activeFocus ? Theme.local : Theme.line
        TextInput {
            id: input
            anchors.fill: parent
            anchors.leftMargin: 10
            anchors.rightMargin: 10
            verticalAlignment: TextInput.AlignVCenter
            color: Theme.text
            selectionColor: Theme.alpha(Theme.local, 0.4)
            font.family: Theme.mono
            font.pixelSize: Theme.fMd
            clip: true
            echoMode: field.secret ? TextInput.Password : TextInput.Normal
            activeFocusOnTab: true
            Accessible.role: Accessible.EditableText
            Accessible.name: field.label
            Accessible.passwordEdit: field.secret
            onAccepted: field.accepted()
        }
        Text {
            anchors.fill: input
            verticalAlignment: Text.AlignVCenter
            visible: input.text === "" && !input.activeFocus
            text: field.placeholder
            color: Theme.textFaint
            font: input.font
        }
    }
}
