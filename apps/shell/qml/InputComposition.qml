import QtQuick
import QtQuick.Window

// Qt needs a focused input item for the platform IME. Physical keys are handled by
// the window event filter before they reach this item. Pre-edit stays on this screen.
TextInput {
    id: input
    objectName: "inputComposition"
    readonly property string target: shell.targetEndpointId + "/" + shell.targetWindowId
    enabled: Window.active && !shell.localUiActive && !shell.leaderPending &&
             !backend.shielded && shell.targetEndpointId !== ""
    focus: enabled
    width: Math.max(1, Math.min(500, contentWidth + 16))
    height: 34
    leftPadding: 8
    verticalAlignment: TextInput.AlignVCenter
    clip: true
    color: Theme.text
    font.family: Theme.sans
    font.pixelSize: Theme.fMd
    cursorVisible: false
    activeFocusOnPress: false
    inputMethodHints: Qt.ImhNoPredictiveText | Qt.ImhSensitiveData
    opacity: inputMethodComposing ? 1 : 0
    onTargetChanged: if (activeFocus) Qt.inputMethod.reset()
    onEnabledChanged: {
        if (enabled) forceActiveFocus()
        else clear()
    }
    onTextEdited: {
        if (enabled && activeFocus && text.length) shell.commitInputMethod(text)
        if (text.length) text = ""
    }
    Rectangle { anchors.fill: parent; radius: Theme.radius; color: Theme.surface2; z: -1 }
}
