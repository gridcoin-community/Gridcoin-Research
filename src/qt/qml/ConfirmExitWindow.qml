/*
    The question before the wallet exits, asked while confirm-on-close is on.
    WindowManager.qml creates it for Shell.exitConfirmationRequested and
    destroys it on Shell.exitConfirmationClosed. Yes makes the user's quit; No,
    Escape and the window's own close keep the wallet open.
*/
import QtQuick
import QtQuick.Controls
import QtQuick.Window
import Gridcoin.Qml
import MMPTheme 1.0

Window {
    id: confirmExitWindow
    objectName: "confirmExitWindow"

    title: qsTranslate("BitcoinGUI", "Close Confirmation")
    width: 420
    height: 180
    minimumWidth: 320
    minimumHeight: 140
    modality: Qt.ApplicationModal
    color: MMPTheme.headerColor

    // The shell ignores an answer to a question that is no longer open.
    onClosing: Shell.answerExitConfirmation(false)

    Shortcut {
        sequences: [StandardKey.Cancel]
        onActivated: Shell.answerExitConfirmation(false)
    }

    Rectangle {
        anchors.fill: parent
        color: MMPTheme.headerColor
        border {
            color: MMPTheme.borderColor
            width: 1
        }
    }

    Rectangle {
        id: header
        height: 40
        color: MMPTheme.ternaryBodyColor
        anchors {
            top: parent.top
            left: parent.left
            right: parent.right
            margins: 1
        }
        Label {
            text: confirmExitWindow.title
            font.bold: true
            color: MMPTheme.textColor
            elide: Text.ElideRight
            anchors {
                left: parent.left
                right: parent.right
                leftMargin: 15
                rightMargin: 15
                verticalCenter: parent.verticalCenter
            }
        }
    }

    Text {
        text: qsTranslate("BitcoinGUI", "Exit the Gridcoin wallet?")
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        color: MMPTheme.textColor
        anchors {
            top: header.bottom
            left: parent.left
            right: parent.right
            bottom: buttons.top
            margins: 15
        }
    }

    Row {
        id: buttons
        spacing: 10
        anchors {
            right: parent.right
            bottom: parent.bottom
            margins: 10
        }
        Button {
            objectName: "confirmExitYes"
            text: qsTr("Yes")
            focus: true
            onClicked: Shell.answerExitConfirmation(true)
            Keys.onReturnPressed: Shell.answerExitConfirmation(true)
            Keys.onEnterPressed: Shell.answerExitConfirmation(true)
        }
        Button {
            objectName: "confirmExitNo"
            text: qsTr("No")
            onClicked: Shell.answerExitConfirmation(false)
            Keys.onReturnPressed: Shell.answerExitConfirmation(false)
            Keys.onEnterPressed: Shell.answerExitConfirmation(false)
        }
    }
}
