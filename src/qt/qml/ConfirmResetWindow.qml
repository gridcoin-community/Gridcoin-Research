/*
    The question before the blockchain data is deleted. WindowManager.qml creates
    it for Shell.resetConfirmationRequested and destroys it on
    Shell.resetConfirmationClosed. Only the Yes button quits and deletes. No has
    the focus, so Enter answers No, as Escape and the window's own close do.
*/
import QtQuick
import QtQuick.Controls
import QtQuick.Window
import Gridcoin.Qml
import MMPTheme 1.0

Window {
    id: confirmResetWindow
    objectName: "confirmResetWindow"

    title: qsTranslate("BitcoinGUI", "Reset blockchain data")
    width: 480
    height: 280
    minimumWidth: 400
    minimumHeight: 260
    modality: Qt.ApplicationModal
    color: MMPTheme.headerColor

    // The shell ignores an answer to a question that is no longer open.
    onClosing: Shell.answerBlockchainReset(false)

    Shortcut {
        sequences: [StandardKey.Cancel]
        onActivated: Shell.answerBlockchainReset(false)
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
            text: confirmResetWindow.title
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

    Column {
        spacing: 10
        anchors {
            top: header.bottom
            left: parent.left
            right: parent.right
            margins: 15
        }
        Text {
            width: parent.width
            text: qsTranslate("BitcoinGUI", "Do you want to delete blockchain data and sync from zero?")
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
            font.bold: true
            color: MMPTheme.textColor
        }
        Text {
            width: parent.width
            text: qsTranslate("BitcoinGUI", "Warning: After the blockchain data is deleted, the wallet will shutdown and when restarted will begin syncing from zero. Your balance will temporarily show as 0 GRC while syncing.")
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
            color: MMPTheme.textColor
        }
    }

    Row {
        spacing: 10
        anchors {
            right: parent.right
            bottom: parent.bottom
            margins: 10
        }
        Button {
            objectName: "confirmResetYes"
            text: qsTr("Yes")
            onClicked: Shell.answerBlockchainReset(true)
            Keys.onReturnPressed: Shell.answerBlockchainReset(true)
            Keys.onEnterPressed: Shell.answerBlockchainReset(true)
        }
        Button {
            objectName: "confirmResetNo"
            text: qsTr("No")
            focus: true
            onClicked: Shell.answerBlockchainReset(false)
            Keys.onReturnPressed: Shell.answerBlockchainReset(false)
            Keys.onEnterPressed: Shell.answerBlockchainReset(false)
        }
    }
}
