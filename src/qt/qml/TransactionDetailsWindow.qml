/*
    The details of one transaction, as TransactionDescDialog shows them: the
    HTML of TransactionHistory.detailsReady(), to read, select and copy. The main
    window's openWindow() opens it, one for each transaction asked for, and destroys
    it when it was closed. It is not modal.
*/
import QtQuick
import QtQuick.Controls
import QtQuick.Window
import MMPTheme 1.0

Window {
    id: detailsWindow
    objectName: "transactionDetailsWindow"

    property string html: ""

    flags: Qt.Dialog | Qt.CustomizeWindowHint | Qt.WindowTitleHint | Qt.WindowCloseButtonHint
    title: qsTranslate("TransactionDescDialog", "Transaction details")
    width: 770
    height: 400
    minimumWidth: 360
    minimumHeight: 240
    color: MMPTheme.headerColor

    // Strips the "&" marker of a Widgets label, as WalletPromptDialog.qml does.
    function mnemonicFree(s) {
        return s.replace(/\s*\(&([^&])\)/g, "").replace(/&(&?)/g, "$1")
    }

    Shortcut {
        sequences: [StandardKey.Cancel]
        onActivated: detailsWindow.close()
    }

    ScrollView {
        id: detailsScroll
        anchors {
            top: parent.top
            left: parent.left
            right: parent.right
            bottom: closeButton.top
            margins: 15
        }
        clip: true
        focus: true

        TextArea {
            id: detailsText
            objectName: "transactionDetailsText"
            // The text wraps at the window's width, so its own width must not set it.
            implicitWidth: detailsScroll.availableWidth
            readOnly: true
            selectByMouse: true
            selectByKeyboard: true
            focus: true
            text: detailsWindow.html
            textFormat: TextEdit.RichText
            wrapMode: TextEdit.Wrap
            // While it has the focus, the Shortcut above does not get the key.
            Keys.onEscapePressed: detailsWindow.close()
            Keys.onReturnPressed: detailsWindow.close()
            Keys.onEnterPressed: detailsWindow.close()
            color: MMPTheme.textColor
            Accessible.name: qsTranslate("TransactionDescDialog", "This pane shows a detailed description of the transaction")
            background: Rectangle {
                color: MMPTheme.bodyColor
                border {
                    color: MMPTheme.borderColor
                    width: 1
                }
            }
        }
    }

    Button {
        id: closeButton
        objectName: "transactionDetailsClose"
        anchors {
            right: parent.right
            bottom: parent.bottom
            margins: 15
        }
        text: detailsWindow.mnemonicFree(qsTranslate("TransactionDescDialog", "C&lose"))
        onClicked: detailsWindow.close()
        Keys.onReturnPressed: detailsWindow.close()
        Keys.onEnterPressed: detailsWindow.close()
    }
}
