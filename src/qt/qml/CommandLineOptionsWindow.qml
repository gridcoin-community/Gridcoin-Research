/*
    The program's command-line options, as the Widgets help message shows them.
*/
import QtQuick
import QtQuick.Window
import QtQuick.Controls
import MMPTheme 1.0
import Gridcoin.Qml

Window {
    id: commandLineOptionsWindow
    objectName: "commandLineOptionsWindow"
    title: qsTranslate("GUIUtil::HelpMessageBox", "Gridcoin")
    width: 700
    height: 500
    minimumWidth: 400
    minimumHeight: 300
    flags: Qt.Dialog
    color: MMPTheme.backgroundColor

    Shortcut {
        sequences: [StandardKey.Close]
        onActivated: commandLineOptionsWindow.close()
    }
    Text {
        id: headerText
        text: DebugInfo.commandLineHelpHeader
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        color: MMPTheme.textColor
        anchors {
            top: parent.top
            left: parent.left
            right: parent.right
            margins: 10
        }
    }
    ScrollView {
        clip: true
        anchors {
            top: headerText.bottom
            left: parent.left
            right: parent.right
            bottom: okButton.top
            margins: 10
        }
        TextArea {
            objectName: "commandLineOptionsText"
            text: DebugInfo.commandLineHelpOptions
            textFormat: TextEdit.PlainText
            readOnly: true
            selectByMouse: true
        }
    }
    Button {
        id: okButton
        objectName: "commandLineOptionsOkButton"
        text: qsTr("OK")
        onClicked: commandLineOptionsWindow.close()
        anchors {
            right: parent.right
            bottom: parent.bottom
            margins: 10
        }
    }
}
