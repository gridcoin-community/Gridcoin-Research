/*
    The context menu of a row of the transaction history: TransactionView's
    copy entries, Edit label and Show transaction details, for the current row of
    TransactionHistory. The page that opens it answers editLabel().
*/
import QtQuick
import QtQuick.Controls
import MMPTheme 1.0
import Gridcoin.Qml

Menu {
    id: historyMenu
    objectName: "historyMenu"

    signal editLabel()

    palette.text: MMPTheme.textColor
    palette.windowText: MMPTheme.textColor
    palette.buttonText: MMPTheme.textColor
    palette.brightText: MMPTheme.textColor
    palette.highlightedText: MMPTheme.textColor
    palette.highlight: MMPTheme.ternaryBodyColor

    background: Rectangle {
        implicitWidth: 220
        color: MMPTheme.headerColor
        border {
            color: MMPTheme.borderColor
            width: 1
        }
    }

    MenuItem {
        objectName: "menuCopyAddress"
        text: qsTranslate("TransactionView", "Copy address")
        enabled: TransactionHistory.currentAddress !== ""
        onTriggered: Clipboard.setText(TransactionHistory.currentAddress)
    }
    MenuItem {
        objectName: "menuCopyLabel"
        text: qsTranslate("TransactionView", "Copy label")
        enabled: TransactionHistory.currentLabel !== ""
        onTriggered: Clipboard.setText(TransactionHistory.currentLabel)
    }
    MenuItem {
        objectName: "menuCopyAmount"
        text: qsTranslate("TransactionView", "Copy amount")
        enabled: TransactionHistory.currentAmount !== ""
        onTriggered: Clipboard.setText(TransactionHistory.currentAmount)
    }
    MenuItem {
        objectName: "menuCopyTxId"
        text: qsTranslate("TransactionView", "Copy transaction ID")
        enabled: TransactionHistory.currentTxId !== ""
        onTriggered: Clipboard.setText(TransactionHistory.currentTxId)
    }
    MenuItem {
        objectName: "menuEditLabel"
        text: qsTranslate("TransactionView", "Edit label")
        enabled: TransactionHistory.currentAddress !== ""
        onTriggered: historyMenu.editLabel()
    }
    MenuItem {
        objectName: "menuShowDetails"
        text: qsTranslate("TransactionView", "Show transaction details")
        onTriggered: TransactionHistory.requestDetails()
    }
}
